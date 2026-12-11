"""Black-box batches: python3 tests/test_05_batches.py ./s3.

Reuses Task 4's terminal/process-group harness. Requires native tac (or gtac,
exposed through an announced test-only alias) for the exact lecturer example.
"""

import argparse
import fcntl
import json
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile
import time

from test_04_pipes import Suite as PipelineSuite, check, cleanup, equal


WORDS = b"zebra\nApple\napple\nBURN\nburn\n02\n2\n"
REVERSED_C_SORT = b"zebra\nburn\napple\nBURN\nApple\n2\n02\n"
LECTURER = 'mkdir results ; cat txt/phrases.txt | sort | tac > results/rev_sort_phr.txt ; echo "Processing complete."'
GATE_HELPER = '''import fcntl, json, os, select, sys
from pathlib import Path
root = Path.cwd()
def record(name, value):
    target = root / name
    temporary = root / (name + ".tmp")
    temporary.write_text(json.dumps(value))
    temporary.replace(target)
role = sys.argv[1]
name = sys.argv[2] if role == "hold" else role
lifetime = os.open(root / (name + ".lifetime"), os.O_CREAT | os.O_RDWR, 0o600)
fcntl.flock(lifetime, fcntl.LOCK_EX)
if role == "hold":
    name, timeout = sys.argv[2], float(sys.argv[3])
    fd = os.open(root / (name + ".release"), os.O_RDWR | os.O_NONBLOCK)
    record(name + ".ready", os.getpid())
    if not select.select([fd], [], [], timeout)[0]:
        record(name + ".timeout", True)
        os._exit(2)
    os.read(fd, 1)
    os.close(fd)
    record(name + ".done", True)
elif role == "final":
    record("final.pid", os.getpid())
elif role == "following":
    witness = {name: (root / (name + ".done")).exists() for name in ("first", "middle")}
    record("following.json", witness)
    record("following.started", True)
    print("AFTER_ALL", flush=True)
os._exit(0)
'''


def wait_for(predicate, deadline, label):
    while not predicate():
        check(time.monotonic() < deadline, "timeout: " + label)
        time.sleep(0.01)


def exited(directory, name):
    # The helper never closes its lifetime FD: only os._exit releases this lock.
    # Observe readiness first, so acquiring an as-yet-unlocked file cannot pass.
    with (directory / (name + ".lifetime")).open("r+") as stream:
        try:
            fcntl.flock(stream, fcntl.LOCK_EX | fcntl.LOCK_NB)
        except BlockingIOError:
            return False
        return True


class Suite(PipelineSuite):
    def fixture(self, name):
        directory = super().fixture(name)
        (directory / "txt/phrases.txt").write_bytes(WORDS)
        return directory

    def raw(self, directory, source):
        process = subprocess.Popen([str(self.binary)], cwd=directory, env=self.env,
                                   stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                                   stderr=subprocess.PIPE, start_new_session=True)
        try:
            try:
                output, errors = process.communicate(source.encode(), timeout=self.timeout)
            except subprocess.TimeoutExpired as exc:
                raise AssertionError("batch session timed out") from exc
            equal(process.returncode, 0, "shell exit status")
            return output.replace(f"[{directory} s3]$ ".encode(), b""), errors
        finally:
            cleanup(process)

    def adjacent_and_quoted(self):
        directory = self.fixture("quoted")
        with self.terminal(directory) as (terminal, _):
            equal(terminal.command("echo first;echo second")[0], ["first", "second"], "adjacent items")
            before = set(directory.iterdir())
            equal(terminal.command('mkdir "two words;one"; echo done')[0], ["done"], "quoted batch")
            created = directory / "two words;one"
            equal(set(directory.iterdir()) - before, {created}, "only the quoted name was created")
            check(created.is_dir(), "quoted name is a directory")
            equal(terminal.command('echo "a;b|c>d<e";echo \'x;y|z>q<r\';echo "";echo end')[0],
                  ["a;b|c>d<e", "x;y|z>q<r", "", "end"], "quoted operator/empty arguments")
            equal(terminal.command("; ; echo kept;; ;")[0], ["kept"], "ignore empty batch items")
            equal(terminal.command("; ;")[0], [], "all-empty batch")
            equal(terminal.exit(), 0, "quoted session exit")

    def lecturer_twice(self):
        directory = self.fixture("lecturer")
        result = directory / "results/rev_sort_phr.txt"
        with self.terminal(directory) as (terminal, _):
            first, _ = terminal.command(LECTURER)
            equal(first, ["Processing complete."], "literal lecturer first run")
            equal(result.read_bytes(), REVERSED_C_SORT, "LC_ALL=C bytes on first run")
            result.write_bytes(b"SENTINEL: replace me, do not append\n")
            second, _ = terminal.command(LECTURER)
            equal(sum(line == "Processing complete." for line in second), 1, "second-run completion")
            check(any("results" in line and "exist" in line.lower() for line in second),
                  "second mkdir failure must be visible")
            equal(result.read_bytes(), REVERSED_C_SORT, "identical line overwrites sentinel")
            equal(terminal.exit(), 0, "lecturer session exit")

    def directory_history_and_errors(self):
        directory = self.fixture("directories")
        a = directory / "A"
        a.mkdir()
        (a / "input").write_bytes(b"pear\napple\nBanana\n")
        with self.terminal(directory) as (terminal, _):
            messages, prompt = terminal.command(
                "cd A; pwd; cat input|sort > saved; cd missing; pwd; cd -; pwd; false;echo after")
            paths = [line for line in messages if line in (str(a), str(directory))]
            check(paths in ([str(a), str(a), str(directory)],
                            [str(a), str(a), str(directory), str(directory)]),
                  "batch cwd/history order: " + repr(messages))
            equal(messages[-1], "after", "false does not cancel remaining items")
            check(any(line.startswith("cd:") for line in messages), "failed cd diagnostic")
            equal(prompt, f"[{directory} s3]$ ", "final batch prompt")
            equal((a / "saved").read_bytes(), b"Banana\napple\npear\n", "redirection after batch cd")
            check(not (directory / "saved").exists(), "output must not use old cwd")
            missing = "s3-no-such-batch-command-37a6"
            messages, _ = terminal.command(f"{missing};echo after-missing;cat txt/phrases.txt|cat > .;echo after-open")
            check(any(missing in line for line in messages), "missing executable named")
            check(messages.index("after-missing") < messages.index("after-open"),
                  "failed items preserve later batch order")
            check(any("open" in line.lower() or "directory" in line.lower() for line in messages),
                  "failed pipeline redirection diagnostic")
            equal(terminal.exit(), 0, "directory session exit")

    def exit_scope(self):
        directory = self.fixture("exit")
        output, errors = self.raw(directory, "echo before;exit;echo forbidden\necho forbidden-next-line\n")
        equal(output, b"before\n", "standalone exit stops batch and following input")
        equal(errors, b"", "standalone exit diagnostics")
        output, errors = self.raw(directory,
            "exit|cat;echo after-left-exit;echo payload|exit;echo after-right-exit;pwd\nexit\n")
        equal(output, f"after-left-exit\nafter-right-exit\n{directory}\n".encode(),
              "pipeline exit remains isolated")
        equal(errors, b"", "pipeline exit is a builtin, not a missing executable")

    def every_stage_gate(self):
        directory = self.fixture("gate")
        helper = directory / "gate.py"
        helper.write_text(GATE_HELPER)
        for name in ("first", "middle"):
            os.mkfifo(directory / (name + ".release"))
        python = '"' + sys.executable + '" ' + str(helper)
        line = (f"{python} hold first {self.timeout + 1} | "
                f"{python} hold middle {self.timeout + 1} | {python} final ; {python} following\nexit\n")
        process = subprocess.Popen([str(self.binary)], cwd=directory, env=self.env,
                                   stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                                   stderr=subprocess.PIPE, start_new_session=True)
        deadline = time.monotonic() + self.timeout
        try:
            process.stdin.write(line.encode())
            process.stdin.flush()
            for name in ("first.ready", "middle.ready", "final.pid"):
                wait_for(lambda name=name: (directory / name).exists(), deadline, name)
            wait_for(lambda: exited(directory, "final"), deadline, "final stage actually exits")

            def not_following(label):
                until = min(deadline, time.monotonic() + 0.15)
                while time.monotonic() < until:
                    witness = directory / "following.json"
                    check(not witness.exists(), label + ": following command started early; witness="
                          + (witness.read_text() if witness.exists() else "absent"))
                    check(process.poll() is None, label + ": shell exited while a stage was gated")
                    time.sleep(0.01)

            def release(name):
                fd = os.open(directory / (name + ".release"), os.O_WRONLY | os.O_NONBLOCK)
                try:
                    os.write(fd, b"x")
                finally:
                    os.close(fd)

            not_following("both earlier stages blocked, final exited")
            release("first")
            wait_for(lambda: (directory / "first.done").exists(), deadline, "first stage released")
            wait_for(lambda: exited(directory, "first"), deadline, "first stage actually exits")
            not_following("middle still blocked, first and final exited")
            release("middle")
            wait_for(lambda: (directory / "following.started").exists(), deadline, "following command after releases")
            witness = json.loads((directory / "following.json").read_text())
            equal(witness, {"first": True, "middle": True}, "written completion-order witness")
            output, errors = process.communicate(timeout=max(0.01, deadline-time.monotonic()))
            equal(process.returncode, 0, "gate shell exit")
            equal(output.count(b"AFTER_ALL\n"), 1, "following marker exactly once")
            equal(errors, b"", "gate diagnostics")
        finally:
            cleanup(process)


def native_tac(root):
    candidate = shutil.which("tac") or shutil.which("gtac")
    check(candidate is not None, "put tac or gtac on PATH to run the lecturer example")
    executable = Path(candidate).absolute()
    if executable.name == "tac":
        print(f"tac: {executable} (resolves to {executable.resolve()})")
        return executable.parent
    # Keep the lecturer's input line identical on systems with only the prefixed name.
    bin_dir = root / "bin"
    bin_dir.mkdir()
    (bin_dir / "tac").symlink_to(executable)
    print(f"tac: test alias for {executable}")
    return bin_dir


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
    if any(shutil.which(name, path=os.defpath) is None for name in ("cat", "sort", "mkdir", "echo", "pwd", "false")):
        parser.error("required system utilities unavailable")
    failed = []
    with tempfile.TemporaryDirectory(prefix="s3-batch-tests-", dir="/tmp") as fixture:
        root = Path(fixture).resolve()
        (root / "home").mkdir()
        bin_dir = native_tac(root)
        suite = Suite(binary, root, args.timeout)
        suite.env["PATH"] = str(bin_dir) + ":" + os.defpath
        cases = [suite.adjacent_and_quoted, suite.lecturer_twice,
                 suite.directory_history_and_errors, suite.exit_scope, suite.every_stage_gate]
        for case in cases:
            try:
                case()
                print("PASS", case.__name__)
            except (AssertionError, OSError, ValueError, subprocess.SubprocessError) as exc:
                failed.append(case.__name__)
                print("FAIL", case.__name__, "-", exc)
    print(f"{len(cases)-len(failed)}/{len(cases)} batch groups passed.")
    return bool(failed)


if __name__ == "__main__":
    raise SystemExit(main())
