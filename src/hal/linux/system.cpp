#include "edge_gateway/hal/linux/system.hpp"
#include "file.hpp"

#include <map>
#include <poll.h>
#include <csignal>
#include <sstream>
#include <sys/wait.h>

namespace edge_gateway::hal {
namespace {
using namespace linux_detail;

bool isType(const std::string& path, mode_t type, uid_t owner, bool fixture) {
    if (!safePath(path)) return false;
    const auto split = path.rfind('/');
    auto parent = directoryAt(path.substr(0, split), fixture, owner);
    if (!parent) return false;
    File node(openat(parent.number, path.substr(split + 1).c_str(), O_PATH | O_CLOEXEC | O_NOFOLLOW));
    struct stat info{};
    auto current = directoryAt(path.substr(0, split), fixture, owner);
    File visible(openat(current.number, path.substr(split + 1).c_str(), O_PATH | O_CLOEXEC | O_NOFOLLOW));
    return node && sameFile(parent.number, current.number) && sameFile(node.number, visible.number) &&
           trusted(node.number, owner) && !fstat(node.number, &info) &&
           info.st_nlink == 1 && (info.st_mode & S_IFMT) == type;
}

struct Child {
    pid_t pid;
    ~Child() {
        if (pid <= 0) return;
        // 宿主须让本调用独占回收。若退出状态已被收走，不再向数字进程号发信号。
        pid_t state;
        do { state = waitpid(pid, nullptr, WNOHANG); } while (state < 0 && errno == EINTR);
        if (state != 0) return;
        kill(pid, SIGKILL);
        while (waitpid(pid, nullptr, 0) < 0 && errno == EINTR) {}
    }
};

Result<std::string> showUnit(const ServiceId& unit, const std::string& executable,
                             std::chrono::milliseconds timeout) {
    using namespace std::chrono;
    const Error failure{ErrorCode::ReadbackFailed, unit, "无法读取 systemd 单元状态"};
    const auto deadline = steady_clock::now() + timeout;
    struct sigaction disposition{};
    if (sigaction(SIGCHLD, nullptr, &disposition) || disposition.sa_handler == SIG_IGN ||
        (disposition.sa_flags & SA_NOCLDWAIT))
        return Error{ErrorCode::ReadbackFailed, unit, "服务查询需要独占回收子进程"};
    int descriptors[2];
    if (pipe2(descriptors, O_CLOEXEC)) return failure;
    File input(descriptors[0]);
    File output(descriptors[1]);
    if (fcntl(input.number, F_SETFL, O_NONBLOCK) < 0) return failure;
    const auto pid = fork();
    if (pid < 0) return failure;
    if (!pid) {
        // 服务管理器可能没有保留标准输入输出。写端本身就是 1 时也要清掉执行时关闭标志。
        if (dup2(output.number, STDOUT_FILENO) < 0 || fcntl(STDOUT_FILENO, F_SETFD, 0) < 0) _exit(126);
        execl(executable.c_str(), "systemctl", "show", "--no-pager", "--all",
              "--property=LoadState,ActiveState,SubState,UnitFileState,InvocationID,MainPID", "--", unit.c_str(),
              static_cast<char*>(nullptr));
        _exit(127);
    }
    Child child{pid};
    output = File();
    std::string bytes;
    while (input || child.pid > 0) {
        const auto remaining = ceil<milliseconds>(deadline - steady_clock::now()).count();
        if (remaining <= 0) return Error{ErrorCode::Timeout, unit, "单元查询超时"};
        if (child.pid > 0) {
            int status{};
            auto waited = waitpid(pid, &status, WNOHANG);
            if (waited < 0 && errno == EINTR) continue;
            if (waited < 0) {
                if (errno == ECHILD) child.pid = -1;
                return failure;
            }
            if (waited == pid) {
                child.pid = -1;
                if (!WIFEXITED(status) || WEXITSTATUS(status)) return failure;
                if (!input) break;
            }
        }
        pollfd channel{input.number, POLLIN, 0};
        const auto result = poll(&channel, 1, remaining > 10 ? 10 : static_cast<int>(remaining));
        if (result < 0 && errno == EINTR) continue;
        if (result < 0 || (channel.revents & (POLLERR | POLLNVAL))) return failure;
        if (!result) continue;
        char buffer[4096];
        auto count = read(input.number, buffer, sizeof buffer);
        if (count < 0 && (errno == EAGAIN || errno == EINTR)) continue;
        if (count < 0 || bytes.size() + count > 16384) return failure;
        if (!count) input = File();
        else bytes.append(buffer, count);
    }
    return bytes;
}

ServiceState classify(const ServiceStatus& status) {
    if (status.load == "not-found") return ServiceState::Missing;
    if (status.active == "failed" || status.load == "error") return ServiceState::Failed;
    if (status.load == "masked" || status.unitFile == "masked" || status.unitFile == "masked-runtime")
        return ServiceState::Disabled;
    if (status.load != "loaded") return ServiceState::Unknown;
    if (status.active == "activating") return ServiceState::Starting;
    if (status.active == "inactive" && status.unitFile == "disabled") return ServiceState::Disabled;
    if (status.active == "active" && status.sub == "running") return ServiceState::Unknown;
    return ServiceState::Degraded;
}
}

LinuxClockBackend LinuxClockBackend::forTesting(std::string flag, std::string socket, Witness witness) {
    LinuxClockBackend result(std::move(witness), geteuid(), geteuid());
    result.flag_ = std::move(flag);
    result.socket_ = std::move(socket);
    result.fixture_ = true;
    return result;
}

Result<TimeEvidence> LinuxClockBackend::sample(RtcId) const {
    return TimeEvidence{isType(flag_, S_IFREG, timeOwner_, fixture_),
                        isType(socket_, S_IFSOCK, chronyOwner_, fixture_), witness_ ? witness_() : std::nullopt};
}

Result<void> LinuxClockBackend::restore(Lease&, RtcId rtc, const WritePermit&) {
    return Error{ErrorCode::PermissionDenied, rtc, "只读探测不允许回写时钟"};
}

Readiness ServiceStatus::readiness() const {
    if (state != ServiceState::Ready) return {state, 0};
    if (!credential_ || !credential_->validFor(invocation)) return {ServiceState::Unknown, 0};
    return {state, generation_};
}

LinuxSystemdProbe::LinuxSystemdProbe(Show show, Witness witness)
    : show_(std::move(show)), witness_(std::move(witness)) {
    if (!show_) show_ = [](const ServiceId& unit) {
        return showUnit(unit, "/bin/systemctl", std::chrono::seconds(3));
    };
}

LinuxSystemdProbe LinuxSystemdProbe::until(Deadline deadline, Witness witness) {
    return LinuxSystemdProbe([deadline](const ServiceId& unit) -> Result<std::string> {
        using namespace std::chrono;
        auto left = duration_cast<milliseconds>(deadline - steady_clock::now());
        if (left.count() <= 0) return Error{ErrorCode::Timeout, unit, "整批服务查询超时"};
        return showUnit(unit, "/bin/systemctl", std::min(milliseconds(3000), left));
    }, std::move(witness));
}

LinuxSystemdProbe LinuxSystemdProbe::forTesting(std::string helper, std::chrono::milliseconds timeout) {
    return LinuxSystemdProbe([helper = std::move(helper), timeout](const ServiceId& unit) {
        return showUnit(unit, helper, timeout);
    });
}

Result<ServiceStatus> LinuxSystemdProbe::query(const ServiceId& unit, Generation expected) const {
    if (!component(unit) || unit.front() == '-' || unit.size() <= 8 || unit.substr(unit.size() - 8) != ".service" ||
        unit[unit.size() - 9] == '@')
        return Error{ErrorCode::InvalidProfile, unit, "需要明确的服务单元名"};
    auto result = show_(unit);
    if (!result) return result.error();
    const Error invalid{ErrorCode::ReadbackFailed, unit, "单元状态字段缺失或重复"};
    std::map<std::string, std::string> values;
    std::istringstream lines(result.value());
    for (std::string line; std::getline(lines, line);) {
        auto split = line.find('=');
        if (split == std::string::npos || !values.emplace(line.substr(0, split), line.substr(split + 1)).second)
            return invalid;
    }
    if (!values.count("UnitFileState") || !values.count("InvocationID")) return invalid;
    ServiceStatus status;
    status.load = values["LoadState"];
    status.active = values["ActiveState"];
    status.sub = values["SubState"];
    status.unitFile = values["UnitFileState"];
    status.invocation = values["InvocationID"];
    status.mainPid = values["MainPID"];
    if (status.load.empty() || status.active.empty() || status.sub.empty() ||
        (status.load == "loaded" && status.unitFile.empty())) return invalid;
    if (status.load == "loaded" && status.active == "active" && status.sub == "running") {
        static const std::set<std::string> known{"enabled", "enabled-runtime", "linked", "linked-runtime",
            "masked", "masked-runtime", "static", "disabled", "indirect", "generated", "transient", "alias"};
        if (!known.count(status.unitFile) || status.invocation.size() != 32 ||
            status.invocation.find_first_not_of("0123456789abcdef") != std::string::npos ||
            status.invocation.find_first_not_of('0') == std::string::npos) return invalid;
    }
    status.state = classify(status);
    if (status.load == "loaded" && status.active == "active" && status.sub == "running" &&
        status.state == ServiceState::Unknown && expected && witness_) {
        auto witness = witness_(unit);
        if (witness.unit == unit && witness.generation == expected && witness.invocation == status.invocation &&
            witness.credential && witness.credential->validFor(status.invocation)) {
            status.credential_ = std::move(witness.credential);
            status.generation_ = expected;
            status.state = ServiceState::Ready;
        }
    }
    return status;
}
}
