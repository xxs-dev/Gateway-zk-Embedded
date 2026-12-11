"""Run installed entry points in a private mount/net/IPC namespace. No device or host service."""

import ctypes
import os
from pathlib import Path
import shutil
import socket
import ssl
import time
import subprocess
import sys
import tempfile

sys.dont_write_bytecode = True
from station_role_policy_test import Fixture, P, DEPLOY, write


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
    subprocess.run(["mount", "-t", "tmpfs", "tmpfs", "/dev/shm"], check=True)
    write(home / "config/runtime/apps/monitor.json", b'{"runtimeMode":"gateway"}')
    old = subprocess.run(
        ["sh", str(DEPLOY / "ota-rollback.sh"), "--recover-interrupted", str(temp / "empty-staging")],
        env={"PATH": "/usr/bin:/bin"},
        capture_output=True,
    )
    assert old.returncode == 0, old.stderr
    f = Fixture(temp, role=role, home=home)
    guard = home / "bin/runtime-upgrade-guard.py"
    # Inject only independent storage/systemd adapters inside this private mount.
    # The actual argv, parent inode, policy, runtime digests, and SQLite admission remain real.
    write(
        guard,
        (
            "import sys, os\nfrom pathlib import Path\n"
            "assert sys.flags.isolated and sys.dont_write_bytecode and not ({'PYTHONPATH','PYTHONHOME','STATION_TRAP'} & os.environ.keys())\n"
            "sys.path.insert(0," + repr(str(DEPLOY.parent / "tools")) + ")\n"
            "from station_role_policy_test import Fixture, P, J, patch\n"
            "f=Fixture.__new__(Fixture); f.home=Path('/opt/modbus-gateway'); f.pin=Path("
            + repr(str(f.pin))
            + "); f.witness=Path("
            + repr(str(f.witness))
            + ")\n"
            "with patch.object(J,'Journal',return_value=f.journal()):\n"
            " try: sys.exit(P.decision(f.home, sys.argv[1][8:], sys.argv[3:]))\n"
            " except ValueError as e: print(str(e),file=sys.stderr); sys.exit(2)\n"
        ).encode(),
    )
    f.m["artifacts"]["bin/runtime-upgrade-guard.py"] = P.digest(guard)
    for executable in ("SystemMonitor", "AgcAvcController"):
        if "bin/" + executable not in f.m["artifacts"]:
            continue
        shutil.copy2(build / executable, home / "bin" / executable)
        f.m["artifacts"]["bin/" + executable] = P.digest(home / "bin" / executable)
    f.sign()
    j = f.start()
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
    for role in ("coord", "station-scada"):
        with tempfile.TemporaryDirectory() as t:
            run_fixture(Path(sys.argv[2]), Path(t), role)
