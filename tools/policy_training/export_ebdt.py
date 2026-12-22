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
V2 = 0xF87FD180
DIMENSIONS = {SCHEMA: 48, V2: 63}
DEPTH = {SCHEMA: 6, V2: 8}
LEAF = 0xFFFF
F32_MAX = 3.4028234663852886e38
MAX_BYTES = 192 * 1024
TOL = 1e-5
CONTRACT = {"schemaHash": f"0x{SCHEMA:08x}", "signConvention": "positiveCharge"}
FILES = ("model.ebdt", "golden_vectors.json", "eval_report.json", "model_manifest.json")


def require(ok, message):
    if not ok:
        raise ValueError(message)


def f32(value):
    # 存档中的最大单精度数会写成 3.4028235E38，先按单精度舍入再判断。
    require(type(value) in (int, float), "需要单精度数")
    try:
        result = struct.unpack("<f", struct.pack("<f", value))[0]
    except (OverflowError, struct.error) as error:
        raise ValueError("单精度数越界") from error
    require(math.isfinite(result), "需要有限单精度数")
    return result


def previous_float(value):
    # XGBoost 比较 x < t，边端比较 x <= t。按单精度位序退一格，零要单独处理。
    value = f32(value)
    bits, = struct.unpack("<I", struct.pack("<f", value))
    prev = 0x80000001 if value == 0 else bits + (1 if value < 0 else -1)
    return f32(struct.unpack("<f", struct.pack("<I", prev))[0])


def xgboost_tree(tree, schema=SCHEMA):
    """把模型存档中的并排数组转为字典树，保留原节点编号供原生预测对照。"""
    params = tree["tree_param"]
    count = int(params["num_nodes"])
    fields = ("left_children", "right_children", "split_indices", "split_conditions",
              "default_left", "base_weights", "split_type")
    require(schema in DIMENSIONS, "未知特征合同")
    require(0 < count < 1 << (DEPTH[schema]+1) and int(params["num_deleted"]) == 0
            and int(params["size_leaf_vector"]) in (0, 1)
            and all(len(tree[key]) == count for key in fields), "树参数或节点数组长度错误")
    require(not any(tree["split_type"]), "不支持类别分裂")
    seen = set()

    def visit(index, depth):
        require(type(index) is int and 0 <= index < count and index not in seen and depth <= DEPTH[schema],
                "节点下标越界、重复或树过深")
        seen.add(index)
        left, right = tree["left_children"][index], tree["right_children"][index]
        value = tree["split_conditions"][index]
        if left == right == -1:
            # 叶位置的 split_conditions 是已乘学习率的预测值，base_weights 是训练统计量。
            return {"nodeid": index, "leaf": f32(value)}
        feature, default = tree["split_indices"][index], tree["default_left"][index]
        require(type(feature) is int and 0 <= feature < DIMENSIONS[schema] and default in (0, 1)
                and type(value) in (float, int), "分裂特征、缺测方向或阈值错误")
        return {"nodeid": index, "split": f"f{feature}", "split_condition": value,
                "yes": left, "no": right, "missing": left if default else right,
                "children": [visit(left, depth + 1), visit(right, depth + 1)]}

    root = visit(0, 0)
    require(len(seen) == count, "存在孤立节点")
    return root


def xgboost_forest(model, schema=SCHEMA):
    """仅导出本项目使用的单目标数值回归树，每路独立保留偏置。"""
    learner = json.loads(model.save_raw(raw_format="json"))["learner"]
    booster, params = learner["gradient_booster"], learner["learner_model_param"]
    require(schema in DIMENSIONS, "未知特征合同")
    require(booster["name"] == "gbtree" and learner["objective"]["name"] == "reg:squarederror"
            and int(params["num_target"]) == 1 and int(params["num_feature"]) == DIMENSIONS[schema],
            "需要合同对应维度的单目标平方误差回归树")
    # 2.x 使用标量字符串，3.1 起可写成单元素向量字符串。
    base = json.loads(params["base_score"])
    if isinstance(base, list):
        require(len(base) == 1, "需要单目标偏置")
        base = base[0]
    return [xgboost_tree(tree, schema) for tree in booster["model"]["trees"]], f32(base)


def encode_ebdt(forests, version, bases=(0.0,) * 7, schema=SCHEMA):
    """每路传入 XGBoost 数值树的 JSON 字典列表，叶值已经包含学习率。"""
    require(schema in DIMENSIONS, "未知特征合同")
    require(type(version) is int and 0 < version <= 0xFFFFFFFF, "模型版本越界")
    require(len(forests) == len(bases) == 7, "需要七路输出")
    trees, nodes = [], []

    def append_node(node, depth):
        require(depth <= DEPTH[schema] and len(nodes) < 12000, "树深或节点数超限")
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
        require(0 <= feature < DIMENSIONS[schema], "特征越界")
        missing_left = node["missing"] == node["yes"]
        threshold = node["split_condition"]
        if math.isfinite(threshold):
            threshold = f32(threshold)
        if not math.isfinite(threshold) or threshold == -F32_MAX:
            # 对有限输入，只有正无穷让比较结果恒为真。负无穷、最小值或 NaN 都让它恒为假。
            # 用 <= 最大值让有效输入总走左边。交换子树时缺测方向也要反转。
            if threshold != math.inf:
                left, right = right, left
                missing_left = not missing_left
            bound = F32_MAX
        else:
            bound = previous_float(threshold)
        nodes[index] = (feature, int(missing_left), left, right, bound)
        return index, max(dl, dr)

    for output, forest in enumerate(forests):
        require(1 <= len(forest) <= (30 if schema == SCHEMA else 180), "单路树数超限")
        for tree in forest:
            root, depth = append_node(tree, 0)
            trees.append((root, output, depth))
    require(len(trees) <= 180, "总树数超限")
    payload = b"".join(struct.pack("<IHH", *tree) for tree in trees)
    payload += b"".join(struct.pack("<HHIIf", *node) for node in nodes)
    header = struct.pack("<8sIIIHHIIII8f24x", MAGIC, 1, version, schema, DIMENSIONS[schema], 7,
                         len(trees), len(nodes), 1, zlib.crc32(payload),
                         *map(f32, bases), 0.0)
    require(len(header) + len(payload) < MAX_BYTES, "文件过大")
    return header + payload


class EbdtModel:
    """直接按偏移读字节，校验整片森林，包括黄金向量没走到的分支。"""

    def __init__(self, data):
        require(96 <= len(data) < MAX_BYTES and data[:8] == MAGIC, "文件大小或魔数错误")
        fmt, self.version, schema = struct.unpack_from("<III", data, 8)
        require(fmt == 1 and self.version and schema in DIMENSIONS, "版本或特征哈希错误")
        self.schema, self.width = schema, DIMENSIONS[schema]
        require(struct.unpack_from("<HH", data, 20) == (self.width, 7), "输入输出维度错误")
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
            require(output < 7 and depth <= DEPTH[schema], "输出编号或树深错误")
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
                    require(feature < self.width and level < depth, "特征越界或深度不符")
                    pending.extend(((left, level + 1), (right, level + 1)))
            low[output] += min(leaves)
            high[output] += max(leaves)
            require(-F32_MAX <= low[output] <= high[output] <= F32_MAX, "累加结果超出单精度范围")
        if schema == V2:
            require(all(-TOL <= low[i] <= high[i] <= TOL for i in (3, 4, 5)), "无功增量越界")
        require(len(visited) == nn, "存在孤立节点")

    def infer(self, features, valid):
        require(len(features) == len(valid) == self.width and all(type(v) is bool for v in valid),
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
        if self.schema == V2:
            from policy_schema_v2 import check_scores
            check_scores(scores)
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


def contract(schema):
    if schema == SCHEMA:
        return CONTRACT
    from policy_schema_v2 import CONTRACT as universal
    require(schema == V2, "未知特征合同")
    return universal


def manifest(version, model, golden, created, machines=None):
    binary = EbdtModel(model)
    if binary.schema == V2:
        from policy_schema_v2 import DOMAIN
        require(type(machines) is list and machines and all(type(m) is str and m.strip() for m in machines),
                "需要明确的机器许可")
        require(version == binary.version, "模型版本不匹配")
        return {**contract(V2), "manifestVersion": 1, "modelVersion": version,
                "modelFile": FILES[0], "modelSha256": digest(model), "domain": DOMAIN,
                "domainSha256": digest(DOMAIN.encode()), "goldenVectorsFile": FILES[1],
                "goldenVectorsSha256": digest(golden), "maxTolerance": TOL,
                "allowedMachineCodes": machines, "createdAtUtc": created}
    return {**CONTRACT, "manifestVersion": 1, "modelVersion": version,
            "modelFile": FILES[0], "modelSha256": digest(model),
            "goldenVectorsFile": FILES[1], "goldenVectorsSha256": digest(golden),
            "featureCount": 48, "outputCount": 7, "maxTolerance": 1e-4,
            "allowedMachineCodes": [], "createdAtUtc": created}


def checksums(files):
    return "".join(f"{digest(files[name])}  {name}\n" for name in FILES).encode()


def write_bundle(stage, model, version, vectors, report, machines=None):
    golden = json_bytes({**contract(EbdtModel(model).schema), "vectors": vectors})
    files = dict(zip(FILES, (model, golden, json_bytes(report),
                             json_bytes(manifest(version, model, golden, utc_now(), machines)))))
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
            and meta == manifest(model.version, files[FILES[0]], files[FILES[1]], created, meta.get("allowedMachineCodes")),
            "清单与文件不匹配")
    require(bool(json.loads(files[FILES[2]])), "空评测报告")
    golden = json.loads(files[FILES[1]])
    vectors = golden["vectors"]
    require(all(golden.get(k) == v for k, v in contract(model.schema).items())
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
