#include "edge_gateway/station_safety_runtime.hpp"
#include "maintenance_v2/v2_crypto.hpp"
#include "maintenance_v2/v2_files.hpp"
#include "maintenance_v2/v2_process.hpp"
#include <algorithm>
#include <atomic>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <vector>
#include <sstream>
#include <thread>
#ifdef __linux__
#include <fcntl.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>
#endif
namespace edge_gateway {
namespace {
using Clock = std::chrono::steady_clock;
std::uint64_t mono() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now().time_since_epoch()).count();
}
bool finished(std::istream &s) {
    std::string extra;
    return s && !(s >> extra);
}
bool bit(int n) { return n == 0 || n == 1; }
struct Binding {
    std::string node, boot;
    std::uint64_t generation;
    bool sample(std::istream &s, const char *schema, std::uint64_t &t, std::uint64_t now,
                unsigned maxAge) const {
        std::string k, n, b;
        std::uint64_t g;
        return (s >> k >> n >> g >> b >> t) && k == schema && n == node && g == generation && b == boot &&
               t <= now && now - t <= maxAge;
    }
};
bool readProfile(const Binding &b, const std::string &approvedDigest, DualLanConfig &net, UpsConfig &ups,
                 bool &upsBound) {
    if (approvedDigest.empty())
        return false;
    auto bytes = StationDirectory("/opt/modbus-gateway/config/runtime/station").read("safety-profile.conf");
    if (bytes.empty() || maintenance_v2::Crypto::instance().sha256Hex(bytes) != approvedDigest)
        return false;
    std::istringstream s(bytes);
    std::string k, node, mode, source;
    std::uint64_t gen;
    unsigned n;
    if (!(s >> k >> node >> gen >> mode >> net.bond) || k != "SITE1" || node != b.node || gen != b.generation)
        return false;
    // SITE1 has a fixed seven-token UPS suffix. Validate it before interpreting LAN topology.
    std::istringstream tokens(bytes);
    const std::vector<std::string> parts{std::istream_iterator<std::string>(tokens), {}};
    if (parts.size() < 12)
        return false;
    std::string suffix;
    for (auto it = parts.end() - 7; it != parts.end(); ++it)
        suffix += *it + " ";
    std::istringstream input(suffix);
    if (!(input >> source >> ups.debounceMs >> ups.maxAgeMs >> ups.lowHoldMs >> ups.stableMainsMs >>
          ups.conservativeBudgetSeconds >> ups.criticalSeconds) ||
        !finished(input))
        return false;
    if (source == "DioDryContact")
        ups.source = UpsSource::DioDryContact;
    else if (source == "ModbusReadOnly")
        ups.source = UpsSource::ModbusReadOnly;
    else if (source == "SnmpV3ReadOnly")
        ups.source = UpsSource::SnmpV3ReadOnly;
    else
        return false;
    upsBound = ups.maxAgeMs > 0 && ups.maxAgeMs <= 5000 && ups.debounceMs <= 10000 &&
           ups.stableMainsMs > 0 && ups.stableMainsMs <= 3600000 && ups.lowHoldMs <= 60000 &&
           ups.conservativeBudgetSeconds <= 86400 && ups.criticalSeconds <= 3600;
    if (!upsBound)
        return false;
    if (mode == "IndependentAB" && net.bond == "-") {
        net.mode = LanMode::IndependentAB;
        net.bond.clear();
    } else if (mode == "ActiveBackupBonding")
        net.mode = LanMode::ActiveBackupBonding;
    else
        return false;
    for (auto &m : net.members)
        if (!(s >> m.interface >> m.switchId >> m.powerDomain >> m.addressCidr >> m.peer))
            return false;
    if (!(s >> n) || n > 8)
        return false;
    while (n--) {
        std::string d, g;
        if (!(s >> d >> g) || !net.allowedDefaults.emplace(d, g).second)
            return false;
    }
    return parts.size() == 23 + 2 * net.allowedDefaults.size() && validDualLanConfig(net);
}
// Fixed local SOCK_SEQPACKET capability, not a remote command channel. The site's approved executor
// owns the safe device recipe / journal and OS hook. No shell, addresses, setpoints or replay queue.
std::string executorReply(const std::string &step, const std::string &event) {
#ifdef __linux__
    if (event.empty())
        return {};
    sockaddr_un a{};
    a.sun_family = AF_UNIX;
    constexpr char endpoint[] = "/run/gateway-station/safety-actions.sock";
    std::copy_n(endpoint, sizeof endpoint, a.sun_path);
    int fd = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    if (fd < 0)
        return {};
    ucred cred{};
    socklen_t len = sizeof cred;
    auto msg = std::string(step) + " " + event;
    char reply[16];
    pollfd p{fd, POLLIN, 0};
    bool ok = connect(fd, reinterpret_cast<const sockaddr *>(&a), sizeof a) == 0 &&
              !getsockopt(fd, SOL_SOCKET, SO_PEERCRED, &cred, &len) && cred.uid == 0 &&
              send(fd, msg.data(), msg.size(), MSG_NOSIGNAL) == ssize_t(msg.size()) &&
              poll(&p, 1, 250) == 1;
    auto count = ok ? recv(fd, reply, sizeof reply, MSG_TRUNC) : -1;
    close(fd);
    return count > 0 && count <= ssize_t(sizeof reply) ? std::string(reply, count) : std::string{};
#else
    (void)step;
    (void)event;
    return {};
#endif
}
bool action(const char *step, const std::string &event) {
    return executorReply(step, event) == "OK\n";
}
} // namespace
struct StationSafetyRuntime::Impl {
    Binding binding;
    DualLanConfig net;
    UpsConfig cfg;
    bool upsBound = false;
    mutable std::mutex mutex;
    StationSafetyHealth status;
    std::atomic<bool> stop{false};
    std::thread nt, ut;
    std::uint64_t netAt = 0, netUntil = 0, upsAt = 0;
    std::shared_ptr<UpsLatchStore> store;
    StationDirectory live{stationUpsRunDirectory, false, true};
    struct Owner {
        int fd = -1;
        ~Owner() {
#ifdef __linux__
            if (fd >= 0)
                close(fd);
#endif
        }
    } owner;
    Impl(std::string n, std::uint64_t g, const std::string &digest) : binding{std::move(n), {}, g} {
        std::ifstream boot("/proc/sys/kernel/random/boot_id");
        boot >> binding.boot;
        store = std::make_shared<UpsLatchStore>(stationUpsLatch, binding.boot);
        status.ups.watchdogBlocked = true;
        if (!validUpsBoot(binding.boot))
            return;
        bool valid = false;
        try {
            valid = readProfile(binding, digest, net, cfg, upsBound);
        } catch (const std::exception &) {
            // Crypto/profile unavailability never disables the independent local emergency path.
        }
        if (!valid) {
            if (!upsBound) {
                cfg = UpsConfig{}; // never consume thresholds or routes from unverified bytes
                cfg.lowHoldMs = 0;
            }
            cfg.diagnosticOnly = true;
            status.network.state = LanState::Blocked;
            status.network.reason = LanReason::InvalidTopology;
        }
        // Volatile ownership is independent of the persistent media: a data failure must not disable
        // emergency sampling.
        owner.fd = live.lock("station-safety.owner", true);
        if (owner.fd < 0)
            return;
        ut = std::thread([this] { upsLoop(); });
        if (valid) {
            try {
                nt = std::thread([this] { networkLoop(); });
            } catch (const std::system_error &) {
                // LAN stays unavailable. Keep the independent UPS thread alive.
            }
        }
    }
    ~Impl() {
        stop = true;
        if (nt.joinable())
            nt.join();
        if (ut.joinable())
            ut.join();
    }
    LanObservation networkObservation(std::array<std::uint64_t, 2> &observed) const {
        return readLinuxDualLan(net, [&](const LanMember &m) {
            const char *path = m.interface == net.members[0].interface ? "lan-a.sample" : "lan-b.sample";
            std::istringstream s(live.read(path));
            std::uint64_t t;
            std::string dev, sw, peer;
            int good, responded;
            LanBusinessSample v;
            if (!binding.sample(s, "LAN1", t, mono(), 1000) ||
                !(s >> dev >> sw >> peer >> good >> responded >> v.lossPermille >> v.latencyMs) ||
                !finished(s) || dev != m.interface || sw != m.switchId || peer != m.peer || !bit(good) ||
                !bit(responded))
                return LanBusinessSample{};
            observed[m.interface == net.members[0].interface ? 0 : 1] = t;
            v.switchPath = good;
            v.peerResponded = responded;
            return v;
        });
    }
    void networkLoop() {
        StationDualLan state(net);
        while (!stop) {
            auto start = mono();
            std::array<std::uint64_t, 2> observed{};
            auto observation = networkObservation(observed);
            auto h = state.observe(observation, mono());
            {
                std::lock_guard<std::mutex> l(mutex);
                status.network = h;
                netAt = start;
                netUntil = h.active == LanPath::None ? start + 1000
                                                     : observed[h.active == LanPath::A ? 0 : 1] + 1000;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
        }
    }
    UpsReading reading(std::uint64_t now, std::optional<bool> &peer) const {
        UpsReading r;
        r.source = cfg.source;

        std::istringstream s(live.read("ups.sample"));
        std::string source;
        int mains, bypass, low, quality, remaining, peerFlag;
        auto expected = cfg.source == UpsSource::DioDryContact    ? "DioDryContact"
                        : cfg.source == UpsSource::ModbusReadOnly ? "ModbusReadOnly"
                                                                  : "SnmpV3ReadOnly";
        if (binding.sample(s, "UPS1", r.sampledMonoMs, now, cfg.maxAgeMs) &&
            (s >> source >> quality >> mains >> bypass >> low >> remaining >> peerFlag) && finished(s) &&
            (source == expected || (!upsBound && (source == "ModbusReadOnly" || source == "SnmpV3ReadOnly"))) &&
            bit(quality) && bit(mains) && bit(low) && bit(bypass) && remaining >= -1 &&
            peerFlag >= -1 && peerFlag <= 1) {
            if (cfg.diagnosticOnly) {
                if (source == "ModbusReadOnly") r.source = UpsSource::ModbusReadOnly;
                if (source == "SnmpV3ReadOnly") r.source = UpsSource::SnmpV3ReadOnly;
                peerFlag = -1;
            }
            r.qualityGood = quality;
            r.mains = mains;
            r.bypass = bypass;
            r.low = low;
            if (remaining >= 0)
                r.remainingSeconds = remaining;
            if (peerFlag >= 0)
                peer = bool(peerFlag);
        }
        return r;
    }
    bool lanHealthy(std::uint64_t now) const {
        std::lock_guard<std::mutex> guard(mutex);
        return status.network.allowNewCommands && netAt <= now && now - netAt <= 1000 && now <= netUntil;
    }
    bool proof(const std::string &event, std::uint64_t now, std::uint64_t &issued) const {
        std::istringstream permit(live.read("ups.revalidate"));
        std::string id, reason;
        std::uint64_t tick;
        int t, l, i, w;
        return binding.sample(permit, "RESTORE1", issued, now, cfg.maxAgeMs) &&
               (permit >> id >> reason >> tick >> t >> l >> i >> w) && finished(permit) && t == 1 && l == 1 &&
               i == 1 && w == 1 && event == "UPS1 " + id + " " + reason + " " + std::to_string(tick) + "\n" &&
               lanHealthy(now);
    }
    void upsLoop() {
        StationUps *machine = nullptr;
        std::uint64_t readyUntil = 0;
        auto request = [&](const char *step) { return action(step, machine->eventRecord()); };
        ShutdownActions hooks{
            [&](bool handover, bool fast) {
                return request(fast       ? "LOCAL_SAFE_FAST"
                               : handover ? "CONTROLLED_HANDOVER_OR_LOCAL_SAFE"
                                          : "LOCAL_SAFE");
            },
            [&](bool fast) {
                return request(fast ? "PERSIST_PENDING_SOE_BOUNDED_FAST" : "PERSIST_PENDING_SOE_BOUNDED");
            },
            [&] { return request("STOP_APPLICATIONS"); },
            [&] { return request("REQUEST_OS_SHUTDOWN"); },
            [&] {
                if (!request("RETIRE_OLD_COMMANDS_AND_PERMITS"))
                    return false;
                auto r = maintenance_v2::runCommand({"/usr/bin/python3", "-I", "-B",
                                                     "/opt/modbus-gateway/bin/runtime-upgrade-guard.py",
                                                     "station-inhibit", "/opt/modbus-gateway"},
                                                    3000, 1024, {}, true);
                return r.exitCode == 0 && !r.timedOut;
            },
            [&] { return request("CONFIRM_CANCELLED_AND_QUIESCENT"); },
            [&] {
                // Read-only liveness, not an action. A stale socket pathname is not an acknowledgement.
                const auto at = mono();
                if (!lanHealthy(at))
                    return false;
                if (at >= readyUntil) {
                    if (!action("CHECK_READY", binding.boot + "\n"))
                        return false;
                    readyUntil = at + 500;
                }
                return lanHealthy(mono());
            },
            [&](unsigned stage) {
                const auto reply = executorReply("CHECK_STEP_" + std::to_string(stage), machine->eventRecord());
                if (reply == "DONE\n") return StepStatus::Done;
                if (reply == "PENDING\n") return StepStatus::Pending;
                if (reply == "CANCELLED\n") return StepStatus::Cancelled;
                return StepStatus::Unknown;
            }};
        StationUps ups(cfg, store, binding.boot, hooks);
        machine = &ups;
        while (!stop) {
            auto now = mono();
            std::optional<bool> peer;
            auto r = reading(now, peer);
            ups.observe(r, peer, now);
            std::uint64_t issued = 0;
            const auto event = ups.eventRecord();
            if (!event.empty() && r.qualityGood && r.mains && !r.low && proof(event, now, issued)) {
                ups.recover({true, true, true, true}, now, issued, [&] {
                    // Inside the exclusive clear lock, after both slow acknowledgements. Any changed
                    // sample requires a new poll through debounce/stability; never backdate proof.
                    // Do not rely solely on the last periodic snapshot: re-read kernel topology,
                    // routing, carrier and the path-specific business evidence after retirement.
                    std::array<std::uint64_t, 2> sampled{};
                    auto start = mono();
                    auto observation = networkObservation(sampled);
                    StationDualLan reader(net);
                    auto current = reader.observe(observation, mono());
                    if (!current.allowNewCommands || current.active == LanPath::None)
                        return false;
                    auto pathAt = sampled[current.active == LanPath::A ? 0 : 1];
                    auto at = mono();
                    std::uint64_t again = 0;
                    std::optional<bool> ignored;
                    auto latest = reading(at, ignored);
                    if (!latest.qualityGood || !latest.mains || latest.low ||
                        latest.sampledMonoMs != r.sampledMonoMs || !proof(event, at, again) ||
                        again != issued)
                        return false;
                    auto end = mono();
                    return end >= at && end >= start && end - start <= 1000 && end >= pathAt &&
                           end - pathAt <= 1000 && end - latest.sampledMonoMs <= cfg.maxAgeMs &&
                           end - issued <= cfg.maxAgeMs && lanHealthy(end);
                });
            }
            {
                std::lock_guard<std::mutex> l(mutex);
                status.ups = ups.health();
                upsAt = r.sampledMonoMs;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
        }
    }
};
StationSafetyRuntime::StationSafetyRuntime(std::string n, std::uint64_t g, const std::string &digest,
                                           std::shared_ptr<const StationAgcReadModel> dispatch)
    : dispatch_(std::move(dispatch)), impl_(new Impl(std::move(n), g, digest)) {}
StationSafetyRuntime::~StationSafetyRuntime() = default;
StationSafetyHealth StationSafetyRuntime::snapshot() const {
    // Recovery checks LAN under mutex while holding the UPS order lock. Never invert that order.
    const auto marker = impl_->store->inspect();
    auto now = mono();
    std::lock_guard<std::mutex> l(impl_->mutex);
    auto h = impl_->status;
    if (dispatch_) h.stationAgcAvc = dispatch_->diagnosticSnapshot();
    if (!impl_->cfg.diagnosticOnly && (!impl_->netAt || now - impl_->netAt > 1000 || now > impl_->netUntil))
        h.network = LanHealth{};
    if (!impl_->upsAt || now - impl_->upsAt > impl_->cfg.maxAgeMs) {
        if (h.ups.state != UpsState::OrderedShutdown && h.ups.state != UpsState::RecoveryBlocked)
            h.ups = UpsHealth{};
        h.ups.watchdogBlocked = true;
        h.ups.telemetryMeasured = false;
        h.ups.outageSeconds.reset();
        h.ups.outageTimingBasis = OutageTiming::Unknown;
        h.ups.remainingSeconds.reset();
        h.ups.bypass.reset();
    }
    if (marker.state != LatchState::Absent && !h.ups.watchdogBlocked) {
        h.ups = UpsHealth{};
        h.ups.state = UpsState::RecoveryBlocked;
        h.ups.reason = marker.state == LatchState::Invalid     ? UpsReason::InvalidLatch
                       : marker.state == LatchState::Unavailable ? UpsReason::LatchIo
                                                                 : UpsReason::RetainedLatch;
        h.ups.watchdogBlocked = true;
    }
    return h;
}
} // namespace edge_gateway
