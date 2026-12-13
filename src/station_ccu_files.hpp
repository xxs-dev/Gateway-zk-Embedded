#pragma once
#include "station_ccu_codec.hpp"
#include <fcntl.h>
#include <linux/magic.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <sys/vfs.h>
#include <unistd.h>

namespace edge_gateway::ccu_detail {
struct Fd {
    Fd() = default;
    Fd(const Fd &) = delete;
    Fd &operator=(const Fd &) = delete;
    int n = -1;
    ~Fd() {
        if (n >= 0)
            ::close(n);
    }
    void reset(int v) {
        require(v >= 0);
        if (n >= 0)
            ::close(n);
        n = v;
    }
};
inline void openDirectory(Fd &dir, const std::string &path, bool privateLeaf) {
    require(path.size() > 1 && path.front() == '/' && path.back() != '/');
    dir.reset(::open("/", O_DIRECTORY | O_CLOEXEC | O_RDONLY));
    for (std::size_t i = 1; i < path.size();) {
        auto j = path.find('/', i);
        auto name = path.substr(i, j - i);
        require(!name.empty() && name != "." && name != ".." && name.find('\0') == name.npos);
        dir.reset(openat(dir.n, name.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW));
        struct stat st{};
        require(fstat(dir.n, &st) == 0 && (st.st_uid == 0 || st.st_uid == geteuid()));
        if (j == path.npos && privateLeaf) {
            require(st.st_uid == geteuid() && (st.st_mode & 077) == 0);
            break;
        }
        require(!(st.st_mode & 022) || ((st.st_mode & S_ISVTX) && st.st_uid == 0));
        if (j == path.npos)
            break;
        i = j + 1;
    }
}
inline void safeDirectory(Fd &dir, const std::string &path) {
    openDirectory(dir, path, true);
    struct statfs fs{};
    require(fstatfs(dir.n, &fs) == 0 && (fs.f_type == EXT4_SUPER_MAGIC || fs.f_type == XFS_SUPER_MAGIC ||
                                         fs.f_type == BTRFS_SUPER_MAGIC));
    require(flock(dir.n, LOCK_EX | LOCK_NB) == 0);
}
} // namespace edge_gateway::ccu_detail
