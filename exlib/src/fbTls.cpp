/*
 *  fbTls.cpp
 *  Created on: Mar 19, 2012
 *
 *  Copyright (c) 2012 by Leo Hoo
 *  lion@9465.net
 */

#include "fiber.h"

#include <atomic>
#include <mutex>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

namespace exlib {

namespace {

// Slot metadata is process wide.  Allocation and the default snapshot are the
// cold path and are serialized; each unit snapshots the defaults when it is
// created, so the slots themselves need no per-access locking.
std::mutex s_tls_mutex;
char s_tls[TLS_SIZE];
void* s_tls_init[TLS_SIZE];
std::atomic<uint8_t> s_tls_kind[TLS_SIZE];
std::atomic<int> s_tls_object_slots { 0 };
int s_tls_high_water = 0;

[[noreturn]] void tls_slots_exhausted()
{
    fprintf(stderr, "exlib: TLS slots exhausted (TLS_SIZE=%d)\n", TLS_SIZE);
    fflush(stderr);
    abort();
}

} // namespace

Thread_base::Thread_base()
    : m_stack_start(0)
{
    // Snapshot the defaults installed before this unit was created.  Slots
    // allocated later read as zero here: a fiber_local default only binds the
    // units created afterwards (V8 and fibjs create theirs during startup).
    std::lock_guard<std::mutex> lock(s_tls_mutex);

    memcpy(m_tls, s_tls_init, sizeof(void*) * s_tls_high_water);
    memset(m_tls + s_tls_high_water, 0,
        sizeof(void*) * (TLS_SIZE - s_tls_high_water));
}

Thread_base::~Thread_base()
{
    // Object slots hold a lazily constructed fiber_local<T> owned by this unit.
    // Most builds never use one: keep unit teardown to a single atomic load in
    // that case instead of walking the whole slot array.
    if (s_tls_object_slots.load(std::memory_order_relaxed) == 0)
        return;

    for (int i = 0; i < TLS_SIZE; i++) {
        if (m_tls[i] && s_tls_kind[i].load(std::memory_order_relaxed) == TLS_KIND_OBJECT)
            delete static_cast<tls_object_base*>(m_tls[i]);
    }
}

int tlsAlloc(void** init, int size, int kind)
{
    int i, j;

    if (size < 1 || size > TLS_SIZE)
        tls_slots_exhausted();

    std::lock_guard<std::mutex> lock(s_tls_mutex);

    for (i = 0; i < TLS_SIZE - size + 1; i++) {
        for (j = 0; j < size; j++)
            if (s_tls[i + j])
                break;

        if (j == size) {
            for (j = 0; j < size; j++) {
                s_tls[i + j] = i + TLS_SIZE;
                if (init)
                    s_tls_init[i + j] = init[j];
            }

            s_tls_kind[i].store((uint8_t)kind, std::memory_order_relaxed);

            if (kind == TLS_KIND_OBJECT)
                s_tls_object_slots.fetch_add(1, std::memory_order_relaxed);

            if (i + size > s_tls_high_water)
                s_tls_high_water = i + size;

            // A recycled index still holds the values its previous owner wrote,
            // because freeing only updates this table: the per-unit slot arrays
            // are not reachable from here. Clear the allocating unit, where a
            // fresh slot is observed first - without this a tlsAlloc right after
            // a tlsFree hands the new owner the old owner's pointer (and a
            // fiber_local would read it as its own value - measured: 0x1234 left
            // by another test's raw slot showed up as a lock wait's default).
            //
            // Zeroes, not `init`: a slot allocated later keeps reading as zero in
            // the units that already exist (see Thread_base's constructor). Units
            // other than this one can still carry the old value until they write
            // the slot; freeing is documented as "the owner clears what it
            // wrote".
            if (Thread_base* current = Thread_base::current())
                memset(current->m_tls + i, 0, sizeof(void*) * size);

            return i;
        }
    }

    tls_slots_exhausted();
}

void tlsFree(int idx)
{
    if (idx < 0 || idx >= TLS_SIZE)
        return;

    std::lock_guard<std::mutex> lock(s_tls_mutex);

    // Only the bookkeeping is released here: the per-unit slot arrays keep the
    // values this owner wrote (they are not reachable from this side). A unit
    // that allocates this index again is cleared in tlsAlloc, the other units
    // keep the stale value until they write the slot - so an owner that stored
    // something should put a null back before freeing.
    for (int i = idx; i < TLS_SIZE; i++) {
        if (s_tls[i] == idx + TLS_SIZE) {
            s_tls[i] = 0;
            s_tls_init[i] = 0;
        } else
            break;
    }

    if (s_tls_kind[idx].exchange(TLS_KIND_INLINE, std::memory_order_relaxed) == TLS_KIND_OBJECT)
        s_tls_object_slots.fetch_sub(1, std::memory_order_relaxed);
}

#ifndef iPhone
void tls_abort_unbound()
{
    fprintf(stderr, "exlib: fiber_local used on a thread with no bound fiber/thread\n");
    fflush(stderr);
    abort();
}
#else
void** tlsGetRef(int idx)
{
    ex_assert(Thread_base::current() != 0);
    return &Thread_base::current()->m_tls[idx];
}
#endif
}
