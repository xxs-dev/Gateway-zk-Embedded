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

## 从 ky2 历史数据生成训练切片

在本目录运行。离线清洗只需 Python 和 NumPy。用新的输出目录，工具会先调用 `teacher.prepare` 回读，成功后一起发布 `history.csv`、`site_profile.json` 和 `etl_report.json`。原始导出、映射和凭据留在受控环境，训练只需 36 列的 `history.csv`。示例用 5 秒步长、125 kW 设备和每相约 41.67 kVA 的假定容量，实际训练应按现场铭牌调整。

```powershell
python -B export_ky2_history.py --csv "$HOME/raw.csv" --mapping "$HOME/site.json" --output "$HOME/ky2-slice"
python -B train_multi_policy_colab.py --dry-run-local --csv "$HOME/ky2-slice/history.csv" --step-seconds 5 --apparent-kva 41.666667 --output "$HOME/gateway-models"
```

### 运维导出的单簇站点

将原始 CSV 与 `metadata.json` 放在同一受控目录。以下命令仅适用于已核实储能表正充、PCS 正放的接线。其他站点应先不带翻转参数运行，核实极性后再决定。请使用新的输出目录。

```powershell
$raw = Join-Path $env:TEMP 'ky2-prod-export'
$out = Join-Path $env:TEMP 'ky2-prod-clean/demo_site_01_14d_tuned'
python -B export_ky2_history.py --csv "$raw/telemetry_14d_60s.csv" --metadata "$raw/metadata.json" --invert-pcs-only --demand-limit 50 --plan-kw 18 0 -12 -24 --csv-name history_14d_60s.csv --output "$out"
python -B train_multi_policy_colab.py --dry-run-local --csv "$out/history_14d_60s.csv" --site-profile "$out/site_profile.json" --apparent-kva 41.666667 --rounds 8 --max-depth 4 --output "$HOME/gateway-models"
```

- `--metadata` 读取导出时间窗、聚合步长、表计角色、绑定点、单位、额定值和对应月份的电价。窄表按表计和点码流式过滤，校验文件总行数。使用簇 SOC `KY02101000124`、最高单体温度 `KY02100000137`、允许充放功率 `KY02101000253/254` 和 PCS 总输出有功 `KY02100954`。PCS 点字典单位为空时按同名展示标签取单位，冲突则终止。最大放电功率统一取绝对值。
- `--invert-pcs-only` 仅翻转独立 PCS 有功，CN 分相功率仍用于推导净负荷。报告的 `rawMeters` 为翻转前的总有功与 ΔSOC 的 Pearson 相关系数及方向一致率，`socPower` 为翻转后的归一化内积。台区有功还包含负荷与发电，需与正反向累计电量净增量至少 80% 同向。台区和储能表三相和与总有功有变化时，要求相关系数至少 0.8。
- 显式传入 `--demand-limit 50` 时，每个采样点按全站购电上限 50 kW 收紧三相安全盒，留 1 W 给浮点舍入。先扣除必须吸收的反送功率，再按轻载相的余量分配充电额度。已超限时优先让重载相放电，能力不足再分摊。S3 按当前净负荷和预测需量中较大者削峰。未传此参数时沿用原来的安全盒，配置中的 `demandLimitKw` 仅用于 S3。
- `--plan-kw` 按谷、平、峰、尖设置全站 S5 计划，单位 kW，正充负放。示例在谷段充 18 kW，平段不充放，峰、尖分别放 12 和 24 kW。启用购电上限后，S5 充电受剩余额度限制，放电最多抵消当前全站净负荷。参数需按本站负荷和设备能力调整。
- `etl_report.json` 的 `maxGridAtBoxUpperKw` 记录按三相安全盒上界计算的最大购电功率。若 SOC、BMS 或分相限值使削峰能力不足，仍保留工况，`demandLimitUnreachableRows` 统计无法满足购电上限的行数。教师优先遵守设备限制。
- 额定功率按 120% 折算一个采样周期的 SOC 最大变化，另留 0.2 个百分点的量化余量。超过该范围的跳变点及后续相同读数不参与训练。报告分别记录异常、缺测、窗口预热和有效连续片段，断档不补零。
- 本地与 Colab 均可用 `--site-profile` 注入采样步长及谷平峰尖电价。价格只用于收益评测，教师仍按切片中的策略参考量求解。若同一档位有多个价格（跨月变化、深谷与谷不同价、充放不同价）或缺档，程序会停止，避免在无日期的 36 列切片上套错价格。未传配置时沿用默认电价。示例的每相视在功率按 125 kW 均分、功率因数 1 估算，正式训练前应核实铭牌和 `defaultParameters` 所列的台区限值及策略参数。

### 离线窄表与宽表

- 窄表为 UTF-8 CSV，表头含 `time,meter_id,point_code,value`。按下例创建私有的 `site.json`，替换表计 ID 和三个 BMS 点码。可选的 `FH` 为独立负荷表，`PCS` 为有瞬时总有功的变流器。未指定 FH 时按相计算 `TQ - CN`，未指定 PCS 时分别汇总储能各相正向功率、反向功率绝对值。各簇点码可写成数组，允许功率相加、温度取最高，缺任一簇则该桶无效。
- 默认 TQ、CN、FH 分相有功用 `KY02100060/61/62`，TQ 分相无功用 `KY02100063/64/65`，CN 电压用 `KY02100018/19/20`，SOC 用 `KY02100000129`，PCS 总有功用 `KY02100029`。可在 `points` 按下述宽表字段名覆盖。不要用累计电量代替瞬时功率。
- 宽表用 `--csv` 即可，表头包含 `time,tqPa,tqPb,tqPc,cnUa,cnUb,cnUc,tqQa,tqQb,tqQc,bmsSoc,availChargeKw,availDischargeKw,bmsTempMaxC`，另需 `cnPa,cnPb,cnPc` 或 `loadPa,loadPb,loadPc`，可同时提供两组及 `pcsP`。其他列不进入训练。可用 `--mapping` 单独传 `units`、`profile`。
- 离线缺省单位为 kW、kvar、V、%、°C。在 `units` 中用点码或字段名标明 W、var、mV 或比例 SOC（`ratio`）。下例假设两块表的 A 相有功都以 W 记录，请按实际单位修改。BMS 可用功率填非负幅值，带符号的 CN 和 PCS 有功均为正充负放。
- `time` 支持 ISO 8601 或 Unix 秒、毫秒、微秒、纳秒。无时区字符串和分时电价均按北京时间处理。按自然时间左闭右开分桶，各点取桶内均值。不同表计的秒级错位须落在同一桶内，跨桶不插值。

```json
{
  "meters": {"TQ": "<台区表>", "CN": "<储能表>", "BMS": "<电池管理系统>"},
  "points": {
    "availChargeKw": "<允许充电点码>",
    "availDischargeKw": "<允许放电点码>",
    "bmsTempMaxC": "<最高温度点码>"
  },
  "units": {"KY02100060": "W", "tqQa": "var", "cnUa": "mV"},
  "profile": {
    "ratedKw": 125, "capacityKwh": 250,
    "gridMinPhaseKw": -5, "gridMaxPhaseKw": 42,
    "lowV": 200, "highV": 255, "demandLimitKw": 65,
    "planKw": [42, 12, -18, -45], "maintenanceKw": 0
  }
}
```

### 云端只读模式

仅直连需要 `python -m pip install PyMySQL`。通过已有的安全方式注入下列环境变量。使用仅有读取权限的账号和受保护的数据库链路，优先使用 HTTPS，禁止在 URL 内嵌凭据。

| 环境变量 | 用途 |
| --- | --- |
| `KY2_MYSQL_HOST`、`KY2_MYSQL_DB`、`KY2_MYSQL_USER`、`KY2_MYSQL_PASSWORD` | 元数据源，`KY2_MYSQL_PORT` 默认 3306 |
| `KY2_INFLUX_URL`、`KY2_INFLUX_DB`、`KY2_INFLUX_USER`、`KY2_INFLUX_PASSWORD` | InfluxDB 1.8 服务根地址、库名和只读身份。工具追加 `/query` |
| `KY2_SITE_ID` | 单个站点，也可用 `--site-id` 指定 |

```powershell
python -B export_ky2_history.py --cloud --start 2026-01-01T00:00:00+08:00 --end 2026-01-02T00:00:00+08:00 --aggregate 10s --output "$HOME/ky2-cloud-slice"
```

- MySQL 只执行固定的参数化 SELECT。按站点读取设备、表计、绑定、单位、BMS 簇标签和月份电价。CN6 的 `tailor_props.type` 为 1、2 时分别识别为 CN、TQ，CN3 为 BMS，CN2 为 PCS。按 BMS 所属设备、站点、默认基线的顺序取额定值。BMS 簇标签按测点名称匹配，按 `bmsGroup` 展开 `#`。可用 `--mapping` 明确表计、点码、单位或设备参数。单次处理一套相互对应的表计，多柜站点须先核对计量边界，避免把单柜功率当作全站值。
- InfluxDB 仅 GET 查询 `ky2_meter_point_data`，按绑定的表计和点码筛选，时间范围为 `[start, end)`，起止须对齐步长。每次最多 15 分钟，每序列最多 901 条，检测到截断会失败。缺省读取原始点后按 5 秒对齐，`--aggregate 10s` 或 `60s` 在库内求均值并同步设置输出步长。训练时传相同的 `--step-seconds`。单批最多 200 万桶，内存随桶数和点数增长，长历史建议按天分批，预留 15 分钟预热数据。

### 质量门禁和默认口径

- 用相邻桶平均有功和 ΔSOC 的归一化内积校验极性，恒功率也能检查方向。忽略近零功率（≤0.1 kW）和 SOC 不变的区间。至少需要 3 次有效变化，相关性须大于 0.2。反相或方向不明确都会停止，先核对接线、时间、单位和映射。只有确认 CN、PCS 均为正放负充才用 `--invert-pcs-sign` 同时翻转两者，翻转后重新检查。TQ、FH 不翻转。
- 剔除缺测、非有限数、SOC 越界、温度超出 −50 至 100 °C、电压不在 (0,400) V、负的允许充电功率、储能功率超过额定 120% 或安全盒无解的桶。15 分钟需量为含当前桶的台区三相合计有功均值。斜率为净负荷合计与一分钟前之差。完整窗口才出样，断档后重新预热，至少输出 8 行。报告按原始记录、采样桶、缺测、异常、预热和输出分别计数，缺失率为缺少的点桶数占比。覆盖秒数为输出行数乘步长，另列首尾跨度、各相极值和符号校验结果。
- 设备默认值见上例。每相台区硬限减本相负荷后与 ±额定功率/3 取交集，高压禁放、低压禁充。按现场限值和增容要求调整上下界。参考量沿用教师的 S1 最大电压偏差乘增益、S2 最大相负荷偏差、S3 需量限额减需量和斜率后取非正值、S4 反送功率幅值之和。S5 为按谷平峰尖排列的全站计划，S6 为维护目标，默认 0。
- 可用 `--tariffs` 指定本站电价 CSV，或在 JSON 的 `tariffs` 中提供记录数组。支持下划线或驼峰列名。按 `month`（YYYY-MM）区分，省略月份表示通用模板。各档用 `sharpTime/peakTime/flatTime/valleyTime/deepTime` 和对应的 `sharpPrice` 等价格列，可附 `dischargeSharpPrice` 等放电价。时段如 `10:00-12:00,17:00-19:00`，允许跨午夜，全天须无空缺、无重叠。深谷与谷映射为 0，平为 1，峰为 2，尖为 3。无站点电价时采用示例谷平峰尖 0.25、0.55、0.90、1.20 元/kWh。实际时段、价格、额定值、采用的默认参数和来源摘要写入 `site_profile.json`。训练时通过 `--site-profile` 加载对应电价。

## 在 Colab 的 NVIDIA GPU 上运行

1. 把本目录的三个运行脚本 `teacher_solver.py`、`export_ebdt.py`、`train_multi_policy_colab.py` 上传到 `MyDrive/gateway-zk-training/`。使用现场数据时将脱敏 CSV 和配套的 `site_profile.json` 放在同目录，按文件名选用 Notebook 里的示例参数。黄金向量保留部分输入工况，请先脱敏。
2. 将 `colab_a100_multi_policy_training.ipynb` 导入 Colab，选择支持 CUDA 的 NVIDIA GPU，如 L4、A100 或 T4。单元用 `nvidia-smi` 查询设备，不限制型号。根据需要修改代码单元中的 `options`。默认用 8,192 条合成工况。使用现场 CSV 时取消对应行的注释，并检查版本号、每相视在功率、采样周期。
3. 保存同一运行时上的其他工作，运行唯一代码单元并授权挂载。单元会安装依赖并请求 XGBoost 的 `hist` 和 `cuda`。若实际回落到 CPU，作业会失败。**无论成功、训练失败、安装失败或中断，都会在 finally 中先尝试刷新卸载 Drive，再调用 runtime.unassign() 释放运行时。** 刷盘等待上限设为 120 秒，卸载失败仍会尝试释放。不要把收尾移到另一个需要手动运行的单元。
4. 断开后在 Drive 的 `MyDrive/gateway-zk-models/release2_multi_policy/` 检查包和日志。只取含 `_READY` 的正式目录。Drive 挂载失败、远端盘不可写、外部强制终止内核时，无法保证日志落盘或收尾完成，应核实运行时状态和 Drive 文件。

脚本入口在 Colab 内也可以通过 `train_multi_policy_colab.main([])` 运行。它自行挂载和释放。Notebook 直接调用 `run_job`，由同一单元保护挂载、准备和收尾，避免重复释放。不要在 Colab 使用本地模式。默认 `--timeout-sec 7200` 限制数据准备、训练、导出、刷盘与回读，父进程超时会结束子进程。挂载授权、依赖安装和最终释放独立于训练计时。

## 输入与教师

`--csv` 读取带字段名的 UTF-8 CSV，按时间升序，每行一条已对齐、去标识的 1 至 5 秒、10 秒或 60 秒工况，至少 8 行。使用 `--step-seconds` 指定间隔，默认 5 秒。输入必须为有限数，保留完整物理工况供教师求解，训练侧再模拟缺测。可用 `python -B -c "import teacher_solver as t; print(','.join(t.FEATURES))"` 查看完整表头。CSV 提供下表的 0 至 29 和 42 至 47 列即可，按列名读取。若传入开关及优先级，增强时会覆盖它们。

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
- 评测报告分别给出零储能基线、教师和离线投影模型的三相合计单步峰值、平均相间极差及两项单步平均收益。三相储能有功之和 P 取正充负放，步长以秒计。`meanRevenueYuanPerStep` 是现金流 `-P × 档位电价 × 步长 / 3600` 的平均值。`meanNetArbitrageYuanPerStep` 是计入电池储能价值后 `P × (参考电价 - 档位电价) × 步长 / 3600` 的平均值。低于参考价充电、高于参考价放电都贡献正值。
- `referencePriceYuanPerKwh` 为留出集各档电价按有效样本数加权的均价。采样等间隔，每条工况增强次数相同，因此等同于按有效时长加权。各工况独立，未模拟连续 SOC 变化、充放电损耗和寿命成本。单步峰值也不同于按 15 分钟窗口结算的需量，不能据此推断整月账单。
- `priorityInversionRate` 统计原始建议经台区限幅后仍违反任一相方向或保底值的比例，`projectedPriorityInversionRate` 统计投影后的相同指标。`expectedClipRate` 表示有功或无功需要裁切的样本比例。报告另含七路平均绝对误差、训练参数及模型大小。合成数据会产生大量冲突，必须单独评估裁切、置信度与现场收益。离线投影未模拟完整 C++ 护栏的爬坡、熔断和恢复状态。

## 张庄农网光伏离线训练

在本目录运行，`$source` 指向只读窄表目录。清洗器只创建新目录。站点别名来自脱敏元数据，只有 `zhangzhuang_01` 自动启用本站点表、相序核验、PCS 实测反号和站点教师。既有示例站和合成训练使用原来的教师。

```powershell
$source = "$env:TEMP\ky2-prod-export-zhangzhuang"
$data = "$env:TEMP\ky2-prod-clean\zhangzhuang_01_14d"
python -B export_ky2_history.py --csv "$source/telemetry_14d_60s.csv" --metadata "$source/metadata.json" --tq-phase-map auto --csv-name history_14d_60s.csv --output $data
python -B train_multi_policy_colab.py --dry-run-local --device cpu --output "$env:TEMP/zhangzhuang-smoke" --csv "$data/history_14d_60s.csv" --site-profile "$data/site_profile.json" --augment-zhangzhuang
python -B pack_zhangzhuang.py $data
```

把生成的 `train_zhangzhuang.ipynb` 导入 Colab，选择 GPU，把同批 `zhangzhuang_01_14d.zip` 上传到文件栏的 `/content/`。运行单元并授权 Drive。笔记本核对完整 ZIP 的 SHA-256 后解压，再调用已有训练入口。包内仅有两张清洗表、站点配置、ETL 报告和四个训练脚本。打包命令拒绝覆盖同名 ZIP。笔记本默认开启本站增强，命令行默认关闭。

### 相序和极性

- `--tq-phase-map abc|bca|cab` 从左到右表示逻辑 A、B、C 对应的台变原始相。同步调整台变 P、Q、U、S，随后计算净负荷 TQ−CN。储能和 PCS 保持原序。非本站不传参数时不转相。
- `auto` 需要含台变、储能及 PCS 分相电压的离线元数据。逐桶减去三相均值，再对每相跨时间算 Pearson 相关，取三相平均。两块参照表都需至少 8 个有效桶，最优分数 ≥0.05 且领先第二名 ≥0.02，结果须一致。另给出储能表与 PCS 同相差不超过 5 V 的子集，以及分相有功一阶差分的检验。本站 2026-12-20 下午发生软件换相，涉及该时段的文件先按实际切点分批核对。
- `etl_report.json` 用累计正反向电量差验证台变下网为正，用 ΔSOC 验证储能表与 PCS 设定正充、PCS 实测和 BMS 簇电流负充。额外 PCS 点缺单位时按报告中的工程单位读取。原始分布取 60 秒桶，无法恢复秒级极值。PCS 任相超出 150–300 V 的异常读数剔除，范围内的过欠压保留并给停机标签。
- 主表保持 36 列。`teacher_inputs.csv` 为逐行对应的脱敏辅助表，保存 PCS 电压、CN 和 PCS 无功、A 相辅电估算、视在停机和新连续段标志。站点配置绑定两表哈希，必须成套使用。辅助表只用于重算边界、标签和评估，不增加推理特征。

### 教师和验证边界

台变 100 kVA，台变、PCS 运行上限均为 70 kVA、每相硬限 23.3 kVA。分相用 23.0、23.1 kVA 留余量，三相相加已低于总上限。台变用 `max(|Q_TQ|, |Q_TQ−Q_CN|)` 和 PCS 实测无功分别计算有功半径，再与分相负荷和两侧 BMS 可用功率取交集。电池能力取功率点与 BMS、PCS 各自电压乘允许电流再乘 0.95 中更小者，按三相等分。PCS 无功目标固定零。任相 ≤198 V、≥255 V 或视在硬保护触发时清零。低于 205 V 降充，高于 250 V 降放。

本站启用 S1 至 S5。张庄 v3 的 48 列名称、单位和顺序不变，训练和回放都必须按新版站点规则重算参考量与安全盒。旧切片只读取原始量，旧版旁路脚本生成的边界不能替代新版边界。仅替换模型文件不能保证这些约束生效。

- S1 仅以 PCS 最高相 ≥243 V 进入过压治理，≤238 V 退出。回差带内只保持已有支撑，断档重判。即使台变净取电也能治理单相过压。最低相 <210 V 优先放电抬压。增充按最低相 211.6、214 或 216.3 V 判断，保留 198/255 V 硬限和 205/250 V 降额。
- S2 全天按储能表 162 相间偏差移相。最低相 <210 V 或最高相 ≥243 V 时切换到 PCS。以 162 实测扣除 A 相辅电和三相共同功率后的九成为起点，死区 ±0.35 V，常规增益 0.11 kW/V，紧急 0.10 kW/V，低于 207 V 时 0.12 kW/V。单拍修正上限分别为 0.4 和 0.6 kW，移相幅度分别限 1.2 和 1.5 kW。设备和单相保护优先。
- S4 要求 189 和扣除储能后的净负荷都倒送，保留 0.3 kW 余量。单拍增充通常最多 1.2 kW，高压时放宽到 1.8 kW，最高相 ≥248 V 时放宽到 2.1 kW。S5 仅在低于 15% 且电压及台变余量允许时补电，目标最高 3 kW。

三相有功共同使用三组移相树和一组净功率树。每组移相树的叶值在对应相乘 2、其余两相乘 −1，三相合计为零。S1、S4、S5 都无请求时净功率树直接返回零。净功率树逐叶检查 SOC 方向，最终文件仍是七路普通 EBDT。成品验收用原生 XGBoost 选叶结果独立组合黄金向量。正式训练可用 `--rounds 28 --device cuda --augment-zhangzhuang --model-version 2026122201`，另按前述步骤指定切片、站点配置和输出路径。

SOC ≤10% 禁净放，10%–12% 净放上限从 0 增至 30 kW。97%–98% 净充上限从 30 kW 降至 0，达到 98% 后降到 97.5% 才解除禁充。断档重判。两端仍允许零净移相和朝安全方向调节。为适配只接收分相边界的护栏，先在设备可行区间求零和移相，再按三相均分端部剩余额度，收紧相应方向的分相边界。若净功率和设备边界冲突，清洗时计入无解样本。

按时间先切 80% 训练和 20% 留出。增强只复制训练侧的负荷、光伏和无功，分层均匀覆盖 SOC 10%–98%，另加两端越界、等号及降额样本，电压 195–256 V。重新计算边界和参考量。每个训练工况有一份完整输入和三份随机缺测输入。真实留出不改 SOC、电压或有效位。开启增强时从留出段独立抽取低电量（8%–15%）、中电量（20%–80%）、高电量高压倒送（80%–99%，238–256 V）和单相高压净取电（15%–97%）专项，各抽 2,048 条，剔除无解样本后单列为 `lowSocStress`、`middleSocStress`、`highSocHighVoltageStress`、`singleHighImportStress`，不进入训练或真实指标。

- `baseline` 为去掉储能支路的净负荷，`teacher` 为教师建议，`rawModel` 为原始预测。`projectedModel` 在 Python 中额外锁定单拍净功率上限和可达调压量的 90%，`expectedClipRate` 统计改动超过 1e-6 kW 的行。`genericShield` 模拟现有通用护栏静态投影，`genericShieldClipRate` 对应 C++ 的 1e-8 门槛，不含超时和连续漂移回退。
- 现有护栏 S1 按绝对电压判方向，S2 按相间负荷差判方向。S1 极值方向优先写入分相边界，S2 零净时不另加单向保底。S3 通过分相边界限制需量。净充时收紧三相上界，净放时收紧三相下界，限制逐相裁切后的总额度，另一侧按可行零和移相防止整体反向。通用护栏自身没有本站 SOC 限制，必须提供同步重算的分相边界。`socEdges` 对各方案分别统计 `atMost10` 与 `atLeast98` 的净充、净放和零净行数，零净容差 1e-6 kW。推理一致、优先级无倒挂均不能证明现场安全。常数无功树没有分裂点，黄金向量用有效与缺测输入各一条核验。
- 电压用每相 0.3 V/kW 假定灵敏度估算，倒送减少量按等步长累计。离散专项的 kWh 只是按样本时长折算。未模拟 SOC 连续积分、单体和并簇闭锁、通信故障、真实线路潮流或 PCS 秒级响应。历史表中没有可信的 PCS 整柜 SOC，采用 BMS 簇 SOC。以上结果只用于离线对比，禁止据此直接投入现场控制。

### 张庄独立回放

在训练完成后执行 `python replay_zhangzhuang.py <清洗目录> <compare.jsonl> <新建快照目录>`。按序号跳拍重置窗口，旧版建议取归档的 `shadow`，现网取 `live`。新版仅用实测量和已存的物理安全盒重建，台变无功标缺测，BMS 充放能力用安全盒各方向可用额度之和估计。归档不提供完整原始输入，不能复现现场采样的所有细节。

使用原版 `PolicyParityCheck model.ebdt golden_vectors.json` 核对七路误差。将第二个参数逐个换成快照目录中的 CSV，检查优先级、裁切、无效边界和降级。CSV 不含期望值，输出的 maxError 不能用来证明预测精度。需要逐相还原时，在每行第 97–99 列依次仅把一相基线改为 80 kW，单行运行三次。只有在无降级、无倒挂且边界有效时，才用 80 减 maxRuleDeltaKw 还原该相，并用 savings 和分相安全盒交叉核验。

## 站级持续调压与保护

以下适用于 54 点 siteInputs 和 63 维模型，前文旧版张庄回放保留历史口径。
运行时 198 V、255 V 用于禁止反向出力并优先用足允许量。停机时三相连续回到
[uDerateLow, uDerateHigh] 且确认零设定达 recoverCycles 拍才给 startEligible，当拍仍为零。
DeviceEnabled 取 0 停机、1 运行或待机、2 启动自检。自检时保持零设定，继续监听保护，不发开机许可。
DeviceProtection 取 1 表示急停、三级告警或非电网硬故障。仅设备已确认纯电网跳停且无其他硬故障时取 2，
此时回窗守候。一级和二级告警按实时允许量限流。硬件锁存后须先读到 manualResetIndex 低电平，
再在无硬故障、已停机、三相零设定和实测功率均归零（每相 ≤0.05 kW）时给新的上升沿。
配置 graphStateFile 可跨重启保留锁存、冻结、SOC 禁向及守候。恢复 WriteKnown 后，连续两次新回读自洽
或停机且已确认逐相归零才自动解除冻结。SOC 禁向至少覆盖 10% 和 98%。

旧 maxAgeMs 和 maxSkewMs 仍可解析，采样按 fastMaxAgeMs、bmsMaxAgeMs、slowMeterMaxAgeMs 分档，
默认 5000、15000、25000 毫秒。同一测量量三相按 groupMaxSkewMs 检查，默认 2000 毫秒。
慢表和 BMS 默认最多保持 slowHoldTicks=3 拍，保持时每相只能原值或向零回撤，保护和 PCS 快点不可保持。
readbackToleranceKw 范围 [0.05, 3]，默认 0.05 kW，branchReadbackToleranceKw 默认跟随它，
额外允许 readbackRampAllowance 倍相邻设定变化量（默认 1 倍）。heldQToleranceKvar 范围 [0.1, 3]，
省略时沿用 qMarginKvar。连续超差 readbackDebounceCycles 拍才停机，默认 3 拍。
更改这些运维参数或 revision 不卸载模型，文件校验仍用完整摘要。

policyModel 缺省 shadow，仅发布六个诊断点。54 点站级绑定可显式配置 mode="controlled"，
另设六个独立、不可写、不保留的虚点。commandAOutput、commandBOutput、commandCOutput 输出 kW，
对应 controlWrite 或 confirmedControlWrite 的 inputIndex。permitIndex 必须接同节点 controlPermitOutput，
仅安全复验通过的 RULE_ONLY 和 MODEL_OK 置 1。写节点必须提供 minValue 和 maxValue，不得二次取整。
startEligibleOutput 和 stopRequestOutput 分别表示停机时允许启动和运行中请求停机。
接入 confirmedControlWrite 时，inputIndex 和 permitIndex 必须指向同一个启停事件点。
事件为 0 时仍轮询回执和检查复位，不下发命令。普通 controlWrite 可以另配许可。
状态落盘失败时仍撤销许可并发布停机请求。普通停机写入可执行，带回执写入仍要求先持久化命令，存储故障报 -3。
慢表保持、回读告警和物理保底拍仅使用规则，不计入模型健康、失败和漂移统计。
动作点不可直接映射到设备，诊断点不得参与控制。生产配置应提供持久化状态路径。

### 本地暂停与恢复

在 54 点站级 policyModel 上成对增加两个输入端口，参数名为 `operatorPauseIndex` 和
`operatorRemotePermitIndex`，点号必须与原来的输入、动作、诊断及硬锁复位点分开。启用时必须配置独占的
`graphStateFile`。旧图不填时没有人工指令，默认仍是 shadow。shadow 只旁算和记录状态，不能用来确认实机已退载。

- 前者接本地鉴权操作写入的非保留专用虚点。1 请求暂停，0 空闲，2 明确请求恢复。保持事件直到图读到，再回 0。
  首次扫描、旧时标、未来时标、重复保持的 2 和失效点都不能触发恢复。拒绝后要先回 0 再重新操作。
- 后者接设备允许远控的只读、非保留反馈，仅新鲜且值为 1 时允许自动控制。两个点按 fastMaxAgeMs 验鲜。
  EmsControlMode 管理平台命令准入，不能用其替代设备许可或人工暂停。离线教师分别传
  `operator_pause`、`operator_resume`，用 `authorized` 表示综合授权。
- 受控模式下先按 capacity.rampPhaseKw 逐相退载，仅用物理约束，跳过模型和策略请求。
  退载原因位 4194304。三相确认值均为零、PCS 各相实测绝对值不超过 0.05 kW 且回读自洽后才交权。
  看到状态 5、原因位 8388608 且无存储或保护故障后再手动接管。此时撤销功率和开机许可，正常情况下不发停机令。
  缺测、按钮回零、计时到期和重启均不会自行解除暂停。交权后回读超差只告警并阻止恢复，不因人工调节而停机。
- 恢复前先人工归零，确认无保护、无硬锁、写态可信、远控许可有效且电压已回窗，再发 2。
  恢复守候原因位 16777216。连续满足 recoverCycles 拍才交还自动控制，停机时只给启动许可。
  回窗期间重启、短时保持或电压暂时离窗会重新计拍。若触发保护（含连续回读超差）、人工带载或启动，
  则退回暂停，排除原因后须重新发 2。硬保护始终优先，解除硬锁仍需另走 manualResetIndex 流程。
  退载、暂停、恢复状态都经过同步落盘。若存储失败，禁止交接，核实设备实际状态并修复存储后再操作。

### 站级仲裁与物理约束

S1 按越限深度分配，叠加 S2 本拍增量。S2 单独运行时以净零为目标，受斜率约束的残余净功率逐拍回撤。
S4 仍查台变和扣除储能后的双重倒送。先找九成预算内最近可行净档，无解才向零收缩。
最后才允许放开软移相，复验物理硬边界并固定保底档位。
score_shadow.voltage_quality 分别按闭区间 198–235.4 V 和 204.6–235.4 V 统计相次合格率及越限拍数，
并计算三相极差 ≤3 V 拍占比。回放要求相次、整拍合格率与极差达标率不下降，过压及欠压拍数不增加。

## 63 维站级影子模型

在仓库根目录运行。训练依赖支持 CUDA 的 XGBoost 和 NumPy，回放只依赖 Python 标准库。
`DATA` 包含只读的 `demo_site_01_14d_tuned` 和 `zhangzhuang_01_14d` 两个目录，均含
`history_14d_60s.csv`。`DEST` 必须是未创建的模型目录，`TRACE` 是本机专用的临时校验目录。
训练数据、回放文件和模型目录都要放在仓库外。

```sh
python -B tools/policy_training/train_universal.py "$DATA" "$DEST"
python -B tools/policy_training/replay_closed_loop.py "$DATA" "$DEST" "$TRACE"
"$BUILD/PolicyParityCheck" "$DEST/model.ebdt" "$DEST/golden_vectors.json"
"$BUILD/edge_policy_v2_test" "$DEST/model.ebdt" "$TRACE" 64
"$BUILD/ComputeEngine" --check-policy-release "$DEST" EXAMPLE_01 --app-config /dev/null
```

有功拟合标签在 ±0.9 截断以减少树叠加超界，验收仍用原教师及完整物理复验。训练先按站和时间切分，窗口独立，缺少的回读、双路 SOC、直流允许量及 PCS 电压按仿真假设补齐。
分钟源每行驱动六个十秒仿真拍，每拍按反馈重算盒和请求。第一版只用可行标签，置信度恒为 1，
缺测和域外由规则先行拒绝。两次留站试验在验证段完成，最终树仅用训练段。
`_READY` 内的摘要绑定模型。回放从冻结二进制推理，不加载训练器。前 6 组为指定配置，
其余按固定种子生成。每组 12,000 拍，`blind.json` 记录每组参数和指标，单独保存回放证据。
`TRACE` 含逐拍通道，完成本机 C++ 核对后清理。

`signedBox1` 按每相离零最近点分段解码，无功增量为零。模型净目标先受站级方向和九成保底
约束，再以可行规则整数净档为中心，将偏差限制到其绝对值的 2% 向下取整。因此规则净档
小于 50 档时净值固定，模型仍参与允许范围内的分相。报告同时列出投影前误差、超过半档的
修正比例、与规则同档比例和整拍回退率。净目标损失按净档绝对差之和除以规则净档绝对值之和，
全零时报告绝对差。模型有效覆盖只在规则可接管的拍上计算。

只允许 `siteInputs` 绑定使用 v2。旧 `featureIndexes` 绑定继续使用 v1。
示例机器码仅用于离线验收。生产发布还须独立核实允许域、机器许可、签名和现场通道，
此流程不授权写控。

## 3.0a 离线影子评估

候选包只使用签名类型 `modelCandidate`。归档为 tar.gz，顶层包含 manifest.json、model.ebdt、model_manifest.json、golden_vectors.json。外层清单使用 `modelRelease.version`、`activateSymlink=false`，文件目标统一为 `/opt/modbus-gateway/data/policy-candidate/releases/<version>/`。候选采用站级 v2，正式模型仍接收 v1/v2。通过维护接口 `POST /ota/jobs` 先用 dryRun 检查，再按现有授权票据流程安装。只读预检必须得到 `policy-candidate-ok`。回执与树、黄金向量一同发布，只切换独立目录下的 candidate 链接。候选不调用正式切槽或熔断入口。

控制线程每拍提交定长观测和同拍副本。后台通过 PairSink 提供逐拍 A/B 结果，默认服务仅发布计数，上传函数需要调用方提供已获授权的回调。TelemetrySpool 仅打开事先配置的独立数据盘目录 `/opt/modbus-gateway/data/policy-telemetry`。每批 64 KiB，单独为额度预记 4 KiB。断电或确认丢失可重传，接收方按站代、启动代、段号和批次摘要做唯一键。缺盘仅保留有限内存。10 秒采样文件不能单独作为全窗口红线或有效覆盖率证据。

### 输入与产物

从本目录执行以下命令。示例中的文件由离线汇合程序提供，字段示例见 `test_phase30a.py` 的 dataset、evidence 和 run。

```sh
python -B train_incremental.py window.json archive --seed 30
python -B train_incremental.py window.json archive --seed 30 --evidence pairs.json --baseline previous.ebdt
python -B score_shadow.py pairs.json report.json
```

- window.json 包含左闭右开毫秒窗口 window、已审核教师摘要 teacher、站级参数表 configs、授权目标列表 allowed，以及 new/history/blind 三个分区。每拍只接收 station、ms、config、points 和 quality。points 遵循 SitePoint 的 54 项数值顺序。站点使用匿名代号，配置表与许可映射由受信任的本地数据方另行提供。教师摘要对应 site_teacher、site_limits 和 policy_schema_v2 的源码。更换教师后重新审核输入。新数据至少 10 万有效拍且至少 7 个站日，留出组不得复用训练配置，时间间隔至少 15 分钟。
- 每个作业按数据、窗口、教师、代码和 seed 建立独占目录，默认使用 cuda:0，`--cpu` 可在无 GPU 的测试环境运行。失败留档不覆盖。模型、黄金向量、校验表、lineage.json、slices.json 和 complete.json 供复核。盲测过线才生成未签名 pending.json。simulation 或单测注入的门槛会标记 testOnly，不能产出正式凭证。
- pairs.json 必须来自同站完整逐拍记录，含独立教师、执行回退后的 A/B 动作、排队与两级时延、启用事件与时段、边界套件计数、全窗 11 项违规计数和独立标定场景。时间单位为毫秒，时延单位为微秒，功率单位为 kW。独立评分可读预先求出的两侧动作。经训练流水线评分时，会用两份冻结树或规则逐场景重新计算动作。场景须提供去标识站级参数、每拍观测、相负荷、外部电压或实测电压与已执行响应、Q、光伏、延迟、效率、价格和容量。动态结果只表示模拟变化。
- PASS 凭证绑定窗口、站、配置、增益、程序、映射、两侧 SHA 和报告摘要，默认有效一天。发布方仍须独立核验站点授权、当前代、观察状态与黑名单，并对同一二进制另签正式 model 包。正常停机关闭未完成观察，下次从零重计。未正常结案的摘要按故障隔离，不能通过重新打包解除。

### 复现默认规模演练

在装有 NumPy、XGBoost、CUDA 的 Windows 上使用全新输出目录。脚本只生成合成数据和离线模型。固定平稳样本用于检查数量门槛，另用 43,200 拍合成证据和短时反馈场景演练 PASS、HOLD、REJECT。它不代表真实站点的模型质量。

```powershell
$env:SHADOW_EXERCISE = Join-Path $env:TEMP 'policy-offline-example'
$env:SHADOW_FULL_EXERCISE = '1'
python -B test_phase30a.py
```
