#pragma once
#include "ota_records.hpp"
#include <poll.h>
#include <sys/inotify.h>
#include <sys/socket.h>
#include <sys/wait.h>

namespace edge_gateway::hal::bridge {

// 从第一次服务查询前开始监听。就绪撤销、systemd 启动代次变化或事件溢出均废弃本轮。
class LiveServices {
    File changes_{inotify_init1(IN_CLOEXEC | IN_NONBLOCK)};
    std::vector<File> processes_;
    std::vector<pollfd> observed_;
public:
    LiveServices() {
        constexpr unsigned events = IN_DELETE_SELF | IN_MOVE_SELF | IN_CREATE | IN_DELETE |
            IN_MODIFY | IN_MOVED_FROM | IN_MOVED_TO | IN_ATTRIB;
        require(changes_ && inotify_add_watch(changes_.number, records::witnesses, events) >= 0 &&
                inotify_add_watch(changes_.number, "/run/systemd/units", events) >= 0, "服务变更监听不可用");
        observed_.push_back({changes_.number, POLLIN, 0});
    }

    void bind(const std::map<ServiceId, std::string>& launches, Deadline deadline) {
        // 用系统解释器调用宿主内核，避免旧版用户态模拟器没有转发 pidfd_open。
        // 原生和交叉测试走同一条传递路径。必须收到全部可轮询句柄。
        std::string ids;
        for (const auto& entry : launches) {
            auto state = checked(LinuxSystemdProbe::until(deadline).query(entry.first));
            require(state.active == "active" && state.sub == "running" && state.invocation == entry.second &&
                    !state.mainPid.empty() && state.mainPid.size() <= 10 &&
                    state.mainPid.find_first_not_of("0123456789") == std::string::npos, "缺少活动主进程");
            ids += state.mainPid + ":" + entry.second + ",";
        }
        int pair[2];
        require(!socketpair(AF_UNIX, SOCK_DGRAM | SOCK_CLOEXEC, 0, pair), "无法建立进程见证通道");
        File receiver(pair[0]), sender(pair[1]);
        auto child = fork();
        require(child >= 0, "无法启动进程见证");
        if (!child) {
            if (dup2(sender.number, 1) < 0 || fcntl(1, F_SETFD, 0) < 0) _exit(126);
            execl("/usr/bin/python3", "python3", "-IB", "-c", R"(
import array, ctypes, os, socket, sys
handles = array.array('i')
for item in sys.argv[1].rstrip(',').split(','):
    pid, invocation = item.split(':')
    fd = ctypes.CDLL(None).syscall(434, int(pid), 0)
    if fd < 0 or ('INVOCATION_ID=' + invocation).encode() not in open('/proc/' + pid + '/environ','rb').read().split(b'\0'):
        sys.exit(1)
    handles.append(fd)
socket.socket(fileno=1).sendmsg([b'1'], [(socket.SOL_SOCKET, socket.SCM_RIGHTS, handles)])
)", ids.c_str(), static_cast<char*>(nullptr));
            _exit(127);
        }
        int status{};
        while (true) {
            auto waited = waitpid(child, &status, WNOHANG);
            if (waited == child) break;
            require(waited >= 0 || errno == EINTR, "进程见证被回收");
            if (std::chrono::steady_clock::now() >= deadline) {
                kill(child, SIGKILL);
                while (waitpid(child, nullptr, 0) < 0 && errno == EINTR) {}
                require(false, "进程见证超时");
            }
            usleep(5000);
        }
        require(status == 0, "进程已退出或启动代次不符");
        alignas(cmsghdr) char control[CMSG_SPACE(sizeof(int) * 64)]{};
        char value;
        iovec bytes{&value, 1};
        msghdr message{};
        message.msg_iov = &bytes;
        message.msg_iovlen = 1;
        message.msg_control = control;
        message.msg_controllen = sizeof(control);
        require(recvmsg(receiver.number, &message, MSG_DONTWAIT | MSG_CMSG_CLOEXEC) == 1, "缺少进程见证");
        auto rights = CMSG_FIRSTHDR(&message);
        require(rights && rights->cmsg_level == SOL_SOCKET && rights->cmsg_type == SCM_RIGHTS,
                "无效的进程见证");
        const auto count = (rights->cmsg_len - CMSG_LEN(0)) / sizeof(int);
        for (size_t i = 0; i < count; ++i) {
            processes_.emplace_back(reinterpret_cast<int*>(CMSG_DATA(rights))[i]);
            observed_.push_back({processes_.back().number, POLLIN, 0});
        }
        require(count == launches.size() && !(message.msg_flags & MSG_CTRUNC), "进程见证不完整");
    }

    void check() {
        require(!processes_.empty() && poll(observed_.data(), observed_.size(), 0) == 0,
                "验收集合已有退出、换代或撤销");
    }
};
}
