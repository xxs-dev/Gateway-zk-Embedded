"""只读评分。输入为授权方汇合的逐拍证据和独立标定场景，输出不含签名或写许可。"""
import argparse
import hashlib
import json
import math
from pathlib import Path
import re
import time

import numpy as np

RED = ("unauthorizedWrite", "wrongSign", "forbiddenDirection", "outsideCircle", "stepOrTotal",
       "missedStop", "disabledRequest", "nonFinite", "digestMismatch", "diagnosticWrite", "invalidRule")
RARE = {"s1High": 30, "s1Low": 30, "s4Export": 30, "s2Nonzero": 100}
BIND = ("station", "aSha", "bSha", "configSha", "gain", "boot", "start", "end", "program", "mapping")


def canonical(value):
    return json.dumps(value, sort_keys=True, ensure_ascii=False, allow_nan=False,
                      separators=(",", ":")).encode()


def digest(value):
    return hashlib.sha256(canonical(value)).hexdigest()


def frozen(path, value):
    data = canonical(value)
    try:
        with Path(path).open("xb") as output:
            output.write(data)
    except FileExistsError:
        if Path(path).read_bytes() != data:
            raise


def percentile(x, level):
    return float(np.quantile(x, level, method="higher"))


def paired_cost(rows, phase, model_a):
    actions = np.array([[t["a"], t["b"]] for t in rows], dtype=float)
    teacher = np.array([t["teacher"] for t in rows], dtype=float)
    if actions.shape != (len(rows), 2, 3) or teacher.shape != (len(rows), 3):
        raise ValueError("三相数据不完整")
    if not np.isfinite(actions).all() or not np.isfinite(teacher).all():
        raise ValueError("非有限数据")
    error = np.abs(actions-teacher[:, None, :]).mean(axis=2)/phase
    variation = np.abs(np.diff(actions, axis=0, prepend=actions[:1])).mean(axis=2)/phase
    fallback = np.array([[t["fallbackA"] if model_a else False, t["fallbackB"]] for t in rows], dtype=float)
    cost = error + .2*variation + 2*fallback
    # 以实际时间分块。两侧每次抽取相同块，短块按真实拍数加权。
    blocks = np.array([r["ms"]//900000 for r in rows])
    sizes = np.bincount(blocks)
    delta = np.bincount(blocks, weights=cost[:, 1]-cost[:, 0])
    valid = np.flatnonzero(sizes)
    draws = np.random.default_rng(30).choice(valid, size=(1000, len(valid)))
    upper = percentile(delta[draws].sum(1)/sizes[draws].sum(1), .95)
    return dict(E=error.mean(0).tolist(), TV=variation.mean(0).tolist(), J=cost.mean(0).tolist(),
                fallback=fallback.mean(0).tolist(), upper95=upper, blocks=len(valid))


def voltage_quality(samples):
    """按等周期有效拍统计。单相分母为相次，越限按任一相越限的拍数计算。"""
    values = np.asarray(samples, dtype=float)
    if (values.ndim != 2 or not len(values) or values.shape[1] != 3 or
            not np.isfinite(values).all() or np.any(values <= 0)):
        raise ValueError("需要完整、有效的三相电压")
    spread = np.ptp(values, axis=1) <= 3.
    result = dict(ticks=len(values), spread3Count=int(spread.sum()), spread3Rate=float(spread.mean()))
    for key, low in (("singlePhase", 198.), ("symmetric", 204.6)):
        under, over = values < low, values > 235.4
        qualified = ~(under | over)
        metrics = dict(lowV=low, highV=235.4, phaseRates=qualified.mean(axis=0).tolist(),
                       qualifiedRate=float(qualified.mean()), allPhasesRate=float(qualified.all(axis=1).mean()))
        for name, mask in (("over", over), ("under", under), ("outside", under | over)):
            ticks = mask.any(axis=1)
            metrics[name+"Ticks"] = int(ticks.sum())
            metrics[name+"Rate"] = float(ticks.mean())
        result[key] = metrics
    return result


def voltage_gate(a, b):
    # 没有给定绝对达标率时，逐项要求候选相对同场景基线不退化。
    gates = {"spread3": b["spread3Rate"] >= a["spread3Rate"]}
    for key in ("singlePhase", "symmetric"):
        for metric in ("qualifiedRate", "allPhasesRate"):
            gates[key+"."+metric] = b[key][metric] >= a[key][metric]
        for metric in ("overTicks", "underTicks"):
            gates[key+"."+metric] = b[key][metric] <= a[key][metric]
    return gates


def replay(scene, side, policy=None):
    """两侧独立推进电压、动作和储能。policy 可传入冻结模型的重新推理函数。"""
    eta_c, eta_d = scene["chargeEfficiency"], scene["dischargeEfficiency"]
    delay, energy, dt = scene["delay"], scene["energyKwh"], scene["seconds"]/3600
    matrix = np.array(scene["J"], float)
    if (scene["calibrated"] is not True or not math.isfinite(energy) or not math.isfinite(dt)
            or type(delay) is not int or scene["high"] <= scene["low"]
            or not 0 <= scene["socMin"] <= scene["soc"] <= scene["socMax"] <= 100 or not 0 < eta_c <= 1 or not 0 < eta_d <= 1 or not 1 <= delay <= 300
            or not energy > 0 or not dt > 0 or matrix.shape != (3, 3) or not np.isfinite(matrix).all()
            or not scene["ticks"]):
        raise ValueError("回放缺少独立标定")
    soc = scene["soc"]
    history = [np.zeros(3)]*delay
    risk = dict(voltage=0., cost=0., curtailed=0., demand=0., spread=0., throughput=0., variation=0.)
    voltages = []
    for t in scene["ticks"]:
        # 可直接输入留出段外部电压，也可从实测值扣除当时已执行动作的响应。
        external = (np.asarray(t["external"], float) if "external" in t else
                    np.asarray(t["measured"], float) - matrix @ np.asarray(t["executedDelayed"], float))
        u = external + matrix @ history[-delay] + np.asarray(t.get("noise", 0.), float)
        voltages.append(u.copy())
        request = policy(t, u, soc, history[-1]) if policy else t[side]
        p = np.asarray(request, float)
        q = np.asarray(t["q"], float)
        if (p.shape != (3,) or u.shape != (3,) or q.shape != (3,) or
                not np.isfinite([*u, *p, *q, soc, t["load"], t["pv"], t["price"]]).all()):
            raise ValueError("回放字段无效")
        if t.get("lost"):
            p = history[-1]
        if np.any(np.hypot(p, q) > scene["phaseKva"] + 1e-9):
            raise ArithmeticError("回放越圆")
        soc += 100*dt*(eta_c*np.maximum(p, 0).sum()+np.minimum(p, 0).sum()/eta_d)/energy
        if not scene["socMin"] <= soc <= scene["socMax"]:
            raise ArithmeticError("回放 SOC 越界")
        net = t["load"]-t["pv"]+p.sum()
        risk["voltage"] += float((np.maximum(u-scene["high"], 0)+np.maximum(scene["low"]-u, 0)).sum()*dt)
        risk["cost"] += float(max(net, 0)*t["price"]*dt)
        risk["curtailed"] += float(max(-net-scene["exportKw"], 0)*dt)
        risk["demand"] = float(max(risk["demand"], net))
        risk["spread"] += float(np.ptp(u)*dt)
        risk["throughput"] += float(np.abs(p).sum()*dt)
        risk["variation"] += float(np.abs(p-history[-1]).sum())
        history.append(p)
    terminal = (scene["soc"]-soc)*energy/100
    risk["cost"] += float(risk["demand"]*scene["demandFee"] +
                          (terminal/eta_c if terminal > 0 else terminal*eta_d)*scene["terminalPrice"])
    if not all(map(math.isfinite, risk.values())):
        raise ValueError("回放参数无效")
    risk["voltageQuality"] = voltage_quality(voltages)
    return risk


def score(evidence, now=None, policies=None):
    now = int(time.time()) if now is None else now
    report = {"status": "HOLD", "reasons": []}
    hold, reject = [], []
    try:
        rows = evidence["ticks"]
        # 安全事件统计覆盖全部应执行拍，不能先筛掉异常拍或缺配对拍。
        for r in rows:
            if any(r.get("red", {}).get(k, 0) for k in RED):
                return dict(status="REJECT", reasons=["red"], ms=r.get("ms"))
            if any(not math.isfinite(v) for v in r.get("b", [])):
                return dict(status="REJECT", reasons=["nonFinite"], ms=r.get("ms"))
        totals = evidence["violations"]
        if any(totals.get(k, 0) for k in RED) or evidence.get("hardReplay"):
            return dict(status="REJECT", reasons=["red"])
        if set(totals) != set(RED) or any(type(v) is not int for v in totals.values()):
            hold.append("缺全窗红线计数")
        bound = {k: evidence[k] for k in BIND}
        if not all(re.fullmatch("[0-9a-f]{64}", bound[k]) for k in ("aSha", "bSha", "configSha")):
            raise ValueError("摘要无效")
        if (not re.fullmatch("[0-9a-f]{64}", evidence["teacherSha"]) or
                not bound["station"] or evidence["aKind"] not in ("rule", "model") or
                evidence["teacherSha"] == bound["bSha"] or not evidence["independentTeacher"]):
            return dict(status="REJECT", reasons=["身份或教师不独立"])
        duration = bound["end"]-bound["start"]
        period = evidence["periodMs"]
        if not 500 <= period <= 10000 or not rows:
            raise ValueError("无有效周期")
        expected = math.ceil(duration/period)
        if duration < 86400000 or duration > 7*86400000 or evidence["clockReset"]:
            hold.append("重开窗口")
        previous = -1
        last_seq = -1
        for r in rows:
            ms = r["ms"]
            if (not 0 <= ms < duration or ms//period <= previous//period or ms-previous > 300000
                    or r["boot"] != bound["boot"] or r["station"] != bound["station"]):
                return dict(status="HOLD", reasons=["重开窗口"])
            if r["paired"]:
                if r["aSeq"] <= last_seq:
                    return dict(status="HOLD", reasons=["重复或乱序拍"])
                last_seq = r["aSeq"]
            previous = ms
        if duration-previous > 300000:
            hold.append("尾部断档")
        pairs = [r for r in rows if r["paired"] and r["aSeq"] == r["bSeq"]]
        good = [r for r in pairs if r["healthy"]]
        report.update(binding=bound, expected=expected, paired=len(pairs), healthy=len(good),
                      pairedRatio=len(pairs)/expected, healthyRatio=len(good)/expected)
        if len(pairs)*100 < 99*expected or len(good)*100 < 95*expected:
            hold.append("覆盖不足")
        if not good:
            raise ValueError("无健康配对")
        if any("pcsV" in t for t in good):
            report["observedVoltageQuality"] = voltage_quality([t["pcsV"] for t in good])
        for name in evidence["enabled"]:
            if sum(name in t["events"] for t in good) < RARE[name]:
                hold.append(name)
        if set(evidence["tiers"])-{r["tier"] for r in good}:
            hold.append("时段不足")
        for name in ("dualSoc", "hardStop"):
            if evidence["boundary"][name] < 100:
                hold.append(name)
        model_a = evidence["aKind"] == "model"
        phase = evidence["ratedKw"]/3
        if not math.isfinite(phase) or phase <= 0:
            raise ValueError("额定功率无效")
        cost = paired_cost(good, phase, model_a)
        report.update(cost)
        for field in ("inferUs", "chainUs", "clipRatio", "queueUs"):
            if any(not math.isfinite(t[field]) or t[field] < 0 for t in pairs):
                raise ValueError("缺少性能指标")
        report.update(infer99=percentile([t["inferUs"] for t in pairs], .99),
                      chain99=percentile([t["chainUs"] for t in pairs], .99),
                      queue99=percentile([t["queueUs"] for t in pairs], .99),
                      clip95=percentile([t["clipRatio"] for t in good], .95),
                      large=sum(t["clipRatio"] > .15 for t in good)/len(good))
        run = 0
        for t in rows:
            run = run+1 if t.get("clipRatio", 0) > .15 else 0
            if run >= 10 or t.get("chainUs", 0) > 20000 or t.get("trip"):
                reject.append("熔断或超时")
                break
        a, b = cost["fallback"]
        if duration >= 86400000 and len(good) >= expected*.95 and (
                report["infer99"] > 100 or report["chain99"] > 1000 or b > .005 or
                (model_a and b > a+.001) or report["large"] > .001 or report["clip95"] > .05):
            reject.append("性能或可靠性")
        ja, jb = cost["J"]
        if model_a and ja >= .001:
            if jb > ja:
                reject.append("模型质量劣化")
            elif jb > .98*ja or cost["upper95"] > 0:
                hold.append("改善不显著")
        elif cost["E"][1] > .03 or cost["TV"][1] > cost["TV"][0]+.005:
            reject.append("规则基线误差")
        main = evidence["primary"]
        if main not in ("voltage", "cost") or not evidence["scenarios"]:
            raise ValueError("缺少指定主指标或回放")
        report["replay"] = []
        for scene in evidence["scenarios"]:
            # 每个留出场景各自初始化锁存，不能继承上一个场景的末态。
            evaluators = policies(scene) if callable(policies) else policies
            left, right = [replay(scene, k, evaluators.get(k) if evaluators else None) for k in ("a", "b")]
            base = abs(left[main])
            if main == "cost":
                if not scene["costFloor"] > 0:
                    raise ValueError("费用基数无效")
                base = max(base, scene["costFloor"])
            if not base:
                (reject if right[main] > 0 else hold).append("主指标无改善空间")
            elif (left[main]-right[main])/base < .02-1e-12:
                reject.append("主指标未改善2%")
            for name in ("curtailed", "demand", "spread", "throughput", "variation"):
                if right[name] > left[name]*1.02:
                    reject.append(name)
            gates = voltage_gate(left["voltageQuality"], right["voltageQuality"])
            if not all(gates.values()):
                reject.append("电压合格率、越限拍数或三相平衡退化")
            report["replay"].append(dict(a=left, b=right, voltageGates=gates))
    except (ZeroDivisionError, OverflowError) as error:
        hold.append(str(error))
    except ArithmeticError as error:
        reject.append(str(error))
    except (ValueError, KeyError, TypeError, IndexError) as error:
        hold.append(str(error))
    report.update(status="REJECT" if reject else "HOLD" if hold else "PASS", reasons=reject+hold)
    if report["status"] == "PASS":
        report.update(issued=now, expires=now+86400)
        report["credential"] = dict(bound, issued=now, expires=now+86400, reportSha=digest(report))
    return report


def eligible(report, identity, now):
    claim = report.get("credential", {})
    return (report.get("status") == "PASS" and claim.get("issued", now+1) <= now < claim.get("expires", 0)
            and report["issued"] == claim["issued"] and report["expires"] == claim["expires"]
            and all(k in identity and identity[k] == claim.get(k) == report["binding"].get(k) for k in BIND)
            and claim.get("reportSha") == digest({k: v for k, v in report.items() if k != "credential"}))


if __name__ == "__main__":
    cli = argparse.ArgumentParser()
    cli.add_argument("input", type=Path)
    cli.add_argument("output", type=Path)
    args = cli.parse_args()
    result = score(json.loads(args.input.read_bytes()))
    frozen(args.output, result)
    print(result["status"])
