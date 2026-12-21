#include "hardware_tree.hpp"
#include "peripherals.hpp"
#include "edge_gateway/hal/bridge/driver_main.hpp"
#include "edge_gateway/hal/linux/can.hpp"
#include "../../../src/hal/bridge/network.hpp"
#include "../../../src/hal/linux/digest.hpp"

namespace hal_test {
extern std::function<void()> changeDirectory;
extern std::string watchedDirectory;
extern int directoryFailure;
extern ino_t failStatOnce;
extern int failReadOnce;
namespace {
struct NetworkTree : Tree {
    fs::path net = sys / "class/net";
    NetworkTree() : Tree(false) {
        linkDirectory(sys / "devices/can", net / "can0/device");
        linkDirectory(sys / "devices/modem", net / "usb0/device");
        for (auto name : {"lo", "sit0"}) ensureDirectory(net / name);
    }
};

unsigned fixedIndex(const char*) { return 7; }
struct NetworkManager : Manager {
    LinuxHardwareProbe probe;
    std::string modem = "net-" + linux_detail::sha256Hex("devices/modem");
    explicit NetworkManager(const Tree& tree) : probe(tree.roots) {
        positions["CAN1"] = {"ifindex:7", "net:net-" + linux_detail::sha256Hex("devices/can")};
    }
    Result<Keys> resolve(const std::string& name) const override {
        if (name == "can0" || name == "usb0")
            return bridge::resolveNetwork(probe, name, name == "usb0" ? &modem : nullptr, fixedIndex);
        return Manager::resolve(name);
    }
};

// 只做装配。即使意外走到建套接字的路径也不能接触真实 CAN。
struct NoSocket : CanOps {
    mutable unsigned calls = 0;
    int create() const override { ++calls; return -1; }
};

void networkStartup(bool modem) {
    NetworkTree tree;
    Rig rig;
    auto manager = std::make_shared<NetworkManager>(tree);
    manager->board = rig.manager->board;
    manager->aliases = rig.manager->aliases;
    rig.manager = manager;
    auto ops = std::make_shared<NoSocket>();
    auto backend = std::make_shared<LinuxCanBackend>(manager, rig.state, ops);
    auto first = tree.inspect();
    CHECK(first.network.size() == 4 && first.network.count("eth0") && first.network.count("eth1"));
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
    auto run = [&](int expected, std::optional<ErrorCode> code) {
        auto calls = manager->locks.calls;
        auto result = rig.assembleOne("CAN1", BackendKind::Can, manager->positions.at("CAN1"), backend);
        if (code) fails(result, *code);
        else CHECK(result && result.value().leases.count("CAN1"));
        CHECK(bridge::driverMain([&] { bridge::checked(std::move(result)); return 0; }) == expected);
        CHECK(manager->locks.calls == calls + (code ? 0 : 1));
        CHECK(manager->locks.active->owners.empty() && !ops->calls);
    };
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

void networkErrors() {
    NetworkTree tree;
    LinuxHardwareProbe probe(tree.roots);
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
            CHECK(!directoryFailure && result.error().reason.find(std::to_string(error)) != std::string::npos);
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
            {"network_errors", networkErrors}};
}
}
