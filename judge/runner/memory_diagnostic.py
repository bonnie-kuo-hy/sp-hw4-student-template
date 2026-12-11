"""ASan/LSan observations. Diagnostic only: no ownership or scoring verdicts."""

import re

LEAK = re.compile(rb"(?m)^(Direct|Indirect) leak of (\d+) byte\(s\) in (\d+) object\(s\) allocated from:\n((?:    #[^\n]*\n)+)")
ERROR = re.compile(rb"(?m)^==\d+==ERROR: AddressSanitizer: ([^\n]+)|^==\d+==ERROR: LeakSanitizer: ([^\n]+)")
FRAME = re.compile(rb"(?m)^\s+#[0-9]+ [^\n]*$")


def classify(process, *, evidence_complete=None, evidence_error=None):
    """Summarize observations without assigning C7 or any other requirement."""
    stderr = process.output["stderr"]
    leaks = [{"kind": match[1].decode(), "bytes": int(match[2]), "objects": int(match[3]),
              "allocation_stack": [line.decode(errors="replace") for line in FRAME.findall(match[4])]}
             for match in LEAK.finditer(stderr)]
    errors = [(a or b).decode(errors="replace") for a, b in ERROR.findall(stderr)
              if a or b]
    result = {"status": None, "leaks": leaks, "reports": errors,
              "stderr_bytes": len(stderr), "stderr_truncated": "stderr" in process.truncated,
              "exit_status": process.returncode, "cause": process.cause,
              "cleanup_error": process.cleanup_error, "evidence_complete": evidence_complete,
              "evidence_error": evidence_error, "scoring_effect": "none"}
    if process.cause == "watchdog":
        result["status"] = "TIMEOUT"
    elif process.cause or process.cleanup_error:
        result["status"] = "INFRA_ERROR"
    elif process.truncated:
        result["status"] = "INCOMPLETE"
    elif b"LeakSanitizer has encountered a fatal error" in stderr or b"ASan runtime does not come first" in stderr:
        result["status"] = "UNAVAILABLE"
    elif errors and process.returncode == 86 and (leaks or b"SUMMARY: AddressSanitizer:" in stderr):
        result["status"] = "FINDINGS"
    elif process.returncode == 0 and not errors and not leaks and not stderr and evidence_complete:
        result["status"] = "NO_FINDINGS"
    else:
        result["status"] = "INCOMPLETE"
    return result
