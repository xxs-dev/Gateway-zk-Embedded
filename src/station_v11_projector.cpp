#include "edge_gateway/station_v11_projector.hpp"
#include <algorithm>
#include <chrono>
#include <cstring>
#include <stdexcept>
namespace edge_gateway {
bool StationV11SupplyGate::usable(StationClockGuard &clock, std::int64_t now) const {
    return open_ && open_->load(std::memory_order_acquire) && now >= sample_.record().receivedMonotonicMs &&
           now < deadline_ && sample_.current() &&
           clock.usable(permit_, sample_.record().clockEpoch, sample_.record().receivedMonotonicMs, deadline_);
}
StationV11Projector::StationV11Projector(MemoryPointStore &store, StationClockGuard &guard, Clock mono, Clock wall)
    : store_(store), clock_(guard), mono_(std::move(mono)), wall_(std::move(wall)),
      watcher_(&StationV11Projector::watch, this) {}
StationV11Projector::~StationV11Projector() {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        stopping_ = true;
    }
    wake_.notify_one();
    watcher_.join();
    for (auto &pair : entries_)
        try {
            revoke(pair.second);
        } catch (...) { /* gate already retracted */
        }
}
void StationV11Projector::registerCriticalPoint(std::uint32_t i, const StationSourceId &id,
                                                const std::string &code) {
    if (!id.authenticatedNode[0] || !std::memchr(id.authenticatedNode, 0, sizeof(id.authenticatedNode)) ||
        !id.logicalDevice[0] || !std::memchr(id.logicalDevice, 0, sizeof(id.logicalDevice)) || code.empty() ||
        code.size() >= sizeof(StationAtomicSampleRecord::pointCode) || code.find('\0') != code.npos)
        throw std::invalid_argument("invalid station projection binding");
    std::lock_guard<std::mutex> lock(mutex_);
    if (entries_.count(i))
        throw std::logic_error("duplicate station projection index");
    auto outlet = StationV11SupplyGate::publisher(store_, i);
    auto &e = entries_.try_emplace(i).first->second;
    e.outlet = std::move(outlet);
    e.source = id;
    e.value.index = i;
    e.value.machineCode = id.authenticatedNode;
    e.value.meterCode = id.logicalDevice;
    e.value.pointCode = code;
    revoke(e);
}
void StationV11Projector::revoke(Entry &e) {
    e.outlet.closePage();
    if (e.gate.open_)
        e.gate.open_->store(false, std::memory_order_release);
    e.gate = {};
    e.value.quality = 0;
    e.value.stale = true;
    e.value.expireAt = 1; // MPST uses strict wall now > expireAt. Positive even across ordinary wall rollback.
    e.dirty = true;
    store_.putLatest(e.value);
    e.dirty = false;
}
void StationV11Projector::offline(std::uint32_t i) {
    std::lock_guard<std::mutex> lock(mutex_);
    revoke(entries_.at(i));
}
StationV11SupplyGate StationV11Projector::project(std::uint32_t i, const CommittedStationSample &sample,
                                                  const ClockUsagePermit &permit) {
    std::lock_guard<std::mutex> lock(mutex_);
    auto &e = entries_.at(i);
    const auto &r = sample.record();
    auto now = mono_(), wall = wall_();
    auto end = stationSampleDeadline(r);
    const bool bound = sample.current() && !std::memcmp(&r.sourceId, &e.source, sizeof(e.source)) &&
                       r.pointCode == e.value.pointCode;
    if (!bound || r.sourceEpoch < e.epoch || (r.sourceEpoch == e.epoch && r.sampleSeq < e.seq)) {
        revoke(e);
        return {};
    }
    // Do not resurrect an invalid or expired key with a later permit, heartbeat, or replay.
    bool replay = r.sourceEpoch == e.epoch && r.sampleSeq == e.seq;
    e.epoch = r.sourceEpoch;
    e.seq = r.sampleSeq;
    e.value.ts = r.hasDeviceTs ? r.deviceTsMs : 0;
    e.value.value = r.value;
    if (!end || now < r.receivedMonotonicMs || now >= *end || wall <= 1 || !clock_.usable(permit, r.clockEpoch) ||
        (replay && !e.gate.usable(clock_, now))) {
        revoke(e);
        return {};
    }
    if (replay)
        return e.gate;
    e.outlet.closePage();
    if (e.gate.open_)
        e.gate.open_->store(false);
    StationV11SupplyGate gate = e.outlet;
    gate.open_ = std::make_shared<std::atomic<bool>>(false);
    gate.sample_ = sample;
    gate.permit_ = permit;
    gate.deadline_ = std::min(*end, permit.deadline());
    auto ttl = gate.deadline_ - now;
    if (ttl <= 0 || wall > INT64_MAX - ttl) {
        revoke(e);
        return {};
    }
    e.value.quality = 1;
    e.value.stale = false;
    e.value.expireAt = wall + ttl - 1;
    e.gate = gate;
    e.dirty = true;
    store_.putLatest(e.value);
    e.dirty = false;
    gate.open_->store(true);
    if (!gate.usable(clock_, mono_())) {
        revoke(e);
        return {};
    }
    gate.commitPage(r.clockEpoch, now, gate.deadline_);
    return gate;
}
void StationV11Projector::checkDeadlines() {
    std::lock_guard<std::mutex> lock(mutex_);
    for (auto &pair : entries_) {
        auto &e = pair.second;
        if (e.dirty || (e.gate.open_ && !e.gate.usable(clock_, mono_()))) {
            try {
                revoke(e);
            } catch (...) { /* fail closed at outlet; retry the v11 diagnostic slot */
            }
        }
    }
}
void StationV11Projector::watch() {
    std::unique_lock<std::mutex> lock(mutex_);
    while (!stopping_) {
        if (wake_.wait_for(lock, std::chrono::milliseconds(5), [this] { return stopping_; }))
            break;
        lock.unlock();
        checkDeadlines();
        lock.lock();
    }
}
} // namespace edge_gateway
