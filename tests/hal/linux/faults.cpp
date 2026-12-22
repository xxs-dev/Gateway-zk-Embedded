#include "common.hpp"
#include <atomic>
#include <poll.h>
#include <cstdarg>
#include <termios.h>
#include <cstring>
#include <deque>
#include <fcntl.h>
#include <linux/rtnetlink.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/inotify.h>
#include <sys/wait.h>

// 只在测试可执行程序的指定调用点模拟系统错误，不替换生产库实现。
namespace hal_test {
std::function<void()> beforeAttributeOpen, changeDirectory;
std::string watchedDirectory, watchedEntry;
int entryStep = 0, entryFailure = 0;
int directoryFailure = 0;
int watchFailure = 0, watchDescriptor = -1, queueFailure = 0;
int initFailure = 0, socketFailure = 0, bindFailure = 0;
int routeDescriptor = -1;
std::deque<int> directoryReads, routeReads;
int failMountRead = 0, forkCalls = 0, killCalls = 0;
bool failLockDirectoryOpen = false, failEepromRead = false;
bool collectChild = false, collectOnFailure = false;
bool failSync = false, failOutput = false, failMountContents = false;
}

extern "C" int __real_fsync(int);
extern "C" int __wrap_fsync(int descriptor) {
    struct stat info{};
    if (hal_test::failSync && !fstat(descriptor, &info) && S_ISDIR(info.st_mode)) {
        hal_test::failSync = false;
        errno = EIO;
        return -1;
    }
    return __real_fsync(descriptor);
}

// 只对指定路径分量的第几次打开注错，不影响夹具创建和其余设备。
extern "C" int __real_openat(int, const char*, int, ...);
extern "C" int __wrap_openat(int parent, const char* path, int flags, ...) {
    if (hal_test::entryStep && hal_test::watchedEntry == path && !--hal_test::entryStep) {
        errno = std::exchange(hal_test::entryFailure, 0);
        return -1;
    }
    if (!(flags & O_CREAT) && (flags & O_TMPFILE) != O_TMPFILE) return __real_openat(parent, path, flags);
    va_list arguments;
    va_start(arguments, flags);
    auto mode = va_arg(arguments, mode_t);
    va_end(arguments);
    return __real_openat(parent, path, flags, mode);
}

extern "C" int __real_open(const char*, int, ...);
extern "C" int __wrap_open(const char* path, int flags, ...) {
    if ((flags & O_DIRECTORY) && hal_test::watchedDirectory == path) {
        if (auto change = std::exchange(hal_test::changeDirectory, {})) change();
        if (hal_test::directoryFailure) {
            errno = std::exchange(hal_test::directoryFailure, 0);
            return -1;
        }
    }
    if ((flags & O_DIRECTORY) && !std::strcmp(path, "/") && std::exchange(hal_test::failLockDirectoryOpen, false)) {
        errno = EMFILE;
        return -1;
    }
    if (hal_test::beforeAttributeOpen && std::strncmp(path, "/proc/self/fd/", 14) == 0) {
        auto replaceParent = std::exchange(hal_test::beforeAttributeOpen, {});
        replaceParent();
    }
    if (hal_test::failMountRead && std::strncmp(path, "/proc/self/fdinfo/", 18) == 0 &&
        !--hal_test::failMountRead) {
        errno = EMFILE;
        return -1;
    }
    if (!(flags & O_CREAT)) return __real_open(path, flags);
    va_list arguments;
    va_start(arguments, flags);
    auto mode = va_arg(arguments, int);
    va_end(arguments);
    return __real_open(path, flags, mode);
}

extern "C" int __real_inotify_init1(int);
extern "C" int __wrap_inotify_init1(int flags) {
    using namespace hal_test;
    if (initFailure) {
        errno = std::exchange(initFailure, 0);
        return -1;
    }
    const auto descriptor = __real_inotify_init1(flags);
    if (!directoryReads.empty()) watchDescriptor = descriptor;
    return descriptor;
}

extern "C" int __real_socket(int, int, int);
extern "C" int __wrap_socket(int family, int type, int protocol) {
    using namespace hal_test;
    if (family != AF_NETLINK || protocol != NETLINK_ROUTE ||
        (!socketFailure && !bindFailure && routeReads.empty()))
        return __real_socket(family, type, protocol);
    if (socketFailure) {
        errno = std::exchange(socketFailure, 0);
        return -1;
    }
    routeDescriptor = __real_socket(family, type, protocol);
    return routeDescriptor;
}

extern "C" int __real_bind(int, const sockaddr*, socklen_t);
extern "C" int __wrap_bind(int descriptor, const sockaddr* address, socklen_t size) {
    using namespace hal_test;
    if (descriptor == routeDescriptor && bindFailure) {
        routeDescriptor = -1;
        errno = std::exchange(bindFailure, 0);
        return -1;
    }
    return __real_bind(descriptor, address, size);
}

// 正数为系统错误号，负数为通知类型。每次只取一项，测试能发现把异常读掉后又继续读的情况。
static ssize_t nextNotification(std::deque<int>& results, void* bytes, size_t count, bool route) {
    const int next = results.front();
    results.pop_front();
    if (next > 0) {
        errno = next;
        return -1;
    }
    if (!next) return 0;
    if (route) {
        nlmsghdr message{};
        message.nlmsg_type = -next;
        message.nlmsg_len = sizeof message;
        if (count < sizeof message) return 0;
        std::memcpy(bytes, &message, sizeof message);
        return sizeof message;
    }
    inotify_event event{};
    event.mask = -next;
    if (count < sizeof event) return 0;
    std::memcpy(bytes, &event, sizeof event);
    return sizeof event;
}

extern "C" ssize_t __real_recv(int, void*, size_t, int);
extern "C" ssize_t __wrap_recv(int descriptor, void* bytes, size_t count, int flags) {
    if (descriptor == hal_test::routeDescriptor && !hal_test::routeReads.empty())
        return nextNotification(hal_test::routeReads, bytes, count, true);
    return __real_recv(descriptor, bytes, count, flags);
}

extern "C" int __real_inotify_add_watch(int, const char*, uint32_t);
extern "C" int __wrap_inotify_add_watch(int descriptor, const char* path, uint32_t mask) {
    if (hal_test::watchFailure) {
        errno = std::exchange(hal_test::watchFailure, 0);
        return -1;
    }
    if (hal_test::queueFailure) hal_test::watchDescriptor = descriptor;
    return __real_inotify_add_watch(descriptor, path, mask);
}

extern "C" ssize_t __real_read(int, void*, size_t);
extern "C" ssize_t __wrap_read(int descriptor, void* bytes, size_t count) {
    if (descriptor == hal_test::watchDescriptor && !hal_test::directoryReads.empty())
        return nextNotification(hal_test::directoryReads, bytes, count, false);
    if (descriptor == hal_test::watchDescriptor && hal_test::queueFailure) {
        hal_test::watchDescriptor = -1;
        const auto failure = std::exchange(hal_test::queueFailure, 0);
        if (failure > 0) {
            errno = failure;
            return -1;
        }
        inotify_event event{};
        event.mask = -failure;
        if (count >= sizeof event) {
            std::memcpy(bytes, &event, sizeof event);
            return sizeof event;
        }
    }
    // 芯片身份按字节读取，只让模拟芯片的第一次读取失败。
    if (count == 1 && hal_test::failEepromRead) {
        struct stat info{};
        if (!fstat(descriptor, &info) && S_ISREG(info.st_mode) && info.st_size == 32768) {
            hal_test::failEepromRead = false;
            errno = EIO;
            return -1;
        }
    }
    if (std::exchange(hal_test::failMountContents, false)) {
        errno = EIO;
        return -1;
    }
    auto result = __real_read(descriptor, bytes, count);
    if (hal_test::failOutput && result > 16) {
        hal_test::failOutput = false;
        if (hal_test::collectOnFailure) hal_test::collectChild = true;
        hal_test::failNextAllocation();
    }
    return result;
}

extern "C" pid_t __real_fork();
extern "C" pid_t __wrap_fork() {
    ++hal_test::forkCalls;
    return __real_fork();
}

extern "C" int __real_kill(pid_t, int);
extern "C" int __wrap_kill(pid_t pid, int signal) {
    ++hal_test::killCalls;
    return __real_kill(pid, signal);
}

extern "C" pid_t __real_waitpid(pid_t, int*, int);
extern "C" pid_t __wrap_waitpid(pid_t pid, int* status, int options) {
    if (hal_test::collectOnFailure && hal_test::failOutput && options == WNOHANG) return 0;
    // 模拟宿主抢先收走已经退出的辅助进程。
    if (hal_test::collectChild && pid > 0 && __real_waitpid(pid, nullptr, 0) == pid)
        hal_test::collectChild = false;
    return __real_waitpid(pid, status, options);
}

namespace hal_test {
int failClose = -1, shortWrite = -1, lateDrain = -1, alternateDiscipline = -1;
std::function<void()> afterShortWrite;
}

extern "C" int __real_close(int);
extern "C" int __wrap_close(int descriptor) {
    int result = __real_close(descriptor);
    if (descriptor >= 0 && descriptor == hal_test::failClose) {
        hal_test::failClose = -1;
        errno = EIO;
        return -1;
    }
    return result;
}

extern "C" ssize_t __real_write(int, const void*, size_t);
extern "C" ssize_t __wrap_write(int descriptor, const void* data, size_t size) {
    if (descriptor < 0 || descriptor != hal_test::shortWrite || size < 2)
        return __real_write(descriptor, data, size);
    hal_test::shortWrite = -1;
    auto result = __real_write(descriptor, data, 1);
    auto callback = std::exchange(hal_test::afterShortWrite, {});
    callback();
    return result;
}

extern "C" int __real_tcdrain(int);
extern "C" int __wrap_tcdrain(int descriptor) {
    if (descriptor == hal_test::lateDrain) usleep(70000);
    return __real_tcdrain(descriptor);
}

extern "C" int __real_tcgetattr(int, termios*);
extern "C" int __wrap_tcgetattr(int descriptor, termios* attributes) {
    auto result = __real_tcgetattr(descriptor, attributes);
    if (!result && descriptor == hal_test::alternateDiscipline) attributes->c_line = 1;
    return result;
}

namespace hal_test {
std::function<void()> beforeValueLock;
int levelWrites = 0;
std::atomic<bool> enteredPoll{false};
}

extern "C" int __real_poll(pollfd*, nfds_t, int);
extern "C" int __wrap_poll(pollfd* items, nfds_t count, int timeout) {
    if (count == 2 && items[0].events == POLLIN && items[1].fd >= 0)
        hal_test::enteredPoll.store(true);
    return __real_poll(items, count, timeout);
}

extern "C" int __real_flock(int, int);
extern "C" int __wrap_flock(int descriptor, int operation) {
    if (hal_test::beforeValueLock) {
        auto callback = std::exchange(hal_test::beforeValueLock, {});
        callback();
    }
    return __real_flock(descriptor, operation);
}

extern "C" ssize_t __real_pwrite(int, const void*, size_t, off_t);
extern "C" ssize_t __wrap_pwrite(int descriptor, const void* bytes, size_t size, off_t offset) {
    if (size == 1 && !offset) ++hal_test::levelWrites;
    return __real_pwrite(descriptor, bytes, size, offset);
}
