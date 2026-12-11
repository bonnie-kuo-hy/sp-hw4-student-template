#define _POSIX_C_SOURCE 200809L
#include "evidence.h"

#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <limits.h>
#include <pthread.h>
#include <signal.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

enum { TRACE_CAP = 4096 };
static int evidence_fd = -1;
static const char *run_id;
static bool trace_enabled;
static _Atomic uint64_t sequence;
static _Atomic uint64_t trace_requested;
static pthread_mutex_t output_lock = PTHREAD_MUTEX_INITIALIZER;

_Noreturn void evidence_failure(void)
{
    /* A broken channel may also prevent an abort frame from being sent. */
    _Exit(121);
}

static uint64_t increment(_Atomic uint64_t *counter)
{
    uint64_t old = atomic_fetch_add_explicit(counter, 1, memory_order_relaxed);
    if (old == UINT64_MAX)
        evidence_failure();
    return old + 1;
}

void evidence_open(void)
{
    const char *fd = getenv("HW4_EVIDENCE_FD");
    const char *trace = getenv("HW4_TRACE");
    run_id = getenv("HW4_RUN_ID");
    if (!fd || !*fd || !run_id || !*run_id || strlen(run_id) > 64 ||
        strspn(run_id, "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_-")
            != strlen(run_id))
        evidence_failure();

    char *end;
    errno = 0;
    long number = strtol(fd, &end, 10);
    struct stat channel;
    if (errno || *end || number < 3 || number > INT_MAX ||
        fstat((int)number, &channel) != 0 || !S_ISFIFO(channel.st_mode) ||
        fcntl((int)number, F_SETFD, FD_CLOEXEC) != 0 ||
        signal(SIGPIPE, SIG_IGN) == SIG_ERR)
        evidence_failure();
    evidence_fd = (int)number;
    trace_enabled = trace && strcmp(trace, "1") == 0;
}

void evidence_prepare(struct event *event, bool trace, const char *type,
                      const char *fields, ...)
{
    event->length = 0;
    bool limit = false;
    if (trace) {
        if (!trace_enabled)
            return;
        uint64_t count = increment(&trace_requested);
        if (count > TRACE_CAP + 1)
            return;
        limit = count == TRACE_CAP + 1;
        if (limit)
            type = "trace_limit";
    }
    uint64_t seq = increment(&sequence);
    struct timespec now;
    if (clock_gettime(CLOCK_MONOTONIC, &now) != 0)
        evidence_failure();

    int prefix = snprintf(event->line, sizeof(event->line),
                          "{\"schema\":%d,\"policy\":\"%s\",\"run\":\"%s\",\"event\":\"%s\","
                          "\"seq\":%" PRIu64 ",\"mono_ns\":%" PRIu64,
                          HW4_EVIDENCE_SCHEMA, HW4_POLICY_VERSION, run_id, type, seq,
                          (uint64_t)now.tv_sec * UINT64_C(1000000000) +
                          (uint64_t)now.tv_nsec);
    if (prefix < 0 || (size_t)prefix >= sizeof(event->line))
        evidence_failure();
    va_list args;
    va_start(args, fields);
    int count = limit ? 0 : vsnprintf(event->line + prefix,
                                     sizeof(event->line) - (size_t)prefix, fields, args);
    va_end(args);
    if (count < 0 || (size_t)count + (size_t)prefix + 2 > sizeof(event->line))
        evidence_failure();
    event->length = (unsigned)(prefix + count);
    event->line[event->length++] = '}';
    event->line[event->length++] = '\n';
}

void evidence_send(const struct event *event)
{
    if (!event->length)
        return;

    int previous;
    if (pthread_setcancelstate(PTHREAD_CANCEL_DISABLE, &previous) != 0 ||
        pthread_mutex_lock(&output_lock) != 0)
        evidence_failure();
    size_t done = 0;
    while (done < event->length) {
        ssize_t count = write(evidence_fd, event->line + done, event->length - done);
        if (count < 0 && errno == EINTR)
            continue;
        if (count <= 0)
            evidence_failure();
        done += (size_t)count;
    }
    if (pthread_mutex_unlock(&output_lock) != 0 ||
        pthread_setcancelstate(previous, NULL) != 0)
        evidence_failure();
}

uint64_t evidence_trace_dropped(void)
{
    uint64_t requested = atomic_load_explicit(&trace_requested, memory_order_relaxed);
    return requested > TRACE_CAP ? requested - TRACE_CAP : 0;
}
