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

const Profile* Detection::boundProfile() const {
    if (!binding_ || source != EvidenceSource::Installation || generation != binding_->generation ||
        device != binding_->device || profileId != binding_->profileId || digest != binding_->profileDigest ||
        !(board == binding_->board)) return nullptr;
    return snapshot_.get();
}

Result<Detection> detect(const BoardEvidence& evidence, const std::vector<ProfileRecord>& records,
                         const std::optional<Binding>& binding, Deadline now) {
    const auto& device = evidence.device;
    if (device.empty()) return Error{ErrorCode::Unrecognized, "device", "缺设备身份"};
    if (binding) {
        if (!binding->approved || binding->device != device || !binding->board.complete() ||
            !binding->generation || (binding->manual && !binding->expires))
            return Error{ErrorCode::PermissionDenied, device, "未批准该设备绑定"};
        if (binding->expires && now >= *binding->expires)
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
        const auto& p = record.profile;
        if (!record.integrityVerified || record.digest.empty())
            return Error{ErrorCode::Untrusted, p.profileId, "未核实描述包完整性"};
        if (auto valid = validate(p, ValidationMode::Draft); !valid) return valid.error();
        if (!ids.insert(p.profileId).second)
            return Error{ErrorCode::Ambiguous, p.profileId, "重复描述标识"};
        if (binding) {
            if (binding->profileId != p.profileId) continue;
            if (binding->profileDigest != record.digest)
                return Error{ErrorCode::DigestMismatch, p.profileId, "绑定摘要已变化"};
            if (!(binding->board == p.board))
                return Error{ErrorCode::WrongBoard, p.profileId, "装机绑定与描述冲突"};
        } else if (product ? !(p.board == *product) :
                   !p.sources.count(EvidenceSource::DeviceTree) || !topologyMatches(evidence, p)) {
            continue;
        }
        if (selected) return Error{ErrorCode::Ambiguous, device, "多个描述命中"};
        selected = &record;
    }
    if (!selected) return Error{ErrorCode::Unrecognized, device, "没有对应的板卡描述"};
    const auto& p = selected->profile;
    if (!binding && !product)
        return Error{ErrorCode::PendingConfirmation, p.profileId, "设备树和拓扑仅可筛选候选"};
    if (!p.commissioned) return Error{ErrorCode::MissingCapability, p.profileId, "草稿不可投运"};
    if ((!product || !evidence.model.empty() || !evidence.topology.empty() || !evidence.compatible.empty()) &&
        !topologyMatches(evidence, p))
        return Error{ErrorCode::WrongBoard, p.profileId, "现场拓扑缺失或冲突"};
    const bool manufacturer = evidence.manufacturer && p.sources.count(EvidenceSource::Manufacturer);
    const bool eeprom = evidence.eeprom && p.sources.count(evidence.eepromSource);
    const auto source = binding ? EvidenceSource::Installation :
                        manufacturer ? EvidenceSource::Manufacturer : evidence.eepromSource;
    if (!p.sources.count(source) || (!product && !p.sources.count(EvidenceSource::DeviceTree)) ||
        (product && !manufacturer && !eeprom))
        return Error{ErrorCode::Untrusted, p.profileId, "未批准该证据来源"};
    Detection result;
    result.profileId = p.profileId;
    result.digest = selected->digest;
    result.device = device;
    result.board = p.board;
    result.source = source;
    if (binding) {
        result.generation = binding->generation;
        result.binding_ = binding;
        result.snapshot_ = std::make_shared<const Profile>(p);
    }
    return result;
}
}
