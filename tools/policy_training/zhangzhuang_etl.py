"""张庄导出点的核验与分相对齐，仅用于本地清洗。"""

import numpy as np

from ky2_source import HistoryError


def audit_points(rural):
    def three(name, start):
        return {name + phase: f"KY021{start + i:05d}" for i, phase in enumerate("abc")}

    points = {"TQ": three("tqU", 18), "PCS": three("pcsU", 945)}
    if rural:
        points["TQ"].update(three("tqS", 107), tqStotal="KY02100110", tqQtotal="KY02100030")
        points["CN"] = three("cnQ", 63)
        points["PCS"].update(**three("pcsP", 951), **three("pcsQ", 955), **three("pcsS", 959),
                             **three("setP", 1027), pcsStotal="KY02100962", pcsDcV="KY02101009",
                             pcsChargeA="KY02101004", pcsDischargeA="KY02101005")
        points["BMS"] = dict(bmsDcV="KY02101000121", bmsCurrentA="KY02101000122",
                             bmsChargeA="KY02101000257", bmsDischargeA="KY02101000258")
    return points


# 这几组 PCS 点字典和标签都没填单位，按张庄工程量约定读取，另查设定与实测的方向。
PCS_UNITS = {"pcsStotal": "kVA", "pcsDcV": "V", "pcsChargeA": "A", "pcsDischargeA": "A",
             **{"pcsS" + p: "kVA" for p in "abc"}, **{"setP" + p: "kW" for p in "abc"}}


def phases(data, prefix):
    return np.column_stack([data[prefix + p] for p in "abc"])


def distribution(values):
    return dict(zip(("min", "p05", "median", "p95", "max"),
                    np.nanpercentile(values, [0, 5, 50, 95, 100]).tolist()))


def align_phases(data, requested, report):
    """同桶去三相均值，防止全天共同升降掩盖循环错相。"""
    orders = ("abc", "bca", "cab")
    if "tqUa" in data:
        tq, cn, pcs = (phases(data, k) for k in ("tqU", "cnU", "pcsU"))
        volts = np.column_stack([tq, cn, pcs])
        valid = ((volts > 150) & (volts < 300)).all(axis=1)
        # 分钟均值的采样时刻不同。另列三相都相近的子集，用于核实 PCS 的弱相关。
        close = valid & (abs(cn - pcs).max(axis=1) <= 5)
        report["voltageSamples"] = {"valid": int(valid.sum()), "within5V": int(close.sum())}

        def score(x, y, ok):
            a, b = x[ok], y[ok]
            if len(a) < 8:
                return None
            a, b = a - a.mean(axis=1, keepdims=True), b - b.mean(axis=1, keepdims=True)
            if not (np.ptp(a, axis=0).all() and np.ptp(b, axis=0).all()):
                return None
            return float(np.diag(np.corrcoef(a.T, b.T)[:3, 3:]).mean())

        scores = {}
        for i, order in enumerate(orders):
            x = np.roll(tq, -i, axis=1)
            row = dict(cnVoltage=score(x, cn, valid), pcsVoltage=score(x, pcs, valid),
                       cnWithin5V=score(x, cn, close), pcsWithin5V=score(x, pcs, close))
            if "pcsPa" in data:
                # 负荷变动会干扰有功，比较相邻有效桶的增量，PCS 实测先统一成正充。
                delta = np.diff(np.roll(phases(data, "tqP"), -i, axis=1), axis=0)
                for name, ref in (("cnDeltaP", phases(data, "cnP")), ("pcsDeltaP", -phases(data, "pcsP"))):
                    other = np.diff(ref, axis=0)
                    ok = valid[1:] & valid[:-1] & np.isfinite(delta + other).all(axis=1)
                    row[name] = score(delta, other, ok)
            scores[order] = row
        report["phaseCorrelations"] = scores
        if requested == "auto":
            chosen = []
            for key in ("cnVoltage", "pcsVoltage"):
                values = [scores[o][key] for o in orders]
                if None in values or max(values) < 0.05 or np.diff(sorted(values))[-1] < 0.02:
                    raise HistoryError("分相电压证据不足，请核实台变相序和切点")
                chosen.append(orders[np.argmax(values)])
            if chosen[0] != chosen[1]:
                raise HistoryError("储能表与 PCS 相序证据冲突")
            requested = chosen[0]
    elif requested == "auto":
        raise HistoryError("自动相序需要含台变和 PCS 电压的运维元数据")
    for prefix in ("tqP", "tqQ", "tqU", "tqS"):
        if prefix + "a" in data:
            values = [data[prefix + p] for p in requested]
            data.update({prefix + p: v for p, v in zip("abc", values)})
    report["tqPhaseMap"] = requested
    return requested


def audit_signs(data, good, report, check_sign):
    current = data["bmsCurrentA"]
    report["siteUnitAssumptions"] = PCS_UNITS
    command = phases(data, "setP").sum(axis=1)
    soc = data["bmsSoc"]
    report["socPower"]["bmsNegativeCurrent"] = check_sign(-current, soc, good, "负簇电流")
    report["socPower"]["pcsSetpoint"] = check_sign(command, soc, good, "PCS 分相设定")
    raw = report["rawMeters"]
    raw["pcsP"]["phaseSumPearson"] = float(np.corrcoef(phases(data, "pcsP")[good].sum(axis=1),
                                                        data["pcsP"][good])[0, 1])
    if not raw["pcsP"]["phaseSumPearson"] >= 0.8:
        raise HistoryError("PCS 分相之和与总有功不一致")
    report["polarity"] = {
        "M_TQ_01": dict(positive="import", negative="export", **raw["gridEnergy"]),
        "M_CN_01": dict(positive="charge", **raw["cnTotal"]),
        "M_PCS_01": dict(positive="discharge", setpointPositive="charge", **raw["pcsP"]),
        "M_BMS_01": dict(positiveCurrent="discharge", rangeA=distribution(current),
                         currentVsPcs=float(np.corrcoef(current[good], data["pcsP"][good])[0, 1])),
    }


def prepare(data, report):
    for key in ("tqU", "cnU", "pcsU", "tqQ", "tqS", "cnQ", "pcsQ", "pcsS"):
        report.setdefault("rawDistributions", {})[key] = {
            p: distribution(data[key + p]) for p in "abc"}
    for key in ("tqTotal", "tqQtotal", "tqStotal", "pcsStotal", "bmsSoc"):
        report["rawDistributions"][key] = distribution(data[key])
    volts = phases(data, "pcsU")
    report["pcsVoltageRows"] = {"below150": int((volts.min(axis=1) < 150).sum()),
                                "atLeast238": int((volts.max(axis=1) >= 238).sum()),
                                "atLeast255": int((volts.max(axis=1) >= 255).sum())}
    # 只剔除明显失真的端口读数，正常过欠压保留为停机样本。
    plausible = ((volts >= 150) & (volts <= 300)).all(axis=1)
    for direction in ("Charge", "Discharge"):
        report["rawDistributions"]["avail" + direction + "Kw"] = distribution(data["avail" + direction + "Kw"])
        key = "avail" + direction + "Kw"
        limits = [data[m + "DcV"] * data[m + direction + "A"] * 0.00095 for m in ("bms", "pcs")]
        data[key] = np.minimum.reduce([abs(data[key]) if direction == "Discharge" else data[key], *limits])
        plausible &= data[key] >= 0
    hard = ((data["tqStotal"] > 100) | (phases(data, "tqS").sum(axis=1) > 100)
            | (data["pcsStotal"] > 70) | (phases(data, "pcsS").max(axis=1) > 23.3))
    aux = np.maximum(0, data["cnPa"] + data["pcsPa"])
    extra = np.column_stack([volts, phases(data, "cnQ"), phases(data, "pcsQ"), aux, hard])
    return plausible, extra
