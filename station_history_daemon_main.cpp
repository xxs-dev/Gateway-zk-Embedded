#include "edge_gateway/station_history_sink.hpp"
#include "src/station_p2_daemon.hpp"

namespace {
using namespace edge_gateway;
using namespace daemon;
void run(const Options &o) {
    auto v = config(o.path);
    batchFields(v, {"feed", "queueId", "quotaMiB", "minFreeMiB"}, "maxBatchSamples");
    Feed feed(field(v, "feed"), true);
    history::QueueConfig cfg;
    if (v.find("flushIntervalMs")) {
        cfg.delayMs = positive(v, "flushIntervalMs", 10000);
        require(cfg.delayMs >= 100);
    }
    if (v.find("maxBatchSamples"))
        cfg.batchSize = positive(v, "maxBatchSamples", 2048);
    cfg.queueId = positive(v, "queueId");
    auto quota = positive(v, "quotaMiB", 1 << 22);
    require(quota >= 4);
    cfg.bytes[0] = quota << 20;
    cfg.minFreeBytes = positive(v, "minFreeMiB", 1 << 30) << 20;
    if (o.validate)
        return;
    history::Collector spool(feed.directory + "/history", cfg, history::Collector::Profile::StationDaemon);
    constexpr std::array<history::Stream, 3> streams{
        history::Stream::Telemetry, history::Stream::Alarm, history::Stream::Soe};
    std::array<history::Number, 3> priorLoss{};
    for (auto stream : streams)
        priorLoss[std::size_t(stream)] = spool.status(stream).dropped.count;
    std::size_t offered = 0;
    std::int64_t nextWarning = 0, nextStatus = 0;
    auto flush = [&](bool force) {
        const auto now = stationMonotonicMs();
        spool.collect(now, force);
        offered = 0;
        bool ready = true;
        for (auto stream : streams) {
            const auto progress = spool.daemonProgress(stream);
            if (progress.backpressured || (force && progress.accepted != progress.persisted)) {
                ready = false;
                if (now >= nextWarning || force)
                    std::fprintf(stderr, "history storage pressure lane=%u accepted=%llu persisted=%llu\n",
                                 static_cast<unsigned>(stream), static_cast<unsigned long long>(progress.accepted),
                                 static_cast<unsigned long long>(progress.persisted));
            }
        }
        if (!ready) {
            if (now >= nextWarning) nextWarning = now + 5000;
            return false;
        }
        if (force || now >= nextStatus) {
            try {
                for (auto stream : streams) {
                    const auto status = spool.status(stream);
                    if (status.high && now >= nextStatus)
                        std::fputs("history storage pressure or gap\n", stderr);
                    if (status.gapPending || !status.lastError.empty() ||
                        status.dropped.count != priorLoss[std::size_t(stream)]) return false;
                }
            } catch (const std::exception &) {
                // A transient SQLite read failure must not abandon a partially formed batch.
                if (now >= nextWarning) {
                    std::fputs("history status unavailable\n", stderr);
                    nextWarning = now + 5000;
                }
                return false;
            }
            if (now >= nextStatus) nextStatus = now + 5000;
        }
        return true;
    };
    auto accept = [&](std::int64_t point, const StationAtomicSampleRecord &r) {
        history::Sample s{feed.sourceId, point, feed.mapping, static_cast<std::int64_t>(r.sourceEpoch),
            static_cast<std::int64_t>(r.sampleSeq), r.value, std::nullopt, r.receivedWallMs,
            r.quality == 1 ? 0U : (r.quality ? static_cast<unsigned>(r.quality) : 1U),
            (r.timeQuality & SourceTimeTrusted) && !(r.timeQuality & TimeInvalid) ? 0U : 1U,
            history::Stream::Telemetry};
        if (r.hasDeviceTs && r.deviceTsMs > 0)
            s.deviceTsMs = r.deviceTsMs;
        auto event = feed.eventStreams.find(point);
        if (event != feed.eventStreams.end())
            s.stream = event->second == "alarm" ? history::Stream::Alarm : history::Stream::Soe;
        // The single producer drains every batchSize offers, below the 2*batchSize ingress limit.
        require(spool.offer(s, stationMonotonicMs()) == history::Admission::Buffered);
        ++offered;
        if (event != feed.eventStreams.end()) return flush(true);
        if (offered >= cfg.batchSize) return flush(false);
        return true;
    };
    feed.consume(accept, flush, o.once);
}
} // namespace
int main(int argc, char **argv) { return edge_gateway::daemon::launch(argc, argv, run, true); }
