#include "scenario.h"
#include "gate.h"
#include "progress.h"

#include <inttypes.h>
#include <stdlib.h>
#include <string.h>

enum scenario_kind { STANDARD, SYNC_BLOCKED, SUBMIT_BLOCKED };
enum { SETUP_MS = 1000, INITIAL_MS = 1000, SUBMIT_MS = 1000, SYNC_MS = 100 };
static const char *const edge_names[] = {"order_enter", "order_return", "sync_enter", "sync_return"};

static struct {
    enum scenario_kind kind;
    const char *name;
    unsigned additional, returned;
    struct ingredient_gate *gate;
    struct gate_controller controller;
    uint64_t setup_deadline, setup_started, budget_deadline, phase_started, phase_deadline;
    uint64_t first_enter, first_return, sync_enter, last_additional;
    unsigned returned_closed;
    bool initial_ready, finished;
} scenario;

void scenario_configure(void)
{
    const char *name = getenv("HW4_SCENARIO");
    if (progress_configure()) {
        if (name)
            evidence_failure();
        return;
    }
    if (!name)
        return;
    if (!strcmp(name, "sync_while_ingredient_blocked"))
        scenario.kind = SYNC_BLOCKED;
    else if (!strcmp(name, "submit_while_worker_blocked")) {
        scenario.kind = SUBMIT_BLOCKED;
        scenario.additional = 8;
    } else if (!strcmp(name, "submit_while_worker_blocked_stress")) {
        scenario.kind = SUBMIT_BLOCKED;
        scenario.additional = 128;
    } else {
        evidence_failure();
    }
    scenario.name = name;
}

static void decision_locked(struct scenario_frames *frames, const char *outcome,
                            const char *phase, const char *reason, bool abort)
{
    if (scenario.finished)
        evidence_failure();
    const struct ingredient_gate *gate = scenario.gate;
    evidence_prepare(&frames->decision, false, "scenario_result",
                     ",\"gate_protocol\":1,\"scenario\":\"%s\",\"gate\":%" PRIu64
                     ",\"outcome\":\"%s\",\"control_phase\":\"%s\",\"reason\":\"%s\""
                     ",\"setup_ns\":%" PRIu64 ",\"setup_deadline_ns\":%" PRIu64
                     ",\"phase_ns\":%" PRIu64 ",\"deadline_ns\":%" PRIu64
                     ",\"blocked_ns\":%" PRIu64 ",\"additional\":%u,\"returns_closed\":%u",
                     scenario.name, gate->id, outcome, phase, reason, scenario.setup_started,
                     scenario.setup_deadline, scenario.phase_started, scenario.phase_deadline,
                     gate->blocked_at, scenario.additional, scenario.returned_closed);
    scenario.finished = true;
    gate_open_locked(scenario.gate, abort, reason, &frames->opened);
}

static void *control(void *unused)
{
    (void)unused;
    struct scenario_frames frames = {0};
    gate_lock();
    const struct ingredient_gate *gate = scenario.gate;
    while (gate->state == GATE_ARMED && gate_wait_until_locked(scenario.setup_deadline))
        continue;

    if (gate->state == GATE_ARMED || gate->blocked_at > scenario.setup_deadline) {
        scenario.phase_started = scenario.setup_started;
        scenario.phase_deadline = scenario.setup_deadline;
        decision_locked(&frames, "prerequisite_incomplete", "setup",
                        !scenario.first_enter ? "initial_entry_missing" : "target_not_blocked_in_setup", true);
        goto done;
    }

    scenario.phase_started = gate->blocked_at;
    scenario.phase_deadline = gate_deadline(gate->blocked_at, INITIAL_MS);
    while (!scenario.first_return && gate_wait_until_locked(scenario.phase_deadline))
        continue;
    if (!scenario.first_return || scenario.first_return > scenario.phase_deadline) {
        decision_locked(&frames, "deadline_missed", "initial", "initial_return_deadline", true);
        goto done;
    }

    scenario.initial_ready = true;
    gate_notify_locked();
    scenario.phase_started = scenario.first_return > gate->blocked_at ?
                             scenario.first_return : gate->blocked_at;
    if (scenario.kind == SUBMIT_BLOCKED) {
        scenario.phase_deadline = gate_deadline(scenario.phase_started, SUBMIT_MS);
        while (!scenario.last_additional && gate_wait_until_locked(scenario.phase_deadline))
            continue;
        if (!scenario.last_additional || scenario.last_additional > scenario.phase_deadline)
            decision_locked(&frames, "deadline_missed", "additional", "additional_returns_deadline", true);
        else
            decision_locked(&frames, "satisfied", "additional", "additional_returns_closed", false);
    } else {
        scenario.phase_deadline = gate_deadline(scenario.phase_started, SETUP_MS);
        while (!scenario.sync_enter && gate_wait_until_locked(scenario.phase_deadline))
            continue;
        if (scenario.finished)
            goto done;
        if (!scenario.sync_enter || scenario.sync_enter > scenario.phase_deadline) {
            decision_locked(&frames, "prerequisite_incomplete", "sync_setup", "sync_entry_deadline", true);
        } else {
            scenario.phase_started = scenario.sync_enter;
            scenario.phase_deadline = gate_deadline(scenario.sync_enter, SYNC_MS);
            while (!scenario.finished && gate_wait_until_locked(scenario.phase_deadline))
                continue;
            if (!scenario.finished)
                decision_locked(&frames, "satisfied", "sync", "finite_window_elapsed", false);
        }
    }

done:
    gate_unlock();
    scenario_send(&frames);
    return NULL;
}

void scenario_start(uint64_t pool, int workers)
{
    if (progress_enabled()) {
        progress_start(pool, workers);
        return;
    }
    if (scenario.kind == STANDARD)
        return;
    if (pool != 1 || workers != 1 || scenario.gate)
        evidence_failure();
    gate_enable();
    struct event arm;
    gate_lock();
    scenario.setup_started = gate_now();
    scenario.setup_deadline = gate_deadline(scenario.setup_started, SETUP_MS);
    scenario.budget_deadline = gate_deadline(scenario.setup_started, 4000);
    scenario.gate = gate_arm_locked((struct gate_target){pool, 100, -1, SOUP}, &arm);
    gate_unlock();
    evidence_send(&arm);
    if (gate_controller_start(&scenario.controller, control, NULL, scenario.setup_deadline))
        judge_driver_error();
}

void scenario_mark(struct scenario_frames *frames, enum scenario_edge edge,
                   uint64_t pool, uint64_t batch, uint64_t generation,
                   int order, int bowls, uint64_t unserved)
{
    if (progress_enabled()) {
        progress_mark(&frames->api, edge, pool, batch, generation, order, bowls);
        return;
    }
    if (scenario.kind == STANDARD)
        return;
    if (!scenario.gate || pool != scenario.gate->target.pool || batch != 1)
        evidence_failure();
    gate_lock();
    uint64_t now = gate_now();
    bool closed = scenario.gate->state == GATE_BLOCKED;
    evidence_prepare(&frames->api, false, "scenario_api",
                     ",\"gate_protocol\":1,\"scenario\":\"%s\",\"gate\":%" PRIu64
                     ",\"pool\":%" PRIu64 ",\"batch\":%" PRIu64 ",\"generation\":%" PRIu64
                     ",\"order\":%d,\"api_edge\":\"%s\",\"at_ns\":%" PRIu64
                     ",\"closed\":%s,\"unserved\":%" PRIu64,
                     scenario.name, scenario.gate->id, pool, batch, generation, order,
                     edge_names[edge], now, closed ? "true" : "false", unserved);
    switch (edge) {
    case ORDER_ENTER:
        if (!scenario.first_enter && order == 100)
            scenario.first_enter = now;
        break;
    case ORDER_RETURN:
        if (order == 100) {
            scenario.first_return = now;
        } else {
            ++scenario.returned;
            if (closed)
                ++scenario.returned_closed;
            if (scenario.returned == scenario.additional)
                scenario.last_additional = now;
        }
        break;
    case SYNC_ENTER:
        scenario.sync_enter = now;
        break;
    case SYNC_RETURN:
        if (closed && scenario.kind == SYNC_BLOCKED) {
            scenario.phase_started = scenario.sync_enter;
            scenario.phase_deadline = gate_deadline(scenario.sync_enter, SYNC_MS);
            decision_locked(frames, unserved ? "early_return" : "prerequisite_incomplete", "sync",
                            unserved ? "unserved_while_closed" : "served_while_closed", true);
        }
        break;
    }
    gate_notify_locked();
    gate_unlock();
}

void scenario_send(const struct scenario_frames *frames)
{
    evidence_send(&frames->api);
    evidence_send(&frames->decision);
    evidence_send(&frames->opened);
    evidence_send(&frames->multi);
}

void scenario_after_order(void)
{
    if (progress_enabled()) {
        progress_after_order();
        return;
    }
    if (scenario.kind == STANDARD)
        return;
    gate_lock();
    while (!scenario.finished && (!scenario.initial_ready ||
           (scenario.additional && scenario.returned == scenario.additional))) {
        if (!gate_wait_until_locked(scenario.budget_deadline) && !scenario.finished) {
            gate_unlock();
            judge_driver_error();
        }
    }
    gate_unlock();
}

void scenario_finish(void)
{
    if (progress_enabled())
        progress_finish();
    if (scenario.kind != STANDARD && pthread_join(scenario.controller.thread, NULL))
        judge_driver_error();
}
