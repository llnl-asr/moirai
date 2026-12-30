#include <moirai/core/artifact/artifact_store.h>
#include <moirai/core/common/logging.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <memory>
#include <random>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#if MOIRAI_HAS_ARTIFACT_STORE
#include <dftracer/utils/store/c_api.h>

// From dftracer/utils/common/logging.h, which needs C++20. Weak, so that
// libmoirai loads with a dftracer-utils that has other loggers.
namespace dftracer::utils::common::logger {
enum class Level : int;
__attribute__((weak)) Level level();
__attribute__((weak)) void set_level(Level level);
__attribute__((weak)) const char* level_name(Level level);
}  // namespace dftracer::utils::common::logger
#endif

namespace moirai {
namespace {
// The bytes hashed for size bytes of content; read(offset, n, out) gets them.
template <typename Read>
uint64_t sampled_key(uint64_t size, Read read) {
  Fnv fnv;
  fnv.update(&size, sizeof(size));
  char block[SAMPLE_BLOCK];
  if (size <= SAMPLE_FULL) {
    for (uint64_t at = 0; at < size; at += SAMPLE_BLOCK) {
      const uint64_t n = std::min(SAMPLE_BLOCK, size - at);
      read(at, n, block);
      fnv.update(block, n);
    }
    return fnv.value();
  }
  for (uint64_t i = 0; i < SAMPLE_COUNT; ++i) {
    read(i * (size - SAMPLE_BLOCK) / (SAMPLE_COUNT - 1), SAMPLE_BLOCK, block);
    fnv.update(block, SAMPLE_BLOCK);
  }
  return fnv.value();
}

uint64_t key_of(std::string_view content) {
  return sampled_key(content.size(), [&](uint64_t at, uint64_t n, char* out) {
    std::memcpy(out, content.data() + at, n);
  });
}

std::string hex_of(uint64_t key) {
  char hex[MOIRAI_HEX_LEN];
  moirai_hex(key, hex);
  return hex;
}

bool key_of_file(const std::string& path, uint64_t* key, uint64_t* size) {
  std::error_code ec;
  *size = std::filesystem::file_size(path, ec);
  if (ec) return false;
  std::ifstream in(path, std::ios::binary);
  if (!in) return false;
  *key = sampled_key(*size, [&](uint64_t at, uint64_t n, char* out) {
    in.seekg(static_cast<std::streamoff>(at));
    in.read(out, static_cast<std::streamsize>(n));
  });
  return !in.fail();
}

Artifact artifact_of(uint64_t key, uint64_t size, Lifetime lifetime) {
  return Artifact{MOIRAI_ARTIFACT_SCHEME + hex_of(key), size, lifetime};
}

}  // namespace

#if MOIRAI_HAS_ARTIFACT_STORE
namespace {
bool read_file(const std::string& path, std::string* content) {
  std::ifstream in(path, std::ios::binary);
  if (!in) return false;
  std::vector<char> block(READ_BLOCK);
  while (in) {
    in.read(block.data(), static_cast<std::streamsize>(block.size()));
    content->append(block.data(), static_cast<size_t>(in.gcount()));
  }
  return !in.bad();
}

long long mtime_of(const std::string& path) {
  struct stat st{};
  if (::stat(path.c_str(), &st) != 0) return 0;
  return st.st_mtim.tv_sec * 1000000000LL + st.st_mtim.tv_nsec;
}

// A different content under a key: the next key, still 16 hex digits.
uint64_t next_key(uint64_t key, uint64_t attempt) {
  Fnv fnv;
  fnv.update(&key, sizeof(key));
  fnv.update(&attempt, sizeof(attempt));
  return fnv.value();
}

bool is_link(const std::string& value) {
  return !value.empty() && value[0] == static_cast<char>(ArtifactValue::LINK);
}

// A link has a key of its own in the store, so it never replaces content.
std::string link_key(const std::string& key) { return key + "/link"; }

std::string link_value(const std::string& path, uint64_t key, uint64_t size) {
  return std::string(1, static_cast<char>(ArtifactValue::LINK)) +
         std::to_string(size) + ":" + std::to_string(mtime_of(path)) + ":" +
         hex_of(key) + ":" +
         std::filesystem::absolute(path).lexically_normal().string();
}

// A value's content: its own, or that of the file it links to if that is
// still the file: same key, and past SAMPLE_FULL, where the key is of samples
// and an edit between them would not show, the same mtime too.
bool value_content(const std::string& value, std::string* content) {
  if (value.empty()) return false;
  if (value[0] == static_cast<char>(ArtifactValue::CONTENT)) {
    content->assign(value, 1, std::string::npos);
    return true;
  }
  if (!is_link(value)) return false;
  const size_t a = value.find(':'), b = value.find(':', a + 1),
               c = value.find(':', b + 1);
  if (a == std::string::npos || b == std::string::npos ||
      c == std::string::npos)
    return false;
  const uint64_t size = std::stoull(value.substr(1, a - 1));
  const std::string path = value.substr(c + 1);
  std::string bytes;
  if (!read_file(path, &bytes) || bytes.size() != size ||
      hex_of(key_of(bytes)) != value.substr(b + 1, c - b - 1))
    return false;
  if (size > SAMPLE_FULL &&
      std::to_string(mtime_of(path)) != value.substr(a + 1, b - a - 1))
    return false;
  *content = std::move(bytes);
  return true;
}

struct Release {
  void operator()(dftu_store_t* p) const { dftu_store_free(p); }
  void operator()(dftu_store_ns_t* p) const { dftu_store_ns_free(p); }
  void operator()(dftu_store_batch_t* p) const { dftu_store_batch_free(p); }
  void operator()(dftu_store_snapshot_t* p) const {
    dftu_store_snapshot_free(p);
  }
  void operator()(dftu_store_value_t* p) const { dftu_store_value_free(p); }
};
template <typename T>
using Handle = std::unique_ptr<T, Release>;

// The C API reads no DFTRACER_UTILS_LOG_LEVEL, and at its default level, info,
// the store writes to the application's stderr. Another level stays.
void set_store_log_level() {
  namespace logger = dftracer::utils::common::logger;
  constexpr int INFO = 2, WARN = 3, OFF = 5;
  if (!logger::level || !logger::set_level || !logger::level_name ||
      logger::level() != static_cast<logger::Level>(INFO))
    return;
  logger::set_level(static_cast<logger::Level>(WARN));
  const char* wanted = std::getenv("DFTRACER_UTILS_LOG_LEVEL");
  for (int i = 0; wanted != nullptr && i <= OFF; ++i) {
    const auto level = static_cast<logger::Level>(i);
    if (std::strcmp(wanted, logger::level_name(level)) == 0 ||
        (i == OFF && std::strcmp(wanted, "none") == 0))
      logger::set_level(level);
  }
}

std::string unique_token() {
  std::random_device random;
  return hex_of(static_cast<uint64_t>(random()) << 32 | random());
}

const uint8_t* bytes_of(std::string_view s) {
  return reinterpret_cast<const uint8_t*>(s.data());
}

// The names of a store's data files, and how many are small.
struct DataFiles {
  std::unordered_set<std::string> names;
  size_t small = 0;
};

DataFiles data_files(const std::string& path) {
  DataFiles files;
  std::error_code ec;
  for (const auto& entry : std::filesystem::directory_iterator(path, ec)) {
    if (entry.path().extension() != ARTIFACT_DATA_SUFFIX) continue;
    files.names.insert(entry.path().filename().string());
    std::error_code gone;
    const auto size = entry.file_size(gone);
    if (!gone && size < ARTIFACT_PACK_BYTES) ++files.small;
  }
  return files;
}

// One node's artifacts. A call that fails returns false, and error() says why.
class NodeStore {
 public:
  ~NodeStore() { dftu_error_release(&error_); }

  bool open(const std::string& path) {
    static std::once_flag once;
    std::call_once(once, set_store_log_level);
    const DataFiles before = data_files(path);
    dftu_store_t* store = nullptr;
    if (dftu_store_open(path.c_str(), &store, &error_) != DFTU_OK) return false;
    store_.reset(store);
    dftu_store_ns_t* ns = nullptr;
    // Shared: the namespace holds the keys of every producer. Not durable, as
    // the trace is not: a machine crash can lose the last batches.
    if (dftu_store_ns(store, ARTIFACT_NAMESPACE, ARTIFACT_FORMAT,
                      DFTU_STORE_FOLD_NONE, 0, 1, &ns, &error_) != DFTU_OK)
      return false;
    ns_.reset(ns);
    dftu_store_snapshot_t* snapshot = nullptr;
    if (dftu_store_refresh(store, &error_) != DFTU_OK ||
        dftu_store_snapshot(store, &snapshot, &error_) != DFTU_OK)
      return false;
    snapshot_.reset(snapshot);
    // The store lists its files, then opens them, and leaves out one that a
    // pack deleted in between: its keys would read as missing.
    const DataFiles after = data_files(path);
    for (const std::string& name : before.names) {
      if (after.names.count(name) != 0) continue;
      problem_ = "its files were merged during the open";
      return false;
    }
    return true;
  }

  // found is whether the key is there, as of open().
  bool get(const std::string& key, std::string* value, bool* found) {
    value->clear();
    if (!append(key, value, found)) return false;
    if (!*found || value->empty() ||
        value->front() != static_cast<char>(ArtifactValue::PARTS))
      return true;
    const std::string head = std::move(*value);
    const size_t colon = head.find(':');
    char* end = nullptr;
    const uint64_t parts = std::strtoull(head.c_str() + 1, &end, 10);
    value->clear();
    *found =
        parts > 0 && colon != std::string::npos && end == head.c_str() + colon;
    for (uint64_t i = 0; *found && i < parts; ++i)
      if (!append(part_key(key, head.substr(colon + 1), i), value, found))
        return false;
    return true;
  }

  // Content under a sampled key goes in parts of this put's own, and the key
  // names them: two processes that put other content under one key at once
  // neither mix nor overwrite it. taken: the key keeps what it has.
  bool put(const std::string& key, const std::string& value, bool taken) {
    if (!taken && value.size() <= SAMPLE_FULL) return add(key, value);
    const std::string token = unique_token();
    uint64_t parts = 0;
    for (size_t at = 0; at < value.size(); at += ARTIFACT_PART_BYTES)
      if (!add(part_key(key, token, parts++),
               std::string_view(value).substr(at, ARTIFACT_PART_BYTES)))
        return false;
    return taken || add(key, static_cast<char>(ArtifactValue::PARTS) +
                                 std::to_string(parts) + ":" + token);
  }

  // Once true, every process sees all that was put.
  bool commit() {
    return write() && dftu_store_close(store_.get(), &error_) == DFTU_OK;
  }

  // Merges the small files batches leave: a lookup of a new key opens each.
  bool pack() {
    dftu_store_pack_options options;
    dftu_store_pack_options_init(&options);
    options.small_file_bytes = ARTIFACT_PACK_BYTES;
    // The store would keep a replaced file while any other is younger than
    // this, so for good under steady use. open() copes with the deletes.
    options.keep_seconds = 0;
    dftu_store_pack_report report;
    return dftu_store_pack(store_.get(), &options, &report, &error_) == DFTU_OK;
  }

  const char* error() const {
    return error_.message == nullptr ? problem_ : error_.message;
  }

 private:
  static constexpr dftu_store_scope ROOT = {DFTU_STORE_SCOPE_ROOT, nullptr, 0};

  static std::string part_key(const std::string& key, const std::string& token,
                              uint64_t part) {
    return key + "/" + token + "/" + std::to_string(part);
  }

  bool append(const std::string& key, std::string* value, bool* found) {
    dftu_store_value_t* got = nullptr;
    if (dftu_store_snapshot_get(snapshot_.get(), ns_.get(), &ROOT,
                                bytes_of(key), key.size(), &got,
                                &error_) != DFTU_OK)
      return false;
    const Handle<dftu_store_value_t> owned(got);
    *found = got != nullptr;
    if (*found) {
      const dftu_store_bytes bytes = dftu_store_value_bytes(got);
      value->append(reinterpret_cast<const char*>(bytes.data), bytes.size);
    }
    return true;
  }

  // The store refuses a commit over 1 GiB, so a commit holds one part at most.
  bool add(const std::string& key, std::string_view value) {
    if (batch_bytes_ + value.size() > ARTIFACT_PART_BYTES && !write())
      return false;
    batch_bytes_ += value.size();
    if (!batch_) {
      dftu_store_batch_t* batch = nullptr;
      if (dftu_store_batch(store_.get(), ns_.get(), &ROOT, 0, nullptr, 0,
                           &batch, &error_) != DFTU_OK)
        return false;
      batch_.reset(batch);
    }
    return dftu_store_batch_put(batch_.get(), bytes_of(key), key.size(),
                                bytes_of(value), value.size(),
                                &error_) == DFTU_OK;
  }

  // Hands the batch to the store's writer; close() shows it.
  bool write() {
    if (!batch_) return true;
    batch_bytes_ = 0;
    dftu_store_batch_t* batch = batch_.release();
    return dftu_store_batch_commit(&batch, 1, &error_) == DFTU_OK;
  }

  dftu_error error_ = DFTU_ERROR_INIT;
  const char* problem_ = "unknown error";
  Handle<dftu_store_t> store_;
  Handle<dftu_store_ns_t> ns_;
  Handle<dftu_store_snapshot_t> snapshot_;
  Handle<dftu_store_batch_t> batch_;
  size_t batch_bytes_ = 0;
};

// Stores the values under path; false: some may not be stored. Writing a
// value again is safe, as what is there already is left out.
bool write_batch(const std::string& path,
                 const std::unordered_map<std::string, std::string>& values,
                 std::string* error) {
  NodeStore store;
  bool ok = store.open(path);
  for (auto entry = values.begin(); ok && entry != values.end(); ++entry) {
    const auto& [key, value] = *entry;
    std::string stored;
    bool found = false;
    ok = store.get(key, &stored, &found);
    if (ok && found && stored == value) continue;
    // The newest link wins: the file is what a reader will need to find.
    const bool taken = found && !is_link(value);
    if (ok && taken)
      MOIRAI_LOG_WARN("artifact %s: another process has other content",
                      key.c_str());
    ok = ok && store.put(key, value, taken);
  }
  if (!ok || !store.commit()) {
    *error = store.error();
    return false;
  }
  if (data_files(path).small > ARTIFACT_PACK_FILES && !store.pack())
    MOIRAI_LOG_WARN("artifact store %s: pack: %s", path.c_str(), store.error());
  return true;
}

// A merge deletes its files one by one: longer waits outlast a slow one.
void pause_before(int attempt) {
  std::this_thread::sleep_for(ARTIFACT_RETRY_STEP * attempt);
}

std::string hostname() {
  char host[256] = "host";
  ::gethostname(host, sizeof(host) - 1);
  return host;
}
}  // namespace

void ArtifactStore::after_fork() {
  const pid_t pid = ::getpid();
  if (pid == pid_) return;
  pid_ = pid;
  for (const auto& entry : batch_.values)
    batch_.known.erase(entry.first.substr(0, entry.first.find('/')));
  batch_.clear_values();
}

void ArtifactStore::add(const std::string& key, std::string value) {
  batch_.bytes += value.size();
  batch_.known.insert(key);
  batch_.values[is_link(value) ? link_key(key) : key] = std::move(value);
  if (batch_.bytes >= ARTIFACT_FLUSH_BYTES) flush();
}

void ArtifactStore::flush() {
  if (batch_.values.empty()) return;
  ::mkdir(root_.c_str(), 0700);
  const std::string path = root_ + "/" + hostname();
  std::string error;
  for (int attempt = 0; attempt < ARTIFACT_TRIES; ++attempt) {
    pause_before(attempt);
    if (!write_batch(path, batch_.values, &error)) continue;
    batch_.clear_values();
    return;
  }
  // What is not stored stays in the batch, for the next flush.
  MOIRAI_LOG_WARN("artifact store %s: %s", path.c_str(), error.c_str());
}

bool ArtifactStore::find(const std::string& key, std::string* value) {
  auto held = batch_.values.find(key);
  if (held != batch_.values.end()) {
    *value = held->second;
    return true;
  }
  // Content anywhere is better than a link, whose file may be gone.
  std::string link;
  held = batch_.values.find(link_key(key));
  if (held != batch_.values.end()) link = held->second;
  std::error_code ec;
  for (const auto& entry : std::filesystem::directory_iterator(root_, ec)) {
    if (!entry.is_directory(ec)) continue;
    // An attempt fails when another process merges the files meanwhile.
    for (int attempt = 0; attempt < ARTIFACT_TRIES; ++attempt) {
      pause_before(attempt);
      NodeStore store;
      bool found = false, linked = false;
      std::string stored_link;
      if (!store.open(entry.path().string()) ||
          !store.get(key, value, &found) ||
          (!found && !store.get(link_key(key), &stored_link, &linked)))
        continue;
      if (found) return true;
      if (linked && link.empty()) link = std::move(stored_link);
      break;
    }
  }
  *value = std::move(link);
  return !value->empty();
}

uint64_t ArtifactStore::key_for(uint64_t key, std::string_view content,
                                bool* stored) {
  *stored = false;
  // Other content under a key, which sampling allows, moves this one on.
  for (uint64_t attempt = 1; batch_.known.count(hex_of(key)) != 0; ++attempt) {
    std::string value, held;
    const bool readable =
        find(hex_of(key), &value) && value_content(value, &held);
    // Up to SAMPLE_FULL the key is of all the content, so it is the same.
    if (!readable && content.size() <= SAMPLE_FULL) break;
    if (readable && held == content) {
      *stored = !is_link(value);
      break;
    }
    key = next_key(key, attempt);
  }
  return key;
}

ArtifactStore::~ArtifactStore() {
  std::lock_guard<std::mutex> lock(mtx_);
  if (::getpid() == pid_) flush();
}

Artifact ArtifactStore::put(std::string_view content) {
  uint64_t key = key_of(content);
  if (!writable_)
    return artifact_of(key, content.size(), MOIRAI_ARTIFACT_TRANSIENT);
  std::lock_guard<std::mutex> lock(mtx_);
  after_fork();
  bool stored = false;
  key = key_for(key, content, &stored);
  if (!stored) {
    std::string value(1, static_cast<char>(ArtifactValue::CONTENT));
    value.append(content);
    add(hex_of(key), std::move(value));
  }
  return artifact_of(key, content.size(), MOIRAI_ARTIFACT_TRANSIENT);
}

Artifact ArtifactStore::put_file(const std::string& path, Lifetime lifetime) {
  if (lifetime == MOIRAI_ARTIFACT_TRANSIENT) {
    std::string bytes;
    if (!read_file(path, &bytes)) {
      MOIRAI_LOG_WARN("artifact: cannot read %s", path.c_str());
      return Artifact{};
    }
    return put(bytes);
  }
  uint64_t key = 0, size = 0;
  if (!key_of_file(path, &key, &size)) {
    MOIRAI_LOG_WARN("artifact: cannot read %s", path.c_str());
    return Artifact{};
  }
  if (writable_) {
    std::lock_guard<std::mutex> lock(mtx_);
    after_fork();
    std::string bytes;
    bool stored = false;
    const uint64_t sampled = key;
    // Read whole only for a key already taken, to compare.
    if (batch_.known.count(hex_of(key)) != 0 && read_file(path, &bytes))
      key = key_for(key, bytes, &stored);
    if (!stored) add(hex_of(key), link_value(path, sampled, size));
  }
  return artifact_of(key, size, MOIRAI_ARTIFACT_PERSISTENT);
}

bool ArtifactStore::read(const std::string& uri, std::string* content) {
  const std::string scheme = MOIRAI_ARTIFACT_SCHEME;
  if (uri.compare(0, scheme.size(), scheme) != 0) return false;
  const std::string key = uri.substr(scheme.size());
  std::lock_guard<std::mutex> lock(mtx_);
  after_fork();
  std::string value;
  return find(key, &value) && value_content(value, content);
}
#else
void ArtifactStore::after_fork() {}
void ArtifactStore::add(const std::string&, std::string) {}
void ArtifactStore::flush() {}
bool ArtifactStore::find(const std::string&, std::string*) { return false; }
ArtifactStore::~ArtifactStore() = default;

Artifact ArtifactStore::put(std::string_view content) {
  return artifact_of(key_of(content), content.size(),
                     MOIRAI_ARTIFACT_TRANSIENT);
}

Artifact ArtifactStore::put_file(const std::string& path, Lifetime lifetime) {
  uint64_t key = 0, size = 0;
  if (!key_of_file(path, &key, &size)) return Artifact{};
  return artifact_of(key, size, lifetime);
}

bool ArtifactStore::read(const std::string&, std::string*) { return false; }
#endif

ArtifactStore::ArtifactStore(std::string log_file, bool writable)
    : root_(root_of(log_file)), writable_(writable), pid_(::getpid()) {}

std::string artifact_uri(std::string_view content) {
  return MOIRAI_ARTIFACT_SCHEME + hex_of(key_of(content));
}

std::string ArtifactStore::root_of(const std::string& log_file) {
  return (log_file.empty() ? std::string(DEFAULT_LOG_PREFIX) : log_file) +
         ARTIFACTS_SUFFIX;
}
}  // namespace moirai
