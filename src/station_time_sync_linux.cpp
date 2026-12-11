#include "edge_gateway/station_time_sync.hpp"
#include "maintenance_v2/v2_process.hpp"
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
    return result.exitCode == 0 && !result.timedOut && result.output.size() < 16384 ? result.output : std::string{};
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
        return timerfd_settime(timer_, TFD_TIMER_ABSTIME | TFD_TIMER_CANCEL_ON_SET, &its, nullptr) == 0;
    }
    bool kernelEvents() {
        if (timer_ < 0)
            return false;
        std::uint64_t count = 0;
        auto rc = read(timer_, &count, sizeof(count));
        if (rc < 0 && errno == EAGAIN)
            return true;
        // Expired, cancelled, or otherwise unreadable: the old generation is unusable. Rearm for recovery.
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
        auto mono = stationMonotonicMs(), wall = stationWallMs();
        StationLinuxEvidence e;
        e.tracking = query({"/usr/bin/chronyc", "-n", "-h", "/run/chrony/chronyd.sock", "tracking"});
        e.sources = query({"/usr/bin/chronyc", "-n", "-h", "/run/chrony/chronyd.sock", "sources"});
        e.pmc = query(
            {"/usr/sbin/pmc", "-u", "-b", "0", "-s", "/run/ptp4lro", "GET PORT_DATA_SET", "GET TIME_STATUS_NP"});
        timex tx{};
        int sync = adjtimex(&tx); // modes=0: read only
        e.kernelSynced = sync == TIME_OK && !(tx.status & (STA_UNSYNC | STA_CLOCKERR));
        auto auth = authority_;
        if (auth.phcRefId.empty() && auth.grandmasterId.empty()) {
            std::istringstream cfg(trustedLine("/etc/gateway-station-time-authority"));
            std::string extra;
            if (!(cfg >> auth.phcRefId >> auth.grandmasterId) || cfg >> extra)
                auth = {};
        }
        auto o = parseStationLinuxEvidence(e, auth);
        o.monoMs = mono;
        o.wallMs = wall;
        // Time stack's independently latched high-water marks, not counters synthesized by comparing polls.
        // No complete, live event witness => diagnostics only (even if chronyc and pmc both report locked).
        auto mark = events();
        o.eventChannelHealthy = mark.healthy;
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
        auto line = trustedLine("/run/gateway-station-time-events");
        std::istringstream in(line);
        std::string trailing;
        std::int64_t beat = -1;
        std::uint64_t step = 0;
        bool kernelOk = kernelEvents();
        StationEventWatermark m;
        m.healthy = line.find_first_not_of("0123456789 \t\r\n") == line.npos &&
                    (in >> m.collector >> m.seq >> step >> m.switched >> beat) && !(in >> trailing) &&
                    m.collector && m.seq && beat >= 0 && beat <= mono && mono - beat < 950 && kernelOk &&
                    step <= UINT64_MAX - kernelSteps_;
        m.step = step + kernelSteps_;
        m.proofUntil = m.healthy ? beat + 950 : 0;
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
    while (std::getline(src, l)) {
        std::istringstream row(l);
        std::string flag, id;
        if (!(row >> flag >> id) || flag.size() != 2 || flag[1] != '*')
            continue;
        if (!selected.empty())
            return o;
        selected = id;
        refclock = flag == "#*";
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
