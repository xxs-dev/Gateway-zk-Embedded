#pragma once
#include <array>
#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <vector>

namespace edge_gateway {
enum class StationMilestone { FencingEffective, NewLeaderReady, CcuAdmitted, DeviceConfirmed, PccStable };
struct StationFailureCase {
    std::string id;
    bool preapprovedAutomatic = false;
};
using StationIntervals = std::array<std::optional<std::int64_t>, 5>;
class StationFailoverStopwatch {
  public:
    using Clock = std::function<std::int64_t()>;
    explicit StationFailoverStopwatch(Clock instrument);
    bool inject(); // first edge wins; repeats never restart this trial
    bool mark(StationMilestone);
    void close(const std::string &reason);
    const StationIntervals &times() const { return elapsed_; }
    const std::string &reason() const { return reason_; }
    bool valid() const { return closed_ && !invalid_ && start_.has_value(); }
    bool withinLimit() const;
    StationFailoverStopwatch &operator=(const StationFailoverStopwatch &) = delete;

  private:
    std::optional<std::int64_t> read();
    Clock clock_;
    std::optional<std::int64_t> start_, last_;
    StationIntervals elapsed_{};
    std::string reason_ = "fault not injected";
    bool closed_ = false, invalid_ = false;
};
struct StationFailoverReport {
    std::size_t automatic = 0, manual = 0, violations = 0;
    StationIntervals automaticWorst{}, manualWorst{};
    std::string text;
};
// Freeze eligibility and trial count before the first injection. No erase/reclassification API.
class StationFailoverTrials {
  public:
    StationFailoverTrials(std::vector<StationFailureCase>, const StationFailoverStopwatch::Clock &);
    StationFailoverStopwatch &trial(std::size_t i) { return watches_.at(i); }
    StationFailoverReport report() const;

  private:
    const std::vector<StationFailureCase> plan_;
    std::vector<StationFailoverStopwatch> watches_;
};
} // namespace edge_gateway
