/*
 * ex_assert.cpp
 *
 *  Created on: Dec 27, 2025
 *      Author: lion
 *
 *  Stack trace implementation for ex_assert
 */

#include "ex_assert.h"

#include <stdio.h>
#include <stdlib.h>

#include <atomic>
#include <thread>

#ifdef _WIN32
#include <windows.h>
#include <dbghelp.h>
#pragma comment(lib, "dbghelp.lib")
#elif defined(__GLIBC__)
// glibc provides execinfo.h with backtrace support
#include <execinfo.h>
#include <cxxabi.h>
#define HAVE_BACKTRACE 1
#else
// musl libc (Alpine Linux) and other libc implementations
// may not have execinfo.h, so we disable backtrace support
#include <cxxabi.h>
#define HAVE_BACKTRACE 0
#endif

extern "C" void ex_print_stack_trace()
{
#ifdef _WIN32
    // Windows implementation using DbgHelp
    void* stack[64];
    HANDLE process = GetCurrentProcess();

    SymInitialize(process, NULL, TRUE);
    WORD frames = CaptureStackBackTrace(1, 64, stack, NULL);

    SYMBOL_INFO* symbol = (SYMBOL_INFO*)calloc(sizeof(SYMBOL_INFO) + 256 * sizeof(char), 1);
    symbol->MaxNameLen = 255;
    symbol->SizeOfStruct = sizeof(SYMBOL_INFO);

    IMAGEHLP_LINE64 line;
    line.SizeOfStruct = sizeof(IMAGEHLP_LINE64);
    DWORD displacement;

    for (WORD i = 0; i < frames; i++) {
        SymFromAddr(process, (DWORD64)(stack[i]), 0, symbol);
        if (SymGetLineFromAddr64(process, (DWORD64)(stack[i]), &displacement, &line)) {
            fprintf(stderr, "  #%d %s at %s:%lu\n", i, symbol->Name, line.FileName, line.LineNumber);
        } else {
            fprintf(stderr, "  #%d %s [0x%llx]\n", i, symbol->Name, (unsigned long long)symbol->Address);
        }
    }

    free(symbol);
    SymCleanup(process);
#elif HAVE_BACKTRACE
    // POSIX implementation using execinfo (glibc)
    void* stack[64];
    int frames = backtrace(stack, 64);
    char** symbols = backtrace_symbols(stack, frames);

    if (symbols) {
        for (int i = 1; i < frames; i++) {
            // Try to demangle C++ symbols
            char* mangled_start = nullptr;
            char* mangled_end = nullptr;

            // Find the mangled name in the symbol string
            for (char* p = symbols[i]; *p; ++p) {
                if (*p == '(') {
                    mangled_start = p + 1;
                } else if (*p == '+' && mangled_start) {
                    mangled_end = p;
                    break;
                }
            }

            if (mangled_start && mangled_end && mangled_start < mangled_end) {
                *mangled_end = '\0';
                int status = 0;
                char* demangled = abi::__cxa_demangle(mangled_start, nullptr, nullptr, &status);
                *mangled_end = '+';

                if (status == 0 && demangled) {
                    // Print with demangled name
                    fprintf(stderr, "  #%d %s\n", i - 1, demangled);
                    free(demangled);
                } else {
                    fprintf(stderr, "  #%d %s\n", i - 1, symbols[i]);
                }
            } else {
                fprintf(stderr, "  #%d %s\n", i - 1, symbols[i]);
            }
        }
        free(symbols);
    }
#else
    // No backtrace support (e.g., musl libc on Alpine Linux)
    fprintf(stderr, "  (stack trace not available on this platform)\n");
#endif
}

namespace {

// Report dedup: once per call site.  A report sits on a path that can run in a
// hot loop or on every shutdown, so printing the stack trace every time would
// flood the log and slow the process down.
const int kReportSites = 64;

struct ReportSite {
    const char* file;
    int line;
};

ReportSite s_report_sites[kReportSites];
int s_report_site_count = 0;
std::atomic_flag s_report_lock = ATOMIC_FLAG_INIT;

// Serializes the table: both users are rare (a failing site, or a test that
// wants to observe a site again) and hold it for a handful of instructions.
class ReportLock {
public:
    ReportLock()
    {
        while (s_report_lock.test_and_set(std::memory_order_acquire))
            std::this_thread::yield();
    }

    ~ReportLock()
    {
        s_report_lock.clear(std::memory_order_release);
    }
};

bool claim_report_site(const char* file, int line)
{
    ReportLock guard;

    bool first = true;

    for (int i = 0; i < s_report_site_count; i++) {
        if (s_report_sites[i].file == file && s_report_sites[i].line == line) {
            first = false;
            break;
        }
    }

    // A full table keeps reporting instead of silently dropping diagnostics.
    if (first && s_report_site_count < kReportSites) {
        s_report_sites[s_report_site_count].file = file;
        s_report_sites[s_report_site_count].line = line;
        s_report_site_count++;
    }

    return first;
}

void print_location(const char* title, const char* label, const char* what,
    const char* file, int line, const char* func)
{
    fprintf(stderr, "\n");
    fprintf(stderr, "================================================================================\n");
    fprintf(stderr, "!!! %s !!!\n", title);
    fprintf(stderr, "  %s%s\n", label, what);
    fprintf(stderr, "  Location:  %s:%d\n", file, line);
    fprintf(stderr, "  Function:  %s\n", func);
    fprintf(stderr, "--------------------------------------------------------------------------------\n");
    fprintf(stderr, "Native Stack Trace:\n");
    ex_print_stack_trace();
    fprintf(stderr, "================================================================================\n");
    fprintf(stderr, "\n");
    fflush(stderr);
}

ex_assert_hook s_assert_hook = NULL;
ex_report_hook s_report_hook = NULL;

} // namespace

extern "C" void ex_set_assert_hook(ex_assert_hook hook)
{
    s_assert_hook = hook;
}

extern "C" void ex_set_report_hook(ex_report_hook hook)
{
    s_report_hook = hook;
}

extern "C" void ex_reset_report_sites()
{
    ReportLock guard;

    s_report_site_count = 0;
}

extern "C" void ex_fail_assert(const char* expr, const char* file, int line,
    const char* func)
{
    ex_assert_hook hook = s_assert_hook;

    if (hook) {
        hook(expr, file, line, func);
        return;
    }

    print_location("ASSERTION FAILED", "Condition: ", expr, file, line, func);
    abort();
}

extern "C" void ex_fail_report(const char* what, const char* file, int line,
    const char* func)
{
    if (!claim_report_site(file, line))
        return;

    ex_report_hook hook = s_report_hook;

    if (hook) {
        hook(what, file, line, func);
        return;
    }

    print_location("EXLIB REPORT", "What:      ", what, file, line, func);
}
