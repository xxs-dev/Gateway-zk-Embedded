#pragma once
#include <functional>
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
class UpsLatchStore {
  public:
    UpsLatchStore(const std::string &path, const std::string &boot,
                  const std::string &runDirectory = stationUpsRunDirectory,
                  std::function<bool(int)> syncDir = {});
    UpsMarker inspect() const;
    bool confirmUnlatched(const std::function<bool()> &validate) const;
    bool publish(const std::string &) const;
    bool clear(const std::string &expected, const std::function<bool()> &validate,
               bool *ioFailure = nullptr) const;

  private:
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
