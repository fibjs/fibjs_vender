// Copyright 2020 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#ifndef V8_HEAP_BASE_WORKLIST_H_
#define V8_HEAP_BASE_WORKLIST_H_

#include <cstddef>
#include <cstring>
#include <utility>

#include "src/base/logging.h"
#include "src/base/macros.h"
#include "src/base/platform/memory.h"
#include "src/base/platform/mutex.h"

namespace heap::base {
namespace internal {

class V8_EXPORT_PRIVATE SegmentBase {
 public:
  static SegmentBase* GetSentinelSegmentAddress();

  explicit constexpr SegmentBase(uint16_t capacity) : capacity_(capacity) {}

  size_t Size() const { return index_; }
  size_t Capacity() const { return capacity_; }
  bool IsEmpty() const { return index_ == 0; }
  bool IsFull() const { return index_ == capacity_; }
  void Clear() { index_ = 0; }

 protected:
  const uint16_t capacity_;
  uint16_t index_ = 0;
};

// fibjs-local diagnostic (temporary): the x64 addons crash pops entries that can
// not be heap objects and reads weak slots from unmapped pages. Both point at a
// segment whose `index_`/`capacity_` no longer holds: a pop on an empty segment
// reads `entry(0xFFFF)`, ~512 KiB past the segment, and returns garbage
// (observed: 0x188d00000001). Release builds compile the DCHECKs out, so such a
// transition escapes silently. Report and abort at the first invalid one. `ret`
// is resolved to a file offset through /proc/self/maps, so the call site can be
// symbolized without the exact CI binary.
void ReportWorklistCorruption(const char* where, const void* segment,
                              const void* entries, size_t capacity,
                              size_t index, const void* ret);

// Same as above but prints only; used by callers that own the abort decision.
void DumpWorklistSegmentForDiag(const char* where, const void* segment,
                                const void* entries, size_t capacity,
                                size_t index);

// Prints the /proc/self/maps line of `addr` plus its file offset.
void PrintAddressMappingForDiag(const char* tag, const void* addr);

// Guard-page helpers, defined in worklist.cc so that <sys/mman.h> does not leak
// into every translation unit (its MAP_TYPE macro clashes with an instance type).
constexpr size_t kGuardedSegmentPageBytes = 4096;
char* GuardedSegmentMap();
void GuardedSegmentUnmap(char* base);
void GuardedSetEntriesReadOnly(void* entries, bool read_only);

#if defined(__clang__) || defined(__GNUC__)
#define HEAP_BASE_DIAG_RETURN_ADDRESS() (__builtin_return_address(0))
#else
#define HEAP_BASE_DIAG_RETURN_ADDRESS() (nullptr)
#endif

// fibjs-local auditor (temporary): enabled by FIBJS_WORKLIST_AUDIT at startup.
// While enabled, every segment creation/deletion/publication and every push/pop
// is checked against a registry of live segments, and anomalies are printed
// immediately *without* aborting. That turns "rare crash" into "visible
// invariant violation on a normal local run".
//   FIBJS_WORKLIST_AUDIT=1  anomalies + periodic counters
//   FIBJS_WORKLIST_AUDIT=2  also every publish/steal/delete event
namespace audit {

extern V8_EXPORT_PRIVATE bool g_worklist_audit_verbose;

V8_EXPORT_PRIVATE void OnCreate(const void* segment, size_t capacity,
                                size_t entries_bytes, const void* ret);
V8_EXPORT_PRIVATE void OnDelete(const void* segment, const char* site,
                                const void* ret);
V8_EXPORT_PRIVATE void OnPush(const void* segment, const void* entry_addr,
                              size_t index, size_t capacity,
                              const void* ret);
V8_EXPORT_PRIVATE void OnPop(const void* segment, const void* entry_addr,
                             size_t index, size_t capacity, const void* ret);
V8_EXPORT_PRIVATE void OnListPush(const void* segment, const void* ret);
V8_EXPORT_PRIVATE void OnListPop(const void* segment, const void* ret);

}  // namespace audit

// Read once at process start; false in a normal build.
V8_EXPORT_PRIVATE extern bool g_worklist_audit_enabled;

// fibjs-local diagnostic (temporary): enabled by FIBJS_WORKLIST_GUARD. Segments
// get their entry array on its own page, and the page is made read-only as
// soon as the segment is published (after that it is only popped, which only
// writes the index in the header page). A foreign write into a published
// segment therefore faults inside the writer, which is the only way to learn
// who overwrites an entry: the x64 CI crash showed a valid entry replaced by
// 0x00001a1d00000001 - a 4-byte write of 1 (a lock/flag store) into the last
// slot of a published segment.
V8_EXPORT_PRIVATE extern bool g_worklist_guard_enabled;

}  // namespace internal

class V8_EXPORT_PRIVATE WorklistBase final {
 public:
  // Enforces predictable order of push/pop sequences in single-threaded mode.
  static void EnforcePredictableOrder();
  static bool PredictableOrder() { return predictable_order_; }

 private:
  static bool predictable_order_;
};

// A global worklist based on segments which allows for a thread-local
// producer/consumer pattern with global work stealing.
//
// - Entries in the worklist are of type `EntryType`.
// - Segments have a capacity of at least `MinSegmentSize` but possibly more.
//
// All methods on the worklist itself are safe for concurrent usage but only
// consider published segments. Unpublished work in views using `Local` is not
// visible.
template <typename EntryType, uint16_t MinSegmentSize>
class Worklist final {
 public:
  // A thread-local view on the worklist. Any work that is not published from
  // the local view is not visible to the global worklist.
  class Local;
  class Segment;

  static constexpr int kMinSegmentSize = MinSegmentSize;

  Worklist() = default;
  ~Worklist() { CHECK(IsEmpty()); }

  Worklist(const Worklist&) = delete;
  Worklist& operator=(const Worklist&) = delete;

  // Returns true if the global worklist is empty and false otherwise. May be
  // read concurrently for an approximation.
  bool IsEmpty() const;
  // Returns the number of segments in the global worklist. May be read
  // concurrently for an approximation.
  size_t Size() const;

  // Moves the segments from `other` into this worklist, leaving behind `other`
  // as empty.
  void Merge(Worklist<EntryType, MinSegmentSize>& other);

  // Removes all segments from the worklist.
  void Clear();

  // Invokes `callback` on each item. Callback is of type `bool(EntryType&)` and
  // should return true if the entry should be kept and false if the entry
  // should be removed.
  template <typename Callback>
  void Update(Callback callback);

  // Invokes `callback` on each item. Callback is of type `void(EntryType&)`.
  template <typename Callback>
  void Iterate(Callback callback) const;

 private:
  void Push(Segment* segment);
  bool Pop(Segment** segment);

  mutable v8::base::Mutex lock_;
  Segment* top_ = nullptr;
  std::atomic<size_t> size_{0};
};

template <typename EntryType, uint16_t MinSegmentSize>
void Worklist<EntryType, MinSegmentSize>::Push(Segment* segment) {
  DCHECK(!segment->IsEmpty());
  v8::base::MutexGuard guard(&lock_);
  segment->set_next(top_);
  top_ = segment;
  size_.fetch_add(1, std::memory_order_relaxed);
  // Published segments are only popped afterwards, so the entries can be made
  // read-only: any other writer faults instead of corrupting a slot.
  Segment::SetEntriesReadOnly(segment, true);
}

template <typename EntryType, uint16_t MinSegmentSize>
bool Worklist<EntryType, MinSegmentSize>::Pop(Segment** segment) {
  v8::base::MutexGuard guard(&lock_);
  if (top_ == nullptr) return false;
  DCHECK_LT(0U, size_);
  size_.fetch_sub(1, std::memory_order_relaxed);
  *segment = top_;
  top_ = top_->next();
  return true;
}

template <typename EntryType, uint16_t MinSegmentSize>
bool Worklist<EntryType, MinSegmentSize>::IsEmpty() const {
  return Size() == 0;
}

template <typename EntryType, uint16_t MinSegmentSize>
size_t Worklist<EntryType, MinSegmentSize>::Size() const {
  // It is safe to read |size_| without a lock since this variable is
  // atomic, keeping in mind that threads may not immediately see the new
  // value when it is updated.
  return size_.load(std::memory_order_relaxed);
}

template <typename EntryType, uint16_t MinSegmentSize>
void Worklist<EntryType, MinSegmentSize>::Clear() {
  v8::base::MutexGuard guard(&lock_);
  size_.store(0, std::memory_order_relaxed);
  Segment* current = top_;
  while (current != nullptr) {
    Segment* tmp = current;
    current = current->next();
    if (V8_UNLIKELY(internal::g_worklist_audit_enabled)) {
      internal::audit::OnListPop(tmp, HEAP_BASE_DIAG_RETURN_ADDRESS());
    }
    Segment::Delete(tmp, "clear");
  }
  top_ = nullptr;
}

template <typename EntryType, uint16_t MinSegmentSize>
template <typename Callback>
void Worklist<EntryType, MinSegmentSize>::Update(Callback callback) {
  v8::base::MutexGuard guard(&lock_);
  Segment* prev = nullptr;
  Segment* current = top_;
  size_t num_deleted = 0;
  while (current != nullptr) {
    current->Update(callback);
    if (current->IsEmpty()) {
      DCHECK_LT(0U, size_);
      ++num_deleted;
      if (prev == nullptr) {
        top_ = current->next();
      } else {
        prev->set_next(current->next());
      }
      Segment* tmp = current;
      current = current->next();
      if (V8_UNLIKELY(internal::g_worklist_audit_enabled)) {
        internal::audit::OnListPop(tmp, HEAP_BASE_DIAG_RETURN_ADDRESS());
      }
      Segment::Delete(tmp, "update");
    } else {
      prev = current;
      current = current->next();
    }
  }
  size_.fetch_sub(num_deleted, std::memory_order_relaxed);
}

template <typename EntryType, uint16_t MinSegmentSize>
template <typename Callback>
void Worklist<EntryType, MinSegmentSize>::Iterate(Callback callback) const {
  v8::base::MutexGuard guard(&lock_);
  for (Segment* current = top_; current != nullptr; current = current->next()) {
    current->Iterate(callback);
  }
}

template <typename EntryType, uint16_t MinSegmentSize>
void Worklist<EntryType, MinSegmentSize>::Merge(
    Worklist<EntryType, MinSegmentSize>& other) {
  Segment* other_top;
  size_t other_size;
  {
    v8::base::MutexGuard guard(&other.lock_);
    if (!other.top_) return;

    other_top = std::exchange(other.top_, nullptr);
    other_size = other.size_.exchange(0, std::memory_order_relaxed);
  }

  // It's safe to iterate through these segments because the top was
  // extracted from `other`.
  Segment* end = other_top;
  while (end->next()) end = end->next();

  {
    v8::base::MutexGuard guard(&lock_);
    size_.fetch_add(other_size, std::memory_order_relaxed);
    end->set_next(top_);
    top_ = other_top;
  }
}

template <typename EntryType, uint16_t MinSegmentSize>
class Worklist<EntryType, MinSegmentSize>::Segment final
    : public internal::SegmentBase {
 public:
  static Segment* Create(uint16_t min_segment_size) {
    if (V8_UNLIKELY(internal::g_worklist_guard_enabled)) {
      Segment* guarded = CreateGuarded();
      if (guarded != nullptr) return guarded;
    }
    const auto wanted_bytes = MallocSizeForCapacity(min_segment_size);
    v8::base::AllocationResult<char*> result;
    if (WorklistBase::PredictableOrder()) {
      result.ptr = static_cast<char*>(v8::base::Malloc(wanted_bytes));
      result.count = wanted_bytes;
    } else {
      result = v8::base::AllocateAtLeast<char>(wanted_bytes);
    }
    if (!result.ptr) {
      v8::base::FatalOOM(v8::base::OOMType::kProcess,
                         "Worklist::Segment::Create");
    }
    Segment* segment = new (result.ptr)
        Segment(CapacityForMallocSize(result.count * sizeof(char)));
    if (V8_UNLIKELY(internal::g_worklist_audit_enabled)) {
      // Poison the entry array: a slot that is not the canary when a push is
      // about to write it was clobbered by somebody else, and a pop that reads
      // the canary means the index no longer describes the written range.
      std::memset(static_cast<void*>(segment + 1), 0xA5,
                  sizeof(EntryType) * segment->Capacity());
      internal::audit::OnCreate(
          segment, segment->Capacity(),
          sizeof(Segment) + sizeof(EntryType) * segment->Capacity(),
          HEAP_BASE_DIAG_RETURN_ADDRESS());
    }
    return segment;
  }

  static void Delete(Segment* segment, const char* site = "unknown") {
    if (V8_UNLIKELY(internal::g_worklist_audit_enabled)) {
      internal::audit::OnDelete(segment, site, HEAP_BASE_DIAG_RETURN_ADDRESS());
    }
    if (V8_UNLIKELY(internal::g_worklist_guard_enabled)) {
      DeleteGuarded(segment);
      return;
    }
    v8::base::Free(segment);
  }

  // Make the entry page read-only (published) or writable again.
  static void SetEntriesReadOnly(Segment* segment, bool read_only) {
    if (V8_UNLIKELY(internal::g_worklist_guard_enabled)) {
      internal::GuardedSetEntriesReadOnly(
          reinterpret_cast<char*>(segment) + sizeof(Segment), read_only);
    }
  }

  V8_INLINE void Push(EntryType entry);
  V8_INLINE void Pop(EntryType* entry);

  template <typename Callback>
  void Update(Callback callback);
  template <typename Callback>
  void Iterate(Callback callback) const;

  Segment* next() const { return next_; }
  void set_next(Segment* segment) { next_ = segment; }
 private:
  static constexpr size_t kGuardBytes = internal::kGuardedSegmentPageBytes;
  static_assert(sizeof(SegmentBase) <= kGuardBytes,
                "segment header must fit in the guard page header area");

  static Segment* CreateGuarded() {
    static_assert(sizeof(Segment) <= kGuardBytes,
                  "segment header must fit before the entry page");
    char* base = internal::GuardedSegmentMap();
    if (base == nullptr) return nullptr;
    // Place the header so that the first entry starts on the next page.
    return new (base + kGuardBytes - sizeof(Segment))
        Segment(kGuardBytes / sizeof(EntryType));
  }

  static void DeleteGuarded(Segment* segment) {
    internal::GuardedSegmentUnmap(reinterpret_cast<char*>(segment) -
                                  (kGuardBytes - sizeof(Segment)));
  }

  static constexpr size_t MallocSizeForCapacity(size_t num_entries) {
    return sizeof(Segment) + sizeof(EntryType) * num_entries;
  }
  static constexpr size_t CapacityForMallocSize(size_t malloc_size) {
    return (malloc_size - sizeof(Segment)) / sizeof(EntryType);
  }

  constexpr explicit Segment(size_t capacity)
      : internal::SegmentBase(capacity) {}

  EntryType& entry(size_t index) {
    return reinterpret_cast<EntryType*>(this + 1)[index];
  }
  const EntryType& entry(size_t index) const {
    return reinterpret_cast<const EntryType*>(this + 1)[index];
  }

  Segment* next_ = nullptr;
};

template <typename EntryType, uint16_t MinSegmentSize>
void Worklist<EntryType, MinSegmentSize>::Segment::Push(EntryType e) {
  if (V8_UNLIKELY(internal::g_worklist_audit_enabled)) {
    internal::audit::OnPush(this, &entry(index_), index_, capacity_,
                            HEAP_BASE_DIAG_RETURN_ADDRESS());
  }
  if (V8_UNLIKELY(index_ >= capacity_)) {
    if (internal::g_worklist_audit_enabled) return;  // do not write out of bounds
    internal::ReportWorklistCorruption("seg-push-overflow", this,
                                       reinterpret_cast<void*>(this + 1),
                                       capacity_, index_,
                                       HEAP_BASE_DIAG_RETURN_ADDRESS());
  }
  entry(index_++) = e;
  // A full segment is never pushed into again (the next push publishes it and
  // continues in a new one), so protect it right away: the window between
  // filling a segment and publishing it can be long.
  if (V8_UNLIKELY(index_ == capacity_)) SetEntriesReadOnly(this, true);
}

template <typename EntryType, uint16_t MinSegmentSize>
void Worklist<EntryType, MinSegmentSize>::Segment::Pop(EntryType* e) {
  if (V8_UNLIKELY(internal::g_worklist_audit_enabled)) {
    internal::audit::OnPop(this, index_ > 0 ? &entry(index_ - 1) : nullptr,
                           index_, capacity_, HEAP_BASE_DIAG_RETURN_ADDRESS());
    if (index_ == 0 || index_ > capacity_) return;  // leave *e untouched
    --index_;
    *e = entry(index_);
    // Restore the free-slot canary. Slots at or above index_ must always hold
    // it, which is what makes "push wrote into a clobbered slot" reliable even
    // after a pop/push cycle reuses the same segment. A published segment's
    // entries are read-only in guard mode, so skip the store there.
    if (V8_LIKELY(!internal::g_worklist_guard_enabled)) {
      std::memset(static_cast<void*>(&entry(index_)), 0xA5, sizeof(EntryType));
    }
    return;
  }
  if (V8_UNLIKELY(index_ == 0 || index_ > capacity_)) {
    internal::ReportWorklistCorruption("seg-pop-invalid", this,
                                       reinterpret_cast<void*>(this + 1),
                                       capacity_, index_,
                                       HEAP_BASE_DIAG_RETURN_ADDRESS());
  }
  *e = entry(--index_);
}

template <typename EntryType, uint16_t MinSegmentSize>
template <typename Callback>
void Worklist<EntryType, MinSegmentSize>::Segment::Update(Callback callback) {
  SetEntriesReadOnly(this, false);
  size_t new_index = 0;
  for (size_t i = 0; i < index_; i++) {
    if (callback(entry(i), &entry(new_index))) {
      new_index++;
    }
  }
  if (V8_UNLIKELY(internal::g_worklist_audit_enabled)) {
    // Compaction leaves stale copies behind; restore the canary so the next
    // push into a free slot is not mistaken for a clobbered one.
    std::memset(static_cast<void*>(&entry(new_index)), 0xA5,
                sizeof(EntryType) * (index_ - new_index));
  }
  index_ = new_index;
  SetEntriesReadOnly(this, true);
}

template <typename EntryType, uint16_t MinSegmentSize>
template <typename Callback>
void Worklist<EntryType, MinSegmentSize>::Segment::Iterate(
    Callback callback) const {
  for (size_t i = 0; i < index_; i++) {
    callback(entry(i));
  }
}

// A thread-local on a given worklist.
template <typename EntryType, uint16_t MinSegmentSize>
class Worklist<EntryType, MinSegmentSize>::Local final {
 public:
  using ItemType = EntryType;

  explicit Local(Worklist<EntryType, MinSegmentSize>& worklist);
  ~Local();

  // Moving needs to specify whether the `worklist_` pointer is preserved or
  // not.
  Local(Local&& other) V8_NOEXCEPT : worklist_(other.worklist_) {
    std::swap(push_segment_, other.push_segment_);
    std::swap(pop_segment_, other.pop_segment_);
  }
  Local& operator=(Local&&) V8_NOEXCEPT = delete;

  // Having multiple copies of the same local view may be unsafe.
  Local(const Local&) = delete;
  Local& operator=(const Local& other) = delete;

  V8_INLINE void Push(EntryType entry);
  V8_INLINE bool Pop(EntryType* entry);

  bool IsLocalAndGlobalEmpty() const;
  bool IsLocalEmpty() const;
  bool IsGlobalEmpty() const;

  size_t PushSegmentSize() const { return push_segment_->Size(); }

  // fibjs-local diagnostic (temporary): read-only access to the pop segment so
  // crash reports can dump the memory that produced a bogus entry.
  const void* diag_pop_segment() const { return pop_segment_; }
  size_t diag_pop_size() const { return pop_segment_->Size(); }
  size_t diag_pop_capacity() const { return pop_segment_->Capacity(); }
  const void* diag_pop_entries() const {
    if (pop_segment_ == internal::SegmentBase::GetSentinelSegmentAddress()) {
      return nullptr;
    }
    return reinterpret_cast<const void*>(
        static_cast<const Segment*>(pop_segment_) + 1);
  }

  void Publish();

  void Merge(Worklist<EntryType, MinSegmentSize>::Local& other);

  void Clear();

 private:
  void PublishPushSegment();
  // fibjs-local diagnostic: refill a segment with the free-slot canary.
  void ResetSegmentForAudit(internal::SegmentBase* segment);
  void PublishPopSegment();
  bool StealPopSegment();

  Segment* NewSegment() const {
    // Bottleneck for filtering in crash dumps.
    return Segment::Create(MinSegmentSize);
  }
  void DeleteSegment(internal::SegmentBase* segment,
                     const char* site = "unknown") const {
    if (segment == internal::SegmentBase::GetSentinelSegmentAddress()) return;
    Segment::Delete(static_cast<Segment*>(segment), site);
  }

  inline Segment* push_segment() {
    DCHECK_NE(internal::SegmentBase::GetSentinelSegmentAddress(),
              push_segment_);
    return static_cast<Segment*>(push_segment_);
  }
  inline const Segment* push_segment() const {
    DCHECK_NE(internal::SegmentBase::GetSentinelSegmentAddress(),
              push_segment_);
    return static_cast<const Segment*>(push_segment_);
  }

  inline Segment* pop_segment() {
    DCHECK_NE(internal::SegmentBase::GetSentinelSegmentAddress(), pop_segment_);
    return static_cast<Segment*>(pop_segment_);
  }
  inline const Segment* pop_segment() const {
    DCHECK_NE(internal::SegmentBase::GetSentinelSegmentAddress(), pop_segment_);
    return static_cast<const Segment*>(pop_segment_);
  }

  Worklist<EntryType, MinSegmentSize>& worklist_;
  internal::SegmentBase* push_segment_ = nullptr;
  internal::SegmentBase* pop_segment_ = nullptr;
};

template <typename EntryType, uint16_t MinSegmentSize>
Worklist<EntryType, MinSegmentSize>::Local::Local(
    Worklist<EntryType, MinSegmentSize>& worklist)
    : worklist_(worklist),
      push_segment_(internal::SegmentBase::GetSentinelSegmentAddress()),
      pop_segment_(internal::SegmentBase::GetSentinelSegmentAddress()) {}

template <typename EntryType, uint16_t MinSegmentSize>
Worklist<EntryType, MinSegmentSize>::Local::~Local() {
  CHECK_IMPLIES(push_segment_, push_segment_->IsEmpty());
  CHECK_IMPLIES(pop_segment_, pop_segment_->IsEmpty());
  DeleteSegment(push_segment_, "local-dtor");
  DeleteSegment(pop_segment_, "local-dtor");
}

template <typename EntryType, uint16_t MinSegmentSize>
void Worklist<EntryType, MinSegmentSize>::Local::Push(EntryType entry) {
  if (V8_UNLIKELY(push_segment_->IsFull())) {
    PublishPushSegment();
    push_segment_ = NewSegment();
  }
  push_segment()->Push(entry);
}

template <typename EntryType, uint16_t MinSegmentSize>
bool Worklist<EntryType, MinSegmentSize>::Local::Pop(EntryType* entry) {
  if (pop_segment_->IsEmpty()) {
    if (!push_segment_->IsEmpty()) {
      std::swap(push_segment_, pop_segment_);
      // The segment handed to the producer may be a full one that was protected
      // when it filled up (or a drained stolen one). It is ours again and will
      // be written, so its entries must be writable.
      Segment::SetEntriesReadOnly(static_cast<Segment*>(push_segment_), false);
    } else if (!StealPopSegment()) {
      return false;
    }
  }
  pop_segment()->Pop(entry);
  return true;
}

template <typename EntryType, uint16_t MinSegmentSize>
bool Worklist<EntryType, MinSegmentSize>::Local::IsLocalAndGlobalEmpty() const {
  return IsLocalEmpty() && IsGlobalEmpty();
}

template <typename EntryType, uint16_t MinSegmentSize>
bool Worklist<EntryType, MinSegmentSize>::Local::IsLocalEmpty() const {
  return push_segment_->IsEmpty() && pop_segment_->IsEmpty();
}

template <typename EntryType, uint16_t MinSegmentSize>
bool Worklist<EntryType, MinSegmentSize>::Local::IsGlobalEmpty() const {
  return worklist_.IsEmpty();
}

template <typename EntryType, uint16_t MinSegmentSize>
void Worklist<EntryType, MinSegmentSize>::Local::Publish() {
  if (!push_segment_->IsEmpty()) {
    PublishPushSegment();
    push_segment_ = internal::SegmentBase::GetSentinelSegmentAddress();
  }
  if (!pop_segment_->IsEmpty()) {
    PublishPopSegment();
    pop_segment_ = internal::SegmentBase::GetSentinelSegmentAddress();
  }
}

template <typename EntryType, uint16_t MinSegmentSize>
void Worklist<EntryType, MinSegmentSize>::Local::Merge(
    Worklist<EntryType, MinSegmentSize>::Local& other) {
  worklist_.Merge(other.worklist_);
}

template <typename EntryType, uint16_t MinSegmentSize>
void Worklist<EntryType, MinSegmentSize>::Local::PublishPushSegment() {
  if (push_segment_ != internal::SegmentBase::GetSentinelSegmentAddress()) {
    if (V8_UNLIKELY(internal::g_worklist_audit_enabled)) {
      internal::audit::OnListPush(push_segment_, HEAP_BASE_DIAG_RETURN_ADDRESS());
    }
    worklist_.Push(push_segment());
  }
}

template <typename EntryType, uint16_t MinSegmentSize>
void Worklist<EntryType, MinSegmentSize>::Local::PublishPopSegment() {
  if (pop_segment_ != internal::SegmentBase::GetSentinelSegmentAddress()) {
    if (V8_UNLIKELY(internal::g_worklist_audit_enabled)) {
      internal::audit::OnListPush(pop_segment_, HEAP_BASE_DIAG_RETURN_ADDRESS());
    }
    worklist_.Push(pop_segment());
  }
}

template <typename EntryType, uint16_t MinSegmentSize>
bool Worklist<EntryType, MinSegmentSize>::Local::StealPopSegment() {
  if (worklist_.IsEmpty()) return false;
  Segment* new_segment = nullptr;
  if (worklist_.Pop(&new_segment)) {
    if (V8_UNLIKELY(internal::g_worklist_audit_enabled)) {
      internal::audit::OnListPop(new_segment, HEAP_BASE_DIAG_RETURN_ADDRESS());
    }
    DeleteSegment(pop_segment_, "steal");
    pop_segment_ = new_segment;
    // The segment was protected when it was published; it is exclusively ours
    // now, and Local::Pop can swap it into the push role once it is drained, so
    // its entries must be writable again.
    Segment::SetEntriesReadOnly(new_segment, false);
    return true;
  }
  return false;
}

template <typename EntryType, uint16_t MinSegmentSize>
void Worklist<EntryType, MinSegmentSize>::Local::Clear() {
  if (V8_UNLIKELY(internal::g_worklist_audit_enabled)) {
    ResetSegmentForAudit(push_segment_);
    ResetSegmentForAudit(pop_segment_);
    return;
  }
  push_segment_->Clear();
  pop_segment_->Clear();
}

template <typename EntryType, uint16_t MinSegmentSize>
void Worklist<EntryType, MinSegmentSize>::Local::ResetSegmentForAudit(
    internal::SegmentBase* base) {
  if (base == internal::SegmentBase::GetSentinelSegmentAddress()) return;
  Segment* segment = static_cast<Segment*>(base);
  std::memset(static_cast<void*>(segment + 1), 0xA5,
              sizeof(EntryType) * segment->Capacity());
  segment->Clear();
}

}  // namespace heap::base

#endif  // V8_HEAP_BASE_WORKLIST_H_
