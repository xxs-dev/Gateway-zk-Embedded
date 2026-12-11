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


class Fixture:
    def __init__(self, root, role="coord"):
        self.home = root / "image"
        self.pin = root / "approval.json"
        self.witness = root / "witness.db"
        rt = self.home / "config/runtime"
        names = P.ROLES[role][0] | ({"modbus-rtu@"} if role == "ccu" else set())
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
                    "[Service]\nExecStartPre=/usr/bin/python3 /opt/modbus-gateway/bin/runtime-upgrade-guard.py station-unit /opt/modbus-gateway %n\nExecStart=/opt/modbus-gateway/"
                    + binary
                    + (
                        " --config /opt/modbus-gateway/config/runtime/devices/field.json"
                        if f in P.FIELD
                        else ""
                    )
                    + (
                        " --app-config /opt/modbus-gateway/config/runtime/apps/"
                        + u.split("@")[1][:-8]
                        + ".json"
                        if f.endswith("@")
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
            health=lambda units: self.healthy(units),
            lock=contextlib.ExitStack,
            unit_check=lambda home, units: None,
            isolation=lambda node: "test-window",
        )

    def start(self):
        j = self.journal()
        j.enroll()
        j.lifecycle("ready", int(time.time()) + 200)
        return j


class Cases(unittest.TestCase):
    def setUp(self):
        self.temp = tempfile.TemporaryDirectory()
        self.addCleanup(self.temp.cleanup)
        self.root = Path(self.temp.name)
        self.owner = "a" * 64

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
                "gateway-cellular.service",
                "compute-engine@control.service",
                "event-store.service",
                "system-monitor@other.service",
                "LocalDisplayQtEms",
            ):
                with self.assertRaises(ValueError):
                    j.admit(u)
            f.m["nodeProfile"] = "unknown"
            f.sign()
            with self.assertRaises(ValueError):
                j.admit()
        old = self.root / "old"
        write(old / "config/runtime/apps/test.json", b'{"runtimeMode":"ems"}')
        self.assertFalse(P.station_claim(old, self.root / "no-db", self.root / "no-pin"))
        for role in ("", "all-in-one"):
            write(old / "config/runtime/apps/test.json", P.serial({"nodeProfile": role}))
            self.assertFalse(P.station_claim(old, self.root / "no-db", self.root / "no-pin"))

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
                "import os, sys\nos.execv(sys.executable, [sys.executable, '-B', "
                + repr(str(Path(__file__).resolve()))
                + ", '--guard', "
                + repr(str(f.home.parent))
                + "] + sys.argv[1:])\n"
            ).encode(),
        )
        env = dict(os.environ, GATEWAY_HOME=str(f.home))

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
        with (
            patch.object(J, "Journal", return_value=j),
            patch.object(sys, "argv", ["guard", "station-unit", str(f.home), "agc-avc@control.service"]),
            self.assertRaises(SystemExit) as result,
        ):
            guard.main()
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
        f.healthy = lambda units: P.load(f.target) == f.m["transitions"]["T"]["before"]
        with self.assertRaisesRegex(ValueError, "post-apply health"):
            j.apply("commit", "T", self.owner, "L3", pr, "test")
        j = f.journal()
        j.admit()
        self.assertEqual(P.load(f.target), f.m["transitions"]["T"]["before"])
        with j.db() as db:
            self.assertEqual(tuple(db.execute("SELECT g,state FROM node").fetchone()), (3, "degraded"))
            x = db.execute("SELECT * FROM tx").fetchone()
            self.assertEqual(x["status"], "rolled-back")
            with self.assertRaises(ValueError):
                j.rollback(db, f.m, x)
        with self.assertRaises(ValueError):
            j.enroll()

    def test_crash_recovery_object_binding(self):
        f = Fixture(self.root)
        j = f.start()
        pr = j.apply("preview", "T", self.owner, "L3")["permit"]
        real = J.atomic

        def crash(path, data):
            real(path, data)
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
