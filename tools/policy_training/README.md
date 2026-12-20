# Gateway-zk 多策略离线训练与 EBDT 导出

在本目录执行命令。需要 Python 3.10 以上、NumPy 和 XGBoost 2.x 或 3.x。独立回读只用 Python 标准库。训练只生成建议，T0 设备保护、T1 权限仲裁、T2 电网边界以及最终优先级护栏仍由边端执行。**合成数据包仅用于联调，不能直接用于现场控制。**

## 本地验证

在隔离的 Python 环境中安装依赖。把输出路径改为仓库外的本地持久目录。以下命令适用于 PowerShell。

```powershell
python -m pip install "numpy>=1.24" "xgboost>=2,<4"
python -B test_policy_training.py
python -B train_multi_policy_colab.py --dry-run-local --output "$HOME/gateway-models" --samples 128 --model-version 101
```

- `--dry-run-local` 真实训练和写包，默认 CPU，完全跳过 Colab 接口。可显式指定 `--device cuda`。默认版本为启动时的 Unix 秒数，正式包应指定单调递增的 `1..4294967295`，同一秒的两个作业也要分配不同版本。
- 测试在临时目录运行。仓库源码和 `g++` 均可用时，自动编译 `src/edge_ebdt_model.cpp` 和临时验证程序，用仓库的 `JsonParser` 直接解析黄金向量，检查全部七路输出最大绝对误差不超过 `1e-5`，随后删除程序、源码和临时模型。缺少编译器时会明确提示未运行 C++ 验证。
- 回读已发布的包时，把下列命令中的路径换成含 `_READY` 的具体目录。返回值是最大绝对误差。

```powershell
python -B -c "import export_ebdt as e, sys; print(e.verify_persisted_bundle(sys.argv[1]))" "$HOME/gateway-models/v替换为实际目录名"
```

## 在 Colab 的 NVIDIA GPU 上运行

1. 把本目录的三个运行脚本 `teacher_solver.py`、`export_ebdt.py`、`train_multi_policy_colab.py` 上传到 `MyDrive/gateway-zk-training/`。现场切片可放在同目录的 `history.csv`。黄金向量保留部分输入工况，请先脱敏。
2. 将 `colab_a100_multi_policy_training.ipynb` 导入 Colab，选择支持 CUDA 的 NVIDIA GPU，如 L4、A100 或 T4。单元用 `nvidia-smi` 查询设备，不限制型号。根据需要修改代码单元中的 `options`。默认用 8,192 条合成工况。使用现场 CSV 时取消对应行的注释，并检查版本号、每相视在功率、采样周期。
3. 保存同一运行时上的其他工作，运行唯一代码单元并授权挂载。单元会安装依赖并请求 XGBoost 的 `hist` 和 `cuda`。若实际回落到 CPU，作业会失败。**无论成功、训练失败、安装失败或中断，都会在 finally 中先尝试刷新卸载 Drive，再调用 runtime.unassign() 释放运行时。** 刷盘等待上限设为 120 秒，卸载失败仍会尝试释放。不要把收尾移到另一个需要手动运行的单元。
4. 断开后在 Drive 的 `MyDrive/gateway-zk-models/release2_multi_policy/` 检查包和日志。只取含 `_READY` 的正式目录。Drive 挂载失败、远端盘不可写、外部强制终止内核时，无法保证日志落盘或收尾完成，应核实运行时状态和 Drive 文件。

脚本入口在 Colab 内也可以通过 `train_multi_policy_colab.main([])` 运行。它自行挂载和释放。Notebook 直接调用 `run_job`，由同一单元保护挂载、准备和收尾，避免重复释放。不要在 Colab 使用本地模式。默认 `--timeout-sec 7200` 限制数据准备、训练、导出、刷盘与回读，父进程超时会结束子进程。挂载授权、依赖安装和最终释放独立于训练计时。

## 输入与教师

`--csv` 读取带字段名的 UTF-8 CSV，按时间升序，每行一条已对齐、去标识的 1 至 5 秒工况，至少 8 行。使用 `--step-seconds` 指定间隔，默认 5 秒。输入必须为有限数，保留完整物理工况供教师求解，训练侧再模拟缺测。可用 `python -B -c "import teacher_solver as t; print(','.join(t.FEATURES))"` 查看完整表头。CSV 提供下表的 0 至 29 和 42 至 47 列即可，按列名读取。若传入开关及优先级，增强时会覆盖它们。

| 特征索引 | 字段 | 约定 |
| --- | --- | --- |
| 0–3 | hourSin, hourCos, minuteOfDayNorm, tariffTier | 日周期正余弦、当日分钟数除以 1440、电价档 0 至 3 |
| 4–11 | tqPa..c, loadPa..c, demand15mAvgKw, loadSlope1mKwPerMin | 台区、净负荷、15 分钟需量、每分钟变化量。下网买电为正，台区减净负荷为上一周期储能有功 |
| 12–17 | cnUa..c, tqQa..c | 三相电压 V、三相无功 kvar |
| 18–23 | bmsSoc, availChargeKw, availDischargeKw, bmsTempMaxC, pcsChargeKw, pcsDischargeKw | SOC 百分数，BMS 充放可用幅值、温度 °C、PCS 充放汇总幅值。功率单位 kW |
| 24–29 | boxMinPa..c, boxMaxPa..c | 每相安全上下界 kW，需预先纳入 PCS 限制、台区硬限、严重越压和增容要求 |
| 30–41 | enable1..6, priorityWeight1..6 | 开关为 0 或 1，权重越大越优先，同权重按 S1 至 S6 顺序 |
| 42–47 | refDemandKw1..6 | S1 电压治理和 S2 相间转移的每相幅值上限，S3 需量、S4 光伏、S5 计划、S6 维护的全站带符号目标，单位 kW |

S1 和 S2 的上限必须非负，直接按 kW/相填写。CSV、训练矩阵、导出向量和边端点表保持同一数值。只有 S3 至 S6 的全站目标除以 3。

- S1 按相电压计算。225 至 235 V 含端点在内取零。每高出 235 V 一伏充电 1 kW，每低于 225 V 一伏放电 1 kW，幅值受 `refDemandKw1` 限制。
- S2 取三相平均净负荷减本相净负荷（kW），逐相限制在 `±refDemandKw2` 内。轻载相充电，重载相放电。
- 导出时固定加入两条完整黄金向量。电压为 235、245、222 V，净负荷为 10、16、4 kW，S1 和 S2 上限分别为 6、4 kW/相。对应目标分别为 0、6、−3 和 0、−4、4 kW。两项方向相反时，优先 S1 和优先 S2 的保底值分别为 0、5.4、−2.7 和 0、−3.6、3.6 kW。黄金向量的 `expected` 保存模型原始输出，护栏另行检查保底值。

有功统一为 **正充负放**。按工况前 80% 训练、末 20% 评测，再对每行生成 38 组组合，含六个单策略、所有双策略的两种优先顺序、全开正序和逆序。约四分之一保持完整，总体约 10% 特征缺测。缺测时训练用 NaN，JSON 特征槽写零且对应 `valid=false`。

确定性 NumPy 教师先锁定物理和台区边界，按优先级逐层投影，分别计算 BMS 充放余量，只缩减当前层新增需求。每层在可行范围内保留 90% 目标与方向，最后用上一周期有功平滑，权重 0.1。无功由 S5 补偿并按视在功率圆裁切。设备限制与电网无解时保留设备侧可行值。置信度标签按缺测率下降，BMS 关键信息缺测或台区约束无解时降为 0.25。该值是启发式估计。每相容量默认 30 kVA，可改 `--apparent-kva`。示例 SOC 禁放和禁充阈值为 10% 和 90%，电压基准 230 V、死区 ±5 V，使用现场数据前应核对这些假设。

## 发布与评测

- 每路 P、Q 默认训练 24 棵树，`--rounds` 允许 1 至 29，置信度单独拟合一棵均值树。`--max-depth` 最大 6，每树最多 32 个叶子，导出限制 180 棵树、12,000 个节点且文件小于 192 KiB。输出依次为 Pa、Pb、Pc、Qa、Qb、Qc、confidence。
- 导出器从 XGBoost 的 `save_raw(raw_format="json")` 模型存档读取各路 `base_score` 和节点数组。叶值取 `split_conditions` 的叶位置，已包含学习率。黄金参考值用同一模型的 XGBoost CPU 副本选叶，从各路偏置开始按 C++ 的双精度顺序累加。原模型仍在训练设备上执行普通 `predict`，逐项检查最大绝对误差不超过 `1e-5`。
- XGBoost 3.4.1 的 CUDA `pred_leaf=True` 在含缺测的 67 行黄金样本上可能选错叶子。`src/predictor/gpu_predictor.cu` 第 172–175 行让超出样本数的线程在加载数据之前返回，而第 60–68 行需要整块 128 个线程共同把共享内存填成 NaN。部分缺测槽因此没有初始化。普通预测在第 201–204 行先加载再返回。用 CPU 副本选叶可保留任意批大小和原始缺测位。
- `model.ebdt` 使用小端 96 字节头、8 字节树表项、16 字节节点。头部末尾 24 字节与叶子子下标清零，CRC32 覆盖整个载荷。普通分裂把严格小于阈值转换为小于等于前一个 float32。遇到正无穷，所有有限输入走原左支。遇到负无穷、NaN 或最小有限值，所有有限输入走原右支。此时用最大有限值作为边端阈值，按需交换左右子树并保留原缺测去向。偏置、叶值和写入的阈值都必须是有限的 float32。
- `model_manifest.json` 和 `golden_vectors.json` 采用 `0xc172b13b`、`positiveCharge`。默认机器列表为空。清单容差为 `1e-4`，导出回读按更严的 `1e-5` 比较。黄金向量覆盖留出样本、全缺失、零值和阈值两侧。
- 在目标盘的 `.staging_<run_id>` 生成模型、黄金向量、清单、`eval_report.json` 和 `checksums.sha256`。逐文件刷盘，在支持的平台再执行 `os.sync()`。从持久目录重新打开检查四项 SHA-256、清单、二进制结构、CRC 与全部黄金向量。通过后在同一父目录重命名并写 `_READY`。失败时检查 `_FAILED_<run_id>/error.log`，忽略残留暂存目录。`_READY` 仅表明导出自检通过，OTA 签名、授权和边端发布另行处理。
- 评测报告分别给出零储能基线、教师和模型经过离线投影后的单步平均收益、三相合计峰值需量和平均相间极差。收益按 `-P × 档位电价 × 步长 / 3600` 估算，示例电价为每千瓦时 0.25、0.55、0.90、1.20 元。各工况独立，峰值按单步统计，不能据此推断整月账单。
- `priorityInversionRate` 统计原始建议经台区限幅后仍违反任一相方向或保底值的比例，`projectedPriorityInversionRate` 统计投影后的相同指标。`expectedClipRate` 表示有功或无功需要裁切的样本比例。报告另含七路平均绝对误差、训练参数及模型大小。合成数据会产生大量冲突，必须单独评估裁切、置信度与现场收益。离线投影未模拟完整 C++ 护栏的爬坡、熔断和恢复状态。
