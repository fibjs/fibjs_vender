// Copyright 2020 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "src/heap/base/worklist.h"

#if defined(V8_OS_LINUX)
#include <fcntl.h>
#include <unistd.h>
#endif

#include <cinttypes>
#include <cstdio>

#include "src/base/platform/platform.h"

namespace heap::base {

// static
bool WorklistBase::predictable_order_ = false;

// static
void WorklistBase::EnforcePredictableOrder() { predictable_order_ = true; }

namespace internal {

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
