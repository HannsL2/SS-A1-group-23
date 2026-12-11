"""Small observable pipeline stages for test_08_job_control_terminal.py. Run via the fixture Python."""
import os
from pathlib import Path
import signal
import sys
import time


def await_file(name):
    while not Path(name).exists():
        time.sleep(0.01)


def publish(name, value):
    path = Path(name)
    temporary = path.with_suffix(".tmp")
    temporary.write_text(value)
    temporary.replace(path)


def main():
    role, name = sys.argv[1:]
    # Restore normal utility behaviour (Python otherwise turns Ctrl-C into a traceback).
    signal.signal(signal.SIGINT, signal.SIG_DFL)
    publish(name + ".pid", f"{os.getpid()} {os.getppid()} {os.getpgrp()}")
    if role == "send":
        await_file("send-now")
        os.write(1, b"pipeline resumed\n")
    elif role == "receive":
        publish("delivered", sys.stdin.readline())
    elif role == "finish":
        return
    elif role == "stopped":
        os.kill(os.getpid(), signal.SIGSTOP)
        publish(name + ".continued", "continued")
    elif role == "stop-twice":
        os.kill(os.getpid(), signal.SIGSTOP)
        foreground = os.tcgetpgrp(0)
        assert foreground == os.getpgrp()
        publish(name + ".foreground", f"{os.getpid()} {os.getpgrp()} {foreground}")
        await_file("release-" + name)
        os.kill(os.getpid(), signal.SIGTTIN)
        print("DONE", flush=True)
        return
    elif role == "gate":
        # Confirm the fg handoff from inside the surviving stage before opening its gate.
        while os.tcgetpgrp(sys.stderr.fileno()) != os.getpgrp():
            time.sleep(0.01)
        publish("handed-to-" + name, "foreground")
    else:
        raise ValueError(role)
    await_file("release-" + name)


if __name__ == "__main__":
    main()
