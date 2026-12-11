"""Black-box subshell checks: python3 tests/test_06_subshells.py ./s3.

Uses the earlier suite's PTY reader and bounded process-group cleanup. The two
lecturer examples use a writable temporary log directory instead of /var/log.
"""

import argparse
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile
import time

from test_04_pipes import Suite as PipelineSuite, check, cleanup, equal


LOG = (b"zulu\necho\nalpha\ndelta\nbravo\nalpha\nkilo\nindia\ngolf\n"
       b"foxtrot\njuliet\nhotel\ncharlie\nbravo\nmike\nlima\nzulu\n")
SORTED_LOG = b"".join(sorted(LOG.splitlines(keepends=True)))
HEAD_LOG = b"".join(sorted(LOG.splitlines(keepends=True))[:10])


class Suite(PipelineSuite):
    def run_mode(self, argv, directory, data, status=0, close_stdin=False):
        def close_input():
            os.close(0)

        process = subprocess.Popen(argv, cwd=directory, env=self.env,
                                   stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                                   stderr=subprocess.PIPE, start_new_session=True,
                                   preexec_fn=close_input if close_stdin else None)
        try:
            try:
                output, errors = process.communicate(data, timeout=self.timeout)
            except subprocess.TimeoutExpired as exc:
                raise AssertionError(f"subshell session exceeded {self.timeout}s") from exc
            equal(process.returncode, status, "command-mode shell exit")
            return output, errors
        finally:
            cleanup(process)

    def native_date(self, second):
        # Obtain the native formatter, including its default spacing and TZ name.
        command = ["date", "-r", str(second)] if sys.platform == "darwin" else ["date", "-d", "@" + str(second)]
        return subprocess.check_output(command, env=self.env, timeout=2).decode().strip()

    def lecturer_examples(self):
        directory = self.fixture("lecturer-subshells")
        logs = directory / "writable-log"
        logs.mkdir()
        (logs / "syslog").write_bytes(LOG)
        first = (f'echo "Start processing..." ; (cd {logs} ; cat syslog | sort > sorted_syslog.txt) ; '
                 'echo "Finished writing sorted log." ; date')
        second = f"(cd {logs} ; cat syslog) | sort | head"
        with self.terminal(directory) as (terminal, _):
            before = time.time()
            messages, prompt = terminal.command(first)
            after = time.time()
            equal(messages[:2], ["Start processing...", "Finished writing sorted log."],
                  "lecturer echo ordering")
            equal(len(messages), 3, "one native date after the completion message")
            dates = {self.native_date(stamp) for stamp in range(int(before)-1, int(after)+2)}
            check(messages[2] in dates, "date must be native output within the execution window")
            equal((logs / "sorted_syslog.txt").read_bytes(), SORTED_LOG,
                  "full sorted file keeps all seventeen records and duplicates")
            equal(prompt, f"[{directory} s3]$ ", "parent cwd after lecturer group")
            equal(terminal.command("/bin/pwd"), ([str(directory)], prompt), "actual parent cwd")
            output, next_prompt = terminal.command(second)
            equal(("\n".join(output) + "\n").encode(), HEAD_LOG,
                  "outside pipeline gets exactly the first ten sorted records")
            equal(next_prompt, prompt, "parent cwd after group used as pipeline stage")
            equal((logs / "syslog").read_bytes(), LOG, "unsorted source is unchanged")
            equal(terminal.exit(), 0, "lecturer session exit")

    def isolated_history_and_exit(self):
        directory = self.fixture("history")
        a = directory / "A"
        b = a / "B"
        b.mkdir(parents=True)
        with self.terminal(directory) as (terminal, _):
            messages, prompt = terminal.command(
                "cd A; cd B; (cd -; /bin/pwd; exit; echo unreachable); /bin/pwd; cd -; /bin/pwd")
            # This reference's cd - need not echo its destination. If it does,
            # each optional echo must still be the correct destination.
            check(messages in ([str(a), str(b), str(a)],
                               [str(a), str(a), str(b), str(a)],
                               [str(a), str(b), str(a), str(a)],
                               [str(a), str(a), str(b), str(a), str(a)]),
                  "child history/exit must not change the parent's history: " + repr(messages))
            equal(prompt, f"[{a} s3]$ ", "parent prompt after history sequence")
            equal(terminal.command("/bin/pwd"), ([str(a)], prompt), "parent really returned to A")
            equal(terminal.exit(), 0, "history session exit")

    def payload_and_early_consumer(self):
        directory = self.fixture("subshell-streams")
        size = 3 * 1024 * 1024 + 7
        pattern = b"payload beyond a pipe buffer: 0123456789\n"
        data = (pattern * ((size + len(pattern)-1) // len(pattern)))[:size]
        (directory / "payload").write_bytes(data)
        with self.terminal(directory) as (terminal, _):
            counts, _ = terminal.command("cat payload | (cat) | wc -c")
            equal([line.strip() for line in counts], [str(size)], "large grouped stage byte count")
            equal(terminal.command("cat payload | (cat) | cat > copied.bin; echo after-copy")[0],
                  ["after-copy"], "large grouped stage returns to batch")
            check((directory / "copied.bin").read_bytes() == data,
                  "group stdin/stdout transfer must preserve all 3 MiB+7 bytes")
            equal(terminal.command("yes | (cat) | head -n 1; echo after")[0],
                  ["y", "after"], "early consumer closes the grouped pipeline and recovers")
            equal(terminal.exit(), 0, "streaming session exit")

    def binary_command_mode(self):
        directory = self.fixture("command-mode")
        data = bytes(range(256)) * 4096 + b"final bytes without newline"
        output, errors = self.run_mode([str(self.binary), "-c", "cat"], directory, data)
        check(output == data,
              f"-c cat must copy raw stdin without prompts: lengths {len(output)}/{len(data)}, prefix {output[:80]!r}")
        equal(errors, b"", "binary command-mode diagnostics")

    def group_status_and_streams(self):
        directory = self.fixture("group-status")

        def run(command, status=0, close_stdin=False):
            return self.run_mode([str(self.binary), "-c", command], directory, b"", status, close_stdin)

        equal(run("(false);", status=1), (b"", b""), "return final group status")
        equal(run("echo ok | cat | cat | (cat)", close_stdin=True), (b"ok\n", b""),
              "a pipeline can replace a closed stdin without replacing directory history")
        equal(run('(echo written) > "saved(1)"; (cat) < "saved(1)"'), (b"written\n", b""),
              "file redirection on a group")
        equal(run("((echo nested))"), (b"nested\n", b""), "execute nested groups")

    def relative_executable_after_cd(self):
        directory = self.fixture("relative-launch")
        launch, away = directory / "launch", directory / "away"
        launch.mkdir()
        away.mkdir()
        shutil.copy2(self.binary, launch / "s3")
        # Keep the literal slash: Path("./s3") stringifies as "s3" (a PATH search).
        relative = Suite("./s3", self.root, self.timeout)
        with relative.terminal(launch) as (terminal, _):
            messages, prompt = terminal.command("cd ../away; (/bin/pwd); /bin/pwd; echo relative-after")
            equal(messages, [str(away), str(away), "relative-after"],
                  "relative executable must remain usable for a group after cd")
            equal(prompt, f"[{away} s3]$ ", "relative-launch parent cwd")
            equal(terminal.exit(), 0, "relative-launch exit")

    def siblings_and_quoted_filename(self):
        directory = self.fixture("siblings")
        left, right = directory / "left", directory / "right"
        left.mkdir()
        right.mkdir()
        source = "report(1).txt"
        copied = "copy (literal);one|two.txt"
        (directory / source).write_bytes(b"quoted filename payload\n")
        with self.terminal(directory) as (terminal, _):
            messages, prompt = terminal.command(
                "(cd left; /bin/pwd); (cd right; /bin/pwd); /bin/pwd")
            equal(messages, [str(left), str(right), str(directory)], "sibling cwd isolation and order")
            equal(prompt, f"[{directory} s3]$ ", "siblings leave parent cwd unchanged")
            command = f'(cat "{source}" > "{copied}"); (cat "{copied}"); echo siblings-after'
            equal(terminal.command(command)[0], ["quoted filename payload", "siblings-after"],
                  "quoted parentheses/separators in filenames are literal")
            equal((directory / copied).read_bytes(), (directory / source).read_bytes(), "quoted-file bytes")
            equal(terminal.exit(), 0, "sibling session exit")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("binary", type=Path)
    parser.add_argument("--timeout", type=float, default=6.0)
    args = parser.parse_args()
    binary = args.binary.resolve()
    if not binary.is_file() or not os.access(binary, os.X_OK):
        parser.error(f"not executable: {binary}")
    if args.timeout <= 0:
        parser.error("--timeout must be positive")
    if any(shutil.which(name, path=os.defpath) is None
           for name in ("cat", "sort", "head", "yes", "echo", "pwd", "date", "wc", "false")):
        parser.error("required system utilities unavailable")
    failed = []
    with tempfile.TemporaryDirectory(prefix="s3-subshell-tests-", dir="/tmp") as fixture:
        root = Path(fixture).resolve()
        (root / "home").mkdir()
        suite = Suite(binary, root, args.timeout)
        cases = [suite.lecturer_examples, suite.isolated_history_and_exit,
                 suite.payload_and_early_consumer, suite.binary_command_mode, suite.group_status_and_streams,
                 suite.relative_executable_after_cd, suite.siblings_and_quoted_filename]
        for case in cases:
            try:
                case()
                print("PASS", case.__name__)
            except (AssertionError, OSError, ValueError, subprocess.SubprocessError) as exc:
                failed.append(case.__name__)
                print("FAIL", case.__name__, "-", exc)
    print(f"{len(cases)-len(failed)}/{len(cases)} subshell groups passed.")
    return bool(failed)


if __name__ == "__main__":
    raise SystemExit(main())
