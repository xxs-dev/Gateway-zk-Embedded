"""Offline linearization of C++ publication against the Python manager call and final health read."""
import errno
import fcntl
from pathlib import Path
import select
import subprocess
import sys
import tempfile
import time
from unittest.mock import patch

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "deploy"))
import station_journal as J
from station_role_policy_test import Supervisor


def check(binary, home, operation):
    data = home / "data"
    marker = data / "station-ups-shutdown.lock"
    journal = object.__new__(J.Journal)
    journal.home, journal.ups_run = home, home / "run"
    supervisor = Supervisor(home, journal.ups_run)
    journal.admit = lambda *a, **kw: "fixture"
    submissions = []
    child = None

    def paused_submission(*_args, **_kwargs):
        nonlocal child
        # This is the final manager submission/status read, not a pause before the interlock check.
        child = subprocess.Popen([binary, "--fixture-publish", data], stdout=subprocess.PIPE, text=True)
        assert select.select([child.stdout], [], [], 4)[0] and child.stdout.readline() == "ready\n"
        with (journal.ups_run / "station-ups-latch.lock").open("rb") as fd:
            try:
                fcntl.flock(fd, fcntl.LOCK_EX | fcntl.LOCK_NB)
            except BlockingIOError as ex:
                assert ex.errno in (errno.EAGAIN, errno.EACCES)
            else:
                raise AssertionError("submission/health outside ordering lock")
        submissions.append((operation, marker.exists() or (data / (marker.name + ".pending")).exists()))
        return {"bootId": J.boot(), "approvedGeneration": 2, "consecutiveFailures": 0,
                "checkedAtEpoch": time.time(), "status": "healthy"}

    def invoke():
        if operation == "health":
            return J._system_health([], 2, False, home, data / "fixture-status", journal.ups_run)
        if operation == "reboot":
            return journal.watchdog_reboot()
        return journal.dispatch("system-monitor@monitor.service", operation, "fixture")

    try:
        with patch.object(J, "protected"), patch.object(J, "load", paused_submission), patch.object(J.subprocess, "run", paused_submission):
            first = invoke()
            if operation == "health":
                assert first[0] and submissions == [(operation, False)]
            assert child and child.wait(4) == 0 and marker.is_file()
            try:
                after = invoke()
                assert operation == "health" and after == (False, "ups-shutdown-interlock")
            except ValueError as ex:
                assert operation != "health" and "ups-shutdown-interlock" in str(ex)
            assert submissions == [(operation, False)], submissions
    finally:
        if child and child.poll() is None:
            child.kill(); child.wait()
        if child:
            child.stdout.close()
    (journal.ups_run / J.UPS_RUNTIME).unlink()
    supervisor.fd.close()
    marker.unlink()  # isolated fixture reset only; the deployed recovery path is tested separately


if __name__ == "__main__":
    with tempfile.TemporaryDirectory() as tmp:
        home = Path(tmp) / "ordering-fixture"
        data = home / "data"
        data.mkdir(parents=True)
        (data / "fixture-only").touch()
        for op in ("start", "reboot", "health"):
            check(sys.argv[1], home, op)
    print("3 ordered overlaps: zero submissions/healthy reads after publication; pre-published latch denies all three")
