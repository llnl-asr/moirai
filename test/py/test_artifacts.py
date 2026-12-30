#!/usr/bin/env python3
"""moirai's artifact store through its Python adapter: content is kept next to
the trace, under a key the provenance holds. Transient content is stored;
persistent content is a link, checked when read. A forked child has
its own turn at the node's store, and many producers share it. MOIRAI_TEST_DATA is the
directory of the test's files; MOIRAI_LOG_FILE the trace prefix."""
import ctypes
import os
import shutil
import subprocess
import sys
import time
from concurrent.futures import ThreadPoolExecutor

import moirai

Lifetime = moirai.Lifetime
data = os.environ["MOIRAI_TEST_DATA"]
log_file = os.environ["MOIRAI_LOG_FILE"]


def expect(condition, what):
    if not condition:
        sys.exit(f"artifact test failed: {what}")


def fnv(data):
    h = 1469598103934665603
    for b in data:
        h = ((h ^ b) * 1099511628211) & 0xFFFFFFFFFFFFFFFF
    return h or 1


def uri_of(content):
    """The key of content of at most 64 KiB: all of it, after its size."""
    return (f"artifact://{fnv(len(content).to_bytes(8, 'little') + content):016x}")


expect(moirai.HAS_ARTIFACT_STORE, "built without the artifact store")
os.environ["MOIRAI_AGENT_REDACT"] = "hash"
moirai.initialize()

# moirai.agent's settings are moirai's own: dftracer does not see them.
getenv = ctypes.CDLL(None).getenv
getenv.restype = ctypes.c_char_p
expect(getenv(b"MOIRAI_AGENT_REDACT") == b"hash", "the setting is there")
expect(getenv(b"DFTRACER_AGENT_REDACT") is None, "passed through to dftracer")
expect(moirai.agent_configuration().redact == "hash", "the configuration")

# Transient: the content itself, also a large one, under its key.
for content in (b"", b"abc", os.urandom(1 << 16), b"prompt " * (1 << 20)):
    a = moirai.store_artifact(content)
    if len(content) <= 1 << 16:
        expect(a.uri == uri_of(content), f"address of {len(content)} bytes")
    expect(a.uri == moirai.artifact_uri(content), "the address, unstored")
    expect(a.size == len(content), "size")
    expect(a.lifetime == Lifetime.TRANSIENT, "lifetime")
    expect(moirai.read_artifact(a.uri) == content, "transient round trip")
text = moirai.store_artifact("naïve")
expect(moirai.read_artifact(text.uri).decode() == "naïve", "str is utf-8")

# Stored once: in the store it takes no more room the second time.
big = os.urandom(1 << 20)
first = moirai.store_artifact(big)
expect(moirai.store_artifact(big).uri == first.uri, "same content, same key")

# Sampling: past 64 KiB most bytes are not hashed, so two contents can share a
# key. Neither may be lost: the second gets the next key.
edited = bytearray(big)
edited[12345] ^= 0xff  # between samples
second = moirai.store_artifact(bytes(edited))
expect(moirai.artifact_uri(bytes(edited)) == first.uri, "a miss of the sample")
expect(second.uri != first.uri, "a colliding content keeps its own key")
expect(moirai.read_artifact(first.uri) == big, "the first content is intact")
expect(moirai.read_artifact(second.uri) == bytes(edited), "and so is the second")
expect(moirai.store_artifact(bytes(edited)).uri == second.uri,
       "the moved content is still found as a duplicate")

# A file, transient: copied in, so it survives the file.
scratch = os.path.join(data, "scratch.txt")
with open(scratch, "wb") as f:
    f.write(b"scratch output")
copied = moirai.store_artifact_file(scratch, Lifetime.TRANSIENT)
os.unlink(scratch)
expect(moirai.read_artifact(copied.uri) == b"scratch output",
       "a transient file outlives the file")

# A file, persistent: a link, which tells when the file is no longer it.
kept = os.path.join(data, "kept.txt")
with open(kept, "wb") as f:
    f.write(b"version 1")
linked = moirai.store_artifact_file(kept)
expect(linked.lifetime == Lifetime.PERSISTENT, "default is persistent")
expect(linked.uri == uri_of(b"version 1"), "link address")
expect(moirai.read_artifact(linked.uri) == b"version 1", "read through a link")
with open(kept, "wb") as f:
    f.write(b"version 2")
expect(moirai.read_artifact(linked.uri) is None, "a changed file is refused")

# Content stored after a link to it outlives the file, and before it too.
for order in ("link first", "content first"):
    both = os.path.join(data, "both.txt")
    with open(both, "wb") as f:
        f.write(order.encode())
    if order == "link first":
        moirai.store_artifact_file(both)
    a = moirai.store_artifact(order)
    moirai.store_artifact_file(both)
    os.unlink(both)
    expect(moirai.read_artifact(a.uri) == order.encode(), order)

# A file linked after other content under its sampled key: both can be read.
twin = os.path.join(data, "twin.bin")
ours = os.urandom(1 << 20)
theirs = ours[:12345] + bytes([ours[12345] ^ 0xff]) + ours[12346:]
with open(twin, "wb") as f:
    f.write(theirs)
content, link = moirai.store_artifact(ours), moirai.store_artifact_file(twin)
expect(moirai.artifact_uri(theirs) == content.uri != link.uri, "a taken key")
expect(moirai.read_artifact(content.uri) == ours, "content stays under a link")
expect(moirai.read_artifact(link.uri) == theirs, "a link under a moved key")

# Content past ARTIFACT_FLUSH_BYTES is in the store; a later link hides it not.
flushed = os.urandom(9 << 20)
with open(twin, "wb") as f:
    f.write(flushed)
content = moirai.store_artifact(flushed)
moirai.store_artifact_file(twin)
os.unlink(twin)
expect(moirai.read_artifact(content.uri) == flushed, "stored content, no file")

# A key whose value cannot be read just now is still taken: other content that
# samples to it must not be handed the same key.
node = os.path.join(log_file + ".artifacts", os.uname().nodename)
away = os.path.join(data, "away")
known = os.urandom(9 << 20)  # past ARTIFACT_FLUSH_BYTES: in the store at once
first = moirai.store_artifact(known)
os.rename(node, away)
second = moirai.store_artifact(
    known[:12345] + bytes([known[12345] ^ 0xff]) + known[12346:])
shutil.rmtree(node)
os.rename(away, node)
expect(second.uri != first.uri, "an unreadable key is not reused")
expect(moirai.read_artifact(first.uri) == known, "the key's own content")

# The same for a link whose file is gone.
with open(twin, "wb") as f:
    f.write(theirs[::-1])
gone = moirai.store_artifact_file(twin)
os.unlink(twin)
after = bytearray(theirs[::-1])
after[12345] ^= 0xff
expect(moirai.store_artifact(bytes(after)).uri != gone.uri, "a stale link's key")
expect(moirai.read_artifact(gone.uri) is None, "a stale link stays unread")

# A linked file too large to hash whole is also held to its mtime: an edit
# between the samples must not pass as the file.
only = os.urandom(1 << 20)  # not stored, only linked
large = os.path.join(data, "large.bin")
with open(large, "wb") as f:
    f.write(only)
link = moirai.store_artifact_file(large)
expect(moirai.read_artifact(link.uri) == only, "read through a large link")
time.sleep(0.05)  # past the clock tick the file system stamps files with
with open(large, "r+b") as f:
    f.seek(12345)
    f.write(b"\x00" if only[12345] else b"\x01")
expect(moirai.read_artifact(link.uri) is None, "an edit between samples")

expect(not moirai.store_artifact_file(os.path.join(data, "none")),
       "a missing file is no artifact")
expect(moirai.read_artifact("artifact://" + "0" * 15 + "1") is None,
       "unknown key")
expect(moirai.read_artifact("file:///etc/passwd") is None, "not an address")

# The key goes in the provenance, the content does not.
marker = "SECRET-CONTENT-NOT-IN-TRACE"
out = moirai.store_artifact(marker)
moirai.entity_type("tool.output", moirai.Role.INTERMEDIATE, "what a tool wrote")
with moirai.Activity("tool") as act:
    act.generates("tool.output", "call-1", moirai.Store.DATABASE, out.uri)

# A forked child opens the node's store itself, and the parent reads its content.
child_content = b"from the child"
pending = os.urandom(1 << 10)
moirai.store_artifact(pending)
pid = os.fork()  # moirai is idle: no thread is in the store
if pid == 0:
    same = moirai.store_artifact(pending).uri == uri_of(pending)
    code = 0 if moirai.store_artifact(child_content) and same else 1
    moirai.finalize()
    os._exit(code)
_, status = os.waitpid(pid, 0)
expect(status == 0, "the forked child")
expect(moirai.read_artifact(uri_of(child_content)) == child_content,
       "the parent reads the child's content")
own = moirai.store_artifact(b"parent after fork")
expect(moirai.read_artifact(own.uri) == b"parent after fork",
       "the parent's own store still works after the fork")

moirai.finalize()

# After the run, by trace prefix alone.
expect(moirai.read_artifact(own.uri, log_file) == b"parent after fork",
       "read by trace prefix after finalize")
expect(moirai.read_artifact(uri_of(child_content), log_file) == child_content,
       "the child's content after finalize")
def stores():
    """The stores of the nodes; the names with a dot are dftracer-utils' own."""
    return [d for d in os.listdir(log_file + ".artifacts") if d[0] != "."]


expect(stores() == [os.uname().nodename], f"one store per node: {stores()}")

# Many producers on a node, at once, each with its own content.
PRODUCER = """
import sys, moirai
moirai.initialize()
for i in range(20):
    moirai.store_artifact(f"producer {sys.argv[1]} item {i}" * 500)
moirai.finalize()
"""
producers = [subprocess.Popen([sys.executable, "-c", PRODUCER, str(n)])
             for n in range(12)]
expect(all(p.wait() == 0 for p in producers), "a producer failed")
for n in range(12):
    for i in range(20):
        content = (f"producer {n} item {i}" * 500).encode()
        expect(moirai.read_artifact(moirai.artifact_uri(content), log_file)
               == content, f"content of producer {n}")
expect(stores() == [os.uname().nodename], f"still one store: {stores()}")

# Processes with different content under one sampled key, at once: a read gets
# one of them, whole, and a key the store has keeps its content.
COLLIDER = """
import sys, moirai
moirai.initialize()
content = bytearray(1 << 20)
content[12345] = int(sys.argv[1])
moirai.store_artifact(bytes(content))
moirai.finalize()
"""
zeros = moirai.artifact_uri(bytes(1 << 20))
kept_first = None
for _ in range(5):
    colliders = [subprocess.Popen([sys.executable, "-c", COLLIDER, str(n)])
                 for n in range(1, 5)]
    expect(all(p.wait() == 0 for p in colliders), "a collider failed")
    now = moirai.read_artifact(zeros, log_file)
    expected = [bytes(12345) + bytes([n]) + bytes((1 << 20) - 12346)
                for n in range(1, 5)]
    expect(now in expected, "a collision")
    kept_first = kept_first or now
    expect(now == kept_first, "a key keeps the first content")

# One process stores content and another then links to a file with it: the
# content outlives the file, whichever batch came last.
LINKER = """
import sys, moirai
moirai.initialize()
moirai.store_artifact_file(sys.argv[1])
moirai.finalize()
"""
with open(twin, "wb") as f:
    f.write(b"hook 0")
expect(subprocess.run([sys.executable, "-c", LINKER, twin]).returncode == 0,
       "a linker failed")
twin_uri = moirai.artifact_uri(b"hook 0")
expect(moirai.read_artifact(twin_uri, log_file) == b"hook 0", "through a link")

# Many short producers, as an agent's hooks are: each leaves a file, and the
# store merges them while others write and read.
HOOK = """
import os, sys, moirai
moirai.initialize()
uri = moirai.store_artifact(f"hook {sys.argv[1]}").uri
moirai.finalize()
sys.exit(moirai.read_artifact(uri, os.environ["MOIRAI_LOG_FILE"]) is None)
"""


def hook(n):
    done = subprocess.run([sys.executable, "-c", HOOK, str(n)], check=False,
                          capture_output=True)
    return done.returncode == 0 and b"I/O backend" not in done.stderr


with ThreadPoolExecutor(12) as pool:
    expect(all(pool.map(hook, range(100))), "a hook failed or logged")
for n in range(100):
    content = f"hook {n}".encode()
    expect(moirai.read_artifact(moirai.artifact_uri(content), log_file)
           == content, f"content of hook {n}")
files = os.listdir(os.path.join(log_file + ".artifacts", os.uname().nodename))
expect(len(files) < 90, f"the store merges its files: {len(files)}")

os.unlink(twin)
expect(moirai.read_artifact(twin_uri, log_file) == b"hook 0",
       "content beside a link to a file that is gone")
