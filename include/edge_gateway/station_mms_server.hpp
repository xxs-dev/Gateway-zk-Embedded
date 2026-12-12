#pragma once
#include "edge_gateway/station_atomic_sample_ring.hpp"
#include "edge_gateway/station_mms_model.hpp"

namespace edge_gateway::mms {
enum class Validity { Good, Invalid, Questionable };
struct Value {
    std::string reference;
    std::optional<double> value;
    std::optional<std::int64_t> deviceTsMs;
    Validity validity = Validity::Invalid;
    bool oldData = true, failure = true, outOfRange = false;
    bool clockNotSynchronized = true, clockFailure = true;
    bool operator==(const Value &) const;
};
using Values = std::vector<Value>;
using Push = std::function<void(const std::string &rcb, const Values &)>;
struct Control {
    std::string subject, session, reference;
    double target; // value in CID units
};
enum class Outcome { Pending, Unknown, Failed, Executed };
// One serialized engine per approved model. No listener, writer, implicit clock grant or fallback source.
class Server {
  public:
    using Clock = std::function<std::int64_t()>;
    explicit Server(Model, Clock now = stationMonotonicMs);
    Server(const Server &) = delete;
    const Model &model() const { return model_; }
    StationRingResult consume(StationAtomicSampleRing &);
    Value read(const std::string &ref, const ClockUsagePermit &) const;
    Values readSet(const std::string &name, const ClockUsagePermit &) const;
    void subscribe(const std::string &rcb, const std::string &session, Push); // empty disables this pair
    void pollReports(const ClockUsagePermit &); // run on ingest, clock events and local expiry timers
    void enableControls(StationCcuEgressGate &, std::function<CcuAuthority()> liveAuthority);
    CcuId select(const Control &);
    CcuId operate(CcuId selection, const Control &);
    Outcome outcome(CcuId tx) const;
    void disconnect(const std::string &session);

  private:
    struct Evidence {
        const CommittedStationSample *sample = nullptr; // stable until the next serialized consume
        std::optional<std::int64_t> deadline;
    };
    Value readMember(const std::string &, const ClockUsagePermit &, Evidence &) const;
    Values readBatch(const std::string &, const ClockUsagePermit &, const Values &previous) const;
    struct Subscription {
        Push push;
        Values last;
    };
    Model model_;
    Clock now_;
    std::map<std::tuple<std::string, std::string, std::string>, std::string> routes_;
    std::map<std::string, CommittedStationSample> samples_;
    std::map<std::pair<std::string, std::string>, Subscription> subscriptions_; // session, RCB
    StationCcuEgressGate *gate_ = nullptr;
    std::function<CcuAuthority()> authority_;
    std::map<CcuId, CcuIntent> selected_;
    bool matches(const CcuAuthority &) const;
    const Command *resolve(const Control &, CcuIntent &) const;
};
} // namespace edge_gateway::mms
