import copy
import importlib.util
import io
import json
from pathlib import Path
import tarfile
import unittest
import zipfile

from site_limits import loads, validate, SCHEMA, model_contract_sha
from site_teacher import (evaluate, project, device_protection, resetHardwareLockout, State, RULE_ONLY, STOP_REQUIRED, NO_AUTH, UNKNOWN_WRITE,
                          VOLTAGE_HIGH, VOLTAGE_LOW, HARDWARE_LOCKOUT, WAITING_FOR_START, START_ELIGIBLE,
                          MISSING_INPUT, MISSING_AUTHORITY, WRITE_UNCERTAIN, SAMPLE_NOT_NEW, PROTECTION, READBACK_WARNING,
                          RECOVERABLE_GRID_TRIP, WRITE_RECOVERED, GRID_TRIP, SLOW_HELD,
                          PAUSED, OPERATOR_PAUSING, OPERATOR_PAUSED, OPERATOR_RECOVERING)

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
                if not group and key in SCHEMA["properties"] and key not in SCHEMA["required"]:
                    continue
                if key == "extra":
                    section[key] = "active"
                else:
                    del section[key]
                with self.assertRaises(ValueError):
                    validate(changed)

    def test_optional_tolerances(self):
        example = loads((HERE/"policy_site_limits.json").read_bytes())
        self.assertEqual((example["readbackToleranceKw"], example["heldQToleranceKvar"]), (.5, 1))
        old = loads(RAW)
        del old["maxAgeMs"]
        self.assertEqual(validate(old)["maxAgeMs"], 3500)
        for key, limit in (("readbackToleranceKw", 3), ("heldQToleranceKvar", 3), ("maxAgeMs", 30000)):
            for value in (-.01, limit+.01, True, None, "0.1"):
                with self.subTest(key=key, value=value), self.assertRaises(ValueError):
                    validate(dict(old, **{key: value}))

    def test_operational_bounds(self):
        old = loads(RAW)
        self.assertEqual([old[k] for k in ("fastMaxAgeMs", "bmsMaxAgeMs", "slowMeterMaxAgeMs",
                         "groupMaxSkewMs", "slowHoldTicks", "readbackRampAllowance",
                         "readbackDebounceCycles", "branchReadbackToleranceKw")], [5000, 15000, 25000, 2000, 3, 1, 3, .05])
        for k in SCHEMA["properties"].keys()-set(SCHEMA["required"]):
            if k == "headroomRelease":
                continue
            spec = SCHEMA["properties"][k]
            for value in (spec["minimum"], spec["maximum"]):
                self.assertEqual(model_contract_sha(validate(dict(old, **{k: value}))), model_contract_sha(old))
            for value in (spec["minimum"]-1, spec["maximum"]+1, False):
                with self.assertRaises(ValueError):
                    validate(dict(old, **{k: value}))
        self.assertEqual(loads(RAW.replace(b'{', b'{"readbackToleranceKw":1.3,', 1))["branchReadbackToleranceKw"], 1.3)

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


class Headroom(unittest.TestCase):
    def setUp(self):
        self.d = loads((HERE/"site_night_headroom.json").read_bytes())
        self.s = State()
        self.x = [0.]*54
        self.x[15:18] = [230.]*3
        self.x[41:49] = [500., 500.]+[200.]*6
        self.x[51] = self.x[53] = 1
        self.time = 0

    def tick(self, minute=1020, soc=80., load=6., u=230., **flags):
        self.time += 1
        x = self.x
        x[39:41] = soc if isinstance(soc, tuple) else [soc]*2
        x[24:27] = [u]*3
        x[:3] = [load/3+p for p in x[9:12]]
        r = evaluate(self.d, x, self.s, self.time, utc=(minute-480) % 1440, **flags)
        if r.status == RULE_ONLY:
            x[9:12] = x[18:21] = x[30:33] = [n/10 for n in r.steps]
        return r

    def test_defaults_and_contract(self):
        old = loads(RAW)
        digest = model_contract_sha(old)
        self.assertEqual(digest, "385bf236361e62aa6cc9c0832a4529a096056975f899382bf927820fcbfacaa3")
        self.assertEqual(model_contract_sha(validate(dict(old, headroomRelease={}))), digest)
        enabled = dict(old, headroomRelease={"enabled": True})
        self.assertNotEqual(model_contract_sha(enabled), digest)
        self.assertEqual(model_contract_sha(enabled), model_contract_sha(validate(enabled)))
        self.assertEqual(validate(enabled)["headroomRelease"], self.d["headroomRelease"])
        for key, value in (("enabled", 1), ("exitSocPct", 75), ("startMinuteOfDay", 510),
                           ("endMinuteOfDay", 1440), ("enterSocPct", 100), ("rampPhaseKw", 2.1),
                           ("maxDischargeKw", 31), ("uMaxHoldV", 239), ("exportGuardKw", -1),
                           ("reverseRetreatKw", -1), ("extra", 0)):
            with self.subTest(key=key), self.assertRaises(ValueError):
                validate(dict(old, headroomRelease={"enabled": True, key: value}))

    def test_window_restart_and_exit(self):
        self.assertEqual(sum(self.tick(1019).steps), 0)
        self.assertEqual(sum(self.tick(1020, (74, 75)).steps), -6)
        self.assertEqual(sum(self.tick(1439, 70).steps), -12)
        fields = ("headroomLatch", "headroomSinceMs", "headroomRevision")
        saved = json.dumps({key: getattr(self.s, key) for key in fields})
        self.s = State(**json.loads(saved))
        self.assertEqual(sum(self.tick(0, 70).steps), -18)
        self.assertTrue(self.s.headroomLatch)
        self.assertEqual(sum(self.tick(1, (65, 66)).steps), 0)
        self.assertFalse(self.s.headroomLatch)
        self.assertEqual(sum(self.tick(2, 74.9).steps), 0)
        self.assertEqual(sum(self.tick(509).steps), -6)
        self.assertEqual(sum(self.tick(510).steps), 0)
        self.assertFalse(self.s.headroomLatch)
        self.s = State(**json.loads(saved))
        self.time += 86400000
        self.assertEqual(sum(self.tick(1020, 70).steps), 0)
        self.assertFalse(self.s.headroomLatch)
        self.d["headroomRelease"].update(startMinuteOfDay=600, endMinuteOfDay=620)
        self.assertEqual(sum(self.tick(600).steps), -6)
        self.assertEqual(sum(self.tick(620).steps), 0)

    def test_guard_and_projection(self):
        for i in range(40):
            rule = self.tick(load=1.55)
            self.assertEqual(sum(rule.steps), -6 if not i else -10)
            self.assertGreaterEqual(sum(project(self.d, rule, [-20.]*3).steps), -10)
        self.assertEqual(sum(self.tick(load=.9).steps), -4)
        self.assertEqual(sum(self.tick(load=.1).steps), 0)
        for _ in range(24):
            r = self.tick(load=20.)
        self.assertEqual(sum(r.steps), -120)
        self.check_action(self.tick(load=.1), (-20,)*3)
        self.check_action(self.tick(load=.1), (0,)*3)

    def seed(self, phase):
        self.s = State()
        for start in (9, 18, 30):
            self.x[start:start+3] = [phase]*3

    def check_action(self, rule, expected):
        self.assertEqual((rule.status, rule.steps, rule.reasons & (16 | 32 | 64)), (RULE_ONLY, expected, 0))
        if rule.physicalOnly:
            self.assertEqual(rule.envelope[2:5], (sum(expected)/10,)*3)
            self.assertEqual(project(self.d, rule, [22.]*3).steps, expected)

    def test_retreat_and_offset(self):
        self.seed(-4.)
        self.check_action(self.tick(load=4.5), (-20,)*3)
        self.check_action(self.tick(load=4.5), (-13, -13, -14))
        for held in (False, True):
            self.seed(-4.)
            self.tick(load=14.)
            self.x[9] = -4.05
            r = self.tick(load=.1, held=held)
            self.assertTrue(r.physicalOnly)
            self.check_action(r, (-21, -20, -20))

    def test_deep_low_exit_and_overloaded_phase(self):
        self.seed(-8.)
        self.s.low = [True]*3
        for phase in (-60, -40, -20):
            self.check_action(self.tick(load=6.5), (phase,)*3)
        self.seed(0.)
        self.x[:3] = [24, 0, 0]
        self.x[24:27] = [237]*3
        r = evaluate(self.d, self.x, self.s, 1, utc=540)
        self.assertEqual(r.status, RULE_ONLY)
        self.assertLessEqual(r.steps[0], -10)
        self.assertTrue(r.physicalOnly)

    def test_demand_maintenance_and_pv(self):
        self.x[49] = 90
        for net in (-60, -120, -180, -200):
            r = self.tick(load=20.)
            self.assertEqual((r.status, sum(r.steps)), (RULE_ONLY, net))
        self.x[49] = 0
        self.seed(0.)
        self.d["enabled"][5] = True
        self.d["s6"]["maintenanceKw"] = -12
        self.check_action(self.tick(maintenance=True), (-20,)*3)
        self.seed(-3.)
        self.check_action(self.tick(load=-5), (-10,)*3)
        r = self.tick(load=-5)
        self.assertEqual(r.status, RULE_ONLY)
        self.assertGreater(sum(r.steps), 0)

    def test_low_hold_and_repeated_power(self):
        for held in (True, False):
            self.seed(-4.)
            self.tick(load=14.)
            if not held:
                self.x[18] += 1
            r = self.tick(load=.1, u=208, held=held, slow=200)
            self.assertEqual((r.status, r.steps), (RULE_ONLY, (-40,)*3))
            self.seed(0.)
            if not held:
                self.x[18] = 1
            self.tick(held=held, slow=300)
            self.assertFalse(self.s.headroomLatch)
            self.x[18] = 0
            self.check_action(self.tick(slow=300), (0,)*3)
            self.check_action(self.tick(slow=301), (-2,)*3)

    def test_admission_and_manual_reset(self):
        for point, value in ((51, 0), (51, 2), (53, 0), (18, 1), (52, 1), (36, 200)):
            self.seed(0.)
            old, self.x[point] = self.x[point], value
            self.tick()
            self.assertFalse(self.s.headroomLatch)
            self.x[point] = old
        for state in (State(required=1), State(waitingForStart=True), State(frozen=True)):
            self.s = state
            self.tick()
            self.assertFalse(self.s.headroomLatch)
        self.seed(0.)
        self.tick()
        self.assertTrue(self.s.headroomLatch)
        self.x[52] = 1
        self.tick(authorized=False)
        self.assertFalse(self.s.headroomLatch)
        self.x[52] = self.x[51] = 0
        self.x[39:41] = [70, 70]
        for i in (9, 18, 30):
            self.x[i:i+3] = [0.]*3
        self.time += 1
        self.assertTrue(resetHardwareLockout(self.d, self.x, self.s, self.time, utc=540))
        for _ in range(self.d["voltage"]["recoverCycles"]):
            r = self.tick(soc=70)
        self.assertTrue(r.startEligible)
        self.x[51] = 1
        self.check_action(self.tick(soc=70), (0,)*3)

    def test_operational_reload_and_frozen_latch(self):
        self.tick()
        self.d["revision"] += 1
        self.d["maxAgeMs"] -= 1
        self.assertLess(sum(self.tick(soc=70).steps), 0)
        self.assertTrue(self.s.headroomLatch)
        self.assertEqual(self.s.headroomRevision, self.d["revision"])
        self.x[53] = 0
        self.tick(minute=510, soc=65)
        self.assertTrue(self.s.headroomLatch)
        self.x[53] = 1
        self.tick(soc=70)
        self.d["revision"] += 1
        self.d["headroomRelease"]["exportGuardKw"] = .6
        self.tick(soc=70)
        self.assertFalse(self.s.headroomLatch)

    def test_hold_retreat_and_stale(self):
        self.assertEqual(sum(self.tick().steps), -6)
        self.assertEqual(sum(self.tick().steps), -12)
        for flags in (dict(held=True), dict(power_held=True), dict(slow=1), dict(sequence=1)):
            r = self.tick(**flags)
            self.assertEqual(r.steps, (-4, -4, -4))
        for u in (236, 238.99):
            self.assertEqual(sum(self.tick(u=u).steps), -12)
        self.assertEqual(sum(self.tick(u=239).steps), -6)
        self.assertEqual(sum(self.tick(u=239).steps), 0)
        self.assertEqual(self.tick(valid=False).status, STOP_REQUIRED)
        self.d["headroomRelease"]["exportGuardKw"] = .05
        self.assertEqual(sum(self.tick(load=.29).steps), 0)
        self.assertEqual(sum(self.tick(load=.4).steps), -3)
        self.assertEqual(sum(self.tick(held=True, load=.05).steps), 0)
        self.assertEqual(sum(self.tick().steps), -6)
        self.assertEqual(sum(self.tick(held=True, u=241).steps), 0)

    def test_stop_recovery_simulation(self):
        from replay_night_headroom import plant_step
        from site_teacher import Result
        prev, enabled = plant_step(Result(), [-4.]*3, 1, 2.)
        self.assertEqual((prev, enabled), ([-2.]*3, 0))
        prev, enabled = plant_step(Result(), prev, enabled, 2.)
        self.assertEqual((prev, enabled), ([0.]*3, 0))
        for _ in range(self.d["voltage"]["recoverCycles"]):
            self.x[51] = enabled
            prev, enabled = plant_step(self.tick(soc=70), prev, enabled, 2.)
        self.assertEqual(enabled, 2)
        self.x[51] = enabled
        prev, enabled = plant_step(self.tick(soc=70), prev, enabled, 2.)
        self.assertEqual(enabled, 1)
        self.x[51] = enabled
        self.assertEqual(self.tick(soc=70).status, RULE_ONLY)

    def test_retreat_export_accounting(self):
        from replay_night_headroom import release_discharge, account_export
        request = [0.]*6
        self.assertTrue(release_discharge(request, -6, True))
        self.assertFalse(release_discharge(request, 0, True))
        for index in (0, 2, 5):
            request[index] = -9.
            self.assertFalse(release_discharge(request, -6, True))
            request[index] = 0.
        energy = dict(totalExportKwh=0., releaseExportKwh=0., otherDischargeExportKwh=0.)
        lagged = energy.copy()
        account_export(energy, .1, -6, True)
        account_export(lagged, .1, -12, True)
        self.assertAlmostEqual(energy["releaseExportKwh"], 5.9/360)
        self.assertAlmostEqual(lagged["releaseExportKwh"], 11.9/360)
        self.assertEqual(energy["otherDischargeExportKwh"], 0.)

    def test_zero_net_balance(self):
        self.x[15] = 235
        r = self.tick(load=0, u=237)
        self.assertEqual(sum(r.steps), 0)
        self.assertGreater(r.steps[0], r.steps[2])

    def test_priority(self):
        self.x[15] = 232
        r = self.tick()
        self.assertGreater(r.steps[0], r.steps[2])
        self.assertGreaterEqual(min(r.steps), -2)
        for u, sign in ((245, 1), (207, -1)):
            r = self.tick(u=u)
            self.assertGreater(sign*r.request[0], 0)
            self.assertEqual(r.request[4], 0)
        r = self.tick(load=-4)
        self.assertGreater(r.request[3], 0)
        self.assertEqual(r.request[4], 0)
        self.x[52] = 1
        self.assertEqual(self.tick().status, STOP_REQUIRED)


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

    def test_manual_load_readback_is_warning_only(self):
        self.tick(operator_pause=True)
        for point in (9, 30, 21):
            self.x[9] = self.x[18] = self.x[30] = 0 if point == 21 else 3
            self.tick()
            self.x[point] = 4 if point == 21 else 0
            for i in range(4):
                r = self.tick(operator_resume=i == 3)
                self.assertEqual(r.status, PAUSED)
                self.assertTrue(r.reasons & READBACK_WARNING and r.reasons & OPERATOR_PAUSED)
                self.assertFalse(r.reasons & PROTECTION or r.startEligible or self.s.hardwareLockout)
            self.x[9] = self.x[18] = self.x[21] = self.x[30] = 0
            self.assertTrue(self.tick().reasons & OPERATOR_PAUSED)

    def test_recovery_readback_trip(self):
        self.tick(operator_pause=True)
        self.tick(operator_resume=True)
        self.x[21] = 4
        for i in range(1, 5):
            r = self.tick()
            self.assertEqual(self.s.readbackFailures, min(i, 3))
            self.assertFalse(self.s.gap or self.s.healthy)
            self.assertTrue(r.reasons & READBACK_WARNING)
            self.assertEqual(bool(r.reasons & PROTECTION), i == 3)
            self.assertEqual(r.status, STOP_REQUIRED if i == 3 else PAUSED)
            self.assertEqual((self.s.operatorPaused, self.s.operatorRecovering), (i >= 3, i < 3))
        self.x[21] = 0
        for _ in range(7):
            self.assertTrue(self.tick().reasons & OPERATOR_PAUSED)
        self.assertTrue(self.tick(operator_resume=True).reasons & OPERATOR_RECOVERING)

    def test_recovery_requires_new_request(self):
        self.d["readbackToleranceKw"] = .5
        for point in (36, 37, 6, 27, 15, 24, 51, 30, 18):
            with self.subTest(point=point):
                original = self.x.copy()
                self.tick(operator_pause=True)
                self.assertTrue(self.tick(operator_resume=True).reasons & OPERATOR_RECOVERING)
                hard = point not in (51, 30, 18)
                self.x[point] = {15: 0, 51: 2, 30: 1, 18: .2}.get(point, 401)
                if point == 18:
                    self.x[9] = .2
                r = self.tick(held=point == 30)
                self.assertEqual(r.status, STOP_REQUIRED if hard else PAUSED)
                self.assertEqual(bool(r.reasons & PROTECTION), hard)
                self.assertTrue(r.reasons & OPERATOR_PAUSED)
                self.assertFalse(r.reasons & OPERATOR_RECOVERING or self.s.hardwareLockout)
                if hard:
                    self.assertTrue(self.tick().reasons & PROTECTION)
                self.x = original
                for _ in range(7):
                    self.assertTrue(self.tick().reasons & OPERATOR_PAUSED)
        self.tick(operator_resume=True)
        self.s.frozen = True
        self.assertTrue(self.tick().reasons & OPERATOR_PAUSED)
        self.assertFalse(self.s.operatorRecovering)

    def test_external_start_pause_with_hold(self):
        for held in (True, False):
            self.s = State()
            self.x[51] = 0
            self.tick()
            self.assertTrue(self.s.waitingForStart)
            self.x[51] = 1
            self.x[9] = self.x[18] = self.x[30] = 5
            self.assertEqual(self.tick(operator_pause=True).steps[0], 30)
            self.x[9] = self.x[18] = self.x[30] = 3
            self.x[21] = 0 if held else 4
            r = self.tick(held=held)
            self.assertTrue(r.reasons & (SLOW_HELD if held else READBACK_WARNING))
            self.assertEqual((r.status, r.physicalOnly, r.steps[0]), (RULE_ONLY, True, 10))
            self.x[9] = self.x[18] = self.x[30] = self.x[21] = 0

    def test_operator_retreat(self):
        for phase in ((5, 5, 5), (-4, -4, -4), (5, -3, -2)):
            self.s = State(headroomLatch=True)
            for cycle in range(10):
                for i in (0, 9, 18, 30):
                    self.x[i:i+3] = phase
                result = self.tick(operator_pause=cycle == 0)
                self.assertFalse(self.s.headroomLatch or self.s.hardwareLockout or result.startEligible)
                self.assertFalse(result.reasons & (16 | 32))
                if not any(phase):
                    self.assertTrue(self.s.operatorPaused and result.reasons & OPERATOR_PAUSED)
                    break
                self.assertEqual(result.status, RULE_ONLY)
                self.assertTrue(result.physicalOnly and result.reasons & OPERATOR_PAUSING)
                self.assertEqual(project(self.d, result, (9, 9, 9)).steps, result.steps)
                ramp = self.d["capacity"]["rampPhaseKw"]
                phase = tuple(p-min(ramp, max(-ramp, p)) for p in phase)
                self.assertEqual(result.steps, tuple(10*p for p in phase))
            self.assertTrue(self.s.operatorPaused)
            for _ in range(40):
                result = self.tick()
                self.assertEqual((result.status, result.steps, result.startEligible), (PAUSED, (0, 0, 0), False))
            self.assertEqual(self.tick(operator_resume=True, authorized=False).status, NO_AUTH)
            self.assertTrue(self.s.operatorPaused)
            self.x[53] = 0
            self.assertEqual(self.tick(operator_resume=True).status, UNKNOWN_WRITE)
            self.x[53] = 1
            self.tick(operator_resume=True)
            self.assertTrue(self.tick(operator_resume=True).reasons & OPERATOR_PAUSED)
            self.assertTrue(self.tick(operator_resume=True).reasons & OPERATOR_RECOVERING)
            self.assertFalse(self.s.operatorPaused)
            self.x[24] = 254
            self.assertEqual(self.tick().status, PAUSED)
            self.assertEqual(self.s.healthy, 0)
            self.x[24] = 230
            for i in range(1, self.d["voltage"]["recoverCycles"]):
                self.assertEqual(self.tick().status, PAUSED)
                self.assertEqual(self.s.healthy, i)
            self.assertEqual(self.tick().status, RULE_ONLY)
            self.assertFalse(self.s.operatorRecovering or self.s.headroomLatch)

    def test_operator_recovery_interrupted(self):
        self.tick(operator_pause=True)
        self.assertTrue(self.tick(operator_resume=True).reasons & OPERATOR_RECOVERING)
        self.tick(authorized=False)
        for _ in range(8):
            self.assertTrue(self.tick().reasons & OPERATOR_PAUSED)
        self.x[39:41] = [97.7, 97.7]
        self.tick(operator_resume=True)
        for _ in range(self.d["voltage"]["recoverCycles"]-1):
            result = self.tick()
        self.assertEqual(result.status, RULE_ONLY)
        self.assertTrue(self.s.charge)

    def test_operator_hard_lock(self):
        for level, emergency in ((3, False), (0, True)):
            self.s = State()
            self.assertEqual(self.tick(operator_pause=True).status, PAUSED)
            self.x[52] = device_protection(False, level, emergency)
            self.assertTrue(self.tick(operator_resume=True).reasons & HARDWARE_LOCKOUT)
            self.x[51:53] = [0, 0]
            self.assertTrue(self.tick(operator_resume=True).reasons & HARDWARE_LOCKOUT)
            self.time += 1
            self.assertTrue(resetHardwareLockout(self.d, self.x, self.s, self.time))
            self.assertTrue(self.s.operatorPaused and not self.s.hardwareLockout)
            self.assertEqual(self.tick().status, PAUSED)
            cycles = self.d["voltage"]["recoverCycles"]
            for i in range(1, cycles+1):
                self.assertEqual(self.tick(operator_resume=i == 1).startEligible, i == cycles)
            self.x[51] = 1

    def test_frozen_restart(self):
        for restored in (False, True):
            self.s = State(frozen=restored)
            if not restored:
                self.x[53] = 0
                self.assertEqual(self.tick().status, UNKNOWN_WRITE)
            self.x[53] = 1
            self.assertEqual(self.tick().status, UNKNOWN_WRITE)
            self.assertEqual((self.s.revision, self.s.writeConfirmations), (0, 1))
            self.time += 2*self.d["periodMs"]
            self.assertEqual(self.tick().status, UNKNOWN_WRITE)
            self.assertEqual(self.tick(gap=True).status, UNKNOWN_WRITE)
            recovered = self.tick()
            self.assertTrue(recovered.reasons & WRITE_RECOVERED)
            self.assertEqual((recovered.status, self.s.frozen), (RULE_ONLY, False))

    def test_frozen_parallel_faults(self):
        for point, value, reason in ((39, 1, 4), (41, 0, MISSING_INPUT), (36, 101, PROTECTION),
                                     (27, 30, PROTECTION), (52, 2, GRID_TRIP), (52, 3, HARDWARE_LOCKOUT)):
            self.s = State(frozen=True)
            old, self.x[point] = self.x[point], value
            r = self.tick()
            self.assertEqual(r.status, UNKNOWN_WRITE)
            self.assertTrue(r.reasons & reason and r.reasons & WRITE_UNCERTAIN)
            self.x[point] = old
        self.x[53], self.x[37] = 0, 100
        self.assertTrue(self.tick().reasons & PROTECTION)

    def test_frozen_residual(self):
        self.d["readbackToleranceKw"] = 3
        self.x[51] = 0
        for phase in range(3):
            self.s = State(frozen=True)
            self.x[9+phase] = self.x[18+phase] = -1
            self.assertEqual(self.tick().status, UNKNOWN_WRITE)
            self.assertEqual(self.tick().status, UNKNOWN_WRITE)
            self.x[9+phase] = self.x[18+phase] = .05
            self.assertTrue(self.tick().reasons & WRITE_RECOVERED)
            self.x[9+phase] = self.x[18+phase] = 0

    def test_protection_codes(self):
        for code in (-1, .25, 3, 4, 255):
            self.s = State()
            self.x[52] = code
            self.assertTrue(self.tick(authorized=False).reasons & HARDWARE_LOCKOUT)
            self.x[52] = 0
            self.assertTrue(self.tick().reasons & HARDWARE_LOCKOUT)
        for code in (float("nan"), float("inf"), -float("inf")):
            self.s = State()
            self.x[52] = code
            self.assertEqual(self.tick().reasons, MISSING_INPUT)
            self.assertFalse(self.s.hardwareLockout)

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
        for u in (197, 198, 255, 260):
            self.x[24] = u
            for _ in range(6):
                result = self.tick()
                self.assertEqual(result.status, RULE_ONLY)
                self.assertFalse(self.s.stopped or self.s.hardwareLockout)
                self.assertGreater(result.steps[0]*(u-230), 0)
            self.x[24] = 230
            self.assertEqual(self.tick().status, RULE_ONLY)
        self.x[24:27] = [208, 245, 227]
        self.assertLess(self.tick().request[0], 0)

    def test_derating_without_lockout(self):
        self.assertTrue(device_protection(True, 0, False))
        self.assertTrue(device_protection(False, 3, False))
        self.assertTrue(device_protection(False, 0, True))
        for level, amps, available in ((1, 4, 1.5), (2, 2, .95)):
            self.x[52] = int(device_protection(False, level, False))
            self.x[43] = self.x[45] = amps
            self.x[47] = self.x[48] = 1.5
            for u in (197, 256):
                self.x[24] = u
                r = self.tick()
                self.assertEqual((r.status, self.s.hardwareLockout), (RULE_ONLY, False))
                self.assertEqual((r.gross_charge, r.gross_discharge), (available, available))
                self.assertGreater((u-230)*r.steps[0], 0)
                self.assertLessEqual(sum(map(abs, r.steps))/10, available)

    def test_readback(self):
        self.x[18], self.x[21] = .5, 1
        for _ in range(2):
            r = self.tick()
            self.assertEqual((r.status, r.reasons, r.steps), (RULE_ONLY, READBACK_WARNING, (0, 0, 0)))
        for _ in range(2):
            self.assertTrue(self.tick().reasons & PROTECTION)
            self.assertFalse(self.s.hardwareLockout)
        self.d.update(readbackToleranceKw=.5, branchReadbackToleranceKw=.5, heldQToleranceKvar=1.)
        self.assertEqual(self.tick().reasons, 0)
        for point in (18, 21):
            self.x[point] += .001
            self.assertEqual(self.tick().reasons, READBACK_WARNING)
            self.x[point] -= .001
            self.assertEqual(self.tick().reasons, 0)
        self.x[30] = self.x[18] = 1
        self.assertEqual(self.tick().reasons, 0)
        self.assertEqual(self.tick().reasons, READBACK_WARNING)

    def test_grid_trip_starting_and_freeze(self):
        self.x[52] = float("nan")
        self.assertEqual(self.tick().reasons, MISSING_INPUT)
        self.x[51:53] = [0, RECOVERABLE_GRID_TRIP]
        self.assertTrue(self.tick().reasons & GRID_TRIP)
        self.assertTrue(self.s.stopped and not self.s.hardwareLockout)
        self.x[52] = 0
        self.wait_for_start()
        self.x[51] = 2
        r = self.tick()
        self.assertEqual((r.reasons, r.steps, r.startEligible), (WAITING_FOR_START, (0, 0, 0), False))
        self.assertTrue(self.s.waitingForStart)
        self.x[51:54] = [1, 0, 0]
        self.assertEqual(self.tick().status, UNKNOWN_WRITE)
        self.x[53] = 1
        self.assertEqual(self.tick().status, UNKNOWN_WRITE)
        self.tick(valid=False)
        self.assertEqual(self.tick().status, UNKNOWN_WRITE)
        self.assertEqual(self.tick().reasons, WRITE_RECOVERED)
        self.assertFalse(self.s.frozen or self.s.waitingForStart)
        self.x[51:53] = [2, 1]
        self.assertTrue(self.tick().reasons & HARDWARE_LOCKOUT)

    def test_gap_and_soft_shift(self):
        self.x[24:26] = [211.5, 240]
        self.tick(gap=True)
        self.assertFalse(any(self.s.low+self.s.high))
        self.x[24] = 209
        self.tick()
        self.x[24] = 211.5
        self.tick(gap=True)
        self.assertTrue(self.s.low[0])
        self.time += 30000
        self.tick()
        self.assertFalse(self.s.low[0])
        self.d["enabled"] = [False, True, False, False, False, False]
        for sign in (-1, 1):
            self.x[9:12] = self.x[18:21] = self.x[30:33] = [9*sign, 4*sign, 3*sign]
            self.assertEqual(sum(self.tick().steps), sign*100)
            self.assertEqual(self.tick(held=True).reasons, SLOW_HELD)

    def test_direction_and_integer_search(self):
        for u, previous, phase, sign in (([239.6, 241.4, 246.7], [4.1, 3.4, 2.4], 2, 1),
                                         ([212, 208.8, 211.6], [-.3, .7, -.4], 1, -1),
                                         ([206.4, 221.7, 219.1], [0, .4, -.4], 0, -1)):
            self.s = State()
            self.x[24:27] = u
            self.x[9:12] = self.x[18:21] = self.x[30:33] = previous
            self.x[:3] = [-10 if sign > 0 else 1]*3
            rule = self.tick()
            for r in (rule, project(self.d, rule, previous)):
                self.assertEqual(r.status, RULE_ONLY)
                self.assertGreater(sign*r.steps[phase], max(sign*y for i, y in enumerate(r.steps) if i != phase))
        self.x[24:27] = [240.4, 240.4, 239.9]
        self.x[9:12] = self.x[18:21] = self.x[30:33] = [3.5, -.4, 2.6]
        self.x[:3] = [-7]*3
        self.assertEqual(self.tick().status, RULE_ONLY)
        self.setUp()
        self.x[24] = 209.98
        r = self.tick()
        self.assertEqual(r.status, RULE_ONLY)
        self.assertEqual(sum(r.steps), 0)
        self.assertEqual(r.envelope[2:4], (0, 0))

    def test_nearest_feasible_net(self):
        self.x[24:27] = [244, 236, 238]
        self.x[9:12] = self.x[18:21] = self.x[30:33] = [6.2, .8, 3.9]
        self.x[:3] = [-8]*3
        r = self.tick()
        self.assertEqual(r.status, RULE_ONLY)
        self.assertAlmostEqual(r.envelope[4], 12.1)
        self.assertEqual(r.steps, (52, 28, 31))
        self.assertEqual(project(self.d, r, [7, 3, 4]).steps, r.steps)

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

    def test_external_start_with_load(self):
        for previous in ([-.1, .1, 0], [3.5, -.4, 2.6]):
            self.setUp()
            self.x[51], self.x[24] = 0, 197
            self.assertTrue(self.tick().reasons & WAITING_FOR_START)
            self.x[24] = 230
            for _ in range(3):
                self.assertTrue(self.tick(valid=False).reasons & MISSING_INPUT)
            self.assertFalse(self.tick().startEligible)
            self.assertEqual(self.s.healthy, 1)
            self.x[9:12] = self.x[18:21] = self.x[30:33] = previous
            for _ in range(self.d["voltage"]["recoverCycles"]+1):
                result = self.tick()
                self.assertEqual((result.status, result.steps), (STOP_REQUIRED, (0, 0, 0)))
                self.assertFalse(result.startEligible or self.s.healthy)
                self.assertTrue(result.reasons & WAITING_FOR_START)
            self.x[51], self.x[26] = 1, 246
            result = self.tick()
            self.assertEqual(result.status, RULE_ONLY)
            self.assertFalse(result.startEligible or self.s.waitingForStart or self.s.stopped)
            self.assertEqual((self.s.required, self.s.healthy), (0, 0))
            self.assertGreater(result.steps[2], 0)
            for step, old in zip(result.steps, previous):
                self.assertLessEqual(abs(step/10-old), self.d["capacity"]["rampPhaseKw"])

    def test_external_start_before_recovery_finishes(self):
        for missing in (0, 3):
            self.setUp()
            self.x[51] = 0
            self.assertFalse(self.tick().startEligible)
            self.assertEqual(self.s.healthy, 1)
            for _ in range(missing):
                self.assertTrue(self.tick(valid=False).reasons & MISSING_INPUT)
            self.x[51] = 1
            self.x[9:12] = self.x[18:21] = self.x[30:33] = [-.1, .1, 0]
            self.assertEqual(self.tick().status, RULE_ONLY)
            self.assertFalse(self.s.waitingForStart or self.s.required)
            self.x[51] = 0
            self.assertFalse(self.tick().startEligible)
            self.x[51], self.x[53] = 1, 0
            self.assertEqual(self.tick().status, UNKNOWN_WRITE)
            self.assertTrue(self.s.waitingForStart)
            self.x[53] = 1
            self.assertEqual(self.tick().status, UNKNOWN_WRITE)

    def test_rejected_external_start_preserves_wait(self):
        self.x[51] = 0
        self.tick()
        self.x[51] = 1
        self.x[18] = 1
        self.assertTrue(self.tick().reasons & READBACK_WARNING)
        self.assertTrue(self.s.waitingForStart and not self.s.hardwareLockout)
        self.x[18] = 0
        self.x[6:8] = [self.d["capacity"]["transformerKva"]]*2
        self.assertTrue(self.tick().reasons & PROTECTION)
        self.assertTrue(self.s.waitingForStart and not self.s.hardwareLockout)
        self.x[6:8] = [0, 0]
        self.assertEqual(self.tick(authorized=False).status, NO_AUTH)
        self.assertTrue(self.s.waitingForStart)
        self.x[52] = device_protection(False, 3, False)
        self.assertTrue(self.tick().reasons & HARDWARE_LOCKOUT)
        self.assertTrue(self.s.waitingForStart)
        self.x[52] = 0
        for _ in range(10):
            self.assertEqual(self.tick().status, STOP_REQUIRED)
            self.assertTrue(self.s.hardwareLockout)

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
        self.x[51] = 0
        for offset in (0, -1):
            self.x[24] = 255
            self.assertEqual(self.tick().status, STOP_REQUIRED)
            self.assertEqual(self.s.last, self.time)
            self.x[24] = 230
            repeat = evaluate(self.d, self.x, self.s, self.time+offset)
            self.assertTrue(repeat.reasons & SAMPLE_NOT_NEW)
            self.assertEqual((self.s.last, self.s.healthy), (self.time, 0))
            self.wait_for_start()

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
        self.assertFalse(self.s.frozen)
        self.assertTrue(self.tick().reasons & HARDWARE_LOCKOUT)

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
