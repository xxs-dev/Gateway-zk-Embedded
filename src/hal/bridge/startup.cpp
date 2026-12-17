#include "binding.hpp"
#include "edge_gateway/hal/linux/locks.hpp"
#include <algorithm>
#include <charconv>
#include <cstdlib>
#include <net/if.h>
#include <sstream>
#include <sys/file.h>

namespace edge_gateway::hal::bridge {

bool enabled() {
    const char* value = std::getenv("EDGE_GATEWAY_HAL");
    if (!value || std::string(value) == "0") return false;
    require(std::string(value) == "1", "运行开关只接受 0 或 1");
    return true;
}

File trustedFile(const std::string& directory, const std::string& name) {
    using namespace linux_detail;
    auto parent = directoryAt(directory, false, 0);
    require(parent && component(name), "受信目录或文件名无效 " + name);
    File pinned(openat(parent.number, name.c_str(), O_PATH | O_CLOEXEC | O_NOFOLLOW));
    require(pinned.regular() && trusted(pinned.number, 0), "缺少受保护的文件 " + name);
    File file(openat(parent.number, name.c_str(), fileFlags | O_RDONLY));
    require(sameFile(file.number, pinned.number) && !flock(file.number, LOCK_SH | LOCK_NB),
            "文件被替换或正在更新 " + name);
    return file;
}

std::string contents(int fd, size_t limit) {
    std::string data;
    require(lseek(fd, 0, SEEK_SET) == 0 && linux_detail::readAll(fd, data, limit) && !data.empty(),
            "读取受信记录失败或超过长度限制");
    return data;
}

Fields::Fields(const std::string& bytes) {
    require(bytes.find('\0') == std::string::npos, "记录含空字符");
    std::istringstream input(bytes);
    for (std::string line; std::getline(input, line);) {
        const auto split = line.find('=');
        require(split != std::string::npos && split && split + 1 < line.size() &&
                entries.emplace(line.substr(0, split), line.substr(split + 1)).second,
                "记录格式不正确或键重复");
    }
}

const std::string& Fields::at(const std::string& name) const {
    require(entries.count(name), "缺少批准字段 " + name);
    return entries.at(name);
}

Generation Fields::number(const std::string& name) const {
    const auto& text = at(name);
    Generation value = 0;
    auto parsed = std::from_chars(text.data(), text.data() + text.size(), value);
    require(parsed.ec == std::errc{} && parsed.ptr == text.data() + text.size(),
            "数字字段无效 " + name);
    return value;
}

Keys Fields::list(const std::string& name) const {
    const auto& text = at(name);
    require(text.back() != ',', "列表末尾为空 " + name);
    Keys values;
    std::istringstream items(text);
    for (std::string item; std::getline(items, item, ',');)
        require(!item.empty() && values.insert(item).second, "列表重复或含空项 " + name);
    return values;
}

BoardId Fields::board() const {
    return {at("vendor"), at("product"), at("carrierRevision"), at("wiringRevision")};
}

namespace {
// 装机更新方须先停业务、取得独占锁，再换代。文件被直接替换也会使旧租约失效。
struct Installation final : LiveState {
    File file = trustedFile(installation, "binding.conf");
    const std::string original = contents(file.number);
    const Fields fields{original};
    const Generation revision = fields.number("generation");
    Deadline now() const override { return commitTime(); }
    Deadline commitTime() const noexcept override { return std::chrono::steady_clock::now(); }
    Generation generation(const std::string& device) const override {
        if (device != fields.at("device")) return 0;
        auto parent = linux_detail::directoryAt(installation, false, 0);
        File live(openat(parent.number, "binding.conf", O_PATH | O_NOFOLLOW | O_CLOEXEC));
        struct stat info{};
        if (!linux_detail::sameFile(live.number, file.number) || fstat(live.number, &info) ||
            !linux_detail::trusted(live.number, 0) || info.st_nlink != 1 ||
            info.st_size != static_cast<off_t>(original.size())) return 0;
        std::string current(original.size(), 0);
        if (pread(file.number, current.data(), current.size(), 0) != info.st_size || current != original) return 0;
        return revision;
    }
};

struct Grant final : AccessGuard {
    bool driver;
    Grant(Generation revision, bool driver) : AccessGuard(revision), driver(driver) {}
    bool current() const noexcept override { return true; }
    bool allowsIoctl(const BoardId&, const Endpoint&, const Rs485State&) const override { return driver; }
};

struct Manager final : ResourceManager {
    std::shared_ptr<const Installation> policy;
    const Profile profile;
    LinuxFlockLocks locks;
    std::map<std::string, Keys> physical;
    std::map<std::string, Keys> actions;

    Manager(std::shared_ptr<const Installation> policy, const Profile& profile)
        : policy(std::move(policy)), profile(profile) {
        for (const auto& row : this->policy->fields.entries) {
            if (row.first.rfind("keys.", 0) == 0)
                physical.emplace(row.first.substr(5), this->policy->fields.list(row.first));
            if (row.first.rfind("allow.", 0) == 0)
                actions.emplace(row.first.substr(6), this->policy->fields.list(row.first));
        }
    }
    bool allows(const std::string& name, const std::string& action) const {
        auto found = actions.find(name);
        return found != actions.end() && found->second.count(action);
    }
    Result<Keys> approved(const BoardId& board, const Endpoint& endpoint) const override {
        if (!(board == profile.board) || !physical.count(endpoint.terminal) ||
            !allows(endpoint.terminal, "open") || endpoint.generation != policy->generation(endpoint.device))
            return Error{ErrorCode::PermissionDenied, endpoint.terminal, "未授权端子或绑定已失效"};
        return physical.at(endpoint.terminal);
    }
    Result<Keys> resolve(const std::string& name) const override {
        if (name.rfind("/dev/", 0) == 0) return LinuxHardwareProbe().serialKeys(name);
        if (name.rfind("gpio:", 0) == 0) return Keys{name};
        if (name == profile.network.modem) {
            auto live = LinuxHardwareProbe().scan();
            if (live && live.value().network.count(name))
                return Keys{"net:" + live.value().network.at(name).physical};
        }
        for (const auto& bus : profile.can) {
            if (name != bus.candidate) continue;
            auto index = if_nametoindex(name.c_str());
            auto live = LinuxHardwareProbe().scan();
            if (index && live && live.value().network.count(name) && index == if_nametoindex(name.c_str()))
                return Keys{"ifindex:" + std::to_string(index), "net:" + live.value().network.at(name).physical};
        }
        return Error{ErrorCode::Unrecognized, name, "无法核实设备物理位置"};
    }
    SerialLocation serialLocation(const BoardId& board, const Keys& keys) const override {
        auto location = ResourceManager::serialLocation(board, keys);
        if (location != SerialLocation::Unknown) return location;
        for (const auto& port : profile.serial)
            if (allows(port.terminal, "external") && physical.count(port.terminal) &&
                physical.at(port.terminal) == keys) return SerialLocation::External;
        return SerialLocation::Unknown;
    }
    bool ioctlApproved(const BoardId& board, const Endpoint& endpoint, const Rs485State&) const override {
        return serialLocation(board, endpoint.keys) == SerialLocation::External && allows(endpoint.terminal, "ioctl");
    }
    bool gpioReplacementApproved(const BoardId&, const Endpoint& endpoint) const override {
        return allows(endpoint.terminal, "replace-input");
    }
    std::unique_ptr<AccessGuard> grant(const Endpoint& endpoint, Action action) const override {
        auto keys = approved(profile.board, endpoint);
        if (!keys || keys.value() != endpoint.keys) return {};
        const char* label = action == Action::Transmit ? "transmit" :
                            action == Action::Configure ? "configure" :
                            action == Action::Output ? "output" : nullptr;
        if (!label || !allows(endpoint.terminal, label)) return {};
        return std::make_unique<Grant>(policy->revision, ioctlApproved(profile.board, endpoint, {}));
    }
    Result<Lock> tryAcquire(const Keys& keys, Generation generation) override {
        return locks.tryAcquire(keys, generation);
    }
};

LinuxLine lineBinding(const Fields& fields, const DigitalLine& line) {
    const auto prefix = "line." + line.terminal + ".";
    LinuxLine result;
    if (line.backend == DigitalBackend::SysfsGpio) {
        require(fields.number(prefix + "base") <= 65535, "GPIO 起始号无效");
        result.sysfsBase = fields.number(prefix + "base");
        result.sysfsParent = fields.at(prefix + "parent");
        result.sysfsLineParent = fields.at(prefix + "lineParent");
        result.exclusiveHandover = fields.at(prefix + "handover") == "yes";
    } else {
        result.path = fields.at(prefix + "path");
        result.deviceKeys = fields.list(prefix + "deviceKeys");
    }
    if (line.backend == DigitalBackend::InputKeys) {
        result.sysfsParent = fields.at(prefix + "parent");
        const auto& inverted = fields.at(prefix + "inverted");
        require(inverted == "yes" || inverted == "no", "内核反相记录不明确");
        result.kernelInverted = inverted == "yes";
    } else {
        require(fields.number(prefix + "lines") <= 65536, "GPIO 数量无效");
        result.lines = fields.number(prefix + "lines");
    }
    return result;
}
}

Inspection inspectInstallation() {
    auto policy = std::make_shared<Installation>();
    const auto& fields = policy->fields;
    Inspection site;
    site.state = policy;
    auto& binding = site.binding;
    binding.device = fields.at("device");
    binding.board = fields.board();
    binding.profileId = fields.at("profileId");
    binding.profileDigest = fields.at("profileSha256");
    binding.generation = policy->revision;
    binding.approved = fields.at("approved") == "yes";
    const auto bytes = contents(trustedFile(installation, "profile.json").number);
    require(linux_detail::sha256Hex(bytes) == binding.profileDigest, "描述文件摘要与装机记录不符");
    site.record = {checked(parseProfile(bytes, ValidationMode::Draft)), binding.profileDigest, true};
    const auto& profile = site.record.profile;
    require(profile.commissioned, "草稿不可投运");
    Keys paths = profile.reservedSerial;
    for (const auto& port : profile.serial) {
        if (!port.enabled) continue;
        binding.approvedSerial.emplace(port.terminal, fields.list("keys." + port.terminal));
        paths.insert(port.candidate);
        paths.insert(port.aliases.begin(), port.aliases.end());
    }
    if (!profile.network.atPort.empty()) {
        paths.insert(profile.network.atPort);
        binding.approvedAtPort = fields.list("atKeys");
    }
    if (!profile.network.modem.empty()) binding.approvedModem = fields.at("modem");
    std::optional<ApprovedEeprom> chip;
    if (fields.entries.count("eepromBus"))
        chip = ApprovedEeprom{binding.device, fields.at("eepromBus"), "24c256", 32768, binding.board};
    auto live = checked(LinuxHardwareProbe({}, chip, paths).scan());
    require(!chip || live.board.eeprom.has_value(), "装机要求的 EEPROM 身份缺失或冲突");
    site.evidence = std::move(live.board);
    // 独立厂家台账必须由镜像预置，不能用包内板号或装机配置冒充强身份。
    if (fields.entries.count("manufacturerSha256")) {
        auto record = contents(trustedFile(installation, "manufacturer.conf").number);
        Fields factory(record);
        require(linux_detail::sha256Hex(record) == fields.at("manufacturerSha256") &&
                factory.at("device") == site.evidence.device, "厂家台账与芯片不匹配");
        site.evidence.manufacturer = factory.board();
    }
    return site;
}

Detection Inspection::detectBoard() const {
    return checked(detect(evidence, {record}, binding, state));
}

StartupHalBridge StartupHalBridge::load() {
    auto site = inspectInstallation();
    StartupHalBridge bridge;
    bridge.detected = site.detectBoard();
    auto policy = std::static_pointer_cast<const Installation>(site.state);
    auto manager = std::make_shared<Manager>(policy, bridge.profile());
    bridge.manager = manager;
    for (const auto& line : bridge.profile().digital) {
        if (!manager->allows(line.terminal, "open")) continue;
        auto gpio = policy->fields.number("line." + line.terminal + ".gpio");
        require(gpio <= 65535 && bridge.points.emplace(gpio, line.terminal).second, "业务 GPIO 映射重复或越界");
        bridge.lines.emplace(line.terminal, lineBinding(policy->fields, line));
    }
    return bridge;
}

Assembly StartupHalBridge::acquire(const Keys& terminals, const Registry& registry) const {
    require(!terminals.empty(), "未选定业务端子");
    StartupPlan plan;
    plan.device = detected.device;
    plan.profileDigest = detected.digest;
    plan.generation = detected.generation;
    plan.installed = plan.authorized = plan.required = terminals;
    return checked(assemble(detected, plan, registry, manager));
}

}
