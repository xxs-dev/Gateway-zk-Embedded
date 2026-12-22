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


def power_requests(x, extra):
    u, soc, reset = extra[:, :3], x[:, 18], extra[:, -1]
    active = latch(u.max(axis=1), reset, 243, 238)
    requests = teacher.rural_net_kw(x, u, extra[:, 9], charge_ceiling(soc, reset),
                                    discharge_ceiling(soc), active, components=True)
    stopped = (extra[:, 10] != 0) | (u.min(axis=1) <= 198) | (u.max(axis=1) >= 255)
    return tuple(np.where(stopped, 0, value) for value in requests)


def measured_shift(x, extra):
    # 162 含柜内辅电。先扣掉 A 相辅电，再去除共同的充放电分量。
    previous = x[:, 4:7].astype(float) - x[:, 7:10]
    previous[:, 0] -= extra[:, 9]
    previous -= previous.mean(axis=1, keepdims=True)
    return previous


def references(x, extra):
    """把分相爬坡和极值保护写入现有安全盒。调用前必须先填入物理上下界。"""
    u = extra[:, :3]
    net, s1, s4, s5 = power_requests(x, extra)
    measured = measured_shift(x, extra)
    shift, limit = voltage_shift(x[:, 12:15], u, measured)
    previous = bounded_shift(measured, limit)
    # 限制移相的单拍变化，净充放另算。极值相在电压表异步时仍由 PCS 决定支撑方向。
    step = np.where(limit > 1.2, 0.6, 0.4)[:, None]
    lo, hi = x[:, 24:27], x[:, 27:30]
    lower = np.maximum(lo, previous - step + np.minimum(0, net[:, None]) / 3)
    upper = np.minimum(hi, previous + step + np.maximum(0, net[:, None]) / 3)
    # 过压时优先让高相吸收。欠压时低相优先放电。双向可行性优先于爬坡。
    lower = np.where(u >= 243, np.maximum(lo, 0.4), lower)
    upper = np.where(u < 210, np.minimum(hi, -0.4), upper)
    lower = np.where(u < 210, lo, lower)
    upper = np.where(u >= 243, hi, upper)
    feasible = ((lower <= upper).all(axis=1) & (lower.sum(axis=1) <= net)
                & (upper.sum(axis=1) >= net))
    lo[feasible], hi[feasible] = lower[feasible], upper[feasible]
    # 通用护栏只逐相裁切。把本拍可用净额度按移相方向分配到三相，
    # 使三个上界之和不超过增充额度，或三个下界之和不超过放电额度。
    # 无净请求时保留双向移相区间，不把安全盒收窄到单点。
    budget = np.clip(net, lo.sum(axis=1), hi.sum(axis=1))
    edge = project(shift + budget[:, None] / 3, lo, hi, budget, budget)
    charging, discharging = budget > 0, budget < 0
    hi[charging] = np.clip(edge[charging], lo[charging], hi[charging])
    lo[discharging] = np.clip(edge[discharging], lo[discharging], hi[discharging])
    # 只限额仍可能因各相分别裁切而整体反向。用可行零和移相限制另一侧。
    # 硬边界强制同向出力时，保留离零最近的可行点。
    neutral = project(shift, lo, hi, 0, 0)
    lo[charging] = np.clip(neutral[charging], lo[charging], hi[charging])
    hi[discharging] = np.clip(neutral[discharging], lo[discharging], hi[discharging])
    # 通用护栏按绝对电压和负荷推方向。过压相由上面的安全盒优先锁定。
    voltage = x[:, 12:15]
    absolute = np.where(voltage > 235, 1, np.where(voltage < 225, -1, 0))
    compatible = ((absolute == 0) | (absolute == np.sign(s1[:, None]))).all(axis=1)
    load = x[:, 7:10]
    relative = load.mean(axis=1, keepdims=True) - load
    same = ((abs(relative) < 1e-6) | (relative * shift > 0)).all(axis=1)
    x[:, -6:] = 0
    x[:, -6] = np.where(compatible | (u.max(axis=1) >= 243), abs(s1) / 3, 0)
    # 零净移相时三相独立保底会破坏零和，改由模型的成对移相树承担。
    x[:, -5] = np.where(same & (net != 0), abs(shift).min(axis=1), 0)
    x[:, -4] = np.minimum(0, hi.sum(axis=1))
    x[:, -3] = s4
    x[:, -2] = s5


def refresh(states, extra):
    """旧切片的物理量不变，在各时间分区内重算依赖策略的边界和参考量。"""
    x = enabled(states)
    lo, hi = box(x[:, 7:10], x[:, 15:18], x[:, 18], x[:, 19], x[:, 20], extra, x[:, 12:15])
    if (lo > hi).any():
        raise ValueError("分相边界无解")
    x[:, 24:27], x[:, 27:30] = lo, hi
    references(x, extra)
    return x


def scenarios(states, context, rng, count, kind="train"):
    """先按时间分区，再抽取整行负荷、光伏和无功。仅替换 SOC、电压及其派生特征。"""
    grid = states[:, 4:7].sum(axis=1)
    if kind == "import":
        pool = np.flatnonzero((grid > 0) & (context[:, 10] == 0))
    else:
        pool = np.flatnonzero((grid < -0.3) & (states[:, 7:10].sum(axis=1) < 0))
    if not len(pool):
        raise ValueError(f"该分区没有 {kind} 场景需要的台变工况")
    idx = rng.choice(pool, count)
    if kind not in ("high", "import"):
        idx[::2] = rng.integers(len(states), size=len(idx[::2]))
        # 防止固定位置的低、高 SOC 样本只抽到一种负荷。
        rng.shuffle(idx)
    x, extra = states[idx].copy(), context[idx].copy()
    # 在正常区间分层均匀采样，另留两端越界、等号和降额样本。电压独立抽取。
    spans = {"train": (10, 98), "low": (8, 15), "middle": (20, 80), "high": (80, 99), "import": (15, 97)}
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
    cases = sum(anchors.values(), []) if kind == "train" else anchors.get(kind, [])
    for i, (level, voltage) in enumerate(cases[:count]):
        soc[i], mid[i] = level, voltage
    x[:, 18] = soc
    for u in (x[:, 12:15], extra[:, :3]):
        diff = u - u.mean(axis=1, keepdims=True)
        u[:] = np.clip(mid[:, None] + diff.clip(-5, 5), 238 if kind == "high" else 195, 256)
    if kind in ("train", "import"):
        # 训练侧另取分相高压样本，保留原来的取电或倒送状态，不使用留出数据。
        subset = np.flatnonzero((x[:, 4:7].sum(axis=1) > 0) & (np.arange(count) % 3 == 0)
                                & (np.arange(count) >= len(cases)))
        if kind == "import":
            subset = np.arange(count)
        for volts in (x[:, 12:15], extra[:, :3]):
            volts[subset] = rng.uniform(218, 231, (len(subset), 3))
            volts[subset, np.arange(len(subset)) % 3] = rng.uniform(243, 250, len(subset))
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
                                           ("highSocHighVoltageStress", "high"),
                                           ("singleHighImportStress", "import")), start=2):
        if kind == "import" and not ((states[:, 4:7].sum(axis=1) > 0) & (context[:, 10] == 0)).any():
            continue
        yield name, scenarios(states, context, np.random.default_rng(seed + offset), 2048, kind)


def latch(soc, reset, on, off):
    # 断档、切分和独立增强样本都重新判定，不能沿用另一段的锁存值。
    updated = reset.astype(bool) | (soc >= on) | (soc <= off)
    last = np.maximum.accumulate(np.where(updated, np.arange(len(soc)), 0))
    return soc[last] >= on


def dispatch(x, extra):
    """净功率和相间移相分别计算，所有 SOC 段共用调压和倒送策略。"""
    net = power_requests(x, extra)[0]
    shift, limit = voltage_shift(x[:, 12:15], extra[:, :3], measured_shift(x, extra))
    return net / 3, shift, limit


def bounded_shift(shift, limit):
    scale = np.minimum(1, limit / np.maximum(1e-9, abs(shift).max(axis=1)))
    return shift * scale[:, None]


def voltage_shift(cn, u, previous=None):
    low, high = u.min(axis=1), u.max(axis=1)
    emergency = (low < 210) | (high >= 243)
    voltage = np.where(emergency[:, None], u, cn).astype(float)
    delta = voltage - voltage.mean(axis=1, keepdims=True)
    gain = np.where(low < 207, 0.12, np.where(emergency, 0.10, 0.11))
    correction = gain[:, None] * np.sign(delta) * np.maximum(0, abs(delta) - 0.35)
    correction -= correction.mean(axis=1, keepdims=True)
    limit = np.where(emergency, 1.5, 1.2)
    # 用当前实测移相做起点，保留九成以消除长期偏置，不把增量当稳态设定。
    prior = 0 if previous is None else 0.9 * bounded_shift(previous, limit)
    step = np.where(emergency, 0.6, 0.4)
    return bounded_shift(prior + bounded_shift(correction, step), limit), limit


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
    # 前两相确定后用第三相补足，避免零净移相留下浮点余数。
    neutral = net == 0
    target[neutral, 2] = -target[neutral, :2].sum(axis=1)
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
    train, extra = refresh(states[:split], context[:split]), context[:split]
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
    test = refresh(states[split:], context[split:])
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
