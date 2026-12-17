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
    std::function<void()> duringQuery, afterLocate;
    bool noSet = false, rewrite = false;
    mutable int opened = -1;
    mutable unsigned queries = 0;
    rtc_time time{59, 59, 23, 29, 1, 124, 0, 0, 0};
    File input, output;
    TimerOps() {
        int pipes[2];
        CHECK(!pipe2(pipes, O_CLOEXEC | O_NONBLOCK));
        input = File(pipes[0]);
        output = File(pipes[1]);
    }
    int locate(const std::string& path, const Keys& keys) const override {
        CHECK(path == "/dev/watchdog0" && keys == Keys{"dev:242:0"});
        int pin = dup(output.number);
        if (afterLocate) afterLocate();
        return pin;
    }
    int badStat = 0;
    mutable int verifications = 0;
    bool verifyLocated(int pin, int descriptor, const Keys& expected) const override {
        ++verifications;
        // 保留计时器持有的真管道。仅对第一个或第二个 fstat 传无效描述符。
        if (badStat) {
            errno = 0;
            bool valid = DeviceOps::verifyLocated(badStat == 1 ? -1 : pin,
                                                  badStat == 2 ? -1 : descriptor, expected);
            CHECK(!valid && errno == EBADF);
            return false;
        }
        return linux_detail::sameFile(pin, descriptor);
    }
    int openLocated(int pin, int flags) const override {
        ++opens;
        CHECK((flags & O_ACCMODE) == O_WRONLY && (flags & O_CLOEXEC));
        return opened = dup(pin);
    }
    int openDevice(const std::string& path, int flags, const Keys& keys) const override {
        CHECK(keys == Keys{"dev:1:3"});
        ++opens;
        CHECK(flags & O_CLOEXEC);
        CHECK(path == "/dev/rtc0" && (flags & O_ACCMODE) == O_RDONLY);
        return ::open("/dev/null", flags);
    }
    int control(int, unsigned long command, void* argument) const override {
        ++calls;
        if (command == fail) return -1;
        if (command == RTC_RD_TIME) *static_cast<rtc_time*>(argument) = time;
        else if (command == WDIOC_GETSUPPORT)
            static_cast<watchdog_info*>(argument)->options = (noSet ? 0 : WDIOF_SETTIMEOUT) | (magic ? WDIOF_MAGICCLOSE : 0);
        else if (command == WDIOC_GETTIMEOUT) {
            ++queries;
            *static_cast<int*>(argument) = seconds;
            if (duringQuery) duringQuery();
        }
        else if (command == WDIOC_SETTIMEOUT) {
            ++changes;
            if (rewrite) ++*static_cast<int*>(argument);
            seconds = *static_cast<int*>(argument) + drift;
        } else if (command == WDIOC_KEEPALIVE) ++feeds;
        else CHECK(false);
        return 0;
    }
};

struct Calendar : Rig {
    Temporary sys;
    std::shared_ptr<TimerOps> ops = std::make_shared<TimerOps>();
    std::string parent = "devices/platform/6-0051/rtc";
    fs::path name = sys.path / parent / "rtc0/name";
    std::shared_ptr<LinuxRtcBackend> rtc = std::make_shared<LinuxRtcBackend>(
        manager, state, "rtc0", "rtc-pcf8563 6-0051", parent, sys.path, ops);
    Calendar() {
        manager->aliases["rtc0"] = {"dev:1:3"};
        put(name.parent_path() / "dev", "1:3\n");
        fs::create_directories(sys.path / "class/rtc");
        fs::create_directory_symlink(name.parent_path(), sys.path / "class/rtc/rtc0");
        put(name, "rtc-pcf8563 6-0051\n");
    }
};

void calendar() {
    Calendar rig;
    auto& value = rig.ops->time;
    auto read = [&] { return rig.rtc->readTime("rtc0"); };
    CHECK(!read() && !rig.rtc->sample("rtc0") && !rig.ops->opens);
    auto lease = rig.take("clock", BackendKind::Clock, {"dev:1:3"}, rig.rtc);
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
    auto lease = rig.take("clock", BackendKind::Clock, {"dev:1:3"}, rig.rtc);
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

void rtcLease() {
    Calendar rig;
    {
        auto lease = rig.take("clock", BackendKind::Clock, {"dev:1:3"}, rig.rtc);
        const int opens = rig.ops->opens;
        rig.manager->aliases["rtc0"] = {"dev:1:5"};
        CHECK(!rig.rtc->sample("rtc0"));
        rig.manager->aliases["rtc0"] = {"dev:1:3"};
        put(rig.name.parent_path() / "dev", "1:5\n");
        CHECK(!rig.rtc->readTime("rtc0"));
        put(rig.name.parent_path() / "dev", "1:3\n");
        ++rig.state->current;
        CHECK(!rig.rtc->sample("rtc0"));
        --rig.state->current;
        rig.manager->locks.active->revoke("dev:1:3");
        CHECK(!rig.rtc->sample("rtc0") && opens == rig.ops->opens);
    }
    CHECK(!rig.rtc->readTime("rtc0") && !rig.rtc->sample("rtc0"));
}

void rtcTopology() {
    Calendar rig;
    auto lease = rig.take("clock", BackendKind::Clock, {"dev:1:3"}, rig.rtc);
    auto link = rig.sys.path / "class/rtc/rtc0";
    auto other = rig.sys.path / "devices/platform/other/rtc/rtc0";
    put(other / "name", get(rig.name));
    put(other / "dev", "1:3\n");
    fs::remove(link);
    fs::create_directory_symlink(other, link);
    CHECK(!rig.rtc->sample("rtc0"));
    fs::remove(link);
    fs::create_directory_symlink(rig.name.parent_path(), link);
    CHECK(rig.rtc->readTime("rtc0"));
    fs::rename(rig.name.parent_path(), rig.name.parent_path().parent_path() / "old");
    fs::rename(other, rig.name.parent_path());
    CHECK(!rig.rtc->readTime("rtc0"));
}

void watchdogCancellation() {
    for (bool move : {false, true}) for (int phase : {0, 1, 2, 3}) {
        Dog rig;
        auto assembly = rig.startDog();
        auto& leases = assembly.value().leases;
        auto& lease = leases.at(rig.name);
        CHECK(rig.backend->acquire(lease, OwnerPolicy::Gateway));
        auto permit = rig.permit(lease, Action::FeedWatchdog);
        std::optional<Lease> moved;
        auto cancel = [&] {
            if (move) moved.emplace(std::move(lease));
            leases.erase(rig.name);
        };
        if (phase == 0) rig.ops->duringQuery = cancel;
        else if (phase == 1) rig.ops->afterLocate = cancel;
        else rig.manager->duringGrant = cancel;
        if (phase == 3) CHECK(!lease.request(Action::FeedWatchdog, rig.state->time + 1s));
        else CHECK(!rig.backend->feed(lease, permit));
        CHECK(leases.empty() && !rig.ops->feeds && !rig.ops->changes);
        CHECK(rig.ops->opens == (phase == 0) && rig.ops->calls == (phase == 0 ? 2 : 0));
        if (moved) {
            rig.manager->duringGrant = {};
            fails(rig.backend->feed(*moved, permit), ErrorCode::PermissionDenied);
        }
        moved.reset();
        if (phase == 0) CHECK(fcntl(rig.ops->opened, F_GETFD) < 0 && errno == EBADF);
        CHECK(rig.manager->locks.active->empty());
    }
    for (bool revoke : {false, true}) {
        Dog rig;
        auto lease = rig.lease();
        CHECK(rig.backend->acquire(lease, OwnerPolicy::Gateway));
        rig.ops->afterLocate = [&] {
            if (revoke) ++rig.manager->revision;
            else rig.state->time += 3s;
        };
        CHECK(!rig.feed(lease) && !rig.ops->opens && !rig.ops->calls);
        CHECK(rig.backend->status(lease).value() == WatchdogState::Closed);
    }
}

void watchdogRecovery() {
    for (auto fault : {WDIOC_GETSUPPORT, WDIOC_GETTIMEOUT, WDIOC_KEEPALIVE}) {
        Dog rig;
        auto lease = rig.lease();
        CHECK(rig.backend->acquire(lease, OwnerPolicy::Gateway));
        rig.ops->fail = fault;
        auto failed = rig.feed(lease);
        CHECK(!failed && failed.error().reason.find("监护") != std::string::npos);
        CHECK(!rig.backend->timeout(lease));
        CHECK(rig.backend->status(lease).value() == WatchdogState::PossiblyActive);
        rig.ops->fail = 0;
        CHECK(rig.feed(lease) && rig.backend->status(lease).value() == WatchdogState::Fed);
        rig.ops->fail = WDIOC_KEEPALIVE;
        CHECK(!rig.feed(lease) && !rig.backend->timeout(lease));
        CHECK(rig.backend->status(lease).value() == WatchdogState::PossiblyActive);
        const auto before = rig.ops->queries;
        rig.ops->fail = 0;
        CHECK(rig.feed(lease) && rig.ops->queries > before && rig.ops->opens == 1);
    }
    for (bool missing : {false, true}) {
        Dog rig;
        rig.ops->noSet = missing;
        rig.ops->rewrite = !missing;
        auto lease = rig.lease();
        CHECK(rig.backend->acquire(lease, OwnerPolicy::Gateway));
        CHECK(!rig.feed(lease) && !rig.ops->feeds && rig.ops->changes == !missing);
    }
    Dog rig;
    rig.settings.requested.reset();
    auto lease = rig.lease();
    CHECK(rig.backend->acquire(lease, OwnerPolicy::Gateway));
    rig.ops->duringQuery = [&] { rig.state->time += 3s; };
    CHECK(!rig.feed(lease) && !rig.ops->feeds);
    CHECK(rig.backend->status(lease).value() == WatchdogState::Verified);
}

void watchdogIdentity() {
    for (int bad : {1, 2}) {
        Dog rig;
        rig.settings.nowayout = false;
        rig.settings.allowMagicClose = true;
        rig.ops->badStat = bad;
        {
            auto lease = rig.lease();
            CHECK(rig.backend->acquire(lease, OwnerPolicy::Gateway));
            for (int attempt = 0; attempt < 2; ++attempt) {
                auto result = rig.feed(lease);
                CHECK(!result && result.error().reason.find("隔离") != std::string::npos);
                CHECK(rig.backend->status(lease).value() == WatchdogState::PossiblyActive);
                CHECK(!rig.backend->timeout(lease) && fcntl(rig.ops->opened, F_GETFD) >= 0);
                rig.ops->badStat = 0;
            }
        }
        CHECK(rig.ops->opens == 1 && rig.ops->verifications == 1 && !rig.ops->calls);
        CHECK(fcntl(rig.ops->opened, F_GETFD) == -1 && errno == EBADF);
        char byte = 0;
        CHECK(::read(rig.ops->input.number, &byte, 1) == -1 && errno == EAGAIN);
    }
}

void generationDeadline() {
    for (int step : {0, 1, 2, 3}) {
        Dog rig;
        auto lease = rig.lease();
        CHECK(rig.backend->acquire(lease, OwnerPolicy::Gateway));
        auto expiry = rig.state->time + 1ms;
        auto permit = lease.request(Action::FeedWatchdog, expiry).value();
        auto slow = [&] { rig.state->duringGeneration = [&] { rig.state->time += 5ms; }; };
        if (step == 0) rig.ops->afterLocate = slow;
        if (step == 1) rig.ops->duringQuery = slow;
        if (step == 2) rig.ops->afterLocate = [&] {
            rig.state->duringTime = [&] { ++rig.state->current; };
        };
        if (step == 3) {
            CHECK(rig.feed(lease));
            // 第二次喂狗先查整组占用，再核原句柄，第三次查询在 KEEPALIVE 紧前。
            rig.state->duringGeneration = [&, calls = 0]() mutable {
                if (++calls == 3) rig.state->time += 5ms;
            };
        }
        CHECK(!rig.backend->feed(lease, permit));
        CHECK(rig.ops->opens == (step == 1 || step == 3));
        CHECK(rig.ops->changes == (step == 3) && rig.ops->feeds == (step == 3));
    }
}

void watchdogCloseFailure() {
    Dog rig;
    rig.settings.nowayout = false;
    rig.settings.allowMagicClose = true;
    File saved(dup(STDERR_FILENO));
    Temporary folder;
    auto log = folder.path / "warning";
    File errors(::open(log.c_str(), O_CREAT | O_RDWR, 0600));
    CHECK(dup2(errors.number, STDERR_FILENO) == STDERR_FILENO);
    {
        auto lease = rig.lease();
        CHECK(rig.backend->acquire(lease, OwnerPolicy::Gateway) && rig.feed(lease));
        failClose = rig.ops->opened;
    }
    CHECK(dup2(saved.number, STDERR_FILENO) == STDERR_FILENO);
    CHECK(failClose == -1 && get(log).find("可能仍在计时") != std::string::npos);
}
}

Cases timerTests() {
    return {{"watchdog_identity", watchdogIdentity}, {"generation_deadline", generationDeadline},
            {"rtc_lease", rtcLease}, {"rtc_topology", rtcTopology}, {"watchdog_cancel", watchdogCancellation},
            {"watchdog_recovery", watchdogRecovery}, {"watchdog_close_failure", watchdogCloseFailure},
            {"rtc_calendar", calendar}, {"rtc_readonly", readOnly}, {"watchdog_owners", owners},
            {"watchdog_permit", permission}, {"watchdog_timeout", timeout}, {"watchdog_close", closePolicy}};
}
}
