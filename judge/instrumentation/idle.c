#define _DEFAULT_SOURCE
#define _POSIX_C_SOURCE 200809L
#include "idle.h"
#include "evidence.h"
#include "registry.h"

#include <errno.h>
#include <inttypes.h>
#include <pthread.h>
#include <sched.h>
#include <stdatomic.h>
#include <time.h>
#include <unistd.h>

#define NS_PER_SEC UINT64_C(1000000000)
#define NS_PER_MS UINT64_C(1000000)

enum wait_api {
    SLEEP_API, USLEEP_API, YIELD_API, NANOSLEEP_API, CLOCK_NANOSLEEP_API,
    COND_WAIT_API, COND_TIMEDWAIT_API, WAIT_API_COUNT
};

static const char *const wait_names[] = {
    "sleep", "usleep", "sched_yield", "nanosleep", "clock_nanosleep",
    "pthread_cond_wait", "pthread_cond_timedwait"
};

struct wait_counts {
    _Atomic uint64_t student, unknown;
};

static struct wait_counts calls[WAIT_API_COUNT];
static _Atomic bool issue_recorded, wait_closed;
static pthread_mutex_t issue_lock = PTHREAD_MUTEX_INITIALIZER;
static uint64_t idle_windows;

static void count_call(_Atomic uint64_t *count)
{
    uint64_t current = atomic_load_explicit(count, memory_order_relaxed);
    while (current < UINT64_MAX &&
           !atomic_compare_exchange_weak_explicit(count, &current, current + 1,
                                                  memory_order_relaxed, memory_order_relaxed))
        continue;
}

static void observe_wait(enum wait_api api)
{
    if (!judge_lifecycle_enabled() || atomic_load_explicit(&wait_closed, memory_order_acquire))
        return;

    int original_errno = errno;
    struct judge_wait_caller caller = judge_wait_caller();
    if (caller.student && (api == SLEEP_API || api == USLEEP_API || api == YIELD_API) &&
        !atomic_load_explicit(&issue_recorded, memory_order_acquire)) {
        struct event frame = {0};
        int previous;
        if (pthread_setcancelstate(PTHREAD_CANCEL_DISABLE, &previous) ||
            pthread_mutex_lock(&issue_lock))
            evidence_failure();
        if (!atomic_load_explicit(&wait_closed, memory_order_relaxed)) {
            count_call(&calls[api].student);
            if (!atomic_load_explicit(&issue_recorded, memory_order_relaxed)) {
                evidence_prepare(&frame, false, "wait_issue",
                                 ",\"idle_protocol\":1,\"check\":\"C4\",\"wait_api\":\"%s\""
                                 ",\"provenance\":\"student\",\"thread\":%" PRIu64 ",\"pool\":%" PRIu64,
                                 wait_names[api], caller.thread, caller.pool);
                atomic_store_explicit(&issue_recorded, true, memory_order_release);
            }
        }
        if (pthread_mutex_unlock(&issue_lock))
            evidence_failure();
        evidence_send(&frame);
        if (pthread_setcancelstate(previous, NULL))
            evidence_failure();
    } else
        count_call(caller.student ? &calls[api].student : &calls[api].unknown);
    errno = original_errno;
}

/* The trusted link redirects only candidate-object references. Kitchen,
   Delay, Gate and Driver waits use their original entry points, even when
   called on the same physical thread as student code. */
unsigned int judge_student_sleep(unsigned int seconds)
{
    observe_wait(SLEEP_API);
    return sleep(seconds);
}

int judge_student_usleep(useconds_t duration)
{
    observe_wait(USLEEP_API);
    return usleep(duration);
}

int judge_student_sched_yield(void)
{
    observe_wait(YIELD_API);
    return sched_yield();
}

int judge_student_nanosleep(const struct timespec *duration, struct timespec *remaining)
{
    observe_wait(NANOSLEEP_API);
    return nanosleep(duration, remaining);
}

int judge_student_clock_nanosleep(clockid_t clock_id, int flags,
                                 const struct timespec *duration, struct timespec *remaining)
{
    observe_wait(CLOCK_NANOSLEEP_API);
    return clock_nanosleep(clock_id, flags, duration, remaining);
}

int judge_student_pthread_cond_wait(pthread_cond_t *cond, pthread_mutex_t *mutex)
{
    observe_wait(COND_WAIT_API);
    return pthread_cond_wait(cond, mutex);
}

int judge_student_pthread_cond_timedwait(pthread_cond_t *cond, pthread_mutex_t *mutex,
                                        const struct timespec *deadline)
{
    observe_wait(COND_TIMEDWAIT_API);
    return pthread_cond_timedwait(cond, mutex, deadline);
}

void judge_idle_wait_summary(void)
{
    if (!judge_lifecycle_enabled())
        return;

    if (pthread_mutex_lock(&issue_lock))
        evidence_failure();
    atomic_store_explicit(&wait_closed, true, memory_order_release);
    if (pthread_mutex_unlock(&issue_lock))
        evidence_failure();
    for (unsigned i = 0; i < WAIT_API_COUNT; ++i) {
        struct event frame;
        evidence_prepare(&frame, false, "wait_summary",
                         ",\"idle_protocol\":1,\"wait_api\":\"%s\",\"student\":%" PRIu64
                         ",\"unknown\":%" PRIu64, wait_names[i],
                         atomic_load_explicit(&calls[i].student, memory_order_relaxed),
                         atomic_load_explicit(&calls[i].unknown, memory_order_relaxed));
        evidence_send(&frame);
    }
}

static bool clock_ns(clockid_t clock_id, uint64_t *ns)
{
    struct timespec value;
    if (clock_gettime(clock_id, &value) || value.tv_sec < 0 || value.tv_nsec < 0 ||
        (uint64_t)value.tv_nsec >= NS_PER_SEC ||
        (uint64_t)value.tv_sec > (UINT64_MAX - (uint64_t)value.tv_nsec) / NS_PER_SEC)
        return false;

    *ns = (uint64_t)value.tv_sec * NS_PER_SEC + (uint64_t)value.tv_nsec;
    return true;
}

static bool idle_sleep(uint64_t start, uint64_t duration, uint64_t *interruptions)
{
    if (duration > UINT64_MAX - start)
        return false;
    uint64_t deadline = start + duration;
    struct timespec until = {(time_t)(deadline / NS_PER_SEC), (long)(deadline % NS_PER_SEC)};
    if (until.tv_sec < 0 || (uint64_t)until.tv_sec != deadline / NS_PER_SEC)
        return false;
    int error;
    while ((error = clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &until, NULL)) == EINTR) {
        if (*interruptions != UINT64_MAX)
            ++*interruptions;
    }
    return error == 0;
}

struct idle_window {
    uint64_t settle_start_ns, wall_start_ns, wall_end_ns, wall_delta_ns;
    uint64_t cpu_start_ns, cpu_end_ns, cpu_delta_ns, interruptions;
    uint64_t workers, members;
    bool no_work, stable_membership;
};

static const char *measure(struct idle_window *window, const uint64_t *pools, size_t count)
{
    struct judge_idle_snapshot initial = judge_idle_snapshot(pools, count);
    if (!clock_ns(CLOCK_MONOTONIC, &window->settle_start_ns))
        return "clock";
    if (!idle_sleep(window->settle_start_ns, JUDGE_IDLE_SETTLE_MS * NS_PER_MS, &window->interruptions))
        return "sleep";

    struct judge_idle_snapshot start = judge_idle_snapshot(pools, count);
    window->workers = start.workers;
    window->members = start.members;
    if (!clock_ns(CLOCK_MONOTONIC, &window->wall_start_ns) ||
        !clock_ns(CLOCK_PROCESS_CPUTIME_ID, &window->cpu_start_ns))
        return "clock";
    if (!idle_sleep(window->wall_start_ns, JUDGE_IDLE_MEASURE_MS * NS_PER_MS, &window->interruptions))
        return "sleep";
    if (!clock_ns(CLOCK_PROCESS_CPUTIME_ID, &window->cpu_end_ns) ||
        !clock_ns(CLOCK_MONOTONIC, &window->wall_end_ns) ||
        window->wall_end_ns < window->wall_start_ns ||
        window->cpu_end_ns < window->cpu_start_ns ||
        window->wall_start_ns < window->settle_start_ns ||
        window->wall_start_ns - window->settle_start_ns < JUDGE_IDLE_SETTLE_MS * NS_PER_MS ||
        window->wall_end_ns - window->wall_start_ns < JUDGE_IDLE_MEASURE_MS * NS_PER_MS)
        return "clock";

    struct judge_idle_snapshot end = judge_idle_snapshot(pools, count);
    window->wall_delta_ns = window->wall_end_ns - window->wall_start_ns;
    window->cpu_delta_ns = window->cpu_end_ns - window->cpu_start_ns;
    window->no_work = initial.no_work && start.no_work && end.no_work;
    window->stable_membership = start.stable_membership && end.stable_membership &&
                                initial.revision == start.revision &&
                                start.revision == end.revision;
    if (!window->no_work)
        return "active_work";
    return window->stable_membership ? "measured" : "membership";
}

uint64_t judge_idle_measure(const char *scenario, const uint64_t *pools,
                            size_t count, bool after_sync)
{
    if (!judge_lifecycle_enabled() || !scenario || count < 1 || count > 2 ||
        !pools[0] || (count == 2 && (!pools[1] || pools[1] == pools[0])) ||
        idle_windows == UINT64_MAX)
        evidence_failure();

    uint64_t id = ++idle_windows;
    struct idle_window window = {0};
    const char *reason = measure(&window, pools, count);
    struct event frame;
    evidence_prepare(&frame, false, "idle_window",
                     ",\"idle_protocol\":1,\"provenance\":\"ta_driver\",\"scenario\":\"%s\",\"window\":%" PRIu64
                     ",\"pool_a\":%" PRIu64 ",\"pool_b\":%" PRIu64 ",\"idle_phase\":\"%s\""
                     ",\"settle_ms\":%d,\"measure_ms\":%d,\"settle_start_ns\":%" PRIu64
                     ",\"wall_start_ns\":%" PRIu64 ",\"wall_end_ns\":%" PRIu64 ",\"wall_delta_ns\":%" PRIu64
                     ",\"cpu_start_ns\":%" PRIu64 ",\"cpu_end_ns\":%" PRIu64 ",\"cpu_delta_ns\":%" PRIu64
                     ",\"interruptions\":%" PRIu64 ",\"workers\":%" PRIu64 ",\"members\":%" PRIu64
                     ",\"no_work\":%s,\"stable_membership\":%s,\"valid\":%s,\"reason\":\"%s\"",
                     scenario, id, pools[0], count == 2 ? pools[1] : 0,
                     after_sync ? "after_sync" : "before_work", JUDGE_IDLE_SETTLE_MS, JUDGE_IDLE_MEASURE_MS,
                     window.settle_start_ns, window.wall_start_ns, window.wall_end_ns, window.wall_delta_ns,
                     window.cpu_start_ns, window.cpu_end_ns, window.cpu_delta_ns, window.interruptions,
                     window.workers, window.members, window.no_work ? "true" : "false",
                     window.stable_membership ? "true" : "false",
                     window.no_work && window.stable_membership ? "true" : "false", reason);
    evidence_send(&frame);
    return id;
}

void judge_idle_wakeup(uint64_t window, uint64_t pool, bool success)
{
    if (!judge_lifecycle_enabled() || !window || window > idle_windows || !pool)
        evidence_failure();
    struct event frame;
    evidence_prepare(&frame, false, "idle_wakeup",
                     ",\"idle_protocol\":1,\"window\":%" PRIu64 ",\"pool\":%" PRIu64 ",\"success\":%s",
                     window, pool, success ? "true" : "false");
    evidence_send(&frame);
}
