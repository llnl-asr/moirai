#ifndef MOIRAI_CORE_ARTIFACT_ARTIFACT_STORE_H
#define MOIRAI_CORE_ARTIFACT_ARTIFACT_STORE_H
#include <moirai/core/common/datastructure.h>
#include <sys/types.h>

#include <memory>
#include <moirai/moirai.hpp>
#include <mutex>
#include <string>
#include <string_view>

namespace moirai {
/**
 * Large content next to a trace, so that provenance holds only its key.
 *
 * <log_file>.artifacts/<host>/ is a key-value store of dftracer-utils, one per
 * node as the trace is, for all its producers. A put waits in memory, and a
 * batch opens the store, compares with what is there, writes and closes it.
 * dftracer-utils orders the producers. Others see content from that batch on:
 * at ARTIFACT_FLUSH_BYTES and at finalize.
 *
 * A key is 16 hex digits, moirai's FNV-1a of the size and a constant-size
 * sample of the content (all of it, up to 64 KiB). Sampling lets different
 * content share a key, so a put that finds a key it stored compares: the same
 * content is a duplicate, other content takes the next key. Between processes
 * that is found out only when a batch arrives, after its key was handed out:
 * the store keeps both contents, and a read of the key gets one of them, whole.
 *
 * A transient artifact's content is in the store. A persistent one is a
 * link: the file's path, size, mtime and sampled key, so a read can tell that
 * the file has since changed. A read takes content over a link.
 */
class ArtifactStore {
 public:
  // writable false: the keys are computed, nothing is stored (tracing off, or
  // moirai built without dftracer-utils).
  ArtifactStore(std::string log_file, bool writable);
  ~ArtifactStore();

  Artifact put(std::string_view content);
  Artifact put_file(const std::string& path, Lifetime lifetime);
  bool read(const std::string& uri, std::string* content);

  static std::string root_of(const std::string& log_file);

 private:
  // A forked child starts with nothing of its parent's. A fork while another
  // thread is in this store or dftracer-utils' can leave the child waiting.
  void after_fork();
  void add(const std::string& key, std::string value);
  void flush();
  bool find(const std::string& key, std::string* value);
  // The key for content that samples to key. stored: its content is there.
  uint64_t key_for(uint64_t key, std::string_view content, bool* stored);

  std::mutex mtx_;
  std::string root_;
  bool writable_;
  pid_t pid_;
  ArtifactBatch batch_;
};
}  // namespace moirai
#endif  // MOIRAI_CORE_ARTIFACT_ARTIFACT_STORE_H
