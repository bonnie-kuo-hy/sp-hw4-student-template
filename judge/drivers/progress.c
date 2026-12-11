#include "progress.h"

#include "delay.h"
#include "gate.h"

#include <errno.h>
#include <inttypes.h>
#include <limits.h>
#include <stdlib.h>

enum { MAX_BOWLS = 1000, SLOTS = 1 + 3 * MAX_BOWLS };

struct progress_order {
    int id, bowls;
    uint64_t generation, entered, accepted;
    bool completed[SLOTS];
};

static struct {
    bool enabled, initial_ready, finished;
    struct progress_order orders[2];
    unsigned order_count, setup_ms, accept_ms, progress_ms, drain_ms, remaining;
    struct gate_target target;
    struct ingredient_gate *gate;
    struct gate_controller controller;
    uint64_t setup_ns, setup_deadline, watchdog_ns, cutoff_ns, last_required;
} progress;

static const char *const hooks[] = {"noodle", "soup", "topping", "serve"};
static const char *const edges[] = {"order_enter", "order_return", "sync_enter", "sync_return"};

static int slot(enum hook_kind kind, int bowl)
{
    if (kind == SOUP)
        return 0;
    return 1 + 3 * bowl + (kind == NOODLE ? 0 : kind == TOPPING ? 1 : 2);
}

static bool independent(const struct progress_order *order, enum hook_kind kind, int bowl)
{
    if (order->id != progress.target.order)
        return true;
    if (kind == progress.target.kind && bowl == progress.target.bowl)
        return false;
    return kind != SERVE || (progress.target.kind != SOUP && bowl != progress.target.bowl);
}

static uint64_t number(const char **cursor, char delimiter, uint64_t maximum)
{
    const char *start = *cursor;
    if (!start || *start < '0' || *start > '9')
        evidence_failure();
    char *end;
    errno = 0;
    uintmax_t value = strtoumax(start, &end, 10);
    if (errno || *end != delimiter || value > maximum)
        evidence_failure();
    *cursor = delimiter ? end + 1 : end;
    return value;
}

static int order_field(const char **cursor, uint64_t maximum)
{
    if ((*cursor)[0] == '-' && (*cursor)[1] == '1' && (*cursor)[2] == ',') {
        *cursor += 3;
        return -1;
    }
    return (int)number(cursor, ',', maximum);
}

bool progress_configure(void)
{
    const char *config = getenv("HW4_PROGRESS");
    if (!config)
        return false;
    struct progress_order *a = &progress.orders[0], *b = &progress.orders[1];
    enum hook_kind kind = number(&config, ',', TOPPING);
    a->id = (int)number(&config, ',', INT32_MAX);
    a->bowls = (int)number(&config, ',', MAX_BOWLS);
    progress.target.bowl = order_field(&config, MAX_BOWLS - 1);
    b->id = order_field(&config, INT32_MAX);
    b->bowls = (int)number(&config, ',', MAX_BOWLS);
    progress.setup_ms = (unsigned)number(&config, ',', UINT_MAX);
    progress.accept_ms = (unsigned)number(&config, ',', UINT_MAX);
    progress.progress_ms = (unsigned)number(&config, ',', UINT_MAX);
    progress.drain_ms = (unsigned)number(&config, 0, UINT_MAX);
    const char *watchdog = getenv("HW4_WATCHDOG_NS");
    progress.watchdog_ns = number(&watchdog, 0, UINT64_MAX);
    if (!a->bowls || b->id == a->id || (b->id == -1 ? b->bowls != 0 : !b->bowls) ||
        (kind == SOUP ? progress.target.bowl != -1 :
         progress.target.bowl < 0 || progress.target.bowl >= a->bowls) ||
        !progress.setup_ms || !progress.accept_ms || !progress.progress_ms || progress.drain_ms < 1000 ||
        progress.watchdog_ns <= (uint64_t)progress.drain_ms * 1000000)
        evidence_failure();

    progress.cutoff_ns = progress.watchdog_ns - (uint64_t)progress.drain_ms * 1000000;
    progress.target.order = a->id;
    progress.target.kind = kind;
    progress.order_count = b->id < 0 ? 1 : 2;
    for (unsigned i = 0; i < progress.order_count; ++i) {
        const struct progress_order *order = &progress.orders[i];
        if (independent(order, SOUP, -1))
            ++progress.remaining;
        for (int bowl = 0; bowl < order->bowls; ++bowl) {
            progress.remaining += independent(order, NOODLE, bowl);
            progress.remaining += independent(order, TOPPING, bowl);
            progress.remaining += independent(order, SERVE, bowl);
        }
    }
    progress.enabled = true;
    return true;
}

bool progress_enabled(void)
{
    return progress.enabled;
}

static uint64_t later(uint64_t first, uint64_t second)
{
    return first > second ? first : second;
}

static void decide(struct event *frame, struct event *opened, const char *outcome,
                   const char *phase, const char *reason, uint64_t phase_ns,
                   uint64_t deadline, bool abort)
{
    struct ingredient_gate *gate = progress.gate;
    evidence_prepare(frame, false, "progress_result",
                     ",\"progress_protocol\":1,\"gate\":%" PRIu64 ",\"outcome\":\"%s\""
                     ",\"control_phase\":\"%s\",\"reason\":\"%s\",\"setup_ns\":%" PRIu64
                     ",\"setup_deadline_ns\":%" PRIu64 ",\"phase_ns\":%" PRIu64
                     ",\"deadline_ns\":%" PRIu64 ",\"blocked_ns\":%" PRIu64
                     ",\"cutoff_ns\":%" PRIu64 ",\"watchdog_ns\":%" PRIu64,
                     gate->id, outcome, phase, reason, progress.setup_ns, progress.setup_deadline,
                     phase_ns, deadline, gate->blocked_at, progress.cutoff_ns, progress.watchdog_ns);
    progress.finished = true;
    gate_open_locked(gate, abort, reason, opened);
}

static void *observe(void *unused)
{
    (void)unused;
    struct event decision, opened;
    gate_lock();
    while (!progress.gate && gate_wait_until_locked(progress.cutoff_ns))
        continue;
    if (!progress.gate)
        evidence_failure();
    struct ingredient_gate *gate = progress.gate;
    struct progress_order *a = &progress.orders[0], *b = &progress.orders[1];

    uint64_t phase = progress.setup_ns;
    uint64_t deadline = progress.setup_deadline;
    const char *phase_name = "setup";
    const char *reason = "no_full_setup_window";
    if (deadline > progress.cutoff_ns)
        goto incomplete;
    while ((!a->accepted || gate->state == GATE_ARMED) && gate_now() <= deadline &&
           gate_wait_until_locked(deadline))
        continue;
    if (!gate->blocked_at || gate->blocked_at > deadline) {
        reason = a->entered && a->entered <= deadline ? "target_not_blocked" : "initial_entry_missing";
        goto incomplete;
    }
    if (!a->accepted || a->accepted > deadline) {
        reason = "initial_acceptance_missing";
        goto incomplete;
    }

    phase = later(a->accepted, gate->blocked_at);
    if (progress.order_count == 2) {
        phase_name = "accept_b";
        deadline = gate_deadline(phase, progress.accept_ms);
        reason = "no_full_acceptance_window";
        if (deadline > progress.cutoff_ns || gate_now() > progress.cutoff_ns)
            goto incomplete;
        progress.initial_ready = true;
        gate_notify_locked();
        while (!b->accepted && gate_now() <= deadline && gate_wait_until_locked(deadline))
            continue;
        if (!b->accepted || b->accepted > deadline) {
            reason = "b_acceptance_missing";
            goto incomplete;
        }
        phase = later(phase, b->accepted);
    }

    phase_name = "progress";
    deadline = gate_deadline(phase, progress.progress_ms);
    reason = "no_full_progress_window";
    if (deadline > progress.cutoff_ns || gate_now() > progress.cutoff_ns)
        goto incomplete;
    while (progress.remaining && gate_now() <= deadline && gate_wait_until_locked(deadline))
        continue;
    if (!progress.remaining && progress.last_required <= deadline) {
        decide(&decision, &opened, "satisfied", phase_name, "independent_work_observed",
               phase, deadline, false);
    } else {
        decide(&decision, &opened, "deadline_missed", phase_name, "independent_work_pending",
               phase, deadline, true);
    }
    goto done;

incomplete:
    decide(&decision, &opened, "prerequisite_incomplete", phase_name, reason, phase, deadline, true);
done:
    gate_unlock();
    evidence_send(&decision);
    evidence_send(&opened);
    return NULL;
}

void progress_start(uint64_t pool, int workers)
{
    if (pool != 1 || workers < 2 || progress.target.pool || delay_active())
        evidence_failure();
    progress.target.pool = pool;
    gate_enable();
    if (gate_controller_start(&progress.controller, observe, NULL, progress.cutoff_ns))
        judge_driver_error();

    struct event arm;
    gate_lock();
    progress.setup_ns = gate_now();
    progress.setup_deadline = gate_deadline(progress.setup_ns, progress.setup_ms);
    progress.gate = gate_arm_locked(progress.target, &arm);
    gate_notify_locked();
    gate_unlock();
    evidence_send(&arm);
}

static struct progress_order *tracked_order(int id)
{
    for (unsigned i = 0; i < progress.order_count; ++i)
        if (progress.orders[i].id == id)
            return &progress.orders[i];
    return NULL;
}

void progress_mark(struct event *frame, enum scenario_edge edge, uint64_t pool,
                   uint64_t batch, uint64_t generation, int order, int bowls)
{
    gate_lock();
    if (pool != progress.target.pool || batch != 1 || !progress.gate)
        evidence_failure();
    struct progress_order *record = tracked_order(order);
    uint64_t at = gate_now();
    if (edge == ORDER_ENTER || edge == ORDER_RETURN) {
        if (!record || record->bowls != bowls ||
            (edge == ORDER_ENTER && record->entered) ||
            (edge == ORDER_RETURN && (!record->entered || record->accepted || record->generation != generation)))
            evidence_failure();
        if (edge == ORDER_ENTER) {
            record->generation = generation;
            record->entered = at;
        } else {
            record->accepted = at;
        }
    }
    evidence_prepare(frame, false, "progress_api",
                     ",\"progress_protocol\":1,\"gate\":%" PRIu64 ",\"pool\":%" PRIu64
                     ",\"batch\":%" PRIu64 ",\"generation\":%" PRIu64 ",\"order\":%d"
                     ",\"bowls\":%d,\"api_edge\":\"%s\",\"at_ns\":%" PRIu64 ",\"closed\":%s",
                     progress.gate->id, pool, batch, generation, order, bowls, edges[edge], at,
                     progress.gate->state == GATE_BLOCKED ? "true" : "false");
    gate_notify_locked();
    gate_unlock();
}

void progress_complete(struct event *frame, struct invocation call)
{
    if (!progress.enabled || !call.gate_caller)
        return;
    gate_lock();
    struct progress_order *order = tracked_order(call.order_id);
    if (order && call.pool == progress.target.pool && call.batch == 1 &&
        call.generation == order->generation && order->entered &&
        (call.kind == SOUP ? call.bowl == -1 : call.bowl >= 0 && call.bowl < order->bowls)) {
        unsigned index = slot(call.kind, call.bowl);
        if (!order->completed[index]) {
            order->completed[index] = true;
            uint64_t at = gate_now();
            if (!progress.finished && independent(order, call.kind, call.bowl)) {
                --progress.remaining;
                progress.last_required = at;
                gate_notify_locked();
            }
            evidence_prepare(frame, false, "progress_completion",
                             ",\"progress_protocol\":1,\"gate\":%" PRIu64 ",\"pool\":%" PRIu64
                             ",\"batch\":%" PRIu64 ",\"generation\":%" PRIu64 ",\"order\":%d"
                             ",\"bowl\":%d,\"hook\":\"%s\",\"invocation\":%" PRIu64
                             ",\"thread\":%" PRIu64 ",\"at_ns\":%" PRIu64 ",\"closed\":%s",
                             progress.gate->id, call.pool, call.batch, call.generation,
                             call.order_id, call.bowl, hooks[call.kind], call.id, call.thread, at,
                             progress.gate->state == GATE_BLOCKED ? "true" : "false");
        }
    }
    gate_unlock();
}

void progress_after_order(void)
{
    gate_lock();
    while (!progress.finished && (!progress.initial_ready || progress.orders[1].accepted)) {
        if (!gate_wait_until_locked(progress.watchdog_ns) && !progress.finished) {
            gate_unlock();
            judge_driver_error();
        }
    }
    gate_unlock();
}

void progress_finish(void)
{
    if (pthread_join(progress.controller.thread, NULL))
        judge_driver_error();
}
