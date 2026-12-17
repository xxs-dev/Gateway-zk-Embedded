#pragma once

#include "edge_gateway/hal/release_gate.hpp"

namespace edge_gateway::hal {

// 由受信发布入口配置。授时见证失效时返回空值，禁止签发新的时间戳。
struct LinuxLedger {
    using Clock = std::function<std::optional<std::chrono::system_clock::time_point>()>;
    std::string directory;
    Clock verifiedTime;
    std::size_t journalLimit = 64 * 1024 * 1024;
    bool temporaryFixture = false;
    // 仅限首次部署时在全新目录显式初始化。日常打开或恢复不会重建边界。
    Result<void> initialize() const;
    // 只修复超过已确认边界的未完成尾行。保留原摘要、残片和操作凭据，完整行分歧需人工核账。
    Result<void> repairPartialTail(const std::string& approvalId) const;
};

// 每个受保护的持久目录对应一本提交账和一本日志。目录由部署方预先创建，不得跨目录混用编号。
class LinuxReleaseStore final : public ChangeHistory {
    LinuxLedger ledger_;
public:
    explicit LinuxReleaseStore(LinuxLedger ledger) : ledger_(std::move(ledger)) {}
    // 此处只提交去重记录。调用方必须在受信发布事务中处理实际业务变更。
    Result<CommitReceipt> commitOnce(const ChangeIdentity&);
    Result<CommittedChange> lookup(const ChangeKey&) const override;
};

class LinuxAuditJournal final : public ReleaseJournal {
    LinuxLedger ledger_;
public:
    // 与 ReleaseJournal 一致，损坏、冲突或未能确认落盘时抛出异常。
    explicit LinuxAuditJournal(LinuxLedger ledger);
    void append(const ReleaseEvent&) override;
    std::vector<ReleaseEvent> events() const;
};

}
