"""无模型站级规则的独立参考实现。输入顺序见 SitePoint。"""
import math
if __package__:
    from .site_limits import HEADROOM_DEFAULTS, model_contract_sha
else:
    from site_limits import HEADROOM_DEFAULTS, model_contract_sha
from dataclasses import dataclass, field

RULE_ONLY, STOP_REQUIRED, NO_AUTH, UNKNOWN_WRITE, PAUSED = range(1, 6)
OPERATOR_PAUSING, OPERATOR_PAUSED, OPERATOR_RECOVERING = 4194304, 8388608, 16777216
MISSING_INPUT, PROTECTION, VOLTAGE_STOP = 1, 2, 8
VOLTAGE_HIGH, VOLTAGE_LOW, HARDWARE_LOCKOUT = 1024, 2048, 4096
WAITING_FOR_START, START_ELIGIBLE = 8192, 16384
MISSING_AUTHORITY, WRITE_UNCERTAIN, SAMPLE_NOT_NEW = 32768, 65536, 131072


READBACK_WARNING, WRITE_RECOVERED, GRID_TRIP, SLOW_HELD = 262144, 524288, 1048576, 2097152
HARD_PROTECTION, RECOVERABLE_GRID_TRIP = 1, 2


@dataclass
class State:
    readbackFailures: int = 0
    writeConfirmations: int = 0
    confirmed: tuple = ()
    contract: str = ""
    revision: int = 0
    charge: bool = False
    discharge: bool = False
    stopped: bool = False
    frozen: bool = False
    hardwareLockout: bool = False
    waitingForStart: bool = False
    headroomLatch: bool = False
    headroomSinceMs: int = 0
    headroomRevision: int = 0
    lastPowerMs: int = 0
    lastPowerSequence: int = 0
    gap: bool = False
    low: list = field(default_factory=lambda: [False]*3)
    high: list = field(default_factory=lambda: [False]*3)
    healthy: int = 0
    required: int = 0
    last: int = 0
    lastVoltageMs: int = 0
    slow: int = 0
    sequence: int = 0
    operatorPausing: bool = False
    operatorPaused: bool = False
    operatorRecovering: bool = False


@dataclass
class Result:
    physicalOnly: bool = False
    status: int = STOP_REQUIRED
    steps: tuple = (0, 0, 0)
    charge: float = 0
    discharge: float = 0
    gross_charge: float = 0
    gross_discharge: float = 0
    request: list = field(default_factory=lambda: [0.]*6)
    lo: list = field(default_factory=list)
    hi: list = field(default_factory=list)
    reasons: int = 0
    startEligible: bool = False


def device_protection(pcs_fault, bms_level, emergency_stop):
    """一级、二级告警只通过实时允许量降容。"""
    return pcs_fault or bms_level >= 3 or emergency_stop


def clip(x, low=0., high=1.):
    return min(high, max(low, x))


def total(v):
    return v[0]+v[1]+v[2]


def center(v):
    return [x-total(v)/3 for x in v]


def scale(v, limit):
    ratio = min(1., limit/max(1e-9, *map(abs, v)))
    return [x*ratio for x in v]


def up(x):
    n = math.ceil(x*10)
    return n + (n/10 < x)


def down(x):
    return -up(-x)


def headroom_window(d, n, state, out, sample, utc, low, contract):
    if not n["enabled"] or not d["enabled"][4] or not 0 <= utc < 1440:
        if n["enabled"] and d["enabled"][4]:
            out.reasons |= 128
        state.headroomLatch = False
        return False
    elapsed = (utc+d["tariff"]["utcOffsetMin"]-n["startMinuteOfDay"]) % 1440
    duration = (n["endMinuteOfDay"]-n["startMinuteOfDay"]) % 1440
    inside = elapsed < duration and low > n["exitSocPct"]
    same_contract = state.revision and state.contract == contract
    if (not inside or (state.headroomRevision != d["revision"] and not same_contract)
            or not 0 <= sample-state.headroomSinceMs < (elapsed+1)*60000):
        state.headroomLatch = False
    if state.headroomLatch:
        state.headroomRevision = d["revision"]
    return inside


@dataclass(frozen=True)
class HeadroomPlan:
    active: bool
    target: float
    lo: tuple


def headroom_plan(n, x, confirmed, out, maximum, active, stale):
    if not active:
        return HeadroomPlan(False, 0., tuple(out.lo))
    # 189 减去含辅电的 162，避免把 A 相辅电误当成放电空间。
    grid = total(x)
    current = max(0., -total(confirmed))
    ramp = n["rampPhaseKw"]
    increase = not stale and grid >= n["reverseRetreatKw"] and maximum < n["uMaxHoldV"]
    cap = clip(grid-total(x[9:12])-n["exportGuardKw"], 0., n["maxDischargeKw"])
    if grid < 0 or maximum >= n["uMaxRetreatV"]:
        # 负荷突降时先满足防逆流上限，再按电压和爬坡回撤。
        cap = min(cap, max(0., current-3*ramp))
    elif not increase:
        cap = min(cap, current)
    lo = out.lo.copy()
    if stale or current > 0 or cap > 0:
        for i, power in enumerate(confirmed):
            floor = power-ramp if increase else power
            lo[i] = clip(min(0., floor)-1e-10, out.lo[i], out.hi[i])
    discharge = min(cap, current+3*ramp)
    return HeadroomPlan(True, -math.floor(discharge*10+1e-9)/10, tuple(lo))


def evaluate(d, x, state, sample, slow=None, sequence=None, utc=0, valid=True, authorized=True,
             maintenance=False, gap=False, approved=None, *, held=False, power_held=False,
             operator_pause=False, operator_resume=False, _manual_reset=False):
    out = Result()
    s = state
    slow = sample if slow is None else slow
    sequence = slow if sequence is None else sequence
    c, soc, v, a, b, h, r = (d[key] for key in ("capacity", "soc", "voltage", "s1", "s2", "s4", "s5"))
    hard = (approved or d)["capacity"]
    enabled = d["enabled"]

    newer = sample > s.last
    interrupted = gap or s.gap or (s.last > 0 and sample-s.last > 2*d["periodMs"])
    gap = interrupted or not s.revision
    if newer and sample-s.lastVoltageMs > 30000:
        s.low, s.high = [False]*3, [False]*3
    failures = 0 if gap else s.readbackFailures
    confirmations = 0 if interrupted or not newer else s.writeConfirmations
    s.writeConfirmations = s.readbackFailures = 0
    was_frozen = s.frozen
    s.last = max(s.last, sample)
    s.gap = True
    if gap:
        s.healthy = 0
    grid_trip = len(x) > 52 and x[52] == RECOVERABLE_GRID_TRIP
    if grid_trip:
        s.waitingForStart = s.stopped = True
        out.reasons |= GRID_TRIP | VOLTAGE_STOP
    if len(x) > 52 and math.isfinite(x[52]) and x[52] not in (0, RECOVERABLE_GRID_TRIP):
        s.hardwareLockout = True
    if operator_pause and not s.operatorPaused:
        s.operatorPausing, s.operatorRecovering = True, False
        s.healthy = 0
    if s.operatorRecovering and (s.hardwareLockout or s.frozen or not authorized or grid_trip
                                 or (valid and len(x) == 54 and x[53] != 1)):
        s.operatorRecovering, s.operatorPaused = False, True
    manual = s.operatorPausing or s.operatorPaused or s.operatorRecovering
    if s.hardwareLockout or manual:
        s.headroomLatch = False
    if s.operatorPausing:
        out.reasons |= OPERATOR_PAUSING
    if s.operatorPaused:
        out.reasons |= OPERATOR_PAUSED
    if s.operatorRecovering:
        out.reasons |= OPERATOR_RECOVERING

    physical_protection = valid and len(x) == 54 and (
        x[36] > hard["transformerKva"] or x[37] > hard["pcsKva"]
        or total(x[6:9]) > hard["transformerKva"] or total(x[27:30]) > hard["pcsKva"]
        or any(x[6+i] < 0 or x[27+i] < 0 or x[27+i] > hard["pcsPhaseKva"]
               or x[15+i] <= 0 or x[15+i] > 400 or x[24+i] <= 0 or x[24+i] > 400 for i in range(3)))

    def cancel_recovery():
        s.operatorRecovering, s.operatorPaused, s.healthy = False, True, 0
        out.reasons = (out.reasons & ~OPERATOR_RECOVERING) | OPERATOR_PAUSED

    if manual and physical_protection:
        if s.operatorRecovering:
            cancel_recovery()
        out.reasons |= PROTECTION

    def stop(reason):
        if s.frozen:
            out.status = UNKNOWN_WRITE
            out.reasons |= WRITE_UNCERTAIN
            if physical_protection:
                out.reasons |= PROTECTION
        if s.gap:
            s.healthy = 0
        if s.hardwareLockout:
            out.reasons |= HARDWARE_LOCKOUT
        out.reasons |= reason
        return out

    if (valid and len(x) == 54 and x[53] != 1) or (s.frozen and (not valid or not newer or not authorized)):
        s.frozen = True
        out.status = UNKNOWN_WRITE
        return stop(WRITE_UNCERTAIN)
    if not authorized:
        out.status = NO_AUTH
        return stop(MISSING_AUTHORITY)
    if not newer:
        return stop(MISSING_INPUT | SAMPLE_NOT_NEW)
    if (not valid or min(slow, sequence) <= 0 or len(x) != 54 or x[51] not in (0, 1, 2)
            or x[52] not in (0, HARD_PROTECTION, RECOVERABLE_GRID_TRIP) or not all(abs(k) <= 1e7 for k in x) or min(x[36:49]) < 0
            or not all(0 < y <= 3000 for y in x[41:43])):
        return stop(1)
    l, top = sorted(x[39:41])
    if top > 100 or top-l > soc["maxSpread"]:
        return stop(4)
    night = {**HEADROOM_DEFAULTS, **d.get("headroomRelease", {})}
    u, prev = x[24:27], [x[9]-x[38], x[10], x[11]]
    load = [g-p for g, p in zip(x, prev)]
    minimum, maximum = min(u), max(u)
    stopped = x[51] == 0
    starting = x[51] == 2
    mismatch = False
    if (starting or stopped) and not s.waitingForStart:
        s.waitingForStart, s.healthy = True, 0
    zero_confirmed = all(value == 0 for value in x[30:33])
    for i in range(3):
        ramp = (d.get("readbackRampAllowance", 1)*abs(x[30+i]-s.confirmed[i])
                if s.confirmed and not gap and not s.frozen else 0.)
        tolerance = d.get("readbackToleranceKw", .05)
        if (abs(x[18+i]-x[30+i]) > tolerance
                or abs(prev[i]-x[18+i]) > d.get("branchReadbackToleranceKw", tolerance)+ramp
                or abs(x[33+i]-x[21+i]) > d.get("heldQToleranceKvar", c["qMarginKvar"])):
            mismatch = True
        s.low[i] = u[i] <= v["uLowTrigger"] or (s.low[i] and u[i] < v["uLowExit"])
        s.high[i] = u[i] >= v["uHighEnter"] or (s.high[i] and u[i] > v["uHighExit"])
    s.lastVoltageMs = sample
    s.confirmed = tuple(x[30:33])
    measured_zero = all(abs(p) <= .05 for p in x[18:21])
    stopped_at_zero = stopped and zero_confirmed and measured_zero
    if s.frozen:
        if not (mismatch or physical_protection or starting or grid_trip or held) and (not stopped or stopped_at_zero):
            s.writeConfirmations = confirmations+1
        if not s.writeConfirmations or (not stopped and s.writeConfirmations < 2):
            out.status = UNKNOWN_WRITE
            if s.writeConfirmations:
                s.gap = False
            s.healthy = 0
            return stop(WRITE_UNCERTAIN)
        s.frozen = False
        s.writeConfirmations = 0
        out.reasons |= WRITE_RECOVERED
    debounce = d.get("readbackDebounceCycles", 3)
    if mismatch:
        out.reasons |= READBACK_WARNING
        s.readbackFailures = min(failures+1, debounce)
    readback_trip = not s.operatorPaused and mismatch and s.readbackFailures >= debounce
    protection = physical_protection or readback_trip
    if held:
        out.reasons |= SLOW_HELD
    hold = mismatch or held
    low, high = any(s.low), any(s.high)
    stale_power = hold or power_held or slow <= s.lastPowerMs or sequence <= s.lastPowerSequence
    s.lastPowerMs, s.lastPowerSequence = max(s.lastPowerMs, slow), max(s.lastPowerSequence, sequence)
    can_enter = not (hold or s.waitingForStart or s.required or s.stopped or was_frozen or stopped or starting)
    # 外部开机允许带载。先核对回读、容量和锁存，再清守候，保留后面的版本检查。
    if not (manual or stopped or starting or grid_trip or hold) and s.waitingForStart and not protection and not s.hardwareLockout:
        s.waitingForStart = s.stopped = False
        s.healthy = s.required = 0
    contract = model_contract_sha(d) if s.revision != d["revision"] else s.contract
    inside = headroom_window(d, night, s, out, sample, utc, l, contract)
    if s.revision and s.revision != d["revision"] and s.contract != contract:
        s.healthy, s.slow, s.sequence = 0, slow, sequence
        s.required = max(s.required, v["recoverCycles"])
        out.reasons |= 512
    releases = (max(10.5, soc["socLowRelease"]), min(97.5, soc["socHighRelease"]), v["uDerateLow"], v["uDerateHigh"])
    if not s.revision:
        s.limits = releases
    s.limits = tuple(fn(old, new) for fn, old, new in zip((max, min, max, min), s.limits, releases))
    s.revision = d["revision"]
    s.contract = contract
    hard_low, hard_high = minimum <= v["uHardMin"], maximum >= v["uHardMax"]
    outside_low, outside_high = minimum < s.limits[2], maximum > s.limits[3]
    watching = s.waitingForStart or s.required or s.hardwareLockout
    if hard_low or (watching and outside_low):
        out.reasons |= VOLTAGE_LOW
    if hard_high or (watching and outside_high):
        out.reasons |= VOLTAGE_HIGH
    if stopped and (outside_low or outside_high):
        s.stopped = True
    if protection:
        if s.operatorRecovering:
            cancel_recovery()
        if readback_trip and not s.hardwareLockout:
            s.healthy, s.gap = 0, False
        return stop(PROTECTION)
    if s.waitingForStart or s.stopped or s.hardwareLockout:
        s.required = max(s.required, v["recoverCycles"])
    if s.hardwareLockout:
        if (_manual_reset and not was_frozen and not hold and stopped_at_zero and x[52] == 0
                and not outside_low and not outside_high):
            s.hardwareLockout = False
            return stop(WAITING_FOR_START)
        return stop(PROTECTION)
    at_zero = zero_confirmed and not hold and measured_zero
    reached_zero = s.operatorPausing and at_zero and not starting and not grid_trip
    if reached_zero:
        s.operatorPausing, s.operatorPaused = False, True
        out.reasons = (out.reasons & ~OPERATOR_PAUSING) | OPERATOR_PAUSED
    if s.operatorPaused:
        s.healthy, s.gap = 0, False
        if (reached_zero or not operator_resume or operator_pause or was_frozen or not at_zero or starting or grid_trip
                or outside_low or outside_high):
            out.status = PAUSED
            return out
        s.operatorPaused, s.operatorRecovering = False, True
        out.reasons = (out.reasons & ~OPERATOR_PAUSED) | OPERATOR_RECOVERING
    if s.operatorRecovering:
        s.required = max(s.required, v["recoverCycles"])
        if not at_zero or starting or outside_low or outside_high:
            if not zero_confirmed or (not hold and not measured_zero) or starting:
                cancel_recovery()
            s.healthy, s.gap = 0, False
            out.status = PAUSED
            return stop(WAITING_FOR_START)
    if grid_trip or starting or (hold and (stopped or (s.waitingForStart and not s.operatorPausing))):
        s.healthy, s.gap = 0, False
        return stop(WAITING_FOR_START)
    if stopped and (hard_low or hard_high):
        return stop(WAITING_FOR_START | VOLTAGE_STOP)
    if stopped and not zero_confirmed:
        return stop(WAITING_FOR_START | PROTECTION)
    s.gap = False
    recheck = gap or s.operatorRecovering
    s.charge = top >= min(98, soc["socMax"]) or ((recheck or s.charge) and top > s.limits[1])
    s.discharge = l <= max(10, soc["socMin"]) or ((recheck or s.discharge) and l < s.limits[0])
    if s.required and not s.operatorPausing:
        s.healthy = 0 if stopped and (outside_low or outside_high) else min(s.healthy+1, s.required)
        if s.healthy < s.required:
            if s.operatorRecovering:
                out.status = PAUSED
                return stop(WAITING_FOR_START)
            if s.stopped:
                out.reasons |= VOLTAGE_STOP
            return stop(WAITING_FOR_START if s.waitingForStart else (VOLTAGE_STOP if s.stopped else 512))
        s.operatorRecovering = False
        out.reasons &= ~OPERATOR_RECOVERING
        s.stopped = False
        if stopped:
            out.startEligible = True
            return stop(START_ELIGIBLE)
        s.waitingForStart = False
        s.required = 0
    s.limits = (s.limits[0] if s.discharge else releases[0],
                s.limits[1] if s.charge else releases[1], releases[2], releases[3])
    volts = c["dcFactor"]*min(x[41:43])
    if not s.charge and c["chargeKw"]:
        out.gross_charge = min(c["ratedKw"], x[47], volts*min(x[43:45])/1000)
    if not s.discharge and c["dischargeKw"]:
        out.gross_discharge = min(c["ratedKw"], x[48], volts*min(x[45:47])/1000)
    out.charge = min(out.gross_charge, c["chargeKw"]*clip((soc["socMax"]-top)/(soc["socMax"]-soc["socChargeRampStart"])))
    out.discharge = min(out.gross_discharge, c["dischargeKw"]*clip((l-soc["socMin"])/(soc["socDischargeRampEnd"]-soc["socMin"])))
    qg, qp = [], []
    for i in range(3):
        q = max(abs(x[3+i]), abs(x[3+i]-x[12+i]))+c["qMarginKvar"]
        z = max(abs(x[21+i]), abs(x[33+i]))+c["qMarginKvar"]
        if q > c["gridUseKva"] or z > c["pcsUseKva"]:
            return stop(16)
        qg.append(q)
        qp.append(z)
        grid = math.sqrt((c["gridUseKva"]-q)*(c["gridUseKva"]+q))
        pcs = math.sqrt((c["pcsUseKva"]-z)*(c["pcsUseKva"]+z))
        discharge = clip((v["uHardMax"]-u[i])/(v["uHardMax"]-v["uDerateHigh"]))
        charge = clip((u[i]-v["uHardMin"])/(v["uDerateLow"]-v["uHardMin"]))
        out.lo.append(max(-min(pcs, out.gross_discharge/3)*discharge, -grid-load[i], x[30+i]-c["rampPhaseKw"]))
        out.hi.append(min(min(pcs, out.gross_charge/3)*charge, grid-load[i], x[30+i]+c["rampPhaseKw"]))
        if hold or s.operatorPausing:
            out.lo[i] = max(out.lo[i], min(0., x[30+i]))
            out.hi[i] = min(out.hi[i], max(0., x[30+i]))
        if out.lo[i] > out.hi[i]:
            return stop(16)
    lower = max(-out.discharge, -c["exportKw"]-total(load), total(out.lo))
    upper = min(out.charge, c["importKw"]-total(load), total(out.hi))
    if lower > upper:
        return stop(16)
    physical_lo, physical = out.lo, (lower, upper)
    if s.operatorPausing:
        out.physicalOnly = True
        retreat = []
        for i in range(3):
            left = max(out.lo[i], prev[i]-c["rampPhaseKw"])
            right = min(out.hi[i], prev[i]+c["rampPhaseKw"])
            retreat.append(up(left)/10 if left > 0 else (down(right)/10 if right < 0 else 0.))
        out.shift, out.limit = center(retreat), 0.
        target = clip(total(retreat), lower, upper)
        out.envelope = ([0.]*3, 0., lower, upper, target, load, prev, qg, qp)
        project(d, out)
        if out.status == RULE_ONLY:
            net = sum(out.steps)/10
            out.envelope = ([0.]*3, 0., net, net, net, load, prev, qg, qp)
        return out
    if not manual and inside and can_enter and not s.headroomLatch and top >= night["enterSocPct"]:
        s.headroomLatch, s.headroomSinceMs, s.headroomRevision = True, sample, d["revision"]
    plan = headroom_plan(night, x, s.confirmed, out, maximum,
                         s.headroomLatch and not low and (hold or not high), stale_power)
    if hold:
        out.physicalOnly = True
        out.shift, out.limit = center(s.confirmed), 0.
        if plan.active:
            lower = clip(plan.target, *physical)
        target = clip(total(s.confirmed), lower, upper)
        out.envelope = ([0.]*3, 0., lower, upper, target, load, prev, qg, qp)
        project(d, out)
        if plan.active:
            if out.status != RULE_ONLY:
                out.reasons &= ~32
                out.envelope = ([0.]*3, 0., *physical, target, load, prev, qg, qp)
                project(d, out)
            if out.status == RULE_ONLY:
                net = sum(out.steps)/10
                out.envelope = ([0.]*3, 0., net, net, net, load, prev, qg, qp)
        return out

    req = out.request
    charging = max(0., total(prev))
    threshold = v["uChargeSpread"] if maximum-minimum > v["spreadV"] else (
        v["uChargeAux"] if x[38] >= v["auxKw"] else v["uChargeMin"])
    increase = a["boostStepKw"] if maximum >= v["uBoost"] else a["stepKw"]
    ceiling = min(out.charge, max(0., charging-a["stepKw"]) if low or minimum < threshold else charging+increase)
    if enabled[0] and low:
        previous = max(0., -total(prev))
        req[0] = -min(a["limitKw"], max(0., previous-a["stepKw"]) if minimum > v["uLowTrigger"]
                      else min(previous+a["stepKw"], a["gain"][1]*(v["uLowTrigger"]-minimum)))
    elif enabled[0] and high:
        req[0] = min(a["limitKw"], ceiling, a["startKw"]+a["gain"][1]*(maximum-v["uHighEnter"])
                     if maximum >= v["uHighEnter"] else charging)
    # 硬阈值外优先用足当拍允许量，仍受单相爬坡、直流和容量约束。
    if enabled[0] and (hard_low or hard_high):
        req[0] = -min(a["limitKw"], out.discharge) if hard_low else min(a["limitKw"], out.charge)
    prior = center(prev) if enabled[1] else [0.]*3
    shift, limit, step = prior, 0., 0.
    alarm = low or high
    delta = [0.]*3
    if enabled[1]:
        limit, step = b["limitKw"][alarm], b["stepKw"][alarm]
        # 外部设定可能已超过移相上限，先等比例收回。物理爬坡仍对真实回读和确认值检查。
        prior = shift = scale(prior, limit)
        if alarm or (slow > s.slow and sequence > s.sequence):
            offset = center(u if alarm else x[15:18])
            gain = b["gainDeep"] if minimum <= v["uDeepLow"] else (b["gainAlert"] if alarm else b["gain"][1])
            delta = scale(center([math.copysign(gain*max(0., abs(y)-b["deadV"]), y) for y in offset]), step)
            shift = scale([b["retain"]*p+y for p, y in zip(prior, delta)], limit)
    if req[0]:
        depth = [max(0., v["uLowTrigger"]-y if req[0] < 0 else y-v["uHighEnter"]) for y in u]
        if total(depth):
            # S1 按越限深度分配，S2 只叠加本拍增量，避免上拍反向偏置抵消调压。
            limit = limit if enabled[1] else c["rampPhaseKw"]
            step, prior = limit, [0.]*3
            directed = center([req[0]*y/total(depth) for y in depth])
            shift = scale([y+z for y, z in zip(directed, delta)], limit)
    s.slow, s.sequence = max(s.slow, slow), max(s.sequence, sequence)
    if enabled[2]:
        req[2] = min(0., d["s3"]["demandKw"]-(x[49]+x[50]))
    grid = total(x)
    margin = h["marginKw"]
    if enabled[3] and not low and minimum >= threshold and grid < -margin and total(load) < -margin:
        req[3] = min(h["limitKw"], charging+h["stepKw"], ceiling,
                     h["gain"][1]*max(0., min(-total(load)-margin, charging-grid-margin)))
        if h["mode"] == "highOnly" and maximum < v["uHighEnter"]:
            req[3] = min(req[3], max(0., charging-h["stepKw"]))
    if plan.active and not req[3]:
        req[4] = plan.target
        if enabled[1] and plan.target < total(s.confirmed):
            # 先给 S2 留出移相空间，无法同时完成的增放留到下一拍。
            for floor, desired in zip(plan.lo, shift):
                req[4] = min(0., max(req[4], 3*(floor-desired)))
    elif enabled[4] and not (night["enabled"] and (alarm or req[3])):
        if r["mode"] == "reserve":
            req[4] = r["reserveKw"]*clip((r["reserveSoc"]-l)/(r["reserveSoc"]-soc["socMin"]))
        elif 0 <= utc < 1440:
            minute = (utc+d["tariff"]["utcOffsetMin"]) % 1440
            req[4] = next(r["planKw"][k] for start, end, k in d["tariff"]["segments"] if start <= minute < end)
        else:
            out.reasons |= 128
    if enabled[5] and maintenance:
        req[5] = d["s6"]["maintenanceKw"]
    prefer_low = hard_low or (low and not hard_high)
    for i in range(6):
        if i or not (hard_high or hard_low):
            req[i] = min(req[i], ceiling)
        if (prefer_low and req[i] > 0) or (high and not prefer_low and req[i] < 0):
            req[i] = 0.
            out.reasons |= 256
    winner = max((i for i in range(6) if req[i]), key=lambda i: (i == 0, d["weight"][i]), default=None)
    request = 0.
    if winner is not None:
        if any(y*req[winner] < 0 for y in req):
            out.reasons |= 256
        request = max((y for y in req if y*req[winner] >= 0), key=abs)
    guard = plan.active and (winner is None or (winner == 4 and not req[2] and not req[5]))
    if guard:
        out.lo = list(plan.lo)
        lower = clip(max(plan.target, total(plan.lo)), *physical)
    active_min = lower
    correction = lower > max(0., request) or upper < min(0., request)
    if correction:
        radii = [math.sqrt((c["gridUseKva"]-q)*(c["gridUseKva"]+q)) for q in qg]
        grid_required = (total(load) < -c["exportKw"] or any(p < -g for p, g in zip(load, radii))) if lower > 0 else (
            total(load) > c["importKw"] or any(p > g for p, g in zip(load, radii)))
        if grid_required:
            out.reasons |= 64
        target = up(lower)/10 if lower > 0 else down(upper)/10
        lower = upper = target
    else:
        target = clip(request, lower, upper)
        lower, upper = max(lower, min(target, .9*target)), min(upper, max(target, .9*target))
    out.shift, out.limit = shift, limit
    out.envelope = (prior, step, lower, upper, target, load, prev, qg, qp)
    result = project(d, out)
    if result.status == RULE_ONLY:
        if correction:
            net = sum(out.steps)/10
            out.envelope = (prior, step, net, net, net, load, prev, qg, qp)
        return result
    # 仅在九成目标没有整数解时向零收缩。不得越过物理净限，不能反向生成功率。
    if not correction:
        lower = max(active_min, min(0., target))
        upper = min(physical[1], max(0., target))
    out.reasons &= ~32
    out.envelope = (prior, step, lower, upper, target, load, prev, qg, qp)
    if correction or project(d, out).status != RULE_ONLY:
        out.shift = [0.]*3
        out.reasons &= ~32
        project(d, out)
    if out.status != RULE_ONLY and lower <= 0 <= upper:
        # 停用移相时仍须针对两路真实回读复验零功率。
        out.envelope = ([0.]*3, 0., 0., 0., 0., load, prev, qg, qp)
        out.reasons &= ~32
        project(d, out)
        if out.status == RULE_ONLY:
            return out
    if out.status != RULE_ONLY:
        out.reasons &= ~32
        out.physicalOnly = True
        out.shift = shift
        # 先解除移相，再逐步释放腾库的分相和净功率软限。
        out.envelope = (prior, step, active_min, physical[1], target, load, prev, qg, qp)
        project(d, out)
        if guard and out.status != RULE_ONLY:
            out.lo = physical_lo
            out.reasons &= ~32
            project(d, out)
            if out.status != RULE_ONLY:
                out.reasons &= ~32
                out.envelope = (prior, step, *physical, target, load, prev, qg, qp)
                project(d, out)
    if out.status == RULE_ONLY:
        net = sum(out.steps)/10
        out.envelope = (prior, step, net, net, net, load, prev, qg, qp)
    return out


def resetHardwareLockout(d, x, state, sample, **flags):
    """只接受人工确认时的新样本，复位拍不计入回窗次数。"""
    if not state.hardwareLockout:
        return False
    evaluate(d, x, state, sample, _manual_reset=True, **flags)
    return not state.hardwareLockout


def project(d, rule, decoded=None):
    # 同一拍只更新一次锁存。模型只能在规则已通过的盒内重新分相。
    from copy import copy
    out = copy(rule) if decoded is not None else rule
    if decoded is not None and (rule.status != RULE_ONLY or len(decoded) != 3 or not all(abs(y) <= 1e7 for y in decoded)):
        out.status = STOP_REQUIRED
        out.steps = (0, 0, 0)
        return out
    if decoded is not None and rule.physicalOnly:
        return out
    c = d["capacity"]
    prior, step, lower, upper, target, load, prev, qg, qp = out.envelope
    limit, shift = out.limit, out.shift
    desired_shift = shift if decoded is None or rule.request[0] else center(decoded)
    if decoded is not None:
        out.status = STOP_REQUIRED
        target = clip(total(decoded), lower, upper)

    def stop(reason):
        out.reasons |= reason
        return out

    first, last = up(lower), down(upper)
    if first > last:
        return stop(32)
    closest = max(first, min(last, int(math.copysign(math.ceil(abs(target)*10-.5), target))))
    if decoded is not None:
        # 在站级九成保底之内，再约束整数净档相对规则的损失，不能靠分相抵消越界。
        baseline = sum(rule.steps)
        allowance = abs(baseline)//50
        lower, upper = max(first, baseline-allowance), min(last, baseline+allowance)
        closest = max(lower, min(upper, closest))
        first, last = lower, upper

    def candidates():
        for distance in range(max(closest-first, last-closest)+1):
            if closest-distance >= first:
                yield closest-distance
            if distance and closest+distance <= last:
                yield closest+distance

    for n in candidates():
        mean = n/30
        left, right, desired = [], [], []
        for i, (p, y) in enumerate(zip(prior, shift)):
            # 用与最终复验相同的整数差检查开边界，避免浮点舍入漏掉一档。
            low = max(up(out.lo[i]), up(prev[i]-c["rampPhaseKw"]), down(mean+max(-limit, p-step, min(p, y))-.1))
            high = min(down(out.hi[i]), down(prev[i]+c["rampPhaseKw"]), up(mean+min(limit, p+step, max(p, y))+.1))
            if out.physicalOnly:
                low = max(up(out.lo[i]), up(prev[i]-c["rampPhaseKw"]))
                high = min(down(out.hi[i]), down(prev[i]+c["rampPhaseKw"]))
            def legal(k):
                actual = (3*k-n)/30
                power = k/10
                return ((out.physicalOnly or (abs(actual) < limit+.1 and abs(actual-p) < step+.1
                        and min(p, y)-.1 < actual < max(p, y)+.1))
                        and abs(power-prev[i]) <= c["rampPhaseKw"]
                        and math.hypot(load[i]+power, qg[i]) <= c["gridUseKva"]
                        and math.hypot(power, qp[i]) <= c["pcsUseKva"])
            while low <= high and not legal(low):
                low += 1
            while low <= high and not legal(high):
                high -= 1
            left.append(low)
            right.append(high)
            desired.append(mean+desired_shift[i])
        if any(lim > cap for lim, cap in zip(left, right)) or not total(left) <= n <= total(right):
            continue
        # 先投影到可行盒，避免某相禁向时配平需要跨越很多整数档。
        start, end = -400000., 400000.
        for _ in range(32):
            mid = (start+end)/2
            projected = [clip(y+mid, lo/10, hi/10) for y, lo, hi in zip(desired, left, right)]
            if total(projected) < n/10:
                start = mid
            else:
                end = mid
        steps = [math.floor(clip((y+start)*10, lo, hi)) for y, lo, hi in zip(desired, left, right)]
        for _ in range(6):
            if total(steps) == n:
                break
            change = 1 if total(steps) < n else -1
            j = min((i for i in range(3) if left[i] <= steps[i]+change <= right[i]),
                    key=lambda i: change*(steps[i]-10*desired[i]))
            steps[j] += change
        if total(steps) != n:
            continue
        grid_total = pcs_total = 0.
        for i, value in enumerate(steps):
            power = value/10
            actual = (3*value-n)/30
            g = math.hypot(load[i]+power, qg[i])
            p = math.hypot(power, qp[i])
            if not (out.lo[i] <= power <= out.hi[i] and abs(power-prev[i]) <= c["rampPhaseKw"]
                    and g <= c["gridUseKva"] and p <= c["pcsUseKva"]
                    and (out.physicalOnly or (abs(actual) < limit+.1 and abs(actual-prior[i]) < step+.1
                    and min(prior[i], shift[i])-.1 < actual < max(prior[i], shift[i])+.1))):
                break
            grid_total += g
            pcs_total += p
        else:
            if (out.envelope[2] <= n/10 <= out.envelope[3] and -out.discharge <= n/10 <= out.charge
                    and grid_total <= c["gridKva"] and pcs_total <= c["pcsKva"]
                    and -c["exportKw"] <= total(load)+n/10 <= c["importKw"]
                    and sum(max(y, 0) for y in steps)/10 <= out.gross_charge
                    and sum(max(-y, 0) for y in steps)/10 <= out.gross_discharge):
                out.steps, out.status = tuple(steps), RULE_ONLY
                return out
    return rule if decoded is not None else stop(32)
