#include "edge_gateway/station_coord_ha.hpp"
#include <algorithm>
#include <stdexcept>
#include <utility>

namespace edge_gateway {
using Role = StationHaRole;
StationCoordHa::StationCoordHa(StationHaConfig c, StationHaInputs inputs, std::string key,
                               StationCcuEgressGate &gate, IStationHaWitness &witness)
    : config_(std::move(c)), inputs_(std::move(inputs)), key_(std::move(key)),
      owner_(config_.node == StationHaNode::NodeA ? "nodeA" : "nodeB"), gate_(gate), witness_(witness) {
    if ((config_.node != StationHaNode::NodeA && config_.node != StationHaNode::NodeB) ||
        config_.heartbeatTimeoutMs <= 0 || config_.mirrorMaxAgeMs <= 0 || key_.size() < 32 ||
        !inputs_.healthyMirrorMac || !inputs_.lease || !inputs_.localMonoMs ||
        (peerObservationStartMs_ = now()) < 0)
        throw std::invalid_argument("invalid station HA inputs");
}
std::int64_t StationCoordHa::now() {
    try {
        const auto t = inputs_.localMonoMs();
        if (t >= 0 && t >= last_)
            return last_ = t;
    } catch (...) {
    }
    return -1;
}
bool StationCoordHa::heartbeat(StationHaLink path, CcuId sequence) {
    auto i = static_cast<std::size_t>(path);
    if (i >= links_.size() || sequence <= links_[i].sequence)
        return false;
    auto t = now();
    if (t < 0)
        return stop("local clock invalid");
    links_[i] = {sequence, t};
    return true;
}
bool StationCoordHa::reachable(StationHaLink path) {
    auto i = static_cast<std::size_t>(path);
    const auto t = now();
    return i < links_.size() && t >= 0 && links_[i].at >= 0 &&
           t - links_[i].at < config_.heartbeatTimeoutMs;
}
bool StationCoordHa::stop(const char *reason) {
    role_ = Role::Follower;
    synced_ = false;
    authority_ = {};
    alarm_ = reason;
    if (const auto old = std::exchange(term_, 0))
        gate_.withdraw(old);
    return false;
}
void StationCoordHa::returnAsFollower() {
    stop("full resynchronization required");
    peerObservationStartMs_ = now();
}

bool StationCoordHa::receive(const StationCoordMirrorFrame &f) {
    try {
        // The independent watermark may already have advanced to f. Do not poll
        // against the superseded frame while atomically installing its successor.
        if (term_ && (!witness_.current(ballot_, term_) ||
                      (role_ == Role::Leader && !gate_.permits(authority_))))
            return stop("lost authority; return as follower");
        const auto meta = gate_.haView(config_.stationId, config_.mappingDigest);
        if (!meta || f.term != meta->term || (meta->term && meta->ownerId != f.sourceId) ||
            f.stationId != config_.stationId || f.configDigest != config_.configDigest ||
            f.mappingDigest != config_.mappingDigest || !verifyStationMirror(f, key_) ||
            inputs_.healthyMirrorMac() != f.mac)
            return stop("mirror authentication, owner, configuration or watermark mismatch");
        const bool sameStream = frame_.term == f.term && frame_.generation == f.generation;
        if (f.term < frame_.term || (f.term == frame_.term && f.generation < frame_.generation) ||
            (sameStream && (frame_.sourceId != f.sourceId || f.sequence <= frame_.sequence)))
            return stop("mirror replay; require fresh full snapshot");
        const auto t = now();
        if (t < 0)
            return stop("local clock invalid");
        const bool continuous = sameStream && f.sequence == frame_.sequence + 1 && fresh(t);
        if (!continuous && !f.full)
            return stop("mirror gap or expired baseline; require fresh full snapshot");
        frame_ = f;
        received_ = t;
        if (!continuous)
            peerObservationStartMs_ = t; // silence before resynchronization cannot prove peer loss
        synced_ = true;
        alarm_.clear();
        return true;
    } catch (...) {
        return stop("mirror unavailable");
    }
}
bool StationCoordHa::fresh(std::int64_t t) const {
    return synced_ && t >= received_ && t - received_ < config_.mirrorMaxAgeMs;
}
bool StationCoordHa::aligned() {
    try {
        return synced_ && inputs_.healthyMirrorMac() == frame_.mac && fresh(now());
    } catch (...) {
        return false;
    }
}
bool StationCoordHa::supported() {
    try {
        return term_ && witness_.current(ballot_, term_) && aligned();
    } catch (...) {
        return false;
    }
}
bool StationCoordHa::fence(bool planned) {
    if (term_)
        return false;
    if (!aligned())
        return stop("health or mirror unavailable");
    const auto meta = gate_.haView(config_.stationId, config_.mappingDigest);
    if (!meta || meta->term != frame_.term || (meta->term && meta->ownerId != frame_.sourceId))
        return stop("CCU and mirror disagree");
    // Even a cold-started standby must first observe a complete silence interval.
    if (!planned && meta->term) {
        const auto t = now();
        if (t < 0)
            return stop("local clock invalid");
        for (const auto &link : links_) {
            if (t - std::max(peerObservationStartMs_, link.at) < config_.heartbeatTimeoutMs) {
                alarm_ = "peer reachable or observation incomplete";
                return false;
            }
        }
    }
    role_ = Role::Candidate;
    ballot_ = {config_.stationId, owner_, config_.configDigest, config_.mappingDigest,
               frame_.mac, meta->term, planned};
    try {
        // Fixed membership: local candidacy plus the independent vote. Neither link votes.
        auto vote = witness_.vote(ballot_);
        if (!vote || *vote <= meta->term || !witness_.current(ballot_, *vote) || !aligned()) {
            alarm_ = "no independent majority";
            return false;
        }
        if (!gate_.haFence(*meta, *vote, owner_))
            return stop("CCU barrier or durable fencing failed");
        term_ = *vote;
        role_ = Role::Takeover;
        alarm_ = "fenced; no execution lease";
        return supported() || stop("majority or mirror lost during fencing");
    } catch (...) {
        return stop("arbitration unavailable");
    }
}
bool StationCoordHa::activate() {
    if (role_ != Role::Takeover)
        return false;
    if (!supported())
        return stop("no takeover authority");
    try {
        const auto grant = inputs_.lease(ballot_, term_, false);
        if (!grant || grant->ownerId != owner_ || grant->term != term_ ||
            grant->mappingDigest != config_.mappingDigest || !supported() || !gate_.openImpl(*grant, true))
            return stop("exclusive lease, fencing or live gate denied");
        authority_ = *grant;
        role_ = Role::Leader;
        alarm_.clear();
        return poll();
    } catch (...) {
        return stop("lease unavailable");
    }
}
bool StationCoordHa::poll() {
    if (role_ != Role::Leader && role_ != Role::Takeover)
        return false;
    if (!supported() || (role_ == Role::Leader && !gate_.permits(authority_)))
        return stop("lost majority, health, mirror or CCU ownership");
    return role_ == Role::Leader;
}
bool StationCoordHa::renew() {
    if (!poll())
        return false;
    try {
        const auto next = inputs_.lease(ballot_, term_, true);
        if (!next || !supported() || !gate_.haRenew(authority_, *next))
            return stop("CCU renewal rejected");
        authority_ = *next;
        return poll();
    } catch (...) {
        return stop("renewal unavailable");
    }
}
bool StationCoordHa::ready(const PhysicalResourceKey &key) {
    if (!poll())
        return false;
    if (!gate_.haReady(authority_, key)) {
        alarm_ = "resource quarantined or gate unavailable";
        poll();
        return false;
    }
    alarm_.clear();
    return true;
}
StationHaSubmission StationCoordHa::submit(const CcuIntent &intent, std::int64_t ttl,
                                           const std::string &seq) {
    StationHaSubmission result;
    if (!intent.steps.empty() || !ready(intent.command.resource))
        return result;
    const auto selection = gate_.select(authority_, intent, ttl);
    if (selection && poll())
        result.txId = gate_.execute(selection, authority_, intent);
    if (result.txId) {
        bool lost = false;
        const auto stillLeader = [this, &lost](const CcuAuthority &, const CcuIntent &) {
            lost = role_ != Role::Leader || !supported();
            return !lost;
        };
        // Serialized HA state: recheck age in its own clock domain at the CCU claim.
        const auto mirrorFreshAtClaim = [this, &lost] {
            lost = !fresh(now());
            return !lost;
        };
        result.handedOff = gate_.dispatchChecked(result.txId, authority_, seq, stillLeader,
                                                INT64_MAX, stillLeader, mirrorFreshAtClaim);
        // Withdraw only after leaving the physical barrier, even on transient loss.
        if (lost)
            stop("authority lost before physical handoff");
    }
    if (!result.handedOff && poll())
        alarm_ = "CCU admission or handoff denied; query original transaction";
    return result;
}
} // namespace edge_gateway
