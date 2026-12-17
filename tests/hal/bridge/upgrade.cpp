#include "workflow.hpp"
#include <future>

namespace workflow {
namespace {
const fs::path bin = "/opt/modbus-gateway/bin";
const std::string can = "can-driver@bus.service", dio = "dio-driver@io.service";

OtaRequest package(int order, const std::string& id) {
    const auto source = "v" + std::to_string(order - 1);
    const auto target = "v" + std::to_string(order);
    fs::create_directory("/run/" + id);
    const auto directory = "/run/" + id;
    put(directory + "/payload", id);
    put(directory + "/manifest.json", R"({"files":[{"path":"payload","target":"/opt/modbus-gateway/config/probe","sha256":")" +
        sha256Hex(id) + R"("}],"restart":{"services":["can-driver@bus.service","dio-driver@io.service"]}})");
    auto archive = directory + ".tar.gz";
    command("tar -C " + directory + " -czf " + archive + " manifest.json payload");
    OtaRequest job;
    job.jobId = id;
    job.machineCode = "GW";
    job.version = target;
    job.packageType = "full";
    job.artifactUrl = archive;
    job.size = fs::file_size(archive);
    job.sha256 = sha256Hex(get(archive));
    put(directory + "/descriptor", OtaService::signatureDescriptor(job, "GW"));
    command("openssl dgst -sha256 -sign /run/sign.key " + directory + "/descriptor | openssl base64 -A > " +
            directory + "/signature");
    job.signature = get(directory + "/signature");
    put(etc / ("package-" + job.sha256 + ".conf"), "sha256=" + job.sha256 + "\npackage=board-bound\n");
    put(etc / ("approval-" + id + ".conf"), board +
        "job=" + id + "\nmachine=GW\nprofileSha256=" + sha256Hex(get(etc / "profile.json")) +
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
        put("/run/id-" + unit, old ? previous : current);
        put("/run/gateway-station/ready-" + unit, "job=" + job.jobId + "\ntoken=" + token +
            "\nunit=" + unit + "\nmachine=GW\nversion=" + job.version + "\ngeneration=3\npreviousInvocation=" +
            previous + "\ninvocation=" + current + "\nready=yes\n");
    }
}

void execute(OtaService& service, const OtaRequest& request, std::function<void(const OtaStatus&)> observe = {}) {
    OtaReply reply;
    OtaStatus status;
    service.execute(request, "GW", 100, &reply, &status, observe);
    require(status.stage == "applying" || status.stage == "health-check", "提前完成 " + status.message);
}

void waitForHealth(const OtaRequest& job) {
    auto file = staging / ("health_" + job.jobId + ".txt");
    for (int i = 0; i < 500 && !fs::exists(file); ++i) std::this_thread::sleep_for(20ms);
    require(fs::exists(file), "没有脚本健康结果 " + get(staging / "upgrade_history.log"));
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
        }); }, "previous");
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

void upgrade(const std::string& name) {
    OtaConfig config;
    config.enabled = true;
    config.minFreeBytes = 0;
    config.upgradeTimeoutSec = 30;
    OtaService service(config);
    checked(LinuxLedger{root.string(), {}}.initialize());
    put(root / "confirmed.conf", records::body({"v1",1}, "chip01", "factory"));
    runtime(1);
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
    if (name == "generation" || name == "approval") {
        put("/run/replace-binding", name == "generation" ? "binding.conf" : "approval-exchange.conf");
        auto job = package(2, "exchange");
        OtaStatus status;
        OtaReply reply;
        try { service.execute(job, "GW", 100, &reply, &status, {}); }
        catch (const std::exception&) { require(status.stage == "failed", "换代拒绝状态错误"); }
        require(fs::exists("/run/binding-copy") && !fs::exists("/opt/modbus-gateway/config/probe") &&
                !fs::exists("/run/restarts") && service.installedVersion() == "v1", "解包期间换代未阻止实际改动");
        return;
    }
    if (name == "rollback") put("/run/unhealthy", "yes");
    for (int n = 2; n <= (name == "history" ? 4 : 2); ++n) {
        const auto job = package(n, "job" + std::to_string(n));
        if (name == "concurrent") concurrent(service, job);
        else execute(service, job);
        waitForHealth(job);
        std::string restarts;
        for (int i = 1; i < n; ++i) restarts += can + "\n" + dio + "\n";
        require(get("/run/restarts") == restarts, "重启次数或服务集合不符");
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
        if (name == "rollback") {
            require(get(staging / "health_job2.txt").find("skipped") != std::string::npos &&
                    get("/opt/modbus-gateway/config/probe") == "job2" &&
                    !fs::exists(staging / "rollback_job2.txt"), "旧脚本自行回退");
            require(std::system("sh /opt/modbus-gateway/bin/ota-rollback.sh --recover-interrupted") != 0,
                    "开机回退未阻断");
            return;
        }
        if (name == "restart") {
            ready(job, token, n, true);
            pending();
            ready(job, token, n);
            auto list = staging / job.jobId / "restart_services.txt";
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
        }
        ready(job, token, n);
        service.reconcilePendingJobs();
        if (service.installedVersion() != job.version) {
            denied([&] { OtaHalBridge::confirm(job.jobId, token, job.version, "GW"); }, "HAL");
            throw std::runtime_error("新版本未通过健康验收");
        }
        require(completed() == size_t(n - 1),
                "健康未晋升 " + get(staging / "upgrade_history.log"));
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
