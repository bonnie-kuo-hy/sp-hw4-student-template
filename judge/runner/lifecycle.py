"""Decode the TL-6 lifecycle extension to evidence schema 2."""

LIFECYCLE_EVIDENCE = "thread_lifecycle_observation"
VERSION = 1
FIELDS = {
    "lifecycle_config": "lifecycle_version",
    "pool_lifecycle": "lifecycle_version pool workers phase edge state",
    "thread_lifecycle": ("lifecycle_version thread pool creator actor origin phase action "
                         "error detached proof"),
    "lifecycle_summary": ("lifecycle_version pool workers created init_created creating started "
                          "exit_paths terminated joined detached reclaimed callers c1_status r12_status "
                          "thread_events_dropped"),
    "lifecycle_issue": "lifecycle_version pool thread check reason",
}
POOL_STATES = {
    ("init", "begin"): {"initializing"},
    ("init", "end"): {"active", "init_failed"},
    ("destroy", "begin"): {"destroying"},
    ("destroy", "end"): {"destroyed"},
}
POOL_EDGES = tuple(POOL_STATES)
THREAD_ACTIONS = {"create_begin", "create_success", "create_failed", "start", "exit_path",
                  "terminate", "join", "detach"}
REASONS = {
    "creation_count": "C1",
    "late_create": "C1",
    "premature_termination": "C1",
    "fixed_member_cardinality": "C3",
    "post_destroy_live": "R12",
    "terminated_unreclaimed": "R12",
}
STATUSES = {"satisfied", "violated", "unknown"}
STRINGS = {"phase", "edge", "state", "action", "origin", "proof", "check", "reason",
           "c1_status", "r12_status"}


def require(condition, detail):
    if not condition:
        raise ValueError(detail)


def validate_frame(record):
    event = record["event"]
    require(record["lifecycle_version"] == VERSION, "unsupported lifecycle version")
    if event in {"pool_lifecycle", "lifecycle_summary", "lifecycle_issue"}:
        require(record["pool"] > 0, "missing lifecycle pool identity")
    if event in {"pool_lifecycle", "lifecycle_summary"}:
        require(1 <= record["workers"] <= 32, "invalid lifecycle worker count")
    if event == "pool_lifecycle":
        require(record["state"] in POOL_STATES.get((record["phase"], record["edge"]), ()),
                "inconsistent pool lifecycle state")
    if event == "thread_lifecycle":
        action, proof = record["action"], record["proof"]
        require(action in THREAD_ACTIONS and record["origin"] in {"student", "helper", "unknown", "main"},
                "invalid thread lifecycle action or origin")
        known = record["thread"] > 0
        require(known or action in {"join", "detach"} and record["pool"] == 0,
                "missing lifecycle thread identity")
        require((record["origin"] == "student") == bool(record["pool"]),
                "inconsistent thread lifecycle ownership")
        if action.startswith("create_"):
            require(record["actor"] == record["creator"], "creation actor disagrees with creator")
        if action in {"start", "exit_path"}:
            require(record["actor"] == record["thread"], "execution event disagrees with actor")
        require(action in {"join", "detach", "create_failed"} or record["error"] == 0,
                "invalid thread lifecycle error")
        require(action != "create_failed" or record["error"] > 0, "failed create lacks an error")
        expected_proof = "none"
        if action == "terminate":
            expected_proof = "pidfd"
        elif action == "join" and known and not record["error"]:
            expected_proof = "pthread_join"
        require(proof == expected_proof, "inconsistent thread termination proof")
    if event == "lifecycle_summary":
        require(record["c1_status"] in STATUSES and record["r12_status"] in STATUSES,
                "invalid lifecycle summary status")
        require(record["init_created"] <= record["created"] and
                record["joined"] <= record["terminated"] <= record["started"] <=
                record["created"] + record["creating"] and
                record["exit_paths"] <= record["started"] and record["detached"] <= record["created"] and
                record["joined"] <= record["reclaimed"] <= record["terminated"] and
                record["callers"] <= record["started"],
                "inconsistent lifecycle counters")
        if record["c1_status"] == "satisfied":
            require(record["created"] == record["init_created"] == record["workers"] + 1 and
                    not record["creating"], "fixed membership lacks confirmed creations")
        if record["r12_status"] == "satisfied":
            require(record["created"] == record["terminated"] == record["reclaimed"] and
                    not record["creating"], "reclamation lacks termination or release evidence")
    if event == "lifecycle_issue":
        reason = record["reason"]
        require(REASONS.get(reason) == record["check"], "unsupported lifecycle finding provenance")
        require((record["thread"] == 0) == (reason in {"creation_count", "fixed_member_cardinality"}),
                "inconsistent lifecycle finding identity")


def _observe_thread(record, threads):
    thread, action = record["thread"], record["action"]
    if not thread:
        return
    identity = tuple(record[key] for key in ("pool", "creator", "origin"))
    if action == "create_begin":
        require(thread not in threads, "duplicate logical thread identity")
        threads[thread] = identity, {action}
        return
    require(thread in threads, "thread action lacks a creation attempt")
    previous, actions = threads[thread]
    require(previous == identity, "thread action changes stable identity")
    if action in {"join", "detach"}:
        if record["error"]:
            return
        require(action not in actions, "duplicate successful reclamation action")
    else:
        require(action not in actions, "duplicate thread lifecycle action")
    if action == "create_failed":
        require(actions == {"create_begin"}, "failed creation has successful thread actions")
    else:
        require("create_failed" not in actions, "failed creation has successful thread actions")
    if action in {"exit_path", "terminate", "join"}:
        require("start" in actions, "thread completion lacks a start")
    actions.add(action)


def observe_lifecycle(records, required, complete):
    active = [r for r in records if r["event"] in FIELDS]
    if not active:
        return None, set(), not required
    config = [r for r in active if r["event"] == "lifecycle_config"]
    require(len(config) == 1 and config[0] is active[0], "lifecycle records lack a unique declaration")

    boundaries, summaries, issues, threads = {}, {}, {}, {}
    for record in active[1:]:
        event, pool = record["event"], record["pool"]
        if event == "pool_lifecycle":
            entries = boundaries.setdefault(pool, [])
            require(len(entries) < len(POOL_EDGES) and
                    (record["phase"], record["edge"]) == POOL_EDGES[len(entries)] and
                    (not entries or record["workers"] == entries[0]["workers"]) and
                    (len(entries) < 2 or entries[1]["state"] == "active"),
                    "inconsistent lifecycle API boundaries")
            entries.append(record)
        elif event == "lifecycle_summary":
            require(pool not in summaries, "duplicate lifecycle summary")
            summaries[pool] = record
        elif event == "lifecycle_issue":
            key = pool, record["reason"]
            require(key not in issues, "duplicate lifecycle finding")
            issues[key] = record
        elif event == "thread_lifecycle":
            _observe_thread(record, threads)

    for (pool, reason), issue in issues.items():
        edges = boundaries.get(pool, ())
        if reason in {"post_destroy_live", "terminated_unreclaimed", "fixed_member_cardinality"}:
            require(len(edges) == len(POOL_EDGES) and edges[-1]["seq"] < issue["seq"],
                    "post-destroy finding lacks its observed pool boundary")
        if reason == "premature_termination":
            require(len(edges) < 3 or issue["seq"] < edges[2]["seq"],
                    "premature termination finding follows destroy entry")

    pool_summaries = {r["pool"]: r for r in records if r["event"] == "pool"}
    observed = {r["check"] for r in issues.values() if r["check"] != "C3"}
    pending = set()
    for pool, summary in summaries.items():
        legacy = pool_summaries.get(pool)
        if legacy:
            require(all(summary[key] == legacy[key] for key in
                        ("workers", "created", "creating", "started")) and summary["callers"] <= legacy["callers"],
                    "lifecycle summary disagrees with pool counters")
        for check, key in (("C1", "c1_status"), ("R12", "r12_status")):
            status = summary[key]
            confirmed = any(p == pool and issue["check"] == check and issue["seq"] < summary["seq"]
                            for (p, _), issue in issues.items())
            require((status == "violated") == confirmed, "lifecycle finding disagrees with pool status")
            if status == "unknown":
                pending.add(check)
        cardinality = summary["c1_status"] == "satisfied" and summary["callers"] > summary["workers"]
        require(((pool, "fixed_member_cardinality") in issues) == cardinality,
                "caller cardinality disagrees with fixed membership evidence")
        if cardinality:
            observed.add("C3")

    ready = not complete or (pool_summaries.keys() == boundaries.keys() == summaries.keys() and
                              all(len(entries) == len(POOL_STATES) for entries in boundaries.values()) and
                              not any(summary["thread_events_dropped"] for summary in summaries.values()))
    if complete:
        require(all(pool in summaries for pool, _ in issues), "finding lacks matching pool summary")
    details = {"version": VERSION, "pools": list(summaries.values()), "pending_checks": sorted(pending)}
    return details, observed, ready
