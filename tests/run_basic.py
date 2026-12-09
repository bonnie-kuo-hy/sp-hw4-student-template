#!/usr/bin/env python3
"""Limited Normal Driver stdout checks; not the complete public self-test."""

import argparse
import os
from pathlib import Path
import re
import resource
import signal
import subprocess
import sys
import tempfile


def bounded_int(value, low, high):
    try:
        number = int(value)
    except ValueError as exc:
        raise argparse.ArgumentTypeError("expected an integer") from exc
    if not low <= number <= high:
        raise argparse.ArgumentTypeError(f"expected {low}..{high}")
    return number


def validate_pair(source, expected):
    lines = source.read_text(encoding="utf-8").splitlines()
    if not lines or not re.fullmatch(r"[1-9][0-9]*", lines[0]):
        raise ValueError("invalid worker count")
    if int(lines[0]) > 32:
        raise ValueError("worker count outside 1..32")
    batches = []
    batch = []
    ids = set()
    for line in lines[1:]:
        if line == "sync":
            batches.append(sorted(batch))
            batch = []
            continue
        match = re.fullmatch(r"order ([0-9]+) ([0-9]+) ([1-9][0-9]*)", line)
        if not match:
            raise ValueError(f"invalid input line: {line!r}")
        order, soup, bowls = map(int, match.groups())
        if order > 2147483647 or soup > 2147483647 or bowls > 1000 or order in ids:
            raise ValueError("invalid order fields")
        ids.add(order)
        batch.append((order, bowls))
    if batch or not batches:
        raise ValueError("missing final sync")
    expected_keys = [(order, bowl) for batch in batches for order, count in batch for bowl in range(count)]
    data = expected.read_bytes()
    rows = data.splitlines(keepends=True)
    if len(rows) != len(expected_keys):
        raise ValueError("expected row count does not match input")
    for row, (order, bowl) in zip(rows, expected_keys):
        match = re.fullmatch(rb"([0-9]+) ([0-9]+) ([0-9a-f]{16})\n", row)
        if not match or (int(match[1]), int(match[2])) != (order, bowl):
            raise ValueError("malformed expected output")
    return data


def limit_output():
    resource.setrlimit(resource.RLIMIT_FSIZE, (1024 * 1024, 1024 * 1024))


def run_case(binary, source, wanted, seconds, repeat):
    for attempt in range(1, repeat + 1):
        with tempfile.TemporaryDirectory(prefix="hw4-basic-") as tmp:
            stdout = Path(tmp) / "stdout"
            stderr = Path(tmp) / "stderr"
            with source.open("rb") as input_file, stdout.open("wb") as out, stderr.open("wb") as err:
                process = subprocess.Popen([str(binary)], stdin=input_file, stdout=out,
                                           stderr=err, start_new_session=True,
                                           preexec_fn=limit_output)
                timed_out = False
                try:
                    process.wait(timeout=seconds)
                except subprocess.TimeoutExpired:
                    timed_out = True
                finally:
                    # The driver and any surviving descendants share this new group.
                    try:
                        os.killpg(process.pid, signal.SIGKILL)
                    except ProcessLookupError:
                        pass
                    process.wait()
            if timed_out:
                return f"TIMEOUT (run {attempt}, local diagnostic >{seconds}s)"
            if process.returncode != 0:
                return f"NONZERO/CRASH (run {attempt}, status {process.returncode})"
            if stdout.read_bytes() != wanted:
                return f"MISMATCH (run {attempt})"
    return "PASS"


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("binary", type=Path)
    parser.add_argument("test_dir", type=Path)
    parser.add_argument("timeout", type=lambda x: bounded_int(x, 1, 30))
    parser.add_argument("repeat", type=lambda x: bounded_int(x, 1, 5))
    args = parser.parse_args()
    if not args.binary.is_file() or not os.access(args.binary, os.X_OK):
        parser.error("binary is missing or not executable")
    if not args.test_dir.is_dir():
        parser.error("test directory is missing")
    manifest = Path(__file__).with_name("basic-cases.txt")
    try:
        cases = [line.strip() for line in manifest.read_text(encoding="utf-8").splitlines() if line.strip()]
        if not cases or len(cases) != len(set(cases)):
            raise ValueError("case list is empty or contains duplicates")
        pairs = []
        for name in cases:
            if not re.fullmatch(r"g[12]/[a-z0-9_]+", name):
                raise ValueError(f"invalid case name: {name!r}")
            source = args.test_dir / f"{name}.in"
            expected = args.test_dir / f"{name}.expected"
            if not source.is_file() or not expected.is_file() or source.is_symlink() or expected.is_symlink():
                raise ValueError(f"missing or linked fixture pair: {name}")
            pairs.append((name, source, validate_pair(source, expected)))
    except (OSError, UnicodeError, ValueError) as exc:
        parser.error(str(exc))
    print("Basic stdout checks only; complete public self-test will follow.", flush=True)
    passed = 0
    for name, source, wanted in pairs:
        result = run_case(args.binary.resolve(), source, wanted, args.timeout, args.repeat)
        print(f"{name}: {result}", flush=True)
        passed += result == "PASS"
    print(f"Passed {passed}/{len(pairs)} basic cases ({args.repeat} runs each).", flush=True)
    return 0 if passed == len(pairs) else 1


if __name__ == "__main__":
    sys.exit(main())
