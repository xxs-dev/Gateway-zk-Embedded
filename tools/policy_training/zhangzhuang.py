"""张庄农网单步教师。辅助表只供生成标签、重算边界和离线比较，不进入模型。"""

import hashlib

import numpy as np

import teacher_solver as teacher

EQUIPMENT = dict(gridMinPhaseKw=-23.3, gridMaxPhaseKw=23.3, lowV=198, highV=255,
                 demandLimitKw=70, maintenanceKw=0, planKw=[30] * 4)
RATINGS = dict(transformerKva=100, gridLimitKva=70, pcsLimitKva=70, phaseLimitKva=23.3,
               gridReserveKvaPerPhase=23.0, pcsReserveKvaPerPhase=23.1, socThresholds=[15, 80, 95])
CONTEXT = "teacher_inputs.csv"
HEADER = "pcsUa,pcsUb,pcsUc,cnQa,cnQb,cnQc,pcsQa,pcsQb,pcsQc,auxAkw,apparentStop,newRun"


def read_context(csv, profile):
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


def box(load, tq_q, soc, charge, discharge, extra):
    """台变和 PCS 分相圆的交集。三相视在之和最多分别为 69 和 69.3 kVA。"""
    u, cn_q, pcs_q = extra[:, :3], extra[:, 3:6], extra[:, 6:9]
    q = np.maximum(abs(tq_q), abs(tq_q - cn_q))
    grid = np.sqrt(np.maximum(0, 23.0 ** 2 - q ** 2))
    pcs = np.sqrt(np.maximum(0, 23.1 ** 2 - pcs_q ** 2))
    # 两个方向分别按三等份预留 BMS 可用功率，不用相间抵消扩大额度。
    up = np.minimum(pcs, charge[:, None] / 3) * np.clip((u - 198) / 7, 0, 1)
    down = np.minimum(pcs, discharge[:, None] / 3) * np.clip((255 - u) / 5, 0, 1)
    down[soc < 15] = 0
    lo, hi = np.maximum(-down, -grid - load), np.minimum(up, grid - load)
    stop = ((u <= 198) | (u >= 255)).any(axis=1) | (extra[:, 10] != 0)
    # 无功本身超出运行余量时没有有功解，交由清洗层统计。
    lo[(q > 23) | (abs(pcs_q) > 23.1)] = np.inf
    lo[stop] = hi[stop] = 0
    return lo, hi


def references(x, extra):
    # 切片末六列与完整特征最后六列同序，仅启用调压、消纳和常规补电。
    u = extra[:, :3]
    emergency = (u.min(axis=1) < 210) | (u.max(axis=1) > 248)
    # 现有护栏的 S1 使用绝对电压，无法表达三相相对偏差。方向相冲时不设单向保底。
    voltage = x[:, 12:15]
    absolute = np.where(voltage > 235, 1, np.where(voltage < 225, -1, 0))
    relative = voltage - voltage.mean(axis=1, keepdims=True)
    compatible = ((absolute == 0) | (absolute * relative > 0.35)).all(axis=1)
    limit = np.where(emergency, 1.5, 1.2)
    previous = np.maximum(0, x[:, 22] - x[:, 23])
    # S4/S5 在通用护栏里会均分到三相，只把扣除移相余量后能共同承担的部分作为保底。
    regular = np.maximum(0, np.minimum(30, previous + 1.2) - 3 * limit)
    export = np.maximum(0, -x[:, 4:7].sum(axis=1) - 0.3)
    ramp = np.where(u.max(axis=1) >= 248, 2.1, 1.2)
    available = np.minimum(previous + np.minimum(export, ramp), 30 * np.clip(95 - x[:, 18], 0, 1))
    high = (u.max(axis=1) >= 243) | (u.mean(axis=1) >= 241)
    x[:, -6:] = 0
    x[:, -6] = np.where(compatible & (x[:, 18] < 95), limit, 0)
    x[:, -3] = np.where(high & (export > 0) & (x[:, 18] >= 80), np.maximum(0, available - 3 * limit), 0)
    x[:, -2] = np.where(x[:, 18] < 80, regular, 0)


def scenarios(states, context, rng, count, stress=False):
    """只抽取给定分区的完整工况。保留原负荷、倒送和无功，替换 SOC 和两组电压。"""
    pool = np.flatnonzero((states[:, 4:7].sum(axis=1) < -0.3) & (states[:, 7:10].sum(axis=1) < 0))
    if not len(pool):
        raise ValueError("该分区没有真实倒送工况，不能构造光伏场景")
    idx = rng.choice(pool, count)
    if not stress:
        idx[::3] = rng.integers(len(states), size=len(idx[::3]))
    x, extra = states[idx].copy(), context[idx].copy()
    # 只平移电压并限制过大的相间压差，保留三相高低次序。
    mid = rng.uniform(238, 255, count)
    soc = rng.uniform(80, 96, count)
    if not stress:
        mid[::4] = rng.uniform(195, 218, len(mid[::4]))
        mid[1::8] = rng.uniform(218, 238, len(mid[1::8]))
        soc[::4] = rng.uniform(75, 80, len(soc[::4]))
    soc[1::5] = rng.uniform(94, 96, len(soc[1::5]))
    # 每批都带上阈值本身，避免随机抽样漏掉等号触发的硬保护。
    anchors = [(80, 238), (94, 243), (94.5, 248), (95, 250), (96, 255), (90, 256)]
    if not stress:
        anchors += [(75, 195), (79.5, 198), (79.9, 205)]
    for i, (level, voltage) in enumerate(anchors[:count]):
        soc[i], mid[i] = level, voltage
    x[:, 18] = soc
    for u in (x[:, 12:15], extra[:, :3]):
        diff = u - u.mean(axis=1, keepdims=True)
        u[:] = np.clip(mid[:, None] + diff.clip(-5, 5), 238 if stress else 195, 256)
    extra[:, -1] = 1
    lo, hi = box(x[:, 7:10], x[:, 15:18], soc, x[:, 19], x[:, 20], extra)
    x[:, 24:27], x[:, 27:30] = lo, hi
    references(x, extra)
    ok = (lo <= hi).all(axis=1)
    if not ok.any():
        raise ValueError("场景没有可行的分相边界")
    return x[ok], extra[ok]


def latch(soc, reset, on, off):
    # 断档、切分和独立增强样本都重新判定，不能沿用另一段的锁存值。
    updated = reset.astype(bool) | (soc >= on) | (soc <= off)
    last = np.maximum.accumulate(np.where(updated, np.arange(len(soc)), 0))
    return soc[last] >= on


def dispatch(x, extra):
    """根据上一拍实测净充电和当前电压给出每相基准，以及零和的电压修正。"""
    u, soc = extra[:, :3], x[:, 18]
    low, high, mean = u.min(axis=1), u.max(axis=1), u.mean(axis=1)
    previous = np.maximum(0, x[:, 22] - x[:, 23]) / 3
    grid = x[:, 4:7].sum(axis=1)
    # 工程笔记未量化“大压差”，这里按相间极差超过 5 V 使用最严增充条件。
    threshold = np.where(high - low > 5, 216.3, np.where(extra[:, 9] >= 1.5, 211.6, 214))
    increase = (mean > 212.6) & (low >= threshold)
    decrease = (mean < 211.6) | (low < 210)
    regular = previous + np.where(increase, 0.4, np.where(decrease, -0.6, 0))
    full = latch(soc, extra[:, -1], 80, 79.5)
    stop_charge = latch(soc, extra[:, -1], 95, 94.5)
    # 满充时退出常规补电。进入高压区才按剩余倒送增加，回差带保持，转取电则减充。
    enter = (high >= 243) | (mean >= 241)
    leave = (high <= 238) & (mean <= 236)
    ramp = np.where((high >= 238) | (mean >= 236), 0.2, 0.5)
    absorb = np.minimum(np.where(high >= 248, 0.7, 0.4), np.maximum(0, -grid - 0.3) / 3)
    backoff = np.minimum(0.5, np.maximum(0, grid - 0.3) / 3)
    start = enter & increase & (grid < -0.3) & full & ~stop_charge
    # 到 80% 先退常规功率，只有已经进入消纳模式才在回差带保持。
    reset = extra[:, -1].astype(bool) | ~full | leave | stop_charge
    last = np.maximum.accumulate(np.where(start | reset, np.arange(len(x)), 0))
    absorbing = start[last]
    pv = np.where(absorbing, previous - backoff, previous - ramp)
    pv = np.where(start, previous + absorb, pv)
    ceiling = np.where(stop_charge, 0, np.clip(95 - soc, 0, 1) * 10)
    base = np.clip(np.where(full, pv, regular), 0, ceiling)
    emergency = (low < 210) | (high > 248)
    voltage = np.where(emergency[:, None], u, x[:, 12:15])
    delta = voltage - voltage.mean(axis=1, keepdims=True)
    gain = np.where(low < 207, 0.095, np.where(emergency, 0.07, 0.09))
    shift = gain[:, None] * np.sign(delta) * np.maximum(0, abs(delta) - 0.35)
    shift -= shift.mean(axis=1, keepdims=True)
    limit = np.where(emergency, 1.5, 1.2)
    shift *= np.minimum(1, limit / np.maximum(1e-9, abs(shift).max(axis=1)))[:, None]
    return base, shift, limit


def project(p, lo, hi, minimum, maximum):
    """先限制每相，再按剩余空间分配净功率修正，不突破分相边界。"""
    p = np.clip(p, lo, hi)
    total = p.sum(axis=1)
    correction = (np.clip(total, minimum, maximum) - total)[:, None]
    room = np.where(correction > 0, hi - p, p - lo)
    return p + room * correction / np.maximum(1e-12, room.sum(axis=1, keepdims=True))


def solve(x, extra, valid):
    # 固定站点只跑调压、光伏消纳和补电。先守设备和净充边界，再保留分相调压方向。
    base, shift, limit = dispatch(x, extra)
    lo, hi = x[:, 24:27].astype(float), x[:, 27:30].astype(float)
    net = np.clip(3 * base, lo.sum(axis=1), hi.sum(axis=1))
    if ((x[:, 18] >= 95) & (net > 1e-6)).any():
        raise ValueError("满充禁净充与台变边界冲突")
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
    x[:, 30:36] = [1, 0, 0, 1, 1, 0]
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
        full = x[:, 18] >= 95
        return dict(peakDemandKw=max(0.0, float(total.max())), peakAbsKw=float(abs(total).max()),
                    netChargeAt95Rows=int((full & (p.sum(axis=1) > 1e-6)).sum()),
                    peakApparentKva=float(np.hypot(total, q.sum(axis=1)).max()),
                    peakSumPhaseKva=float(apparent.sum(axis=1).max()),
                    peakPhaseKva=float(apparent.max()), meanPhaseSpreadKw=float(np.ptp(grid, axis=1).mean()),
                    exportKwh=float(residual.sum() * seconds / 3600),
                    absorbedKwh=float(absorbed.sum() * seconds / 3600),
                    absorptionRate=float(absorbed.sum() / max(1e-9, export.sum())),
                    meanVoltageSpreadV=float(np.ptp(voltage, axis=1).mean()),
                    voltageViolationRate=float(((voltage <= 198) | (voltage >= 255)).any(axis=1).mean()))

    return dict(validationRows=len(x), voltageSensitivityVPerKw=sensitivity,
                atLeast95Rows=int((x[:, 18] >= 95).sum()),
                socRange=[float(x[:, 18].min()), float(x[:, 18].max())],
                pcsVoltageRange=[float(extra[:, :3].min()), float(extra[:, :3].max())],
                priorityInversionRate=inversion(raw), projectedPriorityInversionRate=inversion(guarded),
                expectedClipRate=float((abs(guarded - raw) > 1e-6).any(axis=1).mean()),
                mae=abs(predictions - labels).mean(axis=0).tolist(),
                baseline=metrics(np.zeros_like(load)), teacher=metrics(labels[:, :3]),
                genericShieldClipRate=float((abs(generic_p - raw) > 1e-8).any(axis=1).mean()),
                rawModel=metrics(raw), projectedModel=metrics(guarded), genericShield=metrics(generic_p))
