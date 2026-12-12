#include "station_sample_test_support.hpp"
#include <cmath>
#include <csignal>
#include <sys/socket.h>
#include <sys/wait.h>
#include <thread>
using namespace station_test;
namespace {
using State = StationTimeState;
void boundaries() {
    std::int64_t t = 100;
    StationClockGuard g(10, [&] { return t; });
    recover(g, t);
    for (double offset : {5., 5.001, 50., 50.001}) {
        auto o = normal(++t);
        o.offsetMs = -offset;
        g.observe(o);
        CHECK(g.snapshot().state ==
              (offset <= 5 ? State::Normal : (offset <= 50 ? State::Warning : State::Desync)));
        CHECK(bool(g.grant(g.challenge()).epoch()) == (offset <= 5));
    }
    for (int i = 1; i <= 9; ++i) {
        auto o = normal(++t);
        g.observe(o);
        g.observe(o);
        CHECK(g.snapshot().state == State::Desync);
    }
    g.observe(normal(++t));
    CHECK(g.snapshot().state == State::Normal);
    t += 1999;
    CHECK(g.snapshot().state == State::Normal);
    auto p = g.grant(g.challenge());
    CHECK(p.deadline() == t + 1);
    ++t;
    CHECK(g.snapshot().state == State::Desync && !g.usable(p, p.epoch()));
    for (unsigned fault = 0; fault < 6; ++fault) {
        StationClockGuard g(11, [&] { return t; });
        recover(g, t);
        auto old = g.grant(g.challenge());
        auto o = normal(++t);
        if (fault == 0)
            o.systemLocked = false;
        if (fault == 1)
            o.sourceAuthorized = false;
        if (fault == 2)
            o.sourceLocked = false;
        if (fault == 3)
            o.phcChainTrusted = false;
        if (fault == 4)
            o.eventChannelHealthy = false;
        if (fault == 5)
            o.offsetMs = NAN;
        g.observe(o);
        CHECK(g.snapshot().state == State::Desync && g.snapshot().clockEpoch != old.epoch());
    }
}
void permitsAndEvents() {
    std::int64_t t = 100;
    StationClockGuard g(2, [&] { return t; });
    recover(g, t);
    auto c = g.challenge();
    auto wrong = c;
    ++wrong.nonce;
    CHECK(!g.grant(wrong).epoch());
    t += 25;
    auto p = g.grant(c, 3);
    CHECK(p.epoch() && p.deadline() == c.started + 77 && !g.grant(c).epoch());
    t = p.deadline() - 1;
    CHECK(g.usable(p, p.epoch()));
    ++t;
    CHECK(!g.usable(p, p.epoch()));
    auto expired = g.challenge();
    t += 80;
    CHECK(!g.grant(expired).epoch());
    auto old = g.grant(g.challenge());
    auto o = normal(++t);
    o.clockStepEpoch += 2; // stepped and stepped back. No notifications, zero net drift.
    g.observe(o);
    CHECK(g.snapshot().clockEpoch != old.epoch() && !g.usable(old, old.epoch()));
    for (int i = 0; i < 10; ++i) {
        ++o.wallMs;
        o.monoMs = ++t;
        g.observe(o);
    }
    CHECK(g.snapshot().state == State::Desync && !g.challenge().nonce);
    g.notifyEvent(o.collectorEpoch, ++o.eventSeq, o.clockStepEpoch, ++o.sourceSwitchEpoch);
    for (int i = 0; i < 10; ++i) {
        ++o.wallMs;
        o.monoMs = ++t;
        g.observe(o);
    }
    CHECK(g.snapshot().state == State::Normal);
    old = g.grant(g.challenge());
    o.eventSeq += 3;
    ++o.wallMs;
    o.monoMs = ++t;
    g.observe(o);
    CHECK(!g.usable(old, old.epoch()) && g.snapshot().state == State::Desync);
    for (int i = 0; i < 10; ++i) {
        ++o.wallMs;
        o.monoMs = ++t;
        g.observe(o);
    }
    auto started = t;
    old = g.grant(g.challenge());
    g.notifyEvent(o.collectorEpoch, ++o.eventSeq, o.clockStepEpoch, ++o.sourceSwitchEpoch);
    CHECK(!g.usable(old, old.epoch()) && t - started <= 100);
    for (int i = 0; i < 10; ++i) {
        ++o.wallMs;
        o.monoMs = ++t;
        g.observe(o);
    }
    old = g.grant(g.challenge());
    ++o.collectorEpoch;
    ++o.wallMs;
    o.monoMs = ++t;
    g.observe(o);
    CHECK(g.snapshot().state == State::Desync && !g.usable(old, old.epoch()));
    for (int i = 0; i < 10; ++i) {
        ++o.wallMs;
        o.monoMs = ++t;
        g.observe(o);
    }
    old = g.grant(g.challenge());
    o.wallMs -= 40;
    o.monoMs = ++t;
    g.observe(o);
    CHECK(!g.usable(old, old.epoch()));
    g.collectorStopped();
    CHECK(g.snapshot().state == State::Desync);
    auto newCollector = ++o.collectorEpoch;
    for (int i = 0; i <= 10; ++i) {
        o = normal(++t);
        o.collectorEpoch = newCollector;
        g.observe(o);
    }
    CHECK(g.snapshot().state == State::Normal);
    c = g.challenge();
    t += 1960;
    CHECK(!g.grant(c).epoch());
    c = g.challenge();
    t += 12;
    auto shortLease = g.grant(c, 1);
    CHECK(shortLease.deadline() == c.started + 40 - 12 - 1);
    o = normal(++t);
    o.collectorEpoch = newCollector;
    o.eventProofUntil = t + 3;
    g.observe(o);
    CHECK(g.grant(g.challenge()).deadline() == t + 3);
}
void measurementFences() {
    std::int64_t t = 10000;
    StationClockGuard g(31, [&] { return t; });
    recover(g, t);
    const auto event = t;
    g.notifyEvent(4, 11, 1, 0);
    for (int i = 0; i < 21; ++i) {
        auto o = normal(++t);
        o.eventSeq = 11;
        o.clockStepEpoch = 1;
        if (i < 11) o.measurementAgeMs = t - event + (i < 10 ? 100 : 0);
        g.observe(o);
        CHECK(bool(g.grant(g.challenge()).serial()) == (i == 20)); // no pre-event or equal-bound evidence
    }
    StationClockGuard d(32, [&] { return t; });
    recover(d, t);
    auto o = normal(++t);
    o.measurementAgeMs = 1999;
    d.observe(o);
    const auto end = d.grant(d.challenge()).deadline();
    CHECK(end == t + 1);
    o.measurementAgeMs = 0;
    d.observe(o);
    t = end;
    CHECK(!d.grant(d.challenge()).serial());
    StationClockGuard source(33, [&] { return t; });
    for (int i = 0; i < 20; ++i) {
        o = normal(++t);
        o.referenceUtcSec = o.ingressTaiNs = 1 + i / 2;
        source.observe(o);
        CHECK(bool(source.challenge().nonce) == (i >= 18));
    }
    const auto last = t - 1;
    t = last + 1999;
    o.monoMs = t;
    o.wallMs = t + 100000;
    source.observe(o);
    CHECK(source.grant(source.challenge()).deadline() == last + 2000);
    ++t;
    source.observeEvents({true, 4, 10, 0, 0, t + 40});
    CHECK(!source.challenge().nonce);
    StationClockGuard lost(34, [&] { return t; });
    recover(lost, t);
    lost.observeEvents({true, 4, 10, 0, 0, t + 40});
    t += 40;
    lost.observeEvents({true, 4, 10, 0, 0, t + 40});
    for (int i = 0; i < 20; ++i) lost.observe(normal(++t));
    CHECK(!lost.challenge().nonce);
}
void independentClocks() {
    std::int64_t serverNow = 900000, local = 25;
    StationClockGuard server(17, [&] { return serverNow; });
    recover(server, serverNow);
    auto epoch = server.snapshot().clockEpoch;
    StationPermitClient client(99, [&] { return local; });
    StationPermitReply saved;
    auto p = client.acquire(epoch, 3, [&](auto request) {
        local += 13;
        saved = server.answer(request);
        return saved;
    });
    CHECK(p.epoch() == epoch && p.deadline() == 25 + 80 - 3 && p.clientUsable(epoch));
    client.invalidate();
    CHECK(!p.clientUsable(epoch));
    CHECK(!client.acquire(epoch, 0, [&](auto) { return saved; }).epoch());
    serverNow += 1980;
    local = 70;
    p = client.acquire(epoch, 2, [&](auto request) {
        auto reply = server.answer(request);
        local += 11;
        return reply;
    });
    CHECK(p.deadline() == 70 + 20 - 2); // 20 ms of parent life; entire RTT and uncertainty charged
    CHECK(!client
               .acquire(epoch, 0,
                        [&](auto request) {
                            local += 80;
                            return server.answer(request);
                        })
               .epoch());
}
void blindInterval() {
    struct Offline final : StationTimeCollector {
        std::int64_t time = 1000;
        std::uint64_t step = 0, sw = 0, seq = 1;
        StationEventWatermark events() override { return {true, 4, seq, step, sw, INT64_MAX}; }
        StationTimeObservation sample() override {
            auto o = normal(time);
            o.clockStepEpoch = step;
            o.sourceSwitchEpoch = sw;
            o.eventSeq = seq;
            return o;
        }
    } sensor;
    StationClockGuard g(8, [&] { return sensor.time; });
    for (int i = 0; i < 10; ++i) {
        ++sensor.time;
        g.poll(sensor);
    }
    auto epoch = g.snapshot().clockEpoch;
    auto permit = g.grant(g.challenge());
    auto t0 = ++sensor.time;
    sensor.step += 2;
    sensor.sw += 2;
    sensor.seq += 4; // no notifyEvent
    sensor.time = t0 + 999;
    auto detect = sensor.time;
    g.poll(sensor);
    CHECK(detect - t0 <= 1000 && g.snapshot().state == State::Desync && g.snapshot().clockEpoch != epoch &&
          !g.usable(permit, epoch) && sensor.time - detect <= 100);
    for (int i = 0; i < 10; ++i) {
        ++sensor.time;
        g.poll(sensor);
    }
    CHECK(g.snapshot().state == State::Desync && !g.challenge().nonce);
    ++sensor.seq;
    ++sensor.sw;
    ++sensor.time;
    g.poll(sensor);
    for (int i = 0; i < 10; ++i) {
        ++sensor.time;
        g.poll(sensor);
    }
    CHECK(g.snapshot().state == State::Normal);
    g.observeEvents({});
    CHECK(g.snapshot().state == State::Desync);
}
void solWatermarks() {
    std::int64_t t = 1000;
    StationClockGuard g(22, [&] { return t; });
    recover(g, t);
    g.notifyEvent(4, 12, 2, 1);
    for (int i = 0; i < 11; ++i) {
        g.observe(normal(++t));
        CHECK(g.snapshot().state != State::Normal && !g.grant(g.challenge()).epoch());
    }
    // An older collector cannot be used to handshake away the gap, either.
    g.notifyEvent(3, 90, 3, 4);
    for (int i = 0; i < 11; ++i) {
        auto o = normal(++t);
        o.eventSeq = 12;
        o.clockStepEpoch = 2;
        o.sourceSwitchEpoch = 1;
        g.observe(o);
    }
    CHECK(!g.challenge().nonce);
    // Sol's direct delivery: pre-event measurement relabelled after notify, followed by exactly nine fresh ones.
    StationClockGuard delivery(24, [&] { return t; });
    recover(delivery, t);
    auto pre = normal(++t);
    delivery.notifyEvent(4, 11, 1, 1);
    ++t;
    pre.eventSeq = 11;
    pre.clockStepEpoch = pre.sourceSwitchEpoch = 1;
    delivery.observe(pre);
    for (int i = 1; i <= 10; ++i) {
        auto post = normal(++t);
        post.eventSeq = 11;
        post.clockStepEpoch = post.sourceSwitchEpoch = 1;
        delivery.observe(post);
        CHECK(bool(delivery.challenge().nonce) == (i == 10));
    }
    struct Crossing : StationTimeCollector {
        std::int64_t t = 2000;
        std::uint64_t seq = 10;
        bool cross = false;
        StationClockGuard *guard = nullptr;
        StationEventWatermark events() override { return {true, 4, seq, seq - 10, 0, INT64_MAX}; }
        StationTimeObservation sample() override {
            auto o = normal(t); // values measured BEFORE the callback
            if (cross) {
                cross = false;
                ++seq;
                guard->observeEvents(events());
            }
            o.eventSeq = seq;
            o.clockStepEpoch = seq - 10;
            return o; // deliberately mislabelled
        }
    } c;
    StationClockGuard guard(23, [&] { return c.t; });
    c.guard = &guard;
    for (int i = 0; i < 10; ++i) {
        ++c.t;
        guard.poll(c);
    }
    CHECK(guard.challenge().nonce);
    c.cross = true;
    ++c.t;
    guard.poll(c);
    for (int i = 0; i < 9; ++i) {
        ++c.t;
        guard.poll(c);
        CHECK(!guard.challenge().nonce);
    }
    ++c.t;
    guard.poll(c);
    CHECK(guard.challenge().nonce);
}
void lostNotificationOnRealClock() {
    StationClockGuard issuer(13), unrelated(13);
    auto start = stationMonotonicMs() - 10;
    for (int i = 0; i < 10; ++i) {
        auto o = normal(++start);
        issuer.observe(o);
        unrelated.observe(o);
    }
    auto epoch = issuer.snapshot().clockEpoch;
    auto local = issuer.grant(issuer.challenge());
    CHECK(issuer.usable(local, epoch) && !unrelated.usable(local, epoch));
    StationPermitClient outlet(2);
    auto permit = outlet.acquire(epoch, 0, [&](auto request) { return issuer.answer(request); });
    CHECK(permit.clientUsable(epoch));
    auto t0 = stationMonotonicMs();
    auto o = normal(t0);
    o.clockStepEpoch = 2;
    o.eventSeq += 2;
    issuer.observe(o);
    CHECK(issuer.snapshot().state == State::Desync); // loss: deliberately no outlet.invalidate()
    while (permit.clientUsable(epoch))
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    auto elapsed = stationMonotonicMs() - t0;
    CHECK(elapsed <= 100);
    std::cout << "detected round-trip step, notification lost: " << elapsed << " ms to receiver fence\n";
}
void stoppedIssuer() {
    int ipc[2];
    CHECK(socketpair(AF_UNIX, SOCK_SEQPACKET, 0, ipc) == 0);
    pid_t child = fork();
    CHECK(child >= 0);
    if (!child) {
        close(ipc[0]);
        StationClockGuard server(11);
        auto start = stationMonotonicMs() - 10;
        for (int i = 0; i < 10; ++i)
            server.observe(normal(++start));
        auto epoch = server.snapshot().clockEpoch;
        StationPermitRequest request{};
        if (send(ipc[1], &epoch, sizeof(epoch), 0) != sizeof(epoch) ||
            recv(ipc[1], &request, sizeof(request), 0) != sizeof(request))
            _exit(1);
        auto reply = server.answer(request);
        if (send(ipc[1], &reply, sizeof(reply), 0) != sizeof(reply))
            _exit(2);
        raise(SIGSTOP);
        _exit(0);
    }
    close(ipc[1]);
    std::uint64_t epoch{};
    CHECK(recv(ipc[0], &epoch, sizeof(epoch), 0) == sizeof(epoch));
    StationPermitClient client(12);
    auto t0 = stationMonotonicMs();
    auto p = client.acquire(epoch, 0, [&](auto request) {
        StationPermitReply reply;
        CHECK(send(ipc[0], &request, sizeof(request), 0) == sizeof(request));
        CHECK(recv(ipc[0], &reply, sizeof(reply), 0) == sizeof(reply));
        return reply;
    });
    int status = 0;
    CHECK(waitpid(child, &status, WUNTRACED) == child && WIFSTOPPED(status));
    bool live = p.clientUsable(epoch);
    while (p.clientUsable(epoch))
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    auto elapsed = stationMonotonicMs() - t0;
    kill(child, SIGCONT);
    CHECK(waitpid(child, &status, 0) == child && WIFEXITED(status) && WEXITSTATUS(status) == 0);
    close(ipc[0]);
    CHECK(live && elapsed <= 100);
    std::cout << "stopped issuer to independent outlet expiry: " << elapsed << " ms\n";
}
void evidence() {
    StationLinuxEvidence e{
        "Reference ID : 50484330 (PHC0)\nSystem time : 0.004 seconds slow of NTP time\nLeap status : Normal\n",
        "#* PHC0 0 4 377 3\n",
        " portState SLAVE\n master_offset -1000000\n gmTimeBaseIndicator 0x0001\n gmPresent true\n gmIdentity "
        "a.b.c\n",
        true};
    auto o = parseStationLinuxEvidence(e, {"PHC0", "a.b.c"});
    CHECK(o.offsetMs == 5 && o.phcChainTrusted && o.sourceAuthorized && o.systemLocked && o.sourceLocked);
    CHECK(o.errorBoundUs == UINT32_MAX && o.measurementAgeMs == INT64_MAX);
    auto bounded = e;
    bounded.kernelTaiOffset = 37;
    bounded.wallMs = 1704067200500;
    bounded.taiNs = 1704067237500000000;
    bounded.sources = "#* PHC0 0 1 377 0\n";
    bounded.tracking =
        "Reference ID : 50484330 (PHC0)\nSystem time : 0.001 seconds fast of NTP time\nLeap status : Normal\n"
        "Root delay : 0.002 seconds\nRoot dispersion : 0.001 seconds\nUpdate interval : 1.0 seconds\nRef time "
        "(UTC) : Mon Jan 01 00:00:00 2024\n";
    bounded.pmc +=
        "currentUtcOffset 37\ngm.ClockAccuracy 0x20\nmeanPathDelay 500000\ntotalTimeInaccuracy "
        "500000\ningress_time 1704067236400000000\nptpTimescale 1\ncurrentUtcOffsetValid 1\ntimeTraceable 1\n";
    auto b = parseStationLinuxEvidence(bounded, {"PHC0", "a.b.c"});
    CHECK(b.errorBoundUs == 5000 && b.measurementAgeMs == 1100);
    CHECK(b.referenceUtcSec == 1704067200 && b.ingressTaiNs == 1704067236400000000);
    std::int64_t t = 1000;
    StationClockGuard guard(27, [&] { return t; });
    auto send = [&] {
        auto v = normal(++t);
        v.offsetMs = b.offsetMs;
        v.errorBoundUs = b.errorBoundUs;
        v.measurementAgeMs = b.measurementAgeMs;
        guard.observe(v);
    };
    for (int i = 0; i < 10; ++i)
        send();
    CHECK(guard.snapshot().crossNodeComparable && guard.challenge().nonce);
    t += 899;
    CHECK(guard.grant(guard.challenge()).deadline() == t + 1);
    ++t;
    CHECK(!guard.challenge().nonce);
    ++b.errorBoundUs;
    for (int i = 0; i < 11; ++i)
        send();
    CHECK(!guard.snapshot().crossNodeComparable && !guard.challenge().nonce);
    bounded.sources = "#* PHC0 0 1 377 1\n";
    b = parseStationLinuxEvidence(bounded, {"PHC0", "a.b.c"});
    CHECK(b.measurementAgeMs == 2000);
    for (int i = 0; i < 11; ++i)
        send();
    CHECK(!guard.challenge().nonce);
    CHECK(stationTimeDiagnostic(guard.snapshot()).find("\"reason\":\"measurement\"") != std::string::npos);
    CHECK(stationTimeDiagnostic(guard.snapshot()).find("\"historical\":true") != std::string::npos);
    CHECK(!parseStationLinuxEvidence(e, {"PHC1", "a.b.c"}).sourceAuthorized);
    e.pmc += "portState SLAVE\n";
    CHECK(!parseStationLinuxEvidence(e, {"PHC0", "a.b.c"}).phcChainTrusted);
    e.tracking = "System time : NaN seconds fast of NTP time";
    CHECK(!std::isfinite(parseStationLinuxEvidence(e, {}).offsetMs));
    auto q = stationProtocolQuality(7, false, true);
    CHECK(q.valueValid && !q.iec104IV && !q.iec104NT && !q.sourceTimeTrusted && !q.crossNodeComparable &&
          q.cp56IV && !q.iec103TimeValid && !q.mmsQInvalid && q.mmsClockNotSynchronized);
    q = stationProtocolQuality(7, true, false);
    CHECK(!q.valueValid && !q.iec104IV && q.iec104NT && q.mmsQInvalid);
    q = stationProtocolQuality(TimeInvalid | ValueValid, true, true);
    CHECK(!q.sourceTimeTrusted && q.valueValid && q.mmsClockNotSynchronized);
    q = stationProtocolQuality(0, true, true);
    CHECK(q.iec104IV && q.cp56IV);
    CHECK(stationTimeDiagnostic({}).find("\"offsetMs\":null") != std::string::npos);
}
} // namespace
int main() {
    try {
        boundaries();
        permitsAndEvents();
        measurementFences();
        independentClocks();
        blindInterval();
        solWatermarks();
        stoppedIssuer();
        lostNotificationOnRealClock();
        evidence();
        return 0;
    } catch (const std::exception &ex) {
        std::cerr << ex.what() << '\n';
        return 1;
    }
}
