// Copyright 2020 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "src/heap/base/worklist.h"

#if defined(V8_OS_LINUX)
#include <fcntl.h>
#include <unistd.h>
#endif

#include <atomic>
#include <cerrno>
#include <cinttypes>
#include <cstdio>
#include <cstdlib>
#include <deque>
#include <mutex>
#include <unordered_map>
#include <unordered_set>

#if defined(__linux__)
#include <sys/mman.h>
#endif

#include "src/base/platform/platform.h"

namespace heap::base {

// static
bool WorklistBase::predictable_order_ = false;

// static
void WorklistBase::EnforcePredictableOrder() { predictable_order_ = true; }

namespace internal {

namespace {
void PrintMappingFor(const char* tag, const void* addr);
}  // namespace

namespace audit {
bool g_worklist_audit_verbose = false;
}  // namespace audit

bool g_worklist_audit_enabled = [] {
  const char* value = ::getenv("FIBJS_WORKLIST_AUDIT");
  if (value == nullptr || value[0] == '\0' || value[0] == '0') return false;
  audit::g_worklist_audit_verbose = (value[0] == '2');
  return true;
}();

bool g_worklist_guard_enabled = [] {
  const char* value = ::getenv("FIBJS_WORKLIST_GUARD");
  return value != nullptr && value[0] != '\0' && value[0] != '0';
}();

// The fallback notice is expected once per process (a long-lived worklist
// segment created before the environment is read) and the suite asserts an
// empty stderr in its CLI help tests, so keep it opt-in. mmap/mprotect
// failures are different: they mean the guard is not protecting anything, so
// they are always reported.
static bool GuardVerbose() {
  static const bool verbose = [] {
    const char* value = ::getenv("FIBJS_WORKLIST_GUARD_VERBOSE");
    return value != nullptr && value[0] != '\0' && value[0] != '0';
  }();
  return verbose;
}

std::atomic<uint64_t> g_guard_maps{0};
std::atomic<uint64_t> g_guard_unmaps{0};
std::atomic<uint64_t> g_guard_mprotects{0};

char* GuardedSegmentMap() {
#if defined(__linux__)
  void* base = mmap(nullptr, 2 * kGuardedSegmentPageBytes,
                    PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  if (base == MAP_FAILED) {
    static int reported = 0;
    if (reported++ < 3) {
      v8::base::OS::PrintError("[WL-GUARD] mmap failed, errno=%d\n", errno);
    }
    return nullptr;
  }
  g_guard_maps.fetch_add(1, std::memory_order_relaxed);
  return static_cast<char*>(base);
#else
  return nullptr;
#endif
}

void GuardedSegmentUnmap(char* base) {
#if defined(__linux__)
  munmap(base, 2 * kGuardedSegmentPageBytes);
  g_guard_unmaps.fetch_add(1, std::memory_order_relaxed);
#else
  (void)base;
#endif
}

void GuardedSetEntriesReadOnly(void* entries, bool read_only) {
#if defined(__linux__)
  if ((reinterpret_cast<uintptr_t>(entries) & (kGuardedSegmentPageBytes - 1)) !=
      0) {
    static int reported = 0;
    if (GuardVerbose() && reported++ < 20) {
      v8::base::OS::PrintError(
          "[WL-GUARD] entries %p are not page aligned (fallback segment, "
          "maps=%" PRIu64 " mprotects=%" PRIu64 ")\n",
          entries, g_guard_maps.load(std::memory_order_relaxed),
          g_guard_mprotects.load(std::memory_order_relaxed));
    }
    return;
  }
  if (mprotect(entries, kGuardedSegmentPageBytes,
               read_only ? PROT_READ : (PROT_READ | PROT_WRITE)) != 0) {
    static int reported = 0;
    if (reported++ < 3) {
      v8::base::OS::PrintError("[WL-GUARD] mprotect(%p, %d) failed, errno=%d\n",
                               entries, read_only ? 1 : 0, errno);
    }
    return;
  }
  g_guard_mprotects.fetch_add(1, std::memory_order_relaxed);
#else
  (void)entries;
  (void)read_only;
#endif
}

namespace {

struct LiveSegment {
  size_t capacity;
  size_t bytes;
};

struct AuditState {
  std::mutex mu;
  // Segments that were created and not yet deleted.
  std::unordered_map<const void*, LiveSegment> live;
  // Segments currently linked into a global worklist.
  std::unordered_set<const void*> published;
  // Recently deleted segments, kept as tombstones to detect use-after-free.
  std::unordered_set<const void*> dead;
  std::deque<const void*> dead_order;
  // Number of printed reports per anomaly kind; keeps logs readable.
  std::unordered_map<const char*, uint64_t> printed;
  size_t live_bytes = 0;
  size_t max_capacity = 0;
  uint64_t creates = 0;
  uint64_t deletes = 0;
  uint64_t pushes = 0;
  uint64_t pops = 0;
  uint64_t list_pushes = 0;
  uint64_t list_pops = 0;
  uint64_t anomalies = 0;
};

AuditState& State() {
  static AuditState* state = new AuditState();
  return *state;
}

constexpr size_t kMaxTombstones = 8192;

void PrintAnomaly(const char* what, const void* segment, size_t capacity,
                  size_t index, uint64_t word, const void* ret) {
  AuditState& s = State();
  uint64_t& printed = s.printed[what];
  if (printed >= 20) return;
  ++printed;
  v8::base::OS::PrintError(
      "[WL-AUDIT] %s seg=%p cap=%zu idx=%zu word=0x%016" PRIx64 "\n", what,
      segment, capacity, index, word);
  PrintMappingFor("ret", ret);
}

void PrintSummary() {
  AuditState& s = State();
  v8::base::OS::PrintError(
      "[WL-AUDIT] summary: live=%zu live_bytes=%zu max_cap=%zu published=%zu "
      "creates=%" PRIu64 " deletes=%" PRIu64 " pushes=%" PRIu64
      " pops=%" PRIu64 " list_push=%" PRIu64 " list_pop=%" PRIu64
      " anomalies=%" PRIu64 "\n",
      s.live.size(), s.live_bytes, s.max_capacity, s.published.size(),
      s.creates, s.deletes, s.pushes, s.pops, s.list_pushes, s.list_pops,
      s.anomalies);
}

// Sampling interval for the (locked) liveness checks on the hot push/pop path.
// Every operation still gets the lock-free index and canary checks; the
// registry lookup is what needs the mutex, and a global mutex inside the GC
// serializes the markers badly (a 39M-push addons run went from ~1s to ~15s
// with a lock every 64 operations, and the CI suite from minutes to 90s in a
// single test). Locking every 1024th operation keeps the audit affordable.
constexpr uint64_t kHotSampleInterval = 1024;
std::atomic<uint64_t> g_hot_ops{0};

// Prints the counters once at normal process exit, so an ordinary local run
// always leaves a worklist audit trail even when nothing goes wrong.
struct AuditAtExit {
  AuditAtExit() {
    if (g_worklist_audit_enabled) std::atexit([] { PrintSummary(); });
  }
} g_audit_at_exit;

// Same for the guard pages: shows that segments really are mapped per segment
// and that protection is applied (a large fallback count means mmap ran out).
struct GuardAtExit {
  GuardAtExit() {
    if (g_worklist_guard_enabled && GuardVerbose()) {
      std::atexit([] {
        v8::base::OS::PrintError(
            "[WL-GUARD] maps=%" PRIu64 " unmaps=%" PRIu64 " mprotects=%" PRIu64
            "\n",
            g_guard_maps.load(std::memory_order_relaxed),
            g_guard_unmaps.load(std::memory_order_relaxed),
            g_guard_mprotects.load(std::memory_order_relaxed));
      });
    }
  }
} g_guard_at_exit;

// A word that can not be a tagged heap pointer: it points below the first page,
// its untagged address is 4 GiB aligned (the crash values 0x188d00000001 /
// 0x326c00000001), or it is a uniform byte pattern such as the fill value of a
// freed allocation (glibc MALLOC_PERTURB_ or a poison pattern).
bool BadWord(uint64_t word) {
  if (word == 0) return false;
  if (word < 0x1000 || (word & 0xFFFFFFFFull) == 0) return true;
  const uint64_t repeated =
      (word & 0xffull) * 0x0101010101010101ull;
  return word == repeated;
}

void Tombstone(const void* segment) {
  AuditState& s = State();
  s.dead.insert(segment);
  s.dead_order.push_back(segment);
  while (s.dead_order.size() > kMaxTombstones) {
    s.dead.erase(s.dead_order.front());
    s.dead_order.pop_front();
  }
}

}  // namespace

namespace audit {

void OnCreate(const void* segment, size_t capacity, size_t entries_bytes,
              const void* ret) {
  AuditState& s = State();
  std::lock_guard<std::mutex> lock(s.mu);
  s.creates++;
  s.live_bytes += entries_bytes;
  if (capacity > s.max_capacity) s.max_capacity = capacity;
  // The allocator may hand out a previously freed address again; that is not a
  // use-after-free, so the tombstone has to go.
  s.dead.erase(segment);
  if (!s.live.emplace(segment, LiveSegment{capacity, entries_bytes}).second) {
    s.anomalies++;
    PrintAnomaly("create-duplicate", segment, capacity, 0, 0, ret);
  }
  if (g_worklist_audit_verbose) {
    v8::base::OS::PrintError("[WL-AUDIT] create seg=%p cap=%zu bytes=%zu\n",
                             segment, capacity, entries_bytes);
  }
  // Create/delete/publish/steal are rare compared to push/pop, so the periodic
  // coverage summary is driven from here (a crash keeps the earlier lines).
  if ((s.creates & 0xFFFF) == 0) PrintSummary();
}

void OnDelete(const void* segment, const char* site, const void* ret) {
  AuditState& s = State();
  std::lock_guard<std::mutex> lock(s.mu);
  s.deletes++;
  auto it = s.live.find(segment);
  if (it == s.live.end()) {
    s.anomalies++;
    v8::base::OS::PrintError("[WL-AUDIT] delete-site=%s\n", site);
    PrintAnomaly("delete-unknown", segment, 0, 0, 0, ret);
    Tombstone(segment);
    return;
  }
  if (s.published.count(segment) != 0) {
    s.anomalies++;
    v8::base::OS::PrintError("[WL-AUDIT] delete-site=%s\n", site);
    PrintAnomaly("delete-published", segment, it->second.capacity, 0, 0, ret);
    s.published.erase(segment);
  }
  s.live_bytes -= it->second.bytes;
  s.live.erase(it);
  Tombstone(segment);
  if (g_worklist_audit_verbose) {
    v8::base::OS::PrintError("[WL-AUDIT] delete seg=%p site=%s\n", segment, site);
  }
}

void OnPush(const void* segment, const void* entry_addr, size_t index,
            size_t capacity, const void* ret) {
  AuditState& s = State();
  if (index >= capacity) {
    std::lock_guard<std::mutex> lock(s.mu);
    s.anomalies++;
    PrintAnomaly("push-index-oob", segment, capacity, index, 0, ret);
    return;
  }
  // The slot is supposed to hold the free-slot canary until this push writes
  // it. Anything else means either a wild write or a second writer for the same
  // segment (double publish).
  const uint64_t word =
      entry_addr == nullptr
          ? 0
          : *reinterpret_cast<volatile const uint64_t*>(entry_addr);
  if (word != 0xA5A5A5A5A5A5A5A5ull) {
    std::lock_guard<std::mutex> lock(s.mu);
    s.anomalies++;
    PrintAnomaly("push-slot-clobbered", segment, capacity, index, word, ret);
    PrintSummary();
    return;
  }
  // Sampling keeps the auditor affordable for full-suite runs; index and canary
  // checks above are unconditional and cheap.
  static thread_local uint32_t sampled = 0;
  if ((++sampled & (kHotSampleInterval - 1)) != 0) return;
  g_hot_ops.fetch_add(kHotSampleInterval, std::memory_order_relaxed);
  std::lock_guard<std::mutex> lock(s.mu);
  s.pushes += kHotSampleInterval;
  if (s.dead.count(segment) != 0) {
    s.anomalies++;
    PrintAnomaly("push-after-free", segment, capacity, index, word, ret);
  } else if (s.live.count(segment) == 0) {
    s.anomalies++;
    PrintAnomaly("push-unknown", segment, capacity, index, word, ret);
  }
}

void OnPop(const void* segment, const void* entry_addr, size_t index,
           size_t capacity, const void* ret) {
  AuditState& s = State();
  const uint64_t word =
      entry_addr == nullptr
          ? 0
          : *reinterpret_cast<volatile const uint64_t*>(entry_addr);
  const bool canary = (word == 0xA5A5A5A5A5A5A5A5ull);
  if (index == 0 || index > capacity || canary || BadWord(word)) {
    std::lock_guard<std::mutex> lock(s.mu);
    s.anomalies++;
    if (index == 0) {
      PrintAnomaly("pop-empty", segment, capacity, index, word, ret);
    } else if (index > capacity) {
      PrintAnomaly("pop-index-oob", segment, capacity, index, word, ret);
    } else if (canary) {
      // The slot was never written but the index claims it was.
      PrintAnomaly("pop-canary", segment, capacity, index, word, ret);
    } else {
      PrintAnomaly("pop-bad-word", segment, capacity, index, word, ret);
    }
    PrintSummary();
    return;
  }
  static thread_local uint32_t sampled = 0;
  if ((++sampled & (kHotSampleInterval - 1)) != 0) return;
  g_hot_ops.fetch_add(kHotSampleInterval, std::memory_order_relaxed);
  std::lock_guard<std::mutex> lock(s.mu);
  s.pops += kHotSampleInterval;
  if (s.dead.count(segment) != 0) {
    s.anomalies++;
    PrintAnomaly("pop-after-free", segment, capacity, index, word, ret);
  } else if (s.live.count(segment) == 0) {
    s.anomalies++;
    PrintAnomaly("pop-unknown", segment, capacity, index, word, ret);
  }
}

void OnListPush(const void* segment, const void* ret) {
  AuditState& s = State();
  std::lock_guard<std::mutex> lock(s.mu);
  s.list_pushes++;
  if (s.published.count(segment) != 0) {
    s.anomalies++;
    auto it = s.live.find(segment);
    PrintAnomaly("publish-twice", segment,
                 it == s.live.end() ? 0 : it->second.capacity, 0, 0, ret);
  } else if (s.live.count(segment) == 0) {
    s.anomalies++;
    PrintAnomaly("publish-unknown", segment, 0, 0, 0, ret);
  }
  s.published.insert(segment);
  if (g_worklist_audit_verbose) {
    v8::base::OS::PrintError("[WL-AUDIT] publish seg=%p\n", segment);
  }
}

void OnListPop(const void* segment, const void* ret) {
  AuditState& s = State();
  std::lock_guard<std::mutex> lock(s.mu);
  s.list_pops++;
  if (s.published.erase(segment) == 0) {
    s.anomalies++;
    auto it = s.live.find(segment);
    PrintAnomaly("steal-unpublished", segment,
                 it == s.live.end() ? 0 : it->second.capacity, 0, 0, ret);
  }
  if (g_worklist_audit_verbose) {
    v8::base::OS::PrintError("[WL-AUDIT] steal seg=%p\n", segment);
  }
}

}  // namespace audit

// static
SegmentBase* SegmentBase::GetSentinelSegmentAddress() {
  static SegmentBase sentinel_segment(0);
  return &sentinel_segment;
}

namespace {

// Prints the /proc/self/maps line that contains `addr` together with the
// corresponding file offset, so `addr2line` can be used against a locally
// rebuilt binary even when the CI binary itself is not available. Uses only raw
// syscalls: the heap is suspect at this point.
void PrintMappingFor(const char* tag, const void* addr) {
#if defined(V8_OS_LINUX)
  const uintptr_t target = reinterpret_cast<uintptr_t>(addr);
  int fd = open("/proc/self/maps", O_RDONLY);
  if (fd < 0) return;
  char buf[4096];
  char line[512];
  size_t line_len = 0;
  ssize_t n;
  while ((n = read(fd, buf, sizeof(buf))) > 0) {
    for (ssize_t i = 0; i < n; ++i) {
      const char c = buf[i];
      if (c != '\n' && line_len + 1 < sizeof(line)) {
        line[line_len++] = c;
        continue;
      }
      line[line_len] = '\0';
      unsigned long long start = 0;
      unsigned long long end = 0;
      unsigned long long offset = 0;
      if (sscanf(line, "%llx-%llx %*s %llx", &start, &end, &offset) == 3 &&
          target >= start && target < end) {
        v8::base::OS::PrintError(
            "[DIAG-WORKLIST] %s=%p file_off=0x%llx map=[%s]\n", tag, addr,
            static_cast<unsigned long long>(offset + (target - start)), line);
        close(fd);
        return;
      }
      line_len = 0;
    }
  }
  close(fd);
  v8::base::OS::PrintError("[DIAG-WORKLIST] %s=%p mapping=<not found>\n", tag,
                           addr);
#else
  v8::base::OS::PrintError("[DIAG-WORKLIST] %s=%p\n", tag, addr);
#endif
}

void DumpWord(const char* label, const void* addr) {
  if (addr == nullptr) {
    v8::base::OS::PrintError("[DIAG-WORKLIST] %s=<null>\n", label);
    return;
  }
  const uint64_t word = *reinterpret_cast<volatile const uint64_t*>(addr);
  v8::base::OS::PrintError("[DIAG-WORKLIST] %s@%p = 0x%016" PRIx64 "\n", label,
                           addr, word);
}

}  // namespace

void ReportWorklistCorruption(const char* where, const void* segment,
                              const void* entries, size_t capacity,
                              size_t index, const void* ret) {
  DumpWorklistSegmentForDiag(where, segment, entries, capacity, index);
  PrintAddressMappingForDiag("ret", ret);
  v8::base::OS::Abort();
}

void DumpWorklistSegmentForDiag(const char* where, const void* segment,
                                const void* entries, size_t capacity,
                                size_t index) {
  v8::base::OS::PrintError(
      "[DIAG-WORKLIST] %s: segment=%p entries=%p capacity=%zu index=%zu\n",
      where, segment, entries, capacity, index);
  if (segment == nullptr) return;
  // The sentinel is a static SegmentBase with capacity 0; never a corruption.
  const uint16_t* header = static_cast<const uint16_t*>(segment);
  v8::base::OS::PrintError(
      "[DIAG-WORKLIST] header: capacity=%u index=%u next=0x%016" PRIx64 "\n",
      header[0], header[1],
      *reinterpret_cast<volatile const uint64_t*>(
          static_cast<const char*>(segment) + 8));
  if (entries == nullptr) return;
  // Dump the first and the last entries of the segment. Both are clamped to the
  // advertised capacity so the dump itself can not fault.
  const size_t words = capacity < 16 ? capacity : 16;
  const uint64_t* base = static_cast<const uint64_t*>(entries);
  for (size_t i = 0; i < words; ++i) DumpWord("entry", base + i);
  if (capacity > words + 8) {
    for (size_t i = capacity - 8; i < capacity; ++i) DumpWord("entry", base + i);
  }
  // Also dump the words just below the current index: a stale writer usually
  // leaves a recognisable pattern there.
  if (index > 0 && index <= capacity) {
    const size_t from = index > 8 ? index - 8 : 0;
    for (size_t i = from; i < index; ++i) DumpWord("live", base + i);
  }
}

void PrintAddressMappingForDiag(const char* tag, const void* addr) {
  PrintMappingFor(tag, addr);
}

}  // namespace internal
}  // namespace heap::base
