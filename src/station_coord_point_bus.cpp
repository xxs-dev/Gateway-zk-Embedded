#include "edge_gateway/station_coord_point_bus.hpp"
#include "ota_query_sha256.hpp"
#include "maintenance_v2/v2_crypto.hpp"
#include "station_ccu_codec.hpp"
#include <cmath>
namespace edge_gateway {
namespace {
PointStoreRoute descriptor(const CoordPoint &p) {
    PointStoreRoute r;
    r.index = p.index;
    r.machineCode = p.node;
    r.meterCode = p.device;
    r.pointCode = p.code;
    r.writable = p.access == CoordAccess::Intent;
    r.derived = p.access == CoordAccess::LocalVirtual;
    return r;
}
bool admissible(const CoordPoint &p) {
    using ccu_detail::identifier;
    return p.index && identifier(p.node) && identifier(p.device) && identifier(p.code) &&
           (p.access == CoordAccess::Mirror || p.access == CoordAccess::LocalVirtual ||
            (p.access == CoordAccess::Intent && identifier(p.resource.stationId) &&
             identifier(p.resource.physicalDeviceId) &&
             (p.resource.controlDimension == ControlDimension::ActivePower ||
              p.resource.controlDimension == ControlDimension::ReactivePower)));
}
} // namespace
std::string stationCoordCatalogDigest(const StationCoordCatalog &c) {
    // Length-prefix every variable field; list order is part of the signed manifest.
    std::string b = "station-coord-v1:";
    auto add = [&](const std::string &s) { b += std::to_string(s.size()) + ":" + s; };
    add(std::to_string(c.mappingEpoch));
    for (const auto &p : c.points) {
        add(std::to_string(p.index));
        add(p.node);
        add(p.device);
        add(p.code);
        add(std::to_string(int(p.access)));
        add(p.resource.stationId);
        add(p.resource.physicalDeviceId);
        add(std::to_string(int(p.resource.controlDimension)));
    }
    return ota_query_detail::sha256Hex(b);
}
StationCoordPointBus::Verify StationCoordPointBus::ed25519Verifier(std::string approvedDigest,
                                                                   std::string signerPublicKey) {
    return [pin = std::move(approvedDigest), key = std::move(signerPublicKey)](const std::string &digest,
                                                                               const std::string &signature) {
        return digest == pin && maintenance_v2::Crypto::instance().verifyEd25519(
                                    key, "station-coord-catalog:" + digest, signature);
    };
}
StationCoordPointBus::StationCoordPointBus(const StationCoordCatalog &c, Verify verify,
                                           std::function<CoordLink()> link,
                                           std::function<std::int64_t()> mono, std::int64_t ttl,
                                           IStationCoordIntentPort *port)
    : link_(std::move(link)), mono_(std::move(mono)), ttl_(ttl), port_(port) {
    if (!c.mappingEpoch || c.points.empty() || c.signature.empty() || !verify ||
        stationCoordCatalogDigest(c) != c.catalogDigest)
        return;
    try {
        if (!verify(c.catalogDigest, c.signature))
            return;
    } catch (...) {
        return;
    }
    std::set<std::pair<std::string, std::string>> logical;
    std::set<PhysicalResourceKey> physical;
    for (const auto &p : c.points)
        if (!admissible(p) || !logical.emplace(p.device, p.code).second ||
            !points_.emplace(p.index, p).second ||
            (p.access == CoordAccess::Intent && !physical.insert(p.resource).second)) {
            points_.clear();
            return;
        }
    epoch_ = c.mappingEpoch;
    digest_ = c.catalogDigest;
}
CoordLink StationCoordPointBus::link() const {
    try {
        if (epoch_ && link_ && mono_) {
            auto l = link_();
            auto now = mono_();
            if (now < 0 || l.mappingEpoch != epoch_ || l.catalogDigest != digest_ || !l.view ||
                l.view->points().empty() || !l.view->usable(now))
                return {};
            for (const auto &p : l.view->points())
                if (p.sample.record().mappingEpoch != epoch_)
                    return {};
            return l;
        }
    } catch (...) {
    }
    return {};
}
Optional<PointStoreRoute> StationCoordPointBus::routeByIndex(std::uint32_t index) const {
    auto i = points_.find(index);
    if (i == points_.end() || !link().view)
        return {};
    return descriptor(i->second);
}
Optional<PointStoreRoute> StationCoordPointBus::route(const std::string &d, const std::string &code) const {
    for (const auto &[idx, p] : points_)
        if (p.device == d && p.code == code)
            return routeByIndex(idx);
    return {};
}
std::vector<StoredPointValue> StationCoordPointBus::readSnapshot(const std::vector<std::uint32_t> &ids,
                                                                 std::int64_t wall) const {
    std::vector<StoredPointValue> out;
    auto l = link();
    if (!l.view)
        return out;
    for (auto idx : ids) {
        auto it = points_.find(idx);
        if (it == points_.end() || it->second.access != CoordAccess::Mirror)
            continue;
        const auto &p = it->second;
        for (const auto &s : l.view->points()) {
            const auto &r = s.sample.record();
            if (p.node != r.sourceId.authenticatedNode || p.device != r.sourceId.logicalDevice ||
                p.code != r.pointCode || r.receivedWallMs <= 0 || r.receivedWallMs > wall ||
                !std::isfinite(r.value) || r.quality <= 0)
                continue;
            StoredPointValue v;
            v.index = idx;
            v.machineCode = p.node;
            v.meterCode = p.device;
            v.pointCode = p.code;
            v.value = r.value;
            v.quality = r.quality;
            v.ts = r.receivedWallMs;
            out.push_back(v);
            break;
        }
    }
    return l.view->usable(mono_()) ? out : std::vector<StoredPointValue>{};
}
CommandSubmitResult StationCoordPointBus::publishVirtual(PointValue v) {
    auto it = points_.find(v.index);
    if (it == points_.end() || it->second.access != CoordAccess::LocalVirtual || !link().view)
        return {};
    virtuals_[v.index] = v;
    return {true, "local-only", descriptor(it->second), {}};
}
Optional<PointValue> StationCoordPointBus::localVirtual(std::uint32_t idx) const {
    auto i = virtuals_.find(idx);
    if (i == virtuals_.end())
        return {};
    return i->second;
}
CommandSubmitResult StationCoordPointBus::submitControl(const PendingWriteCommand &c) {
    const auto it = points_.find(c.index);
    auto l = link();
    if (!port_ || !l.term || !l.view || it == points_.end() || it->second.access != CoordAccess::Intent ||
        c.highPriority || c.platformControl || c.clusterAuthorization || c.source != "agc-avc" ||
        !ccu_detail::identifier(c.cmdId) || !std::isfinite(c.value) || sent_.count(c.cmdId) || ttl_ <= 0)
        return {};
    auto now = mono_();
    if (now < 0)
        return {};
    // Reserve before any possible handoff. An exception is ambiguous: do not resubmit this command.
    auto &sent = sent_.emplace(c.cmdId, Sent{0, c.index, c.value}).first->second;
    try {
        auto sendAt = mono_();
        if (sendAt < now || sendAt - now >= ttl_)
            return {};
        sent.tx = port_->submit({c.cmdId, digest_, epoch_, l.term, it->second, c.value, ttl_ - (sendAt - now)});
    } catch (...) {
        return {};
    }
    return {sent.tx != 0, sent.tx ? "admitted" : "denied", descriptor(it->second), {}};
}
Optional<WritebackResultRecord> StationCoordPointBus::readWriteResult(const PointStoreRoute &route,
                                                                      const std::string &id) const {
    auto it = sent_.find(id);
    if (!port_ || it == sent_.end() || !it->second.tx || it->second.index != route.index)
        return {};
    const auto &p = points_.at(route.index);
    if (p.node != route.machineCode || p.device != route.meterCode || p.code != route.pointCode)
        return {};
    CoordOutcome state;
    try {
        state = port_->query(it->second.tx);
    } catch (...) {
        state = CoordOutcome::Unknown;
    }
    if (state == CoordOutcome::Pending)
        return {};
    WritebackResultRecord r;
    r.cmdId = id;
    r.index = route.index;
    r.value = it->second.value;
    r.success = state == CoordOutcome::Executed;
    r.outcomeUnknown = state == CoordOutcome::Unknown;
    r.message = r.success ? "ccu-confirmed" : r.outcomeUnknown ? "ccu-unknown" : "ccu-denied";
    return r;
}
} // namespace edge_gateway
