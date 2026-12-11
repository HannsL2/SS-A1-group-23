"""Black-box job-control checks without a controlling terminal.

Run with python3 -B tests/test_job_control_commands.py ./s3. The PTY companion covers
terminal ownership and terminal-generated signals.
"""

import argparse
from contextlib import contextmanager
import os
from pathlib import Path
import resource
import shlex
import signal
import subprocess
import sys
import tempfile
import time


TIMEOUT = 8


def wait_for(predicate, description, timeout=TIMEOUT):
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        if predicate():
            return
        time.sleep(0.01)
    raise AssertionError("timed out waiting for " + description)


def equal(actual, expected, description):
    if actual != expected:
        raise AssertionError(f"{description}: expected {expected!r}, observed {actual!r}")


def helper(action, name):
    marker = Path(name)
    if action == "wait":
        wait_for(marker.exists, name)
    elif action == "read":
        marker.write_bytes(sys.stdin.buffer.read())
    elif action == "hold" or action == "instant":
        temporary = marker.with_suffix(".writing")
        temporary.write_text(f"{os.getpid()} {os.getppid()} {os.getpgrp()}\n")
        temporary.replace(marker)
        if action == "hold":
            wait_for(Path("release").exists, "release")
    else:
        raise ValueError(action)


@contextmanager
def shell(binary, root, command=None, fd_limit=None, sigint=None):
    argv = [binary] if command is None else [binary, "-c", command]

    def configure_child():
        if fd_limit is not None:
            _, hard = resource.getrlimit(resource.RLIMIT_NOFILE)
            resource.setrlimit(resource.RLIMIT_NOFILE, (fd_limit, hard))
        if sigint is not None:
            signal.signal(signal.SIGINT, sigint)
            signal.pthread_sigmask(signal.SIG_UNBLOCK, {signal.SIGINT})

    process = subprocess.Popen(
        argv, cwd=root, start_new_session=True,
        stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.PIPE,
        env=dict(os.environ, LC_ALL="C"),
        preexec_fn=configure_child if fd_limit is not None or sigint is not None else None,
    )
    try:
        yield process
    finally:
        # Release every gate even on a failed assertion. Only kill groups observed
        # in this private session, including a background job outside s3's group.
        (root / "release").touch()
        groups = {process.pid}
        for report in root.glob("*.pid"):
            pid, _, pgid = map(int, report.read_text().split())
            try:
                if os.getsid(pid) == process.pid:
                    groups.add(pgid)
            except ProcessLookupError:
                pass
        for group in groups:
            try:
                os.killpg(group, signal.SIGKILL)
            except ProcessLookupError:
                pass
        process.communicate(timeout=TIMEOUT)


def finish(process, data=None, status=0):
    streams = process.communicate(data, timeout=TIMEOUT)
    equal(process.returncode, status, "shell status")
    return streams


def send(process, text):
    process.stdin.write(text.encode() + b"\n")
    process.stdin.flush()


def read_report(path):
    wait_for(path.exists, str(path))
    return tuple(map(int, path.read_text().split()))


def quoted_and_globbed(binary, root):
    (root / "part&one").touch()
    command = r"""printf '<%s>\n' 'x&y' "z&w" part?one"""
    with shell(binary, root, command) as p:
        equal(finish(p), (b"<x&y>\n<z&w>\n<part&one>\n", b""), "literal ampersands")


def builtins_and_list_separators(binary, root):
    (root / "work").mkdir()
    # The two files confirm both job-local built-ins actually reached redirection.
    command = ("cd work > cd-start &exit > exit-start & echo survived; "
               "./probe wait cd-start; ./probe wait exit-start; /bin/pwd")
    with shell(binary, root, command) as p:
        equal(finish(p), (b"survived\n" + os.fsencode(root) + b"\n", b""), "job-local cd and exit")


def noninteractive_stdin(binary, root):
    payload = b"foreground has its own stdin\x00and no final newline"
    with shell(binary, root, "./probe read background-data & ./probe wait background-data; cat") as p:
        equal(finish(p, payload), (payload, b""), "foreground stdin after an async command")
    equal((root / "background-data").read_bytes(), b"", "non-terminal background stdin")


def inherited_sigint(binary, root):
    probe = root / "interrupt-self"
    probe.write_text('#!/bin/sh\nkill -INT "$$"\nprintf "survived\\n"\n')
    probe.chmod(0o755)
    observed = {}
    for label, disposition in (("ignored", signal.SIG_IGN), ("default", signal.SIG_DFL)):
        with shell(binary, root, "./interrupt-self", sigint=disposition) as process:
            stdout, stderr = process.communicate(timeout=TIMEOUT)
            observed[label] = (process.returncode, stdout, stderr)
    equal(observed, {"ignored": (0, b"survived\n", b""), "default": (130, b"", b"")},
          "noninteractive child inherits caller's SIGINT disposition")


def terminal_builtins(binary, root):
    for builtin in ("fg", "bg"):
        with shell(binary, root, f"{builtin} %1") as p:
            stdout, stderr = finish(p, status=1)
            equal(stdout, b"", builtin + " stdout")
            if b"terminal" not in stderr.lower():
                raise AssertionError(f"{builtin} must explain terminal requirement: {stderr!r}")


def nested_group_ownership(binary, root):
    # Keep s3 alive on a foreground gate while its unrelated background job runs.
    command = ("(./probe instant outer.pid; (./probe hold leaf.pid)) | ./probe hold final.pid & "
               "./probe wait leaf.pid; ./probe wait final.pid; jobs > listed; "
               "jobs | cat > snapshot; ./probe wait release")
    with shell(binary, root, command) as p:
        leaf, inner_shell, leaf_group = read_report(root / "leaf.pid")
        _, outer_shell, outer_group = read_report(root / "outer.pid")
        final, final_parent, final_group = read_report(root / "final.pid")
        equal(final_parent, p.pid, "last stage is the shell's direct child")
        equal(os.getpgid(final), final_group, "final stage's process group")
        equal(leaf_group, final_group, "nested command shares the last stage's group")
        # Each helper reports its parent's PID, so both nested s3 instances can
        # be inspected without a platform-specific process-table interface.
        equal(len({p.pid, outer_shell, inner_shell, leaf, final}), 5, "distinct shell/stage PIDs")
        equal(outer_group, final_group, "outer group's first command")
        for pid in (outer_shell, inner_shell, leaf):
            equal(os.getpgid(pid), final_group, f"group of nested stage process {pid}")
        wait_for(lambda: (root / "listed").is_file() and (root / "listed").stat().st_size,
                 "jobs output")
        listing = (root / "listed").read_text().splitlines()
        equal(len(listing), 1, "one job for the background pipeline")
        if not listing[0].startswith("[1] Running"):
            raise AssertionError(f"unexpected listing: {listing!r}")
        wait_for(lambda: (root / "snapshot").exists() and (root / "snapshot").stat().st_size,
                 "jobs in a pipeline")
        equal((root / "snapshot").read_text().splitlines(), listing, "pipeline jobs snapshot")
        (root / "release").touch()
        equal(finish(p), (b"", b""), "piped job launched without terminal chatter")


def pid_is_gone(pid):
    try:
        os.kill(pid, 0)  # A zombie still has a PID.
        return False
    except ProcessLookupError:
        return True


def nested_background_shutdown(binary, root):
    command = "((./probe hold worker.pid) & ./probe wait worker.pid)"
    with shell(binary, root, command) as p:
        worker, _, _ = read_report(root / "worker.pid")
        # Wait for s3 itself before reading stdout: a leaked descendant can keep
        # the pipe open even after the top-level shell exits.
        equal(p.wait(timeout=TIMEOUT), 0, "nested owner's exit status")
        wait_for(lambda: pid_is_gone(worker), "nested job's worker to be reaped at shutdown", timeout=2)
        equal(finish(p), (b"", b""), "nested shutdown streams")


def idle_piped_shell(binary, root):
    with shell(binary, root) as p:
        send(p, "./probe instant done.pid &")
        pid, ppid, _ = read_report(root / "done.pid")
        equal(ppid, p.pid, "short background job is an s3 child")

        wait_for(lambda: pid_is_gone(pid), "background child to be reaped with command input idle")
        send(p, "jobs > listed; echo recovered; exit")
        stdout, stderr = finish(p)
        equal(stderr, b"", "piped input diagnostics")
        if b"recovered\n" not in stdout:
            raise AssertionError(f"shell lost its next input line: {stdout!r}")
        equal((root / "listed").read_bytes(), b"", "reaped job removed from jobs")


def partial_launch(binary, root):
    # The launch gate and first pipe fit. The second pipe cannot allocate both
    # ends with this limit. The group must never start its touch command.
    command = "((touch ran)) | cat | cat & jobs > listed; echo recovered"
    with shell(binary, root, command, fd_limit=8) as p:
        stdout, stderr = finish(p)
        equal(stdout, b"recovered\n", "next command after partial launch")
        if b"pipe" not in stderr.lower():
            raise AssertionError(f"missing failed pipe diagnostic: {stderr!r}")
        equal((root / "ran").exists(), False, "cancelled child has no filesystem effect")
        equal((root / "listed").read_bytes(), b"", "incomplete job removed")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("binary", type=Path)
    args = parser.parse_args()
    binary = args.binary.resolve(strict=True)
    cases = (quoted_and_globbed, builtins_and_list_separators, noninteractive_stdin, inherited_sigint,
             terminal_builtins, nested_group_ownership, nested_background_shutdown, idle_piped_shell,
             partial_launch)
    with tempfile.TemporaryDirectory(prefix="s3-job-commands-") as temporary:
        for case in cases:
            directory = Path(temporary).resolve() / case.__name__
            directory.mkdir()
            probe = directory / "probe"
            # exec keeps the probe as the stage process whose PID we inspect.
            invocation = shlex.join([sys.executable, str(Path(__file__).resolve()), "--probe"])
            probe.write_text('#!/bin/sh\nexec ' + invocation + ' "$@"\n')
            probe.chmod(0o755)
            case(binary, directory)
            print("PASS", case.__name__)
    print(f"{len(cases)}/{len(cases)} non-terminal job-control groups passed.")


if __name__ == "__main__":
    if sys.argv[1:2] == ["--probe"]:
        helper(*sys.argv[2:])
    else:
        main()
