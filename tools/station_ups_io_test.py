"""Actual C++ failure, then a separate Python watchdog decision. No host service manager."""
from pathlib import Path
import subprocess
import sys
import tempfile
from unittest.mock import patch

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "deploy"))
import station_journal as J


def check(binary, fault):
    with tempfile.TemporaryDirectory() as temp:
        home = Path(temp).resolve() / "io-fixture"
        live = home / "run"
        live.mkdir(parents=True)
        (home / "data").mkdir()
        (home / "fixture-only").touch()
        subprocess.run([binary, fault, home], check=True)
        marker, runtime = home / J.UPS_LOCK, live / J.UPS_RUNTIME
        runtime_fault = fault in ("runtime_enospc", "runtime_fsync")
        if runtime_fault:
            assert not runtime.exists() and marker.read_text() == f"UPS1 {J.boot()} Low 100\n"
        else:
            assert not marker.exists() and runtime.read_text() == f"UPSR1 {J.boot()}\n"
        journal = J.Journal(home, ups_run=live)
        with patch.object(journal, "admit", return_value="ticket"), patch.object(J.subprocess, "run") as manager:
            def blocked():
                try:
                    journal.dispatch("system-monitor@monitor.service", "restart", "ticket")
                except ValueError as e:
                    assert "ups-shutdown-interlock" in str(e)
                    return True
                return False
            assert blocked() and manager.call_count == 0
            assert J._system_health([], 1, False, home, home / "unused", live) == (False, "ups-shutdown-interlock")
            print(f"{fault}: blocked=True fake_manager_calls={manager.call_count}")
            if runtime_fault:
                assert manager.call_count == 0
                return
            # Only a well-formed record from a different kernel boot expires. Durable evidence still wins.
            stale = home / "stale"
            stale.write_text("UPSR1 00000000-0000-4000-8000-000000000abc\n")
            runtime.unlink()
            runtime.symlink_to(stale)
            assert blocked() and manager.call_count == 0
            runtime.unlink()
            runtime.write_text("UPSR1 invalid\n")
            assert blocked() and manager.call_count == 0
            runtime.write_text("UPSR1 00000000-0000-4000-8000-000000000abc\n")
            marker.touch()
            assert blocked() and manager.call_count == 0
            marker.unlink()
            assert not blocked() and manager.call_count == 1


if __name__ == "__main__":
    check(sys.argv[1], sys.argv[2])
