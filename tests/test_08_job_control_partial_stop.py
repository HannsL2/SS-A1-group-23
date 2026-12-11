"""Run the partially stopped foreground pipeline in both stage orders on a PTY."""
import argparse
import os
from pathlib import Path
import select
import tempfile
import time

from test_08_job_control_terminal import Session, listing, members, process_state


def partial_stop(t, stopped_first):
    stages = ["./py probe.py stopped survivor", "./py probe.py gate peer"]
    t.line(" | ".join(stages if stopped_first else reversed(stages)))
    (survivor, group), (peer, peer_group) = members(t, "survivor", "peer")
    assert group == peer_group == os.getpgid(survivor) == os.getpgid(peer)
    assert group != t.shell_pgid
    t.until(lambda: process_state(survivor) == "T" and (t.cwd / "handed-to-peer").exists(),
            "one stopped member and its foreground peer at the release gate")

    # The command echo may still be queued. Observe the terminal while the
    # peer waits at its gate; an early prompt or tty handback is a failure.
    output = bytearray()
    deadline = time.monotonic() + 0.25
    while time.monotonic() < deadline:
        assert t.fg_group() == group
        assert process_state(peer) not in (None, "T", "Z")
        if select.select([t.master], [], [], 0.01)[0]:
            chunk = os.read(t.master, 8192)
            assert chunk
            output.extend(chunk)
        assert b" s3]$ " not in output, bytes(output)

    (t.cwd / "release-peer").touch()
    t.prompt()
    assert t.fg_group() == t.shell_pgid
    assert process_state(peer) is None and process_state(survivor) == "T"
    rows = listing(t)
    assert len(rows) == 1 and rows[0][1] == "Stopped", rows
    marker = t.cwd / "survivor.continued"
    assert not marker.exists()

    t.line(f"fg %{rows[0][0]}")
    t.until(marker.exists, "surviving stage resumed")
    assert marker.read_text() == "continued"
    assert t.fg_group() == os.getpgid(survivor) == group
    (t.cwd / "release-survivor").touch()
    t.prompt()
    assert process_state(survivor) is None and t.fg_group() == os.getpgid(t.pid) == t.shell_pgid
    assert listing(t) == []
    print(f"PASS {t.cwd.name}: peer {peer} reaped; survivor {survivor} resumed in "
          f"PGID {group}; original shell {t.pid} regained tty")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("binary", type=Path)
    binary = parser.parse_args().binary.resolve(strict=True)
    with tempfile.TemporaryDirectory(prefix="s3-partial-stop-") as tmp:
        for name in ("stopped-first", "stopped-last"):
            directory = Path(tmp).resolve() / name
            directory.mkdir()
            terminal = Session(binary, directory, timeout=8)
            try:
                terminal.start()
                partial_stop(terminal, name == "stopped-first")
                terminal.finish()
            finally:
                terminal.cleanup()


if __name__ == "__main__":
    main()
