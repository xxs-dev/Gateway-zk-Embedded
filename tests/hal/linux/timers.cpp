#include "peripherals.hpp"
#include "edge_gateway/hal/linux/rtc.hpp"
#include "edge_gateway/hal/linux/watchdog.hpp"
#include <sys/ioctl.h>
#include <linux/rtc.h>
#include <linux/watchdog.h>

namespace hal_test {
namespace {
struct TimerOps final : DeviceOps {
    mutable int opens = 0, calls = 0, feeds = 0, changes = 0, seconds = 30;
    bool drift = false, magic = true;
    unsigned long fail = 0;
    std::function<void()> duringQuery;
    rtc_time time{59, 59, 23, 29, 1, 124, 0, 0, 0};
    File input, output;
    TimerOps() {
        int pipes[2];
        CHECK(!pipe2(pipes, O_CLOEXEC | O_NONBLOCK));
        input = File(pipes[0]);
        output = File(pipes[1]);
    }
    int openDevice(const std::string& path, int flags, const Keys&) const override {
        ++opens;
        CHECK(flags & O_CLOEXEC);
        if (path == "/dev/rtc0") {
            CHECK((flags & O_ACCMODE) == O_RDONLY);
            return dup(input.number);
        }
        CHECK(path == "/dev/watchdog0" && (flags & O_ACCMODE) == O_WRONLY);
        return dup(output.number);
    }
    int control(int, unsigned long command, void* argument) const override {
        ++calls;
        if (command == fail) return -1;
        if (command == RTC_RD_TIME) *static_cast<rtc_time*>(argument) = time;
        else if (command == WDIOC_GETSUPPORT)
            static_cast<watchdog_info*>(argument)->options = WDIOF_SETTIMEOUT | (magic ? WDIOF_MAGICCLOSE : 0);
        else if (command == WDIOC_GETTIMEOUT) {
            *static_cast<int*>(argument) = seconds;
            if (duringQuery) duringQuery();
        }
        else if (command == WDIOC_SETTIMEOUT) {
            ++changes;
            seconds = *static_cast<int*>(argument) + drift;
        } else if (command == WDIOC_KEEPALIVE) ++feeds;
        else CHECK(false);
        return 0;
    }
};

struct Calendar : Rig {
    Temporary sys;
    std::shared_ptr<TimerOps> ops = std::make_shared<TimerOps>();
    fs::path name = sys.path / "class/rtc/rtc0/name";
    std::shared_ptr<LinuxRtcBackend> rtc = std::make_shared<LinuxRtcBackend>(
        manager, state, "rtc0", "rtc-pcf8563 6-0051", sys.path, ops);
    Calendar() {
        manager->aliases["rtc0"] = {"dev:254:0"};
        put(name, "rtc-pcf8563 6-0051\n");
    }
};

void calendar() {
    Calendar rig;
    auto& value = rig.ops->time;
    auto read = [&] { return rig.rtc->readTime("rtc0"); };
    auto stamp = read();
    CHECK(stamp && stamp.value().year == 2024 && stamp.value().month == 2 && stamp.value().day == 29);
    auto reject = [&](int& field, int bad) {
        auto saved = std::exchange(field, bad);
        fails(read(), ErrorCode::ReadbackFailed);
        field = saved;
    };
    for (int bad : {69, 8100, 123, 200}) reject(value.tm_year, bad);
    for (int bad : {-1, 12}) reject(value.tm_mon, bad);
    for (int bad : {0, 30}) reject(value.tm_mday, bad);
    for (int bad : {-1, 24}) reject(value.tm_hour, bad);
    for (int bad : {-1, 60}) {
        reject(value.tm_min, bad);
        reject(value.tm_sec, bad);
    }
    value.tm_year = 100;
    CHECK(read());
    rig.ops->fail = RTC_RD_TIME;
    fails(read(), ErrorCode::ReadbackFailed);
    rig.ops->fail = 0;
    put(rig.name, "other\n");
    const int opens = rig.ops->opens;
    CHECK(!read() && !rig.rtc->readTime("../rtc0") && rig.ops->opens == opens);
}

void readOnly() {
    Calendar rig;
    auto lease = rig.take("clock", BackendKind::Clock, {"dev:254:0"}, rig.rtc);
    auto evidence = rig.rtc->sample("rtc0");
    CHECK(evidence && !evidence.value().witnessed(rig.state->time));
    auto before = rig.ops->calls;
    fails(rig.rtc->restore(lease, "rtc0", rig.permit(lease, Action::RestoreClock)), ErrorCode::PermissionDenied);
    CHECK(before == rig.ops->calls);
}

struct Dog : Rig {
    const std::string name = "watchdog.sunxi-wdt";
    WatchdogSettings settings{"sunxi-wdt", "/dev/watchdog0", OwnerPolicy::Gateway, 5, 60, 15, true, false};
    std::shared_ptr<TimerOps> ops = std::make_shared<TimerOps>();
    std::shared_ptr<LinuxWatchdogBackend> backend;
    Dog() {
        profile.watchdogOwner = "gateway";
        manager->aliases[settings.id] = {"dev:242:0"};
    }
    Result<Assembly> startDog() {
        backend = std::make_shared<LinuxWatchdogBackend>(manager, state, settings, ops);
        return assembleOne(name, BackendKind::Watchdog, {"dev:242:0"}, backend);
    }
    Lease lease() {
        auto opened = startDog();
        CHECK(opened && !ops->opens && !ops->calls);
        return std::move(opened.value().leases.at(name));
    }
    Result<void> feed(Lease& lease) {
        return backend->feed(lease, permit(lease, Action::FeedWatchdog));
    }
};

void owners() {
    Dog rig;
    auto lease = rig.lease();
    for (auto owner : {OwnerPolicy::Unknown, OwnerPolicy::Vendor, OwnerPolicy::Init}) {
        CHECK(!rig.backend->acquire(lease, owner));
        CHECK(!rig.feed(lease));
        Dog blocked;
        blocked.settings.policy = owner;
        fails(blocked.startDog(), ErrorCode::PermissionDenied);
        CHECK(blocked.backend->owner("sunxi-wdt").value() == owner);
        CHECK(!blocked.backend->acquire(lease, OwnerPolicy::Gateway));
        CHECK(!blocked.backend->feed(lease, rig.permit(lease, Action::FeedWatchdog)));
        CHECK(!blocked.ops->opens && !blocked.ops->calls);
    }
    CHECK(!rig.ops->opens && !rig.ops->calls);
}

void permission() {
    Dog rig;
    auto lease = rig.lease();
    auto permit = rig.permit(lease, Action::FeedWatchdog);
    CHECK(rig.backend->acquire(lease, OwnerPolicy::Gateway));
    ++rig.manager->revision;
    fails(rig.backend->feed(lease, permit), ErrorCode::PermissionDenied);
    CHECK(!rig.ops->opens && !rig.ops->calls);
    permit = rig.permit(lease, Action::FeedWatchdog);
    CHECK(rig.backend->feed(lease, permit));
    CHECK(rig.backend->timeout(lease).value() == 15 && rig.ops->changes == 1);
    CHECK(rig.feed(lease) && rig.ops->feeds == 2 && rig.ops->opens == 1 && rig.ops->changes == 1);
    const int before = rig.ops->calls;
    rig.state->time += 3s;
    fails(rig.backend->feed(lease, permit), ErrorCode::StaleManifest);
    auto latest = rig.permit(lease, Action::FeedWatchdog);
    rig.manager->locks.active->revoke("dev:242:0");
    fails(rig.backend->feed(lease, latest), ErrorCode::StaleManifest);
    CHECK(rig.ops->calls == before);
    Dog late;
    auto next = late.lease();
    CHECK(late.backend->acquire(next, OwnerPolicy::Gateway));
    late.ops->duringQuery = [&] { late.state->time += 3s; };
    CHECK(!late.feed(next));
    CHECK(late.ops->opens == 1 && !late.ops->changes && !late.ops->feeds);
}

void timeout() {
    Dog invalid;
    invalid.settings.requested = 61;
    CHECK(!invalid.startDog() && !invalid.ops->opens);
    for (int index = 0; index < 7; ++index) {
        Dog rig;
        if (index == 0) rig.ops->seconds = 61;
        if (index == 1) rig.ops->seconds = 4;
        if (index == 2) rig.ops->drift = true;
        if (index == 3) rig.ops->fail = WDIOC_GETSUPPORT;
        if (index == 4) rig.ops->fail = WDIOC_GETTIMEOUT;
        if (index == 5) rig.ops->fail = WDIOC_SETTIMEOUT;
        if (index == 6) rig.ops->fail = WDIOC_KEEPALIVE;
        auto lease = rig.lease();
        CHECK(rig.backend->acquire(lease, OwnerPolicy::Gateway));
        fails(rig.feed(lease), ErrorCode::ReadbackFailed);
        fails(rig.feed(lease), ErrorCode::ReadbackFailed);
        CHECK(rig.ops->opens == 1 && rig.ops->feeds == 0);
    }
}

void closePolicy() {
    for (bool allow : {true, false}) for (bool nowayout : {true, false}) for (bool magic : {true, false}) {
        Dog rig;
        rig.ops->magic = magic;
        rig.settings.allowMagicClose = allow;
        rig.settings.nowayout = nowayout;
        rig.settings.requested.reset();
        {
            auto lease = rig.lease();
            CHECK(rig.backend->acquire(lease, OwnerPolicy::Gateway) && rig.feed(lease));
            CHECK(!rig.ops->changes && rig.backend->timeout(lease).value() == 30);
        }
        char bytes[2]{};
        auto count = ::read(rig.ops->input.number, bytes, sizeof bytes);
        if (allow && !nowayout && magic) CHECK(count == 1 && bytes[0] == 'V');
        else CHECK(count == -1 && errno == EAGAIN);
    }
}
}

Cases timerTests() {
    return {{"rtc_calendar", calendar}, {"rtc_readonly", readOnly}, {"watchdog_owners", owners},
            {"watchdog_permit", permission}, {"watchdog_timeout", timeout}, {"watchdog_close", closePolicy}};
}
}
