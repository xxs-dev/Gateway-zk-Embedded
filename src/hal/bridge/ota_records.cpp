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

void save(const std::string& name, const std::string& bytes, bool replace, const std::function<void()>& beforePublish) {
    auto dir = linux_detail::directoryAt(root, false, 0);
    require(dir && linux_detail::component(name), "发布证明目录无效");
    File out(openat(dir.number, ".", O_TMPFILE | O_WRONLY | O_CLOEXEC, 0400));
    require(out && write(out.number, bytes.data(), bytes.size()) == static_cast<ssize_t>(bytes.size()) &&
            !fsync(out.number), "写入发布证明失败");
    // 只允许当前版本指针原子替换。其余证据拒绝覆盖。
    auto target = replace ? name + "-" + linux_detail::sha256Hex(bytes) : name;
    if (beforePublish) beforePublish();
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
    auto parent = linux_detail::directoryAt(root, false, 0);
    require(parent && linux_detail::component(name), "发布记录路径无效");
    if (!fstatat(parent.number, name.c_str(), &info, AT_SYMLINK_NOFOLLOW)) {
        require(bool(trustedFile(root, name)), "发布记录不可信");
        return true;
    }
    require(errno == ENOENT, "发布记录不可读取");
    return false;
}

std::string validateProof(const std::string& id, bool completed) {
    auto hex = [](const std::string& value, size_t size) {
        return value.size() == size && value.find_first_not_of("0123456789abcdef") == std::string::npos &&
               value.find_first_not_of('0') != std::string::npos;
    };
    require(hex(id, 64), "验收事务号格式错误");
    const auto proof = read("healthy-" + id);
    Fields values(proof);
    values.exact({"version","order","device","transaction","job","token","machine","frozen","health","launches","sequence"});
    const auto frozen = read("prepared-" + id);
    Fields baseline(frozen);
    validateFrozen(frozen);
    const auto frozenHash = linux_detail::sha256Hex(frozen);
    const auto offset = frozen.find("\ntoken=");
    require(values.at("transaction") == id && key(values.at("job"), values.at("token")) == id &&
            values.at("job") == baseline.at("job") && values.at("token") == baseline.at("token") &&
            values.at("machine") == baseline.at("machine") && values.at("device") == baseline.at("device") &&
            values.at("version") == baseline.at("target") && values.at("order") == baseline.at("targetOrder") &&
            values.number("order") && offset != std::string::npos &&
            baseline.at("approvalSha256") == linux_detail::sha256Hex(frozen.substr(0, offset + 1)) &&
            values.at("frozen") == frozenHash && read("consumed-" + id) == frozenHash + "\n" &&
            read("executing-" + id) == frozenHash + "\n" && hex(values.at("health"), 64) &&
            values.at("health") == linux_detail::sha256Hex(contents(trustedFile(staging,
                "health_" + values.at("job") + ".txt").number, 4096)), "健康证明与原事务不符");
    const auto launches = read("launches-" + id);
    Fields ids(launches);
    const auto services = baseline.list("services");
    ids.exact(services);
    for (const auto& unit : services) {
        const auto& previous = baseline.at("previous." + unit);
        require(hex(previous, 32) && hex(ids.at(unit), 32) && ids.at(unit) != previous, "未证明服务重新启动");
    }
    require(values.at("launches") == linux_detail::sha256Hex(launches), "启动集合摘要不符");
    // 提交序号来自发布台账。暂存文件只有与复核后的回执相符才能用于晋升。
    const auto change = checked(LinuxReleaseStore({root, {}}).lookup(
        {baseline.at("device"), Stage::OtaUpdate, baseline.at("job")}));
    const auto digest = linux_detail::sha256Hex(proof) + "\n";
    require(values.number("sequence") == change.first.eventId && read("accepted-" + id) == "transaction=" + id + "\nevent=" +
            std::to_string(change.first.eventId) + "\nproof=" + digest, "缺少本次健康提交回执");
    if (completed || exists("completed-" + id)) {
        if (completed) {
            // 即使是上次中断留下的可见链接，发布终态前也要同步台账目录并回读。
            auto dir = linux_detail::directoryAt(root, false, 0);
            require(dir && !fsync(dir.number), "完成记录目录未持久化");
        }
        require(read("completed-" + id) == digest, "未完成健康晋升");
        if (completed && exists("hal-pending"))
            require(Fields(read("hal-pending")).at("transaction") != id, "本次启动限制尚未解除");
    } else if (exists("hal-pending")) {
        require(read("hal-pending") == "transaction=" + id + "\nfrozen=" + frozenHash + "\n",
                "晋升中间态缺少原事务限制");
    } else {
        require(read("promoted-" + id) == digest &&
                read("confirmed.conf") == body({values.at("version"), values.number("order")},
                                                values.at("device"), id), "缺少解除限制前的晋升记录");
    }
    return proof;
}

void finishPending(const std::string& id) {
    const auto bytes = validateProof(id, false);
    Fields proof(bytes);
    const auto digest = linux_detail::sha256Hex(bytes) + "\n";
    require(read("confirmed.conf") == body({proof.at("version"), proof.number("order")},
            proof.at("device"), id), "确认指针不是本次事务");
    auto dir = linux_detail::directoryAt(root, false, 0);
    if (exists("hal-pending")) {
        require(read("hal-pending") == "transaction=" + id + "\nfrozen=" + proof.at("frozen") + "\n",
                "未决事务身份已变化");
        if (!exists("promoted-" + id)) save("promoted-" + id, digest);
        require(read("promoted-" + id) == digest && dir && !unlinkat(dir.number, "hal-pending", 0),
                "未能解除启动限制");
    }
    require(dir && !fsync(dir.number) && !exists("hal-pending"), "解除限制未持久化");
    if (!exists("completed-" + id)) save("completed-" + id, digest);
    validateProof(id, true);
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
        Fields proof(validateProof(id, false));
        require(proof.at("version") == current.at("version") && proof.number("order") == current.number("order") &&
                proof.at("device") == current.at("device") && key(proof.at("job"), proof.at("token")) == id,
                "已确认版本缺逐次健康证明");
    }
    return {current.at("version"), current.number("order")};
}

bool OtaHalBridge::hasDispatch(const std::string& job, const std::string& token) {
    return exists("prepared-" + key(job, token));
}

bool OtaHalBridge::restored(const std::string& job, const std::string& token, const std::string& health) {
    const auto id = key(job, token);
    if (!exists("restored-" + id) || exists("accepted-" + id) || exists("completed-" + id)) return false;
    const auto frozen = read("prepared-" + id);
    Fields baseline(frozen);
    const auto hash = linux_detail::sha256Hex(frozen);
    const auto pending = "transaction=" + id + "\nfrozen=" + hash + "\n";
    return (!exists("hal-pending") || Fields(read("hal-pending")).at("transaction") != id) &&
           read("consumed-" + id) == hash + "\n" && read("executing-" + id) == hash + "\n" &&
           baseline.at("token") == token && baseline.at("job") == job &&
           read("restored-" + id) == pending + "approval=" + baseline.at("approvalSha256") +
           "\nplan=" + linux_detail::sha256Hex(read("plan-" + id)) + "\nmode=" + baseline.at("mode") +
           "\ngeneration=" + baseline.at("generation") + "\nrestore=yes\nhealth=" +
           linux_detail::sha256Hex(health) + "\n";
}

bool OtaHalBridge::notStarted(const std::string& job, const std::string& token) {
    const auto id = key(job, token);
    if (!exists("consumed-" + id) || exists("hal-pending") || exists("restarting-" + id) ||
        exists("healthy-" + id)) return false;
    const auto expected = linux_detail::sha256Hex(read("prepared-" + id)) + "\n";
    if (read("consumed-" + id) != expected) return false;
    if (!exists("executing-" + id)) return true;
    const auto handoff = read("handoff-" + id);
    const auto offset = handoff.find('\n', expected.size());
    return read("executing-" + id) == expected && handoff.compare(0, expected.size(), expected) == 0 &&
           offset != std::string::npos && offset > expected.size() &&
           handoff.substr(offset + 1) == linux_detail::sha256Hex(read("confirmed.conf")) + "\n";
}

void OtaHalBridge::confirm(const std::string& job, const std::string& token, const std::string& version,
                           const std::string& machine, const std::string& health) {
    const auto id = key(job, token);
    const auto bytes = validateProof(id, true);
    Fields proof(bytes);
    proof.exact({"version","order","device","transaction","job","token","machine","frozen","health","launches","sequence"});
    require(proof.at("job") == job && proof.at("token") == token && proof.at("machine") == machine &&
            (version.empty() || version == proof.at("version")) && proof.at("transaction") == id &&
            proof.at("frozen") == linux_detail::sha256Hex(read("prepared-" + id)) &&
            (health.empty() || proof.at("health") == linux_detail::sha256Hex(health)) &&
            read("completed-" + id) == linux_detail::sha256Hex(bytes) + "\n",
            "历史任务与已确认的健康证明不符");
}

}
