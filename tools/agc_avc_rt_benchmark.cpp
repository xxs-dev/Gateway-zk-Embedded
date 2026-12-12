#include "agc_rt_fixture.hpp"
#include "edge_gateway/agc_avc_latency.hpp"
#include "edge_gateway/json_value.hpp"
#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <map>
#include <random>
#include <sstream>
#include <thread>

using namespace agc_fixture;
namespace {
struct Criteria {
    double computeMs = 40, ackMs = 150, meterMs = 150, totalMs = 250, firstMs = 180, stableMs = 250;
    double tolerance = 0.2, windowMs = 3, sampleMs = 1, maxGapMs = 40, maxDeviation = 0.2, maxOvershoot = 0.2;
    unsigned repeats = 3;
    double deadlineMisses = 0, queueRejects = 0;
    void load(const std::string &path) {
        std::ifstream f(path);
        if (!f)
            throw std::runtime_error("cannot read criteria");
        std::ostringstream b;
        b << f.rdbuf();
        auto text = b.str();
        auto obj = json::JsonParser(text, 8, 128).parse();
        std::map<std::string, double *> keys{{"computeMs", &computeMs},
                                             {"ackMs", &ackMs},
                                             {"meterMs", &meterMs},
                                             {"totalMs", &totalMs},
                                             {"firstMs", &firstMs},
                                             {"stableMs", &stableMs},
                                             {"tolerance", &tolerance},
                                             {"windowMs", &windowMs},
                                             {"sampleMs", &sampleMs},
                                             {"maxGapMs", &maxGapMs},
                                             {"maxDeviation", &maxDeviation},
                                             {"maxOvershoot", &maxOvershoot},
                                             {"deadlineMisses", &deadlineMisses},
                                             {"queueRejects", &queueRejects}};
        for (const auto &x : obj.asObject().values) {
            auto it = keys.find(x.key);
            auto n = x.value->asNumber();
            if (it == keys.end() || !std::isfinite(n) || n < 0 || n > 60000)
                throw std::runtime_error("invalid or duplicate criterion: " + x.key);
            *it->second = n;
            keys.erase(it);
        }
        if (sampleMs < 0.1 || maxGapMs < sampleMs || windowMs <= 0 || windowMs >= 500)
            throw std::runtime_error("invalid meter criteria");
    }
};
void wait(AgcNs due) {
    std::this_thread::sleep_until(std::chrono::steady_clock::time_point(std::chrono::nanoseconds(due)));
}
struct IndependentPlant {
    std::mutex lock;
    double p{}, q{}, setP{}, setQ{};
    AgcMeterReading sample(AgcNs when) {
        std::lock_guard<std::mutex> l(lock);
        p += (setP - p) * 0.65;
        q += (setQ - q) * 0.65;
        return {when, p, q};
    }
};
// One independent meter worker for the entire matrix. Report setup, never charge thread creation
// to a dispatch or silently discard the first measured trace. Each request is joined before reuse.
class MeterFixture {
    std::mutex mutex_;
    std::condition_variable cv_;
    AgcAvcLatencyTracker *trace_{};
    IndependentPlant *plant_{};
    AgcNs interval_;
    bool ready_{}, stop_{};
    std::thread worker_;
    void work() {
        std::unique_lock<std::mutex> lock(mutex_);
        ready_ = true;
        cv_.notify_all();
        for (;;) {
            cv_.wait(lock, [&] { return stop_ || trace_; });
            if (stop_) return;
            lock.unlock();
            for (auto due = agcMonotonicNs();;) {
                const auto now = agcMonotonicNs();
                trace_->observe(plant_->sample(now));
                if (trace_->stableAt || now - trace_->t0 >= 500 * ms) break;
                due = nextAgcRelease(due, now, interval_);
                wait(due);
            }
            lock.lock();
            trace_ = nullptr;
            cv_.notify_all();
        }
    }
  public:
    explicit MeterFixture(AgcNs interval) : interval_(interval), worker_([this] { work(); }) {
        std::unique_lock<std::mutex> lock(mutex_);
        cv_.wait(lock, [&] { return ready_; });
    }
    void begin(AgcAvcLatencyTracker &t, IndependentPlant &plant) {
        std::lock_guard<std::mutex> lock(mutex_);
        trace_ = &t;
        plant_ = &plant;
        cv_.notify_all();
    }
    void finish() {
        std::unique_lock<std::mutex> lock(mutex_);
        cv_.wait(lock, [&] { return !trace_; });
    }
    ~MeterFixture() {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            stop_ = true;
            cv_.notify_all();
        }
        worker_.join();
    }
};
const char *resultName(AgcRtResult r) {
    switch (r) {
    case AgcRtResult::Idle: return "Idle";
    case AgcRtResult::Shadow: return "Shadow";
    case AgcRtResult::Queued: return "Queued";
    case AgcRtResult::Submitted: return "Submitted";
    case AgcRtResult::Invalid: return "Invalid";
    case AgcRtResult::Deadline: return "Deadline";
    case AgcRtResult::Overrun: return "Overrun";
    case AgcRtResult::Full: return "Full";
    case AgcRtResult::Frozen: return "Frozen";
    case AgcRtResult::Revoked: return "Revoked";
    case AgcRtResult::Unknown: return "Unknown";
    }
    return "Unrecognized";
}
struct Simulator final : AgcRtOutlet {
    Bus &bus;
    IndependentPlant &plant;
    AgcAvcLatencyTracker &tr;
    AgcNs delay;
    bool drop;
    std::string_view fault;
    unsigned writes{}, illegal{}, outOfBounds{};
    Simulator(Bus &b, IndependentPlant &p, AgcAvcLatencyTracker &t, AgcNs d, bool noAck, std::string_view inject)
        : bus(b), plant(p), tr(t), delay(d), drop(noAck), fault(inject) {}
    bool accept(const AgcSubmission &tx, const AgcAvcRealtimeEngine &e) override {
        if (fault == "illegal") bus.lease = false; // simulate an unauthorized attempt at the mock outlet
        if (!e.ticketLive(tx) || !bus.lease || !bus.interlock || !bus.sync) {
            ++illegal;
            return false;
        }
        double p = 0, q = 0;
        for (size_t i = 0; i < tx.snapshot.count; ++i) {
            auto a = tx.outputs[i];
            auto cap = bus.s.pcs[i];
            if (i == 0 && fault == "outOfBounds") a.p = cap.discharge + 1;
            if (!std::isfinite(a.p) || !std::isfinite(a.q) || a.p > cap.discharge || -a.p > cap.charge ||
                std::abs(a.q) > cap.kvar || std::hypot(a.p, a.q) > 60.000001)
                ++outOfBounds;
            p += a.p;
            q += a.q;
        }
        if (outOfBounds)
            return false;
        wait(agcMonotonicNs() + delay);
        std::lock_guard<std::mutex> l(plant.lock);
        if (!e.ticketLive(tx) || !bus.outletPermitted(tx.snapshot, agcMonotonicNs()))
            return false;
        ++writes;
        plant.setP = p;
        plant.setQ = q;
        if (drop || fault == "unexpectedAck")
            return false;
        tr.t2 = agcMonotonicNs();
        return true;
    }
};
struct Stats {
    std::vector<double> values;
    unsigned missing{}, exceeded{}, expectedMissing{};
    bool check(AgcNs from, AgcNs to, double limit, bool optional) {
        if (!from || !to || to < from) {
            ++missing;
            expectedMissing += optional;
            return optional;
        }
        values.push_back(double(to - from) / ms);
        if (values.back() <= limit) return true;
        ++exceeded;
        return false;
    }
    void print(std::ostream &o) {
        std::sort(values.begin(), values.end());
        o << "{\"count\":" << values.size() << ",\"valid\":" << values.size() << ",\"missing\":" << missing
          << ",\"expectedMissing\":" << expectedMissing << ",\"exceeded\":" << exceeded;
        for (auto k : {std::pair<const char *, double>{"p50", .50}, {"p95", .95}, {"p99.9", .999}, {"max", 1.}}) {
            o << ",\"" << k.first << "\":";
            if (values.empty())
                o << "null";
            else
                o << values[static_cast<size_t>(std::ceil(k.second * values.size())) - 1];
        }
        o << '}';
    }
};
void stamp(std::ostream &o, AgcNs n) {
    if (n)
        o << n;
    else
        o << "null";
}
int run(std::ostream &o, const Criteria &c, unsigned seed, const std::string &inject) {
    const auto prepare = agcMonotonicNs();
    MeterFixture meter(AgcNs(c.sampleMs * ms));
    const auto meterReady = agcMonotonicNs();
    std::map<std::string, unsigned> rejections;
    unsigned notSent = 0, unexpectedMissing = 0, failedTraceCount = 0;
    std::mt19937 rng(seed);
    std::array<Stats, 6> stats{};
    Stats deviations, overshoots;
    bool passed = true;
    std::uint64_t trace = 0, misses = 0, full = 0, invalid = 0, unsync = 0, illegal = 0, bounds = 0, lost = 0;
    o << std::setprecision(12)
      << "{\"schema\":1,\"claim\":\"Offline simulator, not board/HIL or field GB/T 36547 compliance\",\"seed\":"
      << seed << ",\"fixturePreparationNs\":" << meterReady - prepare << ",\"meterReadyAt\":" << meterReady
      << ",\"clock\":\"CLOCK_MONOTONIC ns\",\"criteria\":{\"computeMs\":" << c.computeMs
      << ",\"ackMs\":" << c.ackMs << ",\"meterMs\":" << c.meterMs << ",\"totalMs\":" << c.totalMs
      << ",\"firstMs\":" << c.firstMs << ",\"stableMs\":" << c.stableMs << ",\"sampleMs\":" << c.sampleMs
      << ",\"windowMs\":" << c.windowMs << ",\"maxGapMs\":" << c.maxGapMs << ",\"tolerance\":" << c.tolerance
      << ",\"maxDeviation\":" << c.maxDeviation << ",\"maxOvershoot\":" << c.maxOvershoot
      << ",\"queueRejects\":" << c.queueRejects << ",\"deadlineMisses\":" << c.deadlineMisses << "},\"traces\":[";
    AgcSystemClock clock;
    for (unsigned rep = 0; rep < c.repeats; ++rep)
        for (std::string mode :
             {"stepCharge", "stepDischarge", "ramp", "derate", "sourceSwitch", "lostAck", "desync"}) {
            Bus bus;
            auto cfg = config();
            AgcAvcRealtimeEngine engine(cfg, bus, clock);
            engine.bootstrapComplete(true);
            IndependentPlant plant;
            for (int k = 1; k <= (mode == "ramp" ? 4 : mode == "sourceSwitch" ? 2 : 1); ++k) {
                bool denied = mode == "desync", drop = mode == "lostAck";
                const double target = mode == "stepCharge"               ? -60
                                      : mode == "ramp"                   ? k * 12
                                      : mode == "sourceSwitch" && k == 2 ? -35
                                                                         : 60;
                AgcAvcLatencyTracker t;
                t.startP = plant.p;
                t.startQ = plant.q;
                t.targetP = mode == "derate" ? 30 : target;
                t.targetQ = (mode == "sourceSwitch" || target > 0) ? 8 : -8;
                t.tolerance = c.tolerance;
                t.window = AgcNs(c.windowMs * ms);
                t.maxMeterGap = AgcNs(c.maxGapMs * ms);
                t.t0 = clock.now();
                bus.command(t.t0, ++trace, target, t.targetQ);
                bus.s.pccP = plant.p;
                bus.s.pccQ = plant.q;
                if (mode == "derate")
                    for (auto &p : bus.s.pcs)
                        p.discharge = 15;
                if (mode == "sourceSwitch" && k == 2) {
                    ++bus.s.command.lease;
                    ++bus.s.epoch;
                    ++bus.s.permit;
                }
                if (!denied) meter.begin(t, plant);
                bus.sync = !denied;
                engine.adapt();
                auto decision = engine.cycle(t.t0, &t.t1);
                // The deliberately slow ACK remains in every tail statistic.
                AgcNs delay = (rep == 0 && mode == "stepDischarge" ? 15 : 1 + rng() % 3) * ms;
                const std::string_view fault = trace == 1 ? std::string_view(inject) : std::string_view{};
                if (fault == "outletRevoked") bus.lease = false;
                Simulator sim(bus, plant, t, delay, drop, fault);
                auto result = engine.submitOne(&sim);
                meter.finish();
                bool ok = denied
                              ? (decision == AgcRtResult::Invalid && sim.writes == 0 && result == AgcRtResult::Idle)
                              : decision == AgcRtResult::Queued && sim.writes == 1 &&
                                    (drop ? result == AgcRtResult::Unknown : result == AgcRtResult::Submitted);
                if (denied)
                    ++unsync;
                const bool expectedDrop = drop && sim.writes == 1 && !t.t2;
                const bool unexpectedDrop = sim.writes != 0 && !t.t2 && !expectedDrop;
                if (!sim.writes) ++notSent;
                else if (expectedDrop) ++lost;
                else if (unexpectedDrop) ++unexpectedMissing;
                const char *reason = sim.illegal ? "unauthorized" : sim.outOfBounds ? "outOfBounds" :
                    decision != AgcRtResult::Queued ? resultName(decision) :
                    result == AgcRtResult::Unknown && expectedDrop ? "expectedLostAck" :
                    unexpectedDrop ? "unexpectedMissingAck" :
                    result != AgcRtResult::Submitted ? resultName(result) : "none";
                if (std::string_view(reason) != "none") ++rejections[reason];
                std::vector<const char *> violations;
                if (!ok) violations.push_back(std::string_view(reason) == "none" ? "submission" : reason);
                const auto stages = t.stages();
                const char *criteria[] = {"computeMs", "ackMs", "meterMs", "totalMs", "firstMs", "stableMs"};
                const double limits[] = {c.computeMs, c.ackMs, c.meterMs, c.totalMs, c.firstMs, c.stableMs};
                for (size_t i = 0; i < stages.size(); ++i) {
                    const auto [from, to] = stages[i];
                    if (!stats[i].check(from, to, limits[i], denied || (expectedDrop && (i == 1 || i == 2))))
                        violations.push_back(criteria[i]);
                }
                if (t.deviation > c.maxDeviation) {
                    ++deviations.exceeded;
                    violations.push_back("maxDeviation");
                }
                if (t.overshoot > c.maxOvershoot) {
                    ++overshoots.exceeded;
                    violations.push_back("maxOvershoot");
                }
                ok = violations.empty() && !sim.illegal && !sim.outOfBounds;
                failedTraceCount += !ok;
                passed &= ok;
                if (t.meter.empty()) {
                    ++deviations.missing;
                    ++overshoots.missing;
                    deviations.expectedMissing += denied;
                    overshoots.expectedMissing += denied;
                } else {
                    deviations.values.push_back(t.deviation);
                    overshoots.values.push_back(t.overshoot);
                }
                illegal += sim.illegal;
                bounds += sim.outOfBounds;
                if (trace > 1)
                    o << ',';
                o << "{\"id\":" << trace << ",\"case\":\"" << mode << "\",\"pass\":" << std::boolalpha << ok
                  << ",\"expectedNegative\":" << (denied || drop) << ",\"violatedCriteria\":[";
                for (std::size_t i = 0; i < violations.size(); ++i)
                    o << (i ? "," : "") << '"' << violations[i] << '"';
                o << "],\"decision\":\"" << resultName(decision) << "\",\"submission\":\"" << resultName(result)
                  << "\",\"reason\":\"" << reason << "\",\"t0\":" << t.t0 << ",\"t1\":";
                stamp(o, t.t1);
                o << ",\"t2\":";
                stamp(o, t.t2);
                o << ",\"t3\":";
                stamp(o, t.t3);
                o << ",\"first\":";
                stamp(o, t.first);
                o << ",\"stableAt\":";
                stamp(o, t.stableAt);
                o << ",\"targetP\":" << target << ",\"expectedP\":" << t.targetP << ",\"expectedQ\":" << t.targetQ
                  << ",\"writes\":" << sim.writes << ",\"deviation\":" << t.deviation
                  << ",\"overshoot\":" << t.overshoot << ",\"meter\":[";
                for (size_t j = 0; j < t.meter.size(); ++j) {
                    auto v = t.meter[j];
                    if (j)
                        o << ',';
                    o << '[' << v.when << ',' << v.p << ',' << v.q << ']';
                }
                o << "]}";
            }
            misses += engine.counters.deadlines.load();
            full += engine.counters.full.load();
            invalid += engine.counters.invalid.load();
        }
    passed &= misses <= c.deadlineMisses && full <= c.queueRejects && unsync == invalid;
    o << "],\"failedTraceCount\":" << failedTraceCount << ",\"statsMs\":{";
    const char *names[] = {"compute", "ack", "meter", "total", "firstResponse", "stable"};
    for (size_t i = 0; i < 6; ++i) {
        if (i)
            o << ',';
        o << '"' << names[i] << "\":";
        stats[i].print(o);
    }
    o << "},\"deviation\":";
    deviations.print(o);
    o << ",\"overshoot\":";
    overshoots.print(o);
    o << ",\"rejectionCounts\":{";
    bool first = true;
    for (auto &entry : rejections) {
        if (!first) o << ',';
        first = false;
        o << '"' << entry.first << "\":" << entry.second;
    }
    o << "},\"notSent\":" << notSent << ",\"expectedLostAck\":" << lost << ",\"unexpectedMissingAck\":" << unexpectedMissing;
    o << ",\"deadlineMiss\":" << misses << ",\"queueFull\":" << full << ",\"desync\":" << unsync
      << ",\"invalid\":" << invalid << ",\"missingAck\":" << lost + unexpectedMissing << ",\"unauthorized\":" << illegal
      << ",\"outOfBounds\":" << bounds << ",\"pass\":" << passed << "}\n";
    return passed ? 0 : 1;
}
} // namespace
int main(int argc, char **argv) {
    try {
        Criteria c;
        unsigned seed = 36547;
        std::string output, inject;
        for (int i = 1; i < argc; ++i) {
            std::string key = argv[i];
            if (++i >= argc)
                throw std::runtime_error("missing option value");
            if (key == "--criteria")
                c.load(argv[i]);
            else if (key == "--seed")
                seed = std::stoul(argv[i]);
            else if (key == "--inject") {
                inject = argv[i];
                if (inject != "illegal" && inject != "outOfBounds" && inject != "outletRevoked" && inject != "unexpectedAck")
                    throw std::runtime_error("unknown simulator injection");
            } else if (key == "--output")
                output = argv[i];
            else
                throw std::runtime_error("unknown option");
        }
        if (output.empty())
            return run(std::cout, c, seed, inject);
        std::ofstream f(output);
        f.exceptions(std::ios::badbit | std::ios::failbit);
        auto rc = run(f, c, seed, inject);
        f.close();
        return rc;
    } catch (const std::exception &e) {
        std::cerr << e.what() << '\n';
        return 2;
    }
}
