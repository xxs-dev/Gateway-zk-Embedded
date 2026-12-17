#include "common.hpp"
#include "edge_gateway/hal/linux/storage.hpp"
#include "edge_gateway/hal/linux/system.hpp"

#include <cstring>
#include <fcntl.h>
#include <sstream>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <sys/un.h>

namespace hal_test {
namespace {

struct Volume {
    Temporary tmp;
    fs::path mount = tmp.path / "data volume";
    fs::path table = tmp.path / "mountinfo";
    fs::path instance = mount / "history/node";
    LinuxStorageBackend storage{mount, "/dev/test", table};
    Volume() { fs::create_directories(instance); }
    void configure(std::string type, std::string options = "rw", std::string super = "rw") {
        struct stat info{};
        CHECK(!stat(mount.c_str(), &info));
        int descriptor = open(mount.c_str(), O_DIRECTORY | O_RDONLY);
        CHECK(descriptor >= 0);
        auto details = get("/proc/self/fdinfo/" + std::to_string(descriptor));
        close(descriptor);
        auto start = details.find("mnt_id:");
        CHECK(start != std::string::npos);
        auto id = std::stoul(details.substr(start + 7));
        auto escaped = mount.string();
        escaped.replace(escaped.find(' '), 1, "\\040");
        put(table, std::to_string(id) + " 12 " + std::to_string(major(info.st_dev)) + ":" +
            std::to_string(minor(info.st_dev)) + " / " + escaped + " " + options +
            ",relatime shared:2 - " + type + " /dev/test " + super + "\n");
    }
};

void mounts() {
    Volume volume;
    auto& storage = volume.storage;
    auto resolve = [&] { return storage.resolve(DataKind::History, "node"); };
    for (auto type : {"vfat", "msdos", "tmpfs", "overlay", "ext2"}) {
        volume.configure(type);
        fails(resolve(), ErrorCode::WrongVolume);
    }
    volume.configure("ext4", "ro");
    fails(resolve(), ErrorCode::PermissionDenied);
    volume.configure("ext4", "rw", "ro");
    fails(resolve(), ErrorCode::PermissionDenied);
    for (auto type : {"xfs", "btrfs", "ext4"}) {
        volume.configure(type);
        CHECK(resolve().value().filesystem == type);
    }
    auto path = resolve().value();
    LinuxStorageBackend other(volume.mount, "/dev/other", volume.table);
    fails(other.sync(path), ErrorCode::WrongVolume);
    fails(storage.resolve(DataKind::History, "../node"), ErrorCode::WrongVolume);
    put(volume.instance / "history.db", "test");
    CHECK(storage.syncFile(path, "history.db") && storage.sync(path));
    fs::create_symlink("history.db", volume.instance / "link");
    fails(storage.syncFile(path, "link"), ErrorCode::WrongVolume);
    fs::rename(volume.instance, volume.mount / "history/old");
    fs::create_directories(volume.instance);
    fails(storage.sync(path), ErrorCode::WrongVolume);
    // 在独立挂载命名空间运行时，另核一次真实内核挂载表。
    if (auto actual = std::getenv("HAL_TEST_MOUNT")) {
        const auto source = std::getenv("HAL_TEST_SOURCE");
        CHECK(source);
        LinuxStorageBackend real(actual, source);
        auto live = real.resolve(DataKind::History, "node");
        CHECK(live && live.value().filesystem == "ext4");
        CHECK(real.syncFile(live.value(), "sample") && real.sync(live.value()));
        CHECK(real.check({live.value(), 1, 544ULL << 20, 1024}));
        LinuxStorageBackend notMounted(volume.mount, source);
        fails(notMounted.resolve(DataKind::History, "node"), ErrorCode::WrongVolume);
    }
}

void space() {
    Volume volume;
    volume.configure("ext4");
    auto& storage = volume.storage;
    for (auto kind : {DataKind::History, DataKind::Alarm, DataKind::Soe}) {
        const auto folder = kind == DataKind::History ? "history" : kind == DataKind::Alarm ? "alarm" : "soe";
        const auto reserve = (kind == DataKind::History ? 544ULL : 528ULL) << 20;
        const auto quota = (kind == DataKind::History ? 128ULL : 16ULL) << 20;
        auto file = volume.mount / folder / "node/subdir/data";
        put(file, "0123456789");
        auto verified = storage.resolve(kind, "node");
        CHECK(verified);
        StoragePlan plan{verified.value(), 8, reserve, quota};
        auto measured = storage.check(plan);
        CHECK(measured && measured.value().used == 10);
        auto available = measured.value();
        available.freeBytes = reserve + plan.cost;
        CHECK(checkSpace(plan, "/dev/test", available));
        --available.freeBytes;
        fails(checkSpace(plan, "/dev/test", available), ErrorCode::InsufficientSpace);
        available.freeBytes += 2;
        CHECK(checkSpace(plan, "/dev/test", available));
        fs::resize_file(file, quota - plan.cost);
        CHECK(storage.check(plan));
        fs::resize_file(file, quota - plan.cost + 1);
        fails(storage.check(plan), ErrorCode::InsufficientSpace);
        plan.reserved = UINT64_MAX;
        fails(storage.check(plan), ErrorCode::InsufficientSpace);
    }
}

void clockStatus() {
    Temporary tmp;
    auto flag = tmp.path / "synchronized";
    auto socketPath = tmp.path / "chronyd.sock";
    const auto until = Deadline{} + 1s;
    LinuxClockBackend clock(flag, socketPath, [=] { return until; });
    for (bool present : {false, true}) {
        if (present) put(flag, "");
        for (bool daemon : {false, true}) {
            int descriptor = -1;
            if (daemon) {
                descriptor = socket(AF_UNIX, SOCK_DGRAM, 0);
                sockaddr_un address{};
                address.sun_family = AF_UNIX;
                CHECK(socketPath.string().size() < sizeof address.sun_path);
                std::strcpy(address.sun_path, socketPath.c_str());
                CHECK(descriptor >= 0 && !bind(descriptor, reinterpret_cast<sockaddr*>(&address), sizeof address));
            }
            auto evidence = clock.sample("rtc0").value();
            CHECK(evidence.timesyncFlag == present && evidence.chronydSocket == daemon);
            CHECK(evidence.ntpChrony() == (present ? TimePrecheck::Pass : TimePrecheck::Warn));
            CHECK(evidence.witnessed(until - 1ns) && !evidence.witnessed(until) && !evidence.witnessed(until + 1ns));
            CHECK(!LinuxClockBackend(flag, socketPath).sample("rtc0").value().witnessed(Deadline{}));
            if (daemon) {
                close(descriptor);
                fs::remove(socketPath);
            }
        }
    }
    put(socketPath, "fake");
    CHECK(!clock.sample("rtc0").value().chronydSocket);
}

void systemd() {
    std::string reply;
    LinuxSystemdProbe probe([&](const std::string& name) -> Result<std::string> {
        CHECK(name == "monitor@node.service");
        return reply;
    });
    auto check = [&](std::string load, std::string active, std::string sub, std::string unit, ServiceState expected) {
        reply = "LoadState=" + load + "\nActiveState=" + active + "\nSubState=" + sub + "\nUnitFileState=" + unit + "\n";
        auto status = probe.query("monitor@node.service").value();
        CHECK(status.state == expected && !status.readiness().ready(3));
        CHECK(status.readiness(3).ready(3) == (expected == ServiceState::Ready));
        CHECK(!status.readiness(3).ready(4));
    };
    check("not-found", "inactive", "dead", "", ServiceState::Missing);
    check("loaded", "inactive", "dead", "disabled", ServiceState::Disabled);
    check("loaded", "activating", "start", "enabled", ServiceState::Starting);
    check("loaded", "active", "running", "enabled", ServiceState::Ready);
    check("loaded", "active", "exited", "enabled", ServiceState::Degraded);
    check("loaded", "failed", "failed", "enabled", ServiceState::Failed);
    check("unexpected", "active", "running", "enabled", ServiceState::Unknown);
    reply += "ActiveState=failed\n";
    fails(probe.query("monitor@node.service"), ErrorCode::ReadbackFailed);
    fails(probe.query("--all.service"), ErrorCode::InvalidProfile);
    fails(probe.query("../start.service"), ErrorCode::InvalidProfile);
}
}

Cases systemTests() {
    return {{"mounts", mounts}, {"T10a_space", space}, {"T09a_clock", clockStatus}, {"systemd", systemd}};
}
}
