"""离线蒸馏和持久化发布。训练单独开进程，避免 GPU 调用阻塞超时处理。"""

import argparse
import json
import math
import multiprocessing
import os
from pathlib import Path
import sys
import time
import traceback
import uuid

import export_ebdt as ebdt

MOUNT = Path("/content/drive")
DRIVE = MOUNT / "MyDrive"
DEFAULT_ROOT = DRIVE / "gateway-zk-models/release2_multi_policy"


def arguments(argv):
    parser = argparse.ArgumentParser(description=__doc__, allow_abbrev=False)
    parser.add_argument("--dry-run-local", action="store_true", help="仅本地运行，不连接或释放 Colab")
    parser.add_argument("--output", type=Path)
    parser.add_argument("--csv", type=Path, help="已切片的脱敏历史工况")
    parser.add_argument("--site-profile", type=Path, help="与切片配套的 site_profile.json，提供采样步长和电价")
    parser.add_argument("--augment-zhangzhuang", action="store_true", help="仅增强张庄训练集的 SOC 和电压")
    parser.add_argument("--samples", type=int, default=2048, help="合成工况数")
    parser.add_argument("--seed", type=int, default=2026)
    parser.add_argument("--model-version", type=int, default=int(time.time()))
    parser.add_argument("--max-depth", type=int, default=6)
    parser.add_argument("--rounds", type=int, default=24)
    parser.add_argument("--apparent-kva", type=float, default=30.0)
    steps = [1, 2, 3, 4, 5, 10, 60]
    parser.add_argument("--step-seconds", type=int, choices=steps)
    parser.add_argument("--timeout-sec", type=int, default=7200)
    parser.add_argument("--device", choices=["auto", "cpu", "cuda"], default="auto")
    args = parser.parse_args(argv)
    if args.dry_run_local and args.output is None:
        parser.error("本地运行请指定 --output")
    args.prices = None
    args.rural_profile = None
    if args.site_profile:
        if not args.csv:
            parser.error("--site-profile 必须配合同一批 --csv 使用")
        profile = json.loads(args.site_profile.read_text(encoding="utf-8-sig"))
        step = profile["stepSeconds"]
        if step not in steps or args.step_seconds not in (None, step):
            parser.error("采样步长与站点配置不一致")
        args.step_seconds = step
        args.prices = profile_prices(profile)
        if profile.get("teacher") == "zhangzhuang_01":
            args.rural_profile = profile
            args.apparent_kva = profile["phaseLimitKva"]
    if args.augment_zhangzhuang and not args.rural_profile:
        parser.error("张庄增强必须配套张庄切片和站点配置")
    args.step_seconds = args.step_seconds or 5
    if args.device == "auto":
        args.device = "cpu" if args.dry_run_local else "cuda"
    return args


def profile_prices(profile):
    # 切片里没有月份和深谷标志。一个档位对应多个价格时，不能任选一个用于收益评估。
    prices = []
    for names in (("valley", "deep"), ("flat",), ("peak",), ("sharp",)):
        values = set()
        for tariff in profile["tariffs"].values():
            for name in names:
                if tariff.get(name + "Time"):
                    values.add(float(tariff[name + "Price"]))
                    discharge = tariff.get("discharge" + name.title() + "Price")
                    if discharge is not None:
                        values.add(float(discharge))
        if len(values) != 1 or not math.isfinite(next(iter(values))):
            raise ValueError("站点电价缺失或同一档位有多个价格，请核对月份、深谷及充放电价")
        prices.append(values.pop())
    return prices


def golden_inputs(x, valid, forests, include_constants=False):
    import numpy as np

    # 从留出集选取不同工况，另外覆盖全缺测、时间零点和恰好等于分裂阈值的输入。
    indices = np.linspace(0, len(x) - 1, 48, dtype=int)
    rows, masks = list(x[indices]), list(valid[indices])
    names = [f"sample_{i:02d}" for i in range(len(rows))]
    # 加入两条完整的分相工况，避免随机缺测使回放无法检查 S1 和 S2 的相反方向。
    width = x.shape[1]
    if width == 63:
        for name, lo, hi in (("full", -1, 1), ("charge", 0, 1), ("discharge", -1, 0), ("locked", 0, 0)):
            row = x[0].copy()
            row[30:32], row[37:40], row[40:43] = (lo == 0, hi == 0), lo, hi
            names.append(name)
            rows.append(row)
            masks.append(np.ones(width, bool))
    elif width != 48:
        raise ValueError("未知特征维度")
    else:
        for name, weights in [("voltage_first", [1, 0.5]), ("balance_first", [0.5, 1])]:
            row = np.zeros(48, np.float32)
            row[4:7] = row[7:10] = [10, 16, 4]
            row[12:15] = [235, 245, 222]
            row[18:21] = [50, 30, 30]
            row[24:27], row[27:30] = -10, 10
            row[30:32], row[36:38], row[42:44] = 1, weights, [6, 4]
            names.append(name)
            rows.append(row)
            masks.append(np.ones(48, bool))
    for name, row, mask in [
        ("zero", np.zeros(width, np.float32), np.ones(width, bool)),
        ("all_missing", x[0], np.zeros(width, bool)),
        ("all_enabled", x[-1], np.ones(width, bool)),
    ]:
        names.append(name)
        rows.append(row)
        masks.append(mask)
    for output, forest in enumerate(forests):
        split = next((tree for tree in forest if "split" in tree), None)
        if split is None:
            if not include_constants:
                continue
            # 张庄无功恒为零，没有可测分裂点。保留两条真实输入，分别验证完整和缺测。
            for suffix, present in (("valid", True), ("missing", False)):
                names.append(f"constant_{output}_{suffix}")
                rows.append(x[output % len(x)].copy())
                mask = np.ones(width, bool)
                mask[15 + output % 3] = present
                masks.append(mask)
            continue
        feature = int(split["split"][1:])
        threshold = np.float32(split["split_condition"])
        # 边界分裂只能区分有效和缺测，不能把无穷或 NaN 写进黄金向量。
        if not np.isfinite(threshold) or threshold == -ebdt.F32_MAX:
            cases = (("valid", x[output % len(x), feature]), ("missing", None))
        else:
            cases = (("equal", threshold), ("below", np.nextafter(threshold, np.float32(-np.inf))))
        for suffix, value in cases:
            row = x[output % len(x)].copy()
            mask = np.ones(width, bool)
            mask[feature] = value is not None
            row[feature] = value if mask[feature] else 0
            names.append(f"output_{output}_{suffix}")
            rows.append(row)
            masks.append(mask)
    return names, np.array(rows), np.array(masks)


def station_forests(source):
    """将共模净功率和三路零和移相合成为普通的七路树，不改边端推理格式。"""
    def scale(node, factor):
        if "leaf" in node:
            return dict(node, leaf=node["leaf"] * factor)
        return dict(node, children=[scale(child, factor) for child in node["children"]])

    def soc_guard(node):
        if "leaf" not in node:
            return dict(node, children=[soc_guard(child) for child in node["children"]])
        # 最后一层用 SOC 限制每棵净功率树的方向，缺测时不计入净功率。
        positive = node["leaf"] > 0
        threshold = 98 if positive else 10 + 2 ** -20  # 单精度下刚好大于 10 的数
        zero = dict(nodeid=-2, leaf=0.0)
        left, right = (node, zero) if positive else (zero, node)
        return dict(nodeid=node["nodeid"], split="f18", split_condition=threshold,
                    yes=left["nodeid"], no=right["nodeid"], missing=-2, children=[left, right])

    def gate(tree):
        tree = soc_guard(tree)
        # S1、S4、S5 均无请求时，净功率树精确返回零，缺测按无请求处理。
        branch = dict(nodeid=-1, leaf=0.0)
        for feature in (46, 45, 42):
            branch = dict(nodeid=-1, split=f"f{feature}", split_condition=1e-7,
                          yes=-1, no=tree["nodeid"], missing=-1, children=[branch, tree])
        return branch

    common = [gate(tree) for tree in source[7]]
    return [[scale(tree, 2 if phase == index else -1)
             for index in range(3) for tree in source[index]] + common
            for phase in range(3)] + source[3:7]


def station_scores(values, rows, masks):
    import numpy as np

    # 第八个回归器拟合每相共同的功率。前三个回归器各学本相偏移的三分之一。
    active = ((rows[:, [42, 45, 46]] >= 1e-7) & masks[:, [42, 45, 46]]).any(axis=1)
    shifts = values[:, :3]
    common = np.where(active, values[:, 7], 0)
    return np.column_stack([3 * shifts - shifts.sum(axis=1, keepdims=True) + common[:, None], values[:, 3:7]])


def golden_vectors(x, valid, forests, models, bases, include_constants=False, source=None):
    import numpy as np
    import xgboost as xgb

    names, rows, masks = golden_inputs(x, valid, forests, include_constants)
    matrix = xgb.DMatrix(np.where(masks, rows, np.nan), missing=np.nan, nthread=2)
    expected = np.tile(np.asarray(bases, dtype=np.float64), (len(rows), 1))

    def leaves(node):
        if "leaf" in node:
            yield node["nodeid"], float(np.float32(node["leaf"]))
        else:
            for child in node["children"]:
                yield from leaves(child)

    for output, (forest, model) in enumerate(zip(source or forests, models)):
        # XGBoost 3.4.1 的 CUDA 选叶在末块不足 128 行时可能漏填缺测值。
        # 用同一份树的 CPU 副本选叶并按边端顺序累加，原模型仍在训练设备上独立预测。
        leaf_model = xgb.Booster(params={"device": "cpu", "nthread": 2}, model_file=model.save_raw())
        selected = leaf_model.predict(matrix, pred_leaf=True).reshape(len(rows), len(forest))
        for tree, ids in zip(forest, selected.T):
            weights = dict(leaves(tree))
            selected_weights = np.array([weights[int(i)] for i in ids])
            if source and output == 7:
                allow = masks[:, 18] & np.where(selected_weights > 0, rows[:, 18] < 98, rows[:, 18] > 10)
                expected[allow, output] += selected_weights[allow]
            else:
                expected[:, output] += selected_weights
        if source and output == 7:
            # 先核对原始树的累加值，再用经过方向限制的期望值核对成品。
            native = leaf_model.predict(matrix)
        else:
            native = expected[:, output]
        np.testing.assert_allclose(native, model.predict(matrix), atol=ebdt.TOL,
                                   rtol=0, equal_nan=False, err_msg=f"第 {output + 1} 路原生预测不一致")
    if source:
        expected = station_scores(expected, rows, masks)
    return [{"name": name, "features": np.where(mask, row, 0).tolist(),
             "valid": mask.tolist(), "expected": scores.tolist()}
            for name, row, mask, scores in zip(names, rows, masks, expected)]


def train_and_export(stage, args):
    import numpy as np
    import xgboost as xgb
    import teacher_solver as teacher

    if not (1 <= args.max_depth <= 6 and 1 <= args.rounds <= 29
            and math.isfinite(args.apparent_kva) and args.apparent_kva > 0):
        raise ValueError("深度应为 1 至 6，轮数应为 1 至 29，每相视在功率必须为正")
    rng = np.random.default_rng(args.seed)
    states = teacher.prepare(args.csv, args.samples, rng)
    split = int(0.8 * len(states))
    if args.rural_profile:
        import zhangzhuang as station
        context = station.read_context(args.csv, args.rural_profile)
        train, train_valid, labels, test, test_valid = station.datasets(
            states, context, split, args.seed, args.augment_zhangzhuang)
    else:
        train, train_valid = teacher.augment(states[:split], rng)
        test, test_valid = teacher.augment(states[split:], rng)
        labels, train_bounds = teacher.solve(train, train_valid, args.apparent_kva)
        del train_bounds
        truth, bounds = teacher.solve(test, test_valid, args.apparent_kva)
    dtrain = xgb.DMatrix(np.where(train_valid, train, np.nan), nthread=2)
    dtest = xgb.DMatrix(np.where(test_valid, test, np.nan), nthread=2)
    params = dict(objective="reg:squarederror", tree_method="hist", device=args.device,
                  max_depth=args.max_depth, max_leaves=32, eta=0.22, base_score=0.0,
                  nthread=2, seed=args.seed)
    forests, models, bases = [], [], []
    if args.rural_profile:
        # 三相共享相同的树，叶值按 2、-1、-1 组合，消除三个独立拟合误差相加的净充。
        center = labels[:, :3].mean(axis=1)
        labels = np.column_stack([(labels[:, :3] - center[:, None]) / 3, labels[:, 3:], center])
        shift_rounds = max(1, args.rounds // 4)
        net_rounds = max(1, args.rounds - 3 * shift_rounds)
    for output in range(labels.shape[1]):
        dtrain.set_label(labels[:, output])
        # 置信度只拟合一棵回归树，叶值为组内均值，确保输出落在 [0,1]。
        confidence = output == 6
        options = dict(params, eta=1.0, reg_lambda=0.0) if confidence else params
        rounds = 1 if confidence else args.rounds
        if args.rural_profile and output < 3:
            options, rounds = dict(params, eta=0.5), shift_rounds
        if output == 7:
            # 三层判断请求，一层判断 SOC，净功率回归使用两层。
            options, rounds = dict(params, eta=0.5, max_depth=min(2, args.max_depth)), net_rounds
        model = xgb.train(options, dtrain, num_boost_round=rounds)
        device = json.loads(model.save_config())["learner"]["generic_param"]["device"]
        if args.device == "cuda" and not device.startswith("cuda"):
            raise RuntimeError("XGBoost 未启用 CUDA，请检查 NVIDIA GPU 运行时和驱动")
        models.append(model)
        forest, base = ebdt.xgboost_forest(model)
        forests.append(forest)
        bases.append(base)

    source = forests if args.rural_profile else None
    if source:
        if any(bases):
            raise ValueError("移相组合只支持零偏置")
        forests = station_forests(source)
    data = ebdt.encode_ebdt(forests, args.model_version, bases[:7])
    decoded = ebdt.EbdtModel(data)
    vectors = golden_vectors(test, test_valid, forests, models, bases, include_constants=bool(args.rural_profile), source=source)

    prices = args.prices if args.prices is not None else teacher.PRICES.tolist()
    if args.rural_profile:
        # 各项验收直接回读最终文件，避免训练设备和边端的累加精度差异。
        def replay(rows):
            valid = [True] * 48
            return np.asarray([decoded.infer(row.tolist(), valid) for row in rows])

        predictions = replay(test)
        report = station.evaluate(test, context[split:], predictions, args.step_seconds)
        # 低、中、高电量专项各自记分，不回流训练或真实留出集。
        if args.augment_zhangzhuang:
            for name, (scenario, info) in station.stress_sets(test, context[split:], args.seed):
                scores = replay(scenario)
                report[name] = station.evaluate(scenario, info, scores, args.step_seconds)
    else:
        predictions = np.column_stack([model.predict(dtest) for model in models])
        report = teacher.evaluate(test, predictions, truth, bounds, args.apparent_kva, args.step_seconds, prices)
    report["training"] = {**params, "xgboost": xgb.__version__, "rounds": args.rounds,
                          "confidenceRounds": 1, "confidenceEta": 1, "confidenceLambda": 0,
                          "source": "csv" if args.csv else "synthetic", "states": len(states),
                          "trainingRows": len(train), "stepSeconds": args.step_seconds,
                          "prices": prices, "apparentKvaPerPhase": args.apparent_kva,
                          "minimumSatisfaction": teacher.SATISFACTION, "smooth": teacher.SMOOTH,
                          "missingRate": float(1 - train_valid.mean())}
    if args.rural_profile:
        report["training"].pop("smooth")
        report["training"].update(teacher="zhangzhuang_01", originalTrainingStates=split,
                                  shiftRounds=shift_rounds, netRounds=net_rounds, activeEta=0.5,
                                  netDepth=min(2, args.max_depth), actualDevice=device,
                                  augmentation=args.augment_zhangzhuang, augmentedStates=len(train) // 4 - split)
    report["model"] = {"bytes": len(data), "trees": len(decoded.trees), "nodes": len(decoded.nodes)}
    ebdt.write_bundle(stage, data, args.model_version, vectors, report)


def training_process(stage, args, result):
    try:
        train_and_export(stage, args)
        result.value = ebdt.verify_persisted_bundle(stage)
    except BaseException:
        ebdt.write_file(stage / "training_error.log", traceback.format_exc().encode())
        raise


def train_with_timeout(stage, args, deadline):
    context = multiprocessing.get_context("spawn")
    result = context.RawValue("d", math.inf)
    child = context.Process(target=training_process, args=(stage, args, result))
    child.start()
    try:
        child.join(max(0, deadline - time.monotonic()))
        if child.is_alive():
            raise TimeoutError("训练、导出或持久盘回读超时")
        if child.exitcode:
            log = stage / "training_error.log"
            detail = log.read_text(encoding="utf-8") if log.exists() else f"退出码 {child.exitcode}"
            raise RuntimeError(detail)
        if not result.value <= ebdt.TOL:
            raise RuntimeError("子进程未完成黄金向量校验")
        return result.value
    finally:
        if child.is_alive():
            child.kill()
            child.join()
        child.close()


def run_job(args):
    deadline = time.monotonic() + args.timeout_sec
    root = (args.output or DEFAULT_ROOT).resolve()
    if not args.dry_run_local:
        if not os.path.ismount(MOUNT) or not DRIVE.is_dir():
            raise RuntimeError("Google Drive 未挂载，拒绝写入临时盘")
    elif root.is_relative_to(Path("/content").resolve()):
        raise ValueError("本地冒烟不能把唯一副本放在 /content")
    run_id = time.strftime("v%Y%m%d_%H%M%S", time.gmtime()) + "_" + uuid.uuid4().hex[:8]
    stage, final = root / f".staging_{run_id}", root / run_id
    error_root = root
    try:
        if not args.dry_run_local and not root.is_relative_to(DRIVE.resolve()):
            error_root = DEFAULT_ROOT
            raise ValueError("Colab 输出必须位于挂载的 MyDrive 内")
        if args.timeout_sec <= 0:
            raise ValueError("超时秒数必须大于零")
        stage.mkdir(parents=True)
        worst = train_with_timeout(stage, args, deadline)
        if time.monotonic() >= deadline:
            raise TimeoutError("持久盘回读超时")
        stage.rename(final)
        # 避免下游在写入标记的中途看见空的 _READY。
        marker = final / ".ready.tmp"
        ebdt.write_file(marker, f"verified_at={ebdt.utc_now()}\n".encode())
        marker.rename(final / "_READY")
        ebdt.sync()
        print(f"已发布 {final}，回读最大误差 {worst:.9g}", flush=True)
        return final
    except BaseException:
        failed = error_root / f"_FAILED_{run_id}"
        failed.mkdir(parents=True)
        ebdt.write_file(failed / "error.log", traceback.format_exc().encode())
        ebdt.sync()
        raise


def main(argv=None):
    argv = sys.argv[1:] if argv is None else argv
    if "--dry-run-local" in argv or "-h" in argv or "--help" in argv:
        return run_job(arguments(argv))
    from google.colab import drive, runtime

    try:
        drive.mount(str(MOUNT), force_remount=False)
        return run_job(arguments(argv))
    finally:
        try:
            drive.flush_and_unmount(timeout_ms=120000)
        finally:
            runtime.unassign()


if __name__ == "__main__":
    main()
