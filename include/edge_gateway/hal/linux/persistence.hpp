#pragma once

#include "edge_gateway/hal/release_gate.hpp"

namespace edge_gateway::hal {

// 每个受保护的持久目录对应一本提交账和一本日志。目录由部署方预先创建，不得跨目录混用编号。
class LinuxReleaseStore final : public ChangeHistory {
    std::string root_;
public:
    explicit LinuxReleaseStore(std::string directory) : root_(std::move(directory)) {}
    // 此处只提交去重记录。调用方必须在受信发布事务中处理实际业务变更。
    Result<CommitReceipt> commitOnce(const ChangeIdentity&);
    Result<CommittedChange> lookup(const ChangeKey&) const override;
};

class LinuxAuditJournal final : public ReleaseJournal {
    std::string root_;
public:
    // 与 ReleaseJournal 一致，损坏、冲突或未能确认落盘时抛出异常。
    explicit LinuxAuditJournal(std::string directory);
    void append(const ReleaseEvent&) override;
    std::vector<ReleaseEvent> events() const;
};

}
