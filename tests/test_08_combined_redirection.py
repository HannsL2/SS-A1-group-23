"""Black-box combined redirection checks. Optionally compare the lecturer example with Task 7."""

import argparse
import os
from pathlib import Path
import stat
import subprocess
import tempfile

from test_04_pipes import check, equal
from test_06_subshells import Suite
from test_08_job_control_terminal import Session


UNSORTED = b"pear\nApple\nbanana\nApple\nZebra\n"
SORTED = b"Apple\nApple\nZebra\nbanana\npear\n"
REVERSE_SORTED = b"pear\nbanana\nZebra\nApple\nApple\n"
SENTINEL = b"previous contents are deliberately longer than the sorted file\n"
LECTURER = "sort < unsorted.txt > sorted.txt"


class RedirectionSuite(Suite):
    def command(self, root, text, data=b"", status=0):
        return self.run_mode([str(self.binary), "-c", text], root, data, status)

    def lecturer_example(self, root, baseline):
        (root / "unsorted.txt").write_bytes(UNSORTED)
        output = root / "sorted.txt"
        if baseline:
            output.write_bytes(SENTINEL)
            streams = self.run_mode([str(baseline), "-c", LECTURER], root, b"")
            equal(streams, (SORTED, b""), "Task 7 wrote the sorted bytes to stdout")
            equal(output.read_bytes(), SENTINEL, "Task 7 left the output file untouched")

        for command in (LECTURER, "sort > sorted.txt < unsorted.txt"):
            output.write_bytes(SENTINEL)
            equal(self.command(root, command), (b"", b""), command)
            equal(output.read_bytes(), SORTED, "truncating output in either order")
        for command in ("sort < unsorted.txt >> sorted.txt", "sort >> sorted.txt < unsorted.txt"):
            output.write_bytes(b"prefix\n")
            equal(self.command(root, command), (b"", b""), command)
            equal(output.read_bytes(), b"prefix\n" + SORTED, "appending in either order")

    def words_and_quotes(self, root):
        (root / "in > file").write_bytes(UNSORTED)
        command = 'sort < "in > file" -r > "out < file"'
        equal(self.command(root, command), (b"", b""), command)
        equal((root / "out < file").read_bytes(), REVERSE_SORTED, "option after input filename")
        equal(self.command(root, "echo one > saved two"), (b"", b""), "redirected echo")
        equal((root / "saved").read_bytes(), b"one two\n", "argument order after removing redirects")
        equal(self.command(root, 'echo ">"'), (b">\n", b""), "quoted standalone operator")

    def adjacent_redirections(self, root):
        command = "printf x>out; printf y>>out; cat<out"
        equal(self.command(root, command), (b"xy", b""), command)
        equal((root / "out").read_bytes(), b"xy", "adjacent truncate, append and input")
        command = 'echo "a>b" \'c<d\'>>"log>file"; cat<"log>file"'
        equal(self.command(root, command), (b"a>b c<d\n", b""), command)

    def numbered_redirections(self, root):
        errors = root / "errors"
        errors.write_bytes(b"KEEP")
        for command in ("echo hello 2>errors", "echo hello 12>>errors", "touch ran 3<errors",
                        "echo side>other | cat 2>errors"):
            stdout, stderr = self.command(root, command, status=2)
            equal(stdout, b"", command)
            check(b"syntax error" in stderr.lower(), f"{command}: expected syntax error, got {stderr!r}")
            equal(errors.read_bytes(), b"KEEP", command)
            check(not (root / "ran").exists(), "invalid redirection executed touch")
            check(not (root / "other").exists(), "invalid pipeline truncated its first stage's output")

        command = "echo 2 >2; echo '2'>>2; echo x2>>2; cat<2"
        equal(self.command(root, command), (b"2\n2\nx2\n", b""), command)

    def output_permissions(self, root):
        # A controlling terminal exercises the interactive builtin's separate open path.
        old_mask = os.umask(0o002)
        try:
            terminal = Session(self.binary, root, self.timeout)
        finally:
            os.umask(old_mask)
        try:
            terminal.start()
            for program, name in (("printf x", "external"), ("cd .", "builtin")):
                for operator, suffix in ((">", "truncate"), (">>", "append")):
                    path = root / f"{name}-{suffix}"
                    command = f"{program} {operator} {path.name}"
                    terminal.job(command)
                    equal(stat.S_IMODE(path.stat().st_mode), 0o664, f"{command} creates with umask 002")
                    path.chmod(0o640)
                    terminal.job(command)
                    equal(stat.S_IMODE(path.stat().st_mode), 0o640, f"{command} preserves existing mode")
            terminal.finish()
        finally:
            terminal.cleanup()

    def failures_and_order(self, root):
        saved = root / "saved"
        cases = [
            ("sort > saved <", 2, b"KEEP\n"),
            ("touch ran>saved>>other", 2, b"KEEP\n"),
            ("touch ran>>>saved", 2, b"KEEP\n"),
            ("touch ran < missing > saved", 1, b"KEEP\n"),
            ("touch ran > saved < missing", 1, b""),
            ("touch ran > saved >> other", 2, b"KEEP\n"),
            ("touch ran > saved < missing < other", 2, b"KEEP\n"),
            ("((touch ran >)) > saved", 2, b"KEEP\n"),
            ("echo bad > saved | (touch ran <)", 2, b"KEEP\n"),
        ]
        for command, status, expected in cases:
            saved.write_bytes(b"KEEP\n")
            for name in ("ran", "missing", "other"):
                check(not (root / name).exists(), f"unexpected existing fixture: {name}")
            stdout, stderr = self.command(root, command, status=status)
            equal(stdout, b"", command)
            if status == 2:
                check(any(word in stderr.lower() for word in (b"syntax", b"redirection", b"redirect")),
                      f"{command}: expected a syntax diagnostic, got {stderr!r}")
            else:
                check(b"no such file" in stderr.lower(), f"{command}: expected a missing-file diagnostic")
            equal(saved.read_bytes(), expected, command)
            check(not (root / "ran").exists(), f"{command}: touch ran")
            check(not (root / "other").exists(), f"{command}: created other")

        saved.write_bytes(b"KEEP\n")
        stdout, stderr = self.command(root, "touch ran < missing > saved; echo after")
        equal(stdout, b"after\n", "next batch item runs after open failure")
        check(b"no such file" in stderr.lower(), "missing input diagnostic in batch")
        equal(saved.read_bytes(), b"KEEP\n", "batch recovery kept saved")
        check(not (root / "ran").exists(), "failed batch item executed touch")

    def parent_builtins(self, root):
        work = root / "work"
        work.mkdir()
        (root / "input").write_bytes(b"redirected input\n")
        original = b"shell stdin\x00without final newline"
        command = "cd work < input > log; /bin/pwd; cat"
        equal(self.command(root, command, data=original), (os.fsencode(work) + b"\n" + original, b""),
              "parent cd persists and following commands inherit original stdin and stdout")
        equal((root / "log").read_bytes(), b"", "log opened before changing directory")
        check(not (work / "log").exists(), "log appeared after changing directory")

        stdout, stderr = self.command(root, "exit < missing; echo survived")
        equal(stdout, b"survived\n", "redirection failure prevents exit")
        check(b"no such file" in stderr.lower(), "failed exit redirection diagnostic")

    def pipes_and_groups(self, root):
        payload = bytes(range(256)) * 16384 + b"\x00end\xff"
        (root / "payload").write_bytes(payload)
        stdout, stderr = self.command(root, "((cat)) < payload > captured | wc -c; echo after")
        equal(stderr, b"", "group pipeline stderr")
        # BSD wc may pad its count on the left.
        equal(stdout.lstrip(b" \t"), b"0\nafter\n", "downstream EOF and completed batch")
        check((root / "captured").read_bytes() == payload, f"group must copy all {len(payload)} bytes")

        command = "echo ignored | sort > stage < unsorted | cat; echo returned"
        (root / "unsorted").write_bytes(UNSORTED)
        equal(self.command(root, command), (b"returned\n", b""), "both pipes overridden in middle stage")
        equal((root / "stage").read_bytes(), SORTED, "middle stage used file input and output")

    def interactive(self, root):
        (root / "input").write_bytes(UNSORTED)
        with self.terminal(root) as (terminal, _):
            prompt = f"[{root} s3]$ "
            equal(terminal.command("sort < input > output"), ([], prompt), "interactive redirection")
            equal(terminal.command("cat output"), (SORTED.decode().splitlines(), prompt), "next prompt and bytes")
            equal(terminal.exit(), 0, "interactive session exit")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("binary", type=Path)
    parser.add_argument("--baseline", type=Path, help="Task 7 binary for the before-and-after example")
    parser.add_argument("--timeout", type=float, default=6.0)
    args = parser.parse_args()
    binary = args.binary.resolve()
    baseline = args.baseline.resolve() if args.baseline else None
    for path in (binary, baseline):
        if path is not None and not (path.is_file() and os.access(path, os.X_OK)):
            parser.error(f"not executable: {path}")
    if args.timeout <= 0:
        parser.error("--timeout must be positive")

    with tempfile.TemporaryDirectory(prefix="s3-redirection-") as temporary:
        root = Path(temporary).resolve()
        (root / "home").mkdir()
        suite = RedirectionSuite(binary, root, args.timeout)
        cases = [(suite.lecturer_example, (baseline,)), (suite.words_and_quotes, ()),
                 (suite.adjacent_redirections, ()), (suite.numbered_redirections, ()),
                 (suite.output_permissions, ()),
                 (suite.failures_and_order, ()), (suite.parent_builtins, ()),
                 (suite.pipes_and_groups, ()), (suite.interactive, ())]
        failures = 0
        for case, arguments in cases:
            directory = root / case.__name__
            directory.mkdir()
            try:
                case(directory, *arguments)
                print("PASS", case.__name__)
            except (AssertionError, OSError, subprocess.SubprocessError) as error:
                print("FAIL", case.__name__, "-", error)
                failures += 1
        print(f"{len(cases) - failures}/{len(cases)} combined redirection groups passed.")
        return bool(failures)


if __name__ == "__main__":
    raise SystemExit(main())
