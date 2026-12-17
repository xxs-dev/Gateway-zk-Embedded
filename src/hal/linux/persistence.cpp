#include "edge_gateway/hal/linux/persistence.hpp"
#include "file.hpp"
#include "digest.hpp"

#include <charconv>
#include <stdexcept>
#include <string_view>
#include <sys/file.h>

namespace edge_gateway::hal {
namespace {
using namespace linux_detail;
using WallClock = std::chrono::system_clock;
using Number = std::uint64_t;
using History = std::map<ChangeKey, CommittedChange>;
constexpr size_t maxBytes = 64 * 1024 * 1024;
constexpr auto boundaryName = "boundary.v1";
constexpr auto maxField = 4096;
constexpr auto historyName = "changes.v1";
constexpr auto journalName = "audit.v1";

void require(bool ok) {
    if (!ok) throw std::runtime_error("发布记录损坏、冲突或读写未确认");
}

// 锁住稳定的目录节点，避免 rename 更换文件后其他进程锁到不同的文件。
File lockedDirectory(const LinuxLedger& ledger, int operation) {
    auto directory = directoryAt(ledger.directory, ledger.temporaryFixture);
    require(directory && flock(directory.number, operation) == 0);
    auto visible = directoryAt(ledger.directory, ledger.temporaryFixture);
    require(sameFile(directory.number, visible.number));
    return directory;
}

std::string load(int directory, const char* name) {
    File file(openat(directory, name, O_RDONLY | fileFlags));
    if (!file && errno == ENOENT && std::string_view(name) != boundaryName) return {};
    std::string bytes;
    require(file && file.regular() && trusted(file.number) && readAll(file.number, bytes, maxBytes));
    require(!bytes.empty() && bytes.back() == '\n');
    return bytes;
}

void writeSync(const File& file, const std::string& bytes) {
    require(file && file.regular() && trusted(file.number) && bytes.size() <= maxBytes);
    size_t offset = 0;
    while (offset < bytes.size()) {
        const auto count = write(file.number, bytes.data() + offset, bytes.size() - offset);
        if (count < 0 && errno == EINTR) continue;
        require(count > 0);
        offset += count;
    }
    require(fsync(file.number) == 0);
}

void replace(int directory, const char* target, const std::string& bytes) {
    constexpr auto temporary = "ledger.v1.next";
    File previous(openat(directory, temporary, O_RDONLY | fileFlags));
    if (previous) {
        require(previous.regular() && trusted(previous.number));
        require(unlinkat(directory, temporary, 0) == 0);
    } else require(errno == ENOENT);
    File file(openat(directory, temporary, O_CREAT | O_EXCL | O_WRONLY | fileFlags, 0600));
    struct Cleanup {
        int directory;
        const char* name;
        ~Cleanup() { if (name) unlinkat(directory, name, 0); }
    } cleanup{directory, file ? temporary : nullptr};
    writeSync(file, bytes);
    require(renameat(directory, temporary, directory, target) == 0);
    cleanup.name = nullptr;
    require(fsync(directory) == 0);
}

// 每行固定字段顺序，以制表符分隔。字符串按字节转十六进制，可无损保存换行和空字节。
struct Writer {
    std::string line;
    void put(Number value) { line += '\t' + std::to_string(value); }
    void put(const std::string& value) {
        constexpr char hex[] = "0123456789abcdef";
        line += '\t';
        for (unsigned char byte : value) {
            line += hex[byte >> 4];
            line += hex[byte & 15];
        }
    }
    void stamp(const FirstChangeStamp& first) {
        put(first.eventId);
        const auto time = std::chrono::duration_cast<std::chrono::nanoseconds>(first.occurredAt.time_since_epoch());
        require(time.count() > 0);
        put(time.count());
    }
    std::string finish() const { return line + '\t' + sha256Hex(line) + '\n'; }
};

class Reader {
    const std::string& bytes_;
    size_t offset_, end_;
    std::string_view next() {
        require(offset_ <= end_);
        auto finish = bytes_.find('\t', offset_);
        require(finish <= end_);
        const auto field = std::string_view(bytes_).substr(offset_, finish - offset_);
        offset_ = finish + 1;
        return field;
    }
public:
    Reader(const std::string& bytes, size_t& cursor, const std::string& tag) : bytes_(bytes), offset_(cursor) {
        const auto newline = bytes.find('\n', cursor);
        require(newline != std::string::npos && newline >= cursor + 65);
        end_ = newline - 65;
        require(bytes[end_] == '\t' && bytes.substr(end_ + 1, 64) ==
                sha256Hex(bytes.substr(cursor, end_ - cursor)));
        require(next() == tag);
        cursor = newline + 1;
    }
    Number number(Number maximum = UINT64_MAX) {
        auto field = next();
        Number result = 0;
        auto parsed = std::from_chars(field.data(), field.data() + field.size(), result);
        require(parsed.ec == std::errc{} && parsed.ptr == field.data() + field.size() &&
                result <= maximum && (field.size() == 1 || field.front() != '0'));
        return result;
    }
    std::string text() {
        auto field = next();
        require(field.size() % 2 == 0 && field.size() <= maxField * 2);
        std::string result;
        auto digit = [](char ch) {
            if (ch >= '0' && ch <= '9') return ch - '0';
            require(ch >= 'a' && ch <= 'f');
            return ch - 'a' + 10;
        };
        for (size_t i = 0; i < field.size(); i += 2)
            result += static_cast<char>(digit(field[i]) * 16 + digit(field[i + 1]));
        return result;
    }
    FirstChangeStamp stamp() {
        auto id = number();
        const auto time = number(INT64_MAX);
        require(time > 0);
        return {id, WallClock::time_point{std::chrono::nanoseconds{time}}};
    }
    void done() const { require(offset_ == end_ + 1); }
};

bool valid(const ChangeIdentity& identity) {
    const auto& approval = identity.approval;
    for (const auto* field : {&identity.transaction, &approval.device, &approval.approvalId,
            &approval.packageDigest, &approval.layout, &approval.profileDigest, &approval.board.vendor,
            &approval.board.product, &approval.board.carrierRevision, &approval.board.wiringRevision,
            &approval.target.name, &approval.source.name, &approval.originalTransaction,
            &approval.originalApproval, &approval.backupDigest, &approval.controlledNode})
        if (field->size() > maxField) return false;
    return approval.validFor(identity.transaction);
}

std::string encode(const CommittedChange& change) {
    const auto& approval = change.identity.approval;
    // 非受控账行继续沿用原格式。受控记录必须包含独立批准的节点名。
    Writer out{approval.mode == ReleaseMode::Controlled ? "C2" : "C1"};
    out.stamp(change.first);
    out.put(change.identity.transaction);
    out.put(approval.device);
    out.put(approval.profileDigest);
    out.put(approval.packageDigest);
    out.put(approval.layout);
    out.put(approval.approvalId);
    out.put(approval.board.vendor);
    out.put(approval.board.product);
    out.put(approval.board.carrierRevision);
    out.put(approval.board.wiringRevision);
    out.put(Number(approval.stage));
    out.put(Number(approval.mode));
    out.put(Number(approval.role));
    out.put(approval.source.name);
    out.put(approval.source.order);
    out.put(approval.target.name);
    out.put(approval.target.order);
    out.put(approval.generation);
    out.put(approval.trusted);
    out.put(approval.independent);
    out.put(approval.originalLegacyPackage);
    out.put(approval.originalTransaction);
    out.put(approval.originalApproval);
    out.put(approval.backupDigest);
    out.put(approval.monotonicFloor);
    if (approval.mode == ReleaseMode::Controlled) out.put(approval.controlledNode);
    return out.finish();
}

// 整份快照另加摘要，截断在完整行边界时也不能重复分配已用过的事件编号。
std::string loadHistory(int directory) {
    auto bytes = load(directory, historyName);
    if (bytes.empty()) return {};
    require(bytes.size() > 65);
    const auto digest = bytes.substr(bytes.size() - 65, 64);
    bytes.resize(bytes.size() - 65);
    require(bytes.back() == '\n' && digest == sha256Hex(bytes));
    return bytes;
}

History decodeHistory(const std::string& bytes) {
    History records;
    for (size_t cursor = 0; cursor < bytes.size();) {
        const bool controlled = bytes.compare(cursor, 3, "C2\t") == 0;
        Reader in(bytes, cursor, controlled ? "C2" : "C1");
        CommittedChange change{};
        change.first = in.stamp();
        require(change.first.eventId == records.size() + 1);
        change.identity.transaction = in.text();
        auto& approval = change.identity.approval;
        approval.device = in.text();
        approval.profileDigest = in.text();
        approval.packageDigest = in.text();
        approval.layout = in.text();
        approval.approvalId = in.text();
        approval.board = {in.text(), in.text(), in.text(), in.text()};
        approval.stage = Stage(in.number(Number(Stage::Rollback)));
        approval.mode = ReleaseMode(in.number(Number(ReleaseMode::Controlled)));
        approval.role = Role(in.number(Number(Role::Scada)));
        approval.source = {in.text(), in.number()};
        approval.target = {in.text(), in.number()};
        approval.generation = in.number();
        approval.trusted = in.number(1);
        approval.independent = in.number(1);
        approval.originalLegacyPackage = in.number(1);
        approval.originalTransaction = in.text();
        approval.originalApproval = in.text();
        approval.backupDigest = in.text();
        approval.monotonicFloor = in.number();
        require(controlled == (approval.mode == ReleaseMode::Controlled));
        if (controlled) approval.controlledNode = in.text();
        in.done();
        require(valid(change.identity) && records.emplace(change.identity.key(), change).second);
    }
    return records;
}

std::string encode(const ReleaseEvent& event, WallClock::time_point time = {}) {
    for (const auto* field : {&event.approvalId, &event.maskedTarget, &event.digest, &event.transaction})
        require(field->size() <= maxField);
    require(event.step >= ReleaseStep::Preflight && event.step <= ReleaseStep::Retry &&
            event.stage >= Stage::Unknown && event.stage <= Stage::Rollback &&
            (event.step == ReleaseStep::FirstChange) == event.firstChange.has_value() &&
            (!event.rejection || Number(*event.rejection) <= Number(ErrorCode::AppliedAuditPending)) &&
            (!event.firstChange || (event.firstChange->eventId && !event.rejection &&
             event.stage != Stage::Unknown && event.generation && !event.approvalId.empty() &&
             !event.maskedTarget.empty() && !event.digest.empty() && !event.transaction.empty())));
    Writer out{"A1"};
    out.stamp(event.firstChange.value_or(FirstChangeStamp{0, time}));
    out.put(Number(event.step));
    out.put(Number(event.stage));
    out.put(event.generation);
    out.put(event.approvalId);
    out.put(event.maskedTarget);
    out.put(event.digest);
    out.put(event.transaction);
    out.put(event.rejection ? Number(*event.rejection) + 1 : 0);
    return out.finish();
}

std::vector<ReleaseEvent> decodeJournal(const std::string& bytes) {
    std::vector<ReleaseEvent> events;
    std::set<Number> seen;
    for (size_t cursor = 0; cursor < bytes.size();) {
        Reader in(bytes, cursor, "A1");
        ReleaseEvent event;
        const auto stamp = in.stamp();
        event.step = ReleaseStep(in.number(Number(ReleaseStep::Retry)));
        event.stage = Stage(in.number(Number(Stage::Rollback)));
        event.generation = in.number();
        event.approvalId = in.text();
        event.maskedTarget = in.text();
        event.digest = in.text();
        event.transaction = in.text();
        const auto rejection = in.number(Number(ErrorCode::AppliedAuditPending) + 1);
        if (rejection) event.rejection = ErrorCode(rejection - 1);
        in.done();
        require(event.step != ReleaseStep::Unknown && (event.step == ReleaseStep::FirstChange) == bool(stamp.eventId));
        if (stamp.eventId) {
            require(!rejection && event.stage != Stage::Unknown && event.generation && !event.approvalId.empty() &&
                    !event.maskedTarget.empty() && !event.digest.empty() && !event.transaction.empty() &&
                    seen.insert(stamp.eventId).second);
            event.firstChange = stamp;
        }
        events.push_back(std::move(event));
    }
    return events;
}

std::string firstLine(const CommittedChange& change) {
    const auto& approval = change.identity.approval;
    const auto& device = approval.device;
    auto masked = device.size() > 4 ? "***" + device.substr(device.size() - 2) : "***";
    return encode({ReleaseStep::FirstChange, approval.stage, approval.generation, approval.approvalId,
                   masked, approval.packageDigest, change.identity.transaction, {}, change.first});
}

// 独立边界文件只在数据同步后替换。两次同步之间若中断，重新打开必须停写核账。
struct Snapshot {
    std::string history, journal;
    History records;
    std::vector<ReleaseEvent> events;
    std::map<Number, std::string> pending;
    size_t reserved = 0;

    std::string boundary() const {
        Writer out{"B1"};
        out.put(records.size());
        out.put(sha256Hex(history));
        out.put(events.size());
        out.put(journal.size());
        out.put(sha256Hex(journal));
        return out.finish();
    }

    void check(int directory, const LinuxLedger& ledger) {
        history = loadHistory(directory);
        records = decodeHistory(history);
        events = decodeJournal(journal);
        require(load(directory, boundaryName) == boundary());
        for (const auto& entry : records) {
            const auto& change = entry.second;
            pending.emplace(change.first.eventId, firstLine(change));
        }
        for (const auto& event : events) {
            if (!event.firstChange) continue;
            auto it = pending.find(event.firstChange->eventId);
            require(it != pending.end() && it->second == encode(event));
            pending.erase(it);
        }
        require(ledger.journalLimit <= maxBytes && journal.size() <= ledger.journalLimit);
        for (const auto& item : pending) {
            require(item.second.size() <= ledger.journalLimit - journal.size() - reserved);
            reserved += item.second.size();
        }
    }

    void read(int directory, const LinuxLedger& ledger) {
        journal = load(directory, journalName);
        check(directory, ledger);
    }
};

WallClock::time_point now(const LinuxLedger& ledger) {
    const auto time = ledger.verifiedTime ? ledger.verifiedTime() : std::nullopt;
    require(time && *time > WallClock::time_point{});
    return *time;
}
}

Result<void> LinuxLedger::initialize() const try {
    auto root = lockedDirectory(*this, LOCK_EX);
    for (const auto* name : {boundaryName, historyName, journalName, "ledger.v1.next"}) {
        struct stat info{};
        require(fstatat(root.number, name, &info, AT_SYMLINK_NOFOLLOW) < 0 && errno == ENOENT);
    }
    require(journalLimit && journalLimit <= maxBytes);
    replace(root.number, boundaryName, Snapshot{}.boundary());
    return {};
} catch (const std::runtime_error& error) {
    return Error{ErrorCode::ReadbackFailed, "initialize", error.what()};
}

Result<void> LinuxLedger::repairPartialTail(const std::string& approvalId) const try {
    require(component(approvalId));
    auto root = lockedDirectory(*this, LOCK_EX);
    File original(openat(root.number, journalName, O_RDONLY | fileFlags));
    std::string bytes;
    require(original && original.regular() && trusted(original.number) && readAll(original.number, bytes, maxBytes));
    require(bytes.empty() || bytes.back() != '\n');
    Snapshot saved;
    saved.journal = bytes.substr(0, bytes.rfind('\n') + 1);
    saved.check(root.number, *this);
    // 留下原始残片、原摘要和审批号。无足够空间保全证据时不改原文件。
    const auto backup = "repair-" + sha256Hex(approvalId);
    Writer record{"R1"};
    record.put(approvalId);
    record.put(sha256Hex(bytes));
    record.stamp({0, now(*this)});
    const auto body = record.finish() + bytes.substr(saved.journal.size());
    require(body.size() <= maxBytes);
    // 先核完授时和证据。独占创建后的写入若中断，保全现场，禁止同号覆盖。
    File evidence(openat(root.number, backup.c_str(), O_WRONLY | O_CREAT | O_EXCL | fileFlags, 0600));
    writeSync(evidence, body);
    require(fsync(root.number) == 0);
    if (!saved.journal.empty()) replace(root.number, journalName, saved.journal);
    else require(unlinkat(root.number, journalName, 0) == 0 && fsync(root.number) == 0);
    return {};
} catch (const std::runtime_error& error) {
    return Error{ErrorCode::RestrictedRecovery, "repair", error.what()};
}

Result<CommitReceipt> LinuxReleaseStore::commitOnce(const ChangeIdentity& identity) try {
    if (!valid(identity)) return Error{ErrorCode::Untrusted, "history", "缺少已批准的提交凭据"};
    auto directory = lockedDirectory(ledger_, LOCK_EX);
    Snapshot saved;
    saved.read(directory.number, ledger_);
    const auto found = saved.records.find(identity.key());
    if (found != saved.records.end()) {
        require(fsync(directory.number) == 0);
        const auto outcome = found->second.identity.approval == identity.approval ?
            CommitOutcome::AlreadyApplied : CommitOutcome::Conflict;
        return CommitReceipt{outcome, found->second.first};
    }
    const CommittedChange change{identity, {saved.records.size() + 1, now(ledger_)}};
    const auto row = encode(change);
    if (row.size() + 65 > maxBytes - saved.history.size() ||
        firstLine(change).size() > ledger_.journalLimit - saved.journal.size() - saved.reserved)
        return Error{ErrorCode::InsufficientSpace, "history", "提交账或首次审计预留空间不足"};
    saved.history += row;
    saved.records.emplace(identity.key(), change);
    const auto boundary = saved.boundary();
    saved.history += sha256Hex(saved.history) + '\n';
    replace(directory.number, historyName, saved.history);
    replace(directory.number, boundaryName, boundary);
    return CommitReceipt{CommitOutcome::AppliedFirst, change.first};
} catch (const std::runtime_error& error) {
    return Error{ErrorCode::ReadbackFailed, "history", error.what()};
}

Result<CommittedChange> LinuxReleaseStore::lookup(const ChangeKey& key) const try {
    auto directory = lockedDirectory(ledger_, LOCK_SH);
    Snapshot saved;
    saved.read(directory.number, ledger_);
    auto found = saved.records.find(key);
    if (found == saved.records.end()) return Error{ErrorCode::Unrecognized, "history", "没有对应提交"};
    return found->second;
} catch (const std::runtime_error& error) {
    return Error{ErrorCode::ReadbackFailed, "history", error.what()};
}

LinuxAuditJournal::LinuxAuditJournal(LinuxLedger ledger) : ledger_(std::move(ledger)) {
    events();
}

std::vector<ReleaseEvent> LinuxAuditJournal::events() const {
    auto directory = lockedDirectory(ledger_, LOCK_SH);
    Snapshot saved;
    saved.read(directory.number, ledger_);
    return std::move(saved.events);
}

void LinuxAuditJournal::append(const ReleaseEvent& event) {
    auto directory = lockedDirectory(ledger_, LOCK_EX);
    Snapshot saved;
    saved.read(directory.number, ledger_);
    const auto line = encode(event, event.firstChange ? WallClock::time_point{} : now(ledger_));
    if (event.firstChange) {
        const auto id = event.firstChange->eventId;
        if (!saved.pending.count(id)) {
            for (const auto& old : saved.events) {
                if (old.firstChange && old.firstChange->eventId == id) {
                    require(encode(old) == line && fsync(directory.number) == 0);
                    return;
                }
            }
            throw std::runtime_error("首次事件缺少对应的原始提交");
        }
        require(saved.pending.at(id) == line);
    } else require(line.size() <= ledger_.journalLimit - saved.journal.size() - saved.reserved);
    saved.journal += line;
    saved.events.push_back(event);
    const auto boundary = saved.boundary();
    File file(openat(directory.number, journalName, O_CREAT | O_APPEND | O_WRONLY | fileFlags, 0600));
    writeSync(file, line);
    require(fsync(directory.number) == 0);
    replace(directory.number, boundaryName, boundary);
}

}
