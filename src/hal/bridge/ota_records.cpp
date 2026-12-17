#include "ota_records.hpp"
#include <sys/file.h>
#include <filesystem>

namespace edge_gateway::hal::bridge {
namespace records {

std::string key(const std::string& job, const std::string& token) {
    require(linux_detail::component(job) && linux_detail::component(token) && token.size() == 36,
            "无效的任务编号或执行标识");
    return linux_detail::sha256Hex(job + "\n" + token);
}

std::string read(const std::string& name) {
    return contents(trustedFile(root, name).number);
}

void save(const std::string& name, const std::string& bytes, bool replace) {
    auto dir = linux_detail::directoryAt(root, false, 0);
    require(dir && linux_detail::component(name), "发布证明目录无效");
    File out(openat(dir.number, ".", O_TMPFILE | O_WRONLY | O_CLOEXEC, 0400));
    require(out && write(out.number, bytes.data(), bytes.size()) == static_cast<ssize_t>(bytes.size()) &&
            !fsync(out.number), "写入发布证明失败");
    // 只允许当前版本指针原子替换。其余证据拒绝覆盖。
    auto target = replace ? name + "-" + linux_detail::sha256Hex(bytes) : name;
    if (linkat(out.number, "", dir.number, target.c_str(), AT_EMPTY_PATH)) {
        // 只有晋升指针可能在链接后、替换前断电。临时文件必须与本次证明逐字节相同。
        require(replace && errno == EEXIST && read(target) == bytes, "发布证明已存在或无法落盘 " + name);
    }
    if (replace) require(!renameat(dir.number, target.c_str(), dir.number, name.c_str()), "晋升确认版本失败");
    require(!fsync(dir.number), "发布证明未持久化");
}

std::string body(const Version& version, const std::string& device, const std::string& transaction) {
    return "device=" + device + "\nversion=" + version.name + "\norder=" +
           std::to_string(version.order) + "\ntransaction=" + transaction + "\n";
}

std::string running(const LinuxSystemdProbe& probe, const std::string& unit) {
    const auto state = checked(probe.query(unit));
    require(state.load == "loaded" && state.active == "active" && state.sub == "running" &&
            state.state == ServiceState::Unknown, "重启基线缺运行中的服务 " + unit);
    return state.invocation;
}

void verifyBaseline(const Fields& frozen, Deadline deadline) {
    auto probe = LinuxSystemdProbe::until(deadline);
    for (const auto& unit : frozen.list("services"))
        require(running(probe, unit) == frozen.at("previous." + unit), "下发前服务已重启");
}

void freeze(const Fields& fields, const std::string& original, const std::string& token) {
    auto id = key(fields.at("job"), token);
    auto probe = LinuxSystemdProbe::until(std::chrono::steady_clock::now() + std::chrono::seconds(5));
    std::string data = original + "token=" + token + "\napprovalSha256=" + linux_detail::sha256Hex(original) + "\n";
    for (const auto& unit : fields.list("services"))
        data += "previous." + unit + "=" + running(probe, unit) + "\n";
    save("prepared-" + id, data);
}

bool exists(const std::string& name) {
    struct stat info{};
    if (!lstat((std::string(root) + "/" + name).c_str(), &info)) return true;
    require(errno == ENOENT, "发布记录不可读取");
    return false;
}

}

using namespace records;

Version OtaHalBridge::confirmed() {
    Fields current(read("confirmed.conf"));
    current.exact({"device","version","order","transaction"});
    require(current.number("order") && current.at("device") == inspectInstallation().binding.device,
            "已确认版本不属于本机");
    if (current.at("transaction") != "factory") {
        auto id = current.at("transaction");
        Fields proof(read("healthy-" + id));
        require(proof.at("version") == current.at("version") && proof.number("order") == current.number("order") &&
                proof.at("device") == current.at("device") && key(proof.at("job"), proof.at("token")) == id,
                "已确认版本缺逐次健康证明");
    }
    return {current.at("version"), current.number("order")};
}

std::string OtaHalBridge::reserveDownload(const std::string& path, const std::string& token) {
    const std::filesystem::path file(path);
    auto parent = linux_detail::directoryAt(file.parent_path().string(), false, 0);
    const auto name = "transaction-" + token;
    require(parent && linux_detail::component(file.filename().string()) && linux_detail::component(name) &&
            !mkdirat(parent.number, name.c_str(), 0700), "无法独占创建下载目录");
    return (file.parent_path() / name / file.filename()).string();
}

bool OtaHalBridge::hasDispatch(const std::string& job, const std::string& token) {
    return exists("prepared-" + key(job, token));
}

bool OtaHalBridge::notStarted(const std::string& job, const std::string& token) {
    const auto id = key(job, token);
    return exists("consumed-" + id) && !exists("executing-" + id) &&
           read("consumed-" + id) == linux_detail::sha256Hex(read("prepared-" + id)) + "\n";
}

void OtaHalBridge::confirm(const std::string& job, const std::string& token, const std::string& version,
                           const std::string& machine, const std::string& health) {
    const auto id = key(job, token);
    const auto bytes = read("healthy-" + id);
    Fields proof(bytes);
    proof.exact({"version","order","device","transaction","job","token","machine","frozen","health","launches"});
    require(proof.at("job") == job && proof.at("token") == token && proof.at("machine") == machine &&
            (version.empty() || version == proof.at("version")) && proof.at("transaction") == id &&
            proof.at("frozen") == linux_detail::sha256Hex(read("prepared-" + id)) &&
            (health.empty() || proof.at("health") == linux_detail::sha256Hex(health)) &&
            read("completed-" + id) == linux_detail::sha256Hex(bytes) + "\n",
            "历史任务与已确认的健康证明不符");
}

}
