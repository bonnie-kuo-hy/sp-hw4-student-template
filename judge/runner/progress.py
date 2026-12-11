"""Configuration and validation of progress-protocol 1, compatible with evidence schema 2."""

from dataclasses import dataclass

PROGRESS_EVIDENCE = "same_pool_progress_observation"
PROGRESS_WINDOWS = dict(setup_ms=1000, accept_ms=1000, progress_ms=1000, drain_ms=1000)
PROGRESS_NAMES = {
    "soup_progress": ("soup", 1),
    "soup_progress_with_b": ("soup", 2),
    "noodle_progress": ("noodle", 1),
    "topping_progress_with_b": ("topping", 2),
}
EVENTS = {"progress_api", "progress_result", "progress_completion"}
KINDS = ("noodle", "soup", "topping")
HOOKS = (*KINDS, "serve")
MS = 1_000_000


@dataclass(frozen=True)
class Progress:
    name: str
    orders: tuple[tuple[int, int], ...]
    bowl: int
    setup_ms: int
    accept_ms: int
    progress_ms: int
    drain_ms: int

    @property
    def hook(self):
        return PROGRESS_NAMES[self.name][0]

    def wire(self):
        (aid, size), *other = self.orders
        bid, b_size = other[0] if other else (-1, 0)
        return ",".join(map(str, (KINDS.index(self.hook), aid, size, self.bowl, bid, b_size,
                                 self.setup_ms, self.accept_ms, self.progress_ms, self.drain_ms)))


def _require(ok, detail):
    if not ok:
        raise ValueError(detail)


def read_progress(raw, workers, batches, wall_ms):
    _require(isinstance(raw, dict) and raw.keys() == {"scenario", "bowl", *PROGRESS_WINDOWS},
             "invalid progress control")
    name = raw["scenario"]
    _require(isinstance(name, str) and name in PROGRESS_NAMES, "unknown progress scenario")
    hook, order_count = PROGRESS_NAMES[name]
    _require(workers >= 2 and len(batches) == 1 and len(batches[0]) == order_count,
             "progress requires at least two workers and a matching workload")
    windows = {key: raw[key] for key in PROGRESS_WINDOWS}
    _require(all(type(value) is int and 0 < value <= 2**32 - 1 for value in windows.values()) and
             windows["drain_ms"] >= 1000, "invalid progress timing")
    required_ms = sum(windows.values()) - (0 if order_count == 2 else windows["accept_ms"])
    _require(required_ms < wall_ms, "progress lacks wall/drain budget")
    orders = tuple((order, size) for order, _, size in batches[0])
    bowl = raw["bowl"]
    _require(type(bowl) is int and (bowl == -1 if hook == "soup" else 0 <= bowl < orders[0][1]),
             "progress gate target disagrees with case")
    return Progress(name, orders, bowl, **windows)


def validate_frame(row):
    event = row["event"]
    _require(row["progress_protocol"] == 1 and row["gate"] == 1, "unsupported progress protocol")
    if event == "progress_api":
        _require(row["api_edge"] in {"order_enter", "order_return", "sync_enter", "sync_return"} and
                 row["pool"] == row["batch"] == 1 and 0 < row["at_ns"] <= row["mono_ns"], "invalid API marker")
        is_order = row["api_edge"].startswith("order")
        _require((row["order"] >= 0 and row["generation"] > 0 and 1 <= row["bowls"] <= 1000)
                 if is_order else (row["order"] == -1 and row["generation"] == row["bowls"] == 0),
                 "invalid API identity")
    if event == "progress_completion":
        _require(row["pool"] == row["batch"] == 1 and row["order"] >= 0 and row["generation"] > 0 and
                 row["invocation"] > 0 and row["thread"] > 0 and 0 < row["at_ns"] <= row["mono_ns"] and
                 (row["bowl"] == -1 if row["hook"] == "soup" else 0 <= row["bowl"] < 1000),
                 "invalid completion identity")


def _timeline(records, control, final):
    got = [r for r in records if r["event"] in EVENTS or r["event"] == "ingredient_gate"]
    api = [r for r in got if r["event"] == "progress_api"]
    completions = [r for r in got if r["event"] == "progress_completion"]
    result = [r for r in got if r["event"] == "progress_result"]
    gates = [r for r in got if r["event"] == "ingredient_gate"]
    _require(len(result) <= 1 and len(gates) <= 3, "duplicate progress result/gate")
    states = [r["gate_state"] for r in gates]
    _require(states in ([], ["armed"], ["armed", "blocked"], ["armed", "aborted"],
                        ["armed", "blocked", "released"], ["armed", "blocked", "aborted"]),
             "invalid progress gate lifecycle")
    _require(all((r["gate"], r["pool"], r["order"], r["hook"], r["bowl"]) ==
                 (1, 1, control.orders[0][0], control.hook, control.bowl) for r in gates),
             "progress gate target disagrees with case")
    _require(all(a["mono_ns"] <= b.get("at_ns", b["mono_ns"]) for a, b in zip(got, got[1:])),
             "incoherent progress timestamps")
    arm = gates[0] if gates else None
    block = gates[1] if "blocked" in states else None
    opened = gates[-1] if states and states[-1] in {"released", "aborted"} else None
    end = result[0] if result else None
    if got:
        _require(arm is got[0], "progress observation precedes arm")
    if opened:
        _require(end and arm["seq"] < end["seq"] < opened["seq"] and
                 end["reason"] == opened["reason"], "release lacks matching frozen decision")
        if block:
            _require(block["seq"] < end["seq"] and all(
                opened[k] == block[k] for k in ("batch", "generation", "invocation", "thread")),
                "gate identity changed")
    _require(not final or (opened and end), "missing completed progress protocol")

    expected_api = [(edge, order, size) for order, size in control.orders
                    for edge in ("order_enter", "order_return")] + [
                        ("sync_enter", -1, 0), ("sync_return", -1, 0)]
    _require(len(api) <= len(expected_api) and (not final or len(api) == len(expected_api)) and
             all((r["api_edge"], r["order"], r["bowls"]) == wanted for r, wanted in zip(api, expected_api)),
             "progress API extent or order disagrees with workload")
    entries = {r["order"]: r for r in api if r["api_edge"] == "order_enter"}
    accepted = {r["order"]: r for r in api if r["api_edge"] == "order_return"}
    _require(all(r["generation"] == entries[oid]["generation"] for oid, r in accepted.items()) and
             len({r["generation"] for r in entries.values()}) == len(entries), "progress API generation mismatch")
    if block:
        a = entries.get(control.orders[0][0])
        _require(a and a["seq"] < block["seq"] and (block["batch"], block["generation"]) == (1, a["generation"]),
                 "unregistered progress gate invocation")

    def before_release(row):
        return not opened or row["seq"] < opened["seq"]

    def closed(row):
        return block is not None and block["seq"] < row["seq"] and before_release(row)

    def identity(row):
        return tuple(row[k] for k in ("pool", "batch", "order", "generation", "hook", "bowl"))

    seen = {}
    passed = set()
    for r in api + completions:
        _require(r["closed"] == closed(r), "marker gate state disagrees with observation order")
    for r in completions:
        order = entries.get(r["order"])
        key = identity(r)
        _require(order and order["seq"] < r["seq"] and order["generation"] == r["generation"] and
                 r["bowl"] < order["bowls"] and key not in seen and r["invocation"] not in passed,
                 "unknown or duplicate progress completion")
        seen[key] = r
        passed.add(r["invocation"])
    return api, arm, block, opened, end, entries, accepted, seen


def _required(oid, size, generation, control):
    keys = {(1, 1, oid, generation, hook, bowl) for hook in HOOKS
            for bowl in (range(-1, 0) if hook == "soup" else range(size))}
    if oid != control.orders[0][0]:
        return keys, set()
    forbidden = {(1, 1, oid, generation, "serve", bowl)
                 for bowl in (range(size) if control.hook == "soup" else (control.bowl,))}
    return keys - forbidden - {(1, 1, oid, generation, control.hook, control.bowl)}, forbidden


def observe_progress(records, control, final):
    _require(not any(r["event"].startswith("scenario_") for r in records), "mixed gate protocols")
    api, arm, block, opened, result, entries, accepted, seen = _timeline(records, control, final)
    if not result or not opened:
        return "missing", None, None
    phase, outcome = result["control_phase"], result["outcome"]
    _require(phase in {"setup", "accept_b", "progress"} and
             outcome in {"satisfied", "deadline_missed", "prerequisite_incomplete"} and
             (opened["gate_state"] == "released") == (outcome == "satisfied"), "invalid progress outcome")
    deadline, phase_ns = result["deadline_ns"], result["phase_ns"]
    setup_deadline, setup_ns = result["setup_deadline_ns"], result["setup_ns"]
    last_blocked = result["blocked_ns"]
    cap = result["cutoff_ns"]
    _require(result["watchdog_ns"] - control.drain_ms * MS == cap and
             0 < setup_ns <= arm["mono_ns"] and setup_deadline == setup_ns + control.setup_ms * MS and
             (setup_ns <= last_blocked <= block["mono_ns"] if block else last_blocked == 0),
             "invalid progress timing/budget")
    aid = control.orders[0][0]
    bids = [oid for oid, _ in control.orders[1:]]

    def before(when):
        return {oid: r for oid, r in accepted.items() if r["seq"] < result["seq"] and r["at_ns"] <= when}

    a_time = before(setup_deadline).get(aid, {}).get("at_ns")
    has_a = bool(a_time and 0 < last_blocked <= setup_deadline)
    initial_ready = max(a_time or 0, last_blocked)
    b = entries.get(bids[0]) if bids else None
    if b and b["seq"] < result["seq"]:
        _require(has_a and b["at_ns"] >= initial_ready, "B submitted before A readiness")
    if phase == "setup":
        _require(phase_ns == setup_ns and deadline == setup_deadline, "invalid setup window")
    else:
        _require(has_a, "progress started without A prerequisites")
        acceptance_deadline = initial_ready + control.accept_ms * MS
        if phase == "accept_b":
            _require(bids and phase_ns == initial_ready and deadline == acceptance_deadline,
                     "invalid B acceptance window")
        else:
            accepted_b = before(acceptance_deadline)
            _require(all(oid in accepted_b for oid in bids) and deadline == phase_ns + control.progress_ms * MS and
                     phase_ns == max([initial_ready, *(accepted_b[oid]["at_ns"] for oid in bids)]),
                     "invalid progress window or B acceptance")

    cutoff = min(deadline, cap)
    accepted_by_cutoff = before(cutoff)
    per_order = []
    fully_observed = bool(set(accepted_by_cutoff) == {oid for oid, _ in control.orders})
    for oid, size in control.orders:
        entry = entries.get(oid)
        generation = entry["generation"] if entry else 0
        required, forbidden = _required(oid, size, generation, control)
        if oid not in accepted_by_cutoff:
            required.clear()
        frozen = {key for key in required if key in seen and
                  seen[key]["seq"] < result["seq"] and seen[key]["at_ns"] <= cutoff}
        missing = required - frozen
        fully_observed &= not missing
        per_order.append(dict(order=oid, accepted=oid in accepted_by_cutoff, required=sorted(required),
                              completed=sorted(frozen), missing=sorted(missing),
                              dependent_serves_closed=sorted(key for key in forbidden if key in seen and seen[key]["closed"]),
                              late=sorted(key for key in required - frozen if key in seen)))

    reason = result["reason"]
    if outcome == "satisfied":
        _require(reason == "independent_work_observed" and phase == "progress" and deadline <= cap and fully_observed,
                 "satisfied result lacks independent work")
    elif outcome == "deadline_missed":
        _require(reason == "independent_work_pending" and phase == "progress" and deadline <= cap and
                 result["mono_ns"] >= deadline and not fully_observed, "progress miss lacks incomplete facts")
    else:
        if reason.startswith("no_full_"):
            expected_reason = {"setup": "no_full_setup_window", "accept_b": "no_full_acceptance_window",
                               "progress": "no_full_progress_window"}[phase]
            _require(reason == expected_reason and (deadline > cap or result["mono_ns"] > cap),
                     "missing insufficient-window facts")
        else:
            _require(result["mono_ns"] >= deadline and (
                (phase == "setup" and not has_a and reason in {"initial_entry_missing", "target_not_blocked",
                                                             "initial_acceptance_missing"}) or
                (phase == "accept_b" and not all(oid in accepted_by_cutoff for oid in bids) and
                 reason == "b_acceptance_missing")), "invalid prerequisite outcome")
    _require(all(r["seq"] > opened["seq"] for r in api if r["api_edge"].startswith("sync")),
             "sync entered while the progress gate was closed")
    return outcome, opened["mono_ns"], {
        "decision": result, "arm": arm, "blocked": block, "opened": opened, "api": api,
        "orders": per_order,
    }
