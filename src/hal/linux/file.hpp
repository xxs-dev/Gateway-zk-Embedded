#pragma once

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#include <cerrno>
#include <string>
#include <utility>

namespace edge_gateway::hal::linux_detail {

struct File {
    int number;
    explicit File(int descriptor = -1) : number(descriptor) {}
    ~File() { if (number >= 0) ::close(number); }
    File(File&& other) noexcept : number(std::exchange(other.number, -1)) {}
    File& operator=(File&& other) noexcept {
        if (this != &other) {
            if (number >= 0) ::close(number);
            number = std::exchange(other.number, -1);
        }
        return *this;
    }
    File(const File&) = delete;
    explicit operator bool() const { return number >= 0; }
    bool regular() const {
        struct stat info{};
        return fstat(number, &info) == 0 && S_ISREG(info.st_mode) && info.st_nlink == 1;
    }
};

constexpr int directoryFlags = O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC;
constexpr int fileFlags = O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK;

inline bool readAll(int number, std::string& bytes, size_t limit) {
    char buffer[4096];
    for (;;) {
        const auto count = read(number, buffer, sizeof buffer);
        if (count == -1 && errno == EINTR) continue;
        if (count < 0) return false;
        if (bytes.size() + count > limit) {
            errno = EFBIG;
            return false;
        }
        if (!count) return true;
        bytes.append(buffer, count);
    }
}

inline bool component(const std::string& name) {
    return !name.empty() && name.size() <= 255 && name.front() != '.' &&
           name.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_-.@") ==
               std::string::npos;
}

inline bool safePath(const std::string& path) {
    if (path.empty() || path.front() != '/' || path.back() == '/' ||
        path.find('\0') != std::string::npos) return false;
    for (size_t start = 1; start < path.size();) {
        const auto end = path.find('/', start);
        const auto part = path.substr(start, end - start);
        if (part.empty() || part == "." || part == "..") return false;
        if (end == std::string::npos) break;
        start = end + 1;
    }
    return true;
}

inline bool trusted(int descriptor, uid_t owner = geteuid(), int* failure = nullptr, bool sticky = false,
                    bool* rejected = nullptr) {
    struct stat info{};
    if (fstat(descriptor, &info)) {
        if (failure) *failure = errno;
        return false;
    }
    if (sticky && info.st_uid == 0 && (info.st_mode & S_ISVTX)) return true;
    if ((info.st_uid == 0 || info.st_uid == owner) && !(info.st_mode & (S_IWGRP | S_IWOTH))) return true;
    // 只有核实了属主或写权限不符，才能把拒绝和系统调用失败区分开。
    if (rejected) *rejected = true;
    if (failure) *failure = EACCES;
    return false;
}

inline bool sameFile(int a, int b, int* failure = nullptr) {
    struct stat first{}, other{};
    if (fstat(a, &first) || fstat(b, &other)) {
        if (failure) *failure = errno;
        return false;
    }
    if (first.st_dev == other.st_dev && first.st_ino == other.st_ino) return true;
    if (failure) *failure = ESTALE;
    return false;
}

// 从根目录逐段打开，固定已经核验的父目录。只有测试入口可跨越带粘滞位的系统临时目录。
inline File directoryAt(const std::string& path, bool fixture = false, uid_t owner = geteuid(),
                        int* failure = nullptr, bool* rejected = nullptr) {
    if (rejected) *rejected = false;
    auto failed = [&](int error) {
        if (failure) *failure = error;
        return File();
    };
    if (!safePath(path)) return failed(EINVAL);
    File current(open("/", directoryFlags));
    if (!current) return failed(errno);
    if (!trusted(current.number, owner, failure, false, rejected)) return File();
    for (size_t start = 1; start < path.size();) {
        const auto end = path.find('/', start);
        auto part = path.substr(start, end - start);
        // 先保存打开错误，关闭上层目录时可能改写 errno。
        File next(openat(current.number, part.c_str(), directoryFlags));
        if (!next) return failed(errno);
        const bool sticky = fixture && end != std::string::npos &&
                            (path.substr(0, end) == "/tmp" || path.substr(0, end) == "/var/tmp");
        if (!trusted(next.number, owner, failure, sticky, rejected)) return File();
        current = std::move(next);
        if (end == std::string::npos) break;
        start = end + 1;
    }
    return current;
}

}
