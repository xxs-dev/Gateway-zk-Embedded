#pragma once
#include <array>
#include <cstdint>
#include <functional>
#include <mutex>
#include <set>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

namespace edge_gateway {
enum class LanMode { ActiveBackupBonding, IndependentAB };
enum class LanPath { None, A, B };
enum class LanState { Unavailable, Healthy, DegradedSinglePath, Blocked };
enum class LanReason {
    NoEvidence,
    None,
    InvalidTopology,
    Bridged,
    ForbiddenDefault,
    CarrierLost,
    SwitchLost,
    BusinessBlackhole,
    BothPathsLost,
    BondNotSwitched
};
struct LanMember {
    std::string interface, switchId, powerDomain, addressCidr,
        peer; // approved IPv4 local address/prefix and same-zone business peer
};
struct DualLanConfig {
    LanMode mode = LanMode::IndependentAB;
    std::string bond;
    std::array<LanMember, 2> members;
    std::set<std::pair<std::string, std::string>>
        allowedDefaults; // exact (egress, next-hop); empty forbids every default
};
struct LanBusinessSample {
    bool switchPath = false, peerResponded = false;
    int lossPermille = -1, latencyMs = -1;
};
struct LanLink : LanBusinessSample {
    bool carrier = false;
};
struct LanObservation {
    std::array<LanLink, 2> links{};
    bool topologyVerified = false, bridged = false, forbiddenDefault = false;
    LanPath bondActive = LanPath::None;
};
struct LanHealth {
    LanState state = LanState::Unavailable;
    LanReason reason = LanReason::NoEvidence;
    LanPath active = LanPath::None;
    bool physicallyIndependentDomains = false, allowNewCommands = false, dataStale = true;
    std::uint64_t switches = 0, lastSwitchMonoMs = 0;
    std::array<LanLink, 2> links{};
};
bool validDualLanConfig(const DualLanConfig &);
using BusinessProbe = std::function<LanBusinessSample(const LanMember &)>;
// The adapter must attest the specified member's own switch/peer, even for the idle bond slave.
struct LinuxLanReadout {
    std::function<bool(const std::string &)>
        wiredGigabit; // ethtool on Linux; injectable without network privilege
    std::string netClass = "/sys/class/net";
    std::function<std::string(const std::vector<std::string> &)> readIpJson;
};
LanObservation readLinuxDualLan(const DualLanConfig &, const BusinessProbe &, const LinuxLanReadout & = {});
class StationDualLan {
  public:
    explicit StationDualLan(DualLanConfig config) : config_(std::move(config)) {}
    LanHealth observe(const LanObservation &, std::uint64_t monoMs);

  private:
    DualLanConfig config_;
    LanPath lastUsed_ = LanPath::None;
    std::uint64_t switches_ = 0, lastSwitch_ = 0, lastPoll_ = 0;
};
const char *name(LanState);
const char *name(LanReason);
const char *name(LanPath);
// One owner per admitted generation, NOT per socket/path. Capacity exhaustion denies until a new generation.
class DualLanDeduplicator {
  public:
    explicit DualLanDeduplicator(std::uint64_t generation, std::size_t capacity = 4096)
        : generation_(generation), capacity_(capacity) {}
    bool advanceGeneration(std::uint64_t generation);
    bool consumeTransaction(std::uint64_t generation, const std::string &transactionKey);
    bool commitSample(std::uint64_t generation, const std::string &sourceId, std::uint64_t sourceEpoch,
                      std::uint64_t sampleSeq);

  private:
    std::mutex mutex_;
    std::uint64_t generation_;
    std::size_t capacity_;
    std::set<std::string> transactions_;
    std::set<std::tuple<std::string, std::uint64_t, std::uint64_t>> samples_;
};
} // namespace edge_gateway
