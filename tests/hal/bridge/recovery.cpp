#include "workflow.hpp"
#include "../../../src/maintenance_v2/v2_ota.hpp"
#include "edge_gateway/mqtt_driver_service.hpp"
#include <sys/wait.h>

namespace workflow {
namespace {
const fs::path downloads = "/opt/modbus-gateway/ota/downloads";
const std::string token = "12345678-abcd-1234-1234-123456789abc";

void legacy(const std::string& id, bool final, bool rolledBack) {
    auto key = R"("jobId":")" + id + R"(","version":"v0","token":")" + token + "\"";
    put(staging / ("ota_job_" + id + ".json"), "{" + key +
        R"(,"format":"ota-job-v1","machineCode":"GW","artifactPath":"a","previousVersion":"v0"})" "\n");
    put(staging / ("health_" + id + ".txt"), "{" + key +
        R"(,"format":"ota-health-v1","status":"failed","ts":"1","rollback":")" +
        (rolledBack ? "succeeded" : "unchanged") + "\"}\n");
    if (final) put(staging / ("ota_final_" + id + ".txt"), "jobId=" + id + "\ntoken=" + token + "\nstatus=failed\n");
    else put(staging / "ota_active_job.txt","jobId=" + id + "\ntoken=" + token + "\n");
}

void migrate(OtaConfig config) {
    using namespace maintenance_v2;
    setenv("EDGE_GATEWAY_HAL","0",1);
    Options options;
    options.requiredHalMode = "0";
    OtaStore store(options);
    for (const std::string id : {"terminal","interrupted"}) {
        auto path = fs::path(store.jobDirectory(id));
        fs::create_directories(path);
        put(path / "job.json", R"({"jobId":")" + id + R"(","machineCode":"GW","version":"v0","operator":"ops",)"
            R"("ticketId":"ticket","size":123,"acceptedAt":1,"sha256":")" + std::string(64,'a') + "\"}\n");
        OtaJobRecord job;
        DirectConfig direct;
        require(store.loadJob(id,&job) && job.halMode.empty() &&
                runOtaHelper(direct,options,id,false) == 2 && runOtaHelper(direct,options,id,true) == 2,
                "旧任务被执行或接管");
        legacy(id,id == "terminal",false);
        if (id == "interrupted") {
            fs::remove(staging / "health_interrupted.txt");
            require(!store.reconcileLegacy(config,job), "无证据时错误结案");
            legacy(id,false,false);
        }
        require(store.reconcileLegacy(config,job) && store.loadJob(id,&job) &&
                job.finalStage == "failed" && job.halMode == "legacy-closed" &&
                runOtaHelper(direct,options,id,false) == 2 && !fs::exists(path / "status.jsonl"),
                "未按原任务结案或发生重放 " + id);
        auto audit = get(fs::path(options.stateDirectory) / "audit.jsonl");
        require(audit.find("ota.legacy-reconcile") != std::string::npos && audit.find(id) != std::string::npos,
                "迁移缺少审计");
    }
    require(!fs::exists("/run/restarts") && !fs::exists("/run/launch") && fs::is_empty(downloads),
            "核账触发安装");
}

void downloadCases(OtaService& service, const OtaRequest& request) {
    const auto bytes = get(request.artifactUrl);
    for (int attempt = 0; attempt < 4; ++attempt) {
        put(request.artifactUrl, std::string(bytes).replace(0,1,"X"));
        OtaReply reply;
        OtaStatus status;
        denied([&]{service.execute(request,"GW",1,&reply,&status,{});}, "artifact sha256 mismatch");
        require(fs::is_empty(downloads), "摘要错误留下下载副本");
    }
    put(request.artifactUrl, bytes);
    for (int n = 0; n < 2; ++n) {
        auto altered = request;
        altered.signature[0] = altered.signature[0] == 'A' ? 'B' : 'A';
        OtaReply reply;
        OtaStatus state;
        denied([&]{ service.execute(altered, "GW", 1, &reply, &state, {}); }, "signature verification failed");
        require(fs::is_empty(downloads), "验签错误留下下载副本");
    }
    std::vector<std::shared_ptr<void>> leases;
    for (int i = 0; i <= 8; ++i) {
        auto file = (downloads / "archive").string();
        auto reserve = [&] { return OtaHalBridge::reserveDownload(file,std::to_string(i) + token.substr(1),1024,0); };
        if (i == 8) denied(reserve,"下载数量或总量已达上限");
        else {
            leases.push_back(reserve());
            put(file, "reserved");
        }
    }
    service.reconcilePendingJobs();
    require(std::distance(fs::directory_iterator(downloads),fs::directory_iterator{}) == 8, "回收了活跃下载");
    leases.clear();
    require(fs::is_empty(downloads),"下载结束后未回收");
    auto child = fork();
    require(child >= 0,"无法启动下载进程");
    if (!child) {
        auto file = (downloads / "archive").string();
        auto held = OtaHalBridge::reserveDownload(file,token,4096,0);
        put(file,"aborted");
        _exit(37);
    }
    int status = 0;
    require(waitpid(child,&status,0) == child && WIFEXITED(status) && WEXITSTATUS(status) == 37 &&
            !fs::is_empty(downloads), "未留下崩溃目录");
    service.reconcilePendingJobs();
    require(fs::is_empty(downloads),"崩溃目录未回收");
}

class Publisher final : public IMqttDriverPublisher {
    using Values = std::vector<StoredPointValue>;
    using Text = const std::string&;
    void publishFullSnapshot(Text,const Values&,Text) override {}
    void publishAlarm(Text,uint32_t,const StoredPointValue&,Text,bool) override {}
    void publishOnDemand(Text,const Values&,Text) override {}
    void publishChangeEvent(Text,const StoredPointValue&) override {}
    void publishCommandReply(Text,const MqttCommandReply&) override {}
    void publishOtaReply(Text,const OtaReply&) override {}
    void publishOtaStatus(Text,const OtaStatus&) override {}
    void publishJsonMessage(Text,Text) override {}
    std::vector<MqttIncomingMessage> pollIncoming(int) override { return {}; }
};
}

void oppositeMqtt(OtaConfig config) {
    setenv("EDGE_GATEWAY_HAL","0",1);
    MemoryPointStore store("/opposite_mqtt");
    MqttDriverService driver({}, {}, {}, store, std::make_shared<Publisher>(), nullptr,
                             std::make_unique<OtaService>(config));
    for (int n = 0; n < 600 && !fs::exists(staging / "ota_final_direct2.txt"); ++n) {
        driver.runScanOnce(10000 + n * 5001);
        std::this_thread::sleep_for(50ms);
    }
    require(fs::exists(staging / "ota_final_direct2.txt"), "异模式扫描期间验收超时");
}

void scanDuringWitness(OtaConfig config) {
    MemoryPointStore store("/scan_test");
    MqttDriverService driver({}, {}, {}, store, std::make_shared<Publisher>(), nullptr,
                             std::make_unique<OtaService>(config));
    put("/run/slow","yes");
    long maximum = 0;
    int samples = 0;
    for (int n = 0; n < 500; ++n) {
        auto start = std::chrono::steady_clock::now();
        driver.runScanOnce(10000 + n * 20);
        const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now() - start).count();
        maximum = std::max<long>(maximum, elapsed);
        if (fs::exists("/run/query")) ++samples;
        if (fs::exists(staging / "ota_final_job2.txt")) break;
        std::this_thread::sleep_for(20ms);
    }
    std::cout << "scan max-ms=" << maximum << " samples=" << samples << std::endl;
    require(samples >= 10 && maximum < 250 && fs::exists(staging / "ota_final_job2.txt"), "外查阻塞扫描或未验收");
}

void recoveryCases(const std::string& name, OtaConfig config, OtaRequest job) {
    if (name == "journal") config.maxPendingStatusBytes = 2048;
    OtaService service(config);
    auto log = staging / "ota_status_pending.log";
    if (name == "legacy_v2") migrate(config);
    if (name == "downloads") downloadCases(service,job);
    if (name == "journal") {
        legacy("prior",true,true);
        std::string error;
        require(!service.validateRequest(job,&error) && error.find("rollback_prior_proof.txt") != std::string::npos,
                "缺旧回退证明时未阻断 " + error);
        put(staging / "rollback_prior_proof.txt","jobId=prior\nversion=v0\ntoken=" + token + "\nstatus=succeeded\n");
        put(log,"{bad}\n{tail");
        require(service.loadPendingStatuses().empty() && get(log).empty(), "空列表未隔离损坏行");
        for (std::string raw : {"{bad}\n","{tail"})
            require(get(log.string() + ".invalid-" + sha256Hex(raw)) == raw, "缺少隔离原文");
        put(log,"prior\tGW\tfailed\t0\trollback\t1\n{" + std::string(5000,'x') + "}\n{tail");
        require(service.validateRequest(job,&error) && fs::exists(staging / "legacy-rollback-prior.conf"),
                "旧回退未核账 " + error);
    }
    std::string error;
    const auto accepted = service.validateRequest(job,&error);
    require(accepted, "后续任务未受理 " + error);
    if (name == "legacy_v2") return;
    OtaStatus state;
    OtaReply reply;
    service.execute(job,"GW",1,&reply,&state,{});
    require(state.stage == "applying" || state.stage == "health-check", "后续任务未执行");
    for (int i = 0; i < 600 && !fs::exists(staging / "health_recovered.txt"); ++i)
        std::this_thread::sleep_for(20ms);
    require(fs::is_empty(downloads) && fs::exists(staging / "health_recovered.txt") &&
            fs::exists("/opt/modbus-gateway/ota/backup/recovered/v2.tar.gz"), "误删恢复材料或未释放下载");
    if (name == "journal") {
        auto pending = service.loadPendingStatuses();
        require(!pending.empty() && pending.front().jobId == "prior" && pending.front().stage == "failed" &&
                fs::file_size(log) <= config.maxPendingStatusBytes, "坏行挤掉未送达终态");
        std::ofstream(log,std::ios::app) << "{broken";
        service.clearPendingStatuses();
        require(get(log).empty(), "确认没有隔离截断尾");
    }
}

void proofCases(OtaService& service, const OtaRequest& job, const std::string& occurrence) {
    auto id = records::key(job.jobId,occurrence);
    auto proof = root / ("healthy-" + id);
    auto original = get(proof);
    auto done = root / ("completed-" + id);
    for (const auto& bad : {original.substr(0,original.size()-6) + "\n",
            original.substr(0,original.find("frozen=")),
            std::string(original).replace(original.find(id),64,std::string(64,'e')),
            original.substr(0,original.find("launches="))}) {
        put(proof,bad);
        put(done,sha256Hex(bad) + "\n");
        auto reason = bad.find("frozen=") == std::string::npos ? "缺少批准字段 frozen" :
                      bad.find("launches=") == std::string::npos ? "缺少批准字段 launches" :
                      bad.find(id) == std::string::npos ? "健康证明与原事务不符" : "启动集合摘要不符";
        denied([&] { service.installedVersion(); },reason);
        require(service.loadFinalStatuses().empty(), "损坏证明被历史接受");
        put(proof,original);
        put(done,sha256Hex(original) + "\n");
    }
    const auto pointer = root / "confirmed.conf";
    for (bool replaced : {false,true}) {
        fs::remove(done);
        fs::remove(staging / "ota_final_job2.txt");
        // 还原写指针前后的真实顺序，终态审计与待发送记录此时均未产生。
        fs::remove(staging / "ota_reconcile_job2.json");
        fs::remove(staging / "ota_status_pending.log");
        put(root / "hal-pending","transaction=" + id + "\nfrozen=" + sha256Hex(get(root / ("prepared-" + id))) + "\n");
        if (!replaced) put(pointer,records::body({"v1",1},"chip01","factory"));
        require(service.installedVersion() == (replaced ? "v2" : "v1") && service.loadFinalStatuses().empty(),
                "指针交接期间提前确认");
        service.reconcilePendingJobs();
        require(service.installedVersion() == "v2" && fs::exists(done) && !fs::exists(root / "hal-pending") &&
                get("/run/restarts") == "can-driver@bus.service\ndio-driver@io.service\n", "中断晋升未能无重启补齐");
    }
}
}
