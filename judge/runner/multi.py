"""Read frozen fingerprints and decode bounded multi-pool observations."""

from dataclasses import dataclass
import re

MULTI_EVIDENCE = "multi_pool_observation"
VERSION = 1
DRAIN_MS = 1000
SCENARIOS = {"MP-04": "progress"}
CASES = {"G4-01", "G4-02", "MP-01", "MP-04"}
PRIVATE_PLAN_SOURCE = DEV_CONTROL_PATH = None
try:
    # The TA-only catalog is deliberately absent from the student export.
    from .multi_private import (PRIVATE_CASES, PRIVATE_SCENARIOS,
                                PRIVATE_PLAN_SOURCE, DEV_CONTROL_PATH)
except ModuleNotFoundError as error:
    if error.name != __package__ + ".multi_private":
        raise
else:
    SCENARIOS.update(PRIVATE_SCENARIOS)
    CASES.update(PRIVATE_CASES)
CASES = frozenset(CASES)
HOOK_ID = "pool generation batch order thread hook bowl invocation"
FIELDS = {
    "multi_api": "multi_protocol gate pool batch generation order bowls api_edge at_ns closed unserved",
    "multi_completion": HOOK_ID + " multi_protocol gate at_ns closed",
    "multi_survival": "multi_protocol gate pool survivor at_ns closed r12_ok stable_members",
    "multi_result": ("multi_protocol gate scenario outcome control_phase check reason target_pool observed_pool "
                     "setup_ns setup_deadline_ns accept_ns accept_deadline_ns phase_ns deadline_ns cutoff_ns "
                     "watchdog_ns complete_hooks missing_hooks returned_syncs retired_syncs accepted_orders"),
}
STRINGS = {"api_edge", "hook", "scenario", "outcome", "control_phase", "check", "reason"}
BOOLS = {"closed", "r12_ok", "stable_members"}
API_EDGES = {"order_enter", "order_return", "sync_enter", "sync_return", "retire", "destroy_enter", "destroy_return"}
RESULTS = {
    ("satisfied", "observe", "operation_observed"): "",
    ("prerequisite_incomplete", "setup", "target_not_blocked"): "",
    ("prerequisite_incomplete", "entry", "operation_entry_missing"): "",
    ("prerequisite_incomplete", "observe", "lifecycle_unverified"): "R12",
    ("deadline_missed", "setup", "initial_acceptance_missing"): "R8",
    ("deadline_missed", "accept", "additional_acceptance_missing"): "R8",
    ("deadline_missed", "observe", "additional_acceptance_missing"): "R8",
    ("deadline_missed", "observe", "destroy_pending"): "R12",
    ("deadline_missed", "observe", "independent_work_pending"): "R7",
    ("deadline_missed", "observe", "synchronization_pending"): "R10",
}


@dataclass(frozen=True)
class Multi:
    name: str
    scenario: str | None
    target: tuple | None
    observed_pool: int | None
    orders: tuple
    syncs: tuple
    api: tuple
    window_ms: int = 1000
    drain_ms: int = DRAIN_MS


def require(condition, reason):
    if not condition:
        raise ValueError(reason)


def read_plan_shape(plan, name):
    """Compute expected coverage from trusted fixture bytes for runner verification only."""
    require(name in CASES and plan.endswith(b"\n"), "unsupported multi-pool fixture")
    lines = plan.decode("ascii").splitlines()
    slots, pending, batches = {}, {}, {}
    seen, keys, watched_orders, watched_syncs, api = set(), [], [], [], []
    target = peer = None
    api_start = 0
    windows = 0
    closed = False
    for line in lines:
        require(re.fullmatch(r"[A-Za-z0-9]+(?: [A-Za-z0-9]+)*", line), "non-canonical plan bytes")
        action, *args = line.split(" ")
        if action == "idle":
            require(args == ["100", "250"] and slots and not any(pending.values()) and not closed,
                    "invalid planned idle window")
            windows += 1
            continue
        require(args and args[0] in {"A", "B"}, "invalid multi-pool slot")
        slot, *tail = args
        if action == "init":
            require(slot not in slots and len(tail) == 1 and 1 <= int(tail[0]) <= 32,
                    "invalid planned pool initialization")
            generation = len(batches) + 1
            batches[generation], slots[slot], pending[slot] = [], generation, []
            continue
        if action == "observe":
            require(len(tail) <= 1 and all(other in {"A", "B"} and other != slot for other in tail),
                    "invalid planned lifecycle observation")
            continue
        require(slot in slots, "operation on an inactive pool")
        pool = slots[slot]
        batch = len(batches[pool]) + 1
        if action == "order":
            require(len(tail) == 3, "invalid planned order")
            identity, soup, bowls = map(int, tail)
            require(identity not in seen and 0 <= identity <= 2**31 - 1 and 0 <= soup <= 2**31 - 1 and
                    1 <= bowls <= 1000, "invalid planned order values")
            seen.add(identity)
            generation = len(seen)
            pending[slot].append((identity, bowls))
            api.extend((edge, pool, batch, generation, identity, bowls) for edge in ("order_enter", "order_return"))
            if target and target[:3] == (pool, batch, identity):
                target = (*target[:3], generation, bowls)
            elif closed and pool == peer:
                watched_orders.append((pool, batch, generation, identity, bowls))
        elif action == "sync":
            require(not tail, "invalid planned sync")
            orders = pending[slot]
            batches[pool].append((len(orders), sum(bowls for _, bowls in orders)))
            keys.extend(f"{identity} {bowl} ".encode() for identity, bowls in sorted(orders) for bowl in range(bowls))
            orders.clear()
            api.extend((edge, pool, batch, 0, -1, 0) for edge in ("sync_enter", "sync_return", "retire"))
            if closed and pool == peer:
                watched_syncs.append((pool, batch))
        elif action == "destroy":
            require(not tail and batches[pool] and not pending.pop(slot), "invalid planned destroy")
            slots.pop(slot)
            api.extend((edge, pool, batch, 0, -1, 0) for edge in ("destroy_enter", "destroy_return"))
        elif action == "arm":
            require(not target and len(tail) == 2 and tail[1] == "soup" and len(slots) == 2,
                    "invalid planned ingredient gate")
            target = (pool, batch, int(tail[0]), 0, 0)
            peer = next(other for other in slots.values() if other != pool)
            api_start = len(api)
        elif action in {"await", "release"}:
            require(target and len(tail) == 1 and target[:3] == (pool, batch, int(tail[0])) and target[-1] and
                    closed == (action == "release"), "invalid planned gate transition")
            closed = not closed
        else:
            raise ValueError("unknown planned action")
    scenario = SCENARIOS.get(name)
    require(not slots and not closed and bool(scenario) == bool(target), "incomplete multi-pool plan")
    controlled_api = tuple(row for row in api[api_start:] if target and (
        row[1] == peer or (row[1], row[2], row[4]) == target[:3]))
    return (Multi(name, scenario, target, peer, tuple(watched_orders), tuple(watched_syncs), controlled_api),
            {pool: tuple(sizes) for pool, sizes in batches.items()}, keys, windows)


def validate_frame(record):
    require(record["multi_protocol"] == VERSION and record["gate"] == 1, "unsupported multi-pool version/gate")
    event = record["event"]
    if event != "multi_result":
        require(0 < record["at_ns"] <= record["mono_ns"] and record["pool"] > 0,
                "invalid multi-pool observation time or identity")
    if event == "multi_api":
        edge = record["api_edge"]
        require(edge in API_EDGES and record["batch"] > 0, "unsupported multi-pool API marker")
        require((edge.startswith("order_") and record["generation"] > 0 and record["order"] >= 0 and
                 1 <= record["bowls"] <= 1000) or
                (not edge.startswith("order_") and record["generation"] == 0 and record["order"] == -1 and
                 record["bowls"] == 0), "inconsistent multi-pool API identity")
    if event == "multi_completion":
        require(record["generation"] > 0 and record["batch"] > 0 and record["order"] >= 0 and
                record["invocation"] > 0 and record["thread"] > 0 and
                ((record["hook"] == "soup" and record["bowl"] == -1) or
                 (record["hook"] in {"noodle", "topping", "serve"} and 0 <= record["bowl"] < 1000)),
                "invalid multi-pool hook identity")
    if event == "multi_survival":
        require(record["survivor"] > 0 and record["pool"] != record["survivor"],
                "invalid multi-pool survival identities")
    if event == "multi_result":
        require(record["scenario"] in SCENARIOS.values() and record["target_pool"] > 0 and
                record["observed_pool"] > 0 and record["target_pool"] != record["observed_pool"] and
                record["check"] in {"", "R7", "R8", "R10", "R12"}, "invalid multi-pool result identity")


def _keys(row):
    return tuple(row[key] for key in ("pool", "batch", "generation", "order", "bowls"))


def _validate_window(result, start, end, case, denied):
    if result[end]:
        require(result[start] > 0 and result[end] - result[start] == case.window_ms * 1_000_000 and
                (denied or result[end] <= result["watchdog_ns"] - case.drain_ms * 1_000_000),
                "invalid multi-pool observation budget")


def observe_multi(records, case, complete):
    events = [r for r in records if r["event"] in FIELDS or r["event"] == "ingredient_gate"]
    if not case.scenario:
        require(not events, "ungated multi-pool case has control evidence")
        return None, None, None

    api = [r for r in events if r["event"] == "multi_api"]
    hooks = [r for r in events if r["event"] == "multi_completion"]
    survival = [r for r in events if r["event"] == "multi_survival"]
    gate = [r for r in events if r["event"] == "ingredient_gate"]
    results = [r for r in events if r["event"] == "multi_result"]
    pool, batch, identity, generation, _ = case.target
    for record in gate:
        require((record["pool"], record["order"], record["hook"], record["bowl"]) ==
                (pool, identity, "soup", -1) and record["gate"] == 1,
                "multi-pool gate disagrees with its trusted plan")
        if record["invocation"]:
            require((record["batch"], record["generation"]) == (batch, generation),
                    "multi-pool gate does not refer to the target's original generation")
    by_state = {r["gate_state"]: r for r in gate}
    require(len(results) <= 1 and len(by_state) == len(gate) and
            not {"released", "aborted"} <= by_state.keys(), "duplicate multi-pool decision or gate state")
    arm, blocked = by_state.get("armed"), by_state.get("blocked")
    opened = by_state.get("released") or by_state.get("aborted")
    opened_at = opened["mono_ns"] if opened else None
    expected_api = case.api
    for i, row in enumerate(api):
        require(i < len(expected_api) and (row["api_edge"], *_keys(row)) == expected_api[i],
                "multi-pool API observation disagrees with trusted plan")
    if complete:
        require(len(api) == len(expected_api), "missing multi-pool API observation")
    for row in api + hooks + survival:
        require(row["closed"] == bool(blocked and blocked["seq"] < row["seq"] and
                (not opened or row["seq"] < opened["seq"])), "inconsistent multi-pool closed-gate evidence")
    if not (arm and opened and results):
        return "missing", opened_at, None

    result, = results
    outcome, phase, reason = (result[k] for k in ("outcome", "control_phase", "reason"))
    declared = RESULTS.get((outcome, phase, reason))
    if outcome == "prerequisite_incomplete" and reason == "drain_reserve" and phase in {"setup", "accept", "entry", "observe"}:
        declared = ""
    require(declared == result["check"] and result["scenario"] == case.scenario and
            (result["target_pool"], result["observed_pool"]) == (pool, case.observed_pool) and
            0 < result["setup_ns"] <= arm["mono_ns"] and
            arm["seq"] < result["seq"] < opened["seq"] and opened["reason"] == reason and
            opened["gate_state"] == ("released" if outcome == "satisfied" else "aborted"),
            "inconsistent multi-pool decision or release")
    denied_phase = {"setup": "setup_deadline_ns", "accept": "accept_deadline_ns",
                    "entry": "deadline_ns", "observe": "deadline_ns"}
    for start, end in (("setup_ns", "setup_deadline_ns"), ("accept_ns", "accept_deadline_ns"),
                       ("phase_ns", "deadline_ns")):
        denied = reason == "drain_reserve" and end == denied_phase[phase]
        _validate_window(result, start, end, case, denied)
        if denied:
            require(max(result[end], result["mono_ns"]) >= result["watchdog_ns"] - case.drain_ms * 1_000_000,
                    "claimed insufficient drain reserve")
    cutoff = result["cutoff_ns"]
    require(0 < cutoff <= result["mono_ns"] <= opened["mono_ns"] and
            (not blocked or arm["seq"] < blocked["seq"] < result["seq"]), "invalid multi-pool cutoff")
    allowed_orders = set(case.orders)
    allowed_hooks = {(p, b, g, o, hook, bowl) for p, b, g, o, bowls in allowed_orders
                     for hook in ("soup", "noodle", "topping", "serve")
                     for bowl in (range(-1, 0) if hook == "soup" else range(bowls))}

    def before_cutoff(row):
        return row["closed"] and row["seq"] < result["seq"] and row["at_ns"] <= cutoff

    accepted = {_keys(row) for row in api if row["api_edge"] == "order_return" and before_cutoff(row)} & allowed_orders
    confirmed = set()
    for row in hooks:
        key = tuple(row[k] for k in ("pool", "batch", "generation", "order", "hook", "bowl"))
        require(key in allowed_hooks, "completion does not match a multi-pool order identity")
        if before_cutoff(row):
            confirmed.add(key)
    accept_ids = {key[:4] for key in accepted}
    observed_hooks = {key for key in confirmed if key[:4] in accept_ids}
    required_hooks = {key for key in allowed_hooks if key[:4] in accept_ids}
    missing = required_hooks - observed_hooks
    syncs = set(case.syncs)
    returned = {(r["pool"], r["batch"]) for r in api if r["api_edge"] == "sync_return" and
                not r["unserved"] and before_cutoff(r)} & syncs
    retired = {(r["pool"], r["batch"]) for r in api if r["api_edge"] == "retire" and before_cutoff(r)} & syncs
    require(retired <= returned and (len(accepted), len(observed_hooks), len(missing), len(returned), len(retired)) ==
            tuple(result[k] for k in ("accepted_orders", "complete_hooks", "missing_hooks", "returned_syncs", "retired_syncs")),
            "multi-pool frozen counts disagree with essential observations")
    require(len(survival) <= 1 and all(case.scenario == "destroy" and
            (r["pool"], r["survivor"]) == (case.observed_pool, pool) for r in survival),
            "multi-pool survival evidence is outside the typed predicate")
    destroy_return = any(r["api_edge"] == "destroy_return" and before_cutoff(r) for r in api)
    survived = destroy_return and any(r["r12_ok"] and r["stable_members"] and before_cutoff(r) for r in survival)
    initial_accepted = next((r for r in api if r["api_edge"] == "order_return" and r["pool"] == pool and
                            r["order"] == identity), None)
    setup_ok = (blocked and blocked["mono_ns"] <= result["setup_deadline_ns"] and initial_accepted and
                initial_accepted["at_ns"] <= result["setup_deadline_ns"] and initial_accepted["seq"] < result["seq"])
    predicate = survived if case.scenario == "destroy" else accepted == allowed_orders and not missing and retired == syncs
    if outcome == "satisfied":
        require(setup_ok and result["deadline_ns"] > 0 and predicate, "declared success lacks its operation predicate")
    elif reason != "drain_reserve":
        require(not predicate or not setup_ok, "miss contradicts the frozen operation predicate")
    details = {"result": result, "gates": gate, "api": api, "survival": survival,
               "accepted": sorted(accepted), "completed": sorted(observed_hooks), "missing": sorted(missing),
               "syncs_returned": sorted(returned), "syncs_retired": sorted(retired)}
    return outcome, opened_at, details
