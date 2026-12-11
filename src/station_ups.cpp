#include "edge_gateway/station_ups.hpp"
#include "maintenance_v2/v2_files.hpp"
#include <filesystem>
#include <stdexcept>
#include <utility>
#ifdef __linux__
#include <fcntl.h>
#include <sys/file.h>
#include <unistd.h>
#endif
namespace edge_gateway {
namespace {
bool existsOrUncertain(const std::string &path) {
    std::error_code ec;
    auto st = std::filesystem::symlink_status(path, ec);
    return (ec && ec != std::errc::no_such_file_or_directory) ||
           st.type() != std::filesystem::file_type::not_found;
}
// A station launcher holds the same directory SH lock through manager admission. No separate deletable
// lockfile.
bool changeLatch(const std::string &path, const std::string &contents) {
#ifdef __linux__
    auto dir = std::filesystem::path(path).parent_path();
    int fd = open(dir.c_str(), O_DIRECTORY | O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
    if (fd < 0)
        return false;
    bool ok = false;
    const bool exclusive = flock(fd, LOCK_EX | LOCK_NB) == 0;
    // A systemd job admitted before the fault may still hold SH. Publish the durable priority
    // intent immediately; new admissions refuse it, and safety work never waits for that job.
    if (exclusive || !contents.empty()) {
        try {
            if (!contents.empty())
                maintenance_v2::writeFileAtomic(exclusive ? path : path + ".pending", contents, 0600);
            else {
                if (!existsOrUncertain(path) && !existsOrUncertain(path + ".pending"))
                    throw std::runtime_error("missing latch");
                for (const auto &p : {path, path + ".pending"})
                    if (unlink(p.c_str()) != 0 && errno != ENOENT)
                        throw std::runtime_error("cannot clear latch");
            }
            ok = fsync(fd) == 0;
        } catch (const std::exception &) {
        }
    }
    close(fd);
    return ok;
#else
    (void)path;
    (void)contents;
    return false;
#endif
}
} // namespace
StationUps::StationUps(UpsConfig c, std::string path, std::string boot, ShutdownActions actions)
    : cfg_(c), path_(std::move(path)), boot_(std::move(boot)), actions_(std::move(actions)) {
    if (!cfg_.maxAgeMs || !cfg_.stableMainsMs || boot_.empty() || boot_.size() > 64 ||
        boot_.find_first_not_of("0123456789abcdef-") != boot_.npos)
        throw std::invalid_argument("invalid UPS configuration");
    if ((latched_ = restarted_ = (existsOrUncertain(path_) || existsOrUncertain(path_ + ".pending")))) {
        health_.state = UpsState::RecoveryBlocked;
        health_.reason = UpsReason::RetainedLatch;
        health_.watchdogBlocked = true;
    }
}
void StationUps::progressShutdown(bool handover, bool expedited, std::uint64_t now) {
    health_.allowNewDispatch = false;
    health_.state = UpsState::OrderedShutdown;
    health_.reason = trigger_;
    expedited_ |= expedited;
    localOnly_ |= !handover;
    if (stage_ == 0) {
        auto record = "UPS1 " + boot_ + " " + name(trigger_) + " " + std::to_string(now) + "\n";
        if (!changeLatch(path_, record)) {
            health_.reason = UpsReason::LatchIo;
            return;
        }
        stage_ = 1;
        health_.watchdogBlocked = true;
    }
    try {
        if (stage_ == 1 && actions_.safeState && actions_.safeState(!localOnly_ && !expedited_, expedited_))
            stage_ = 2;
        if (stage_ == 2 && actions_.persistCommandsAndSoe && actions_.persistCommandsAndSoe(expedited_))
            stage_ = 3;
        if (stage_ == 3 && actions_.stopApplications && actions_.stopApplications())
            stage_ = 4;
        if (stage_ == 4 && actions_.requestOsShutdown && actions_.requestOsShutdown())
            stage_ = 5;
    } catch (const std::exception &) {
    }
    if (stage_ != 5)
        health_.reason = UpsReason::ActionFailed;
}
UpsHealth StationUps::observe(const UpsReading &r, std::optional<bool> peerLow, std::uint64_t now) {
    const bool dio = cfg_.source == UpsSource::DioDryContact;
    bool good = now >= lastNow_ && r.source == cfg_.source && r.qualityGood && r.sampledMonoMs <= now &&
                now - r.sampledMonoMs <= cfg_.maxAgeMs && (!sample_ || r.sampledMonoMs >= *sample_);
    if (sample_ && good && r.sampledMonoMs - *sample_ > cfg_.maxAgeMs) {
        stableSince_.reset();
        candidate_ = accepted_ = -1;
        lowSince_.reset();
    }
    lastNow_ = now;
    health_.allowNewDispatch = false;
    health_.telemetryMeasured = good && !dio;
    health_.remainingSeconds = health_.telemetryMeasured ? r.remainingSeconds : std::nullopt;
    health_.bypass = health_.telemetryMeasured ? std::optional<bool>(r.bypass) : std::nullopt;
    if (good)
        sample_ = r.sampledMonoMs;
    if (!latched_ && (existsOrUncertain(path_) || existsOrUncertain(path_ + ".pending"))) {
        latched_ = restarted_ = true;
        health_.watchdogBlocked = true;
    }
    if (!good) {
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
    if (battery && !outage_)
        outage_ = now;
    health_.outageSeconds = outage_ && good && now >= *outage_
                                ? std::optional<std::uint64_t>((now - *outage_) / 1000)
                                : std::nullopt;
    const bool critical =
        (battery || low) && health_.remainingSeconds && *health_.remainingSeconds <= cfg_.criticalSeconds;
    const bool expired = dio && battery && cfg_.conservativeBudgetSeconds && health_.outageSeconds &&
                         *health_.outageSeconds >= cfg_.conservativeBudgetSeconds;
    if (latched_) {
        if (restarted_) {
            health_.state = UpsState::RecoveryBlocked;
            health_.reason = stableMains ? UpsReason::AwaitRevalidation : UpsReason::RetainedLatch;
        } else
            progressShutdown(peerLow && !*peerLow, critical || expired, now);
        return health_;
    }
    if (!good || accepted_ < 0) {
        health_.state = UpsState::InputLost;
        health_.reason = good ? UpsReason::Debouncing : UpsReason::NoSample;
        return health_;
    }
    if (low && !lowSince_)
        lowSince_ = now;
    if (!low)
        lowSince_.reset();
    if (critical || expired || (low && (peerLow.value_or(false) || now - *lowSince_ >= cfg_.lowHoldMs))) {
        trigger_ = low && peerLow.value_or(false) ? UpsReason::DualLow
                   : critical                     ? UpsReason::RuntimeCritical
                   : expired                      ? UpsReason::EstimateExpired
                                                  : UpsReason::Low;
        latched_ = true;
        progressShutdown(peerLow && !*peerLow, critical || expired, now);
    } else if (low) {
        health_.state = UpsState::LowBattery;
        health_.reason = UpsReason::Low;
    } else if (battery) {
        health_.state = UpsState::OnBattery;
        health_.reason = UpsReason::MainsLost;
    } else {
        health_.state = UpsState::Normal;
        health_.reason = UpsReason::None;
        health_.allowNewDispatch = stableMains;
        outage_.reset();
        health_.outageSeconds = 0;
    }
    return health_;
}
bool StationUps::recover(const UpsRevalidation &v, std::uint64_t now, std::uint64_t confirmed) {
    if (!latched_ || !health_.watchdogBlocked || !stableSince_ || now < lastNow_ || !sample_ ||
        now < *sample_ || now - *sample_ > cfg_.maxAgeMs || *sample_ < *stableSince_ || confirmed > now ||
        confirmed < *stableSince_ || confirmed - *stableSince_ < cfg_.stableMainsMs ||
        *sample_ - *stableSince_ < cfg_.stableMainsMs || !v.time || !v.lan || !v.interlocks ||
        !v.writeAuthority)
        return false;
    try {
        if (!actions_.retireOldAuthority || !actions_.retireOldAuthority())
            return false;
    } catch (const std::exception &) {
        return false;
    }
    if (!changeLatch(path_, {})) {
        health_.reason = UpsReason::LatchIo;
        return false;
    }
    latched_ = restarted_ = expedited_ = localOnly_ = false;
    stage_ = 0;
    lowSince_.reset();
    outage_.reset();
    health_.watchdogBlocked = false;
    health_.state = UpsState::Normal;
    health_.reason = UpsReason::None;
    health_.allowNewDispatch = true;
    health_.outageSeconds = 0;
    return true;
}
const char *name(UpsState s) {
#define S(x)                                                                                                   \
    case UpsState::x:                                                                                          \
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
#define R(x)                                                                                                   \
    case UpsReason::x:                                                                                         \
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
        R(LatchIo);
        R(ActionFailed);
        R(AwaitRevalidation);
    default:
        return "NoSample";
    }
#undef R
}
} // namespace edge_gateway
