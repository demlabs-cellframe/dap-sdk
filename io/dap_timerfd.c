/*
 * Authors:
 * Alexander Lysikov <alexander.lysikov@demlabs.net>
 * Dmitriy Gerasimov <dmitriy.gerasimov@demlabs.net>
 * DeM Labs Ltd.   https://demlabs.net
 * Copyright  (c) 2021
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

#include <stdint.h>
#include <stdbool.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>
#include <inttypes.h>

#ifdef DAP_OS_WINDOWS
#include <winsock2.h>
#endif

#include "dap_common.h"
#include "dap_events.h"
#include "dap_worker.h"
#include "dap_events_socket.h"
#include "dap_timerfd.h"
#include "dap_context.h"

#define LOG_TAG "dap_timerfd"
static void s_es_callback_timer(struct dap_events_socket *a_es);

static bool l_debug_timer = false;

#ifdef DAP_OS_WINDOWS
    static HANDLE hTimerQueue = NULL;
#endif

/**
 * @brief dap_events_socket_init Init clients module
 * @return Zero if ok others if no
 */
int dap_timerfd_init()
{
#ifdef DAP_OS_WINDOWS
        hTimerQueue = CreateTimerQueue();
        if (!hTimerQueue) {
            log_it(L_CRITICAL, "Timer queue failed, err %lu", GetLastError());
            return -4;
        }
#endif
    log_it(L_NOTICE, "Initialized timerfd");
    return 0;
}

/**
 * @brief dap_timerfd_start
 * @param a_timeout_ms
 * @param a_callback
 * @return new allocated dap_timerfd_t structure or NULL if error
 */
dap_timerfd_t* dap_timerfd_start(uint64_t a_timeout_ms, dap_timerfd_callback_t a_callback, void *a_callback_arg)
{
    return dap_timerfd_start_on_worker(dap_events_worker_get_auto(), a_timeout_ms, a_callback, a_callback_arg);
}

#ifdef DAP_OS_WINDOWS
static void CALLBACK s_windows_timer_callback(void *a_arg, UNUSED_ARG BOOLEAN a_flag)
{
    dap_timerfd_t *l_timerfd = a_arg;
#ifdef DAP_EVENTS_CAPS_IOCP
    // The aligned pointer keys for ordinary wakes cannot be mistaken for this
    // tagged UUID. No allocation or timer pointer is queued.
    if (!PostQueuedCompletionStatus(l_timerfd->worker->context->iocp, l_timerfd->arm_generation,
                                    ((ULONG_PTR)l_timerfd->esocket_uuid << 1) | DAP_IOCP_TIMER_TICK, NULL))
        log_it(L_ERROR, "Can't post timer completion: %lu", GetLastError());
#else
    char l_signal = 0;
    if (dap_sendto(l_timerfd->events_socket->socket, l_timerfd->port, &l_signal, sizeof(l_signal)) == SOCKET_ERROR)
        log_it(L_ERROR, "Can't post timer event: %d", WSAGetLastError());
#endif
}

static int s_windows_timer_arm(dap_timerfd_t *a_timer)
{
    if (a_timer->timeout_ms > UINT32_MAX)
        return EINVAL;
#ifdef DAP_EVENTS_CAPS_IOCP
    if ((uint64_t)a_timer->esocket_uuid > ((ULONG_PTR)-1 >> 1))
        return EOVERFLOW;
    if (!a_timer->arm_generation)
        a_timer->arm_generation = 1;
#endif
    return CreateTimerQueueTimer(&a_timer->th, hTimerQueue, s_windows_timer_callback,
                                 a_timer, (DWORD)a_timer->timeout_ms, 0, WT_EXECUTEONLYONCE) ? 0 : (int)GetLastError();
}
#endif

static void s_timerfd_delete_callback(dap_events_socket_t *a_es, UNUSED_ARG void *a_arg)
{
    dap_timerfd_t *l_timer = a_es->_inheritor;
#ifdef DAP_OS_WINDOWS
    // The timer-queue thread may still be posting to the reactor. No timer
    // storage can be freed until it finishes. Its IOCP payload is UUID-only.
    if (l_timer->th) {
        DeleteTimerQueueTimer(hTimerQueue, l_timer->th, INVALID_HANDLE_VALUE);
        l_timer->th = NULL;
    }
#endif
    dap_worker_callback_t l_drop = l_timer->callback_arg_delete;
    l_timer->callback_arg_delete = NULL;
    if (l_drop)
        l_drop(l_timer->callback_arg);
}

static int s_timerfd_attach(dap_worker_t *a_worker, dap_timerfd_t *a_timer)
{
    a_timer->worker = a_worker;
    return dap_worker_add_events_socket_unsafe(a_worker, a_timer->events_socket);
}

static void s_timerfd_discard_legacy(void *a_arg)
{
    dap_timerfd_t *l_timer = a_arg;
    dap_events_socket_delete_unsafe(l_timer->events_socket, false);
}

static void s_timerfd_close_legacy(void *a_arg)
{
    dap_timerfd_t *l_timer = a_arg;
    // Unlike the checked UUID API, an old caller may still read the returned
    // pointer at shutdown. Close its descriptor without freeing the handle.
    dap_events_socket_descriptor_close(l_timer->events_socket);
    l_timer->events_socket->flags |= DAP_SOCK_SIGNAL_CLOSE;
}

static void s_timerfd_attach_legacy(void *a_arg)
{
    dap_timerfd_t *l_timer = a_arg;
    int l_ret = s_timerfd_attach(dap_worker_get_current(), l_timer);
    if (l_ret) {
        s_timerfd_close_legacy(l_timer);
        log_it(L_WARNING, "Can't register legacy timer "DAP_FORMAT_ESOCKET_UUID": error %d", l_timer->esocket_uuid, l_ret);
    }
}

#ifdef DAP_OS_WINDOWS
// Used by direct owner registration and by the legacy worker add queue.
int dap_timerfd_arm_on_worker_unsafe(dap_timerfd_t *a_timer)
{
    return s_windows_timer_arm(a_timer);
}
#endif


/**
 * @brief dap_timerfd_start_on_worker
 * @param a_worker
 * @param a_timeout_ms
 * @param a_callback
 * @param a_callback_arg
 * @return
 */
dap_timerfd_t* dap_timerfd_start_on_worker(dap_worker_t * a_worker, uint64_t a_timeout_ms, dap_timerfd_callback_t a_callback, void *a_callback_arg)
{
    if (!a_worker)
        return NULL;
    dap_timerfd_t* l_timerfd = dap_timerfd_create( a_timeout_ms, a_callback, a_callback_arg);
    if (!l_timerfd) {
        log_it(L_CRITICAL,"Can't create timer");
        return NULL;
    }
    l_timerfd->worker = a_worker;
    if (dap_worker_get_current() == a_worker) {
        if (s_timerfd_attach(a_worker, l_timerfd)) {
            dap_events_socket_delete_unsafe(l_timerfd->events_socket, false);
            return NULL;
        }
    } else {
        // Legacy async start returns a reactor-owned pointer. Use the checked
        // owner/UUID API where registration and lifetime must be known.
        if (dap_worker_exec_callback_on_ex(a_worker, s_timerfd_attach_legacy, l_timerfd, s_timerfd_close_legacy)) {
            s_timerfd_discard_legacy(l_timerfd);
            return NULL;
        }
    }
    return l_timerfd;
}

int dap_timerfd_start_on_worker_ex(dap_worker_t *a_worker, uint64_t a_timeout_ms, dap_timerfd_callback_t a_callback,
                                   void *a_arg, dap_worker_callback_t a_drop, dap_events_socket_uuid_t *a_uuid)
{
    if (a_uuid)
        *a_uuid = 0;
    if (!a_worker || !a_callback || !a_timeout_ms || !a_uuid)
        return EINVAL;
    if (dap_worker_get_current() != a_worker)
        return EPERM;
    if (a_worker->context->signal_exit)
        return ECANCELED;
    dap_timerfd_t *l_timer = dap_timerfd_create(a_timeout_ms, a_callback, a_arg);
    if (!l_timer)
        return errno ? errno : EIO;
    int l_ret = s_timerfd_attach(a_worker, l_timer);
    if (l_ret) {
        dap_events_socket_delete_unsafe(l_timer->events_socket, false);
        return l_ret;
    }
    l_timer->managed = true;
    l_timer->callback_arg_delete = a_drop;
    *a_uuid = l_timer->esocket_uuid;
    return 0;
}

/**
 * @brief dap_timerfd_create
 * @param a_timeout_ms
 * @param a_callback
 * @param a_callback_arg
 * @return
 */
dap_timerfd_t* dap_timerfd_create(uint64_t a_timeout_ms, dap_timerfd_callback_t a_callback, void *a_callback_arg)
{
    if (!a_timeout_ms || !a_callback) {
        errno = EINVAL;
        return NULL;
    }
    dap_timerfd_t *l_timerfd = DAP_NEW_Z(dap_timerfd_t);
    if (!l_timerfd) {
        errno = ENOMEM;
        return NULL;
    }

    dap_events_socket_callbacks_t l_s_callbacks = {
        .timer_callback = s_es_callback_timer,
        .delete_callback = s_timerfd_delete_callback
    };

    dap_events_socket_t *l_events_socket = dap_events_socket_wrap_no_add(INVALID_SOCKET, &l_s_callbacks);
    if (!l_events_socket) {
        DAP_DELETE(l_timerfd);
        errno = ENOMEM;
        return NULL;
    }
    l_events_socket->type = DESCRIPTOR_TYPE_TIMER;

    // pass l_timerfd to events_socket
    l_events_socket->_inheritor = l_timerfd;

    // fill out dap_timerfd_t structure
    l_timerfd->timeout_ms       = a_timeout_ms;
    l_timerfd->callback         = a_callback;
    l_timerfd->callback_arg     = a_callback_arg;
    l_timerfd->events_socket    = l_events_socket;
    l_timerfd->esocket_uuid     = l_events_socket->uuid;

#if defined DAP_OS_LINUX
    struct itimerspec l_ts;
    int l_tfd = timerfd_create(CLOCK_MONOTONIC, TFD_NONBLOCK | TFD_CLOEXEC);
    if (l_tfd == -1) {
        int l_errno = errno;
        log_it(L_WARNING, "timerfd_create failed: %s", dap_strerror(l_errno));
        dap_events_socket_delete_unsafe(l_events_socket, false);
        errno = l_errno;
        return NULL;
    }
    l_events_socket->socket = l_tfd;
    // repeat never
    l_ts.it_interval.tv_sec = 0;
    l_ts.it_interval.tv_nsec = 0;
    // timeout for timer
    l_ts.it_value.tv_sec = a_timeout_ms / 1000;
    l_ts.it_value.tv_nsec = (a_timeout_ms % 1000) * 1000000;
    if (timerfd_settime(l_tfd, 0, &l_ts, NULL) < 0) {
        int l_errno = errno;
        log_it(L_WARNING, "timerfd_settime failed: %s", dap_strerror(l_errno));
        dap_events_socket_delete_unsafe(l_events_socket, false);
        errno = l_errno;
        return NULL;
    }
#elif defined (DAP_OS_BSD)
    l_events_socket->flags = 0;
    l_events_socket->kqueue_base_flags = EV_ONESHOT;
    l_events_socket->kqueue_base_filter = EVFILT_TIMER;
    l_events_socket->socket = arc4random();
#ifdef DAP_OS_DARWIN
    // We have all timers not critical accurate but more power safe
    l_events_socket->kqueue_base_fflags = 0U;
#else
    l_events_socket->kqueue_base_fflags = NOTE_MSECONDS;
#endif
    l_events_socket->kqueue_data = (int64_t)a_timeout_ms;

#elif defined (DAP_OS_WINDOWS)
#ifdef DAP_EVENTS_CAPS_WEPOLL
    SOCKET l_tfd = socket(AF_INET, SOCK_DGRAM, 0);
    l_events_socket->socket = l_tfd;
    struct sockaddr_in l_addr = { .sin_family = AF_INET, .sin_addr = {{ .S_addr = htonl(INADDR_LOOPBACK) }} };
    int l_addr_size = sizeof(l_addr);
    unsigned long l_mode = 1;
    if (l_tfd == INVALID_SOCKET || ioctlsocket(l_tfd, FIONBIO, &l_mode) ||
            bind(l_tfd, (struct sockaddr *)&l_addr, sizeof(l_addr)) ||
            getsockname(l_tfd, (struct sockaddr *)&l_addr, &l_addr_size)) {
        int l_errno = WSAGetLastError();
        dap_events_socket_delete_unsafe(l_events_socket, false);
        errno = l_errno;
        return NULL;
    }
    l_timerfd->port = l_addr.sin_port;
#endif
#endif
    debug_if(g_debug_reactor, L_DEBUG, "Create timer on socket "DAP_FORMAT_ESOCKET_UUID, l_timerfd->events_socket->uuid);
#if defined (DAP_OS_LINUX)    
    l_timerfd->tfd = l_tfd;
#endif
    return l_timerfd;
}

static int s_timerfd_reset(dap_timerfd_t *a_timerfd)
{
    if (!a_timerfd || !a_timerfd->events_socket->context)
        return EINVAL;
    debug_if(g_debug_reactor, L_DEBUG, "Reset timer on socket "DAP_FORMAT_ESOCKET_UUID, a_timerfd->esocket_uuid);
#if defined DAP_OS_LINUX
    struct itimerspec l_ts = { .it_value = { a_timerfd->timeout_ms / 1000,
                                            (a_timerfd->timeout_ms % 1000) * 1000000 } };
    return timerfd_settime(a_timerfd->tfd, 0, &l_ts, NULL) < 0 ? errno : 0;
#elif defined DAP_OS_BSD
    dap_events_socket_t *l_es = a_timerfd->events_socket;
    struct kevent l_event;
    EV_SET(&l_event, l_es->socket, EVFILT_TIMER, l_es->kqueue_base_flags | EV_ADD,
           l_es->kqueue_base_fflags, l_es->kqueue_data, l_es);
    return kevent(l_es->context->kqueue_fd, &l_event, 1, NULL, 0, NULL) < 0 ? errno : 0;
#elif defined DAP_OS_WINDOWS
    // An expired one-shot cannot be reliably reset with ChangeTimerQueueTimer.
    if (!DeleteTimerQueueTimer(hTimerQueue, a_timerfd->th, INVALID_HANDLE_VALUE))
        return (int)GetLastError();
    a_timerfd->th = NULL;
#ifdef DAP_EVENTS_CAPS_IOCP
    // Ignore any tick already posted before this reset, including one in the
    // reactor's current batch, by comparing its generation on delivery.
    ++a_timerfd->arm_generation;
#endif
    return s_windows_timer_arm(a_timerfd);
#else
#error "No timer reset realization for your platform"
#endif
}

void dap_timerfd_reset_unsafe(dap_timerfd_t *a_timerfd)
{
    int l_ret = s_timerfd_reset(a_timerfd);
    if (l_ret)
        log_it(L_WARNING, "Can't reset timer: error %d", l_ret);
}

/**
 * @brief s_es_callback_timer
 * @param a_event_sock
 */
static void s_es_callback_timer(struct dap_events_socket *a_event_sock)
{
    dap_timerfd_t *l_timer_fd = a_event_sock->_inheritor;
    if(!l_timer_fd)
        return;
    // run user's callback
    debug_if(g_debug_reactor, L_DEBUG, "Call timer cb on socket "DAP_FORMAT_ESOCKET_UUID, a_event_sock->uuid);
    l_timer_fd->in_callback = true;
    bool l_repeat = !(a_event_sock->flags & DAP_SOCK_SIGNAL_CLOSE) && !a_event_sock->context->signal_exit &&
                    l_timer_fd->callback(l_timer_fd->callback_arg);
    l_timer_fd->in_callback = false;
    if (l_repeat && !(a_event_sock->flags & DAP_SOCK_SIGNAL_CLOSE)) {
        int l_ret = s_timerfd_reset(l_timer_fd);
        if (!l_ret)
            return;
        log_it(L_WARNING, "Can't rearm timer "DAP_FORMAT_ESOCKET_UUID": error %d", a_event_sock->uuid, l_ret);
    }
#if defined DAP_EVENTS_CAPS_KQUEUE
    a_event_sock->kqueue_base_filter = EVFILT_EMPTY;
#endif
    a_event_sock->flags |= DAP_SOCK_SIGNAL_CLOSE;
}

/**
 * @brief s_timerfd_reset_worker_callback
 * @param a_worker
 * @param a_arg
 */
static void s_timerfd_reset_worker_callback(void *a_arg)
{
    assert(a_arg);
    dap_events_socket_uuid_t *l_uuid = a_arg;
    dap_worker_t *l_worker = dap_worker_get_current();
    dap_events_socket_t *l_sock = dap_context_find(l_worker->context, *l_uuid);
    if (l_sock && l_sock->type == DESCRIPTOR_TYPE_TIMER)
        dap_timerfd_reset_unsafe(l_sock->_inheritor);
    DAP_DELETE(l_uuid);
}

/**
 * @brief dap_timerfd_reset
 * @param a_tfd
 */
void dap_timerfd_reset_mt(dap_worker_t *a_worker, dap_events_socket_uuid_t a_uuid)
{
    if (!a_worker || !a_uuid)
        return;
    dap_events_socket_uuid_t *l_uuid = DAP_DUP(&a_uuid);
    if (!l_uuid || dap_worker_exec_callback_on_ex(a_worker, s_timerfd_reset_worker_callback, l_uuid, free))
        DAP_DELETE(l_uuid);
}

/**
 * @brief dap_timerfd_stop
 * @param a_tfd
 * @param a_callback
 */
void dap_timerfd_delete_unsafe(dap_timerfd_t *a_timerfd)
{
    if (!a_timerfd || !a_timerfd->events_socket)
        return; 
    debug_if(g_debug_reactor, L_DEBUG, "Remove timer on socket "DAP_FORMAT_ESOCKET_UUID, a_timerfd->events_socket->uuid);
    if (a_timerfd->in_callback || !a_timerfd->events_socket->context)
        a_timerfd->events_socket->flags |= DAP_SOCK_SIGNAL_CLOSE;
    else
        dap_events_socket_remove_and_delete_unsafe(a_timerfd->events_socket, false);
}

int dap_timerfd_delete_on_worker_unsafe(dap_worker_t *a_worker, dap_events_socket_uuid_t a_uuid)
{
    if (!a_worker || !a_uuid)
        return EINVAL;
    if (dap_worker_get_current() != a_worker)
        return EPERM;
    dap_events_socket_t *l_socket = dap_context_find(a_worker->context, a_uuid);
    if (!l_socket)
        return ENOENT;
    if (l_socket->type != DESCRIPTOR_TYPE_TIMER)
        return EINVAL;
    dap_timerfd_delete_unsafe(l_socket->_inheritor);
    return 0;
}

static void s_timerfd_delete_worker_callback(void *a_arg)
{
    dap_timerfd_delete_on_worker_unsafe(dap_worker_get_current(), *(dap_events_socket_uuid_t *)a_arg);
    DAP_DELETE(a_arg);
}

void dap_timerfd_delete_mt(dap_worker_t *a_worker, dap_events_socket_uuid_t a_uuid)
{
    if (!a_worker || !a_uuid)
        return;
    dap_events_socket_uuid_t *l_uuid = DAP_DUP(&a_uuid);
    if (!l_uuid || dap_worker_exec_callback_on_ex(a_worker, s_timerfd_delete_worker_callback, l_uuid, free))
        DAP_DELETE(l_uuid);
}
