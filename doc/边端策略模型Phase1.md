# 边端策略模型影子运行

## 接入计算图

在 V2 图增加一个 `policyModel` 节点。省略 `mode` 时使用 `shadow`，其他模式会被拒载。规则图继续决定设备写入，影子节点只发布诊断点。原有图无需修改。

- `ratedKw` 填三相总额定功率，必须大于零。`featureIndexes` 按 `include/edge_gateway/edge_policy_types.hpp` 的顺序填 48 个点号。功率正充负放，特征哈希为 `0xc172b13b`。
- 六个输出端口均用 `automatic`，各占一个独立、不可写、非保持的计算虚拟点。端口的 `runtimePath` 写成 `/activeOutput` 等。禁止把诊断口接到其他节点或设备写映射。完整 V2 构造示例见 `tools/graph_ems_v2_loader_test.cpp`。
- `activeOutput` 表示已成功推理，`versionOutput` 为模型版本，`inferenceUsOutput` 为推理耗时，`clipDeltaKwOutput` 为正常推理时三相有功裁切绝对差之和。
- `fallbackReasonOutput` 和 `rollbackReasonOutput` 共用原因码。0 正常，1 边界无效，2 无有效模型，3 超时，4 置信度低，5 持续大幅裁切，6 基线无效。每张图的健康记录还包括累计推理和降级次数。加载状态 `loadStatus` 的 0 至 3 分别表示无包、已加载、拒载、已回滚。

影子模拟将 24 至 29 号特征视为已扣负荷的三相有功上下界，将 42 至 47 号需求视为三相合计并均分。每相额定值取总额定值的三分之一。影子诊断采用零功率作为回退参考，现场设备始终由原规则控制。这里没有模拟现场设备的完整动态约束。

## 发布和回滚

使用常规 `ota-apply.sh` 通道，OTA 请求的 `packageType` 为 `model`，沿用 `edge-ota-v1` 签名描述和整包 SHA-256。只读采集、离线升级期间及未启用计算服务的配置拒绝发布。专用 `offline-runtime-upgrade.py` 通道仍限 full/config。

1. 在 `manifest.json` 里设置 `modelRelease.version`、`modelRelease.activateSymlink=true` 和空的 `restart.services`。每个文件分别列出 `path`、`target` 和小写 `sha256`，目标目录固定为 `/opt/modbus-gateway/config/runtime/models/releases/<version>`。每次使用未占用的版本目录。
2. 必须包含 `model.ebdt`、`model_manifest.json` 和 `golden_vectors.json`，可选 `checksums.sha256`。清单中指定格式版本 1、模型版本、两个文件名及摘要、48 个特征、7 个输出、符号 `positiveCharge`、特征哈希、误差上限和机器码数组。空数组允许所有机器。具体字段见 `tools/production_role_policy_test.py` 的 `PolicyModelOtaTest`。
3. 守卫复核签名、角色和摘要，限制模型目录 16 MiB，至少预留 256 MiB。脚本在临时目录调用 `ComputeEngine --check-policy-release` 全量干跑，允许误差最多 0.0001。通过后由发布脚本写入受保护的清单摘要 `.verified`，原子替换 `current`，保留最近三个版本。不重启服务。
4. 计算进程约每 5 秒检查一次 `current` 及清单摘要。坏包保留原槽。新版本启用后 24 小时内若模型无效、超时、低置信度或发生漂移，进程切回上一已验证槽，无旧槽时停用推理。这个回滚只在进程内生效，重启可能重试原包。需要跨重启撤销时，用原任务的 `ota-rollback.sh` 回滚软链。首次安装回滚会移除 `current`。

## 离线对比

```sh
PolicyParityCheck model.ebdt golden_vectors.json
PolicyParityCheck model.ebdt snapshots.json
PolicyParityCheck model.ebdt snapshots.csv
```

JSON 顶层提供 `schemaHash` 和 `signConvention`。黄金样本放在 `vectors` 数组，每行含 `name`、`features[48]`、`valid[48]`、`expected[7]`。离线误差超过 0.00001 或发生优先级倒挂返回 1，格式错误返回 2。黄金样本缺少护栏边界时只对比数值，并计入 `invalidLimits`。

历史样本放在 `snapshots` 数组，每行含 `features[48]`、`valid[48]`、`baseline[6]`、`ratedKw`、`price` 和 `seconds`。CSV 按同样顺序展开成 105 列数字，有效标记填 0 或 1。基线依次是三相有功和三相无功。按时间顺序回放，缺少负荷或必要边界时拒绝评测。费用差按每行电价和时长累加，峰值为快照三相合计功率的最大购电值，相间差为各行最大与最小相功率之差的平均值。输入构造和预期结果见 `tools/policy_parity_test.py`。
