#include "edge_gateway/hal/linux/persistence.hpp"
#include "file.hpp"
#include "../../ota_query_sha256.hpp"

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
constexpr auto historyName = "changes.v1";
constexpr auto journalName = "audit.v1";

void require(bool ok) {
    if (!ok) throw std::runtime_error("发布记录损坏、冲突或读写未确认");
}

// 锁住稳定的目录节点，避免 rename 更换文件后其他进程锁到不同的文件。
File lockedDirectory(const std::string& root, int operation) {
    require(root.find('\0') == std::string::npos);
    File directory(open(root.c_str(), directoryFlags));
    require(directory && flock(directory.number, operation) == 0);
    return directory;
}

std::string load(int directory, const char* name) {
    File file(openat(directory, name, O_RDONLY | fileFlags));
    if (!file && errno == ENOENT) return {};
    std::string bytes;
    require(file && file.regular() && readAll(file.number, bytes, maxBytes));
    require(!bytes.empty() && bytes.back() == '\n');
    return bytes;
}

void writeSync(const File& file, const std::string& bytes) {
    require(file && file.regular() && bytes.size() <= maxBytes);
    size_t offset = 0;
    while (offset < bytes.size()) {
        const auto count = write(file.number, bytes.data() + offset, bytes.size() - offset);
        if (count < 0 && errno == EINTR) continue;
        require(count > 0);
        offset += count;
    }
    require(fsync(file.number) == 0);
}

void replaceHistory(int directory, const std::string& bytes) {
    constexpr auto temporary = "changes.v1.next";
    // 持有目录独占锁时才清理上次进程异常退出留下的临时文件。
    require(unlinkat(directory, temporary, 0) == 0 || errno == ENOENT);
    File file(openat(directory, temporary, O_CREAT | O_EXCL | O_WRONLY | fileFlags, 0600));
    struct Cleanup {
        int directory;
        const char* name;
        ~Cleanup() { if (name) unlinkat(directory, name, 0); }
    } cleanup{directory, temporary};
    writeSync(file, bytes);
    require(renameat(directory, temporary, directory, historyName) == 0);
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
    std::string finish() const { return line + '\t' + ota_query_detail::sha256Hex(line) + '\n'; }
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
                ota_query_detail::sha256Hex(bytes.substr(cursor, end_ - cursor)));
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
        require(field.size() % 2 == 0);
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
    return !identity.transaction.empty() && approval.trusted && !approval.device.empty() &&
           !approval.approvalId.empty() && !approval.packageDigest.empty() && approval.generation &&
           approval.stage >= Stage::FirstInstall && approval.stage <= Stage::Rollback &&
           approval.mode >= ReleaseMode::Unknown && approval.mode <= ReleaseMode::Controlled &&
           approval.role >= Role::Unknown && approval.role <= Role::Scada;
}

std::string encode(const CommittedChange& change) {
    const auto& approval = change.identity.approval;
    Writer out{"C1"};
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
    return out.finish();
}

// 整份快照另加摘要，截断在完整行边界时也不能重复分配已用过的事件编号。
std::string loadHistory(int directory) {
    auto bytes = load(directory, historyName);
    if (bytes.empty()) return {};
    require(bytes.size() > 65);
    const auto digest = bytes.substr(bytes.size() - 65, 64);
    bytes.resize(bytes.size() - 65);
    require(bytes.back() == '\n' && digest == ota_query_detail::sha256Hex(bytes));
    return bytes;
}

History decodeHistory(const std::string& bytes) {
    History records;
    for (size_t cursor = 0; cursor < bytes.size();) {
        Reader in(bytes, cursor, "C1");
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
        in.done();
        require(valid(change.identity) && records.emplace(change.identity.key(), change).second);
    }
    return records;
}

std::string encode(const ReleaseEvent& event) {
    require(event.step >= ReleaseStep::Preflight && event.step <= ReleaseStep::Retry &&
            event.stage >= Stage::Unknown && event.stage <= Stage::Rollback &&
            (event.step == ReleaseStep::FirstChange) == event.firstChange.has_value() &&
            (!event.rejection || Number(*event.rejection) <= Number(ErrorCode::AppliedAuditPending)) &&
            (!event.firstChange || (event.firstChange->eventId && !event.rejection &&
             event.stage != Stage::Unknown && event.generation && !event.approvalId.empty() &&
             !event.maskedTarget.empty() && !event.digest.empty() && !event.transaction.empty())));
    Writer out{"A1"};
    out.stamp(event.firstChange.value_or(FirstChangeStamp{0, WallClock::now()}));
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
}

Result<CommitReceipt> LinuxReleaseStore::commitOnce(const ChangeIdentity& identity) try {
    if (!valid(identity)) return Error{ErrorCode::Untrusted, "history", "缺少已批准的提交凭据"};
    auto directory = lockedDirectory(root_, LOCK_EX);
    auto bytes = loadHistory(directory.number);
    const auto records = decodeHistory(bytes);
    const auto saved = records.find(identity.key());
    if (saved != records.end()) {
        require(fsync(directory.number) == 0);
        const auto outcome = saved->second.identity.approval == identity.approval ?
            CommitOutcome::AlreadyApplied : CommitOutcome::Conflict;
        return CommitReceipt{outcome, saved->second.first};
    }
    const FirstChangeStamp first{records.size() + 1, WallClock::now()};
    bytes += encode(CommittedChange{identity, first});
    bytes += ota_query_detail::sha256Hex(bytes) + '\n';
    replaceHistory(directory.number, bytes);
    return CommitReceipt{CommitOutcome::AppliedFirst, first};
} catch (const std::runtime_error& error) {
    return Error{ErrorCode::ReadbackFailed, "history", error.what()};
}

Result<CommittedChange> LinuxReleaseStore::lookup(const ChangeKey& key) const try {
    auto directory = lockedDirectory(root_, LOCK_SH);
    auto records = decodeHistory(loadHistory(directory.number));
    auto found = records.find(key);
    if (found == records.end()) return Error{ErrorCode::Unrecognized, "history", "没有对应提交"};
    return found->second;
} catch (const std::runtime_error& error) {
    return Error{ErrorCode::ReadbackFailed, "history", error.what()};
}

LinuxAuditJournal::LinuxAuditJournal(std::string directory) : root_(std::move(directory)) {
    events();
}

std::vector<ReleaseEvent> LinuxAuditJournal::events() const {
    auto directory = lockedDirectory(root_, LOCK_SH);
    return decodeJournal(load(directory.number, journalName));
}

void LinuxAuditJournal::append(const ReleaseEvent& event) {
    auto directory = lockedDirectory(root_, LOCK_EX);
    const auto bytes = load(directory.number, journalName);
    const auto line = encode(event);
    bool duplicate = false;
    for (const auto& old : decodeJournal(bytes)) {
        if (old.firstChange && event.firstChange && old.firstChange->eventId == event.firstChange->eventId) {
            require(encode(old) == line);
            duplicate = true;
        }
    }
    require(duplicate || bytes.size() + line.size() <= maxBytes);
    File file(openat(directory.number, journalName, O_CREAT | O_APPEND | O_WRONLY | fileFlags, 0600));
    // 即使上一次在写完后、同步前退出，重试也必须确认磁盘已同步。
    writeSync(file, duplicate ? std::string{} : line);
    require(fsync(directory.number) == 0);
}

}
