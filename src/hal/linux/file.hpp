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
        if (count < 0 || bytes.size() + count > limit) return false;
        if (!count) return true;
        bytes.append(buffer, count);
    }
}

inline bool component(const std::string& name) {
    return !name.empty() && name.size() <= 255 && name.front() != '.' &&
           name.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_-.@") ==
               std::string::npos;
}

}
