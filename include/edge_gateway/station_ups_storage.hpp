#pragma once
#include <functional>
#include <string>
namespace edge_gateway {
// Paths are walked component-by-component. A successful open pins the verified directory inode.
class StationDirectory {
  public:
    explicit StationDirectory(const std::string &absolute, bool privateFixture = false);
    ~StationDirectory();
    StationDirectory(const StationDirectory &) = delete;
    int fd() const { return fd_; }
    std::string read(const std::string &name) const;
    int lock(const char *name, bool nonblocking) const; // caller owns returned exclusive fd
  private:
    int fd_ = -1;
    bool fixture_ = false;
};
bool validUpsBoot(const std::string &);
bool validUpsLatch(const std::string &);
enum class LatchState { Absent, Valid, Invalid, Unavailable };
struct UpsMarker {
    LatchState state;
    std::string bytes;
};
class UpsLatchStore {
  public:
    explicit UpsLatchStore(const std::string &path, std::function<bool(int)> syncDir = {});
    UpsMarker inspect() const;
    bool confirmUnlatched(const std::function<bool()> &validate) const;
    bool publish(const std::string &) const;
    bool clear(const std::string &expected, const std::function<bool()> &validate,
               bool *ioFailure = nullptr) const;

  private:
    StationDirectory directory_;
    std::string name_;
    std::function<bool(int)> sync_;
};
} // namespace edge_gateway
