#include "workflow.hpp"
#include "../../../src/maintenance_v2/v2_ota.hpp"
#include "../../../src/maintenance_v2/v2_tx.hpp"
#include "edge_gateway/system_monitor_direct_maintenance_bridge.hpp"

namespace workflow {
using namespace edge_gateway::maintenance_v2;
void maintenance() {
    DirectConfig config;
    Options options;
    options.requiredHalMode = "1";
    options.helperCommand = {"/bin/sh", "/run/child"};
    options.helperLauncher = "systemd-run";
    put("/run/child", R"(set -eu
[ "$1" = --maintenance-v2-tx ] && [ "$3" = --maintenance-v2-tx-mode ] || exit 1
[ "$5" = --maintenance-v2-hal ] && [ "$6" = "$EDGE_GATEWAY_HAL" ] || exit 1
echo "$4 $6" > "/run/result-$2"
)");
    std::string error;
    int number = 0;
    for (const auto& mode : {"ota","ota-watch"}) {
        for (int manager : {-1,0,1,2}) {
            if (manager == -1) fs::remove("/run/manager");
            else put("/run/manager", std::to_string(manager));
            options.helperLauncher = manager == 2 ? "fork" : "systemd-run";
            auto id = "launch" + std::to_string(++number);
            require(TxStore(config, options).launchHelper(id, mode, &error), "未启动 " + error);
            for (int n = 0; n < 200 && get("/run/result-" + id).empty(); ++n) std::this_thread::sleep_for(10ms);
            require(get("/run/result-" + id) == std::string(mode) + " 1\n", "丢失父单元模式");
        }
    }
    setenv("EDGE_GATEWAY_HAL", "0", 1);
    put("/run/manager", "1");
    options.helperLauncher = "systemd-run";
    for (const auto& mode : {"ota","ota-watch"}) {
        auto id = "legacy" + std::to_string(++number);
        require(TxStore(config, options).launchHelper(id, mode, &error), "未启动旧模式 " + error);
        for (int n = 0; n < 200 && get("/run/result-" + id).empty(); ++n) std::this_thread::sleep_for(10ms);
        require(get("/run/result-" + id) == std::string(mode) + " 0\n", "管理器覆盖了父服务的关闭开关");
    }
    setenv("EDGE_GATEWAY_HAL", "1", 1);
    OtaJobRecord job;
    job.jobId = "task";
    job.machineCode = "GW";
    job.halMode = "1";
    OtaStore store(options);
    require(store.saveJob(job, &error), error);
    for (const auto& mode : {"ota","ota-watch"}) {
        auto run = [&] { return runTransactionHelper(config, options, "task", mode); };
        options.requiredHalMode.clear();
        require(run() == 2, "缺参数");
        options.requiredHalMode = "0";
        require(run() == 2, "降级");
        options.requiredHalMode = "1";
        unsetenv("EDGE_GATEWAY_HAL");
        require(run() == 2, "缺环境");
        setenv("EDGE_GATEWAY_HAL", "0", 1);
        require(run() == 2, "环境矛盾");
        setenv("EDGE_GATEWAY_HAL", "1", 1);
        require(!fs::exists(store.jobDirectory("task") + "/status.jsonl"), "拒绝前执行了任务");
    }
    put(store.jobDirectory("task") + "/job.json", "{\"jobId\":\"task\"}\n");
    require(runTransactionHelper(config, options, "task", "ota") == 2, "无模式历史任务");
    put(store.jobDirectory("task") + "/job.json", R"({"jobId":"task","halMode":"1","halMode":"0"})");
    require(!store.loadJob("task", &job), "任务模式重复");
}

void direct(const std::string& token) {
    DirectConfig config;
    config.otaAppConfigFile = "/run/app.json";
    config.otaStatusFile = "/run/status";
    auto query = [&] { return system_monitor_direct_maintenance::bridge::otaStatusJson(config); };
    auto history = [&](const std::string& value) {
        put(config.otaStatusFile, R"({"jobId":"job2","machineCode":"GW","stage":"completed","occurrenceId":")" +
                                  value + "\"}\n");
    };
    history("old");
    if (token.empty()) require(query().find("completed") == std::string::npos, "读取异常放行");
    put(config.otaAppConfigFile, "{\"ota\":{\"stagingDir\":\"" + staging.string() + "\"}}\n");
    auto result = query();
    require(result.find("health-check") != std::string::npos && result.find("completed") == std::string::npos,
            "空列表或错误标识放行 " + result);
    if (!token.empty()) {
        history(token);
        require(query().find("completed") != std::string::npos, "直维未展示可信终态");
        Options options;
        options.requiredHalMode = "1";
        OtaJobRecord job;
        job.jobId = "job2";
        job.version = "v2";
        job.machineCode = "GW";
        job.halMode = "1";
        OtaStore store(options);
        std::string error;
        config.otaAppConfigFile = "/run/mqtt-service.json";
        require(store.saveJob(job, &error), "维护任务未写入 " + error);
        require(runTransactionHelper(config, options, job.jobId, "ota-watch") == 0 &&
                store.loadJob(job.jobId, &job) && job.finalStage == "completed",
                "维护进程未读取受保护的成功证明");
    }
}
}
