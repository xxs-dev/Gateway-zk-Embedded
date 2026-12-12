#include "edge_gateway/station_mms_server.hpp"
#include <cmath>
#include <limits>
#include <stdexcept>

namespace edge_gateway::mms {
namespace {
bool representable(const std::string &type, double v) {
    if (!std::isfinite(v))
        return false;
    if (type == "BOOLEAN")
        return v == 0 || v == 1;
    if (type == "INT32")
        return v == std::trunc(v) && v >= INT32_MIN && v <= INT32_MAX;
    return type == "FLOAT64" || (type == "FLOAT32" && std::fabs(v) <= std::numeric_limits<float>::max());
}
} // namespace
bool Value::operator==(const Value &b) const {
    return std::tie(reference, value, deviceTsMs, validity, oldData, failure, outOfRange,
                    clockNotSynchronized, clockFailure) ==
           std::tie(b.reference, b.value, b.deviceTsMs, b.validity, b.oldData, b.failure, b.outOfRange,
                    b.clockNotSynchronized, b.clockFailure);
}
Server::Server(Model model, Clock now) : model_(std::move(model)), now_(std::move(now)) {
    if (!now_)
        throw std::invalid_argument("missing monotonic clock");
    for (const auto &[ref, p] : model_.points_)
        if (p.commandId.empty())
            routes_[{p.node, p.logicalDevice, p.pointCode}] = ref;
}
StationRingResult Server::consume(StationAtomicSampleRing &ring) {
    CommittedStationSample sample;
    auto result = ring.consume(sample);
    if (result != StationRingResult::Ok)
        return result;
    const auto &r = sample.record();
    auto route = routes_.find({r.sourceId.authenticatedNode, r.sourceId.logicalDevice, r.pointCode});
    if (!sample.current() || r.mappingEpoch != model_.generation() || route == routes_.end())
        return StationRingResult::Invalid;
    auto &prior = samples_[route->second];
    const auto &old = prior.record();
    if (std::tie(r.sourceEpoch, r.sampleSeq) <= std::tie(old.sourceEpoch, old.sampleSeq))
        return StationRingResult::Duplicate;
    prior = std::move(sample);
    return result;
}
Value Server::read(const std::string &ref, const ClockUsagePermit &permit) const {
    const auto &point = model_.points_.at(ref);
    if (!point.commandId.empty())
        throw std::invalid_argument("control is not a status value");
    Value v;
    v.reference = ref;
    auto it = samples_.find(ref);
    if (it == samples_.end() || !it->second.current())
        return v;
    const auto &r = it->second.record();
    auto now = now_();
    auto expiry = stationSampleDeadline(r, point.maxAgeMs);
    const bool timely = expiry && now >= r.receivedMonotonicMs && now < *expiry;
    const auto q = stationProtocolQuality(r.timeQuality, r.hasDeviceTs, timely);
    const auto wire = r.value / std::pow(10., point.multiplier);
    v.outOfRange = !representable(point.type, wire);
    v.failure = r.quality != 1 || !(r.timeQuality & ValueValid) || v.outOfRange;
    v.clockFailure = r.authorityId != point.authorityId || !r.hasDeviceTs || r.deviceTsMs <= 0 ||
                     (r.timeQuality & TimeInvalid);
    v.oldData = !timely;
    v.clockNotSynchronized = v.clockFailure || q.mmsClockNotSynchronized || !q.crossNodeComparable ||
                             !timely || !permit.clientUsable(r.clockEpoch);
    if (!v.failure)
        v.value = point.type == "FLOAT32" ? static_cast<float>(wire) : wire;
    if (r.hasDeviceTs && r.deviceTsMs > 0)
        v.deviceTsMs = r.deviceTsMs;
    if (!v.failure && !q.mmsQInvalid && !v.clockFailure)
        v.validity = v.clockNotSynchronized ? Validity::Questionable : Validity::Good;
    return v;
}
Values Server::readSet(const std::string &name, const ClockUsagePermit &permit) const {
    Values out;
    for (const auto &ref : model_.sets_.at(name))
        out.push_back(read(ref, permit));
    return out;
}
void Server::subscribe(const std::string &rcb, Push push) {
    if (!model_.reports_.count(rcb))
        throw std::invalid_argument("unknown RCB");
    if (push)
        subscriptions_[rcb] = {std::move(push), {}};
    else
        subscriptions_.erase(rcb);
}
void Server::pollReports(const ClockUsagePermit &permit) {
    for (auto &[rcb, sub] : subscriptions_) {
        auto current = readSet(model_.reports_.at(rcb), permit);
        if (current != sub.last) {
            sub.push(rcb, current);
            sub.last = std::move(current);
        }
    }
}
void Server::enableControls(StationCcuEgressGate &gate, std::function<CcuAuthority()> live) {
    if (gate_ || !live || model_.commands_.empty())
        throw std::invalid_argument("control port not approved");
    gate_ = &gate;
    authority_ = std::move(live);
}
bool Server::matches(const CcuAuthority &a) const {
    return a.mappingEpoch == model_.generation() && a.mappingDigest == model_.digest();
}
const Command *Server::resolve(const Control &request, CcuIntent &i) const {
    auto entry = model_.points_.find(request.reference);
    if (!gate_ || entry == model_.points_.end() || entry->second.commandId.empty())
        return nullptr;
    const auto &p = entry->second;
    const auto &cmd = model_.commands_.at(p.commandId);
    auto target = request.target * std::pow(10., p.multiplier);
    if (!representable(p.type, request.target) || !std::isfinite(target) || target < cmd.min || target > cmd.max)
        return nullptr;
    i = {request.subject, request.session, "MMS." + p.commandId, {cmd.resource, target, cmd.qualifier}, {}, 0};
    return &cmd;
}
CcuId Server::select(const Control &request) {
    CcuIntent i;
    auto cmd = resolve(request, i);
    if (!cmd)
        return 0;
    auto a = authority_();
    auto now = now_();
    if (!matches(a) || now < 0 || cmd->deadlineMs > INT64_MAX - now)
        return 0;
    for (auto it = selected_.begin(); it != selected_.end();)
        if (it->second.commandDeadlineMonoMs <= now)
            it = selected_.erase(it);
        else
            ++it;
    i.commandDeadlineMonoMs = now + cmd->deadlineMs;
    auto id = gate_->select(a, i, cmd->selectMs);
    if (id)
        selected_[id] = std::move(i);
    return id;
}
CcuId Server::operate(CcuId id, const Control &request) {
    auto selection = selected_.find(id);
    CcuIntent i;
    if (selection == selected_.end() || !resolve(request, i))
        return 0;
    auto a = authority_();
    if (!matches(a))
        return 0;
    i.commandDeadlineMonoMs = selection->second.commandDeadlineMonoMs;
    auto tx = gate_->execute(id, a, i); // gate compares the full SBO binding and live authority
    if (tx) {
        selected_.erase(selection);
        gate_->dispatch(tx, a); // handoff is not an execution receipt
    }
    return tx;
}
Outcome Server::outcome(CcuId tx) const {
    if (!gate_ || !tx)
        return Outcome::Unknown;
    auto row = gate_->query(tx);
    if (!row || row->mappingDigest != model_.digest() || row->state == "Unknown")
        return Outcome::Unknown;
    if (row->state == "Rejected" || row->state == "ProvenNotSent")
        return Outcome::Failed;
    if (row->state == "ConfirmedUnstable" || row->state == "Completed")
        return gate_->hasMatchedReceipt(tx) ? Outcome::Executed : Outcome::Unknown;
    return Outcome::Pending;
}
void Server::disconnect(const std::string &session) {
    if (gate_)
        gate_->disconnect(session);
    for (auto it = selected_.begin(); it != selected_.end();)
        if (it->second.sessionId == session)
            it = selected_.erase(it);
        else
            ++it;
}
} // namespace edge_gateway::mms
