"""Real controlling-terminal checks. Run: python3 tests/test_08_job_control_terminal.py ./s3."""
import argparse
from contextlib import contextmanager
import ctypes
import errno
import fcntl
import os
from pathlib import Path
import pty
import re
import select
import signal
import struct
import sys
import tempfile
import termios
import time

from helper_job_control_edges import launch_background, run_edges


def process_state(pid):
    """OS process state, including T (stopped), Z (zombie), or None after reaping."""
    if sys.platform == "darwin":
        # proc_bsdinfo begins with flags, status, exit status and PID. libproc also
        # works when the Mac runner's sandbox does not permit launching /bin/ps.
        lib = ctypes.CDLL("/usr/lib/libproc.dylib", use_errno=True)
        info = ctypes.create_string_buffer(4096)
        length = lib.proc_pidinfo(pid, 3, 0, info, len(info))  # PROC_PIDTBSDINFO
        if length == 0:
            if ctypes.get_errno() in (errno.ESRCH, errno.ENOENT):
                # Darwin libproc omits zombies. A PID is still reserved (and
                # signal 0 succeeds) until waitpid actually collects the child.
                try:
                    os.kill(pid, 0)
                except ProcessLookupError:
                    return None
                return "Z"
            raise OSError(ctypes.get_errno(), f"proc_pidinfo({pid})")
        _, status, _, observed = (ctypes.c_uint32 * 4).from_buffer(info)
        assert observed == pid, (pid, observed)
        return {1: "I", 2: "R", 3: "S", 4: "T", 5: "Z"}.get(status, "?")
    try:
        # The comm field can contain spaces and parentheses.
        return Path(f"/proc/{pid}/stat").read_text().rsplit(")", 1)[1].split()[0]
    except FileNotFoundError:
        return None


def session_processes(sid):
    """Find live fixture processes even when the leader of their group has exited."""
    if sys.platform == "darwin":
        lib = ctypes.CDLL("/usr/lib/libproc.dylib")
        capacity = lib.proc_listallpids(None, 0) + 128
        pids = (ctypes.c_int * capacity)()
        count = lib.proc_listallpids(pids, ctypes.sizeof(pids))
        candidates = pids[:count]
    else:
        candidates = (int(name) for name in os.listdir("/proc") if name.isdecimal())
    processes = {}
    for pid in candidates:
        try:
            if pid > 0 and os.getsid(pid) == sid:
                processes[pid] = os.getpgid(pid)
        except (ProcessLookupError, PermissionError):
            pass
    return processes


class Session:
    process_state = staticmethod(process_state)

    def __init__(self, binary, cwd, timeout, reference_sh=False):
        self.cwd = cwd
        self.reference_sh = reference_sh
        self.timeout = timeout
        self.groups = set()
        self.returncode = None
        (cwd / "py").symlink_to(sys.executable)
        (cwd / "probe.py").symlink_to(Path(__file__).resolve().with_name("helper_job_control_probe.py"))
        self.pid, self.master = pty.fork()
        if self.pid == 0:
            try:
                os.chdir(cwd)
                fcntl.ioctl(0, termios.TIOCSWINSZ, struct.pack("HHHH", 24, 240, 0, 0))
                attrs = termios.tcgetattr(0)
                attrs[3] |= termios.ECHO | termios.ICANON | termios.ISIG
                termios.tcsetattr(0, termios.TCSANOW, attrs)
                os.environ.update(LC_ALL="C", HOME=str(cwd),
                                  PATH=os.defpath + os.pathsep + os.environ.get("PATH", ""))
                if reference_sh:
                    os.environ.update(PS1=f"[{cwd} s3]$ ", ENV="/dev/null")
                    os.execv("/bin/sh", ["sh", "-i"])
                os.execv(binary, [str(binary)])
            finally:
                os._exit(127)
        self.shell_pgid = self.pid  # forkpty made the child leader of its own session.

    def start(self):
        self.prompt()
        assert os.getsid(self.pid) == self.pid
        assert os.getpgid(self.pid) == self.fg_group() == self.shell_pgid
        assert termios.tcgetattr(self.master)[3] & termios.ISIG

    @staticmethod
    def executable(pid):
        if sys.platform == "darwin":
            lib = ctypes.CDLL("/usr/lib/libproc.dylib", use_errno=True)
            path = ctypes.create_string_buffer(4096)
            if lib.proc_pidpath(pid, path, len(path)) <= 0:
                raise OSError(ctypes.get_errno(), f"proc_pidpath({pid})")
            return Path(os.fsdecode(path.value)).resolve()
        return Path(f"/proc/{pid}/exe").resolve(strict=True)

    def register(self, pgid):
        assert pgid > 1 and pgid != os.getpgrp(), pgid
        self.groups.add(pgid)

    def fg_group(self):
        return os.tcgetpgrp(self.master)

    def until(self, predicate, label):
        deadline = time.monotonic() + self.timeout
        while not predicate():
            if time.monotonic() >= deadline:
                raise AssertionError(f"timeout waiting for {label}")
            time.sleep(0.01)

    def send(self, data):
        assert os.write(self.master, data) == len(data)

    def line(self, command):
        self.send(command.encode() + b"\n")

    def prompt(self):
        prompt = f"[{self.cwd} s3]$ ".encode()
        data = bytearray()
        deadline = time.monotonic() + self.timeout
        while not data.endswith(prompt):
            remaining = deadline - time.monotonic()
            if remaining <= 0 or not select.select([self.master], [], [], remaining)[0]:
                raise AssertionError(f"no prompt after {bytes(data[-1500:])!r}")
            chunk = os.read(self.master, 8192)
            if not chunk:
                raise AssertionError(f"shell exited after {data!r}")
            data.extend(chunk)
        return bytes(data[:-len(prompt)]).replace(b"\r\n", b"\n")

    def job(self, command):
        self.line(command)
        return self.prompt()

    def wait_exit(self):
        def finished():
            if self.returncode is not None:
                return True
            pid, status = os.waitpid(self.pid, os.WNOHANG)
            if pid:
                self.returncode = os.waitstatus_to_exitcode(status)
                return True
            # A tty close can drain pending output. Keep reading the echoed exit
            # line until the slave closes, just as a real terminal emulator does.
            if self.master >= 0 and select.select([self.master], [], [], 0)[0]:
                try:
                    os.read(self.master, 8192)
                except OSError as error:
                    if error.errno != errno.EIO:
                        raise
            return False
        self.until(finished, "original shell exit")
        return self.returncode

    def finish(self):
        if self.returncode is None:
            # Let the shell reap its own jobs. The native comparison's last cat may
            # have returned nonzero, so request an explicit success status there.
            self.line("exit 0" if self.reference_sh else "exit")
            assert self.wait_exit() == 0

    def cleanup(self):
        try:
            # On timeout freeze the shell before collecting groups so it cannot
            # start another pipeline during cleanup.
            if self.returncode is None:
                try:
                    os.kill(self.pid, signal.SIGSTOP)
                except ProcessLookupError:
                    pass
            processes = session_processes(self.pid)
            groups = set(processes.values())
            for group in self.groups:
                try:
                    if os.getsid(group) == self.pid:
                        groups.add(group)
                except ProcessLookupError:
                    pass
            assert os.getpgrp() not in groups
            for group in groups:
                try:
                    os.killpg(group, signal.SIGKILL)
                except ProcessLookupError:
                    continue
                except PermissionError:
                    # Darwin may reject a group signal during exit. Retry using
                    # positive PIDs only for members still in this fixture's session.
                    for pid, member_group in session_processes(self.pid).items():
                        if member_group == group:
                            try:
                                os.kill(pid, signal.SIGKILL)
                            except ProcessLookupError:
                                pass
            if self.returncode is None:
                # This PID remains ours until waitpid reaps it, even if libproc
                # omitted it from the session snapshot during shutdown.
                try:
                    os.kill(self.pid, signal.SIGKILL)
                except ProcessLookupError:
                    pass
        finally:
            os.close(self.master)
            self.master = -1
            self.wait_exit()


def members(t, *names):
    result = []
    for name in names:
        path = t.cwd / (name + ".pid")
        t.until(path.exists, name + " readiness")
        pid, parent, group = map(int, path.read_text().split())
        assert parent == t.pid, (name, pid, parent, t.pid)
        t.register(group)
        result.append((pid, group))
    return result


def listing(t):
    text = t.job("jobs")
    return [(int(i), state.decode()) for i, state in
            re.findall(rb"(?m)^\[(\d+)\]\s+(Stopped|Running)\b", text)]


def foreground(session):
    with session("foreground") as t:
        t.line("./py probe.py send left | ./py probe.py receive right")
        (left, group), (right, other_group) = members(t, "left", "right")
        assert os.getpgid(left) == os.getpgid(right) == group == other_group == t.fg_group()
        assert group != t.shell_pgid
        print(f"shell PID/PGID {t.pid}/{t.shell_pgid}; foreground {left} | {right} "
              f"both PGID {group}; tty foreground {t.fg_group()}")
        attrs = termios.tcgetattr(t.master)
        assert attrs[3] & termios.ISIG
        t.send(attrs[6][termios.VSUSP])
        t.prompt()
        assert [process_state(pid) for pid in (left, right)] == ["T", "T"]
        assert t.fg_group() == t.shell_pgid
        rows = listing(t)
        assert len(rows) == 1 and rows[0][1] == "Stopped", rows
        job_id = rows[0][0]
        print(f"Ctrl-Z -> both T, tty {t.fg_group()}; jobs -> [{job_id}] Stopped")
        t.job(f"bg %{job_id}")
        (t.cwd / "send-now").touch()
        t.until((t.cwd / "delivered").exists, "record copied by resumed pipeline")
        assert (t.cwd / "delivered").read_bytes() == b"pipeline resumed\n"
        assert t.fg_group() == t.shell_pgid
        assert listing(t) == [(job_id, "Running")]
        assert t.job("echo ready").splitlines().count(b"ready") == 1
        print(f"bg %{job_id} -> copied pipeline record; tty {t.fg_group()}; echo ready -> ready")
        t.line(f"fg %{job_id}")
        t.until(lambda: t.fg_group() == group, "fg terminal handoff")
        t.send(attrs[6][termios.VINTR])
        t.prompt()
        assert all(process_state(pid) is None for pid in (left, right)), "pipeline not fully reaped"
        assert t.fg_group() == os.getpgid(t.pid) == t.shell_pgid
        assert listing(t) == []
        assert t.job("echo alive").splitlines().count(b"alive") == 1
        print(f"fg %{job_id} -> tty {group}; Ctrl-C -> both reaped; tty {t.fg_group()}; "
              f"original shell {t.pid}: echo alive -> alive")
        unknown = t.job("fg %999999")
        assert re.search(rb"(?i)(unknown|no such|not found|does not exist|no .*job)", unknown), unknown
        assert t.fg_group() == t.shell_pgid


def one_resume_per_fg(session):
    with session("repeat-stop") as t:
        t.job("./py probe.py stop-twice twice")
        ((pid, pgid),) = members(t, "twice")
        rows = listing(t)
        assert len(rows) == 1 and rows[0][1] == "Stopped", rows
        assert t.process_state(pid) == "T" and t.fg_group() == t.shell_pgid
        job_id = rows[0][0]
        t.line(f"fg %{job_id}")
        record = t.cwd / "twice.foreground"
        t.until(record.exists, "helper resumed in foreground")
        assert tuple(map(int, record.read_text().split())) == (pid, pgid, pgid)
        assert t.fg_group() == pgid
        # The helper raises SIGTTIN only after both sides observed the handoff.
        (t.cwd / "release-twice").touch()
        first_fg = t.prompt()
        assert b"DONE" not in first_fg.splitlines(), first_fg
        assert t.process_state(pid) == "T" and t.fg_group() == t.shell_pgid
        assert listing(t) == [(job_id, "Stopped")]
        second_fg = t.job(f"fg %{job_id}")
        assert second_fg.splitlines().count(b"DONE") == 1, second_fg
        assert t.process_state(pid) is None and t.fg_group() == t.shell_pgid
        assert listing(t) == []
        print(f"fg %{job_id} handed tty to {pgid}; helper {pid} stopped again; "
              "only the second fg printed DONE")


def last_stage_exits(session):
    with session("early-exit") as t:
        job_id, pgid = launch_background(t, "./py probe.py gate first | ./py probe.py finish final")
        (first, group), (final, final_group) = members(t, "first", "final")
        assert group == final_group == pgid
        # No input between recording the last stage's PID and seeing its disappearance.
        # This distinguishes idle reaping from a shell that only collects on the next line.
        t.until(lambda: process_state(final) is None, "last stage reaped at idle prompt")
        assert listing(t) == [(job_id, "Running")]
        other_id, other_group = launch_background(t, "./py probe.py stopped other")
        ((other, observed),) = members(t, "other")
        assert other_group == observed and other_group != group and other_id != job_id
        t.until(lambda: process_state(other) == "T", "companion job stopped")
        before_fg = listing(t)
        assert set(before_fg) == {(job_id, "Running"), (other_id, "Stopped")}, before_fg
        t.line(f"fg %{job_id}; echo returned > after-fg")
        t.until((t.cwd / "handed-to-first").exists, "surviving stage saw foreground tty")
        assert t.fg_group() == group and not (t.cwd / "after-fg").exists()
        assert process_state(other) == "T", "fg also resumed the unrelated job"
        (t.cwd / "release-first").touch()
        t.prompt()
        assert (t.cwd / "after-fg").read_bytes() == b"returned\n"
        assert process_state(first) is None and process_state(other) == "T"
        assert t.fg_group() == t.shell_pgid and listing(t) == [(other_id, "Stopped")]
        print(f"last stage {final} reaped while idle; fg %{job_id} waited for {first}; "
              f"job %{other_id} stayed stopped")
        newest_id, newest_group = launch_background(t, "./py probe.py stopped newest")
        ((newest, observed),) = members(t, "newest")
        assert newest_id > other_id and observed == newest_group
        t.until(lambda: process_state(newest) == "T", "newest background job stopped")
        t.job("bg")
        t.until((t.cwd / "newest.continued").exists, "default bg resumed newest stopped job")
        assert t.fg_group() == t.shell_pgid and process_state(other) == "T"
        assert set(listing(t)) == {(other_id, "Stopped"), (newest_id, "Running")}
        t.line("fg")
        t.until(lambda: t.fg_group() == newest_group, "default fg selected newest active job")
        assert process_state(other) == "T"
        (t.cwd / "release-newest").touch()
        t.prompt()
        assert process_state(newest) is None and listing(t) == [(other_id, "Stopped")]


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("binary", type=Path)
    parser.add_argument("--timeout", type=float, default=8)
    options = parser.parse_args()
    binary = options.binary.resolve(strict=True)
    with tempfile.TemporaryDirectory(prefix="s3-jobs-pty-") as tmp:
        @contextmanager
        def session(name, reference_sh=False):
            cwd = Path(tmp).resolve() / name
            cwd.mkdir()
            tty = Session(binary, cwd, options.timeout, reference_sh=reference_sh)
            try:
                tty.start()
                yield tty
                tty.finish()
            finally:
                tty.cleanup()
        foreground(session)
        last_stage_exits(session)
        one_resume_per_fg(session)
        run_edges(session)
    print("PASS: 8 controlling-PTY scenarios")


if __name__ == "__main__":
    main()
