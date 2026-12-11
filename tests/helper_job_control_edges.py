#!/usr/bin/env python3
"""Controlling-terminal edge cases, called by test_08_job_control_terminal.py."""

import os
from pathlib import Path
import re
import select
import shutil
import signal
import sys
import termios
import time


def mode_probe():
    modes = termios.tcgetattr(0)
    assert modes[3] & termios.ECHO and modes[3] & termios.ISIG
    modes[3] &= ~termios.ECHO
    termios.tcsetattr(0, termios.TCSANOW, modes)
    Path("probe.pid").write_text(str(os.getpid()))
    os.kill(os.getpid(), signal.SIGTSTP)
    # This code runs only after fg has restored the job and continued its group.
    ok = termios.tcgetattr(0) == modes and os.tcgetpgrp(0) == os.getpgrp()
    Path("probe.result").write_text("restored" if ok else "wrong modes or owner")
    return 0 if ok else 1


def launch_background(t, command):
    response = t.job(command + " &")
    launch = re.search(rb"(?m)^\[(\d+)\]\s+(\d+)\s*$", response)
    assert launch, f"missing [job] pgid in {response!r}"
    job_id, pgid = map(int, launch.groups())
    t.register(pgid)
    return job_id, pgid


def listed(t, job_id, state):
    listing = t.job("jobs")
    assert re.search(rf"(?m)^\[{job_id}\]\s+{state}\b".encode(), listing), listing


def mode_restore(session):
    with session("terminal-modes") as t:
        probe = t.cwd / "modeprobe"
        shutil.copyfile(__file__, probe)
        probe.chmod(0o755)
        original = termios.tcgetattr(t.master)
        assert original[3] & termios.ECHO and original[3] & termios.ISIG
        t.line("./modeprobe")
        t.prompt()
        pid = int((t.cwd / "probe.pid").read_text())
        t.register(pid)
        assert t.process_state(pid) == "T"
        assert t.fg_group() == t.shell_pgid
        assert termios.tcgetattr(t.master) == original, "stopped job left shell modes changed"
        listing = t.job("jobs")
        stopped = re.search(rb"(?m)^\[(\d+)\]\s+Stopped\b", listing)
        assert stopped, listing
        t.job(f"fg %{int(stopped.group(1))}")
        assert (t.cwd / "probe.result").read_text() == "restored"
        assert t.fg_group() == t.shell_pgid
        assert termios.tcgetattr(t.master) == original, "completed job left shell modes changed"
        print("tty modes: stopped helper had ECHO off, shell ECHO on; "
              "fg restored helper modes and tty ownership; shell modes restored on exit")


def stty_changes(session):
    with session("stty") as t:
        assert termios.tcgetattr(t.master)[3] & termios.ECHO
        t.job("/bin/stty -echo")
        assert not (termios.tcgetattr(t.master)[3] & termios.ECHO), "stty -echo left ECHO enabled"
        t.job("/bin/stty echo")
        assert termios.tcgetattr(t.master)[3] & termios.ECHO, "stty echo left ECHO disabled"
        print("stty: terminal ECHO changed on -> off -> on across prompts")


def foreground_reader(t, command, reference_sh=False):
    job_id, pid = launch_background(t, command)
    t.until(lambda: t.process_state(pid) == "T", "background reader stops on tty input")
    assert t.fg_group() == t.shell_pgid
    if command == "cat":
        executable = t.executable(pid).resolve()
        expected = Path(shutil.which("cat", path=os.defpath)).resolve()
        assert executable == expected, (executable, expected)
        print(f"{'/bin/sh -i' if reference_sh else 's3'}: stopped cat executable {executable}")
    error = b"cat: stdin: Interrupted system call"
    if reference_sh:
        assert b"Stopped" in t.job("jobs")
        # Reproduce the interruption before offering any input: readline can
        # echo typed bytes into the middle of native cat's diagnostic.
        assert error in t.job(f"fg %{job_id}").splitlines()
        assert t.process_state(pid) is None and t.fg_group() == t.shell_pgid
        return False
    listed(t, job_id, "Stopped")
    # Suppress the line discipline's copy, so the observed bytes came from the reader.
    attrs = termios.tcgetattr(t.master)
    attrs[3] &= ~termios.ECHO
    termios.tcsetattr(t.master, termios.TCSANOW, attrs)
    assert not (termios.tcgetattr(t.master)[3] & termios.ECHO)
    t.line(f"fg %{job_id}")
    t.until(lambda: t.process_state(pid) is None or t.fg_group() == pid, "fg handoff or exit")
    # The leading 'echo ' distinguishes cat's complete line from accidental shell output.
    marker = b"echo reader-copied-this-line-83"
    if t.fg_group() == pid:
        t.send(marker + b"\n")
    data = bytearray()
    deadline = time.monotonic() + t.timeout
    while True:
        remaining = deadline - time.monotonic()
        assert remaining > 0 and select.select([t.master], [], [], remaining)[0], bytes(data)
        data.extend(os.read(t.master, 4096))
        lines = data.replace(b"\r\n", b"\n").split(b"\n")[:-1]
        if error in lines:
            assert command == "cat" and sys.platform == "darwin", bytes(data)
            t.until(lambda: t.process_state(pid) is None and t.fg_group() == t.shell_pgid,
                    "shell reclaimed tty and reaped interrupted cat")
            return False
        if marker in lines:
            break
    t.send(attrs[6][termios.VEOF])
    data.extend(t.prompt())
    assert data.splitlines().count(marker) == 1, bytes(data)
    assert t.process_state(pid) is None and t.fg_group() == t.shell_pgid
    print(f"{command} &: stopped on tty read, fg %{job_id} copied {marker!r} once "
          "with tty echo disabled, then was reaped")
    return True


def background_read(session):
    with session("background-cat") as t:
        if foreground_reader(t, "cat"):
            return
        with session("native-sh-cat", reference_sh=True) as native:
            assert not foreground_reader(native, "cat", reference_sh=True), (
                "native sh copied bytes on this host but s3 failed")
        print("macOS native cat exception: both s3 and /bin/sh -i resumed cat, which "
              "reported 'cat: stdin: Interrupted system call' and exited")
    with session("retrying-reader") as retry:
        assert foreground_reader(retry, "/usr/bin/perl -pe ''")


def shutdown(session, eof):
    method = "EOF" if eof else "exit"
    with session("shutdown-" + method) as t:
        running, sleeper = launch_background(t, "sleep 60")
        stopped, cat = launch_background(t, "cat")
        t.until(lambda: t.process_state(cat) == "T", "background cat is stopped before exit")
        listed(t, running, "Running")
        listed(t, stopped, "Stopped")
        if eof:
            t.send(termios.tcgetattr(t.master)[6][termios.VEOF])
        else:
            t.line("exit")
        assert t.wait_exit() == 0
        assert t.process_state(sleeper) is None and t.process_state(cat) is None, (
            f"{method} left child {sleeper} or {cat} behind")
        print(f"{method}: both running and stopped jobs terminated and reaped")


def run_edges(session):
    mode_restore(session)
    stty_changes(session)
    background_read(session)
    shutdown(session, eof=False)
    shutdown(session, eof=True)


if __name__ == "__main__":
    raise SystemExit(mode_probe())
