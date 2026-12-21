#include "edge_gateway/hal/linux/hardware.hpp"
#include "edge_gateway/gateway_daemon.hpp"
#include <cstdlib>

using namespace edge_gateway::hal;

// 只要驱动试图构造直连串口就让用例失败，连打开设备的机会也不给。
extern "C" void __wrap__ZN12edge_gateway15PosixSerialPortC1ENS_17SerialPortOptionsE() {
    std::_Exit(97);
}

namespace {
const std::map<std::string, Keys> ports{
    {"/dev/ttyAS0", {"dev:240:0"}}, {"/dev/ttyAS16", {"dev:240:16"}},
    {"/dev/ttySP1", {"dev:240:16"}}, {"/dev/ttyAS15", {"dev:240:15"}}
};
}

// 只模拟板卡和物理端口。装机记录、文件锁和驱动入口均使用原实现。
extern "C" Result<LinuxTopology>
__wrap__ZNK12edge_gateway3hal18LinuxHardwareProbe4scanEv(const LinuxHardwareProbe*) {
    LinuxTopology topology;
    topology.board.device = "chip01";
    topology.board.mappings.emplace();
    topology.board.mappings->serial = ports;
    topology.board.mappings->network = {{"eth0", "mac0"}, {"eth1", "mac1"}};
    return topology;
}

extern "C" Result<Keys>
__wrap__ZNK12edge_gateway3hal18LinuxHardwareProbe10serialKeysERKNSt7__cxx1112basic_stringIcSt11char_traitsIcESaIcEEE(
    const LinuxHardwareProbe*, const std::string& name) {
    if (!ports.count(name)) return Error{ErrorCode::Unrecognized, name, "未知测试端口"};
    return ports.at(name);
}

// 两个实例已经持有租约。跳过后台采集，继续走真实的信号等待和停机流程。
extern "C" void __wrap__ZN12edge_gateway13GatewayDaemon5startEv(edge_gateway::GatewayDaemon*) {}
