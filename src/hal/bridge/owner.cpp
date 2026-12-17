#include "ota_records.hpp"
#include "edge_gateway/ota_service.hpp"
#include <iostream>
#include <thread>

namespace edge_gateway::hal::bridge {

int ownerCommand(int argc, char** argv) try {
    require((argc == 4 || argc == 2) && enabled(), "验收者必须独立启用 HAL");
    OtaConfig config;
    config.enabled = true;
    OtaService service(config);
    if (argc == 2) {
        require(std::string(argv[1]) == "settle", "未知收尾动作");
        // 开机不重建业务见证。只允许已取得提交回执的活动事务继续收尾。
        const bool pending = records::exists("hal-pending");
        struct stat info{};
        require(lstat("/opt/modbus-gateway/ota/staging/ota-in-progress", &info) && errno == ENOENT,
                "仍有在途安装");
        if (!pending && access("/opt/modbus-gateway/ota/staging/ota_active_job.txt", F_OK) && errno == ENOENT)
            return 0;
        Fields active(contents(trustedFile(records::staging, "ota_active_job.txt").number, 256));
        active.exact({"jobId", "token"});
        const auto& job = active.at("jobId");
        const auto& token = active.at("token");
        const auto id = records::key(job, token);
        if (!pending && !records::exists("accepted-" + id)) return 0;
        Fields proof(records::validateProof(id, false));
        require(recordedMachineCode(proof.at("machine")) && proof.at("job") == job && proof.at("token") == token, "验收事务不一致");
        require(!mkdir(records::witnesses, 0755) || errno == EEXIST, "无法创建运行锁目录");
        service.reconcileJob(job, proof.at("machine"), token, true);
        OtaStatus status;
        require(!records::exists("hal-pending") && service.readFinal(job, proof.at("machine"), token, status) &&
                status.stage == "completed", "未完成受限事务核账");
        return 0;
    }
    const std::string action(argv[1]), job(argv[2]), token(argv[3]);
    const auto id = records::key(job, token);
    if (action == "check") {
        OtaHalBridge::checkOwner(job, token);
        return 0;
    }
    require(action == "watch", "未知验收动作");
    Fields frozen(records::read("prepared-" + id));
    require(validMachineCode(frozen.at("machine")) && frozen.at("job") == job && frozen.at("token") == token, "看护任务身份不一致");
    const auto active = "jobId=" + job + "\ntoken=" + token + "\n";
    const auto marker = "watching-" + id;
    const auto expected = records::read("executing-" + id);
    for (;;) {
        if (contents(trustedFile(records::staging, "ota_active_job.txt").number) != active) return 0;
        if (!records::exists(marker)) records::save(marker, expected);
        require(records::read(marker) == expected, "验收者交接不匹配");
        service.reconcileJob(job, frozen.at("machine"), token);
        OtaStatus status;
        if (service.readFinal(job, frozen.at("machine"), token, status) &&
            (status.stage == "completed" || status.stage == "failed")) return 0;
        std::this_thread::sleep_for(std::chrono::seconds(1));
    }
} catch (const std::exception& error) {
    std::cerr << error.what() << std::endl;
    return 1;
}

}

#ifndef HAL_OWNER_TEST
int main(int argc, char** argv) {
    return edge_gateway::hal::bridge::ownerCommand(argc, argv);
}
#endif
