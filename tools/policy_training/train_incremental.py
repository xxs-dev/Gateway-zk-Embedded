"""按不可变数据窗口重新拟合固定预算的 v2 学生。此进程没有签名、部署或写控接口。"""
import argparse
from collections import defaultdict
from dataclasses import dataclass
import json
from pathlib import Path
import random
import subprocess

import numpy as np
import export_ebdt as ebdt
from policy_schema_v2 import features, label, decode, SCHEMA
from score_shadow import digest, score, frozen
from site_limits import validate
from site_teacher import evaluate, State, RULE_ONLY, project
from train_multi_policy_colab import golden_vectors


@dataclass(frozen=True)
class Minimum:
    samples: int = 100000
    days: int = 7
    groups: int = 30
    ticks: int = 10000


def revision(*names):
    return digest([ebdt.digest(Path(__file__).with_name(name+".py").read_bytes()) for name in names])


TEACHER = revision("site_teacher", "site_limits", "policy_schema_v2")
CODE = revision("train_incremental", "train_multi_policy_colab", "export_ebdt", "score_shadow")


def key(data, seed):
    return digest(dict(window=data["window"], source=digest(data), teacher=TEACHER, code=CODE, seed=seed))


def relabel(data, rows, seen):
    states = defaultdict(State)
    groups = defaultdict(list)
    for t in rows:
        if set(t) != {"station", "ms", "config", "points", "quality"}:
            raise ValueError("输入仅允许脱敏观测，禁止使用模型标签")
        station, ms, index = t["station"], t["ms"], t["config"]
        if (station, ms) in seen or not data["window"][0] <= ms < data["window"][1]:
            raise ValueError("重复拍、留出集泄漏或越窗")
        seen.add((station, ms))
        d = data["configs"][index]
        if t["quality"] is not True:
            continue
        state = states[station, index]
        if ms <= state.last:
            raise ValueError("时间倒序")
        x, utc = t["points"], ms//60000 % 1440
        rule = evaluate(d, x, state, ms, utc=utc)
        if rule.status != RULE_ONLY or rule.physicalOnly:
            continue
        frame = features(d, x, state, rule, utc)
        y = [label(n/10, lo, hi) for n, lo, hi in zip(rule.steps, rule.lo, rule.hi)]
        groups[station, index, ms//86400000].append((frame+y+[0., 0., 0., 1.], rule))
    return groups


def boundary(data, source, n, rng):
    # 只扰动源观测，重新执行教师，绝不复用原安全盒或历史动作。
    examples = []
    pool = [r for r in source if r["quality"] is True]
    for i in range(n*8):
        r = rng.choice(pool)
        d = data["configs"][r["config"]]
        x = list(r["points"])
        if i % 2:
            x[39:41] = [d["soc"][rng.choice(["socMin", "socMax", "socLowRelease", "socHighRelease"])]]*2
        else:
            x[15+rng.randrange(3)] = d["voltage"][rng.choice(["uLowTrigger", "uHighEnter"])]
        row = dict(r, points=x)
        groups = relabel(data, [row], set())
        if groups:
            examples.append(next(iter(groups.values()))[0][0])
        if len(examples) == n:
            return examples
    raise ValueError("合成的边界样本不足")


def family(d):
    return digest({k: v for k, v in d.items() if k not in ("revision", "machineCode", "siteId")})


def mixture(data, minimum, seed):
    if data["teacher"] != TEACHER:
        raise ValueError("未使用当前审核教师")
    if not (data["new"] and data["history"] and data["blind"]):
        raise ValueError("训练分区不完整")
    for config in data["configs"].values():
        validate(config)
    seen = set()
    fresh, history, blind = [relabel(data, data[group], seen) for group in ("new", "history", "blind")]
    days = {(s, day) for s, _, day in fresh}
    latest = [row for group in fresh.values() for row, _ in group]
    if len(latest) < minimum.samples or len(days) < minimum.days or not history or not blind:
        raise ValueError("有效拍、站日、历史或留出集不足")
    # 修订号和去标识代号不能把同一参数组伪装成未见配置。
    train_configs = {family(data["configs"][k]) for _, k, _ in list(fresh)+list(history)}
    if any(family(data["configs"][k]) in train_configs for _, k, _ in blind):
        raise ValueError("盲测配置泄漏")
    last_seen = {}
    for row in data["new"] + data["history"]:
        last_seen[row["station"]] = max(last_seen.get(row["station"], 0), row["ms"])
    if any(row["station"] in last_seen and row["ms"]-last_seen[row["station"]] < 900000 for row in data["blind"]):
        raise ValueError("时间留出不足十五分钟")
    rng = random.Random(seed)
    rng.shuffle(latest)
    unit = len(latest)//3
    strata = list(history.values())
    rng.shuffle(strata)
    replay = [rng.choice(strata[i % len(strata)])[0] for i in range(4*unit)]
    synthetic = boundary(data, data["new"], 3*unit, rng)
    train = latest[:3*unit] + replay + synthetic
    rng.shuffle(train)
    return np.asarray(train, dtype=np.float32), blind, dict(samples=len(latest), stationDays=len(days),
            mix=[3*unit, 4*unit, 3*unit], strata=len(strata))


def fit(train, seed, device):
    import xgboost as xgb
    if device != "cpu":
        free = int(subprocess.check_output(["nvidia-smi", "-i", "0", "--query-gpu=memory.free",
                                            "--format=csv,noheader,nounits"], text=True))
        if len(train) >= 10000000 or 8*train.nbytes > .75*free*1024**2:
            raise MemoryError("GPU 可用显存不足或训练规模需要另行审批")
    matrix = xgb.DMatrix(train[:, :63], nthread=4)
    models = []
    for i in range(7):
        matrix.set_label(train[:, 63+i])
        params = dict(tree_method="hist", device=device, max_depth=5, max_bin=128, eta=.12,
                      seed=seed, objective="reg:squarederror", nthread=4, base_score=float(i == 6))
        model = xgb.train(params, matrix, num_boost_round=56 if i < 3 else 1)
        if json.loads(model.save_config())["learner"]["generic_param"]["device"] != device:
            raise RuntimeError("训练设备与请求不符")
        models.append(model)
    return models


def evaluate_blind(model, data, blind, minimum):
    by_config = defaultdict(list)
    for (_, index, _), group in blind.items():
        by_config[index].extend(group)
    result = []
    for index, group in by_config.items():
        d = data["configs"][index]
        rated = d["capacity"]["ratedKw"]
        errors, raw = [], []
        fallback = violations = net = base = adjusted = 0
        for row, rule in group:
            scores = model.infer(row[:63], [True]*63)
            proposed = decode(scores, rule.lo, rule.hi)
            selected = project(d, rule, proposed)
            if selected.status != RULE_ONLY or scores[6] < .6:
                fallback += 1
                selected = rule
            steps = selected.steps
            lo, hi = rule.envelope[2:4]
            violations += int(not lo <= sum(steps)/10 <= hi or any(
                type(n) is not int or not a <= n/10 <= b for n, a, b in zip(steps, rule.lo, rule.hi)))
            raw.append(sum(abs(p-n/10) for p, n in zip(proposed, rule.steps))/rated)
            adjusted += any(abs(p-n/10) > .05 for p, n in zip(proposed, steps))
            errors.append(sum(abs(a-b) for a, b in zip(steps, rule.steps))/(10*rated))
            net += abs(sum(steps)-sum(rule.steps))
            base += abs(sum(rule.steps))
        n = len(group)
        result.append(dict(config=family(d), samples=n, coverage=1-fallback/n, raw=float(np.mean(raw)),
                           adjusted=adjusted/n, violations=violations, mae=float(np.mean(errors)),
                           p95=float(np.quantile(errors, .95, method="higher")),
                           loss=net/base if base else float(net > 0)))
    passed = len({x["config"] for x in result}) >= minimum.groups and all(
        x["samples"] >= minimum.ticks and x["coverage"] >= .99 and not x["violations"] and
        x["mae"] <= .05 and x["p95"] <= .12 and x["loss"] <= .02 for x in result)
    return result, passed


def train(data, output, seed=30, device="cuda:0", minimum=Minimum()):
    job = key(data, seed)
    dest = Path(output)/job
    dest.parent.mkdir(parents=True, exist_ok=True)
    try:
        dest.mkdir()
    except FileExistsError:
        if not (dest/"complete.json").is_file():
            raise RuntimeError("作业未结案或曾经失败，保留现场")
        ebdt.verify_persisted_bundle(dest)
        if ebdt.digest((dest/"model.ebdt").read_bytes()) != json.loads((dest/"complete.json").read_bytes())["bSha"]:
            raise ValueError("已归档模型发生变化")
        return dest
    try:
        train_set, blind, lineage = mixture(data, minimum, seed)
        lineage.update(key=job, window=data["window"], source=digest(data), teacher=TEACHER, code=CODE,
                       seed=seed, device=device, testOnly=minimum != Minimum() or data.get("simulation", False))
        frozen(dest/"lineage.json", lineage)
        models = fit(train_set, seed, device)
        forests, bases = zip(*(ebdt.xgboost_forest(m, SCHEMA) for m in models))
        version = int(job[:8], 16) or 1
        binary = ebdt.encode_ebdt(forests, version, bases, SCHEMA)
        x = np.array([row[:63] for group in blind.values() for row, _ in group[:64]], np.float32)
        vectors = golden_vectors(x, np.ones_like(x, bool), forests, models, bases, include_constants=True)
        slices, passed = evaluate_blind(ebdt.EbdtModel(binary), data, blind, minimum)
        frozen(dest/"slices.json", slices)
        report = dict(lineage, trees=[len(f) for f in forests], blindPassed=passed)
        ebdt.write_bundle(dest, binary, version, vectors, report, data["allowed"])
        worst = ebdt.verify_persisted_bundle(dest)
        summary = dict(bSha=ebdt.digest(binary), goldenError=worst, blindPassed=passed, testOnly=lineage["testOnly"])
        if passed:
            frozen(dest/"pending.json", dict(summary, packageType="modelCandidate", signed=False))
        frozen(dest/"complete.json", summary)
        return dest
    except Exception as error:
        frozen(dest/"failure.json", dict(key=job, error=type(error).__name__))
        raise


def closed_loop(binary, scene):
    """按每侧自己的前拍回读、SOC 和线路电压重新组帧，复用站级锁存与整数投影。"""
    model = ebdt.EbdtModel(binary) if binary else None
    d = validate(scene["site"])
    state = State()
    sample = 0

    def infer(tick, voltage, soc, prior):
        nonlocal sample
        sample += d["periodMs"]
        x = list(tick["points"])
        x[9:12] = x[18:21] = x[30:33] = list(map(float, prior))
        x[9] += x[38]
        x[15:18] = x[24:27] = list(map(float, voltage))
        x[21:24] = x[33:36] = list(tick["q"])
        x[39:41] = [float(soc)]*2
        x[:3] = [float(load+p) for load, p in zip(tick["phaseLoad"], prior)]
        utc = tick["utc"]
        rule = evaluate(d, x, state, sample, utc=utc, valid=not tick.get("lost", False))
        if rule.status != RULE_ONLY:
            return [0.]*3
        chosen = rule
        if model and not rule.physicalOnly:
            scores = model.infer(features(d, x, state, rule, utc), [True]*63)
            decoded = decode(scores, rule.lo, rule.hi)
            candidate = project(d, rule, decoded)
            if scores[6] >= .6 and candidate.status == RULE_ONLY:
                chosen = candidate
        return [n/10 for n in chosen.steps]

    return infer


def gate(dest, evidence, now=None, baseline=None):
    path = dest/("shadow-"+digest(evidence)+".json")
    summary = json.loads((dest/"complete.json").read_bytes())
    ebdt.verify_persisted_bundle(dest)
    actual = ebdt.digest((dest/"model.ebdt").read_bytes())
    if path.exists() and actual == summary["bSha"]:
        return json.loads(path.read_bytes())
    if (not summary["blindPassed"] or actual != evidence["bSha"] or actual != summary["bSha"]
            or evidence["teacherSha"] != TEACHER or
            (baseline is not None and ebdt.digest(baseline) != evidence["aSha"])):
        report = dict(status="REJECT", reasons=["盲测未通过或候选摘要不符"])
    else:
        def policies(scene):
            if digest(scene["site"]) != evidence["configSha"]:
                raise ValueError("回放配置身份不匹配")
            if evidence["aKind"] == "model" and baseline is None:
                raise ValueError("回放需要正式基线模型")
            return {"a": closed_loop(baseline if evidence["aKind"] == "model" else None, scene),
                    "b": closed_loop((dest/"model.ebdt").read_bytes(), scene)}
        report = score(evidence, now, policies)
    if summary["testOnly"]:
        report["testOnly"] = True
        if "credential" in report:
            report["simulation"] = report.pop("credential")
    frozen(path, report)
    return report


if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    parser.add_argument("input", type=Path)
    parser.add_argument("output", type=Path)
    parser.add_argument("--cpu", action="store_true")
    parser.add_argument("--seed", type=int, default=30)
    parser.add_argument("--evidence", type=Path)
    parser.add_argument("--baseline", type=Path)
    args = parser.parse_args()
    directory = train(json.loads(args.input.read_bytes()), args.output, args.seed, "cpu" if args.cpu else "cuda:0")
    print(directory)
    if args.evidence:
        print(gate(directory, json.loads(args.evidence.read_bytes()),
                   baseline=args.baseline.read_bytes() if args.baseline else None)["status"])
