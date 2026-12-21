"""用 NumPy 批量求解六种策略的分级投影，所有有功都按正充负放处理。"""

from itertools import combinations
import zlib

import numpy as np

FEATURES = (
    "hourSin hourCos minuteOfDayNorm tariffTier tqPa tqPb tqPc loadPa loadPb loadPc "
    "demand15mAvgKw loadSlope1mKwPerMin cnUa cnUb cnUc tqQa tqQb tqQc bmsSoc "
    "availChargeKw availDischargeKw bmsTempMaxC pcsChargeKw pcsDischargeKw "
    "boxMinPa boxMinPb boxMinPc boxMaxPa boxMaxPb boxMaxPc"
).split() + [f"{key}{i}" for key in ("enable", "priorityWeight", "refDemandKw") for i in range(1, 7)]
SATISFACTION = 0.90
SMOOTH = 0.1
MISSING_RATE = 0.10
SOC_MIN, SOC_MAX = 10, 90
VOLTAGE_BASE_V, DEADBAND_V, GAIN_KW_PER_V = 230.0, 5.0, 1.0
# 示例电价只用于离线比较，各档单位为元/千瓦时。
PRICES = np.array([0.25, 0.55, 0.90, 1.20])


def prepare(csv_path, count, rng):
    if zlib.crc32(",".join(FEATURES).encode()) != 0xC172B13B:
        raise ValueError("特征顺序与 Phase 0 不一致")
    if csv_path:
        rows = np.genfromtxt(csv_path, names=True, delimiter=",", encoding="utf-8-sig", ndmin=1)
        # 开关和优先级由增强矩阵生成，现场只需给出工况和六个参考量。
        x = np.zeros((len(rows), 48), dtype=np.float32)
        for i in [*range(30), *range(42, 48)]:
            x[:, i] = rows[FEATURES[i]]
    else:
        x = synthetic(count, rng)
    if (len(x) < 8 or not np.isfinite(x).all() or (x[:, 24:27] > x[:, 27:30]).any()
            or not np.isin(x[:, 3], range(4)).all() or (x[:, [19, 20, 22, 23, 42, 43]] < 0).any()
            or ((x[:, 18] < 0) | (x[:, 18] > 100)).any()):
        raise ValueError("至少需要八行完整工况，请核对电价、功率幅值、SOC 和台区上下界")
    return x


def synthetic(count, rng):
    x = np.zeros((count, 48), dtype=np.float32)
    t = rng.random(count)
    angle = 2 * np.pi * t
    x[:, :4] = np.column_stack((np.sin(angle), np.cos(angle), t, rng.integers(4, size=count)))
    load = rng.uniform(-12, 48, (count, 3))
    previous = rng.uniform(-4, 4, load.shape)
    x[:, 4:7], x[:, 7:10] = load + previous, load
    x[:, 10] = load.sum(axis=1) + rng.normal(0, 8, count)
    x[:, 11] = rng.normal(0, 5, count)
    x[:, 12:15] = rng.uniform(210, 250, load.shape)
    x[:, 15:18] = rng.normal(3, 6, load.shape)
    x[:, 18] = rng.uniform(5, 95, count)
    x[:, 19:21] = rng.uniform(15, 75, (count, 2))
    x[:, 21] = rng.uniform(10, 43, count)
    x[:, 22] = previous.clip(min=0).sum(axis=1)
    x[:, 23] = (-previous).clip(min=0).sum(axis=1)
    x[:, 24:27] = np.maximum(-25, -5 - load)
    x[:, 27:30] = np.minimum(25, 42 - load)
    # 电压与相间转移取各相最大需求幅值，其余四项用全站正负目标。
    x[:, 42] = np.abs(x[:, 12:15] - VOLTAGE_BASE_V).max(axis=1) * GAIN_KW_PER_V
    x[:, 43] = np.abs(load - load.mean(axis=1, keepdims=True)).max(axis=1)
    x[:, 44] = np.minimum(0, 65 - x[:, 10] - x[:, 11])
    x[:, 45] = (-load).clip(min=0).sum(axis=1)
    x[:, 46] = np.choose(x[:, 3].astype(int), [42, 12, -18, -45])
    x[:, 47] = rng.choice([-48, 0, 48], count)
    return x


def rural_net_kw(x, pcs_voltage, aux_kw, ceiling, discharge_limit):
    """张庄下一拍的净功率。全段共用电压和倒送规则，正充负放。"""
    low = pcs_voltage.min(axis=1)
    high = pcs_voltage.max(axis=1)
    mean = pcs_voltage.mean(axis=1)
    previous = x[:, 22] - x[:, 23]
    grid = x[:, 4:7].sum(axis=1)
    load = x[:, 7:10].sum(axis=1)
    # 大压差时从严执行增充门槛。电压偏低时优先抬压，禁止继续买电充电。
    threshold = np.where(high - low > 5, 216.3, np.where(aux_kw >= 1.5, 211.6, 214))
    can_charge = (mean > 212.6) & (low >= threshold)
    undervoltage = np.maximum(210 - low, 211.6 - mean)
    overvoltage = np.maximum(high - 243, mean - 241)
    # 留出 0.3 kW 防止反复反向。扣除储能支路后仍倒送，才把它当成可消纳的光伏。
    available = np.maximum(0, -load - 0.3)
    pv = np.minimum(available, np.maximum(0, previous + np.maximum(0, -grid - 0.3)))
    support = np.where(overvoltage >= 0, 1.2 + 1.5 * overvoltage, 0)
    # 仅临近下限时补电，最多 3 kW，任一相没有余量就停止补电。
    reserve = 3 * np.clip((15 - x[:, 18]) / 5, 0, 1)
    reserve = np.where(can_charge, np.minimum(reserve, 3 * np.maximum(0, x[:, 27:30].min(axis=1))), 0)
    demand = np.maximum(pv, np.maximum(support, reserve))
    # 没有电压支撑或补电需要时，仅吸收净倒送，普通取电工况回到待机。
    ramp = np.where(high >= 248, 2.1, np.where(overvoltage >= 0, 1.8, 1.2))
    charge = np.minimum(demand, np.maximum(0, previous) + ramp)
    charge = np.where(can_charge, charge, np.minimum(charge, np.maximum(0, previous - 1.8)))
    discharge = np.minimum(1.5 * np.maximum(0, undervoltage), np.maximum(0, -previous) + 1.8)
    return np.clip(np.where(undervoltage > 0, -discharge, charge), -discharge_limit, ceiling)


def policy_matrix():
    weights = np.arange(6, 0, -1) / 6
    rows = [np.r_[mask, weights] for mask in np.eye(6)]
    for a, b in combinations(range(6), 2):
        mask = np.zeros(6)
        mask[[a, b]] = 1
        swapped = weights.copy()
        swapped[[a, b]] = weights[[b, a]]
        rows.extend([np.r_[mask, weights], np.r_[mask, swapped]])
    rows.extend([np.r_[np.ones(6), weights], np.r_[np.ones(6), weights[::-1]]])
    return np.asarray(rows, dtype=np.float32)


def augment(states, rng):
    matrix = policy_matrix()
    full = np.repeat(states, len(matrix), axis=0)
    full[:, 30:42] = np.tile(matrix, (len(states), 1))
    # 四分之一保持完整，其余样本提高缺测概率，使总体缺测率约为 10%。
    valid = rng.random(full.shape) >= MISSING_RATE / 0.75
    valid[rng.random(len(full)) < 0.25] = True
    return full, valid


def demands(x):
    """S1、S2 逐相限幅，只有 S3 至 S6 均分全站目标。结果为各相 kW，正充负放。"""
    x = x.astype(np.float64, copy=False)
    if not (x[:, 42:44] >= 0).all():
        raise ValueError("S1 和 S2 每相幅值上限必须非负")
    load = x[:, 7:10]
    delta = x[:, 12:15] - VOLTAGE_BASE_V
    shape = (len(x), 6, 3)
    target = np.empty(shape)
    kw = np.maximum(abs(delta) - DEADBAND_V, 0) * GAIN_KW_PER_V
    target[:, 0] = np.sign(delta) * np.minimum(kw, x[:, 42:43])
    cap = x[:, 43:44]
    target[:, 1] = np.clip(load.mean(axis=1, keepdims=True) - load, -cap, cap)
    target[:, 2:] = x[:, 44:48, None] / 3
    return target * x[:, 30:36, None]


def reserve(locked, target, limits):
    """两侧分别扣除已锁定功率，只等比缩减本层超出 BMS 余量的增量。"""
    result = np.zeros_like(locked)
    for direction, limit in zip((1, -1), limits):
        used = np.maximum(direction * locked, 0)
        extra = np.maximum(direction * target, 0) - used
        total = extra.sum(axis=1, keepdims=True)
        free = np.maximum(0, limit - used.sum(axis=1, keepdims=True))
        scale = np.minimum(1, free / np.where(total > 0, total, 1))
        result += direction * (used + extra * scale)
    return result


def solve(x, valid, apparent=30.0, soc_limits=(SOC_MIN, SOC_MAX)):
    """先锁定物理和电网边界，再按策略权重从大到小锁定方向和保底值。"""
    x = x.astype(np.float64)
    limits = (x[:, 19:20] * (x[:, 18:19] < soc_limits[1]),
              x[:, 20:21] * (x[:, 18:19] > soc_limits[0]))
    lower = np.maximum(-apparent, -limits[1])
    upper = np.minimum(apparent, limits[0])
    lo, hi = (np.clip(x[:, i:i + 3], lower, upper) for i in (24, 27))
    grid = np.clip(0, lo, hi)
    floor = reserve(np.zeros_like(grid), grid, limits)
    # 台区底线无解时保留设备能力内可达的部分，置信度降到护栏门限之下。
    infeasible = ((floor < x[:, 24:27] - 1e-8) | (floor > x[:, 27:30] + 1e-8)).any(axis=1)
    lo, hi = np.minimum(lo, floor), np.maximum(hi, floor)
    grid_lo, grid_hi = lo.copy(), hi.copy()
    requests = demands(x)
    top = np.zeros_like(grid)
    order = np.argsort(-x[:, 36:42], axis=1, kind="stable")
    for index in order.T:
        demand = requests[np.arange(len(x)), index]
        top = np.where(top == 0, demand, top)
        # 与边端护栏一致，反向已被高优策略锁住时，低优需求不能把可用区间压成保底值。
        demand = np.where(((demand > 0) & (hi > 0)) | ((demand < 0) & (lo < 0)), demand, 0)
        proposed = np.clip(SATISFACTION * demand, lo, hi)
        reserved = reserve(floor, proposed, limits)
        lo = np.where(demand > 0, np.maximum(lo, reserved), lo)
        hi = np.where(demand < 0, np.minimum(hi, reserved), hi)
        floor = np.clip(0, lo, hi)

    # 在剩余区间最小化与最高优先目标、上一周期实际功率的平方差。
    previous = x[:, 4:7] - x[:, 7:10]
    desired = (top + SMOOTH * previous) / (1 + SMOOTH)
    p = reserve(floor, np.clip(desired, lo, hi), limits)
    q = -x[:, 15:18] * x[:, 34:35]
    radius = np.sqrt(np.maximum(0, apparent ** 2 - p ** 2))
    confidence = 0.98 - 1.8 * (1 - valid.mean(axis=1))
    confidence[infeasible | ~valid[:, 18:21].all(axis=1)] = 0.25
    labels = np.column_stack((p, np.clip(q, -radius, radius), confidence.clip(0.1, 0.98)))
    return labels, (grid_lo, grid_hi, lo, hi, floor, limits)


def evaluate(x, predictions, labels, bounds, apparent, seconds, prices=PRICES):
    grid_lo, grid_hi, lo, hi, floor, limits = bounds
    raw = predictions[:, :3]
    grid_p = np.clip(raw, grid_lo, grid_hi)
    guarded = reserve(floor, np.clip(raw, lo, hi), limits)
    # 先排除纯台区限幅，再统计违反高优先级方向或保底值的样本。
    violations = ((grid_p < lo - 1e-6) | (grid_p > hi + 1e-6)).any(axis=1)
    after = ((guarded < lo - 1e-6) | (guarded > hi + 1e-6)).any(axis=1)
    clipped = ((abs(raw - guarded) > 1e-6)
               | (guarded ** 2 + predictions[:, 3:6] ** 2 > apparent ** 2 + 1e-6)).any(axis=1)
    price = np.asarray(prices, dtype=np.float64)[x[:, 3].astype(int)]
    # 验证集等步长，每条工况的增强次数相同，样本均价就是按有效时长加权的均价。
    reference_price = float(price.mean())

    def metrics(p):
        net = x[:, 7:10] + p
        energy = p.sum(axis=1) * (seconds / 3600)
        return {"meanRevenueYuanPerStep": float((-price * energy).mean()),
                "meanNetArbitrageYuanPerStep": float(((reference_price - price) * energy).mean()),
                "peakDemandKw": float(net.sum(axis=1).max()),
                "meanPhaseSpreadKw": float(np.ptp(net, axis=1).mean())}

    return {"validationRows": len(x), "referencePriceYuanPerKwh": reference_price,
            "priorityInversionRate": float(violations.mean()),
            "projectedPriorityInversionRate": float(after.mean()),
            "expectedClipRate": float(clipped.mean()), "mae": abs(predictions - labels).mean(axis=0).tolist(),
            "baseline": metrics(np.zeros_like(raw)), "teacher": metrics(labels[:, :3]),
            "projectedModel": metrics(guarded)}
