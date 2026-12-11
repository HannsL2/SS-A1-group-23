"""Physical line boundaries through pipes, a noncanonical PTY and s3 -c."""
import argparse
import array
from contextlib import contextmanager
import fcntl
import os
from pathlib import Path
import pty
import select
import signal
import subprocess
import tempfile
import termios
import time
import unittest

LIMIT = 1023
TIMEOUT = 8
DIAGNOSTIC = b"s3: command exceeds input limit\n"
ENV = dict(os.environ, LC_ALL="C", PATH=os.defpath)


def line_of_size(size):
    # Both the prefix and the tail expose accidental chunk execution without
    # relying on a missing executable or the timing of prompt output.
    first = b"echo FIRST >> ran".ljust(LIMIT)
    if size <= LIMIT:
        return first[:size]
    tail = b"echo TAIL >> ran" if size >= 2 * LIMIT else b" "
    return first + tail.ljust(size - LIMIT)


@contextmanager
def shell_input(kind):
    if kind == "pipe":
        reader, writer = os.pipe()
    else:
        writer, reader = pty.openpty()
        attrs = termios.tcgetattr(reader)
        attrs[3] &= ~(termios.ICANON | termios.ECHO)
        attrs[6][termios.VMIN] = 1
        attrs[6][termios.VTIME] = 0
        termios.tcsetattr(reader, termios.TCSANOW, attrs)
    # EOF tests close writer explicitly. The file object makes cleanup idempotent.
    with os.fdopen(reader, "rb", buffering=0) as incoming, os.fdopen(writer, "wb", buffering=0) as outgoing:
        yield incoming, outgoing


def await_consumption(reader):
    # Establish that the bytes sent without newline are no longer queued in
    # the kernel before checking that s3 has not dispatched the command.
    count = array.array("i", [0])
    limit = time.monotonic() + TIMEOUT
    while time.monotonic() < limit:
        fcntl.ioctl(reader, termios.FIONREAD, count, True)
        if count[0] == 0:
            return
        time.sleep(0.01)
    raise AssertionError("s3 did not consume the supplied bytes")


def send(writer, data):
    os.set_blocking(writer.fileno(), False)
    limit = time.monotonic() + TIMEOUT
    while data:
        remaining = limit - time.monotonic()
        if remaining <= 0 or not select.select([], [writer], [], remaining)[1]:
            raise AssertionError("timed out writing fixture input")
        try:
            written = os.write(writer.fileno(), data)
        except BlockingIOError:
            continue
        data = data[written:]


class InputTests(unittest.TestCase):
    def setUp(self):
        self.tempdir = tempfile.TemporaryDirectory()
        self.addCleanup(self.tempdir.cleanup)
        self.cwd = Path(self.tempdir.name).resolve()
        self.ran = self.cwd / "ran"
        self.prompt = f"[{self.cwd} s3]$ ".encode()

    def marker(self):
        return self.ran.read_bytes() if self.ran.exists() else b""

    @contextmanager
    def start(self, reader):
        # Only stdin uses the PTY. A separate session and captured pipes let
        # us test real terminal input while retaining exact stdout and stderr.
        proc = subprocess.Popen([BINARY], stdin=reader, stdout=subprocess.PIPE,
                                stderr=subprocess.PIPE, cwd=self.cwd, env=ENV,
                                start_new_session=True)
        try:
            # Read just the initial prompt. Leave subsequent output for communicate().
            prompt = bytearray()
            while len(prompt) < len(self.prompt):
                self.assertTrue(select.select([proc.stdout], [], [], TIMEOUT)[0], "startup prompt timed out")
                chunk = os.read(proc.stdout.fileno(), len(self.prompt) - len(prompt))
                self.assertTrue(chunk, "shell exited before startup prompt")
                prompt.extend(chunk)
            self.assertEqual(bytes(prompt), self.prompt)
            yield proc
        finally:
            if proc.poll() is None:
                os.killpg(proc.pid, signal.SIGKILL)
                proc.wait(timeout=TIMEOUT)
            proc.stdout.close()
            proc.stderr.close()

    def exercise_line(self, kind, size, at_eof):
        self.ran.unlink(missing_ok=True)
        with shell_input(kind) as (reader, writer), self.start(reader) as proc:
            send(writer, line_of_size(size))
            await_consumption(reader)
            # A correct reader is now waiting for a delimiter. An early prompt
            # or a write to the marker exposes any prematurely executed prefix.
            early_output = bool(select.select([proc.stdout], [], [], 0.20)[0])
            early_marker = self.marker()
            if at_eof:
                writer.close()
            else:
                send(writer, b"\necho RECOVERED\nexit\n")
            output, errors = proc.communicate(timeout=TIMEOUT)

        observation = (early_output, early_marker, self.marker(), output, errors, proc.returncode)
        self.assertFalse(early_output or early_marker, f"executed before delimiter: {observation!r}")
        self.assertEqual(self.marker(), b"FIRST\n" if size <= LIMIT else b"", observation)
        self.assertEqual(errors, b"" if size <= LIMIT else DIAGNOSTIC, observation)
        if at_eof:
            # A shell may already have printed the prompt for its next read.
            self.assertIn(output, (b"", self.prompt), observation)
            if size <= LIMIT:
                self.assertEqual(proc.returncode, 0, observation)
        else:
            self.assertEqual(output, self.prompt + b"RECOVERED\n" + self.prompt, observation)
            self.assertEqual(proc.returncode, 0, observation)

    def test_newline(self):
        for kind in ("pipe", "pty"):
            for size in (LIMIT, LIMIT + 1, 3 * LIMIT + 17):
                with self.subTest(transport=kind, size=size):
                    self.exercise_line(kind, size, False)

    def test_eof(self):
        for kind in ("pipe", "pty"):
            for size in (len(b"echo FIRST >> ran"), LIMIT, LIMIT + 1, 3 * LIMIT + 17):
                with self.subTest(transport=kind, size=size):
                    self.exercise_line(kind, size, True)

    def test_argument_mode_boundary(self):
        for size in (LIMIT, LIMIT + 1, 3 * LIMIT + 17):
            with self.subTest(size=size):
                self.ran.unlink(missing_ok=True)
                run = subprocess.run([BINARY, "-c", line_of_size(size)], cwd=self.cwd, env=ENV,
                                     capture_output=True, timeout=TIMEOUT)
                result = (run.returncode, run.stdout, run.stderr, self.marker())
                expected = (0, b"", b"", b"FIRST\n") if size == LIMIT else (2, b"", DIAGNOSTIC, b"")
                self.assertEqual(result, expected)

    def test_foreground_child_reads_its_input(self):
        for kind in ("pipe", "pty"):
            with self.subTest(transport=kind), shell_input(kind) as (reader, writer), self.start(reader) as proc:
                # dd's four one-byte reads leave the following shell command in stdin.
                command = b"sh -c 'dd bs=1 count=4 2>/dev/null'"
                send(writer, command + b"\nA\0B!echo RECOVERED\nexit\n")
                out, err = proc.communicate(timeout=TIMEOUT)
                self.assertEqual((out, err, proc.returncode),
                                 (b"A\0B!" + self.prompt + b"RECOVERED\n" + self.prompt, b"", 0))


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("binary", type=Path)
    BINARY = parser.parse_args().binary.resolve()
    unittest.main(argv=[__file__], verbosity=2)
