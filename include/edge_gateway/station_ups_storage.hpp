#pragma once
#include <functional>
#include <cstdint>
#include <optional>
#include <string>
namespace edge_gateway {
// Paths are walked component-by-component. A successful open pins the verified directory inode.
class StationDirectory {
  public:
    explicit StationDirectory(const std::string &absolute, bool privateFixture = false, bool createLeaf = false);
    ~StationDirectory();
    StationDirectory(const StationDirectory &) = delete;
    int fd() const { return fd_; }
    std::string read(const std::string &name) const;
    int lock(const char *name, bool nonblocking, bool shared = false) const; // caller owns returned fd
  private:
    int fd_ = -1;
    bool fixture_ = false;
};
bool validUpsBoot(const std::string &);
bool validUpsLatch(const std::string &);
enum class LatchState { Absent, Valid, RuntimeOnly, Invalid, Unavailable };
struct UpsMarker {
    LatchState state;
    std::string bytes;
};
inline constexpr const char *stationUpsRunDirectory = "/run/gateway-station";
inline constexpr const char *stationUpsRuntimeLatch = "station-ups-shutdown.runtime.lock";
struct UpsProgress {
    std::string event;
    unsigned next = 0; // 0 unknown, 1 safe, 2 save, 3 stop, 4 OS, 5 completed, 6 cancelled
    std::optional<std::uint64_t> outage;
    bool uncertain = false, conflict = false;
};
class UpsLatchStore {
  public:
    UpsLatchStore(const std::string &path, const std::string &boot,
                  const std::string &runDirectory = stationUpsRunDirectory,
                  std::function<bool(int)> syncDir = {});
    ~UpsLatchStore();
    UpsMarker inspect() const;
    UpsProgress beginSession(const UpsMarker &) const;
    unsigned checkpoint(const std::string &event, unsigned next) const;
    unsigned rememberOutage(std::uint64_t since) const;
    unsigned fence(const std::string &event, const std::string &cancelled = {}) const;
    // A live lock, not the mere presence of a file, grants the short dual-media lease.
    bool permit(std::uint64_t now, std::uint64_t until, bool ready);
    void revoke();
    bool confirmUnlatched(const std::function<bool()> &validate) const;
    bool publish(const std::string &) const;
    bool clear(const std::string &expected, const std::function<bool()> &validate,
               bool *ioFailure = nullptr) const;

  private:
    unsigned record(const std::string &suffix, const std::string &bytes) const;
    void readPhases(UpsProgress &, const UpsMarker &) const;
    bool forgetProgress() const;
    void releasePermit();
    int permitFd_ = -1;
    std::uint64_t permitUntil_ = 0;
    bool ready_ = false;
    UpsMarker durable() const;
    LatchState runtime() const;
    bool fenceRuntime() const;
    UpsMarker inspectLocked() const;
    StationDirectory directory_, run_;
    std::string boot_;
    std::string name_;
    std::function<bool(int)> sync_;
};
} // namespace edge_gateway
