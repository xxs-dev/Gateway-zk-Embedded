"""台区灵敏度离线参照。只消费独立实测与已执行的规则动作，绝不生成设备写命令。"""
from dataclasses import dataclass
import math
import os
from pathlib import Path
import struct
import zlib

PHASES = range(3)
PLANT = ((-.35, -.012, -.009), (-.01, -.38, -.008), (-.008, -.009, -.37))
ZERO = (0., 0., 0.)


def matrix(diagonal=0.):
    return [[diagonal if i == j else 0. for j in PHASES] for i in PHASES]


def multiply(a, x):
    return [sum(row[j]*x[j] for j in PHASES) for row in a]


def flatten(a):
    return [x for row in a for x in row]


def positive(a, scale=1., offset=0.):
    lower = matrix()
    for i in PHASES:
        for j in range(i+1):
            if a[i][j] != a[j][i]:
                return False
            value = scale*a[i][j] + (offset if i == j else 0.)
            value -= sum(lower[i][k]*lower[j][k] for k in range(j))
            if not math.isfinite(value) or (i == j and value <= 0):
                return False
            lower[i][j] = math.sqrt(value) if i == j else value/lower[j][j]
    return True


def bounded(p):
    return positive(p) and positive(p, 1, -1e-6) and positive(p, -1, 1000)


def clip(x, lo, hi):
    return min(hi, max(lo, x))


@dataclass
class Event:
    """一条真实动作对应的两个二拍窗口。各时刻相对于命令拍，第二个后窗在末拍。"""
    command: int
    receipt: int
    requested: tuple
    confirmed: tuple
    before: tuple
    after: tuple
    receipt_ms: int = 2000
    post_ms: int = 4000
    sequences: tuple = (1, 2, 3, 4, 5, 6)
    clean: bool = True
    observable: bool = True
    installation: int = 1

    @classmethod
    def sample(cls, number, x, y, u=(230.,)*3, p=ZERO):
        first = (p, u, ZERO, ZERO)
        last = (tuple(p[i]+x[i] for i in PHASES), tuple(u[i]+y[i] for i in PHASES), ZERO, ZERO)
        return cls(number, number, x, x, (first, first), (last, last),
                   sequences=tuple(range(6*number-5, 6*number+1)))

    def measure(self, d):
        f, period = d["adaptive"], d["periodMs"]
        if (not self.clean or not self.observable or not self.installation or
                self.receipt != self.command or self.receipt_ms < 0 or
                self.post_ms-self.receipt_ms < f["settleMs"] or
                self.post_ms+period > f["settleMs"]+3*period or
                len(self.sequences) < 4 or any(b != a+1 for a, b in zip(self.sequences, self.sequences[1:]))):
            return None
        means = []
        for first, last in (self.before, self.after):
            for a, b, tolerance in zip(first, last, (.1, .3, .3, .2)):
                if any(not (abs(x) <= 1e7 and abs(y) <= 1e7 and abs(x-y) <= tolerance)
                       for x, y in zip(a, b)):
                    return None
            if any(not 0 < v <= 400 for v in (*first[1], *last[1])):
                return None
            means.append([[.5*(x+y) for x, y in zip(a, b)] for a, b in zip(first, last)])
        x, y, load, reactive = [[q-p for p, q in zip(a, b)] for a, b in zip(*means)]
        peak = max(map(abs, x))
        if (peak < f["minDeltaKw"] or max(map(abs, load)) > min(.3, .2*peak) or
                max(map(abs, reactive)) > .2):
            return None
        for a, b, c in zip(self.requested, self.confirmed, x):
            if not (max(abs(a), abs(b), abs(c)) <= d["capacity"]["rampPhaseKw"] and
                    abs(a-b) <= .1 and abs(a-c) <= .1 and a*b >= 0 and a*c >= 0 and (a == 0) == (b == 0)):
                return None
        return x, y, means[1][1]


class Reference:
    def __init__(self, d, installation=1):
        self.d, self.f = d, d["adaptive"]
        self.installation = installation
        self.last_command = self.last_sequence = self.now = self.cool_until = 0
        self.reset()

    def fixed(self):
        self.ready = False
        self.common = [self.d["s1"]["gain"][1]]*3
        b = self.d["s2"]
        self.bases = (b["gain"][1], b["gainAlert"], b["gainDeep"])
        self.shift = [[base]*3 for base in self.bases]

    def reset(self):
        self.slope = matrix(-self.f["nominalSlope"])
        self.p, self.g = matrix(10.), matrix()
        self.errors = []
        self.squared = [0.]*3
        self.positive, self.negative = [0]*3, [0]*3
        self.count = self.last = self.outliers = self.clipped = 0
        self.recalibrate = False
        self.previous, self.error, self.reversals = ZERO, ZERO, [0]*3
        self.fixed()

    def status(self, now):
        if not self.f["enabled"] or now < self.now:
            return "fixed"
        if self.recalibrate:
            return "recalibrate"
        if now < self.cool_until:
            return "cooling"
        if self.last and now-self.last >= 1800000:
            return "fixed"
        if not self.ready or now <= self.last:
            return "warming"
        return "frozen" if now-self.last >= 600000 else "ready"

    def observe(self, event, now):
        if event.installation != self.installation or not self.f["enabled"]:
            self.reset()
            self.installation = event.installation
        if now <= self.now or event.command <= self.last_command or event.sequences[0] <= self.last_sequence:
            self.fixed()
            return False
        self.last_command, self.last_sequence, self.now = event.command, event.sequences[-1], now
        if not self.f["enabled"] or self.recalibrate or self.cool_until > now:
            return False
        if self.last and now-self.last >= 1800000:
            self.reset()
        sample = event.measure(self.d)
        if sample is None:
            return False
        x, y, voltage = sample
        error = [abs(u-220) for u in voltage]
        for i, (a, b) in enumerate(zip(self.previous, x)):
            reverse = min(abs(a), abs(b)) >= .5 and a*b < 0 and error[i] >= self.error[i]
            self.reversals[i] = self.reversals[i]+1 if reverse else 0
        if max(self.reversals) >= 4:
            self.reset()
            self.cool_until = now+1800000
            return False
        self.previous, self.error = x, error
        return self._fit(x, y)

    def _fit(self, x, y):
        f = self.f
        v = multiply(self.p, x)
        denominator = f["lambda"]+sum(a*b for a, b in zip(v, x))
        residual = [a-b for a, b in zip(y, multiply(self.slope, x))]
        if (not bounded(self.p) or not math.isfinite(denominator) or denominator < f["lambda"]/2 or
                not all(map(math.isfinite, residual))):
            self.reset()
            return False
        if max(map(abs, residual)) > max(1.5, .5*max(map(abs, y))):
            self.fixed()
            self.outliers += 1
            if self.outliers >= 5:
                self.reset()
                self.recalibrate = True
            return False
        self.outliers = 0
        k = [a/denominator for a in v]
        p = [[(self.p[i][j]-k[i]*v[j])/f["lambda"] for j in PHASES] for i in PHASES]
        self.p = [[(p[i][j]+p[j][i])/2 for j in PHASES] for i in PHASES]
        magnitude = max(1, sum(a*a for a in x))
        hit = False
        for i in PHASES:
            for j in PHASES:
                lo, hi = ((-f["maxSlope"], -f["minSlope"]) if i == j else (-f["crossMax"], f["crossMax"]))
                trial = self.slope[i][j]+residual[i]*k[j]
                hit |= not (lo < trial < hi or lo == trial == hi)
                self.slope[i][j] = clip(trial, lo, hi)
                self.g[i][j] = f["lambda"]*self.g[i][j]+x[i]*x[j]/magnitude
        self.clipped = self.clipped+1 if hit else 0
        if self.clipped >= 3 or not bounded(self.p):
            self.reset()
            return False
        for i in PHASES:
            self.positive[i] += x[i] >= f["minDeltaKw"]
            self.negative[i] += x[i] <= -f["minDeltaKw"]
        self.errors = self.errors[-29:]+[residual]
        self.squared = [sum(r[i]**2 for r in self.errors) for i in PHASES]
        self.count += 1
        self.last = self.now
        if self._tune():
            self.ready = True
        else:
            self.fixed()
        return True

    def _tune(self):
        scale = min(1., 300/max(1., sum(self.g[i][i] for i in PHASES)))
        if (self.count < 60 or min(self.positive+self.negative) < 5 or self.clipped or
                max(self.squared) > 7.5 or not positive(self.g, scale, -2)):
            return False
        a = self.slope
        if any(-a[i][i] <= .01+sum(abs(a[i][j]) for j in PHASES if j != i) for i in PHASES):
            return False
        rows = [sum(row)/3 for row in a]
        columns = [sum(column)/3 for column in zip(*a)]
        h = [[a[i][j]-rows[i]-columns[j]+sum(rows)/3 for j in PHASES] for i in PHASES]
        common_cap = min(5., 1.5/max(sum(map(abs, row)) for row in a))
        shift_cap = min(.5, .3/max(sum(map(abs, row)) for row in h))

        def adjust(gains, i, base, bounds, limit, reference, response):
            lo, hi = max(bounds[0], .5*base), min(bounds[2], limit, 1.5*base)
            if not lo <= base <= hi or response <= .005:
                return False
            target = clip(base*clip(reference/response, .5, 1.5), lo, hi)
            gains[i] = clip(gains[i]+clip(.1*(target-gains[i]), -.02*base, .02*base), lo, hi)
            return True

        ref = self.f["nominalSlope"]
        for i in PHASES:
            bounds = self.d["s1"]["gain"]
            if not adjust(self.common, i, bounds[1], bounds, common_cap, ref/3, -rows[i]):
                return False
            for gains, base in zip(self.shift, self.bases):
                if not adjust(gains, i, base, self.d["s2"]["gain"], shift_cap, ref, -1.5*h[i][i]):
                    return False
        return True

    def trace(self):
        return [self.count, int(self.ready), *flatten(self.slope), *flatten(self.p), *flatten(self.g),
                *self.squared, *self.common, *flatten(self.shift)]

    def _latest(self, folder, digest):
        best = None
        for slot in (0, 1):
            path = Path(folder)/f"sensitivity.{slot}"
            try:
                if path.is_symlink() or (os.name == "posix" and path.stat().st_mode & 0o777 != 0o600):
                    continue
                raw = path.read_bytes()
            except OSError:
                continue
            if len(raw) != 336 or zlib.crc32(raw[:328]) != struct.unpack_from("<I", raw, 328)[0]:
                continue
            installation, timestamp, *values = RECORD.unpack_from(raw)
            version, binding, count, site, sha = values[21:]
            if (installation != self.installation or timestamp <= 0 or version != 1 or count < 60 or
                    binding != self.d["bindingVersion"] or site.rstrip(b"\0") != self.d["siteId"].encode() or
                    sha.rstrip(b"\0") != digest or any(not 0 <= q <= 7.5 for q in values[18:21])):
                continue
            slope = [values[i:i+3] for i in (0, 3, 6)]
            if not bounded([values[i:i+3] for i in (9, 12, 15)]):
                continue
            if any(not self.f["minSlope"] <= -row[i] <= self.f["maxSlope"] or
                   not -row[i] > .01+sum(abs(row[j]) for j in PHASES if i != j) or
                   any(not abs(row[j]) <= self.f["crossMax"] for j in PHASES if i != j)
                   for i, row in enumerate(slope)):
                continue
            if best is None or best[0] < timestamp:
                best = timestamp, slot, slope
        return best

    def save(self, folder, digest, timestamp):
        if not self.ready or not self.f["enabled"] or timestamp <= 0 or len(digest) != 64:
            return False
        latest = self._latest(folder, digest)
        if latest and timestamp-latest[0] < 21600:
            return False
        base = latest[2] if latest else matrix(-self.f["nominalSlope"])
        if max(abs(x-y)/max(abs(y), self.f["minSlope"]) for x, y in
               zip(flatten(self.slope), flatten(base))) <= .05:
            return False
        raw = RECORD.pack(self.installation, timestamp, *flatten(self.slope), *flatten(self.p),
                          *self.squared, 1, self.d["bindingVersion"], self.count,
                          self.d["siteId"].encode(), digest)
        temp = Path(folder)/"sensitivity.tmp"
        temp.unlink(missing_ok=True)
        with os.fdopen(os.open(temp, os.O_CREAT | os.O_EXCL | os.O_WRONLY | getattr(os, "O_BINARY", 0),
                               0o600), "wb") as stream:
            stream.write(raw+struct.pack("<I4x", zlib.crc32(raw)))
            stream.flush()
            os.fsync(stream.fileno())
        os.replace(temp, Path(folder)/f"sensitivity.{1-latest[1] if latest else 0}")
        return True

    def restore(self, folder, digest, timestamp):
        self.reset()
        latest = self._latest(folder, digest)
        if not self.f["enabled"] or not latest or not 0 <= timestamp-latest[0] <= 86400:
            return False
        self.slope = latest[2]
        return True


# 对应全志小端快照的固定字段和对齐，末尾另有 CRC32 和四字节填充。
RECORD = struct.Struct("<Qq21d3I65s65s2x")


def training(model, seed=17, plant=PLANT):
    def draw():
        nonlocal seed
        seed = (1664525*seed+1013904223) & 0xffffffff
        return seed >> 16

    for number in range(1, 501):
        x = [(draw() % 7-3)*.5 for _ in PHASES]
        if not any(x):
            x[0] = 1.
        y = [u+(draw() % 101-50)*.001 for u in multiply(plant, x)]
        if not model.observe(Event.sample(number, x, y), number*12000):
            raise AssertionError(f"第 {number} 个事件未被接受")
        yield model.trace()


def simulate_day(model, adaptive):
    """2 秒一拍，命令后延迟两拍。对比连续值 S1/S2 控制器，硬锁与整数投影由站级测试覆盖。"""
    excess = variation = 0.
    active = 0
    p = ZERO
    d = model.d
    for n in range(7200):
        disturbance = 244+3*math.sin(n*.016)+(1.5 if (n//30) % 2 else -1.5)
        use = adaptive and model.status(model.now+1) in ("ready", "frozen")
        active += use
        u = [v+(disturbance+1.2*math.sin(n*.04+i*2)) for i, v in enumerate(multiply(PLANT, p))]
        high = u.index(max(u))
        common = model.common[high] if use else d["s1"]["gain"][1]
        step = d["s1"]["stepKw"]
        over = u[high]-d["voltage"]["uHighEnter"]
        request = min(sum(p)+step, d["s1"]["startKw"]+common*over) if over >= 0 else max(0., sum(p)-step)
        error = [v-sum(u)/3 for v in u]
        shift = [(model.shift[0][i] if use else d["s2"]["gain"][1]) *
                 math.copysign(max(0., abs(e)-d["s2"]["deadV"]), e) for i, e in enumerate(error)]
        delta = [clip(request/3+shift[i]-sum(shift)/3-p[i], -1.8, 1.8) for i in PHASES]
        y = multiply(PLANT, delta)
        model.observe(Event.sample(model.last_command+1, delta, y, u, p), model.now+12000)
        for i in PHASES:
            variation += abs(delta[i])
            excess += 8*max(0., u[i]-243)+4*max(0., u[i]+y[i]-243)
        p = [a+b for a, b in zip(p, delta)]
    return excess, variation, active
