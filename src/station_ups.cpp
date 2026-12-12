#include "edge_gateway/station_ups.hpp"
#include <stdexcept>
#include <utility>
namespace edge_gateway {
namespace {
bool fenced(LatchState state) {
    return state == LatchState::Valid || state == LatchState::RuntimeOnly || state == LatchState::Invalid;
}
} // namespace
StationUps::StationUps(UpsConfig cfg, std::string path, std::string boot, ShutdownActions actions,
                       const std::string &runDirectory)
    : StationUps(cfg, std::make_shared<UpsLatchStore>(path, boot, runDirectory), boot, std::move(actions)) {}
StationUps::StationUps(UpsConfig cfg, std::shared_ptr<UpsLatchStore> store, std::string boot,
                       ShutdownActions actions)
    : cfg_(cfg), store_(std::move(store)), boot_(std::move(boot)), actions_(std::move(actions)) {
    if (!store_ || !cfg_.maxAgeMs || !cfg_.stableMainsMs || !validUpsBoot(boot_))
        throw std::invalid_argument("invalid UPS configuration");
    store_->revoke();
    auto old = store_->inspect();
    const auto progress = store_->beginSession(old);
    outage_ = progress.outage;
    uncertain_ = progress.uncertain;
    health_.watchdogBlocked = true;
    if (outage_ || uncertain_) {
        powerReturn_ = true;
        event_ = "UPS1 " + boot_ + " MainsLost " + std::to_string(outage_.value_or(0)) + "\n";
        health_.reason = UpsReason::AwaitRevalidation;
    }
    if (progress.conflict) {
        // Step-only callbacks cannot prove which conflicting event they acknowledge.
        // Retain both records for event-specific reconciliation; never synthesize a third ID.
        event_ = progress.event;
        stage_ = progress.next;
        invalid_ = latched_ = restarted_ = true;
        health_.state = UpsState::RecoveryBlocked;
        health_.reason = UpsReason::InvalidLatch;
    } else if (fenced(old.state)) {
        latched_ = restarted_ = health_.watchdogBlocked = true;
        invalid_ = old.state == LatchState::Invalid;
        event_ = old.bytes;
        if (old.state == LatchState::Valid && event_.substr(5, 36) != boot_)
            recovery_ = RecoveryPath::ColdRestartRecovery;
        else if (progress.next) {
            event_ = progress.event;
            stage_ = progress.next;
            localOnly_ = expedited_ = true; // never resume a handover on stale peer evidence
            if (stage_ == 5)
                recovery_ = RecoveryPath::CompletedShutdownRecovery;
            if (stage_ == 6)
                recovery_ = RecoveryPath::CancelledShutdownRecovery;
        }
        if (!stage_ && old.state == LatchState::Valid && recovery_ == RecoveryPath::None && actions_.reconcile)
            stage_ = 1; // unknown crash point: query the event ledger before doing anything
        health_.state = UpsState::RecoveryBlocked;
        health_.reason = invalid_ ? UpsReason::InvalidLatch : UpsReason::RetainedLatch;
    }
}
bool StationUps::grant(std::uint64_t now) {
    const bool ready = actions_.siteReady && actions_.siteReady();
    health_.watchdogBlocked = cfg_.diagnosticOnly || !sample_ ||
                              !store_->permit(now, *sample_ + cfg_.maxAgeMs, ready);
    if (health_.watchdogBlocked)
        store_->revoke();
    return !health_.watchdogBlocked;
}
void StationUps::emergencySafe() {
    // A retry of this event may advance the shutdown, never downgrade it to handover.
    localOnly_ = expedited_ = true;
    health_.allowNewDispatch = false;
    health_.watchdogBlocked = true;
    health_.reason = UpsReason::LatchIo;
    try {
        if (actions_.safeState)
            actions_.safeState(false, true);
    } catch (const std::exception &) {
    }
}
void StationUps::progressShutdown(bool handover, bool expedited) {
    health_.allowNewDispatch = false;
    health_.state = UpsState::OrderedShutdown;
    health_.reason = trigger_;
    expedited_ |= expedited || cfg_.diagnosticOnly;
    localOnly_ |= !handover;
    health_.watchdogBlocked = true;
    // First seal the event, then commit the next unacknowledged idempotent step on each medium.
    // A single confirmed fence suffices only for LOCAL_SAFE_FAST, never for a handover.
    if (stage_ == 5 && recovery_ == RecoveryPath::CompletedShutdownRecovery) {
        if (degraded_)
            health_.reason = UpsReason::LatchIo;
        return;
    }
    if (copies_ < 2) {
        copies_ = store_->fence(event_, cancelled_);
        if (!copies_) {
            emergencySafe();
            return;
        }
        if (copies_ < 2)
            degraded_ = localOnly_ = expedited_ = true;
    }
    if (!stage_)
        stage_ = 1;
    try {
        while (stage_ <= 5) {
            auto saved = store_->checkpoint(event_, stage_);
            if (saved < 2)
                degraded_ = localOnly_ = expedited_ = true;
            if (!saved && stage_ != 1)
                break;
            if (stage_ == 5) {
                recovery_ = RecoveryPath::CompletedShutdownRecovery;
                break;
            }
            bool done = false;
            switch (stage_) {
            case 1:
                done = actions_.safeState && actions_.safeState(!localOnly_ && !expedited_, expedited_);
                break;
            case 2:
                done = actions_.persistCommandsAndSoe && actions_.persistCommandsAndSoe(expedited_);
                break;
            case 3: done = actions_.stopApplications && actions_.stopApplications(); break;
            case 4: done = actions_.requestOsShutdown && actions_.requestOsShutdown(); break;
            }
            if (!done)
                break;
            ++stage_;
        }
    } catch (const std::exception &) {
    }
    if (degraded_)
        health_.reason = UpsReason::LatchIo;
    else if (stage_ != 5)
        health_.reason = UpsReason::ActionFailed;
}
UpsHealth StationUps::observe(const UpsReading &r, std::optional<bool> peerLow, std::uint64_t now) {
    const bool dio = r.source == UpsSource::DioDryContact;
    bool good = now >= lastNow_ && (cfg_.diagnosticOnly || r.source == cfg_.source) && r.qualityGood && r.sampledMonoMs <= now &&
                now - r.sampledMonoMs <= cfg_.maxAgeMs && (!sample_ || r.sampledMonoMs >= *sample_);
    if (sample_ && good && r.sampledMonoMs - *sample_ > cfg_.maxAgeMs) {
        stableSince_.reset();
        candidate_ = accepted_ = -1;
        lowSince_.reset();
    }
    lastNow_ = now;
    health_.allowNewDispatch = false;
    health_.watchdogBlocked = true;
    if (!good || !r.mains || r.low || latched_ || powerReturn_)
        store_->revoke();
    health_.telemetryMeasured = good && !dio;
    health_.remainingSeconds = health_.telemetryMeasured ? r.remainingSeconds : std::nullopt;
    health_.bypass = health_.telemetryMeasured ? std::optional<bool>(r.bypass) : std::nullopt;
    if (good)
        sample_ = r.sampledMonoMs;
    const auto marker = store_->inspect();
    if (!latched_ && fenced(marker.state)) {
        latched_ = restarted_ = health_.watchdogBlocked = true;
        event_ = marker.bytes;
        invalid_ = marker.state == LatchState::Invalid;
        // An unexpected live marker is not evidence of a reboot or a completed shutdown.
    }
    if (latched_ && (marker.state == LatchState::Invalid ||
                     (marker.state == LatchState::Valid && marker.bytes != event_ && marker.bytes != cancelled_))) {
        restarted_ = invalid_ = health_.watchdogBlocked = true;
    }
    if (!good) {
        lowSince_.reset();
        candidate_ = accepted_ = -1;
        candidateSince_.reset();
        stableSince_.reset();
    }
    if (good) {
        const int bits = (r.mains ? 1 : 0) | (r.low ? 2 : 0);
        if (candidate_ != bits) {
            candidate_ = bits;
            candidateSince_ = r.sampledMonoMs;
        }
        if (!dio || r.sampledMonoMs - *candidateSince_ >= cfg_.debounceMs)
            accepted_ = bits;
        if (bits != 1)
            stableSince_.reset();
    }
    const bool stableMains = good && candidate_ == 1 && accepted_ == 1;
    if (stableMains && !stableSince_)
        stableSince_ = r.sampledMonoMs;
    bool low = good && accepted_ >= 2, battery = good && accepted_ >= 0 && !(accepted_ & 1);
    if ((battery || low) && !powerReturn_ && !latched_) {
        powerReturn_ = true;
        outage_ = r.sampledMonoMs;
        if (!store_->rememberOutage(*outage_))
            uncertain_ = true;
        event_ = "UPS1 " + boot_ + " MainsLost " + std::to_string(r.sampledMonoMs) + "\n";
    }
    if (battery && !outage_)
        outage_ = now;
    health_.outageSeconds = outage_ && good && now >= *outage_
                                ? std::optional<std::uint64_t>((now - *outage_) / 1000)
                                : std::nullopt;
    health_.outageTimingBasis =
        health_.outageSeconds ? OutageTiming::ElapsedMonotonic : OutageTiming::Unknown;
    if (stableMains && !powerReturn_ && !latched_) {
        health_.outageSeconds = 0;
        health_.outageTimingBasis = OutageTiming::NoOutage;
    }
    const bool critical =
        (battery || low) && health_.remainingSeconds && *health_.remainingSeconds <= cfg_.criticalSeconds;
    const bool expired = dio && battery && cfg_.conservativeBudgetSeconds &&
                         (uncertain_ || !health_.outageSeconds || *health_.outageSeconds >= cfg_.conservativeBudgetSeconds);
    if (low && !lowSince_)
        lowSince_ = now;
    if (!low)
        lowSince_.reset();
    const bool danger = critical || expired || (low && (peerLow.value_or(false) || now - *lowSince_ >= cfg_.lowHoldMs));
    if (latched_ && !invalid_ && danger) {
        if (restarted_ && stage_ >= 1 && stage_ <= 4 && actions_.reconcile) {
            // Only the executor knows whether a lost reply was a completed operation.
            StepStatus state = StepStatus::Unknown;
            try {
                state = actions_.reconcile(stage_);
            } catch (const std::exception &) {
            }
            if (state == StepStatus::Unknown) {
                health_.state = UpsState::RecoveryBlocked;
                health_.reason = UpsReason::ActionFailed;
                return health_;
            }
            if (state == StepStatus::Cancelled)
                recovery_ = RecoveryPath::CancelledShutdownRecovery;
            if (state == StepStatus::Done) {
                ++stage_;
                if (stage_ == 5)
                    recovery_ = RecoveryPath::CompletedShutdownRecovery;
                store_->checkpoint(event_, stage_);
                return health_; // reconcile the next step independently on the next poll
            }
        }
        if (recovery_ == RecoveryPath::CancelledShutdownRecovery) {
            cancelled_ = event_;
            latched_ = restarted_ = false;
            localOnly_ = expedited_ = true;
            stage_ = copies_ = 0;
            recovery_ = RecoveryPath::None;
        } else if (restarted_ && stage_ >= 1 && stage_ <= 4) {
            restarted_ = false;
        }
    }
    if (latched_) {
        store_->revoke();
        if (restarted_ || recovery_ == RecoveryPath::CancelledShutdownRecovery) {
            health_.state = UpsState::RecoveryBlocked;
            health_.reason = invalid_      ? UpsReason::InvalidLatch
                             : stableMains ? UpsReason::AwaitRevalidation
                                           : UpsReason::RetainedLatch;
        } else
            progressShutdown(peerLow && !*peerLow, critical || expired);
        return health_;
    }
    if (!good || accepted_ < 0) {
        health_.state = UpsState::InputLost;
        health_.reason = good ? UpsReason::Debouncing : UpsReason::NoSample;
        return health_;
    }
    if (danger) {
        retired_ = false;
        trigger_ = low && peerLow.value_or(false) ? UpsReason::DualLow
                   : critical                     ? UpsReason::RuntimeCritical
                   : expired                      ? UpsReason::EstimateExpired
                                                  : UpsReason::Low;
        event_ = "UPS1 " + boot_ + " " + name(trigger_) + " " + std::to_string(now) + "\n";
        latched_ = true;
        progressShutdown(peerLow && !*peerLow, critical || expired);
    } else if (low) {
        health_.state = UpsState::LowBattery;
        health_.reason = UpsReason::Low;
    } else if (battery) {
        health_.state = UpsState::OnBattery;
        health_.reason = UpsReason::MainsLost;
    } else {
        health_.state = UpsState::Normal;
        health_.reason = powerReturn_ ? UpsReason::AwaitRevalidation : UpsReason::None;
        health_.allowNewDispatch = !powerReturn_ && stableMains && marker.state == LatchState::Absent && grant(now);
        if (!health_.allowNewDispatch)
            store_->revoke();
        if (marker.state == LatchState::Unavailable || (!powerReturn_ && stableMains && !health_.allowNewDispatch)) {
            health_.reason = cfg_.diagnosticOnly ? UpsReason::InvalidProfile : UpsReason::LatchIo;
            health_.watchdogBlocked = true;
        }
    }
    return health_;
}
bool StationUps::recover(const UpsRevalidation &v, std::uint64_t now, std::uint64_t confirmed,
                         const std::function<bool()> &validate) {
    if (cfg_.diagnosticOnly || (!latched_ && !powerReturn_) || invalid_ || !validate || !stableSince_ || now < lastNow_ ||
        !sample_ || now < *sample_ || now - *sample_ > cfg_.maxAgeMs || *sample_ < *stableSince_ ||
        confirmed > now || confirmed < *stableSince_ || confirmed - *stableSince_ < cfg_.stableMainsMs ||
        *sample_ - *stableSince_ < cfg_.stableMainsMs || !v.time || !v.lan || !v.interlocks ||
        !v.writeAuthority)
        return false;
    try {
        if (latched_) {
            if (store_->inspect().state == LatchState::RuntimeOnly && validUpsLatch(event_))
                store_->fence(event_); // heal a verified same-boot single-media latch before clearing
            if (store_->inspect().bytes != event_ || !validUpsLatch(event_))
                return false;
            if (recovery_ == RecoveryPath::None) {
                if (!actions_.cancelledAndQuiescent || !actions_.cancelledAndQuiescent())
                    return false;
                recovery_ = RecoveryPath::CancelledShutdownRecovery;
                stage_ = 6;
                if (!store_->checkpoint(event_, stage_))
                    return false;
            }
        }
        if (!retired_ && (!actions_.retireOldAuthority || !actions_.retireOldAuthority()))
            return false;
    } catch (const std::exception &) {
        return false;
    }
    retired_ = true;
    bool ioFailure = false;
    if (latched_ ? !store_->clear(event_, validate, &ioFailure) : !store_->confirmUnlatched(validate)) {
        if (ioFailure)
            emergencySafe();
        return false;
    }
    retired_ = powerReturn_ = degraded_ = uncertain_ = false;
    copies_ = 0;
    cancelled_.clear();
    event_.clear();
    recovery_ = RecoveryPath::None;
    health_.outageTimingBasis = OutageTiming::NoOutage;
    latched_ = restarted_ = expedited_ = localOnly_ = false;
    stage_ = 0;
    lowSince_.reset();
    outage_.reset();
    health_.watchdogBlocked = false;
    health_.state = UpsState::Normal;
    health_.reason = UpsReason::None;
    health_.allowNewDispatch = grant(now);
    health_.outageSeconds = 0;
    if (!health_.allowNewDispatch)
        health_.reason = UpsReason::LatchIo;
    return health_.allowNewDispatch;
}
const char *name(OutageTiming b) {
    switch (b) {
    case OutageTiming::NoOutage:
        return "NoOutage";
    case OutageTiming::ElapsedMonotonic:
        return "ElapsedMonotonic";
    default:
        return "Unknown";
    }
}
const char *name(UpsState s) {
#define S(x)                                                                                                 \
    case UpsState::x:                                                                                        \
        return #x
    switch (s) {
        S(Normal);
        S(OnBattery);
        S(LowBattery);
        S(OrderedShutdown);
        S(RecoveryBlocked);
    default:
        return "InputLost";
    }
#undef S
}
const char *name(UpsReason r) {
#define R(x)                                                                                                 \
    case UpsReason::x:                                                                                       \
        return #x
    switch (r) {
        R(Debouncing);
        R(None);
        R(MainsLost);
        R(Low);
        R(DualLow);
        R(RuntimeCritical);
        R(EstimateExpired);
        R(RetainedLatch);
        R(InvalidLatch);
        R(InvalidProfile);
        R(LatchIo);
        R(ActionFailed);
        R(AwaitRevalidation);
    default:
        return "NoSample";
    }
#undef R
}
} // namespace edge_gateway
