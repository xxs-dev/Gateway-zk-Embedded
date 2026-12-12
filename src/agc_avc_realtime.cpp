#include "edge_gateway/agc_avc_realtime.hpp"
#include <algorithm>
#include <chrono>
#include <cmath>
#include <limits>
#include <stdexcept>

namespace edge_gateway {
namespace {
constexpr AgcNs ms = 1000000;
bool measured(double x) { return std::isfinite(x) && std::abs(x) <= 1e12; }
bool nonnegative(double x) { return measured(x) && x >= 0; }
void raise(std::atomic<std::uint64_t> &floor, std::uint64_t value) noexcept {
    auto old = floor.load();
    while (old < value && !floor.compare_exchange_strong(old, value)) {}
}
void barrier(AgcRtCounters &c) {
    auto prior = c.drainThrough.load();
    const auto through = c.lastAttempt.load();
    while (prior < through && !c.drainThrough.compare_exchange_strong(prior, through)) {}
    ++c.barriers;
}
} // namespace
static_assert(std::atomic<std::uint64_t>::is_always_lock_free && std::atomic<unsigned>::is_always_lock_free &&
                  std::atomic<bool>::is_always_lock_free,
              "station control requires native atomics");
AgcNs nextAgcRelease(AgcNs release, AgcNs now, AgcNs period) noexcept {
    return release + (1 + std::max<AgcNs>(0, now - release) / period) * period;
}
AgcNs agcMonotonicNs() noexcept {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch())
        .count();
}
AgcAvcRealtimeEngine::AgcAvcRealtimeEngine(AgcAvcConfig cfg, AgcRtBus &bus, const AgcRtClock &clk, unsigned count)
    : bus_(bus), clock_(clk), controller_(std::move(cfg)), period_(controller_.config().cycleMs * ms),
      missLimit_(count), shadow_(controller_.config().shadowMode || !controller_.config().submitWrites) {
    const auto &c = controller_.config();
    if (c.pcs.size() > agcMaxPcs || c.inputMaxAgeMs <= 0 || !count || period_ <= 0 || period_ > 60000 * ms ||
        c.avc.defaultMode != "reactivePower" || c.agc.frequencyDroopEnabled)
        throw std::invalid_argument("invalid station direct P/Q profile, PCS count or timing");
    for (double v : {c.agc.kp,
                     c.agc.ki,
                     c.agc.minKw,
                     c.agc.maxKw,
                     c.agc.deadbandKw,
                     c.agc.riseKwPerSec,
                     c.agc.fallKwPerSec,
                     c.agc.integralMinKw,
                     c.agc.integralMaxKw,
                     c.avc.kpQ,
                     c.avc.kiQ,
                     c.avc.minKvar,
                     c.avc.maxKvar,
                     c.avc.integralMinKvar,
                     c.avc.integralMaxKvar,
                     c.avc.deadbandKvar,
                     c.avc.riseKvarPerSec,
                     c.avc.fallKvarPerSec,
                     c.stationLimits.ratedActivePowerKw,
                     c.stationLimits.ratedApparentPowerKva,
                     c.stationLimits.maxExportPowerKw,
                     c.stationLimits.maxImportPowerKw,
                     c.stationLimits.maxReactivePowerKvar,
                     c.stationLimits.transformerRatedKva})
        if (!measured(v))
            throw std::invalid_argument("nonfinite or excessive station parameter");
    if (c.agc.minKw > c.agc.maxKw || c.avc.minKvar > c.avc.maxKvar || c.agc.minKw > 0 || c.agc.maxKw < 0 ||
        c.avc.minKvar > 0 || c.avc.maxKvar < 0)
        throw std::invalid_argument("invalid station P/Q envelope");
    for (const auto &p : c.pcs) {
        for (double v : {p.ratedActivePowerKw.commissionedLimit, p.ratedApparentPowerKva.commissionedLimit,
                         p.weight, p.minStableChargePowerKw, p.minStableDischargePowerKw, p.ratedReactivePowerKvar,
                         p.maxDischargePowerKw, p.maxChargePowerKw, p.riseKwPerSec, p.fallKwPerSec,
                         p.riseKvarPerSec, p.fallKvarPerSec, p.socDischargeStopPercent, p.socDischargeDeratePercent,
                         p.socChargeDeratePercent, p.socChargeStopPercent})
            if (!nonnegative(v))
                throw std::invalid_argument("invalid commissioned station capability");
    }
    input_.pcs.resize(c.pcs.size());
    if (bus_.consumer_) throw std::invalid_argument("RT bus already has a consumer");
    bus_.consumer_ = this;
}
AgcAvcRealtimeEngine::~AgcAvcRealtimeEngine() { bus_.consumer_ = nullptr; }
void AgcRtBus::signalFault(const AgcRealtimeSnapshot &s) noexcept {
    if (consumer_) consumer_->fault(s);
}
void AgcAvcRealtimeEngine::withdraw(std::uint64_t lease, std::uint64_t permit) noexcept {
    raise(outletLeaseFloor_, lease);
    raise(outletPermitFloor_, permit);
    ++fence_;
    barrier(counters);
}
void AgcAvcRealtimeEngine::fault(const AgcRealtimeSnapshot &s) noexcept {
    ++counters.faultEpoch;
    withdraw(std::max(accepted_.lease, s.command.lease), std::max(acceptedPermit_, s.permit));
}
void AgcAvcRealtimeEngine::pretouch() noexcept {
    // Write every live element before workers start; all controller scratch lives on the prefaulted stack.
    for (auto &s : slots_)
        s = {};
    for (auto &q : queue_)
        q = {};
    counters.cycleUsHistogram.fill(0);
    for (auto &p : input_.pcs)
        p = {};
}
void AgcAvcRealtimeEngine::adapt() {
    auto &s = slots_[writer_];
    s = bus_.read();
    // Monotone keys bound replay storage: no previous lease/permit or lower trace may be reused.
    const auto &cmd = s.command;
    if (cmd.trace && cmd.lease && s.permit) {
        const bool rollback = cmd.lease < accepted_.lease || s.permit < acceptedPermit_ || cmd.trace < accepted_.trace;
        const bool conflict = cmd.lease == accepted_.lease && cmd.trace == accepted_.trace && !cmd.matches(accepted_);
        if (rollback || conflict) {
            ++counters.conflicts;
            fault(s);
            s.quality = false;
        } else if (s.quality && !s.interlocked) {
            accepted_ = cmd;
            acceptedPermit_ = s.permit;
        }
    }
    s.faultEpoch = counters.faultEpoch.load();
    published_.store(s.observationVersion);
    writer_ = middle_.exchange(writer_ | 4U, std::memory_order_acq_rel) & 3U;
}
bool AgcAvcRealtimeEngine::valid(const AgcRealtimeSnapshot &s, AgcNs now) const noexcept {
    const auto &c = s.command;
    return s.faultEpoch == counters.faultEpoch.load() && s.observationVersion && s.quality && !s.interlocked &&
           s.epoch && s.permit && c.trace && c.trace <= INT64_MAX &&
           c.lease && c.received > 0 && now >= c.received && now < c.leaseUntil && now < c.deadline &&
           s.sampled > 0 && now >= s.sampled && now < s.sampleUntil &&
           now - s.sampled < controller_.config().inputMaxAgeMs * ms && now < s.permitUntil && bus_.current(s, now);
}
AgcRtResult AgcAvcRealtimeEngine::revoke(AgcRtResult reason, const AgcRealtimeSnapshot &s, bool latch) noexcept {
    // A missing/bad snapshot may itself have no permit; remember the previous good proof as well.
    minPermit_ = std::max({minPermit_, s.permit, previousPermit_});
    minLease_ = std::max({minLease_, s.command.lease, previousLease_});
    minVersion_ = std::max(minVersion_, s.observationVersion);
    if (latch)
        frozen_.store(true);
    ++fence_;
    barrier(counters);
    return reason;
}
bool AgcAvcRealtimeEngine::expired(const AgcRealtimeSnapshot &s, AgcNs end) const noexcept {
    if (s.command.trace > lastTrace_ && end >= s.command.deadline)
        return true;
    // Load tail first: the submitter registers inFlight before releasing the slot.
    const auto head = head_.load();
    for (auto i = tail_.load(); i < head; ++i)
        if (end >= originalDeadlines_[(i + 1) % originalDeadlines_.size()])
            return true;
    const auto flight = inFlight_.load();
    return flight && end >= originalDeadlines_[flight % originalDeadlines_.size()];
}
void AgcAvcRealtimeEngine::latchDeadline() noexcept {
    if (!frozen_.exchange(true)) {
        ++counters.deadlines;
        ++fence_;
        barrier(counters);
    }
}
AgcRtResult AgcAvcRealtimeEngine::cycle(AgcNs release, AgcNs *computed) noexcept {
    if (computed) *computed = 0;
    if (middle_.load(std::memory_order_acquire) & 4U)
        reader_ = middle_.exchange(reader_, std::memory_order_acq_rel) & 3U;
    const auto &s = slots_[reader_];
    if (frozen_.load())
        return AgcRtResult::Frozen;
    auto now = clock_.now();
    const auto timed = [&](AgcNs end) {
        if (expired(s, end)) {
            latchDeadline();
            return AgcRtResult::Deadline;
        }
        if (end >= release && end - release >= period_) {
            const auto late = static_cast<unsigned>(std::min<AgcNs>((end - release) / period_, missLimit_));
            counters.deadlines += late;
            if (late >= missLimit_ - misses_)
                return revoke(AgcRtResult::Overrun, s, true);
            misses_ += late;
            return AgcRtResult::Overrun;
        }
        misses_ = 0;
        return AgcRtResult::Idle;
    };
    if (now < release || now <= 0)
        return revoke(AgcRtResult::Invalid, s, true);
    if (expired(s, now)) {
        latchDeadline();
        return AgcRtResult::Deadline;
    }
    if (now - release >= period_) {
        auto outcome = timed(now);
        if (!valid(s, now) && !frozen_.load())
            return revoke(AgcRtResult::Invalid, s, false);
        return outcome;
    }
    if (!valid(s, now)) {
        ++counters.invalid;
        if (s.observationVersion != minVersion_ || previousPermit_ > minPermit_)
            return revoke(AgcRtResult::Invalid, s, false);
        return AgcRtResult::Invalid;
    }
    if (s.observationVersion <= minVersion_ || s.permit <= minPermit_ || s.command.lease <= minLease_ ||
        s.command.lease <= outletLeaseFloor_.load() || s.permit <= outletPermitFloor_.load())
        return AgcRtResult::Revoked;
    previousPermit_ = s.permit;
    previousLease_ = s.command.lease;
    if (s.command.trace < lastTrace_)
        return revoke(AgcRtResult::Invalid, s, false);
    // Idle polls cannot spend ramp or integral budget. Only a confirmed proposal becomes the baseline.
    const bool sameCommand = s.command.trace == lastTrace_;
    const auto completed = lastCompleted_.load();
    if (sameCommand && (s.observationVersion == lastComputedVersion_ || tail_.load() != head_.load() ||
                        completed != head_.load()))
        return AgcRtResult::Idle;
    if (completed != confirmedTransaction_) {
        confirmed_ = proposals_[completed % proposals_.size()];
        confirmedTransaction_ = completed;
    }
    const auto fence = fence_.load();
    if (fence != controlFence_) {
        // Keep the last confirmed ramp base but discard pre-fault integrated errors and held dispatch.
        confirmed_.integralP = confirmed_.integralQ = confirmed_.integralV = 0;
        confirmed_.avcCycle = 0;
        controlFence_ = fence;
    }
    const auto &config = controller_.config();
    if (!s.count || s.count != input_.pcs.size() || !measured(s.pccP) || !measured(s.pccQ) ||
        !measured(s.command.p) || !measured(s.command.q))
        return revoke(AgcRtResult::Invalid, s, false);
    input_.pccActivePowerKw = s.pccP;
    input_.pccReactivePowerKvar = s.pccQ;
    input_.nowMs = now / ms;
    input_.command.sequence = static_cast<std::int64_t>(s.command.trace);
    input_.command.issuedAtMs = s.command.received / ms;
    input_.command.targetPkw = s.command.p;
    input_.command.targetQkvar = s.command.q;
    for (std::size_t i = 0; i < s.count; ++i) {
        const auto &p = s.pcs[i];
        auto &v = input_.pcs[i];
        if (!p.ready || !measured(p.soc) || p.soc < 0 || p.soc > 100 || !measured(p.actualP) ||
            !measured(p.actualQ) || !nonnegative(p.charge) || !nonnegative(p.discharge) || !nonnegative(p.kvar))
            return revoke(AgcRtResult::Invalid, s, false);
        v.online = v.ready = v.chargeAllowed = v.dischargeAllowed = true;
        v.soc = p.soc;
        v.actualPkw = p.actualP;
        v.actualQkvar = p.actualQ;
        v.hasAvailableCharge = v.hasAvailableDischarge = v.hasAvailableReactive = true;
        v.availableChargeKw = p.charge;
        v.availableDischargeKw = p.discharge;
        v.availableReactiveKvar = p.kvar;
    }
    AgcAvcController::Baseline proposal;
    auto out = controller_.propose(input_, confirmed_, proposal);
    if (out.pcs.size() != s.count ||
        (out.state != AgcAvcRuntimeState::Active && out.state != AgcAvcRuntimeState::Degraded))
        return revoke(AgcRtResult::Invalid, s, false);
    AgcSubmission tx{};
    tx.snapshot = s;
    tx.fence = fence;
    for (std::size_t i = 0; i < s.count; ++i) {
        const auto &a = out.pcs[i];
        const auto &p = config.pcs[i];
        if (!measured(a.targetPkw) || !measured(a.targetQkvar) || a.targetPkw > a.availableDischargeKw + 1e-8 ||
            -a.targetPkw > a.availableChargeKw + 1e-8 || std::abs(a.targetQkvar) > a.availableReactiveKvar + 1e-8 ||
            std::hypot(a.targetPkw, a.targetQkvar) > p.ratedApparentPowerKva.commissionedLimit + 1e-8)
            return revoke(AgcRtResult::Invalid, s, false);
        tx.outputs[i] = {a.targetPkw, a.targetQkvar};
    }
    const auto &limits = config.stationLimits;
    const double stationP = out.effectiveTargetPkw, stationQ = out.effectiveTargetQkvar,
                 apparent = std::hypot(stationP, stationQ);
    auto above = [](double x, double cap) { return cap > 0 && x > cap + 1e-8; };
    if (above(stationP, limits.maxExportPowerKw) || above(-stationP, limits.maxImportPowerKw) ||
        above(std::abs(stationQ), limits.maxReactivePowerKvar) || above(apparent, limits.transformerRatedKva) ||
        above(apparent,
              limits.ratedApparentPowerKva > 0 ? limits.ratedApparentPowerKva : limits.ratedActivePowerKw) ||
        stationP > config.agc.maxKw + 1e-8 || stationP < config.agc.minKw - 1e-8 ||
        stationQ > config.avc.maxKvar + 1e-8 || stationQ < config.avc.minKvar - 1e-8)
        return revoke(AgcRtResult::Invalid, s, false);
    tx.computed = clock_.now();
    if (computed) *computed = tx.computed;
    const auto timing = timed(tx.computed);
    if (timing != AgcRtResult::Idle)
        return timing;
    if (tx.computed < now || fence != fence_.load() || !valid(s, tx.computed) || s.observationVersion != published_.load())
        return revoke(AgcRtResult::Invalid, s, false);
    auto us = (tx.computed - now) / 1000;
    std::size_t bin = 0;
    while (us > 1 && bin < 63) {
        us /= 2;
        ++bin;
    }
    ++counters.cycleUsHistogram[bin];
    if (sameCommand) {
        bool changed = false;
        for (std::size_t i = 0; i < s.count; ++i)
            changed |= std::abs(tx.outputs[i].p - lastOutputs_[i].p) > 1e-9 ||
                       std::abs(tx.outputs[i].q - lastOutputs_[i].q) > 1e-9;
        if (!changed)
            return AgcRtResult::Idle;
    }
    lastComputedVersion_ = s.observationVersion;
    lastOutputs_ = tx.outputs;
    lastTrace_ = s.command.trace;
    tx.diagnosticOnly = shadow_ || !eligible_.load();
    auto head = head_.load(std::memory_order_relaxed);
    if (head - tail_.load(std::memory_order_acquire) >= queueCapacity) {
        ++counters.full;
        return revoke(AgcRtResult::Full, s, true);
    }
    tx.transaction = head + 1;
    proposals_[tx.transaction % proposals_.size()] = proposal;
    originalDeadlines_[tx.transaction % originalDeadlines_.size()] = s.command.deadline;
    queue_[head % queueCapacity] = tx;
    head_.store(head + 1, std::memory_order_release);
    if (tx.diagnosticOnly) {
        ++counters.shadow;
        return AgcRtResult::Shadow;
    }
    return AgcRtResult::Queued;
}
bool AgcAvcRealtimeEngine::ticketLive(const AgcSubmission &tx) const noexcept {
    return tx.transaction && tx.transaction == inFlight_.load() && authorizedTicket(tx) &&
           tx.transaction == inFlight_.load();
}
bool AgcAvcRealtimeEngine::authorizedTicket(const AgcSubmission &tx) const noexcept {
    if (tx.diagnosticOnly || shadow_) return false;
    // Submitter/outlet only. The ingress lease can be revoked without a new adapter observation.
    try {
        if (!bus_.outletPermitted(tx.snapshot, clock_.now())) return false;
    } catch (...) {
        return false; // an unreadable grant is not authority to write or confirm a receipt
    }
    // Recheck the local fences and deadline after the potentially blocking live ingress read.
    return eligible_.load() && !frozen_.load() && tx.fence == fence_.load() &&
           tx.snapshot.command.lease > outletLeaseFloor_.load() && tx.snapshot.permit > outletPermitFloor_.load() &&
           tx.snapshot.observationVersion == published_.load() && valid(tx.snapshot, clock_.now());
}
AgcRtResult AgcAvcRealtimeEngine::submitOne(AgcRtOutlet *outlet, AgcSubmission *audit) {
    const auto tail = tail_.load(std::memory_order_relaxed);
    if (tail == head_.load(std::memory_order_acquire))
        return AgcRtResult::Idle;
    const auto tx = queue_[tail % queueCapacity];
    const auto dequeue = [&] { tail_.store(tail + 1, std::memory_order_release); };
    if (audit)
        *audit = tx;
    if (tx.diagnosticOnly) {
        dequeue();
        lastCompleted_.store(tx.transaction);
        return AgcRtResult::Shadow;
    }
    if (!frozen_.load() && clock_.now() >= tx.snapshot.command.deadline) {
        latchDeadline();
        dequeue();
        return AgcRtResult::Deadline;
    }
    // Both live reads may block or throw. Check the original deadline before releasing the slot
    // or the in-flight registration, even when the ingress itself already denied authority.
    const auto check = [&](bool registered) {
        const bool permitted = outlet && (registered ? ticketLive(tx) : authorizedTicket(tx));
        if (clock_.now() >= tx.snapshot.command.deadline) {
            latchDeadline();
            return AgcRtResult::Deadline;
        }
        if (permitted) return AgcRtResult::Idle;
        if (tx.fence == fence_.load() && tx.snapshot.observationVersion == published_.load() && !frozen_.load())
            withdraw(tx.snapshot.command.lease, tx.snapshot.permit);
        ++counters.discarded;
        return AgcRtResult::Revoked;
    };
    auto result = check(false);
    if (result != AgcRtResult::Idle) {
        dequeue();
        return result;
    }
    counters.lastAttempt.store(tx.transaction);
    inFlight_.store(tx.transaction);
    dequeue();
    result = check(true);
    if (result != AgcRtResult::Idle) {
        inFlight_.store(0);
        return result;
    }
    try {
        if (outlet->accept(tx, *this) && ticketLive(tx)) {
            ++counters.submissions;
            lastCompleted_.store(tx.transaction);
            inFlight_.store(0);
            return AgcRtResult::Submitted;
        }
    } catch (...) { /* ambiguous result; never retry */
    }
    if (clock_.now() >= tx.snapshot.command.deadline)
        latchDeadline();
    if (!frozen_.exchange(true)) {
        ++fence_;
        barrier(counters);
    }
    // Unknown is not a terminal ACK: keep the transaction fenced for reconciliation.
    return AgcRtResult::Unknown;
}
} // namespace edge_gateway
