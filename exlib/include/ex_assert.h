/*
 * ex_assert.h
 *
 *  Created on: Dec 27, 2025
 *      Author: lion
 *
 *  Custom assertion macros with stack trace output.
 *
 *  Two severities:
 *
 *    ex_assert(condition)
 *        A broken invariant: the process state is already inconsistent, so the
 *        default action prints the location and the stack trace and aborts.
 *        A long lived application that has to survive a debug build can install
 *        a hook with ex_set_assert_hook() and return from it; ex_assert() then
 *        continues (the state is still broken, the caller is responsible).
 *
 *    ex_report(condition, what)
 *        An unexpected but recoverable condition, e.g. a fiber posted to a
 *        service that already shut down.  Reported once per call site and never
 *        fatal, so a debug build keeps running where a hard failure would only
 *        turn a stranded object into a dead application.
 *
 *  Both are compiled out unless EXLIB_DEBUG is set, and the same switch controls
 *  the auxiliary bookkeeping (linkitem::m_inlist, Locker's ownership
 *  arguments), so a build can no longer end up with assertions enabled but the
 *  state they inspect compiled out.
 */

#pragma once

#include <stdio.h>
#include <stdlib.h>

// Single debug switch for the whole library.  NDEBUG (set by every optimised
// build) is the authority; EXLIB_DEBUG can be overridden on the command line.
#ifndef EXLIB_DEBUG
#ifdef NDEBUG
#define EXLIB_DEBUG 0
#else
#define EXLIB_DEBUG 1
#endif
#endif

#ifdef __cplusplus
extern "C" {
#endif

// Print native C/C++ stack trace (implemented in ex_assert.cpp)
void ex_print_stack_trace();

// Fatal invariant violation: overrides the default abort.  Returning from the
// hook lets ex_assert() continue; the caller must accept that the invariant is
// still violated.
typedef void (*ex_assert_hook)(const char* expr, const char* file, int line,
    const char* func);

void ex_set_assert_hook(ex_assert_hook hook);

// Recoverable violation: overrides the default report (stderr + stack trace).
typedef void (*ex_report_hook)(const char* what, const char* file, int line,
    const char* func);

void ex_set_report_hook(ex_report_hook hook);

// Implementation entry points, called by the macros below.
void ex_fail_assert(const char* expr, const char* file, int line, const char* func);
void ex_fail_report(const char* what, const char* file, int line, const char* func);

// Test seam: forget which call sites already reported.  ex_report() is deduped
// per call site for the lifetime of the process, so a test that wants to observe
// the first report of a site has to clear the table first (otherwise it depends
// on whether an earlier test already hit the same site).
void ex_reset_report_sites();

#ifdef __cplusplus
}
#endif

#if EXLIB_DEBUG

#define ex_assert(condition)                                               \
    do {                                                                   \
        if (!(condition))                                                  \
            ex_fail_assert(#condition, __FILE__, __LINE__, __FUNCTION__);  \
    } while (0)

// `what` is a short description of the event; `condition` documents the
// invariant that does not hold.
#define ex_report(condition, what)                                          \
    do {                                                                    \
        if (!(condition))                                                   \
            ex_fail_report(what, __FILE__, __LINE__, __FUNCTION__);          \
    } while (0)

#else

#define ex_assert(condition) ((void)0)
#define ex_report(condition, what) ((void)0)

#endif
