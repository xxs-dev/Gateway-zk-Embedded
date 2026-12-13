#!/usr/bin/env python3
"""Offline station commissioning and guard regressions. No real units or network."""

import contextlib
import copy
import importlib.util
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import threading
import fcntl
import time
import unittest
from unittest.mock import patch

sys.dont_write_bytecode = True
DEPLOY = Path(__file__).resolve().parents[1] / "deploy"
sys.path.insert(0, str(DEPLOY))
import station_policy as P
import station_journal as J


def module(n):
    spec = importlib.util.spec_from_file_location("fixture_" + n.replace("-", "_"), str(DEPLOY / (n + ".py")))
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    return mod


def write(p, raw):
    p.parent.mkdir(parents=True, exist_ok=True)
    p.write_bytes(raw)


class Supervisor:
    """Hold the same short, revocable two-file lease as the production sampler in a private tree."""
    def __init__(self, home, run, ready=True):
        self.home, self.run = home, run
        run.mkdir(exist_ok=True, parents=True)
        self.fd = (run / J.UPS_PERMIT).open("wb")
        fcntl.flock(self.fd, fcntl.LOCK_EX | fcntl.LOCK_NB)
        self.refresh(ready)

    def refresh(self, ready=True):
        with (self.run / "station-ups-latch.lock").open("a") as guard:
            fcntl.flock(guard, fcntl.LOCK_EX)
            now = time.monotonic_ns() // 1_000_000
            raw = f"ALLOW1 {J.boot()} {now} {now + 2000} {int(ready)}\n".encode()
            write(self.home / "data" / J.UPS_PERMIT, raw)
            self.fd.seek(0)
            self.fd.write(raw)
            self.fd.truncate()
            self.fd.flush()

    @contextlib.contextmanager
    def heartbeat(self):
        stop = threading.Event()
        def renew():
            while not stop.wait(0.4):
                self.refresh()
        t = threading.Thread(target=renew)
        t.start()
        try:
            yield
        finally:
            stop.set()
            t.join()
            self.fd.close()

    def __del__(self):
        self.fd.close()


class Fixture:
    def __init__(self, root, role="coord", home=None, northbound=False, mms=False):
        self.home = home or root / "image"
        self.pin = root / "approval.json"
        self.witness = root / "witness.db"
        rt = self.home / "config/runtime"
        names = P.ROLES[role][0] | ({"modbus-rtu@"} if role == "ccu" else set())
        if mms:
            names = names | {"mms-server"}
        if northbound:
            names = names | {"iec104-server"}
        units = sorted(
            n
            + (
                "monitor"
                if n == "system-monitor@"
                else "control"
                if n == "agc-avc@"
                else "field"
                if n.endswith("@")
                else ""
            )
            + ".service"
            for n in names
        )
        scope = {"coord": "control-group-limit", "ccu": "point-label", "station-scada": "display"}[role]
        k, typ = J.FIELDS[scope]
        self.target = rt / "station" / scope / "project.json"
        before = {"objectId": "project", k: 100 if typ is int else "before"}
        after = {"objectId": "project", k: 50 if typ is int else "after"}
        self.p = dict(
            stationId="test-station",
            nodeId="test-node",
            manifestGeneration=1,
            approvedUnits=units,
            allowedV2Routes=sorted(P.ROUTES),
            allowedConfigScopes=[scope],
            allowV1Listener=False,
            allowMqttPublisher=False,
            lifecycleState="starting",
            approvalLedger=str(P.WITNESS),
        )
        app = dict(
            nodeProfile=role,
            nodeDeployment=self.p,
            runtimeMode="gateway",
            systemMonitor=dict(
                enabled=True,
                cellular={"enabled": False},
                diagEnabled=False,
                directMaintenance=dict(
                    enabled=False,
                    v2=dict(enabled=True, listenHosts=["127.0.0.1"]),
                    allowedClientCidrs=["127.0.0.1/32"],
                ),
            ),
        )
        profile = (b"SITE1 test-node 1 IndependentAB - lanA swA supplyA 192.0.2.1/24 192.0.2.2 "
                   b"lanB swB supplyB 198.51.100.1/24 198.51.100.2 0 ModbusReadOnly 10 700 50 150 0 10\n")
        write(rt / "station/safety-profile.conf", profile)
        app["stationSafetyProfileSha256"] = P.sha(profile)
        write(rt / "apps/monitor.json", P.serial(app))
        write(rt / "device_identity.json", P.serial({"machineCode": "test-node"}))
        write(self.target, P.serial(before))
        if role == "coord":
            write(
                rt / "apps/control.json",
                P.serial(
                    dict(
                        nodeProfile=role,
                        nodeDeployment=self.p,
                        runtimeMode="agc_avc",
                        agcAvc={"enabled": True},
                    )
                ),
            )
        if role == "ccu":
            write(rt / "devices/field.json", P.serial({"protocol": {"type": "modbus_rtu"}}))
            write(rt / "apps/field.json", P.serial(dict(nodeProfile=role, nodeDeployment=self.p)))
        if northbound:
            write(rt / "apps/iec104-server.json", P.serial(dict(nodeProfile=role, nodeDeployment=self.p, iec104Server={})))
        if mms:
            write(rt / "apps/mms-server.json", P.serial(dict(nodeProfile=role, nodeDeployment=self.p,
                                                            mmsServer={"enabled": True})))
        inventory = {}
        art = {}
        for u in units:
            f = P.family(u)
            binary = "bin/" + P.BIN.get(f, f)
            unit = "units/" + u
            write(self.home / binary, b"#!/bin/sh\nexit 1\n")  # Never run a field participant.
            (self.home / binary).chmod(0o755)
            write(
                self.home / unit,
                (
                    "[Service]\nExecStartPre=/usr/bin/python3 -I -B /opt/modbus-gateway/bin/runtime-upgrade-guard.py station-unit /opt/modbus-gateway %n\nExecStart=/opt/modbus-gateway/"
                    + binary
                    + (
                        " --config /opt/modbus-gateway/config/runtime/devices/field.json"
                        if f in P.FIELD
                        else ""
                    )
                    + (
                        " --app-config /opt/modbus-gateway/config/runtime/apps/"
                        + (u.split("@")[1][:-8] if f.endswith("@") else f)
                        + ".json"
                        if f.endswith("@") or f in ("iec104-server", "mms-server")
                        else " apply"
                        if f == "gateway-services"
                        else " run"
                        if f == "gateway-health-watchdog"
                        else ""
                    )
                    + "\n"
                ).encode(),
            )
            inventory[u] = [binary, unit]
        for name in (
            "production_role_policy.py",
            "runtime-upgrade-guard.py",
            "station_policy.py",
            "station_journal.py",
            "offline-runtime-upgrade.py",
        ):
            write(self.home / "bin" / name, (DEPLOY / name).read_bytes())
        for d in ("units", "bin"):
            for n, v in P.tree(self.home / d).items():
                art[d + "/" + n] = v
        self.m = dict(
            nodeProfile=role,
            policy=self.p,
            packageProfile="project",
            expiresAt=int(time.time()) + 3600,
            runtimeSha256=P.tree(rt),
            artifacts=art,
            unitArtifacts=inventory,
            transitions={
                "T": dict(
                    scope=scope,
                    objectId="project",
                    before=before,
                    after=after,
                    generation=2,
                    rollbackGeneration=3,
                )
            },
        )
        self.sign()
        self.healthy = lambda units: True

    def sign(self):
        raw = P.serial(self.m)
        write(self.home / P.MANIFEST, raw)
        write(
            self.pin,
            P.serial(
                dict(
                    sha256=P.sha(raw),
                    nodeProfile=self.m["nodeProfile"],
                    stationId="test-station",
                    nodeId="test-node",
                )
            ),
        )

    def journal(self):
        return J.Journal(
            self.home,
            self.witness,
            self.pin,
            health=lambda units, generation, wait: self.healthy(units),
            lock=contextlib.ExitStack,
            unit_check=lambda home, units: None,
            isolation=lambda node: "test-window",
            ups_run=J.UPS_RUN if self.home == Path("/opt/modbus-gateway") else self.home / "run",
        )

    def start(self):
        j = self.journal()
        j.enroll()
        self.supervisor = Supervisor(self.home, j.ups_run)
        j.lifecycle("ready", int(time.time()) + 200)
        return j


class Cases(unittest.TestCase):
    def setUp(self):
        self.temp = tempfile.TemporaryDirectory()
        self.addCleanup(self.temp.cleanup)
        self.root = Path(self.temp.name)
        self.owner = "a" * 64

    def test_host_directory_preflight(self):
        var = self.root / "var"
        home = var / "lib" / "station"
        home.mkdir(parents=True)
        var.chmod(0o777)
        with self.assertRaisesRegex(ValueError, "unsafe host directory: " + str(var)):
            P.approved(home, {}, package=True)
        with patch.object(P, "WITNESS", var / "missing" / "witness.sqlite"):
            with self.assertRaisesRegex(ValueError, "unsafe host directory: " + str(var)):
                P.approved(self.root, {}, package=True)
        var.chmod(0o1777)
        P.check_host_dir_permissions(home)
        var.chmod(0o755)
        P.check_host_dir_permissions(home)
        alias = self.root / "alias"
        alias.symlink_to(var, target_is_directory=True)
        with self.assertRaisesRegex(ValueError, "not a host directory"):
            P.check_host_dir_permissions(alias / "lib")

    def test_mms_singleton_process_witness(self):
        for role in ("coord", "station-scada"):
            f = Fixture(self.root / role, role, mms=True)
            with self.assertRaisesRegex(ValueError, "forbidden units"):
                P.policy(role, f.p)
        f = Fixture(self.root / "ccu", "ccu", mms=True)
        f.start()
        app = f.home / "config/runtime/apps/mms-server.json"
        args = ("MmsServer", str(app), "", P.digest(app), "ccu", "test-node", "1", f.home / "bin/MmsServer")
        self.assertTrue(f.journal().admit_process(*args, [b"--app-config", os.fsencode(app)]))
        with self.assertRaises(ValueError):
            f.journal().admit_process(*args, [])
        for profile in ({}, {"mmsServer": {}}, {"mmsServer": {"enabled": False}}, {"mmsServer": {"enabled": 1}}):
            with self.assertRaisesRegex(ValueError, "MmsServer"):
                P.app_check(dict(nodeProfile="ccu", nodeDeployment=f.p, **profile), "ccu", f.p, "mms-server")
        with self.assertRaisesRegex(ValueError, "MmsServer"):
            P.app_check(P.load(app), "ccu", f.p, "field")

    def test_iec104_singleton_process_witness(self):
        for role in ("coord", "station-scada"):
            f = Fixture(self.root / role, role, northbound=True)
            with self.assertRaisesRegex(ValueError, "forbidden units"):
                P.policy(role, f.p)
        f = Fixture(self.root / "ccu", "ccu", northbound=True)
        f.start()
        app = str(f.home / "config/runtime/apps/iec104-server.json")
        args = ("Iec104Server", app, "", P.digest(Path(app)), "ccu", "test-node", "1", f.home / "bin/Iec104Server")
        self.assertTrue(f.journal().admit_process(*args, [b"--app-config", os.fsencode(app)]))
        with self.assertRaises(ValueError):
            f.journal().admit_process(*args, [])
        with self.assertRaises(ValueError):
            P.policy("all-in-one", f.p)

    def test_iec104_direct_non_ccu_process(self):
        binary = Path.cwd() / "Iec104Server"
        if not binary.is_file():
            # Standalone Python suite also checks the role matrix without a compiled binary.
            return
        for role in ("coord", "station-scada", "all-in-one"):
            if role == "all-in-one":
                app = self.root / "legacy.json"
                write(app, P.serial({"nodeProfile": role}))
            else:
                f = Fixture(self.root / role, role)
                app = f.home / "config/runtime/apps/monitor.json"
            proc = subprocess.run([str(binary), "--app-config", str(app)], capture_output=True)
            self.assertEqual(proc.returncode, 3, proc.stderr)
            self.assertIn(b"Iec104Server requires an approved ccu", proc.stderr)

    def test_matrix_packages_and_forbidden_units(self):
        for role in P.ROLES:
            f = Fixture(self.root / role, role)
            out = self.root / (role + ".tar.gz")
            subprocess.run(
                [
                    "bash",
                    str(DEPLOY / "build-factory-package.sh"),
                    "--profile",
                    "project",
                    "--station-root",
                    str(f.home),
                    "--station-trust",
                    str(f.pin),
                    "--out",
                    str(out),
                ],
                check=True,
            )
            self.assertTrue(out.is_file())
            j = f.start()
            j.admit("system-monitor@monitor.service")
            self.assertTrue(P.station_claim(f.home, f.witness, f.pin))
            for u in (
                "mqtt-driver@field.service",
                "gateway-network-failover.service",
                "gateway-cellular.service",
                "compute-engine@control.service",
                "event-store.service",
                "system-monitor@other.service",
                "LocalDisplayQtEms",
            ):
                with self.assertRaises(ValueError):
                    j.admit(u)
            for legacy in ("gateway-cellular", "gateway-network-failover"):
                self.assertIn(legacy, P.LEGACY_DENIED)
                with self.assertRaisesRegex(ValueError, "forbidden units"):
                    P.policy(role, dict(f.p, approvedUnits=f.p["approvedUnits"] + [legacy + ".service"]))
            f.m["nodeProfile"] = "unknown"
            f.sign()
            with self.assertRaises(ValueError):
                j.admit()
        old = self.root / "old"
        write(old / "config/runtime/apps/test.json", b'{"runtimeMode":"ems"}')
        self.assertFalse(P.station_claim(old, self.root / "no-db", self.root / "no-pin"))
        for role in ("all-in-one",):
            write(old / "config/runtime/apps/test.json", P.serial({"nodeProfile": role}))
            self.assertFalse(P.station_claim(old, self.root / "no-db", self.root / "no-pin"))

        for role in ("", " ", None, 3, [], {}, "CCU"):
            write(old / "config/runtime/apps/test.json", P.serial({"nodeProfile": role}))
            with self.assertRaisesRegex(ValueError, "invalid explicit nodeProfile"):
                P.station_claim(old, self.root / "no-db", self.root / "no-pin")
            for args in (
                ["sh", str(DEPLOY / "gateway-services.sh"), "list"],
                ["sh", str(DEPLOY / "gateway-health-watchdog.sh"), "status"],
                [
                    sys.executable,
                    str(DEPLOY / "factory-lifecycle-stage.py"),
                    "--legacy-check",
                    str(old / "config/runtime"),
                ],
            ):
                rc = subprocess.run(args, env=dict(os.environ, GATEWAY_HOME=str(old)), capture_output=True)
                self.assertNotEqual(rc.returncode, 0, (args, role))

    def test_launcher_routed_through_the_same_policy(self):
        f = Fixture(self.root / "node", "coord")
        f.start()
        launcher = self.root / "harness/gateway-services.sh"
        write(launcher, (DEPLOY / launcher.name).read_bytes())
        # Substitute the offline system interfaces, not the decision, journal or shell launcher.
        guard = launcher.with_name("runtime-upgrade-guard.py")
        write(
            guard,
            (
                "import os, sys\nif sys.argv[1] == 'station-claim': os.execv(sys.executable, [sys.executable,'-I','-B',"
                + repr(str(DEPLOY / "runtime-upgrade-guard.py"))
                + "]+sys.argv[1:])\n"
                + "os.execv(sys.executable, [sys.executable, '-I', '-B', "
                + repr(str(Path(__file__).resolve()))
                + ", '--guard', "
                + repr(str(f.home.parent))
                + "] + sys.argv[1:])\n"
            ).encode(),
        )
        env = dict(os.environ, GATEWAY_HOME=str(f.home), STATION_ISOLATED_FIXTURE="1")

        def run(*args):
            return subprocess.run(
                ["sh", str(launcher), *args], env=env, stdout=subprocess.PIPE, stderr=subprocess.PIPE
            )

        self.assertIn(b"agc-avc@control.service", run("list").stdout.splitlines())
        self.assertEqual(run("station-check", "agc-avc@control.service").returncode, 0)
        for unit in ("modbus-rtu@field.service", "mqtt-driver@forced.service"):
            result = run("station-check", unit)
            self.assertNotEqual(result.returncode, 0)
            self.assertIn(b"unapproved unit", result.stderr)
        f.pin.write_text("{}")
        self.assertNotEqual(run("list").returncode, 0)

    def test_ota_mixed_install_and_interrupted_scada(self):
        f = Fixture(self.root)
        j = f.start()
        ota = "gateway-ota-recover.service"
        with self.assertRaisesRegex(ValueError, "forbidden units"):
            P.policy("coord", dict(f.p, approvedUnits=f.p["approvedUnits"] + [ota]))
        # Real effective-inventory scanner, mocked read-only systemctl adapter.
        for running, installed in [(ota + " loaded active running", ""), ("", ota + " enabled enabled")]:
            with patch.object(
                J.subprocess, "check_output", side_effect=[running.encode(), installed.encode()]
            ):
                with self.assertRaisesRegex(ValueError, ota):
                    J.effective(f.home, f.p["approvedUnits"])
        staging = f.home / "ota/staging"
        scada = f.home / "data/scada"
        for release in ("old", "new"):
            (scada / "releases" / release).mkdir(parents=True)
        (scada / "current").symlink_to("releases/new")
        backup = scada / "backup/app.json"
        active = scada / "active.json"
        write(backup, b"previous config")
        write(active, b"current config")
        write(
            staging / "ota-in-progress",
            f"jobId=scada\nartifact=scada-project\nversion=new\nbackupRoot={scada}/backup\nstagingDir={staging}\n".encode(),
        )
        write(staging / "scada/health_pending.txt", b"pending")
        write(staging / "scada/package-type.txt", b"packageType=scada\n")
        state = dict(
            scadaRoot=scada,
            scadaPreviousTarget=scada / "releases/old",
            scadaCurrentTarget=scada / "releases/new",
            scadaConfigBackup=backup,
            scadaAppConfig=active,
            scadaService="test-scada.service",
        )
        write(
            staging / "scada/scada-install-state.txt",
            "".join(f"{key}={v}\n" for key, v in state.items()).encode(),
        )
        write(f.home / "units" / ota, (DEPLOY / ota).read_bytes())
        fakebin = self.root / "mock"
        fakebin.mkdir()
        log = self.root / "service-actions"
        write(fakebin / "systemctl", b'#!/bin/sh\necho action >> "$TEST_ACTIONS"\nexit 1\n')
        (fakebin / "systemctl").chmod(0o755)
        write(f.home / "data/scada/current.json", b"scanned")
        write(f.home / "queue/field", b"untouched")
        for broken in (False, True):
            if broken:
                (f.home / P.MANIFEST).unlink()
                (f.home / P.MANIFEST).symlink_to(self.root / "missing")

            def snapshot():
                return {
                    str(p): os.readlink(p) if p.is_symlink() else p.read_bytes() if p.is_file() else None
                    for p in self.root.rglob("*")
                }

            before = snapshot()
            rc = subprocess.run(
                ["sh", str(DEPLOY / "ota-rollback.sh"), "--recover-interrupted", str(staging)],
                env=dict(
                    os.environ,
                    GATEWAY_HOME=str(f.home),
                    PATH=str(fakebin) + ":" + os.environ["PATH"],
                    TEST_ACTIONS=str(log),
                    WATCHDOG_RUN_DIR=str(self.root / "watchdog"),
                ),
                capture_output=True,
            )
            self.assertNotEqual(rc.returncode, 0)
            self.assertIn(b"legacy recovery forbidden", rc.stderr)
            with self.assertRaises(ValueError):
                j.admit()
            self.assertFalse(log.exists())
            self.assertEqual(snapshot(), before)

    def test_ota_requires_positive_legacy_claim(self):
        home = self.root / "legacy"
        home.mkdir()
        cmd = ["sh", str(DEPLOY / "ota-rollback.sh"), "--recover-interrupted", str(home / "empty-staging")]

        def run():
            return subprocess.run(cmd, env=dict(os.environ, GATEWAY_HOME=str(home)), capture_output=True)

        self.assertNotEqual(run().returncode, 0)
        write(home / "config/runtime/apps/monitor.json", b'{"runtimeMode":"gateway"}')
        guard = module("runtime-upgrade-guard")
        with patch.object(sys, "argv", ["guard", "station-claim", str(home), "--require-app"]), \
             self.assertRaises(SystemExit) as rc:
            guard.main(production=home)
        self.assertEqual(rc.exception.code, 10)
        write(home / "config/runtime/apps/monitor.json", b"corrupt")
        self.assertNotEqual(run().returncode, 0)

    def test_startup_fenced_during_prepared(self):
        f = Fixture(self.root)
        j = f.start()
        startup = f.journal()

        @contextlib.contextmanager
        def shared_lock():
            with (self.root / "lock").open("a+") as stream:
                fcntl.flock(stream, fcntl.LOCK_EX | fcntl.LOCK_NB)
                yield

        j.lock = startup.lock = shared_lock
        unit = "agc-avc@control.service"
        before = startup.admit(unit, stamp=True, arm=True)
        permit = j.apply("preview", "T", self.owner, "ticket-a")["permit"]
        reached = threading.Event()
        release = threading.Event()
        errors = []

        def health(units, generation, wait):
            if P.load(f.target) == f.m["transitions"]["T"]["after"]:
                reached.set()
                self.assertTrue(release.wait(5))
            return True

        j.health = health

        def commit():
            try:
                j.apply("commit", "T", self.owner, "ticket-a", permit, "adjust limit")
            except Exception as error:
                errors.append(error)

        thread = threading.Thread(target=commit)
        thread.start()
        try:
            self.assertTrue(reached.wait(5))
            with startup.db() as db:
                self.assertIsNotNone(startup.pending(db))
            self.assertEqual(startup.watchdog_set()[1], 2)  # read-only observation is not admission
            with patch.object(J.subprocess, "run") as enable, self.assertRaises(BlockingIOError):
                startup.dispatch(unit, "start", before)
            enable.assert_not_called()
            with self.assertRaises(BlockingIOError):
                startup.admit()
        finally:
            release.set()
            thread.join(5)
        self.assertFalse(errors)
        self.assertFalse(thread.is_alive())
        startup.admit()
        with patch.object(J.subprocess, "run") as enable, self.assertRaisesRegex(ValueError, "generation changed"):
            startup.dispatch(unit, "start", before)
        enable.assert_not_called()
        app = str(f.home / "config/runtime/apps/control.json")
        process_args = ("AgcAvcController", app, "", P.digest(Path(app)), "coord", "test-node", "1",
                        f.home / "bin/AgcAvcController", [b"--app-config", os.fsencode(app)])
        with self.assertRaisesRegex(ValueError, "stale systemd startup handoff"):
            startup.admit_process(*process_args)
        fresh = startup.admit(unit, stamp=True, arm=True)
        def enable(*args, **kwargs):
            with J.activation_fence(f.home):   # child takes shared fence and its own production lock
                startup.admit_process(*process_args)
                with self.assertRaises(BlockingIOError), J.activation_fence(f.home, exclusive=True):
                    self.fail("commit entered child initialization")
        with patch.object(J.subprocess, "run", side_effect=enable) as enabled:
            startup.dispatch(unit, "start", fresh)
        enabled.assert_called_once()

    def test_watchdog_requires_current_boot_and_approved_generation(self):
        (self.root / "data").mkdir()
        self.supervisor = Supervisor(self.root, self.root / "run")
        def health(wait=False):
            return J._system_health([], 2, wait, self.root, self.root / "status", self.root / "run")
        sig = dict(status="healthy", consecutiveFailures=0, checkedAtEpoch=int(time.time()),
                   bootId=J.boot(), approvedGeneration=2)
        for changes, accepted in (({}, True), ({"bootId":"old"}, False), ({"approvedGeneration":1}, False),
                                  ({"approvedGeneration":True}, False), ({"checkedAtEpoch":0}, False)):
            with patch.object(J, "protected"), patch.object(J, "load", return_value=dict(sig, **changes)):
                self.assertEqual(health()[0], accepted)
        first = dict(sig, approvedGeneration=1)
        with patch.object(J, "protected"), patch.object(J, "load", side_effect=[first, sig]), patch.object(J.time, "sleep"):
            self.assertTrue(health(wait=True)[0])

    def test_unbound_unit_directives_and_device_config(self):
        f = Fixture(self.root, "ccu")
        path = f.home / "units/modbus-rtu@field.service"
        original = path.read_text()
        for text in (
            original + "  ExecStart=/usr/bin/true\n",
            original + "[Unit]\nWants=mqtt-driver@other.service\n",
            original.replace("/apps/field.json", "/apps/unbound.json"),
        ):
            write(path, text.encode())
            f.m["artifacts"][str(path.relative_to(f.home))] = P.digest(path)
            f.sign()
            with self.assertRaises(ValueError):
                P.approved(f.home, P.load(f.pin), True)
        write(path, original.encode())
        f.m["artifacts"][str(path.relative_to(f.home))] = P.digest(path)
        write(f.home / "config/runtime/devices/field.json", P.serial({"mqtt": {"enabled": True}}))
        f.m["runtimeSha256"] = P.tree(f.home / "config/runtime")
        f.sign()
        with self.assertRaises(ValueError):
            P.approved(f.home, P.load(f.pin), True)

    def test_mixed_package_and_in_process_capabilities(self):
        f = Fixture(self.root)
        rt = f.home / "config/runtime"
        p = rt / "apps/monitor.json"
        orig = P.load(p)
        for path in (
            ("mqtt", "enabled"),
            ("systemMonitor", "directMaintenance", "enabled"),
            ("systemMonitor", "recordingTransfer", "enabled"),
            ("systemMonitor", "cellular", "enabled"),
            ("localDisplay", "enabled"),
        ):
            a = copy.deepcopy(orig)
            d = a
            for k in path[:-1]:
                d = d.setdefault(k, {})
            d[path[-1]] = True
            write(p, P.serial(a))
            f.m["runtimeSha256"] = P.tree(rt)
            f.sign()
            with self.assertRaises(ValueError):
                P.approved(f.home, P.load(f.pin), True)
        write(p, P.serial(orig))
        f.m["runtimeSha256"] = P.tree(rt)
        f.sign()
        f.pin.write_text("{}")
        with self.assertRaises(ValueError):
            P.approved(f.home, P.load(f.pin), True)
        f.sign()
        write(f.home / "bin/EventStore", b"experimental")
        with self.assertRaises(ValueError):
            P.approved(f.home, P.load(f.pin), True)

    def test_apply_guard_and_restart_replay(self):
        f = Fixture(self.root)
        j = f.start()
        pr = j.apply("preview", "T", self.owner, "L3")["permit"]
        r = j.apply("commit", "T", self.owner, "L3", pr, "approved onsite")
        self.assertEqual(r["state"], "healthy")
        # Invoke the actual upgrade-guard entry point; substitute only the fixture witness and OS interfaces.
        guard = module("runtime-upgrade-guard")
        with patch.object(J, "Journal", return_value=j), \
             patch.object(sys, "argv", ["guard", "station-unit", str(f.home), "agc-avc@control.service"]), \
             self.assertRaises(SystemExit) as result:
            guard.main(production=f.home)
        self.assertEqual(result.exception.code, 0)
        j = f.journal()
        self.assertEqual(j.status(self.owner, r["transactionId"])["state"], "healthy")
        with self.assertRaises(ValueError):
            j.status("b" * 64, r["transactionId"])
        with self.assertRaises(ValueError):
            j.apply("commit", "T", self.owner, "L3", pr, "replay")
        with self.assertRaises(ValueError):
            j.enroll()
        original = f.target.read_bytes()
        f.target.write_bytes(P.serial(f.m["transitions"]["T"]["before"]))
        with self.assertRaises(ValueError):
            j.admit()
        f.target.write_bytes(original)
        j.admit()
        write(f.home / "data/runtime-upgrade-stop", b"locked")
        with self.assertRaises(ValueError):
            j.admit()

    def test_lifecycle_invalidates_permits(self):
        f = Fixture(self.root)
        j = f.start()
        for state in ("starting", "degraded", "recovering"):
            pr = j.apply("preview", "T", self.owner, "L3")["permit"]
            j.lifecycle(state, 0)
            with self.assertRaises(ValueError):
                j.apply("commit", "T", self.owner, "L3", pr, "before ready")
            j.lifecycle("ready", int(time.time()) + 100)
            with self.assertRaises(ValueError):
                j.apply("commit", "T", self.owner, "L3", pr, "stale preview")
        self.assertEqual(P.load(f.target), f.m["transitions"]["T"]["before"])

    def test_health_rollback_and_recovery_digest(self):
        f = Fixture(self.root)
        j = f.start()
        pr = j.apply("preview", "T", self.owner, "L3")["permit"]
        f.healthy = lambda units: (
            P.load(f.target) == f.m["transitions"]["T"]["before"],
            "fixture watchdog stale after replacement",
        )
        with self.assertRaisesRegex(ValueError, "post-apply health"):
            j.apply(
                "commit", "T", self.owner, "L3", pr, "replace sensor Bearer syntheticSecret token=TOPSECRET"
            )
        j = f.journal()
        j.admit()
        self.assertEqual(P.load(f.target), f.m["transitions"]["T"]["before"])
        with j.db() as db:
            self.assertEqual(tuple(db.execute("SELECT g,state FROM node").fetchone()), (3, "degraded"))
            x = db.execute("SELECT * FROM tx").fetchone()
            self.assertEqual(x["status"], "rolled-back")
            a = db.execute("SELECT * FROM tx_approval WHERE tx_id=?", (x["id"],)).fetchone()
            self.assertIn("replace sensor", a["reason"])
            self.assertEqual(a["ticketId"], "L3")
            self.assertEqual((a["approvedGeneration"], a["targetSha256"]), (2, x["after_sha"]))
            events = dict(db.execute("SELECT phase,reason FROM tx_event WHERE tx_id=?", (x["id"],)))
            self.assertIn("post-apply health failed", events["rolled-back"])
            self.assertIn("fixture watchdog stale after replacement", events["rolled-back"])
            self.assertIn("apply-failed", events)
            dump = " ".join(db.iterdump())
            self.assertNotIn("syntheticSecret", dump)
            self.assertNotIn("TOPSECRET", dump)
            with self.assertRaises(ValueError):
                j.rollback(db, f.m, x)
        with self.assertRaises(ValueError):
            j.enroll()

    def test_restart_on_both_sides_of_baseline_publish(self):
        for published in (False, True):
            with self.subTest(published=published):
                f = Fixture(self.root / str(published))
                j = f.start()
                pr = j.apply("preview", "T", self.owner, "once")["permit"]
                original = J.atomic

                def power_loss(path, data, *args):
                    if path == j.root / "baseline.json":
                        if published:
                            original(path, data, *args)
                        raise SystemExit("simulated crash at baseline publication")
                    original(path, data, *args)

                with patch.object(J, "atomic", side_effect=power_loss), self.assertRaises(SystemExit):
                    j.apply("commit", "T", self.owner, "once", pr, "reviewed fixture change")
                restart = f.journal()
                with self.assertRaisesRegex(ValueError, "recovery required"):
                    restart.admit()
                restart.recover()
                restart.admit()
                self.assertEqual(P.load(f.target), f.m["transitions"]["T"]["before"])
                with restart.db() as db:
                    self.assertEqual(
                        tuple(db.execute("SELECT g,state FROM node").fetchone()), (3, "degraded")
                    )
                    self.assertIsNotNone(
                        db.execute("SELECT id FROM tickets WHERE id=?", ("once",)).fetchone()
                    )

    def test_prepared_process_exit_around_target_rename(self):
        for after in (False, True, "open"):
            f = Fixture(self.root / str(after))
            j = f.start()
            permit = j.apply("preview", "T", self.owner, "crash")["permit"]
            pid = os.fork()
            if pid == 0:
                replace, create = os.replace, os.open
                def opened(path, flags, *args, **kwargs):
                    fd = create(path, flags, *args, **kwargs)
                    if after == "open" and Path(path).name.startswith(".station-tx-"):
                        os._exit(67)
                    return fd
                def interrupt(src, dst):
                    if Path(dst) == f.target:
                        if after:
                            replace(src, dst)
                        os._exit(67)
                    replace(src, dst)
                with patch.object(os, "replace", interrupt), patch.object(os, "open", opened):
                    j.apply("commit", "T", self.owner, "crash", permit, "rename interruption")
                os._exit(68)
            self.assertEqual(os.waitpid(pid, 0)[1], 67 << 8)
            j = f.journal()
            with j.db() as db:
                tx = j.pending(db)
                stage = j.stage(tx["id"])
                self.assertEqual(stage.exists(), after is not True)
                if after == "open":
                    self.assertEqual(stage.stat().st_size, 0)
            sibling = stage.with_name(stage.name + "-foreign")
            write(sibling, b"unrelated")
            unknown = f.target.parent / ".station-unknown"
            write(unknown, b"unrelated")
            with self.assertRaisesRegex(ValueError, "another runtime tree"):
                j.recover()
            self.assertEqual(unknown.read_bytes(), b"unrelated")
            unknown.unlink()
            j.recover()
            self.assertFalse(stage.exists())
            self.assertEqual(sibling.read_bytes(), b"unrelated")
            self.assertEqual(P.tree(j.rt), f.m["runtimeSha256"])
            self.assertEqual(j.status(self.owner, tx["id"])["state"], "rolled-back")

    def test_cold_enrollment_exit_before_baseline_publication(self):
        for point in ("open", "sync", "replace", "pre-commit", "post-commit"):
            f = Fixture(self.root / point)
            j = f.journal()
            pid = os.fork()
            if pid == 0:
                create, replace = os.open, os.replace
                def opened(path, flags, *args, **kwargs):
                    fd = create(path, flags, *args, **kwargs)
                    if point == "open" and Path(path).parent == j.root:
                        os._exit(77)
                    return fd
                def interrupt(src, dst):
                    if Path(dst) == j.root / "baseline.json":
                        if point == "replace":
                            replace(src, dst)
                        os._exit(77)
                    replace(src, dst)
                if point.endswith("commit"):
                    connect = J.sqlite3.connect
                    class CrashConnection(J.sqlite3.Connection):
                        def commit(self):
                            if point == "post-commit":
                                super().commit()
                            os._exit(77)
                    def connection(*args, **kwargs):
                        if kwargs.get("uri"):
                            kwargs["factory"] = CrashConnection
                        return connect(*args, **kwargs)
                    with patch.object(J.sqlite3, "connect", connection):
                        j.enroll()
                with patch.object(os, "open", opened), patch.object(os, "replace", interrupt):
                    j.enroll()
                os._exit(78)
            self.assertEqual(os.waitpid(pid, 0)[1], 77 << 8)
            if point == "post-commit":
                with self.assertRaises(ValueError):
                    j.admit()
            f.m["expiresAt"] += 1
            f.sign()
            with self.assertRaisesRegex(ValueError, "initialization approval"):
                j.enroll()
            f.m["expiresAt"] -= 1
            f.sign()
            unknown = j.root / ".enroll-unknown"
            write(unknown, b"unrelated")
            with self.assertRaisesRegex(ValueError, "unexpected runtime data"):
                j.enroll()
            self.assertEqual(unknown.read_bytes(), b"unrelated")
            unknown.unlink()
            f.journal().enroll()
            with j.db() as db:
                self.assertEqual(db.execute("SELECT count(*) FROM node").fetchone()[0], 1)
                self.assertEqual(db.execute("SELECT state FROM enrollment").fetchone()[0], "enrolled")
            self.assertEqual(list(j.root.iterdir()), [j.root / "baseline.json"])

    def test_cold_enrollment_resumes_only_matching_intent(self):
        f = Fixture(self.root)
        j = f.journal()
        original = J.atomic
        def interrupt(path, data, *args):
            original(path, data, *args)
            raise SystemExit("baseline persisted")
        with patch.object(J, "atomic", interrupt), self.assertRaises(SystemExit):
            j.enroll()
        with j.db() as db:
            self.assertEqual(db.execute("SELECT state FROM enrollment").fetchone()[0], "initializing")
            self.assertEqual(db.execute("SELECT count(*) FROM node").fetchone()[0], 0)
        f.m["expiresAt"] += 1
        f.sign()
        with self.assertRaisesRegex(ValueError, "initialization approval"):
            j.enroll()
        f.m["expiresAt"] -= 1
        f.sign()
        f.journal().enroll()
        j.admit()
        with j.db() as db:
            self.assertEqual(db.execute("SELECT state FROM enrollment").fetchone()[0], "enrolled")
            self.assertEqual(db.execute("SELECT count(*) FROM node").fetchone()[0], 1)
        with self.assertRaises(ValueError):
            j.enroll()

    def test_watchdog_requires_both_live_unexpired_permits(self):
        f = Fixture(self.root)
        j = f.start()
        self.assertFalse(J.ups_blocked(j.home, j.ups_run))
        with patch.object(J.time, "monotonic_ns", return_value=time.monotonic_ns() + 3_000_000_000):
            self.assertTrue(J.ups_blocked(j.home, j.ups_run))
        with patch.object(J, "boot", return_value="00000000-0000-4000-8000-000000000aaa"):
            self.assertTrue(J.ups_blocked(j.home, j.ups_run))
        disk = j.home / "data" / J.UPS_PERMIT
        disk.write_bytes(disk.read_bytes().replace(b" 1\n", b" 0\n"))
        self.assertTrue(J.ups_blocked(j.home, j.ups_run))
        disk.unlink()
        self.assertTrue(J.ups_blocked(j.home, j.ups_run))
        f.supervisor.refresh()
        f.supervisor.fd.close()
        self.assertTrue(J.ups_blocked(j.home, j.ups_run))

    def test_diagnostics_are_not_station_readiness(self):
        for role in P.ROLES:
            f = Fixture(self.root / role, role)
            j = f.journal()
            (j.rt / "station/safety-profile.conf").unlink()
            f.m["runtimeSha256"] = P.tree(j.rt)
            f.sign()
            with self.assertRaisesRegex(ValueError, "safety profile missing"):
                P.approved(f.home, P.load(f.pin), package=True)
            j.enroll()
            self.assertTrue(J.ups_blocked(f.home, j.ups_run))
            unit = "system-monitor@monitor.service"
            stamp = j.admit(unit, stamp=True)
            with patch.object(J.subprocess, "run") as manager:
                with self.assertRaisesRegex(ValueError, "restart refused"):
                    j.dispatch(unit, "restart", stamp)
                with self.assertRaisesRegex(ValueError, "interlock"):
                    j.dispatch(unit, "start", stamp)
                manager.assert_not_called()
                j.diagnose(unit, stamp)
                manager.assert_called_once()
            f.supervisor = Supervisor(j.home, j.ups_run)
            with self.assertRaisesRegex(ValueError, "safety profile missing"):
                j.lifecycle("ready", 0)
            with j.db() as db:
                self.assertEqual(db.execute("SELECT state FROM node").fetchone()[0], "degraded")
        f = Fixture(self.root / "unready")
        j = f.start()
        f.supervisor.refresh(False)
        with self.assertRaisesRegex(ValueError, "not ready"):
            j.lifecycle("ready", 0)

    def test_crash_recovery_object_binding(self):
        f = Fixture(self.root)
        j = f.start()
        pr = j.apply("preview", "T", self.owner, "L3")["permit"]
        real = J.atomic

        def crash(path, data, *args):
            real(path, data, *args)
            if path == f.target:
                raise SystemExit("simulated power failure after replacement")

        with patch.object(J, "atomic", side_effect=crash), self.assertRaises(SystemExit):
            j.apply("commit", "T", self.owner, "L3", pr, "power-loss")
        j = f.journal()
        with self.assertRaises(ValueError):
            j.admit()
        forward = f.target.read_bytes()
        write(f.target, b"other-package")
        with self.assertRaises(ValueError):
            j.recover()
        with j.db() as db:
            self.assertIn(
                "unknown target state",
                db.execute("SELECT reason FROM tx_event WHERE phase='recovery-blocked'").fetchone()[0],
            )
        self.assertEqual(f.target.read_bytes(), b"other-package")
        write(f.target, forward)
        j.recover()
        j.admit()
        self.assertEqual(P.load(f.target), f.m["transitions"]["T"]["before"])
        with self.assertRaises(ValueError):
            j.recover()

    def test_consumed_ticket_on_new_object_after_restart(self):
        f = Fixture(self.root)
        t = copy.deepcopy(f.m["transitions"]["T"])
        t["before"], t["after"] = dict(t["after"]), dict(t["after"])
        t["after"]["operatingLimitKw"] = 10
        t["generation"] = 4
        t["rollbackGeneration"] = 5
        f.m["transitions"]["next"] = t
        f.sign()
        j = f.start()
        pr = j.apply("preview", "T", self.owner, "L3")["permit"]
        j.apply("commit", "T", self.owner, "L3", pr, "first")
        j = f.journal()
        with self.assertRaisesRegex(ValueError, "already consumed"):
            j.apply("preview", "next", self.owner, "L3")
        self.assertIn("permit", j.apply("preview", "next", self.owner, "fresh-L3"))

    def test_missing_or_replaced_window(self):
        f = Fixture(self.root)
        j = f.start()
        pr = j.apply("preview", "T", self.owner, "L3")["permit"]
        j.isolation = lambda n: "different-window"
        with self.assertRaises(ValueError):
            j.apply("commit", "T", self.owner, "L3", pr, "stale")

    def test_protected_fields_and_cross_object(self):
        for key in ("nodeProfile", "allowV1Listener", "allowedV2Routes", "trustRoot", "safetyEnabled"):
            f = Fixture(self.root / key)
            f.m["transitions"]["T"]["after"][key] = True
            f.sign()
            j = f.start()
            with self.assertRaises(ValueError):
                j.apply("preview", "T", self.owner, "L3")
        f = Fixture(self.root / "wrong")
        j = f.start()
        permit = j.apply("preview", "T", self.owner, "L3")["permit"]
        with self.assertRaises(ValueError):
            j.apply(
                "commit",
                "T",
                self.owner,
                "L3",
                permit,
                "other",
                ("coord", "test-node", "1", "control-group-limit", "another"),
            )


if __name__ == "__main__":
    if sys.argv[1:2] == ["--seed"]:
        Fixture(Path(sys.argv[2]), sys.argv[3]).start()
    elif sys.argv[1:2] in (["--guard"], ["--state"]):
        # No host systemd, /etc, /opt or witness. Production C++ dispatch and the journal are real.
        base = Path(sys.argv[2])
        obj = Fixture.__new__(Fixture)
        obj.home = base / "image"
        obj.pin = base / "approval.json"
        obj.witness = base / "witness.db"
        obj.healthy = lambda units: True
        if sys.argv[1] == "--state" or sys.argv[3] not in ("station-list", "station-check"):
            obj.supervisor = Supervisor(obj.home, obj.home / "run")
        if sys.argv[1] == "--state":
            state = sys.argv[3]
            obj.journal().lifecycle(state, int(time.time()) + 200 if state == "ready" else 0)
            sys.exit(0)
        with patch.object(J, "Journal", return_value=obj.journal()):
            try:
                sys.exit(P.decision(obj.home, sys.argv[3][8:], sys.argv[5:]))
            except (ValueError, RuntimeError) as err:
                print(str(err), file=sys.stderr)
                sys.exit(2)
    else:
        unittest.main()
