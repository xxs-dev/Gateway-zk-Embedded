"""Private Linux kernel topology + production UPS sample/ack wire, no host services or external peers."""

import ctypes
import hashlib
import os
from pathlib import Path
import re
import select
import shutil
import socket
import subprocess
import sys
import tempfile
import time


def run(*args):
    subprocess.run(args, check=True)


def inspect_kernel(build):
    run("mount", "-t", "sysfs", "-o", "ro", "sysfs", "/sys")
    for port in ("lanA", "lanB", "fixture-bridge"):
        run(
            "ip",
            "link",
            "add",
            port,
            "type",
            "bridge" if port == "fixture-bridge" else "dummy",
        )
    for port in ("lanA", "lanB"):
        run("ip", "link", "set", port, "master", "fixture-bridge")
    run(build / "station_dual_lan_test", "Bridged")
    run("ip", "link", "add", "ext0", "type", "dummy")
    run("ip", "link", "set", "ext0", "up")
    run("ip", "route", "add", "table", "77", "default", "dev", "ext0")
    run(build / "station_dual_lan_test", "ForbiddenDefault")


def install(root, path, destination):
    target = root / destination.lstrip("/")
    target.parent.mkdir(parents=True, exist_ok=True)
    shutil.copy2(path, target)


def sampler(build, root):
    birth = "00000000-0000-4000-8000-00000000adcd"
    home = root / "opt/modbus-gateway"
    inbox = root / "run/gateway-station"
    for directory in (
        inbox,
        home / "data",
        home / "config/runtime/station",
        root / "proc/sys/kernel/random",
    ):
        directory.mkdir(parents=True)
    (root / "proc/sys/kernel/random/boot_id").write_text(birth)
    (root / "p04-empty-test-root").touch()
    exe = build / "station_ups_test"
    install(root, exe, "/probe")
    for lib in re.findall(
        r"(/[^\s]+) \(0x", subprocess.check_output(["ldd", exe], text=True)
    ):
        install(root, lib, lib)
    # sha256 in the existing v2 library loads OpenSSL dynamically. Only shared objects enter this jail.
    for entry in subprocess.check_output(["ldconfig", "-p"], text=True).splitlines():
        if "=>" in entry and entry.strip().split()[0] in (
            "libcrypto.so.3",
            "libssl.so.3",
            "libcrypto.so.1.1",
            "libssl.so.1.1",
        ):
            path = entry.split("=>")[-1].strip()
            install(root, path, path)
            for lib in re.findall(
                r"(/[^\s]+) \(0x", subprocess.check_output(["ldd", path], text=True)
            ):
                install(root, lib, lib)
    profile = b"SITE1 fixture-node 7 IndependentAB - lanA swA supplyA 192.0.2.1/24 192.0.2.2 lanB swB supplyB 198.51.100.1/24 198.51.100.2 0 ModbusReadOnly 10 700 50 150 0 10\n"
    (home / "config/runtime/station/safety-profile.conf").write_bytes(profile)
    digest = hashlib.sha256(profile).hexdigest()

    def start(key):
        return subprocess.Popen(
            [shutil.which("chroot"), root, "/probe", "--fixture-sampler", key],
            stdin=subprocess.PIPE,
            stdout=subprocess.PIPE,
            text=True,
        )

    def state(p):
        p.stdin.write("?\n")
        p.stdin.flush()
        assert select.select([p.stdout], [], [], 2)[0], "no health sample"
        return p.stdout.readline().strip().split()

    def wait_state(p, expected):
        end = time.monotonic() + 3
        while time.monotonic() < end:
            last = state(p)
            if last[0] == expected:
                return last
            time.sleep(0.03)
        raise AssertionError((expected, last))

    def feed(mains, low, remaining, age=0, generation=7):
        t = time.monotonic_ns() // 1_000_000 - age
        temp = inbox / "ups.next"
        temp.write_text(
            f"UPS1 fixture-node {generation} {birth} {t} ModbusReadOnly 1 {mains} 0 {low} {remaining} 1\n"
        )
        temp.replace(inbox / "ups.sample")

    def finish(p):
        p.stdin.close()
        assert p.wait(3) == 0

    # AF_UNIX only, short relative path, namespace-root peer credentials, no OS command handler.
    os.chdir(root)
    with socket.socket(socket.AF_UNIX, socket.SOCK_SEQPACKET) as server:
        server.bind("run/gateway-station/safety-actions.sock")
        server.listen()
        server.settimeout(3)
        owner = inbox / "station-safety.owner"
        data = home / "data"
        invalid = profile.replace(b"IndependentAB", b"invalid-topology")
        for raw, key in ((profile, "0" * 64), (invalid, hashlib.sha256(invalid).hexdigest())):
            (home / "config/runtime/station/safety-profile.conf").write_bytes(raw)
            feed(1, 0, 60)
            p = start(key)
            try:
                h = wait_state(p, "Normal")
                assert h[2:] == ["0", "1", "1", "InvalidTopology", "0"], h
                feed(0, 1, 0)
                for step in ("LOCAL_SAFE_FAST", "PERSIST_PENDING_SOE_BOUNDED_FAST", "STOP_APPLICATIONS", "REQUEST_OS_SHUTDOWN"):
                    conn, _ = server.accept()
                    with conn:
                        assert conn.recv(256).decode().startswith(f"{step} UPS1 {birth} RuntimeCritical ")
                        conn.sendall(b"OK\n")
                assert wait_state(p, "OrderedShutdown")[2:4] == ["0", "1"]
            finally:
                finish(p)
            for folder in (inbox, data):
                for marker in folder.glob("station-ups-shutdown.*"):
                    marker.unlink()  # reset independent synthetic fault in the disposable chroot
        (home / "config/runtime/station/safety-profile.conf").write_bytes(profile)
        owner.unlink()
        # A symlink in place of the live owner fails closed; it is not a second ownership inode.
        owner.symlink_to(home / "config/runtime/station/safety-profile.conf")
        p = start(digest)
        try:
            feed(1, 0, 60)
            time.sleep(0.12)
            assert state(p)[0:3] == ["InputLost", "NoSample", "0"]
        finally:
            finish(p)
            owner.unlink()
        # Persistent storage unavailable. The /run owner still samples; emergency local action uses
        # the in-memory event ID without requiring the damaged media to vouch for itself.
        data = home / "data"
        data.rename(home / "unavailable")
        p = start(digest)
        try:
            feed(0, 1, 3)
            conn, _ = server.accept()
            with conn:
                assert conn.recv(256).decode().startswith(f"LOCAL_SAFE_FAST UPS1 {birth} DualLow ")
                conn.sendall(b"OK\n")
            assert wait_state(p, "OrderedShutdown")[1:4] == ["LatchIo", "0", "1"]
        finally:
            finish(p)
            (home / "unavailable").rename(data)
        # Discard a final idempotent emergency retry from the finished fixture, if one was queued.
        while select.select([server], [], [], 0)[0]:
            conn, _ = server.accept()
            conn.close()
        # Restart only the sampler: restoring the data directory is NOT a boot or a recovery.
        fence = inbox / "station-ups-shutdown.runtime.lock"
        assert fence.read_text() == f"UPSR1 {birth}\n"
        p = start(digest)
        try:
            feed(1, 0, 60)
            assert wait_state(p, "RecoveryBlocked")[2:4] == ["0", "1"]
        finally:
            finish(p)
        fence.unlink()  # reset private chroot for the independent normal-storage scenario
        for directory in (data, inbox):
            for suffix in (".phase", ".outage", ".session"):
                (directory / ("station-ups-shutdown.lock" + suffix)).unlink(missing_ok=True)
        p = start(digest)
        try:
            feed(1, 0, 60)
            assert wait_state(p, "Normal")[2:5] == ["1", "0", "1"]
            feed(1, 0, 60, age=5000)
            assert wait_state(p, "InputLost")[2:5] == ["0", "1", "0"]
            feed(1, 0, 60, generation=6)
            time.sleep(0.12)
            assert state(p)[0] == "InputLost"
            feed(0, 0, 90)
            assert wait_state(p, "OnBattery")[2] == "0"
            feed(0, 1, 3)
            for step in (
                "LOCAL_SAFE_FAST",
                "PERSIST_PENDING_SOE_BOUNDED_FAST",
                "STOP_APPLICATIONS",
                "REQUEST_OS_SHUTDOWN",
            ):
                conn, _ = server.accept()
                with conn:
                    marker = (home / "data/station-ups-shutdown.lock").read_text()
                    assert marker.startswith("UPS1 00000000-0000-4000-8000-00000000adcd DualLow ")
                    assert conn.recv(256).decode() == step + " " + marker
                    conn.sendall(b"OK\n")
            assert wait_state(p, "OrderedShutdown")[2:4] == ["0", "1"]
        finally:
            finish(p)
        p = start(digest)
        try:
            feed(1, 0, 100)
            assert wait_state(p, "RecoveryBlocked")[2:4] == ["0", "1"]
            assert not select.select([server], [], [], 0.15)[0], (
                "restart replayed action"
            )
        finally:
            finish(p)


def isolate():
    # No --inside mode or caller-supplied namespace IDs: every invocation isolates itself.
    # Fail before the first mount or ip operation, including under python -O.
    names = ("mnt", "net", "ipc")
    original = [os.readlink("/proc/self/ns/" + n) for n in names]
    uid, gid = os.getuid(), os.getgid()
    libc = ctypes.CDLL(None, use_errno=True)

    def unshare(flags):
        if libc.unshare(flags):
            raise OSError(ctypes.get_errno(), "private namespace unavailable")

    unshare(0x10000000)  # CLONE_NEWUSER
    Path("/proc/self/setgroups").write_text("deny\n")
    Path("/proc/self/uid_map").write_text(f"0 {uid} 1\n")
    Path("/proc/self/gid_map").write_text(f"0 {gid} 1\n")
    unshare(0x00020000 | 0x40000000 | 0x08000000)  # CLONE_NEWNS, NEWNET, NEWIPC
    if any(os.readlink("/proc/self/ns/" + n) == old for n, old in zip(names, original)):
        raise RuntimeError("refusing to operate outside private namespaces")
    run("mount", "--make-rprivate", "/")


if __name__ == "__main__":
    if len(sys.argv) != 2:
        raise SystemExit("expected build directory")
    isolate()
    build = Path(sys.argv[1]).resolve()
    inspect_kernel(build)
    with tempfile.TemporaryDirectory() as t:
        run("mount", "-t", "tmpfs", "-o", "size=96m,mode=0755", "tmpfs", t)
        try:
            sampler(build, Path(t))
        finally:
            os.chdir("/")
            run("umount", t)
