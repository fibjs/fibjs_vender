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
// garbage (the observed value is compressed 1, i.e. the cage base itself).
constexpr Address kDiagBadMarkingEntryLimit = 0x1000;

// `where` names the collection point, `host` is the object being scanned (or
// written), `slot` the address inside it and `value` the decompressed
// (Tagged) value that was about to be marked. `cage_base` is the pointer
// compression base of the isolate.
void ReportBadMarkingEntry(const char* where, Address host, Address slot,
                           Address value, Address cage_base);

}  // namespace v8::internal

#endif  // V8_HEAP_MARKING_ENTRY_DIAG_H_
