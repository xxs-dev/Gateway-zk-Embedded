#pragma once
#include "station_daemon.hpp"
#include <cmath>
#include <sys/mman.h>

namespace edge_gateway::daemon {
struct Feed {
    const StationSourceId identity;
    const std::string name, directory;
    const std::int64_t sourceId, mapping;
    const bool tap;
    Fd dir;
    std::map<std::string, std::int64_t> points;
    explicit Feed(const JsonValue &v) : identity(source(v)), name(text(v, "ring")), directory(text(v, "directory")),
        sourceId(positive(v, "sourceId")), mapping(positive(v, "mappingEpoch")), tap(field(v, "observer").asBool()) {
        fields(v, {"node", "device", "ring", "directory", "sourceId", "mappingEpoch", "points", "observer"});
        require(name.rfind("/gz_sas_", 0) == 0 && name.size() >= 9 && name.size() <= 180 && name.find_first_not_of(
                    "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_-", 1) == name.npos);
        std::set<std::int64_t> ids;
        for (auto &p : field(v, "points").asArray().values) {
            fields(*p, {"code", "id"});
            auto n = positive(*p, "id");
            auto code = id(*p, "code");
            require(code.size() < 64 && points.emplace(code, n).second && ids.insert(n).second);
        }
        require(!points.empty());
        safeDirectory(dir, directory);
        struct statfs fs{};
        require(!fstatfs(dir.n, &fs) && fs.f_type == EXT4_SUPER_MAGIC);
    }
    template <class Accept, class Flush> void consume(Accept accept, Flush flush, bool once) const {
        using Ring = StationAtomicSampleRing;
        Ring::Observer observer;
        std::unique_ptr<Ring> reader;
        struct stat original{};
        if (!tap) {
            Fd file;
            file.reset(shm_open(name.c_str(), O_RDONLY | O_CLOEXEC, 0));
            require(!fstat(file.n, &original));
            reader = Ring::openReader(name, identity);
        }
        bool received = false;
        auto deadline = stationMonotonicMs() + 5000;
        while (!stopping) {
            if (reader) {
                Fd file;
                struct stat st{};
                file.reset(shm_open(name.c_str(), O_RDONLY | O_CLOEXEC, 0));
                require(!fstat(file.n, &st) && st.st_ino == original.st_ino && st.st_dev == original.st_dev);
            }
            for (int i = 0; i < 256 && !stopping; ++i) {
                StationAtomicSampleRecord r{};
                StationRingResult result;
                if (tap)
                    result = observer.read(name, identity, r);
                else {
                    CommittedStationSample sample;
                    result = reader->consume(sample);
                    if (result == StationRingResult::Ok && sample.current())
                        r = sample.record();
                    else if (result == StationRingResult::Ok)
                        result = StationRingResult::Gap;
                }
                if (result == StationRingResult::Empty)
                    break;
                if (result == StationRingResult::Gap) {
                    std::fputs("SAS1 discontinuity\n", stderr);
                    break;
                }
                require(result == StationRingResult::Ok && r.mappingEpoch == static_cast<std::uint64_t>(mapping) &&
                        r.sourceEpoch <= INT64_MAX && r.sampleSeq <= INT64_MAX);
                auto point = points.find(r.pointCode);
                if (point == points.end())
                    continue;
                if (!std::isfinite(r.value)) {
                    std::fprintf(stderr, "SAS1 no finite sample: quality=%d\n", r.quality);
                    continue;
                }
                const auto now = stationMonotonicMs();
                if (r.quality == 1 && (now < r.receivedMonotonicMs || !(r.timeQuality & ValueValid) ||
                    !r.hasDeviceTs || r.deviceTsMs <= 0 || r.deviceTsMs > r.receivedWallMs ||
                    r.receivedWallMs - r.deviceTsMs >= r.maxAgeMs ||
                    now - r.receivedMonotonicMs >= r.maxAgeMs - (r.receivedWallMs - r.deviceTsMs)))
                    r.quality = 0;
                accept(point->second, r);
                received = true;
            }
            flush((once && received) || stopping);
            if (once && received)
                return;
            require(!once || stationMonotonicMs() < deadline);
            poll(nullptr, 0, 20);
        }
        flush(true);
    }
};
} // namespace edge_gateway::daemon
