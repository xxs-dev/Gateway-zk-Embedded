#include "workflow.hpp"
#include "../../../src/maintenance_v2/v2_ota.hpp"
#include "../../../src/maintenance_v2/v2_tx.hpp"
#include <sys/wait.h>

namespace workflow {
namespace {
const fs::path downloads = "/opt/modbus-gateway/ota/downloads";

void writerBusy() {
    const auto file = fs::path(get("/run/opened"));
    const auto reservation = file.parent_path() / "reservation";
    require(file.parent_path().parent_path() == downloads && !get(reservation).empty(), "下载预约被回收");
    auto path = (downloads / "large").string();
    const std::string tail = "2345678-abcd-1234-1234-123456789abc";
    auto reserve = [&](int index, uint64_t bytes) {
        auto target = path;
        return OtaHalBridge::reserveDownload(target,std::to_string(index) + tail,bytes,0);
    };
    denied([&]{reserve(0,2ULL << 30);},"总量已达上限");
    std::vector<std::shared_ptr<void>> others;
    for (int i = 0; i < 7; ++i) others.push_back(reserve(i,1));
    denied([&]{reserve(7,1);},"总量已达上限");
    require(fs::exists(file) && fs::exists(reservation), "复用额度时删除了在写文件");
}
}

void slowWriter(OtaService& service, OtaRequest job, bool retry) {
    fs::remove("/usr/bin/curl");
    put("/run/write-body",R"(#!/bin/sh
set -eu
while [ "$1" != -o ]; do shift; done
exec 8>"$2"
printf a >&8
printf %s "$2" > /run/opened
while [ ! -e /run/more ]; do sleep 0.02; done
printf b >&8
while [ ! -e /run/finish ]; do sleep 0.02; done
printf c >&8
exec 8>&-
touch /run/written
)");
    put("/usr/bin/curl",retry ? R"(#!/bin/sh
echo attempt >> /run/attempts
sh /run/write-body "$@" &
while [ ! -s /run/opened ]; do sleep 0.02; done
exit 23
)" : "#!/bin/sh\nexec sh /run/write-body \"$@\"\n");
    fs::permissions("/usr/bin/curl",fs::perms::owner_all);
    job.artifactUrl = "https://example.invalid/slow";
    if (retry) {
        OtaStatus status;
        OtaReply reply;
        denied([&]{service.execute(job,"GW",1,&reply,&status,{});},"写入租约未释放");
        require(get("/run/attempts") == "attempt\n" && get(get("/run/opened")) == "a",
                "发起者重试时复用了在写文件或额度");
    } else {
        const auto child = fork();
        require(child >= 0,"无法启动下载发起者");
        if (!child) {
            OtaStatus status;
            OtaReply reply;
            service.execute(job,"GW",1,&reply,&status,{});
            _exit(1);
        }
        for (int n = 0; n < 1000 && get("/run/opened").empty(); ++n) usleep(10000);
        int status{};
        require(get(get("/run/opened")) == "a" && !kill(child,SIGKILL) && waitpid(child,&status,0) == child &&
                WIFSIGNALED(status) && WTERMSIG(status) == SIGKILL, "没有在目标打开后杀死发起者");
    }
    const auto file = get("/run/opened");
    service.reconcilePendingJobs();
    writerBusy();
    put("/run/more","1");
    for (int n = 0; n < 500 && get(file) != "ab"; ++n) usleep(10000);
    require(get(file) == "ab","发起者退出后写入者未继续");
}

void finishWriter(OtaService& service) {
    writerBusy();
    service.reconcilePendingJobs();
    require(get(staging / "ota_final_job2.txt").find("status=completed") != std::string::npos &&
            get(get("/run/opened")) == "ab","活跃下载与无关健康核账相互影响");
    writerBusy();
    put("/run/finish","1");
    for (int n = 0; n < 500 && !fs::is_empty(downloads); ++n) {
        usleep(10000);
        service.reconcilePendingJobs();
    }
    require(fs::exists("/run/written") && fs::is_empty(downloads), "写入结束后未释放预约");
}

void invalidMachines(OtaService& service, OtaRequest job) {
    const auto valid = job.machineCode;
    const std::vector<std::string> bad{"", ".", "..", "GW/1", "GW/01", "GW\\1", "GW\n", "GW\r", "GW\t", "GW=1",
        std::string("GW\0X",4), "GW\x7f", std::string(129,'G')};
    for (const auto& value : bad) {
        job.machineCode = value;
        std::string why;
        require(!service.validateRequest(job,&why) && why.find("机器码") != std::string::npos,"非法机器码通过准入");
        denied([&]{ OtaService::signatureDescriptor(job,value); }, "机器码");
        OtaReply reply;
        OtaStatus status;
        denied([&]{ service.execute(job,value,1,&reply,&status,{}); },"机器码");
    }
    job.machineCode = valid;
    OtaReply reply;
    OtaStatus status;
    denied([&]{ service.execute(job,"GW:02",1,&reply,&status,{}); }, "机器码");
    require(fs::is_empty(downloads) && !fs::exists(staging / "ota_job_job2.lock") &&
            !fs::exists(staging / "ota_job_job2.json") && !fs::exists("/run/launch"),"拒绝前已执行");
    for (const auto& entry : fs::directory_iterator(root))
        require(entry.path().filename().string().find("consumed-") != 0,"非法身份消费审批");
}

void machineView(OtaService& service, const std::string& token) {
    using namespace maintenance_v2;
    OtaStatus final;
    require(service.readFinal("job2","GW:01",token,final) && final.stage == "completed" &&
            !service.readFinal("job2","GW:02",token,final), "机器码定点核账不正确");
    Options options;
    options.requiredHalMode = "1";
    DirectConfig config;
    config.otaAppConfigFile = "/run/mqtt-service.json";
    OtaJobRecord job;
    job.jobId = "job2";
    job.version = "v2";
    job.halMode = "1";
    OtaStore store(options);
    OtaConfig ota;
    job.machineCode = "GW:02";
    require(!store.view(ota,job).terminal(),"V2 认可异机终态");
    job.machineCode = "GW:01";
    std::string error;
    require(store.saveJob(job,&error) && runTransactionHelper(config,options,job.jobId,"ota-watch") == 0 &&
            store.loadJob(job.jobId,&job) && job.finalStage == "completed","带冒号的机器码未完成 V2 核账");
}
}
