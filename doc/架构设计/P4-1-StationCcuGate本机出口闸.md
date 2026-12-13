# P4-1 StationCcuGate 本机出口闸

`StationCcuGate --config /etc/gateway-station/ccu.json [--validate] [--once]` 仅在 Linux 构建。不注册开机服务，不改变 AGC/AVC、IEC104、MMS 的默认权限。`--validate` 只做配置、路径、锁、密钥及锚点预检，不投运、不打开 SQLite；完整链和锚的一致性仅由实际启动时的 P1-0 账本验证。`--once` 处理一条已认证请求后关闭。SIGINT/SIGTERM 停止接单并撤权，崩溃后仍按原账本恢复，拒绝自动修复任何水位差异。

## 配置与投运

```json
{
  "stationId": "S1",
  "ledgerDir": "/var/lib/gateway-station/ledger",
  "anchorDir": "/mnt/independent-witness/ccu",
  "socketPath": "/run/station-ccu/gate.sock",
  "hmacKeyFile": "/etc/gateway-station/ccu.hmac",
  "allowedUids": [0],
  "allowedPeers": [{"peerId":"coordA","uid":0,"gid":0}],
  "conflictGraph": {
    "mappingEpoch": 1,
    "resources": [{"physicalDeviceId":"pcs1","controlDimension":"ActivePower"}],
    "couplings": []
  },
  "adapterMode": "dryRun"
}
```

- 首次明确投运才在配置顶层额外指定布尔 `provisionEmpty: true`，要求账本、锚目录均为空；完成后移除此项再重启。常规启动缺任一侧即拒绝。三个目录须预建、专用、运行用户所有、0700；账本与锚必须在本地 ext4/XFS/Btrfs，部署者须保证锚在独立回滚域。同盘不同目录仅适合离线验证，无法抵抗两者一起回滚。残留 `ccu.watermark.new` 表示屏障可疑，不得清除后盲启。
- 使用绝对路径。配置文件须属服务用户且不允许组或其他人写入；共享密钥为带外分发的 32–4096 个原始随机字节，root 部署时两端均以 root 读取 root:0600 单链接普通文件，无换行处理。轮换须停服。套接字 0600；除了文件系统权限，`SO_PEERCRED` 的 uid、gid 必须匹配 `allowedPeers` 中对应身份，uid 还必须在 `allowedUids` 中。共用系统身份和密钥的进程属于同一信任域，不能隔离相互冒名的恶意同权进程。
- `couplings` 每项为两个已列资源的数组；维度可为 `ActivePower`、`ReactivePower`、`Breaker`、`Mode`、`ProtectionDomain`。图按规范 JSON 取 SHA-256，改变映射须提高 `mappingEpoch`。未列资源不批准。
- 仅 `dryRun`（缺省）和显式 `loopbackSim`。前者实际走选择、耐久登记、一次适配器交付及可归因的未发证明，后者仅在离线台架模拟执行和稳定证明。均无物理驱动，使用宿主内部的模拟租约、时钟许可和安全状态，不接受远端提供的放行标志。它们不是站方真实许可、隔离证明或现场放行依据。进程重启丢失模拟证据后保持未决锁，禁止猜测终态。

## 本机协议 v1

`StationCcuIpcClient(socketPath, peerId, hmacKeyFile, timeoutMs).call(operation, payloadJson)` 返回 `ok/error/payload`。一次连接一次请求，不自动重投；超时不能当作未交付。非阻塞 poll，服务端最多 64 个并发连接，挑战和完整请求合计 1500 ms，响应另限 1500 ms，客户端默认整次 2000 ms。不可从实时线程调用。

每帧为 4 字节大端长度及 1–65536 字节正文。先由服务端发送一次性 32 字节随机挑战。请求及响应均为规范 JSON `{body,tag}`；body 有 `peerId`、`operation`、`nonce`（正十进制字符串）、`timestampMs`（Unix 毫秒，允许偏差 5 秒）、`payload`（对象）。tag 是 HMAC-SHA256 小写十六进制，输入为 P1-0 `pack` 长度编码的四段：`StationCcuGate-v1`、`request` 或 `response`、原始挑战、规范 body。每次启动按身份严格递增接受 nonce；跨重启/连接靠新挑战阻断旧帧，响应与请求身份、nonce、操作必须相同。一个身份应串行调用，乱序时低值拒绝。响应 payload 固定为 `{ok,error,result}`。

- `health {}` 返回站点、模式、健康、开闭状态、任期与序号。存储不可信时拒绝启动或闭锁。
- `open {term}` 取严格更高任期，宿主绑定请求身份、同代租约和 30 秒本地期限，返回 `leaseUntilMonoMs`。`close {term}` 仅当前所有者可撤权。
- `select {term,ttlMs,intent}` 返回 `selectId`，选择窗 1–10000 ms。`intent` 为 `{sessionId,resource,target,qualifier,deadlineMonoMs}`。resource 同图，target 是有限十进制数字字符串，期限为同机 CLOCK_MONOTONIC 毫秒且不超过租约。`submit {term,selectId,intent}` 绑定相同意图，只支持单步，返回 `txId`；门拒绝重复交付。
- `query {txId}` 读状态、尝试号、设备序列和本进程留存的证明引用。`reconcile {txId,attemptNo,deviceCommandSeq,proof}` 使用查询到的 `receipt`；模拟执行后再查询 `stable`，通过 `finish {txId,proof}` 结清。任期、事务号、选择号、尝试号和设备序列均为十进制字符串。没有强制结清、重置高水位或跳过许可的操作。

用 `ctest -R '^station_ccu_(ipc|egress_gate)$'` 离线验收；`GATEWAY_MIGRATION_TEST_BACKUP_DIR` 指向本地可信持久文件系统测试根目录。测试以 fork/exec 运行真实守护进程，不接现场。
