#include "common.hpp"
#include <cstdarg>
#include <cstring>
#include <fcntl.h>
#include <sys/stat.h>
#include <sys/wait.h>

// 只在测试可执行程序的指定调用点模拟系统错误，不替换生产库实现。
namespace hal_test {
std::function<void()> beforeAttributeOpen;
int failMountRead = 0, forkCalls = 0, killCalls = 0;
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

extern "C" int __real_open(const char*, int, ...);
extern "C" int __wrap_open(const char* path, int flags, ...) {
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

extern "C" ssize_t __real_read(int, void*, size_t);
extern "C" ssize_t __wrap_read(int descriptor, void* bytes, size_t count) {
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
