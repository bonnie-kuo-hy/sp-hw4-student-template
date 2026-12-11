"""Linux process supervision for trusted M1.2 controls."""

from dataclasses import dataclass
import os
import re
import selectors
import signal
import subprocess
import time
from pathlib import Path

CAPS = {"stdout": 8 << 20, "stderr": 256 << 10, "evidence": 16 << 20}
CLEANUP_NS = 500_000_000
ENV = {"PATH": "/usr/bin:/bin", "LANG": "C", "LC_ALL": "C"}


@dataclass
class Process:
    returncode: int | None
    status: int | None
    cause: str | None
    output: dict[str, bytes]
    truncated: frozenset[str]
    wall_ns: int
    cleanup_error: str | None
    user_ns: int | None
    sys_ns: int | None
    rss_kib: int | None
    watchdog_deadline_ns: int | None = None

    @property
    def cpu_ns(self):
        return None if self.user_ns is None else self.user_ns + self.sys_ns

    @property
    def rss_bytes(self):
        return None if self.rss_kib is None else self.rss_kib * 1024


def _kill_group(pid):
    try:
        os.killpg(pid, signal.SIGKILL)
        return None
    except ProcessLookupError:
        return None
    except OSError as error:
        return str(error)


def supervise(command, cwd: Path, stdin: bytes, timeout_ns: int, *,
              run_id=None, trace=False, caps=None, env=None, resource_launcher=None) -> Process:
    """Use waitid without reaping, then wait4 as the sole reaping operation."""
    caps = CAPS if caps is None else caps
    buffers = {name: bytearray() for name in CAPS}
    if resource_launcher is not None:
        buffers["resource"] = bytearray()
    truncated = set()
    environment = ENV | (env or {})
    read_fd = write_fd = resource_read = resource_write = None
    if run_id is not None:
        read_fd, write_fd = os.pipe()
        environment.update(HW4_RUN_ID=run_id, HW4_EVIDENCE_FD=str(write_fd),
                           HW4_TRACE=str(int(trace)))
    if resource_launcher is not None:
        resource_read, resource_write = os.pipe()
    begin = time.monotonic_ns()
    deadline = begin + timeout_ns
    if "HW4_PROGRESS" in environment or "HW4_MULTI" in environment:
        environment["HW4_WATCHDOG_NS"] = str(deadline)
    try:
        launched = ([str(resource_launcher), str(resource_write), *command]
                    if resource_launcher is not None else command)
        inherited = tuple(fd for fd in (write_fd, resource_write) if fd is not None)
        proc = subprocess.Popen(launched, cwd=cwd, env=environment,
                                stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                                stderr=subprocess.PIPE, start_new_session=True,
                                pass_fds=inherited)
    except OSError:
        if read_fd is not None:
            os.close(read_fd)
        if resource_read is not None:
            os.close(resource_read)
        raise
    finally:
        if write_fd is not None:
            os.close(write_fd)
        if resource_write is not None:
            os.close(resource_write)

    selected = selectors.DefaultSelector()
    owners = {}
    pidfd = None
    status = usage = None
    end = None
    cause = cleanup_error = None
    cutoff = None
    remaining = memoryview(stdin)

    def watch(file, name, interest):
        fd = file if isinstance(file, int) else file.fileno()
        owners[fd] = file
        os.set_blocking(fd, False)
        selected.register(fd, interest, name)

    def close(fd):
        file = owners.pop(fd)
        selected.unregister(fd)
        if isinstance(file, int):
            os.close(file)
        else:
            file.close()

    def kill():
        nonlocal cutoff, cleanup_error
        cleanup_error = _kill_group(proc.pid) or cleanup_error
        cutoff = time.monotonic_ns() + CLEANUP_NS

    try:
        watch(proc.stdout, "stdout", selectors.EVENT_READ)
        watch(proc.stderr, "stderr", selectors.EVENT_READ)
        if read_fd is not None:
            watch(read_fd, "evidence", selectors.EVENT_READ)
        if resource_read is not None:
            watch(resource_read, "resource", selectors.EVENT_READ)
        if remaining:
            watch(proc.stdin, "stdin", selectors.EVENT_WRITE)
        else:
            proc.stdin.close()
        if hasattr(os, "pidfd_open"):
            try:
                pidfd = os.pidfd_open(proc.pid)
            except OSError:
                pass
            if pidfd is not None:
                watch(pidfd, "child", selectors.EVENT_READ)

        while True:
            now = time.monotonic_ns()
            if status is None:
                exited = os.waitid(os.P_PID, proc.pid, os.WEXITED | os.WNOHANG | os.WNOWAIT)
                if exited is not None:
                    end = now
                    # Keep the leader PID reserved while signalling its process group.
                    if cutoff is None:
                        kill()
                    _, status, usage = os.wait4(proc.pid, 0)
                    proc.returncode = os.waitstatus_to_exitcode(status)
                    if pidfd is not None:
                        close(pidfd)
                    if not proc.stdin.closed:
                        close(proc.stdin.fileno())
            if not owners and status is not None:
                break
            if cutoff is not None and now >= cutoff:
                if status is None:
                    cleanup_error = cleanup_error or "direct child did not exit after SIGKILL"
                else:
                    cleanup_error = cleanup_error or "descendant retained a capture descriptor"
                break
            if cutoff is None and now > deadline:
                cause = "watchdog"
                kill()
            wake = cutoff if cutoff is not None else deadline
            delay = min(max(0, wake - now) / 1_000_000_000, 0.01)
            for key, _ in selected.select(delay):
                name, fd = key.data, key.fd
                if name == "child":
                    continue
                if name == "stdin":
                    try:
                        remaining = remaining[os.write(fd, remaining[:65536]):]
                    except BlockingIOError:
                        continue
                    except BrokenPipeError:
                        remaining = remaining[len(remaining):]
                    if not remaining:
                        close(fd)
                    continue
                try:
                    chunk = os.read(fd, 65536)
                except BlockingIOError:
                    continue
                if not chunk:
                    close(fd)
                    continue
                available = (256 if name == "resource" else caps[name]) - len(buffers[name])
                buffers[name].extend(chunk[:available])
                if len(chunk) > available:
                    truncated.add(name)
    except BaseException:
        if status is None:
            _kill_group(proc.pid)
            until = time.monotonic_ns() + CLEANUP_NS
            while time.monotonic_ns() < until:
                child, status, _ = os.wait4(proc.pid, os.WNOHANG)
                if child:
                    proc.returncode = os.waitstatus_to_exitcode(status)
                    break
                time.sleep(0.005)
        raise
    finally:
        for fd in list(owners):
            close(fd)
        selected.close()

    # Linux reports timeval in whole microseconds and ru_maxrss in KiB.
    def timeval_ns(seconds):
        return round(seconds * 1_000_000) * 1000

    if resource_launcher is not None:
        match = re.fullmatch(rb"HW4R1 (\d+) (\d+) (\d+) (\d+) (\d+)\n", buffers["resource"])
        trusted = bool(match and "resource" not in truncated and proc.returncode == 0 and
                       cause is None and cleanup_error is None)
        measured_user_ns = measured_sys_ns = measured_rss_kib = None
        if trusted:
            target_status, exec_error, user_us, sys_us, rss_kib = map(int, match.groups())
            trusted = (target_status <= 65535 and exec_error <= 4095 and
                       user_us <= (2**63 - 1) // 1000 and sys_us <= (2**63 - 1) // 1000 and
                       rss_kib <= (2**63 - 1) // 1024 and
                       (os.WIFEXITED(target_status) or os.WIFSIGNALED(target_status)))
            if trusted and exec_error == 0:
                status = target_status
                proc.returncode = os.waitstatus_to_exitcode(target_status)
                measured_user_ns, measured_sys_ns, measured_rss_kib = user_us * 1000, sys_us * 1000, rss_kib
            elif trusted and exec_error:
                cause = "resource_launch"
                cleanup_error = f"target exec failed: {exec_error}"
        if not trusted or cause == "resource_launch":
            if cause != "watchdog":
                cause = cause or "resource_record"
                cleanup_error = cleanup_error or "missing, malformed, or untrusted resource record"
                proc.returncode = None
                status = None
    else:
        measured_user_ns = None if usage is None else timeval_ns(usage.ru_utime)
        measured_sys_ns = None if usage is None else timeval_ns(usage.ru_stime)
        measured_rss_kib = None if usage is None else usage.ru_maxrss

    return Process(proc.returncode, status, cause, {k: bytes(v) for k, v in buffers.items()
                                                    if k != "resource"},
                   frozenset(truncated), (end or time.monotonic_ns()) - begin,
                   cleanup_error, measured_user_ns, measured_sys_ns, measured_rss_kib, deadline)
