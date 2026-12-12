# P0-4：场站双有线与 UPS 安全监护接入契约

适用：`ccu`、`coord`、`station-scada` 的已准入 SystemMonitor。`all-in-one` 不打开这些输入，不启动监护线程，不扩展 `/api/v2/health`，原蜂窝/有线切备保持不变。依据：统一架构设计 §4.4、§9.2（K2.0-1）。**交付边界：离线组件和站级诊断，不是现场端到端写闸。** 当前仓库未将去重器接到现场准入，也未提供生产 UPS 执行器；这些不在本切片放行范围。这里的 `allow*` 是**本项必要条件**，不是写许可证；P0 协调器仍禁止现场写。

## 开通前：谁提供什么

|提供方|责任与边界|
|---|---|
|签名站级工程|将 `stationSafetyProfileSha256` 放在 monitor app 内。它必须是 `config/runtime/station/safety-profile.conf` 原始字节的 SHA-256；文件同时受运行树校验。不从 HTTP 或环境变量接受替代地址、路径、命令。未配置/不匹配不产生健康或运行许可。|
|Linux 监护|只读 sysfs、ethtool 能力、IPv4 地址与 IPv4/v6 全路由表；读取本机可信采样。绝不写路由、桥或 bond。一个独占监护者驱动 UPS 动作，其余实例不能重复执行。|
|现场已批准的采集适配器|分别对各物理路径验证实际交换机及**指定同区对端的业务响应**，不是 ping/carrier 代替业务；发布采样时刻、丢包和延迟。读取本地干接点、Modbus 只读寄存器或同区专口 SNMPv3 只读对象；记录真实质量。不在本模块中猜寄存器、OID、凭据、设备安全态或交接命令。|
|本地安全执行器|依据签批站规完成安全态、持久化、服务停止和 OS 关机。执行器独立于被停止的应用，在步骤完成后应答；不得凭收包就应答。此仓库提供调用方及离线确认端，不提供通用设备写脚本。|

### 安全档案：严格的空白分隔格式

```text
SITE1 NODE MANIFEST_GENERATION MODE BOND_OR_DASH
IF_A SWITCH_A POWER_A LOCAL_IPV4_CIDR_A PEER_IPV4_A
IF_B SWITCH_B POWER_B LOCAL_IPV4_CIDR_B PEER_IPV4_B
DEFAULT_COUNT [EGRESS NEXT_HOP]...
UPS_SOURCE DEBOUNCE_MS MAX_AGE_MS LOW_HOLD_MS MAINS_STABLE_MS CONSERVATIVE_SECONDS CRITICAL_SECONDS
```

- `ActiveBackupBonding`：同一个获批二层/逻辑地址、两个真实物理成员/交换机，检查 kernel `active-backup`、成员和当前 active slave。`physicallyIndependentDomains=false`。内核还没切到健康口时返回 `BondNotSwitched` 并禁新命令，不把“想切”报告成“已切”；业务黑洞能否驱动现网 bond 接管必须验收。
- `IndependentAB`：bond 列为 `-`，接口/交换机/供电声明不同，实际 IPv4 地址与批准的**不重叠**子网吻合，对端分别在本网。批准的拓扑成立才置 `physicallyIndependentDomains=true`；软件身份不能证明现场实际电源布线。
- 默认出口通常填 `0`。若有批准出口，必须是本拓扑的有线逻辑口和准确下一跳。桥（含堆叠上层桥）、未批准默认路由、不能解析/证明的路由或拓扑均不得启写。仅剩健康单路时保持告警，双断/双黑洞时无活动口、禁新命令、数据陈旧；无网络写入或广播双写。
- `DualLanDeduplicator` 属于**应用准入代**，不属于网卡/连接。从两路把同一原始事务键或 `(sourceId,sourceEpoch,sampleSeq)` 连同原代号交给同一实例；只有返回 true 的调用方可以消费/提交。切网不换代、不换事务号。到达容量上限拒绝而不淘汰旧键；进程恢复需重新取得递增的权威代，不可用旧代重新创建空去重表。此切片没有启用新的现场指令入口。

### 只读本机采样

采集适配器在 `/run/gateway-station/` 用临时文件 + 原子替换发布以下小记录。文件和父目录必须由 root 所有、不能被组/其他用户写、不能是符号链接；文件长度 1–2048 字节。`BOOT` 是当前内核 boot ID，`T` 是**采集**时的本机 `CLOCK_MONOTONIC` 毫秒，不能把旧样本重新盖上当前时间。格式包含固定节点和部署代；尾随字段、陈旧/未来记录、代/启动不符均不得用作好证据。

```text
lan-a.sample / lan-b.sample: LAN1 NODE GENERATION BOOT T IF SWITCH PEER SWITCH_OK BUSINESS_OK LOSS_PERMILLE LATENCY_MS
ups.sample:                 UPS1 NODE GENERATION BOOT T UPS_SOURCE QUALITY MAINS BYPASS LOW REMAINING_S PEER_LOW
```

布尔值为 `0/1`，未知剩余时间及未知对端低电用 `-1`。未知/坏质量和过期输入不是正常市电。`DioDryContact` 去抖且忽略遥测位/剩余时间；掉电时长是**自掉电累计/保守估算**，不报 SOC。`ModbusReadOnly`、`SnmpV3ReadOnly` 可提供旁路、低电、实测剩余时间和质量；不得把传输凭据写入记录。对端状态不是交接授权，双低、未知或极短余时只请求本机安全态。**≥30 分钟是满载放电工程验收项，不是软件估算结论。**

### 停机与恢复

1. 禁新调度并持久化 `data/station-ups-shutdown.lock`。C++ 发布和清除都在易失运行区专用 `/run/gateway-station/station-ups-latch.lock` 排他锁下以可信目录 fd、相对文件名和 `fsync` 执行；绝不绕锁创建 `.pending`。已有的合法单一 `.pending` 保留恢复兼容；损坏、链接或双标志冲突禁止自动清除。watchdog 的 start/reboot 在同一锁的共享侧检查正向许可和封锁标志并提交 `systemctl --no-block`，不等服务启动完成，已排队的现场服务还须经过进程准入。健康结论在共享锁内读取，不持此锁等待下个采样周期。在排他锁内先发布 `/run/gateway-station/station-ups-shutdown.runtime.lock`（`UPSR1 <当前内核 boot ID>\n`）；冷启动清锁也先封锁本次启动。只有持久标志删除且目录同步成功后才删除运行标志。发布或清除遇数据盘 I/O 错误，即使补写失败、进程重启，看门狗仍拒绝启动、复拉、重启及健康确认。合法旧 boot 运行标志自然失效，损坏或不可读则拒绝；只有运行标志而没有可核验的持久事件时，不自动解除封锁。`LatchIo` 用内存事件 ID 立即请求 `LOCAL_SAFE_FAST`，同一事件重试不得降级为对端交接；`/run/gateway-station/station-safety.owner` 不依赖持久介质。若介质物理损坏，软件不能保证跨掉电封锁，必须独立隔离。
2. 经固定本地 `SOCK_SEQPACKET` `/run/gateway-station/safety-actions.sock` 请求 `LOCAL_SAFE`、`CONTROLLED_HANDOVER_OR_LOCAL_SAFE` 或 `LOCAL_SAFE_FAST`，必须是 root 对端。极短余时不做耗时交接。
3. `PERSIST_PENDING_SOE_BOUNDED` 或 `_FAST`：先前的安全请求已获确认；持久化未决命令/SOE，按剩余预算刷新有界缓冲，不重发未决命令。
4. 独立确认 `STOP_APPLICATIONS` 后，才发 `REQUEST_OS_SHUTDOWN`。每次请求是一帧 `STEP UPS1 BOOT REASON MONO_MS\n`，仅接受同一连接上的 `OK\n`；应按**封锁 ID + 步骤**幂等。失败、超时、确认丢失均不跳步；重启后先按事件和步骤对账，不重放已确认的步骤。

**恢复与就绪是两道门。** `data` 与 `/run/gateway-station` 中 `station-ups-shutdown.lock.permit` 内容必须逐字相同：`ALLOW1 BOOT ISSUED_MS UNTIL_MS READY\n`。有效期不超过 2 秒且不越过采样有效期；监护进程只在双份同步完成后持有运行副本的排他文件锁，故障时关 fd 即撤销，进程退出由内核收回。仅文件仍在、只有单份、采样失联或冷启尚未采样都禁止看门狗恢复。站级 `restart` 一律拒绝，缺失单元只提交 `start`；离线冷启可显式使用 `gateway-services.sh station-diagnose <已批准的监测单元>` 进入只读诊断，不能借此启动现场单元。维护服务存活不等于站级 `ready`；后者另需绑定的安全配置、同代看门狗健康、有效 LAN 证据及执行器只读探活 `CHECK_READY BOOT\n` 返回 `OK\n`。安全配置错误时禁止交接及开闸，仍接收本机同节点、同代、同 boot 的有时效 UPS 样本，允许本地安全动作。

**同 boot 续办。** `.session` 记录监护连续性，`.outage` 记录首次确认掉电的单调毫秒；DIO 保守累计包含未通过重验的短回电间隔。无连续性证明时禁止新调度，未知起点用 `MainsLost 0` 复核，不重置电池预算。`.phase` 以 `STEP1 N UPS1 BOOT REASON MONO_MS\n` 绑定事件；1–4 分别表示待确认安全态、保存、停应用、关机，5 为完成、6 为已取消。同 boot 重启且危险持续时，执行器只读查询 `CHECK_STEP_N UPS1 BOOT REASON MONO_MS\n` 返回 `DONE\n` 则跳过、`PENDING\n` 则仅续做该事件未完成的幂等步骤、`CANCELLED\n` 表示已取消且无在途动作，重新建立本地应急事件；未知只继续对账。单介质封锁时保持 `LatchIo`，本地快停确认后推进有界保存、停应用和关机，零份封锁时只请求本机安全态。

封锁恢复只接受三种证据：`ColdRestartRecovery`（标志有合法的、与当前不同的内核 boot UUID），`CompletedShutdownRecovery`（本次动作全部确认），或 `CancelledShutdownRecovery`（执行器用本次事件 ID 应答 `CONFIRM_CANCELLED_AND_QUIESCENT`，证明包括已入队 OS 操作在内的在途动作**已终止且不会再执行**）。该查询不得自行发起取消；超时/安全态无确认/同一次启动内重启进程均不是终止证据。执行器对旧事件的退役确认须覆盖未决命令及权限，不能仅表示已收到请求。

回电须连续获得稳定市电样本，再提交 `ups.revalidate`：`RESTORE1 NODE GENERATION CURRENT_BOOT CONFIRMED_MS EVENT_BOOT EVENT_REASON EVENT_MONO TIME_OK LAN_OK INTERLOCK_OK WRITE_AUTHORITY_OK`。证明绑定当前事件及稳定窗；未触发持久停机的掉电用 `MainsLost` 和首次确认掉电的采集样本单调时刻标识，也不能在首份回电样本开闸。先退役旧命令和许可、撤销旧维护窗口，再在实际清锁前重新读取市电样本、四项证明和本地 LAN 的内核拓扑、路由与同区业务采样；任一变化/过期即保持封锁。不能删文件代替该流程，从不重放旧命令。

健康字段 `telemetryMeasured` 表示新鲜有效的非 DIO 遥测，不表示已测得剩余时间；`outageTimingBasis` 独立表示 `ElapsedMonotonic`（本机自掉电累计）、`NoOutage`（正常时为零）或 `Unknown`（无有效时基）。不把本地累计或未知余时说成实测剩余时间。

## 验证范围

`station_dual_lan`、`station_ups` 验证离线故障及动作顺序；`station_safety_linux` 在私有命名空间验证 Linux 的真实桥/默认路由拒绝，在空 chroot 通过真实生产采样器与假执行器检查停机请求。`station_direct_process` 实跑已安装脚本与假 systemctl，验证封锁期间管理器无启动/重启动作、经 C++ 恢复后才重新监督。HTTP 只序列化固定枚举、计数、布尔和可空累计秒数，不序列化原始采样/标志或执行器输出。实板断线/跨交换机、设备安全配方、OS 关机、满载放电均另行验收。
