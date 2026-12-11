"""Black-box checks for s3 pathname expansion. Use --baseline to compare mixed quoting."""

import argparse
import os
from pathlib import Path
import shutil
import subprocess
import tempfile

from test_04_pipes import check, equal
from test_06_subshells import Suite


MIXED = r"""printf '<%s>\n' 'raw*'?.txt "*.txt" none-?.zzz"""
RECORD = r"printf '%s\000'"


def nul_records(values):
    return b"".join(os.fsencode(value) + b"\0" for value in values)


class GlobbingSuite(Suite):
    def result(self, directory, command, expected):
        streams = self.run_mode([str(self.binary), "-c", command], directory, b"")
        equal(streams, (expected, b""), command)

    def mixed_quoting(self, root):
        for name in ("raw*1.txt", "raw*2.txt", "rawX1.txt", "raw*12.txt"):
            (root / name).touch()
        if self.baseline:
            streams = self.run_mode([str(self.baseline), "-c", MIXED], root, b"")
            equal(streams, (b"<raw*?.txt>\n<*.txt>\n<none-?.zzz>\n", b""), "baseline literal words")
        self.result(root, MIXED, b"<raw*1.txt>\n<raw*2.txt>\n<*.txt>\n<none-?.zzz>\n")

        for name in ("what?.dat", "what?x.dat", "whatXx.dat", r"part[1]\x", "part1x"):
            (root / name).touch()
        self.result(root, RECORD + r""" what"?"*.dat 'part[1]\'?""",
                    nul_records(["what?.dat", "what?x.dat", r"part[1]\x"]))

    def execution_directory(self, root):
        child = root / "child"
        child.mkdir()
        (root / "root.txt").touch()
        (child / "old.txt").touch()
        self.result(root, r"(cd child; touch new.txt; (printf '<%s>\n' *.txt)); printf '<%s>\n' *.txt",
                    b"<new.txt>\n<old.txt>\n<root.txt>\n")
        self.result(root, "cd chi?d; /bin/pwd", os.fsencode(child) + b"\n")
        (root / "cd").touch()
        self.result(root, "c? chi?d; /bin/pwd", os.fsencode(child) + b"\n")

        # An executable name may itself contain syntax characters.
        (root / "tool;").symlink_to(shutil.which("printf", path=os.defpath))
        self.result(root, r"./tool? '[%s]\n' launched", b"[launched]\n")

    def argument_boundaries(self, root):
        names = ["x space", "x;semi", "x|pipe", 'x"double', "x'single", "x*star", "x?question", "x\nnewline"]
        for name in names:
            (root / name).touch()
        self.result(root, RECORD + " x*", nul_records(sorted(names)))

        for name in ("b2.log", "b1.log", "a.log"):
            (root / name).touch()
        self.result(root, RECORD + " b?.log a.log b1*", nul_records(["b1.log", "b2.log", "a.log", "b1.log"]))

    def path_components(self, root):
        names = ["logs/b/run2.txt", "logs/a/run1.txt", "logs/a/run10.txt", "logs/a/.run7.txt",
                 "logs/.hidden/run3.txt", "logs/a/deeper/run4.txt"]
        for name in names:
            path = root / name
            path.parent.mkdir(exist_ok=True, parents=True)
            path.touch()
        self.result(root, RECORD + " logs/*/run?.txt", nul_records(["logs/a/run1.txt", "logs/b/run2.txt"]))
        self.result(root, RECORD + " logs/*/*.txt", nul_records(["logs/a/run1.txt", "logs/a/run10.txt", "logs/b/run2.txt"]))
        self.result(root, RECORD + """ logs/"."hidden*/run?.txt logs/a/.*.txt""",
                    nul_records(["logs/.hidden/run3.txt", "logs/a/.run7.txt"]))

        # Quoted wildcards and literal glob metacharacters can occur in directory names too.
        odd = root / r"dir[1]*\part"
        odd.mkdir()
        (odd / "run?.txt").touch()
        self.result(root, RECORD + r""" 'dir[1]*\part'/run"?"*.txt""",
                    nul_records([str(odd.relative_to(root) / "run?.txt")]))

    def redirects_and_pipes(self, root):
        (root / "one.log").write_bytes(b"KEEP\n")
        self.result(root, "echo mark > *.log", b"")
        equal((root / "one.log").read_bytes(), b"KEEP\n", "matching output name was preserved")
        equal((root / "*.log").read_bytes(), b"mark\n", "literal wildcard output filename")
        self.result(root, "cat < *.log", b"mark\n")

        for name in ("beta.txt", "alpha;1.txt", "two words.txt"):
            (root / name).touch()
        self.result(root, r"printf '[%s]\n' *.txt | cat > received", b"")
        equal((root / "received").read_bytes(), b"[alpha;1.txt]\n[beta.txt]\n[two words.txt]\n", "pipeline output")

    def expanded_limit(self, root):
        # printf, its format, and the fixed marker occupy three of the 127 argv entries.
        names = [f"item-{i:03d}" for i in range(124)]
        for name in names:
            (root / name).touch()
        command = RECORD + " fixed item-* > saved"
        self.result(root, command, b"")
        saved = root / "saved"
        equal(saved.read_bytes(), nul_records(["fixed", *names]), "exactly 127 expanded arguments")

        (root / "item-124").touch()
        saved.write_bytes(b"KEEP\n")
        stdout, stderr = self.run_mode([str(self.binary), "-c", command], root, b"", status=1)
        equal(stdout, b"", "standalone overflow produced no command output")
        check(b"arg" in stderr.lower(), "standalone overflow identifies the argument limit")
        equal(saved.read_bytes(), b"KEEP\n", "standalone overflow preserved output")

        stdout, stderr = self.run_mode([str(self.binary), "-c", command + "; echo recovered"], root, b"")
        equal(stdout, b"recovered\n", "following batch item after overflow")
        check(b"arg" in stderr.lower() or b"limit" in stderr.lower(), f"missing overflow diagnostic: {stderr!r}")
        equal(saved.read_bytes(), b"KEEP\n", "over-limit stage left redirected output intact")

        # The outer cwd has too many matches. This nested command can run after its cd.
        sparse = root / "sparse"
        sparse.mkdir()
        (sparse / "item-local").touch()
        self.result(root, r"(cd sparse; (printf '%s\n' fixed item-*))", b"fixed\nitem-local\n")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("binary", type=Path)
    parser.add_argument("--baseline", type=Path, help="pinned combined-redirection binary")
    parser.add_argument("--timeout", type=float, default=6.0, help="timeout per shell session")
    args = parser.parse_args()
    binary = args.binary.resolve()
    baseline = args.baseline.resolve() if args.baseline else None
    for path in (binary, baseline):
        if path is not None and not (path.is_file() and os.access(path, os.X_OK)):
            parser.error(f"not executable: {path}")
    if args.timeout <= 0:
        parser.error("--timeout must be positive")

    with tempfile.TemporaryDirectory(prefix="s3-globbing-") as temporary:
        root = Path(temporary).resolve()
        (root / "home").mkdir()
        suite = GlobbingSuite(binary, root, args.timeout)
        suite.baseline = baseline
        cases = [suite.mixed_quoting, suite.execution_directory, suite.argument_boundaries,
                 suite.path_components, suite.redirects_and_pipes, suite.expanded_limit]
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
        print(f"{len(cases) - failures}/{len(cases)} globbing groups passed.")
        return bool(failures)


if __name__ == "__main__":
    raise SystemExit(main())
