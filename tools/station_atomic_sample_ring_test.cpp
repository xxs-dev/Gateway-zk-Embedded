#include "station_sample_test_support.hpp"
#include <atomic>
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <thread>
using namespace station_test;
using Status = StationRingResult;
namespace {
struct LeaseCleanup {
    std::string name;
    ~LeaseCleanup() { shm_unlink((name + ".publisher").c_str()); }
};
void atomicAndReplay() {
    Ledger l;
    StationAtomicSampleRing ring(8, source(), l.path);
    auto epoch = ring.beginSnapshot(2, 1);
    auto r = sample(epoch);
    CommittedStationSample a, b;
    CHECK(ring.publish(r) == Status::Ok && ring.consume(a) == Status::Ok && a.current());
    CHECK(ring.publish(r) == Status::Duplicate && ring.consume(b) == Status::Empty);
    r.sampleSeq++;
    CHECK(ring.publish(r) == Status::Ok && ring.consume(b) == Status::Ok);
    r.sampleSeq++;
    r.deviceTsMs -= 10;
    CHECK(ring.publish(r) == Status::Ok && ring.consume(b) == Status::Ok);
    CHECK(b.record().sampleSeq == 3 && b.record().deviceTsMs == 9990 && b.record().value == a.record().value);
    r = sample(epoch);
    CHECK(ring.publish(r) == Status::Duplicate);
    ++r.value;
    CHECK(ring.publish(r) == Status::Conflict);
    CHECK(!a.current());
    for (int fault = 0; fault < 6; ++fault) {
        epoch = ring.beginSnapshot(2, 1);
        r = sample(epoch);
        CHECK(ring.publish(r) == Status::Ok && ring.consume(a) == Status::Ok);
        ++r.sampleSeq;
        sealStationSample(r);
        size_t length = sizeof(r);
        if (fault == 0)
            ++r.payloadCrc32;
        else if (fault == 1)
            --length;
        else if (fault == 2)
            ++r.schemaVersion;
        else if (fault == 3)
            ++r.magic;
        else if (fault == 4) {
            r.sourceId.logicalDevice[0] = 'X';
            sealStationSample(r);
        } else
            --r.recordLength;
        CHECK(ring.publishFrame(&r, length) == Status::Invalid && !a.current());
        CHECK(ring.consume(b) == Status::Gap);
    }
    epoch = ring.beginSnapshot(2, 1);
    r = sample(epoch);
    CHECK(ring.publish(r) == Status::Ok && ring.consume(a) == Status::Ok);
    for (int i = 0; i < 8; ++i) {
        ++r.sampleSeq;
        CHECK(ring.publish(r) == Status::Ok);
    }
    ++r.sampleSeq;
    CHECK(ring.publish(r) == Status::Gap && !a.current());
    ring.readerRestart();
    auto fresh = ring.beginSnapshot(3, 2);
    CHECK(fresh > epoch);
    CHECK(ring.publish(r) == Status::Gap);
    fresh = ring.beginSnapshot(3, 2);
    r = sample(fresh, 1, 2);
    r.mappingEpoch = 3;
    CHECK(ring.publish(r) == Status::Ok && ring.consume(a) == Status::Ok);
    r.mappingEpoch++;
    CHECK(ring.publish(r) == Status::Gap && !a.current());
}
void concurrency() {
    Ledger l;
    StationAtomicSampleRing ring(256, source(), l.path, 200000);
    auto e = ring.beginSnapshot(2, 1);
    constexpr unsigned count = 200000;
    std::atomic<unsigned> read{0};
    std::atomic<bool> bad{false};
    std::thread producer([&] {
        auto r = sample(e);
        for (unsigned i = 1; i <= count && !bad; ++i) {
            while (i - read.load() > 256 && !bad)
                std::this_thread::yield();
            r.sampleSeq = i;
            r.value = i * 3.;
            r.deviceTsMs = 1000 + i;
            if (ring.publish(r) != Status::Ok)
                bad = true;
        }
    });
    for (unsigned i = 1; i <= count && !bad;) {
        CommittedStationSample s;
        auto result = ring.consume(s);
        if (result == Status::Empty) {
            std::this_thread::yield();
            continue;
        }
        auto &r = s.record();
        if (result != Status::Ok || !s.current() || !validStationFrame(r) || r.sampleSeq != i ||
            r.deviceTsMs != 1000 + i || r.value != 3. * i)
            bad = true;
        read.store(i++);
    }
    producer.join();
    CHECK(!bad && read == count);
}
void processes() {
    Ledger l;
    std::string name = "/gz_sas_test_" + std::to_string(getpid());
    LeaseCleanup cleanup{name};
    std::uint64_t first;
    {
        auto writer = StationAtomicSampleRing::createPublisher(name, 4, source(), l.path);
        first = writer->beginSnapshot(2, 1);
        bool rejected = false;
        try {
            StationAtomicSampleRing::createPublisher(name + "x", 4, source(), l.path);
        } catch (...) {
            rejected = true;
        }
        CHECK(rejected);
        auto r = sample(first);
        CHECK(writer->publish(r) == Status::Ok);
        auto child = fork();
        CHECK(child >= 0);
        if (child == 0) {
            try {
                auto reader = StationAtomicSampleRing::openReader(name, source());
                bool exclusive = false;
                try {
                    StationAtomicSampleRing::openReader(name, source());
                } catch (...) {
                    exclusive = true;
                }
                CommittedStationSample s;
                _exit(exclusive && reader->consume(s) == Status::Ok && s.current() &&
                              s.record().sourceEpoch == first && validStationFrame(s.record())
                          ? 0
                          : 1);
            } catch (...) {
                _exit(2);
            }
        }
        int status;
        CHECK(waitpid(child, &status, 0) == child && WIFEXITED(status) && WEXITSTATUS(status) == 0);
        r.sampleSeq = 2;
        CHECK(writer->publish(r) == Status::Ok);
        auto g = writer->generation();
        auto reader = StationAtomicSampleRing::openReader(name, source());
        CHECK(writer->generation() != g && writer->publish(r) == Status::Gap);
        auto e = writer->beginSnapshot(2, 1);
        CHECK(e > first);
        first = e;
        r = sample(e);
        CHECK(writer->publish(r) == Status::Ok);
        CommittedStationSample s;
        CHECK(reader->consume(s) == Status::Ok && s.current());
        reader->readerRestart();
        CHECK(!s.current());
    }
    auto next = StationAtomicSampleRing::createPublisher(name, 2, source(), l.path);
    CHECK(next->beginSnapshot(2, 1) > first);
}
void publisherDeath() {
    Ledger ledger;
    const std::string name = "/gz_sas_death_" + std::to_string(getpid());
    LeaseCleanup cleanup{name};
    pid_t child = fork();
    CHECK(child >= 0);
    if (!child) {
        auto ring = StationAtomicSampleRing::createPublisher(name, 4, source(), ledger.path);
        auto epoch = ring->beginSnapshot(2, 1);
        if (ring->publish(sample(epoch)) != Status::Ok)
            _exit(1);
        raise(SIGSTOP);
        _exit(1);
    }
    int status;
    CHECK(waitpid(child, &status, WUNTRACED) == child && WIFSTOPPED(status));
    auto reader = StationAtomicSampleRing::openReader(name, source());
    CommittedStationSample old;
    CHECK(reader->consume(old) == Status::Ok && old.current());
    CHECK(kill(child, SIGKILL) == 0 && waitpid(child, &status, 0) == child && WIFSIGNALED(status));
    auto next = StationAtomicSampleRing::createPublisher(name, 2, source(), ledger.path);
    CHECK(!old.current());
    CommittedStationSample fresh;
    CHECK(reader->consume(fresh) == Status::Gap);
    auto epoch = next->beginSnapshot(2, 1);
    CHECK(epoch > old.record().sourceEpoch);
    auto attached = StationAtomicSampleRing::openReader(name, source());
    CHECK(next->publish(sample(epoch)) == Status::Ok && attached->consume(fresh) == Status::Ok && fresh.current());
}
void boundedReplayProof() {
    Ledger l;
    StationAtomicSampleRing ring(1, source(), l.path, 8);
    auto e = ring.beginSnapshot(2, 1);
    CommittedStationSample view;
    for (unsigned seq = 1; seq <= 8; ++seq) {
        CHECK(ring.publish(sample(e, seq)) == Status::Ok && ring.consume(view) == Status::Ok);
    }
    CHECK(ring.publish(sample(e, 1)) == Status::Duplicate && view.current());
    CHECK(ring.publish(sample(e, 9)) == Status::Gap && !view.current());
}
void committedCorruption() {
    Ledger l;
    std::string name = "/gz_sas_crc_" + std::to_string(getpid());
    LeaseCleanup cleanup{name};
    auto writer = StationAtomicSampleRing::createPublisher(name, 4, source(), l.path);
    auto reader = StationAtomicSampleRing::openReader(name, source());
    auto e = writer->beginSnapshot(2, 1);
    auto r = sample(e);
    CHECK(writer->publish(r) == Status::Ok);
    CommittedStationSample prior;
    CHECK(reader->consume(prior) == Status::Ok);
    ++r.sampleSeq;
    sealStationSample(r);
    CHECK(writer->publish(r) == Status::Ok);
    int fd = shm_open(name.c_str(), O_RDWR, 0);
    struct stat st{};
    CHECK(fd >= 0 && fstat(fd, &st) == 0);
    auto len = static_cast<std::size_t>(st.st_size);
    auto m = static_cast<unsigned char *>(mmap(nullptr, len, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0));
    CHECK(m != MAP_FAILED);
    bool flipped = false;
    for (std::size_t i = 0; i + sizeof(r) <= len; ++i)
        if (!memcmp(m + i, &r, sizeof(r))) {
            m[i + offsetof(StationAtomicSampleRecord, value)] ^= 1;
            flipped = true;
            break;
        }
    CHECK(flipped);
    munmap(m, len);
    close(fd);
    CommittedStationSample bad;
    CHECK(reader->consume(bad) == Status::Invalid && !bad.current() && !prior.current());
}
void ingress() {
    Ledger l;
    StationAtomicSampleRing ring(2, source(), l.path);
    auto e = ring.beginRemoteSnapshot(source(), 27, 2, 1);
    CHECK(e == 27);
    auto r = sample(e);
    sealStationSample(r);
    CHECK(ring.ingestAuthenticatedFrame(source(), &r, sizeof(r), 8888, 10030) == Status::Ok);
    CommittedStationSample copy;
    CHECK(ring.consume(copy) == Status::Ok && copy.record().receivedMonotonicMs == 8888 &&
          *stationSampleDeadline(copy.record()) == 8958);
    CHECK(ring.ingestAuthenticatedFrame(source(), &r, sizeof(r), 9999, 12000) == Status::Duplicate &&
          copy.current());
    ++r.sampleSeq;
    sealStationSample(r);
    CHECK(ring.ingestAuthenticatedFrame(source(), &r, sizeof(r), 9999, 12000) == Status::Invalid &&
          !copy.current());
    bool reused = false;
    try {
        ring.beginRemoteSnapshot(source(), 27, 2, 1);
    } catch (const std::invalid_argument &) {
        reused = true;
    }
    CHECK(reused);
    e = ring.beginSnapshot(2, 1);
    r = sample(e);
    sealStationSample(r);
    auto wrong = source();
    ++wrong.logicalDevice[0];
    CHECK(ring.ingestAuthenticatedFrame(wrong, &r, sizeof(r), 8888, 10000) == Status::Invalid);
}
void views() {
    Ledger l;
    StationAtomicSampleRing ring(4, source(), l.path);
    auto e = ring.beginSnapshot(2, 1);
    std::int64_t now = 990;
    auto clock = std::make_shared<StationClockGuard>(1, [&] { return now; });
    recover(*clock, now);
    e = ring.beginSnapshot(2, clock->snapshot().clockEpoch);
    auto r = sample(e, 1, clock->snapshot().clockEpoch);
    auto commit = [&] {
        CommittedStationSample s;
        CHECK(ring.publish(r) == Status::Ok && ring.consume(s) == Status::Ok);
        ++r.sampleSeq;
        return PermittedStationPoint{s, clock, clock->grant(clock->challenge())};
    };
    r.errorBoundUs = 1000;
    r.maxAgeMs = 65;
    auto a = commit();
    r.pointCode[0] = 'Q';
    r.deviceTsMs -= 3;
    auto b = commit();
    auto v = StationMultiPointView::freeze({a, b}, 1000, 5, 2000);
    CHECK(v && v->usable(1060) && !v->usable(1061));
    CHECK(!StationMultiPointView::freeze({a, b}, 1000, 4, 2000));
    CHECK(!StationMultiPointView::freeze({a, b}, 1000, 5, 1999));
    CHECK(!StationMultiPointView::freeze({a, a}, 1000, 5, 2000));
    r.errorBoundUs = 7000;
    CHECK(!StationMultiPointView::freeze({commit()}, 1000, 10, 1000));
    r.errorBoundUs = 1000;
    r.authorityId++;
    CHECK(!StationMultiPointView::freeze({a, commit()}, 1000, 5, 2000));
    r.hasDeviceTs = 0;
    CHECK(!StationMultiPointView::freeze({commit()}, 1000, 5, 2000));
    ring.readerRestart();
    CHECK(!v->usable(1000));
}
} // namespace
int main() {
    try {
        atomicAndReplay();
        concurrency();
        processes();
        publisherDeath();
        committedCorruption();
        boundedReplayProof();
        ingress();
        views();
        return 0;
    } catch (const std::exception &ex) {
        std::cerr << ex.what() << '\n';
        return 1;
    }
}
