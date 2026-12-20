"""本地运行，不挂载 Drive，不调用真实的 Colab 接口。"""

import json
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
import teacher_solver as teacher
import train_multi_policy_colab as train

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
