"""只读重建张庄归档的输入，导出原版 PolicyParityCheck 可直接读取的快照。"""

import argparse
from collections import deque
from datetime import datetime, timezone, timedelta
import json
from pathlib import Path

import numpy as np

import teacher_solver as teacher
import zhangzhuang as station


def archive_inputs(rows, profile):
    """不读取影子建议或现网设定。缺少的无功标缺测，充放能力由已存安全盒保守估计。"""
    x = np.zeros((len(rows), 48), np.float32)
    valid = np.ones_like(x, bool)
    valid[:, 15:18] = False
    extra = np.zeros((len(rows), 12))
    window = deque(maxlen=90)
    for i, row in enumerate(rows):
        if not i or row["n"] != rows[i - 1]["n"] + 1:
            window.clear()
            extra[i, -1] = 1
        local = datetime.fromtimestamp(row["ms"] / 1000, timezone(timedelta(hours=8)))
        minute = local.hour * 60 + local.minute
        norm = minute / 1440
        table = profile["tariffs"][local.strftime("%Y-%m")]
        clock = local.strftime("%H:%M")
        tier, = [profile["tierMapping"][key] for key in ("valley", "flat", "peak", "sharp")
                 for span in table[key + "Time"].split(",") for a, b in [span.split("-")] if a <= clock < b]
        grid = np.array(row["p189"][:3])
        storage = np.array(row["p162"][:3])
        load = grid - storage
        window.append((grid.sum(), load.sum()))
        if len(window) != row["warm"]:
            raise ValueError("归档滑窗长度与序号不一致")
        x[i, :4] = np.sin(2 * np.pi * norm), np.cos(2 * np.pi * norm), norm, tier
        x[i, 4:7], x[i, 7:10] = grid, load
        x[i, 10] = np.mean([item[0] for item in window])
        x[i, 11] = load.sum() - window[-7][1] if len(window) >= 7 else 0
        valid[i, 10:12] = len(window) == 90, len(window) >= 7
        x[i, 12:15], x[i, 18] = row["u162"], row["soc"]
        lo, hi = np.array(row["box"]).reshape(2, 3)
        x[i, 19:21] = np.maximum(hi, 0).sum(), np.maximum(-lo, 0).sum()
        previous = -row["pcs"][3]
        x[i, 21:24] = row["bms"][4], max(0, previous), max(0, -previous)
        x[i, 24:30] = row["box"]
        extra[i, :3] = row["u"]
        extra[i, 9:11] = max(0, storage[0] + row["pcs"][0]), row["hard"]
    station.references(x, extra)
    return station.enabled(x), valid, extra


def snapshots(path, x, valid, seconds, rated):
    # 基线全零，单价为一；将总功率按步长折算后可与原版工具的 savings 交叉核对。
    tail = np.tile([0] * 6 + [rated, 1, seconds], (len(x), 1))
    np.savetxt(path, np.column_stack([x, valid, tail]), delimiter=",", fmt="%.10g")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("history", type=Path)
    parser.add_argument("compare", type=Path)
    parser.add_argument("output", type=Path)
    parser.add_argument("--seed", type=int, default=2026)
    args = parser.parse_args()
    profile = json.loads((args.history / "site_profile.json").read_bytes())
    csv = args.history / "history_14d_60s.csv"
    states = teacher.prepare(csv, 0, None)
    split = int(0.8 * len(states))
    extra = station.read_context(csv, profile)[split:]
    test = station.refresh(states[split:], extra)
    args.output.mkdir(parents=True, exist_ok=False)
    for name, (x, _) in [("holdout", (test, extra)), *station.stress_sets(test, extra, args.seed)]:
        snapshots(args.output / (name + ".csv"), x, np.ones_like(x, bool), profile["stepSeconds"], 69.9)
    rows = [json.loads(line) for line in args.compare.read_bytes().splitlines()]
    x, valid, _ = archive_inputs([r for r in rows if "shadow" in r], profile)
    snapshots(args.output / "field.csv", x, valid, 10, 125)


if __name__ == "__main__":
    main()
