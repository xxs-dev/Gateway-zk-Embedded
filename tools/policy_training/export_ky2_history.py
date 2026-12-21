"""将 ky2 窄表、宽表或云端只读历史转换为 36 列脱敏训练工况。"""

import argparse
import csv
from datetime import datetime, timedelta, timezone
import hashlib
import json
import math
import os
from pathlib import Path
import re
import tempfile

import numpy as np

from ky2_source import HistoryError, export_mapping, influx_rows, mysql_metadata, point_map
import teacher_solver as teacher

LOCAL = timezone(timedelta(hours=8))
COLUMNS = teacher.FEATURES[:30] + teacher.FEATURES[42:]
REQUIRED = teacher.FEATURES[4:7] + teacher.FEATURES[12:22]
LOAD = teacher.FEATURES[7:10]
STORAGE = ["cnPa", "cnPb", "cnPc"]
OPTIONAL = LOAD + STORAGE + ["pcsP"]
TIERS = {"deep": 0, "valley": 0, "flat": 1, "peak": 2, "sharp": 3}
DEFAULT_TARIFF = {
    "valleyTime": "23:00-07:00", "flatTime": "07:00-10:00,12:00-17:00,21:00-23:00",
    "peakTime": "10:00-12:00,17:00-19:00", "sharpTime": "19:00-21:00",
    **{name + "Price": float(teacher.PRICES[tier]) for name, tier in TIERS.items() if name != "deep"}
}
DEFAULT_PROFILE = {
    "ratedKw": 125, "capacityKwh": 250, "gridMinPhaseKw": -5, "gridMaxPhaseKw": 42,
    "lowV": 200, "highV": 255, "demandLimitKw": 65, "maintenanceKw": 0,
    "planKw": [42, 12, -18, -45],
}


def equipment(config):
    if config.keys() - DEFAULT_PROFILE.keys():
        raise HistoryError("profile 中有未知设备参数")
    profile = {key: float(config.get(key, value)) for key, value in DEFAULT_PROFILE.items() if key != "planKw"}
    plan = list(map(float, config.get("planKw", DEFAULT_PROFILE["planKw"])))
    if (len(plan) != 4 or not all(map(math.isfinite, [*profile.values(), *plan]))
            or min(profile["ratedKw"], profile["capacityKwh"]) <= 0
            or profile["gridMinPhaseKw"] >= profile["gridMaxPhaseKw"]
            or not 0 < profile["lowV"] < profile["highV"]):
        raise HistoryError("请核对设备额定参数、电压阈值、台区限值和四档计划")
    return dict(profile, planKw=plan)


def epoch(value):
    text = str(value).strip()
    if re.fullmatch(r"\d{10}|\d{13}|\d{16}|\d{19}", text):
        return int(text[:10])
    date = datetime.fromisoformat(text.replace("Z", "+00:00"))
    return int((date if date.tzinfo else date.replace(tzinfo=LOCAL)).timestamp())


def minute(text):
    if not re.fullmatch(r"(?:[01]\d|2[0-3]):[0-5]\d|24:00", text):
        raise HistoryError("电价时段需使用 HH:mm-HH:mm")
    return int(text[:2]) * 60 + int(text[3:])


def tariff_table(records):
    tables, prices = {}, {}
    for record in records:
        row = {key.replace("_", "").lower(): value for key, value in record.items()}
        month = row.get("month") or "*"
        if month in tables or not re.fullmatch(r"\*|\d{4}-(?:0[1-9]|1[0-2])", month):
            raise HistoryError("电价月份重复或格式错误")
        table = np.full(1440, -1, dtype=int)
        clean = {}
        for name, tier in TIERS.items():
            periods = row.get(name + "time")
            if not periods:
                continue
            cost = row.get(name + "price")
            if cost in (None, ""):
                raise HistoryError("有时段缺少对应的电价")
            clean[name + "Price"] = float(cost)
            discharge = row.get("discharge" + name + "price")
            if discharge not in (None, ""):
                clean["discharge" + name.title() + "Price"] = float(discharge)
            spans = []
            for period in periods.split(","):
                a, b = (part.strip() for part in period.split("-"))
                start, end = minute(a), minute(b)
                if start == 1440 or start == end:
                    raise HistoryError("电价时段起止无效")
                indices = np.arange(start, end if end > start else end + 1440) % 1440
                if (table[indices] != -1).any():
                    raise HistoryError("电价时段重叠")
                table[indices] = tier
                spans.append(f"{a}-{b}")
            clean[name + "Time"] = ",".join(spans)
        if (table < 0).any():
            raise HistoryError("分时电价未覆盖全天")
        tables[month], prices[month] = table, clean
    return tables, prices


def scale(field, unit):
    choices = {"kw": 1, "w": 0.001}
    if field.startswith(("tqQ", "cnQ", "pcsQ")):
        choices = {"kvar": 1, "var": 0.001}
    elif field.startswith(("tqS", "pcsS")):
        choices = {"kva": 1, "va": 0.001}
    elif field.endswith(("CurrentA", "ChargeA", "DischargeA")):
        choices = {"a": 1}
    elif field.startswith(("cnU", "tqU", "pcsU")) or field.endswith("DcV"):
        choices = {"v": 1, "mv": 0.001}
    elif field == "bmsSoc":
        choices = {"%": 1, "％": 1, "ratio": 100}
    elif field == "bmsTempMaxC":
        choices = {"°c": 1, "ºc": 1, "℃": 1, "c": 1}
    elif field in ("importKwh", "exportKwh"):
        choices = {"kwh": 1, "wh": 0.001}
    if unit is None:
        return 1
    key = unit.strip().lower()
    if key not in choices:
        raise HistoryError(f"{field} 的单位与物理量不符")
    return choices[key]


def narrow_rows(reader, names, points):
    # 先过滤表计和点码。数百万行中只有少数需要解析时间和物理值。
    time, meter, code, value = [names.index(name) for name in ("time", "meter_id", "point_code", "value")]
    for row in reader:
        key = row[meter], row[code]
        if key in points:
            yield epoch(row[time]), {key: row[value]}


def align(rows, points, units, step, bounds=None):
    """按左闭右开的时间桶取平均。先逐点换算，再合并各簇，缺测不跨桶补值。"""
    fields = set(points.values())
    for group in (LOAD, STORAGE):
        if fields.intersection(group) and not fields.issuperset(group):
            raise HistoryError("负荷表或储能表缺相")
    if not fields.issuperset(REQUIRED) or not (fields.issuperset(LOAD) or fields.issuperset(STORAGE)):
        raise HistoryError("缺少台区、储能电压、BMS 或分相有功字段")
    columns = {}
    for index, (key, field) in enumerate(points.items()):
        unit = units.get(key)
        if isinstance(key, tuple) and not unit:
            unit = units.get(key[1])
        columns[key] = (index, scale(field, unit or units.get(field)))
    buckets = {}
    count = 0
    for timestamp, record in rows:
        if bounds is not None and not bounds[0] <= timestamp < bounds[1]:
            raise HistoryError("测点时间超出声明的时间窗")
        count += 1
        slot = timestamp // step
        if slot not in buckets:
            buckets[slot] = np.zeros((2, len(points)))
        sums, counts = buckets[slot]
        for key, value in record.items():
            if key not in columns or value in ("", None):
                continue
            index, factor = columns[key]
            try:
                number = float(value) * factor
            except ValueError:
                number = np.nan
            sums[index] += number
            counts[index] += 1
    if not buckets:
        raise HistoryError("未找到匹配的历史数据")
    first, last = (min(buckets), max(buckets)) if bounds is None else (bounds[0] // step, bounds[1] // step - 1)
    if last - first >= 2_000_000:
        raise HistoryError("时间跨度过大，请分批拉取或检查时间单位")
    times = np.arange(first, last + 1) * step
    matrix = np.full((len(times), len(points)), np.nan)
    missing = matrix.size
    for slot, (sums, counts) in buckets.items():
        present = counts > 0
        missing -= int(present.sum())
        np.divide(sums, counts, out=matrix[slot - first], where=present)
    data = {}
    for field in fields:
        values = matrix[:, [i for i, name in enumerate(points.values()) if name == field]]
        data[field] = values.max(axis=1) if field == "bmsTempMaxC" else values.sum(axis=1)
    report = {"sourceRows": count, "totalRows": len(times), "missingRate": missing / matrix.size,
              "selectedPoints": len(points), "missingValues": missing,
              "missingRows": sum(int((counts == 0).any()) for _, counts in buckets.values())
                             + len(times) - len(buckets)}
    return times, data, report


def power_changes(power, soc, good):
    # 只比较相邻有效桶，剔除未跳变的量化 SOC 和接近零功率的切换点。
    delta = np.diff(soc)
    mean = (power[1:] + power[:-1]) / 2
    active = good[1:] & good[:-1] & (abs(mean) > 0.1) & (abs(delta) > 1e-8)
    return mean[active], delta[active]


def check_sign(power, soc, good, name, option="--invert-pcs-sign"):
    p, change = power_changes(power, soc, good)
    if len(p) < 3:
        raise HistoryError(f"{name} 与 ΔSOC 有效变化不足三次，无法确认极性，请扩大时间范围")
    # 不减均值，恒功率充电也能核对方向。
    correlation = float(p @ change / (np.linalg.norm(p) * np.linalg.norm(change)))
    if correlation < -0.2:
        raise HistoryError(f"{name} 与 ΔSOC 反相，相关性 {correlation:.3f}，请核实接线和单位，"
                           f"确认极性反转后才使用 {option}")
    if not math.isfinite(correlation) or correlation <= 0.2:
        raise HistoryError(f"{name} 与 ΔSOC 方向不明确，请核对时钟、单位和表计映射")
    return {"correlation": correlation, "samples": len(p)}


def finite_range(values):
    valid = values[np.isfinite(values)]
    return [float(valid.min()), float(valid.max())]


def audit_meters(data, good, step):
    """保留翻转前的三表统计。台区含负荷和发电，方向由正反向电量独立核实。"""
    result = {}
    for key in ("cnTotal", "pcsP", "tqTotal"):
        power = data[key]
        x, y = power_changes(power, data["bmsSoc"], good)
        if not len(x):
            raise HistoryError("有效 SOC 变化不足，无法核对三表方向")
        result[key] = {"samples": len(x), "positiveAgreement": float(np.mean(x * y > 0)),
                       "pearson": float(np.corrcoef(x, y)[0, 1]) if np.ptp(x) and np.ptp(y) else None,
                       "rangeKw": finite_range(power)}
    # 电量表会补记累计值，方向核对只看有效增量的符号，不让单个跳变左右结论。
    net = np.diff(data["importKwh"] - data["exportKwh"]) * 3600 / step
    grid = data["tqTotal"][1:]
    active = np.isfinite(net + grid) & (abs(net) > 0.1) & (abs(grid) > 0.1)
    if active.sum() < 3 or np.mean(net[active] * grid[active] > 0) < 0.8:
        raise HistoryError("台区有功与正反向累计电量方向不一致，无法确认购电为正")
    result["gridEnergy"] = {"samples": int(active.sum()),
                            "agreement": float(np.mean(net[active] * grid[active] > 0))}
    # 训练用分相值，也要核对分相之和与总表的方向。
    for prefix in ("tq", "cn"):
        total = data[prefix + "Total"][good]
        phases = sum(data[prefix + "P" + phase][good] for phase in "abc")
        if np.ptp(total) and np.ptp(phases):
            correlation = float(np.corrcoef(total, phases)[0, 1])
            if correlation < 0.8:
                raise HistoryError("表计三相之和与总有功不一致，请检查测点映射")
            result[prefix + "Total"]["phaseSumPearson"] = correlation
    return result


def demand_bounds(load, lower, upper, limit):
    """把全站购电上限分配到三相，保留原有台区与设备硬限。"""
    # 给 CSV 和 float32 回读留 1 W 余量。反送过大时必须吸收的功率先计入购电。
    target = limit - 0.001
    required = np.maximum(lower, 0)
    grid = load + required
    slack = target - grid.sum(axis=1, keepdims=True)

    def allocate(amount, room):
        total = room.sum(axis=1, keepdims=True)
        return room * np.minimum(1, amount / np.where(total > 0, total, 1))

    # 只在轻载相分配剩余充电额度。单相偏重、全站未超限时不强制放电。
    room = np.maximum(0, np.minimum(target / 3 - grid, upper - required))
    charge = allocate(np.maximum(slack, 0), room)
    # 已超限时优先从重载相扣减，重载相能力不足再分摊到其余相。
    available = np.maximum(0, required - lower)
    excess = np.maximum(-slack, 0)
    cut = allocate(excess, np.minimum(available, np.maximum(grid - target / 3, 0)))
    rest = np.maximum(0, excess - cut.sum(axis=1, keepdims=True))
    cut += allocate(rest, np.maximum(0, available - cut))
    return np.minimum(upper, required + charge - cut)


def features(times, data, step, profile, tables, invert, report, invert_pcs_only=False, context=None):
    def phases(keys):
        return np.column_stack([data[key] for key in keys])

    rural = profile.get("teacher") == "zhangzhuang_01"
    if rural:
        import zhangzhuang as station
        import zhangzhuang_etl as audit
        plausible, extra = audit.prepare(data, report)
    tq, voltage = phases(COLUMNS[4:7]), phases(COLUMNS[12:15])
    soc, temp = data["bmsSoc"], data["bmsTempMaxC"]
    sign = -1 if invert else 1
    storage = phases(STORAGE) * sign if STORAGE[0] in data else tq - phases(LOAD)
    load = phases(LOAD) if LOAD[0] in data else tq - storage
    total = storage.sum(axis=1)
    rated = profile["ratedKw"]
    charge, discharge = data["availChargeKw"], abs(data["availDischargeKw"])
    good = (np.isfinite(np.column_stack(list(data.values()))).all(axis=1)
            & (soc >= 0) & (soc <= 100) & (temp >= -50) & (temp <= 100)
            & (charge >= 0)
            & ((voltage > 0) & (voltage < 400)).all(axis=1)
            & (abs(storage).sum(axis=1) <= rated * 1.2))
    if invert_pcs_only and "pcsP" not in data:
        raise HistoryError("单独翻转 PCS 需要独立的 PCS 总有功")
    if "pcsP" in data:
        pcs = (-1 if invert_pcs_only else sign) * data["pcsP"]
        good &= abs(pcs) <= rated * 1.2
        pcs_charge, pcs_discharge = np.maximum(pcs, 0), np.maximum(-pcs, 0)
    else:
        pcs_charge = np.maximum(storage, 0).sum(axis=1)
        pcs_discharge = np.maximum(-storage, 0).sum(axis=1)

    if rural:
        report["invalidPhysicalRows"] = int((~good).sum()) - report["missingRows"]
        report["invalidPortOrLimitRows"] = int((good & ~plausible).sum())
        good &= plausible

    # 超过额定功率能解释的 SOC 跳变时，剔除跳变点及随后不变的读数。留出量化余量。
    max_delta = 1.2 * rated * step / 3600 / profile["capacityKwh"] * 100 + 0.2
    jumped = np.zeros(len(soc), dtype=bool)
    for i in np.flatnonzero(good[:-1] & good[1:] & (abs(np.diff(soc)) > max_delta)) + 1:
        end = i + 1
        while end < len(soc) and soc[end] == soc[i]:
            end += 1
        jumped[i:end] = True
    report["socJumpRows"] = int((good & jumped).sum())
    good &= ~jumped

    # 检查原始储能方向后再求安全盒，防止反接使负荷和边界一起偏移。
    checks = {"storage": check_sign(total, soc, good, "储能有功")}
    if "cnTotal" in data:
        report["rawMeters"] = audit_meters(data, good, step)
        report["rawRanges"] = {key: finite_range(data[key])
                               for key in ("cnUa", "cnUb", "cnUc", "bmsSoc", "bmsTempMaxC",
                                           "availChargeKw", "availDischargeKw")}
        checks["cnTotal"] = check_sign(sign * data["cnTotal"], soc, good, "储能表总有功")
    if "pcsP" in data:
        checks["pcs"] = check_sign(pcs, soc, good, "PCS 有功", "--invert-pcs-only")
    if STORAGE[0] in data and LOAD[0] in data:
        checks["gridMinusLoad"] = check_sign((tq - load).sum(axis=1), soc, good, "台区减负荷")
    report["socPower"] = checks

    lower = np.maximum(-rated / 3, profile["gridMinPhaseKw"] - load)
    upper = np.minimum(rated / 3, profile["gridMaxPhaseKw"] - load)
    np.maximum(0, lower, out=lower, where=voltage >= profile["highV"])
    np.minimum(0, upper, out=upper, where=voltage <= profile["lowV"])
    if rural:
        audit.audit_signs(data, good, report, check_sign)
        lower, upper = station.box(load, phases(COLUMNS[15:18]), soc, charge, discharge, extra,
                                   voltage, reset=np.r_[True, ~good[:-1]])
    if profile.get("enforceDemandLimit"):
        upper = demand_bounds(load, lower, upper, profile["demandLimitKw"])
    feasible = (lower <= upper).all(axis=1)
    report["infeasibleRows"] = int((good & ~feasible).sum())
    good &= feasible
    report["invalidRows"] = int((~good).sum()) - report["missingRows"]

    # 需量按台区实测总有功。滑窗必须连续完整，断档后重新累计。
    window, lag = 900 // step, 60 // step
    if len(times) < window:
        raise HistoryError("不足完整的 15 分钟需量窗口")
    counts = np.r_[0, np.cumsum(good)]
    keep = np.flatnonzero(counts[window:] - counts[:-window] == window) + window - 1
    if len(keep) < 8:
        raise HistoryError("连续有效窗口不足八行，请检查缺测、物理范围和台区限值")
    cumulative = np.r_[0, np.cumsum(np.where(good, tq.sum(axis=1), 0))]
    demand = (cumulative[keep + 1] - cumulative[keep + 1 - window]) / window
    slope = (load[keep] - load[keep - lag]).sum(axis=1)
    minutes = ((times[keep] // 60 + 480) % 1440).astype(int)
    norm = minutes / 1440
    tiers = np.empty(len(keep), dtype=int)
    for i, timestamp in enumerate(times[keep]):
        month = datetime.fromtimestamp(int(timestamp), LOCAL).strftime("%Y-%m")
        table = tables.get(month, tables.get("*"))
        if table is None:
            raise HistoryError(f"缺少 {month} 的站点电价")
        tiers[i] = table[minutes[i]]

    # S1、S2 取各相最大需求幅值，S3 到 S6 保留全站目标的正负号。
    v, net = voltage[keep], load[keep]
    voltage_cap = abs(v - teacher.VOLTAGE_BASE_V).max(axis=1) * teacher.GAIN_KW_PER_V
    balance_cap = abs(net - net.mean(axis=1, keepdims=True)).max(axis=1)
    forecast = demand + slope
    plan = np.asarray(profile["planKw"])[tiers]
    if profile.get("enforceDemandLimit"):
        # S3 同时考虑当下净负荷和滑窗预测。S5 不为套利额外反送，也不超额充电。
        current = net.sum(axis=1)
        forecast = np.maximum(forecast, current)
        plan = np.clip(plan, -np.maximum(current, 0), np.maximum(0, upper[keep].sum(axis=1)))
        # 电池禁放时可能无法消除已有越限，保留这些工况并单独计数。
        needed = np.maximum(-upper[keep], 0).sum(axis=1)
        allowed = discharge[keep] * (soc[keep] > teacher.SOC_MIN)
        max_grid = current + upper[keep].sum(axis=1) + np.maximum(needed - allowed, 0)
        report["demandLimitUnreachableRows"] = int((max_grid > profile["demandLimitKw"]).sum())
        report["maxGridAtBoxUpperKw"] = float((current + upper[keep].sum(axis=1)).max())
    rows = np.column_stack((
        np.sin(2 * np.pi * norm), np.cos(2 * np.pi * norm), norm, tiers, tq[keep], net, demand, slope,
        v, phases(COLUMNS[15:18])[keep], soc[keep], charge[keep], discharge[keep], temp[keep],
        pcs_charge[keep], pcs_discharge[keep], lower[keep], upper[keep], voltage_cap, balance_cap,
        np.minimum(0, profile["demandLimitKw"] - forecast), np.maximum(-net, 0).sum(axis=1),
        plan, np.full(len(keep), profile["maintenanceKw"])))
    if rural:
        context["values"] = np.column_stack([extra[keep], np.r_[True, np.diff(keep) != 1]])
        station.references(rows, context["values"])
        report["hardStopRows"] = int((rows[:, 24:30] == 0).all(axis=1).sum())
    runs = np.diff(np.r_[0, np.flatnonzero(np.diff(keep) > 1) + 1, len(keep)])
    report.update(outputRows=len(rows), droppedRows=len(times) - len(rows),
                  continuousRuns=len(runs), longestRunRows=int(runs.max()),
                  tariffRows=np.bincount(tiers, minlength=4).tolist(),
                  socRange=[float(soc[keep].min()), float(soc[keep].max())],
                  warmupRows=int(good.sum()) - len(rows), coverageSeconds=len(rows) * step,
                  spanSeconds=int(times[keep[-1]] - times[keep[0]]) + step,
                  phaseExtrema={name: [float(col.min()), float(col.max())]
                                for name, col in zip(COLUMNS, rows.T)
                                if name in COLUMNS[4:10] + COLUMNS[12:18] + COLUMNS[24:30]})
    return rows


def read_csv(path, mapping, step, bounds=None):
    with path.open(encoding="utf-8-sig", newline="") as source:
        reader = csv.reader(source)
        names = next(reader, [])
        if "time" not in names or len(set(names)) != len(names):
            raise HistoryError("CSV 表头缺少 time 或有重复列")
        narrow = {"meter_id", "point_code", "value"} <= set(names)
        if bounds is not None and not narrow:
            raise HistoryError("运维元数据需要配套的窄表 CSV")
        if narrow and "meters" not in mapping:
            raise HistoryError("窄表需要 --mapping 指定表计角色")
        points = point_map(mapping) if narrow else {key: key for key in REQUIRED + OPTIONAL if key in names}
        if narrow:
            rows = narrow_rows(reader, names, points)
        else:
            time = names.index("time")
            rows = ((epoch(row[time]), dict(zip(names, row))) for row in reader)
        times, data, report = align(rows, points, mapping.get("units", {}), step, bounds)
        if bounds is not None:
            report["scannedRows"] = reader.line_num - 1
        return times, data, report


def export(args):
    mapping = json.loads(args.mapping.read_text(encoding="utf-8-sig")) if args.mapping else {}
    bounds = None
    if args.metadata:
        if args.cloud:
            raise HistoryError("--metadata 只用于运维导出的离线窄表")
        metadata = json.loads(args.metadata.read_text(encoding="utf-8-sig"))
        mapping = export_mapping(metadata, args.tq_phase_map == "auto")
        summary = metadata["source_summary"]
        bounds = epoch(summary["window_utc_start"]), epoch(summary["window_utc_end"])
        match = re.search(r"time\((\d+)s\)", summary["aggregation"], re.IGNORECASE)
        if not match or int(match[1]) not in (1, 2, 3, 4, 5, 10, 60):
            raise HistoryError("无法确认导出采样步长")
        source_step = int(match[1])
        if (args.step_seconds not in (None, source_step) or any(t % source_step for t in bounds)
                or bounds[0] >= bounds[1]):
            raise HistoryError("导出时间窗或指定步长与元数据不一致")
        args.step_seconds = source_step
        first, last = (datetime.fromtimestamp(t, LOCAL).strftime("%Y-%m") for t in (bounds[0], bounds[1] - 1))
        mapping["tariffs"] = [row for row in mapping["tariffs"] if first <= row["month"] <= last]
    if args.tariffs:
        with args.tariffs.open(encoding="utf-8-sig", newline="") as source:
            mapping["tariffs"] = list(csv.DictReader(source))
    step = args.step_seconds or (int(args.aggregate[:-1]) if args.aggregate else 5)
    if args.cloud:
        if not args.site_id or not args.start or not args.end:
            raise HistoryError("直连需要站点、开始时间和结束时间")
        start, end = epoch(args.start), epoch(args.end)
        if (start >= end or start % step or end % step or (end - start) // step > 2_000_000
                or (args.aggregate and step != int(args.aggregate[:-1]))):
            raise HistoryError("请按步长对齐起止时间，聚合粒度须等于步长，最多两百万桶")
        first, last = (datetime.fromtimestamp(t, LOCAL).strftime("%Y-%m") for t in (start, end - 1))
        mapping = mysql_metadata(args.site_id, mapping, first, last)
        points = point_map(mapping)
        aligned = align(influx_rows(points, start, end, args.aggregate), points, mapping["units"],
                        step, (start, end))
    else:
        if args.aggregate or args.start or args.end:
            raise HistoryError("本地文件请用 --step-seconds 指定步长，时间范围取自文件")
        aligned = read_csv(args.csv, mapping, step, bounds)
    times, data, report = aligned
    if args.metadata and report["scannedRows"] != summary["total_rows"]:
        raise HistoryError("CSV 总行数与元数据不一致，请检查文件是否完整")
    config = dict(mapping.get("profile", {}))
    rural = mapping.get("site") == "zhangzhuang_01"
    if rural:
        import zhangzhuang as station
        if not args.metadata or args.invert_pcs_sign or args.demand_limit is not None or args.plan_kw:
            raise HistoryError("张庄站需要离线元数据，固定正充储能表、反向 PCS 和农网计划")
        args.invert_pcs_only = True
        config.update(station.EQUIPMENT)
        report["inputSha256"] = {}
        for path in (args.csv, args.metadata):
            digest = hashlib.sha256()
            with path.open("rb") as stream:
                for block in iter(lambda: stream.read(1024 * 1024), b""):
                    digest.update(block)
            report["inputSha256"][path.name] = digest.hexdigest()
        if (args.tq_phase_map in (None, "auto") and bounds[0] < epoch("2026-12-21")
                and bounds[1] > epoch("2026-12-20T12:00:00")):
            raise HistoryError("时间窗含 12 月 20 日下午的相序切点，请按现场准确切点分开清洗")
    if rural or args.tq_phase_map:
        from zhangzhuang_etl import align_phases
        report["requestedTqPhaseMap"] = args.tq_phase_map or "auto"
        align_phases(data, report["requestedTqPhaseMap"], report)
    if args.demand_limit is not None:
        config["demandLimitKw"] = args.demand_limit
    if args.plan_kw is not None:
        config["planKw"] = args.plan_kw
    profile = equipment(config)
    if args.demand_limit is not None:
        profile["enforceDemandLimit"] = True
    tables, prices = tariff_table(mapping.get("tariffs", [DEFAULT_TARIFF]))
    context = {}
    if "tqPhaseMap" in report:
        profile["tqPhaseMap"] = report["tqPhaseMap"]
    if rural:
        profile.update(teacher="zhangzhuang_01", **station.RATINGS)
    rows = features(times, data, step, profile, tables, args.invert_pcs_sign, report,
                    args.invert_pcs_only, context)
    identity = [mapping.get("site"), mapping.get("meters")]
    profile.update(tariffs=prices, tierMapping=TIERS, defaultTariff="tariffs" not in mapping,
                   defaultParameters=sorted(DEFAULT_PROFILE.keys() - config.keys()),
                   stepSeconds=step, aggregation=f"{step}s" if args.metadata else args.aggregate,
                   invertedPcsSign=args.invert_pcs_sign or args.invert_pcs_only,
                   invertedCnSign=args.invert_pcs_sign,
                   loadSource="FH" if LOAD[0] in data else "TQ-CN",
                   pcsSource="PCS" if "pcsP" in data else "CN" if STORAGE[0] in data else "TQ-FH",
                   sourceHash=hashlib.sha256(json.dumps(identity, sort_keys=True).encode()).hexdigest()
                   if any(identity) else None)
    # 只写白名单字段。通过训练入口回读后才发布整个新目录。
    output = args.output
    output.parent.mkdir(parents=True, exist_ok=True)
    if output.exists():
        raise HistoryError("输出目录已存在，请指定新目录")
    with tempfile.TemporaryDirectory(dir=output.parent) as folder:
        stage = Path(folder) / "slice"
        stage.mkdir()
        path = stage / args.csv_name
        np.savetxt(path, rows, header=",".join(COLUMNS), comments="", delimiter=",", fmt="%.12g")
        teacher.prepare(path, 0, None)
        if rural:
            side = stage / station.CONTEXT
            if path == side:
                raise HistoryError("切片文件与教师辅助数据重名")
            np.savetxt(side, context["values"], header=station.HEADER, comments="", delimiter=",", fmt="%.12g")
            profile["historySha256"] = hashlib.sha256(path.read_bytes()).hexdigest()
            profile["teacherInputsSha256"] = hashlib.sha256(side.read_bytes()).hexdigest()
            report["dropReasons"] = {k: report[k] for k in ("missingRows", "invalidPhysicalRows",
                                     "invalidPortOrLimitRows", "socJumpRows", "infeasibleRows", "warmupRows")}
        for filename, item in (("site_profile.json", profile), ("etl_report.json", report)):
            (stage / filename).write_text(json.dumps(item, indent=2, allow_nan=False), encoding="utf-8")
        stage.rename(output)
    return report


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__, allow_abbrev=False)
    mode = parser.add_mutually_exclusive_group(required=True)
    mode.add_argument("--csv", type=Path, help="原始窄表或宽表")
    mode.add_argument("--cloud", action="store_true", help="使用 KY2_MYSQL_* 和 KY2_INFLUX_* 只读连接")
    config = parser.add_mutually_exclusive_group()
    config.add_argument("--mapping", type=Path, help="站点映射 JSON")
    config.add_argument("--metadata", type=Path, help="运维导出的 metadata.json")
    parser.add_argument("--tariffs", type=Path, help="本站月度分时电价 CSV")
    parser.add_argument("--tq-phase-map", choices=("auto", "abc", "bca", "cab"),
                        help="逻辑 A/B/C 取台变物理相的次序，张庄默认 auto，其余默认不变")
    parser.add_argument("--demand-limit", type=float, help="全站购电硬上限 kW，按相写入安全盒")
    parser.add_argument("--plan-kw", type=float, nargs=4, metavar=("谷", "平", "峰", "尖"),
                        help="各档全站计划有功 kW，正充负放")
    parser.add_argument("--site-id", default=os.getenv("KY2_SITE_ID"))
    parser.add_argument("--start")
    parser.add_argument("--end")
    parser.add_argument("--aggregate", choices=["10s", "60s"])
    parser.add_argument("--step-seconds", type=int, choices=[1, 2, 3, 4, 5, 10, 60])
    direction = parser.add_mutually_exclusive_group()
    direction.add_argument("--invert-pcs-sign", action="store_true", help="同时翻转 CN 和 PCS")
    direction.add_argument("--invert-pcs-only", action="store_true", help="只翻转 PCS，保留 CN")
    parser.add_argument("--csv-name", default="history.csv", help="输出文件名，不能含路径")
    parser.add_argument("--output", type=Path, required=True, help="新建的脱敏切片目录")
    args = parser.parse_args(argv)
    if args.demand_limit is not None and not (math.isfinite(args.demand_limit) and args.demand_limit > 0.001):
        raise HistoryError("全站需量上限必须为大于 1 W 的有限值")
    if not re.fullmatch(r"[A-Za-z0-9_-]+\.csv", args.csv_name):
        raise HistoryError("请使用只含字母、数字、下划线或连字符的 CSV 文件名")
    report = export(args)
    print(f"输出 {report['outputRows']} 行，剔除 {report['droppedRows']} 行")
    return report


if __name__ == "__main__":
    try:
        main()
    except HistoryError as exc:
        raise SystemExit(str(exc)) from None
    except Exception:
        # 驱动和解析器的异常可能含原始值、连接地址或账号，不回显。
        raise SystemExit("导出失败，请检查文件格式、连接环境变量、只读权限与字段映射") from None
