#pragma once

#include "edge_gateway/hal/resources.hpp"
#include <map>

namespace edge_gateway::hal {

struct BoardId {
    std::string vendor, product, carrierRevision, wiringRevision;
    bool complete() const {
        return !vendor.empty() && !product.empty() && !carrierRevision.empty() && !wiringRevision.empty();
    }
    bool operator==(const BoardId& other) const {
        return vendor == other.vendor && product == other.product &&
               carrierRevision == other.carrierRevision && wiringRevision == other.wiringRevision;
    }
};

enum class EvidenceSource { Manufacturer, Eeprom, At24c256, DeviceTree, Installation };
struct PhysicalMappings {
    std::map<std::string, Keys> serial;
    std::map<std::string, std::string> network;
};
struct BoardEvidence {
    std::string device, model, topology;
    std::vector<std::string> compatible;
    // 只接受身份后端已核实的厂家记录，不能把设备树字符串填作成品号。
    std::optional<BoardId> manufacturer, eeprom;
    EvidenceSource eepromSource = EvidenceSource::Eeprom;
    // 提供现场映射时，识别只冻结清单引用的端口，不把无关别名和链路状态当成板型变化。
    std::optional<PhysicalMappings> mappings = std::nullopt;
};
bool validControlledNode(const std::string& name);

struct InstallationBinding {
    // device 始终是实物身份。受控站点由受信装机台账提供同代的芯片到节点名对应表。
    std::string device, profileId, profileDigest;
    BoardId board;
    Generation generation = 0;
    bool approved = false;
    bool manual = false;
    std::optional<Deadline> expires;
    std::map<std::string, std::string> controlledNodes = {};
    // 端子名对应装机时批准的完整物理键，禁止从本次探测结果回填。
    std::map<std::string, Keys> approvedSerial = {};
    // 装机清单要求固定蜂窝接口时，分别提供 AT 串口的完整物理键和网卡的底层设备标识。
    std::optional<Keys> approvedAtPort = std::nullopt;
    std::optional<std::string> approvedModem = std::nullopt;
    std::string controlledNode() const {
        const auto found = controlledNodes.find(device);
        return found == controlledNodes.end() ? std::string{} : found->second;
    }
};
using Binding = InstallationBinding;
struct Identity : Backend {
    virtual Result<BoardEvidence> inspect() const = 0;
};

}
