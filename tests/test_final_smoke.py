"""Repeat the final audit's cross-feature command in a fresh directory."""

import os
from pathlib import Path
import sys
import tempfile

from test_04_pipes import check, equal
from test_06_subshells import Suite

COMMAND = (r"(cd work; (sort < input > sorted; printf '<%s>\n' tag*.log | sort >> sorted); "
           r"cat sorted); /bin/pwd")
EXPECTED = b"apple\npear\npear\n<tag one.log>\n<tag;two.log>\n"


def main():
    binary = Path(sys.argv[1]).resolve()
    with tempfile.TemporaryDirectory() as temp:
        root = Path(temp).resolve()
        work = root / "work"
        work.mkdir()
        (work / "input").write_bytes(b"pear\napple\npear\n")
        (work / "tag one.log").touch()
        (work / "tag;two.log").touch()

        suite = Suite(binary, root, timeout=10)
        stdout, stderr = suite.run_mode([str(binary), "-c", COMMAND], root, b"")
        equal((work / "sorted").read_bytes(), EXPECTED, "overwritten and appended bytes")
        equal(stdout, EXPECTED + os.fsencode(root) + b"\n", "captured output and parent cwd")
        equal(stderr, b"", "diagnostics")
        check(not (root / "sorted").exists(), "sorted escaped the subshell's directory")
    print(f"PASS cross-feature smoke: {len(EXPECTED)} exact file bytes, parent cwd, empty stderr, status 0")


if __name__ == "__main__":
    main()
