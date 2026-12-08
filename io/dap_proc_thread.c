/*
 * Authors:
 * Dmitriy A. Gearasimov <gerasimov.dmitriy@demlabs.net>
 * DeM Labs Ltd.   https://demlabs.net
 * Copyright  (c) 2020
 * All rights reserved.

 This file is part of DAP SDK the open source project

    DAP SDK is free software: you can redistribute it and/or modify
    it under the terms of the GNU General Public License as published by
    the Free Software Foundation, either version 3 of the License, or
    (at your option) any later version.

    DAP SDK is distributed in the hope that it will be useful,
    but WITHOUT ANY WARRANTY; without even the implied warranty of
    MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
    GNU General Public License for more details.

    You should have received a copy of the GNU General Public License
    along with any DAP SDK based project.  If not, see <http://www.gnu.org/licenses/>.
*/
#include <errno.h>
#include <pthread.h>
#include <stdatomic.h>
#include <utlist.h>
#include "dap_strfuncs.h"
#include "dap_events.h"
#include "dap_proc_thread.h"
#include "dap_context.h"
#include "dap_timerfd.h"
#include "dap_rand.h"

#define LOG_TAG "dap_proc_thread"

static uint32_t s_threads_count = 0;
static dap_proc_thread_t *s_threads = NULL;
// Serializes submissions with queue startup/teardown (lifecycle lock -> queue lock).
static pthread_mutex_t s_proc_lifecycle_lock = PTHREAD_MUTEX_INITIALIZER;
static uint64_t s_proc_generation;

static int s_context_callback_started(dap_context_t *a_context, void *a_arg);
static int s_context_callback_stopped(dap_context_t *a_context, void *a_arg);

/**
 * @brief add and run context to thread
 * @param a_thread alocated thread memory
 * @param a_cpu_id cpu id to thread assign
 * @return result of dap_context_run (0 all OK)
 */

int dap_proc_thread_create(dap_proc_thread_t *a_thread, int a_cpu_id)
{
    dap_return_val_if_pass(!a_thread || a_thread->context, -1);

    a_thread->context = dap_context_new(DAP_CONTEXT_TYPE_PROC_THREAD);
    a_thread->context->_inheritor = a_thread;
    int l_ret = dap_context_run(a_thread->context, a_cpu_id, DAP_CONTEXT_POLICY_TIMESHARING,
                                DAP_CONTEXT_PRIORITY_NORMAL, DAP_CONTEXT_FLAG_WAIT_FOR_STARTED,
                                s_context_callback_started, s_context_callback_stopped, a_thread);
    if (l_ret) {
        log_it(L_CRITICAL, "Create thread failed with code %d", l_ret);
    }
    return l_ret;
}

/**
 * @brief dap_proc_thread_init
 * @param a_threads_count 0 means autodetect
 * @return
 */

int dap_proc_thread_init(uint32_t a_threads_count)
{
    if (!(s_threads_count = a_threads_count ? a_threads_count : dap_get_cpu_count())) {
        log_it(L_CRITICAL, "Unknown threads count");
        return -1;
    }
    s_threads = DAP_NEW_Z_SIZE(dap_proc_thread_t, sizeof(dap_proc_thread_t) * s_threads_count);
    int l_ret = 0;
    for (uint32_t i = 0; i < s_threads_count && !l_ret; ++i) {
        l_ret = dap_proc_thread_create(s_threads + i, i);
    }
    return l_ret;
}

/**
 * @brief dap_proc_thread_deinit
 */
void dap_proc_thread_deinit()
{
    for (uint32_t i = s_threads_count; s_threads && i--; )
        if (s_threads[i].context)
            dap_context_stop_n_kill(s_threads[i].context);
    pthread_mutex_lock(&s_proc_lifecycle_lock);
    ++s_proc_generation;
    DAP_DEL_Z(s_threads);
    s_threads_count = 0;
    pthread_mutex_unlock(&s_proc_lifecycle_lock);
}

/**
 * @brief dap_proc_thread_get
 * @param a_cpu_id
 * @return
 */
dap_proc_thread_t *dap_proc_thread_get(uint32_t a_cpu_id)
{
    return (a_cpu_id < s_threads_count) ? &s_threads[a_cpu_id] : NULL;
}

/**
 * @brief dap_proc_thread_get_count
 * @return s_threads_count
 */
DAP_INLINE uint32_t dap_proc_thread_get_count()
{
    return s_threads_count;
}

/**
 * @brief dap_proc_thread_get_auto
 * @return
 */
dap_proc_thread_t *dap_proc_thread_get_auto()
{
    if (!s_threads_count || !s_threads)
        return NULL;
    uint32_t l_random_val;
    randombytes(&l_random_val, sizeof(l_random_val));
    uint32_t l_id_start = l_random_val % s_threads_count,
             l_id_min = l_id_start,
             l_size_min = UINT32_MAX;
    for (uint32_t i = l_id_start; i < s_threads_count + l_id_start; i++) {
        uint32_t l_id_cur = i < s_threads_count ? i : i - s_threads_count;
        uint32_t l_current_size = atomic_load(&s_threads[l_id_cur].proc_queue_size);
        if (l_current_size < l_size_min) {
            l_size_min = l_current_size;
            l_id_min = l_id_cur;
            if (!l_size_min)
                break;
        }
    }
    return &s_threads[l_id_min];
}

size_t dap_proc_thread_get_avg_queue_size()
{
    size_t l_ret = 0;
    for (uint32_t i = 0; i < s_threads_count; i++)
        l_ret += atomic_load(&s_threads[i].proc_queue_size);
    return l_ret / s_threads_count;
}

static int s_proc_callback_add_locked(dap_proc_thread_t *a_thread, dap_proc_queue_callback_t a_callback,
                                      void *a_arg, dap_queue_msg_priority_t a_priority, dap_thread_timer_callback_t a_drop)
{
    if (!a_callback || a_priority < DAP_QUEUE_MSG_PRIORITY_MIN || a_priority > DAP_QUEUE_MSG_PRIORITY_MAX)
        return EINVAL;
    dap_proc_queue_item_t *l_item = DAP_NEW_Z(dap_proc_queue_item_t);
    if (!l_item)
        return ENOMEM;
    *l_item = (dap_proc_queue_item_t){ .callback = a_callback, .callback_arg = a_arg, .drop = a_drop };
    dap_proc_thread_t *l_thread = a_thread ? a_thread : dap_proc_thread_get_auto();
    int l_ret = ECANCELED;
    if (l_thread && l_thread->queue_accepting) {
        pthread_mutex_lock(&l_thread->queue_lock);
        if (!l_thread->context->signal_exit && !(l_ret = pthread_cond_signal(&l_thread->queue_event))) {
            DL_APPEND(l_thread->queue[a_priority], l_item);
            atomic_fetch_add(&l_thread->proc_queue_size, 1);
        }
        pthread_mutex_unlock(&l_thread->queue_lock);
    }
    if (l_ret)
        DAP_DELETE(l_item);
    return l_ret;
}

int dap_proc_thread_callback_add_pri_ex(dap_proc_thread_t *a_thread, dap_proc_queue_callback_t a_callback,
                                       void *a_arg, dap_queue_msg_priority_t a_priority, dap_thread_timer_callback_t a_drop)
{
    pthread_mutex_lock(&s_proc_lifecycle_lock);
    int l_ret = s_proc_callback_add_locked(a_thread, a_callback, a_arg, a_priority, a_drop);
    pthread_mutex_unlock(&s_proc_lifecycle_lock);
    return l_ret;
}

int dap_proc_thread_callback_add_pri(dap_proc_thread_t *a_thread, dap_proc_queue_callback_t a_callback,
                                     void *a_callback_arg, dap_queue_msg_priority_t a_priority)
{
    return dap_proc_thread_callback_add_pri_ex(a_thread, a_callback, a_callback_arg, a_priority, NULL);
}

/**
 * @brief s_proc_queue_pull Extracts element from queue with highest priority
 * @param a_thread Pointer to processor thread
 * @param a_priority Returns priority of extracted element (can be NULL)
 * @return Pointer to queue element or NULL if queue is empty
 * @note MUST be called only under locked queue_lock mutex!
 */
static dap_proc_queue_item_t *s_proc_queue_pull(dap_proc_thread_t *a_thread, int *a_priority)
{
    dap_proc_queue_item_t *l_item = NULL;
    int i = DAP_QUEUE_MSG_PRIORITY_MAX;
    
    for (; i >= DAP_QUEUE_MSG_PRIORITY_MIN; i--) {
        if ((l_item = a_thread->queue[i])) {
            DL_DELETE(a_thread->queue[i], l_item);
            atomic_fetch_sub(&a_thread->proc_queue_size, 1);
            if (a_priority)
                *a_priority = i;
            break;
        }
    }
    
    return l_item;
}

int dap_proc_thread_loop(dap_context_t *a_context)
{
    dap_proc_thread_t *l_thread = DAP_PROC_THREAD(a_context);
    do {
        pthread_mutex_lock(&l_thread->queue_lock);
        dap_proc_queue_item_t *l_item = NULL;
        int l_item_priority = 0;
        
        while (!a_context->signal_exit &&
               !(l_item = s_proc_queue_pull(l_thread, &l_item_priority))) {
            pthread_cond_wait(&l_thread->queue_event, &l_thread->queue_lock);
        }
        pthread_mutex_unlock(&l_thread->queue_lock);
        
        if (l_item) {
            debug_if(g_debug_reactor, L_DEBUG, "Call callback %p with arg %p on thread %p",
                                            l_item->callback, l_item->callback_arg, l_thread);
            
            if (l_item->callback(l_item->callback_arg) &&
                    dap_proc_thread_callback_add_pri_ex(l_thread, l_item->callback, l_item->callback_arg,
                                                      l_item_priority, l_item->drop) && l_item->drop)
                l_item->drop(l_item->callback_arg);
            DAP_DELETE(l_item);
        }
    } while (!a_context->signal_exit);
    return 0;
}

/**
 * @brief s_context_callback_started
 * @param a_context
 * @param a_arg
 */
static int s_context_callback_started(dap_context_t UNUSED_ARG *a_context, void *a_arg)
{
    dap_proc_thread_t *l_thread = a_arg;
    assert(l_thread);
    pthread_mutex_init(&l_thread->queue_lock, NULL);
    pthread_cond_init(&l_thread->queue_event, NULL);
    // Init proc_queue for related worker
    dap_worker_t * l_worker_related = dap_events_worker_get(l_thread->context->cpu_id);
    assert(l_worker_related);
    l_worker_related->proc_queue_input = l_thread;
    pthread_mutex_lock(&s_proc_lifecycle_lock);
    l_thread->queue_accepting = true;
    pthread_mutex_unlock(&s_proc_lifecycle_lock);
    return 0;
}

/**
 * @brief s_context_callback_stopped
 * @param a_context
 * @param a_arg
 */
static int s_context_callback_stopped(dap_context_t UNUSED_ARG *a_context, void *a_arg)
{
    dap_proc_thread_t *l_thread = a_arg;
    assert(l_thread);
    log_it(L_ATT, "Stop processing thread #%u", l_thread->context->cpu_id);
    pthread_mutex_lock(&s_proc_lifecycle_lock);
    l_thread->queue_accepting = false;
    pthread_mutex_unlock(&s_proc_lifecycle_lock);
    // No new producers can enter, and the sole consumer has stopped. Drop
    // outside locks because cleanup may itself submit work to another queue.
    dap_proc_queue_item_t *l_item;
    while ((l_item = s_proc_queue_pull(l_thread, NULL))) {
        if (l_item->drop)
            l_item->drop(l_item->callback_arg);
        DAP_DELETE(l_item);
    }
    pthread_cond_destroy(&l_thread->queue_event);
    pthread_mutex_destroy(&l_thread->queue_lock);
    return 0;
}

struct timer_arg {
    dap_proc_thread_t *thread;
    dap_thread_timer_callback_t callback, drop;
    void *callback_arg;
    uint64_t timeout_ms, proc_generation;
    atomic_uint refs;
    bool oneshot;
    dap_queue_msg_priority_t priority;
    unsigned handoff_failures;
};

static void s_timer_arg_release(void *a_arg)
{
    struct timer_arg *l_arg = a_arg;
    if (atomic_fetch_sub_explicit(&l_arg->refs, 1, memory_order_acq_rel) == 1) {
        if (l_arg->drop)
            l_arg->drop(l_arg->callback_arg);
        DAP_DELETE(l_arg);
    }
}

static bool s_thread_timer_callback(void *a_arg)
{
    struct timer_arg *l_arg = a_arg;
    l_arg->callback(l_arg->callback_arg);
    if (l_arg->oneshot)
        l_arg->drop = NULL;
    s_timer_arg_release(l_arg);
    return false;
}

static bool s_timer_callback(void *a_arg)
{
    struct timer_arg *l_arg = a_arg;
    atomic_fetch_add_explicit(&l_arg->refs, 1, memory_order_relaxed);
    pthread_mutex_lock(&s_proc_lifecycle_lock);
    int l_ret = l_arg->proc_generation == s_proc_generation
        ? s_proc_callback_add_locked(l_arg->thread, s_thread_timer_callback, l_arg, l_arg->priority, s_timer_arg_release)
        : ECANCELED;
    pthread_mutex_unlock(&s_proc_lifecycle_lock);
    if (!l_ret) {
        l_arg->handoff_failures = 0;
        return !l_arg->oneshot;
    }
    log_it(L_WARNING, "Can't deliver timer callback to processor: error %d", l_ret);
    s_timer_arg_release(l_arg);
    // Retry a transient allocation failure on this same timer; a stopped proc
    // is terminal. Bounds also prevent a one-shot from pinning its arg forever.
    return l_ret == ENOMEM && ++l_arg->handoff_failures < 3;
}

static void s_timer_start_on_worker(void *a_arg)
{
    struct timer_arg *l_arg = a_arg;
    pthread_mutex_lock(&s_proc_lifecycle_lock);
    bool l_accepting = l_arg->proc_generation == s_proc_generation && l_arg->thread->queue_accepting;
    pthread_mutex_unlock(&s_proc_lifecycle_lock);
    dap_events_socket_uuid_t l_uuid;
    int l_ret = l_accepting
        ? dap_timerfd_start_on_worker_ex(dap_worker_get_current(), l_arg->timeout_ms, s_timer_callback,
                                         l_arg, s_timer_arg_release, &l_uuid)
        : ECANCELED;
    if (l_ret) {
        log_it(L_WARNING, "Can't arm processor timer: error %d", l_ret);
        s_timer_arg_release(l_arg);
    }
}

int dap_proc_thread_timer_add_pri_ex(dap_proc_thread_t *a_thread, dap_thread_timer_callback_t a_callback, void *a_arg,
                                    uint64_t a_timeout_ms, bool a_oneshot, dap_queue_msg_priority_t a_priority,
                                    dap_thread_timer_callback_t a_drop)
{
    if (!a_callback || !a_timeout_ms || a_priority < DAP_QUEUE_MSG_PRIORITY_MIN || a_priority > DAP_QUEUE_MSG_PRIORITY_MAX)
        return EINVAL;
    struct timer_arg *l_arg = DAP_NEW_Z(struct timer_arg);
    if (!l_arg)
        return ENOMEM;
    *l_arg = (struct timer_arg){ .callback = a_callback, .drop = a_drop, .callback_arg = a_arg, .timeout_ms = a_timeout_ms,
                                .oneshot = a_oneshot, .priority = a_priority };
    atomic_init(&l_arg->refs, 1);
    pthread_mutex_lock(&s_proc_lifecycle_lock);
    l_arg->thread = a_thread ? a_thread : dap_proc_thread_get_auto();
    l_arg->proc_generation = s_proc_generation;
    dap_worker_t *l_worker = l_arg->thread && l_arg->thread->queue_accepting
        ? dap_events_worker_get(l_arg->thread->context->cpu_id) : NULL;
    int l_ret = l_worker ? dap_worker_exec_callback_on_ex(l_worker, s_timer_start_on_worker, l_arg, s_timer_arg_release) : ECANCELED;
    pthread_mutex_unlock(&s_proc_lifecycle_lock);
    if (l_ret)
        DAP_DELETE(l_arg);
    return l_ret;
}

int dap_proc_thread_timer_add_pri(dap_proc_thread_t *a_thread, dap_thread_timer_callback_t a_callback, void *a_callback_arg,
                                  uint64_t a_timeout_ms, bool a_oneshot, dap_queue_msg_priority_t a_priority)
{
    return dap_proc_thread_timer_add_pri_ex(a_thread, a_callback, a_callback_arg, a_timeout_ms, a_oneshot, a_priority, NULL);
}
