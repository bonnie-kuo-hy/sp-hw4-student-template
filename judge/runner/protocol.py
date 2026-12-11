"""Decode and check the instrumented Kitchen's bounded JSONL protocol."""

from dataclasses import dataclass
import json
import re

from .delay import KINDS, SELECTOR_CAP, VERSION as DELAY_VERSION
from . import idle, lifecycle, multi
from .progress import EVENTS as PROGRESS_EVENTS, Progress, observe_progress, validate_frame

from .model import (
    CHECKS, EVIDENCE_SCHEMA, POLICY_VERSION, POST_SYNC_ACCESS, SCENARIOS, SCENARIO_WINDOWS,
    SYNC_SAFETY,
)

UINT64 = 2**64 - 1
HOOKS = {"noodle", "soup", "topping", "serve"}
PHASES = {"idle", "init", "order", "sync", "destroy"}
C3 = {"main", "foreign", "unknown", "same_pool_role_unknown", "ta_helper"}
C8 = {"snapshot_ok", "unregistered", "changed_metadata", "lifetime_only",
      "unknown_address_history_limited"}
CAUSES = {"student", "infra", "uncertain"}
TRACE = {"api", "order_lifecycle", "hook_enter", "hook_pre_return", "thread_pending", "thread_start",
         "thread_created", "thread_exit", "ingredient_delay"}
WORD = re.compile(r"[0-9a-f]{16}")
COMMON = "schema policy run event seq mono_ns".split()
HOOK_ID = "pool generation batch order thread hook bowl invocation"
HOOK_ENTRY = HOOK_ID + (" caller_pool c3 c8 check cause entered already_in_flight"
                        " missing_markers wrong_input n s t")
FIELDS = {
    "run_start": "trace_cap",
    "registry_stats": "active_peak table_peak retired history_capacity history_evictions recent_address_reuses",
    "ingredient_gate": HOOK_ID + " gate_protocol gate gate_state reason",
    "scenario_api": "gate_protocol scenario gate pool batch generation order api_edge at_ns closed unserved",
    "scenario_result": ("gate_protocol scenario gate outcome control_phase reason setup_ns "
                        "setup_deadline_ns phase_ns deadline_ns blocked_ns additional returns_closed"),
    "delay_config": "delay_version delay_profile seed budget_us selectors provenance",
    "delay_selector": "hook order bowl fixed_us jitter_min_us jitter_max_us",
    "ingredient_delay": HOOK_ID + " provenance delay_us start_ns end_ns interruptions",
    "progress_api": "progress_protocol gate pool batch generation order bowls api_edge at_ns closed",
    "progress_completion": HOOK_ID + " progress_protocol gate at_ns closed",
    "progress_result": ("progress_protocol gate outcome control_phase reason setup_ns setup_deadline_ns "
                        "phase_ns deadline_ns blocked_ns cutoff_ns watchdog_ns"),
    "trace_limit": "",
    "final": "pools batches orders bowls hooks c3_failed c8_failed unknown_caller role_gap helper_error trace_dropped",
    "batch": "pool batch orders bowls hooks missing duplicates",
    "pool": "pool workers batches created started exited create_failed creating callers",
    "abort": "cause reason check pool generation",
    "order_issue": "check reason pool generation batch order bowl",
    "order_lifecycle": "pool batch order generation state",
    "api": "pool batch phase edge",
    "hook_enter": HOOK_ENTRY,
    "hook_issue": HOOK_ENTRY,
    "hook_pre_return": HOOK_ID + " value",
    "thread_pending": "thread pool creator phase origin",
    "thread_start": "thread pool",
    "thread_created": "thread pool error",
    "thread_exit": "thread pool",
}
STRINGS = {"policy", "run", "event", "cause", "reason", "check", "phase", "edge", "hook", "c3",
           "c8", "origin", "state", "gate_state", "scenario", "api_edge", "outcome", "control_phase", "value", "n", "s", "t",
           "delay_version", "delay_profile", "provenance"}
BOOLS = {"helper_error", "wrong_input", "closed"}
ABORT_CHECKS = {
    "unserved_at_sync": SYNC_SAFETY,
    "ambiguous_pool_handle": "C6",
    "sync_metadata": "C8",
    "hook_completion_metadata": "C8",
}
ORDER_CHECKS = {
    "missing_soup": "R1",
    "missing_noodle": "R2",
    "missing_topping": "R2",
    "noncanonical_input": "R5",
    "result_changed_after_serve_store": "C8",
    "noncanonical_result": "WRONG_RESULT",
}


@dataclass
class Evidence:
    records: tuple
    observed: frozenset
    abort: str | None
    complete: bool
    compromised: bool
    incomplete_caller: bool
    error: str | None
    scenario_status: str | None = None
    gate_open_ns: int | None = None
    progress: dict | None = None
    delay_configured: bool = False
    lifecycle: dict | None = None
    idle: dict | None = None
    multi: dict | None = None


class ControlEvidenceError(ValueError):
    """A recognized control frame was rejected after validating its envelope."""


def _require(test, detail):
    if not test:
        raise ValueError(detail)


def _unique(pairs):
    obj = {}
    for key, value in pairs:
        _require(key not in obj, "duplicate JSON key")
        obj[key] = value
    return obj


def _member(record, key, options):
    if key in record:
        _require(record[key] in options, f"invalid {key}")


def _fields(obj, fields, strings, bools):
    _require(set(obj) == set(COMMON) | set(fields.split()), "unexpected frame fields")
    for key, value in obj.items():
        if key in strings:
            _require(type(value) is str and len(value) <= 64, f"invalid {key}")
        elif key in bools:
            _require(type(value) is bool, f"invalid {key}")
        else:
            low = -1 if key == "order" else -2**31 if key == "bowl" else 0
            _require(type(value) is int and low <= value <= UINT64, f"invalid {key}")


def _frame(line, run_id):
    _require(0 < len(line) < 1536, "invalid frame length")
    obj = json.loads(line.decode("ascii"), object_pairs_hook=_unique)
    _require(type(obj) is dict and type(obj.get("event")) is str, "invalid evidence object")
    event = obj["event"]
    _require(type(obj.get("schema")) is int and obj["schema"] == EVIDENCE_SCHEMA and
             obj.get("policy") == POLICY_VERSION and obj.get("run") == run_id and
             type(obj.get("seq")) is int and 0 < obj["seq"] <= UINT64 and
             type(obj.get("mono_ns")) is int and 0 <= obj["mono_ns"] <= UINT64,
             "run/schema/policy/sequence mismatch")
    if event in lifecycle.FIELDS or event in idle.FIELDS or event in multi.FIELDS:
        try:
            if event in lifecycle.FIELDS:
                flags = BOOLS | {"detached"} if event == "thread_lifecycle" else BOOLS
                _fields(obj, lifecycle.FIELDS[event], STRINGS | lifecycle.STRINGS, flags)
                _member(obj, "phase", PHASES)
                lifecycle.validate_frame(obj)
            elif event in idle.FIELDS:
                _fields(obj, idle.FIELDS[event], STRINGS | idle.STRINGS, BOOLS | idle.BOOLS)
                idle.validate_frame(obj)
            else:
                _fields(obj, multi.FIELDS[event], STRINGS | multi.STRINGS, BOOLS | multi.BOOLS)
                multi.validate_frame(obj)
        except ValueError as error:
            raise ControlEvidenceError(str(error)) from error
        return obj
    _require(event in FIELDS, "unknown event")
    _fields(obj, FIELDS[event], STRINGS, BOOLS)
    _member(obj, "phase", PHASES)
    _member(obj, "edge", {"begin", "end"})
    _member(obj, "state", {"submitting", "accepted", "synchronized", "retired"})
    _member(obj, "origin", {"student", "helper", "unknown"})
    _member(obj, "hook", HOOKS)
    _member(obj, "c3", C3)
    _member(obj, "c8", C8)
    if event in {"delay_config", "ingredient_delay"}:
        _require(obj["provenance"] == "ta_delay", "invalid delay provenance")
    if event == "ingredient_delay":
        _require(obj["hook"] in KINDS and obj["pool"] > 0 and obj["generation"] > 0 and
                 obj["batch"] > 0 and obj["order"] >= 0 and obj["invocation"] > 0 and
                 (obj["bowl"] == -1 if obj["hook"] == "soup" else 0 <= obj["bowl"] < 1000) and
                 0 < obj["delay_us"] * 1000 <= obj["end_ns"] - obj["start_ns"] and
                 obj["end_ns"] <= obj["mono_ns"], "invalid ingredient delay")
    if event in PROGRESS_EVENTS:
        try:
            validate_frame(obj)
        except ValueError as error:
            raise ControlEvidenceError(str(error)) from error
    if event.startswith("scenario_"):
        _require(obj["gate_protocol"] == 1 and obj["scenario"] in SCENARIOS and obj["gate"] > 0,
                 "unsupported scenario protocol")
    if event == "scenario_api":
        _member(obj, "api_edge", {"order_enter", "order_return", "sync_enter", "sync_return"})
        order = obj["api_edge"].startswith("order")
        _require(obj["pool"] == obj["batch"] == 1 and 0 < obj["at_ns"] <= obj["mono_ns"] and
                 ((obj["generation"] > 0 and obj["order"] >= 0) if order else
                  (obj["generation"] == 0 and obj["order"] == -1)), "invalid scenario API marker")
    if event == "ingredient_gate":
        _member(obj, "gate_state", {"armed", "blocked", "released", "aborted"})
        _require(obj["gate_protocol"] == 1 and obj["gate"] > 0 and obj["pool"] > 0 and
                 obj["order"] >= 0 and obj["hook"] != "serve" and
                 (obj["bowl"] == -1 if obj["hook"] == "soup" else 0 <= obj["bowl"] < 1000),
                 "invalid ingredient gate identity")
        tokens = tuple(obj[k] for k in ("generation", "batch", "invocation", "thread"))
        _require(not any(tokens) if obj["gate_state"] == "armed" else
                 all(tokens) or (obj["gate_state"] == "aborted" and not any(tokens)),
                 "invalid ingredient gate invocation")
    if obj.get("check") == "C5":
        raise ControlEvidenceError("unsupported C5 runtime provenance")
    if event == "order_issue":
        _member(obj, "check", CHECKS | {"WRONG_RESULT"})
    else:
        _member(obj, "check", CHECKS | {""})
    _member(obj, "cause", CAUSES | ({"none"} if event != "abort" else set()))
    if event == "abort":
        _require(obj["check"] == ABORT_CHECKS.get(obj["reason"], ""),
                 "check disagrees with abort reason")
    if event == "order_issue":
        _require(obj["check"] == ORDER_CHECKS.get(obj["reason"]),
                 "check disagrees with order issue")
    if event in {"hook_enter", "hook_issue"}:
        _require((obj["check"] == POST_SYNC_ACCESS) == (obj["c8"] == "lifetime_only"),
                 "post-sync check disagrees with hook lifetime")
        _member(obj, "check", {"", "R1", "R2", "R4", POST_SYNC_ACCESS})
    for key in {"n", "s", "t", "value"} & obj.keys():
        _require(WORD.fullmatch(obj[key]), "invalid exact 64-bit word")
    if "missing_markers" in obj:
        _require(obj["missing_markers"] <= 7, "invalid ingredient mask")
    return obj


def _summary(records, expected, trace):
    start = [r for r in records if r["event"] == "run_start"]
    finals = [r for r in records if r["event"] == "final"]
    _require(len(start) <= 1 and len(finals) <= 1, "duplicate boundary frame")
    if start:
        _require(start[0]["seq"] == 1 and start[0]["trace_cap"] == 4096, "invalid start frame")
    if not start or not finals:
        return False
    final = finals[0]
    if any(_aborted(r) for r in records):
        return False
    _require(final is records[-1], "events after final")
    seq_complete = all(r["seq"] == i for i, r in enumerate(records, 1))
    if not seq_complete:
        return False

    pools = [r for r in records if r["event"] == "pool"]
    batches = [r for r in records if r["event"] == "batch"]
    issues = [r for r in records if r["event"] == "hook_issue"]
    limits = [r for r in records if r["event"] == "trace_limit"]
    traces = [r for r in records if r["event"] in TRACE]
    _require(len(limits) <= 1 and bool(limits) == bool(final["trace_dropped"]) and
             len(traces) <= start[0]["trace_cap"] and (trace or not (traces or limits)),
             "invalid trace counts")
    if limits:
        _require(len(traces) == start[0]["trace_cap"], "trace truncated below capacity")
    _require(len(pools) == final["pools"] and len(batches) == final["batches"] and
             {p["pool"] for p in pools} == set(range(1, len(pools) + 1)), "missing/invalid pool or batch summary")
    per_pool = {p["pool"]: [] for p in pools}
    for batch in batches:
        _require(batch["pool"] in per_pool, "unknown batch pool")
        per_pool[batch["pool"]].append(batch["batch"])
        _require(batch["hooks"] + batch["missing"] == batch["orders"] + 3 * batch["bowls"] +
                 batch["duplicates"], "inconsistent batch counters")
    for p in pools:
        ids = per_pool[p["pool"]]
        _require(p["batches"] == len(ids) and all(key == i for i, key in enumerate(ids, 1)) and
                 1 <= p["workers"] <= 32 and p["exited"] <= p["started"] <= p["created"] + p["creating"],
                 "inconsistent pool summary")
    for key in ("orders", "bowls", "hooks"):
        _require(final[key] == sum(b[key] for b in batches), f"inconsistent final {key}")
    _require(final["unknown_caller"] == sum(r["c3"] == "unknown" for r in issues) and
             final["c3_failed"] == sum(r["c3"] in {"main", "foreign"} for r in issues) and
             final["c8_failed"] == sum(r["c8"] in {"unregistered", "changed_metadata"} for r in issues) and
             final["hooks"] == final["role_gap"] + final["unknown_caller"] + final["c3_failed"] and
             not final["helper_error"], "inconsistent per-call counters")
    capacity = [r for r in records if r["event"] == "registry_stats"]
    _require(len(capacity) <= 1, "duplicate registry capacity summary")
    if capacity:
        data, = capacity
        _require(data["retired"] == final["orders"] and data["history_capacity"] == 256 and
                 data["history_evictions"] == max(0, data["retired"] - data["history_capacity"]) and
                 data["recent_address_reuses"] <= data["retired"] and
                 data["active_peak"] <= data["table_peak"] // 2,
                 "inconsistent registry capacity statistics")
    if isinstance(expected, dict):
        actual = {pool: tuple((b["orders"], b["bowls"]) for b in batches if b["pool"] == pool)
                  for pool in per_pool}
        _require(actual == expected, "per-pool batch coverage differs from trusted input")
    elif expected is not None:
        _require(len(pools) == 1 and tuple((b["orders"], b["bowls"]) for b in batches) == expected,
                 "batch coverage differs from trusted input")
    return True


def _aborted(record):
    return record["event"] in {"hook_issue", "abort"} and record["cause"] != "none"


def _facts(records):
    found = set()
    causes = set()
    incomplete = False
    for rec in records:
        event = rec["event"]
        if _aborted(rec):
            causes.add(rec["cause"])
        if event in {"abort", "hook_issue", "order_issue"} and rec.get("cause") != "infra":
            if rec["check"]:
                found.add(rec["check"])
        if event == "hook_issue" and rec["cause"] != "infra":
            if rec["c3"] in {"main", "foreign"}:
                found.add("C3")
            if rec["c8"] in {"unregistered", "changed_metadata"}:
                found.add("C8")
            if rec["missing_markers"]:
                found.add("R3")
            if rec["wrong_input"]:
                found.add("R5")
            incomplete |= rec["c3"] == "unknown"
    cause = next((c for c in ("infra", "student", "uncertain") if c in causes), None)
    return frozenset(found), cause, incomplete


def _scenario(records, control, final, expect_batches):
    timeline = [r for r in records if r["event"] in {"ingredient_gate", "scenario_api", "scenario_result"}]
    gates = [r for r in timeline if r["event"] == "ingredient_gate"]
    api = [r for r in records if r["event"] == "scenario_api"]
    results = [r for r in records if r["event"] == "scenario_result"]
    if control is None:
        _require(not (api or results or (expect_batches and gates)), "unexpected scenario evidence")
        return None, None
    _require(all(a["mono_ns"] <= b["mono_ns"] for a, b in zip(timeline, timeline[1:])),
             "inconsistent scenario observation timeline")
    _require(all(r["scenario"] == control.name and r["gate"] == 1 for r in api + results) and
             all((r["gate"], r["pool"], r["order"], r["hook"], r["bowl"]) == (1, 1, 100, "soup", -1)
                 for r in gates), "scenario/ingredient target disagrees with case")
    events = [(edge, order) for order in control.orders for edge in ("order_enter", "order_return")]
    events.extend((("sync_enter", -1), ("sync_return", -1)))
    _require(len(api) <= len(events) and all((r["api_edge"], r["order"]) == edge
             for r, edge in zip(api, events)), "unexpected scenario API sequence")
    for a, b in zip(api[::2], api[1::2]):
        _require(a["generation"] == b["generation"] and a["at_ns"] <= b["at_ns"],
                 "unpaired scenario API operation")
    _require(len(results) <= 1 and len({g["gate_state"] for g in gates}) == len(gates),
             "duplicate scenario decision or gate state")
    by_state = {g["gate_state"]: g for g in gates}
    arm, blocked = (by_state.get(state) for state in ("armed", "blocked"))
    opened = by_state.get("released") or by_state.get("aborted")
    _require(not ({"released", "aborted"} <= by_state.keys()), "gate opened twice")
    opened_at = opened["mono_ns"] if opened else None
    if not results or not arm or not opened:
        return "missing", opened_at

    result = results[0]
    phase, outcome, reason = (result[key] for key in ("control_phase", "outcome", "reason"))
    allowed = {
        ("setup", "prerequisite_incomplete"): {"initial_entry_missing", "target_not_blocked_in_setup"},
        ("initial", "deadline_missed"): {"initial_return_deadline"},
        ("additional", "satisfied"): {"additional_returns_closed"},
        ("additional", "deadline_missed"): {"additional_returns_deadline"},
        ("sync_setup", "prerequisite_incomplete"): {"sync_entry_deadline"},
        ("sync", "satisfied"): {"finite_window_elapsed"},
        ("sync", "early_return"): {"unserved_while_closed"},
        ("sync", "prerequisite_incomplete"): {"served_while_closed"},
    }
    window = {"setup": "setup_ms", "sync_setup": "setup_ms", "sync": "sync_ms",
              "initial": "initial_ms", "additional": "submission_ms"}.get(phase)
    _require(window is not None and reason in allowed.get((phase, outcome), ()) and opened["reason"] == reason and
             opened["gate_state"] == ("released" if outcome == "satisfied" else "aborted") and
             result["additional"] == len(control.orders) - 1 and
             result["setup_deadline_ns"] - result["setup_ns"] == SCENARIO_WINDOWS["setup_ms"] * 1_000_000 and
             result["deadline_ns"] - result["phase_ns"] == SCENARIO_WINDOWS[window] * 1_000_000 and
             arm["seq"] < result["seq"] < opened["seq"] and
             (not api or arm["seq"] < api[0]["seq"]), "invalid phase or release decision")
    if blocked:
        _require(arm["seq"] < blocked["seq"] < result["seq"] and
                 0 < result["blocked_ns"] <= blocked["mono_ns"] and
                 all(blocked[key] == opened[key] for key in ("thread", "invocation", "generation", "batch")),
                 "inconsistent blocked invocation")
        if api:
            _require(api[0]["seq"] < blocked["seq"] and api[0]["generation"] == blocked["generation"],
                     "gate blocked outside target order")
        _require(all(r["closed"] == (blocked["seq"] < r["seq"] < opened["seq"]) for r in api),
                 "inconsistent closed predicate")
    elif result["blocked_ns"] or opened["thread"]:
        return "missing", opened_at
    closed_returns = [r for r in api if r["api_edge"] == "order_return" and r["order"] != 100 and
                      r["seq"] < result["seq"] and r["closed"]]
    _require(len(closed_returns) == result["returns_closed"], "inconsistent closed-return count")
    if outcome == "satisfied":
        if final and len(api) != len(events):
            return "missing", opened_at
        _require(blocked is not None and len(api) >= 2 and api[1]["api_edge"] == "order_return" and
                 api[1]["seq"] < result["seq"] and result["blocked_ns"] <= result["setup_deadline_ns"] and
                 api[1]["at_ns"] <= result["blocked_ns"] + SCENARIO_WINDOWS["initial_ms"] * 1_000_000, "missing accepted/blocked prerequisite")
        if phase == "additional":
            _require(result["additional"] and len(closed_returns) == result["additional"] and
                     closed_returns[-1]["at_ns"] <= result["deadline_ns"],
                     "additional returns were not observed in the closed window")
        else:
            sync = next((r for r in api if r["api_edge"] == "sync_enter"), None)
            _require(result["additional"] == 0 and sync and sync["closed"] and
                     sync["at_ns"] == result["phase_ns"] and
                     result["mono_ns"] >= result["deadline_ns"] and
                     all(r["seq"] > opened["seq"] for r in api if r["api_edge"] == "sync_return"),
                     "invalid controlled sync window")
    if phase == "sync" and reason != "finite_window_elapsed":
        returned = next((r for r in api if r["api_edge"] == "sync_return"), None)
        if returned is None:
            return "missing", opened_at
        _require(returned["closed"] and returned["seq"] < result["seq"] and
                 bool(returned["unserved"]) == (outcome == "early_return"),
                 "early sync decision disagrees with return snapshot")
    if phase in {"initial", "additional"} and outcome == "deadline_missed":
        marker = api[1] if phase == "initial" and len(api) > 1 else (
            closed_returns[-1] if phase == "additional" and
            len(closed_returns) == result["additional"] else None)
        _require(blocked and result["mono_ns"] >= result["deadline_ns"] and
                 (not marker or marker["at_ns"] > result["deadline_ns"]),
                 "deadline miss disagrees with captured returns")
    return outcome, opened_at


def _delay(records, delay, seed, complete):
    configs = [r for r in records if r["event"] == "delay_config"]
    settings = [r for r in records if r["event"] == "delay_selector"]
    samples = [r for r in records if r["event"] == "ingredient_delay"]
    if delay is None:
        _require(not (configs or settings or samples), "unexpected delay evidence")
        return True
    _require(len(configs) <= 1 and len(settings) <= len(delay.selectors), "duplicate delay settings")
    if configs:
        config = configs[0]
        _require(config["delay_version"] == DELAY_VERSION and config["delay_profile"] == delay.profile and
                 config["seed"] == seed and config["budget_us"] == delay.budget_us and
                 config["selectors"] == len(delay.selectors) <= SELECTOR_CAP and config["seq"] == 2,
                 "incompatible delay settings")
        for i, (row, selector) in enumerate(zip(settings, delay.selectors), 3):
            _require(row["seq"] == i and all(row[k] == v for k, v in vars(selector).items()),
                     "delay selector disagrees with case")
    _require(not (settings or samples) or configs, "delay records lack configuration")
    _require(all(r["delay_us"] <= delay.budget_us for r in samples), "delay exceeds case budget")
    configured = bool(configs) and len(settings) == len(delay.selectors)
    _require(not complete or configured, "missing required delay configuration")
    return configured


def parse(data, run_id, *, expected=None, truncated=False, trace=True, control=None, delay=None,
          seed=0, require_lifecycle=False, idle_windows=None, multi_case=None):
    records = []
    errors = []
    parts = data.split(b"\n")
    tail = parts.pop()
    for line in parts:
        try:
            records.append(_frame(line, run_id))
        except ControlEvidenceError as error:
            if not errors:
                errors.append(str(error))
        except (ValueError, UnicodeError, RecursionError) as error:
            return Evidence(tuple(records), frozenset(), None, False, True, False, str(error))
    records.sort(key=lambda rec: rec["seq"])
    if len({rec["seq"] for rec in records}) != len(records):
        return Evidence(tuple(records), frozenset(), None, False, True, False, "duplicate sequence")
    observed, cause, unknown = _facts(records)
    try:
        complete = _summary(records, expected, trace)
    except ValueError as error:
        return Evidence(tuple(records), frozenset(), None, False, True, False, str(error))

    lifecycle_result = idle_result = None
    lifecycle_ready = idle_ready = False
    try:
        lifecycle_result, found, lifecycle_ready = lifecycle.observe_lifecycle(records, require_lifecycle, complete)
        observed |= found
    except ValueError as error:
        errors.append(str(error))
    try:
        idle_result, found, idle_ready = idle.observe_idle(
            records, lifecycle_result is not None or require_lifecycle, idle_windows, complete)
        observed |= found
    except ValueError as error:
        errors.append(str(error))

    scenario_status = gate_open = progress = multi_result = None
    delay_ready = False
    try:
        if multi_case is not None:
            _require(control is None and not any(r["event"] in PROGRESS_EVENTS or r["event"].startswith("scenario_")
                                                for r in records), "mixed control protocols")
            scenario_status, gate_open, multi_result = multi.observe_multi(records, multi_case, complete)
        elif isinstance(control, Progress):
            scenario_status, gate_open, progress = observe_progress(records, control, complete)
        else:
            _require(not any(r["event"] in PROGRESS_EVENTS for r in records), "unexpected progress evidence")
            scenario_status, gate_open = _scenario(records, control, complete, expected is not None)
        delay_ready = _delay(records, delay, seed, complete)
        _require(multi_case is not None or not any(r["event"] in multi.FIELDS for r in records),
                 "unexpected multi-pool evidence")
    except ValueError as error:
        errors.append(str(error))
    if errors:
        return Evidence(tuple(records), frozenset(observed), cause, False, True, unknown, errors[0],
                        "invalid", gate_open, progress, bool(delay and delay_ready), lifecycle_result, idle_result,
                        multi_result)
    complete = (complete and delay_ready and lifecycle_ready and idle_ready and not tail and not truncated and
                scenario_status != "missing")
    error = None if complete else "missing, discontinuous, or truncated evidence"
    return Evidence(tuple(records), frozenset(observed), cause, complete, False, unknown, error,
                    scenario_status, gate_open, progress, bool(delay and delay_ready), lifecycle_result, idle_result,
                    multi_result)
