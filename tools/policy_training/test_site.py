import copy
import importlib.util
import io
import json
from pathlib import Path
import tarfile
import unittest
import zipfile

from site_limits import loads, validate
from site_teacher import (evaluate, resetHardwareLockout, State, RULE_ONLY, STOP_REQUIRED, NO_AUTH, UNKNOWN_WRITE,
                          VOLTAGE_HIGH, VOLTAGE_LOW, HARDWARE_LOCKOUT, WAITING_FOR_START, START_ELIGIBLE,
                          MISSING_INPUT, MISSING_AUTHORITY, WRITE_UNCERTAIN, SAMPLE_NOT_NEW)

HERE = Path(__file__).parent
RAW = (HERE / "site_trueExport.json").read_bytes()


def module(name):
    spec = importlib.util.spec_from_file_location(name, HERE.parents[1] / "deploy" / (name+".py"))
    helper = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(helper)
    return helper


class Limits(unittest.TestCase):
    def test_closed(self):
        d = loads(RAW)
        for group in [""] + [k for k in d if isinstance(d[k], dict)]:
            for key in list((d[group] if group else d)) + ["extra"]:
                changed = copy.deepcopy(d)
                section = changed[group] if group else changed
                if key == "extra":
                    section[key] = "active"
                else:
                    del section[key]
                with self.assertRaises(ValueError):
                    validate(changed)

    def test_tokens(self):
        for raw in [RAW+b"{}", RAW+b" "*32768, RAW+b"\xff", b"["*5000+b"]"*5000,
                    RAW.replace(b'"format": 1', b'"format":1,"format":1')]:
            with self.assertRaises(ValueError):
                loads(raw)
        for token in ["NaN", "Infinity", "1e999", "true", '"17"', "17.0", "-1", "4294967296"]:
            with self.assertRaises(ValueError):
                loads(RAW.replace(b'"revision": 17', ('"revision": '+token).encode()))

    def test_cross_constraints(self):
        for key, bad in [("soc.socMin", 10.5), ("soc.maxSpread", 11), ("voltage.uChargeMin", 238),
                         ("voltage.uHighExit", 242.6), ("voltage.uDeepLow", 205), ("s1.boostStepKw", 1),
                         ("s2.gainAlert", .4), ("s2.stepKw", [1, .2]), ("s4.mode", "active"),
                         ("s3.windowMin", 10), ("s5.reserveSoc", 99), ("s6.maintenanceKw", 31),
                         ("capacity.gridUseKva", 23.4), ("capacity.qMode", "active"),
                         ("tariff.price", [0, 2, 1, 4]), ("tariff.segments", [[0, 1000, 1], [999, 1440, 2]]),
                         ("adaptive.enabled", True), ("adaptive.crossMax", 4)]:
            d = loads(RAW)
            group, name = key.split(".")
            d[group][name] = bad
            with self.subTest(key=key), self.assertRaises(ValueError):
                validate(d)

    def test_adaptive_requires_approval(self):
        requested, approved = loads(RAW), loads(RAW)
        self.assertFalse(requested["adaptive"]["enabled"])
        requested["adaptive"]["enabled"] = True
        with self.assertRaises(ValueError):
            validate(requested, approved)
        approved["adaptive"]["enabled"] = True
        self.assertTrue(validate(requested, approved)["adaptive"]["enabled"])
        self.assertFalse(loads(RAW, approved)["adaptive"]["enabled"])

    def test_authority(self):
        approved = loads(RAW)
        for key in ["periodMs", "machineCode", "siteId", "bindingVersion"]:
            d = loads(RAW)
            d[key] += 1 if type(d[key]) is int else "x"
            with self.assertRaises(ValueError):
                validate(d, approved)
        for name, value in [("dcFactor", .96), ("qMarginKvar", 0), ("rampPhaseKw", 3), ("chargeKw", 40)]:
            d = loads(RAW)
            d["capacity"][name] = value
            with self.assertRaises(ValueError):
                validate(d, approved)
        d = loads(RAW)
        d["weight"][0] = 0
        with self.assertRaises(ValueError):
            validate(d)


class Safety(unittest.TestCase):
    def setUp(self):
        self.d = loads(RAW)
        self.x = [0]*54
        self.x[15:18] = self.x[24:27] = [230]*3
        self.x[39:49] = [80, 80, 500, 500]+[200]*6
        self.x[51] = self.x[53] = 1
        self.s = State()
        self.time = 0

    def tick(self, **flags):
        self.time += 1
        return evaluate(self.d, self.x, self.s, self.time, **flags)

    def test_latches(self):
        for lo, hi, expected in ((10, 11, 0), (10.4, 11, 0), (10.5, 11, 7.5), (12, 12, 30)):
            self.x[39:41] = [hi, lo]
            self.assertEqual(self.tick().discharge, expected)
        for high, expected in ((98, 0), (97.6, 0), (97.5, 15), (97, 30)):
            self.x[39:41] = [97, high]
            self.assertEqual(self.tick().charge, expected)
        self.x[39:41] = [9, 99]
        self.assertEqual(self.tick().status, STOP_REQUIRED)

    def test_circles_and_battery(self):
        self.x[41:47] = [600, 500, 20, 30, 30, 20]
        self.assertEqual(self.tick().gross_charge, 9.5)
        self.assertEqual(self.tick().gross_discharge, 9.5)
        self.x[43:47] = [200]*4
        self.d["capacity"]["rampPhaseKw"] = 12
        self.x[0], self.x[3] = 10, 13.7
        self.assertAlmostEqual(self.tick().hi[0], 8.4)
        self.x[0], self.x[3] = 0, 22.9
        self.assertEqual(self.tick().hi[0], 0)
        self.x[3] = 22.91
        self.assertEqual(self.tick().status, STOP_REQUIRED)
        self.x[3], self.x[21], self.x[33] = 0, 23.1, 23.1
        self.assertEqual(self.tick().status, STOP_REQUIRED)

    def test_voltage(self):
        for u in (198, 255):
            self.x[24] = u
            self.assertEqual(self.tick().status, STOP_REQUIRED)
            self.x[24] = 230
            for _ in range(4):
                self.assertEqual(self.tick().status, STOP_REQUIRED)
            self.assertEqual(self.tick().status, RULE_ONLY)
        self.x[24:27] = [208, 245, 227]
        self.assertLess(self.tick().request[0], 0)

    def wait_for_start(self):
        for i in range(1, 6):
            result = self.tick()
            self.assertEqual(result.status, STOP_REQUIRED)
            self.assertEqual(result.steps, (0, 0, 0))
            self.assertEqual(self.s.healthy, i)
            self.assertEqual(result.startEligible, i == 5)
            self.assertTrue(result.reasons & (START_ELIGIBLE if i == 5 else WAITING_FOR_START))

    def test_stopped_voltage_window(self):
        for phase in range(3):
            for value in (198, 204.9, 250.1, 254.9, 255):
                self.s = State()
                self.x[51] = 0
                self.x[24:27] = [230]*3
                self.x[24+phase] = value
                for _ in range(6):
                    result = self.tick()
                    self.assertFalse(result.startEligible)
                    self.assertTrue(result.reasons & (VOLTAGE_LOW if value < 205 else VOLTAGE_HIGH))
                    self.assertEqual(self.s.healthy, 0)
                self.x[24+phase] = 205 if value < 205 else 250
                self.wait_for_start()
                self.assertTrue(self.tick().startEligible)
                self.x[51] = 1
                result = self.tick()
                self.assertEqual(result.status, RULE_ONLY)
                self.assertFalse(result.startEligible)
                self.assertLessEqual(max(map(abs, result.steps)), self.d["capacity"]["rampPhaseKw"]*10)

    def test_start_permission_expires(self):
        self.x[51] = 0
        self.wait_for_start()
        self.x[25] = 250.1
        self.assertFalse(self.tick().startEligible)
        self.x[25] = 230
        self.wait_for_start()
        self.assertTrue(self.tick(valid=False).reasons & MISSING_INPUT)
        self.wait_for_start()
        self.assertTrue(self.tick(authorized=False).reasons & MISSING_AUTHORITY)
        self.wait_for_start()
        self.time += 2*self.d["periodMs"]
        self.wait_for_start()
        self.x[30] = .01
        self.assertFalse(self.tick().startEligible)
        self.x[30] = 0
        self.wait_for_start()

    def test_trigger_sample_cannot_be_reused(self):
        for offset in (0, -1):
            self.x[24] = 255
            self.assertEqual(self.tick().status, STOP_REQUIRED)
            self.assertEqual(self.s.last, self.time)
            self.x[24] = 230
            repeat = evaluate(self.d, self.x, self.s, self.time+offset)
            self.assertTrue(repeat.reasons & SAMPLE_NOT_NEW)
            self.assertEqual((self.s.last, self.s.healthy), (self.time, 0))
            for _ in range(4):
                self.assertEqual(self.tick().status, STOP_REQUIRED)
            self.assertEqual(self.tick().status, RULE_ONLY)

    def test_manual_clear_only(self):
        def clear(**flags):
            self.time += 1
            return resetHardwareLockout(self.d, self.x, self.s, self.time, **flags)
        self.x[52] = 1
        self.assertTrue(self.tick().reasons & HARDWARE_LOCKOUT)
        self.x[51] = 0
        self.assertFalse(clear())
        self.x[52] = 0
        for _ in range(10):
            result = self.tick()
            self.assertTrue(self.s.hardwareLockout and result.reasons & HARDWARE_LOCKOUT)
            self.assertFalse(result.startEligible)
            self.assertEqual(result.steps, (0, 0, 0))
        self.assertFalse(resetHardwareLockout(self.d, self.x, self.s, self.time))
        self.assertFalse(clear(valid=False))
        self.assertFalse(clear(authorized=False))
        self.x[24] = 251
        self.assertFalse(clear())
        self.x[24] = 230
        self.assertTrue(clear())
        self.assertFalse(self.s.hardwareLockout)
        self.wait_for_start()
        self.x[51] = 1
        self.assertEqual(self.tick().status, RULE_ONLY)
        self.x[52], self.x[53] = 1, 0
        self.assertTrue(self.tick().reasons & WRITE_UNCERTAIN)
        self.x[51:54] = [0, 0, 1]
        self.assertFalse(clear())
        self.assertEqual(self.tick().status, UNKNOWN_WRITE)

    def test_export(self):
        self.x[:3] = [-7.02]*3
        self.x[24] = 236.2
        self.assertGreater(self.tick().request[3], 0)
        self.d = loads((HERE / "site_highOnly.json").read_bytes())
        self.assertEqual(self.tick().request[3], 0)
        self.d = loads(RAW)
        self.x[9:12] = self.x[18:21] = self.x[30:33] = [-7]*3
        self.assertEqual(self.tick().request[3], 0)

    def test_slow(self):
        self.d["enabled"] = [False, True, False, False, False, False]
        self.x[15] = 240
        r = self.tick()
        self.assertEqual(sum(r.steps), 0)
        self.assertGreater(r.steps[0], 0)
        self.assertEqual(self.tick(slow=1, sequence=2).steps, (0, 0, 0))
        self.assertEqual(self.tick(sequence=2).steps, (0, 0, 0))

    def test_freeze(self):
        self.assertEqual(self.tick(authorized=False).status, NO_AUTH)
        self.assertEqual(self.tick(valid=False).status, STOP_REQUIRED)
        self.x[53] = 0
        self.assertEqual(self.tick().status, UNKNOWN_WRITE)
        self.x[53] = 1
        self.assertEqual(self.tick().status, UNKNOWN_WRITE)

    def test_reconfigure(self):
        self.x[39:41] = [10, 11]
        self.tick()
        self.d["revision"] += 1
        self.d["soc"]["socLowRelease"] = 10.2
        self.x[39] = 10.3
        for _ in range(4):
            self.assertEqual(self.tick().status, STOP_REQUIRED)
        self.assertEqual(self.tick().gross_discharge, 0)
        self.assertEqual(self.tick().gross_discharge, 0)
        self.x[39] = 11
        self.assertGreater(self.tick().gross_discharge, 0)


class Deployment(unittest.TestCase):
    def test_archive(self):
        guard = module("runtime-upgrade-guard")
        for name in ["../manifest.json", "other", "models/model.ebdt", "manifest.json"]:
            raw = io.BytesIO()
            with zipfile.ZipFile(raw, "w") as package:
                package.writestr(name, b"bad")
            with self.assertRaises(ValueError):
                guard.site_read_archive(raw.getvalue())
        raw = io.BytesIO()
        with tarfile.open(fileobj=raw, mode="w:gz") as package:
            link = tarfile.TarInfo("manifest.json")
            link.type = tarfile.SYMTYPE
            link.linkname = "other"
            package.addfile(link)
        with self.assertRaises(ValueError):
            guard.site_read_archive(raw.getvalue())

    def test_inventory_no_implicit_approval(self):
        role = module("production_role_policy")
        with self.assertRaises((ValueError, OSError, role.RolePolicyError)):
            role._site_inventory(HERE / "no-such-directory", HERE / "device_identity.json")
