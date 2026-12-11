#include "multi_control.h"
#include "gate.h"

#include <errno.h>
#include <inttypes.h>
#include <stdatomic.h>
#include <stdlib.h>

enum { WINDOW_MS = 1000, DRAIN_MS = 1000, MAX_ORDERS = 3, MAX_BOWLS = 21 };
static const char *const scenario_names[] = {"", "empty_sync", "progress", "destroy", "lifetime"};
static const char *const edge_names[] = {
    "order_enter", "order_return", "sync_enter", "sync_return", "retire", "destroy_enter", "destroy_return"
};
static const char *const hook_names[] = {"noodle", "soup", "topping", "serve"};

struct observed_order {
    uint64_t generation, entered, accepted;
    uint64_t completions[1 + 3 * MAX_BOWLS];
    int id, bowls;
};

static struct {
    enum multi_kind kind;
    uint64_t target_pool, observed_pool;
    int target_order;
    uint64_t watchdog, hard_open, setup, setup_deadline, accept, accept_deadline;
    unsigned window_ms;
    uint64_t operation, operation_deadline;
    uint64_t initial_accepted, operation_entry, destroy_return, survival;
    uint64_t returns[2], retired[2];
    unsigned order_count, sync_count, retire_count;
    bool ready, decided, surviving;
    struct observed_order orders[MAX_ORDERS];
    struct ingredient_gate *gate;
    struct gate_controller controller;
} control;

static _Atomic bool enabled;

struct decision_frames {
    struct event result, opened;
};

static bool in_window(uint64_t at, uint64_t deadline)
{
    return at && at <= deadline;
}

static bool observation_open(void)
{
    return control.gate->state == GATE_BLOCKED;
}

static struct observed_order *lookup(uint64_t generation)
{
    for (unsigned i = 0; i < control.order_count; ++i) {
        if (control.orders[i].generation == generation)
            return &control.orders[i];
    }
    return NULL;
}

static unsigned hook_index(struct invocation call)
{
    if (call.kind == SOUP)
        return 0;
    return 1 + (unsigned)call.bowl * 3 +
           (call.kind == NOODLE ? 0 : call.kind == TOPPING ? 1 : 2);
}

static void hook_totals(uint64_t deadline, unsigned *accepted, unsigned *complete, unsigned *missing)
{
    *accepted = *complete = *missing = 0;
    for (unsigned i = 0; i < control.order_count; ++i) {
        const struct observed_order *order = &control.orders[i];
        if (!in_window(order->accepted, deadline))
            continue;
        unsigned required = 1 + 3 * (unsigned)order->bowls;
        unsigned done = 0;
        for (unsigned j = 0; j < required; ++j)
            done += in_window(order->completions[j], deadline);
        ++*accepted;
        *complete += done;
        *missing += required - done;
    }
}

static unsigned counted(const uint64_t *times, unsigned count, uint64_t cutoff)
{
    unsigned result = 0;
    for (unsigned i = 0; i < count; ++i)
        result += in_window(times[i], cutoff);
    return result;
}

static void decide(struct decision_frames *frames, const char *outcome, const char *phase,
                   const char *check, const char *reason, bool success)
{
    if (control.decided)
        evidence_failure();
    uint64_t now = gate_now();
    uint64_t cutoff = control.operation_deadline ? control.operation_deadline :
                      control.accept_deadline ? control.accept_deadline : control.setup_deadline;
    if (cutoff > now || cutoff == 0 || control.operation_deadline > control.hard_open ||
        control.accept_deadline > control.hard_open || control.setup_deadline > control.hard_open)
        cutoff = now;
    unsigned accepted, complete, missing;
    hook_totals(cutoff, &accepted, &complete, &missing);
    evidence_prepare(&frames->result, false, "multi_result",
                     ",\"multi_protocol\":1,\"gate\":%" PRIu64 ",\"scenario\":\"%s\""
                     ",\"outcome\":\"%s\",\"control_phase\":\"%s\",\"check\":\"%s\",\"reason\":\"%s\""
                     ",\"target_pool\":%" PRIu64 ",\"observed_pool\":%" PRIu64
                     ",\"setup_ns\":%" PRIu64 ",\"setup_deadline_ns\":%" PRIu64
                     ",\"accept_ns\":%" PRIu64 ",\"accept_deadline_ns\":%" PRIu64
                     ",\"phase_ns\":%" PRIu64 ",\"deadline_ns\":%" PRIu64
                     ",\"cutoff_ns\":%" PRIu64 ",\"watchdog_ns\":%" PRIu64
                     ",\"complete_hooks\":%u,\"missing_hooks\":%u,\"returned_syncs\":%u"
                     ",\"retired_syncs\":%u,\"accepted_orders\":%u",
                     control.gate->id, scenario_names[control.kind], outcome, phase, check, reason,
                     control.target_pool, control.observed_pool, control.setup, control.setup_deadline,
                     control.accept, control.accept_deadline, control.operation, control.operation_deadline,
                     cutoff, control.watchdog, complete, missing,
                     counted(control.returns, control.sync_count, cutoff),
                     counted(control.retired, control.retire_count, cutoff), accepted);
    control.decided = true;
    gate_open_locked(control.gate, !success, reason, &frames->opened);
}

static bool grant_window(uint64_t start, uint64_t *deadline)
{
    uint64_t end = gate_deadline(start, control.window_ms);
    *deadline = end;
    if (end > control.hard_open || gate_now() >= control.hard_open)
        return false;
    return true;
}

static bool setup_ready(void)
{
    return observation_open() && in_window(control.gate->blocked_at, control.setup_deadline) &&
           in_window(control.initial_accepted, control.setup_deadline);
}

static bool predicates_met(void)
{
    uint64_t deadline = control.operation_deadline;
    if (control.kind == MULTI_EMPTY_SYNC)
        return control.retire_count == 1 && in_window(control.retired[0], deadline);
    if (control.kind == MULTI_DESTROY)
        return control.surviving && in_window(control.survival, deadline);
    unsigned accepted, complete, missing;
    hook_totals(deadline, &accepted, &complete, &missing);
    unsigned wanted = control.kind == MULTI_PROGRESS ? 1 : 3;
    unsigned syncs = control.kind == MULTI_PROGRESS ? 1 : 2;
    return accepted == wanted && !missing && control.retire_count == syncs &&
           in_window(control.retired[syncs - 1], deadline);
}

static void *observe(void *unused)
{
    (void)unused;
    struct decision_frames frames;
    gate_lock();
    const char *phase = "setup";
    if (!grant_window(control.setup, &control.setup_deadline))
        goto short_budget;
    while (!setup_ready() && gate_wait_until_locked(control.setup_deadline))
        continue;
    if (!setup_ready()) {
        bool blocked = in_window(control.gate->blocked_at, control.setup_deadline);
        decide(&frames, blocked ? "deadline_missed" : "prerequisite_incomplete", phase,
               blocked ? "R8" : "", blocked ? "initial_acceptance_missing" : "target_not_blocked", false);
        goto done;
    }

    uint64_t start = control.gate->blocked_at > control.initial_accepted ?
                     control.gate->blocked_at : control.initial_accepted;
    if (control.kind == MULTI_PROGRESS) {
        phase = "accept";
        control.accept = start;
        if (!grant_window(start, &control.accept_deadline))
            goto short_budget;
        control.ready = true;
        gate_notify_locked();
        while ((!control.order_count || !control.orders[0].accepted) &&
               gate_wait_until_locked(control.accept_deadline))
            continue;
        if (!control.order_count || !in_window(control.orders[0].accepted, control.accept_deadline)) {
            decide(&frames, "deadline_missed", phase, "R8", "additional_acceptance_missing", false);
            goto done;
        }
        start = control.orders[0].accepted;
    } else if (control.kind != MULTI_LIFETIME) {
        phase = "entry";
        control.operation = start;
        if (!grant_window(start, &control.operation_deadline))
            goto short_budget;
        control.ready = true;
        gate_notify_locked();
        while (!control.operation_entry && gate_wait_until_locked(control.operation_deadline))
            continue;
        if (!in_window(control.operation_entry, control.operation_deadline)) {
            decide(&frames, "prerequisite_incomplete", phase, "", "operation_entry_missing", false);
            goto done;
        }
        start = control.operation_entry;
    }
    phase = "observe";
    control.operation = start;
    if (!grant_window(start, &control.operation_deadline))
        goto short_budget;
    control.ready = true;
    gate_notify_locked();
    while (!predicates_met() && gate_wait_until_locked(control.operation_deadline))
        continue;
    if (predicates_met()) {
        decide(&frames, "satisfied", phase, "", "operation_observed", true);
    } else if (control.kind == MULTI_DESTROY) {
        bool returned = in_window(control.destroy_return, control.operation_deadline);
        decide(&frames, returned ? "prerequisite_incomplete" : "deadline_missed", phase, "R12",
               returned ? "lifecycle_unverified" : "destroy_pending", false);
    } else {
        unsigned accepted, complete, missing;
        uint64_t deadline = control.operation_deadline;
        hook_totals(deadline, &accepted, &complete, &missing);
        bool pending_order = false;
        for (unsigned i = 0; i < control.order_count; ++i) {
            struct observed_order *order = &control.orders[i];
            if (in_window(order->entered, deadline) && !in_window(order->accepted, deadline))
                pending_order = true;
        }
        if (control.kind == MULTI_LIFETIME && pending_order)
            decide(&frames, "deadline_missed", phase, "R8", "additional_acceptance_missing", false);
        else if (control.kind != MULTI_EMPTY_SYNC && missing)
            decide(&frames, "deadline_missed", phase, "R7", "independent_work_pending", false);
        else
            decide(&frames, "deadline_missed", phase, "R10", "synchronization_pending", false);
    }
    goto done;

short_budget:
    decide(&frames, "prerequisite_incomplete", phase, "", "drain_reserve", false);
done:
    gate_unlock();
    evidence_send(&frames.result);
    evidence_send(&frames.opened);
    return NULL;
}

void multi_arm(enum multi_kind kind, uint64_t target_pool, int target_order, uint64_t observed_pool)
{
    const char *text = getenv("HW4_WATCHDOG_NS");
    const char *diagnostic = getenv("HW4_MULTI_DIAGNOSTIC");
    unsigned window_ms = diagnostic && diagnostic[0] == '1' && !diagnostic[1] ? 3000 : WINDOW_MS;
    uint64_t drain = (window_ms == WINDOW_MS ? DRAIN_MS : 3000) * UINT64_C(1000000);
    char *end;
    errno = 0;
    unsigned long long watchdog = text ? strtoull(text, &end, 10) : 0;
    if (!judge_lifecycle_enabled() || !text || !*text || *end || errno ||
        watchdog <= drain || kind < MULTI_EMPTY_SYNC || kind > MULTI_LIFETIME ||
        !target_pool || !observed_pool || target_pool == observed_pool || atomic_load(&enabled))
        judge_driver_error();
    gate_enable();
    struct event arm;
    gate_lock();
    control.kind = kind;
    control.target_pool = target_pool;
    control.target_order = target_order;
    control.observed_pool = observed_pool;
    control.watchdog = watchdog;
    control.window_ms = window_ms;
    control.hard_open = watchdog - drain;
    control.setup = gate_now();
    control.gate = gate_arm_locked((struct gate_target){target_pool, target_order, -1, SOUP}, &arm);
    atomic_store_explicit(&enabled, true, memory_order_release);
    gate_unlock();
    evidence_send(&arm);
    if (gate_controller_start(&control.controller, observe, NULL, watchdog))
        judge_driver_error();
}

static void wait_for(bool decision)
{
    if (!atomic_load_explicit(&enabled, memory_order_acquire))
        judge_driver_error();
    gate_lock();
    while (!control.decided && (decision || !control.ready)) {
        if (!gate_wait_until_locked(control.watchdog) && !control.decided) {
            gate_unlock();
            judge_driver_error();
        }
    }
    gate_unlock();
}

void multi_await(void)
{
    wait_for(false);
}

void multi_release(void)
{
    wait_for(true);
}

void multi_finish(void)
{
    if (atomic_load_explicit(&enabled, memory_order_acquire) &&
        pthread_join(control.controller.thread, NULL))
        judge_driver_error();
}

void multi_api(struct event *frame, enum multi_edge edge, uint64_t pool, uint64_t batch,
               uint64_t generation, int order, int bowls, uint64_t unserved)
{
    frame->length = 0;
    if (!atomic_load_explicit(&enabled, memory_order_acquire))
        return;
    bool initial = pool == control.target_pool && order == control.target_order &&
                   (edge == MULTI_ORDER_ENTER || edge == MULTI_ORDER_RETURN);
    if (!initial && pool != control.observed_pool)
        return;

    gate_lock();
    uint64_t now = gate_now();
    bool closed = observation_open();
    evidence_prepare(frame, false, "multi_api",
                     ",\"multi_protocol\":1,\"gate\":%" PRIu64 ",\"pool\":%" PRIu64
                     ",\"batch\":%" PRIu64 ",\"generation\":%" PRIu64 ",\"order\":%d,\"bowls\":%d"
                     ",\"api_edge\":\"%s\",\"at_ns\":%" PRIu64 ",\"closed\":%s,\"unserved\":%" PRIu64,
                     control.gate->id, pool, batch, generation, order, bowls, edge_names[edge],
                     now, closed ? "true" : "false", unserved);
    if (!control.decided) {
        if (initial && edge == MULTI_ORDER_RETURN)
            control.initial_accepted = now;
        if (pool == control.observed_pool && closed) {
            if (edge == MULTI_ORDER_ENTER && control.order_count < MAX_ORDERS &&
                bowls > 0 && bowls <= MAX_BOWLS)
                control.orders[control.order_count++] = (struct observed_order){
                    .generation = generation, .entered = now, .id = order, .bowls = bowls};
            if (edge == MULTI_ORDER_RETURN) {
                struct observed_order *tracked = lookup(generation);
                if (tracked)
                    tracked->accepted = now;
            }
            if ((edge == MULTI_SYNC_ENTER && control.kind == MULTI_EMPTY_SYNC) ||
                (edge == MULTI_DESTROY_ENTER && control.kind == MULTI_DESTROY))
                control.operation_entry = now;
            if (edge == MULTI_SYNC_RETURN && !unserved && control.sync_count < 2)
                control.returns[control.sync_count++] = now;
            if (edge == MULTI_RETIRED && control.retire_count < control.sync_count)
                control.retired[control.retire_count++] = now;
            if (edge == MULTI_DESTROY_RETURN)
                control.destroy_return = now;
        }
        gate_notify_locked();
    }
    gate_unlock();
}

void multi_completion(struct event *frame, struct invocation call)
{
    frame->length = 0;
    if (!atomic_load_explicit(&enabled, memory_order_acquire) || call.pool != control.observed_pool)
        return;
    gate_lock();
    struct observed_order *order = lookup(call.generation);
    if (order && call.gate_caller && !order->completions[hook_index(call)]) {
        uint64_t now = gate_now();
        bool closed = observation_open();
        unsigned index = hook_index(call);
        order->completions[index] = now;
        evidence_prepare(frame, false, "multi_completion",
                         ",\"multi_protocol\":1,\"gate\":%" PRIu64 ",\"pool\":%" PRIu64
                         ",\"batch\":%" PRIu64 ",\"generation\":%" PRIu64 ",\"order\":%d,\"thread\":%" PRIu64
                         ",\"hook\":\"%s\",\"bowl\":%d,\"invocation\":%" PRIu64 ",\"at_ns\":%" PRIu64 ",\"closed\":%s",
                         control.gate->id, call.pool, call.batch, call.generation, call.order_id,
                         call.thread, hook_names[call.kind], call.bowl, call.id, now, closed ? "true" : "false");
        gate_notify_locked();
    }
    gate_unlock();
}

void multi_survival(struct event *frame, uint64_t pool, uint64_t survivor, bool r12, bool stable)
{
    frame->length = 0;
    if (!atomic_load_explicit(&enabled, memory_order_acquire) || control.kind != MULTI_DESTROY ||
        pool != control.observed_pool || survivor != control.target_pool)
        return;
    gate_lock();
    uint64_t now = gate_now();
    bool closed = observation_open();
    if (closed && !control.decided && (!control.operation_deadline || now <= control.operation_deadline)) {
        control.survival = now;
        control.surviving = r12 && stable;
    }
    evidence_prepare(frame, false, "multi_survival",
                     ",\"multi_protocol\":1,\"gate\":%" PRIu64 ",\"pool\":%" PRIu64 ",\"survivor\":%" PRIu64
                     ",\"at_ns\":%" PRIu64 ",\"closed\":%s,\"r12_ok\":%s,\"stable_members\":%s",
                     control.gate->id, pool, survivor, now,
                     closed ? "true" : "false", r12 ? "true" : "false", stable ? "true" : "false");
    gate_notify_locked();
    gate_unlock();
}

void multi_retired(uint64_t pool, uint64_t batch)
{
    struct event frame;
    multi_api(&frame, MULTI_RETIRED, pool, batch, 0, -1, 0, 0);
    evidence_send(&frame);
}
