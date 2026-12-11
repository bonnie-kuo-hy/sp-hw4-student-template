"""Validate bounded wait-call observations and process CPU measurement windows."""

IDLE_EVIDENCE = "idle_observation"
VERSION = 1
FORBIDDEN = {"sleep", "usleep", "sched_yield"}
WAIT_APIS = FORBIDDEN | {"nanosleep", "clock_nanosleep", "pthread_cond_wait", "pthread_cond_timedwait"}
FIELDS = {
    "wait_issue": "idle_protocol check wait_api provenance thread pool",
    "wait_summary": "idle_protocol wait_api student unknown",
    "idle_window": ("idle_protocol scenario provenance window pool_a pool_b idle_phase settle_ms measure_ms "
                    "settle_start_ns wall_start_ns wall_end_ns wall_delta_ns cpu_start_ns cpu_end_ns "
                    "cpu_delta_ns workers members no_work stable_membership valid reason interruptions"),
    "idle_wakeup": "idle_protocol window pool success",
}
STRINGS = {"check", "wait_api", "provenance", "scenario", "idle_phase", "reason"}
BOOLS = {"no_work", "stable_membership", "valid", "success"}


def require(condition, detail):
    if not condition:
        raise ValueError(detail)


def validate_frame(record):
    event = record["event"]
    require(record["idle_protocol"] == VERSION, "unsupported idle observation version")
    if event in {"wait_issue", "wait_summary"}:
        require(record["wait_api"] in WAIT_APIS, "unsupported wait API")
    if event == "wait_issue":
        require(record["check"] == "C4" and record["wait_api"] in FORBIDDEN and
                record["provenance"] == "student" and record["thread"] > 0 and record["pool"] > 0,
                "unsupported forbidden-call evidence")
    if event == "idle_wakeup":
        require(record["window"] > 0 and record["pool"] > 0, "missing wakeup identity")
    if event == "idle_window":
        reason = record["reason"]
        require(record["window"] > 0 and record["pool_a"] > 0 and record["pool_b"] != record["pool_a"] and
                record["idle_phase"] in {"before_work", "after_sync"} and record["scenario"] and
                record["provenance"] == "ta_driver" and
                (record["settle_ms"], record["measure_ms"]) == (100, 250) and
                reason in {"measured", "active_work", "membership", "clock", "sleep"},
                "invalid idle window identity or parameters")
        require(record["valid"] == (reason == "measured"), "inconsistent idle validity")
        if reason in {"measured", "active_work", "membership"}:
            require(0 < record["settle_start_ns"] <= record["wall_start_ns"] <= record["wall_end_ns"] and
                    record["wall_end_ns"] <= record["mono_ns"] and
                    record["wall_start_ns"] - record["settle_start_ns"] >= record["settle_ms"] * 1_000_000 and
                    record["wall_delta_ns"] == record["wall_end_ns"] - record["wall_start_ns"] and
                    record["wall_delta_ns"] >= record["measure_ms"] * 1_000_000 and
                    record["cpu_delta_ns"] == record["cpu_end_ns"] - record["cpu_start_ns"],
                    "inconsistent idle CPU or wall delta")
            pools = 1 + bool(record["pool_b"])
            if reason == "measured":
                require(record["no_work"] and record["stable_membership"] and
                        pools <= record["workers"] <= 32 * pools and
                        record["members"] == record["workers"] + pools,
                        "idle measurement lacks stable work-free membership")
            if reason == "active_work":
                require(not record["no_work"], "active-work window lacks work evidence")
            if reason == "membership":
                require(not record["stable_membership"], "membership invalidation lacks membership evidence")


def observe_idle(records, lifecycle, expected_windows, complete):
    config = next((r for r in records if r["event"] == "lifecycle_config"), None)
    active = [r for r in records if r["event"] in FIELDS]
    if not active:
        return None, set(), not (lifecycle and complete)
    require(config and config["seq"] < active[0]["seq"], "idle observation lacks lifecycle declaration")

    issues = [r for r in active if r["event"] == "wait_issue"]
    summaries = [r for r in active if r["event"] == "wait_summary"]
    windows = [r for r in active if r["event"] == "idle_window"]
    wakeups = [r for r in active if r["event"] == "idle_wakeup"]
    counts = {r["wait_api"]: r for r in summaries}
    by_window = {r["window"]: r for r in windows}
    require(len(issues) <= 1 and len(counts) == len(summaries) and len(by_window) == len(windows),
            "duplicate wait or idle observations")
    forbidden = {api for api, record in counts.items() if api in FORBIDDEN and record["student"]}
    if issues and issues[0]["wait_api"] in counts:
        require(issues[0]["wait_api"] in forbidden, "forbidden-call evidence disagrees with wait counters")
    if forbidden:
        require(issues and issues[0]["wait_api"] in forbidden, "missing first forbidden-call evidence")

    wakeup_keys = {(r["window"], r["pool"]) for r in wakeups}
    require(len(wakeup_keys) == len(wakeups), "duplicate per-pool idle wakeup")
    for wakeup in wakeups:
        row = by_window.get(wakeup["window"])
        require(row and wakeup["pool"] in {row["pool_a"], row["pool_b"]} and row["seq"] < wakeup["seq"],
                "idle wakeup disagrees with its window")
    window_keys = {(r["window"], pool) for r in windows for pool in (r["pool_a"], r["pool_b"]) if pool}
    ready = not complete or counts.keys() == WAIT_APIS
    if expected_windows is not None:
        require(len(windows) <= expected_windows, "unexpected idle window count")
        ready = ready and len(windows) == expected_windows and wakeup_keys == window_keys
    pending = any(not r["valid"] for r in windows) or any(not r["success"] for r in wakeups)
    details = {"version": VERSION, "waits": summaries, "windows": windows, "wakeups": wakeups,
               "pending": pending,
               "infrastructure_error": any(r["reason"] in {"clock", "sleep"} for r in windows)}
    return details, {"C4"} if issues else set(), ready
