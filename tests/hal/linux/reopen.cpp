#include "transport_fixture.hpp"

namespace hal_test {
namespace {
template<class Read, class Change>
void interruptRead(Read read, Change change) {
    enteredPoll = false;
    auto pending = std::async(std::launch::async, read);
    auto limit = ClockSource::now() + 2s;
    while (!enteredPoll.load() && ClockSource::now() < limit) usleep(100);
    CHECK(enteredPoll.load());
    auto start = ClockSource::now();
    change();
    CHECK(pending.wait_for(1s) == std::future_status::ready && !pending.get());
    CHECK(ClockSource::now() - start < 2s);
}

void idleSerial() {
    for (int action : {0, 1, 2, 3}) {
        SerialRig rig;
        auto lease = rig.lease();
        CHECK(rig.open(lease));
        interruptRead([&] { return rig.serial->read(lease, Deadline::max()); }, [&] {
            if (!action) {
                rig.settings.baud = 9600;
                CHECK(rig.open(lease));
            } else if (action == 1) {
                rig.manager->locks.active->revoke(*rig.keys.begin());
            } else {
                rig.pty->fault = "enabled";
                if (action == 2) CHECK(!rig.serial->write(lease, {1}, rig.permit(lease, Action::Transmit)));
                else CHECK(!rig.open(lease));
                rig.pty->closed();
                rig.pty->fault.clear();
            }
        });
        if (action == 1) {
            CHECK(!lease.holds("S1"));
            { auto revoked = std::move(lease); }
            lease = rig.lease();
        }
        CHECK(rig.open(lease));
        CHECK(write(rig.pty->master.number, "K", 1) == 1);
        CHECK(rig.serial->read(lease, ClockSource::now() + 1s).value() == Bytes{'K'});
    }
}

void idleCan() {
    for (int action : {0, 1, 2}) {
        Bus bus;
        auto lease = bus.lease();
        CHECK(bus.can->bind(lease, bus.settings));
        File peer(dup(bus.pair->peer.number));
        interruptRead([&] { return bus.can->receive(lease, Deadline::max()); }, [&] {
            if (action == 1) {
                bus.manager->locks.active->revoke(*bus.keys.begin());
            } else {
                if (action == 2) bus.pair->fail = CAN_RAW_ERR_FILTER;
                CHECK(bool(bus.can->bind(lease, bus.settings)) == !action);
                bus.pair->fail = -1;
            }
        });
        if (action == 1) {
            CHECK(!lease.holds("CAN1"));
            { auto revoked = std::move(lease); }
            lease = bus.lease();
        }
        char byte;
        CHECK(read(peer.number, &byte, 1) == 0);
        CHECK(bus.can->bind(lease, bus.settings) && bus.send(lease, Frame{}));
    }
}

void serialFork() {
    SerialRig rig;
    std::optional<Lease> lease(rig.lease());
    auto exclusive = [&] {
        int value = -1;
        const int slave = rig.pty->slave.number;
        if (!ioctl(slave, TIOCGEXCL, &value)) return value;
        // 旧 QEMU 不翻译查询命令。让原生子进程在同一个从端上发真实 ioctl，读不到就失败。
        CHECK(errno == ENOSYS);
        auto observer = fork();
        CHECK(observer >= 0);
        if (!observer) {
            if (dup2(slave, STDIN_FILENO) < 0) _exit(127);
            execl("/usr/bin/python3", "python3", "-I", "-S", "-c",
                  "import fcntl,struct,sys;sys.exit(10+struct.unpack('i',fcntl.ioctl(0,int(sys.argv[1]),bytes(4)))[0])",
                  std::to_string(TIOCGEXCL).c_str(), static_cast<char*>(nullptr));
            _exit(127);
        }
        int status = 0;
        CHECK(waitpid(observer, &status, 0) == observer && WIFEXITED(status));
        CHECK(WEXITSTATUS(status) == 10 || WEXITSTATUS(status) == 11);
        return WEXITSTATUS(status) - 10;
    };
    CHECK(rig.open(*lease) && exclusive() == 1);
    auto child = fork();
    CHECK(child >= 0);
    if (!child) {
        lease.reset();
        _exit(fcntl(rig.pty->opened, F_GETFD) < 0 && errno == EBADF ? 0 : 1);
    }
    int status = 0;
    CHECK(waitpid(child, &status, 0) == child && WIFEXITED(status) && !WEXITSTATUS(status));
    CHECK(exclusive() == 1);
    lease.reset();
    CHECK(exclusive() == 0);
    auto next = rig.lease();
    rig.pty->fault = "enabled";
    CHECK(!rig.open(next) && exclusive() == 0);
}

void canRebind() {
    for (int event : {0, 1, 2, 3}) {
        Bus bus(false);
        auto lease = bus.lease();
        auto bind = [&] { return bus.can->bind(lease, bus.settings); };
        auto& pair = *bus.pair;
        CHECK(bind());
        int queries = 0;
        if (!event) pair.mtu = CAN_MTU;
        if (event == 1) ++pair.index;
        if (event == 2) pair.fail = CAN_RAW_ERR_FILTER;
        if (event == 3) pair.onIndex = [&] { if (++queries == 3) pair.mtu = CAN_MTU; };
        CHECK(!bind());
        pair.onIndex = {};
        pair.mtu = CANFD_MTU;
        pair.index = 7;
        pair.fail = -1;
        CHECK(bool(bind()) == (event == 2));
        CHECK(bool(bus.send(lease, Frame{})) == (event == 2));
    }
}
}

Cases reopenTests() {
    return {{"idle_serial", idleSerial}, {"idle_can", idleCan}, {"serial_fork", serialFork},
            {"can_rebind", canRebind}};
}
}
