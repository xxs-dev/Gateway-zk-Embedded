#include "common.hpp"
#include "edge_gateway/hal/linux/storage.hpp"
#include "edge_gateway/hal/linux/system.hpp"

#include <cstring>
#include <sys/resource.h>
#include <sys/wait.h>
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
    Volume() { ensureDirectory(instance); }
    void configure(std::string type, std::string options = "rw", std::string super = "rw",
                   std::string root = "/") {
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
            std::to_string(minor(info.st_dev)) + " " + root + " " + escaped + " " + options +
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
        CHECK(storage.inspectVolume().value().filesystem == type);
        CHECK(resolve().value().filesystem == type);
    }
    auto path = resolve().value();
    LinuxStorageBackend other(volume.mount, "/dev/other", volume.table);
    fails(other.inspectVolume(), ErrorCode::WrongVolume);
    fails(other.sync(path), ErrorCode::WrongVolume);
    fails(storage.resolve(DataKind::History, "../node"), ErrorCode::WrongVolume);
    put(volume.instance / "history.db", "test");
    CHECK(storage.syncFile(path, "history.db") && storage.sync(path));
    fs::create_symlink("history.db", volume.instance / "link");
    fails(storage.syncFile(path, "link"), ErrorCode::WrongVolume);
    fs::rename(volume.instance, volume.mount / "history/old");
    ensureDirectory(volume.instance);
    fails(storage.sync(path), ErrorCode::WrongVolume);
}

void mountIdentity() {
    Volume volume;
    volume.configure("btrfs", "rw", "rw", "/old\\040snapshot");
    LinuxStorageBackend allowed(volume.mount, "/dev/test", volume.table, "/old snapshot");
    CHECK(allowed.resolve(DataKind::History, "node"));
    fails(volume.storage.resolve(DataKind::History, "node"), ErrorCode::WrongVolume);
    volume.configure("btrfs");
    CHECK(volume.storage.resolve(DataKind::History, "node"));
    fails(allowed.resolve(DataKind::History, "node"), ErrorCode::WrongVolume);
}

void v11Root() {
    Volume fixture;
    auto probe = [&](const struct stat& node) { return inspectV11Root(node, fixture.mount, fixture.table); };
    auto mount = [&](const std::string& source, const std::string& mode = "rw") {
        fixture.configure("ext4", mode);
        auto line = get(fixture.table);
        put(fixture.table, line.replace(line.find("/dev/test"), 9, source));
    };
    struct stat point{}, node{};
    CHECK(!stat(fixture.mount.c_str(), &point));
    node.st_mode = S_IFBLK;
    node.st_rdev = point.st_dev;
    const auto file = fixture.tmp.path / "mmcblk0p5";
    put(file, "x");
    fs::create_symlink(file, fixture.tmp.path / "alias");
    auto link = v11PartitionNode(fixture.tmp.path / "alias");
    CHECK(S_ISLNK(link.st_mode));
    for (const char* source : {V11Root::partition, "/dev/root"}) {
        mount(source);
        auto accepted = probe(node);
        CHECK(accepted.sameDevice && accepted.volume && accepted.origin == source);
        auto other = node;
        ++other.st_rdev;
        for (auto bad : {v11PartitionNode(file), link, other, v11PartitionNode(fixture.tmp.path / "missing")}) {
            if (!S_ISBLK(bad.st_mode)) bad.st_rdev = point.st_dev;
            auto rejected = probe(bad);
            CHECK(!rejected.sameDevice);
            fails(rejected.volume, ErrorCode::WrongVolume);
        }
        mount(source, "ro");
        fails(probe(node).volume, ErrorCode::PermissionDenied);
    }
    mount("/dev/mmcblk0p7");
    fails(probe(node).volume, ErrorCode::WrongVolume);
}

void realMount() {
    auto actual = std::getenv("HAL_TEST_MOUNT");
    auto source = std::getenv("HAL_TEST_SOURCE");
    auto root = std::getenv("HAL_TEST_ROOT");
    CHECK(actual && source && root);
    LinuxStorageBackend real(actual, source, "/proc/self/mountinfo", root);
    auto live = real.resolve(DataKind::History, "node");
    CHECK(live && live.value().filesystem == "ext4");
    CHECK(real.syncFile(live.value(), "sample") && real.sync(live.value()));
    auto small = std::getenv("HAL_TEST_MOUNT_SMALL_VOLUME");
    const auto normal = real.check({live.value(), 1, 544ULL << 20, 1024});
    if (small && !std::strcmp(small, "1")) {
        // 台架的 512 MiB 数据卷必须先拒绝原预留量，再用 64 MiB 核对写入余量和额度。
        fails(normal, ErrorCode::InsufficientSpace);
        auto report = real.check({live.value(), 1, 64ULL << 20, 1024});
        CHECK(report && report.value().freeBytes <= (512ULL << 20));
        fails(real.check({live.value(), 1025, 64ULL << 20, 1024}), ErrorCode::InsufficientSpace);
        std::cout << "小卷已拒绝 544 MiB 预留，64 MiB 预留通过，可用字节 " << report.value().freeBytes << '\n';
    } else {
        CHECK(normal);
    }
    CHECK(fs::is_directory(fs::path(actual) / "history/foreign"));
    fails(real.resolve(DataKind::History, "foreign"), ErrorCode::WrongVolume);
    LinuxStorageBackend direct(actual, source);
    fails(direct.resolve(DataKind::History, "node"), ErrorCode::WrongVolume);
    Volume volume;
    LinuxStorageBackend notMounted(volume.mount, source);
    fails(notMounted.resolve(DataKind::History, "node"), ErrorCode::WrongVolume);
}

void mountFailures() {
    Volume volume;
    volume.configure("ext4");
    put(volume.instance / "file", "x");
    auto& storage = volume.storage;
    auto resolve = [&] { return storage.resolve(DataKind::History, "node"); };
    auto live = resolve().value();
    for (int index = 1; index <= 3; ++index) {
        failMountRead = index;
        fails(resolve(), ErrorCode::WrongVolume);
        CHECK(!failMountRead);
    }
    failMountContents = true;
    fails(resolve(), ErrorCode::WrongVolume);
    CHECK(!failMountContents);
    failMountRead = 4;
    fails(storage.sync(live), ErrorCode::WrongVolume);
    failMountRead = 5;
    fails(storage.syncFile(live, "file"), ErrorCode::WrongVolume);
    failMountRead = 5;
    fails(storage.check({live, 1, 0, 1024}), ErrorCode::ReadbackFailed);
    CHECK(!failMountRead && storage.syncFile(live, "file"));

    // 只给根、用途和实例三个目录留位置，最后一次读取 fdinfo 必须失败。
    rlimit original{};
    CHECK(!getrlimit(RLIMIT_NOFILE, &original));
    auto limit = original;
    limit.rlim_cur = 64;
    CHECK(!setrlimit(RLIMIT_NOFILE, &limit));
    std::vector<int> occupied;
    for (;;) {
        int number = open("/dev/null", O_RDONLY);
        if (number < 0) break;
        occupied.push_back(number);
    }
    CHECK(errno == EMFILE && occupied.size() >= 3);
    for (unsigned i = 0; i < 3; ++i) {
        close(occupied.back());
        occupied.pop_back();
    }
    auto result = resolve();
    CHECK(!setrlimit(RLIMIT_NOFILE, &original));
    for (auto number : occupied) close(number);
    fails(result, ErrorCode::WrongVolume);
    CHECK(resolve());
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
        fs::resize_file(file, 10);
        CHECK(storage.check(plan));
        plan.reserved = UINT64_MAX;
        fails(storage.check(plan), ErrorCode::InsufficientSpace);
    }
}

void clockStatus() {
    Temporary tmp;
    auto flag = tmp.path / "synchronized";
    auto socketPath = tmp.path / "chrony/chronyd.sock";
    fs::create_directory(tmp.path / "chrony");
    fs::create_directory_symlink("chrony", tmp.path / "alias");
    fs::create_symlink("chrony/chronyd.sock", tmp.path / "link");
    const auto until = Deadline{} + 1s;
    auto clock = LinuxClockBackend::forTesting(flag, socketPath, [=] { return until; });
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
            CHECK(!LinuxClockBackend::forTesting(flag, socketPath).sample("rtc0").value().witnessed(Deadline{}));
            if (daemon) {
                for (auto alias : {"alias/chronyd.sock", "link"}) {
                    auto linked = LinuxClockBackend::forTesting(flag, tmp.path / alias);
                    CHECK(!linked.sample("rtc0").value().chronydSocket);
                }
                close(descriptor);
                // 关闭后遗留的节点仍可见，但不提供独立授时见证。
                auto stale = LinuxClockBackend::forTesting(flag, socketPath).sample("rtc0").value();
                CHECK(stale.chronydSocket && !stale.witnessed(Deadline{}));
                fs::remove(socketPath);
            }
        }
    }
    put(socketPath, "fake");
    CHECK(!clock.sample("rtc0").value().chronydSocket);
}

void clockPaths() {
    Temporary tmp;
    auto flag = tmp.path / "time/flag";
    put(flag, "");
    fs::create_directory_symlink("time", tmp.path / "alias");
    fs::create_symlink("time/flag", tmp.path / "link");
    auto check = [&](const std::string& path) {
        return LinuxClockBackend::forTesting(path, path).sample("rtc0").value().timesyncFlag;
    };
    CHECK(check(flag));
    CHECK(!check(tmp.path / "alias/flag") && !check(tmp.path / "link"));
    CHECK(!check(tmp.path / "time/../time/flag") && !check(tmp.path.string() + "//time/flag"));
    CHECK(!chmod(flag.c_str(), 0666) && !check(flag));
    CHECK(!chmod(flag.c_str(), 0600) && !chmod(flag.parent_path().c_str(), 0777) && !check(flag));
}

const std::string invocation = "1234567890abcdef1234567890abcdef";
const std::string unitName = "monitor@node.service";
const std::string running = "LoadState=loaded\nActiveState=active\nSubState=running\n"
                            "UnitFileState=enabled\nInvocationID=" + invocation + "\n";

void serviceWitness() {
    auto reply = running;
    auto credential = std::make_shared<LaunchCredential>(invocation);
    ServiceWitness witness{unitName, invocation, 3, credential};
    auto show = [&](const auto&) -> Result<std::string> { return reply; };
    LinuxSystemdProbe probe(show, [&](const auto&) { return witness; });
    auto unknown = [](const ServiceStatus& status) {
        CHECK(status.state == ServiceState::Unknown && status.readiness().state == ServiceState::Unknown);
        CHECK(!status.readiness().ready(3));
    };
    unknown(LinuxSystemdProbe(show).query(unitName, 3).value());
    unknown(probe.query(unitName).value());
    unknown(probe.query(unitName, 4).value());
    witness.unit = "monitor@other.service";
    unknown(probe.query(unitName, 3).value());
    witness.unit = unitName;
    witness.invocation = "old";
    unknown(probe.query(unitName, 3).value());
    witness.invocation = invocation;
    witness.credential = std::make_shared<LaunchCredential>("old");
    unknown(probe.query(unitName, 3).value());
    witness.credential = credential;
    auto status = probe.query(unitName, 3).value();
    CHECK(status.state == ServiceState::Ready && status.readiness().ready(3) && !status.readiness().ready(4));
    for (auto bad : {"", "invalid", "00000000000000000000000000000000"}) {
        reply = running.substr(0, running.find(invocation)) + bad + "\n";
        fails(probe.query(unitName, 3), ErrorCode::ReadbackFailed);
    }
    reply = running;
    reply.replace(reply.find("enabled"), 7, "unknown");
    fails(probe.query(unitName, 3), ErrorCode::ReadbackFailed);
    reply = running;
    credential->revoke();
    CHECK(!status.readiness().ready(3));
    unknown(probe.query(unitName, 3).value());
    for (auto key : {"LoadState=", "ActiveState=", "SubState=", "UnitFileState=", "InvocationID="}) {
        reply = running;
        auto start = reply.find(key);
        reply.erase(start, reply.find('\n', start) + 1 - start);
        fails(probe.query(unitName, 3), ErrorCode::ReadbackFailed);
    }
}

void systemdProcess() {
    Temporary tmp;
    auto script = tmp.path / "helper";
    auto probe = LinuxSystemdProbe::forTesting(script, 400ms);
    auto descriptors = [] {
        return std::distance(fs::directory_iterator("/proc/self/fd"), fs::directory_iterator{});
    };
    const auto before = descriptors();
    auto clean = [&] {
        CHECK(waitpid(-1, nullptr, WNOHANG) == -1 && errno == ECHILD);
        CHECK(descriptors() == before);
    };
    auto prepare = [&](std::string command) {
        put(script, "#!/bin/sh\n" + command + "\n");
        CHECK(!chmod(script.c_str(), 0700));
    };
    for (auto command : {"while :; do :; done", "exec 1>&-; while :; do :; done"}) {
        prepare(command);
        auto begin = std::chrono::steady_clock::now();
        fails(probe.query(unitName), ErrorCode::Timeout);
        auto elapsed = std::chrono::steady_clock::now() - begin;
        CHECK(elapsed >= 390ms && elapsed < 3s);
        clean();
    }
    for (auto command : {"exit 7", "while :; do printf '%1024s' x; done"}) {
        prepare(command);
        fails(probe.query(unitName), ErrorCode::ReadbackFailed);
        clean();
    }
    prepare("printf '%128s' x; while :; do :; done");
    failOutput = true;
    bool caught = false;
    try { (void)probe.query(unitName); } catch (const std::bad_alloc&) { caught = true; }
    CHECK(caught && !failOutput);
    clean();
    prepare("printf '%s' '" + running + "'");
    CHECK(probe.query(unitName).value().invocation == invocation);
    int input = dup(0), output = dup(1);
    CHECK(input >= 0 && output >= 0);
    close(0);
    close(1);
    auto result = probe.query(unitName);
    CHECK(dup2(input, 0) == 0 && dup2(output, 1) == 1);
    close(input);
    close(output);
    CHECK(result && result.value().invocation == invocation);
    clean();
}

void childReaping() {
    Temporary tmp;
    auto script = tmp.path / "helper";
    put(script, "#!/bin/sh\nexit 0\n");
    CHECK(!chmod(script.c_str(), 0700));
    auto probe = LinuxSystemdProbe::forTesting(script, 400ms);
    for (int scenario = 0; scenario < 4; ++scenario) {
        if (scenario == 3) put(script, "#!/bin/sh\nprintf '%128s' x\nexit 0\n");
        auto child = fork();
        CHECK(child >= 0);
        if (!child) {
            struct sigaction action{};
            sigemptyset(&action.sa_mask);
            action.sa_handler = scenario == 0 ? SIG_IGN : SIG_DFL;
            if (scenario == 1) action.sa_flags = SA_NOCLDWAIT;
            if (sigaction(SIGCHLD, &action, nullptr)) _exit(2);
            forkCalls = killCalls = 0;
            collectChild = scenario == 2;
            if (scenario == 3) {
                // 分配失败触发析构，模拟其他回收者先取走了子进程退出状态。
                failOutput = collectOnFailure = true;
                try { (void)probe.query(unitName); }
                catch (const std::bad_alloc&) {
                    _exit(!failOutput && !collectChild && !killCalls && forkCalls == 1 ? 0 : 5);
                }
                _exit(6);
            }
            auto result = probe.query(unitName);
            if (result || result.error().code != ErrorCode::ReadbackFailed) _exit(3);
            if (collectChild || killCalls || forkCalls != (scenario == 2 ? 1 : 0)) _exit(4);
            _exit(0);
        }
        int status{};
        CHECK(waitpid(child, &status, 0) == child && WIFEXITED(status) && !WEXITSTATUS(status));
    }
}

void systemd() {
    std::string reply;
    LinuxSystemdProbe probe([&](const std::string& name) -> Result<std::string> {
        CHECK(name == "monitor@node.service");
        return reply;
    });
    auto check = [&](std::string load, std::string active, std::string sub, std::string unit, ServiceState expected) {
        reply = "LoadState=" + load + "\nActiveState=" + active + "\nSubState=" + sub + "\nUnitFileState=" + unit + "\nInvocationID=" + invocation + "\n";
        auto status = probe.query("monitor@node.service").value();
        CHECK(status.state == expected && !status.readiness().ready(3));
    };
    check("not-found", "inactive", "dead", "", ServiceState::Missing);
    check("loaded", "inactive", "dead", "disabled", ServiceState::Disabled);
    check("loaded", "activating", "start", "enabled", ServiceState::Starting);
    check("loaded", "active", "running", "enabled", ServiceState::Unknown);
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
    return {{"v11_root", v11Root}, {"v11_contract", v11Contract}, {"child_reaping", childReaping}, {"mounts", mounts}, {"T10a_space", space}, {"T09a_clock", clockStatus}, {"systemd", systemd},
            {"mount_identity", mountIdentity}, {"real_mount", realMount}, {"mount_failures", mountFailures},
            {"clock_paths", clockPaths}, {"service_witness", serviceWitness}, {"systemd_process", systemdProcess}};
}
}
