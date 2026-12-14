# P4-2 Linux station runtime

These are opt-in units, not an installer or permission to control field equipment. No unit has an
`[Install]` section. Keep the existing 1.0 stack separate. The two coordinators, independent third
vote and singleton CCU use one **local** Linux AF_UNIX/monotonic domain. They test process loss,
not failure of a shared kernel, power supply or site. Never deploy two independent copies of the
witness or gate for the same station. The CCU still only supports `dryRun` (default) and explicit
`loopbackSim`; there is no physical command adapter. Five-point timings are not HIL acceptance.

## Commissioning, not performed by the templates

1. Run `station-board-preflight.sh --data-dir /data/gateway-2.0` on the target. Each line is JSON;
   failures exit 1. The time check reports local files only; independently verify clock selection,
   hardware event feed, RT scheduling, memlock, power polarity, storage endurance and interlocks.
2. Review each `station-*.service`. Place binaries under `/opt/gateway-2.0/bin`, trusted JSON in
   `/opt/gateway-2.0/etc`, keys separately. Use root ownership, no symlinks, private 0700 leaf
   directories, 0600 regular single-link key files (32–4096 raw bytes; P2 vault exactly 32).
   Use distinct CCU, witness, local mirror/operator and P2 keys. All root peers sharing a key are
   one trust domain. Do not put key material in JSON, argv, environment or logs.
3. Pre-create the data and state directories named in each unit. Provision one **empty 0600 file**
   per `termLedger` / `epochLedger` on local ext4 exactly once; never truncate or recreate on
   restart. Store these and the CCU anchor outside their corresponding rollback domains. The
   templates expect `/var/lib/gateway-2.0/{anchor,witness,bridge,telemetry-INSTANCE}` and
   `/data/gateway-2.0/{ledger,ups,telemetry-INSTANCE,history-INSTANCE,ferry-INSTANCE}`. A skipped
   or regressed epoch, incomplete queue, elapsed clock rollback or storage failure requires
   operator investigation, not resetting counters. The existing `StationTimeWitness` uses its
   own fixed `/var/lib/gateway-station/time-witness-epoch` and `/run/gateway-time-hardware-events`.
4. All new processes accept `--config /absolute/file.json --validate` (UPS fixtures also require
   `--dry-run-poweroff`). This checks configuration, not live service readiness. Runtime directories
   must already exist for validation. Check units in order: UPS, witness, gate, coordinators;
   separately start the bridge before consumers. Review logs and snapshots before any test.
   There is no automatic recovery from a retained UPS latch or automatic retry of uncertain intents.
   On rollback stop only the explicitly started 2.0 units; retain all counters, locks, spools and
   ledger/anchor pairs. Do not remove a safety fence to make a unit start.

## Configuration contracts

Exact field names below; see `tools/station_multiprocess_e2e_test.cpp` for working JSON builders.

* `witness.json`: `stationId`, `nodeA`, `nodeB`, `socketPath` (`/run/gz-witness/ipc`),
  `hmacKeyFile`, `termLedger`, `leaseMs` (200–10000). IDs `operator` and `ccu` are reserved.
  `StationHaClient` uses the P4-1 challenge/HMAC protocol. `query` uses term zero, `claim` the
  observed predecessor, `renew`/`release` the owner's live term. A restart invalidates the prior
  owner; a new grant requires a strictly greater fsynced term.
* `ccu.json`: P4-1 schema with `/run/gz-ccu/ipc` and both peers. For this stack include
  `haWitness:{socketPath,hmacKeyFile}` and `upsGuard:{dataDir,runDir}` matching their services.
  `provisionEmpty:true` is a one-time action on empty private ledger/anchor directories only;
  remove it afterwards. The CCU independently confirms the vote and, when configured, both UPS
  permit copies, boot, live file lock and expiry. Missing evidence denies admission.
* `coord-INSTANCE.json`: `stationId`, `node`, `other`, `socketPath` (`/run/gz-coord-INSTANCE/ipc`),
  `peerSocket`, `statusPath` (same private directory as the local socket, distinct filename),
  `localKeyFile`, `witnessSocket`, `witnessKeyFile`, `ccuSocket`, `ccuKeyFile`, `fifoPriority`
  (0 disables; 1–99 subject to unit limits), `requireRealtime` (true requires mlockall and FIFO).
  The follower pulls authenticated full intent/transaction/outcome snapshots; the gate ledger, not
  the mirror, arbitrates uncertain attempts. Never treat a cached `Leader` snapshot as a lease.
  `elapsedMs` starts at observed mirror loss or election, null denotes an unobserved milestone.
  A local `StationCcuIpcClient` with peer `operator` may call `intent` with `{term,intent}` (term
  as decimal string; P4-1 intent with `sessionId`, `resource`, decimal string `target`, `qualifier`,
  `deadlineMonoMs`). Never reissue after a timeout. Query the CCU and investigate its ledger.
* `ups.json`: `mains` and `low` each `{path,activeLow}`, `intervalMs`, `debounceSamples`, `lowHoldMs`,
  `dataDir` (`/data/gateway-2.0/ups`), `runDir` (`/run/gateway-station`), `offline` (false for sysfs
  `/sys/class/gpio/gpioN/value`; true requires isolated test files, a different run directory and dry
  mode). Do not run alongside another P0 safety owner. The template suppresses **only OS poweroff**:
  real GPIO mode still stops the 2.0 writers, drains collectors, syncs storage and stops applications.
  Offline tests have no system manager actions. The monitor never grants site revalidation.
  `ups-health.json` is observational; `--check-health --config ...` verifies the live dual-media
  permit. The optional `/opt/gateway-2.0/etc/watchdog-ups.enabled` marker adds a veto to the
  supplied watchdog; it never overrides existing admission. No marker or watchdog is installed.
* `bridge.json`: `intervalMs` and `channels` array. Each channel: `node`, `device`, `ring`
  (`/gz_sas_` prefix), `capacity`, `epochLedger`, `mappingEpoch`, `clockEpoch`, `inputs` array of
  `{segment,points:[{index,code,maxAgeMs}]}`. MPST stores numeric indices, not semantic bindings;
  commission the whitelist against the exact point table. The regular MPST accessor locks a writable
  shared mutex, so the bridge instead uses the existing native v11 layout with O_RDONLY, pread,
  idle glibc mutex checks and repeated reads. A busy or changed source can produce bad samples.
  SAS1 quality reasons: 1 valid value, 2 bad source, 3 stale, 4 expired, 5 invalid time, 6 unavailable,
  7 missing, 8 non-finite, 9 local age exceeded. No invented source clock trust or authority. This
  read-only observation cannot by itself authorize AGC/IEC supply. `--once` allows 2 s for draining.
* Both P2 configs contain `feed:{node,device,ring,directory,sourceId,mappingEpoch,observer,points}`;
  `points` is an array of `{code,id}` with numeric P2 IDs. The ext4 spool directory is private to
  one daemon. Keep one normal SAS1 reader (`observer:false`); an optional read-only secondary
  (`observer:true`, capacity >1) can follow the same ring without releasing slots. The tap reports
  gaps on overrun. For independent backpressure use separate channels. Missing non-finite values
  are reported and never converted to zero. `--once` consumes one available group and flushes.
* `telemetry-INSTANCE.json`: `feed`, numeric `stationId`, `epochLedger`, `hmacKeyFile`, integer
  `scale`, `replayMs` (100–60000), `output` either `{mode:"B",directory}` or `{mode:"A",address,port}`.
  Mode A sends only to the approved numeric IPv4 destination. Key ID equals the boot epoch; provision
  matching receiver grants before use. Retain the vault key through the replay window. Mode B
  publishes immutable content-addressed batches then manifests. Its optional positive integer
  `output` fields are `maxBytes` (default 8388608, range 1024–536870912), `maxFiles` (default 512,
  range 2–100000) and `minFreeBytes` (default 16777216, maximum 9007199254740991). Use a dedicated
  flat directory per instance; no other writers. All regular files including temporary files and
  manifests count separately from the sender ring. Before staging, reserve the missing files and
  their full lengths (atomic rename, no copy), plus twice their rounded allocation against mount
  availability above the free-space floor. Complete identical pairs need no writes. On insufficient
  budget or failed checks the daemon warns and refuses new files; it retries on subsequent cycles
  within the replay window. Only downstream collection may remove old pairs after acceptance;
  capacity is rechecked automatically. No automatic eviction, reverse channel or remote ACK.
* `history-INSTANCE.json`: `feed`, `queueId`, `quotaMiB` (telemetry lane), `minFreeMiB`. The P2-2
  Collector persists the bounded SQLite queue; it is not a production backend. Event lanes keep
  their own reserved quotas. Only a separate authorized HistorySink returning the exact committed
  watermark may advance replay; no fake destination or acknowledgement is provided here.

### Batching on eMMC

These optional integer fields are top-level siblings of `feed`.

| Daemon | Field | Inclusive range | Default |
| --- | --- | --- | --- |
| StationHistoryDaemon | `flushIntervalMs` | 100–10000 | 100 (`QueueConfig.delayMs`) |
| StationHistoryDaemon | `maxBatchSamples` | 1–2048 | 1000 (`QueueConfig.batchSize`) |
| StationTelemetryDaemon | `flushIntervalMs` | 0–10000 | 0 (one feed poll) |
| StationTelemetryDaemon | `maxBatchPoints` | 1–512 | 64 |

For production eMMC, start with **1000–5000 ms** if the latency and power-loss budget permits.
Size batches for the aggregate sample rate and the ferry's byte budget. The first pending point
starts the timer. Reaching the size limit, finishing `--once` or orderly SIGTERM/SIGINT flushes
accepted samples immediately. Local admission pressure pauses SAS1 reads and keeps the current batch.
A planned stop makes up to six flush attempts 100 ms apart and exits with an error if persistence
still fails. Data held in RAM cannot survive exit. Stop producers before draining
readers. History alone accepts an explicit `stream` of `alarm` or `soe` on a commissioned event
point in `feed.points`. Each such event forces collection across lanes. Ordinary points omit
`stream`. Never derive SOEs from changes in polled values.

Telemetry keeps input order, including repeated codes. Nonzero intervals coalesce the sender tick
with persistence when due. The actual schedule time determines the next tick. The local ring
retains unconfirmed frames within the replay window. With Mode B, omitting `maxBatchPoints` caps
each batch to fit its frame and manifest within `output.maxBytes` (34 points at 1024 bytes).
Both startup and `--validate` reject an explicit batch size above that capacity.
Mode B still enforces file and space quotas, prioritizes unsent current-epoch frames and backs off
after refusal. Budget for both the in-memory delay and the replay window when rotating keys.
