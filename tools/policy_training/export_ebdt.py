"""按 Phase 0 的小端格式导出树，并仅用标准库回读发布包。"""

import hashlib
import json
import math
import os
from pathlib import Path
import struct
from datetime import datetime, timezone
import zlib

MAGIC = b"GWEBDT01"
SCHEMA = 0xC172B13B
LEAF = 0xFFFF
MAX_BYTES = 192 * 1024
TOL = 1e-5
CONTRACT = {"schemaHash": f"0x{SCHEMA:08x}", "signConvention": "positiveCharge"}
FILES = ("model.ebdt", "golden_vectors.json", "eval_report.json", "model_manifest.json")


def require(ok, message):
    if not ok:
        raise ValueError(message)


def f32(value):
    require(type(value) in (int, float) and math.isfinite(value)
            and abs(value) <= 3.4028234663852886e38, "需要有限单精度数")
    return struct.unpack("<f", struct.pack("<f", value))[0]


def previous_float(value):
    # XGBoost 比较 x < t，边端比较 x <= t。按单精度位序退一格，零要单独处理。
    value = f32(value)
    bits, = struct.unpack("<I", struct.pack("<f", value))
    prev = 0x80000001 if value == 0 else bits + (1 if value < 0 else -1)
    return f32(struct.unpack("<f", struct.pack("<I", prev))[0])


def encode_ebdt(forests, version, bases=(0.0,) * 7):
    """每路传入 XGBoost 数值树的 JSON 字典列表，叶值已经包含学习率。"""
    require(type(version) is int and 0 < version <= 0xFFFFFFFF, "模型版本越界")
    require(len(forests) == len(bases) == 7, "需要七路输出")
    trees, nodes = [], []

    def append_node(node, depth):
        require(depth <= 6 and len(nodes) < 12000, "树深或节点数超限")
        index = len(nodes)
        nodes.append(None)
        if "leaf" in node:
            nodes[index] = (LEAF, 0, 0, 0, f32(node["leaf"]))
            return index, depth
        children = {item["nodeid"]: item for item in node["children"]}
        require(len(children) == 2 and node["missing"] in children, "缺失分支无效")
        left, dl = append_node(children[node["yes"]], depth + 1)
        right, dr = append_node(children[node["no"]], depth + 1)
        feature = int(node["split"].removeprefix("f"))
        require(0 <= feature < 48, "特征越界")
        nodes[index] = (feature, int(node["missing"] == node["yes"]), left, right,
                        previous_float(node["split_condition"]))
        return index, max(dl, dr)

    for output, forest in enumerate(forests):
        require(1 <= len(forest) <= 30, "单路树数超限")
        for tree in forest:
            root, depth = append_node(tree, 0)
            trees.append((root, output, depth))
    require(len(trees) <= 180, "总树数超限")
    payload = b"".join(struct.pack("<IHH", *tree) for tree in trees)
    payload += b"".join(struct.pack("<HHIIf", *node) for node in nodes)
    header = struct.pack("<8sIIIHHIIII8f24x", MAGIC, 1, version, SCHEMA, 48, 7,
                         len(trees), len(nodes), 1, zlib.crc32(payload),
                         *map(f32, bases), 0.0)
    require(len(header) + len(payload) < MAX_BYTES, "文件过大")
    return header + payload


class EbdtModel:
    """直接按偏移读字节，校验整片森林，包括黄金向量没走到的分支。"""

    def __init__(self, data):
        require(96 <= len(data) < MAX_BYTES and data[:8] == MAGIC, "文件大小或魔数错误")
        fmt, self.version, schema = struct.unpack_from("<III", data, 8)
        require(fmt == 1 and self.version and schema == SCHEMA, "版本或特征哈希错误")
        require(struct.unpack_from("<HH", data, 20) == (48, 7), "输入输出维度错误")
        nt, nn, sign, crc = struct.unpack_from("<IIII", data, 24)
        require(1 <= nt <= 180 and nt <= nn <= 12000 and sign == 1, "数量或符号错误")
        require(len(data) == 96 + 8 * nt + 16 * nn, "载荷长度错误")
        require(zlib.crc32(data[96:]) == crc, "CRC32 错误")
        scores = struct.unpack_from("<8f", data, 40)
        require(all(map(math.isfinite, scores)) and not any(data[72:96]), "偏置或保留区错误")
        self.bases = list(scores[:7])
        self.trees = list(struct.iter_unpack("<IHH", data[96:96 + 8 * nt]))
        self.nodes = list(struct.iter_unpack("<HHIIf", data[96 + 8 * nt:]))
        visited = set()
        low, high = self.bases.copy(), self.bases.copy()
        for root, output, depth in self.trees:
            require(output < 7 and depth <= 6, "输出编号或树深错误")
            pending, leaves = [(root, 0)], []
            while pending:
                index, level = pending.pop()
                require(index < nn and index not in visited, "节点下标越界或重复")
                visited.add(index)
                feature, flags, left, right, value = self.nodes[index]
                require(flags <= 1 and math.isfinite(value), "节点标志或数值错误")
                if feature == LEAF:
                    require(left == right == 0, "叶子下标必须清零")
                    leaves.append(value)
                else:
                    require(feature < 48 and level < depth, "特征越界或深度不符")
                    pending.extend(((left, level + 1), (right, level + 1)))
            low[output] += min(leaves)
            high[output] += max(leaves)
            f32(low[output])
            f32(high[output])
        require(len(visited) == nn, "存在孤立节点")

    def infer(self, features, valid):
        require(len(features) == len(valid) == 48 and all(type(v) is bool for v in valid),
                "特征或有效位错误")
        values = list(map(f32, features))
        scores = self.bases.copy()
        for index, output, _ in self.trees:
            while True:
                feature, flags, left, right, value = self.nodes[index]
                if feature == LEAF:
                    scores[output] += value
                    break
                go_left = values[feature] <= value if valid[feature] else flags & 1
                index = left if go_left else right
        return scores


def utc_now():
    return datetime.now(timezone.utc).strftime("%Y-%m-%dT%H:%M:%SZ")


def digest(data):
    return hashlib.sha256(data).hexdigest()


def json_bytes(obj):
    return (json.dumps(obj, ensure_ascii=False, allow_nan=False, indent=2) + "\n").encode()


def write_file(path, data):
    with path.open("xb") as stream:
        stream.write(data)
        stream.flush()
        os.fsync(stream.fileno())


def sync():
    # Windows 没有 os.sync，上面逐文件刷盘；Colab 还要同步整个挂载盘。
    if hasattr(os, "sync"):
        os.sync()


def manifest(version, model, golden, created):
    return {**CONTRACT, "manifestVersion": 1, "modelVersion": version,
            "modelFile": FILES[0], "modelSha256": digest(model),
            "goldenVectorsFile": FILES[1], "goldenVectorsSha256": digest(golden),
            "featureCount": 48, "outputCount": 7, "maxTolerance": 1e-4,
            "allowedMachineCodes": [], "createdAtUtc": created}


def checksums(files):
    return "".join(f"{digest(files[name])}  {name}\n" for name in FILES).encode()


def write_bundle(stage, model, version, vectors, report):
    golden = json_bytes({**CONTRACT, "vectors": vectors})
    files = dict(zip(FILES, (model, golden, json_bytes(report),
                             json_bytes(manifest(version, model, golden, utc_now())))))
    for name, data in files.items():
        write_file(stage / name, data)
    write_file(stage / "checksums.sha256", checksums(files))
    sync()


def verify_persisted_bundle(directory):
    directory = Path(directory)
    # 只允许固定的四个文件名。校验表不能漏项、重复或引导读取目录外文件。
    files = {name: (directory / name).read_bytes() for name in FILES}
    require((directory / "checksums.sha256").read_bytes() == checksums(files), "SHA256 不匹配")
    model = EbdtModel(files[FILES[0]])
    meta = json.loads(files[FILES[3]])
    created = meta["createdAtUtc"]
    datetime.strptime(created, "%Y-%m-%dT%H:%M:%SZ")
    require(type(meta["manifestVersion"]) is int and type(meta["modelVersion"]) is int
            and meta == manifest(model.version, files[FILES[0]], files[FILES[1]], created),
            "清单与文件不匹配")
    require(bool(json.loads(files[FILES[2]])), "空评测报告")
    golden = json.loads(files[FILES[1]])
    vectors = golden["vectors"]
    require(all(golden.get(k) == v for k, v in CONTRACT.items())
            and 32 <= len(vectors) <= 100, "黄金向量契约错误")
    worst = 0.0
    for item in vectors:
        expected = item["expected"]
        require(isinstance(item["name"], str) and item["name"] and len(expected) == 7
                and all(type(v) in (int, float) and math.isfinite(v) for v in expected),
                "黄金向量输出无效")
        actual = model.infer(item["features"], item["valid"])
        worst = max(worst, *(abs(a - b) for a, b in zip(actual, expected)))
        require(worst <= TOL, f"{item['name']} 回读误差 {worst} 超限")
    return worst
