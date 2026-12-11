"""Exercise interruptible and successful parent-builtin redirections in a controlling PTY."""
import argparse
import errno
import os
from pathlib import Path
import select
import tempfile
import termios

from test_08_job_control_terminal import Session


def assert_shell_owns_terminal(t):
    assert t.pid == os.getpgid(t.pid) == t.fg_group(), "original shell lost the terminal"


def interrupt_and_wait(t):
    assert_shell_owns_terminal(t)
    # ECHO is off, so any output before the prompt comes from s3.
    assert not select.select([t.master], [], [], 0.15)[0], "command returned before Ctrl-C"
    t.send(termios.tcgetattr(t.master)[6][termios.VINTR])
    t.prompt()  # No newline and no FIFO peer can rescue a blocked shell.
    assert_shell_owns_terminal(t)


def interrupt_output(t):
    os.mkfifo(t.cwd / "fifo")
    # The marker and tty handback put the shell at the second item in this batch.
    marker = t.cwd / "entered"
    t.line("echo entered > entered; cd . > fifo")
    t.until(lambda: marker.exists() and marker.stat().st_size > 0, "start of FIFO command")
    t.until(lambda: t.fg_group() == t.pid, "shell regained tty after marker")
    interrupt_and_wait(t)
    assert t.job("echo alive") == b"alive\n"
    print(f"  unread output FIFO: original shell {t.pid} printed alive")


def interrupted_partial_setup(t):
    previous = t.cwd / "previous"
    current = t.cwd / "current"
    previous.mkdir()
    current.mkdir()
    (current / "target").mkdir()
    os.mkfifo(current / "fifo")
    saved = current / "saved"
    saved.write_bytes(b"KEEP\n")
    t.cwd = current  # Session.prompt now expects the physical current directory.
    assert t.job("cd previous; cd ../current") == b""

    t.line("cd target > saved < fifo")
    t.until(lambda: saved.stat().st_size == 0, "saved truncated before opening input FIFO")
    print("  observed saved truncated before Ctrl-C", flush=True)
    interrupt_and_wait(t)
    assert t.job("/bin/pwd") == os.fsencode(current) + b"\n"
    t.cwd = previous
    assert t.job("cd -; /bin/pwd") == os.fsencode(previous) + b"\n"

    # A foreground reader checks the original stdin and stdout with terminal echo disabled.
    t.line("/bin/cat")
    t.until(lambda: t.fg_group() != t.pid, "foreground cat received the tty")
    t.send(b"terminal-streams-restored\n")
    t.send(termios.tcgetattr(t.master)[6][termios.VEOF])
    assert t.prompt() == b"terminal-streams-restored\n"
    assert saved.read_bytes() == b""
    assert_shell_owns_terminal(t)
    print(f"  original shell {t.pid}: cwd/history and terminal streams recovered; saved stayed empty")


def successful_peer(t):
    original = t.cwd
    target = original / "target"
    target.mkdir()
    fifo = original / "fifo"
    os.mkfifo(fifo)
    saved = original / "saved"
    saved.write_bytes(b"KEEP\n")

    t.line("cd target > saved < fifo")
    t.until(lambda: saved.stat().st_size == 0, "successful test reached its first open")

    def connect_writer():
        # ENXIO means s3 has not reached its read-side open yet.
        try:
            writer = os.open(fifo, os.O_WRONLY | os.O_NONBLOCK)
        except OSError as exc:
            if exc.errno == errno.ENXIO:
                return False
            raise
        os.close(writer)
        return True

    t.until(connect_writer, "FIFO writer connected")
    t.cwd = target
    assert t.prompt() == b""
    assert t.job("/bin/pwd") == os.fsencode(target) + b"\n"
    t.cwd = original
    assert t.job("cd -; /bin/pwd") == os.fsencode(original) + b"\n"
    assert saved.read_bytes() == b""
    assert_shell_owns_terminal(t)
    print(f"  normal FIFO peer: shell {t.pid} entered target and cd - returned")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("binary", type=Path)
    parser.add_argument("--timeout", type=float, default=8)
    options = parser.parse_args()
    binary = options.binary.resolve(strict=True)
    failures = []
    for case in (interrupt_output, interrupted_partial_setup, successful_peer):
        with tempfile.TemporaryDirectory(prefix="s3-fifo-pty-") as directory:
            t = Session(binary, Path(directory).resolve(), options.timeout)
            try:
                t.start()
                settings = termios.tcgetattr(t.master)
                settings[3] &= ~termios.ECHO
                termios.tcsetattr(t.master, termios.TCSANOW, settings)
                case(t)
                t.finish()
                print("PASS", case.__name__)
            except AssertionError as exc:
                failures.append(case.__name__)
                print(f"FAIL {case.__name__}: {exc}", flush=True)
            finally:
                t.cleanup()
    if failures:
        raise SystemExit("Failed: " + ", ".join(failures))
    print("PASS: 3 parent-builtin FIFO scenarios")


if __name__ == "__main__":
    main()
