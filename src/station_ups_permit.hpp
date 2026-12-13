#pragma once
#include "edge_gateway/station_time_sync.hpp"
#include "edge_gateway/station_ups_storage.hpp"
#include "station_ccu_ipc_internal.hpp"
#include <fstream>
#include <sstream>

namespace edge_gateway {
// Read-only counterpart of station_journal.ups_order. A health JSON alone never authorizes dispatch.
struct StationUpsPermit {
    std::string data, run, boot;
    StationUpsPermit(std::string persistent, std::string runtime) : data(std::move(persistent)), run(std::move(runtime)) {
        std::ifstream("/proc/sys/kernel/random/boot_id") >> boot;
        ccu_detail::require(validUpsBoot(boot) && data != run);
        ccu_detail::Fd dir;
        ccu_detail::openDirectory(dir, data, false);
        ccu_detail::openDirectory(dir, run, false);
    }
    std::int64_t liveUntil() const noexcept {
        using namespace ccu_ipc;
        try {
            Fd disk, live, order, proof;
            openDirectory(disk, data, false);
            openDirectory(live, run, false);
            constexpr int flags = O_RDONLY | O_CLOEXEC | O_NONBLOCK | O_NOFOLLOW;
            order.reset(openat(live.n, "station-ups-latch.lock", flags));
            require(!flock(order.n, LOCK_SH | LOCK_NB));
            auto absent = [](int fd, const char *name) {
                struct stat st{};
                return fstatat(fd, name, &st, AT_SYMLINK_NOFOLLOW) && errno == ENOENT;
            };
            require(absent(disk.n, "station-ups-shutdown.lock") && absent(disk.n, "station-ups-shutdown.lock.pending") &&
                    absent(live.n, stationUpsRuntimeLatch));
            constexpr auto permit = "station-ups-shutdown.lock.permit";
            proof.reset(openat(live.n, permit, flags));
            auto bytes = readBounded(proof.n, 128, false);
            require(bytes == readFile(data + "/" + permit, false));
            std::istringstream in(bytes);
            std::string tag, id;
            std::int64_t from, until;
            int ready;
            require((in >> tag >> id >> from >> until >> ready) && tag == "ALLOW1" && id == boot &&
                    (ready == 0 || ready == 1) && from >= 0 && until > from && until - from <= 2000 &&
                    bytes == "ALLOW1 " + id + " " + std::to_string(from) + " " + std::to_string(until) + " " +
                             std::to_string(ready) + "\n");
            const auto now = stationMonotonicMs();
            require(now >= from && now < until && flock(proof.n, LOCK_SH | LOCK_NB) && errno == EWOULDBLOCK);
            return until;
        } catch (...) {
            return 0;
        }
    }
};
} // namespace edge_gateway
