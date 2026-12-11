#define _POSIX_C_SOURCE 200809L
#include "gate.h"

#include <errno.h>
#include <inttypes.h>
#include <stdatomic.h>
#include <time.h>

enum { GATE_CAPACITY = 32 };
static pthread_mutex_t observation = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t changed;
static pthread_once_t setup = PTHREAD_ONCE_INIT;
static _Atomic bool enabled;
static struct ingredient_gate gates[GATE_CAPACITY];
static unsigned gate_count;
static const char *const state_names[] = {"armed", "blocked", "released", "aborted"};
static const char *const ingredient_names[] = {"noodle", "soup", "topping"};

static void check(int error)
{
    if (error)
        evidence_failure();
}

static void init(void)
{
    pthread_condattr_t attrs;
    check(pthread_condattr_init(&attrs));
    check(pthread_condattr_setclock(&attrs, CLOCK_MONOTONIC));
    check(pthread_cond_init(&changed, &attrs));
    check(pthread_condattr_destroy(&attrs));
    atomic_store_explicit(&enabled, true, memory_order_release);
}

void gate_enable(void)
{
    check(pthread_once(&setup, init));
}

bool gate_enabled(void)
{
    return atomic_load_explicit(&enabled, memory_order_acquire);
}

void gate_lock(void)
{
    check(pthread_mutex_lock(&observation));
}

void gate_unlock(void)
{
    check(pthread_mutex_unlock(&observation));
}

uint64_t gate_now(void)
{
    struct timespec now;
    if (clock_gettime(CLOCK_MONOTONIC, &now))
        evidence_failure();
    return (uint64_t)now.tv_sec * UINT64_C(1000000000) + (uint64_t)now.tv_nsec;
}

uint64_t gate_deadline(uint64_t now, unsigned milliseconds)
{
    uint64_t delta = (uint64_t)milliseconds * UINT64_C(1000000);
    if (UINT64_MAX - now < delta)
        evidence_failure();
    return now + delta;
}

void gate_notify_locked(void)
{
    check(pthread_cond_broadcast(&changed));
}

bool gate_wait_until_locked(uint64_t deadline)
{
    struct timespec absolute = {(time_t)(deadline / 1000000000),
                                (long)(deadline % 1000000000)};
    int error = pthread_cond_timedwait(&changed, &observation, &absolute);
    if (error == ETIMEDOUT)
        return false;
    check(error);
    return true;
}

static bool same_target(struct gate_target a, struct gate_target b)
{
    return a.pool == b.pool && a.order == b.order && a.kind == b.kind && a.bowl == b.bowl;
}

static void prepare_gate(struct event *frame, const struct ingredient_gate *gate,
                         const char *reason)
{
    const struct gate_target *target = &gate->target;
    const struct gate_call *call = &gate->call;
    evidence_prepare(frame, false, "ingredient_gate",
                     ",\"gate_protocol\":1,\"gate\":%" PRIu64
                     ",\"pool\":%" PRIu64 ",\"batch\":%" PRIu64 ",\"generation\":%" PRIu64
                     ",\"order\":%d,\"hook\":\"%s\",\"bowl\":%d,\"invocation\":%" PRIu64
                     ",\"thread\":%" PRIu64 ",\"gate_state\":\"%s\",\"reason\":\"%s\"",
                     gate->id, target->pool, call->batch, call->generation,
                     target->order, ingredient_names[target->kind], target->bowl,
                     call->invocation, call->thread, state_names[gate->state], reason);
}

struct ingredient_gate *gate_arm_locked(struct gate_target target, struct event *frame)
{
    if (!target.pool || target.order < 0 || target.kind < NOODLE || target.kind > TOPPING ||
        (target.kind == SOUP ? target.bowl != -1 : target.bowl < 0 || target.bowl >= 1000) ||
        gate_count == GATE_CAPACITY)
        evidence_failure();
    for (unsigned i = 0; i < gate_count; ++i) {
        if (same_target(gates[i].target, target))
            evidence_failure();
    }
    struct ingredient_gate *gate = &gates[gate_count++];
    *gate = (struct ingredient_gate){.target = target, .id = gate_count, .state = GATE_ARMED};
    prepare_gate(frame, gate, "target_armed");
    return gate;
}

void gate_open_locked(struct ingredient_gate *gate, bool abort, const char *reason,
                      struct event *frame)
{
    if (gate->state != GATE_BLOCKED && !(abort && gate->state == GATE_ARMED))
        evidence_failure();
    gate->state = abort ? GATE_ABORTED : GATE_RELEASED;
    prepare_gate(frame, gate, reason);
    gate_notify_locked();
}

void gate_ingredient(struct gate_call call)
{
    if (!call.thread || !gate_enabled())
        return;
    /* Defer cancellation before touching shared gate state. */
    int previous;
    check(pthread_setcancelstate(PTHREAD_CANCEL_DISABLE, &previous));
    struct event frame;
    struct ingredient_gate *gate = NULL;
    gate_lock();
    for (unsigned i = 0; i < gate_count; ++i) {
        if (gates[i].state == GATE_ARMED && same_target(gates[i].target, call.target)) {
            gate = &gates[i];
            break;
        }
    }
    if (!gate) {
        gate_unlock();
        check(pthread_setcancelstate(previous, NULL));
        return;
    }

    /* Retain cancellation deferral until the blocked predicate is open. */
    gate->call = call;
    gate->state = GATE_BLOCKED;
    gate->blocked_at = gate_now();
    prepare_gate(&frame, gate, "ingredient_closed");
    gate_notify_locked();
    gate_unlock();
    evidence_send(&frame);

    gate_lock();
    while (gate->state == GATE_BLOCKED)
        check(pthread_cond_wait(&changed, &observation));
    gate_unlock();
    check(pthread_setcancelstate(previous, NULL));
}

static void *controller_entry(void *arg)
{
    struct gate_controller *controller = arg;
    gate_lock();
    controller->ready = true;
    gate_notify_locked();
    gate_unlock();
    return controller->run(controller->arg);
}

int gate_controller_start(struct gate_controller *controller, void *(*run)(void *),
                          void *arg, uint64_t deadline)
{
    *controller = (struct gate_controller){.run = run, .arg = arg};
    int error = judge_helper_create(&controller->thread, NULL, controller_entry, controller);
    if (error)
        return error;
    gate_lock();
    while (!controller->ready && gate_wait_until_locked(deadline))
        continue;
    bool ready = controller->ready;
    gate_unlock();
    return ready ? 0 : ETIMEDOUT;
}
