#pragma once

// Direct maintenance channel v2 (HTTPS, pinned device certificate, session
// tokens, platform-signed field tickets, journaled config transactions with
// health check and automatic rollback, controlled point writes with dry-run,
// hash-chained device audit). Runs inside SystemMonitor next to v1.
//
// Material directory (root only, not part of config snapshot/apply):
//   server.crt / server.key        device certificate (ECDSA P-256, CN = machine code)
//   trusted-ticket-keys.json       platform Ed25519 keys trusted for field tickets
// State directory:
//   sessions.json, used-tickets.json, audit.jsonl, debug-mode.json, transactions/<id>/, ota/

#include <ostream>
#include <functional>
#include <string>
#include <vector>

#include "edge_gateway/models.hpp"
namespace edge_gateway { struct StationSafetyHealth; }

namespace edge_gateway {
namespace maintenance_v2 {

struct Options {
    std::string materialDirectory = "/opt/modbus-gateway/config/maintenance-v2";
    std::string stateDirectory = "/opt/modbus-gateway/data/maintenance-v2";
    // Empty: systemd ("gateway-services.sh list", "systemctl is-active", "systemctl restart gateway-services.service").
    // Otherwise an executable called as "<cmd> list | state <unit> | restart" (tests).
    std::string servicesCommand;
    // argv prefix that re-runs this program for a transaction helper; the server
    // appends "--maintenance-v2-tx <id> --maintenance-v2-tx-mode <mode>".
    std::vector<std::string> helperCommand;
    // "auto": systemd-run when systemd is running, otherwise a detached child.
    std::string helperLauncher = "auto";
    // GET /logs: journalctl (found on PATH when empty). Tests point it at a fake.
    std::string journalCommand;
    int controlBatchDeadlineMs = 6000;  // Below deployed clients' 8000 ms request timeout.
    int controlPointMinWaitMs = 500;    // Do not submit another point below this remaining budget.
    // The isolated integration fixture supplies a local adapter. There is no CLI/config override.
    std::vector<std::string> stationGuardCommand = {"/usr/bin/python3", "-I", "-B", "/opt/modbus-gateway/bin/runtime-upgrade-guard.py"};
    std::function<std::string()> stationTimeDiagnostic; // read-only, present only for a station monitor
    std::function<StationSafetyHealth()> stationSafety; // typed values only: no raw diagnostics in HTTP
    NodeDeploymentManifest stationPolicy; // Verified before SystemMonitor opens sockets.
};

using DirectConfig = SystemMonitorConfig::DirectMaintenanceConfig;

// Blocks until requestStop(). Returns non-zero when the server cannot start.
int run(const DirectConfig& config, const Options& options);
void requestStop();

// `SystemMonitor --init-maintenance-tls`: creates the device certificate when
// missing (idempotent) and prints "fingerprint=AA:BB:..." (or "unsupported=1").
int initTls(const DirectConfig& config, const Options& options, std::ostream& out, std::ostream& err);

// Helper process (mode: apply | restart | recover for config transactions; ota | ota-watch for OTA jobs).
int runTransactionHelper(const DirectConfig& config, const Options& options, const std::string& transactionId, const std::string& mode);

}  // namespace maintenance_v2
}  // namespace edge_gateway
