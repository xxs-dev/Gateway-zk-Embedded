#pragma once

// 仅由 v2_tx.cpp 包含。助手启动和中断恢复共用同一套模式传递和进程检查。
#ifdef EDGE_GATEWAY_ENABLE_HAL_INTEGRATION
#include "edge_gateway/hal/bridge/startup.hpp"
#endif
#include "v2_tx.hpp"
#include "v2_files.hpp"
#include "v2_process.hpp"
#include <cctype>
#include <chrono>
#include <fstream>
#include <iostream>
#ifndef _WIN32
#include <time.h>
#endif

namespace edge_gateway::maintenance_v2 {
namespace {
std::string trim(const std::string& s) {
    std::size_t b = 0;
    std::size_t e = s.size();
    while (b < e && std::isspace(static_cast<unsigned char>(s[b]))) ++b;
    while (e > b && std::isspace(static_cast<unsigned char>(s[e - 1]))) --e;
    return s.substr(b, e - b);
}

std::string currentBootId() {
    static const std::string id = [] {
        std::ifstream in("/proc/sys/kernel/random/boot_id");
        std::string line;
        std::getline(in, line);
        return trim(line);
    }();
    return id;
}

// 优先用包含休眠时间的启动时钟计算助手是否超时。
std::int64_t monoNowMs() {
#if defined(CLOCK_BOOTTIME)
    timespec ts {};
    if (::clock_gettime(CLOCK_BOOTTIME, &ts) == 0) return static_cast<std::int64_t>(ts.tv_sec) * 1000 + ts.tv_nsec / 1000000;
#endif
    return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

}

bool transactionStale(const Transaction& tx, std::int64_t graceMs) {
    const auto boot = currentBootId();
    if (!tx.savedBootId.empty() && !boot.empty()) {
        if (tx.savedBootId != boot) return true;  // 重启后旧助手已退出。
        return monoNowMs() - tx.savedMonoMs >= graceMs;
    }
    const auto delta = nowMs() - tx.updatedAt;  // 旧日志只保存了系统时间。
    return delta >= graceMs || delta <= -graceMs;
}

bool TxStore::helperRunning(const std::string& id) const {
    FileLock lock(directory(id) + "/lock", false);
    return !lock.locked();
}

bool TxStore::launchHelper(const std::string& id, const std::string& mode, std::string* error) const {
    if (options_.helperCommand.empty()) {
        *error = "no helper command configured";
        return false;
    }
    std::vector<std::string> argv = options_.helperCommand;
    argv.push_back("--maintenance-v2-tx");
    argv.push_back(id);
    argv.push_back("--maintenance-v2-tx-mode");
    argv.push_back(mode);
#ifdef EDGE_GATEWAY_ENABLE_HAL_INTEGRATION
    std::string setting;
    if (mode == "ota" || mode == "ota-watch") {
        const std::string value = hal::bridge::enabled() ? "1" : "0";
        setting = "EDGE_GATEWAY_HAL=" + value;
        argv.insert(argv.end(), {"--maintenance-v2-hal", value});
    }
#endif
    std::string systemdRun;
    const bool useSystemd = options_.helperLauncher == "systemd-run" ||
                            (options_.helperLauncher == "auto" && systemdRunning() && findExecutable("systemd-run", &systemdRun));
    if (useSystemd) {
        if (systemdRun.empty() && !findExecutable("systemd-run", &systemdRun)) {
            *error = "systemd-run not found";
            return false;
        }
        std::string unit = "gz-maint-v2-" + mode + "-" + id;
        for (auto& c : unit) {
            if (!(std::isalnum(static_cast<unsigned char>(c)) || c == '-')) c = '-';
        }
        std::vector<std::string> wrapped = {systemdRun, "--unit=" + unit + "-" + std::to_string(nowMs() % 100000), "--collect", "--quiet",
                                            "--property=TimeoutStopSec=30", "--"};
#ifdef EDGE_GATEWAY_ENABLE_HAL_INTEGRATION
        if (!setting.empty()) wrapped.insert(wrapped.end() - 1, "--setenv=" + setting);
#endif
        wrapped.insert(wrapped.end(), argv.begin(), argv.end());
        const auto r = runCommand(wrapped, 30000, 4096);
        if (r.exitCode != 0) {
            *error = "systemd-run failed: " + trim(r.output).substr(0, 300);
            return false;
        }
        return true;
    }
#ifdef EDGE_GATEWAY_ENABLE_HAL_INTEGRATION
    if (!setting.empty()) argv.insert(argv.begin(), {"/usr/bin/env", setting});
#endif
    return spawnDetached(argv, error);
}

int recoverInterruptedTransactions(const TxStore& store) {
    int open = 0;
    for (const auto& id : store.ids()) {
        Transaction tx;
        if (!store.load(id, &tx)) continue;
        const bool pendingRestart = tx.state == "rolled-back" && (tx.rollbackServices == "pending" || tx.rollbackServices == "restarting");
        if (tx.finished() && !pendingRestart) continue;
        ++open;
        if (!transactionStale(tx, 15000) || store.helperRunning(id)) continue;
        std::string error;
        if (!store.launchHelper(id, pendingRestart ? "restart" : "recover", &error)) {
            std::cerr << "maintenance v2: cannot recover " << id << ": " << error << std::endl;
        }
    }
    return open;
}

}
