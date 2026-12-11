# P0-1：站级离线准入（K2.0-1）

本切片不定义新 `runtimeMode`，不迁移 MPST。缺失 `nodeProfile` 键或显式 `all-in-one` 的节点 继续使用原生产策略与原事务锁。以下说明只适用于 `ccu`、`coord`、`station-scada`；它不是设备部署指令。

## 信任边界与包

- 站内独立审批方在包外提供 SHA-256 信任钉，包含 `sha256`（清单原始字节）、`stationId`、`nodeId`、`nodeProfile`。不能拿包自己给出的校验和当审批。此实现采用受保护的带外摘要，不声称支持公钥在线签发或证书吊销。目标上的信任文件固定为 `/etc/gateway-station/approval.json`，根目录到文件均须由 root 持有且不允许组/其他用户改写。操作系统、门禁程序及其加载链需由原有离线可信启动/供应流程保护。
- `config/station-manifest.json` 绑定 `nodeProfile`、`policy`（各 app 的 `nodeDeployment` 必须完全相同）、`packageProfile: project`、绝对过期秒 `expiresAt`、整棵 `config/runtime` 的相对路径到文件摘要表 `runtimeSha256`、`bin/` 和 `units/` 的 `artifacts`、单位到二者的绑定 `unitArtifacts`、获批变更 `transitions`。`config/runtime/device_identity.json` 的 `machineCode` 必须等于节点 ID。具体字段实例见 `tools/station_role_policy_test.py` 中的 `Fixture`（**仅测试用**）。
- 构建时调用 `build-factory-package.sh --profile project --station-root DIR --station-trust PIN --out ARCHIVE`。仅输出准入库存中的文件，不附 1.0 安装器。`station_policy.py` 的 `ROLES` / `SCOPES` 是站级单位、配置范围的上界：先满足必需组，再从可选组中取已签具体实例；多余单位使整个包或启动操作失败。每个实例有独立 `.service`，模板本身不得可启动，禁止额外 drop-in、环境注入或任意启动指令。机上通常需将未准入的同系列旧单位/模板掩蔽并停掉。
- `station-mirror`、站级历史/投影等是设计职责，不代表本切片已交付其实现。缺少所需真实工件时，不能用测试占位程序构造可投运的包。

## 启动和生命周期

启动链、每个具体 unit 的 `ExecStartPre`、看门狗恢复和 SystemMonitor 本身分别检查。`coord` 的控制 app 只准 `agc_avc` 影子模式，监视 app 是 `gateway`。站级不开放 v1，不创建监测 MQTT 发布器。v2 仅使用明确的维护地址/CIDR 和 9444。离线材料必须已就位；不提供自动生成凭据或放宽监听的降级路径。

`runtime-upgrade-guard.py station-enroll HOME` 仅供本地离线供应流程显式调用，不由 HTTP、启动器或看门狗自动执行。冷启动前仍须通过既有冷守卫。机上见证为 `/var/lib/gateway-station/witness.sqlite`，必须在不随运行镜像恢复的独立挂载上；设备身份、角色、代水位和已消费票据不随配置回退。原停机标记、旧版激活/生产事务不能与站级日志混用。发现混装、漂移或见证缺失须隔离和人工复核，不能删除账本重新解锁。独立挂载检查不替代物理层防回滚。

节点以 `starting` 启动；健康只读不等同于已获写权。本地 `station-lifecycle HOME STATE UNTIL` 管理动态状态，`UNTIL` 为维护窗结束的 Unix 秒；写窗最长一小时。`ready` 须核对单位健康。正数写窗还需独立本地隔离权威产生的 `/run/gateway-station/maintenance-isolation.json`：包含本次 `boot`、`nodeId`、`manifestSha256`、`physicalWritesIsolated: true`、`expiresAt` 和唯一的 `windowId`。这不是远程开写开关，本仓库不生成现场隔离证明。状态变化、重启或换窗均不能复用旧预演。

## 可执行的最小事务

- 允许的 POST 仅认证，以及在 `ready` 维护窗中的 `config/apply`。其请求要有会话和绑定本节点、具体配置路径的 L3 一次性票。`dryRun: true` + `scope`、`objectId`、`transitionId` 仅检查清单预批的这一对前/后像；客户端不能提交任意文件、路径或 JSON 补丁。实际提交另发 `dryRun: false`、同一组字段、`permit`、`reason`。二者均复核当前清单、水位和隔离证明。
- 只改变 `config/runtime/station/<scope>/<objectId>.json` 内明确类型的项目字段，校验逻辑见 `station_journal.py:FIELDS`。例如 `control-group-limit` 的操作限额只能收紧；不允许替换联锁图、改信任根或身份、激活新执行目标。此切片未交付这些字段的 P1/P2 现场消费者。状态查询只返回本会话事务号与结果。
- 在既有 production flock 下先持久记录 `prepared` 并消费票与前进代，原子替换对象，检查整树摘要及健康，再提交新基线。中断状态阻止新启动/写入。失败自动恢复只能使用原对象/原事务的已签精确摘要、且**更高**回退代；中断需本地 `station-recover HOME`。不能证明对象时保留隔离。没有无副作用的独立恢复预演，因此 HTTP `config/restore` 始终拒绝裸执行。旧节点 journal-owned HTTP 409 不因这条通道而改变。

## 应用入口、恢复与留痕

- 显式空值、未知值和非字符串都不是兼容声明。进程从固定安装根核查站级归属，核验正在执行的映像、实际 CLI、app 的原始字节、设备实例路径与已批准 unit；不能只凭传入 app 或 `argv[0]` 取得权限。站级守卫使用固定解释器、`-I -B` 和最小环境。
- 站级上不得启用旧 `gateway-ota-recover.service`。即使有旧 SCADA 中断标志，恢复脚本也先判归属；不能正面证明是 legacy 时不做任何恢复。已安装而未掩蔽的旧单元会阻断准入，系统不会替操作员静默停服或清理它们。
- 启动准入、配置预演、提交与恢复争用同一个 production flock；冲突立即拒绝。健康确认核对已准入 unit 及 watchdog 当前健康信号。见证在 `prepared` 原子记录 `tx_approval`（脱敏理由、批准代、目标摘要、票 ID），在 `tx_event` 记录健康、自动回退或恢复闭锁的原因。不保存 bearer 或完整票据。旧见证在首次新事务时追加表，不清除水位或补造历史理由。

- 启动交接不跨 `systemctl` 持有 production 排他锁。启动器保存本次启动 ID 与批准代，启用前在共享安装目录锁内复核；进程持同一共享锁到资源初始化完成。`ExecStartPre` 为实例登记有期限的代际交接；旧交接、未决事务或竞争均拒绝。事务变更和离线站级登记使用该目录的排他锁。安装根必须在运行期间保持同一 inode。
- CCU 现场驱动的进程准入只签发本次启动与批准代的快照。驱动在共享目录锁内复核后，先同步打开采集/回写线程将复用的实际端点，再完成初始化并释放锁；创建线程不是首开成功的凭证。快照过期或事务未决时不打开传输、不附加写队列。已激活驱动的正常重连不重新领取启动快照；未声明角色的一体机保持原来的惰性打开。
- watchdog 在检查单元**之前**从见证读取启动 ID、批准代与准入集合；只允许观察完整基线或已发布的精确候选树。健康检查不接受上次启动或上一批准代的状态；候选发布后至多等待 20 秒取得该代的新样本，否则自动回退。观测接口不授权启动或写入。旧离线工具的全部修改入口须在固定根和目标根均能正面证明 legacy；站级恢复只走 station journal。
