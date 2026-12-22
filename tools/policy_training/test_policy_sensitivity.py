"""独立离线验收。额外传入 C++ 可执行文件时逐拍核对完整数值轨迹。"""
import copy
from dataclasses import replace
import hashlib
import math
from pathlib import Path
import re
import statistics
import subprocess
import sys
import tempfile
import unittest

from sensitivity_reference import Event, Reference, PHASES, PLANT, ZERO, multiply, training, simulate_day
from site_limits import loads, validate

EXAMPLE = Path(__file__).with_name("site_trueExport.json")
RAW = EXAMPLE.read_bytes()


def model():
    requested = loads(RAW)
    requested["adaptive"]["enabled"] = True
    return Reference(validate(requested, copy.deepcopy(requested)))


def trained():
    m = model()
    list(training(m))
    return m


def parity(binary):
    rows = subprocess.check_output([binary, str(EXAMPLE), "trace"], text=True).splitlines()
    if len(rows) != 500:
        raise AssertionError(len(rows))
    maximum = 0
    for n, (line, expected) in enumerate(zip(rows, training(model())), 1):
        actual = list(map(float, line.split()))
        if len(actual) != len(expected):
            raise AssertionError((n, len(actual)))
        for column, (a, b) in enumerate(zip(actual, expected)):
            if not abs(a-b) <= 1e-11:
                raise AssertionError((n, column, a, b))
            maximum = max(maximum, abs(a-b))
    print("500 × 44 最大绝对差", maximum)
    output = subprocess.check_output([binary, str(EXAMPLE)], text=True)
    match = re.search(r"integral=([\d.]+)/([\d.]+) variation=([\d.]+)/([\d.]+) active=(\d+)", output)
    if not match:
        raise AssertionError(output)
    fixed, tuned = simulate_day(trained(), False), simulate_day(trained(), True)
    expected = fixed[0], tuned[0], fixed[1], tuned[1], tuned[2]
    for a, b in zip(map(float, match.groups()), expected):
        if not math.isclose(a, b, rel_tol=1e-10, abs_tol=1e-8):
            raise AssertionError((a, b))


class Sensitivity(unittest.TestCase):
    def test_noise(self):
        errors = []
        for seed in range(17, 37):
            m = model()
            for n, row in enumerate(training(m, seed), 1):
                self.assertEqual(row[0], n)
                if n < 60:
                    self.assertFalse(m.ready)
                for i in PHASES:
                    self.assertTrue(.75 <= m.common[i] <= 2)
                    for gains, base in zip(m.shift, m.bases):
                        self.assertTrue(max(.05, .5*base) <= gains[i] <= min(.16, 1.5*base))
            self.assertTrue(m.ready)
            for i in PHASES:
                errors.append(abs(m.slope[i][i]/PLANT[i][i]-1))
                for j in PHASES:
                    self.assertLess(abs(m.slope[i][j]-PLANT[i][j]), .012)
        p95 = sorted(errors)[math.ceil(.95*len(errors))-1]
        print("对角相对误差中位、P95", statistics.median(errors), p95)
        self.assertLessEqual(statistics.median(errors), .1)
        self.assertLessEqual(p95, .2)

    def test_rank_and_sign(self):
        for mode in range(3):
            m = model()
            for n in range(1, 501):
                sign = 1 if n % 2 else -1
                x = [0.]*3
                x[n % 3] = sign
                if mode == 0:
                    x[(n+1) % 3] = -sign
                if mode == 1:
                    x = [sign]*3
                y = multiply(PLANT, x) if mode != 2 else [.4*p for p in x]
                m.observe(Event.sample(n, x, y), n*12000)
                self.assertFalse(m.ready)
            if mode != 2:
                self.assertEqual(m.count, 500)

    def test_windows(self):
        a = Event.sample(1, (1, 0, 0), (-.4, 0, 0))
        for changed in (replace(a, receipt=0), replace(a, receipt=2), replace(a, confirmed=(-1, 0, 0)),
                        replace(a, post_ms=3000), replace(a, post_ms=8000), replace(a, clean=False),
                        replace(a, observable=False), replace(a, sequences=(1, 2, 3, 3, 5, 6)),
                        Event.sample(1, (.499, 0, 0), ZERO), Event.sample(1, (2.01, 0, 0), ZERO)):
            self.assertFalse(model().observe(changed, 12000))
        for index, amount in enumerate((.101, .301, .201, .201)):
            reading = list(a.after[0])
            reading[index] = (reading[index][0]+amount, 0 if index != 1 else 230, 0 if index != 1 else 230)
            after = (reading, a.after[1] if index < 2 else reading)
            self.assertFalse(model().observe(replace(a, after=after), 12000))
        m = model()
        self.assertTrue(m.observe(a, 12000))
        self.assertFalse(m.observe(a, 24000))
        self.assertEqual(m.count, 1)
        self.assertTrue(m.observe(Event.sample(2, (1, 0, 0), ZERO, p=ZERO), 36000))

    def test_silence_and_reset(self):
        m = trained()
        self.assertEqual(m.status(m.now+600000), "frozen")
        self.assertEqual(m.status(m.now+1800000), "fixed")
        m.p[0][0] = -1
        self.assertFalse(m.observe(Event.sample(501, (1, 0, 0), ZERO), m.now+12000))
        self.assertEqual((m.p[0][0], m.count, m.ready), (10, 0, False))
        m.f["enabled"] = False
        self.assertFalse(m.observe(Event.sample(502, (1, 0, 0), ZERO), m.now+12000))

    def test_jump_and_weak_grid(self):
        changed = trained()
        for n in range(800):
            step = [0.]*3
            step[n % 3] = (-1)**n
            y = multiply(PLANT, step)
            y[n % 3] -= .15*step[n % 3]
            self.assertTrue(changed.observe(Event.sample(501+n, step, y), changed.now+12000))
        self.assertTrue(changed.ready)
        self.assertLess(abs(changed.slope[0][0]+.5), .02)
        for m in (model(), trained()):
            for _ in range(5):
                self.assertFalse(m.observe(Event.sample(m.last_command+1, (1, 0, 0), (-4, 0, 0)), m.now+12000))
            self.assertEqual(m.status(m.now+1), "recalibrate")
            self.assertFalse(m.ready)

    def test_reversals(self):
        m = trained()
        m.previous = ZERO
        for n in range(5):
            x = ((-1)**n, 0, 0)
            event = Event.sample(501+n, x, multiply(PLANT, x), (232+n, 230, 230))
            self.assertEqual(m.observe(event, m.now+12000), n < 4)
        self.assertFalse(m.ready)
        self.assertEqual(m.status(m.now+1799999), "cooling")
        self.assertEqual(m.status(m.now+1800000), "warming")

    def test_recovery(self):
        digest = hashlib.sha256(RAW).hexdigest().encode()
        with tempfile.TemporaryDirectory() as folder:
            a, b = trained(), model()
            self.assertTrue(a.save(folder, digest, 100000))
            self.assertFalse(a.save(folder, digest, 121600))
            first = copy.deepcopy(a.slope)
            a.slope[0][0] *= 1.1
            self.assertFalse(a.save(folder, digest, 121599))
            self.assertTrue(a.save(folder, digest, 121600))
            for now in (0, 121599, 208001):
                self.assertFalse(b.restore(folder, digest, now))
            self.assertFalse(b.restore(folder, b"a"*64, 121600))
            (Path(folder)/"sensitivity.tmp").write_bytes(b"partial")
            self.assertTrue(b.restore(folder, digest, 208000))
            self.assertEqual(b.slope, a.slope)
            self.assertEqual((b.count, b.ready, b.p[0][0]), (0, False, 10))
            (Path(folder)/"sensitivity.1").write_bytes(b"broken")
            self.assertTrue(b.restore(folder, digest, 121600))
            self.assertEqual(b.slope, first)
            (Path(folder)/"sensitivity.0").write_bytes(bytes(336))
            self.assertFalse(b.restore(folder, digest, 121600))

    def test_closed_loop(self):
        baseline = simulate_day(trained(), False)
        adaptive = simulate_day(trained(), True)
        print("24h 超限积分、总变差、自适应周期数", baseline, adaptive)
        self.assertGreater(adaptive[2], 0)
        self.assertLessEqual(adaptive[0], baseline[0])
        self.assertLessEqual(adaptive[1], 1.05*baseline[1])


if __name__ == "__main__":
    if len(sys.argv) == 2 and Path(sys.argv[1]).is_file():
        parity(sys.argv[1])
    else:
        unittest.main()
