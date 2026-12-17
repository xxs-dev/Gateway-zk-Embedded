#include "workflow.hpp"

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

void binding() {
    for (const auto& extra : {"typo=yes\n","allow.S1=open,bogus\n","allow.S2=open\n","line.DO1.unknown=2\n",
                              "allow.S1=open\t\n","allow.S1=open","allow.S1=open\r\n","allow.S1=open,open\n"}) {
        install();
        put(etc / "binding.conf", get(etc / "binding.conf") + extra);
        denied([] { inspectInstallation(); }, "HAL");
    }
    for (const auto& key : {"dev:abc", "dev:240:", "dev:240:16:2", "dev:240:4294967296"}) {
        install();
        auto data = get(etc / "binding.conf");
        put(etc / "binding.conf", data.replace(data.find("dev:240:16"), 10, key));
        denied([] { inspectInstallation(); }, "HAL");
    }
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

int main(int argc, char** argv) try {
    using namespace workflow;
    require(argc == 2 && fs::exists("/run/tools/sh") && fs::exists("/run/sign.key"), "测试必须在独立挂载运行");
    const std::string name = argv[1];
    install();
    if (name == "binding") binding();
    else if (name == "maintenance") maintenance();
    else if (name == "direct") direct();
    else upgrade(name);
    return 0;
} catch (const std::exception& ex) {
    std::cerr << ex.what() << std::endl;
    return 1;
}
