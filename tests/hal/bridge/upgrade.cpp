#include "workflow.hpp"
#include <future>
#include <sys/wait.h>
#include "edge_gateway/system_monitor_direct_maintenance_bridge.hpp"

namespace edge_gateway::system_monitor_direct_maintenance::bridge {
std::string submitForTest(const Config&, const std::string&);
}

namespace workflow {
namespace {
const fs::path bin = "/opt/modbus-gateway/bin";
const std::string can = "can-driver@bus.service", dio = "dio-driver@io.service";

OtaRequest package(int order, const std::string& id, const std::string& machine = "GW") {
    const auto source = "v" + std::to_string(order - 1);
    const auto target = "v" + std::to_string(order);
    fs::create_directory("/run/package-" + id);
    const auto directory = "/run/package-" + id;
    put(directory + "/payload", id);
    put(directory + "/manifest.json", R"({"files":[{"path":"payload","target":"/opt/modbus-gateway/config/probe","sha256":")" +
        sha256Hex(id) + R"("}],"restart":{"services":["can-driver@bus.service","dio-driver@io.service"]}})");
    if (id.find("clean") == 0 || id == "partial") {
        auto manifest = get(directory + "/manifest.json");
        if (id.find("clean") == 0) manifest.insert(1,
            R"("cleanBeforeApply":[{"target":"/opt/modbus-gateway/config/runtime/tls","patterns":["*.conf"]}],)");
        else manifest.insert(manifest.find("],"),
            R"(,{"path":"payload","target":"/opt/modbus-gateway/config/second"})");
        put(directory + "/manifest.json", manifest);
    }
    auto archive = directory + ".tar.gz";
    command("tar -C " + directory + " -czf " + archive + " manifest.json payload");
    OtaRequest job;
    job.jobId = id;
    job.machineCode = machine;
    job.version = target;
    job.packageType = "full";
    job.artifactUrl = archive;
    job.size = fs::file_size(archive);
    job.sha256 = sha256Hex(get(archive));
    put(directory + "/descriptor", OtaService::signatureDescriptor(job, machine));
    command("openssl dgst -sha256 -sign /run/sign.key " + directory + "/descriptor | openssl base64 -A > " +
            directory + "/signature");
    job.signature = get(directory + "/signature");
    put(etc / ("package-" + job.sha256 + ".conf"), "sha256=" + job.sha256 + "\npackage=board-bound\n");
    put(etc / ("approval-" + id + ".conf"), board +
        "job=" + id + "\nmachine=" + machine + "\nprofileSha256=" + sha256Hex(get(etc / "profile.json")) +
        "\nsha256=" + job.sha256 + "\nsource=" + source + "\nsourceOrder=" + std::to_string(order - 1) +
        "\ntarget=" + target + "\ntargetOrder=" + std::to_string(order) +
        "\nlayout=/opt/modbus-gateway\napprovalId=ap-" + id +
        "\napproved=yes\nstage=ota\nmode=all-in-one\nrole=legacy\nindependent=yes\npackage=board-bound\n"
        "revision=4\nservices=" + units + "\npackageType=full\nsize=" + std::to_string(job.size) +
        "\npreservesGuard=yes\nprivilegedChannelBlocked=yes\nlegacyInventory=no\nclassifiedLegacy=yes\n"
        "publicKeySha256=" + sha256Hex(get("/etc/modbus-gateway/ota.pub")) +
        "\napplySha256=" + sha256Hex(get(bin / "ota-apply.sh")) +
        "\nrollbackSha256=" + sha256Hex(get(bin / "ota-rollback.sh")) +
        "\nguardSha256=" + sha256Hex(get(bin / "runtime-upgrade-guard.py")) +
        "\ninstallerSha256=" + sha256Hex(get(bin / "ota-hal-install.py")) +
        "\nownerSha256=" + sha256Hex(get(bin / "HalOtaOwner")) +
        "\nhealthSha256=" + sha256Hex(get(bin / "ota-health-result.py")) + "\n");
    return job;
}

void runtime(int order) {
    fs::create_directories("/run/gateway-station");
    for (const auto& unit : {can,dio}) put("/run/id-" + unit, std::string(32, 'a' + order));
    auto until = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count() + 58000;
    put("/run/gateway-station/time.conf", "validUntilMs=" + std::to_string(until) + "\n");
}

void ready(const OtaRequest& job, const std::string& token, int order, bool old = false) {
    for (const auto& unit : {can,dio}) {
        const std::string previous(32, 'a' + order - 1), current(32, 'a' + order);
        require(get("/run/id-" + unit) == current, "实际重启未产生预期代次");
        auto issued = get("/run/issued-" + unit);
        require(issued.find("token=" + token + "\n") != std::string::npos &&
                issued.find("job=" + job.jobId + "\n") != std::string::npos, "重启未关联任务");
        if (old) issued.replace(issued.find("invocation=" + current) + 11, current.size(), previous);
        put("/run/gateway-station/ready-" + unit, issued);
    }
}

void execute(OtaService& service, const OtaRequest& request, std::function<void(const OtaStatus&)> observe = {}) {
    OtaReply reply;
    OtaStatus status;
    service.execute(request, request.machineCode, 100, &reply, &status, observe);
    require(status.stage == "applying" || status.stage == "health-check", "提前完成 " + status.message);
}

void waitForHealth(const OtaRequest& job) {
    auto file = staging / ("health_" + job.jobId + ".txt");
    for (int i = 0; i < 500 && !fs::exists(file); ++i) std::this_thread::sleep_for(20ms);
    require(fs::exists(file), "没有脚本健康结果 " + get(staging / "upgrade_history.log") + get("/run/async-log"));
    File writer(open((staging / ("ota_job_" + job.jobId + ".lock")).c_str(), O_RDWR));
    for (int n = 0; n < 200; ++n) {
        if (!flock(writer.number, LOCK_EX | LOCK_NB)) return;
        std::this_thread::sleep_for(10ms);
    }
    throw std::runtime_error("脚本写入端仍在运行");
}

void preflight(OtaService& service, const OtaConfig& config) {
    const std::string token = "22222222-2222-2222-2222-222222222222";
    put(staging / "ota_job_historical.json",
        R"({"format":"ota-job-v1","jobId":"historical","machineCode":"GW","version":"v0","artifactPath":"a","previousVersion":"v0","token":")" +
        token + "\"}\n");
    put(staging / "ota_final_historical.txt", "jobId=historical\ntoken=" + token + "\nstatus=completed\n");
    require(service.loadFinalStatuses().empty(), "旧版成功未隔离");
    auto bad = package(2, "bad");
    auto approval = etc / "approval-bad.conf";
    auto data = get(approval);
    put(approval, std::string(data).replace(data.find("targetOrder=2"), 13, "targetOrder=02"));
    denied([&] { OtaHalBridge::validateEntry(config, bad); }, "数字字段无效 targetOrder");
    put(approval, data);
    auto unsupported = bad;
    unsupported.packageType = "scada";
    denied([&] { OtaHalBridge::validateEntry(config, unsupported); }, "包型");
    put(approval, std::string(data).replace(data.find(units), units.size(), "gateway-services.service"));
    denied([&] { execute(service, bad); }, "服务");
    put(approval, std::string(data).replace(data.find("source=v1"), 9, "source=v0"));
    denied([&] { execute(service, bad); }, "来源版本");
    put(approval, data);
    put(etc / ("package-" + bad.sha256 + ".conf"), "sha256=" + bad.sha256 + "\npackage=original-legacy\n");
    denied([&] { execute(service, bad); }, "分类");
    require(!fs::exists(staging / "ota_job_bad.json") && !fs::exists(staging / "ota_active_job.txt") &&
            !fs::exists("/run/restarts"), "预检拒绝却下发");
}

void concurrent(OtaService& service, const OtaRequest& job) {
    const auto other = package(2, "race");
    std::promise<void> waiting, proceed;
    auto second = std::async(std::launch::async, [&] {
        denied([&] { execute(service, other, [&](const OtaStatus& status) {
            if (status.stage == "verifying") {
                waiting.set_value();
                proceed.get_future().wait();
            }
        }); }, "上次安装仍受限");
    });
    if (waiting.get_future().wait_for(15s) != std::future_status::ready) {
        proceed.set_value();
        second.get();
        throw std::runtime_error("第二任务未下载");
    }
    int count = 0;
    const auto script = get(bin / "ota-apply.sh");
    try {
        execute(service, job, [&](const OtaStatus& status) {
            if (status.stage != "applying" || status.message != "running apply script") return;
            put(bin / "ota-apply.sh", "touch /run/wrong-script\nexit 1\n");
            for (const auto& path : fs::directory_iterator("/opt/modbus-gateway/ota/downloads")) {
                auto file = path.path() / "v2.tar.gz";
                if (fs::exists(file)) {
                    ++count;
                    if (sha256Hex(get(file)) == job.sha256) put(file, get(other.artifactUrl));
                }
            }
        });
    } catch (...) { proceed.set_value(); throw; }
    put(bin / "ota-apply.sh", script);
    proceed.set_value();
    second.get();
    require(count == 2 && !fs::exists("/run/wrong-script"), "同版本下载或脚本未隔离");
    require(get("/opt/modbus-gateway/config/probe") == job.jobId &&
            sha256Hex(get(staging / job.jobId / "v2.tar.gz")) == job.sha256, "实际安装字节与验签不一致");
}
}

void legacyRollback(OtaConfig config, const OtaRequest& next) {
    auto previous = package(2, "original");
    const auto target = "/opt/modbus-gateway/config/probe";
    put(target,"old");
    put("/run/old","yes");
    put("/run/unhealthy","yes");
    setenv("EDGE_GATEWAY_HAL","0",1);
    auto old = config;
    old.applyScript = "/opt/legacy/ota-apply.sh";
    old.rollbackScript = "/opt/legacy/ota-rollback.sh";
    OtaService legacy(old);
    execute(legacy,previous);
    waitForHealth(previous);
    legacy.reconcilePendingJobs();
    const auto folder = staging / "original";
    const auto pending = folder / "health_pending.txt";
    const auto bytes = get(pending);
    const auto id = Fields(bytes).at("token");
    const auto archived = staging / (".legacy-rollback-" + records::key("original", id));
    const auto audit = staging / "legacy-rollback-original.conf";
    require(get(target) == "old" && get(staging / "ota_final_original.txt").find("status=failed") != std::string::npos &&
            get(staging / "health_original.txt").find("succeeded") != std::string::npos &&
            fs::exists(folder / "restart_later.sh") && fs::exists(staging / "rollback_original_proof.txt") &&
            !fs::exists(staging / "ota-in-progress"), "原版异步回退未完成 " + get(staging / "upgrade_history.log"));
    fs::remove("/run/old");
    fs::remove("/run/unhealthy");
    setenv("EDGE_GATEWAY_HAL","1",1);
    OtaService service(config);
    std::string error;
    for (auto field : {"jobId=", "version=", "token="}) {
        auto changed = bytes;
        put(pending, changed.insert(changed.find(field) + std::string(field).size(),"x"));
        require(!service.validateRequest(next,&error) && !fs::exists(audit) && fs::exists(pending),
                "冲突待验收材料未阻断");
    }
    put(pending,bytes);
    File lock(open((staging / "ota_job_original.lock").c_str(), O_RDWR));
    require(lock && !flock(lock.number, LOCK_EX | LOCK_NB) && !service.validateRequest(next,&error) &&
            !fs::exists(audit), "租约未释放时错误归档");
    lock = File();
    const bool accepted = service.validateRequest(next,&error);
    require(accepted && fs::exists(audit) && !fs::exists(folder) && get(archived / "health_pending.txt") == bytes,
            "未完成旧回退迁移 " + error);
    const auto replay = service.loadPendingStatuses();
    require(std::any_of(replay.begin(),replay.end(),[&](const auto& row) {
        return row.jobId == "original" && row.stage == "failed" && row.occurrenceId == id;
    }), "旧终态未重放");
    service.clearPendingStatuses();
    require(service.loadPendingStatuses().empty(), "旧终态未清理");
    execute(service,next);
    waitForHealth(next);
    require(get(target) == next.jobId && get(staging / "health_recovered.txt").find("healthy") != std::string::npos,
            "签名下发未成功");
}

void upgrade(const std::string& name) {
    OtaConfig config;
    config.enabled = true;
    config.minFreeBytes = 0;
    config.upgradeTimeoutSec = 30;
    if (name == "retry_writer") {
        config.downloadRetryCount = 3;
        config.downloadRetryBackoffMs = 0;
    }
    OtaService service(config);
    checked(LinuxLedger{root.string(), {}}.initialize());
    put(root / "confirmed.conf", records::body({"v1",1}, "chip01", "factory"));
    runtime(1);
    if (name == "legacy_rollback") {
        legacyRollback(config, package(2, "recovered"));
        return;
    }
    if (name == "direct_machine") {
        namespace api = system_monitor_direct_maintenance::bridge;
        api::Config settings;
        settings.identityConfigFile = "/run/identity";
        settings.otaAppConfigFile = "/run/mqtt-service.json";
        settings.otaStatusFile = "/run/status";
        put(settings.identityConfigFile, R"({"machineCode":"GW/01"})");
        const auto job = package(2, "direct2");
        auto body = R"({"jobId":"direct2","packageType":"full","version":"v2","artifactUrl":")" +
            job.artifactUrl + R"(","sha256":")" + job.sha256 + R"(","signature":")" + job.signature +
            R"(","size":)" + std::to_string(job.size) + "}";
        const auto approval = get(etc / "approval-direct2.conf");
        for (int mode : {-1, 0}) {
            if (mode < 0) unsetenv("EDGE_GATEWAY_HAL");
            else setenv("EDGE_GATEWAY_HAL", "0", 1);
            for (bool explicitCode : {false, true}) {
                auto request = body;
                if (explicitCode) request.insert(1, R"("machineCode":"GW/01",)");
                auto response = api::submitForTest(settings, request);
                require(response.find("400 Bad Request") != std::string::npos &&
                        response.find("invalid machineCode") != std::string::npos, "非法本机码未同步拒绝 " + response);
            }
        }
        setenv("EDGE_GATEWAY_HAL", "1", 1);
        put(settings.identityConfigFile, R"({"machineCode":"GW"})");
        require(api::submitForTest(settings, body).find("400 Bad Request") != std::string::npos,
                "开启时放过缺失的请求机器码");
        require(fs::is_empty(staging) && fs::is_empty(config.downloadDir) && !fs::exists(settings.otaStatusFile) &&
                !fs::exists("/run/launch") && !fs::exists("/run/restarts") && get(etc / "approval-direct2.conf") == approval,
                "非法直维请求有副作用");
        return;
    }
    if (name.find("scada_ticket_") == 0 || name.find("scada_mode_") == 0 || name == "scada_ids" ||
        name.find("scada_sync_") == 0 || name.find("scada_path_") == 0 || name == "scada_renamed" ||
        name.find("scada_key_") == 0 || name.find("scada_failed_") == 0 || name.find("scada_download_") == 0 ||
        name == "scada_admissions" || name == "scada_swap") {
        legacyJobs(name, config, package(2, "recovered"));
        return;
    }
    if (name == "fallback") put("/run/fallback", "yes");
    if (name == "journal" || name == "downloads" || name == "legacy_v2" || name.find("scada_") == 0) {
        recoveryCases(name, config, package(2, "recovered"));
        return;
    }
    if (name == "history") {
        preflight(service, config);
        auto refused = package(2, "refused");
        denied([&] { execute(service, refused, [](const OtaStatus& status) {
            if (status.stage == "applying") put("/run/id-" + can, std::string(32, 'd'));
        }); }, "下发前服务已重启");
        require(get(staging / "health_refused.txt").find("unchanged") != std::string::npos &&
                get(staging / "ota_final_refused.txt").find("status=failed") != std::string::npos &&
                !fs::exists("/run/restarts"), "未执行的任务没有安全终结");
        runtime(1);
    }
    auto completed = [&] {
        size_t count = 0;
        for (const auto& row : service.loadFinalStatuses()) if (row.stage == "completed") ++count;
        return count;
    };
    const fs::path target = "/opt/modbus-gateway/config/probe";
    auto wait = [&](const fs::path& file, const std::string& part = "") {
        for (int i = 0; i < 1500; ++i) {
            if (fs::exists(file) && get(file).find(part) != std::string::npos) return;
            std::this_thread::sleep_for(20ms);
        }
        throw std::runtime_error("等待超时 " + file.string() + " " + get(file) + get("/run/async-log"));
    };
    auto blocked = [&] {
        const auto count = get("/run/restarts");
        command("python3 -IB /opt/modbus-gateway/bin/runtime-upgrade-guard.py hal-unit can-driver@bus.service"
                " >/run/start-log 2>&1; test $? = 2 && grep -q 'HAL pending transaction' /run/start-log");
        require(fs::exists(root / "hal-pending") && !completed() && service.installedVersion() == "v1",
                "未决状态或版本错误");
        for (const std::string mode : {"0","1"}) {
            for (const std::string script : {"gateway-services.sh start","gateway-health-watchdog.sh check",
                                             "ota-rollback.sh --recover-interrupted"}) {
                auto reason = script.find("rollback") != std::string::npos && mode == "1" ?
                    "HAL recovery approval required" : "HAL pending transaction";
                command("EDGE_GATEWAY_HAL=" + mode + " sh /opt/modbus-gateway/bin/" + script +
                        " >/run/guard-log 2>&1; test $? = 1 && grep -Fq '" + reason + "' /run/guard-log");
            }
        }
        require(get("/run/restarts") == count && !fs::exists(staging / "rollback_job2.txt"), "未决时发生重启或回退");
    };
    if (name == "direct_alone" || name == "direct_opposite" || name == "direct_restart") {
        const auto job = package(2, "direct2");
        put("/run/auto", "yes");
        if (name == "direct_opposite") put("/run/manager", "0");
        if (name == "direct_restart") put("/run/hold", "1");
        auto pid = fork();
        require(pid >= 0, "无法启动发起进程");
        if (!pid) {
            namespace api = system_monitor_direct_maintenance::bridge;
            api::Config settings;
            settings.identityConfigFile = "/run/identity";
            settings.otaAppConfigFile = "/run/mqtt-service.json";
            settings.otaStatusFile = "/run/status";
            put(settings.identityConfigFile, R"({"machineCode":"GW"})");
            auto body = R"({"jobId":"direct2","machineCode":"GW","packageType":"full","version":"v2","artifactUrl":")" +
                job.artifactUrl + R"(","sha256":")" + job.sha256 + R"(","signature":")" + job.signature +
                R"(","size":)" + std::to_string(job.size) + "}";
            auto response = api::submitForTest(settings, body);
            // 等响应全部写完再通知父进程，避免把刚创建的空文件当成拒绝结果。
            put("/run/response.tmp", response);
            fs::rename("/run/response.tmp", "/run/response");
            if (response.find("202 Accepted") == std::string::npos) _exit(1);
            while (!fs::exists(staging / "ota_final_direct2.txt")) std::this_thread::sleep_for(10ms);
            _exit(0);
        }
        wait("/run/response");
        const auto response = get("/run/response");
        require(response.find("202 Accepted") != std::string::npos, "直维未受理 " + response);
        int result = 0;
        if (name == "direct_restart") {
            wait("/run/waiting");
            require(!kill(pid,SIGKILL) && waitpid(pid,&result,0) == pid && WIFSIGNALED(result), "未模拟发起进程退出");
            fs::remove("/run/hold");
        }
        if (name == "direct_opposite") {
            auto mqtt = fork();
            require(mqtt >= 0, "异模式 MQTT 启动失败");
            if (!mqtt) { oppositeMqtt(config); _exit(0); }
            require(waitpid(mqtt,&result,0) == mqtt && result == 0, "异模式 MQTT 退出异常");
        }
        wait(staging / "ota_final_direct2.txt","status=completed");
        wait("/run/exit", "watch 0");
        if (name != "direct_restart")
            require(waitpid(pid,&result,0) == pid && result == 0, "直维发起进程异常");
        auto next = package(3,"next");
        std::string error;
        bool accepted = service.validateRequest(next,&error);
        require(accepted && service.installedVersion() == "v2" && get("/run/launch") ==
                "systemd-run 1 watch\nsystemd-run 1 restart\n" && get("/run/restarts") == can + "\n" + dio + "\n",
                "独立验收未结案 " + error + get("/run/launch"));
        return;
    }
    if (name == "parent" || name == "async_generation") {
        auto job = package(2,"interrupted");
        if (name == "parent") {
            auto pid = fork();
            require(pid >= 0, "无法建立父进程");
            if (!pid) {
                put("/run/parent", std::to_string(getpid()));
                execute(service, job);
                _exit(2);
            }
            int status = 0;
            require(waitpid(pid,&status,0) == pid && WIFSIGNALED(status) && WTERMSIG(status) == SIGKILL,
                    "未杀死发起进程");
        } else {
            put("/run/async-change","yes");
            execute(service,job);
            wait("/run/exit","restart 1");
            blocked();
        }
        auto id = records::key(job.jobId, Fields(get(staging / "ota_active_job.txt")).at("token"));
        wait(staging / ("ota_refusal_" + id),name == "parent" ? "lock replaced binding.conf" : "material changed binding.conf");
        require(!fs::exists("/run/lost-lock") && !fs::exists("/run/restarts") &&
                (name == "parent" ? !fs::exists(target) : get(target) == job.jobId), "交接期间失锁、越权复制或重启");
        return;
    }
    if (name == "partial" || name == "cleared" || name == "before_witness") {
        if (name != "before_witness") {
            // 仅给独立挂载内的副本插入进程退出点，审批仍固定实际执行的脚本。
            auto file = bin / "ota-hal-install.py";
            auto code = get(file);
            auto pos = name == "partial" ? code.find("\n    launch('restart'") : code.find("\n    run(health,");
            code.insert(pos, name == "partial" ? "\n        os._exit(99)" : "\n    os._exit(99)");
            put(file, code);
        }
        auto job = package(2,name);
        execute(service,job);
        if (name == "partial") require(get(target) == name && !fs::exists(target.parent_path() / "second") &&
                fs::exists(staging / "ota-in-progress") && !fs::exists("/run/restarts"), "未在复制中途退出");
        else {
            if (name == "cleared") wait("/run/exit","restart 99");
            else waitForHealth(job);
            require(!fs::exists(staging / "ota-in-progress") && fs::exists(staging / ("health_" + name + ".txt")) ==
                    (name == "before_witness"), "中断位置错误");
        }
        blocked();
        return;
    }
    if (name == "staging_promote") {
        const auto first = package(2,"cleanbefore");
        stopDiscard(service,first,true);
        const auto id = records::key(first.jobId,Fields(get(staging / "ota_active_job.txt")).at("token"));
        const auto work = staging / first.jobId, journal = root / ("discard-" + id);
        const auto backup = fs::path("/opt/modbus-gateway/ota/backup/cleanbefore/v2.tar.gz");
        const auto payload = work / "payload/payload";
        require(get(staging / "ota_final_cleanbefore.txt").find("status=failed") != std::string::npos &&
                get(staging / "ota_reconcile_cleanbefore.json").find("delivery-pending") != std::string::npos &&
                get(payload) == first.jobId && !fs::exists(journal), "未在首次发布清理清单前退出");
        const auto next = package(2,"promote");
        execute(service,next);
        waitForHealth(next);
        const auto token = Fields(get(staging / "ota_active_job.txt")).at("token");
        service.reconcilePendingJobs();
        require(fs::exists(root / "hal-pending") && fs::exists(root / ("unchanged-" + id)) &&
                !fs::exists(journal) && fs::exists(payload), "未决期间误删或缺少原任务证明");
        ready(next,token,2);
        service.reconcileJob(next.jobId,next.machineCode,token);
        const auto current = get(root / "confirmed.conf");
        require(service.installedVersion() == "v2" && current == records::body({"v2",2},"chip01",records::key(next.jobId,token)) &&
                !fs::exists(root / "hal-pending") && !fs::exists(journal) && fs::exists(payload), "下一任务未独立晋升");
        for (auto marker : {"plan-", "permit-", "unchanged-"}) {
            const auto file = root / (marker + id);
            const auto old = get(file);
            put(file,"wrong");
            service.reconcilePendingJobs();
            require(!fs::exists(journal) && get(payload) == first.jobId, "证据异常时仍清理了副本");
            if (old.empty()) fs::remove(file);
            else put(file,old);
        }
        put(work / "review","keep");
        service.reconcilePendingJobs();
        require(get(work / "review") == "keep" && get(payload) == first.jobId, "未知材料未保留");
        fs::remove(work / "review");
        put(payload,"X" + first.jobId.substr(1));
        service.reconcilePendingJobs();
        require(get(payload) == "X" + first.jobId.substr(1) && !fs::exists(journal), "同长改写未保留");
        put(payload,first.jobId);
        const auto free = fs::space(staging).available;
        service.reconcilePendingJobs();
        service.reconcilePendingJobs();
        require(!fs::exists(work) && !fs::exists(journal) && fs::space(staging).available > free &&
                get(root / "confirmed.conf") == current && service.installedVersion() == "v2" &&
                sha256Hex(get(backup)) == first.sha256, "跨版本未释放空间或损坏备份和新指针");
        return;
    }
    if (name == "staging_resume") {
        auto installer = bin / "ota-hal-install.py";
        auto original = get(installer), modified = original;
        modified.insert(modified.find("\n    for dst, previous in old.items():", modified.find("    write(ledger / (identity + '-restart_services.txt')")),
                        "\n    os._exit(99)");
        put(installer, modified);
        auto job = package(2,"afterlist");
        denied([&]{execute(service,job);},"等待受限核账");
        const auto first = records::key(job.jobId,Fields(get(staging / "ota_active_job.txt")).at("token"));
        require(fs::exists(root / (first + "-restart_services.txt")) && !fs::exists(root / ("plan-" + first)) &&
                !fs::exists(staging / job.jobId) && get(staging / "health_afterlist.txt").find("unchanged") != std::string::npos,
                "写完清单退出后副本未清理");
        put(installer,original);
        const auto interrupted = package(2,"cleanstop");
        stopDiscard(service,interrupted);
        const auto key = records::key(interrupted.jobId, Fields(get(staging / "ota_active_job.txt")).at("token"));
        const auto work = staging / interrupted.jobId, journal = root / ("discard-" + key);
        const auto backup = fs::path("/opt/modbus-gateway/ota/backup/cleanstop/v2.tar.gz");
        std::vector<fs::path> remaining;
        for (auto& item : fs::recursive_directory_iterator(work))
            if (item.is_regular_file()) remaining.push_back(item.path());
        require(remaining.size() == 2 && !get(journal).empty() && get(staging / "ota_final_cleanstop.txt").find("failed") !=
                std::string::npos, "未在终态和部分删除之后退出");
        put(work / "review.txt","manual");
        service.reconcilePendingJobs();
        require(get(work / "review.txt") == "manual" && fs::exists(remaining.back()), "续删时误删异物");
        fs::remove(work / "review.txt");
        const auto copy = remaining.front();
        auto bytes = get(copy), altered = bytes;
        altered[0] ^= 1;
        put(copy,altered);
        auto next = package(2,"cleannext");
        denied([&]{execute(service,next);},"TLS cleanup requires orchestration");
        require(get(copy) == altered && fs::exists(remaining.back()) && fs::exists(journal) &&
                !fs::exists(staging / next.jobId), "跨任务清理没有隔离等长改写");
        put(copy,bytes);
        const auto free = fs::space(staging).available;
        const auto originalJournal = get(journal);
        service.reconcilePendingJobs();
        require(!fs::exists(work) && !fs::exists(journal), "续删未清空副本和清单");
        put(journal,originalJournal);
        service.reconcilePendingJobs();
        service.reconcilePendingJobs();
        require(!fs::exists(work) && !fs::exists(journal) && fs::space(staging).available > free &&
                sha256Hex(get(backup)) == interrupted.sha256 && get(staging / "ota_active_job.txt").find("cleannext") !=
                std::string::npos && !fs::exists("/run/restarts"),"未回收剩余副本或损坏备份与其他任务");
        return;
    }
    if (name == "staging_limit") {
        fs::create_directories(staging / "unknown");
        fs::create_directories(staging / "pending");
        put(staging / "unknown/file","留存");
        put(staging / "pending/health_pending.txt","待核账");
        const auto space = fs::space(staging).available;
        for (int i = 0; i < 5; ++i) {
            const auto id = "clean" + std::to_string(i);
            auto job = package(2,id);
            denied([&]{execute(service,job);},"TLS cleanup requires orchestration");
            service.reconcilePendingJobs();
            require(get(staging / ("health_" + id + ".txt")).find("unchanged") != std::string::npos &&
                    !fs::exists(staging / id) && fs::exists("/opt/modbus-gateway/ota/backup/" + id + "/v2.tar.gz"),
                    "已证实未变更的工作目录未回收或误删备份 " + id);
        }
        auto installer = bin / "ota-hal-install.py";
        const auto original = get(installer);
        auto modified = original;
        modified.insert(modified.find("    targets, old, services = plan("),
            "    write(work / 'review.txt', b'manual')\n");
        put(installer,modified);
        auto review = package(2,"cleanreview");
        denied([&]{execute(service,review);},"TLS cleanup requires orchestration");
        put(installer,original);
        service.reconcilePendingJobs();
        require(get(staging / "cleanreview/review.txt") == "manual" &&
                fs::exists(staging / "cleanreview/payload/manifest.json"), "误删混有待审资料的目录");
        modified = original;
        modified.insert(modified.find("    targets, old, services = plan("),
            "    with (folder / 'manifest.json').open('r+b') as stream: stream.write(b'!')\n");
        put(installer,modified);
        auto altered = package(2,"cleanaltered");
        denied([&]{execute(service,altered);},"TLS cleanup requires orchestration");
        put(installer,original);
        service.reconcilePendingJobs();
        require(get(staging / "cleanaltered/payload/manifest.json").at(0) == '!', "误删被等长改写的副本");
        auto next = package(2,"pending2");
        execute(service,next);
        waitForHealth(next);
        service.reconcilePendingJobs();
        require(fs::exists(staging / "pending2/payload/manifest.json") && fs::exists(root / "hal-pending") &&
                get(staging / "unknown/file") == "留存" && get(staging / "pending/health_pending.txt") == "待核账" &&
                fs::space(staging).available + 4 * 1024 * 1024 > space, "待审或未决材料丢失，或卷余量不符");
        return;
    }
    if (name == "tamper" || name == "add-site" || name == "symlink" || name == "clean" || name == "barrier") {
        const auto tls = target.parent_path() / "runtime/tls";
        fs::create_directories(tls);
        put(tls / "keep.conf", "tls");
        put(target, "old");
        std::string reason;
        if (name == "symlink") {
            fs::rename(target.parent_path(), "/opt/old");
            fs::create_directory_symlink("/opt/old", target.parent_path());
            reason = "Not a directory";
        } else if (name == "barrier") {
            auto invalid = package(2,"job..1");
            std::string error;
            require(!service.validateRequest(invalid,&error) && error == "invalid ota jobId" &&
                    !fs::exists(root / "hal-upgrade.guard"), "非法任务已占用发布资格 " + error);
            auto file = bin / "HalOtaOwner";
            put("/run/saved-owner", get(file));
            put(file, "#!/bin/sh\nexit 32\n");
            reason = "returned non-zero exit status 32";
        } else if (name == "clean") reason = "TLS cleanup requires orchestration";
        else {
            put("/run/" + name,"1");
            reason = name == "tamper" ? "extracted content changed payload" : "旧节点分类不明确或存在站点标记";
        }
        auto job = package(2,name);
        OtaStatus status;
        OtaReply reply;
        denied([&]{ service.execute(job,"GW",100,&reply,&status,{}); },reason);
        require(status.stage == "failed" && get(staging / ("health_" + name + ".txt")).find("unchanged") != std::string::npos &&
                get(staging / ("ota_final_" + name + ".txt")).find("status=failed") != std::string::npos &&
                get(tls / "keep.conf") == "tls" && get(target) == "old" && !fs::exists("/run/restarts") &&
                !fs::exists(root / "hal-pending"), "拒绝后改动了配置或未终结");
        if (name == "add-site") fs::remove("/etc/gateway-station");
        require(service.installedVersion() == "v1","拒绝后晋升");
        if (name == "barrier") {
            require(!fs::exists(staging / "ota_barrier_barrier.json"), "未在屏障前退出");
            put(bin / "HalOtaOwner", get("/run/saved-owner"));
            auto next = package(2, "permitted");
            execute(service,next);
            waitForHealth(next);
        }
        return;
    }
    if (name == "generation" || name == "approval") {
        put("/run/replace-binding", name == "generation" ? "binding.conf" : "approval-exchange.conf");
        auto job = package(2, "exchange");
        OtaStatus status;
        OtaReply reply;
        denied([&] { service.execute(job, "GW", 100, &reply, &status, {}); },
               name == "generation" ? "lock replaced binding.conf" : "lock replaced approval-exchange.conf");
        require(status.stage == "failed" && get(staging / "health_exchange.txt").find("unchanged") != std::string::npos,
                "换代拒绝状态错误");
        require(fs::exists("/run/binding-copy") && !fs::exists("/opt/modbus-gateway/config/probe") &&
                !fs::exists("/run/restarts") && service.installedVersion() == "v1", "解包期间换代未阻止实际改动");
        return;
    }
    const bool writer = name == "slow_writer" || name == "retry_writer";
    if (writer) slowWriter(service,package(2,"writer"),name == "retry_writer");
    if (name == "rollback") put("/run/unhealthy", "yes");
    if (name == "restore") {
        put(target,"original");
        put(staging / "current_version.txt", "currentVersion=v1\n");
        put(staging / "applied_version.txt", "v1\n");
    }
    for (int n = 2; n <= (name == "history" ? 4 : 2); ++n) {
        const auto job = package(n, "job" + std::to_string(n), name == "machine_code" ? "GW:01" : "GW");
        if (name == "machine_code") invalidMachines(service,job);
        if (name == "concurrent") concurrent(service, job);
        else execute(service, job);
        waitForHealth(job);
        std::string restarts;
        for (int i = 1; i < n; ++i) restarts += can + "\n" + dio + "\n";
        require(get("/run/restarts") == restarts, "重启次数或服务集合不符");
        wait("/run/exit", "restart 0");
        if (n == 2) {
            require(get("/run/launch") == (name == "fallback" ? "systemd-run refused 1\nnohup 1 restart\n" :
                    "systemd-run 1 restart\n") && get("/run/exit") == "restart 0\n" &&
                    !fs::exists(staging / "rollback_job2.txt"), "异步启动者、退出码或回退次数错误");
        }
        auto previous = "v" + std::to_string(n - 1);
        require(service.installedVersion() == previous, "候选提前晋升");
        Fields active(get(staging / "ota_active_job.txt"));
        auto token = active.at("token");
        auto pending = [&] {
            service.reconcilePendingJobs();
            require(service.installedVersion() == previous && !fs::exists(staging / ("ota_final_" + job.jobId + ".txt")),
                    "缺少业务见证仍成功");
        };
        pending();
        if (name == "restore") {
            blocked();
            require(get(staging / "current_version.txt") == "currentVersion=v1\n" &&
                    get(staging / "applied_version.txt") == "v1\n", "候选覆盖了旧版本");
            const auto id = records::key(job.jobId,token);
            const auto policy = etc / "restore-job2.conf";
            auto grant = get(root / "hal-pending") + "approval=" + Fields(get(root / ("prepared-" + id))).at("approvalSha256") +
                        "\nplan=" + sha256Hex(get(root / ("plan-" + id))) + "\nmode=all-in-one\ngeneration=3\nrestore=yes\n";
            auto recover = "python3 -IB /opt/modbus-gateway/bin/ota-hal-install.py recover job2 " + token;
            auto reject = [&](std::string reason) {
                command(recover + " >/run/attempt 2>&1; test $? = 1 && grep -q '" + reason + "' /run/attempt");
                require(fs::exists(root / "hal-pending") && get(target) == "job2", "无权恢复改动了业务");
            };
            put(policy,grant + "wrong=yes\n");
            reject("restore approval mismatch");
            put(policy,grant);
            reject("stop approved units");
            put("/run/stopped","1");
            auto backup = fs::path("/opt/modbus-gateway/ota/backup/job2") / target.relative_path();
            put(backup,"damaged");
            reject("backup hash mismatch");
            put(backup,"original");
            command(recover);
            service.reconcilePendingJobs();
            for (const auto* mode : {"0", "1"}) {
                setenv("EDGE_GATEWAY_HAL", mode, 1);
                require(OtaService(config).installedVersion() == "v1" &&
                        get(staging / "current_version.txt") == "currentVersion=v1\n" &&
                        get(staging / "applied_version.txt") == "v1\n", "恢复后兼容版本漂移");
            }
            require(!fs::exists(root / "hal-pending") && fs::exists(root / "hal-upgrade.guard") &&
                    service.installedVersion() == "v1" && get(target) == "original" && get("/run/restarts") == restarts &&
                    get(staging / "ota_final_job2.txt").find("status=failed") != std::string::npos, "受信恢复未完成");
            return;
        }
        if (name == "rollback") {
            require(get(staging / "health_job2.txt").find("skipped") != std::string::npos &&
                    get("/opt/modbus-gateway/config/probe") == "job2" &&
                    !fs::exists(staging / "rollback_job2.txt"), "旧脚本自行回退");
            blocked();
            return;
        }
        if (name == "restart") {
            ready(job, token, n, true);
            pending();
            ready(job, token, n);
            auto list = root / (records::key(job.jobId, token) + "-restart_services.txt");
            auto original = get(list);
            put(list, can + "\n");
            pending();
            put(list, original);
            auto approval = etc / "approval-job2.conf";
            auto text = get(approval);
            put(approval, std::string(text).replace(text.find(units), units.size(), can));
            pending();
            put(approval, std::string(text).replace(text.find("revision=4"), 10, "revision=5"));
            pending();
            put(approval, text);
            put("/run/disappear", "1");
            pending();
            require(fs::remove("/run/stop-" + can), "未执行存活复核");
            fs::remove("/run/disappear");
            require(get("/run/round") == "show\nshow\nshow\n" &&
                    !fs::exists(root / ("healthy-" + records::key(job.jobId, token))) && !completed(),
                    "末轮退出后产生成功证明");
            blocked();
            return;
        }
        if (name != "restart") ready(job, token, n);
        if (writer) { finishWriter(service); return; }
        if (name == "complete_sync" || name == "lost_complete" || name == "machine_code") {
            checkpoint(name,service,token);
            return;
        }
        if (name.find("commit_") == 0 || name == "proof_readback" || name == "clear_retry" ||
            name == "complete_stop" || name == "boot_finish" || name == "old_settle" || name == "owner_limit") {
            auto next = package(3, "after");
            checkpoint(name, service, token);
            if (name == "clear_retry" || name == "complete_stop" || name == "boot_finish") {
                std::string error;
                const bool accepted = service.validateRequest(next, &error);
                require(accepted, "收尾后仍不能准入 " + error);
            }
            return;
        }
        if (name == "scan") scanDuringWitness(config);
        else service.reconcilePendingJobs();
        if (service.installedVersion() != job.version) {
            OtaHalBridge::witness(job.jobId, token, job.version, "GW", get(staging / ("health_" + job.jobId + ".txt")), [] { throw std::runtime_error("诊断不允许完成晋升"); });
            OtaHalBridge::confirm(job.jobId, token, job.version, "GW");
            throw std::runtime_error("新版本未通过健康验收");
        }
        require(completed() == size_t(n - 1),
                "健康未晋升 " + get(staging / "upgrade_history.log") + get("/run/async-log"));
        if (name == "proof") proofCases(service,job,token);
        if (n == 2) direct(token);
        fs::remove_all("/run/gateway-station");
        require(completed() == size_t(n - 1), "历史重读依赖本次启动");
        runtime(n);
    }
    std::ofstream(staging / "ota_status_pending.log", std::ios::app) << "{bad}\nold\tGW\tcompleted\t100\tok\t1\n";
    int successes = 0;
    for (const auto& item : service.loadPendingStatuses()) if (item.stage == "completed") ++successes;
    require(successes == (name == "history" ? 3 : 1), "旧记录影响重放");
}
}
