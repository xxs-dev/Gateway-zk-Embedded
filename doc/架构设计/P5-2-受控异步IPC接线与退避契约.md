# P5-2：受控异步 IPC 接线与退避契约

**默认不投运。** 本次提供出口，不签发调度授权、时钟许可、板级资格或现场放行。`StationCcuGate` 不配置适配器仍是 `dryRun`。`loopbackSim` 仅用于隔离测试。不得以本地测试替代 HIL、保护联锁、物理回读与失权测试。

## 满额退避

`StationTelemetryDaemon` 在 `schedule` 一批中遇到第一次拒写后，不再重复访问下游。返回 `Failed` 后按 50、100、200、400、800、1000 ms 封顶等待，单次 poll 最多 25 ms，检查 SIGINT/SIGTERM。正常调度节拍的 `RateLimited` 不触发或清除故障。首次立即告警，随后同类告警间隔至少 5 秒；下一次实际交付成功即清零并记录一次恢复。`--once` 仍以交付失败退出，不常驻重试。

退避期间不再摄取新批次；SAS1 与本地重放窗口仍然有界，超过窗口可能丢样，不能把持久化当成远端已收。恢复时延从释放容量起计算，要求仍有可重放或新样本。

## 投运边界

配置来自原有站级见证核准的 app 字节。`ccuIpc` 公共字段：

| 字段 | 契约 |
| --- | --- |
| `socketPath` | 本机 UDS 绝对路径；私有 0700 父目录，套接字由同一有效 UID 持有、0600。 |
| `peerId` | Gate 已绑定 UID/GID 的本地客户端身份，不是 104 远端身份证明。 |
| `hmacKeyFile` / `commissioningFile` | 独立绝对路径。逐级 `O_NOFOLLOW`，有效 UID 持有、0600、单链接普通文件，32–4096 字节。配置只存路径。启动和每次交换重新检查，审批原文或密钥变化必须重新投运。 |
| `term` | 正整数，须符合 Gate 单调见证；新任期不能由重试自动生成。 |
| `selectTtlMs` / `timeoutMs` | 正整数，均不超过 10000；前者是 SBO 窗口上限，后者是单次 IPC 超时，不延长原命令的单调截止期。104 必填，coord 可省，默认各 1000。 |

审批为 JSON 对象，`stationId` 必须匹配站级身份，`mappingEpoch` 为正整数，104 必须匹配 `mappingGeneration`，coord 固定 SAS1 映射代次；两者均校验 Gate `health`。桥发出的 `open/select/submit` 携带站名和代次，Gate 在操作时复核；保留既有客户端的旧协议。未知字段、重复键、错类型、资源越界均拒绝。

### IEC 104

`iec104Server.authentication` 只能是原有 `readOnly`（不允许附带 `ccuIpc`）或显式 `ccuIpcCommissioned`。后者还须：

- `iec104Server.ccuIpc.commandMap` 的键为十进制 IOA，值只含 `physicalDeviceId`、`controlDimension`（Gate 枚举原文）。须逐项覆盖签名目录中的命令点，同 IOA 跨 CA 歧义、资源不一致或 TTL 长于目录一律拒启；仍执行方向、单位、范围、限定词与 SBO 校验。
- 104 审批另含 `peerSecurityContext`，由站方为独立认证的带安全标签通道配置专用 SELinux 对端对象上下文。实际身份必须由内核 `SO_PEERSEC` 提供并精确匹配。缺失标签、普通 TCP、读 ACL、OA、配置 `peerId` 均不能赋予写权限；没有可信标签基础设施不得投运。集成测试仅在独立测试监听器注入 `I104PeerProof`，生产无测试开关。
- `pollOnce` 仅检查就绪结果，不等 IPC。Gate Select 成功才回正 ACTCON；未确认抢跑、失配、过期、队满均拒绝。Operate 只消费一次选择，闭环成功才依次回正 ACTCON、ACTTERM；失败或不确定回负 ACTCON，后者不表示已证明未发送。断连、STOPDT、撤组取消未发意图；不能撤回已交付动作。已投运 SIGHUP 必须重新启动核准，不能跨代沿用端口。

### coord

原 `shadowMode=true, submitWrites=false` 不建桥。只有 `agcAvc.shadowMode=false` 且 `submitWrites=true`，并在 `agcAvc.stationRt.ccuIpc` 给出公共字段和唯一 `resource` 才进入审批。审批仅含站名和代次；`resource` 只含 `physicalDeviceId`、`controlDimension`。当前单步出口仅支持一个启用的 PCS，`machineCode` 须与物理设备一致，且只启用相应 `ActivePower` 或 `ReactivePower` 回路。拒绝把多机/双维分配截断成第一个值。缺少配置或审批拒绝，错误为 `P0 coord write forbidden`。

20 ms 控制线程仍只使用原预分配缓冲与有界队列；非 RT 提交线程调用 `StationCoordCcuBridge`，等待独立工作线程给出终态，不能把入队当成 ACK。工作线程在选择和提交前复核 `ticketLive`，截止期取命令、租约、样本和许可的最早值。未确认时引擎冻结，不推进确认基线。

**现有独立前置仍有效**：可执行程序尚无可信跨进程 `AgcDispatchIngress`，也无签名板级负载达标证据，仍使用断开的入口与原 `writeEligible` 门禁；单放审批文件不能制造可写目标。测试用已授权离线总线驱动真实引擎及出口，不代表生产入口已获授权。

## IPC 生命周期与处置

每个 `StationCcuAsyncBridge` 自有 SCHED_OTHER 工作线程、32 个排队槽和至多一个在途操作。生产者不等待工作线程，满队列或并发争用返回无效 future；停机排空、join。首次有效选择前仅尝试一次开闸；不抢占其他所有者，不自动续租或换任期。现有无 HA 的模拟租约仅 30 秒，过期需人工重新核准。独立进程不能共用同一个 Gate 写租约。

`select → submit → query → reconcile → query → finish → query` 只使用 Gate 返回的 ID、回执与稳定证据；仅 MPST 等待异步证据时有界重复只读查询。`dryRun` 对账为 `ProvenNotSent`，绝不当执行成功；只有 `Completed / pcc-stable` 才正确认。超时、无回执、证据不完整保持 Unknown，不自动重投。按站、任期和账本事务号查 Gate 与适配器审计，由授权人员对账；丢失提交响应时不得猜测事务号或再发相同动作。物理回退仍由 Gate 原有受控适配器负责。

## 离线验收

在仅回环 UP 的私有网络/挂载命名空间、私有 `/tmp` 与 `/dev/shm` 中，设 `GATEWAY_MIGRATION_TEST_BACKUP_DIR` 为独立 ext4 目录。构建 `station_p52_ipc_wiring_test`，执行 `ctest -R '^station_p52_ipc_wiring$' --output-on-failure`。测试用运行时随机密钥、独立账本与锚，真实 fork/exec Gate、遥测与未投运控制程序；用进程 CPU 时钟、SQLite 文件变更计数、SIGSTOP 慢 Gate、真实回环 SBO、TESTFR/GI、20 ms 引擎、满队列和超时后账本序号验证边界。不得接入现场。
