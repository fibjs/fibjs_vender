// Copyright 2020 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#ifndef V8_HEAP_MARKING_WORKLIST_INL_H_
#define V8_HEAP_MARKING_WORKLIST_INL_H_

#include "src/heap/marking-worklist.h"
// Include the non-inl header before the rest of the headers.

#include <unordered_map>

#include "src/heap/base/worklist.h"
#include "src/heap/cppgc-js/cpp-marking-state-inl.h"
#include "src/heap/marking-entry-diag.h"
#include "src/objects/embedder-data-slot.h"
#include "src/objects/js-objects-inl.h"

namespace v8 {
namespace internal {

namespace {
// A tagged pointer whose low 32 bits are zero (or that points below the first
// page) can not be a live heap object, see DiagIsBadMarkingEntry().
V8_INLINE bool DiagIsBadWorklistEntry(Tagged<HeapObject> object) {
  return DiagIsBadMarkingEntry(object.address());
}
}  // namespace

void MarkingWorklists::Local::Push(Tagged<HeapObject> object) {
  if (V8_UNLIKELY(v8_flags.diag_bad_marking_entry) &&
      DiagIsBadWorklistEntry(object)) {
    ReportBadMarkingEntry("worklist-push", kNullAddress, kNullAddress,
                          object.ptr(), kNullAddress, V8_DIAG_RETURN_ADDRESS());
  }
  active_->Push(object);
}

bool MarkingWorklists::Local::Pop(Tagged<HeapObject>* object) {
  if (active_->Pop(object)) {
    if (V8_UNLIKELY(v8_flags.diag_bad_marking_entry)) {
      // Read the entry once into a local: the value that is tested must be the
      // value that is reported.
      Tagged<HeapObject> popped = *object;
      if (DiagIsBadWorklistEntry(popped)) {
        base::OS::PrintError(
            "[DIAG-BAD-ENTRY] pop-site: this=%p active=%p context=0x%"
            V8PRIxPTR " per_context=%d\n",
            this, active_, active_context_, is_per_context_mode_ ? 1 : 0);
        ::heap::base::internal::DumpWorklistSegmentForDiag(
            "worklist-pop", active_->diag_pop_segment(),
            active_->diag_pop_entries(), active_->diag_pop_capacity(),
            active_->diag_pop_size());
        ::heap::base::internal::PrintAddressMappingForDiag(
            "ret", reinterpret_cast<const void*>(V8_DIAG_RETURN_ADDRESS()));
        // The entry was in the worklist without going through Push (or the
        // segment's top advertised an entry that was never written).
        ReportBadMarkingEntry("worklist-pop", kNullAddress, kNullAddress,
                              popped.ptr(), kNullAddress,
                              V8_DIAG_RETURN_ADDRESS());
      }
    }
    return true;
  }
  if (!is_per_context_mode_) return false;
  // The active worklist is empty. Find any other non-empty worklist and
  // switch the active worklist to it.
  return PopContext(object);
}

void MarkingWorklists::Local::PushOnHold(Tagged<HeapObject> object) {
  if (V8_UNLIKELY(v8_flags.diag_bad_marking_entry) &&
      DiagIsBadWorklistEntry(object)) {
    ReportBadMarkingEntry("worklist-push-on-hold", kNullAddress, kNullAddress,
                          object.ptr(), kNullAddress, V8_DIAG_RETURN_ADDRESS());
  }
  on_hold_.Push(object);
}

bool MarkingWorklists::Local::PopOnHold(Tagged<HeapObject>* object) {
  return on_hold_.Pop(object);
}

Address MarkingWorklists::Local::SwitchToContext(Address context) {
  if (context == active_context_) return context;
  return SwitchToContextSlow(context);
}

void MarkingWorklists::Local::SwitchToContextImpl(
    Address context, MarkingWorklist::Local* worklist) {
  active_ = worklist;
  active_context_ = context;
}

void MarkingWorklists::Local::PublishCppHeapObjects() {
  if (!cpp_marking_state_) {
    return;
  }
  cpp_marking_state_->Publish();
}

}  // namespace internal
}  // namespace v8

#endif  // V8_HEAP_MARKING_WORKLIST_INL_H_
