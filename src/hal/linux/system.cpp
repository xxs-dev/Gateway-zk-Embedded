#include "edge_gateway/hal/linux/system.hpp"
#include "file.hpp"

#include <map>
#include <sstream>
#include <sys/wait.h>

namespace edge_gateway::hal {
namespace {
using namespace linux_detail;

bool isType(const std::string& path, mode_t type) {
    struct stat info{};
    return path.find('\0') == std::string::npos && !lstat(path.c_str(), &info) && (info.st_mode & S_IFMT) == type;
}

Result<std::string> showUnit(const ServiceId& unit) {
    const Error failure{ErrorCode::ReadbackFailed, unit, "无法读取 systemd 单元状态"};
    int descriptors[2];
    if (pipe2(descriptors, O_CLOEXEC)) return failure;
    File input(descriptors[0]);
    std::string bytes;
    pid_t child;
    {
        File output(descriptors[1]);
        child = fork();
        if (child < 0) return failure;
        if (!child) {
            if (dup2(output.number, STDOUT_FILENO) < 0) _exit(126);
            execl("/bin/systemctl", "systemctl", "show", "--no-pager",
                  "--property=LoadState,ActiveState,SubState,UnitFileState", "--", unit.c_str(),
                  static_cast<char*>(nullptr));
            _exit(127);
        }
    }
    const bool complete = readAll(input.number, bytes, 16384);
    close(std::exchange(input.number, -1));
    int status = 0;
    pid_t waited;
    do { waited = waitpid(child, &status, 0); } while (waited < 0 && errno == EINTR);
    if (!complete || waited != child || !WIFEXITED(status) || WEXITSTATUS(status)) return failure;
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
    if (status.active == "active" && status.sub == "running") return ServiceState::Ready;
    return ServiceState::Degraded;
}
}

Result<TimeEvidence> LinuxClockBackend::sample(RtcId) const {
    return TimeEvidence{isType(flag_, S_IFREG), isType(socket_, S_IFSOCK), witness_ ? witness_() : std::nullopt};
}

Result<void> LinuxClockBackend::restore(Lease&, RtcId rtc, const WritePermit&) {
    return Error{ErrorCode::PermissionDenied, rtc, "只读探测不允许回写时钟"};
}

LinuxSystemdProbe::LinuxSystemdProbe(Show show) : show_(show ? std::move(show) : Show(showUnit)) {}

Result<ServiceStatus> LinuxSystemdProbe::query(const ServiceId& unit) const {
    if (!component(unit) || unit.front() == '-' || unit.size() <= 8 || unit.substr(unit.size() - 8) != ".service")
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
    ServiceStatus status{values["LoadState"], values["ActiveState"], values["SubState"], values["UnitFileState"]};
    if (status.load.empty() || status.active.empty() || status.sub.empty()) return invalid;
    status.state = classify(status);
    return status;
}
}
