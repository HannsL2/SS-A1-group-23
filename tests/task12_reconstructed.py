"""Reconstructed Tasks 1–2 audit checks through the interactive command loop."""

import os
from pathlib import Path
import subprocess
import sys
import tempfile


def main():
    binary = Path(sys.argv[1]).resolve()
    cases = [
        ("basic arguments", "/bin/echo BASIC_OK one two", b"BASIC_OK one two\n", b"", {}, {}),
        ("multiple lines", "/bin/echo FIRST\n/bin/echo SECOND", b"FIRST\nSECOND\n", b"", {}, {}),
        ("exit stops shell", "/bin/echo BEFORE\nexit\n/bin/echo AFTER", b"BEFORE\n", b"", {}, {}),
        ("empty and space lines", "\n    \n/bin/echo ALIVE", b"ALIVE\n", b"", {}, {}),
        ("unknown command recovery", "s3_no_such_command_42\necho RECOVERED", b"RECOVERED\n", b"execvp", {}, {}),
        ("output create", "echo HELLO > out", b"", b"", {}, {"out": b"HELLO\n"}),
        ("output truncate", "echo X > out", b"", b"", {"out": b"old longer contents\n"}, {"out": b"X\n"}),
        ("append create and append", "echo A >> out\necho B >> out", b"", b"", {}, {"out": b"A\nB\n"}),
        ("input redirect", "tr a-z A-Z < in", b"ALPHA\nBETA\n", b"", {"in": b"alpha\nbeta\n"}, {}),
        ("sort output", "sort in > out", b"", b"", {"in": b"z\na\n"}, {"out": b"a\nz\n"}),
        ("missing redirect target", "echo X >\necho RECOVERED", b"RECOVERED\n", b"syntax error", {}, {}),
        ("missing input", "cat < missing\necho RECOVERED", b"RECOVERED\n", b"open", {}, {}),
        ("directory as output", "echo X > subdir\necho RECOVERED", b"RECOVERED\n", b"open", {}, {}),
    ]
    for name, source, stdout, diagnostic, initial, expected in cases:
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary).resolve()
            (root / "subdir").mkdir()
            for path, data in initial.items():
                (root / path).write_bytes(data)
            result = subprocess.run([binary], cwd=root, env=dict(os.environ, LC_ALL="C", PATH=os.defpath),
                                    input=(source + "\nexit\n").encode(), capture_output=True, timeout=5)
            output = result.stdout.replace(f"[{root} s3]$ ".encode(), b"")
            if result.returncode != 0 or output != stdout:
                raise AssertionError((name, result.returncode, output, stdout))
            if diagnostic not in result.stderr or (not diagnostic and result.stderr):
                raise AssertionError((name, result.stderr))
            for path, data in expected.items():
                if (root / path).read_bytes() != data:
                    raise AssertionError((name, path))
            print("PASS", name)
    print(f"{len(cases)}/{len(cases)} reconstructed Tasks 1–2 checks passed.")


if __name__ == "__main__":
    main()
