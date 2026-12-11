"""Scored public self-test. Student submissions run this only in their own workspace."""

import argparse
from dataclasses import replace
from fractions import Fraction
from hashlib import sha256
import json
from pathlib import Path
import shutil
import sys
import tempfile

from .assessment import score, worst_run
from .model import GROUPS, read_plan, read_policy
from .run import ROOT, build_memory_trusted, build_trusted, run_case, write_json
from .supervisor import supervise

MANIFEST = ROOT / "judge/config/public-release.toml"
POLICY = ROOT / "judge/config/policy.toml"


def source_identity(candidate):
    parts = []
    for name in ("tpool.c", "tpool.h"):
        path = candidate / name
        if path.is_symlink() or not path.is_file():
            raise ValueError(f"missing regular {name}")
        data = path.read_bytes()
        parts.append(len(data).to_bytes(8, "big") + data)
    return sha256(b"".join(parts)).hexdigest()


def environment_check(path):
    required = {name: shutil.which(name) for name in ("gcc", "objcopy", "make")}
    required["python"] = sys.version.split()[0] if sys.version_info >= (3, 11) else None
    details = {"required": required, "ordinary_available": all(required.values())}
    if not details["ordinary_available"]:
        details["memory"] = {"available": False, "reason": "ordinary Judge environment incomplete"}
        return details
    probe = path / "memory-probe"
    source = probe / "probe.c"
    binary = probe / "probe"
    compile_cmd = ["gcc", "-O1", "-g", "-fsanitize=address", "-fno-omit-frame-pointer", "-fno-pie",
                   str(source), "-fsanitize=address", "-no-pie", "-o", str(binary)]
    try:
        probe.mkdir()
        source.write_text("#include <stdlib.h>\nint main(void) { volatile char *p = malloc(37); if (!p) return 2; p[0]=1; return 0; }\n")
        built = supervise(compile_cmd, probe, b"", 10_000_000_000)
        (probe / "compile.stdout").write_bytes(built.output["stdout"])
        (probe / "compile.stderr").write_bytes(built.output["stderr"])
        if built.returncode != 0 or built.cause or built.cleanup_error:
            details["memory"] = {"available": False, "reason": "ASan/LSan probe compilation failed",
                                 "compile_exit": built.returncode}
            return details
        from .run import ASAN_OPTIONS
        checked = supervise([str(binary)], probe, b"", 5_000_000_000,
                            env={"ASAN_OPTIONS": ASAN_OPTIONS})
        (probe / "run.stdout").write_bytes(checked.output["stdout"])
        (probe / "run.stderr").write_bytes(checked.output["stderr"])
        available = (checked.returncode == 86 and not checked.cause and not checked.cleanup_error and
                     not checked.truncated and b"Direct leak of 37 byte(s)" in checked.output["stderr"])
        details["memory"] = {"available": available,
                             "reason": "ASan/LSan diagnostic probe passed" if available else
                             "ASan/LSan diagnostic startup or report failed",
                             "run_exit": checked.returncode, "run_cause": checked.cause}
    except OSError as error:
        details["memory"] = {"available": False, "reason": str(error)}
    return details


def resolved_attempt(attempts):
    """One ordinary required repetition; retain attempts in the caller's record."""
    if not attempts or len(attempts) > 2:
        raise ValueError("invalid ordinary attempt count")
    if len(attempts) == 2 and (attempts[0]["factor"] is not None or
                                attempts[0]["kind"] not in {"INCONCLUSIVE", "INFRA_ERROR"}):
        raise ValueError("retry of resolved ordinary component")
    if any(a["factor"] == 0 for a in attempts):
        return Fraction(0)
    resolved = next((a["factor"] for a in attempts if a["factor"] is not None), None)
    if resolved is None:
        return None
    # Bounds are per attempt: separate CPU and RSS exceedances on different
    # attempts cannot be combined into a new two-axis penalty.
    bounds = [a.get("resource_bound") for a in attempts if a.get("resource_bound") is not None]
    return min((resolved, *bounds))


def execute(plan, policy, candidate, parent, selected=None, *, check_environment=True, trace=False):
    if trace and selected is None:
        raise ValueError("trace requires one selected CASE")
    identity = source_identity(candidate)
    env = environment_check(parent) if check_environment else {
        "ordinary_available": True, "memory": {"available": True, "reason": "trusted test override"}}
    write_json(parent / "environment.json", env)
    cases = [c for c in plan.cases if selected is None or c.id == selected]
    if selected is not None and not cases:
        raise ValueError(f"unknown public case {selected}")
    if not env["ordinary_available"]:
        return {"status": "PENDING", "reason": "required ordinary Judge environment unavailable",
                "cases": [], "groups": {g: None for g in GROUPS}, "total": None,
                "environment": env, "source_sha256": identity, "trace_diagnostic": None}
    workspace = parent / "workspace"
    outcome = build_trusted(ROOT, candidate, workspace, {"instrumented"}, multi=True, public=True)
    memory_build = "SKIPPED"
    memory_build_reason = None
    if outcome == "OK" and any(c.id == "G4-01" for c in cases):
        if env["memory"]["available"]:
            try:
                memory_build = build_memory_trusted(workspace, public=True)
            except OSError as error:
                memory_build = "INFRA_ERROR"
                memory_build_reason = f"diagnostic build setup or record failure: {error}"
        else:
            memory_build = "UNAVAILABLE"
    results = []
    outcomes = {}
    stats = {"ordinary_required": sum(c.repetitions for c in cases), "ordinary_attempts": 0,
             "ordinary_first_pending": 0, "ordinary_retry_resolved": 0,
             "ordinary_final_pending": 0, "memory_diagnostics": 0, "memory_findings": 0,
             "memory_unavailable_or_failed": 0, "trace_diagnostics": 0}
    if outcome == "OK":
        for case in cases:
            factors = []
            reps = []
            for repetition in range(case.repetitions):
                attempts = [run_case(workspace, case, repetition, policy, source_sha256=identity)]
                stats["ordinary_attempts"] += 1
                if attempts[0]["factor"] is None:
                    stats["ordinary_first_pending"] += 1
                    # Persistent environment problems are handled before this point.
                    attempts.append(run_case(workspace, case, repetition, policy, source_sha256=identity))
                    stats["ordinary_attempts"] += 1
                factor = resolved_attempt(attempts)
                if factor is None:
                    stats["ordinary_final_pending"] += 1
                elif len(attempts) == 2:
                    stats["ordinary_retry_resolved"] += 1
                factors.append(factor)
                diagnostic = None
                if case.id == "G4-01":
                    if memory_build == "OK":
                        try:
                            diagnostic = run_case(workspace, case, repetition, policy,
                                                  diagnostic=True, source_sha256=identity)
                        except OSError as error:
                            diagnostic = {"component": "memory_diagnostic", "scored": False,
                                          "status": "INFRA_ERROR", "reason": f"diagnostic setup failed: {error}",
                                          "artifact_record_written": False,
                                          "case": case.id, "repetition": repetition + 1,
                                          "source_sha256": identity}
                        stats["memory_diagnostics"] += 1
                        observed = diagnostic.get("diagnostic", {})
                        if observed.get("leaks") or observed.get("reports"):
                            stats["memory_findings"] += 1
                        if observed.get("status", diagnostic.get("status")) not in {"FINDINGS", "NO_FINDINGS"}:
                            stats["memory_unavailable_or_failed"] += 1
                    else:
                        diagnostic = {"component": "memory_diagnostic", "scored": False,
                                      "status": ("UNAVAILABLE" if memory_build == "UNAVAILABLE" else
                                                 "BUILD_FAILED" if memory_build == "BUILD_ERROR" else "INFRA_ERROR"),
                                      "reason": (env["memory"]["reason"] if memory_build == "UNAVAILABLE"
                                                 else memory_build_reason or f"diagnostic build: {memory_build}"),
                                      "case": case.id, "repetition": repetition + 1,
                                      "source_sha256": identity}
                        stats["memory_unavailable_or_failed"] += 1
                reps.append({"repetition": repetition + 1,
                             "seed": case.seeds[repetition] if case.seeds else None,
                             "input_sha256": sha256(case.stdin).hexdigest(),
                             "factor": factor, "ordinary_attempts": attempts,
                             "memory_diagnostic": diagnostic})
            outcomes[case.id] = factors
            results.append({"case": case.id, "group": case.group, "repetitions": reps,
                            "factor": worst_run(factors, case.repetitions)})
    trace_record = None
    if outcome == "OK" and trace:
        traced = replace(cases[0], scored=False, trace=True)
        trace_record = run_case(workspace, traced, 0, policy, trace_diagnostic=True,
                                source_sha256=identity)
        stats["trace_diagnostics"] = 1
    if selected is None:
        grade = score(plan, outcomes, public_only=True, required_build=outcome)
        groups, total = grade.groups, grade.total
    else:
        groups, total = {}, None
    return {"status": "PENDING" if (outcome == "INFRA_ERROR" or
                                   (selected is None and total is None) or
                                   (selected is not None and results and results[0]["factor"] is None))
            else "RESOLVED", "build": outcome, "memory_build": memory_build,
            "cases": results, "groups": groups, "total": total, "environment": env,
            "memory_build_reason": memory_build_reason,
            "source_sha256": identity, "statistics": stats, "selected_case": selected,
            "trace_diagnostic": trace_record}


def main(argv=None):
    cli = argparse.ArgumentParser(description="Scored public self-test; memory reports are diagnostic only")
    cli.add_argument("--manifest", type=Path, default=MANIFEST)
    cli.add_argument("--candidate", type=Path, default=ROOT)
    cli.add_argument("--artifacts", type=Path, default=ROOT / "build/public-runs")
    cli.add_argument("--case", dest="case_id")
    cli.add_argument("--trace", action="store_true", help="one additional unscored trace for a selected case")
    cli.add_argument("--list", action="store_true")
    args = cli.parse_args(argv)
    try:
        policy = read_policy(POLICY)
        plan = read_plan(args.manifest, ROOT, policy)
        if plan.mode != "public":
            raise ValueError("expected a scored public manifest")
        if args.case_id and args.case_id not in {c.id for c in plan.cases}:
            raise ValueError(f"unknown public case {args.case_id}")
        if args.trace and not args.case_id:
            raise ValueError("--trace requires --case")
        if args.list:
            for case in plan.cases:
                print(f"{case.group} {case.id} ({case.repetitions} ordinary runs)" +
                      (" + memory diagnostics" if case.id == "G4-01" else ""))
            return 0
        args.artifacts.mkdir(parents=True, exist_ok=True)
        parent = Path(tempfile.mkdtemp(prefix="public-", dir=args.artifacts)).resolve()
        result = execute(plan, policy, args.candidate.resolve(), parent, args.case_id, trace=args.trace)
        write_json(parent / "result.json", result)
    except (OSError, ValueError) as error:
        cli.error(str(error))
    for row in result["cases"]:
        print(f"{row['group']} {row['case']}: " +
              ("pending" if row["factor"] is None else f"factor {row['factor']}"))
        for rep in row["repetitions"]:
            if rep["factor"] is None:
                reasons = sorted({reason for attempt in rep["ordinary_attempts"]
                                  for reason in attempt.get("reasons", ())})
                print(f"  ordinary repetition {rep['repetition']}: pending after "
                      f"{len(rep['ordinary_attempts'])} attempt(s); reasons: {', '.join(reasons) or 'unresolved'}")
            diag = rep["memory_diagnostic"]
            if diag:
                finding = diag.get("diagnostic", {}).get("status", diag.get("status", "INCOMPLETE"))
                print(f"  memory diagnostic repetition {rep['repetition']}: {finding} (not scored)")
                if finding not in {"FINDINGS", "NO_FINDINGS"}:
                    print(f"  diagnostic detail: {diag.get('reason') or diag.get('diagnostic', {}).get('cause') or 'see detailed records'}")
                observed = diag.get("diagnostic", {})
                kinds = [f"{leak['kind'].lower()} leak ({leak['bytes']} bytes)"
                         for leak in observed.get("leaks", ())] + list(observed.get("reports", ()))
                if kinds:
                    label = "sanitizer found a memory defect" if finding == "FINDINGS" else "partial sanitizer report observed"
                    print(f"  WARNING: {label}: {', '.join(kinds)}; correct it even if the public score is full.")
    if args.case_id:
        traced = result.get("trace_diagnostic")
        if traced:
            print(f"Unscored trace: {traced['kind']} (not scored); records: {traced['artifact_path']}")
        print("Selected-case result only; no complete public-suite score.")
        factor = result["cases"][0]["factor"] if result["cases"] else None
        exit_code = 1 if result.get("build") == "BUILD_ERROR" else 2 if factor is None else 0 if factor == 1 else 1
    else:
        for group, credit in result["groups"].items():
            print(f"{group} public self-test points: " + ("pending" if credit is None else str(credit)))
        if result["total"] is None:
            print("Public self-test score: pending (ordinary evidence unresolved).")
            exit_code = 2
        else:
            print(f"Public self-test score: {result['total']}/100")
            exit_code = 0 if result["total"] == 100 else 1
    print(f"Detailed records: {parent}")
    print("Memory diagnostics do not affect this score. Public scores are not final grades or proof of full compliance.")
    return exit_code


if __name__ == "__main__":
    raise SystemExit(main())
