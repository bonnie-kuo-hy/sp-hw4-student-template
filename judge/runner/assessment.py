"""Policy selection, factual verdicts, and exact scoring on synthetic outcomes."""

from dataclasses import dataclass
from fractions import Fraction

from .delay import DELAY_EVIDENCE
from .multi import MULTI_EVIDENCE
from .progress import PROGRESS_EVIDENCE, Progress

from .model import GROUPS, SCENARIO_CLEANUP_MS, SCENARIO_EVIDENCE, UNIVERSAL, VISIBILITIES


@dataclass(frozen=True)
class Verdict:
    kind: str
    reasons: tuple
    factor: Fraction | None
    resource_bound: Fraction | None = None


def fixed_membership_c3(distinct_callers, workers, membership_established):
    """Use only with independent fixed membership evidence."""
    return membership_established and distinct_callers > workers


def assess(process, evidence, case, policy):
    observed = set() if evidence is None else set(evidence.observed)
    applicable = policy.applicable_checks[case.group]
    selected = observed & applicable
    failures = observed & UNIVERSAL
    pending = []
    cause = evidence.abort if evidence else None
    needs_evidence = "final_summary" in case.required_evidence
    reserved_status = needs_evidence and process.returncode in (120, 121)
    trustworthy_exit = cause is None and not reserved_status and process.cause is None
    limits = case.limits
    cpu, rss = process.cpu_ns, process.rss_bytes
    needs_gate = bool({SCENARIO_EVIDENCE, PROGRESS_EVIDENCE, MULTI_EVIDENCE} & case.required_evidence)
    drain_ms = case.control.drain_ms if isinstance(case.control, Progress) else SCENARIO_CLEANUP_MS
    if MULTI_EVIDENCE in case.required_evidence:
        drain_ms = case.multi.drain_ms
    gate_outcome = evidence.scenario_status if evidence else None
    # Gate control must leave the configured cleanup budget before the external deadline.
    reliable_timing = not needs_gate or (
        evidence and evidence.gate_open_ns is not None and process.watchdog_deadline_ns is not None and
        evidence.gate_open_ns <= process.watchdog_deadline_ns - drain_ms * 1_000_000
    )
    if DELAY_EVIDENCE in case.required_evidence:
        reliable_timing = reliable_timing and bool(evidence and evidence.delay_configured)
    if MULTI_EVIDENCE in case.required_evidence:
        reliable_timing = reliable_timing and bool(evidence.multi and
            evidence.multi["result"]["watchdog_ns"] == process.watchdog_deadline_ns)
    if process.cause == "watchdog" and cause is None:
        if reliable_timing:
            failures.add("TIME_LIMIT")
        else:
            pending.append("INCONCLUSIVE")
    if trustworthy_exit:
        if process.returncode not in (None, 0):
            failures.add("RUNTIME_ERROR")
        if process.wall_ns > limits.wall_ms * 1_000_000 and process.returncode is not None:
            if reliable_timing:
                failures.add("TIME_LIMIT")
            else:
                pending.append("INCONCLUSIVE")
        if process.returncode == 0:
            actual = process.output["stdout"]
            if not case.expected.startswith(actual) or (
                    "stdout" not in process.truncated and actual != case.expected):
                failures.add("WRONG_RESULT")
    # A resource record is useful across retries only when it belongs to a
    # completed target run and its attribution is independent of TA control.
    reliable_resource = (cpu is not None and rss is not None and process.returncode is not None and
                         process.cause is None and process.cleanup_error is None and
                         "resource" not in process.truncated and
                         cause is None and not reserved_status and
                         not (evidence and evidence.compromised) and
                         (not needs_gate or (gate_outcome == "satisfied" and reliable_timing)))
    resource_bound = None
    if reliable_resource:
        soft = int(cpu > limits.cpu_soft_ms * 1_000_000) + int(rss > limits.rss_soft_bytes)
        resource_bound = Fraction(1, 2**soft)
    if reliable_resource and (cpu > limits.cpu_hard_ms * 1_000_000 or
                              rss > limits.rss_hard_bytes):
        failures.add("HARD_LIMIT")
    if cause == "infra" or process.returncode == 121 or process.cleanup_error:
        pending.append("INFRA_ERROR")
    if process.returncode is None or cpu is None or rss is None or "stdout" in process.truncated:
        pending.append("INFRA_ERROR")
    if evidence and (evidence.compromised or "evidence" in process.truncated):
        pending.append("INFRA_ERROR")
    if needs_evidence and (evidence is None or not evidence.complete or evidence.incomplete_caller):
        pending.append("INCONCLUSIVE")
    if evidence and evidence.lifecycle and applicable.intersection(evidence.lifecycle["pending_checks"]):
        pending.append("INCONCLUSIVE")
    if evidence and evidence.idle:
        if evidence.idle["infrastructure_error"]:
            pending.append("INFRA_ERROR")
        elif evidence.idle["pending"]:
            pending.append("INCONCLUSIVE")
    if needs_gate and gate_outcome != "satisfied":
        pending.append("INCONCLUSIVE")
    if cause in {"student", "uncertain"} or reserved_status:
        pending.append("INCONCLUSIVE")

    reasons = tuple(sorted(failures | selected | set(pending)))
    if selected or failures:
        kind = next((label for label in ("TIME_LIMIT", "HARD_LIMIT", "RUNTIME_ERROR", "WRONG_RESULT")
                     if label in failures), "REQUIREMENT_FAIL")
        return Verdict(kind, reasons, Fraction(0), resource_bound)
    if pending:
        kind = "INFRA_ERROR" if "INFRA_ERROR" in pending else "INCONCLUSIVE"
        return Verdict(kind, reasons, None, resource_bound)
    return Verdict("PASS", (), resource_bound if resource_bound is not None else Fraction(1),
                   resource_bound)


@dataclass(frozen=True)
class Grade:
    groups: dict
    total: Fraction | None
    of_seven: Fraction | None


def worst_run(factors, repetitions):
    if any(factor == 0 for factor in factors):
        return Fraction(0)
    if len(factors) != repetitions or any(factor is None for factor in factors):
        return None
    return min(factors)


def score(plan, outcomes, *, public_only=False, required_build="OK"):
    """Development plans with partial coverage do not emit definitive totals."""
    if required_build == "BUILD_ERROR":
        return Grade({group: Fraction(0) for group in GROUPS}, Fraction(0), Fraction(0))
    group_credits = {}
    shares = {"public": Fraction(1)} if public_only else VISIBILITIES
    for group, weight in GROUPS.items():
        credit = Fraction(0)
        resolved = required_build == "OK"
        for visibility, share in shares.items():
            cases = [c for c in plan.cases if c.scored and c.group == group and c.visibility == visibility]
            if not cases:
                resolved = False
                continue
            points = Fraction(weight) * share / len(cases)
            for case in cases:
                factor = worst_run(outcomes.get(case.id, ()), case.repetitions)
                if factor is None:
                    resolved = False
                else:
                    credit += points * factor
        group_credits[group] = credit if resolved else None
    total = None if plan.mode not in {"release", "public"} or None in group_credits.values() else sum(group_credits.values())
    return Grade(group_credits, total, None if total is None else total * Fraction(7, 100))
