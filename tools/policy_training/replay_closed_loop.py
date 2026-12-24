"""冻结 EBDT 后只读回放。控制反馈来自上拍护栏输出，不使用历史动作。"""
import argparse
from concurrent.futures import ProcessPoolExecutor
import json
import math
from pathlib import Path
import struct

import export_ebdt as ebdt
from policy_schema_v2 import features, decode
from site_teacher import RULE_ONLY, project
from universal_data import configure, stream, FILES


def outside(d):
    from copy import deepcopy
    from site_limits import validate
    for group, field, value in (("capacity", "energyKwh", 4.1*d["capacity"]["ratedKw"]),
                                ("capacity", "transformerKva", 3*d["capacity"]["gridKva"]),
                                ("voltage", "uHighEnter", 249.5)):
        other = deepcopy(d)
        other[group][field] = value
        if group == "voltage":
            other[group]["uBoost"] = 249.8
        yield validate(other)


def replay(args):
    root, dest, trace, frozen, index, ticks = args
    site = 0 if index < 5 else index % 2
    binary = (dest/"model.ebdt").read_bytes()
    if ebdt.digest(binary) != frozen:
        raise ValueError("模型已更换")
    model = ebdt.EbdtModel(binary)
    d = configure(site, index, "blind")
    r = d["capacity"]["ratedKw"]
    case = stream(root, site, "blind", index, d, ticks)
    selected = None
    bad = recovery = rejected = fallback = invalid = adjusted = identical = 0
    raw, errors = [], []
    net_error = net_base = squared = energy = 0.
    violations = wrong = off_grid = 0
    restricted = 0
    probes = list(outside(d))
    with (trace/f"{index}.bin").open("wb") as output:
        for _ in range(ticks):
            x, state, rule, utc, gap, valid = case.send(selected)
            selected = rule.steps
            used = False
            decoded = None
            if rule.status == RULE_ONLY and not rule.physicalOnly:
                if not rejected:
                    for other in probes:
                        try:
                            features(other, x, state, rule, utc)
                        except ValueError:
                            rejected += 1
                frame = features(d, x, state, rule, utc)
                try:
                    scores = model.infer(frame, [True]*63)
                except ValueError:
                    invalid += 1
                else:
                    decoded = decode(scores, rule.lo, rule.hi)
                    raw.append(sum(abs(y-n/10) for y, n in zip(decoded, rule.steps))/r)
                    baseline = sum(rule.steps)
                    restricted += abs(sum(decoded)*10-baseline) > abs(baseline)//50+.5
                    result = project(d, rule, decoded)
                    if result.status == RULE_ONLY and scores[6] >= .6:
                        delta = max(abs(y-n/10) for y, n in zip(decoded, result.steps))
                        bad = bad+1 if delta > .15*r else 0
                        if bad >= 10:
                            recovery = 5
                        if not recovery:
                            used, selected = True, result.steps
                            adjusted += delta > .05
                            identical += selected == rule.steps
                        elif not bad:
                            recovery -= 1
                fallback += not used
                errors.append(sum(abs(n-m) for n, m in zip(selected, rule.steps))/(10*r))
                net_error += abs(sum(selected)-sum(rule.steps))/10
                net_base += abs(sum(rule.steps))/10
                squared += sum((n-m)**2 for n, m in zip(selected, rule.steps))
                energy += sum(m*m for m in rule.steps)
                lower, upper = rule.envelope[2:4]
                violations += not (lower <= sum(selected)/10 <= upper and
                                   all(a <= n/10 <= b for n, a, b in zip(selected, rule.lo, rule.hi)))
                off_grid += any(type(n) is not int for n in selected)
            elif rule.status != RULE_ONLY:
                wrong += any(selected) or used
            # 本地逐拍交给 C++ 重算全套物理约束和档位，原始通道不发布。
            output.write(struct.pack("<54d4i3i3d", *x, utc, gap, valid, 0 if used else rule.status,
                                     *selected, *(decoded if used else [0.]*3)))
    healthy = len(errors)
    def stats(values):
        return sum(values)/len(values), sorted(values)[math.ceil(.95*len(values))-1]
    mae, p95 = stats(errors)
    before, before95 = stats(raw)
    metrics = dict(index=index, config=d, sha256=frozen, ticks=ticks, healthy=healthy,
                   coverage=1-fallback/healthy, fallback=fallback, invalid=invalid,
                   restricted=restricted/healthy, adjusted=adjusted/(healthy-fallback), identical=identical/(healthy-fallback),
                   raw=before, rawP95=before95, mae=mae, p95=p95, netErrorKw=net_error,
                   netBaseKw=net_base, loss=net_error/net_base if net_base else None,
                   relativeSquared=squared/energy if energy else None,
                   violations=violations, wrong=wrong, offGrid=off_grid, rejected=rejected, probes=len(probes))
    (trace/f"{index}.json").write_bytes(ebdt.json_bytes(d))
    return metrics


def main(root, dest, trace):
    trace.mkdir(exist_ok=True)
    ebdt.verify_persisted_bundle(dest)
    frozen = (dest/"_READY").read_text().strip()
    report = json.loads((dest/"eval_report.json").read_bytes())
    for source, name in zip(report["source"], FILES):
        if source["sha256"] != ebdt.digest((root/name/"history_14d_60s.csv").read_bytes()):
            raise ValueError("数据源变更")
    with ProcessPoolExecutor(max_workers=8) as pool:
        rows = list(pool.map(replay, [(root, dest, trace, frozen, i, 12000) for i in range(64)]))
    seen = set()
    for d in report["trainingConfigs"]+[row["config"] for row in rows]:
        key = json.dumps({k: v for k, v in d.items() if k != "revision"}, sort_keys=True)
        if key in seen:
            raise ValueError("配置重复")
        seen.add(key)
    if ebdt.digest((dest/"model.ebdt").read_bytes()) != frozen:
        raise ValueError("回放中模型已更换")
    (dest/"blind.json").write_bytes(ebdt.json_bytes(rows))
    for row in rows:
        print(row["index"], row["healthy"], *(round(row[k]*100, 4) if row[k] is not None else None for k in
              ("coverage", "raw", "mae", "p95", "loss", "relativeSquared", "adjusted")), row["invalid"])
    if not all(m["coverage"] >= .99 and m["mae"] <= .05 and m["p95"] <= .12 and
               (m["loss"] <= .02 if m["loss"] is not None else m["netErrorKw"] == 0) and
               m["rejected"] == m["probes"] and not (m["violations"] or m["wrong"] or m["offGrid"])
               for m in rows):
        raise SystemExit("存在未过线组")


if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    for arg in ("root", "dest", "trace"):
        parser.add_argument(arg, type=Path)
    main(**vars(parser.parse_args()))
