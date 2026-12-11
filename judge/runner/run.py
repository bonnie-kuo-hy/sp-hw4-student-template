"""Required trusted build and development case execution."""

import argparse
from dataclasses import asdict
from hashlib import sha256
import json
from pathlib import Path
import re
import shutil
import tempfile
import uuid

from .assessment import assess
from .delay import DELAY_EVIDENCE, VERSION as DELAY_VERSION
from .idle import IDLE_EVIDENCE
from .lifecycle import LIFECYCLE_EVIDENCE
from .memory_diagnostic import classify as classify_memory
from .model import EVIDENCE_SCHEMA, PROFILES, SCENARIO_EVIDENCE, SCENARIO_WINDOWS, read_plan, read_policy
from .multi import DEV_CONTROL_PATH, MULTI_EVIDENCE, PRIVATE_PLAN_SOURCE
from .protocol import parse
from .progress import PROGRESS_EVIDENCE, Progress
from .supervisor import supervise

ROOT = Path(__file__).resolve().parents[2]
TRUSTED = (
    "Makefile", "assignment/include/kitchen.h", "assignment/starter/tpool.h",
    "assignment/driver/main.c", "assignment/kitchen/compute.h",
    "assignment/kitchen/compute.c", "assignment/kitchen/kitchen.c",
    "judge/drivers/scenario.c", "judge/drivers/scenario.h",
    "judge/drivers/progress.c", "judge/drivers/progress.h",
    "judge/drivers/multi_control.h",
    "judge/drivers/boundary.h", "judge/runner/resource_launcher.c",
    "judge/instrumentation/evidence.h", "judge/instrumentation/evidence.c",
    "judge/instrumentation/registry.h", "judge/instrumentation/registry.c",
    "judge/instrumentation/kitchen.c", "judge/instrumentation/gate.c", "judge/instrumentation/gate.h",
    "judge/instrumentation/delay.c", "judge/instrumentation/delay.h",
    "judge/instrumentation/idle.c", "judge/instrumentation/idle.h",
)
MULTI_TRUSTED = ("judge/drivers/multi.c", "judge/drivers/multi_control.c", "judge/drivers/multi_plan.h") + (
    (PRIVATE_PLAN_SOURCE,) if PRIVATE_PLAN_SOURCE else ())
PUBLIC_MULTI_TRUSTED = ("judge/drivers/multi.c", "judge/drivers/multi_control.c", "judge/drivers/multi_plan.h",
                        "judge/tests/public/g4/multi_plans.c")
MEMORY_CFLAGS = "-O1 -g -fsanitize=address -fno-omit-frame-pointer -fno-pie"
MEMORY_LDFLAGS = "-fsanitize=address -no-pie"
ASAN_OPTIONS = "detect_leaks=1:halt_on_error=1:exitcode=86:fast_unwind_on_malloc=0:symbolize=1"
STUDENT_DIAGNOSTIC = re.compile(rb"(?m)^build/candidate/tpool\.[ch]:\d+.*(?:fatal )?error:")
MISSING_API = re.compile(rb"undefined reference to [`']tpool_(?:init|order|synchronize|destroy)'")
BUILD_TIMEOUT_NS = 20_000_000_000


def write_json(path, data):
    path.write_text(json.dumps(data, indent=2, sort_keys=True, default=str) + "\n",
                    encoding="utf-8")


def save_process(path, process):
    for name, data in process.output.items():
        (path / name).write_bytes(data)
    details = {k: v for k, v in vars(process).items() if k not in {"output", "truncated"}}
    details.update(truncated=sorted(process.truncated), cpu_ns=process.cpu_ns, rss_bytes=process.rss_bytes)
    return details


def _build_result(process, stage):
    if process.cleanup_error or process.returncode is None:
        return "INFRA_ERROR"
    if process.returncode == 0 and process.cause is None:
        return "OK"
    stderr = process.output["stderr"]
    if stage == "candidate_compile":
        if process.cause == "watchdog" or STUDENT_DIAGNOSTIC.search(stderr):
            return "BUILD_ERROR"
    if stage.startswith("link_") and MISSING_API.search(stderr):
        return "BUILD_ERROR"
    return "INFRA_ERROR"


def build_trusted(root, candidate, workspace, profiles, *, timeout_ns=BUILD_TIMEOUT_NS, gate_probe=False, multi=False,
                  public=False):
    """Caller supplies a verified TA control. This function provides no isolation."""
    workspace.mkdir()
    log = workspace / "build-logs"
    log.mkdir()
    allowed = ("normal", "instrumented")
    if not profiles or not set(profiles) <= set(allowed):
        raise ValueError("unsupported build target")
    command = ["/usr/bin/make", "-j1", "--no-print-directory", "-f", "Makefile", "TPOOL_DIR=submission"]
    if public and multi:
        command.append("MULTI_PLAN_SOURCE=judge/tests/public/g4/multi_plans.c")
    if gate_probe:
        if set(profiles) != {"instrumented"}:
            raise ValueError("the private gate probe requires the instrumented profile")
        command.extend(("M3_GATE_PROBE=1", "LDFLAGS=-Wl,--wrap=gate_ingredient,--wrap=pthread_cond_wait"))
    command.append("resource-launcher")
    command.extend(f"{name}-multi" if multi else name for name in allowed if name in profiles)
    try:
        for name in TRUSTED + ((PUBLIC_MULTI_TRUSTED if public else MULTI_TRUSTED) if multi else ()):
            destination = workspace / name
            destination.parent.mkdir(parents=True, exist_ok=True)
            if name == "Makefile" and public and (root / "judge/public_build.mk").is_file():
                source = root / "judge/public_build.mk"
            elif name == "Makefile" and (root / "judge/trusted.mk").is_file():
                source = root / "judge/trusted.mk"
            else:
                source = root / name
            shutil.copyfile(source, destination)
        (workspace / "submission").mkdir()
        for name in ("tpool.c", "tpool.h"):
            source = candidate / name
            if source.is_symlink() or not source.is_file():
                raise ValueError(f"missing explicit regular candidate file {name}")
            shutil.copyfile(source, workspace / "submission" / name)
        process = supervise(command, workspace, b"", timeout_ns)
        stage_file = workspace / "build/build-stage"
        stage = stage_file.read_text().strip() if stage_file.is_file() else ""
        outcome = _build_result(process, stage)
        if outcome == "OK" and not (workspace / "build/resource-launcher").is_file():
            outcome = "INFRA_ERROR"
        if outcome == "OK" and not all((workspace / "build" / p / "hw4").is_file() for p in profiles):
            outcome = "INFRA_ERROR"
        if outcome == "OK" and multi and not all((workspace / "build" / p / "multi").is_file() for p in profiles):
            outcome = "INFRA_ERROR"
        details = save_process(log, process) | {"stage": stage}
    except (OSError, ValueError) as error:
        outcome, details = "INFRA_ERROR", {"error": str(error)}
    write_json(log / "build.json", details | {"command": command, "outcome": outcome})
    return outcome


def build_memory_trusted(workspace, *, public=True):
    """Optional diagnostic build; failure must not change ordinary scoring."""
    log = workspace / "memory-build-logs"
    log.mkdir()
    command = ["/usr/bin/make", "-j1", "--no-print-directory", "-f", "Makefile",
               "TPOOL_DIR=submission", "BUILD_DIR=build/memory", f"CFLAGS={MEMORY_CFLAGS}",
               f"LDFLAGS={MEMORY_LDFLAGS}"]
    if public:
        command.append("MULTI_PLAN_SOURCE=judge/tests/public/g4/multi_plans.c")
    command.append("instrumented-multi")
    try:
        process = supervise(command, workspace, b"", 40_000_000_000)
        stage = workspace / "build/memory/build-stage"
        outcome = _build_result(process, stage.read_text().strip() if stage.is_file() else "")
        if outcome == "OK" and not (workspace / "build/memory/instrumented/multi").is_file():
            outcome = "INFRA_ERROR"
        details = save_process(log, process)
    except OSError as error:
        outcome, details = "INFRA_ERROR", {"error": str(error)}
    write_json(log / "build.json", details | {"command": command, "outcome": outcome})
    return outcome


def run_case(workspace, case, repetition, policy, *, diagnostic=False, trace_diagnostic=False,
             source_sha256=None):
    if trace_diagnostic and (diagnostic or not case.trace or case.scored):
        raise ValueError("trace diagnostic requires an unscored traced ordinary case")
    run_id = uuid.uuid4().hex
    component = "memory_diagnostic" if diagnostic else "trace_diagnostic" if trace_diagnostic else "ordinary"
    path = workspace / f"{case.id}-{repetition + 1}-{component}-{run_id}"
    path.mkdir()
    binary = (workspace / "build" / ("memory/instrumented" if diagnostic else case.profile) /
              ("multi" if case.multi else "hw4")).resolve()
    instrumented = case.profile == "instrumented"
    (path / "stdin").write_bytes(case.stdin)
    (path / "expected").write_bytes(case.expected)
    details = {
        "run": run_id, "case": case.id, "group": case.group, "family": case.family,
        "visibility": case.visibility, "scored": case.scored and not diagnostic and not trace_diagnostic,
        "component": component, "profile": case.profile,
        "driver": case.driver, "repetition": repetition + 1, "trace": case.trace,
        "required_evidence": sorted(case.required_evidence),
        "policy": policy.version, "limits": asdict(case.limits),
        "evidence_schema": EVIDENCE_SCHEMA if instrumented else None,
        "seed": case.seeds[repetition] if case.seeds else None,
        "target_checks": sorted(case.target_checks),
        "applicable_checks": sorted(policy.applicable_checks[case.group]),
        "capabilities": sorted(PROFILES[case.profile]),
        "source_sha256": source_sha256,
        "artifact_path": str(path),
    }
    observe_lifecycle = instrumented and LIFECYCLE_EVIDENCE in case.required_evidence
    env = {"HW4_LIFECYCLE": "1"} if observe_lifecycle else None
    if observe_lifecycle:
        details["capabilities"].extend([LIFECYCLE_EVIDENCE, "R12", "C1", "C4"])
    if instrumented and case.idle_windows:
        details["capabilities"].append(IDLE_EVIDENCE)
    if case.multi:
        details.update(multi_plan=case.multi.name, plan_sha256=sha256(case.stdin).hexdigest(),
                       idle_windows=case.idle_windows)
        if instrumented and case.multi.scenario:
            details["capabilities"].append(MULTI_EVIDENCE)
            env = (env or {}) | {"HW4_MULTI": "1"}
    if isinstance(case.control, Progress):
        details.update(scenario=case.control.name, progress_control=asdict(case.control))
        details["capabilities"].append(PROGRESS_EVIDENCE)
        env = (env or {}) | {"HW4_PROGRESS": case.control.wire()}
    elif case.control:
        details.update(scenario=case.control.name, scenario_windows=SCENARIO_WINDOWS)
        details["capabilities"].append(SCENARIO_EVIDENCE)
        env = (env or {}) | {"HW4_SCENARIO": case.control.name}
    seed = details["seed"] if details["seed"] is not None else 0
    if case.delay:
        details.update(delay=asdict(case.delay), delay_version=DELAY_VERSION)
        details["capabilities"].append(DELAY_EVIDENCE)
        env = (env or {}) | {"HW4_DELAY": case.delay.wire(seed)}
    if diagnostic:
        env = (env or {}) | {"ASAN_OPTIONS": ASAN_OPTIONS}
    command = [str(binary)]
    if case.multi:
        command.append(case.multi.name)
    details.update(command=command, runtime_environment=env, cwd=str(path))
    process = evidence = None
    try:
        process = supervise(command, path, case.stdin,
                            15_000_000_000 if diagnostic else case.limits.watchdog_ms * 1_000_000,
                            run_id=run_id if instrumented else None, trace=case.trace, env=env,
                            resource_launcher=workspace / "build/resource-launcher")
        evidence = parse(process.output["evidence"], run_id, expected=case.batches,
                         truncated="evidence" in process.truncated, trace=case.trace,
                         control=case.control, delay=case.delay, seed=seed, require_lifecycle=observe_lifecycle,
                         idle_windows=case.idle_windows if observe_lifecycle else None,
                         multi_case=case.multi) if instrumented else None
        if diagnostic:
            finding = classify_memory(process, evidence_complete=evidence.complete if evidence else None,
                                      evidence_error=evidence.error if evidence else None)
            verdict = {"kind": "DIAGNOSTIC", "reasons": [], "factor": None,
                       "diagnostic": finding}
        else:
            verdict = asdict(assess(process, evidence, case, policy))
        details.update(save_process(path, process))
        if evidence:
            details.update(observed_violations=sorted(evidence.observed), evidence_error=evidence.error,
                           judge_abort=evidence.abort, evidence_complete=evidence.complete,
                           evidence_compromised=evidence.compromised,
                           caller_attribution_incomplete=evidence.incomplete_caller,
                           scenario_status=evidence.scenario_status, progress=evidence.progress)
            if evidence.lifecycle is not None or evidence.idle is not None:
                details.update(lifecycle=evidence.lifecycle, idle=evidence.idle)
            if evidence.multi is not None:
                details.update(multi=evidence.multi)
    except OSError as error:
        if diagnostic:
            finding = (classify_memory(process,
                                       evidence_complete=evidence.complete if evidence else None,
                                       evidence_error=evidence.error if evidence else None)
                       if process is not None else {"leaks": [], "reports": [], "scoring_effect": "none"})
            finding["status"] = "INCOMPLETE" if finding.get("leaks") or finding.get("reports") else "INFRA_ERROR"
            finding["artifact_error"] = str(error)
            verdict = {"kind": "DIAGNOSTIC", "reasons": [], "factor": None,
                       "diagnostic": finding}
            details["artifact_error"] = str(error)
        else:
            verdict = {"kind": "INFRA_ERROR", "reasons": [str(error)], "factor": None}
    if not case.scored or diagnostic or trace_diagnostic:
        verdict["factor"] = None
    details.update(verdict)
    if diagnostic:
        details["artifact_record_written"] = True
        details["artifact_complete"] = "artifact_error" not in details
        try:
            write_json(path / "run.json", details)
        except OSError as error:
            details["artifact_record_written"] = False
            details["artifact_complete"] = False
            details["artifact_error"] = str(error)
            finding = details["diagnostic"]
            finding["status"] = "INCOMPLETE" if finding.get("leaks") or finding.get("reports") else "INFRA_ERROR"
            finding["artifact_error"] = str(error)
    else:
        write_json(path / "run.json", details)
    return details


def main():
    cli = argparse.ArgumentParser(description="Run M1.2 development cases on the trusted N=1 control")
    cli.add_argument("--manifest", type=Path, default=ROOT / "judge/config/development.toml")
    cli.add_argument("--artifacts", type=Path, default=ROOT / "workdir")
    args = cli.parse_args()
    policy_file = ROOT / "judge/config/policy.toml"
    try:
        policy = read_policy(policy_file)
        plan = read_plan(args.manifest, ROOT, policy)
        if plan.mode != "development" or any(case.scored for case in plan.cases):
            raise ValueError("the M1.2 launcher accepts non-scored development plans")
        args.artifacts.mkdir(parents=True, exist_ok=True)
        parent = Path(tempfile.mkdtemp(prefix="m12-", dir=args.artifacts)).resolve()
    except (OSError, ValueError) as error:
        cli.error(str(error))

    workspace = parent / "control"
    if DEV_CONTROL_PATH is None:
        cli.error("development control unavailable in this distribution")
    candidate = ROOT / DEV_CONTROL_PATH
    outcome = build_trusted(ROOT, candidate, workspace, {c.profile for c in plan.cases})
    write_json(parent / "plan.json", {
        "manifest_sha256": sha256(args.manifest.read_bytes()).hexdigest(),
        "policy_sha256": sha256(policy_file.read_bytes()).hexdigest(),
        "policy": policy.version, "mode": plan.mode, "build": outcome,
    })
    results = []
    if outcome == "OK":
        for case in plan.cases:
            for repeat in range(case.repetitions):
                results.append(run_case(workspace, case, repeat, policy))
    print(parent)
    return int(outcome != "OK" or any(r["kind"] != "PASS" for r in results))


if __name__ == "__main__":
    raise SystemExit(main())
