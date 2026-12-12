"""Run installed entry points in a private mount/net/IPC namespace. No device or host service."""

import ctypes
import os
from pathlib import Path
import shutil
import signal
import socket
import ssl
import time
import subprocess
import sys
import tempfile

sys.dont_write_bytecode = True
from station_role_policy_test import Fixture, J, P, DEPLOY, write, Supervisor
import station_field_activation_probe as field_probe
from unittest.mock import patch


def watch(path, events):
    libc = ctypes.CDLL(None, use_errno=True)
    fd = libc.inotify_init1(os.O_NONBLOCK | os.O_CLOEXEC)
    assert fd >= 0 and libc.inotify_add_watch(fd, os.fsencode(path), events) >= 0
    return fd


def assert_quiet(fd):
    try:
        events = os.read(fd, 65536)
    except BlockingIOError:
        return
    raise AssertionError("unexpected device-file or shared-memory activity: %d bytes" % len(events))


def run_fixture(build, temp, role):
    home = Path("/opt/modbus-gateway")
    # These mounts are made only inside the fresh namespace, never on the host.
    subprocess.run(["mount", "-t", "tmpfs", "tmpfs", "/opt"], check=True)
    subprocess.run(["mount", "-t", "tmpfs", "-o", "mode=0755", "tmpfs", "/run"], check=True)
    subprocess.run(["mount", "-t", "tmpfs", "tmpfs", "/dev/shm"], check=True)
    write(home / "config/runtime/apps/monitor.json", b'{"runtimeMode":"gateway"}')
    old = subprocess.run(
        ["sh", str(DEPLOY / "ota-rollback.sh"), "--recover-interrupted", str(temp / "empty-staging")],
        env={"PATH": "/usr/bin:/bin"},
        capture_output=True,
    )
    assert old.returncode == 0, old.stderr
    # No policy companion: a missing/dangling runtime marker or ambiguous installed app
    # cannot vouch for an unrelated legacy CLI app. Stop before transport construction.
    legacy = temp / "legacy-probe.json"
    write(legacy, b'{"runtimeMode":"gateway"}')
    installed = home / "config/runtime/apps/monitor.json"
    marker = home / "config/runtime/station-manifest.json"
    marker.symlink_to(temp / "absent-manifest")
    def refused(message):
        out = subprocess.run([build / "ModbusRtu", "--app-config", legacy], capture_output=True, timeout=4)
        assert out.returncode == 3 and message in out.stderr, out.stderr
    refused(b"legacy app on claimed station")
    marker.unlink()
    write(installed, b'{"x":{"one":0,"one":1}}')
    refused(b"ambiguous installed app")
    installed.unlink()
    refused(b"no installed app proves legacy")
    f = Fixture(temp, role=role, home=home)
    guard = home / "bin/runtime-upgrade-guard.py"
    # Inject only independent storage/systemd adapters inside this private mount.
    # The actual argv, parent inode, policy, runtime digests, and SQLite admission remain real.
    write(
        guard,
        (
            "import sys, os\nfrom pathlib import Path\n"
            "assert sys.flags.isolated and sys.dont_write_bytecode and not ({'PYTHONPATH','PYTHONHOME','STATION_TRAP'} & os.environ.keys())\n"
            "if sys.argv[1] == 'station-claim': os.execv(sys.executable,[sys.executable,'-I','-B',"
            + repr(str(DEPLOY / "runtime-upgrade-guard.py")) + "]+sys.argv[1:])\n"
            "sys.path.insert(0," + repr(str(DEPLOY.parent / "tools")) + ")\n"
            "from station_role_policy_test import Fixture, P, J, patch\n"
            "f=Fixture.__new__(Fixture); f.home=Path('/opt/modbus-gateway'); f.pin=Path("
            + repr(str(f.pin))
            + "); f.witness=Path("
            + repr(str(f.witness))
            + ")\n"
            "j=f.journal()\n"
            "if (f.home/'bin/ModbusRtu').exists(): j.lock=J.production_lock\n"
            "with patch.object(J,'Journal',return_value=j):\n"
            " try:\n"
            "  rc=P.decision(f.home, sys.argv[1][8:], sys.argv[3:])\n"
            "  if sys.argv[1:2]==['station-field-check'] or sys.argv[1:2]==['station-process'] and sys.argv[3]=='ModbusRtu':\n"
            "   from station_field_activation_probe import checkpoint\n"
            "   checkpoint(" + repr(str(temp / 'first-open.sock')) + ",sys.argv[1])\n"
            "  sys.exit(rc)\n"
            " except ValueError as e: print(str(e),file=sys.stderr); sys.exit(2)\n"
        ).encode(),
    )
    f.m["artifacts"]["bin/runtime-upgrade-guard.py"] = P.digest(guard)
    for executable in ("SystemMonitor", "AgcAvcController", "ModbusRtu"):
        if "bin/" + executable not in f.m["artifacts"]:
            continue
        shutil.copy2(build / executable, home / "bin" / executable)
        f.m["artifacts"]["bin/" + executable] = P.digest(home / "bin" / executable)
    for script in ("gateway-services.sh", "gateway-health-watchdog.sh"):
        write(home / "bin" / script, (DEPLOY / script).read_bytes())
        f.m["artifacts"]["bin/" + script] = P.digest(home / "bin" / script)
    if role == "ccu":
        subprocess.run(["mount", "-t", "tmpfs", "-o", "mode=0755", "tmpfs", "/run"], check=True)
        subprocess.run(["ip", "link", "set", "lo", "up"], check=True)
        with socket.socket() as peer:
            peer.bind(("127.0.0.1", 0))
            peer.listen()
            field_probe.configure(f, peer.getsockname()[1], temp)
            f.sign()
            j = f.start()
            with f.supervisor.heartbeat():
                field_probe.exercise(f, j, peer, temp, watch, assert_quiet)
        return
    f.sign()
    j = f.start()
    with f.supervisor.heartbeat():
        check_processes(build, temp, role, f, j)
    if role == "coord":
        verify_watchdog_generations(f, j, temp, build)


def check_processes(build, temp, role, f, j):
    home = f.home
    device = temp / "offline-device.json"
    write(device, b"{}")
    monitor = home / "config/runtime/apps/monitor.json"
    env = dict(os.environ, PYTHONPATH="/nonexistent", PYTHONHOME="/nonexistent", STATION_TRAP="unused")
    # A valid legacy tree in GATEWAY_HOME must not displace authority at the fixed root.
    shadow = temp / "shadow"
    write(shadow / "config/runtime/apps/monitor.json", b"{}")
    trap = temp / "service-called"
    helper = temp / "mock-service"
    write(helper, ("#!/bin/sh\ntouch " + str(trap) + "\n").encode())
    helper.chmod(0o755)
    for script, command in (("gateway-services.sh", "list"), ("gateway-health-watchdog.sh", "status")):
        rejected = subprocess.run(
            ["/bin/sh", str(DEPLOY / script), command],
            capture_output=True,
            env=dict(
                env,
                GATEWAY_HOME=str(shadow),
                GATEWAY_SERVICES_SCRIPT=str(helper),
                WATCHDOG_SYSTEMCTL_BIN=str(helper),
            ),
        )
        assert rejected.returncode and b"production root cannot be redirected" in rejected.stderr, (
            rejected.stderr
        )
        assert not trap.exists()
    dev_fd, shm_fd = watch(device, 0x20), watch("/dev/shm", 0x100 | 0x40 | 0x80)
    try:
        names = [
            "ModbusRtu",
            "CanDriver",
            "IecDriver",
            "DioDriver",
            "Dlt645Driver",
            "MqttDriver",
            "MqttForwarder",
            "ComputeEngine",
            "EmsClusterCoordinator",
            "LocalDisplay",
            "QtDisplayBridge",
            "CameraService",
            "EventEngine",
        ]
        if (build / "LocalDisplayQtEms").exists():
            names.append("LocalDisplayQtEms")
        truncated = temp / "truncated-app.json"
        write(truncated, b'{"private-fixture-label":')
        for name in names[:5]:
            result = subprocess.run([build / name, "--config", device, "--app-config", truncated],
                                    capture_output=True, timeout=5, cwd=temp)
            assert result.returncode == 3 and b"invalid app configuration" in result.stderr, (name, result)
            assert b"private-fixture-label" not in result.stderr
            assert_quiet(dev_fd)
            assert_quiet(shm_fd)
        for name in names:
            args = ["--config", device] if name in names[:5] else []
            proc = subprocess.run(
                [build / name, *args, "--app-config", monitor],
                capture_output=True,
                timeout=10,
                env=env,
                cwd=temp,
            )
            # Not a device-open failure, disabled-service success, missing Python, or missing witness.
            assert proc.returncode == 3 and b"process/app not in approved role units" in proc.stderr, (
                name,
                proc.stderr,
            )
            assert_quiet(dev_fd)
            assert_quiet(shm_fd)
        binary = home / "bin/SystemMonitor"
        p = f.m["policy"]
        j.admit_process(
            "SystemMonitor",
            str(monitor),
            "",
            P.digest(monitor),
            role,
            p["nodeId"],
            str(p["manifestGeneration"]),
            exe=binary,
            argv=[b"--app-config", os.fsencode(monitor)],
        )
        proc = subprocess.run(
            [home / "bin/SystemMonitor", "--app-config", monitor, "--once"], capture_output=True, env=env
        )
        assert proc.returncode == 3 and b"unapproved process arguments" in proc.stderr, proc.stderr
        legacy = temp / "legacy.json"
        write(legacy, b"{}")
        proc = subprocess.run(
            [build / "ModbusRtu", "--config", device, "--app-config", legacy], capture_output=True, env=env
        )
        assert proc.returncode == 3 and b"legacy app on claimed station" in proc.stderr, proc.stderr
        assert_quiet(dev_fd)
        assert_quiet(shm_fd)
    finally:
        os.close(dev_fd)
        os.close(shm_fd)

    if role == "coord":
        verify_monitor_listener(home, monitor, temp)



def verify_watchdog_generations(f, j, temp, build):
    # The installed shell samples in a separate process before and DURING prepared;
    # replace only systemd and host storage inside the private mount namespace.
    for path in ("/var/lib",):
        subprocess.run(["mount", "-t", "tmpfs", "-o", "mode=0755", "tmpfs", path], check=True)
    fake = temp / "systemctl"
    write(fake, b'''#!/bin/sh
case "$1" in
  start|restart|reboot) echo "$1" >> /run/ups-manager-actions; touch /run/ups-restored; exit 0;;
  is-active) [ "$3" != system-monitor@monitor.service ] || [ ! -e /run/ups-stopped ] || [ -e /run/ups-restored ];;
  *) exit 1;;
esac
''')
    fake.chmod(0o755)
    subprocess.run(["mount", "--bind", fake, Path("/bin/systemctl").resolve()], check=True)
    state = Path("/var/lib/modbus-gateway/watchdog")
    write(state / "boot-id", J.boot().encode())
    write(state / "boot-started-at", b"0")
    write(state / "boot-started-monotonic", b"0")
    status = state / "status.json"
    rejected = subprocess.run([f.home / "bin/gateway-services.sh", "restart"], capture_output=True)
    assert rejected.returncode == 2 and b"offline lifecycle" in rejected.stderr
    assert not Path("/run/ups-manager-actions").exists()
    supervisor = Supervisor(f.home, J.UPS_RUN)
    with supervisor.heartbeat():
        verify_watchdog_health(f, j, status)
    check_recovery(f, j, temp, build, state, status)


def verify_watchdog_health(f, j, status):
    watch = subprocess.Popen([f.home / "bin/gateway-health-watchdog.sh", "run"], start_new_session=True,
                             stdout=subprocess.DEVNULL)
    try:
        for _ in range(150):
            if status.exists() and P.load(status).get("approvedGeneration") == 1:
                break
            assert watch.poll() is None, "watchdog did not start"
            time.sleep(0.05)
        assert P.load(status).get("bootId") == J.boot(), P.load(status)
        def namespace_health(units, generation, wait):
            if Path("/").stat().st_uid == 0:
                return J.system_health(units, generation, wait)
            # Host root is deliberately unmapped for an unprivileged test runner. Check
            # every component: the private mount is namespace-root-owned and its two
            # external ancestors must be owned by the unmapped host root and not writable.
            def protected(path):
                assert P.regular(path) == status
                for part in (path, *path.parents):
                    expected = Path("/").stat().st_uid if part in (Path("/"), Path("/var")) else 0
                    assert part.stat().st_uid == expected and not (part.stat().st_mode & 0o022)
            with patch.object(J, "protected", protected):
                return J.system_health(units, generation, wait)
        j.health, j.lock = namespace_health, J.production_lock
        j.lifecycle("ready", int(time.time()) + 120)
        owner = "a" * 64
        permit = j.apply("preview", "T", owner, "watch-test")["permit"]
        j.apply("commit", "T", owner, "watch-test", permit, "bounded health observation")
        assert P.load(status)["approvedGeneration"] == 2
    finally:
        os.killpg(watch.pid, signal.SIGTERM)
        watch.wait(5)


def check_recovery(f, j, temp, build, state, status):
    # Trip before recovery with an inactive approved service, even past its restart threshold.
    marker = f.home / J.UPS_LOCK
    runtime = J.UPS_RUN / J.UPS_RUNTIME
    Path("/run/ups-stopped").touch()
    manager_actions = Path("/run/ups-manager-actions")
    run_check = lambda: subprocess.run([f.home / "bin/gateway-health-watchdog.sh", "check"],
                                       capture_output=True, timeout=12)
    # Both writes fail while the real C++ sampler is still running. No negative marker exists.
    io = temp / "io-fixture"
    io.mkdir()
    (io / "fixture-only").touch()
    for name, source in (("run", J.UPS_RUN), ("data", f.home / "data")):
        (io / name).mkdir()
        subprocess.run(["mount", "--bind", source, io / name], check=True)
    try:
        with subprocess.Popen([build / "station_ups_io_fixture", "dual", io], stdin=subprocess.PIPE,
                              stdout=subprocess.PIPE) as sampler:
            assert sampler.stdout.readline() == b"permitted\n" and not J.ups_blocked(f.home)
            sampler.stdin.write(b"x")
            sampler.stdin.flush()
            assert sampler.stdout.readline() == b"blocked\n" and J.ups_blocked(f.home)
            write(state / "consecutive-failures", b"3")
            assert b"UPS shutdown interlock" in run_check().stdout and not manager_actions.exists()
            sampler.stdin.write(b"x")
            sampler.stdin.flush()
            assert sampler.wait(3) == 0
    finally:
        for name in ("run", "data"):
            subprocess.run(["umount", io / name], check=True)
    write(runtime, ("UPSR1 " + J.boot() + "\n").encode())
    for i in range(4):
        if i == 1:  # first poll with only a current-boot fence, remaining polls with the durable fence
            write(marker, b"UPS1 00000000-0000-4000-8000-000000000abc Low 123\n")
            runtime.unlink()
        write(state / "consecutive-failures", b"3")
        assert b"UPS shutdown interlock" in run_check().stdout
        assert P.load(status)["reason"] == "ups-shutdown-interlock"
        assert not manager_actions.exists()
    assert J.system_health([], 2) == (False, "ups-shutdown-interlock")
    try:
        j.dispatch("system-monitor@monitor.service", "start", j.admit("system-monitor@monitor.service", stamp=True))
        raise AssertionError("direct dispatcher admitted latched restart")
    except ValueError as ex:
        assert "ups-shutdown-interlock" in str(ex)
    assert not manager_actions.exists()
    # Call the real recovery state machine, not rm. Its action adapter cannot access systemd or the OS hook.
    alias = temp / "ups-return-fixture"
    alias.mkdir()
    subprocess.run(["mount", "--bind", f.home / "data", alias], check=True)
    try:
        subprocess.run([build / "station_ups_test", "--fixture-return", alias], check=True)
    finally:
        subprocess.run(["umount", alias], check=True)
    assert not marker.exists() and not runtime.exists()
    write(state / "consecutive-failures", b"3")
    # A clean marker alone is insufficient: the returning sampler has exited, so no manager call.
    assert b"UPS shutdown interlock" in run_check().stdout and not manager_actions.exists()
    write(state / "consecutive-failures", b"3")
    with Supervisor(f.home, J.UPS_RUN).heartbeat():
        out = run_check()
    assert out.returncode == 0, (out.stdout, out.stderr)
    assert manager_actions.read_text().splitlines() == ["start"] and P.load(status)["status"] == "healthy"



def verify_monitor_listener(home, monitor, temp):
    # Exact admitted argv and binary. Only loopback exists; never contact a device,
    # and private TLS material only lives in this namespace's disposable tmpfs.
    subprocess.run(["ip", "link", "set", "lo", "up"], check=True)
    material = home / "config/maintenance-v2"
    material.mkdir(parents=True, exist_ok=True)
    cert = material / "server.crt"
    subprocess.run(
        [
            "/usr/bin/openssl",
            "req",
            "-x509",
            "-newkey",
            "rsa:2048",
            "-nodes",
            "-keyout",
            material / "server.key",
            "-out",
            cert,
            "-days",
            "1",
            "-subj",
            "/CN=fixture",
        ],
        stdout=subprocess.DEVNULL,
        stderr=subprocess.DEVNULL,
        check=True,
    )
    tls = ssl.create_default_context(cafile=str(cert))
    with (temp / "listener.log").open("wb") as log:
        child = subprocess.Popen(
            [home / "bin/SystemMonitor", "--app-config", monitor],
            cwd=temp,
            stdout=log,
            stderr=subprocess.STDOUT,
        )
    try:
        for n in range(100):
            assert child.poll() is None, "admitted monitor exited before opening v2"
            try:
                peer = socket.create_connection(("127.0.0.1", 9444), timeout=2)
                break
            except ConnectionRefusedError:
                if n == 99:
                    raise
                time.sleep(0.05)
        with tls.wrap_socket(peer, server_hostname="fixture") as client:
            client.sendall(
                b"POST /api/v2/diag/execute HTTP/1.1\r\nHost: localhost\r\nContent-Length: 128\r\n\r\n"
            )
            with client.makefile("rb") as reply:
                assert reply.readline().split()[1] == b"403"
        listeners = subprocess.check_output(["ss", "-H", "-lnt"]).decode().splitlines()
        assert len(listeners) == 1 and "127.0.0.1:9444" in listeners[0], listeners
    finally:
        child.terminate()
        try:
            child.wait(5)
        except subprocess.TimeoutExpired:
            child.kill()
            child.wait()


if __name__ == "__main__":
    if sys.argv[1] != "--inside":
        cmd = [
            "unshare",
            "--user",
            "--map-root-user",
            "--mount",
            "--net",
            "--ipc",
            "--propagation",
            "private",
            sys.executable,
            "-B",
            str(Path(__file__).resolve()),
            "--inside",
            sys.argv[1],
            *(os.readlink("/proc/self/ns/" + ns) for ns in ("mnt", "net", "ipc")),
        ]
        sys.exit(subprocess.call(cmd))
    # Refuse accidental direct execution outside the isolated launcher.
    assert len(sys.argv) == 6 and all(
        os.readlink("/proc/self/ns/" + ns) != old for ns, old in zip(("mnt", "net", "ipc"), sys.argv[3:])
    )
    for role in ("ccu", "coord", "station-scada"):
        with tempfile.TemporaryDirectory() as t:
            run_fixture(Path(sys.argv[2]), Path(t), role)
