"""用两站独立的时间块训练。训练程序不读取盲测分区作为样本。"""
import argparse
from concurrent.futures import ProcessPoolExecutor
import json
from pathlib import Path
import subprocess

import export_ebdt as ebdt
from policy_schema_v2 import features, label, DOMAIN, DESCRIPTION, SCHEMA
from site_teacher import RULE_ONLY
from universal_data import configure, stream, history, FILES, SEED
from train_multi_policy_colab import golden_vectors


def samples(args):
    import numpy as np
    root, family, i = args
    d = configure(i % 2, i, family)
    rows = []
    for x, state, rule, utc, _, _ in stream(root, i % 2, family, i, d, 1440):
        if rule.status == RULE_ONLY and not rule.physicalOnly:
            target = [label(n/10, a, b) for n, a, b in zip(rule.steps, rule.lo, rule.hi)]
            rows.append(features(d, x, state, rule, utc)+target+[0., 0., 0., 1.])
    if not rows:
        raise ValueError("配置没有健康可行标签")
    return np.array(rows, dtype=np.float32)


def fit(train, outputs):
    import xgboost as xgb
    params = dict(tree_method="hist", device="cuda:0", max_depth=5, eta=.12, max_bin=128,
                  objective="reg:squarederror", seed=SEED, nthread=6, base_score=0., min_child_weight=16)
    matrix = xgb.DMatrix(train[:, :63], nthread=6)
    models = []
    for i in range(outputs):
        # 树的叠加可能超出训练端点。有功在边缘留出余量，仍用原教师档位考核。
        labels = train[:, 63+i]
        matrix.set_label(labels.clip(-.9, .9) if i < 3 else labels)
        constant = i >= 3
        model = xgb.train(dict(params, base_score=1. if i == 6 else 0.), matrix, 1 if constant else 56)
        if json.loads(model.save_config())["learner"]["generic_param"]["device"] != "cuda:0":
            raise RuntimeError("训练没有使用 CUDA")
        models.append(model)
    return params, models


def train(root, dest):
    import numpy as np
    import xgboost as xgb
    if dest.exists():
        raise FileExistsError(dest)
    gpu = subprocess.check_output(["nvidia-smi", "--query-gpu=name,driver_version", "--format=csv,noheader"],
                                  text=True).strip()
    counts = (224, 16)
    with ProcessPoolExecutor(max_workers=6) as pool:
        chunks, validation = [list(pool.map(samples, [(root, family, i) for i in range(n)]))
                              for family, n in zip(("train", "valid"), counts)]
    # 整站轮换只用训练段建模，用另一站验证段计分。主模型只训练一次。
    rotations = []
    for i in range(2):
        _, partial = fit(np.concatenate(chunks[i::2]), 3)
        held = np.concatenate(validation[1-i::2])
        matrix = xgb.DMatrix(held[:, :63], nthread=6)
        error = np.column_stack([m.predict(matrix) for m in partial])-held[:, 63:66]
        rotations.append(dict(trainSite=FILES[i], heldSite=FILES[1-i], rows=len(held),
                              ratioMAE=float(np.abs(error).mean())))
    train = np.concatenate(chunks)
    params, models = fit(train, 7)
    forests, bases = zip(*(ebdt.xgboost_forest(m, SCHEMA) for m in models))
    version = 2026122303
    model = ebdt.encode_ebdt(forests, version, bases, SCHEMA)
    x = np.concatenate(validation)[:, :63]
    vectors = golden_vectors(x, np.ones_like(x, bool), forests, models, bases, include_constants=True)
    report = dict(gpu=gpu, xgboost=xgb.__version__, numpy=np.__version__, params=params,
                  rounds=[len(f) for f in forests], domain=DOMAIN, contract=DESCRIPTION,
                  teacher="site_teacher.evaluate", signedTrainingLimit=.9, trainConfigs=counts[0], validationConfigs=counts[1],
                  source=[dict(rows=len(history(root, i)), sha256=ebdt.digest(
                      (root/name/"history_14d_60s.csv").read_bytes())) for i, name in enumerate(FILES)],
                  split="70/15/15, 15 min embargo, independent state", rotations=rotations,
                  trainingSamples=len(train), validationSamples=len(x), rejected=sum(counts)*1440-len(train)-len(x),
                  synthetic=["dual SOC", "DC", "held Q", "feedback", "PCS voltage", "10s dynamics"],
                  trainingConfigs=[configure(i % 2, i, "train") for i in range(counts[0])])
    dest.mkdir(parents=True)
    ebdt.write_bundle(dest, model, version, vectors, report, ["EXAMPLE_01"])
    print(gpu, len(train), len(x), len(model), ebdt.digest(model), ebdt.verify_persisted_bundle(dest))
    ebdt.write_file(dest/"_READY", (ebdt.digest(model)+"\n").encode())


if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    parser.add_argument("root", type=Path)
    parser.add_argument("dest", type=Path)
    args = parser.parse_args()
    train(args.root, args.dest)
