#include "ota_records.hpp"
#include "edge_gateway/ota_service.hpp"
#include <iostream>
#include <thread>

namespace edge_gateway::hal::bridge {

int ownerCommand(int argc, char** argv) try {
    require(argc == 4 && enabled(), "验收者必须独立启用 HAL");
    const std::string action(argv[1]), job(argv[2]), token(argv[3]);
    const auto id = records::key(job, token);
    if (action == "check") {
        OtaHalBridge::checkOwner(job, token);
        return 0;
    }
    require(action == "watch", "未知验收动作");
    OtaConfig config;
    config.enabled = true;
    OtaService service(config);
    const auto active = "jobId=" + job + "\ntoken=" + token + "\n";
    const auto marker = "watching-" + id;
    const auto expected = records::read("executing-" + id);
    for (;;) {
        if (contents(trustedFile(records::staging, "ota_active_job.txt").number) != active) return 0;
        if (!records::exists(marker)) records::save(marker, expected);
        require(records::read(marker) == expected, "验收者交接不匹配");
        service.reconcilePendingJobs();
        for (const auto& status : service.loadFinalStatusesReadOnly().items)
            if (status.jobId == job && status.occurrenceId == token &&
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
