"""张庄农网单步教师。辅助表只供生成标签、重算边界和离线比较，不进入模型。"""

import hashlib

import numpy as np

import teacher_solver as teacher

SOC_MIN, SOC_MAX = 10, 98
DERATE_START, RELEASE = 97, 97.5
DISCHARGE_FULL = 12
SOC_CONFIG = dict(socThresholds=[SOC_MIN, SOC_MAX], socDerateRange=[DERATE_START, SOC_MAX],
                  socRelease=RELEASE, socDerateNetKw=[30, 0], dischargeRampSoc=[SOC_MIN, DISCHARGE_FULL],
                  dischargeRampNetKw=[0, 30], reserveBelowSoc=15, reserveMaxKw=3)

EQUIPMENT = dict(gridMinPhaseKw=-23.3, gridMaxPhaseKw=23.3, lowV=198, highV=255,
                 demandLimitKw=70, maintenanceKw=0, planKw=[0] * 4)
RATINGS = dict(transformerKva=100, gridLimitKva=70, pcsLimitKva=70, phaseLimitKva=23.3,
               gridReserveKvaPerPhase=23.0, pcsReserveKvaPerPhase=23.1, **SOC_CONFIG)
CONTEXT = "teacher_inputs.csv"
HEADER = "pcsUa,pcsUb,pcsUc,cnQa,cnQb,cnQc,pcsQa,pcsQb,pcsQc,auxAkw,apparentStop,newRun"


def read_context(csv, profile):
    if any(profile.get(key) != value for key, value in SOC_CONFIG.items()):
        raise ValueError("张庄 SOC 配置与教师不一致，请重新清洗并打包")
    side = csv.parent / CONTEXT
    for path, key in ((csv, "historySha256"), (side, "teacherInputsSha256")):
        if hashlib.sha256(path.read_bytes()).hexdigest() != profile[key]:
            raise ValueError("张庄切片与教师辅助表不配套")
    with side.open(encoding="utf-8") as stream:
        if stream.readline().strip() != HEADER:
            raise ValueError("教师辅助表列名或顺序错误")
        values = np.loadtxt(stream, delimiter=",", ndmin=2)
    if values.shape[1] != len(HEADER.split(",")) or not np.isfinite(values).all():
        raise ValueError("教师辅助表不完整")
    return values


def charge_ceiling(soc, reset):
    locked = latch(soc, reset, SOC_MAX, RELEASE)
    fraction = np.clip((SOC_MAX - soc) / (SOC_MAX - DERATE_START), 0, 1)
    return np.where(locked, 0, 30 * fraction)


def discharge_ceiling(soc):
    return 30 * np.clip((soc - SOC_MIN) / (DISCHARGE_FULL - SOC_MIN), 0, 1)


def box(load, tq_q, soc, charge, discharge, extra, cn_voltage=None, reset=None):
    """台变和 PCS 分相圆的交集。三相视在之和最多分别为 69 和 69.3 kVA。"""
    u, cn_q, pcs_q = extra[:, :3], extra[:, 3:6], extra[:, 6:9]
    q = np.maximum(abs(tq_q), abs(tq_q - cn_q))
    grid = np.sqrt(np.maximum(0, 23.0 ** 2 - q ** 2))
    pcs = np.sqrt(np.maximum(0, 23.1 ** 2 - pcs_q ** 2))
    # 两个方向分别按三等份预留 BMS 可用功率，不用相间抵消扩大额度。
    up = np.minimum(pcs, charge[:, None] / 3) * np.clip((u - 198) / 7, 0, 1)
    down = np.minimum(pcs, discharge[:, None] / 3) * np.clip((255 - u) / 5, 0, 1)
    lo, hi = np.maximum(-down, -grid - load), np.minimum(up, grid - load)
    stop = ((u <= 198) | (u >= 255)).any(axis=1) | (extra[:, 10] != 0)
    # 无功本身超出运行余量时没有有功解，交由清洗层统计。
    lo[(q > 23) | (abs(pcs_q) > 23.1)] = np.inf
    lo[stop] = hi[stop] = 0
    # 护栏只认识独立的分相上下界。按零和移相分配两端的净功率额度，
    # 使任意三相建议经裁切后都不越过 SOC 红线，同时保留反向支撑能力。
    reset = extra[:, -1] if reset is None else reset
    ceiling, floor = charge_ceiling(soc, reset), -discharge_ceiling(soc)
    taper, low = ceiling < 30, floor > -30
    lower_sum, upper_sum = lo.sum(axis=1), hi.sum(axis=1)
    conflict = (low & (upper_sum < floor)) | (taper & (lower_sum > ceiling))
    lo[conflict] = np.inf
    active = (low | taper) & (lo <= hi).all(axis=1)
    if active.any():
        voltage = u if cn_voltage is None else cn_voltage
        shift, _ = voltage_shift(voltage[active], u[active])
        # 必须先满足台变双向约束。零和无解时取最接近零的可行点。
        net = np.clip(0, lower_sum[active], upper_sum[active])
        neutral = project(shift, lo[active], hi[active], net, net)
        # 三相独立转成 float32 可能让零和变成微小净充或净放。用同一二进制步长，
        # 第三相补齐前两相，且只在仍符合设备边界时采用。
        rounded = np.rint(neutral * 65536) / 65536
        rounded[:, 2] = -rounded[:, :2].sum(axis=1)
        fits = (net == 0) & ((lo[active] <= rounded) & (rounded <= hi[active])).all(axis=1)
        neutral[fits] = rounded[fits]
        down = neutral + (floor[active] - net)[:, None] / 3
        up = neutral + (ceiling[active] - net)[:, None] / 3
        lo[active] = np.where(low[active, None], np.maximum(lo[active], down), lo[active])
        hi[active] = np.where(taper[active, None], np.minimum(hi[active], up), hi[active])
    return lo, hi


def references(x, extra):
    """将站点请求转换成当前通用护栏能表达的参考量。"""
    u, voltage = extra[:, :3], x[:, 12:15]
    load = x[:, 7:10]
    # S1 按绝对电压判方向，S2 按负荷偏差判方向。跟站点调压相冲时不设单向保底。
    shift, limit = voltage_shift(voltage, u)
    low = (u.min(axis=1) < 210) | (u.mean(axis=1) < 211.6)
    high = (u.max(axis=1) >= 243) | (u.mean(axis=1) >= 241)
    absolute = np.where(voltage > 235, 1, np.where(voltage < 225, -1, 0))
    direction = np.where(low, -1, high.astype(int))
    compatible = ((absolute == 0) | (absolute == direction[:, None])).all(axis=1)
    relative = load.mean(axis=1, keepdims=True) - load
    same = ((abs(relative) < 1e-6) | (relative * shift > 0)).all(axis=1)
    previous = np.maximum(0, x[:, 22] - x[:, 23])
    ceiling = charge_ceiling(x[:, 18], extra[:, -1])
    export = np.maximum(0, -x[:, 4:7].sum(axis=1) - 0.3)
    ramp = np.where(u.max(axis=1) >= 248, 2.1, np.where(high, 1.8, 1.2))
    pv = np.minimum(np.maximum(0, -load.sum(axis=1) - 0.3), previous + np.minimum(export, ramp))
    # S3 的分相硬约束已写入安全盒。S4 和 S5 只保留三相能共同承担的额度。
    x[:, -6:] = 0
    x[:, -6] = np.where(compatible & (direction != 0), np.minimum(limit, ramp / 3), 0)
    x[:, -5] = np.where(same, abs(shift).max(axis=1), 0)
    x[:, -4] = np.minimum(0, x[:, 27:30].sum(axis=1))
    x[:, -3] = np.where(low, 0, np.maximum(0, np.minimum(pv, ceiling) - 3 * limit))
    adequate = (u.min(axis=1) >= 216.3) & (x[:, 27:30].min(axis=1) >= 1)
    x[:, -2] = np.where(adequate, np.minimum(1.2, 3 * np.clip((15 - x[:, 18]) / 5, 0, 1)), 0)


def scenarios(states, context, rng, count, kind="train"):
    """先按时间分区，再抽取整行负荷、光伏和无功。仅替换 SOC、电压及其派生特征。"""
    pool = np.flatnonzero((states[:, 4:7].sum(axis=1) < -0.3) & (states[:, 7:10].sum(axis=1) < 0))
    if not len(pool):
        raise ValueError("该分区没有真实倒送工况，不能构造光伏场景")
    idx = rng.choice(pool, count)
    if kind != "high":
        idx[::2] = rng.integers(len(states), size=len(idx[::2]))
        # 防止固定位置的低、高 SOC 样本只抽到一种负荷。
        rng.shuffle(idx)
    x, extra = states[idx].copy(), context[idx].copy()
    # 在正常区间分层均匀采样，另留两端越界、等号和降额样本。电压独立抽取。
    spans = {"train": (10, 98), "low": (8, 15), "middle": (20, 80), "high": (80, 99)}
    start, end = spans[kind]
    soc = start + (rng.permutation(count) + rng.random(count)) * (end - start) / count
    mid = rng.uniform(238 if kind == "high" else 195, 256, count)
    if kind == "train":
        soc[::12] = rng.uniform(8, 10, len(soc[::12]))
    if kind in ("train", "high"):
        soc[1::12] = rng.uniform(97, 99, len(soc[1::12]))
    anchors = {
        "low": [(10, 205), (9, 220), (11, 205), (12, 210), (15, 230)],
        "middle": [(20, 195), (50, 198), (60, 205), (79.9, 244), (80, 244)],
        "high": [(80, 238), (97, 243), (97.5, 248), (98, 250), (99, 255), (90, 256)],
    }
    cases = sum(anchors.values(), []) if kind == "train" else anchors[kind]
    for i, (level, voltage) in enumerate(cases[:count]):
        soc[i], mid[i] = level, voltage
    x[:, 18] = soc
    for u in (x[:, 12:15], extra[:, :3]):
        diff = u - u.mean(axis=1, keepdims=True)
        u[:] = np.clip(mid[:, None] + diff.clip(-5, 5), 238 if kind == "high" else 195, 256)
    extra[:, -1] = 1
    lo, hi = box(x[:, 7:10], x[:, 15:18], x[:, 18], x[:, 19], x[:, 20], extra, x[:, 12:15])
    x[:, 24:27], x[:, 27:30] = lo, hi
    references(x, extra)
    ok = (lo <= hi).all(axis=1)
    if not ok.any():
        raise ValueError("场景没有可行的分相边界")
    return x[ok], extra[ok]


def stress_sets(states, context, seed):
    for offset, (name, kind) in enumerate((("lowSocStress", "low"), ("middleSocStress", "middle"),
                                           ("highSocHighVoltageStress", "high")), start=2):
        yield name, scenarios(states, context, np.random.default_rng(seed + offset), 2048, kind)


def latch(soc, reset, on, off):
    # 断档、切分和独立增强样本都重新判定，不能沿用另一段的锁存值。
    updated = reset.astype(bool) | (soc >= on) | (soc <= off)
    last = np.maximum.accumulate(np.where(updated, np.arange(len(soc)), 0))
    return soc[last] >= on


def dispatch(x, extra):
    """净功率和相间移相分别计算，所有 SOC 段共用调压和倒送策略。"""
    u, soc = extra[:, :3], x[:, 18]
    net = teacher.rural_net_kw(x, u, extra[:, 9], charge_ceiling(soc, extra[:, -1]), discharge_ceiling(soc))
    shift, limit = voltage_shift(x[:, 12:15], u)
    return net / 3, shift, limit


def voltage_shift(cn, u):
    low, high = u.min(axis=1), u.max(axis=1)
    emergency = (low < 210) | (high > 248)
    voltage = np.where(emergency[:, None], u, cn).astype(float)
    delta = voltage - voltage.mean(axis=1, keepdims=True)
    gain = np.where(low < 207, 0.095, np.where(emergency, 0.07, 0.09))
    shift = gain[:, None] * np.sign(delta) * np.maximum(0, abs(delta) - 0.35)
    shift -= shift.mean(axis=1, keepdims=True)
    limit = np.where(emergency, 1.5, 1.2)
    shift *= np.minimum(1, limit / np.maximum(1e-9, abs(shift).max(axis=1)))[:, None]
    return shift, limit


def project(p, lo, hi, minimum, maximum):
    """先限制每相，再按剩余空间分配净功率修正，不突破分相边界。"""
    p = np.clip(p, lo, hi)
    total = p.sum(axis=1)
    correction = (np.clip(total, minimum, maximum) - total)[:, None]
    room = np.where(correction > 0, hi - p, p - lo)
    return p + room * correction / np.maximum(1e-12, room.sum(axis=1, keepdims=True))


def solve(x, extra, valid):
    # 先守设备和双向净功率边界，再保留分相调压方向。
    base, shift, limit = dispatch(x, extra)
    lo, hi = x[:, 24:27].astype(float), x[:, 27:30].astype(float)
    net = np.clip(3 * base, lo.sum(axis=1), hi.sum(axis=1))
    ceiling = charge_ceiling(x[:, 18], extra[:, -1])
    floor = -discharge_ceiling(x[:, 18])
    if (((floor > -30) & (net < floor - 1e-6)) | ((ceiling < 30) & (net > ceiling + 1e-6))).any():
        raise ValueError("SOC 限制与台变边界冲突")
    target = project(base[:, None] + shift, lo, hi, net, net)
    # 不让低优先级的补电覆盖电压修正。仅锁住物理上能达到的修正量的 90%。
    center = net[:, None] / 3
    change = target - center
    floor = center + 0.9 * change
    lower = np.maximum(lo, np.minimum(target, np.where(change > 1e-6, floor, center - limit[:, None])))
    upper = np.minimum(hi, np.maximum(target, np.where(change < -1e-6, floor, center + limit[:, None])))
    minimum = np.maximum(lower.sum(axis=1), np.minimum(net, 0.9 * net))
    confidence = np.clip(0.98 - 1.8 * (1 - valid.mean(axis=1)), 0.1, 0.98)
    confidence[~valid[:, 18:21].all(axis=1)] = 0.25
    labels = np.column_stack([target, np.zeros_like(target), confidence])
    return labels, (lower, upper, minimum, net)


def enabled(states):
    x = states.copy()
    x[:, 30:36] = [1, 1, 1, 1, 1, 0]
    x[:, 36:42] = np.arange(6, 0, -1) / 6
    return x


def datasets(states, context, split, seed, augment):
    if len(states) != len(context):
        raise ValueError("切片与辅助表行数不符")
    train, extra = states[:split], context[:split]
    if augment:
        new, info = scenarios(train, extra, np.random.default_rng(seed), len(train))
        train, extra = np.vstack([train, new]), np.vstack([extra, info])
    # 同一工况保留一份完整输入和三份缺测输入，留出集不做任何缺测增强。
    train = np.tile(enabled(train), (4, 1))
    extra = np.tile(extra, (4, 1))
    extra[::len(extra) // 4, -1] = 1
    masks = np.random.default_rng(seed + 1).random(train.shape) >= 0.10 / 0.75
    masks[:len(train) // 4] = True
    labels, _ = solve(train, extra, masks)
    test = enabled(states[split:])
    return train, masks, labels, test, np.ones_like(test, dtype=bool)


def soc_edges(soc, net):
    def counts(mask):
        p = net[mask]
        return dict(rows=len(p), netCharge=int((p > 1e-6).sum()), netDischarge=int((p < -1e-6).sum()),
                    neutral=int((abs(p) <= 1e-6).sum()), maxChargeKw=float(p.max(initial=0)),
                    maxDischargeKw=float((-p).max(initial=0)))

    return dict(atMost10=counts(soc <= SOC_MIN), atLeast98=counts(soc >= SOC_MAX))


def evaluate(x, extra, predictions, seconds):
    """离线单步反事实。电压只给定灵敏度，不能从这批分钟均值推断现场闭环效果。"""
    labels, bounds = solve(x, extra, np.ones_like(x, dtype=bool))
    lo, hi, minimum, maximum = bounds
    raw = predictions[:, :3].astype(float)
    guarded = project(raw, *bounds)
    # 另算 PolicyParityCheck 通用护栏的静态投影。它的 SOC 窗口为 0 到 100，无张庄净充锁存。
    _, generic = teacher.solve(x, np.ones_like(x, dtype=bool), 23.3, soc_limits=(0, 100))
    _, _, generic_lo, generic_hi, floor, limits = generic
    generic_p = teacher.reserve(floor, np.clip(raw, generic_lo, generic_hi), limits)

    def inversion(p):
        wrong = (p < lo - 1e-6) | (p > hi + 1e-6)
        total = p.sum(axis=1)
        return float((wrong.any(axis=1) | (total < minimum - 1e-6) | (total > maximum + 1e-6)).mean())

    load = x[:, 7:10].astype(float)
    q = x[:, 15:18] - extra[:, 3:6]
    before = x[:, 4:7] - load
    export = np.maximum(0, -load.sum(axis=1))
    sensitivity = 0.3

    def metrics(p):
        grid = load + p
        total = grid.sum(axis=1)
        apparent = np.hypot(grid, q)
        voltage = extra[:, :3] - sensitivity * (p - before)
        residual = np.maximum(0, -total)
        absorbed = np.maximum(0, export - residual)
        return dict(peakDemandKw=max(0.0, float(total.max())), peakAbsKw=float(abs(total).max()),
                    socEdges=soc_edges(x[:, 18], p.sum(axis=1)),
                    peakApparentKva=float(np.hypot(total, q.sum(axis=1)).max()),
                    peakSumPhaseKva=float(apparent.sum(axis=1).max()),
                    peakPhaseKva=float(apparent.max()), meanPhaseSpreadKw=float(np.ptp(grid, axis=1).mean()),
                    exportKwh=float(residual.sum() * seconds / 3600),
                    absorbedKwh=float(absorbed.sum() * seconds / 3600),
                    absorptionRate=float(absorbed.sum() / max(1e-9, export.sum())),
                    meanVoltageSpreadV=float(np.ptp(voltage, axis=1).mean()),
                    voltageViolationRate=float(((voltage <= 198) | (voltage >= 255)).any(axis=1).mean()))

    return dict(validationRows=len(x), voltageSensitivityVPerKw=sensitivity,
                socPolicy=SOC_CONFIG,
                socRange=[float(x[:, 18].min()), float(x[:, 18].max())],
                pcsVoltageRange=[float(extra[:, :3].min()), float(extra[:, :3].max())],
                priorityInversionRate=inversion(raw), projectedPriorityInversionRate=inversion(guarded),
                expectedClipRate=float((abs(guarded - raw) > 1e-6).any(axis=1).mean()),
                mae=abs(predictions - labels).mean(axis=0).tolist(),
                baseline=metrics(np.zeros_like(load)), teacher=metrics(labels[:, :3]),
                genericShieldClipRate=float((abs(generic_p - raw) > 1e-8).any(axis=1).mean()),
                rawModel=metrics(raw), projectedModel=metrics(guarded), genericShield=metrics(generic_p))
