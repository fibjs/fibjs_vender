#include <exlib/include/fbTls.h>
// Copyright 2018 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "src/execution/thread-id.h"
#include "src/base/lazy-instance.h"
#include "src/base/platform/platform.h"

namespace v8 {
namespace internal {

namespace {
exlib::fiber_local<int> thread_id;

std::atomic<int> next_thread_id{1};

}  // namespace

// static
ThreadId ThreadId::TryGetCurrent() {
  // Read the fiber-local slot once: each access goes through
  // exlib::tls_current_slots() (a TLS lookup), and every V8 API entry
  // (HandleScope creation in particular) pays for this.
  int id = thread_id.get();
  return id == 0 ? Invalid() : ThreadId(id);
}

// static
int ThreadId::GetCurrentThreadId() {
  int& id = thread_id.get();
  if (id == 0) {
    id = next_thread_id.fetch_add(1);
    CHECK_LE(1, id);
  }
  return id;
}

}  // namespace internal
}  // namespace v8
