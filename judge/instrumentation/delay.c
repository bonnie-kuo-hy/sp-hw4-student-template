#define _POSIX_C_SOURCE 200809L
#include "delay.h"
#include "evidence.h"

#include <errno.h>
#include <inttypes.h>
#include <limits.h>
#include <stdlib.h>
#include <time.h>

enum { DELAY_CAP = 256 };
static const char *const names[] = {"noodle", "soup", "topping"};
static struct selector {
    enum hook_kind kind;
    int order, bowl;
    uint64_t fixed, lo, hi;
} selectors[DELAY_CAP];
static size_t count;
static uint64_t seed;
static bool active;

static _Noreturn void delay_error(const char *reason)
{
    struct event frame;
    evidence_prepare(&frame, false, "abort",
                     ",\"cause\":\"infra\",\"reason\":\"%s\",\"check\":\"\",\"pool\":0,\"generation\":0",
                     reason);
    evidence_send(&frame);
    _Exit(121);
}

static uint64_t number(const char **cursor, char delimiter)
{
    const char *start = *cursor;
    if (*start < '0' || *start > '9')
        delay_error("delay_configuration");
    char *end;
    errno = 0;
    uintmax_t value = strtoumax(start, &end, 10);
    if (errno || *end != delimiter || value > UINT64_MAX)
        delay_error("delay_configuration");
    *cursor = delimiter ? end + 1 : end;
    return value;
}

static int index_field(const char **cursor, uint64_t max)
{
    if ((*cursor)[0] == '-' && (*cursor)[1] == '1' && (*cursor)[2] == ',') {
        *cursor += 3;
        return -1;
    }
    uint64_t value = number(cursor, ',');
    if (value > max)
        delay_error("delay_configuration");
    return (int)value;
}

bool delay_active(void)
{
    return active;
}

void delay_configure(void)
{
    const char *wire = getenv("HW4_DELAY");
    if (!wire)
        return;
    uint64_t profile = number(&wire, ',');
    seed = number(&wire, ',');
    uint64_t budget = number(&wire, ',');
    uint64_t entries = number(&wire, ';');
    if (profile > 5 || entries < 3 || entries > DELAY_CAP || budget > UINT64_MAX / 1000)
        delay_error("delay_configuration");

    unsigned base = 0;
    for (size_t i = 0; i < entries; ++i) {
        uint64_t kind = number(&wire, ',');
        int order = index_field(&wire, INT32_MAX);
        int bowl = index_field(&wire, 999);
        uint64_t fixed = number(&wire, ',');
        uint64_t lo = number(&wire, ',');
        uint64_t hi = number(&wire, ';');
        if (kind > TOPPING || (bowl >= 0 && (kind == SOUP || order < 0)) ||
            hi < lo || hi > budget || fixed > budget - hi)
            delay_error("delay_configuration");
        for (size_t j = 0; j < i; ++j) {
            const struct selector *prior = &selectors[j];
            if (prior->kind == kind && prior->order == order && prior->bowl == bowl)
                delay_error("delay_configuration");
        }
        if (order < 0)
            base |= 1U << kind;
        selectors[i] = (struct selector){kind, order, bowl, fixed, lo, hi};
        active |= fixed || hi;
    }
    if (*wire || base != 7)
        delay_error("delay_configuration");
    count = (size_t)entries;
    struct event frame;
    evidence_prepare(&frame, false, "delay_config",
                     ",\"delay_version\":\"delay-v1\",\"delay_profile\":\"D%" PRIu64
                     "\",\"seed\":%" PRIu64 ",\"budget_us\":%" PRIu64
                     ",\"selectors\":%" PRIu64 ",\"provenance\":\"ta_delay\"",
                     profile, seed, budget, entries);
    evidence_send(&frame);
    for (size_t i = 0; i < count; ++i) {
        const struct selector *s = &selectors[i];
        evidence_prepare(&frame, false, "delay_selector",
                         ",\"hook\":\"%s\",\"order\":%d,\"bowl\":%d,\"fixed_us\":%" PRIu64
                         ",\"jitter_min_us\":%" PRIu64 ",\"jitter_max_us\":%" PRIu64,
                         names[s->kind], s->order, s->bowl, s->fixed, s->lo, s->hi);
        evidence_send(&frame);
    }
}

uint64_t delay_mix(uint64_t seed_value, enum hook_kind kind, int order, int bowl)
{
    uint64_t code = kind == SOUP ? 0 : kind == NOODLE ? 1 : 2;
    uint64_t key = (code << 62) | ((uint64_t)order << 31) | (uint64_t)(bowl + 1);
    uint64_t x = (seed_value ^ key ^ UINT64_C(0x44454c41595f7631)) + UINT64_C(0x9e3779b97f4a7c15);
    x = (x ^ (x >> 30)) * UINT64_C(0xbf58476d1ce4e5b9);
    x = (x ^ (x >> 27)) * UINT64_C(0x94d049bb133111eb);
    return x ^ (x >> 31);
}

static uint64_t assigned(struct invocation call)
{
    const struct selector *best = NULL;
    for (size_t i = 0; i < count; ++i) {
        const struct selector *s = &selectors[i];
        if (s->kind != call.kind || (s->order >= 0 && s->order != call.order_id) ||
            (s->bowl >= 0 && s->bowl != call.bowl))
            continue;
        if (!best || (best->order < 0 && s->order >= 0) || s->bowl >= 0)
            best = s;
    }
    if (!best)
        delay_error("delay_configuration");
    uint64_t width = best->hi - best->lo + 1;
    return best->fixed + best->lo + delay_mix(seed, call.kind, call.order_id, call.bowl) % width;
}

static uint64_t monotonic_ns(void)
{
    struct timespec now;
    if (clock_gettime(CLOCK_MONOTONIC, &now) || now.tv_sec < 0 ||
        (uint64_t)now.tv_sec > (UINT64_MAX - (uint64_t)now.tv_nsec) / UINT64_C(1000000000))
        delay_error("delay_clock");
    return (uint64_t)now.tv_sec * UINT64_C(1000000000) + (uint64_t)now.tv_nsec;
}

void delay_ingredient(struct invocation call)
{
    if (!active)
        return;
    uint64_t us = assigned(call);
    if (!us)
        return;
    uint64_t start = monotonic_ns();
    if (us > (UINT64_MAX - start) / 1000)
        delay_error("delay_clock");
    uint64_t deadline = start + us * 1000;
    struct timespec when = {(time_t)(deadline / UINT64_C(1000000000)),
                            (long)(deadline % UINT64_C(1000000000))};
    if (when.tv_sec < 0 || (uint64_t)when.tv_sec != deadline / UINT64_C(1000000000))
        delay_error("delay_clock");

    /* Introduce no cancellation point into the candidate's ingredient job. */
    int saved, error;
    if (pthread_setcancelstate(PTHREAD_CANCEL_DISABLE, &saved))
        delay_error("delay_cancellation");
    uint64_t interruptions = 0;
    while ((error = clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &when, NULL)) == EINTR)
        ++interruptions;
    if (error)
        delay_error("delay_sleep");
    uint64_t end = monotonic_ns();
    struct event frame;
    evidence_prepare(&frame, true, "ingredient_delay",
                     ",\"provenance\":\"ta_delay\",\"pool\":%" PRIu64 ",\"batch\":%" PRIu64
                     ",\"generation\":%" PRIu64 ",\"order\":%d,\"hook\":\"%s\",\"bowl\":%d"
                     ",\"invocation\":%" PRIu64 ",\"thread\":%" PRIu64 ",\"delay_us\":%" PRIu64
                     ",\"start_ns\":%" PRIu64 ",\"end_ns\":%" PRIu64 ",\"interruptions\":%" PRIu64,
                     call.pool, call.batch, call.generation, call.order_id, names[call.kind],
                     call.bowl, call.id, call.thread, us, start, end, interruptions);
    evidence_send(&frame);
    if (pthread_setcancelstate(saved, NULL))
        delay_error("delay_cancellation");
}
