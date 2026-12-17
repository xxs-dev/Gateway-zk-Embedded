#include "workflow.hpp"
#include "../../../src/maintenance_v2/v2_service.hpp"
#include "edge_gateway/mqtt_driver_service.hpp"
#include <sys/wait.h>

namespace workflow {
namespace {
const fs::path downloads = "/opt/modbus-gateway/ota/downloads";
const std::string token = "12345678-abcd-1234-1234-123456789abc";

void legacy(const std::string& id, bool final, bool rolledBack) {
    // 三笔待迁移作业各用原本独立的执行令牌，跨任务重复令牌应当被拒绝。
    auto occurrence = token;
    if (id == "terminal") occurrence[0] = '2';
    if (id == "interrupted") occurrence[0] = '3';
    auto key = R"("jobId":")" + id + R"(","version":"v0","token":")" + occurrence + "\"";
    put(staging / ("ota_job_" + id + ".json"), "{" + key +
        R"(,"format":"ota-job-v1","machineCode":"GW","artifactPath":"a","previousVersion":"v0"})" "\n");
    put(staging / ("health_" + id + ".txt"), "{" + key +
        R"(,"format":"ota-health-v1","status":"failed","ts":"1","rollback":")" +
        (rolledBack ? "succeeded" : "unchanged") + "\"}\n");
    if (final) put(staging / ("ota_final_" + id + ".txt"), "jobId=" + id + "\ntoken=" + occurrence + "\nstatus=failed\n");
    else put(staging / "ota_active_job.txt","jobId=" + id + "\ntoken=" + occurrence + "\n");
}

void synchronousSample(maintenance_v2::OtaStore& store, OtaConfig config, const fs::path& folder,
                       const std::string& record, bool committed, const std::string& machine,
                       const fs::path& log, const std::function<void()>& busy) {
    using namespace maintenance_v2;
    const auto intent = staging / "ota_job_aaa.json", audit = staging / "ota_reconcile_aaa.json";
    put(intent, R"({"format":"ota-job-v1","jobId":"aaa","machineCode":")" + machine + R"(","version":"v0","artifactPath":")" +
        config.downloadDir + R"(/v0.kyscada","previousVersion":"old","token":")" + token +
        R"(","lifecycle":"inherited-flock-v1"})" "\n");
    put(staging / "ota_final_aaa.txt","jobId=aaa\ntoken=" + token + "\nstatus=completed\n");
    auto lease = staging / "ota_job_aaa.lock";
    put(lease, "");
    auto refuse = [&] {
        OtaJobRecord old;
        require(store.loadJob("aaa",&old) && !store.reconcileLegacy(config,old) && !store.view(config,old).terminal() &&
                get(folder / "job.json") == record,
                "同步成功证据不足却结案");
    };
    refuse();
    busy();
    auto receipt = [&](std::string key, std::string state) {
        put(audit, R"({"format":"ota-reconcile-v1","reason":"ota-terminal-outbox-v1","jobId":"aaa","token":")" +
            key + R"(","version":"v0","finalState":")" + state +
            R"(","phase":"terminal-journal","evidence":"apply-returned-success","ts":"1"})" "\n");
    };
    receipt("a" + token.substr(1), "committed");
    refuse();
    busy();
    receipt(token, "unknown");
    refuse();
    receipt(token, committed ? "committed" : "delivery-pending");
    File writer(open(lease.c_str(),O_RDWR));
    require(writer && !flock(writer.number,LOCK_EX|LOCK_NB), "模拟租约失败");
    refuse();
    writer = File();
    fs::create_directory(staging / "aaa");
    for (auto file : {staging / "ota-in-progress",staging / "aaa/health_pending.txt"}) {
        put(file,"pending");
        refuse();
        fs::remove(file);
    }
    auto bytes = get(intent);
    put(intent,std::string(bytes).replace(bytes.find(".kyscada"),8,".tar.gz"));
    refuse();
    put(intent,std::string(bytes).replace(bytes.find(machine),machine.size(),"GW:02"));
    refuse();
    put(intent,bytes);
    fs::remove(folder / "finish.lock");
    fs::create_directory(folder / "finish.lock");
    refuse();
    fs::remove(folder / "finish.lock");
    // 写完一整行后连续两次拒绝同步。第二次必须重新同步原行，不能追加或结案。
    auto previous = get(log);
    failSync(log,refuse);
    const auto visible = get(log);
    require(visible.size() > previous.size() && visible.back() == '\n' &&
            visible.find("ota.legacy-reconcile", previous.size()) != std::string::npos, "迁移审计未完整写入");
    failSync(log,refuse);
    failSync(log.parent_path(),refuse);
    require(get(log) == visible,"重入追加了重复审计");
    put(log,visible.substr(0,visible.size()-1));
    refuse();
    auto wrong = visible;
    wrong[wrong.find("sha256=",previous.size()) + 7] = 'b';
    put(log,wrong);
    refuse();
    put(log,visible);
    if (machine == "GW/01") {
        // 旧版已结案作业也须使用原机器码读取，不能冒用当前机器码。
        auto closed = record;
        closed.insert(1,R"("finalStage":"completed",)");
        put(folder / "job.json",closed);
        OtaJobRecord old;
        require(store.loadJob("aaa",&old) && store.view(config,old).stage == "completed", "原机器码未识别");
        old.machineCode = "GW";
        require(!store.view(config,old).terminal(), "新机器码冒认旧任务");
        put(folder / "job.json",record);
    }
}

void migrate(OtaConfig config, const OtaRequest& next, const std::string& name) {
    using namespace maintenance_v2;
    setenv("EDGE_GATEWAY_HAL","0",1);
    Options options;
    options.requiredHalMode = "0";
    options.helperCommand = {"/bin/sh", "/run/admit"};
    options.helperLauncher = "systemd-run";
    put("/run/admit",R"([ "$2" = recovered ] && [ "$4" = ota ] && [ "$6" = 0 ] && echo accepted >/run/admitted)");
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
    const bool scada = name != "legacy_v2";
    const bool zero = name.find("_zero") != std::string::npos;
    if (!zero) unsetenv("EDGE_GATEWAY_HAL");
    const std::string machine = name.find("_old_") == std::string::npos ? "GW" : "GW/01";
    DirectConfig direct;
    direct.identityConfigFile = "/run/identity.json";
    direct.otaAppConfigFile = "/run/mqtt-service.json";
    put(direct.identityConfigFile, R"({"machineCode":"GW"})");
    fs::create_directories(store.uploadsDir());
    fs::copy_file(next.artifactUrl, store.uploadPath("local"));
    const auto body = R"({"jobId":"recovered","machineCode":"GW","version":"v2","uploadId":"local",)"
        R"("packageType":"full","dryRun":false,"sha256":")" + next.sha256 + R"(","signature":")" + next.signature +
        R"(","size":)" + std::to_string(next.size) + "}";
    put(store.uploadsDir() + "/local.json", body);
    std::int64_t expiry{};
    const auto now = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::system_clock::now().time_since_epoch()).count();
    auto session = SessionStore(options.stateDirectory + "/sessions.json", 60000, 90000).create("test",now,&expiry);
    Request request;
    request.path = "/api/v2/ota/jobs";
    request.method = "POST";
    request.body = body;
    request.headers["authorization"] = "Bearer " + session;
    request.headers["x-gz-field-ticket"] = get("/run/ticket");
    Service api(direct,options,"test");
    const auto folder = fs::path(store.jobDirectory("aaa"));
    fs::create_directories(folder);
    auto record = R"({"jobId":"aaa","machineCode":")" + machine + R"(","version":"v0","operator":"ops","ticketId":"one",)"
        R"("size":123,"acceptedAt":1,"sha256":")" + std::string(64,'a') + "\"}\n";
    if (scada) record.insert(1,R"("packageType":"scada",)");
    put(folder / "job.json",record);
    auto busy = [&] {
        auto response = api.handle(request);
        require(response.status == 409 && response.body.find("ota_busy") != std::string::npos,
                "缺证据未判忙 " + response.body);
    };
    busy();
    if (scada) synchronousSample(store,config,folder,record,zero,machine,options.stateDirectory + "/audit.jsonl",busy);
    else legacy("aaa",true,false);
    for (int i = 0; i < 98; ++i) {
        const auto id = "later" + std::to_string(i);
        legacy(id,true,false);
        const auto file = staging / ("health_" + id + ".txt");
        auto bytes = get(file);
        put(file,bytes.replace(bytes.find("\"ts\":\"1\""),8,"\"ts\":\"2\""));
    }
    OtaService service(config);
    auto view = service.loadFinalStatusesReadOnly();
    require(view.truncated && view.terminalJobs.size() == 101 && view.items.size() == 100 &&
            std::none_of(view.items.begin(), view.items.end(), [](const auto& s){return s.jobId == "aaa";}),
            "旧任务没有落到展示窗口外");
    for (int i = 0; i < 4100; ++i) put(staging / ("filler" + std::to_string(i)), "1");
    OtaStatus item;
    require(service.loadFinalStatusesReadOnly().truncated && service.readFinal("aaa",machine,token,item) &&
            item.machineCode == machine && !service.readFinal("aaa","wrong",token,item) &&
            !service.readFinal("aaa",machine,"0"+token.substr(1),item),
            "定点核账没有校验机器和令牌");
    if (machine == "GW/01") {
        put(direct.identityConfigFile, R"({"machineCode":"GW/01"})");
        auto bad = request;
        bad.body.replace(bad.body.find("\"GW\""),4,"\"GW/01\"");
        require(api.handle(bad).status == 400 && !fs::exists("/run/admitted"), "旧机器码获准新建任务");
        put(direct.identityConfigFile, R"({"machineCode":"GW"})");
    }
    auto response = api.handle(request);
    OtaJobRecord oldest, accepted;
    require(response.status == 202 && get("/run/admitted") == "accepted\n" && store.loadJob("aaa",&oldest) &&
            oldest.halMode == "legacy-closed" && oldest.finalStage == (scada ? "completed" : "failed") && store.loadJob("recovered",&accepted) &&
            accepted.halMode == "0", "V2 完整受理失败 " + response.body);
    require(runOtaHelper(direct,options,"aaa",false) == 2 && !store.reconcileLegacy(config,oldest),
            "旧任务再次运行");
    if (scada) failSync(folder,[&] {
        std::string error;
        require(!store.saveJob(oldest,&error) && !error.empty(), "作业替换未检查目录同步");
    });
    // 模拟审计已写、作业文件尚未替换时退出。
    put(folder / "job.json",record);
    require(store.loadJob("aaa",&oldest) && store.reconcileLegacy(config,oldest), "旧作业中断后未能补写");
    auto audit = AuditLog(options.stateDirectory + "/audit.jsonl").since(0,100);
    const auto log = get(options.stateDirectory + "/audit.jsonl");
    require(!log.empty() && log.back() == '\n', "审计缺少行尾");
    require(std::count_if(audit.begin(),audit.end(),[](const auto& entry) {
        return entry.transactionId == "aaa" && entry.action == "ota.legacy-reconcile";
    }) == 1, "旧任务审计次数异常");
    for (const auto& entry : audit) if (entry.transactionId == "aaa" && entry.action == "ota.legacy-reconcile")
        require(entry.hash == AuditLog::hashOf(entry) && entry.ticketId == "one" && entry.operatorName == "ops" &&
                (machine == "GW" || entry.target.find("machineSha256=" + sha256Hex(machine)) != std::string::npos),
                "迁移审计原身份或摘要不符");
    require(!fs::exists(folder / "status.jsonl") && !fs::exists("/run/restarts") && !fs::exists("/run/launch") && fs::is_empty(downloads),
            "核账触发安装");
}

void downloadCases(OtaService& service, const OtaRequest& request) {
    const auto bytes = get(request.artifactUrl);
    const auto folder = downloads / ("transaction-" + token);
    interruptedReservation(token);
    require(fs::exists(folder / ".reservation.tmp") && !fs::exists(folder / "reservation"), "看到未完成预约");
    service.reconcilePendingJobs();
    require(fs::is_empty(downloads), "未发布预约未清理");
    fs::create_directory(folder);
    service.reconcilePendingJobs();
    require(fs::is_empty(downloads), "空目录未回收");
    for (const std::string raw : {"", "bytes=1\n", "directory=incomplete"}) {
        fs::create_directory(folder);
        put(folder / "reservation",raw);
        put(folder / "unknown","manual");
        auto path = (downloads / "held").string();
        auto held = OtaHalBridge::reserveDownload(path,"9"+token.substr(1),1000,0);
        put(path, "working");
        service.reconcilePendingJobs();
        const auto isolated = downloads / ("quarantine-" + folder.filename().string());
        require(fs::exists(isolated / "reservation") && get(isolated / "reservation") == raw &&
                get(isolated / "unknown") == "manual" && get(path) == "working", "损坏预约或在用目录隔离错误");
        fs::remove_all(isolated);
    }
    auto path = (downloads / "large").string();
    const auto available = fs::space(downloads).available;
    denied([&]{return OtaHalBridge::reserveDownload(path,token,4096,available);},"下载卷空间不足");
    denied([&]{return OtaHalBridge::reserveDownload(path,token,(2ULL<<30)+1,0);},"总量已达上限");
    auto concurrent = OtaHalBridge::reserveDownload(path,token,1ULL<<30,0);
    put(path, "another");
    auto blocked = (downloads / "other").string();
    denied([&]{return OtaHalBridge::reserveDownload(blocked,"3"+token.substr(1),(1ULL<<30)+1,0);},"总量已达上限");
    OtaStatus over;
    OtaReply reply;
    put(request.artifactUrl,bytes + "x");
    denied([&]{service.execute(request,"GW",1,&reply,&over,{});},"下载超过本次预约量");
    put(request.artifactUrl,bytes);
    auto remote = request;
    remote.artifactUrl = "https://example.invalid/test";
    // 仅替换私有挂载中的下载器，故意忽略上限并多写，核对内核实际允许的字节数。
    fs::remove("/usr/bin/curl");
    put("/usr/bin/curl",R"(#!/bin/sh
while [ "$1" != -o ]; do shift; done
dd if=/dev/zero of="$2" bs=65536 count=2 2>/dev/null
stat -c %s "$2" >/run/written
exit 1
)");
    fs::permissions("/usr/bin/curl",fs::perms::owner_all);
    denied([&]{service.execute(remote,"GW",1,&reply,&over,{});},"failed to download https artifact");
    require(get(path) == "another", "并行超额写损坏其他下载");
    concurrent.reset();
    require(get("/run/written") == std::to_string(request.size) + "\n" && fs::is_empty(downloads),
            "外部下载超过预约量或未清理 " + get("/run/written"));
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
    if (name == "downloads") config.downloadRetryCount = 1;
    if (name == "journal") config.maxPendingStatusBytes = 2048;
    OtaService service(config);
    auto log = staging / "ota_status_pending.log";
    if (name == "legacy_v2" || name.find("scada_") == 0) migrate(config,job,name);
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
    if (name == "legacy_v2" || name.find("scada_") == 0) return;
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
