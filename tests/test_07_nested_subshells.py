"""Black-box nested subshell checks. Run: python3 tests/test_07_nested_subshells.py ./s3."""

import argparse
import os
from pathlib import Path
import subprocess
import tempfile

from test_04_pipes import check, equal
from test_06_subshells import Suite as SubshellSuite


class Suite(SubshellSuite):
    def command(self, directory, text, stdout, status=0):
        streams = self.run_mode([str(self.binary), "-c", text], directory, b"", status)
        equal(streams, (stdout, b""), text)

    def directory_and_exit(self, root):
        a = root / "A"
        b = a / "B"
        b.mkdir(parents=True)
        self.command(root, "(cd A; (cd B; /bin/pwd; exit; echo unreachable); /bin/pwd); /bin/pwd",
                     os.fsencode(f"{b}\n{a}\n{root}\n"))
        self.command(root, "((false))", b"", status=1)
        self.command(root, "cd A; (cd B; (cd -; /bin/pwd); /bin/pwd; cd -; /bin/pwd); cd -; /bin/pwd",
                     os.fsencode(f"{a}\n{b}\n{a}\n{root}\n"))

    def resume_each_level(self, root):
        for depth in (1, 2, 8, 32):
            # Marker n runs in the caller of group n. Each must appear once as we unwind.
            markers = [f"level-{level}" for level in range(depth, 0, -1)]
            text = "(" * depth + "exit; echo unreachable"
            for marker in markers:
                text += f"); echo {marker}"
            self.command(root, text, ("\n".join(markers) + "\n").encode())

    def redirect_each_level(self, root):
        self.command(root, "((echo inner) > inner.txt; echo outer) > outer.txt; echo parent",
                     b"parent\n")
        equal((root / "inner.txt").read_bytes(), b"inner\n", "inner group redirection")
        equal((root / "outer.txt").read_bytes(), b"outer\n", "outer group redirection")

    def pipelines(self, root):
        payload = bytes(range(256)) * 16384 + b"\x00end\xff"
        (root / "payload").write_bytes(payload)
        self.command(root, "cat payload | ((cat) | cat) | (cat > copied); echo after", b"after\n")
        check((root / "copied").read_bytes() == payload, f"copy must match all {len(payload)} bytes")
        self.command(root, "yes | ((cat)) | head -n 1; echo after", b"y\nafter\n")

    def siblings_and_quotes(self, root):
        self.command(root, """((echo "left)"); (echo 'right)')); echo parent""",
                     b"left)\nright)\nparent\n")

    def interactive_recovery(self, root):
        prompt = f"[{root} s3]$ "
        with self.terminal(root) as (terminal, startup):
            equal(startup, ([], prompt), "initial prompt")
            messages, next_prompt = terminal.command("echo before; ((echo bad > unexpected); echo later")
            equal(messages, ["before", "s3: missing ')'"], "completed item and unfinished group")
            equal(next_prompt, prompt, "prompt after missing parenthesis")
            check(not (root / "unexpected").exists(), "unfinished group created a file")
            equal(terminal.command("echo recovered"), (["recovered"], prompt), "same shell recovers")
            equal(terminal.exit(), 0, "interactive exit")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("binary", type=Path)
    parser.add_argument("--timeout", type=float, default=6.0, help="per command-mode run, in seconds")
    args = parser.parse_args()
    binary = args.binary.resolve()
    if not binary.is_file() or not os.access(binary, os.X_OK):
        parser.error(f"not executable: {binary}")
    if args.timeout <= 0:
        parser.error("--timeout must be positive")
    with tempfile.TemporaryDirectory(prefix="s3-nested-tests-") as temporary:
        root = Path(temporary).resolve()
        (root / "home").mkdir()
        suite = Suite(binary, root, args.timeout)
        cases = [suite.directory_and_exit, suite.resume_each_level, suite.redirect_each_level,
                 suite.pipelines, suite.siblings_and_quotes, suite.interactive_recovery]
        failures = 0
        for case in cases:
            directory = root / case.__name__
            directory.mkdir()
            try:
                case(directory)
                print("PASS", case.__name__)
            except (AssertionError, OSError, subprocess.SubprocessError) as error:
                print("FAIL", case.__name__, "-", error)
                failures += 1
        print(f"{len(cases) - failures}/{len(cases)} nested subshell groups passed.")
        return bool(failures)


if __name__ == "__main__":
    raise SystemExit(main())
