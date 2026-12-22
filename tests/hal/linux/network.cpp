#include "hardware_tree.hpp"
#include "peripherals.hpp"
#include "edge_gateway/hal/bridge/driver_main.hpp"
#include "edge_gateway/hal/linux/can.hpp"
#include "../../../src/hal/bridge/network.hpp"
#include "../../../src/hal/linux/digest.hpp"
#include <deque>
#include <linux/rtnetlink.h>
#include <sys/inotify.h>

namespace hal_test {
extern std::function<void()> changeDirectory;
extern std::string watchedDirectory;
extern int directoryFailure;
extern ino_t failStatOnce;
extern int failReadOnce, skipStat;
extern int watchFailure, queueFailure;
extern int initFailure, socketFailure, bindFailure;
extern std::deque<int> directoryReads, routeReads;
namespace {
struct NetworkTree : Tree {
    fs::path net = sys / "class/net";
    NetworkTree() : Tree(false) {
        linkDirectory(sys / "devices/can", net / "can0/device");
        linkDirectory(sys / "devices/modem", net / "usb0/device");
        linkDirectory(sys / "devices/last", net / "zzz0/device");
        for (auto name : {"lo", "sit0"}) ensureDirectory(net / name);
    }
};

unsigned fixedIndex(const char*) { return 7; }
struct NetworkManager : Manager {
    std::function<void()> beforeOuterCheck;
    std::function<void(const std::string&, bool)> beforeResolve;
    unsigned (*indexOf)(const char*) = fixedIndex;
    LinuxHardwareProbe probe;
    std::string modem = "net-" + linux_detail::sha256Hex("devices/modem");
    explicit NetworkManager(const Tree& tree) : probe(tree.roots) {
        positions["CAN1"] = {"ifindex:7", "net:net-" + linux_detail::sha256Hex("devices/can")};
    }
    Result<NetworkCheck> watchNetwork() const override {
        auto watch = probe.watchNetwork();
        if (!watch || !beforeOuterCheck) return watch;
        return NetworkCheck([this, check = std::move(watch.value())] {
            beforeOuterCheck();
            return check();
        });
    }
    Result<Keys> resolve(const std::string& name) const override {
        if (beforeResolve) beforeResolve(name, !locks.active->owners.empty());
        if (name == "can0" || name == "usb0")
            return bridge::resolveNetwork(probe, name, name == "usb0" ? &modem : nullptr, indexOf);
        return Manager::resolve(name);
    }
};

// 只做装配。即使意外走到建套接字的路径也不能接触真实 CAN。
struct NoSocket : CanOps {
    mutable unsigned calls = 0;
    int create() const override { ++calls; return -1; }
};

void networkStartup(bool modem, bool changes = false, int round = 0, bool held = false) {
    NetworkTree tree;
    Rig rig;
    auto manager = std::make_shared<NetworkManager>(tree);
    manager->board = rig.manager->board;
    manager->aliases = rig.manager->aliases;
    rig.manager = manager;
    auto ops = std::make_shared<NoSocket>();
    auto backend = std::make_shared<LinuxCanBackend>(manager, rig.state, ops);
    auto first = tree.inspect();
    CHECK(first.network.size() == 5 && first.network.count("eth0") && first.network.count("eth1"));
    CHECK(!first.network.count("lo") && !first.network.count("sit0"));
    CHECK(first.network.at("usb0").physical == manager->modem && first.network.count("can0"));
    if (modem) {
        rig.profile.network.modem = "usb0";
        rig.profile.network.atPort = "/dev/ttyUSB1";
        rig.binding.approvedModem = manager->modem;
        rig.binding.approvedAtPort = manager->aliases.at("/dev/ttyUSB1");
        rig.binding.approvedSerial["S1"] = manager->positions.at("S1");
        auto& mappings = rig.evidence.mappings.emplace();
        for (auto name : {"/dev/ttyAS0", "/dev/ttyAS16", "/dev/ttySP1", "/dev/ttyUSB1"})
            mappings.serial[name] = manager->aliases.at(name);
        mappings.network = rig.profile.network.physical;
        mappings.network["usb0"] = manager->modem;
    }
    CHECK(rig.bound());
    const auto link = tree.net / (modem ? "usb0" : "can0") / "device";
    auto run = [&](int expected, std::optional<ErrorCode> code, bool acquired = false) {
        auto calls = manager->locks.calls;
        auto result = rig.assembleOne("CAN1", BackendKind::Can, manager->positions.at("CAN1"), backend);
        if (code) fails(result, *code);
        else CHECK(result && result.value().leases.count("CAN1"));
        CHECK(bridge::driverMain([&] { bridge::checked(std::move(result)); return 0; }) == expected);
        CHECK(manager->locks.calls == calls + (!code || acquired));
        CHECK(manager->locks.active->owners.empty() && !ops->calls);
    };
    if (changes && !modem) {
        static unsigned calls = 0;
        manager->indexOf = [](const char*) -> unsigned { return ++calls == 1 ? 7 : 8; };
        run(1, ErrorCode::ReadbackFailed);
        CHECK(calls == 2);
        manager->indexOf = fixedIndex;
        run(0, {});
        return;
    }
    if (changes) {
        const auto last = tree.net / "zzz0/device";
        const auto usb = tree.net / "usb0";
        const auto target = tree.sys / "devices/modem";
        unsigned count = 0;
        auto replace = [&](bool healthy) {
            fs::rename(usb, tree.tmp.path / ("old" + std::to_string(++count)));
            ensureDirectory(usb);
            if (healthy) linkDirectory(target, link);
        };
        if (round) {
            // 只在指定的蜂窝解析中计数，排除装配快照和 CAN 自己的扫描。
            auto inject = [&](std::function<void()> change, bool twice = false, bool duringCan = false) {
                bool started = false, fired = false;
                int remaining = round;
                std::function<void()> visit = [&] {
                    if (--remaining) changeDirectory = visit;
                    else {
                        fired = true;
                        change();
                    }
                };
                auto arm = [&] { watchedDirectory = last; changeDirectory = visit; };
                manager->beforeResolve = [&](const std::string& name, bool locked) {
                    if (started || locked != held || name != (duringCan ? "can0" : "usb0")) return;
                    started = true;
                    if (duringCan) {
                        fired = true;
                        change();
                    } else if (twice) {
                        watchedDirectory = tree.net / "can0/device";
                        changeDirectory = [&] { replace(false); arm(); };
                    } else arm();
                };
                run(1, ErrorCode::ReadbackFailed, held);
                manager->beforeResolve = {};
                CHECK(started && fired && !changeDirectory);
                watchedDirectory.clear();
            };
            // 锁前才能从稳定缺失起步，持锁组先在两次解析之间撤掉链接。
            if (!held) {
                fs::remove(link);
                inject([&] { replace(true); });
                run(0, {});
            }
            inject([&] { replace(false); });
            run(78, ErrorCode::MissingCapability);
            replace(true);
            run(0, {});
            inject([&] { replace(true); }, true);
            run(0, {});
            inject([&] { fs::rename(usb, tree.tmp.path / "removed"); });
            run(78, ErrorCode::MissingCapability);
            fs::rename(tree.tmp.path / "removed", usb);
            run(0, {});
            inject([&] { replace(true); });
            run(0, {});
            inject([&] { fs::remove(link); linkDirectory(target, link); });
            run(0, {});
            inject([&] { fs::rename(target, tree.tmp.path / "saved"); ensureDirectory(target); });
            run(0, {});
            inject([&] { fs::remove(tree.net / "lo"); ensureDirectory(tree.net / "lo"); });
            run(0, {});
            inject([&] {
                const auto old = tree.tmp.path / "oldnet";
                fs::rename(tree.net, old);
                ensureDirectory(tree.net);
                for (auto name : {"eth0", "eth1", "can0", "usb0", "lo", "sit0", "zzz0"})
                    fs::rename(old / name, tree.net / name);
            });
            run(0, {});
            inject([&] { ensureDirectory(tree.net / "added"); });
            run(0, {});
            inject([&] { fs::remove(tree.net / "added"); });
            run(0, {});
            // 恢复原对象后逐项比对也相同，必须靠事件发现变化。
            inject([&] { fs::rename(link, usb / "saved"); fs::rename(usb / "saved", link); });
            run(0, {});
            if (round == 2) {
                // 蜂窝扫描已返回，CAN 开始扫描前撤掉链接。两次单独扫描都不会看到中途变化。
                inject([&] { fs::remove(link); }, false, true);
                run(78, ErrorCode::MissingCapability);
                linkDirectory(target, link);
                run(0, {});
            }
            return;
        }
        auto duringLast = [&](std::function<void()> change) {
            watchedDirectory = last;
            changeDirectory = std::move(change);
            run(1, ErrorCode::ReadbackFailed);
            CHECK(!changeDirectory);
        };
        fs::remove(link);
        duringLast([&] { replace(true); });
        run(0, {});
        duringLast([&] { replace(false); });
        run(78, ErrorCode::MissingCapability);
        replace(true);
        // 开始和结束都有正确链接，中途读到的却是无链接的另一个同名接口。
        watchedDirectory = tree.net / "can0/device";
        changeDirectory = [&] {
            replace(false);
            watchedDirectory = last;
            changeDirectory = [&] { replace(true); };
        };
        run(1, ErrorCode::ReadbackFailed);
        CHECK(!changeDirectory && count == 5);
        run(0, {});
        duringLast([&] {
            const auto old = tree.tmp.path / "oldnet";
            fs::rename(tree.net, old);
            ensureDirectory(tree.net);
            for (auto name : {"eth0", "eth1", "can0", "usb0", "lo", "sit0", "zzz0"})
                fs::rename(old / name, tree.net / name);
        });
        run(0, {});
        duringLast([&] { ensureDirectory(tree.net / "added"); });
        run(0, {});
        duringLast([&] { fs::remove(tree.net / "added"); });
        run(0, {});
        // 名称、路径字符串不变，分别只换接口、链接或目标目录。
        duringLast([&] { replace(true); });
        run(0, {});
        duringLast([&] { fs::remove(link); linkDirectory(target, link); });
        run(0, {});
        duringLast([&] { fs::rename(target, tree.tmp.path / "saved"); ensureDirectory(target); });
        run(0, {});
        duringLast([&] { fs::remove(tree.net / "lo"); ensureDirectory(tree.net / "lo"); });
        run(0, {});
        duringLast([&] { fs::remove(link); });
        run(78, ErrorCode::MissingCapability);
        duringLast([&] { linkDirectory(target, link); });
        run(0, {});
        return;
    }
    // 只在核对目标物理目录时失败一次，其他接口、索引及装机记录始终不变。
    struct stat info{};
    CHECK(!stat(link.c_str(), &info));
    failStatOnce = info.st_ino;
    run(1, ErrorCode::ReadbackFailed);
    CHECK(!failStatOnce);
    run(0, {});
    fs::remove(link);
    linkDirectory(tree.sys / "devices/other", link);
    run(78, ErrorCode::WrongBoard);
    fs::remove(link);
    fs::remove(link.parent_path());
    run(78, ErrorCode::MissingCapability);
}

struct Registration : MemoryResources {
    using MemoryResources::MemoryResources;
    unsigned registrations = 0;
    bool attached(const std::string&, std::weak_ptr<Ownership>) override {
        ++registrations;
        return true;
    }
};

enum class Phase { Scan, BeforeLock, Publish };
enum class Change { Redirect, Replace, Restore, Jump };

void networkParents(Phase phase) {
    for (auto change : {Change::Redirect, Change::Replace, Change::Restore, Change::Jump}) {
        NetworkTree tree;
        const auto devices = tree.sys / "devices";
        const auto slot = devices / "slot";
        const auto old = devices / "old-slot";
        const auto device = tree.net / "can0/device";
        fs::remove(device);
        linkDirectory(slot / "can", device);
        ensureDirectory(devices / "spare/can");
        if (change == Change::Jump) {
            // 跳转途中经过再退出的目录不会出现在最终规范路径中。
            fs::remove(device);
            ensureDirectory(devices / "via");
            fs::create_directory_symlink("via/../slot", devices / "jump");
            fs::create_directory_symlink(devices / "jump/can", device);
        }
        Rig rig;
        auto manager = std::make_shared<NetworkManager>(tree);
        manager->board = rig.manager->board;
        manager->aliases = rig.manager->aliases;
        manager->positions["CAN1"] = {"ifindex:7", "net:net-" + linux_detail::sha256Hex("devices/slot/can")};
        rig.manager = manager;
        auto backend = std::make_shared<Registration>(manager, rig.state);
        rig.registry[BackendKind::Can] = rig.registry[BackendKind::Service] = backend;
        rig.plan.required = rig.plan.installed = rig.plan.authorized = {"CAN1", "monitor"};
        unsigned visits = 0, checks = 0;
        std::function<void()> visit = [&] {
            if (++visits == 1) {
                changeDirectory = visit;
                return;
            }
            CHECK(*backend->held == (phase == Phase::Publish ? 2u : 0u));
            if (change == Change::Jump) {
                fs::rename(devices / "via", old);
                fs::rename(old, devices / "via");
                return;
            }
            fs::rename(slot, old);
            if (change == Change::Redirect) fs::create_directory_symlink("spare", slot);
            if (change == Change::Replace) ensureDirectory(slot / "can");
            if (change == Change::Restore) fs::rename(old, slot);
        };
        auto arm = [&] {
            watchedDirectory = tree.net / "zzz0/device";
            changeDirectory = visit;
        };
        auto transient = [](auto result) {
            fails(result, ErrorCode::ReadbackFailed);
            CHECK(bridge::driverMain([&] { bridge::checked(std::move(result)); return 0; }) == 1);
        };
        if (phase == Phase::Scan) {
            auto watch = manager->probe.watchNetwork();
            CHECK(watch);
            arm();
            transient(watch.value()());
        } else {
            // 只包装装配层的闭包。两个端子各在申请前核对一次，第 3 次才是持锁交付检查。
            const unsigned trigger = phase == Phase::Publish ? 3 : 1;
            manager->beforeOuterCheck = [&] { if (++checks == trigger) arm(); };
            transient(rig.reload());
            CHECK(checks == trigger);
            manager->beforeOuterCheck = {};
        }
        CHECK(visits == 2 && !changeDirectory);
        watchedDirectory.clear();
        CHECK(manager->locks.calls == (phase == Phase::Publish ? 2u : 0u));
        CHECK(manager->locks.active->empty() && !*backend->held && !backend->registrations);
        auto current = tree.inspect().network.at("can0");
        CHECK(current.devicePath == (change == Change::Redirect ? "devices/spare/can" : "devices/slot/can"));
        auto retry = [&] { return bridge::driverMain([&] { bridge::checked(rig.reload()); return 0; }); };
        if (change == Change::Redirect) {
            CHECK(retry() == 78 && !backend->registrations);
            fs::remove(slot);
            fs::rename(old, slot);
        }
        CHECK(retry() == 0 && backend->registrations == 2);
        CHECK(manager->locks.active->empty() && !*backend->held);
    }
}

void networkNotifications(bool route) {
    NetworkTree tree;
    LinuxHardwareProbe probe(route ? LinuxProbeRoots{} : tree.roots);
    auto& reads = route ? routeReads : directoryReads;
    auto descriptors = [] {
        std::set<int> result;
        std::vector<int> numbers;
        for (const auto& entry : fs::directory_iterator("/proc/self/fd"))
            numbers.push_back(std::stoi(entry.path().filename().string()));
        // 目录迭代器已经关闭，不把它自己临时打开的描述符误计为基线。
        for (int number : numbers)
            if (fcntl(number, F_GETFD) >= 0) result.insert(number);
        return result;
    };
    const auto baseline = descriptors();
    auto exact = [](const auto& result, int error) {
        fails(result, ErrorCode::ReadbackFailed);
        CHECK(result.error().reason == "无法完整核对设备目录或属性，错误号 " + std::to_string(error));
    };
    auto fresh = [&] {
        CHECK(descriptors() == baseline);
        auto watch = probe.watchNetwork();
        CHECK(watch && watch.value()());
        for (int descriptor : descriptors()) {
            if (baseline.count(descriptor)) continue;
            auto flags = fcntl(descriptor, F_GETFD);
            CHECK(flags >= 0 && (flags & FD_CLOEXEC));
        }
    };
    auto failure = [&](int& injection, int error) {
        injection = error;
        exact(probe.watchNetwork(), error);
        CHECK(!injection);
        fresh();
    };
    if (route) {
        failure(socketFailure, EMFILE);
        failure(bindFailure, EACCES);
    } else {
        failure(initFailure, EMFILE);
        failure(initFailure, ENFILE);
    }
    auto receive = [&](std::deque<int> input, int error, size_t remaining) {
        reads = std::move(input);
        {
            auto watch = probe.watchNetwork();
            CHECK(watch);
            auto result = watch.value()();
            if (error) {
                exact(result, error);
                auto copy = watch.value();
                exact(copy(), error);
            } else CHECK(result);
            CHECK(reads.size() == remaining);
        }
        reads.clear();
        fresh();
    };
    const int event = route ? -int(RTM_NEWLINK) : -int(IN_MOVED_FROM);
    receive({EINTR, EINTR, EAGAIN}, 0, 0);
    receive({EINTR, event, EAGAIN}, ESTALE, 1);
    receive({event, event, EAGAIN}, ESTALE, 2);
    receive({0, EAGAIN}, ESTALE, 1);
    receive({EINTR, ENOBUFS, EAGAIN}, ENOBUFS, 1);
    receive({EIO, EAGAIN}, EIO, 1);
    receive({EBADF, EAGAIN}, EBADF, 1);
    CHECK(descriptors() == baseline);
}

void networkMonitor() {
    NetworkTree tree;
    LinuxHardwareProbe probe(tree.roots);
    auto expect = [&](int error) {
        auto result = probe.scan();
        fails(result, ErrorCode::ReadbackFailed);
        CHECK(result.error().reason == "无法完整核对设备目录或属性，错误号 " + std::to_string(error));
        CHECK(!watchFailure && !queueFailure && probe.scan());
    };
    for (auto error : {ENOSPC, EACCES, EMFILE}) {
        watchFailure = error;
        expect(error);
    }
    for (auto error : {EIO, EBADF, ENOBUFS}) {
        queueFailure = error;
        expect(error);
    }
    for (int event : {IN_Q_OVERFLOW, IN_IGNORED, IN_UNMOUNT}) {
        queueFailure = -event;
        expect(ESTALE);
    }
}

void recheckErrors() {
    NetworkTree tree;
    auto dev = tree.tmp.path / "serial-nodes";
    fs::rename(tree.dev, dev);
    tree.roots.devRoot = dev;
    LinuxHardwareProbe probe(tree.roots);
    auto exact = [](const auto& result, int error) {
        fails(result, ErrorCode::ReadbackFailed);
        CHECK(result.error().reason == "无法完整核对设备目录或属性，错误号 " + std::to_string(error));
        CHECK(!entryStep && !entryFailure && !failStatOnce);
    };
    for (int error : {EMFILE, EIO, ENOENT}) {
        watchedEntry = "serial-nodes";
        entryStep = 3;
        entryFailure = error;
        exact(probe.serialKeys("/dev/ttyAS0"), error);
        watchedEntry = "model";
        entryStep = 2;
        entryFailure = error;
        exact(probe.scan(), error);
    }
    // 根目录、初查和复核目录各调用一次 fstat，随后才比较两个句柄。
    struct stat info{};
    CHECK(!stat(dev.c_str(), &info));
    for (int count : {3, 4}) {
        skipStat = count;
        failStatOnce = info.st_ino;
        exact(probe.serialKeys("/dev/ttyAS0"), EIO);
    }
    // 载波只作诊断，读取它也会经过 net。移除可选属性，第二次打开才准确落在名单复核。
    for (auto name : {"eth0", "eth1"}) CHECK(fs::remove(tree.net / name / "carrier"));
    watchedEntry = "net";
    // 先为 net 固定监听，再枚举，第三次才是重新读取名单。
    entryStep = 3;
    entryFailure = EMFILE;
    exact(probe.scan(), EMFILE);
    CHECK(probe.scan());
    beforeAttributeOpen = [&] {
        fs::rename(tree.tree / "model", tree.tmp.path / "saved");
        put(tree.tree / "model", "replacement");
    };
    exact(probe.scan(), ESTALE);
    CHECK(!beforeAttributeOpen);
}

void networkErrors() {
    NetworkTree tree;
    LinuxHardwareProbe probe(tree.roots, ApprovedEeprom{});
    const auto link = tree.net / "can0/device";
    for (const auto& path : {link, tree.sys / "class/tty/ttyAS0/device",
                             tree.eeprom.parent_path(), tree.eeprom.parent_path() / "driver",
                             tree.sys / "class/gpio/gpiochip496/device/driver",
                             tree.sys / "class/input/event14/device/device/driver", tree.tree}) {
        watchedDirectory = path;
        for (auto error : {EIO, EACCES, EMFILE}) {
            directoryFailure = error;
            auto result = probe.scan();
            fails(result, ErrorCode::ReadbackFailed);
            CHECK(!directoryFailure && result.error().reason == "无法完整核对设备目录或属性，错误号 " + std::to_string(error));
        }
    }
    // 读取目录中断后，不能使用已经拿到的半份清单。
    failReadOnce = 3;
    fails(probe.scan(), ErrorCode::ReadbackFailed);
    CHECK(!failReadOnce);
    watchedDirectory = link;
    changeDirectory = [&] { fs::remove(link); };
    fails(probe.scan(), ErrorCode::ReadbackFailed);
    CHECK(!changeDirectory);
    fs::create_directory_symlink(tree.sys / "absent", link);
    fails(probe.scan(), ErrorCode::ReadbackFailed);
    fs::remove(link);
    linkDirectory(tree.sys / "devices/can", link);
    changeDirectory = [&] {
        fs::rename(link.parent_path(), tree.tmp.path / "old");
        linkDirectory(tree.sys / "devices/can", link);
    };
    fails(probe.scan(), ErrorCode::ReadbackFailed);
    CHECK(!changeDirectory);
    watchedDirectory.clear();
    CHECK(probe.scan());
    auto missing = [](const char*) -> unsigned { errno = ENODEV; return 0; };
    fails(bridge::resolveNetwork(probe, "can0", nullptr, missing), ErrorCode::ReadbackFailed);
    fails(bridge::resolveNetwork(probe, "absent", nullptr, missing), ErrorCode::MissingCapability);
    auto broken = [](const char*) -> unsigned { errno = EIO; return 0; };
    fails(bridge::resolveNetwork(probe, "absent", nullptr, broken), ErrorCode::ReadbackFailed);
}
}

Cases networkTests() {
    return {{"network_can", [] { networkStartup(false); }},
            {"network_modem", [] { networkStartup(true); }},
            {"network_changes", [] { networkStartup(true, true); }},
            {"network_before_lock", [] { networkStartup(true, true, 2); }},
            {"network_under_lock", [] { networkStartup(true, true, 2, true); }},
            {"network_final_before", [] { networkStartup(true, true, 3); }},
            {"network_final_held", [] { networkStartup(true, true, 3, true); }},
            {"network_monitor", networkMonitor},
            {"network_parent_scan", [] { networkParents(Phase::Scan); }},
            {"network_parent_before", [] { networkParents(Phase::BeforeLock); }},
            {"network_parent_publish", [] { networkParents(Phase::Publish); }},
            {"network_interrupt", [] { networkNotifications(false); }},
            {"network_route", [] { networkNotifications(true); }},
            {"network_index", [] { networkStartup(false, true); }},
            {"recheck_errors", recheckErrors}, {"network_errors", networkErrors}};
}
}
