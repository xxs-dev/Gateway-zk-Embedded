#include "deployment_fixture.hpp"
#include <future>
#include <algorithm>
#include <tuple>

namespace hal_test {
namespace {
Fixture installed(const Deployment& target) {
    Fixture fixture;
    if (target.mode == ReleaseMode::Controlled)
        fixture.binding.controlledNodes.emplace(fixture.binding.device, target.node);
    return fixture;
}

ReleaseRequest request(Stage stage, ReleaseMode mode = ReleaseMode::AllInOne) {
    ReleaseRequest candidate;
    candidate.deployment = deployment(mode);
    candidate.detected = installed(candidate.deployment).bound().value();
    candidate.emptyImageVerified = stage == Stage::FirstInstall;
    if (!candidate.emptyImageVerified) candidate.installedMode = mode;
    candidate.trustedEntry = candidate.privilegedChannelBlocked = candidate.preservesGuard = true;
    candidate.configCompatible = candidate.stateCompatible = true;
    candidate.currentTerm = candidate.resultingTerm = 20;
    candidate.task = "task-1";
    auto& approval = candidate.approval;
    auto& material = candidate.material;
    candidate.stage = approval.stage = stage;
    approval.trusted = true;
    approval.approvalId = "approval-1";
    approval.board = candidate.detected.board;
    approval.profileDigest = candidate.detected.digest;
    approval.device = candidate.detected.device;
    approval.generation = candidate.detected.generation;
    approval.layout = candidate.layout = "layout-1";
    approval.mode = material.mode = mode;
    if (mode == ReleaseMode::Controlled) approval.controlledNode = candidate.deployment.node;
    approval.role = material.role = candidate.deployment.role;
    approval.packageDigest = material.digest = "package-digest";
    approval.target = material.target = {"2.0.2", 2};
    material.board = approval.board;
    material.protectedHandle = std::make_shared<ProtectedMaterial>();
    material.signatureVerified = material.signedApplicability = true;
    candidate.entry = mode == ReleaseMode::AllInOne ? Entry::LegacyUpdater :
              mode == ReleaseMode::Standalone ? Entry::StandaloneManager : Entry::ProjectManager;
    if (stage == Stage::FirstInstall) {
        candidate.entry = Entry::ImageInstaller;
    } else {
        candidate.running = approval.source = stage == Stage::OtaUpdate ? Version{"2.0.1", 1} : Version{"2.0.3", 3};
    }
    if (stage == Stage::Rollback) {
        candidate.entry = Entry::Recovery;
        approval.originalTransaction = candidate.transaction = "txn";
        approval.originalApproval = candidate.originalApproval = "previous";
        approval.backupDigest = candidate.backupDigest = "saved";
    }
    return candidate;
}

struct Journal : ReleaseJournal {
    std::mutex mutex;
    std::vector<ReleaseEvent> events;
    auto count(ReleaseStep step) const {
        return std::count_if(events.begin(), events.end(), [step](const auto& event) { return event.step == step; });
    }
    enum class Fault { None, Before, After } fault = Fault::None;
    void append(const ReleaseEvent& event) override {
        std::lock_guard guard(mutex);
        if (event.step != ReleaseStep::FirstChange) {
            CHECK(!event.firstChange);
            events.push_back(event);
            return;
        }
        CHECK(event.firstChange && event.firstChange->eventId);
        const auto failure = std::exchange(fault, Fault::None);
        if (failure == Fault::Before) throw std::runtime_error("追加前失败");
        for (const auto& old : events) {
            if (!old.firstChange || old.firstChange->eventId != event.firstChange->eventId) continue;
            CHECK(old.firstChange->occurredAt == event.firstChange->occurredAt &&
                  old.transaction == event.transaction && old.stage == event.stage &&
                  old.generation == event.generation && old.approvalId == event.approvalId &&
                  old.maskedTarget == event.maskedTarget && old.digest == event.digest);
            return;
        }
        events.push_back(event);
        if (failure == Fault::After) throw std::runtime_error("写入后回执丢失");
    }
};

struct Source : ReleaseSource {
    ReleaseRequest& live;
    Fixture physical;
    unsigned changes = 0, commits = 0;
    std::uint64_t counter = 0;
    Generation revision = 1;
    bool cached = false, swapLast = false, failCommit = false, throwCommit = false;
    mutable std::mutex mutex;
    std::chrono::system_clock::time_point now{100s};
    std::map<ChangeKey, CommittedChange> applied;
    std::function<void()> duringSample, duringPrepare;
    explicit Source(ReleaseRequest& value) : live(value), physical(installed(value.deployment)) {}
    Result<CommittedChange> lookup(const ChangeKey& key) const override {
        std::lock_guard guard(mutex);
        const auto found = applied.find(key);
        if (found == applied.end()) return Error{ErrorCode::Unrecognized, "audit", "没有该事务的提交记录"};
        return found->second;
    }
    Result<ReleaseSample> sample(const LockHandle& lock) override {
        CHECK(lock.holds("gateway-release", live.detected.generation));
        if (duringSample) duringSample();
        std::lock_guard guard(mutex);
        if (!cached) ++counter;
        return ReleaseSample{live, physical.evidence, {physical.record}, physical.binding, counter, revision};
    }
    struct Change final : PreparedChange {
        Source& source;
        std::unique_lock<std::mutex> guard;
        explicit Change(Source& owner) : source(owner) {}
        Result<ReleaseSample> resampleExclusive() override {
            guard = std::unique_lock<std::mutex>(source.mutex);
            auto& board = source.physical;
            return ReleaseSample{source.live, board.evidence, {board.record}, board.binding, source.counter, source.revision};
        }
        Result<CommitReceipt> commitOnce(const ChangeIdentity& identity) override {
            CHECK(guard.owns_lock());
            ++source.commits;
            if (source.throwCommit) throw std::runtime_error("模拟执行器异常");
            if (source.failCommit) return Error{ErrorCode::ReadbackFailed, identity.transaction, "模拟提交失败"};
            const auto key = identity.key();
            const auto previous = source.applied.find(key);
            if (previous != source.applied.end()) {
                if (!(previous->second.identity.approval == identity.approval))
                    return CommitReceipt{CommitOutcome::Conflict, {}};
                return CommitReceipt{CommitOutcome::AlreadyApplied, previous->second.first};
            }
            static std::atomic<std::uint64_t> nextEvent{0};
            const FirstChangeStamp first{++nextEvent, source.now};
            source.applied.emplace(key, CommittedChange{identity, first});
            ++source.changes;
            return CommitReceipt{CommitOutcome::AppliedFirst, first};
        }
    };
    Result<std::unique_ptr<PreparedChange>> prepare(const LockHandle& lock, const ProtectedMaterial& handle,
                                                   std::uint64_t sequence) override {
        CHECK(lock.holds("gateway-release", live.detected.generation));
        if (swapLast) live.material.protectedHandle = std::make_shared<ProtectedMaterial>();
        if (&handle != live.material.protectedHandle.get() || sequence != counter)
            return Error{ErrorCode::StaleManifest, "material", "最后时刻物料被替换"};
        if (duringPrepare) duringPrepare();
        return std::unique_ptr<PreparedChange>(new Change(*this));
    }
};

void executorExpiry() {
    for (const std::string event : {"time", "generation", "lock", "material", "sequence"}) {
        auto live = request(Stage::Rollback);
        Source source(live);
        auto& fixture = source.physical;
        fixture.binding.manual = true;
        fixture.binding.expires = fixture.state->time + 1s;
        live.detected = fixture.bound().value();
        Locks locks;
        Journal journal;
        auto ticket = ReleaseTicket::begin(live, locks, journal, source);
        source.duringPrepare = [&] {
            locks.duringCheck = [&] {
                if (event == "generation") ++fixture.state->current;
                else if (event == "lock") locks.active->revoke("gateway-release");
                else if (event == "material") live.material.protectedHandle = std::make_shared<ProtectedMaterial>();
                else if (event == "sequence") ++source.counter;
                else fixture.state->time = *fixture.binding.expires;
            };
        };
        fails(ticket.value().applyFirst(), ErrorCode::StaleManifest);
        CHECK(!source.changes && locks.active->empty());
        CHECK(journal.events.back().rejection == ErrorCode::StaleManifest);
    }
}

void consumption() {
    for (auto scenario : {"reenter", "concurrent", "error", "exception"}) {
        const std::string mode = scenario;
        Locks locks;
        Journal journal;
        auto live = request(Stage::Rollback);
        Source source(live);
        auto ticket = ReleaseTicket::begin(live, locks, journal, source);
        bool attempted = false;
        source.duringSample = [&] {
            if (std::exchange(attempted, true)) return;
            auto nested = [&] {
                fails(ticket.value().applyFirst(), ErrorCode::Busy);
                fails(ticket.value().recheck(), ErrorCode::Busy);
            };
            if (mode == "concurrent") std::async(std::launch::async, nested).get();
            else nested();
            CHECK(locks.active->count("gateway-release") && !source.changes);
        };
        source.duringPrepare = [&] { CHECK(locks.active->count("gateway-release")); };
        source.failCommit = mode == "error";
        source.throwCommit = mode == "exception";
        if (source.throwCommit) {
            bool caught = false;
            try {
                (void)ticket.value().applyFirst();
            } catch (const std::runtime_error& error) {
                caught = std::string(error.what()) == "模拟执行器异常";
            }
            CHECK(caught && !source.changes);
        } else if (source.failCommit) {
            fails(ticket.value().applyFirst(), ErrorCode::ReadbackFailed);
            CHECK(!source.changes && journal.events.back().rejection == ErrorCode::ReadbackFailed);
        } else {
            CHECK(ticket.value().applyFirst() && source.changes == 1);
            CHECK(source.commits == 1);
            auto retry = ReleaseTicket::begin(live, locks, journal, source);
            CHECK(retry && retry.value().applyFirst() && source.changes == 1);
            CHECK(journal.count(ReleaseStep::FirstChange) == 1 && journal.count(ReleaseStep::Retry) == 1);
            CHECK(journal.events.back().transaction == live.transaction);
        }
        CHECK(attempted && locks.active->empty());
        fails(ticket.value().applyFirst(), ErrorCode::Busy);
        CHECK(source.changes <= 1 && source.commits == (source.failCommit || source.throwCommit ? 1u : 2u));
    }
}

void rejectInvalidAudit(const ChangeIdentity& expected, const ChangeHistory& history, Journal& journal) {
    const auto before = journal.events.size();
    auto wrong = expected;
    wrong.transaction += "-missing";
    fails(recoverFirstChangeAudit(wrong, history, journal), ErrorCode::Unrecognized);
    wrong = expected;
    wrong.approval.device = "device2";
    fails(recoverFirstChangeAudit(wrong, history, journal), ErrorCode::Unrecognized);
    wrong = expected;
    wrong.approval.stage = Stage::Rollback;
    fails(recoverFirstChangeAudit(wrong, history, journal), ErrorCode::Unrecognized);
    wrong = expected;
    wrong.approval.packageDigest = "another-package";
    fails(recoverFirstChangeAudit(wrong, history, journal), ErrorCode::TransactionConflict);
    wrong = expected;
    ++wrong.approval.monotonicFloor;
    fails(recoverFirstChangeAudit(wrong, history, journal), ErrorCode::TransactionConflict);

    // 即使存储方误返回了别的设备或事务，也不能把它当成本次查到的历史事件。
    struct Misrouted : ChangeHistory {
        CommittedChange record;
        Result<CommittedChange> lookup(const ChangeKey&) const override { return record; }
    } other;
    other.record = history.lookup(expected.key()).value();
    other.record.identity.approval.device = "device2";
    fails(recoverFirstChangeAudit(expected, other, journal), ErrorCode::WrongBoard);
    other.record.identity = expected;
    other.record.identity.transaction += "-other";
    fails(recoverFirstChangeAudit(expected, other, journal), ErrorCode::TransactionConflict);
    other.record.identity = expected;
    other.record.first.eventId = 0;
    fails(recoverFirstChangeAudit(expected, other, journal), ErrorCode::Untrusted);
    CHECK(journal.events.size() == before);
}

void independentAudit(Journal::Fault failure) {
    for (const std::string scenario : {"updated", "installed", "expired"}) {
        auto live = request(scenario == "installed" ? Stage::FirstInstall : Stage::OtaUpdate);
        Source source(live);
        auto& physical = source.physical;
        if (scenario == "expired") {
            physical.binding.manual = true;
            physical.binding.expires = physical.state->time + 1s;
            live.detected = physical.bound().value();
        }
        const auto original = live;
        Locks locks;
        Journal journal;
        journal.fault = failure;
        auto ticket = ReleaseTicket::begin(live, locks, journal, source);
        CHECK(ticket);
        fails(ticket.value().applyFirst(), ErrorCode::AppliedAuditPending);
        fails(ticket.value().applyFirst(), ErrorCode::Busy);
        CHECK(source.changes == 1 && source.commits == 1 && source.applied.size() == 1);
        const auto stamp = source.applied.begin()->second.first;
        CHECK(stamp.eventId && stamp.occurredAt == source.now && locks.active->empty());

        source.now += 2h;
        if (scenario == "updated") live.running = live.approval.target;
        if (scenario == "installed") live.emptyImageVerified = false;
        if (scenario == "expired") physical.state->time = *physical.binding.expires;
        const auto denied = scenario == "expired" ? ErrorCode::StaleManifest : ErrorCode::PermissionDenied;
        // 新请求和变更前保存的请求都不能绕过原发布检查。
        fails(ReleaseTicket::begin(live, locks, journal, source), denied);
        fails(ReleaseTicket::begin(original, locks, journal, source), denied);
        CHECK(source.changes == 1 && source.commits == 1 && locks.active->empty());
        const auto previous = failure == Journal::Fault::Before ? 0 : 1;
        CHECK(journal.count(ReleaseStep::FirstChange) == previous);

        const auto lockCalls = locks.calls;
        const auto samples = source.counter;
        const auto events = journal.events.size();
        const ChangeIdentity expected{original.approval, original.task};
        source.duringSample = source.duringPrepare = [] { CHECK(false); };
        live.approval.approvalId = live.task = live.material.digest = "new-release";
        rejectInvalidAudit(expected, source, journal);
        auto recover = [&] { return recoverFirstChangeAudit(expected, source, journal); };
        journal.fault = Journal::Fault::Before;
        fails(recover(), ErrorCode::AppliedAuditPending);
        CHECK(journal.count(ReleaseStep::FirstChange) == previous);

        auto concurrent = std::async(std::launch::async, recover);
        CHECK(recover() && concurrent.get());
        CHECK(recover());
        CHECK(journal.count(ReleaseStep::FirstChange) == 1 && !journal.count(ReleaseStep::Retry));
        CHECK(journal.events.size() == events + 1 - previous);
        for (const auto& event : journal.events) {
            if (event.step != ReleaseStep::FirstChange) continue;
            CHECK(event.firstChange && event.firstChange->eventId == stamp.eventId);
            CHECK(event.firstChange->occurredAt == stamp.occurredAt && !event.rejection);
            CHECK(event.stage == original.stage && event.transaction == original.task);
            CHECK(event.generation == original.approval.generation && event.maskedTarget == "***e1");
            CHECK(event.approvalId == original.approval.approvalId && event.digest == original.material.digest);
        }
        CHECK(source.changes == 1 && source.commits == 1 && source.applied.size() == 1);
        CHECK(source.counter == samples && locks.calls == lockCalls && locks.active->empty());
    }
}

void auditRecovery() {
    for (auto failure : {Journal::Fault::Before, Journal::Fault::After}) {
        independentAudit(failure);
        auto live = request(Stage::OtaUpdate);
        Source source(live);
        Journal journal;
        Locks locks;
        journal.fault = failure;
        auto ticket = ReleaseTicket::begin(live, locks, journal, source);
        const auto original = source.now;
        fails(ticket.value().applyFirst(), ErrorCode::AppliedAuditPending);
        fails(ticket.value().applyFirst(), ErrorCode::Busy);
        CHECK(source.changes == 1 && locks.active->empty() && source.applied.size() == 1);
        CHECK(journal.count(ReleaseStep::FirstChange) == (failure == Journal::Fault::Before ? 0 : 1));
        CHECK(!journal.count(ReleaseStep::Retry));
        const auto stamp = source.applied.begin()->second.first;
        CHECK(stamp.eventId && stamp.occurredAt == original);
        source.now += 2h;
        auto retry = ReleaseTicket::begin(live, locks, journal, source);
        CHECK(retry.value().applyFirst() && locks.active->empty());
        CHECK(source.changes == 1 && source.commits == 2);
        CHECK(journal.count(ReleaseStep::FirstChange) == 1 && journal.count(ReleaseStep::Retry) == 1);
        CHECK(journal.events.back().step == ReleaseStep::Retry);
        for (const auto& event : journal.events) {
            if (event.step != ReleaseStep::FirstChange) continue;
            CHECK(event.firstChange && event.firstChange->occurredAt == original);
            CHECK(event.firstChange->eventId == stamp.eventId && event.transaction == live.task);
        }
    }
}

void finalSnapshot() {
    for (const std::string event : {"term", "both", "approval", "mode", "evidence", "backup", "approval-id", "reapproved"}) {
        auto live = request(Stage::Rollback);
        Source source(live);
        Journal journal;
        Locks locks;
        auto ticket = ReleaseTicket::begin(live, locks, journal, source);
        const auto handle = live.material.protectedHandle;
        source.duringPrepare = [&] {
            std::lock_guard guard(source.mutex);
            CHECK(source.counter == 2);
            if (event == "reapproved") {
                live.approval.trusted = false;
                ++source.revision;
                live.approval.trusted = true;
                ++source.revision;
            }
            if (event == "term") live.currentTerm = 21;
            if (event == "both") live.currentTerm = live.resultingTerm = 21;
            if (event == "approval") live.approval.trusted = false;
            if (event == "mode") live.deployment.mode = ReleaseMode::Standalone;
            if (event == "evidence") source.physical.evidence.manufacturer.reset();
            if (event == "backup") live.backupDigest = live.approval.backupDigest = "another";
            if (event == "approval-id") live.approval.approvalId = "another";
        };
        const auto outcome = ticket.value().applyFirst();
        CHECK(!outcome);
        if (event == "term") fails(outcome, ErrorCode::Incompatible);
        if (event == "approval") fails(outcome, ErrorCode::Untrusted);
        if (event == "reapproved" || event == "both") fails(outcome, ErrorCode::StaleManifest);
        CHECK(source.counter == 2 && live.material.protectedHandle == handle);
        CHECK(!source.changes && !source.commits && !journal.count(ReleaseStep::FirstChange));
        CHECK(journal.events.back().rejection && locks.active->empty());
    }
}

void transactions() {
    auto live = request(Stage::OtaUpdate);
    Source source(live);
    Journal journal;
    Locks locks;
    auto apply = [&] {
        auto ticket = ReleaseTicket::begin(live, locks, journal, source);
        CHECK(ticket);
        return ticket.value().applyFirst();
    };
    CHECK(apply() && source.changes == 1);
    CHECK(apply() && source.changes == 1);
    CHECK(journal.count(ReleaseStep::FirstChange) == 1 && journal.count(ReleaseStep::Retry) == 1);
    auto forward = live;
    ++live.approval.monotonicFloor;
    fails(apply(), ErrorCode::TransactionConflict);
    live = forward;
    live.approval.packageDigest = live.material.digest = "changed";
    live.material.protectedHandle = std::make_shared<ProtectedMaterial>();
    fails(apply(), ErrorCode::TransactionConflict);
    CHECK(source.changes == 1 && locks.active->empty());
    live = request(Stage::Rollback);
    live.approval.originalTransaction = live.transaction = forward.task;
    live.approval.originalApproval = live.originalApproval = forward.approval.approvalId;
    CHECK(apply() && source.changes == 2);
    CHECK(journal.events.back().transaction == forward.task);
    CHECK(journal.count(ReleaseStep::FirstChange) == 2 && journal.count(ReleaseStep::Retry) == 1);
    live = forward;
    auto& physical = source.physical;
    physical.binding.device = physical.evidence.device = "device2";
    live.detected = physical.bound().value();
    live.approval.device = live.deployment.node = "device2";
    CHECK(apply() && source.changes == 3 && journal.count(ReleaseStep::FirstChange) == 3);
}

void firstReject() {
    for (auto mode : modes) {
        auto candidate = request(Stage::FirstInstall, mode);
        Locks locks;
        Journal journal;
        Source source(candidate);
        candidate.material.board.reset();
        fails(ReleaseTicket::begin(candidate, locks, journal, source), ErrorCode::PermissionDenied);
        candidate.material.board = candidate.detected.board;
        candidate.privilegedChannelBlocked = false;
        fails(ReleaseTicket::begin(candidate, locks, journal, source), ErrorCode::Untrusted);
        candidate.privilegedChannelBlocked = true;
        candidate.entry = Entry::LegacyUpdater;
        CHECK(!ReleaseTicket::begin(candidate, locks, journal, source));
        CHECK(locks.active->empty());
        CHECK(journal.events.size() == 3 && !source.changes);
        for (const auto& event : journal.events) {
            CHECK(event.rejection && event.step == ReleaseStep::Preflight);
            CHECK(event.maskedTarget != candidate.detected.device);
        }
    }
}

void recheck() {
    for (auto stage : allStages) {
        for (auto mode : modes) {
            Locks locks;
            Journal journal;
            auto original = request(stage, mode);
            auto reject = [&](auto replace) {
                auto live = original;
                Source source(live);
                auto ticket = ReleaseTicket::begin(original, locks, journal, source);
                CHECK(ticket);
                fails(ReleaseTicket::begin(original, locks, journal, source), ErrorCode::Busy);
                replace(live);
                if (live.deployment.mode != mode) source.physical = installed(live.deployment);
                CHECK(checkRelease(live));
                fails(ticket.value().applyFirst(), ErrorCode::StaleManifest);
                CHECK(journal.events.back().rejection == ErrorCode::StaleManifest);
                CHECK(!ticket.value().recheck() && !ticket.value().applyFirst());
                CHECK(locks.active->empty() && !source.changes);
            };
            reject([](auto& live) { live.material.protectedHandle = std::make_shared<ProtectedMaterial>(); });
            reject([](auto& live) { live.task = "different"; });
            reject([](auto& live) { live.approval.packageDigest = live.material.digest = "new"; });
            reject([](auto& live) { live.approval.approvalId = "new"; });
            reject([&](auto& live) {
                auto other = request(stage, mode == ReleaseMode::Controlled ?
                                     ReleaseMode::Standalone : ReleaseMode::Controlled);
                other.material.protectedHandle = live.material.protectedHandle;
                live = other;
            });
            // 两组证据各自能放行，不能在一张票据内改换成品和线束。
            {
                auto live = original;
                Source source(live);
                auto ticket = ReleaseTicket::begin(original, locks, journal, source);
                CHECK(ticket);
                auto& physical = source.physical;
                physical.binding.board.wiringRevision = "other";
                physical.record.profile.board = physical.binding.board;
                physical.evidence.manufacturer = physical.binding.board;
                physical.binding.profileDigest = physical.record.digest = "other-profile";
                live.detected = physical.bound().value();
                live.material.board = live.approval.board = live.detected.board;
                live.approval.profileDigest = live.detected.digest;
                CHECK(checkRelease(live));
                fails(ticket.value().applyFirst(), ErrorCode::StaleManifest);
                CHECK(!source.changes && locks.active->empty());
                CHECK(journal.events.back().rejection == ErrorCode::StaleManifest);
            }
            Source source(original);
            auto ticket = ReleaseTicket::begin(original, locks, journal, source);
            CHECK(ticket.value().recheck());
            CHECK(ticket.value().applyFirst());
            CHECK(!ticket.value().applyFirst() && source.changes == 1);
            CHECK(journal.events.back().step == ReleaseStep::FirstChange);
        }
    }
}

void continuous() {
    for (int scenario : {0, 1, 2, 3, 4}) {
        Locks locks;
        Journal journal;
        auto live = request(Stage::Rollback);
        Source source(live);
        auto ticket = ReleaseTicket::begin(live, locks, journal, source);
        CHECK(ticket);
        live.currentTerm = live.resultingTerm = 25;
        CHECK(ticket.value().recheck());
        if (scenario == 0) live.currentTerm = live.resultingTerm = 21;
        if (scenario == 1) source.cached = true;
        if (scenario == 2) source.swapLast = true;
        if (scenario == 3) live.material.protectedHandle = std::make_shared<ProtectedMaterial>();
        if (scenario == 4) {
            source.physical.evidence.manufacturer->vendor = "different";
            fails(ticket.value().applyFirst(), ErrorCode::WrongBoard);
            CHECK(journal.events.back().rejection == ErrorCode::WrongBoard);
            CHECK(!ticket.value().applyFirst() && !source.changes && locks.active->empty());
            continue;
        }
        if (scenario == 0) fails(ticket.value().recheck(), ErrorCode::StaleManifest);
        else fails(ticket.value().applyFirst(), ErrorCode::StaleManifest);
        CHECK(!ticket.value().applyFirst() && !source.changes && locks.active->empty());
        CHECK(journal.events.back().rejection == ErrorCode::StaleManifest);
    }
}

void expiry() {
    for (auto stage : allStages) {
        Fixture fixture;
        fixture.binding.manual = true;
        const auto end = fixture.state->time + 1s;
        fixture.binding.expires = end;
        auto live = request(stage);
        live.detected = fixture.bound().value();
        Source source(live);
        source.physical = fixture;
        Locks locks;
        Journal journal;
        auto ticket = ReleaseTicket::begin(live, locks, journal, source);
        CHECK(ticket && ticket.value().recheck());
        fixture.state->time = end;
        fails(ticket.value().recheck(), ErrorCode::StaleManifest);
        CHECK(!ticket.value().applyFirst() && locks.active->empty());
        for (auto time : {end, end + 1s}) {
            fixture.state->time = time;
            fails(ReleaseTicket::begin(live, locks, journal, source), ErrorCode::StaleManifest);
        }
        CHECK(locks.calls == 1 && !source.changes);
    }
    Fixture fixture;
    auto live = request(Stage::OtaUpdate);
    live.detected = fixture.bound().value();
    Source source(live);
    Locks locks;
    Journal journal;
    auto ticket = ReleaseTicket::begin(live, locks, journal, source);
    ++fixture.state->current;
    fails(ticket.value().applyFirst(), ErrorCode::StaleManifest);
    CHECK(!source.changes && locks.active->empty());
}

void legacy() {
    for (auto stage : allStages) {
        for (auto mode : modes) {
            auto candidate = request(stage, mode);
            candidate.material.board.reset();
            candidate.material.mode = ReleaseMode::Unknown;
            candidate.material.role = Role::Unknown;
            candidate.material.signedApplicability = false;
            candidate.approval.independent = candidate.approval.originalLegacyPackage = candidate.legacyInventoryApproved = true;
            CHECK(!checkRelease(candidate));
            Fixture old;
            old.record.profile.board.vendor = old.binding.board.vendor = "Zhongke";
            old.evidence.manufacturer = old.binding.board;
            candidate.approval.board = old.binding.board;
            candidate.detected = old.bound().value();
            if (mode != ReleaseMode::AllInOne) {
                CHECK(!checkRelease(candidate));
                continue;
            }
            for (auto device : {"old-6", "old-7"}) {
                old.binding.device = old.evidence.device = candidate.approval.device = candidate.deployment.node = device;
                candidate.detected = old.bound().value();
                CHECK(checkRelease(candidate));
            }
            old.evidence.manufacturer.reset();
            candidate.detected = old.bound().value();
            fails(checkRelease(candidate), ErrorCode::PermissionDenied);
            old.evidence.manufacturer = old.binding.board;
            candidate.detected = old.bound().value();
            candidate.legacyInventoryApproved = false;
            CHECK(!checkRelease(candidate));
            candidate.legacyInventoryApproved = true;
            candidate.approval.originalLegacyPackage = false;
            CHECK(!checkRelease(candidate));
            candidate.approval.originalLegacyPackage = true;
            candidate.material.digest += "x";
            fails(checkRelease(candidate), ErrorCode::DigestMismatch);
            candidate.material.digest = candidate.approval.packageDigest;
            candidate.approval.independent = false;
            CHECK(!checkRelease(candidate));
        }
    }
}

void wrongBoard() {
    for (auto mode : modes) {
        for (auto stage : allStages) {
            auto candidate = request(stage, mode);
            CHECK(checkRelease(candidate));
            auto reject = [&](auto mutate) {
                auto modified = candidate;
                mutate(modified);
                CHECK(!checkRelease(modified));
            };
            reject([](auto& changed) { changed.deployment.node = "other"; });
            reject([](auto& changed) { ++changed.deployment.generation; });
            reject([](auto& changed) { changed.detected.board.carrierRevision = "B"; });
            reject([](auto& changed) { changed.material.board->vendor = "other"; });
            reject([](auto& changed) { changed.detected.source = EvidenceSource::Manufacturer; });
            reject([](auto& changed) { changed.detected.device.clear(); });
            reject([](auto& changed) { changed.material.digest.clear(); });
            reject([](auto& changed) { changed.material.signatureVerified = false; });
            reject([](auto& changed) { changed.material.signedApplicability = false; });
            reject([](auto& changed) { changed.approval.trusted = false; });
            reject([](auto& changed) { changed.approval.mode = ReleaseMode::Unknown; });
            reject([](auto& changed) { changed.approval.role = Role::Unknown; });
            reject([](auto& changed) { changed.approval.target.name = "other"; });
            reject([](auto& changed) { ++changed.approval.generation; });
            reject([](auto& changed) { changed.approval.profileDigest.clear(); });
            reject([](auto& changed) { changed.approval.stage = changed.stage == Stage::FirstInstall ?
                                                  Stage::OtaUpdate : Stage::FirstInstall; });
            reject([](auto& changed) { changed.layout = "other"; });
            reject([](auto& changed) { changed.preservesGuard = false; });
            reject([](auto& changed) { changed.entry = Entry::Unknown; });
            reject([](auto& changed) { --*changed.resultingTerm; });
            reject([](auto& changed) { changed.currentTerm.reset(); });
            if (mode != ReleaseMode::AllInOne)
                reject([](auto& changed) { changed.currentTerm.reset(); changed.resultingTerm.reset(); });
            if (mode != ReleaseMode::AllInOne) reject([](auto& changed) { changed.entry = Entry::LegacyUpdater; });
        }
    }
}

void downgrade() {
    auto candidate = request(Stage::Downgrade);
    candidate.stateCompatible = false;
    fails(checkRelease(candidate), ErrorCode::Incompatible);
    candidate.stateCompatible = true;
    candidate.configCompatible = false;
    fails(checkRelease(candidate), ErrorCode::Incompatible);
    candidate.configCompatible = true;
    candidate.running.name = "wrong";
    CHECK(!checkRelease(candidate));
    candidate.running = candidate.approval.source;
    candidate.stage = candidate.approval.stage = Stage::OtaUpdate;
    CHECK(!checkRelease(candidate));
}

void rollback() {
    for (auto field : {&ReleaseRequest::transaction, &ReleaseRequest::backupDigest,
                       &ReleaseRequest::originalApproval}) {
        auto candidate = request(Stage::Rollback);
        candidate.*field = "wrong";
        fails(checkRelease(candidate), ErrorCode::RestrictedRecovery);
        (candidate.*field).clear();
        fails(checkRelease(candidate), ErrorCode::RestrictedRecovery);
    }
    auto candidate = request(Stage::Rollback);
    candidate.approval.monotonicFloor = 21;
    fails(checkRelease(candidate), ErrorCode::Incompatible);
}

void registrationConflict(ReleaseMode mode, bool legacyPackage) {
    auto candidate = request(Stage::OtaUpdate, mode);
    Source source(candidate);
    auto& board = source.physical;
    if (legacyPackage) {
        board.record.profile.board.vendor = board.binding.board.vendor = "Zhongke";
        board.evidence.manufacturer = candidate.approval.board = board.binding.board;
        candidate.material.board.reset();
        candidate.material.mode = ReleaseMode::Unknown;
        candidate.material.role = Role::Unknown;
        candidate.material.signedApplicability = false;
        candidate.approval.independent = candidate.approval.originalLegacyPackage = candidate.legacyInventoryApproved = true;
    }
    auto& binding = board.binding;
    auto& nodes = binding.controlledNodes;
    Locks locks;
    Journal journal;
    auto begin = [&] {
        candidate.detected = board.bound().value();
        return ReleaseTicket::begin(candidate, locks, journal, source);
    };
    auto refused = [&](ReleaseStep step) {
        CHECK(!source.commits && !source.changes && locks.active->empty());
        CHECK(!journal.events.empty() && journal.events.back().step == step);
        CHECK(journal.events.back().rejection == ErrorCode::ModeConflict);
    };
    auto registerLocal = [&] { nodes[binding.device] = "station_03-A"; };
    registerLocal();
    fails(begin(), ErrorCode::ModeConflict);
    CHECK(!locks.calls && journal.events.size() == 1);
    refused(ReleaseStep::Preflight);
    // 分别模拟取锁后、执行器准备期间出现冲突，两次复采都要留下拒因。
    nodes.clear();
    source.duringSample = registerLocal;
    fails(begin(), ErrorCode::ModeConflict);
    refused(ReleaseStep::Recheck);
    source.duringSample = {};
    nodes.clear();
    auto ticket = begin();
    CHECK(ticket);
    source.duringPrepare = registerLocal;
    fails(ticket.value().applyFirst(), ErrorCode::ModeConflict);
    refused(ReleaseStep::Recheck);
    source.duringPrepare = {};
    // 仅有其他设备登记时，同一代也不能误拦本机。
    nodes.erase(binding.device);
    nodes.emplace("other-device", "station_04");
    auto unrelated = begin();
    CHECK(unrelated && unrelated.value().applyFirst() && source.changes == 1);
    // 迁移撤销登记后换代。旧绑定失效，按新代次批准的任务才能提交。
    registerLocal();
    candidate.detected = board.bound().value();
    nodes.erase(binding.device);
    candidate.approval.generation = candidate.deployment.generation = binding.generation = ++board.state->current;
    fails(checkRelease(candidate), ErrorCode::StaleManifest);
    candidate.task = "migrated";
    auto migrated = begin();
    CHECK(migrated && migrated.value().applyFirst() && source.changes == 2);
    CHECK(journal.events.back().step == ReleaseStep::FirstChange);
}

void markers() {
    registrationConflict(ReleaseMode::AllInOne, true);
    registrationConflict(ReleaseMode::AllInOne, false);
    registrationConflict(ReleaseMode::Standalone, false);
    for (auto stage : allStages) {
        auto candidate = request(stage);
        CHECK(checkRelease(candidate));
        for (auto marker : {&Deployment::varLibStation, &Deployment::etcStation, &Deployment::residualWitness,
                            &Deployment::standaloneInstalled, &Deployment::projectInstalled,
                            &Deployment::epochParentApproved}) {
            candidate.deployment.*marker = true;
            Locks locks;
            Journal journal;
            Source source(candidate);
            fails(ReleaseTicket::begin(candidate, locks, journal, source), ErrorCode::ModeConflict);
            CHECK(!locks.calls && !source.changes && journal.events.size() == 1);
            CHECK(journal.events.front().rejection == ErrorCode::ModeConflict);
            CHECK(candidate.deployment.*marker);
            candidate.deployment.*marker = false;
        }
        candidate.deployment.classifiedLegacy = false;
        fails(checkRelease(candidate), ErrorCode::ModeConflict);
    }
}

}

Cases releaseTests() {
    return {{"audit_recovery", auditRecovery}, {"final_snapshot", finalSnapshot}, {"transactions", transactions},
            {"executor_expiry", executorExpiry}, {"ticket_consumption", consumption},
            {"T02a_first_reject", firstReject}, {"T02b_recheck", recheck}, {"T12a_legacy", legacy},
            {"T12b_board", wrongBoard}, {"T12b_downgrade", downgrade}, {"T12b_rollback", rollback},
            {"release_expiry", expiry}, {"release_continuity", continuous}, {"T13c_markers", markers}};
}
}
