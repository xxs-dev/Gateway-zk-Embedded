#include "edge_gateway/station_history_sink.hpp"
#include "src/station_p2_daemon.hpp"

namespace {
using namespace edge_gateway;
using namespace daemon;
void run(const Options &o) {
    auto v = config(o.path);
    fields(v, {"feed", "queueId", "quotaMiB", "minFreeMiB"});
    Feed feed(field(v, "feed"));
    history::QueueConfig cfg;
    cfg.queueId = positive(v, "queueId");
    auto quota = positive(v, "quotaMiB", 1 << 22);
    require(quota >= 4);
    cfg.bytes[0] = quota << 20;
    cfg.minFreeBytes = positive(v, "minFreeMiB", 1 << 30) << 20;
    if (o.validate)
        return;
    history::Collector spool(feed.directory + "/history", cfg);
    bool buffered = false;
    auto accept = [&](std::int64_t point, const StationAtomicSampleRecord &r) {
        history::Sample s{feed.sourceId, point, feed.mapping, static_cast<std::int64_t>(r.sourceEpoch),
            static_cast<std::int64_t>(r.sampleSeq), r.value, std::nullopt, r.receivedWallMs,
            r.quality == 1 ? 0U : (r.quality ? static_cast<unsigned>(r.quality) : 1U),
            (r.timeQuality & SourceTimeTrusted) && !(r.timeQuality & TimeInvalid) ? 0U : 1U,
            history::Stream::Telemetry};
        if (r.hasDeviceTs && r.deviceTsMs > 0)
            s.deviceTsMs = r.deviceTsMs;
        if (spool.offer(s, stationMonotonicMs()) == history::Admission::Buffered)
            buffered = true;
        else {
            std::fputs("history admission failed\n", stderr);
            require(!o.once);
        }
    };
    auto flush = [&](bool force) {
        spool.collect(stationMonotonicMs(), force);
        auto status = spool.status(history::Stream::Telemetry);
        if (status.high || status.gapPending || !status.lastError.empty())
            std::fputs("history storage pressure or gap\n", stderr);
        if (o.once && buffered)
            require(status.lastError.empty() && !status.gapPending && status.queued > 0);
    };
    feed.consume(accept, flush, o.once);
}
} // namespace
int main(int argc, char **argv) { return edge_gateway::daemon::launch(argc, argv, run, true); }
