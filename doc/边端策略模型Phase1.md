# 边端策略模型影子运行

## 接入计算图

在 V2 图增加一个 `policyModel` 节点。省略 `mode` 时使用 `shadow`，其他模式会被拒载。规则图继续决定设备写入，影子节点只发布诊断点。

升级前请检查存量图中的每个 `clusterDispatch` 节点。即使不启用模型，也必须显式配置 `commandSign`，缺少该参数会导致图加载失败。上下游有功方向一致时填 `1`（保持原来的透传行为），方向相反时填 `-1`（有功取反）。无功不受影响。

- `ratedKw` 填三相总额定功率，必须大于零。`featureIndexes` 按 `include/edge_gateway/edge_policy_types.hpp` 的顺序填 48 个点号。功率正充负放，特征哈希为 `0xc172b13b`。
- 六个输出端口均用 `automatic`，各占一个独立、不可写、非保持的计算虚拟点。端口的 `runtimePath` 写成 `/activeOutput` 等。禁止把诊断口接到其他节点或设备写映射。完整 V2 构造示例见 `tools/graph_ems_v2_loader_test.cpp`。
- `activeOutput` 表示已成功推理，`versionOutput` 为模型版本，`inferenceUsOutput` 为推理耗时，`clipDeltaKwOutput` 为正常推理时三相有功裁切绝对差之和。
- `fallbackReasonOutput` 和 `rollbackReasonOutput` 共用原因码。0 正常，1 边界无效，2 无有效模型，3 超时，4 置信度低，5 持续大幅裁切，6 基线无效。回滚诊断另有 7（已拒绝 current，使用有效旧模型）、8（已拒绝 current，previous 不可用，规则接管）、9（状态读写失败）。每张图的健康记录还包括累计推理和降级次数。加载状态 `loadStatus` 的 0 至 3 分别表示无包、已加载、拒载、已回滚。

影子节点按点号顺序读取原始工程量，与 `PolicyParityCheck` 共用 `policyLimits`。24 至 29 是已扣负荷的每相有功上下界（kW）。每相额定值取总额定值的三分之一。所有有功目标正充负放，护栏对各相独立锁定方向和默认 90% 保底值。影子诊断采用零功率作为回退参考，现场设备始终由原规则控制。

| 索引 | 输入与物理单位 | 分相目标 |
| --- | --- | --- |
| 42，S1 温和调压 | 非负上限 kW/相，电压取 12 至 14（V） | 225 至 235 V 含端点在内取零。高于 235 V 充电，低于 225 V 放电。超出死区的电压差按 1 kW/V 换算，幅值不超过本项上限。 |
| 43，S2 三相不平衡 | 非负上限 kW/相，净负荷取 7 至 9（kW） | 三相净负荷的算术平均值减去本相净负荷，逐相限制在正负上限内。轻载相充电，重载相放电。 |
| 44 至 47，S3 至 S6 | 全站带符号有功 kW | 各自除以 3 后作为每相目标。 |

S1、S2 的上限不做三相折算。启用 S1 时任一相电压缺测，或启用 S2 时任一相净负荷缺测，护栏返回边界无效。例如电压为 235、245、222 V，净负荷为 10、16、4 kW，上限分别为 6、4 kW/相，S1 得到 0、6、−3 kW，S2 得到 0、−4、4 kW。两项关闭时目标均为零。

## 发布和回滚

使用常规 `ota-apply.sh` 通道，OTA 请求的 `packageType` 为 `model`，沿用 `edge-ota-v1` 签名描述和整包 SHA-256。只读采集、离线升级期间及未启用计算服务的配置拒绝发布。专用 `offline-runtime-upgrade.py` 通道仍限 full/config。

1. 在 `manifest.json` 里设置 `modelRelease.version`、`modelRelease.activateSymlink=true` 和空的 `restart.services`。每个文件分别列出 `path`、`target` 和小写 `sha256`，目标目录固定为 `/opt/modbus-gateway/config/runtime/models/releases/<version>`。每次使用未占用的版本目录。
2. 必须包含 `model.ebdt`、`model_manifest.json` 和 `golden_vectors.json`，可选 `checksums.sha256`。清单中指定格式版本 1、模型版本、两个文件名及摘要、48 个特征、7 个输出、符号 `positiveCharge`、特征哈希、误差上限和机器码数组。空数组允许所有机器。具体字段见 `tools/production_role_policy_test.py` 的 `PolicyModelOtaTest`。
3. 守卫复核签名、角色和摘要，限制模型目录 16 MiB，至少预留 256 MiB。脚本在临时目录调用 `ComputeEngine --check-policy-release` 全量干跑，允许误差最多 0.0001。通过后由发布脚本写入受保护的清单摘要 `.verified`，原子替换 `current`，保留最近三个版本。不重启服务。
4. 计算进程约每 5 秒检查一次 `current` 及清单摘要。新包校验失败时保留原槽。启用后 24 小时内若模型无效、超时、低置信度或发生漂移，控制线程只上报代次和原因。加载线程约每 100 毫秒处理上报，先切回上一已验证槽，再持久化熔断记录。无旧槽时停用推理。正常停机也会处理最后一次上报。

状态文件默认位于 `/opt/modbus-gateway/data/edge_policy_model_state.json`，数据目录需允许计算进程写入。每个摘要记录 `modelVersion`、`modelSha256`、观察起点、验收标志及故障码。仅在进入观察窗、满 24 小时验收、熔断时写同目录临时文件，刷盘后原子改名并同步目录。同一次开机内进程重启沿用单调时钟起点。设备重启后未转正的模型重新观察，已验收和已熔断记录继续生效。

启动时若 `current` 命中熔断摘要，跳过该模型，检查 `previous` 的路径、发布凭据、机器码、摘要、模型格式和黄金向量。校验通过且未被拒绝才启用。失败时保持规则控制。更换清单或目录不能解除熔断，OTA 发布不同摘要可正常加载。需要撤销发布时仍可用原任务的 `ota-rollback.sh` 回滚软链。首次安装回滚会移除 `current`。

状态文件损坏、超过 1 MiB 或写入失败时停止加载新模型并报告 9。若熔断写入失败，本次进程已回退，重启前需先处理磁盘问题并撤销坏包。确需清空全部记录时，停止 ComputeEngine，备份并移走状态文件后再启动，原先被拒绝的包会重新进入观察窗。

## 离线对比

```sh
PolicyParityCheck model.ebdt golden_vectors.json
PolicyParityCheck model.ebdt snapshots.json
PolicyParityCheck model.ebdt snapshots.csv
```

JSON 顶层提供 `schemaHash` 和 `signConvention`。黄金样本放在 `vectors` 数组，每行含 `name`、`features[48]`、`valid[48]`、`expected[7]`。离线误差超过 0.00001 或发生优先级倒挂返回 1，格式错误返回 2。黄金样本缺少护栏边界时只对比数值，并计入 `invalidLimits`。

历史样本放在 `snapshots` 数组，每行含 `features[48]`、`valid[48]`、`baseline[6]`、`ratedKw`、`price` 和 `seconds`。CSV 按同样顺序展开成 105 列数字，有效标记填 0 或 1。基线依次是三相有功和三相无功。按时间顺序回放，缺少负荷或必要边界时拒绝评测。费用差按每行电价和时长累加，峰值为快照三相合计功率的最大购电值，相间差为各行最大与最小相功率之差的平均值。输入构造和预期结果见 `tools/policy_parity_test.py`。
