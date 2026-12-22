"""本地运行，不挂载 Drive，不调用真实的 Colab 接口。"""

import csv
import io
import json
import os
from pathlib import Path
import shutil
import struct
import subprocess
import sys
import tempfile
import types
import unittest
from unittest import mock
import zlib

import numpy as np
import xgboost as xgb

import export_ebdt as ebdt
import export_ky2_history as history
import ky2_source as source
import replay_zhangzhuang as replay
import teacher_solver as teacher
import train_multi_policy_colab as train
import zhangzhuang as station
import zhangzhuang_etl as audit

HERE = Path(__file__).resolve().parent


def cpp_parity(bundle):
    """用仓库原版 JSON 解析器和推理核直接读取发布包，用完自动清理。"""
    repo = HERE.parents[1]
    source = r'''
#include "edge_gateway/edge_ebdt_model.hpp"
#include "edge_gateway/json_value.hpp"
#include <algorithm>
#include <cmath>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <iterator>
#include <vector>

using namespace edge_gateway;

int main(int argc, char** argv) {
    if (argc != 3) return 1;
    std::ifstream modelFile(argv[1], std::ios::binary);
    std::vector<char> data((std::istreambuf_iterator<char>(modelFile)), {});
    EbdtModel model;
    if (model.loadFromBytes(data.data(), data.size()) != EbdtLoadError::None) return 2;
    std::ifstream samples(argv[2], std::ios::binary);
    std::string text((std::istreambuf_iterator<char>(samples)), {});
    auto document = json::JsonParser(text, 8, 500000).parse();
    const auto& rows = document.find("vectors")->asArray().values;
    double worst = 0;
    int count = 0;
    for (const auto& row : rows) {
        PolicyFeatureFrame frame{};
        frame.signConvention = PolicySignConvention::PositiveCharge;
        const auto& features = row->find("features")->asArray().values;
        const auto& valid = row->find("valid")->asArray().values;
        const auto& expected = row->find("expected")->asArray().values;
        if (features.size() != 48 || valid.size() != 48 || expected.size() != 7) return 5;
        for (unsigned i = 0; i < 48; ++i) {
            frame.values[i] = static_cast<float>(features[i]->asNumber());
            if (!valid[i]->asBool()) frame.missingMask |= 1ULL << i;
        }
        PolicyActionProposal output{};
        if (!model.infer(frame, output) || output.signConvention != frame.signConvention)
            return 3;
        for (int i = 0; i < 7; ++i) {
            double actual = i < 3 ? output.p[i].kw : i < 6 ? output.qKvar[i - 3] : output.confidence;
            if (!std::isfinite(actual)) return 4;
            worst = std::max(worst, std::abs(actual - expected[i]->asNumber()));
        }
        ++count;
    }
    std::cout << count << " " << std::setprecision(17) << worst << "\n";
}
'''
    vectors = json.loads((bundle / "golden_vectors.json").read_bytes())["vectors"]
    with tempfile.TemporaryDirectory() as tmp:
        folder = Path(tmp)
        cpp, exe = folder / "verify.cpp", folder / "verify.exe"
        cpp.write_text(source, encoding="utf-8")
        subprocess.run(["g++", "-std=c++17", "-O2", "-I", str(repo / "include"),
                        str(repo / "src/edge_ebdt_model.cpp"), str(cpp), "-o", str(exe)], check=True)
        count, error = subprocess.check_output(
            [exe, bundle / "model.ebdt", bundle / "golden_vectors.json"], text=True).split()
    if int(count) != len(vectors) or not 32 <= int(count) <= 100:
        raise AssertionError("C++ 没有跑完所有向量")
    print(f"C++ EbdtModel: {count} x 7, max_abs_error={error}")
    return float(error)


class FormatTests(unittest.TestCase):
    def setUp(self):
        left, right = {"nodeid": 1, "leaf": -2}, {"nodeid": 2, "leaf": 3}
        tree = {"split": "f47", "split_condition": 0.0, "yes": 1, "no": 2,
                "missing": 1, "children": [right, left]}
        self.forests = [[tree]] + [[{"leaf": i}] for i in range(1, 7)]
        self.data = ebdt.encode_ebdt(self.forests, 42)
        self.temp = tempfile.TemporaryDirectory()
        self.addCleanup(self.temp.cleanup)
        self.stage = Path(self.temp.name)

    def test_layout_threshold_and_missing(self):
        self.assertEqual(self.data[:8], b"GWEBDT01")
        self.assertEqual(self.data[72:96], bytes(24))
        self.assertEqual(struct.unpack_from("<IHHIIII", self.data, 16),
                         (0xc172b13b, 48, 7, 7, 9, 1, zlib.crc32(self.data[96:])))
        model = ebdt.EbdtModel(self.data)
        row, valid = [0.0] * 48, [True] * 48
        self.assertEqual(model.infer(row, valid), [3, 1, 2, 3, 4, 5, 6])
        row[47] = ebdt.previous_float(0)
        self.assertEqual(model.infer(row, valid)[0], -2)
        row[47], valid[47] = 99, False
        self.assertEqual(model.infer(row, valid)[0], -2)
        row[47] = float("nan")
        with self.assertRaises(ValueError):
            model.infer(row, valid)

    def test_corruption_even_with_recomputed_crc(self):
        for offset in (0, 8, 16, 20, 32, 36, 72, 95, 96 + 7 * 8 + 16 + 4):
            with self.subTest(offset=offset), self.assertRaises(ValueError):
                bad = bytearray(self.data)
                bad[offset] ^= 1
                if offset >= 96:
                    struct.pack_into("<I", bad, 36, zlib.crc32(bad[96:]))
                ebdt.EbdtModel(bad)
        with self.assertRaisesRegex(ValueError, "CRC32"):
            ebdt.EbdtModel(self.data[:-1] + bytes([self.data[-1] ^ 1]))
        with self.assertRaises(ValueError):
            ebdt.encode_ebdt(self.forests, 0)
        with self.assertRaises(ValueError):
            ebdt.encode_ebdt([forest * 30 for forest in self.forests], 1)

    def write(self, error):
        vectors = [{"features": [0] * 48, "valid": [True] * 48,
                    "expected": [3 + error, 1, 2, 3, 4, 5, 6], "name": str(i)} for i in range(32)]
        ebdt.write_bundle(self.stage, self.data, 42, vectors, {"validationRows": 32})

    def test_reread_and_checksums(self):
        self.write(0)
        self.assertEqual(ebdt.verify_persisted_bundle(self.stage), 0)
        for name in [*ebdt.FILES, "checksums.sha256"]:
            path = self.stage / name
            data = path.read_bytes()
            path.write_bytes(data[:-1])
            with self.assertRaisesRegex(ValueError, "SHA256"):
                ebdt.verify_persisted_bundle(self.stage)
            path.write_bytes(data)

    def test_wrong_predictions_with_valid_hashes(self):
        self.write(2e-5)
        with self.assertRaisesRegex(ValueError, "回读误差"):
            ebdt.verify_persisted_bundle(self.stage)


class XgboostTests(unittest.TestCase):
    def setUp(self):
        self.rows = np.zeros((67, 48), np.float32)
        self.rows[:, 0] = np.linspace(-1, 1, len(self.rows))
        self.matrix = xgb.DMatrix(self.rows, label=self.rows[:, 0], nthread=2)
        self.options = dict(max_depth=1, tree_method="hist", nthread=2, base_score=0.25, eta=0.2)
        self.model = xgb.train(self.options, self.matrix, num_boost_round=1)
        self.raw = json.loads(self.model.save_raw(raw_format="json"))
        self.tree = self.raw["learner"]["gradient_booster"]["model"]["trees"][0]

    def test_native_predictions_and_cuda_boundaries(self):
        models = [xgb.train(self.options, self.matrix, num_boost_round=5)]
        # 用真实存档模拟 CUDA 的边界分裂，再让 XGBoost 自己加载和预测。
        for threshold, default in [(np.inf, 0), (-np.inf, 1), (np.nan, 1),
                                   (-ebdt.F32_MAX, 1), (ebdt.F32_MAX, 0)]:
            self.tree["split_conditions"][0] = threshold
            self.tree["default_left"][0] = default
            model = xgb.Booster(params={"nthread": 2})
            model.load_model(bytearray(json.dumps(self.raw), "utf-8"))
            models.append(model)
        self.matrix.set_label(np.ones(len(self.rows)))
        constant = xgb.train(self.options, self.matrix, num_boost_round=1)
        leaf = xgb.Booster(params={"nthread": 2})
        leaf.load_model(constant.save_raw(raw_format="json"))
        models.append(leaf)
        self.assertIn("leaf", ebdt.xgboost_forest(leaf)[0][0])
        self.rows[:2, 0] = [-ebdt.F32_MAX, ebdt.F32_MAX]
        valid = np.ones_like(self.rows, bool)
        valid[2::3, 0] = False
        self.check_native_parity(models, valid, 65)

    def check_native_parity(self, models, valid, vector_count):
        forests, bases = zip(*(ebdt.xgboost_forest(model) for model in models))
        self.assertEqual(bases, (0.25,) * 7)
        data = ebdt.encode_ebdt(forests, 42, bases)
        decoded = ebdt.EbdtModel(data)
        self.assertTrue(all(np.isfinite(node[-1]) for node in decoded.nodes))
        vectors = train.golden_vectors(self.rows, valid, forests, models, bases)
        self.assertEqual(len(vectors), vector_count)
        # 此处直接取原生单精度输出，独立检查偏置、学习率、缺测方向和累加误差。
        matrix = xgb.DMatrix(np.where(valid, self.rows, np.nan), missing=np.nan, nthread=2)
        expected = np.column_stack([model.predict(matrix) for model in models])
        samples = [{"name": str(i), "features": row.tolist(), "valid": mask.tolist(),
                    "expected": scores.tolist()}
                   for i, (row, mask, scores) in enumerate(zip(self.rows, valid, expected))]
        actual = [decoded.infer(item["features"], item["valid"]) for item in samples]
        error = np.max(np.abs(expected - actual))
        print(f"XGBoost {xgb.__version__} 对 Python EBDT 最大误差 {error:.17g}")
        self.assertLessEqual(error, 1e-6)
        with tempfile.TemporaryDirectory() as tmp:
            bundle = Path(tmp)
            ebdt.write_bundle(bundle, data, 42, vectors, {"validationRows": len(vectors)})
            self.assertEqual(ebdt.verify_persisted_bundle(bundle), 0)
            if shutil.which("g++") and (HERE.parents[1] / "src/edge_ebdt_model.cpp").exists():
                native = bundle / "native"
                native.mkdir()
                ebdt.write_bundle(native, data, 42, samples, {"validationRows": len(samples)})
                self.assertLessEqual(cpp_parity(native), 1e-6)

    def check_partial_batch(self, device):
        def load(raw):
            model = xgb.Booster()
            model.load_model(bytearray(json.dumps(raw), "utf-8"))
            model.set_param({"device": device, "nthread": 2})
            return model

        # 复现行下标 1、特征 37 缺测的情况。67 行时负责填入 NaN 的 85 号线程提前返回。
        nested = xgb.train(dict(self.options, max_depth=2, reg_lambda=0), self.matrix, 1)
        raw = json.loads(nested.save_raw(raw_format="json"))
        tree = raw["learner"]["gradient_booster"]["model"]["trees"][0]
        self.assertEqual(tree["left_children"][:3], [1, 3, 5])
        tree["split_indices"][:3] = [37, 3, 3]
        tree["split_conditions"][:3] = [1.0, -np.inf, np.inf]
        tree["default_left"][:3] = [0, 1, 0]
        models = [load(raw)]
        configured = json.loads(models[0].save_config())["learner"]["generic_param"]["device"]
        if device == "cuda" and not configured.startswith("cuda"):
            self.skipTest("当前 XGBoost 没有可用的 CUDA 设备")
        for threshold, default in [(0.0, 1), (2.0, 0), (-np.inf, 0), (-np.inf, 1), (np.inf, 0), (np.inf, 1)]:
            self.tree["split_indices"][0] = 3
            self.tree["split_conditions"][0] = threshold
            self.tree["default_left"][0] = default
            models.append(load(self.raw))
        self.rows[:, 3] = np.arange(len(self.rows)) % 4
        self.rows[:, 37] = np.arange(len(self.rows)) % 2
        valid = np.ones_like(self.rows, bool)
        valid[1::3, 37] = False
        valid[2::5, 3] = False
        with mock.patch.object(models[0], "predict", wraps=models[0].predict) as predict:
            self.check_native_parity(models, valid, 67)
            # 训练设备只负责普通预测，防止以后又在 CUDA 上直接查询这批叶编号。
            self.assertEqual(predict.call_count, 2)
            self.assertFalse(any(call.kwargs.get("pred_leaf") for call in predict.call_args_list))
        self.assertEqual(json.loads(models[0].save_config())["learner"]["generic_param"]["device"], configured)

    def test_partial_batch_with_missing_features(self):
        self.check_partial_batch("cpu")

    @unittest.skipUnless(shutil.which("nvidia-smi") and xgb.build_info().get("USE_CUDA"),
                         "未找到 NVIDIA 驱动或支持 CUDA 的 XGBoost")
    def test_cuda_partial_batch_with_missing_features(self):
        self.check_partial_batch("cuda")

    def test_scalar_and_vector_base(self):
        self.tree["base_weights"][1] = 100.0
        for base in ("2.5E-1", "[2.5E-1]"):
            self.raw["learner"]["learner_model_param"]["base_score"] = base
            with mock.patch.object(self.model, "save_raw", return_value=json.dumps(self.raw)) as save:
                forest, score = ebdt.xgboost_forest(self.model)
                save.assert_called_once_with(raw_format="json")
                self.assertEqual(score, 0.25)
                self.assertEqual(forest[0]["children"][0]["leaf"], ebdt.f32(self.tree["split_conditions"][1]))

    def test_invalid_tree_and_bias(self):
        for field, index, value in [("split_conditions", 1, np.nan), ("split_conditions", 2, np.inf),
                                    ("split_conditions", 1, 1e40), ("left_children", 0, 0),
                                    ("right_children", 0, 3), ("split_type", 0, 1)]:
            with self.subTest(field=field, value=value), self.assertRaises(ValueError):
                values = self.tree[field].copy()
                values[index] = value
                ebdt.xgboost_tree({**self.tree, field: values})
        for base in ("[Infinity]", "[1,2]", "NaN"):
            self.raw["learner"]["learner_model_param"]["base_score"] = base
            with mock.patch.object(self.model, "save_raw", return_value=json.dumps(self.raw)), \
                    self.assertRaises(ValueError):
                ebdt.xgboost_forest(self.model)


class TeacherTests(unittest.TestCase):
    def test_arbitrage_values_stored_energy_at_sample_mean_price(self):
        x = teacher.synthetic(4, np.random.default_rng(8))
        x[:, 3] = [0, 0, 0, 3]
        labels, bounds = teacher.solve(x, np.ones_like(x, bool))
        labels[:, :3] = 2
        labels[-1, :3] = -2
        report = teacher.evaluate(x, labels, labels, bounds, 30, 60, [0.5, 0.6, 0.8, 1.5])
        self.assertEqual(report["referencePriceYuanPerKwh"], 0.75)
        self.assertEqual(report["baseline"]["meanNetArbitrageYuanPerStep"], 0)
        # 三次低谷充电和一次尖峰放电的现金流相抵，余电仍有价值。
        self.assertAlmostEqual(report["teacher"]["meanRevenueYuanPerStep"], 0)
        self.assertAlmostEqual(report["teacher"]["meanNetArbitrageYuanPerStep"], 0.0375)
        labels[:, :3] *= -1
        reverse = teacher.evaluate(x, labels, labels, bounds, 30, 60, [0.5, 0.6, 0.8, 1.5])
        self.assertAlmostEqual(reverse["teacher"]["meanNetArbitrageYuanPerStep"], -0.0375)

    def test_phase_demands(self):
        x = np.zeros((2, 48), dtype=np.float32)
        x[:, 4:7] = x[:, 7:10] = [10, 16, 4]
        x[:, 12:15] = [235, 245, 222]
        x[:, 18:21] = [50, 30, 30]
        x[:, 24:27], x[:, 27:30] = -10, 10
        x[:, 30:33] = 1
        x[:, 36:38] = [[1, 0.5], [0.5, 1]]
        x[:, 42:45] = [6, 4, -9]
        expected = np.array([[0, 6, -3], [0, -4, 4], [-3, -3, -3]])
        np.testing.assert_array_equal(teacher.demands(x)[0, :3], expected)
        x[:, 32] = 0
        labels, (_, _, _, _, floor, _) = teacher.solve(x, np.ones_like(x, bool), 10)
        np.testing.assert_allclose(floor, expected[:2] * 0.9)
        np.testing.assert_allclose(labels[:, :3], expected[:2] / 1.1)

    def test_switches_and_priorities(self):
        matrix = teacher.policy_matrix()
        self.assertEqual(list(np.unique(matrix[:, :6].sum(axis=1), return_counts=True)[1]), [6, 30, 2])
        x = np.zeros((2, 48))
        x[:, 18:21] = (50, 60, 60)
        x[:, 24:27], x[:, 27:30] = -25, 25
        x[:, 34:36], x[:, 46:48] = 1, [30, -45]
        x[:, 40:42] = [[1, 0.5], [0.5, 1]]
        y, _ = teacher.solve(x, np.ones_like(x, bool))
        self.assertTrue((y[0, :3] >= 9).all())
        self.assertTrue((y[1, :3] <= -13.5).all())
        x[:, 18] = [90, 10]
        y, _ = teacher.solve(x, np.ones_like(x, bool))
        self.assertTrue((y[0, :3] <= 0).all())
        self.assertTrue((y[1, :3] >= 0).all())

    def test_csv_physical_bounds_and_masks(self):
        rng = np.random.default_rng(13)
        states = teacher.synthetic(128, rng)
        with tempfile.TemporaryDirectory() as tmp:
            path = Path(tmp) / "input.csv"
            np.savetxt(path, states, header=",".join(teacher.FEATURES), delimiter=",", comments="")
            x, valid = teacher.augment(teacher.prepare(path, 0, rng), rng)
            states[0, 42] = -1
            np.savetxt(path, states, header=",".join(teacher.FEATURES), delimiter=",", comments="")
            with self.assertRaises(ValueError):
                teacher.prepare(path, 0, rng)
        self.assertAlmostEqual(1 - valid.mean(), 0.1, delta=0.01)
        y, (_, _, lo, hi, _, _) = teacher.solve(x, valid, 17)
        p = y[:, :3]
        self.assertTrue(((p >= lo - 1e-7) & (p <= hi + 1e-7)).all())
        # 先求双精度差值，避免在单精度上限上加容差时被舍入。
        self.assertLessEqual((p.clip(min=0).sum(axis=1) - x[:, 19]).max(), 1e-9)
        self.assertLessEqual(((-p).clip(min=0).sum(axis=1) - x[:, 20]).max(), 1e-9)
        self.assertTrue((p ** 2 + y[:, 3:6] ** 2 <= 17 ** 2 + 1e-6).all())
        self.assertTrue(((0 <= y[:, 6]) & (y[:, 6] <= 1)).all())


class HistoryTests(unittest.TestCase):
    def setUp(self):
        self.temp = tempfile.TemporaryDirectory()
        self.addCleanup(self.temp.cleanup)
        self.root = Path(self.temp.name)
        self.mapping = {"site": "private-site", "device": "private-device",
                        "meters": {"TQ": "private-grid", "CN": "private-cn", "BMS": "private-bms",
                                   "PCS": "private-pcs"},
                        "points": {"availChargeKw": ["KY101", "KY102"], "availDischargeKw": "KY103",
                                   "bmsTempMaxC": ["KY104", "KY105"]},
                        "units": {"KY02100060": "W", "tqQa": "var", "cnUa": "mV",
                                  "availChargeKw": "W", "bmsSoc": "ratio"}}
        self.start = history.epoch("2026-01-01T06:45:05+08:00")
        self.raw, self.output = self.root / "raw.csv", self.root / "slice"
        self.config = self.root / "mapping.json"
        self.config.write_text(json.dumps(self.mapping), encoding="utf-8")
        self.args = ["--csv", str(self.raw), "--mapping", str(self.config), "--output", str(self.output)]

    def narrow(self, reverse=False, count=320):
        points = source.point_map(self.mapping)
        with self.raw.open("w", newline="") as output:
            writer = csv.writer(output)
            writer.writerow(["time", "meter_id", "point_code", "value"])
            soc = 0.5
            for i in range(count):
                power = 3 if i % 80 < 40 else -3
                soc += power * 0.00001
                measured = -power if reverse else power
                row = dict(tqPa=(10 + i / 20 + power) * 1000, tqPb=16 + power, tqPc=4 + power,
                           cnPa=measured * 1000, cnPb=measured, cnPc=measured,
                           tqQa=2400, tqQb=3, tqQc=1, cnUa=235000, cnUb=245, cnUc=222,
                           bmsSoc=soc, availChargeKw=30000, availDischargeKw=70,
                           bmsTempMaxC=25, pcsP=3 * measured)
                for (meter, code), field in points.items():
                    delay = list(self.mapping["meters"].values()).index(meter)
                    writer.writerow([self.start + i * 5 + delay, meter, code, 31 if code == "KY105" else row[field]])

    def test_narrow_alignment_physics_and_anonymity(self):
        self.narrow()
        report = history.main(self.args)
        path = self.output / "history.csv"
        self.assertEqual(path.read_text().splitlines()[0].split(","),
                         teacher.FEATURES[:30] + teacher.FEATURES[42:])
        x = teacher.prepare(path, 0, None)
        self.assertEqual(x.shape, (141, 48))
        first = x[0]
        np.testing.assert_allclose(first[2:4], [7 / 24, 1])
        np.testing.assert_allclose(first[4:10], [21.95, 19, 7, 18.95, 16, 4])
        self.assertAlmostEqual(first[10], 30 + 89.5 / 20 + 9 * 20 / 180, places=5)
        np.testing.assert_allclose(first[11:18], [0.6, 235, 245, 222, 2.4, 3, 1])
        np.testing.assert_allclose(first[18:24], [50.06, 60, 70, 31, 9, 0])
        np.testing.assert_allclose(first[24:30], [-23.95, -21, -9, 23.05, 26, 38])
        np.testing.assert_allclose(first[42:], [15, 38.95 / 3 - 4, 0, 0, 12, 0])
        np.testing.assert_allclose(x[21, 22:24], [0, 9])
        self.assertGreater(report["socPower"]["storage"]["correlation"], 0.99)
        self.assertEqual(report["missingRate"], 0)
        self.assertEqual(report["coverageSeconds"], 705)
        self.assertEqual(report["phaseExtrema"]["cnUa"], [235, 235])
        self.assertEqual(json.loads((self.output / "etl_report.json").read_bytes()), report)
        for artifact in self.output.iterdir():
            self.assertNotIn(b"private-", artifact.read_bytes())
            self.assertNotIn(b"KY021", artifact.read_bytes())

    def operations_export(self, reverse_grid=False):
        # 独立构造运维导出样例，簇 SOC 和堆 SOC 不能混用。
        roles = self.mapping["meters"]
        bindings = {
            "TQ": ["KY02100029", "KY02100891", "KY02100896"] + [f"KY021000{i}" for i in range(60, 66)],
            "CN": ["KY02100029"] + [f"KY021000{i}" for i in (60, 61, 62, 18, 19, 20)],
            "PCS": ["KY02100954"],
            "BMS": ["KY02101000124", "KY02100000137", "KY02101000253", "KY02101000254", "KY02100000129"],
        }
        units = {"TQ": ["kW", "kWh", "kWh"] + ["kW"] * 3 + ["kVar"] * 3,
                 "CN": ["kW"] * 4 + ["V"] * 3, "PCS": [""], "BMS": ["%", "ºC", "kW", "kW", "%"]}
        names = {"KY02101000124": "簇SOC", "KY02100954": "PCS总输出有功功率"}
        points = {code: dict(point_name=names.get(code, code), data_unit=unit)
                  for role, codes in bindings.items() for code, unit in zip(codes, units[role])}
        tariff = dict(month="2026-12", deep_time="", valley_time="00:00-06:00,12:00-14:00",
                      flat_time="06:00-12:00,14:00-16:00", peak_time="16:00-18:00,20:00-24:00",
                      sharp_time="18:00-20:00", valley_price=0.4503, flat_price=0.6486,
                      peak_price=0.8354, sharp_price=0.9536)
        start = history.epoch("2026-12-01T05:45:00+08:00")
        metadata = dict(site=dict(site_alias="private-site", rated_power_kw=125, rated_capacity_kwh=261),
                        meters=[dict(meter_id=roles[k], role_code=k, point_codes=v) for k, v in bindings.items()],
                        points=points, chuneng_point_labels=[dict(label_value="PCS总输出有功功率", type_attr="kW")],
                        electricity_prices=[tariff, dict(tariff, month="2026-11", sharp_price=1.1)],
                        source_summary=dict(window_utc_start=start, window_utc_end=start + 60 * 80,
                                            total_rows=80 * 22, aggregation="MEAN(value) GROUP BY time(60s)"))
        self.config.write_text(json.dumps(metadata), encoding="utf-8")
        with self.raw.open("w", newline="") as output:
            writer = csv.writer(output)
            writer.writerow(["time", "meter_id", "point_code", "value"])
            soc, energy = 50, 100
            for i in range(80):
                p = 3 if i % 20 < 10 else -3
                soc = 0 if 30 <= i < 40 else round(soc + p / 20, 2)
                grid = 30 + 3 * p
                energy += (-1 if reverse_grid else 1) * grid / 60
                values = {"TQ": [grid, energy, 0, 10 + p, 10 + p, 10 + p, 1, 2, 3],
                          "CN": [3 * p, p, p, p, 229, 230, 231], "PCS": [-3 * p],
                          "BMS": [soc, 32, 130, -137.08, 0]}
                for role, codes in bindings.items():
                    for code, value in zip(codes, values[role]):
                        writer.writerow([start + i * 60, roles[role], code, value])
        return ["--csv", str(self.raw), "--metadata", str(self.config), "--output", str(self.output),
                "--csv-name", "history_14d_60s.csv"]

    def test_operations_metadata_and_independent_signs(self):
        args = self.operations_export()
        with self.assertRaisesRegex(history.HistoryError, "PCS 有功.*--invert-pcs-only"):
            history.main(args)
        report = history.main(args + ["--invert-pcs-only"])
        self.assertEqual((report["selectedPoints"], report["scannedRows"], report["sourceRows"]), (21, 1760, 1680))
        self.assertEqual((report["socJumpRows"], report["outputRows"], report["continuousRuns"]), (10, 42, 2))
        self.assertLess(report["rawMeters"]["pcsP"]["pearson"], -0.99)
        self.assertGreater(report["rawMeters"]["cnTotal"]["pearson"], 0.99)
        self.assertEqual(report["rawMeters"]["gridEnergy"]["agreement"], 1)
        csv_path = self.output / "history_14d_60s.csv"
        states = teacher.prepare(csv_path, 0, None)
        np.testing.assert_allclose(states[:, 7:10], 10)
        np.testing.assert_allclose(states[:, 20], 137.08)
        np.testing.assert_allclose(states[:2, 3], [0, 1])
        np.testing.assert_allclose(states[:, 22] - states[:, 23], states[:, 4:7].sum(axis=1) - 30)
        profile_path = self.output / "site_profile.json"
        profile = json.loads(profile_path.read_bytes())
        self.assertEqual((profile["ratedKw"], profile["capacityKwh"]), (125, 261))
        self.assertEqual(list(profile["tariffs"]), ["2026-12"])
        self.assertFalse(profile["invertedCnSign"])
        self.assertTrue(profile["invertedPcsSign"])
        self.assertNotIn("private-", str(profile))
        bundle = train.main(["--dry-run-local", "--csv", str(csv_path), "--site-profile", str(profile_path),
                             "--rounds", "2", "--output", str(self.root / "models")])
        training = json.loads((bundle / "eval_report.json").read_bytes())["training"]
        self.assertEqual(training["prices"], [0.4503, 0.6486, 0.8354, 0.9536])
        self.assertEqual(training["stepSeconds"], 60)

    def test_demand_limit_and_plan_from_cli(self):
        report = history.main(self.operations_export() + ["--invert-pcs-only", "--demand-limit", "35",
                                                         "--plan-kw", "18", "0", "-12", "-24"])
        profile = json.loads((self.output / "site_profile.json").read_bytes())
        self.assertEqual(profile["planKw"], [18, 0, -12, -24])
        self.assertEqual(profile["demandLimitKw"], 35)
        self.assertNotIn("demandLimitKw", profile["defaultParameters"])
        self.assertEqual(report["demandLimitUnreachableRows"], 0)
        states = teacher.prepare(self.output / "history_14d_60s.csv", 0, None)
        self.assertLessEqual((states[:, 7:10] + states[:, 27:30]).sum(axis=1).max(), 35)
        self.assertAlmostEqual(states[0, 46], 4.999, places=5)
        self.assertEqual(states[1, 46], 0)

    def test_unbalanced_demand_limit_survives_projection(self):
        load = np.array([[28, 10, 10], [30, 15, 10], [-12, 19, 20], [10, 10, 10]], dtype=float)
        lower = np.maximum(-40, -5 - load)
        upper = np.minimum(40, 42 - load)
        # 第二行重载相因高压禁放，另两相要承担削峰量。
        lower[1, 0] = 0
        cap = history.demand_bounds(load, lower, upper, 50)
        self.assertTrue((cap >= lower).all() and (cap <= upper).all())
        self.assertTrue((cap[0] >= 0).all())
        self.assertEqual(cap[1, 0], 0)
        self.assertAlmostEqual(cap[1].sum(), -5.001)
        self.assertTrue(((load + cap).sum(axis=1) <= 50).all())
        states = np.zeros((len(load), 48), dtype=np.float32)
        states[:, 4:7] = states[:, 7:10] = load
        states[:, 12:15] = 230
        states[:, 18:21] = [50, 125, 125]
        states[:, 24:27], states[:, 27:30] = lower, cap
        states[:, 46] = 42
        x, valid = teacher.augment(states, np.random.default_rng(12))
        labels, bounds = teacher.solve(x, valid, 40)
        report = teacher.evaluate(x, np.full_like(labels, 40), labels, bounds, 40, 60)
        self.assertEqual(report["baseline"]["peakDemandKw"], 55)
        for method in ("teacher", "projectedModel"):
            self.assertLessEqual(report[method]["peakDemandKw"], 50)
        self.assertEqual(report["projectedPriorityInversionRate"], 0)
        # 禁放时不能伪造电池出力以满足红线。
        states[1, 20] = 0
        labels, _ = teacher.solve(states, np.ones_like(states, bool), 40)
        self.assertTrue((labels[1, :3] >= 0).all())
        self.assertEqual(labels[1, 6], 0.25)

    def test_grid_polarity_gate(self):
        with self.assertRaisesRegex(history.HistoryError, "台区有功"):
            history.main(self.operations_export(reverse_grid=True) + ["--invert-pcs-only"])

    def test_price_injection_changes_revenue_only(self):
        x = teacher.synthetic(8, np.random.default_rng(42))
        x[:, 3] = np.arange(8) % 4
        labels, bounds = teacher.solve(x, np.ones_like(x, bool))
        labels[:, :3] = -1
        prices = [0.4503, 0.6486, 0.8354, 0.9536]
        report = teacher.evaluate(x, labels, labels, bounds, 30, 60, prices)
        default = teacher.evaluate(x, labels, labels, bounds, 30, 60)
        self.assertAlmostEqual(report["teacher"]["meanRevenueYuanPerStep"], np.mean(prices) / 20)
        self.assertAlmostEqual(default["teacher"]["meanRevenueYuanPerStep"], np.mean(teacher.PRICES) / 20)
        self.assertEqual(report["teacher"]["peakDemandKw"], default["teacher"]["peakDemandKw"])
        self.assertEqual(train.arguments([]).step_seconds, 5)

    def test_cloud_pages_match_offline(self):
        self.narrow()
        history.main(self.args)
        with self.raw.open() as source_file:
            records = list(csv.DictReader(source_file))
        pages = []
        for left, right in [(0, 900), (900, 1600)]:
            series = {}
            for item in records:
                stamp = int(item["time"])
                if left <= stamp - self.start < right:
                    key = item["meter_id"], item["point_code"]
                    series.setdefault(key, []).append([stamp, float(item["value"])])
            data = [dict(tags=dict(meter_id=m, point_code=c), columns=["time", "value"], values=values)
                    for (m, c), values in series.items()]
            pages.append(io.StringIO(json.dumps({"results": [{"series": data}]})))
        cloud = self.root / "cloud"
        env = {"KY2_INFLUX_URL": "https://example.invalid", "KY2_INFLUX_DB": "test",
               "KY2_INFLUX_USER": os.urandom(8).hex(), "KY2_INFLUX_PASSWORD": os.urandom(8).hex()}
        with mock.patch.dict(os.environ, env), mock.patch.object(source, "build_opener") as opener, \
                mock.patch.object(history, "mysql_metadata", return_value=self.mapping) as mysql:
            opener.return_value.open.side_effect = pages
            history.main(["--cloud", "--site-id", "private-site", "--start", str(self.start),
                          "--end", str(self.start + 1600), "--output", str(cloud)])
            mysql.assert_called_once_with("private-site", {}, "2026-01", "2026-01")
            self.assertEqual(opener.return_value.open.call_count, 2)
        for artifact in self.output.iterdir():
            self.assertEqual(artifact.read_bytes(), (cloud / artifact.name).read_bytes())

    def test_train_from_narrow(self):
        self.narrow()
        subprocess.run([sys.executable, "-B", str(HERE / "export_ky2_history.py"), *self.args], check=True)
        bundle = train.main(["--dry-run-local", "--csv", str(self.output / "history.csv"),
                             "--output", str(self.root / "models"), "--apparent-kva", "41.666667"])
        training = json.loads((bundle / "eval_report.json").read_bytes())["training"]
        self.assertEqual((training["source"], training["states"]), ("csv", 141))
        self.assertLessEqual(ebdt.verify_persisted_bundle(bundle), 1e-5)
        if shutil.which("g++") and (HERE.parents[1] / "src/edge_ebdt_model.cpp").exists():
            self.assertLessEqual(cpp_parity(bundle), 1e-5)

    def test_sign_gate_and_explicit_inversion(self):
        self.narrow(True)
        with self.assertRaisesRegex(history.HistoryError, "反相.*--invert-pcs-sign"):
            history.main(self.args)
        self.assertFalse(self.output.exists())
        history.main(self.args + ["--invert-pcs-sign"])
        x = teacher.prepare(self.output / "history.csv", 0, None)
        np.testing.assert_allclose(x[0, 7:10], [18.95, 16, 4])
        with self.assertRaisesRegex(history.HistoryError, "无法确认"):
            history.check_sign(np.ones(9), np.zeros(9), np.ones(9, bool), "PCS")

    def test_wide_gaps_and_bounds(self):
        with self.raw.open("w", newline="") as output:
            writer = csv.writer(output)
            writer.writerow(["time", *history.REQUIRED, *history.LOAD])
            for i in range(60):
                if i != 20:
                    writer.writerow([(self.start - 5 + 60 * i) * 1000, 13, 15, 9, 260, 199, 230,
                                     0, 0, 0, 101 if i == 22 else 30 + i / 10, 90, 80, 25, 12, 14, 8])
        report = history.main(["--csv", str(self.raw), "--step-seconds", "60", "--output", str(self.output)])
        self.assertEqual((report["totalRows"], report["outputRows"], report["invalidRows"]), (60, 29, 1))
        self.assertAlmostEqual(report["missingRate"], 1 / 60)
        x = teacher.prepare(self.output / "history.csv", 0, None)
        np.testing.assert_allclose(x[:, 24], 0)
        np.testing.assert_allclose(x[:, 28], 0)
        np.testing.assert_allclose(x[:, 10], 37)
        np.testing.assert_allclose(x[:, 11], 0)
        self.assertEqual(train.arguments(["--step-seconds", "60"]).step_seconds, 60)

    def test_prices_and_month(self):
        tariff = dict(month="2026-01", sharpTime="17:00-19:00", peakTime="10:00-17:00,19:00-21:00",
                      flatTime="08:00-10:00,21:00-23:00", valley_time="23:00-02:00,05:00-08:00",
                      deep_time="02:00-05:00", sharpPrice=1.3, peakPrice=0.95, flatPrice=0.6,
                      valley_price=0.3, deep_price=0.1, discharge_deep_price=0.2, site_id="private-site")
        tables, prices = history.tariff_table([tariff])
        np.testing.assert_array_equal(tables["2026-01"][[0, 120, 480, 600, 1020, 1140, 1380]],
                                      [0, 0, 1, 2, 3, 2, 0])
        self.assertEqual(prices["2026-01"]["dischargeDeepPrice"], 0.2)
        with self.assertRaisesRegex(history.HistoryError, "重叠"):
            history.tariff_table([dict(tariff, sharpTime="16:00-19:00")])
        self.narrow()
        path = self.root / "prices.csv"
        with path.open("w", newline="") as file:
            writer = csv.DictWriter(file, fieldnames=list(tariff))
            writer.writeheader()
            writer.writerow(tariff)
        history.main(self.args + ["--tariffs", str(path)])
        profile = json.loads((self.output / "site_profile.json").read_bytes())
        self.assertEqual(profile["tariffs"], prices)
        self.assertNotIn("private-", str(profile))
        self.assertEqual(teacher.prepare(self.output / "history.csv", 0, None)[0, 3], 0)

    def test_mysql_bound_roles_and_clusters(self):
        keys = source.point_map(self.mapping)
        meters = [dict(meter_id=meter, meter_type=kind, device_id="cabinet",
                       tailor_props=json.dumps({"type": i, "bmsGroup": 2}))
                  for i, (meter, kind) in enumerate([("private-cn", "CN6"), ("private-grid", "CN6"),
                                                    ("private-pcs", "CN2"), ("private-bms", "CN3")], 1)]
        cursor = mock.Mock()
        cursor.fetchall.side_effect = [
            [dict(ed_gonglv=250, ed_rongliang=500)],
            [dict(device_id="cabinet", ed_gonglv=125, ed_rongliang=250)], meters,
            [dict(meter_id=meter, point_code=code, data_unit="W" if code == "KY02100060" else "kW")
             for meter, code in keys],
            [dict(label_value=name, extra_data=code, point_data_unit="kW")
             for name, code in [("簇允许充电最大功率", "KY1#"), ("簇允许放电最大功率", "KY103"),
                                ("簇最高单体温度", "KY104")]], []]
        resolved = source.resolve_metadata(cursor, "private-site", {}, "2026-01", "2026-01")
        self.assertEqual(resolved["profile"]["ratedKw"], 125)
        self.assertEqual(resolved["meters"], self.mapping["meters"])
        self.assertEqual(resolved["units"][("private-grid", "KY02100060")], "W")
        self.assertEqual(resolved["points"]["availChargeKw"], ["KY101", "KY102"])
        for call in cursor.execute.call_args_list:
            sql, params = call.args
            self.assertTrue(sql.startswith("SELECT "))
            self.assertNotIn("private-site", sql)
            self.assertEqual(sql.count("%s"), len(params))

    def test_influx_select_pagination_and_credentials(self):
        key = ("meter-a", "KY02100060")
        for agg in [None, "10s", "60s"]:
            sql = source.influx_query([key], 0, 900, agg)
            self.assertTrue(sql.startswith("SELECT "))
            self.assertIn('FROM "ky2_meter_point_data"', sql)
            self.assertIn("time >= 0s AND time < 900s", sql)
            self.assertNotRegex(sql, r";|\b(INTO|DELETE|DROP|INSERT|UPDATE)\b")
            if agg:
                self.assertIn(f"time({agg})", sql)
                self.assertIn("fill(none)", sql)
        for invalid in [("x'; DROP", "KY0"), ("meter", "KY'")]:
            with self.assertRaises(history.HistoryError):
                source.influx_query([invalid], 0, 900)
        with self.assertRaises(history.HistoryError):
            source.influx_query([key], 0, 900, "10s;DROP")
        with self.assertRaises(history.HistoryError):
            source.influx_query([key], 0, 901)
        env = {"KY2_INFLUX_URL": "https://example.invalid", "KY2_INFLUX_DB": "test",
               "KY2_INFLUX_USER": os.urandom(8).hex(), "KY2_INFLUX_PASSWORD": os.urandom(8).hex()}

        def page(t):
            series = dict(tags=dict(meter_id=key[0], point_code=key[1]),
                          columns=["time", "value"], values=[[t, 8]])
            return io.StringIO(json.dumps({"results": [{"series": [series]}]}))

        with mock.patch.dict(os.environ, env), mock.patch.object(source, "build_opener") as opener:
            request = opener.return_value.open
            request.side_effect = [page(0), page(900), io.StringIO('{"results":[{"error":"test-value"}]}')]
            self.assertEqual(list(source.influx_rows([key], 0, 960, "60s")), [(0, {key: 8}), (900, {key: 8})])
            for call in request.call_args_list:
                query = call.args[0]
                self.assertEqual(query.get_method(), "GET")
                self.assertNotIn(env["KY2_INFLUX_PASSWORD"], query.full_url)
                self.assertNotIn(env["KY2_INFLUX_USER"], query.full_url)
            with self.assertRaisesRegex(history.HistoryError, "InfluxDB 返回错误"):
                list(source.influx_rows([key], 0, 60, "60s"))


class ZhangzhuangTests(unittest.TestCase):
    def setUp(self):
        self.x = np.zeros((16, 48))
        self.x[:, 4:10] = -3
        self.x[:, 12:15] = 220
        self.x[:, 18:21] = [50, 100, 100]
        self.x[:, 24:27], self.x[:, 27:30] = -20, 20
        self.extra = np.zeros((16, 12))
        self.extra[:, :3] = 220

    def test_phase_evidence_and_rotation(self):
        volts = np.random.default_rng(8).normal(220, 4, (120, 3))
        for index, expected in enumerate(("abc", "bca", "cab")):
            raw = np.roll(volts, index, axis=1)
            data = {name + p: v[:, i] for name, v in (("tqU", raw), ("cnU", volts), ("pcsU", volts),
                                                       ("tqP", raw - 220), ("tqQ", raw - 225))
                    for i, p in enumerate("abc")}
            report = {}
            self.assertEqual(audit.align_phases(data, "auto", report), expected)
            self.assertEqual(len(report["phaseCorrelations"]), 3)
            np.testing.assert_array_equal(audit.phases(data, "tqP"), volts - 220)
            np.testing.assert_array_equal(audit.phases(data, "tqQ"), volts - 225)

    def test_ambiguous_phase_and_override(self):
        data = {prefix + p: np.full(40, 220 + i) for prefix in ("cnU", "pcsU", "tqU")
                for i, p in enumerate("abc")}
        with self.assertRaises(history.HistoryError):
            audit.align_phases(data, "auto", {})
        audit.align_phases(data, "cab", {})
        self.assertEqual(data["tqUa"][0], 222)

    def test_reactive_voltage_and_device_limits(self):
        x, e = self.x, self.extra
        x[:, 7:10] = 0
        x[0, 15] = 10
        e[0, 3] = -10
        e[0, 7] = 20
        e[1, :3] = [201.5, 220, 252.5]
        e[2, 0], e[3, 2], e[4, 10] = 198, 255, 1
        x[5, 18], x[6, 19] = 10, 9
        x[7, 15] = 24
        lo, hi = station.box(x[:, 7:10], x[:, 15:18], x[:, 18], x[:, 19], x[:, 20], e)
        self.assertAlmostEqual(hi[0, 0], np.sqrt(23**2 - 20**2))
        self.assertAlmostEqual(lo[0, 0], -hi[0, 0])
        self.assertAlmostEqual(hi[0, 1], np.sqrt(23.1**2 - 20**2))
        self.assertAlmostEqual(hi[1, 0], 23.1 / 2)
        self.assertAlmostEqual(lo[1, 2], -23.1 / 2)
        np.testing.assert_array_equal(lo[2:6], 0)
        np.testing.assert_array_equal(hi[2:5], 0)
        np.testing.assert_array_equal(hi[6], 3)
        self.assertGreater(lo[7, 0], hi[7, 0])

    def test_station_guard_distinct_from_generic(self):
        x, e = self.x, self.extra
        x[:, 18], e[:, :3] = 98, 246
        station.references(x, e)
        report = station.evaluate(station.enabled(x), e, np.ones((len(x), 7)), 60)
        self.assertEqual(report["projectedModel"]["socEdges"]["atLeast98"]["netCharge"], 0)
        self.assertEqual(report["genericShield"]["socEdges"]["atLeast98"]["netCharge"], len(x))
        self.assertEqual(report["projectedPriorityInversionRate"], 0)

    def test_stop_and_auxiliary_table_pairing(self):
        import hashlib

        x, e = self.x, self.extra
        e[0, 0], e[1, 2], e[2, 10] = 198, 255, 1
        x[:, 24:27], x[:, 27:30] = station.box(
            x[:, 7:10], x[:, 15:18], x[:, 18], x[:, 19], x[:, 20], e)
        labels, _ = station.solve(x, e, np.ones_like(x, bool))
        np.testing.assert_array_equal(labels[:3, :6], 0)
        with tempfile.TemporaryDirectory() as folder:
            csv_path = Path(folder) / "history.csv"
            side = Path(folder) / station.CONTEXT
            np.savetxt(csv_path, x, delimiter=",")
            np.savetxt(side, e, delimiter=",", header=station.HEADER, comments="")
            profile = dict(**station.SOC_CONFIG, historySha256=hashlib.sha256(csv_path.read_bytes()).hexdigest(),
                           teacherInputsSha256=hashlib.sha256(side.read_bytes()).hexdigest())
            np.testing.assert_array_equal(station.read_context(csv_path, profile), e)
            side.write_bytes(b"")
            with self.assertRaisesRegex(ValueError, "不配套"):
                station.read_context(csv_path, profile)

    def test_charge_and_voltage_balance(self):
        x, e = self.x, self.extra
        x[:, 4:10] = 2
        x[0, 12:15] = [222, 220, 218]
        x[1, 12:15] = [220.3, 220, 219.7]
        e[2, :3] = [204, 220, 230]
        e[3, :3] = 246
        base, shift, _ = station.dispatch(x, e)
        self.assertLess(base[2], 0)
        self.assertGreater(base[3], 0)
        np.testing.assert_allclose(shift[0], [0.1815, 0, -0.1815], atol=1e-10)
        np.testing.assert_array_equal(shift[1], 0)
        self.assertLess(shift[2, 0], 0)
        self.assertLessEqual(abs(shift[2]).max(), 1.5)
        np.testing.assert_allclose(shift.sum(axis=1), 0, atol=1e-10)

    def test_single_phase_high_import_latch_and_reset(self):
        x, e = self.x, self.extra
        x[:, 4:10] = 2
        x[:, 22] = 1
        e[:7, 0] = [243, 240, 238, 242, 244, 242, 242]
        e[6, -1] = 1
        x[:, 12:15] = e[:, :3]
        net, s1, s4, _ = station.power_requests(x, e)
        np.testing.assert_array_equal(s4, 0)
        np.testing.assert_allclose(net[:7], [1.2, 1, 0, 0, 2.7, 1, 0])
        np.testing.assert_array_equal(net, s1)
        station.references(x, e)
        labels, _ = station.solve(x, e, np.ones_like(x, bool))
        self.assertGreater(labels[0, 0], labels[0, 1])
        self.assertGreater(labels[0, 0], 0)
        self.assertEqual(x[0, 45], 0)
        self.assertGreater(x[0, 42], 0)

    def test_extremes_only_and_no_export_drift(self):
        x, e = self.x, self.extra
        x[:, 4:7] = 1
        x[:, 7:10] = 0
        x[:, 22] = 9
        x[:, 12:15] = [221, 222, 219]
        e[:2, :3] = [[242, 242, 242], [211, 211, 211]]
        x[2, 7:10] = -3
        station.references(x, e)
        labels, _ = station.solve(x, e, np.ones_like(x, bool))
        np.testing.assert_array_equal(labels[:, :3].sum(axis=1), 0)
        np.testing.assert_array_equal(x[:, [42, 45, 46]], 0)
        self.assertTrue((labels[:, 1] > labels[:, 2]).all())
        x[:, 4:10] = -2
        e[:, :3], e[:, 9] = 211.7, 1.6
        self.assertTrue((station.power_requests(x, e)[2] > 0).all())

    def test_transfer_feedback_aux_and_soc_boundaries(self):
        x, e = self.x, self.extra
        x[:, 4:7] = [2, 2.4, 2.2]
        x[:, 7:10] = 2
        x[:, 12:15] = [218, 222, 220]
        e[:, 9] = 0.6
        x[::2, 18], x[1::2, 18] = 10, 98
        np.testing.assert_allclose(station.measured_shift(x, e)[0], [-0.6, 0.4, 0.2])
        # 低端无充电余量时也能移相，不能越过净放电红线。
        e[:, :3] = [212, 214, 214]
        x = station.refresh(x, e)
        labels, _ = station.solve(x, e, np.ones_like(x, bool))
        np.testing.assert_allclose(labels[:, :3].sum(axis=1), 0, atol=1e-9)
        self.assertTrue((labels[:, 0] < 0).all() and (labels[:, 1] > 0).all())
        self.assertLess(station.dispatch(x, e)[1][0, 0], -0.6)

    def test_directional_budget_after_independent_phase_clips(self):
        x, e = self.x, self.extra
        x[:, 7:10] = [-2, -3.5, -3.5]
        e[::2, :3] = [245, 221, 226]
        e[1::2, :3] = [223, 208, 224]
        net = station.power_requests(x, e)[0]
        station.references(x, e)
        self.assertTrue((x[::2, 27:30].sum(axis=1) <= net[::2] + 1e-6).all())
        self.assertTrue((x[1::2, 24:27].sum(axis=1) >= net[1::2] - 1e-6).all())
        self.assertTrue((x[::2, 24:27].sum(axis=1) >= -1e-6).all())
        self.assertTrue((x[1::2, 27:30].sum(axis=1) <= 1e-6).all())
        self.assertTrue((x[:, 27:30] >= x[:, 24:27]).all())

    def test_archive_inputs_ignore_operators_and_reset_gaps(self):
        row = dict(n=1, ms=0, warm=1, p189=[1, 2, 3, 6], p162=[1, 0, 0, 1],
                   u162=[215, 216, 217], soc=60, box=[-10] * 3 + [10] * 3,
                   pcs=[0] * 4, bms=[0] * 4 + [25], u=[215, 216, 217], hard=0)
        table = dict(valleyTime="00:00-24:00", flatTime="00:00-00:00",
                     peakTime="00:00-00:00", sharpTime="00:00-00:00")
        profile = dict(tariffs={"1970-01": table}, tierMapping={"valley": 0})
        rows = [row, dict(row, n=2, warm=2), dict(row, n=4)]
        x, valid, extra = replay.archive_inputs(rows, profile)
        np.testing.assert_array_equal(extra[:, -1], [1, 0, 1])
        self.assertFalse(valid[:, 15:18].any())
        np.testing.assert_array_equal(x[:, 7:10], [[0, 2, 3]] * 3)
        changed = [dict(r, live=[7] * 4, shadow=[8] * 4) for r in rows]
        np.testing.assert_array_equal(replay.archive_inputs(changed, profile)[0], x)

    def test_station_tree_combination(self):
        source = [[dict(nodeid=0, leaf=v)] for v in (0.25, -0.125, 0, 0, 0, 0, 1, 0.5)]
        x = self.x[0].tolist()
        for value, blocked, allowed in ((0.5, 98, 10), (-0.5, 10, 98)):
            source[7][0]["leaf"] = value
            model = ebdt.EbdtModel(ebdt.encode_ebdt(train.station_forests(source), 1))
            for feature in (42, 45, 46):
                x[feature] = 1
                for soc, target in ((blocked, 0), (allowed, value * 3)):
                    x[18] = soc
                    self.assertEqual(sum(model.infer(x, [True] * 48)[:3]), target)
                x[feature] = 0
                self.assertEqual(sum(model.infer(x, [True] * 48)[:3]), 0)

    def test_no_soc_wall_or_forced_charge(self):
        x, e = self.x, self.extra
        x[:8, 18] = [15, 20, 50, 79.9, 80, 80.1, 95, 97]
        np.testing.assert_allclose(station.dispatch(x, e)[0], 0.4)
        e[:, :3] = 249
        np.testing.assert_allclose(station.dispatch(x, e)[0], 0.7)
        e[:, :3] = 220
        x[:, 4:10] = 2
        x[:, 22] = 18
        np.testing.assert_array_equal(station.dispatch(x, e)[0], 0)
        x[:3, 18] = [10, 12, 14]
        np.testing.assert_allclose(station.dispatch(x, e)[0][:3], [1, 0.6, 0.2])
        x[0, 27] = 0
        self.assertEqual(station.dispatch(x, e)[0][0], 0)
        e[1, :3] = 213
        self.assertEqual(station.dispatch(x, e)[0][1], 0)
        e[1, :3] = 209
        self.assertLessEqual(station.dispatch(x, e)[0][1], 0)

    def test_soc_derating_and_hysteresis(self):
        x, e = self.x, self.extra
        x[:7, 18] = [97, 97.5, 97.9, 98, 97.6, 97.5, 99]
        x[:, 22] = 30
        x[:, 4:10] = -12
        e[:, :3] = 245
        expected = [30, 15, 3, 0, 0, 15, 0]
        np.testing.assert_allclose(station.charge_ceiling(x[:7, 18], e[:7, -1]), expected)
        np.testing.assert_allclose(3 * station.dispatch(x, e)[0][:7], expected)
        np.testing.assert_allclose(station.discharge_ceiling(np.array([9, 10, 11, 12])), [0, 0, 15, 30])
        e[4, -1] = 1
        self.assertAlmostEqual(3 * station.dispatch(x, e)[0][4], 12)

    def test_soc_edges_preserve_transfer_and_opposite_support(self):
        x, e = self.x, self.extra
        x[:8, 18] = [9, 10, 98, 99, 10, 98, 11, 97.5]
        e[:, -1] = 1
        e[:4, :3] = [[205, 213, 220], [206, 211, 221], [249, 246, 242], [250, 245, 240]]
        e[4, :3], e[5, :3] = 248, 204
        lo, hi = station.box(x[:, 7:10], x[:, 15:18], x[:, 18], x[:, 19], x[:, 20], e, x[:, 12:15])
        x[:, 24:27], x[:, 27:30] = lo, hi
        np.testing.assert_allclose(lo[:2].sum(axis=1), 0, atol=1e-9)
        np.testing.assert_allclose(hi[2:4].sum(axis=1), 0, atol=1e-9)
        np.testing.assert_array_equal(lo[:2].astype(np.float32).astype(float).sum(axis=1), 0)
        np.testing.assert_array_equal(hi[2:4].astype(np.float32).astype(float).sum(axis=1), 0)
        self.assertAlmostEqual(lo[6].sum(), -15)
        self.assertAlmostEqual(hi[7].sum(), 15)
        y, _ = station.solve(x, e, np.ones_like(x, bool))
        np.testing.assert_allclose(y[:4, :3].sum(axis=1), 0, atol=1e-9)
        self.assertTrue((np.ptp(y[:4, :3], axis=1) > 0).all())
        self.assertGreater(y[4, :3].sum(), 0)
        self.assertLess(y[5, :3].sum(), 0)
        station.references(x, e)
        raw = np.full((len(x), 7), 100.0)
        raw[x[:, 18] <= 10, :3] = -100
        report = station.evaluate(station.enabled(x), e, raw, 60)
        for name in ("teacher", "projectedModel", "genericShield"):
            edges = report[name]["socEdges"]
            self.assertEqual(edges["atMost10"]["netDischarge"], 0)
            self.assertEqual(edges["atLeast98"]["netCharge"], 0)
        self.assertEqual(report["rawModel"]["socEdges"]["atMost10"]["netDischarge"], 3)
        self.assertEqual(report["rawModel"]["socEdges"]["atLeast98"]["netCharge"], 3)

    def test_only_training_augmented(self):
        x, e = self.x, self.extra
        x[:, 15] = np.arange(len(x))
        original = x.copy()
        a = station.datasets(x, e, 12, 42, False)
        b = station.datasets(x, e, 12, 42, True)
        np.testing.assert_array_equal(x, original)
        np.testing.assert_array_equal(a[3], b[3])
        np.testing.assert_array_equal(b[3], station.refresh(x[12:], e[12:]))
        np.testing.assert_array_equal(b[3][:, :24], x[12:, :24])
        self.assertTrue(b[4].all())
        self.assertEqual(len(a[0]), 48)
        self.assertEqual(len(b[0]), 96)
        self.assertLess(b[0][:, 15].max(), 12)
        self.assertFalse(train.arguments([]).augment_zhangzhuang)
        new, info = station.scenarios(x[:12], e[:12], np.random.default_rng(43), 4096)
        self.assertTrue(np.isin([10, 11, 20, 50, 80, 97, 97.5, 98, 99], new[:, 18]).all())
        self.assertGreater(np.histogram(new[:, 18], bins=np.arange(10, 99))[0].min(), 10)
        for name, (sample, _) in station.stress_sets(x[12:], e[12:], 42):
            self.assertGreaterEqual(sample[:, 15].min(), 12)
            if name == "middleSocStress":
                self.assertLess(sample[:, 12:15].min(), 205)
                self.assertGreater(sample[:, 12:15].max(), 248)
        self.assertEqual(info[:, :3].min(), 195)
        self.assertEqual(info[:, :3].max(), 256)
        stops = ((info[:, :3] <= 198) | (info[:, :3] >= 255)).any(axis=1)
        np.testing.assert_array_equal(new[stops, 24:30], 0)
        report = station.evaluate(new, info, np.ones((len(new), 7)), 60)
        self.assertEqual(report["projectedPriorityInversionRate"], 0)
        self.assertLessEqual(report["projectedModel"]["peakSumPhaseKva"], 70)


class JobTests(unittest.TestCase):
    def setUp(self):
        self.temp = tempfile.TemporaryDirectory()
        self.addCleanup(self.temp.cleanup)
        self.root = Path(self.temp.name)
        self.local = ["--dry-run-local", "--output", str(self.root), "--samples", "128"]
        self.colab = types.ModuleType("google.colab")
        self.events = mock.Mock()
        self.colab.drive, self.colab.runtime = self.events.drive, self.events.runtime
        google = types.ModuleType("google")
        google.colab = self.colab
        patch = mock.patch.dict(sys.modules, {"google": google, "google.colab": self.colab})
        patch.start()
        self.addCleanup(patch.stop)

    def check_cleanup(self):
        self.assertEqual(self.events.mock_calls[-2:], [
            mock.call.drive.flush_and_unmount(timeout_ms=120000), mock.call.runtime.unassign()])
        self.events.runtime.unassign.assert_called_once_with()

    def test_colab_success(self):
        with mock.patch.object(train, "run_job", return_value="ok") as job:
            self.assertEqual(train.main([]), "ok")
            self.assertEqual(job.call_args.args[0].device, "cuda")
        self.check_cleanup()

    def test_colab_errors(self):
        for step in ("mount", "run", "flush_and_unmount"):
            with self.subTest(step=step), mock.patch.object(train, "run_job") as job:
                self.events.reset_mock(side_effect=True)
                target = job if step == "run" else getattr(self.colab.drive, step)
                target.side_effect = RuntimeError(step)
                with self.assertRaisesRegex(RuntimeError, step):
                    train.main([])
                self.check_cleanup()

    def test_notebook_cleanup(self):
        notebook = json.loads((HERE / "colab_a100_multi_policy_training.ipynb").read_bytes())
        code = "".join(notebook["cells"][-1]["source"])
        with mock.patch("os.path.ismount", return_value=True), mock.patch.object(Path, "is_dir", return_value=True), \
                mock.patch("shutil.which", return_value="/usr/bin/nvidia-smi") as which, \
                mock.patch("subprocess.run") as run, mock.patch.object(train, "run_job") as job, \
                mock.patch.object(sys, "path", sys.path.copy()):
            self.assertNotIn("gpuType", notebook["metadata"]["colab"])
            for gpu in ("NVIDIA L4", "NVIDIA A100-SXM4-40GB", "Tesla T4"):
                run.return_value = subprocess.CompletedProcess([], 0, stdout=gpu)
                job.reset_mock()
                exec(code, {})
                job.assert_called_once()
                self.assertEqual(job.call_args.args[0].device, "cuda")
                self.check_cleanup()
                self.events.reset_mock()
            job.side_effect = TimeoutError()
            with self.assertRaises(TimeoutError):
                exec(code, {})
            self.check_cleanup()
            self.events.reset_mock()
            run.return_value = subprocess.CompletedProcess([], 1, stdout="")
            with self.assertRaisesRegex(RuntimeError, "无法查询 NVIDIA GPU"):
                exec(code, {})
            self.check_cleanup()
            self.events.reset_mock()
            which.return_value = None
            with self.assertRaisesRegex(RuntimeError, "未检测到 NVIDIA GPU.*CUDA"):
                exec(code, {})
            which.assert_called_with("nvidia-smi")
            self.events.drive.mount.assert_not_called()
            self.check_cleanup()

    def test_colab_rejects_ephemeral_path(self):
        with mock.patch.object(train, "DRIVE", self.root / "MyDrive"), \
                mock.patch.object(train, "DEFAULT_ROOT", self.root), \
                mock.patch("os.path.ismount", return_value=True):
            (self.root / "MyDrive").mkdir()
            with self.assertRaisesRegex(ValueError, "MyDrive"):
                train.main(["--output", str(self.root / "ephemeral")])
        self.assertFalse((self.root / "ephemeral").exists())
        self.check_cleanup()

    def test_failure_log_no_ready(self):
        with mock.patch.object(train, "train_with_timeout", side_effect=TimeoutError("超时")):
            with self.assertRaises(TimeoutError):
                train.main(self.local)
        log, = self.root.glob("_FAILED_*/error.log")
        self.assertIn("超时", log.read_text(encoding="utf-8"))
        self.assertFalse(list(self.root.rglob("_READY")))
        self.assertFalse(self.events.mock_calls)

    def test_train_publish_and_cpp(self):
        bundle = train.main(self.local)
        self.assertFalse(self.events.mock_calls)
        self.assertTrue((bundle / "_READY").is_file())
        self.assertFalse(list(self.root.glob(".staging_*")))
        self.assertLessEqual(ebdt.verify_persisted_bundle(bundle), 1e-5)
        vectors = json.loads((bundle / "golden_vectors.json").read_bytes())["vectors"]
        cases = [v for v in vectors if v["name"] in ("voltage_first", "balance_first")]
        self.assertEqual(len(cases), 2)
        self.assertTrue(all(all(v["valid"]) and v["features"][42:44] == [6, 4] for v in cases))
        report = json.loads((bundle / "eval_report.json").read_bytes())
        self.assertEqual(report["projectedPriorityInversionRate"], 0)
        self.assertLess(report["model"]["bytes"], 192 * 1024)
        self.assertLessEqual(report["model"]["nodes"], 12000)
        if shutil.which("g++") and (HERE.parents[1] / "src/edge_ebdt_model.cpp").exists():
            self.assertLessEqual(cpp_parity(bundle), 1e-5)
        else:
            print("未找到 g++ 或 Phase 0 源码，未运行 C++ 联调")


if __name__ == "__main__":
    unittest.main(verbosity=2)
