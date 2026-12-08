#include "dap_common.h"
#include "dap_context.h"
#include "dap_events.h"
#include "dap_timerfd.h"
#include "dap_worker.h"

#ifdef DAP_OS_LINUX
#define CHECK(condition) do { if (!(condition)) { \
    fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #condition); abort(); \
} } while (0)

static atomic_uint s_runs, s_drops, s_proc_runs, s_proc_drops;
static pthread_mutex_t s_gate_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t s_gate_cond = PTHREAD_COND_INITIALIZER;
static bool s_gate_entered, s_gate_open;
static unsigned s_worker_drops;

static void s_count(void *a_arg)
{
    atomic_fetch_add((atomic_uint *)a_arg, 1);
}

static bool s_oneshot(void *a_arg)
{
    s_count(a_arg);
    return false;
}

static bool s_self_delete(void *a_arg)
{
    CHECK(!dap_timerfd_delete_on_worker_unsafe(dap_worker_get_current(), *(dap_events_socket_uuid_t *)a_arg));
    return true; // cancellation must take priority over rearming
}

static void s_count_timer_drop(UNUSED_ARG void *a_arg)
{
    s_count(&s_drops);
}

static void s_count_proc_drop(UNUSED_ARG void *a_arg)
{
    s_count(&s_proc_drops);
}

static void s_start_and_cancel(UNUSED_ARG void *a_arg)
{
    static dap_events_socket_uuid_t s_self_uuid;
    dap_worker_t *l_worker = dap_worker_get_current();
    dap_events_socket_uuid_t l_uuid = 1;
    CHECK(dap_timerfd_start_on_worker_ex(l_worker, 0, s_oneshot, &s_runs, s_count_timer_drop, &l_uuid) == EINVAL);
    CHECK(!l_uuid);
    CHECK(!dap_timerfd_start_on_worker_ex(l_worker, 60000, s_oneshot, &s_runs, s_count_timer_drop, &l_uuid));
    CHECK(!dap_timerfd_delete_on_worker_unsafe(l_worker, l_uuid));
    CHECK(dap_timerfd_delete_on_worker_unsafe(l_worker, l_uuid) == ENOENT);
    CHECK(!dap_timerfd_start_on_worker_ex(l_worker, 10, s_oneshot, &s_runs, s_count_timer_drop, &l_uuid));
    CHECK(!dap_timerfd_start_on_worker_ex(l_worker, 10, s_self_delete, &s_self_uuid, s_count_timer_drop, &s_self_uuid));
}

static void s_block_worker(UNUSED_ARG void *a_arg)
{
    pthread_mutex_lock(&s_gate_lock);
    s_gate_entered = true;
    pthread_cond_signal(&s_gate_cond);
    while (!s_gate_open)
        pthread_cond_wait(&s_gate_cond, &s_gate_lock);
    pthread_mutex_unlock(&s_gate_lock);
    // Consume the already signaled exit before returning to queued work;
    // the test does not depend on the reactor's descriptor selection order.
    dap_events_socket_event_proc_input_unsafe(dap_worker_get_current()->context->event_exit);
}

static void s_count_worker_drop(UNUSED_ARG void *a_arg)
{
    ++s_worker_drops;
}

static void s_delivery_test(void)
{
    CHECK(!dap_events_init(1, 0));
    CHECK(!dap_events_start());
    dap_worker_t *l_worker = dap_events_worker_get(0);
    dap_events_socket_uuid_t l_uuid = 1;
    CHECK(dap_timerfd_start_on_worker_ex(l_worker, 10, s_oneshot, &s_runs, s_count_timer_drop, &l_uuid) == EPERM);
    CHECK(!l_uuid && !atomic_load(&s_drops));
    CHECK(!dap_worker_exec_callback_on_ex(l_worker, s_start_and_cancel, NULL, NULL));
    CHECK(!dap_proc_thread_timer_add_pri_ex(NULL, s_count, &s_proc_runs, 10, true,
                                            DAP_QUEUE_MSG_PRIORITY_NORMAL, s_count_proc_drop));
    for (unsigned i = 0; i < 500 && (atomic_load(&s_drops) < 3 || !atomic_load(&s_proc_runs)); ++i)
        usleep(10000);
    CHECK(atomic_load(&s_runs) == 1 && atomic_load(&s_drops) == 3);
    CHECK(atomic_load(&s_proc_runs) == 1 && !atomic_load(&s_proc_drops));

    CHECK(!dap_proc_thread_timer_add_pri_ex(NULL, s_count, &s_proc_runs, 60000, true,
                                            DAP_QUEUE_MSG_PRIORITY_NORMAL, s_count_proc_drop));
    CHECK(!dap_worker_exec_callback_on_ex(l_worker, s_block_worker, NULL, NULL));
    pthread_mutex_lock(&s_gate_lock);
    while (!s_gate_entered)
        pthread_cond_wait(&s_gate_cond, &s_gate_lock);
    CHECK(!dap_worker_exec_callback_on_ex(l_worker, s_count, &s_runs, s_count_worker_drop));
    dap_events_stop_all();
    s_gate_open = true;
    pthread_cond_signal(&s_gate_cond);
    pthread_mutex_unlock(&s_gate_lock);
    CHECK(!dap_events_wait());
    CHECK(s_worker_drops == 1 && atomic_load(&s_runs) == 1);
    CHECK(atomic_load(&s_proc_drops) == 1 && atomic_load(&s_proc_runs) == 1);
    CHECK(dap_worker_exec_callback_on_ex(l_worker, s_count, &s_runs, s_count_worker_drop) == ECANCELED);
    CHECK(s_worker_drops == 1);
    dap_proc_thread_deinit();
}
#endif

int main(void)
{
#ifdef DAP_OS_LINUX
    s_delivery_test();
#endif
    return 0;
}

