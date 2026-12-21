# 旧式节点启用 HAL 升级前的核对项

只适用于双开构建、运行环境 EDGE_GATEWAY_HAL=1、已独立审批的单机旧式节点。普通 1.0 装机不安装这些附加配置。生产配置、密钥、装机证据和审批需由受信渠道预置。业务升级包不能自行开通这些条件。

## 受信入口

- 将同一版本的 HalOtaOwner、ota-hal-install.py、ota-apply.sh、ota-rollback.sh、ota-health-result.py 和 runtime-upgrade-guard.py 放入 /opt/modbus-gateway/bin。逐项核对独立审批中的 ownerSha256、installerSha256、applySha256、rollbackSha256、healthSha256、guardSha256 及 publicKeySha256。目录及文件须归 root 所有，组和其他用户不可写，助手不得使用软链或硬链接。
- 预置对应版本的 gateway-services、gateway-health-watchdog 脚本与单元及 gateway-ota-recover.service。用 python3 -IB runtime-upgrade-guard.py hal-list-fences 列出每个业务模板的附加配置路径。由装机工具逐项放置原样的 hal-business-unit.conf，命名为 90-hal.conf，权限 0644。执行 systemd 管理器重载，在 hal-fences 检查通过后再检查每个受管实例的有效 ExecCondition。安装者还会核对本次批准的重启单元已加载这一条件。
- 只给启用 HAL 的 modbus-rtu、dlt645-driver、iec-driver、dio-driver、can-driver 五个模板在各自的 `@.service.d` 目录中另放 `hal-driver-restart.conf`，命名为 `91-hal-driver-restart.conf`。它让 systemd 遇到配置错误码 78 时停止自动重试，保留其他错误的原重启策略。核对每个实例的 RestartPreventExitStatus 包含 78，修复绑定后再由运维启动。默认装机不安装这个附加文件，也不改动 90-hal.conf。
- 启用 HAL 后，业务看门狗在清除失败状态前检查这五类实例的主进程退出信息。只有正常退出（1 或 exited，状态为 0 到 255 且非 78）或信号终止（2、3、killed 或 dumped，状态为正整数）才允许恢复。正常退出 78、0/0、4/5/6、查询失败或其他无法核实的组合均保留告警，跳过该实例和会重启整批的启动器，其余故障实例仍逐个恢复。修复后由运维显式启动对应实例。锁被占用或套接字暂时不可用时，驱动返回 1，资源恢复后可重试。
- 事先建好 /opt/modbus-gateway/ota 下的 downloads、staging、backup 及目标配置的父目录。装机证据目录为 /etc/edge-gateway-hal，发布台账为 /var/lib/edge-gateway-hal。开机时由独立见证方准备 /run/gateway-station 和有效时间凭据。保留原始审批、安装记录和备份。已有任务缺少执行租约、完整启动依据或新摘要时，先离线核账。
- 系统需支持 O_TMPFILE、memfd 封印、pidfd_open、进程环境读取、inotify 及 /run/systemd/units。业务就绪见证方须在单元实际就绪后生成本次任务的 ready-单元名 文件，内容与冻结的设备、代次、旧 InvocationID 和实际新 InvocationID 对应。进程退出或就绪撤销要及时移除见证。健康检查只读这些业务见证，不能靠单元处于 active 来合成。直维入口需要可用的 systemd-run 以启动独立验收者。

## 中断处置

hal-upgrade.guard 常驻，禁止旧回退。hal-pending 仅标记当前受限事务。存在未决状态时，业务编排、看门狗及没有本次短期重启授权的单元均不能自行启动。不要手动删除这些标志。已经留下完整健康证明的事务可由核账者补齐版本指针和完成记录。没有完整证明时，先停业务并保全现场，再由独立审批人决定是否允许离线恢复。

gateway-ota-recover.service 遇到未决标记或常驻保护时走受信核账入口。人工核账使用同一命令。

```sh
EDGE_GATEWAY_HAL=1 /opt/modbus-gateway/bin/HalOtaOwner settle
```

此入口只核对当前任务，不下载、安装、重启或重新签发见证。有在途写入、只有 healthy 暂存文件、缺 accepted 回执或证据冲突时不能解除限制。健康见证时点是暂存文件的原子链接，链接前后使用同一组退出和撤销监听，回执绑定原任务、发布序号和暂存文件摘要。晋升指针并同步两份兼容版本标记后，先记 promoted，再持久解除本次限制，最后写 completed 和终态。若断电前已写终态但仍有本次限制，也由同一入口复核并解除。核对返回值、confirmed.conf、两份兼容标记、终态和未决标记，失败时保留现场。旧无模式 V2 记录仅在运行开关未设或显式为 0 时按原身份核账，严禁重新执行。

离线恢复审批文件为 /etc/edge-gateway-hal/restore-任务号.conf。按以下顺序每行一个字段，最后一行也要换行。前两行来自当前 hal-pending。approval 取原始审批文件的 SHA-256，plan 取原事务 plan-事务号 文件的 SHA-256。审批人须逐项核对设备、板型、接线、安装模式、代次、备份内容和现存文件，不得由故障节点自动签发。

```text
transaction=事务号
frozen=冻结记录摘要
approval=原审批摘要
plan=恢复清单摘要
mode=all-in-one
generation=原代次
restore=yes
```

由授权维护人员在本机执行 EDGE_GATEWAY_HAL=1 python3 -IB /opt/modbus-gateway/bin/ota-hal-install.py recover 任务号 原执行令牌。恢复过程不会重启服务。只接受当前文件等于原版或批准的新版本，先核对全部备份再恢复并回读。审批、实物、锁或摘要不一致时继续受限。恢复后核对 restored-事务号、原版本指针和 failed 终态，再按站点流程决定是否启动业务。
