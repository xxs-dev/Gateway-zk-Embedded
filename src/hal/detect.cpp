#include "edge_gateway/hal/board.hpp"

#include <algorithm>

namespace edge_gateway::hal {
namespace {

bool topologyMatches(const BoardEvidence& evidence, const Profile& profile) {
    if (evidence.model.empty() || evidence.model != profile.modelHint ||
        evidence.topology.empty() || evidence.topology != profile.topology) return false;
    return std::any_of(evidence.compatible.begin(), evidence.compatible.end(), [&](const auto& name) {
        return std::find(profile.compatible.begin(), profile.compatible.end(), name) != profile.compatible.end();
    });
}
}

Result<const Profile*> Detection::boundProfile(Deadline cutoff) const {
    if (!binding_ || source != EvidenceSource::Installation || generation != binding_->generation ||
        device != binding_->device || profileId != binding_->profileId || digest != binding_->profileDigest ||
        !(board == binding_->board) || !snapshot_ || !state_)
        return Error{ErrorCode::WrongBoard, device, "冻结绑定与设备不一致"};
    // now 可能触发换代，代次查询又可能耗时。最后一次核时不再调用业务逻辑。
    const auto limit = std::min(expires(), cutoff);
    if (state_->now() >= limit || state_->generation(device) != generation || state_->commitTime() >= limit)
        return Error{ErrorCode::StaleManifest, device, "绑定已撤销或超过操作期限"};
    return snapshot_.get();
}

Result<Detection> detect(const BoardEvidence& evidence, const std::vector<ProfileRecord>& records,
                         const std::optional<Binding>& binding, std::shared_ptr<const LiveState> state,
                         DetectionPurpose purpose) {
    const auto& device = evidence.device;
    if (device.empty()) return Error{ErrorCode::Unrecognized, "device", "缺设备身份"};
    if (!state) return Error{ErrorCode::Untrusted, device, "缺受信时钟"};
    if (binding) {
        Keys nodes;
        for (const auto& pair : binding->controlledNodes) {
            if (pair.first.empty() || !validControlledNode(pair.second) || !nodes.insert(pair.second).second)
                return Error{ErrorCode::Untrusted, device, "装机台账中节点名无效或对应多台实物"};
        }
        if (!binding->approved || binding->device != device || !binding->board.complete() ||
            !binding->generation || (binding->manual && !binding->expires))
            return Error{ErrorCode::PermissionDenied, device, "未批准该设备绑定"};
        if (binding->generation != state->generation(device) || (binding->expires && state->now() >= *binding->expires))
            return Error{ErrorCode::StaleManifest, device, "绑定已过期"};
    }
    if (evidence.eeprom && evidence.eepromSource != EvidenceSource::Eeprom &&
        evidence.eepromSource != EvidenceSource::At24c256)
        return Error{ErrorCode::Untrusted, device, "存储芯片证据来源不符"};
    const auto& product = evidence.manufacturer ? evidence.manufacturer : evidence.eeprom;
    if ((evidence.manufacturer && evidence.eeprom && !(*evidence.manufacturer == *evidence.eeprom)) ||
        (product && (!product->complete() || (binding && !(binding->board == *product)))))
        return Error{ErrorCode::WrongBoard, device, "成品号、底板或线束证据冲突"};

    const ProfileRecord* selected = nullptr;
    std::set<std::string> ids;
    for (const auto& record : records) {
        const auto& profile = record.profile;
        if (!record.integrityVerified || record.digest.empty())
            return Error{ErrorCode::Untrusted, profile.profileId, "未核实描述包完整性"};
        if (auto valid = validate(profile, ValidationMode::Draft); !valid) return valid.error();
        if (!ids.insert(profile.profileId).second)
            return Error{ErrorCode::Ambiguous, profile.profileId, "重复描述标识"};
        if (binding) {
            // 绑定能选同一实物的描述版本，不能区分同拓扑的不同实物。
            if (!product && topologyMatches(evidence, profile) && !(binding->board == profile.board))
                return Error{ErrorCode::Ambiguous, device, "缺少区分成品或线束的强证据"};
            if (binding->profileId != profile.profileId) continue;
            if (binding->profileDigest != record.digest)
                return Error{ErrorCode::DigestMismatch, profile.profileId, "绑定摘要已变化"};
            if (!(binding->board == profile.board))
                return Error{ErrorCode::WrongBoard, profile.profileId, "装机绑定与描述冲突"};
        } else if (product ? !(profile.board == *product) :
                   !profile.sources.count(EvidenceSource::DeviceTree) || !topologyMatches(evidence, profile)) {
            continue;
        }
        if (selected) return Error{ErrorCode::Ambiguous, device, "多个描述命中"};
        selected = &record;
    }
    if (!selected) return Error{ErrorCode::Unrecognized, device, "没有对应的板卡描述"};
    const auto& profile = selected->profile;
    if (!binding && !product)
        return Error{ErrorCode::PendingConfirmation, profile.profileId, "设备树和拓扑仅可筛选候选"};
    if (!profile.commissioned) return Error{ErrorCode::MissingCapability, profile.profileId, "草稿不可投运"};
    if ((!product || !evidence.model.empty() || !evidence.topology.empty() || !evidence.compatible.empty()) &&
        !topologyMatches(evidence, profile))
        return Error{ErrorCode::WrongBoard, profile.profileId, "现场拓扑缺失或冲突"};
    const bool manufacturer = evidence.manufacturer && profile.sources.count(EvidenceSource::Manufacturer);
    const bool eeprom = evidence.eeprom && profile.sources.count(evidence.eepromSource);
    const auto source = binding ? EvidenceSource::Installation :
                        manufacturer ? EvidenceSource::Manufacturer : evidence.eepromSource;
    if (!profile.sources.count(source) || (!product && !profile.sources.count(EvidenceSource::DeviceTree)) ||
        (product && !manufacturer && !eeprom))
        return Error{ErrorCode::Untrusted, profile.profileId, "未批准该证据来源"};
    Detection result;
    const Error changed{purpose == DetectionPurpose::Startup ? ErrorCode::WrongBoard : ErrorCode::StaleManifest,
                        device, "现场端口与批准位置不一致或互相占用"};
    const bool fixedAt = binding && binding->approvedAtPort.has_value();
    const bool fixedModem = binding && binding->approvedModem.has_value();
    if ((fixedAt && profile.network.atPort.empty()) || (fixedModem && profile.network.modem.empty()))
        return changed;
    if (!evidence.mappings && (fixedAt || fixedModem || (binding && !binding->approvedSerial.empty()) ||
        evidence.topology.compare(0, 6, "linux-") == 0)) return changed;
    if (evidence.mappings) {
        const auto& live = *evidence.mappings;
        // 控制台和普通保留项可以互为别名，先收齐它们的物理键。
        Keys occupied;
        auto exclusions = profile.reservedSerial;
        exclusions.insert("/dev/ttyAS0");
        for (const auto& path : exclusions) {
            auto entry = live.serial.find(path);
            if (entry == live.serial.end() || entry->second.empty() || entry->second.count("")) return changed;
            result.mapping_["reserved:" + path] = entry->second;
            occupied.insert(entry->second.begin(), entry->second.end());
        }
        // AT 串口本身也会被使用，不能通过别名占用控制台或其他保留口。
        const auto& atPort = profile.network.atPort;
        if (!atPort.empty()) {
            auto entry = live.serial.find(atPort);
            if (entry == live.serial.end() || entry->second.empty() || entry->second.count("") ||
                (fixedAt && entry->second != *binding->approvedAtPort)) return changed;
            for (const auto& key : entry->second)
                if (occupied.count(key)) return changed;
            occupied.insert(entry->second.begin(), entry->second.end());
            // 批准位置也随票据冻结，防止复采时悄悄撤掉限制。
            result.mapping_[(fixedAt ? "approved-at:" : "at:") + atPort] = entry->second;
        }
        for (const auto& port : profile.serial) {
            if (!port.enabled) continue;
            if (!binding) return Error{ErrorCode::Untrusted, port.terminal, "缺少装机串口批准表"};
            auto approved = binding->approvedSerial.find(port.terminal);
            if (approved == binding->approvedSerial.end() || approved->second.empty() ||
                approved->second.count("")) return changed;
            for (const auto& key : approved->second)
                if (!occupied.insert(key).second) return changed;
            auto names = port.aliases;
            names.push_back(port.candidate);
            for (const auto& path : names) {
                auto actual = live.serial.find(path);
                if (actual == live.serial.end() || actual->second != approved->second) return changed;
                result.mapping_["serial:" + port.terminal + ":" + path] = actual->second;
            }
        }
        Keys networkDevices;
        const auto& modem = profile.network.modem;
        if (!modem.empty()) {
            auto entry = live.network.find(modem);
            if (entry == live.network.end() || entry->second.empty() ||
                (fixedModem && entry->second != *binding->approvedModem)) return changed;
            networkDevices.insert(entry->second);
            result.mapping_[(fixedModem ? "approved-modem:" : "modem:") + modem] = {entry->second};
        }
        for (const auto& role : profile.network.roles) {
            if (role.second.empty()) continue;
            auto actual = live.network.find(role.second);
            auto approved = profile.network.physical.find(role.second);
            if (actual == live.network.end() || approved == profile.network.physical.end() ||
                actual->second != approved->second || !networkDevices.insert(actual->second).second) return changed;
            result.mapping_["network:" + std::to_string(static_cast<int>(role.first))] = {role.second, actual->second};
        }
    }
    result.profileId = profile.profileId;
    result.digest = selected->digest;
    result.device = device;
    result.board = profile.board;
    result.source = source;
    result.state_ = std::move(state);
    result.strong_ = manufacturer || eeprom;
    if (binding) {
        result.generation = binding->generation;
        result.binding_ = binding;
        result.snapshot_ = std::make_shared<const Profile>(profile);
    }
    return result;
}
}
