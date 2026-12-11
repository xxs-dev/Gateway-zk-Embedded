#include "edge_gateway/station_dual_lan.hpp"
#include <algorithm>
#include <charconv>

namespace edge_gateway {
namespace {
bool id(const std::string &s) {
    return !s.empty() && s.size() <= 63 &&
           s.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_-. ") ==
               s.npos &&
           s.find(' ') == s.npos && s != "." && s != "..";
}
bool decimal(const std::string &s, unsigned bound, unsigned &n) {
    auto r = std::from_chars(s.data(), s.data() + s.size(), n);
    return !s.empty() && (s.size() == 1 || s[0] != '0') && r.ec == std::errc() &&
           r.ptr == s.data() + s.size() && n <= bound;
}
bool ip4(const std::string &s, std::uint32_t &address) {
    address = 0;
    std::size_t begin = 0;
    for (int i = 0; i < 4; ++i) {
        auto end = s.find('.', begin);
        unsigned n = 0;
        if ((end == s.npos) != (i == 3) || !decimal(s.substr(begin, end - begin), 255, n))
            return false;
        address = (address << 8) | n;
        begin = end + 1;
    }
    return address && (address >> 24) != 127 && (address >> 24) != 0 && (address >> 28) < 14;
}
LanReason linkFailure(const LanLink &l) {
    if (!l.carrier)
        return LanReason::CarrierLost;
    if (!l.switchPath)
        return LanReason::SwitchLost;
    if (!l.peerResponded || l.lossPermille < 0 || l.lossPermille >= 1000 || l.latencyMs < 0)
        return LanReason::BusinessBlackhole;
    return LanReason::None;
}
} // namespace
bool validDualLanConfig(const DualLanConfig &c) {
    const auto &a = c.members[0];
    const auto &b = c.members[1];
    if (!id(a.interface) || !id(b.interface) || a.interface == b.interface || a.switchId == b.switchId)
        return false;
    std::uint32_t first[2]{}, last[2]{};
    for (int i = 0; i < 2; ++i) {
        const auto &m = c.members[i];
        auto slash = m.addressCidr.find('/');
        unsigned prefix = 0;
        std::uint32_t addr = 0, peer = 0;
        if (!id(m.switchId) || !id(m.powerDomain) || slash == m.addressCidr.npos ||
            !decimal(m.addressCidr.substr(slash + 1), 31, prefix) || !prefix ||
            !ip4(m.addressCidr.substr(0, slash), addr) || !ip4(m.peer, peer) || addr == peer)
            return false;
        auto mask = UINT32_MAX << (32 - prefix);
        first[i] = addr & mask;
        last[i] = first[i] | ~mask;
        if ((peer & mask) != first[i] ||
            (prefix < 31 && (addr == first[i] || addr == last[i] || peer == first[i] || peer == last[i])))
            return false;
    }
    const bool bond = c.mode == LanMode::ActiveBackupBonding;
    for (const auto &r : c.allowedDefaults)
        if (r.second.empty() || (bond ? r.first != c.bond : (r.first != a.interface && r.first != b.interface)))
            return false;
    if (bond)
        return id(c.bond) && c.bond != a.interface && c.bond != b.interface && a.addressCidr == b.addressCidr;
    return c.mode == LanMode::IndependentAB && c.bond.empty() && a.powerDomain != b.powerDomain &&
           (last[0] < first[1] || last[1] < first[0]);
}
LanHealth StationDualLan::observe(const LanObservation &o, std::uint64_t now) {
    LanHealth h;
    h.links = o.links;
    h.switches = switches_;
    h.lastSwitchMonoMs = lastSwitch_;
    h.state = LanState::Blocked;
    if (!validDualLanConfig(config_)) {
        h.reason = LanReason::InvalidTopology;
        return h;
    }
    if (o.bridged) {
        h.reason = LanReason::Bridged;
        return h;
    }
    if (o.forbiddenDefault) {
        h.reason = LanReason::ForbiddenDefault;
        return h;
    }
    if (!o.topologyVerified || now < lastPoll_) {
        h.state = LanState::Unavailable;
        return h;
    }
    lastPoll_ = now;
    h.physicallyIndependentDomains = config_.mode == LanMode::IndependentAB;
    auto ra = linkFailure(o.links[0]), rb = linkFailure(o.links[1]);
    bool a = ra == LanReason::None, b = rb == LanReason::None;
    if (!a && !b) {
        h.reason = LanReason::BothPathsLost;
        return h;
    }
    if (config_.mode == LanMode::ActiveBackupBonding) {
        if (!((a && o.bondActive == LanPath::A) || (b && o.bondActive == LanPath::B))) {
            h.reason = LanReason::BondNotSwitched;
            return h;
        }
        h.active = o.bondActive;
    } else
        h.active = a && (!b || lastUsed_ != LanPath::B) ? LanPath::A : LanPath::B;
    if (lastUsed_ != LanPath::None && lastUsed_ != h.active) {
        h.switches = ++switches_;
        h.lastSwitchMonoMs = lastSwitch_ = now;
    }
    lastUsed_ = h.active;
    h.allowNewCommands = true;
    h.dataStale = false;
    h.state = a && b ? LanState::Healthy : LanState::DegradedSinglePath;
    h.reason = a ? rb : ra;
    return h;
}
bool DualLanDeduplicator::advanceGeneration(std::uint64_t g) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (g <= generation_)
        return false;
    generation_ = g;
    transactions_.clear();
    samples_.clear();
    return true;
}
bool DualLanDeduplicator::consumeTransaction(std::uint64_t g, const std::string &key) {
    std::lock_guard<std::mutex> lock(mutex_);
    return g && g == generation_ && !key.empty() && key.size() <= 256 && transactions_.size() < capacity_ &&
           transactions_.insert(key).second;
}
bool DualLanDeduplicator::commitSample(std::uint64_t g, const std::string &id, std::uint64_t epoch,
                                       std::uint64_t seq) {
    std::lock_guard<std::mutex> lock(mutex_);
    return g && g == generation_ && !id.empty() && id.size() <= 256 && epoch && seq &&
           samples_.size() < capacity_ && samples_.emplace(id, epoch, seq).second;
}
const char *name(LanPath p) {
    switch (p) {
    case LanPath::A:
        return "A";
    case LanPath::B:
        return "B";
    default:
        return "None";
    }
}
const char *name(LanState s) {
    switch (s) {
    case LanState::Healthy:
        return "Healthy";
    case LanState::Blocked:
        return "Blocked";
    case LanState::DegradedSinglePath:
        return "DegradedSinglePath";
    default:
        return "Unavailable";
    }
}
const char *name(LanReason r) {
#define R(x)                                                                                                   \
    case LanReason::x:                                                                                         \
        return #x
    switch (r) {
        R(None);
        R(InvalidTopology);
        R(Bridged);
        R(ForbiddenDefault);
        R(CarrierLost);
        R(SwitchLost);
        R(BusinessBlackhole);
        R(BothPathsLost);
        R(BondNotSwitched);
    default:
        return "NoEvidence";
    }
#undef R
}
} // namespace edge_gateway
