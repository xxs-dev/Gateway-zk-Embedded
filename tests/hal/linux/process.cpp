#include "common.hpp"
#include "edge_gateway/hal/linux/locks.hpp"
#include "edge_gateway/hal/linux/persistence.hpp"
#include <csignal>
#include <sys/stat.h>
#include "../../../src/hal/linux/digest.hpp"
#include <sys/wait.h>
#include <sys/resource.h>

namespace hal_test {
namespace {

pid_t spawn(const std::function<void()>& run) {
    auto child = fork();
    CHECK(child >= 0);
    if (!child) {
        try {
            run();
            _exit(0);
        } catch (const std::exception& error) {
            std::cerr << error.what() << std::endl;
            _exit(1);
        }
    }
    return child;
}

void join(pid_t child) {
    int status = 0;
    CHECK(waitpid(child, &status, 0) == child && WIFEXITED(status) && WEXITSTATUS(status) == 0);
}

void group() {
    Temporary tmp;
    auto locks = LinuxFlockLocks::forTesting(tmp.path);
    const Keys keys{"../../outside", "dev:4:3"};
    // 仅压低子进程的描述符软限制，恢复后同一目录和同一组资源必须还能取得锁。
    join(spawn([&] {
        struct rlimit original{};
        CHECK(!getrlimit(RLIMIT_NOFILE, &original));
        auto limit = original;
        limit.rlim_cur = 0;
        CHECK(!setrlimit(RLIMIT_NOFILE, &limit));
        auto denied = locks.tryAcquire(keys, 7);
        CHECK(!setrlimit(RLIMIT_NOFILE, &original));
        fails(denied, ErrorCode::ReadbackFailed);
        CHECK(locks.tryAcquire(keys, 7));
    }));
    auto first = locks.tryAcquire(keys, 7);
    CHECK(first && !first.value()->protect(keys, 8) && !first.value()->protect({"dev:4:3"}, 7));
    CHECK(std::distance(fs::directory_iterator(tmp.path), fs::directory_iterator{}) == 4);
    auto guard = first.value()->protect(keys, 7);
    CHECK(guard);
    first.value()->release();
    CHECK(!first.value()->protect(keys, 7));
    fails(locks.tryAcquire(keys, 7), ErrorCode::Busy);
    guard.reset();
    auto next = locks.tryAcquire(keys, 7);
    first.value()->release();
    CHECK(next && next.value()->protect(keys, 7));
    fs::path original;
    for (const auto& entry : fs::directory_iterator(tmp.path))
        if (entry.path().filename().string().find("physical-") == 0) original = entry.path();
    CHECK(!original.empty());
    fs::rename(original, tmp.path / "displaced");
    CHECK(!next.value()->protect(keys, 7));
    fs::rename(tmp.path / "displaced", original);
    CHECK(!next.value()->protect(keys, 7));
    CHECK(locks.tryAcquire(keys, 7));
    fs::create_symlink("elsewhere", tmp.path / "station-safety.owner");
    fails(locks.tryAcquire({upsOwnerPath}, 7), ErrorCode::PermissionDenied);
}

void rollback() {
    Temporary tmp;
    auto locks = LinuxFlockLocks::forTesting(tmp.path);
    auto first = locks.tryAcquire({"z"}, 4);
    CHECK(first);
    join(spawn([&] {
        CHECK(!first.value()->holds("z", 4));
        auto other = LinuxFlockLocks::forTesting(tmp.path);
        fails(other.tryAcquire({"z"}, 5), ErrorCode::Busy);
        fails(other.tryAcquire({"a", "z"}, 4), ErrorCode::Busy);
        CHECK(other.tryAcquire({"a"}, 4));
    }));
    CHECK(first.value()->holds("z", 4));
}

void crash() {
    Temporary tmp;
    int ready[2];
    CHECK(pipe(ready) == 0);
    auto child = spawn([&] {
        close(ready[0]);
        auto lock = LinuxFlockLocks::forTesting(tmp.path).tryAcquire({"shared"}, 1);
        CHECK(lock && write(ready[1], "1", 1) == 1);
        alarm(10);
        for (;;) pause();
    });
    close(ready[1]);
    char signal;
    auto count = read(ready[0], &signal, 1);
    close(ready[0]);
    auto competing = LinuxFlockLocks::forTesting(tmp.path).tryAcquire({"shared"}, 1);
    int status = 0;
    CHECK(kill(child, SIGKILL) == 0 && waitpid(child, &status, 0) == child);
    CHECK(count == 1 && WIFSIGNALED(status) && WTERMSIG(status) == SIGKILL);
    fails(competing, ErrorCode::Busy);
    join(spawn([&] { CHECK(LinuxFlockLocks::forTesting(tmp.path).tryAcquire({"shared"}, 1)); }));
}

struct Witness final : ProcessWitness {
    ProcessObservation current(const ProcessEvidence& unit) const override {
        return std::make_shared<LaunchCredential>(unit.launchToken);
    }
};

Result<UpsOwner> own(bool standalone, ExclusiveLocks& locks) {
    auto target = deployment(standalone ? ReleaseMode::Standalone : ReleaseMode::Controlled);
    target.witness = std::make_shared<Witness>();
    auto& unit = target.approvedUnit;
    unit.program = standalone ? Program::UpsGuard : Program::SystemMonitor;
    unit.role = target.role;
    unit.generation = target.generation;
    unit.node = target.node;
    unit.launchToken = "boot:" + std::to_string(getpid());
    unit.instance = standalone ? "station-ups-guard" : "system";
    unit.unit = standalone ? "station-ups-guard.service" : "system-monitor@system.service";
    auto file = [](const std::string& path) { return FileEvidence{path, path, "inode:" + path, "digest:" + path}; };
    if (standalone) {
        target.poweroff = PoweroffMode::DryRun;
        unit.binary = file("/opt/gateway-2.0/bin/StationUpsGuard");
        unit.app = file("/etc/gateway-2.0/ups.json");
        unit.arguments = {"--config", unit.app.path, "--dry-run-poweroff"};
    } else {
        unit.binary = file("/opt/modbus-gateway/bin/SystemMonitor");
        unit.app = file("/opt/modbus-gateway/config/runtime/apps/system.json");
        unit.arguments = {"--app-config", unit.app.path};
    }
    auto admission = admitProgram(target, unit.program, unit, unit);
    CHECK(admission);
    return acquireUps(target, admission.value(), locks);
}

void ups() {
    Temporary tmp;
    auto locks = LinuxFlockLocks::forTesting(tmp.path);
    for (bool standalone : {true, false}) {
        auto owner = own(standalone, locks);
        CHECK(owner && fs::is_regular_file(tmp.path / "station-safety.owner"));
        join(spawn([&] {
            auto other = LinuxFlockLocks::forTesting(tmp.path);
            fails(own(!standalone, other), standalone ? ErrorCode::UpsUnavailable : ErrorCode::Busy);
        }));
    }
}

ChangeIdentity approved() {
    ChangeIdentity result;
    result.transaction = "transaction\t1\n";
    auto& approval = result.approval;
    approval.device = "device1";
    approval.profileDigest = "profile";
    approval.packageDigest = "digest";
    approval.layout = "partition";
    approval.approvalId = "审批";
    approval.board = {"Zhongke", "fixture", "A", "B"};
    approval.stage = Stage::Rollback;
    approval.mode = ReleaseMode::AllInOne;
    approval.role = Role::Legacy;
    approval.source = {"v2", 2};
    approval.target = {"v1", 1};
    approval.generation = UINT64_MAX;
    approval.trusted = approval.independent = approval.originalLegacyPackage = true;
    approval.originalTransaction = result.transaction;
    approval.originalApproval = "first";
    approval.backupDigest = "backup";
    approval.monotonicFloor = 20;
    return result;
}

LinuxLedger settings(const fs::path& directory) {
    return {directory, [] { return std::chrono::system_clock::time_point{1700000000s}; }, 64 * 1024 * 1024, true};
}

struct Book : Temporary {
    LinuxLedger ledger = settings(path);
    Book() { CHECK(ledger.initialize()); }
};

ChangeIdentity controlledRecord() {
    auto identity = approved();
    auto& approval = identity.approval;
    approval.originalLegacyPackage = false;
    approval.device = "sunxi-" + std::string(64, 'a');
    approval.generation = 3;
    approval.mode = ReleaseMode::Controlled;
    approval.role = Role::Coord;
    approval.controlledNode = "station_03-A";
    return identity;
}

void mixedHistory() {
    Book book;
    const auto controlled = controlledRecord();
    auto last = approved();
    last.approval.device = "device3";
    const auto instant = std::chrono::system_clock::time_point{1700000000s + 123456789ns};
    // 第一个进程只提交，不写审计。第二个进程没有授时，只能使用账中的原始时刻。
    join(spawn([&] {
        auto ledger = settings(book.path);
        ledger.verifiedTime = [&] { return instant; };
        LinuxReleaseStore store(ledger);
        unsigned number = 0;
        for (const auto& identity : {approved(), controlled, last}) {
            auto receipt = store.commitOnce(identity);
            CHECK(receipt && receipt.value().outcome == CommitOutcome::AppliedFirst);
            CHECK(receipt.value().first.eventId == ++number && receipt.value().first.occurredAt == instant);
        }
    }));
    auto history = get(book.path / "changes.v1");
    CHECK(history.find("C1\t1\t") == 0 && history.find("\nC2\t2\t") != std::string::npos &&
          history.find("\nC1\t3\t") != std::string::npos);
    CHECK(!fs::exists(book.path / "audit.v1"));
    join(spawn([&] {
        auto ledger = settings(book.path);
        ledger.verifiedTime = {};
        LinuxReleaseStore store(ledger);
        LinuxAuditJournal journal(ledger);
        auto wrong = controlled;
        wrong.approval.controlledNode = "another";
        fails(recoverFirstChangeAudit(wrong, store, journal), ErrorCode::TransactionConflict);
        CHECK(journal.events().empty());
        CHECK(recoverFirstChangeAudit(controlled, store, journal));
    }));
    auto original = get(book.path / "audit.v1");
    LinuxReleaseStore store(book.ledger);
    LinuxAuditJournal journal(book.ledger);
    auto events = journal.events();
    CHECK(events.size() == 1 && events.front().step == ReleaseStep::FirstChange);
    auto first = events.front().firstChange;
    CHECK(first && first->eventId == 2 && first->occurredAt == instant);
    CHECK(recoverFirstChangeAudit(controlled, store, journal));
    CHECK(get(book.path / "audit.v1") == original);
    unsigned number = 0;
    for (const auto& identity : {approved(), controlled, last}) {
        auto saved = store.lookup(identity.key());
        CHECK(saved && saved.value().identity.approval == identity.approval);
        CHECK(saved.value().first.eventId == ++number && saved.value().first.occurredAt == instant);
        CHECK(store.commitOnce(identity).value().outcome == CommitOutcome::AlreadyApplied);
        CHECK(recoverFirstChangeAudit(identity, store, journal));
    }
    CHECK(journal.events().size() == 3 && get(book.path / "changes.v1") == history);
}

void incompatibleHistory() {
    using linux_detail::sha256Hex;
    auto hex = [](const std::string& text) {
        std::string bytes;
        constexpr char digits[] = "0123456789abcdef";
        for (unsigned char byte : text) {
            bytes += digits[byte >> 4];
            bytes += digits[byte & 15];
        }
        return bytes;
    };
    auto line = [](const std::string& body) { return body + "\t" + sha256Hex(body) + "\n"; };
    for (bool oldControlled : {true, false}) {
        Book book;
        LinuxReleaseStore store(book.ledger);
        auto identity = oldControlled ? controlledRecord() : approved();
        CHECK(store.commitOnce(identity));
        auto path = book.path / "changes.v1";
        auto boundary = book.path / "boundary.v1";
        auto row = get(path);
        row.resize(row.find('\n') - 65);
        // 重算三个摘要并先还原合法样本，避免因校验和错误而误判为格式拒绝。
        auto writeRecord = [&] {
            auto records = line(row);
            put(path, records + sha256Hex(records) + "\n");
            put(boundary, line("B1\t1\t" + hex(sha256Hex(records)) + "\t0\t0\t" + hex(sha256Hex(""))));
        };
        auto original = get(path), limit = get(boundary);
        writeRecord();
        CHECK(get(path) == original && get(boundary) == limit && store.lookup(identity.key()));
        if (oldControlled) {
            row.replace(0, 2, "C1");
            row.resize(row.rfind('\t'));
        } else {
            row.replace(0, 2, "C2");
            row += "\t" + hex("station_03-A");
        }
        writeRecord();
        auto invalid = get(path), changed = get(boundary);
        fails(store.lookup(identity.key()), ErrorCode::ReadbackFailed);
        fails(store.commitOnce(identity), ErrorCode::ReadbackFailed);
        rejects([&] { LinuxAuditJournal journal(book.ledger); });
        CHECK(get(path) == invalid && get(boundary) == changed && !fs::exists(book.path / "audit.v1"));
    }
}

void restart() {
    Book tmp;
    auto identity = approved();
    auto first = LinuxReleaseStore(tmp.ledger).commitOnce(identity);
    CHECK(first && first.value().outcome == CommitOutcome::AppliedFirst);
    LinuxReleaseStore store(tmp.ledger);
    auto saved = store.lookup(identity.key());
    CHECK(saved && saved.value().identity.approval == identity.approval);
    auto retry = store.commitOnce(identity);
    CHECK(retry && retry.value().outcome == CommitOutcome::AlreadyApplied);
    CHECK(first.value().first.eventId == retry.value().first.eventId &&
          first.value().first.occurredAt == retry.value().first.occurredAt);
    auto different = identity;
    different.approval.monotonicFloor++;
    CHECK(store.commitOnce(different).value().outcome == CommitOutcome::Conflict);
    LinuxAuditJournal journal(tmp.ledger);
    CHECK(journal.events().empty());
    fails(recoverFirstChangeAudit(different, store, journal), ErrorCode::TransactionConflict);
    join(spawn([&] {
        LinuxAuditJournal fresh(tmp.ledger);
        CHECK(recoverFirstChangeAudit(identity, LinuxReleaseStore(tmp.ledger), fresh));
    }));
    auto original = get(tmp.path / "audit.v1");
    LinuxAuditJournal reopened(tmp.ledger);
    CHECK(recoverFirstChangeAudit(identity, store, reopened));
    auto events = reopened.events();
    CHECK(events.size() == 1 && events[0].firstChange && events[0].transaction == identity.transaction);
    CHECK(events[0].firstChange->occurredAt == first.value().first.occurredAt &&
          events[0].firstChange->eventId == first.value().first.eventId);
    events[0].firstChange->occurredAt += 1ns;
    rejects([&] { journal.append(events[0]); });
    events[0].firstChange = first.value().first;
    events[0].digest += "changed";
    rejects([&] { journal.append(events[0]); });
    CHECK(get(tmp.path / "audit.v1") == original);
    events[0].firstChange.reset();
    events[0].step = ReleaseStep::Retry;
    journal.append(events[0]);
    CHECK(reopened.events().size() == 2);
}

void damage() {
    Book tmp;
    auto identity = approved();
    LinuxReleaseStore store(tmp.ledger);
    LinuxAuditJournal journal(tmp.ledger);
    CHECK(store.commitOnce(identity) && recoverFirstChangeAudit(identity, store, journal));
    auto file = tmp.path / "audit.v1";
    auto original = get(file);
    auto corrupt = original;
    corrupt[5] ^= 1;
    for (auto bytes : {original.substr(0, original.size() - 1), corrupt, original + original, std::string{}}) {
        put(file, bytes);
        rejects([&] { LinuxAuditJournal other(tmp.ledger); });
        fails(recoverFirstChangeAudit(identity, store, journal), ErrorCode::ReadbackFailed);
        CHECK(get(file) == bytes);
    }
    put(file, original);
    auto changes = tmp.path / "changes.v1";
    auto bytes = get(changes);
    for (auto cut : {1, 65}) {
        put(changes, bytes.substr(0, bytes.size() - cut));
        fails(store.lookup(identity.key()), ErrorCode::ReadbackFailed);
        fails(store.commitOnce(identity), ErrorCode::ReadbackFailed);
    }
}

void concurrent() {
    Book tmp;
    auto identity = approved();
    std::vector<pid_t> children;
    for (int i = 0; i < 4; ++i) {
        children.push_back(spawn([&, i] {
            LinuxReleaseStore store(tmp.ledger);
            LinuxAuditJournal journal(tmp.ledger);
            auto receipt = store.commitOnce(identity);
            CHECK(receipt && receipt.value().first.eventId == 1);
            put(tmp.path / ("receipt-" + std::to_string(i)), std::to_string(int(receipt.value().outcome)));
            CHECK(recoverFirstChangeAudit(identity, store, journal));
            auto next = identity;
            next.transaction += std::to_string(i);
            next.approval.originalTransaction = next.transaction;
            CHECK(store.commitOnce(next).value().outcome == CommitOutcome::AppliedFirst);
            CHECK(recoverFirstChangeAudit(next, store, journal));
        }));
    }
    for (auto child : children) join(child);
    int applied = 0;
    for (int i = 0; i < 4; ++i) {
        auto receipt = get(tmp.path / ("receipt-" + std::to_string(i)));
        if (receipt == std::to_string(int(CommitOutcome::AppliedFirst))) ++applied;
        else CHECK(receipt == std::to_string(int(CommitOutcome::AlreadyApplied)));
    }
    CHECK(applied == 1);
    auto events = LinuxAuditJournal(tmp.ledger).events();
    std::set<std::uint64_t> ids;
    for (const auto& event : events) ids.insert(event.firstChange.value().eventId);
    CHECK(events.size() == 5 && ids.size() == 5 && *ids.rbegin() == 5);
}

void trustedPaths() {
    static_assert(!std::is_constructible_v<LinuxFlockLocks, std::string>);
    Temporary root;
    auto folder = root.path / "trusted" / "run";
    ensureDirectory(folder);
    auto owner = folder / "station-safety.owner";
    put(owner, "");
    fs::create_directory_symlink(root.path / "trusted", root.path / "link");
    for (const auto& bad : {fs::path("relative"), root.path / "link/run", root.path / "trusted/./run",
                            root.path / "trusted/../trusted/run"}) {
        CHECK(!LinuxFlockLocks::forTesting(bad).tryAcquire({upsOwnerPath}, 1));
        CHECK(!settings(bad).initialize());
    }
    auto locks = LinuxFlockLocks::forTesting(folder);
    // 生产接口没有传入第二个根的入口。夹具若指定不存在的根，不创建备用目录或回退。
    auto missing = root.path / "missing";
    CHECK(!LinuxFlockLocks::forTesting(missing).tryAcquire({upsOwnerPath}, 1) && !fs::exists(missing));
    for (auto mode : {0620, 0602}) {
        CHECK(chmod(owner.c_str(), mode) == 0);
        fails(locks.tryAcquire({upsOwnerPath}, 1), ErrorCode::PermissionDenied);
    }
    CHECK(!chmod(owner.c_str(), 0600));
    if (geteuid() == 0) {
        CHECK(!chown(owner.c_str(), 65534, 65534));
        fails(locks.tryAcquire({upsOwnerPath}, 1), ErrorCode::PermissionDenied);
        CHECK(!chown(owner.c_str(), 0, 0));
        CHECK(!chown(folder.c_str(), 65534, 65534));
        CHECK(!settings(folder).initialize() && !locks.tryAcquire({upsOwnerPath}, 1));
        CHECK(!chown(folder.c_str(), 0, 0));
    }
    CHECK(!chmod(folder.c_str(), 0770));
    CHECK(!settings(folder).initialize() && !locks.tryAcquire({upsOwnerPath}, 1));
    Book book;
    auto identity = approved();
    LinuxReleaseStore store(book.ledger);
    LinuxAuditJournal journal(book.ledger);
    CHECK(store.commitOnce(identity) && recoverFirstChangeAudit(identity, store, journal));
    for (auto name : {"changes.v1", "audit.v1", "boundary.v1"}) {
        const auto path = book.path / name;
        CHECK(!chmod(path.c_str(), 0662));
        CHECK(!store.lookup(identity.key()) && !store.commitOnce(identity));
        rejects([&] { journal.events(); });
        CHECK(!chmod(path.c_str(), 0600));
        if (geteuid() == 0) {
            CHECK(!chown(path.c_str(), 65534, 65534));
            CHECK(!store.commitOnce(identity));
            CHECK(!chown(path.c_str(), 0, 0));
        }
    }
}

void renameDuringUse() {
    Temporary tmp;
    auto locks = LinuxFlockLocks::forTesting(tmp.path);
    for (std::string key : {std::string(upsOwnerPath), std::string("serial")}) {
        auto lock = locks.tryAcquire({key}, 1);
        CHECK(lock);
        auto guard = lock.value()->protect({key}, 1);
        CHECK(guard);
        auto original = tmp.path / (key == upsOwnerPath ? "station-safety.owner" :
                                   "physical-" + linux_detail::sha256Hex(key));
        fs::rename(original, original.string() + ".old");
        put(original, "");
        CHECK(!lock.value()->protect({key}, 1));
        join(spawn([&] { fails(locks.tryAcquire({key}, 2), ErrorCode::Busy); }));
        guard.reset();
        CHECK(locks.tryAcquire({key}, 2));
    }
}

void locale() {
    Book book;
    Temporary tmp;
    auto locks = LinuxFlockLocks::forTesting(tmp.path);
    auto held = locks.tryAcquire({"abc"}, 1);
    CHECK(held);
    LinuxReleaseStore store(book.ledger);
    auto identity = approved();
    CHECK(store.commitOnce(identity));
    join(spawn([&] {
        GroupedLocale grouped;
        CHECK(linux_detail::sha256Hex("abc") == "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad");
        fails(locks.tryAcquire({"abc"}, 1), ErrorCode::Busy);
        LinuxAuditJournal journal(book.ledger);
        CHECK(recoverFirstChangeAudit(identity, store, journal));
        identity.approval.device += "2";
        CHECK(store.commitOnce(identity));
    }));
    identity.approval.device += "2";
    CHECK(store.lookup(identity.key()) && LinuxAuditJournal(book.ledger).events().size() == 1);
}

ReleaseEvent preflight() {
    return {ReleaseStep::Preflight, Stage::Rollback, 1, "approval", "***", "digest", "txn", {}, {}};
}

void loss() {
    Temporary tmp;
    auto ledger = settings(tmp.path);
    auto one = approved(), two = approved();
    two.approval.device += "2";
    LinuxReleaseStore store(ledger);
    CHECK(!store.commitOnce(one));
    CHECK(ledger.initialize() && !ledger.initialize());
    LinuxAuditJournal journal(ledger);
    journal.append(preflight());
    CHECK(store.commitOnce(one).value().outcome == CommitOutcome::AppliedFirst);
    auto changes = tmp.path / "changes.v1", audit = tmp.path / "audit.v1";
    auto old = get(changes);
    CHECK(store.commitOnce(two));
    CHECK(recoverFirstChangeAudit(two, store, journal));
    CHECK(recoverFirstChangeAudit(one, store, journal));
    CHECK(journal.events().at(1).firstChange->eventId == 2);
    CHECK(store.commitOnce(one).value().outcome == CommitOutcome::AlreadyApplied);
    auto original = get(changes), events = get(audit);
    auto third = one;
    third.approval.device += "3";
    fs::remove(changes);
    CHECK(!store.commitOnce(third));
    CHECK(!store.commitOnce(one) && !store.commitOnce(two) && !ledger.initialize());
    CHECK(!fs::exists(changes) && get(audit) == events);
    put(changes, old);
    CHECK(!store.commitOnce(third));
    CHECK(!store.commitOnce(two) && get(changes) == old && get(audit) == events);
    put(changes, original);
    fs::remove(audit);
    CHECK(!store.commitOnce(one) && !fs::exists(audit) && get(changes) == original);
    put(audit, events);
    fs::remove(tmp.path / "boundary.v1");
    CHECK(!store.commitOnce(one) && !ledger.initialize());
}

// 构造各自校验都正确但彼此不对应的两份记录，验证不能只依赖边界文件。
void mismatchedJournal() {
    Book first, second;
    auto original = approved();
    auto changed = original;
    changed.approval.packageDigest = "another";
    LinuxReleaseStore store(first.ledger), other(second.ledger);
    LinuxAuditJournal journal(first.ledger);
    CHECK(store.commitOnce(original) && recoverFirstChangeAudit(original, store, journal));
    CHECK(other.commitOnce(changed));
    auto history = get(second.path / "changes.v1");
    auto audit = get(first.path / "audit.v1");
    auto boundary = get(first.path / "boundary.v1");
    auto replacement = get(second.path / "boundary.v1");
    // 两份账都只有第一条，取第二份的账摘要和第一份的日志摘要。
    const auto split = boundary.find('\t', boundary.find('\t', 3) + 1);
    auto prefix = replacement.substr(0, split) + boundary.substr(split, boundary.size() - 66 - split);
    put(first.path / "boundary.v1", prefix + "\t" + linux_detail::sha256Hex(prefix) + "\n");
    put(first.path / "changes.v1", history);
    CHECK(!store.commitOnce(changed) && !store.commitOnce(original));
    CHECK(get(first.path / "audit.v1") == audit && get(first.path / "changes.v1") == history);
}

void boundary() {
    mismatchedJournal();
    Book book;
    LinuxAuditJournal journal(book.ledger);
    LinuxReleaseStore store(book.ledger);
    auto path = book.path / "audit.v1";
    put(path, "");
    rejects([&] { journal.events(); });
    CHECK(book.ledger.repairPartialTail("repair-empty"));
    auto event = preflight();
    journal.append(event);
    auto first = get(path);
    event.transaction = "different";
    journal.append(event);
    auto both = get(path);
    auto second = both.substr(first.size());
    for (auto altered : {first, second + first, both + first, first + first, both.substr(0, both.size() - 2)}) {
        put(path, altered);
        rejects([&] { journal.append(event); });
        CHECK(!book.ledger.repairPartialTail("invalid") && !store.commitOnce(approved()) && get(path) == altered);
    }
    put(path, both + "A1\t1234");
    CHECK(!store.commitOnce(approved()) && book.ledger.repairPartialTail("repair-short"));
    CHECK(get(path) == both && journal.events().size() == 2);
    CHECK(fs::exists(book.path / ("repair-" + linux_detail::sha256Hex("repair-short"))));
    CHECK(store.commitOnce(approved()));
    auto stranger = preflight();
    stranger.step = ReleaseStep::FirstChange;
    stranger.firstChange = FirstChangeStamp{1, book.ledger.verifiedTime().value()};
    rejects([&] { journal.append(stranger); });
    CHECK(get(path) == both);
}

void repairEvidence() {
    Book book;
    LinuxAuditJournal journal(book.ledger);
    journal.append(preflight());
    auto path = book.path / "audit.v1";
    auto valid = get(path);
    std::string tail = "A1\t123";
    put(path, valid + tail);
    auto proof = book.path / ("repair-" + linux_detail::sha256Hex("fix"));
    auto untrusted = book.ledger;
    untrusted.verifiedTime = {};
    CHECK(!untrusted.repairPartialTail("fix") && !fs::exists(proof) && get(path) == valid + tail);
    CHECK(!book.ledger.repairPartialTail("../fix") && !fs::exists(proof));
    CHECK(book.ledger.repairPartialTail("fix") && get(path) == valid);
    std::string line = "R1\t666978\t";
    for (auto digit : linux_detail::sha256Hex(valid + tail)) {
        constexpr char hex[] = "0123456789abcdef";
        line += hex[digit >> 4];
        line += hex[digit & 15];
    }
    line += "\t0\t1700000000000000000";
    CHECK(get(proof) == line + "\t" + linux_detail::sha256Hex(line) + "\n" + tail);
    put(path, valid + tail);
    failSync = true;
    CHECK(!book.ledger.repairPartialTail("sync") && !failSync && get(path) == valid + tail);
    auto uncertain = book.path / ("repair-" + linux_detail::sha256Hex("sync"));
    auto saved = get(uncertain);
    CHECK(!saved.empty() && !book.ledger.repairPartialTail("sync"));
    CHECK(get(uncertain) == saved && get(path) == valid + tail);
    CHECK(book.ledger.repairPartialTail("reviewed") && get(path) == valid);
}

void approval() {
    Book book;
    LinuxReleaseStore store(book.ledger);
    auto reject = [&](auto change) {
        auto id = approved();
        change(id.approval);
        fails(store.commitOnce(id), ErrorCode::Untrusted);
    };
    reject([](Approval& a) { a.mode = ReleaseMode::Unknown; });
    reject([](Approval& a) { a.role = Role::Unknown; });
    reject([](Approval& a) { a.board.product.clear(); });
    reject([](Approval& a) { a.layout.clear(); });
    reject([](Approval& a) { a.profileDigest.clear(); });
    reject([](Approval& a) { a.target.order = 0; });
    reject([](Approval& a) { a.target.name.clear(); });
    reject([](Approval& a) { a.source.name.clear(); });
    reject([](Approval& a) { a.mode = ReleaseMode::Controlled; });
    reject([](Approval& a) { a.trusted = false; });
    reject([](Approval& a) { a.originalTransaction.clear(); });
    reject([](Approval& a) { a.approvalId.resize(4097); });
    auto untrusted = book.ledger;
    untrusted.verifiedTime = {};
    CHECK(!LinuxReleaseStore(untrusted).commitOnce(approved()));
    rejects([&] { LinuxAuditJournal(untrusted).append(preflight()); });
    CHECK(!fs::exists(book.path / "changes.v1"));
    failSync = true;
    CHECK(!store.commitOnce(approved()) && !failSync);
    CHECK(!store.commitOnce(approved()));
}

void limits() {
    Book initial;
    auto id = approved();
    LinuxAuditJournal journal(initial.ledger);
    LinuxReleaseStore store(initial.ledger);
    CHECK(store.commitOnce(id) && recoverFirstChangeAudit(id, store, journal));
    auto bytes = fs::file_size(initial.path / "audit.v1");
    for (auto limit : {bytes - 1, bytes, bytes + 1}) {
        Book tmp;
        tmp.ledger.journalLimit = limit;
        LinuxReleaseStore local(tmp.ledger);
        LinuxAuditJournal log(tmp.ledger);
        if (limit < bytes) {
            fails(local.commitOnce(id), ErrorCode::InsufficientSpace);
            CHECK(!fs::exists(tmp.path / "changes.v1"));
        } else {
            CHECK(local.commitOnce(id));
            rejects([&] { log.append(preflight()); });
            CHECK(recoverFirstChangeAudit(id, local, log) && log.events().size() == 1);
        }
    }
}
}

Cases processTests() {
    return {{"mixed_history", mixedHistory}, {"incompatible_history", incompatibleHistory},
            {"repair_evidence", repairEvidence}, {"trusted_paths", trustedPaths}, {"lock_rename", renameDuringUse}, {"locale", locale},
            {"ledger_loss", loss}, {"ledger_boundary", boundary}, {"ledger_approval", approval}, {"ledger_limit", limits},
            {"flock_group", group}, {"flock_rollback", rollback}, {"flock_kill", crash}, {"T15b_process", ups},
            {"audit_restart", restart}, {"audit_damage", damage}, {"audit_concurrent", concurrent}};
}
}
