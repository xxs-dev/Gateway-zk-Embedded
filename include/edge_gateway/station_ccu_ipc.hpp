#pragma once
#include "edge_gateway/station_ccu_ledger.hpp"
#include <csignal>
#include <functional>

namespace edge_gateway {
// The operator must place this directory outside the ledger's rollback domain.
class FileMonotonicAnchor final : public IMonotonicAnchor {
  public:
    explicit FileMonotonicAnchor(const std::string &directory);
    ~FileMonotonicAnchor() override;
    std::optional<CcuWatermark> read() override;
    bool advance(const std::optional<CcuWatermark> &previous, const CcuWatermark &next) override;

  private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

struct CcuIpcReply {
    bool ok = false;
    std::string error, payload; // canonical JSON object on authenticated replies
};
class StationCcuIpcClient {
  public:
    StationCcuIpcClient(std::string socketPath, std::string peerId, std::string hmacKeyFile,
                        int timeoutMs = 2000);
    // One exchange, never automatically replay a possibly delivered command.
    CcuIpcReply call(const std::string &operation, const std::string &payload = "{}",
                     const std::function<bool()> &beforeSend = {},
                     std::int64_t deadlineMonoMs = INT64_MAX) const;

  private:
    std::string socket_, peer_, keyFile_;
    int timeoutMs_;
};

int runStationCcuGate(const std::string &configPath, bool validate, bool once,
                      const volatile std::sig_atomic_t &stopping);
} // namespace edge_gateway
