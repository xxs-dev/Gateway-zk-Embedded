#pragma once
// Included in the P6-1 fixture namespace after Samples, Child and Temp.
namespace t = edge_gateway::telemetry;
using Db = t::detail::Database;

std::string telemetryConfig(const Samples &feed, const std::string &p, int bytes, int points = 0) {
    return "{\"feed\":" + feed.feed(p + "/sender") +
        R"(,"stationId":11,"epochLedger":)" + quote(p + "/epoch") +
        ",\"hmacKeyFile\":" + quote(p + "/key") +
        R"(,"scale":1,"replayMs":60000,"output":{"mode":"B","directory":)" +
        quote(p + "/ferry") + ",\"maxFiles\":2,\"maxBytes\":" + std::to_string(bytes) + "}" +
        (points ? ",\"maxBatchPoints\":" + std::to_string(points) : "") + "}";
}

t::KeyRing testKeys(const std::string &path) {
    t::Secret secret{};
    const auto key = readFile(path, true);
    REQUIRE(key.size() == secret.size());
    std::memcpy(secret.data(), key.data(), secret.size());
    return t::KeyRing({60000, 1000, 62000, 61000}, [secret](t::Number) { return secret; });
}

void smallFerry() {
    Temp dir;
    const auto &p = dir.path;
    Samples feed(p + "/source", "split");
    writeFile(p + "/epoch", "");
    REQUIRE(t::UnidirectionalFileFerry::pairBytes(34) == 1021);
    REQUIRE(t::UnidirectionalFileFerry::pairBytes(35) > 1024);
    for (const auto &bad : {telemetryConfig(feed, p, 1024, 35), telemetryConfig(feed, p, 195)}) {
        writeFile(p + "/cfg", bad);
        for (auto flag : {"--validate", "--once"}) {
            Child invalid("StationTelemetryDaemon", p + "/cfg", false, flag);
            invalid.finish(1, false);
            REQUIRE(contents(invalid.log).find("output.maxBytes") != std::string::npos);
        }
        REQUIRE(!fs::exists(p + "/sender/telemetry.db") && !fs::file_size(p + "/epoch"));
    }
    writeFile(p + "/cfg", telemetryConfig(feed, p, 1024));
    auto keys = testKeys(p + "/key");
    keys.provision({{11, 22, t::Stream::Telemetry}, t::Direction::ZoneIIToIII, 1, 1, 1, 2, 0, {}, false});
    for (int n = 1; n <= 64; ++n) feed.push(n);
    Child sender("StationTelemetryDaemon", p + "/cfg");
    feed.drained();
    int n = 0;
    for (auto count : {34U, 30U}) {
        fs::path marker;
        await([&] {
            for (const auto &file : fs::directory_iterator(p + "/ferry")) {
                if (file.path().extension() != ".manifest") continue;
                marker = file.path();
                return true;
            }
            return false;
        });
        const auto data = fs::path(marker).replace_extension(".batch");
        const auto frame = contents(data.string());
        REQUIRE(frame.size() + fs::file_size(marker) <= 1024);
        REQUIRE(contents(marker.string()) == "P21:1:" + std::to_string(frame.size()) + ":" +
                                             marker.stem().string() + "\n");
        auto batch = t::detail::decode(frame, t::detail::header(frame), keys, stationMonotonicMs());
        REQUIRE(batch.points.size() == count);
        for (const auto &point : batch.points) {
            ++n;
            REQUIRE(point.scaledValue == n && point.pointCode == (n - 1) % 3 + 1);
        }
        if (n < 64) {
            // Take the complete pair after the next frame was refused, under the ferry's writer lock.
            await([&] { return contents(sender.log).find("Mode B ferry refused") != std::string::npos; });
            Fd locked;
            locked.reset(open((p + "/ferry").c_str(), O_DIRECTORY | O_CLOEXEC));
            REQUIRE(!flock(locked.n, LOCK_EX) && fs::remove(marker) && fs::remove(data));
        }
    }
    sender.finish();
    REQUIRE(n == 64);
    REQUIRE(Db(p + "/sender/telemetry.db").run("SELECT count(*) FROM ring WHERE attempt>=0").at(0).n() == 2);
}

void actualTick() {
    Temp dir;
    const auto db = dir.path + "/ticks";
    auto keys = testKeys(dir.path + "/key");
    t::Number now = 1000;
    auto clock = [&] { return now; };
    auto allocate = [](auto, auto, auto previous, auto next) { return previous + 1 == next; };
    t::RingLimit limit{32 << 20, 1 << 20, 256 << 10, 150, 65536, 16384, 100, true};
    t::StationSender first(db, 11, 22, limit, keys, clock, allocate);
    t::Source src{11, 22, t::Stream::Telemetry};
    keys.provision({src, t::Direction::ZoneIIToIII, 1, 1, 1, 100, 0, {}, false});
    first.selectKey(src.stream, 1);
    unsigned calls = 0;
    auto send = [&](const auto &) { ++calls; return true; };
    using R = t::Result;
    REQUIRE(first.submit({src, 2, {{1, 42, 0, 1}}}) == R::PersistedLocally);
    now = 1099;
    REQUIRE(first.schedule(send) == R::HandedToDevice && calls == 1);
    auto row = Db(db).run("SELECT lastTick,ms FROM sender,elapsed").at(0);
    REQUIRE(row.n() == now && row.n(1) == now);
    now = 1100;
    REQUIRE(first.schedule(send) == R::RateLimited && calls == 1);
    now = 1098;
    REQUIRE(first.schedule(send) == R::Failed && calls == 1);
    now = 1198;
    t::StationSender next(db, 11, 22, limit, keys, clock, allocate);
    REQUIRE(first.schedule(send) == R::Failed && next.schedule(send) == R::RateLimited);
    now = 1199;
    REQUIRE(next.schedule(send) == R::HandedToDevice && calls == 2);
}

void historyRetention() {
    Temp dir;
    const auto base = dir.path + "/history/test";
    bool low = false;
    history::QueueConfig cfg;
    cfg.queueId = 1;
    cfg.batchSize = 2;
    cfg.probe = [&](const std::string &) { return low ? 0ULL : 1ULL << 32; };
    history::Collector spool(base, cfg, history::Collector::Profile::StationDaemon);
    using A = history::Admission;
    const auto lane = history::Stream::Telemetry;
    auto offer = [&](int n) {
        return spool.offer({22, 1, 2, 1, n, double(n), {}, 1000, 0, 0, lane}, n);
    };
    low = true;
    REQUIRE(offer(1) == A::Buffered && offer(2) == A::Buffered && offer(3) == A::Buffered);
    spool.collect(5, true);
    auto state = spool.daemonProgress(lane);
    REQUIRE(state.accepted == 3 && !state.persisted && state.backpressured);
    REQUIRE(offer(4) == A::Backpressured && !spool.status(lane).dropped.count);
    low = false;
    spool.collect(6, true);
    state = spool.daemonProgress(lane);
    REQUIRE(state.accepted == 3 && state.persisted == 3 && !state.backpressured);
    REQUIRE(offer(4) == A::Buffered);
    spool.collect(7, true);
    int n = 0;
    for (const auto &row : Db(base + ".0.db").run("SELECT body FROM history_payload ORDER BY n"))
        for (const auto &s : history::detail::decode(row.bytes())) {
            ++n;
            REQUIRE(s.sampleSeq == n && s.engineeringValue == n);
        }
    REQUIRE(n == 4 && spool.status(lane).lastError.empty());
}

enum class StopCase { Recover, Once, Terminate };
void storagePressure(bool historyMode, StopCase stop) {
    Temp dir;
    const auto &p = dir.path;
    Samples feed(p + "/source", "pressure");
    const auto db = p + (historyMode ? "/history/history.0.db" : "/sender/telemetry.db");
    const auto cfg = p + "/cfg";
    if (historyMode) {
        history::QueueConfig q;
        q.queueId = 1;
        q.minFreeBytes = 1 << 20;
        history::Collector init(p + "/history/history", q, history::Collector::Profile::StationDaemon);
        Db(db).run("CREATE TRIGGER refuse BEFORE INSERT ON history_spool "
                   "BEGIN SELECT RAISE(ABORT,'temporary storage failure'); END");
        writeFile(cfg, "{\"feed\":" + feed.feed(p + "/history") +
            R"(,"queueId":1,"quotaMiB":8,"minFreeMiB":1,"maxBatchSamples":2})");
    } else {
        auto keys = testKeys(p + "/key");
        t::StationSender init(db, 11, 22, {32 << 20, 1 << 20, 256 << 10, 150, 65536, 16384, 100},
                              keys, stationMonotonicMs, [](auto, auto, auto, auto) { return true; });
        writeFile(p + "/epoch", "x");
        // Occupy the full ordinary quota in a previous epoch, outside any scheduling budget.
        // Use 1 MiB rows so freeing space during recovery stays far below SQLite busy_timeout on slow eMMC.
        for (int k = 1; k <= 31; ++k)
            Db(db).run("INSERT INTO ring VALUES(0,1,?,?,zeroblob(1024*1024),-1)", {k, stationMonotonicMs()});
        writeFile(cfg, telemetryConfig(feed, p, 1024, 2));
    }
    for (int i = 1; i <= 4; ++i) feed.push(i);
    Child child(historyMode ? "StationHistoryDaemon" : "StationTelemetryDaemon", cfg, false,
                stop == StopCase::Once ? "--once" : nullptr);
    const auto warning = historyMode ? "history storage pressure" : "telemetry admission failed";
    await([&] { return contents(child.log).find(warning) != std::string::npos; });
    REQUIRE(feed.ring->freeSlots() == 62);
    if (stop == StopCase::Recover) {
        Db(db).run(historyMode ? "DROP TRIGGER refuse" : "DELETE FROM ring WHERE epoch=1 AND seq=1");
        feed.drained();
        child.finish();
    } else {
        if (stop == StopCase::Terminate) REQUIRE(!kill(child.pid, SIGTERM));
        child.finish(1, false);
        REQUIRE(contents(child.log).find("still unpersisted after final retries") != std::string::npos);
    }
    int n = 0;
    if (historyMode) {
        REQUIRE(!Db(db).run("SELECT lost FROM history_state").at(0).n());
        for (const auto &row : Db(db).run("SELECT body FROM history_payload ORDER BY n"))
            for (const auto &s : history::detail::decode(row.bytes())) {
                ++n;
                REQUIRE(s.sampleSeq == n && s.engineeringValue == n);
            }
    } else {
        for (const auto &row : Db(db).run("SELECT frame FROM ring WHERE epoch=2 ORDER BY seq")) {
            auto batch = t::detail::restore(row.bytes(), t::detail::header(row.bytes()));
            for (const auto &v : batch.points) {
                ++n;
                REQUIRE(v.scaledValue == n && v.pointCode == (n - 1) % 3 + 1);
            }
        }
    }
    REQUIRE(n == (stop == StopCase::Recover ? 4 : 0));
}
