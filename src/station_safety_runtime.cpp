#include "edge_gateway/station_safety_runtime.hpp"
#include "maintenance_v2/v2_crypto.hpp"
#include "maintenance_v2/v2_files.hpp"
#include "maintenance_v2/v2_process.hpp"
#include <algorithm>
#include <atomic>
#include <chrono>
#include <filesystem>
#include <fstream>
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
// Fixed small root-provisioned records. Never follow a symlink or read a pipe/device; reject trailing fields.
std::string record(const char *path) {
#ifdef __linux__
    std::filesystem::path p(path);
    struct stat st{};
    for (auto d = p.parent_path();; d = d.parent_path()) {
        if (lstat(d.c_str(), &st) || !S_ISDIR(st.st_mode) || st.st_uid || (st.st_mode & 0022))
            return {};
        if (d == d.root_path())
            break;
    }
    int fd = open(path, O_RDONLY | O_NONBLOCK | O_NOFOLLOW | O_CLOEXEC);
    if (fd < 0)
        return {};
    char buf[2049];
    ssize_t n = -1;
    if (!fstat(fd, &st) && S_ISREG(st.st_mode) && !st.st_uid && !(st.st_mode & 0022) && st.st_size > 0 &&
        st.st_size < 2049) {
        n = read(fd, buf, sizeof buf);
        if (n != st.st_size)
            n = -1;
    }
    close(fd);
    return n > 0 ? std::string(buf, n) : std::string();
#else
    (void)path;
    return {};
#endif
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
bool readProfile(const Binding &b, const std::string &approvedDigest, DualLanConfig &net, UpsConfig &ups) {
    if (approvedDigest.empty())
        return false;
    auto bytes = record("/opt/modbus-gateway/config/runtime/station/safety-profile.conf");
    if (bytes.empty() || maintenance_v2::Crypto::instance().sha256Hex(bytes) != approvedDigest)
        return false;
    std::istringstream s(bytes);
    std::string k, node, mode, source;
    std::uint64_t gen;
    unsigned n;
    if (!(s >> k >> node >> gen >> mode >> net.bond) || k != "SITE1" || node != b.node || gen != b.generation)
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
    if (!(s >> source >> ups.debounceMs >> ups.maxAgeMs >> ups.lowHoldMs >> ups.stableMainsMs >>
          ups.conservativeBudgetSeconds >> ups.criticalSeconds) ||
        !finished(s))
        return false;
    if (source == "DioDryContact")
        ups.source = UpsSource::DioDryContact;
    else if (source == "ModbusReadOnly")
        ups.source = UpsSource::ModbusReadOnly;
    else if (source == "SnmpV3ReadOnly")
        ups.source = UpsSource::SnmpV3ReadOnly;
    else
        return false;
    return validDualLanConfig(net) && ups.maxAgeMs > 0 && ups.maxAgeMs <= 5000 && ups.debounceMs <= 10000 &&
           ups.stableMainsMs > 0 && ups.stableMainsMs <= 3600000 && ups.lowHoldMs <= 60000 &&
           ups.conservativeBudgetSeconds <= 86400 && ups.criticalSeconds <= 3600;
}
// Fixed local SOCK_SEQPACKET capability, not a remote command channel. The site's approved executor
// owns the safe device recipe / journal and OS hook. No shell, addresses, setpoints or replay queue.
std::string latchRecord() {
    auto s = record(stationUpsLatch);
    return !s.empty() ? s : record(stationUpsIntent);
}
bool action(const char *step) {
#ifdef __linux__
    std::string latch = latchRecord();
    if (latch.empty() || latch.size() > 160)
        return false;
    sockaddr_un a{};
    a.sun_family = AF_UNIX;
    constexpr char endpoint[] = "/run/gateway-station/safety-actions.sock";
    std::copy_n(endpoint, sizeof endpoint, a.sun_path);
    int fd = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    if (fd < 0)
        return false;
    ucred cred{};
    socklen_t len = sizeof cred;
    auto msg = std::string(step) + " " + latch;
    char reply[8];
    pollfd p{fd, POLLIN, 0};
    bool ok = connect(fd, reinterpret_cast<const sockaddr *>(&a), sizeof a) == 0 &&
              !getsockopt(fd, SOL_SOCKET, SO_PEERCRED, &cred, &len) && cred.uid == 0 &&
              send(fd, msg.data(), msg.size(), MSG_NOSIGNAL) == ssize_t(msg.size()) && poll(&p, 1, 250) == 1 &&
              recv(fd, reply, sizeof reply, MSG_TRUNC) == 3 && std::string(reply, 3) == "OK\n";
    close(fd);
    return ok;
#else
    (void)step;
    return false;
#endif
}
bool markerExists(const char *p) {
    std::error_code ec;
    auto st = std::filesystem::symlink_status(p, ec);
    return (ec && ec != std::errc::no_such_file_or_directory) ||
           st.type() != std::filesystem::file_type::not_found;
}
} // namespace
struct StationSafetyRuntime::Impl {
    Binding binding;
    DualLanConfig net;
    UpsConfig cfg;
    mutable std::mutex mutex;
    StationSafetyHealth status;
    std::atomic<bool> stop{false};
    std::thread nt, ut;
    std::uint64_t netAt = 0, netUntil = 0, upsAt = 0;
    std::unique_ptr<maintenance_v2::FileLock> owner;
    Impl(std::string n, std::uint64_t g, const std::string &digest) : binding{std::move(n), {}, g} {
        std::ifstream boot("/proc/sys/kernel/random/boot_id");
        boot >> binding.boot;
        if (binding.boot.empty() || !readProfile(binding, digest, net, cfg))
            return;
        owner =
            std::make_unique<maintenance_v2::FileLock>("/opt/modbus-gateway/data/station-safety.owner", false);
        if (!owner->locked())
            return;
        nt = std::thread([this] { networkLoop(); });
        try {
            ut = std::thread([this] { upsLoop(); });
        } catch (...) {
            stop = true;
            nt.join();
            throw;
        }
    }
    ~Impl() {
        stop = true;
        if (nt.joinable())
            nt.join();
        if (ut.joinable())
            ut.join();
    }
    void networkLoop() {
        StationDualLan state(net);
        while (!stop) {
            auto start = mono();
            std::array<std::uint64_t, 2> observed{};
            auto observation = readLinuxDualLan(net, [&](const LanMember &m) {
                const char *path =
                    m.interface == net.members[0].interface ? "/run/gateway-station/lan-a.sample"
                                                            : "/run/gateway-station/lan-b.sample";
                std::istringstream s(record(path));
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
            auto h = state.observe(observation, mono());
            {
                std::lock_guard<std::mutex> l(mutex);
                status.network = h;
                netAt = start;
                netUntil =
                    h.active == LanPath::None ? start + 1000 : observed[h.active == LanPath::A ? 0 : 1] + 1000;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
        }
    }
    void upsLoop() {
        ShutdownActions hooks{
            [](bool handover, bool fast) {
                return action(fast       ? "LOCAL_SAFE_FAST"
                              : handover ? "CONTROLLED_HANDOVER_OR_LOCAL_SAFE"
                                         : "LOCAL_SAFE");
            },
            [](bool fast) {
                return action(fast ? "PERSIST_PENDING_SOE_BOUNDED_FAST" : "PERSIST_PENDING_SOE_BOUNDED");
            },
            [] { return action("STOP_APPLICATIONS"); }, [] { return action("REQUEST_OS_SHUTDOWN"); },
            [] {
                // Cancel the old physical admission generation AND maintenance permits before removing the
                // fence.
                if (!action("RETIRE_OLD_COMMANDS_AND_PERMITS"))
                    return false;
                auto r = maintenance_v2::runCommand({"/usr/bin/python3", "-I", "-B",
                                                     "/opt/modbus-gateway/bin/runtime-upgrade-guard.py",
                                                     "station-inhibit", "/opt/modbus-gateway"},
                                                    3000, 1024, {}, true);
                return r.exitCode == 0 && !r.timedOut;
            }};
        StationUps ups(cfg, stationUpsLatch, binding.boot, hooks);
        while (!stop) {
            auto now = mono();
            UpsReading r;
            r.source = cfg.source;
            std::optional<bool> peer;
            std::istringstream s(record("/run/gateway-station/ups.sample"));
            std::string source;
            int mains, bypass, low, quality, remaining, peerFlag;
            auto expected = cfg.source == UpsSource::DioDryContact    ? "DioDryContact"
                            : cfg.source == UpsSource::ModbusReadOnly ? "ModbusReadOnly"
                                                                      : "SnmpV3ReadOnly";
            if (binding.sample(s, "UPS1", r.sampledMonoMs, now, cfg.maxAgeMs) &&
                (s >> source >> quality >> mains >> bypass >> low >> remaining >> peerFlag) && finished(s) &&
                source == expected && bit(quality) && bit(mains) && bit(low) && bit(bypass) &&
                remaining >= -1 && peerFlag >= -1 && peerFlag <= 1) {
                r.qualityGood = quality;
                r.mains = mains;
                r.bypass = bypass;
                r.low = low;
                if (remaining >= 0)
                    r.remainingSeconds = remaining;
                if (peerFlag >= 0)
                    peer = bool(peerFlag);
            }
            ups.observe(r, peer, now);
            bool lanValid = false;
            {
                std::lock_guard<std::mutex> guard(mutex);
                lanValid =
                    status.network.allowNewCommands && netAt <= now && now - netAt <= 1000 && now <= netUntil;
            }
            if (ups.health().watchdogBlocked) { // one fresh explicit revalidation bound to this exact shutdown
                                                // and stable mains window
                std::istringstream permit(record("/run/gateway-station/ups.revalidate"));
                std::uint64_t issued;
                std::string id, reason;
                std::uint64_t event;
                int t, l, i, w;
                if (binding.sample(permit, "RESTORE1", issued, now, cfg.maxAgeMs) &&
                    (permit >> id >> reason >> event >> t >> l >> i >> w) && finished(permit) &&
                    latchRecord() == "UPS1 " + id + " " + reason + " " + std::to_string(event) + "\n")
                    ups.recover({t == 1, l == 1 && lanValid, i == 1, w == 1}, now, issued);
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
StationSafetyRuntime::StationSafetyRuntime(std::string n, std::uint64_t g, const std::string &digest)
    : impl_(new Impl(std::move(n), g, digest)) {}
StationSafetyRuntime::~StationSafetyRuntime() = default;
StationSafetyHealth StationSafetyRuntime::snapshot() const {
    auto now = mono();
    std::lock_guard<std::mutex> l(impl_->mutex);
    auto h = impl_->status;
    if (!impl_->netAt || now - impl_->netAt > 1000 || now > impl_->netUntil)
        h.network = LanHealth{};
    if (!impl_->upsAt || now - impl_->upsAt > impl_->cfg.maxAgeMs) {
        if (h.ups.state != UpsState::OrderedShutdown && h.ups.state != UpsState::RecoveryBlocked)
            h.ups = UpsHealth{};
        h.ups.telemetryMeasured = false;
        h.ups.outageSeconds.reset();
        h.ups.remainingSeconds.reset();
        h.ups.bypass.reset();
    }
    if ((markerExists(stationUpsLatch) || markerExists(stationUpsIntent)) && !h.ups.watchdogBlocked) {
        h.ups = UpsHealth{};
        h.ups.state = UpsState::RecoveryBlocked;
        h.ups.reason = UpsReason::RetainedLatch;
        h.ups.watchdogBlocked = true;
    }
    return h;
}
} // namespace edge_gateway
