// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#ifndef V8_HEAP_MARKING_ENTRY_DIAG_H_
#define V8_HEAP_MARKING_ENTRY_DIAG_H_

#include "src/common/globals.h"

// fibjs-local diagnostic (temporary): the x64 addons crash showed a marking
// worklist entry that decompresses to the cage base (compressed value 1), so
// ConcurrentMarking::RunMajor faulted while loading its map. This helper
// reports the object and slot that produced such a value and aborts, which is
// far more useful than the SIGSEGV. Guarded by --diag-bad-marking-entry.
namespace v8::internal {

// Addresses below this offset in the pointer compression cage are never used by
// live objects: the first page is reserved, so a "heap object" there is
// garbage. This build has pointer compression disabled, so the observed values
// (cage-like bases) are caught by the 4 GiB alignment test below instead.
constexpr Address kDiagBadMarkingEntryLimit = 0x1000;

// Both crash reports carried a value whose low 32 bits are zero (0x326c00000000
// and 0x249000000000, plus the heap object tag). No live heap object is 4 GiB
// aligned: V8 pages are 256 KiB aligned and the first object of a page sits
// behind the page header, so such a value can not be dereferenced as an object.
V8_INLINE bool DiagIsBadMarkingEntry(Address address) {
  return address < kDiagBadMarkingEntryLimit ||
         (address & 0xFFFFFFFFull) == 0;
}

// `where` names the collection point, `host` is the object being scanned (or
// written), `slot` the address inside it and `value` the decompressed
// (Tagged) value that was about to be marked. `cage_base` is the pointer
// compression base of the isolate (0 when unknown) and `ret` the return
// address of the code that pushed the entry (0 when unknown).
void ReportBadMarkingEntry(const char* where, Address host, Address slot,
                           Address value, Address cage_base, Address ret);

// Return address of the caller of the enclosing function. Both crash reports so
// far happen in code that is inlined into a few callers, so the address only
// narrows the producer down; the value itself is printed as well.
#if defined(__clang__) || defined(__GNUC__)
#define V8_DIAG_RETURN_ADDRESS() \
  reinterpret_cast<v8::internal::Address>(__builtin_return_address(0))
#else
#define V8_DIAG_RETURN_ADDRESS() v8::internal::kNullAddress
#endif

}  // namespace v8::internal

#endif  // V8_HEAP_MARKING_ENTRY_DIAG_H_
