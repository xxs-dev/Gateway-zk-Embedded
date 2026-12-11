#include "station_time_witness.hpp"
#ifdef __linux__
#include "edge_gateway/station_atomic_sample_ring.hpp"
#include "maintenance_v2/v2_process.hpp"
#include <algorithm>
#include <chrono>
#include <cmath>
#include <fcntl.h>
#include <sstream>
#include <stdexcept>
#include <sys/file.h>
#include <sys/stat.h>
#include <sys/timerfd.h>
#include <thread>
#include <unistd.h>
namespace edge_gateway {
namespace {
struct Fd {
    int value;
    ~Fd() {
        if (value >= 0)
            close(value);
    }
};
constexpr std::int64_t heartbeatLease = 80, hardwareLease = 950;
std::string record(const std::string &path, unsigned owner) {
    Fd f{open(path.c_str(), O_RDONLY | O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK)};
    struct stat st{};
    char buf[256];
    if (f.value < 0 || fstat(f.value, &st) < 0 || !S_ISREG(st.st_mode) || st.st_uid != owner ||
        (st.st_mode & 0022) || st.st_size <= 0 || st.st_size >= static_cast<off_t>(sizeof(buf)) ||
        read(f.value, buf, sizeof(buf)) != st.st_size)
        return {};
    return {buf, static_cast<size_t>(st.st_size)};
}
bool validBeat(std::int64_t beat, std::int64_t now, std::int64_t ttl) {
    return beat >= 0 && beat <= now && now - beat < ttl && beat < INT64_MAX - ttl;
}
StationEventWatermark parse(const std::string &text, const std::string &prefix, std::int64_t now, bool hardware) {
    StationEventWatermark m;
    std::int64_t beat = -1;
    int healthy = 0;
    if (text.compare(0, prefix.size(), prefix) ||
        text.find_first_not_of("0123456789 \t\n", prefix.size()) != text.npos)
        return {};
    std::istringstream in(text.substr(prefix.size()));
    std::string tail;
    if (!(in >> m.collector >> m.seq >> m.step >> m.switched >> beat) || !m.collector || !m.seq)
        return {};
    if (hardware) {
        m.healthy = validBeat(beat, now, hardwareLease);
        if (m.healthy)
            m.proofUntil = beat + hardwareLease;
    } else {
        if (!(in >> m.proofUntil >> healthy))
            return {};
        m.healthy = healthy == 1 && validBeat(beat, now, heartbeatLease) && m.proofUntil > now &&
                    m.proofUntil <= beat + heartbeatLease;
    }
    if (in >> tail)
        return {};
    return m;
}
void publish(const std::string &path, const StationEventWatermark &m, std::int64_t beat) {
    const auto data = "STW1 " + std::to_string(m.collector) + " " + std::to_string(m.seq) + " " +
                      std::to_string(m.step) + " " + std::to_string(m.switched) + " " + std::to_string(beat) +
                      " " + std::to_string(m.proofUntil) + " " + (m.healthy ? "1\n" : "0\n");
    auto tmp = path + ".XXXXXX";
    Fd file{mkstemp(tmp.data())};
    if (file.value < 0)
        throw std::runtime_error("cannot create witness snapshot");
    if (write(file.value, data.data(), data.size()) != static_cast<ssize_t>(data.size()) ||
        rename(tmp.c_str(), path.c_str()) < 0) {
        unlink(tmp.c_str());
        throw std::runtime_error("cannot commit witness snapshot");
    }
}
void increment(std::uint64_t &n, std::uint64_t by = 1) {
    if (UINT64_MAX - n < by)
        throw std::runtime_error("witness counter exhausted");
    n += by;
}
class WallEvents {
    Fd timer_{timerfd_create(CLOCK_REALTIME, TFD_NONBLOCK | TFD_CLOEXEC)};
    void arm() {
        itimerspec spec{};
        if (timer_.value < 0 || clock_gettime(CLOCK_REALTIME, &spec.it_value) < 0)
            throw std::runtime_error("no wall step witness");
        spec.it_value.tv_sec += 86400;
        spec.it_interval.tv_sec = 86400; // keep cancellation armed across ordinary timer expirations
        if (timerfd_settime(timer_.value, TFD_TIMER_ABSTIME | TFD_TIMER_CANCEL_ON_SET, &spec, nullptr) < 0)
            throw std::runtime_error("cannot arm wall step witness");
    }

  public:
    WallEvents() { arm(); }
    bool changed() {
        std::uint64_t count;
        auto rc = read(timer_.value, &count, sizeof(count));
        if ((rc == sizeof(count) && count > 0) || (rc < 0 && errno == EAGAIN))
            return false; // normal periodic tick is not a wall-clock discontinuity
        if (rc < 0 && errno != ECANCELED)
            throw std::runtime_error("lost wall step witness");
        arm();
        return true;
    }
};
std::string query(std::vector<std::string> args) {
    auto r = maintenance_v2::runCommand(args, 120, 16384, {}, true);
    return r.exitCode == 0 && !r.timedOut && r.output.size() < 16384 ? r.output : std::string{};
}
struct Source {
    std::string ref, gm;
    std::uint32_t gmGeneration = 0;
    double offset = 0;
    bool good = false;
};
Source selection(const StationWitnessPaths &p) {
    StationLinuxEvidence e;
    Source s;
    e.sources = query({p.chronyc, "-n", "-h", "/run/chrony/chronyd.sock", "sources"});
    e.tracking = query({p.chronyc, "-n", "-h", "/run/chrony/chronyd.sock", "tracking"});
    e.pmc = query({p.pmc, "-u", "-b", "0", "-s", "/run/ptp4lro", "GET PORT_DATA_SET", "GET TIME_STATUS_NP"});
    std::string a, b, line;
    std::istringstream sources(e.sources), ptp(e.pmc);
    while (std::getline(sources, line)) {
        std::istringstream row(line);
        if (row >> a >> b && a == "#*")
            s.ref = b;
    }
    while (std::getline(ptp, line)) {
        std::istringstream row(line);
        if (row >> a >> b && a == "gmIdentity")
            s.gm = b;
    }
    auto o = parseStationLinuxEvidence(e, {s.ref, s.gm});
    s.offset = o.offsetMs;
    s.gmGeneration = o.gmTimeBaseIndicator;
    s.good = o.phcChainTrusted && o.sourceLocked && o.sourceAuthorized && std::isfinite(s.offset);
    return s;
}
} // namespace
StationEventWatermark readStationWitness(const std::string &path, std::int64_t now, unsigned owner) {
    return parse(record(path, owner), "STW1 ", now, false);
}
void runStationTimeWitness(const StationWitnessPaths &p, const std::function<bool()> &running) {
    Fd lease{open((p.output + ".owner").c_str(), O_RDWR | O_NOFOLLOW | O_CLOEXEC | O_CREAT, 0600)};
    if (lease.value < 0 || flock(lease.value, LOCK_EX | LOCK_NB) < 0)
        throw std::runtime_error("witness already owned");
    StationEventWatermark out{}, high{};
    out.collector = reserveStationEpoch(p.ledger);
    out.seq = 1;
    publish(p.output, out, stationMonotonicMs());
    WallEvents wall;
    Source last;
    bool gap = false, wasHealthy = false;
    while (running()) {
        const auto start = stationMonotonicMs();
        auto source = selection(p);
        const auto now = stationMonotonicMs();
        auto hw = parse(record(p.hardware, geteuid()), "HWC1 ", now, true);
        const bool localStep =
            wall.changed() ||
            (source.good && last.good &&
             (std::abs(source.offset - last.offset) > 5 || source.gmGeneration != last.gmGeneration));
        const bool localSwitch = source.good && last.good && (source.ref != last.ref || source.gm != last.gm);
        // Hardware counters must cover both chrony selection and the GM. Snapshot polling only ADDS fences.
        const auto prior = high;
        if (hw.healthy) {
            if (!high.collector || hw.collector > high.collector) {
                if (high.collector)
                    out.collector = reserveStationEpoch(p.ledger);
                high = hw;
                gap = false;
            } else if (hw.collector < high.collector || hw.seq < high.seq || hw.step < high.step ||
                       hw.switched < high.switched)
                gap = true;
            else {
                const auto d = hw.seq - high.seq, steps = hw.step - high.step,
                           switches = hw.switched - high.switched;
                if (d == 1)
                    gap = false;
                // Each hardware event accounts for exactly one irreversible step/switch, or a loss marker.
                if (d > 1 || steps > d || switches > d - std::min(d, steps) || (d && !steps && !switches))
                    gap = true;
                increment(out.seq, d);
                increment(out.step, steps);
                increment(out.switched, switches);
                high = hw;
            }
        } else
            gap = true;
        // A change missed by the supposedly complete hardware feed disproves it. Stay closed until
        // a new source event or incarnation; do not manufacture a healthy continuity certificate.
        if (localStep && hw.step == prior.step) {
            increment(out.seq);
            increment(out.step);
            gap = true;
        }
        if (localSwitch && hw.switched == prior.switched) {
            increment(out.seq);
            increment(out.switched);
            gap = true;
        }
        if (!source.good || now < start || now - start >= 950)
            gap = true;
        out.healthy = hw.healthy && source.good && !gap;
        if (wasHealthy && !out.healthy)
            increment(out.seq);
        if (!wasHealthy && out.healthy)
            increment(out.seq); // explicit re-handshake, never just a renewed heartbeat
        out.proofUntil = out.healthy ? std::min(now + heartbeatLease, hw.proofUntil) : 0;
        publish(p.output, out, now);
        wasHealthy = out.healthy;
        last = source;
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    out.healthy = false;
    out.proofUntil = 0;
    publish(p.output, out, stationMonotonicMs());
}
} // namespace edge_gateway
#endif
