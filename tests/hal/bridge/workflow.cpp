#include "workflow.hpp"
#include "edge_gateway/hal/bridge/driver_main.hpp"

// 仅替换硬件采集，保留真实文件、解析、租约、共享锁和准入判断。
extern "C" edge_gateway::hal::Result<edge_gateway::hal::LinuxTopology>
__wrap__ZNK12edge_gateway3hal18LinuxHardwareProbe4scanEv(const edge_gateway::hal::LinuxHardwareProbe*) {
    edge_gateway::hal::LinuxTopology topology;
    auto& board = topology.board;
    board.device = "chip01";
    board.mappings.emplace();
    board.mappings->serial = {{"/dev/ttyAS0", {"dev:240:0"}}, {"/dev/ttyAS16", {"dev:240:16"}},
                              {"/dev/ttySP1", {"dev:240:16"}}};
    board.mappings->network = {{"eth0","mac0"},{"eth1","mac1"}};
    return topology;
}

namespace workflow {
void install(const std::string& nodes = "none") {
    const auto inventory = "device=chip01\ngeneration=3\ninstalledMode=all-in-one\nrole=legacy\ncontrolledNodes=" +
        nodes + "\nstandaloneInstalled=no\nprojectInstalled=no\nupsOwner=none\nclassifiedLegacy=yes\n";
    put(etc / "manufacturer.conf", board);
    put(etc / "inventory.conf", inventory);
    put(etc / "binding.conf", board + "profileId=offline-fixture\napproved=yes\nevidenceSource=manufacturer\n"
        "keys.S1=dev:240:16\nprofileSha256=" + sha256Hex(get(etc / "profile.json")) +
        "\nmanufacturerSha256=" + sha256Hex(board) + "\ninventorySha256=" + sha256Hex(inventory) + "\n");
}

void driverBinding() {
    auto load = [] {
        return driverMain([] { auto site = StartupHalBridge::load(); return site.manager ? 0 : 1; });
    };
    fs::remove(etc / "binding.conf");
    require(load() == EX_CONFIG, "缺绑定时驱动未按配置错误退出");
    put(etc / "binding.conf", "invalid=local-only");
    require(load() == EX_CONFIG, "错误绑定未被拒绝");
    install();
    const auto record = etc / "binding.conf";
    put(record, get(record) + "allow.S1=open,configure\n");
    auto first = StartupHalBridge::load();
    require(first.manager && !load(), "两个实例未能共享有效装机记录");
    const Endpoint port{"chip01", "S1", BackendKind::Serial, {"dev:240:16"}, 3};
    auto request = [&](Action action) {
        return driverMain([&] {
            auto guard = checked(first.manager->grant(port, action));
            require(guard && guard->current(), "没有有效授权");
            return 0;
        });
    };
    require(request(Action::Configure) == 0 && request(Action::Transmit) == EX_CONFIG, "授权范围不符");
    put(etc / "replacement", get(record));
    fs::rename(etc / "replacement", record);
    require(request(Action::Configure) == EXIT_FAILURE, "换代时不能判成没有权限");
    first = StartupHalBridge::load();
    require(request(Action::Configure) == 0, "重新加载后授权未恢复");
}

void binding() {
    for (const auto& test : std::map<std::string, std::string>{
             {"typo=yes\n","未知字段 typo"}, {"allow.S1=open,bogus\n","端子动作无效 bogus"},
             {"allow.S2=open\n","未知字段 allow.S2"}, {"line.DO1.unknown=2\n","未知字段 line.DO1.unknown"},
             {"allow.S1=open\t\n","记录含非法字符"}, {"allow.S1=open","末行被截断"},
             {"allow.S1=open\r\n","记录含非法字符"}, {"allow.S1=open,open\n","列表重复"}}) {
        install();
        put(etc / "binding.conf", get(etc / "binding.conf") + test.first);
        denied([] { inspectInstallation(); }, test.second);
    }
    for (const auto& key : {"dev:abc", "dev:240:", "dev:240:16:2", "dev:240:4294967296"}) {
        install();
        auto data = get(etc / "binding.conf");
        put(etc / "binding.conf", data.replace(data.find("dev:240:16"), 10, key));
        denied([] { inspectInstallation(); }, std::string(key) == "dev:240:" ? "物理键无效" : "串口设备号格式无效");
    }
    install();
    const auto local = fs::path("/usr/local/lib/systemd/system");
    fs::create_directories(local);
    put(local / "station-time-witness.service", "station");
    denied([] { inspectInstallation(); }, "旧节点");
    fs::remove(local / "station-time-witness.service");
    fs::permissions(local, fs::perms::none);
    denied([] { inspectInstallation(); }, "单元搜索根不可信");
    fs::permissions(local, fs::perms::owner_all);
    install("chip01:coordinator");
    denied([] { inspectInstallation(); }, "受控");
    install();
    fs::create_directory("/opt/gateway-2.0");
    denied([] { inspectInstallation(); }, "旧节点");
    fs::remove("/opt/gateway-2.0");
    for (const auto& name : {"manufacturer.conf","inventory.conf","profile.json","binding.conf"}) {
        auto site = inspectInstallation().detectBoard();
        auto file = etc / name;
        File writer(open(file.c_str(), O_RDWR));
        require(writer && flock(writer.number, LOCK_EX | LOCK_NB) < 0 && errno == EWOULDBLOCK, "缺共享锁");
        put(etc / "new", get(file));
        fs::rename(etc / "new", file);
        require(!site.boundProfile(), "换代后旧绑定仍可使用");
    }
    auto site = inspectInstallation().detectBoard();
    put(etc / "manufacturer.conf", "x" + board.substr(1));
    require(!site.boundProfile(), "同长度改写未失效");
}
}

namespace edge_gateway::hal::bridge { int ownerCommand(int, char**); }
int main(int argc, char** argv) try {
    if (argc == 4 || (argc == 2 && std::string(argv[1]) == "settle")) return edge_gateway::hal::bridge::ownerCommand(argc, argv);
    using namespace workflow;
    require(argc == 2 && fs::exists("/run/tools/sh") && fs::exists("/run/sign.key"), "测试必须在独立挂载运行");
    const std::string name = argv[1];
    install();
    if (name == "driver_binding") driverBinding();
    else if (name == "binding") binding();
    else if (name == "maintenance") maintenance();
    else if (name == "direct") direct();
    else upgrade(name);
    return 0;
} catch (const std::exception& ex) {
    std::cerr << ex.what() << std::endl;
    return 1;
}
