#include "edge_gateway/station_time_sync.hpp"
#include "maintenance_v2/v2_process.hpp"
#include "station_time_witness.hpp"
#include <iomanip>
#include <ctime>
#include <algorithm>
#include <charconv>
#include <cmath>
#include <limits>
#include <sstream>
#include <vector>
#ifdef __linux__
#include <cerrno>
#include <fcntl.h>
#include <sys/stat.h>
#include <sys/timerfd.h>
#include <sys/timex.h>
#include <unistd.h>
#endif
namespace edge_gateway {
namespace {
std::string trim(const std::string &s) {
    auto first = s.find_first_not_of(" \t\r");
    if (first == s.npos)
        return {};
    return s.substr(first, s.find_last_not_of(" \t\r") - first + 1);
}
// Duplicate keys (including multiple responding PTP ports) are ambiguous, not proof of a lock.
std::string field(const std::string &text, const std::string &name, bool colon) {
    std::istringstream lines(text);
    std::string l, result;
    bool found = false;
    while (std::getline(lines, l)) {
        l = trim(l);
        auto split = l.find_first_of(colon ? ":" : " \t");
        if (split == l.npos || trim(l.substr(0, split)) != name)
            continue;
        if (found)
            return {};
        result = trim(l.substr(split + 1));
        found = true;
    }
    return result;
}
bool hexRefMatches(const std::string &reference, const std::string &refId) {
    if (refId.empty() || refId.size() > 4 || reference.size() < 8)
        return false;
    std::uint32_t expected = 0, actual = 0;
    for (unsigned i = 0; i < 4; ++i)
        expected = (expected << 8) | (i < refId.size() ? static_cast<unsigned char>(refId[i]) : 0);
    auto p = reference.data();
    auto v = std::from_chars(p, p + 8, actual, 16);
    return v.ec == std::errc{} && v.ptr == p + 8 && actual == expected &&
           (reference.size() == 8 || reference[8] == ' ');
}
#ifdef __linux__
std::string query(const std::vector<std::string> &args) {
    auto result = maintenance_v2::runCommand(args, 120, 16384, {}, true);
    return result.exitCode == 0 && !result.timedOut && result.output.size() < 16384 ? result.output
                                                                                    : std::string{};
}
// Both fixed parents (/etc and /run) are root-administered. Never follow a link or block on a FIFO.
std::string trustedLine(const char *path) {
    int fd = open(path, O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
    if (fd < 0)
        return {};
    char bytes[256];
    struct stat st{};
    ssize_t n = -1;
    if (fstat(fd, &st) == 0 && S_ISREG(st.st_mode) && st.st_uid == 0 && !(st.st_mode & 0022) && st.st_size > 0 &&
        st.st_size < 256)
        n = read(fd, bytes, sizeof(bytes));
    close(fd);
    return n == st.st_size && n > 0 ? std::string(bytes, static_cast<size_t>(n)) : std::string{};
}
class LinuxCollector final : public StationTimeCollector {
    StationTimeAuthority authority_;
    std::mutex eventsMutex_;
    int timer_ = -1;
    std::uint64_t kernelSteps_ = 0;
    bool arm() {
        itimerspec its{};
        timespec rt{};
        if (clock_gettime(CLOCK_REALTIME, &rt) < 0)
            return false;
        its.it_value.tv_sec = rt.tv_sec + 86400;
        its.it_interval.tv_sec = 86400; // periodic: no blind spot / false step at the ordinary tick
        return timerfd_settime(timer_, TFD_TIMER_ABSTIME | TFD_TIMER_CANCEL_ON_SET, &its, nullptr) == 0;
    }
    bool kernelEvents() {
        if (timer_ < 0)
            return false;
        std::uint64_t count = 0;
        auto rc = read(timer_, &count, sizeof(count));
        if ((rc == sizeof(count) && count > 0) || (rc < 0 && errno == EAGAIN))
            return true;
        // Cancelled or otherwise unreadable: the old generation is unusable. Rearm for recovery.
        ++kernelSteps_;
        if (!arm()) {
            close(timer_);
            timer_ = -1;
        }
        return false;
    }

  public:
    explicit LinuxCollector(StationTimeAuthority a) : authority_(std::move(a)) {
        timer_ = timerfd_create(CLOCK_REALTIME, TFD_NONBLOCK | TFD_CLOEXEC);
        if (timer_ >= 0 && !arm()) {
            close(timer_);
            timer_ = -1;
        }
    }
    ~LinuxCollector() override {
        if (timer_ >= 0)
            close(timer_);
    }
    StationTimeObservation sample() override {
        const auto before = events();
        auto mono = stationMonotonicMs(), wall = stationWallMs();
        StationLinuxEvidence e;
        e.tracking = query({"/usr/bin/chronyc", "-n", "-h", "/run/chrony/chronyd.sock", "tracking"});
        e.sources = query({"/usr/bin/chronyc", "-n", "-h", "/run/chrony/chronyd.sock", "sources"});
        e.pmc = query({"/usr/sbin/pmc", "-u", "-b", "0", "-s", "/run/ptp4lro", "GET PORT_DATA_SET",
                       "GET TIME_STATUS_NP", "GET CURRENT_DATA_SET", "GET PARENT_DATA_SET",
                       "GET TIME_PROPERTIES_DATA_SET", "GET POWER_PROFILE_SETTINGS_NP"});
        timex tx{};
        int sync = adjtimex(&tx); // modes=0: read only
        e.kernelTaiOffset = tx.tai;
        e.kernelSynced = sync == TIME_OK && !(tx.status & (STA_UNSYNC | STA_CLOCKERR));
        auto auth = authority_;
        if (auth.phcRefId.empty() && auth.grandmasterId.empty()) {
            std::istringstream cfg(trustedLine("/etc/gateway-station-time-authority"));
            std::string extra;
            if (!(cfg >> auth.phcRefId >> auth.grandmasterId) || cfg >> extra)
                auth = {};
        }
        timespec tai{};
        if (clock_gettime(CLOCK_TAI, &tai) == 0 && tai.tv_sec > 0 && tai.tv_sec < INT64_MAX / 1000000000 - 1)
            e.taiNs = tai.tv_sec * 1000000000LL + tai.tv_nsec;
        e.wallMs = stationWallMs();
        auto o = parseStationLinuxEvidence(e, auth);
        o.monoMs = mono;
        o.wallMs = wall;
        // Time stack's independently latched high-water marks, not counters synthesized by comparing polls.
        // No complete, live event witness => diagnostics only (even if chronyc and pmc both report locked).
        auto mark = events();
        o.eventChannelHealthy = sameStationEvents(before, mark);
        o.eventSeq = mark.seq;
        o.clockStepEpoch = mark.step;
        o.sourceSwitchEpoch = mark.switched;
        o.collectorEpoch = mark.collector;
        o.eventProofUntil = mark.proofUntil;
        return o;
    }
    StationEventWatermark events() override {
        std::lock_guard<std::mutex> lock(eventsMutex_);
        auto mono = stationMonotonicMs();
        auto m = readStationWitness("/run/gateway-station-time-events", mono, 0);
        const bool kernelOk = kernelEvents();
        m.healthy = m.healthy && kernelOk && m.step <= UINT64_MAX - kernelSteps_;
        m.step += kernelSteps_;
        return m;
    }
};
#endif
} // namespace
StationTimeObservation parseStationLinuxEvidence(const StationLinuxEvidence &e, const StationTimeAuthority &a) {
    StationTimeObservation o;
    o.offsetMs = std::numeric_limits<double>::quiet_NaN();
    o.systemLocked = e.kernelSynced;
    std::istringstream src(e.sources);
    std::string l, selected;
    bool refclock = false;
    std::int64_t lastRx = -1;
    while (std::getline(src, l)) {
        std::istringstream row(l);
        std::string flag, id;
        if (!(row >> flag >> id) || flag.size() != 2 || flag[1] != '*')
            continue;
        if (!selected.empty())
            return o;
        selected = id;
        refclock = flag == "#*";
        std::string stratum, poll, reach, age;
        if (row >> stratum >> poll >> reach >> age) {
            auto parsed = std::from_chars(age.data(), age.data() + age.size(), lastRx);
            if (parsed.ec != std::errc{} || parsed.ptr != age.data() + age.size() || lastRx < 0 || lastRx > 3600)
                lastRx = -1;
        }
    }
    o.sourceLocked = !selected.empty() && field(e.tracking, "Leap status", true) == "Normal";
    o.sourceAuthorized = !a.phcRefId.empty() && refclock && selected == a.phcRefId &&
                         hexRefMatches(field(e.tracking, "Reference ID", true), selected) &&
                         !a.grandmasterId.empty() && field(e.pmc, "gmIdentity", false) == a.grandmasterId;
    o.phcChainTrusted =
        refclock && field(e.pmc, "portState", false) == "SLAVE" && field(e.pmc, "gmPresent", false) == "true";
    const auto gmGeneration = field(e.pmc, "gmTimeBaseIndicator", false);
    const char *end = gmGeneration.data() + gmGeneration.size();
    bool hex = gmGeneration.rfind("0x", 0) == 0;
    auto gm = std::from_chars(gmGeneration.data() + (hex ? 2 : 0), end, o.gmTimeBaseIndicator, hex ? 16 : 10);
    if (gm.ec != std::errc{} || gm.ptr != end || o.gmTimeBaseIndicator > 65535)
        o.phcChainTrusted = false;
    std::istringstream ts(field(e.tracking, "System time", true)), ptp(field(e.pmc, "master_offset", false));
    double seconds = 0, ns = 0;
    std::string units, dir, than, ntp, time, extra;
    if (ts >> seconds >> units >> dir >> than >> ntp >> time && !(ts >> extra) && ptp >> ns && !(ptp >> extra) &&
        seconds >= 0 && units == "seconds" && (dir == "fast" || dir == "slow") && than == "of" && ntp == "NTP" &&
        time == "time")
        o.offsetMs =
            std::abs(ns) / 1e6 + seconds * 1000; // conservative end-to-end absolute bound; offsets cannot cancel
    // LastRx is rounded to seconds. Bound its full bin. A fresh command response is NOT a fresh source sample.
    auto quantity = [](const std::string &text, const char *unit) {
        std::istringstream in(text);
        double value;
        std::string u, tail;
        if (!(in >> value) || (unit[0] && (!(in >> u) || u != unit)) || in >> tail || !std::isfinite(value) ||
            value < 0)
            return -1.;
        return value;
    };
    auto delay = quantity(field(e.tracking, "Root delay", true), "seconds");
    auto dispersion = quantity(field(e.tracking, "Root dispersion", true), "seconds");
    auto interval = quantity(field(e.tracking, "Update interval", true), "seconds");
    auto path = quantity(field(e.pmc, "meanPathDelay", false), "");
    auto accuracy =
        quantity(field(e.pmc, "totalTimeInaccuracy", false), ""); // IEEE C37.238 ns, unknown=0xffffffff
    // Remote GM accuracy, not just the local power-profile setting. Accept only known tight IEEE 1588 buckets.
    constexpr unsigned gmNs[]{25, 100, 250, 1000, 2500, 10000, 25000, 100000, 250000, 1000000, 2500000};
    auto bucket = field(e.pmc, "gm.ClockAccuracy", false);
    unsigned idx = 0;
    if (bucket.size() != 4 || bucket.compare(0, 2, "0x"))
        return o;
    auto code = std::from_chars(bucket.data() + 2, bucket.data() + 4, idx, 16);
    if (code.ec != std::errc{} || code.ptr != bucket.data() + 4 || idx < 0x20 || idx >= 0x20 + std::size(gmNs) ||
        e.kernelTaiOffset <= 0 || field(e.pmc, "currentUtcOffset", false) != std::to_string(e.kernelTaiOffset))
        return o;
    auto ingressText = field(e.pmc, "ingress_time", false);
    std::int64_t ingress = 0;
    auto parsed = std::from_chars(ingressText.data(), ingressText.data() + ingressText.size(), ingress);
    if (parsed.ec != std::errc{} || parsed.ptr != ingressText.data() + ingressText.size() || ingress <= 0 ||
        e.taiNs < ingress || lastRx < 0 || interval <= 0 || interval > 2 ||
        field(e.pmc, "ptpTimescale", false) != "1" || field(e.pmc, "currentUtcOffsetValid", false) != "1" ||
        field(e.pmc, "timeTraceable", false) != "1")
        return o;
    std::tm ref{};
    std::istringstream when(field(e.tracking, "Ref time (UTC)", true));
    if (!(when >> std::get_time(&ref, "%a %b %d %H:%M:%S %Y")) || when >> extra)
        return o;
#ifdef _WIN32
    auto refSec = _mkgmtime(&ref);
#else
    auto refSec = timegm(&ref);
#endif
    if (refSec <= 0 || refSec > e.wallMs / 1000)
        return o;
    o.referenceUtcSec = refSec;
    o.ingressTaiNs = ingress;
    const auto ptpAge = e.taiNs - ingress;
    o.measurementAgeMs = std::max(
        {(lastRx + 1) * 1000, e.wallMs - refSec * std::int64_t(1000), ptpAge / 1000000 + (ptpAge % 1000000 != 0)});
    double bound = std::ceil(o.offsetMs * 1000 + (delay / 2 + dispersion) * 1e6 +
                             (path + std::max(accuracy, static_cast<double>(gmNs[idx - 0x20]))) / 1000);
    if (delay >= 0 && dispersion >= 0 && path >= 0 && accuracy >= 0 && accuracy < UINT32_MAX && bound >= 0 &&
        bound < UINT32_MAX)
        o.errorBoundUs = static_cast<std::uint32_t>(bound);
    return o;
}
std::unique_ptr<StationTimeCollector> linuxStationTimeCollector(const StationTimeAuthority &a) {
#ifdef __linux__
    return std::make_unique<LinuxCollector>(a);
#else
    (void)a;
    throw std::runtime_error("Linux station clock collector unavailable");
#endif
}
} // namespace edge_gateway
