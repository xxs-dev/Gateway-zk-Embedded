#pragma once

#include <cstdint>
#include <array>
#include <string>
#include <unordered_map>
#include <vector>

#include "edge_gateway/compat.hpp"

namespace edge_gateway {

struct CachePolicy {
    bool storeLatest = true;
    bool storeHistory = true;
    std::size_t historySize = 100;
    std::int64_t ttlMs = 600000;
    bool ttlExplicit = false;
};

struct CanSignalSpec {
    std::string frameId;
    bool extended = false;
    int dlc = 8;
    // Signal position, see doc/协议与驱动/CAN接口接入设计.md: little = Intel (LSB at byteOffset, bitOffset
    // counted from the byte's LSB); big = Motorola (MSB at byteOffset, bitOffset counted from the byte's MSB).
    int byteOffset = 0;
    int bitOffset = 0;
    int bitLength = 0;
    std::string bitOrder = "lsb0";  // only "lsb0" is accepted (rejected otherwise at load time)
    std::string endian = "little";  // "little" or "big"
    int receiveTimeoutMs = 5000;
    bool receiveTimeoutExplicit = false;
    bool remoteRequest = false;
    // Read: raw (unscaled, unsigned) bit patterns that mean "not available", e.g. 0xFFFF in J1939.
    std::vector<std::uint64_t> invalidRawValues;
    // Write: initial content of the frame's payload mirror (hex, dlc bytes); empty = all zero.
    std::string payloadTemplate;
    // Write: send this frame as CAN FD (needs protocol.can.fdEnabled); default classic CAN.
    bool fd = false;
    // Write: one-shot command bit (start/reset/clear fault). The commanded value goes out in one
    // frame only; the frame mirror then holds pulseIdleValue, so later frames never repeat it.
    bool pulse = false;
    double pulseIdleValue = 0.0;
    // Write: payloadTemplate is a safe state of the device, so the frame may start from it when no
    // trusted requested state exists. Default false: such a frame only accepts a write of all its
    // non-pulse signals together until a requested state is recorded. Same on every signal of a frame.
    bool templateSafe = false;
};

struct IecPointSpec {
    int ioa = -1;
    int typeId = 0;
    int cause = 0;
    int commonAddress = 0;
    int functionType = -1;
    int informationNumber = -1;
    // Element inside a multi-element object: IEC 103 ASDU 3/9 measurand position,
    // IEC 101/104 type 20 status bit. 0 for single-element objects.
    int elementIndex = 0;
    std::string valueKind;
    bool selectBeforeExecute = false;
    bool waitActivationTermination = false;
    int qualifier = 0;
    int timeoutMs = 3000;
};

struct Dlt645WriteSpec {
    std::string di;
    std::string dataType;
    int byteCount = 0;
    int unit = 2;
    std::string fixedDataHex;
    // Read-back confirmation (requires write.verifyAfterWrite && write.verifyByRead), exactly one of:
    //  - verifyPointCode: a readable DL/T 645 point of the same meter, read from the meter;
    //  - verifyIndex: a point of another device on this gateway (e.g. a DIO auxiliary contact),
    //    read from the shared point store; only values collected after the command count.
    // verifyValue: the value it must show once the command took effect (unset: the written value;
    // required for verifyIndex and for trip/close). Polled for verifyTimeoutMs after 94H.
    std::string verifyPointCode;
    std::uint32_t verifyIndex = 0;
    Optional<double> verifyValue;
    int verifyTimeoutMs = 3000;
    // dlt645_remote_control (DL/T 645-2007 C=1CH, no DI): trip, close_permit, close, alarm,
    // alarm_release, keep_power, keep_power_release; the command stays valid for validitySeconds.
    std::string controlType;
    int validitySeconds = 300;
};

struct ReadSpec {
    bool enable = false;
    int function = 3;
    int length = 1;
    std::string dataType;
    double scale = 1.0;
    double offset = 0.0;
    std::string byteOrder = "AB";
    bool signedFlag = false;
    std::string unit;
    // Device-defined unavailable markers, checked before scaling or word assembly.
    std::vector<std::uint16_t> invalidRawWords;
    int intervalMs = 500;
    bool intervalExplicit = false;
    int bit = -1;
    int gpio = -1;
    bool activeHigh = true;
    int debounceMs = 0;
    std::string dlt645Di;
    int dlt645ByteCount = 0;
    // Byte offset of this value inside the DI's data (block reads such as 0201FF00).
    int dlt645Offset = 0;
    CanSignalSpec can;
    IecPointSpec iec;
    CachePolicy cachePolicy;
};

struct WriteSpec {
    bool enable = false;
    int address = -1;
    int function = 6;
    int length = 1;
    std::string dataType;
    double scale = 1.0;
    double offset = 0.0;
    std::string byteOrder = "AB";
    Optional<double> minValue;
    Optional<double> maxValue;
    Optional<double> startupValue;
    double step = 0.0;
    std::vector<double> allowedValues;
    bool verifyAfterWrite = false;
    int verifyDelayMs = 200;
    bool verifyByRead = true;
    // local_dio DO: action confirmed by a feedback DI (auxiliary contact) at gateway index
    // verifyIndex within verifyTimeoutMs. verifyValue: feedback value while the output state is 1
    // (unset: 1, a normally-open contact; 0: normally closed); output 0 expects the opposite.
    std::uint32_t verifyIndex = 0;
    Optional<double> verifyValue;
    int verifyTimeoutMs = 3000;
    // Continuous "output state vs contact feedback" supervision of a DO with verifyIndex: after a
    // change of the output (grace: verifyTimeoutMs) a mismatch lasting feedbackAlarmDelayMs raises
    // the alarm, agreement lasting feedbackRecoveryMs clears it. feedbackAlarmIndex: optional
    // local_dio point (read.dataType "feedback_alarm") carrying the alarm state 0/1.
    int feedbackAlarmDelayMs = 2000;
    int feedbackRecoveryMs = 2000;
    std::uint32_t feedbackAlarmIndex = 0;
    Dlt645WriteSpec dlt645;
    CanSignalSpec can;
    IecPointSpec iec;
};

struct AlarmRuleConfig {
    std::string type;
    double threshold = 0.0;
    bool reportRecovery = true;
    std::string persistValue;
};

struct ModbusNorthboundMappingConfig {
    bool enabled = false;
    int unitId = 1;
    std::string area = "holding_register";
    int readFunction = 3;
    int address = -1;
    int length = 0;
    std::string dataType;
    double scale = 1.0;
    double offset = 0.0;
    std::string byteOrder = "AB";
    bool writeEnabled = false;
    int writeFunction = 6;
    // What a read returns for a value that is missing, bad quality, stale or not encodable in
    // dataType: "sentinel" (default; the sentinel raw value, or the dataType's "not available"
    // marker) or "hold" (the last valid value served since start, sentinel before that).
    std::string onInvalid = "sentinel";
    Optional<double> sentinel;
};

struct ValueNormalizeMapping {
    std::string rawValue;
    std::string rawLabel;
    double standardValue = 0.0;
    std::string standardLabel;
};

struct ValueNormalizeFaultRule {
    std::string sourcePointCode;
    std::string triggerValue;
    double standardValue = 0.0;
    std::string standardLabel;
};

struct ValueNormalizeConfig {
    bool enabled = false;
    std::string type = "enum";
    std::uint32_t targetIndex = 0;
    std::string targetPointCode;
    std::string targetSemanticRole;
    std::string targetName;
    double unknownValue = 255.0;
    std::string unknownLabel = "unknown";
    std::vector<ValueNormalizeMapping> mappings;
    std::vector<ValueNormalizeFaultRule> faultRules;
};

struct PointDefinition {
    std::uint32_t index = 0;
    std::string pointCode;
    std::string name;
    std::string desc;
    std::string category;
    int address = 0;
    bool enabled = true;
    bool isStore = false;
    bool fullUpload = false;
    bool reportOnChange = false;
    bool persistOnChange = false;
    int persistIntervalSec = 60;
    int collectPriority = 0;
    Optional<double> initialValue;
    bool retain = false;
    std::vector<std::string> tags;
    ReadSpec read;
    WriteSpec write;
    ModbusNorthboundMappingConfig northbound;
    std::vector<AlarmRuleConfig> alarms;
    std::unordered_map<std::string, std::string> valueMap;
    ValueNormalizeConfig normalize;
};

struct StartupWriteConfig {
    std::string pointCode;
    std::string meterCode;
    double value = 0.0;
    bool enabled = true;
    int delayMs = 0;
    int repeat = 1;
    int repeatIntervalMs = 100;
    std::string reason;
};

// Which ingress committed a latest value. Only the AGC/AVC command-mailbox ingresses set a mailbox
// origin (PointStoreRouter::submitCommandMailbox); every other writer stores Ordinary. Kept in the
// shared-memory latest slot (reserved byte 0); the mailbox consumer accepts only the origins its
// server-side policy authorizes. Never derived from a payload field.
enum class LatestValueOrigin : std::uint8_t {
    Ordinary = 0,
    PlatformDispatch = 1,        // platform MQTT command topic (mqtt-driver)
    MaintenanceShadowTest = 2    // authenticated direct-maintenance batch control, shadow mode only
};

struct PointValue {
    std::uint32_t index = 0;
    std::string machineCode;
    std::string meterCode;
    std::string pointCode;
    std::string pointName;
    std::string category;
    std::string unit;
    double value = 0.0;
    std::string text;
    std::string rawHex;
    int quality = 1;
    std::string qualityMsg = "ok";
    std::int64_t ts = 0;
    std::int64_t expireAt = 0;
    bool stale = false;
    int function = 3;
    int address = 0;
    int length = 1;
    bool isStore = false;
    bool persistOnChange = false;
    int persistIntervalSec = 60;
    LatestValueOrigin origin = LatestValueOrigin::Ordinary;
};

struct StoredPointValue {
    std::uint32_t index = 0;
    std::string machineCode;
    std::string meterCode;
    std::string pointCode;
    double value = 0.0;
    int quality = 1;
    std::int64_t ts = 0;
    std::int64_t expireAt = 0;
    bool stale = false;
    LatestValueOrigin origin = LatestValueOrigin::Ordinary;
    // Preserve the producer flag separately: stale is the existing TTL-derived view.
    bool sourceStale = false;
};

struct PointLeaseStatus {
    std::uint32_t index = 0;
    std::size_t ownerCount = 0;
    bool hasActiveOwner = false;
    std::int64_t lastClaimTs = 0;
};

struct AlarmEvent {
    std::string eventId;
    std::uint32_t index = 0;
    std::string machineCode;
    std::string meterCode;
    std::string pointCode;
    std::string alarmType;
    bool active = false;
    double threshold = 0.0;
    double value = 0.0;
    int quality = 1;
    std::int64_t ts = 0;
    bool stale = false;
    std::string persistValue;
};

struct PersistentPointSample {
    std::uint32_t index = 0;
    double value = 0.0;
    std::int64_t ts = 0;
    std::uint64_t sequence = 0;
};

struct PointUpdateRecord {
    std::uint64_t sequence = 0;
    std::uint32_t index = 0;
    double value = 0.0;
    int quality = 1;
    std::int64_t ts = 0;
    std::int64_t expireAt = 0;
};

struct ClusterWriteAuthorization {
    std::uint32_t version = 1;
    std::uint32_t flags = 0;
    std::array<std::uint8_t, 16> kernelBootId{};
    std::array<std::uint8_t, 16> authorityEpoch{};
    std::int64_t notAfterMonotonicMs = 0;
    std::uint64_t dispatchSequence = 0;
    std::string authorityStoreName;
};

struct ClusterAuthoritySnapshot {
    Optional<ClusterWriteAuthorization> authorization;
    bool valid = false;
    int role = 0;
    int dispatchCode = 0;
    bool stationStrategyActive = false;
    std::array<std::uint8_t, 16> strategyKernelBootId{};
    std::int64_t strategyNotAfterMonotonicMs = 0;
    std::array<double, 6> targets{};
    std::vector<std::uint32_t> targetIndexes;
};

struct PendingWriteCommand {
    std::string cmdId;
    std::uint32_t index = 0;
    double value = 0.0;
    std::string source;
    std::int64_t ts = 0;
    std::int64_t acceptedAt = 0;
    bool highPriority = false;
    std::uint32_t controlGeneration = 0;
    bool durableControl = false; // Set by trusted external ingress, never parsed from user JSON.
    Optional<ClusterWriteAuthorization> clusterAuthorization;
    bool platformControl = false; // Trusted ingress flag; persisted in the v11 reserved byte.
    // Producer's CLOCK_MONOTONIC stamp (low 32 bits, ms) set when the command is queued; the age
    // check uses it so a wall-clock step cannot expire or revive a queued command. 0 = unstamped.
    std::uint32_t acceptedMonotonicMs = 0;
};

struct WritebackResultRecord {
    std::string cmdId;
    std::uint32_t index = 0;
    double value = 0.0;
    bool success = false;
    std::string message;
    std::string stage = "writeback";
    std::int64_t requestedAt = 0;
    std::int64_t acceptedAt = 0;
    std::int64_t startedAt = 0;
    std::int64_t completedAt = 0;
    std::int64_t queueDelayMs = 0;
    std::int64_t deviceWriteMs = 0;
    std::int64_t edgeElapsedMs = 0;
    std::int64_t totalElapsedMs = 0;
    bool verifyAttempted = false;
    bool verifyPassed = false;
    bool highPriority = false;
    // The outcome is not determined (success is then false): the device may have executed the write,
    // so it is never retried automatically or under a new cmdId. Set for CommandResult.outcomeUnknown
    // (stage writeback-timeout), CommandResult.feedbackMismatch (stage writeback-mismatch, together with
    // feedbackMismatch below) and a dispatch whose result was never recorded (writeback-unconfirmed).
    bool outcomeUnknown = false;
    // The device accepted the write but its read-back/feedback shows another value.
    bool feedbackMismatch = false;
};

struct MqttCommandRequest {
    std::string cmdId;
    std::string machineCode;
    std::string meterCode;
    std::string pointCode;
    std::uint32_t index = 0;
    double value = 0.0;
    std::string source = "mqtt";
    std::int64_t ts = 0;
    bool highPriority = false;
};

struct MqttCommandReply {
    std::string cmdId;
    std::string machineCode;
    std::string meterCode;
    std::string pointCode;
    std::uint32_t index = 0;
    double value = 0.0;
    bool success = false;
    std::string message;
    std::string stage;
    std::int64_t ts = 0;
    std::int64_t requestedAt = 0;
    std::int64_t acceptedAt = 0;
    std::int64_t writeStartedAt = 0;
    std::int64_t writeCompletedAt = 0;
    std::int64_t queueDelayMs = 0;
    std::int64_t deviceWriteMs = 0;
    std::int64_t edgeElapsedMs = 0;
    std::int64_t totalElapsedMs = 0;
    bool verifyAttempted = false;
    bool verifyPassed = false;
    bool highPriority = false;
    // "succeeded", "failed" or "unknown" (the write may or may not have taken effect; do not
    // retry with a new cmdId). success is true only for "succeeded".
    std::string outcome = "failed";
    // false only for the result-wait timeout reply: a later reply with the same cmdId carries the
    // final result.
    bool isFinal = true;
};

struct OtaRequest {
    std::string jobId;
    std::string machineCode;
    std::string packageType;
    std::string artifactUrl;
    std::string version;
    std::string sha256;
    std::uint64_t size = 0;
    std::string upgradeMode;
    std::int64_t ts = 0;
    // Base64 signature over the canonical descriptor documented in
    // doc/评审/OTA签名说明.md (edge-ota-v1).
    std::string signature;
};

struct OtaReply {
    std::string jobId;
    std::string machineCode;
    bool accepted = false;
    std::string message;
    std::int64_t ts = 0;
};

struct OtaStatus {
    std::string jobId;
    std::string machineCode;
    std::string stage;
    int progress = 0;
    std::uint64_t downloadedBytes = 0;
    std::uint64_t totalBytes = 0;
    std::string message;
    std::int64_t ts = 0;
    std::string occurrenceId;
    std::string appliedVersion;
    std::string appliedSha256;
    std::string productionTransaction;
    std::string productionCandidateSha256;
    std::string productionHealth;
};

enum class MqttIncomingType {
    CommandRequest,
    OtaRequest,
    OtaQueryRequest,
    RealtimeRequest,
    SystemMonitorRequest,
    DiagRequest,
    ConfigPullRequest,
    ConfigApplyRequest,
    ConfigDeleteRequest,
    ConfigRestoreRequest,
    RecordingRequest,
    RecordingAck
};

struct MqttIncomingMessage {
    MqttIncomingType type = MqttIncomingType::CommandRequest;
    std::string topic;
    std::string payload;
    bool retained = false;
};

struct PointBinding {
    std::uint32_t index = 0;
    std::string machineCode;
    std::string meterCode;
    std::string pointCode;
};

// Kernel RS-485 direction control (TIOCSRS485). Only for adapters whose transceiver direction is
// driven by the UART's RTS line; auto-direction transceivers need none of this. Default off: the
// port is then opened without any RS-485 ioctl.
struct SerialRs485Config {
    bool enabled = false;
    // Logical RTS state (true = asserted, SER_RS485_RTS_ON_SEND/AFTER_SEND). The pin voltage that
    // results depends on the UART (nRTS is usually active-low) and on inverters on the board.
    bool rtsOnSend = true;       // RTS while sending
    bool rtsAfterSend = false;   // RTS after sending; must differ from rtsOnSend
    int delayRtsBeforeSendMs = 0;  // 0..100, the kernel's limit
    int delayRtsAfterSendMs = 0;   // 0..100
};

struct SerialTransportConfig {
    std::string serialPort;
    int baudRate = 9600;
    int dataBits = 8;
    int stopBits = 1;
    std::string parity = "N";
    int timeoutMs = 1000;
    int frameIntervalMs = -1;
    int readRetryCount = 1;
    int wakeupBytes = 0;
    // RS-485 transceiver echoes transmitted bytes back to RX. When true the
    // Modbus RTU client discards the echo of its own request, so an FC05/FC06
    // echo can never be mistaken for the slave's reply. Default false.
    bool localEcho = false;
    SerialRs485Config rs485;
};

struct TcpTransportConfig {
    std::string host = "127.0.0.1";
    int port = 502;
    int connectTimeoutMs = 1000;
    int timeoutMs = 1000;
};

struct CanProtocolConfig {
    std::string transportMode = "socketcan";
    std::string interfaceName = "can0";
    std::string interfaceCode = "CAN_1";
    int bitrate = 500000;
    double samplePoint = 0.0;
    int restartMs = 100;
    bool listenOnly = false;
    bool loopback = false;
    bool fdEnabled = false;
    int dataBitrate = 2000000;
    bool manageInterface = true;
    std::size_t rxQueueSize = 4096;
    std::size_t txQueueSize = 1024;
    std::string udpBindAddress = "127.0.0.1";
    int udpListenPort = 19011;
    std::string udpPeerAddress = "127.0.0.1";
    int udpPeerPort = 19012;
    // Last sent payload of every transmit frame, kept across restarts. Empty: can-frame-state-
    // <interfaceName>.json next to memoryStore.controlDedupPath (the driver data directory).
    std::string frameStateFile;
};

struct Iec103SoeMapping {
    int commonAddress = 1, typeId = 1, functionType = 0, informationNumber = 0;
    std::string name, state1, state2;
};

struct Iec103SoeConfig {
    bool enabled = false;
    std::string sqlitePath = "/opt/modbus-gateway/data/iec103-soe.db";
    int utcOffsetMinutes = 480;
    bool recordingLinkEnabled = false;
    int recordingRefreshIntervalMs = 30000;
    int recordingDirectoryTimeoutMs = 2000;
    int recordingMatchWindowMs = 1000;
    std::vector<Iec103SoeMapping> mappings;
};

struct IecProtocolConfig {
    Iec103SoeConfig soe;
    std::string transportMode;
    int commonAddress = 1;
    int originatorAddress = 0;
    int cotSize = 2;
    int caSize = 2;
    int ioaSize = 3;
    int linkAddress = 1;
    int linkAddressSize = 1;
    int interrogationQualifier = 20;
    int activationTerminationCot = 10;
    int pollTimeoutMs = 1000;
    int idleReadTimeoutMs = 50;
    int maxPollFrames = 64;
    bool pollOnCollect = true;
    // General interrogation (pollOnCollect=true): once after the link is (re)established, then
    // every interrogationIntervalMs; 0 = only after (re)connection. A GI that has not been
    // terminated (ACT_TERM / IEC 103 ASDU 8) is not repeated.
    int interrogationIntervalMs = 900000;
    // IEC 101/104 counter interrogation (C_CI_NA_1): after the link is established and every
    // counterInterrogationIntervalMs (0 = only after connection). QCC default 5 = general
    // request, read without freeze/reset.
    bool counterInterrogation = true;
    int counterInterrogationIntervalMs = 900000;
    int counterInterrogationQualifier = 5;
    // Only unbalanced FT1.2 transmission is implemented; true is rejected at load time.
    bool balanced = false;
    // Zone of the time tags exchanged with the station (CP56Time2a/CP24Time2a, IEC 103
    // CP32Time2a, C_CS_NA_1, AM5SE broadcast): "local" = gateway time zone, "utc" = UTC.
    std::string timestampZone = "local";
    int t0Ms = 30000;
    int t1Ms = 15000;
    int t2Ms = 10000;
    int t3Ms = 20000;
    int kWindow = 12;
    int wAck = 8;
    bool backgroundReceive = true;
    bool sendSFrameAck = true;
    int clockSyncIntervalSec = 0;
    int returnInformationIdentifier = 0xE9;
    int deviceFunctionType = 0;
    std::string listenAddress = "0.0.0.0";
    int listenPort = 1048;
    std::string allowedDeviceIp;
    std::string udpBindAddress = "0.0.0.0";
    std::string udpBroadcastAddress = "255.255.255.255";
    int udpPort = 1032;
    int udpBroadcastIntervalSec = 30;
    std::string stationName = "KY-GATEWAY";
    std::string recordingDirectory = "/opt/modbus-gateway/data/iec103-recordings";
    std::string recordingCommandSocket;
    int recordingTimeoutMs = 30000;
    std::size_t recordingMaxFileBytes = 64U * 1024U * 1024U;
};

struct Dlt645WriteSecurityConfig {
    bool enabled = false;
    std::string password;
    std::string operatorCode;
};

// Broadcast time sync (C=08H to 999999999999, no reply). Off unless enabled; sent only while the
// gateway clock is synchronized and never around midnight.
struct Dlt645TimeSyncConfig {
    bool enabled = false;
    int intervalMs = 86400000;
};

struct Dlt645ProtocolConfig {
    Dlt645WriteSecurityConfig write;
    // Meters without points[] expand the standard template to autoIndexBase + meter*10000 + position.
    std::uint32_t autoIndexBase = 200000;
    Dlt645TimeSyncConfig timeSync;
};

struct ProtocolConfig {
    std::string type = "modbus_rtu";
    int slave = 1;
    SerialTransportConfig transport;
    TcpTransportConfig tcp;
    CanProtocolConfig can;
    IecProtocolConfig iec;
    Dlt645ProtocolConfig dlt645;
    std::string backend;
    std::string gpioBasePath = "/sys/class/gpio";
    std::string standardPointsFile;
    std::string standardPointsVersion;
};

struct TimingAcquisitionConfig {
    int targetFreshnessMs = -1;
    int maxAgeMs = -1;
};

struct TimingDeliveryConfig {
    std::string mode;
    int maxLatencyMs = -1;
    int batchWindowMs = -1;
    int heartbeatMs = -1;
};

struct TimingOverrideConfig {
    int pollIntervalMs = -1;
    int requestGapMs = -1;
    int responseTimeoutMs = -1;
    int retryCount = -1;
    int interfaceCheckIntervalMs = -1;
    int receiveWaitMs = -1;
    int mqttScanIntervalMs = -1;
};

struct TimingPolicyConfig {
    bool configured = false;
    std::string profile = "inherit";
    TimingAcquisitionConfig acquisition;
    TimingDeliveryConfig delivery;
    TimingOverrideConfig overrides;
};

struct LogicalDeviceConfig {
    std::string meterCode;
    std::string deviceName;
    bool enabled = true;
    int slave = 1;
    std::string address;
    int onlineTimeoutMs = 5000;
    bool onlineTimeoutExplicit = false;
    std::vector<std::string> onlineFrameIds;
    std::vector<PointDefinition> points;
    // DL/T 645: gateway index of this meter's position point on another device (e.g. the DIO
    // auxiliary contact of a breaker whose firmware has no position DI). Applied as
    // write.dlt645.verifyIndex to this meter's trip/close points that have no read-back target.
    std::uint32_t positionReadBackIndex = 0;
};

struct CollectConfig {
    int defaultIntervalMs = 500;
    bool batchOptimize = true;
    int maxBatchRegisters = 120;
    int maxRequestRegisters = 120;
    int offlineFailureThreshold = 3;
    int recoverySuccessThreshold = 1;
    int slaveFailureBackoffThreshold = 3;
    bool cycleBackoffEnabled = true;
    int slaveFailureBackoffCycles = 1;
    int slaveFailureBackoffMs = 30000;
    int taskFailureBackoffThreshold = 1;
    int taskFailureBackoffCycles = 1;
    int taskFailureBackoffMaxCycles = 4;
    int taskFailureBackoffMs = 180000;
    int taskFailureBackoffMaxMs = 900000;
    int realtimeTaskFailureBackoffCycles = 1;
    int realtimeTaskFailureBackoffMaxCycles = 2;
    int realtimeTaskFailureBackoffMs = 5000;
    int realtimeTaskFailureBackoffMaxMs = 30000;
    int failureGoodValueGraceMs = 0;
    int failureBadQualityThreshold = 3;
    // A successfully read value expires (reads as stale, then leaves the store) when it has not been
    // refreshed for max(staleAfterIntervals x point interval, staleAfterMinMs), never later than the
    // point's cachePolicy.ttlMs. staleAfterIntervals <= 0 keeps the TTL only.
    int staleAfterIntervals = 20;
    int staleAfterMinMs = 120000;
    bool adaptiveSplitOnFailure = true;
    int adaptiveSplitMaxRegisters = 1;
    int adaptiveSplitMaxDepth = 2;
    int adaptiveSplitLeafProbeBudget = 3;
    bool logAdaptiveSplitParentFailures = false;
    bool offlineProbeOnly = true;
    int offlineProbeTaskCount = 2;
    // Optional wall-clock guard for confirmed-offline probes. Zero preserves
    // the legacy cycle-only behavior.
    int offlineProbeIntervalMs = 0;
    int runtimeMeterBatchSize = 16;
    // Modbus: requests one meter may issue per turn before the next meter on the bus is served (a
    // fairness quantum, not a rate limit: due work left over continues on the next turn at once).
    int maxTasksPerMeterPerCycle = 2;
    int realtimeMaxTasksPerMeterPerCycle = 6;
    // Modbus: points with collectPriority > 0 run whenever no realtime (priority 0) read of the meter
    // is due; while realtime reads keep the meter busy they still get one request per this interval
    // (0: one per turn), so they are never starved.
    int backgroundTaskIntervalMs = 5000;
    // Modbus: one request may span up to this many unconfigured registers between two points.
    // 0 (default) reads only adjacent or overlapping points together.
    int maxGapRegisters = 0;
    int realtimeAdaptiveSplitLeafProbeBudget = 12;
    int writebackIntervalMs = 50;
    int interfaceCheckIntervalMs = 1000;
    int receiveWaitMs = 50;
};

struct MemoryStoreConfig {
    std::string emsControlModeFile = "/opt/modbus-gateway/data/ems-control-mode.json";
    bool enabled = true;
    std::string backend = "memory";
    std::size_t keepHistory = 100;
    std::int64_t defaultTtlMs = 600000;
    std::vector<std::string> indexBy = {"machineCode", "meterCode", "pointCode"};
    std::string sharedMemoryName = "gateway_point_store";
    int sharedMemoryCreateVersion = 11;
    std::size_t maxLatestPoints = 100000;
    std::size_t maxPendingWrites = 4096;
    std::size_t maxPersistentSamples = 20000;
    std::string sqlitePath = "point_samples.db";
    std::string sqliteLibraryPath;
    std::string controlDedupPath = "/opt/modbus-gateway/data/control_dedup.db";
    int historyRetentionDays = 30;
    int persistFlushIntervalMs = 60000;
    int writebackIntervalMs = 500;
    std::size_t writebackBatchSize = 100;
    // Queued writes older than this (by acceptedAt, else ts) are rejected with stage "expired"
    // instead of being executed late, e.g. after a collector restart. 0 disables the check.
    std::int64_t pendingWriteMaxAgeMs = 10000;
    // Legacy: allow one point index in several shared memory segments (location-addressed
    // routes only; index-only commands to such an index are rejected). Default: reject.
    bool allowDuplicateIndexAcrossSegments = false;
    // Upper bound for one point-history flush batch (peek/write/ack).
    std::size_t persistFlushBatchSize = 1000;
};

struct PointHistoryConfig {
    int retentionDays = 30;
};

struct NorthboundServerConfig {
    bool enabled = false;
    std::string mode = "mapped";
    std::string protocol = "modbus_tcp";
    std::string bindHost = "0.0.0.0";
    int port = 1502;
    int requestTimeoutMs = 1000;
    int maxClients = 8;
    bool writesEnabled = false;
    int maxReadRegisters = 125;
    int maxReadBits = 2000;
    std::vector<std::string> allowedClientCidrs;
    // Idle time allowed between requests on an open connection. A request, once
    // its first byte arrived, must complete within requestTimeoutMs.
    int idleTimeoutMs = 60000;
    // Secure default: a wildcard bindHost (0.0.0.0 / :: / empty) without an
    // allowedClientCidrs list is refused unless this is explicitly true.
    bool allowUnrestrictedClients = false;
    // A failed bind/listen is retried at this interval (and reported as northbound-bind-failed).
    int bindRetryIntervalMs = 5000;
};

struct MemoryStoreStats {
    std::string sharedMemoryName;
    std::size_t latestCount = 0;
    std::size_t latestCapacity = 0;
    std::size_t latestConfiguredLimit = 0;
    std::size_t pendingWriteCount = 0;
    std::size_t pendingWriteCapacity = 0;
    std::size_t pendingWriteConfiguredLimit = 0;
    std::size_t persistentCount = 0;
    std::size_t persistentCapacity = 0;
    std::size_t persistentConfiguredLimit = 0;
    std::size_t pointUpdateCount = 0;
    std::size_t pointUpdateCapacity = 0;
    std::uint64_t writeSequence = 0;
    std::uint64_t persistentSequence = 0;
    std::uint64_t pointUpdateSequence = 0;
};

struct MqttTlsConfig {
    bool enabled = false;
    std::string caFile;
    std::string certFile;
    std::string keyFile;
    // Verification cannot be disabled; true is kept only so the connection is refused explicitly.
    bool insecureSkipVerify = false;
};

struct LegacyTelemetryPointMapping {
    std::uint32_t index = 0;
    std::string meterCode;
    std::string pointCode;
};

struct MqttConfig {
    bool enabled = false;
    std::string protocolVersion = "mqtt3";
    // No default broker address: an unset broker is refused at connect time.
    std::string broker;
    std::string clientId = "GW0001";
    std::string topicMachineCode;
    std::string username;
    std::string password;
    std::string telemetryTopic = "edge/telemetry";
    std::string realtimeTelemetryTopic = "edge/telemetry/realtime";
    std::string fullTelemetryTopic = "edge/telemetry/full";
    bool fullTelemetryTopicMachineScoped = true;
    // Optional legacy publisher. It is deliberately separate from the new
    // telemetry topic so old consumers keep their payload and route.
    bool legacyTelemetryEnabled = false;
    std::string legacyTelemetryTopic;
    std::string legacyTopicMachineCode;
    int legacyTelemetryIntervalMs = 10000;
    bool legacyTelemetryMappedOnly = false;
    std::vector<LegacyTelemetryPointMapping> legacyTelemetryPointMappings;
    std::string realtimeRequestTopic = "edge/telemetry/realtime/request";
    std::string changeEventTopic = "edge/event/change";
    bool changeEventTopicMachineScoped = true;
    std::string alarmTopic = "edge/alarm";
    bool alarmTopicMachineScoped = true;
    std::string statusTopic = "edge/status";
    std::string commandRequestTopic = "edge/command/request";
    std::string commandReplyTopic = "edge/command/reply";
    bool commandRequestTopicMachineScoped = true;
    bool commandReplyTopicMachineScoped = true;
    std::string otaRequestTopic = "edge/ota/request";
    std::string otaReplyTopic = "edge/ota/reply";
    std::string otaStatusTopic = "edge/ota/status";
    std::string otaQueryRequestTopic = "edge/ota/query/request";
    std::string otaQueryReplyTopic = "edge/ota/query/reply";
    std::string systemMonitorRequestTopic = "edge/system/monitor/request";
    std::string systemMonitorReplyTopic = "edge/system/monitor/reply";
    std::string systemMonitorTelemetryTopic = "edge/system/monitor/telemetry";
    std::string systemMonitorAlertTopic = "edge/system/monitor/alert";
    std::string systemMonitorPointTopic = "edge/system/monitor/points";
    std::string diagRequestTopic = "edge/system/diag/request";
    std::string diagReplyTopic = "edge/system/diag/reply";
    std::string configPullRequestTopic = "edge/config/pull/request";
    std::string configPullReplyTopic = "edge/config/pull/reply";
    std::string configApplyRequestTopic = "edge/config/apply/request";
    std::string configApplyReplyTopic = "edge/config/apply/reply";
    std::string configDeleteRequestTopic = "edge/config/delete/request";
    std::string configDeleteReplyTopic = "edge/config/delete/reply";
    std::string configRestoreRequestTopic = "edge/config/restore/request";
    std::string configRestoreReplyTopic = "edge/config/restore/reply";
    std::string recordingRequestTopic = "edge/recording/request";
    std::string recordingReplyTopic = "edge/recording/reply";
    std::string recordingStatusTopic = "edge/recording/status";
    std::string recordingAckTopic = "edge/recording/ack";
    int qos = 1;
    int controlQos = 2;
    bool cleanSession = true;
    int keepAliveSec = 60;
    int connectTimeoutMs = 1000;
    // Exponential reconnect backoff after a failed broker connect; 0 disables.
    int reconnectBackoffMinMs = 1000;
    int reconnectBackoffMaxMs = 30000;
    int sessionExpirySec = 0;
    MqttTlsConfig tls;
    // Experimental only: allow an unencrypted broker (tcp://). Default false refuses plaintext.
    bool allowInsecurePlaintext = false;
    bool offlineBufferEnabled = true;
    bool fullSnapshotOfflineBufferEnabled = true;
    std::string offlineBufferMode = "ring";
    std::string offlineBufferDir = "/opt/modbus-gateway/data/mqtt-spool";
    std::string offlineRealtimeFile = "/opt/modbus-gateway/data/mqtt-spool/realtime_ring.dat";
    std::uint64_t offlineRealtimeFileSizeBytes = 1024ULL * 1024ULL * 1024ULL;
    std::uint32_t offlineMaxRealtimeMessageBytes = 4 * 1024 * 1024;
    std::size_t offlineBufferMaxMemoryMessages = 200;
    std::size_t offlineBufferFlushBatchSize = 50;
    int offlineBufferFlushIntervalMs = 5000;
    std::size_t offlineBufferReplayBatchSize = 100;
    std::size_t offlineBufferMaxDiskBytes = 32 * 1024 * 1024;
    std::string eventOutboxSqlitePath = "/opt/modbus-gateway/data/mqtt_event_outbox.db";
    std::string eventOutboxSqliteLibraryPath;
    int eventOutboxRetentionMonths = 12;
    // Effective global policy; retentionMonths is accepted only for old config compatibility.
    int eventOutboxRetentionDays = PointHistoryConfig{}.retentionDays;
    int eventOutboxCleanupIntervalHours = 24;
    std::size_t eventOutboxReplayBatchSize = 100;
    std::size_t eventOutboxMaxDiskBytes = 32 * 1024 * 1024;
    // Filesystem reserve kept free by the legacy outbox writer (0 disables).
    std::uint64_t eventOutboxMinFreeBytes = 8ULL * 1024 * 1024;
    std::size_t maxPayloadBytes = 163840;
};

struct MqttForwardControlTargetConfig {
    std::uint32_t index = 0;
    double scale = 1.0;
    double offset = 0.0;
};

struct MqttForwardControlConfig {
    std::string emsControlModeFile = "/opt/modbus-gateway/data/ems-control-mode.json";
    bool enabled = false;
    std::string commandTopic;
    std::string replyTopic;
    std::string ownershipFile;
    std::string scope = "pcs-power";
    std::string sessionId = "third-party";
    int leaseTtlMs = 15000;
    int pollIntervalMs = 100;
    double minTargetKw = -100000.0;
    double maxTargetKw = 100000.0;
    std::vector<std::uint32_t> ownershipIndexes;
    std::vector<MqttForwardControlTargetConfig> targets;
};

struct MqttForwardEventConfig {
    bool enabled = false;
    std::string targetId = "third-party";
    std::string changeTopic;
    std::string alarmTopic;
    bool changeTopicMachineScoped = true;
    bool alarmTopicMachineScoped = true;
    std::vector<std::uint32_t> pointIndexes;
    int replayIntervalMs = 100;
    std::size_t replayMaxBytes = 256 * 1024;
};

struct MqttForwardConfig {
    bool enabled = false;
    std::string protocolVersion = "mqtt3";
    std::string broker;
    std::string clientId;
    std::string fullTelemetryTopic;
    bool fullTelemetryTopicMachineScoped = true;
    std::vector<std::uint32_t> pointIndexes;
    std::string payloadFormat = "compactArray";
    bool legacyTelemetryMappedOnly = false;
    std::vector<LegacyTelemetryPointMapping> legacyTelemetryPointMappings;
    std::string username;
    std::string password;
    int qos = 1;
    int intervalMs = 60000;
    int retryMinMs = 500;
    int retryMaxMs = 5000;
    int healthHeartbeatMs = 1000;
    int healthLeaseTtlMs = 3000;
    bool failOnStoreError = true;
    bool primaryFullUpload = false;
    bool publishOnStart = true;
    std::string primaryMachineCode;
    std::string primaryClientId;
    std::string publishLockFile;
    MqttTlsConfig tls;
    bool allowInsecurePlaintext = false;
    MqttForwardEventConfig events;
    MqttForwardControlConfig control;
};

struct MqttFullUploadWorkerConfig {
    std::string mode = "inline";
    std::string clientIdSuffix = "-full";
    std::string healthFile = "/run/modbus-gateway/mqtt-primary-full-{instance}-health.json";
    std::string publishLockFile = "/opt/modbus-gateway/run/mqtt-primary-full-{instance}.lock";
    int healthHeartbeatMs = 1000;
    int failoverTimeoutMs = 3000;
    int retryMinMs = 500;
    int retryMaxMs = 5000;
    bool eventForwardingEnabled = false;
    std::string eventReplayLockFile =
        "/opt/modbus-gateway/run/mqtt-primary-events-{instance}.lock";
    std::string eventDelegationReadyFile =
        "/opt/modbus-gateway/run/mqtt-event-delegation-{instance}.json";
};

struct MqttAlarmRule {
    std::uint32_t index = 0;
    Optional<double> high;
    Optional<double> low;
    bool reportRecovery = true;
};

struct MqttDriverConfig {
    std::string emsControlModeFile = "/opt/modbus-gateway/data/ems-control-mode.json";
    bool enabled = false;
    std::string sharedMemoryName = "gateway_point_store";
    std::vector<std::string> sharedMemoryNames;
    std::string deliveryMode = "hybrid";
    int deliveryMaxLatencyMs = -1;
    int scanIntervalMs = 1000;
    int fullUploadIntervalMs = 60000;
    std::size_t snapshotBacklogThreshold = 0;
    int snapshotBackoffIntervalMs = 0;
    std::size_t eventReplayMaxBytes = 256 * 1024;
    bool publishFullOnStart = false;
    bool publishAllOnFull = true;
    std::string fullUploadJsonFormat = "compactArray";
    std::vector<std::uint32_t> fullUploadIndexes;
    MqttFullUploadWorkerConfig fullUploadWorker;
    std::vector<MqttAlarmRule> alarmRules;
    std::string priorityControlLeaseFile = "/opt/modbus-gateway/run/priority-control.json";
    std::string powerControlOwnershipFile = "/opt/modbus-gateway/run/power-control-owner.json";
    int priorityControlLeaseTtlMs = 30000;
    int commandRateWindowMs = 10000;
    int commandRateMaxPerWindow = 20;
    int commandDedupTtlMs = 60000;
    int controlResultWaitTimeoutMs = 5000;
    // Remote command ingress safety (secure defaults; each can be relaxed for
    // legacy platforms). highPriority bypasses power-control ownership, so it
    // must be explicitly allowed for MQTT.
    bool allowRemoteHighPriority = false;
    bool rejectRetainedCommands = true;
    // Maximum |now - ts| for a command carrying ts; 0 disables the check.
    int commandMaxSkewMs = 300000;
    // When true, commands without a positive ts are rejected.
    bool requireCommandTimestamp = false;
    // AGC/AVC mailbox commands per commandRateWindowMs per meterCode; 0 = unlimited.
    int mailboxRateLimitPerWindow = 1000;
    std::string healthFile;
    int healthPublishIntervalMs = 1000;
    std::size_t healthWindowCycles = 300;
};

struct AlarmStoreConfig {
    bool enabled = false;
    std::string sqlitePath = "alarm_events.db";
    std::string sqliteLibraryPath;
};

struct EventStoreConnectionConfig {
    std::string backend = "legacy";
    std::string storageProfile = "wal-full";
    std::string storeId;
    std::string configGeneration;
    std::string socketPath;
    std::string producerHealthFile;
    std::string detectorProducerId = "event-engine";
    std::string managementProducerId = "mqtt-management";
    std::string businessSenderId = "main-events";
    std::string managementSenderId = "management-events";
    std::string thirdPartySenderId = "third-party-events";
    std::size_t queueItems = 128;
    std::size_t queueBytes = 1024 * 1024;
    int timeoutMs = 3000;
};

struct EventEngineConfig {
    bool enabled = false;
    std::string deliveryMode = "hybrid";
    int deliveryMaxLatencyMs = -1;
    int scanIntervalMs = 100;
    int scanFallbackIntervalMs = 5000;
    std::size_t updateDrainBatchSize = 4096;
    std::string publishMode = "direct_mqtt";
    std::string mqttClientIdSuffix = "event_engine";
    // Legacy behaviour: evaluate alarms/changes on stale or bad-quality values. Default false
    // (invalid measurements can neither raise nor clear an alarm).
    bool evaluateInvalidValues = false;
};

struct ComputeInputConfig {
    std::string name;
    std::uint32_t index = 0;
    bool required = true;
};

struct ComputeOutputConfig {
    std::string name;
    std::uint32_t index = 0;
    std::string mode = "latestOnly";
    std::string sharedMemoryName;
    std::int64_t ttlMs = 600000;
    std::string qualityPolicy = "bad_if_any_input_bad";
    int minIntervalMs = 0;
    double deadband = 0.0;
};

struct ComputeTriggerConfig {
    std::string type = "interval";
    int intervalMs = 1000;
    int minIntervalMs = 0;
    double deadband = 0.0;
};

struct ComputeScriptConfig {
    std::string type = "expression";
    std::string expression;
    std::string legacyGlListFile;
    std::string legacyVarListFile;
    std::string legacyEncoding = "gbk";
    std::unordered_map<std::string, std::string> legacyProfile;
    std::string graphFile;
    std::string graphStateFile;
    std::unordered_map<std::string, std::string> graphProfile;
};

struct ComputeRuleConfig {
    std::string ruleCode;
    std::string name;
    bool enabled = true;
    ComputeTriggerConfig trigger;
    std::vector<ComputeInputConfig> inputs;
    std::vector<ComputeOutputConfig> outputs;
    ComputeScriptConfig script;
};

struct ComputeEngineConfig {
    bool enabled = false;
    std::vector<std::string> sharedMemoryNames;
    std::string outputDefaultSharedMemoryName = "gateway_point_store_compute";
    int scanIntervalMs = 200;
    std::size_t maxRuleEvalPerScan = 1000;
    int badQuality = 0;
    std::int64_t defaultOutputTtlMs = 600000;
    // Graph EMS internal outputs (power-setpoint chain) expire after
    // max(graphOutputTtlMs, 3 x the rule's evaluation interval), so a node that stops updating
    // (missing BMS/meter input, exception) can hold an old target for seconds, not 10 minutes.
    // 0 = legacy behaviour (defaultOutputTtlMs).
    std::int64_t graphOutputTtlMs = 5000;
    // Legacy: republish restored power-setpoint / BMS-limit outputs from the graph state file.
    bool graphRestoreSetpointOutputs = false;
    // Inputs stamped further than this in the future (wall-clock stepped back) are treated as
    // missing by graph and expression rules. <= 0 disables.
    std::int64_t inputMaxFutureSkewMs = 1000;
    // Upper bound for the time gap one graph rateLimit step may use (effective value is at least
    // 2 x the rule interval). 0 = unbounded (legacy).
    std::int64_t graphRateLimitMaxGapMs = 2000;
    // Graph node errors count as failed cycles in the health file (used for cluster leadership).
    bool graphNodeErrorsUnhealthy = true;
    std::size_t maxWritesPerScan = 100;
    std::string healthFile = "/opt/modbus-gateway/run/compute-engine-health.json";
    int healthPublishIntervalMs = 1000;
    std::size_t healthWindowCycles = 300;
    // Point mapping (CQ15): runtime/logic/point-mapping.json next to the app config's apps/ directory unless set.
    // Missing file = no mapping stage. Status for maintenance in pointMappingStatusFile.
    std::string pointMappingFile;
    std::string pointMappingStatusFile = "/opt/modbus-gateway/run/point-mapping-status.json";
    std::vector<ComputeRuleConfig> rules;
};

struct AgcAvcPointRefConfig {
    std::string source = "sharedLatest";
    std::string semanticRole;
    std::string machineCode;
    std::string meterCode;
    std::string pointCode;
    std::uint32_t index = 0;
    bool required = false;
};

struct AgcAvcCapabilityValueConfig {
    double commissionedLimit = 0.0;
    AgcAvcPointRefConfig sourcePoint;
    bool hasSourcePoint = false;
    std::string combinePolicy = "min";
    std::string stalePolicy = "useCommissionedLimit";
};

struct AgcAvcStationLimitsConfig {
    double ratedActivePowerKw = 0.0;
    double ratedApparentPowerKva = 0.0;
    double maxImportPowerKw = 0.0;
    double maxExportPowerKw = 0.0;
    double maxReactivePowerKvar = 0.0;
    double transformerRatedKva = 0.0;
};

struct AgcAvcOwnershipConfig {
    std::string scope = "pcs-power";
    std::string leaseFile = "/opt/modbus-gateway/run/power-control-owner.json";
    int ttlMs = 3000;
    int heartbeatMs = 500;
};

struct AgcAvcInterlockConfig {
    AgcAvcPointRefConfig remoteEnable;
    AgcAvcPointRefConfig emergencyStop;
    AgcAvcPointRefConfig fireAlarm;
};

struct AgcLoopConfig {
    bool enabled = true;
    std::string mode = "pccClosedLoop";
    AgcAvcPointRefConfig target;
    AgcAvcPointRefConfig commandSequence;
    AgcAvcPointRefConfig commandTimestamp;
    AgcAvcPointRefConfig pccActivePower;
    AgcAvcPointRefConfig frequency;
    double deadbandKw = 1.0;
    double kp = 0.0;
    double ki = 0.0;
    double integralMinKw = -1000.0;
    double integralMaxKw = 1000.0;
    double minKw = -100.0;
    double maxKw = 100.0;
    double riseKwPerSec = 20.0;
    double fallKwPerSec = 20.0;
    bool frequencyDroopEnabled = false;
    double nominalHz = 50.0;
    double kwPerHz = 0.0;
    double droopLimitKw = 0.0;
};

struct AvcLoopConfig {
    bool enabled = true;
    std::string defaultMode = "reactivePower";
    AgcAvcPointRefConfig mode;
    AgcAvcPointRefConfig targetQ;
    AgcAvcPointRefConfig targetVoltage;
    AgcAvcPointRefConfig targetPowerFactor;
    AgcAvcPointRefConfig pccReactivePower;
    AgcAvcPointRefConfig pccVoltage;
    AgcAvcPointRefConfig pccPowerFactor;
    double deadbandKvar = 1.0;
    double voltageDeadbandV = 1.0;
    double kpQ = 0.0;
    double kiQ = 0.0;
    double integralMinKvar = -1000.0;
    double integralMaxKvar = 1000.0;
    double kpV = 0.0;
    double kiV = 0.0;
    double minKvar = -100.0;
    double maxKvar = 100.0;
    double riseKvarPerSec = 20.0;
    double fallKvarPerSec = 20.0;
};

struct AgcAvcPcsPointConfig {
    AgcAvcPointRefConfig online;
    AgcAvcPointRefConfig ready;
    AgcAvcPointRefConfig soc;
    AgcAvcPointRefConfig actualP;
    AgcAvcPointRefConfig actualQ;
    AgcAvcPointRefConfig chargeAllowed;
    AgcAvcPointRefConfig dischargeAllowed;
    AgcAvcPointRefConfig availableChargeKw;
    AgcAvcPointRefConfig availableDischargeKw;
    AgcAvcPointRefConfig dynamicReactiveLimitKvar;
    AgcAvcPointRefConfig temperature;
    std::vector<AgcAvcPointRefConfig> acVoltage;
    std::vector<AgcAvcPointRefConfig> acCurrent;
    std::vector<AgcAvcPointRefConfig> activeTargets;
    std::vector<AgcAvcPointRefConfig> reactiveTargets;
};

struct AgcAvcPcsConfig {
    std::string machineCode;
    std::string meterCode;
    bool enabled = true;
    std::string deviceType = "storagePcs";
    // auto: storage PCS uses the battery tier; grid-tied inverter and other
    // explicitly non-storage resources use the primary tier.
    std::string activeResourceTier = "auto";
    double weight = 1.0;
    std::string capacityScope = "deviceTotal";
    AgcAvcCapabilityValueConfig ratedActivePowerKw;
    AgcAvcCapabilityValueConfig ratedApparentPowerKva;
    double ratedReactivePowerKvar = 0.0;
    double maxChargePowerKw = 0.0;
    double maxDischargePowerKw = 0.0;
    double minStableChargePowerKw = 0.0;
    double minStableDischargePowerKw = 0.0;
    double socDischargeStopPercent = 5.0;
    double socDischargeDeratePercent = 10.0;
    double socChargeDeratePercent = 90.0;
    double socChargeStopPercent = 95.0;
    double temperatureDerateStartC = 0.0;
    double temperatureStopC = 0.0;
    double currentDerateStartPercent = 0.0;
    double currentStopPercent = 0.0;
    double ratedAcVoltageV = 0.0;
    double ratedAcCurrentA = 0.0;
    int phaseCount = 3;
    std::string setpointType = "absoluteKw";
    double riseKwPerSec = 20.0;
    double fallKwPerSec = 20.0;
    double riseKvarPerSec = 20.0;
    double fallKvarPerSec = 20.0;
    bool fallbackToStaticLimit = false;
    double writeDeadbandKw = 0.1;
    double writeDeadbandKvar = 0.1;
    int minWriteIntervalMs = 200;
    int feedbackTimeoutMs = 5000;
    double feedbackToleranceKw = 2.0;
    double feedbackToleranceKvar = 2.0;
    AgcAvcPcsPointConfig points;
};

struct AgcAvcOutputConfig {
    AgcAvcPointRefConfig state;
    AgcAvcPointRefConfig ownershipState;
    AgcAvcPointRefConfig agcEffectiveTarget;
    AgcAvcPointRefConfig agcError;
    AgcAvcPointRefConfig avcEffectiveTarget;
    AgcAvcPointRefConfig avcError;
    AgcAvcPointRefConfig availableActivePower;
    AgcAvcPointRefConfig availableReactivePower;
    AgcAvcPointRefConfig unservedActivePower;
    AgcAvcPointRefConfig unservedReactivePower;
    AgcAvcPointRefConfig primaryActivePower;
    AgcAvcPointRefConfig batteryActivePower;
    AgcAvcPointRefConfig limitationFlags;
    AgcAvcPointRefConfig lastCommandStatus;
    AgcAvcPointRefConfig lastWriteStatus;
    AgcAvcPointRefConfig consecutiveWriteFailures;
};

// Server-side authorization of the dispatch command mailbox, by ingress (never by the payload's
// source). Both default to off.
struct AgcAvcCommandMailboxPolicy {
    // The platform MQTT command topic (mqtt-driver ingress) may commit dispatch commands.
    bool platformDispatch = false;
    // The authenticated direct-maintenance batch control may inject shadow-test commands, only while
    // shadowMode is on and submitWrites is off.
    bool maintenanceShadowTest = false;
};

struct AgcStationRtConfig {
    bool lockMemory = false;
    int priority = 1, cpu = -1, missLimit = 2;
    std::vector<int> protectedCpus;
    std::string sampleRing, authenticatedNode, logicalDevice;
};

struct AgcAvcConfig {
    bool enabled = false;
    bool shadowMode = true;
    bool submitWrites = false;
    AgcAvcCommandMailboxPolicy commandMailbox;
    int cycleMs = 200;
    int avcCycleMs = 500;
    int commandTimeoutMs = 5000;
    int inputMaxAgeMs = 1500;
    int resumeDelayMs = 2000;
    int writeResultTimeoutMs = 5000;
    int maxConsecutiveWriteFailures = 3;
    // Keep commanding 0 kW/kvar to an enabled PCS that is unavailable (offline, stale SOC,
    // not ready) instead of leaving its last setpoint active. false = legacy (stop writing).
    bool zeroUnavailablePcs = true;
    // Upper bound for the time gap one ramp step may use (effective >= 2 x cycleMs); <= 0 = unbounded.
    int rateLimitMaxGapMs = 1000;
    // Measurement samples stamped further than this in the future (clock stepped back) are
    // treated as unusable; command mailbox points are exempt. <= 0 disables.
    int inputMaxFutureSkewMs = 1000;
    std::string signConvention = "positiveDischarge";
    std::string reactiveSignConvention = "positiveInductive";
    std::string pqPriority = "activePowerFirst";
    std::string activeResourcePriority = "nonBatteryFirst";
    std::vector<std::string> sharedMemoryNames;
    std::string outputSharedMemoryName = "gateway_point_store_agc_avc";
    std::string priorityControlLeaseFile = "/opt/modbus-gateway/run/priority-control.json";
    AgcAvcStationLimitsConfig stationLimits;
    AgcAvcOwnershipConfig ownership;
    AgcAvcInterlockConfig interlocks;
    AgcLoopConfig agc;
    AvcLoopConfig avc;
    std::vector<AgcAvcPcsConfig> pcs;
    AgcAvcOutputConfig outputs;
    AgcStationRtConfig stationRt;
};

struct EmsClusterConfig {
    bool enabled = false;
    std::string clusterId;
    std::string transport = "ethernet";
    std::string clusterInterface = "ens2";
    std::string ipMode = "autoLinkLocal";
    std::string staticAddress;
    int prefixLength = 16;
    bool autoConfigureAddress = false;
    std::string multicastAddress = "239.192.0.80";
    int discoveryPort = 37680;
    int tcpPort = 37681;
    std::vector<std::string> seedPeers;
    std::string securityMode = "psk";
    std::string psk;
    int expectedMembers = 2;
    int maxMembers = 5;
    int minimumQuorum = 0;
    int lockedCabinetNo = 0;
    int electionPriority = 100;
    int discoveryIntervalMs = 1000;
    int heartbeatMs = 250;
    int leaderLeaseMs = 1500;
    int electionTimeoutMinMs = 1800;
    int electionTimeoutMaxMs = 3200;
    int memberTimeoutMs = 5000;
    int membershipRetentionSec = 86400;
    int statusIntervalMs = 1000;
    bool controlEnabled = false;
    int dispatchCycleMs = 1000;
    std::vector<std::uint32_t> controlTargetIndexes;
    int dispatchTtlMs = 3000;
    int capabilityTtlMs = 3000;
    int stationTargetTtlMs = 3000;
    bool zeroTargetOnLoss = true;
    // A 0 kW/kvar write to a configured controlTargetIndexes entry never needs cluster authority,
    // so a follower that lost its lease can still drive the PCS to the safe state. false = legacy
    // (every graph-ems write to a control target requires a live authority).
    bool allowZeroWriteWithoutAuthority = true;
    std::string virtualSharedMemoryName = "ems_cluster_store";
    std::uint32_t virtualPointBaseIndex = 724000;
    std::string factoryAddress = "192.168.3.250";
    std::string consensusStateFile = "/opt/modbus-gateway/data/ems-cluster-consensus.json";
    std::string membershipFile = "/opt/modbus-gateway/data/cluster-membership.json";
    std::string statusFile = "/opt/modbus-gateway/run/ems-cluster-status.json";
    std::string networkStateFile = "/opt/modbus-gateway/config/runtime/network/ems-cluster-address.json";
    std::string computeHealthFile = "/opt/modbus-gateway/run/compute-engine-health.json";
};

struct OtaStorageMinioConfig {
    std::string endpoint;
    std::string accessKey;
    std::string secretKey;
    std::string bucket;
    std::string basePath;
    std::string publicBaseUrl;
};

struct OtaStorageConfig {
    std::string provider = "local";
    int presignExpireMinutes = 60;
    OtaStorageMinioConfig minio;
};

struct OtaConfig {
    bool enabled = false;
    std::string currentVersion = "1.0.0";
    std::string artifactBaseUrl;
    std::string downloadDir = "/opt/modbus-gateway/ota/downloads";
    std::string stagingDir = "/opt/modbus-gateway/ota/staging";
    std::string backupDir = "/opt/modbus-gateway/ota/backup";
    std::string packageType = "tar.gz";
    std::string applyScript = "/opt/modbus-gateway/bin/ota-apply.sh";
    std::string rollbackScript = "/opt/modbus-gateway/bin/ota-rollback.sh";
    bool checksumRequired = true;
    // Secure by default: every OTA job must carry a valid signature made with
    // the key whose public half is at signaturePublicKeyPath.
    bool requireSignature = true;
    std::string signaturePublicKeyPath = "/etc/modbus-gateway/ota.pub";
    // Provisioned independently of the platform's OTA installation signing key.
    std::string querySigningPrivateKeyPath;
    // Plain http:// artifact sources are refused unless explicitly allowed.
    bool allowInsecureHttp = false;
    bool autoReboot = true;
    int retentionCount = 3;
    int statusReportIntervalSec = 5;
    int upgradeTimeoutSec = 900;
    int downloadRetryCount = 3;
    int downloadRetryBackoffMs = 1000;
    std::size_t maxPendingStatusBytes = 1024 * 1024;
    std::uint64_t maxArtifactBytes = 512ULL * 1024ULL * 1024ULL;
    std::uint64_t minFreeBytes = 256ULL * 1024ULL * 1024ULL;
    OtaStorageConfig storage;
};

struct RealtimeConfig {
    bool enabled = false;
    std::string telemetryTopic = "edge/telemetry/realtime";
    std::string fullTelemetryTopic = "edge/telemetry/full";
    std::string alarmTopic = "edge/alarm";
    std::string statusTopic = "edge/status";
    std::size_t maxLatestPoints = 100000;
    std::size_t trendBufferSize = 300;
    int pushThrottleMs = 200;
};

struct SystemMonitorConfig {
    struct ScadaUpperComputerSafetyConfig {
        bool enabled = false;
        std::string projectDirectory = "/opt/modbus-gateway/scada/current";
        std::string leaseFile = "/opt/modbus-gateway/run/scada-upper-computer-lease.json";
        int reloadIntervalMs = 5000;
        std::string priorityControlLeaseFile;
        int priorityControlLeaseTtlMs = 30000;
        // When non-empty, only MQTT monitor subscriptions whose sessionId starts
        // with this prefix refresh the upper-computer heartbeat. Empty = legacy
        // (any subscription refreshes it; see doc: set this in production).
        std::string heartbeatSessionPrefix;
        // A wall-clock step larger than this (compared with the monotonic clock)
        // re-arms the offline grace period instead of tripping the offline
        // safety action. 0 disables step detection (legacy).
        int clockStepToleranceMs = 10000;
    };

    struct CellularConfig {
        bool enabled = true;
        int probeIntervalMs = 5000;
        int commandTimeoutMs = 2000;
        int atBaudRate = 115200;
        double signalAlertThresholdPercent = 20.0;
        bool maskSensitiveFields = true;
        std::string routeFailoverStateFile = "/run/gateway-network-failover/state";
        std::vector<std::string> interfacePatterns = {
            "wwan*",
            "ppp*",
            "usb*",
            "rmnet*",
            "wwp*"
        };
        // AT probing opens, reconfigures and writes to each device. Secure
        // default: no probing; configure the modem AT port explicitly
        // (e.g. ["/dev/ttyUSB2"]). Legacy default was every /dev/ttyUSB*.
        std::vector<std::string> modemDevicePatterns;
        // Devices never probed (serial ports of configured field interfaces are
        // appended automatically by SystemMonitor).
        std::vector<std::string> excludedDevices;
    };

    struct DirectMaintenanceConfig {
        std::string configFile;
        bool enabled = false;
        std::string listenHost = "192.168.1.250";
        std::vector<std::string> listenHosts;
        int listenPort = 9443;
        std::vector<std::string> allowedClientCidrs;
        std::string identityConfigFile;
        std::string appConfigFile;
        std::string otaAppConfigFile = "/opt/modbus-gateway/config/runtime/apps/mqtt-service.json";
        std::string authStateFile = "/opt/modbus-gateway/config/runtime/monitor-direct-maintenance-state.json";
        std::string otaStatusFile = "/opt/modbus-gateway/ota/monitor-direct-maintenance-status.jsonl";
        std::string scadaUpperComputerLeaseFile = "/opt/modbus-gateway/run/scada-upper-computer-lease.json";
        std::string scadaUpperComputerProjectDirectory = "/opt/modbus-gateway/scada/current";
        bool scadaUpperComputerSafetyEnabled = false;
        int maxRealtimePoints = 2000;
        // Per-device credential (salted PBKDF2-HMAC-SHA256 of the client
        // passwordSha256), provisioned with `SystemMonitor --set-maintenance-password`.
        std::string credentialFile = "/opt/modbus-gateway/config/runtime/monitor-direct-maintenance-credential.json";
        // Legacy: also accept the firmware-wide fixed password hash. Default false.
        bool allowLegacyFixedPassword = false;
        // Legacy: an empty allowedClientCidrs list accepts every client. Default false (refuse to start).
        bool allowAnyClient = false;
        // Sensitive endpoints additionally require authState.sensitiveApiEnabled=true.
        bool requireSensitiveApiEnabled = true;
        // Per-client-IP lockout after repeated authentication failures.
        int maxAuthFailures = 5;
        int authLockoutSec = 300;
        // Request limits (legacy: 96 MiB, no overall deadline).
        std::size_t maxRequestBytes = 16U * 1024U * 1024U;
        std::size_t maxHeaderBytes = 16U * 1024U;
        int requestTimeoutMs = 15000;
        // When true, GET /api/v1/realtime/points refreshes the SCADA upper-computer
        // heartbeat only with a valid X-Maintenance-Password-Sha256 header.
        // Default false keeps the legacy unauthenticated heartbeat.
        bool realtimeHeartbeatRequiresAuth = false;
        // Maintenance channel v2 (HTTPS with a pinned device certificate, session
        // tokens, platform-signed field tickets, journaled config transactions).
        // Certificate, key and trusted ticket keys are not configured here: they
        // live in the maintenance-v2 material directory (SystemMonitor option).
        struct V2Config {
            bool enabled = false;
            std::vector<std::string> listenHosts;  // empty = listenHosts above
            int listenPort = 9444;
            // While v2 is enabled the plain v1 port keeps reads and dry-runs only.
            bool v1ReadOnly = true;
            int sessionTtlSec = 900;
            int sessionMaxSec = 28800;
            int debugIdleSec = 1800;
            int healthTimeoutSec = 90;
            int healthStableSec = 10;
            int maxConnections = 8;
        };
        V2Config v2;
    };

    struct RecordingTransferConfig {
        bool enabled = false;
        std::string queueFile = "/opt/modbus-gateway/data/iec103-recording-upload-queue.tsv";
        std::string workDirectory = "/opt/modbus-gateway/data/iec103-recording-upload";
        std::string curlExecutable = "curl";
        bool allowInsecureHttp = false;
        int requestTimeoutSec = 180;
        int retryBaseSec = 5;
        int retryMaxSec = 300;
    };

    bool enabled = false;
    int defaultIntervalMs = 5000;
    int minIntervalMs = 500;
    int subscriptionTtlSec = 30;
    double cpuAlertThreshold = 90.0;
    double cpuAlertRecoveryThreshold = 80.0;
    int cpuAlertConsecutiveSamples = 3;
    int cpuRecoveryConsecutiveSamples = 3;
    double memAlertThreshold = 90.0;
    double diskAlertThreshold = 90.0;
    int alertRepeatIntervalSec = 60;
    bool diagEnabled = true;
    std::size_t maxDiagOutputBytes = 16 * 1024;
    std::size_t configPullChunkBytes = 128 * 1024;
    // Config pull replaces secret JSON string values (password, token, ...) with
    // "__REDACTED__"; config apply restores them from the file on disk.
    bool configPullRedactSecrets = true;
    std::string realtimeMeterLeaseFile = "/opt/modbus-gateway/run/realtime-meter-leases.json";
    std::vector<std::string> allowedCommands = {
        "uptime",
        "free_m",
        "df_root",
        "top_once",
        "ps_gateway",
        "journal_tail",
        "systemctl_status",
        "cellular_status"
      };
      CellularConfig cellular;
      DirectMaintenanceConfig directMaintenance;
      ScadaUpperComputerSafetyConfig scadaUpperComputerSafety;
      RecordingTransferConfig recordingTransfer;
  };

struct LocalDisplayGroupConfig {
    std::string title;
    std::vector<std::uint32_t> pointIndexes;
};

struct LocalDisplayPageConfig {
    std::string pageCode = "overview";
    std::string title = "设备总览";
    std::vector<LocalDisplayGroupConfig> groups;
};

struct LocalDisplayWidgetGridConfig {
    int row = 0;
    int col = 0;
    int rowSpan = 1;
    int colSpan = 1;
};

struct LocalDisplayStateVisualConfig {
    std::string code = "UNKNOWN";
    std::string label = "未知";
    std::string color = "#AAB3BD";
    std::string image;
};

struct LocalDisplayStateConditionConfig {
    std::string meterCode;
    std::string pointCode;
    std::string pointName;
    std::uint32_t index = 0;
    std::string semanticRole;
    std::string comparison = "eq";
    std::string value;
};

struct LocalDisplayStateRuleConfig {
    std::string code;
    std::string label;
    std::string color = "#AAB3BD";
    std::string image;
    int priority = 0;
    std::string match = "all";
    std::vector<LocalDisplayStateConditionConfig> conditions;
};

struct LocalDisplayStateBindingConfig {
    std::string labelWidget;
    LocalDisplayStateVisualConfig defaultState;
    std::vector<LocalDisplayStateRuleConfig> states;
};

struct LocalDisplayWidgetConfig {
    std::string id;
    std::string type = "valueCard";
    std::string title;
    std::string text;
    std::uint32_t pointIndex = 0;
    std::vector<std::uint32_t> pointIndexes;
    std::vector<std::string> columns;
    std::string valueFormat = "number";
    double progressMaxValue = 100.0;
    LocalDisplayStateBindingConfig stateBinding;
    LocalDisplayWidgetGridConfig grid;
};

struct LocalDisplayLayoutPageConfig {
    std::string pageCode = "overview";
    std::string title = "设备总览";
    std::vector<LocalDisplayWidgetConfig> widgets;
};

struct LocalDisplayLayoutConfig {
    int version = 1;
    std::string theme = "dark";
    int columns = 12;
    std::vector<LocalDisplayLayoutPageConfig> pages;
};

struct LocalDisplayScreenLayoutConfig {
    std::string type = "grid";
    int columns = 12;
    int rowHeight = 64;
    int gap = 12;
};

struct LocalDisplayScreenConfig {
    std::string screenCode = "overview";
    std::string title = "设备总览";
    LocalDisplayScreenLayoutConfig layout;
    std::vector<LocalDisplayWidgetConfig> widgets;
};

struct LocalDisplayViewTemplateConfig {
    bool enabled = true;
    std::string html;
    std::string css;
    int refreshIntervalMs = 1000;
};

struct LocalDisplayScadaConfig {
    bool enabled = false;
    std::string projectDirectory = "/opt/modbus-gateway/scada/current";
    std::string packageFile;
    std::string nodeId;
    bool autoReload = true;
};

struct LocalDisplayConfig {
    bool enabled = false;
    std::string bindHost = "127.0.0.1";
    int port = 18080;
    int refreshIntervalMs = 500;
    std::size_t maxPointsPerFrame = 500;
    bool showOnlyConfiguredPoints = true;
    std::vector<std::string> sharedMemoryNames;
    std::vector<LocalDisplayPageConfig> pages;
    std::vector<LocalDisplayScreenConfig> screens;
    LocalDisplayLayoutConfig layout;
    LocalDisplayViewTemplateConfig viewTemplate;
    LocalDisplayScadaConfig scada;
};

struct CameraVideoConfig {
    int width = 1280;
    int height = 720;
    int fps = 15;
    std::string codec = "h264";
    int bitrateKbps = 1500;
};

struct CameraAuthConfig {
    bool enabled = false;
    std::string mode = "basic";
    std::string username;
    std::string password;
    std::string token;
    std::string tokenParam = "token";
    bool hideCredentialsInStatus = true;
};

struct CameraMediaConfig {
    std::string type = "rtsp_push";
    std::string serverUrl;
    std::string transport = "tcp";
    int reconnectIntervalMs = 5000;
    CameraAuthConfig auth;
};

struct CameraStreamConfig {
    std::string path;
    std::string publishUrl;
};

struct CameraStatusPointIndexes {
    std::uint32_t online = 0;
    std::uint32_t fps = 0;
    std::uint32_t bitrateKbps = 0;
    std::uint32_t errorCode = 0;
};

struct CameraConfig {
    std::string cameraCode;
    std::string name;
    bool enabled = true;
    std::string sourceType = "rtsp";
    std::string source;
    CameraAuthConfig sourceAuth;
    std::string command;
    CameraVideoConfig video;
    CameraStreamConfig stream;
    CameraStatusPointIndexes statusPointIndexes;
};

struct CameraServiceConfig {
    bool enabled = false;
    int statusIntervalMs = 5000;
    std::string sharedMemoryName = "gateway_point_store";
    std::string statusTopic = "edge/camera/status";
    std::string eventTopic = "edge/camera/event";
    // cameras[].command runs through /bin/sh as the service user. Default false:
    // a non-empty command is refused by CameraService, and remote config apply can
    // never introduce or change one.
    bool allowCustomCommand = false;
    CameraMediaConfig media;
    std::vector<CameraConfig> cameras;
};

struct DeviceIdentity {
    std::string schemaVersion = "1.0.0";
    std::string machineCode;
    std::string imei;
    std::string serialNumber;
    std::string model;
    std::string hardwareVersion;
    std::string firmwareVersion;
};

enum class NodeProfile { AllInOne, Ccu, Coord, StationScada };

struct NodeDeploymentManifest {
    NodeProfile profile = NodeProfile::AllInOne;
    std::string nodeProfile, stationId, nodeId, lifecycleState, approvalLedger;
    std::int64_t manifestGeneration = 0;
    std::vector<std::string> approvedUnits, allowedV2Routes, allowedConfigScopes;
    bool allowV1Listener = false, allowMqttPublisher = false;
    bool station() const { return profile != NodeProfile::AllInOne; }
};

struct AppConfig {
    std::string runtimeMode = "gateway";
    std::string identityConfigFile;
    std::vector<std::string> deviceConfigFiles;
    PointHistoryConfig pointHistory;
    TimingPolicyConfig timingPolicy;
    MqttConfig mqtt;
    MqttForwardConfig mqttForward;
    MqttDriverConfig mqttDriver;
    AlarmStoreConfig alarmStore;
    EventEngineConfig eventEngine;
    EventStoreConnectionConfig eventStore;
    ComputeEngineConfig computeEngine;
    AgcAvcConfig agcAvc;
    EmsClusterConfig emsCluster;
    OtaConfig ota;
    RealtimeConfig realtime;
    SystemMonitorConfig systemMonitor;
    LocalDisplayConfig localDisplay;
    CameraServiceConfig cameraService;
    NodeDeploymentManifest nodeDeployment;  // Optional extension; existing aggregate fields retain their order.
    std::string stationSafetyProfileSha256; // optional digest in the admitted station monitor app
};

struct DeviceConfig {
    std::string schemaVersion = "1.0.0";
    std::string machineCode;
    std::string meterCode;
    std::string deviceName;
    std::string address;
    TimingPolicyConfig timingPolicy;
    ProtocolConfig protocol;
    CollectConfig collect;
    MemoryStoreConfig memoryStore;
    NorthboundServerConfig northboundServer;
    MqttDriverConfig mqttDriver;
    EmsClusterConfig emsCluster;
    std::vector<PointDefinition> points;
    std::vector<LogicalDeviceConfig> meters;
    std::vector<StartupWriteConfig> startupWrites;
};

struct ReadTaskPoint {
    PointDefinition definition;
    int offset = 0;
};

struct ReadTask {
    int function = 3;
    int start = 0;
    int count = 0;
    std::vector<ReadTaskPoint> points;
};

struct DecodedValue {
    double value = 0.0;
    std::string text;
    std::string rawHex;
};

struct WriteValidationResult {
    bool ok = true;
    std::string message = "ok";
};

struct CommandRequest {
    std::string cmdId;
    std::string machineCode;
    std::string meterCode;
    std::string pointCode;
    double value = 0.0;
};

struct CommandResult {
    std::string cmdId;
    std::string machineCode;
    std::string meterCode;
    std::string pointCode;
    bool success = false;
    std::string message;
    std::int64_t ts = 0;
    std::uint32_t index = 0;
    double requestedValue = 0.0;
    bool verifyAttempted = false;
    bool verifyPassed = false;
    // The request reached the wire but no conclusive reply came back (timeout, mismatched reply):
    // the device may have executed it. Reported as neither success nor a plain failure; callers
    // must not retry with a new command id.
    bool outcomeUnknown = false;
    // The device accepted/executed the request but the read-back or feedback (register read-back,
    // breaker position, DI auxiliary contact) shows another value. Not a definite failure: the
    // device may have acted. Never retried automatically. success is false.
    bool feedbackMismatch = false;
    // With success: the request only reached an output or transport that gives no device
    // acknowledgement (SocketCAN: queued by the kernel; local DO: output latch set without a contact
    // feedback DI). Receipt stage writeback-submitted; never a confirmation that the device acted.
    bool submittedOnly = false;
};

struct CommandExecutionException {
    std::string message;
};

}  // namespace edge_gateway
