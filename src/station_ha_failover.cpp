#include "edge_gateway/station_ha_failover.hpp"
#include <set>
#include <sstream>
#include <stdexcept>
#include <utility>

namespace edge_gateway {
StationFailoverStopwatch::StationFailoverStopwatch(Clock clock) : clock_(std::move(clock)) {}
std::optional<std::int64_t> StationFailoverStopwatch::read() {
    try {
        const auto t = clock_();
        if (t >= 0 && (!last_ || t >= *last_))
            return last_ = t;
    } catch (...) {
    }
    invalid_ = true;
    close("instrument unavailable or regressed");
    return {};
}
bool StationFailoverStopwatch::inject() {
    if (closed_ || start_)
        return false;
    start_ = read();
    if (start_)
        reason_ = "measurement in progress";
    return start_.has_value();
}
bool StationFailoverStopwatch::mark(StationMilestone point) {
    const auto i = static_cast<std::size_t>(point);
    if (closed_ || !start_ || i >= elapsed_.size() || elapsed_[i])
        return false;
    if (i && !elapsed_[i - 1]) {
        invalid_ = true;
        close("missing preceding event");
        return false;
    }
    auto t = read();
    if (!t)
        return false;
    elapsed_[i] = *t - *start_;
    if (i + 1 == elapsed_.size())
        close("complete");
    return true;
}
void StationFailoverStopwatch::close(const std::string &reason) {
    if (closed_)
        return;
    if (reason.empty())
        throw std::invalid_argument("missing stop reason");
    closed_ = true;
    reason_ = reason;
}
bool StationFailoverStopwatch::withinLimit() const {
    const auto &admitted = elapsed_[static_cast<std::size_t>(StationMilestone::CcuAdmitted)];
    return valid() && admitted && *admitted < 300;
}
StationFailoverTrials::StationFailoverTrials(std::vector<StationFailureCase> plan,
                                           const StationFailoverStopwatch::Clock &clock)
    : plan_(std::move(plan)) {
    if (plan_.empty() || !clock)
        throw std::invalid_argument("missing plan or instrument");
    std::set<std::string> ids;
    watches_.reserve(plan_.size());
    for (const auto &entry : plan_) {
        if (entry.id.empty() || !ids.insert(entry.id).second)
            throw std::invalid_argument("invalid trial id");
        watches_.emplace_back(clock);
    }
}
StationFailoverReport StationFailoverTrials::report() const {
    StationFailoverReport result;
    std::ostringstream out;
    const char *names[] = {"fencingEffectiveMs", "newLeaderReadyMs", "ccuAdmittedMs",
                           "deviceConfirmedMs", "pccStableMs"};
    auto print = [&](const StationIntervals &times, const std::string &reason) {
        for (std::size_t i = 0; i < times.size(); ++i) {
            out << ' ' << names[i] << '=';
            if (times[i])
                out << *times[i];
            else
                out << "blocked/unreached(" << reason << ')';
        }
        out << '\n';
    };
    for (std::size_t n = 0; n < plan_.size(); ++n) {
        const auto &w = watches_[n];
        const bool automatic = plan_[n].preapprovedAutomatic;
        ++(automatic ? result.automatic : result.manual);
        if (automatic && !w.withinLimit())
            ++result.violations;
        auto &worst = automatic ? result.automaticWorst : result.manualWorst;
        for (std::size_t i = 0; i < worst.size(); ++i)
            if (w.times()[i] > worst[i])
                worst[i] = w.times()[i];
        out << plan_[n].id << (automatic ? (w.withinLimit() ? " PASS" : " FAIL") : " manual")
            << " status=" << w.reason();
        print(w.times(), w.reason());
    }
    out << "automatic=" << result.automatic << " violations=" << result.violations << " worst-observed";
    print(result.automaticWorst, "no observation");
    out << "manual=" << result.manual << " worst-observed";
    print(result.manualWorst, "no observation");
    result.text = out.str();
    return result;
}
} // namespace edge_gateway
