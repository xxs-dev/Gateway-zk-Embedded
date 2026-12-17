#include "common.hpp"
#include "edge_gateway/hal/linux/locks.hpp"
#include "edge_gateway/hal/linux/persistence.hpp"
#include <csignal>
#include <sys/wait.h>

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
    LinuxFlockLocks locks(tmp.path);
    const Keys keys{"../../outside", "dev:4:3"};
    auto first = locks.tryAcquire(keys, 7);
    CHECK(first && !first.value()->protect(keys, 8) && !first.value()->protect({"dev:4:3"}, 7));
    CHECK(std::distance(fs::directory_iterator(tmp.path), fs::directory_iterator{}) == 2);
    auto guard = first.value()->protect(keys, 7);
    CHECK(guard);
    first.value()->release();
    CHECK(!first.value()->protect(keys, 7));
    fails(locks.tryAcquire(keys, 7), ErrorCode::Busy);
    guard.reset();
    auto next = locks.tryAcquire(keys, 7);
    first.value()->release();
    CHECK(next && next.value()->protect(keys, 7));
    const auto original = fs::directory_iterator(tmp.path)->path();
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
    LinuxFlockLocks locks(tmp.path);
    auto first = locks.tryAcquire({"z"}, 4);
    CHECK(first);
    join(spawn([&] {
        CHECK(!first.value()->holds("z", 4));
        LinuxFlockLocks other(tmp.path);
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
        auto lock = LinuxFlockLocks(tmp.path).tryAcquire({"shared"}, 1);
        CHECK(lock && write(ready[1], "1", 1) == 1);
        alarm(10);
        for (;;) pause();
    });
    close(ready[1]);
    char signal;
    auto count = read(ready[0], &signal, 1);
    close(ready[0]);
    auto competing = LinuxFlockLocks(tmp.path).tryAcquire({"shared"}, 1);
    int status = 0;
    CHECK(kill(child, SIGKILL) == 0 && waitpid(child, &status, 0) == child);
    CHECK(count == 1 && WIFSIGNALED(status) && WTERMSIG(status) == SIGKILL);
    fails(competing, ErrorCode::Busy);
    join(spawn([&] { CHECK(LinuxFlockLocks(tmp.path).tryAcquire({"shared"}, 1)); }));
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
    LinuxFlockLocks locks(tmp.path);
    for (bool standalone : {true, false}) {
        auto owner = own(standalone, locks);
        CHECK(owner && fs::is_regular_file(tmp.path / "station-safety.owner"));
        join(spawn([&] {
            LinuxFlockLocks other(tmp.path);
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

template<class F>
void rejects(F operation) {
    bool rejected = false;
    try { operation(); } catch (const std::runtime_error&) { rejected = true; }
    CHECK(rejected);
}

void restart() {
    Temporary tmp;
    auto identity = approved();
    auto first = LinuxReleaseStore(tmp.path).commitOnce(identity);
    CHECK(first && first.value().outcome == CommitOutcome::AppliedFirst);
    LinuxReleaseStore store(tmp.path);
    auto saved = store.lookup(identity.key());
    CHECK(saved && saved.value().identity.approval == identity.approval);
    auto retry = store.commitOnce(identity);
    CHECK(retry && retry.value().outcome == CommitOutcome::AlreadyApplied);
    CHECK(first.value().first.eventId == retry.value().first.eventId &&
          first.value().first.occurredAt == retry.value().first.occurredAt);
    auto different = identity;
    different.approval.monotonicFloor++;
    CHECK(store.commitOnce(different).value().outcome == CommitOutcome::Conflict);
    LinuxAuditJournal journal(tmp.path);
    CHECK(journal.events().empty());
    fails(recoverFirstChangeAudit(different, store, journal), ErrorCode::TransactionConflict);
    join(spawn([&] {
        LinuxAuditJournal fresh(tmp.path);
        CHECK(recoverFirstChangeAudit(identity, LinuxReleaseStore(tmp.path), fresh));
    }));
    auto original = get(tmp.path / "audit.v1");
    LinuxAuditJournal reopened(tmp.path);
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
    Temporary tmp;
    auto identity = approved();
    LinuxReleaseStore store(tmp.path);
    LinuxAuditJournal journal(tmp.path);
    CHECK(store.commitOnce(identity) && recoverFirstChangeAudit(identity, store, journal));
    auto file = tmp.path / "audit.v1";
    auto original = get(file);
    auto corrupt = original;
    corrupt[5] ^= 1;
    for (auto bytes : {original.substr(0, original.size() - 1), corrupt, original + original, std::string{}}) {
        put(file, bytes);
        rejects([&] { LinuxAuditJournal other(tmp.path); });
        fails(recoverFirstChangeAudit(identity, store, journal), ErrorCode::AppliedAuditPending);
        CHECK(get(file) == bytes);
    }
    auto changes = tmp.path / "changes.v1";
    auto bytes = get(changes);
    for (auto cut : {1, 65}) {
        put(changes, bytes.substr(0, bytes.size() - cut));
        fails(store.lookup(identity.key()), ErrorCode::ReadbackFailed);
        fails(store.commitOnce(identity), ErrorCode::ReadbackFailed);
    }
}

void concurrent() {
    Temporary tmp;
    auto identity = approved();
    std::vector<pid_t> children;
    for (int i = 0; i < 4; ++i) {
        children.push_back(spawn([&, i] {
            LinuxReleaseStore store(tmp.path);
            LinuxAuditJournal journal(tmp.path);
            CHECK(store.commitOnce(identity));
            CHECK(recoverFirstChangeAudit(identity, store, journal));
            auto next = identity;
            next.transaction += std::to_string(i);
            CHECK(store.commitOnce(next).value().outcome == CommitOutcome::AppliedFirst);
            CHECK(recoverFirstChangeAudit(next, store, journal));
        }));
    }
    for (auto child : children) join(child);
    auto events = LinuxAuditJournal(tmp.path).events();
    std::set<std::uint64_t> ids;
    for (const auto& event : events) ids.insert(event.firstChange.value().eventId);
    CHECK(events.size() == 5 && ids.size() == 5 && *ids.rbegin() == 5);
}
}

Cases processTests() {
    return {{"flock_group", group}, {"flock_rollback", rollback}, {"flock_kill", crash}, {"T15b_process", ups},
            {"audit_restart", restart}, {"audit_damage", damage}, {"audit_concurrent", concurrent}};
}
}
