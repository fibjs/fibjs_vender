/*
 *  fbService.cpp
 *  Created on: Mar 19, 2012
 *
 *  Copyright (c) 2012 by Leo Hoo
 *  lion@9465.net
 */

#include <string.h>
#include <stdlib.h>
#include <stdio.h>

#include "osconfig.h"
#include "service.h"
#include "thread.h"

namespace exlib {

#define FB_STK_ALIGN 256

void init_timer();

static bool s_service_inited;
static Service* s_service = NULL;

void Service::init(int32_t workers)
{
    if (!s_service) {
        stack_install_guard_reporter();

        s_service = new Service(workers);
        s_service->m_main.save_stack_start();
        s_service->bindCurrent();
        s_service->bind_main_stack();
        s_service->bind_main_task();
    }
}

Service::Service()
    : m_master(s_service)
    , m_main(this, NULL, NULL)
    , m_running(&m_main)
    , m_cb(NULL)
{
    m_main.set_name("main");
    m_main.Ref();
}

Service::Service(int32_t workers)
    : m_master(NULL)
    , m_main(this, NULL, NULL)
    , m_running(&m_main)
    , m_cb(NULL)
    , m_workers(workers - 1)
{
    m_main.set_name("main");
    m_main.m_ctx = convert_fiber(NULL);
    m_main.Ref();

    if (!s_service_inited) {
        s_service_inited = true;
        init_timer();
    }
}

// A dedicated service is a pool worker that belongs to nobody: it owns its run
// queue and runs on its own OS thread, so any fiber posted to it stays on that
// thread. Used to pin all JS execution of one isolate to a single thread.
Service::Service(bool dedicated)
    : m_master(NULL)
    , m_main(this, NULL, NULL)
    , m_running(&m_main)
    , m_cb(NULL)
    , m_dedicated(dedicated)
{
    m_main.set_name("main");
    m_main.Ref();
}

Service::~Service()
{
    // m_main.m_ctx is allocated by convert_fiber() when the thread starts
    // running this service. A pool worker never gets here (it returns from
    // dispatch_loop() only when the process dies), but a dedicated service does
    // once it is shut down.
    if (m_main.m_ctx) {
        ex_assert(m_running == &m_main);
        delete_fiber(m_main.m_ctx);
        m_main.m_ctx = NULL;
    }
}

Service* Service::createDedicatedUnstarted()
{
    Service* svc = new Service(true);

    // start() takes one reference for the thread itself. Take a second one for
    // the owner so the object stays valid after the thread returned from Run()
    // and the framework dropped its own reference - the owner releases it with
    // Unref() once it stops using the service. A guest service owns no thread,
    // but keeps the same ownership model.
    svc->Ref();

    return svc;
}

Service* Service::createDedicated()
{
    Service* svc = createDedicatedUnstarted();
    svc->start();

    return svc;
}

void Service::attachCurrentThread()
{
    ex_assert(m_dedicated);
    ex_assert(!m_guest);
    ex_assert(m_running == &m_main);
    ex_assert(thread_ == 0);

    // Mirror the first half of Run(): the caller becomes the service thread and
    // its native stack becomes the context every fiber switches back to.
    OSThread::bindCurrent();

    m_main.save_stack_start();
    m_main.m_ctx = convert_fiber(NULL);
    bind_main_stack();
    bind_main_task();

    m_guest = true;
}

void Service::setWaitHook(WaitHook* hook)
{
    m_wait_hook = hook;
}

void Service::on_host_context_block()
{
    fprintf(stderr, "\n");
    fprintf(stderr, "!!! BLOCKING WAIT ON THE SERVICE HOST CONTEXT !!!\n");
    fprintf(stderr, "  A fiber-level wait ran on the service main fiber, which is the\n");
    fprintf(stderr, "  native host context (GUI event loop). Event/Semaphore/Locker\n");
    fprintf(stderr, "  waits are not allowed there: there is no fiber to switch to.\n");
    fflush(stderr);

    abort();
}

void Service::shutdown()
{
    if (!m_dedicated || m_shutting_down != 0)
        return;

    m_shutting_down = 1;

    WaitHook* hook = m_wait_hook;
    if (hook)
        hook->wake(this);
    else
        m_sem.Post();
}

void Service::on_post_after_shutdown(Fiber* fiber)
{
    // The fiber will never run - its service is gone - but the rest of the
    // process is healthy.  Report it once and keep going: a producer that
    // outlived its service is a bug, but taking the application down with a
    // stranded fiber only turns it into a crash report.
    (void)fiber;
    ex_report(false, "fiber posted to a service that already shut down");
}

static void _fiber_proc(void* param)
{
    Fiber* fb = (Fiber*)param;
    class cb : public Service::switchConextCallback {
    public:
        cb(Fiber* fb)
            : m_fb(fb)
        {
        }

    public:
        virtual void invoke()
        {
            m_fb->m_joins.set();
            m_fb->Unref();
        }

    private:
        Fiber* m_fb;
    } _cb(fb);

    fb->save_stack_start();

    // Stacks whose bounds are not known at creation time (Windows fibers,
    // converted native stacks) are captured here, where the unit is running on
    // the stack the platform can report.
    if (!fb->stack_desc().valid()) {
        const StackDescriptor prev = fb->stack_desc();
        StackDescriptor desc;

        if (stack_query_native(desc)) {
            if (prev.stack_id)
                desc.stack_id = prev.stack_id;
            if (prev.kind != StackDescriptor::Kind::kUnknown)
                desc.kind = prev.kind;
#ifdef _WIN32
            else
                desc.kind = StackDescriptor::Kind::kFiberWin32;
#endif
            if (prev.control_block)
                desc.control_block = prev.control_block;
            else if (fb->m_ctx)
                // delete_fiber() unregisters by context handle: without this
                // the captured entry could never be removed on teardown.
                desc.control_block = fb->m_ctx;
            desc.debug_name = prev.debug_name ? prev.debug_name : fb->name();

            fb->set_stack_desc(desc);
            stack_unregister(prev.control_block ? prev.control_block : desc.control_block);
            stack_register(desc);
        }
    }

    fb->m_func(fb->m_data);

    Service* now = fb->m_pService;
    now->switchConext(&_cb);
}

bool Service::use_thread = false;
atomic_ptr<Service::SwitchHook> Service::s_switch_hook;

void Service::set_switch_hook(SwitchHook* hook)
{
    s_switch_hook = hook;
}

void Service::bind_main_stack()
{
    StackDescriptor desc;

    if (stack_query_native(desc)) {
        desc.kind = StackDescriptor::Kind::kBorrowedNativeStack;
        desc.control_block = m_main.m_ctx;
        desc.debug_name = m_main.name();
        m_main.set_stack_desc(desc);
        stack_set_context_desc(m_main.m_ctx, desc);
        stack_register(desc);
    }

    notify_native_thread_bound(this);
}

void Service::CreateFiber(fiber_func func, void* data, int32_t stacksize, const char* name, Thread_base** retVal)
{
    CreateFiber(s_service, func, data, stacksize, name, retVal);
}

void Service::CreateFiber(Service* svc, fiber_func func, void* data, int32_t stacksize, const char* name, Thread_base** retVal)
{
    if (use_thread) {
        OSThread::Create(func, data, retVal);
        return;
    }

    Fiber* fb = new Fiber(svc, func, data);
    StackDescriptor desc;

    fb->set_name(name ? name : "fiber");
    fb->m_ctx = create_fiber_named(stacksize, _fiber_proc, fb, fb->name(), &desc);

    if (fb->m_ctx && desc.stack_id)
        fb->set_stack_desc(desc);

    if (retVal) {
        *retVal = fb;
        fb->Ref();
    }

    fb->Ref();
    fb->resume();
}

void Service::dispatch()
{
    ex_assert(s_service != 0);
    s_service->dispatch_loop();
}

void Service::before_next(Fiber* last)
{
    m_running = &m_main;
    set_current_task(&m_main);

    // Whatever ran before has suspended by now (yield, block or exit).
    notify_suspended(last);

    if (m_cb) {
        switchConextCallback* cb = m_cb;
        m_cb = NULL;
        cb->invoke();
    }
}

void Service::run_fiber(Fiber* fb)
{
    m_running = fb;
    set_current_task(fb);
    fb->m_pService = this;
    notify_about_to_run(fb);

    if (stack_trace_capacity())
        stack_trace_record(fb->stack_id(), fb->stack_desc().stack_start, fb->name());

    switch_fiber(m_main.m_ctx, fb->m_ctx);
}

void Service::dispatch_loop()
{
    Fiber* last = NULL;

    while (true) {
        before_next(last);

        Fiber* fb = next();

        // next() only returns NULL for a dedicated service that was asked to
        // shut down and has drained its run queue.
        if (fb == 0) {
            ex_assert(m_dedicated);
            // From here on a post can no longer be drained: report it instead
            // of stranding the fiber silently.
            m_stopped = 1;
            break;
        }

        run_fiber(fb);
        last = fb;
    }
}
}
