"""Versioned development cases and exact IR-D v1.3 assessment policy."""

from dataclasses import dataclass
from fractions import Fraction
from hashlib import sha256
from pathlib import Path
import re
import tomllib

from .delay import DELAY_EVIDENCE, Delay, read_delay
from .idle import IDLE_EVIDENCE
from .lifecycle import LIFECYCLE_EVIDENCE
from .multi import MULTI_EVIDENCE, Multi, read_plan_shape
from .progress import PROGRESS_EVIDENCE, PROGRESS_NAMES, Progress, read_progress

ID = re.compile(r"[A-Za-z0-9][A-Za-z0-9_-]{0,63}")
HEX = re.compile(rb"[0-9a-f]{16}")
GROUPS = {"G1": 10, "G2": 25, "G3": 35, "G4": 30}
VISIBILITIES = {"public": Fraction(3, 10), "private": Fraction(7, 10)}
UNIVERSAL = frozenset({"WRONG_RESULT", "TIME_LIMIT", "HARD_LIMIT", "RUNTIME_ERROR"})
POLICY_VERSION = "IR-D-v1.3"
EVIDENCE_SCHEMA = 2
INDEPENDENT_PROGRESS = "R7"
NONBLOCKING_SUBMISSION = "R8"
SYNC_SAFETY = "R9"
SYNC_LIVENESS = "R10"
POST_SYNC_ACCESS = "R11"
DESTROY = "R12"
PER_CALL = frozenset({"C3", "C8"})
COMMON = frozenset({"R1", "R2", "R3", "R4", "R5", "R6",
                    SYNC_SAFETY, SYNC_LIVENESS, POST_SYNC_ACCESS}) | PER_CALL
ACTIVE = {
    "G1": COMMON,
    "G2": COMMON | {NONBLOCKING_SUBMISSION},
    "G3": COMMON | {INDEPENDENT_PROGRESS, "C5"},
    "G4": COMMON | {INDEPENDENT_PROGRESS, NONBLOCKING_SUBMISSION, DESTROY,
                    "C1", "C4", "C5", "C6", "C7"},
}
CHECKS = frozenset().union(*ACTIVE.values())
PROFILES = {"normal": frozenset(),
            "instrumented": frozenset({"R1", "R2", "R3", "R4", "R5",
                                       SYNC_SAFETY, POST_SYNC_ACCESS}) | PER_CALL}


SCENARIOS = {
    "sync_while_ingredient_blocked": (0, 4),
    "submit_while_worker_blocked": (8, 1),
    "submit_while_worker_blocked_stress": (128, 1),
}
SCENARIO_WINDOWS = {"setup_ms": 1000, "initial_ms": 1000, "submission_ms": 1000,
                    "sync_ms": 100}
SCENARIO_CLEANUP_MS = 1000
SCENARIO_EVIDENCE = "ingredient_gate_observation"
PROFILE_CAPABILITIES = {
    **PROFILES,
    "instrumented": PROFILES["instrumented"] | {
        SCENARIO_EVIDENCE, DELAY_EVIDENCE, PROGRESS_EVIDENCE, LIFECYCLE_EVIDENCE, IDLE_EVIDENCE,
        MULTI_EVIDENCE,
    },
}


@dataclass(frozen=True)
class Control:
    name: str
    orders: tuple[int, ...]


@dataclass(frozen=True)
class Policy:
    version: str
    applicable_checks: dict


@dataclass(frozen=True)
class Limits:
    watchdog_ms: int
    wall_ms: int
    cpu_soft_ms: int
    cpu_hard_ms: int
    rss_soft_bytes: int
    rss_hard_bytes: int


@dataclass(frozen=True)
class Case:
    id: str
    family: str
    group: str
    visibility: str
    scored: bool
    profile: str
    driver: str
    target_checks: frozenset
    required_evidence: frozenset
    repetitions: int
    seeds: tuple
    limits: Limits
    trace: bool
    stdin: bytes
    expected: bytes
    batches: tuple | dict
    control: Control | Progress | None = None
    delay: Delay | None = None
    idle_windows: int = 0
    multi: Multi | None = None


@dataclass(frozen=True)
class Plan:
    mode: str
    cases: tuple


def require(condition, message):
    if not condition:
        raise ValueError(message)


def table(value, required, optional=()):
    require(isinstance(value, dict) and set(required) <= value.keys() and
            value.keys() <= set(required) | set(optional), "invalid table fields")
    return value


def integer(value, low=1, high=2**63 - 1):
    require(type(value) is int and low <= value <= high, f"invalid integer {value!r}")
    return value


def identifier(value):
    require(isinstance(value, str) and ID.fullmatch(value), f"invalid ID {value!r}")
    return value


def names(value, allowed):
    require(isinstance(value, list) and all(isinstance(name, str) for name in value),
            "expected an array of strings")
    result = frozenset(value)
    require(len(result) == len(value) and result <= allowed, "invalid or duplicate names")
    return result


def read_toml(path):
    with path.open("rb") as file:
        return tomllib.load(file)


def read_policy(path, *, synthetic=False):
    raw = table(read_toml(path), ("schema", "version", "groups", "public_percent",
                                  "private_percent", "universal", "repeat", "soft"))
    integer(raw["schema"], 1, 1)
    version = raw["version"]
    require(version == POLICY_VERSION or
            (synthetic and isinstance(version, str) and version.startswith("synthetic-")),
            "unsupported policy version")
    integer(raw["public_percent"], 30, 30)
    integer(raw["private_percent"], 70, 70)
    require(names(raw["universal"], UNIVERSAL) == UNIVERSAL and raw["repeat"] == "worst",
            "invalid verdict/repeat policy")
    soft = table(raw["soft"], ("one", "both"))
    require(soft == {"one": "1/2", "both": "1/4"}, "invalid soft-limit factors")
    applicable = {}
    for group, spec in table(raw["groups"], GROUPS).items():
        table(spec, ("weight", "applicable_checks"))
        integer(spec["weight"], GROUPS[group], GROUPS[group])
        selected = names(spec["applicable_checks"], CHECKS)
        require(PER_CALL <= selected, f"{group} lacks mandatory checks")
        require(version != POLICY_VERSION or selected == ACTIVE[group], f"{group} matrix mismatch")
        applicable[group] = selected
    return Policy(version, applicable)


def read_limits(raw):
    table(raw, Limits.__dataclass_fields__)
    limits = Limits(**{key: integer(value) for key, value in raw.items()})
    require(limits.watchdog_ms >= limits.wall_ms and limits.cpu_hard_ms >= limits.cpu_soft_ms and
            limits.rss_hard_bytes >= limits.rss_soft_bytes, "inconsistent limits")
    return limits


def fixture_path(root, name):
    require(isinstance(name, str) and re.fullmatch(r"[A-Za-z0-9_./-]+", name),
            "invalid fixture path")
    rel = Path(name)
    require(not rel.is_absolute() and name == rel.as_posix() and ".." not in rel.parts,
            "non-canonical fixture path")
    path = (root / rel).resolve(strict=True)
    require(path.is_relative_to(root) and path.is_file(), "fixture outside the TA root")
    return path


def standard_input(raw):
    workers = integer(raw["workers"], 1, 32)
    batches = raw["batches"]
    require(isinstance(batches, list) and batches, "case requires an explicit final sync")
    seen = set()
    commands = [str(workers)]
    counts = []
    keys = []
    for batch in batches:
        require(isinstance(batch, list), "invalid batch")
        order_sizes = {}
        for order in batch:
            require(isinstance(order, list) and len(order) == 3, "invalid order")
            key, soup, bowls = order
            integer(key, 0, 2**31 - 1)
            integer(soup, 0, 2**31 - 1)
            integer(bowls, 1, 1000)
            require(key not in seen, "duplicate order ID")
            seen.add(key)
            commands.append(f"order {key} {soup} {bowls}")
            order_sizes[key] = bowls
        counts.append((len(batch), sum(order_sizes.values())))
        commands.append("sync")
        for key, bowls in sorted(order_sizes.items()):
            keys.extend(f"{key} {bowl} ".encode() for bowl in range(bowls))
    return ("\n".join(commands) + "\n").encode(), tuple(counts), keys


def read_control(item, driver, profile, limits):
    control = item.get("control")
    if driver == "standard":
        require(control is None, "standard driver does not accept a control")
        return None
    require(driver == "controlled" and profile == "instrumented", "unsupported controlled driver/profile")
    if isinstance(control, dict) and isinstance(control.get("scenario"), str) and control["scenario"] in PROGRESS_NAMES:
        return read_progress(control, item["workers"], item["batches"], limits.wall_ms)
    table(control, ("scenario", *SCENARIO_WINDOWS))
    name = identifier(control["scenario"])
    require(name in SCENARIOS, "unsupported scenario")
    for key, value in SCENARIO_WINDOWS.items():
        require(integer(control[key]) == value, "unsupported development scenario deadline")
    require(sum(SCENARIO_WINDOWS.values()) + SCENARIO_CLEANUP_MS < limits.wall_ms and
            limits.watchdog_ms >= limits.wall_ms, "controlled case lacks cleanup budget")
    additional, bowls = SCENARIOS[name]
    require(item["workers"] == 1 and len(item["batches"]) == 1, "controlled workload requires one worker/batch")
    batch = item["batches"][0]
    require(len(batch) == 1 + additional and batch[0] == [100, 1, bowls] and all(
        expected[2] == 1 + i % 4 for i, expected in enumerate(batch[1:])),
        "controlled parameters disagree with workload")
    return Control(name, tuple(order[0] for order in batch))


def read_plan(path, root, policy, *, capabilities=None):
    capabilities = PROFILE_CAPABILITIES if capabilities is None else capabilities
    root = root.resolve(strict=True)
    raw = table(read_toml(path), ("schema", "policy", "mode", "cases"))
    integer(raw["schema"], 2, 2)
    require(raw["policy"] == policy.version, "manifest policy mismatch")
    require(raw["mode"] in ("development", "release", "public"), "invalid plan mode")
    require(isinstance(raw["cases"], list) and raw["cases"], "empty plan")
    cases = []
    used = set()
    fields = ("id", "family", "group", "visibility", "scored", "profile", "driver", "target_checks",
              "required_evidence", "repetitions", "limits", "trace", "expected")
    for item in raw["cases"]:
        is_multi = isinstance(item, dict) and item.get("driver") == "multi"
        if is_multi:
            table(item, (*fields, "input", "input_sha256", "expected_sha256"))
        else:
            table(item, (*fields, "workers", "batches"), ("seeds", "input", "control", "delay"))
        case_id, family = identifier(item["id"]), identifier(item["family"])
        require(case_id not in used, "duplicate case ID")
        used.add(case_id)
        group, visibility, profile, driver = (identifier(item[key]) for key in
                                              ("group", "visibility", "profile", "driver"))
        require(group in GROUPS and visibility in VISIBILITIES, "invalid group or visibility")
        require(profile in PROFILES and profile in capabilities and driver in {"standard", "controlled", "multi"},
                "unsupported driver or profile")
        scored, trace = item["scored"], item["trace"]
        require(type(scored) is bool and type(trace) is bool, "invalid case flags")
        offered = capabilities[profile] & PROFILES[profile]
        if scored:
            require(PER_CALL <= offered, "scored execution lacks per-call C3/C8 capability")
        require(not trace or profile == "instrumented", "trace needs the instrumented profile")
        limits = read_limits(item["limits"])
        multi, idle_count = None, 0
        if is_multi:
            stdin = fixture_path(root, item["input"]).read_bytes()
            require(sha256(stdin).hexdigest() == item["input_sha256"], "multi-pool plan fingerprint mismatch")
            require(case_id == family, "multi-pool ID disagrees with the typed plan")
            multi, batches, keys, idle_count = read_plan_shape(stdin, family)
            control = None
        else:
            stdin, batches, keys = standard_input(item)
            control = read_control(item, driver, profile, limits)
        if isinstance(control, Progress):
            require(PROGRESS_EVIDENCE in capabilities[profile], "profile lacks progress capability")
            offered |= {INDEPENDENT_PROGRESS}
            if len(control.orders) == 2:
                offered |= {NONBLOCKING_SUBMISSION}
        elif control:
            require(SCENARIO_EVIDENCE in capabilities[profile], "controlled profile lacks gate observation")
            if SCENARIOS[control.name][0]:
                offered |= {NONBLOCKING_SUBMISSION}
        delay = None
        if "delay" in item:
            require(DELAY_EVIDENCE in capabilities[profile] and profile == "instrumented",
                    "profile lacks delay capability")
            delay = read_delay(item["delay"], item["batches"], limits.wall_ms, SCENARIO_CLEANUP_MS)
            require(not isinstance(control, Progress) or (delay.profile == "D0" and
                    all(not (s.fixed_us or s.jitter_max_us) for s in delay.selectors)),
                    "controlled observation requires D0")
        evidence = names(item["required_evidence"], {
            "canonical_stdout", "final_summary", SCENARIO_EVIDENCE, DELAY_EVIDENCE, PROGRESS_EVIDENCE,
            LIFECYCLE_EVIDENCE, IDLE_EVIDENCE, MULTI_EVIDENCE,
        })
        required = {"canonical_stdout", "final_summary"} if profile == "instrumented" else {
            "canonical_stdout"}
        if isinstance(control, Progress):
            required.add(PROGRESS_EVIDENCE)
        elif control:
            required.add(SCENARIO_EVIDENCE)
        if delay:
            required.add(DELAY_EVIDENCE)
        if multi and profile == "instrumented":
            required.add(LIFECYCLE_EVIDENCE)
            if idle_count:
                require(IDLE_EVIDENCE in capabilities[profile], "profile lacks idle-window capability")
                required.add(IDLE_EVIDENCE)
            if multi.scenario:
                require(MULTI_EVIDENCE in capabilities[profile] and limits.wall_ms == limits.watchdog_ms == 5000,
                        "unsupported multi-pool capability or watchdog")
                required.add(MULTI_EVIDENCE)
                offered |= {SYNC_LIVENESS, DESTROY, NONBLOCKING_SUBMISSION, INDEPENDENT_PROGRESS}
        if LIFECYCLE_EVIDENCE in evidence:
            require(profile == "instrumented" and LIFECYCLE_EVIDENCE in capabilities[profile],
                    "profile lacks lifecycle capability")
            required.add(LIFECYCLE_EVIDENCE)
            offered |= {DESTROY, "C1", "C4"}
        targets = names(item["target_checks"], offered)
        require(not scored or targets <= policy.applicable_checks[group], "out-of-scope target")
        require(evidence == required, "missing or unsupported required evidence")
        repetitions = integer(item["repetitions"], 1, 65535)
        seeds = item.get("seeds", [])
        require(isinstance(seeds, list) and len(seeds) in (0, repetitions), "invalid seeds")
        seeds = tuple(integer(seed, 0, 2**64 - 1) for seed in seeds)
        if "input" in item and not is_multi:
            require(fixture_path(root, item["input"]).read_bytes() == stdin,
                    "input fixture disagrees with standard grammar and case parameters")
        expected = fixture_path(root, item["expected"]).read_bytes()
        if is_multi:
            require(sha256(expected).hexdigest() == item["expected_sha256"], "multi-pool result fingerprint mismatch")
        rows = expected.splitlines(keepends=True)
        require(len(rows) == len(keys) and all(row.startswith(key) and row.endswith(b"\n") and
                HEX.fullmatch(row[len(key):-1]) for row, key in zip(rows, keys)),
                "expected output disagrees with canonical row shape")
        cases.append(Case(case_id, family, group, visibility, scored, profile, driver,
                          targets, evidence, repetitions, seeds, limits,
                          trace, stdin, expected, batches, control, delay, idle_count, multi))
    if raw["mode"] == "release":
        require(all(any(case.scored and case.group == group and case.visibility == visibility
                        for case in cases) for group in GROUPS for visibility in VISIBILITIES),
                "release plan has an empty scored subset")
    if raw["mode"] == "public":
        require(all(case.scored and case.visibility == "public" for case in cases) and
                all(any(case.group == group for case in cases) for group in GROUPS),
                "public plan must contain only scored public cases in every group")
    return Plan(raw["mode"], tuple(cases))
