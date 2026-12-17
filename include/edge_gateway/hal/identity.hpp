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
struct Binding {
    std::string device, profileId, profileDigest;
    BoardId board;
    Generation generation = 0;
    bool approved = false;
    bool manual = false;
    std::optional<Deadline> expires;
};
struct Identity : Backend {
    virtual Result<BoardEvidence> inspect() const = 0;
};

}
