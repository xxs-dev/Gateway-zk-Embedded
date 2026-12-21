#include "binding.hpp"
#include "edge_gateway/hal/linux/locks.hpp"
#include <algorithm>
#include <charconv>
#include <cstdlib>
#include <net/if.h>
#include <sstream>
#include <filesystem>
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
    auto failed = [&](int error) {
        require(error != ENOENT && error != ENOTDIR && error != EACCES && error != EPERM &&
                error != ELOOP && error != EINVAL, "缺少受保护的文件 " + name);
        throw BridgeError("HAL 暂时无法读取受保护的文件 " + name, BridgeErrorKind::TransientFailure);
    };
    int error = 0;
    auto parent = directoryAt(directory, false, 0, &error);
    if (!parent) failed(error);
    require(component(name), "受信文件名无效 " + name);
    File pinned(openat(parent.number, name.c_str(), O_PATH | O_CLOEXEC | O_NOFOLLOW));
    if (!pinned) failed(errno);
    struct stat info{};
    requireAvailable(!fstat(pinned.number, &info), "无法核实文件身份 " + name);
    require(S_ISREG(info.st_mode) && info.st_nlink == 1, "文件类型或链接数不符 " + name);
    if (!trusted(pinned.number, 0, &error)) failed(error);
    File file(openat(parent.number, name.c_str(), fileFlags | O_RDONLY));
    if (!file) failed(errno);
    requireAvailable(sameFile(file.number, pinned.number) && !flock(file.number, LOCK_SH | LOCK_NB),
                     "文件被替换或正在更新 " + name);
    return file;
}

std::string contents(int fd, size_t limit) {
    std::string data;
    requireAvailable(lseek(fd, 0, SEEK_SET) == 0, "无法定位受信记录");
    if (!linux_detail::readAll(fd, data, limit)) {
        require(errno != EFBIG, "受信记录超过长度限制");
        throw BridgeError("HAL 读取受信记录失败", BridgeErrorKind::TransientFailure);
    }
    require(!data.empty(), "受信记录为空");
    return data;
}

Fields::Fields(const std::string& bytes) {
    require(!bytes.empty() && bytes.back() == '\n' && bytes.find_first_not_of(
        "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_.@/:,+-=\n") == std::string::npos,
        "记录含非法字符或末行被截断");
    std::istringstream input(bytes);
    for (std::string line; std::getline(input, line);) {
        const auto split = line.find('=');
        require(split != std::string::npos && split && split + 1 < line.size() &&
                line.find('=', split + 1) == std::string::npos && linux_detail::component(line.substr(0, split)) &&
                entries.emplace(line.substr(0, split), line.substr(split + 1)).second,
                "记录格式不正确或键重复");
    }
}

const std::string& Fields::at(const std::string& name) const {
    require(entries.count(name), "缺少批准字段 " + name);
    return entries.at(name);
}

void Fields::exact(const Keys& names) const {
    for (const auto& field : entries) require(names.count(field.first), "未知字段 " + field.first);
    for (const auto& name : names) at(name);
}

bool Fields::flag(const std::string& name) const {
    require(at(name) == "yes" || at(name) == "no", "开关取值无效 " + name);
    return at(name) == "yes";
}

Generation Fields::number(const std::string& name) const {
    const auto& text = at(name);
    Generation value = 0;
    auto parsed = std::from_chars(text.data(), text.data() + text.size(), value);
    require(parsed.ec == std::errc{} && parsed.ptr == text.data() + text.size() && text == std::to_string(value),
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
struct Pinned {
    std::string name;
    File file;
    std::string original;
    explicit Pinned(std::string name) : name(std::move(name)), file(trustedFile(installation, this->name)),
                                       original(contents(file.number)) {}
    bool unchanged(int parent) const {
        File live(openat(parent, name.c_str(), O_PATH | O_NOFOLLOW | O_CLOEXEC));
        struct stat info{};
        if (!linux_detail::sameFile(live.number, file.number) || fstat(live.number, &info) ||
            !linux_detail::trusted(live.number, 0) || info.st_nlink != 1 ||
            info.st_size != static_cast<off_t>(original.size())) return false;
        std::string data(original.size(), 0);
        return pread(file.number, data.data(), data.size(), 0) == info.st_size && data == original;
    }
};

struct Installation final : LiveState {
    Pinned binding{"binding.conf"}, profile{"profile.json"}, inventory{"inventory.conf"};
    const Fields fields{binding.original};
    const Generation revision = fields.number("generation");
    std::optional<Pinned> manufacturer;
    Installation() {
        const auto& source = fields.at("evidenceSource");
        require(source == "manufacturer" || source == "eeprom" || source == "both", "缺明确身份来源");
        if (source != "eeprom") manufacturer.emplace("manufacturer.conf");
    }
    Deadline now() const override { return commitTime(); }
    Deadline commitTime() const noexcept override { return std::chrono::steady_clock::now(); }
    Generation generation(const std::string& device) const override {
        if (device != fields.at("device")) return 0;
        auto parent = linux_detail::directoryAt(installation, false, 0);
        if (!parent || !binding.unchanged(parent.number) || !profile.unchanged(parent.number) ||
            !inventory.unchanged(parent.number) || (manufacturer && !manufacturer->unchanged(parent.number))) return 0;
        return revision;
    }
};

bool present(const char* path) {
    struct stat info{};
    if (!lstat(path, &info)) return true;
    requireAvailable(errno == ENOENT, "无法检查装机环境");
    return false;
}

void inventory(const Installation& policy, Inspection& site) {
    auto& d = site.deployment;
    Fields record(policy.inventory.original);
    record.exact({"device","generation","installedMode","role","controlledNodes","standaloneInstalled",
                  "projectInstalled","upsOwner","classifiedLegacy"});
    d.node = record.at("device");
    d.generation = record.number("generation");
    require(linux_detail::sha256Hex(policy.inventory.original) == policy.fields.at("inventorySha256") &&
            d.node == site.binding.device && d.generation == policy.revision, "装机台账与本机代次不符");
    if (record.at("controlledNodes") != "none") {
        for (const auto& item : record.list("controlledNodes")) {
            auto split = item.find(':');
            require(split != std::string::npos && split && validControlledNode(item.substr(split + 1)) &&
                    site.binding.controlledNodes.emplace(item.substr(0, split), item.substr(split + 1)).second,
                    "受控登记无效");
        }
    }
    d.mode = record.at("installedMode") == "all-in-one" ? ReleaseMode::AllInOne : ReleaseMode::Unknown;
    d.role = record.at("role") == "legacy" ? Role::Legacy : Role::Unknown;
    d.classifiedLegacy = record.flag("classifiedLegacy");
    d.standaloneInstalled = record.flag("standaloneInstalled");
    d.projectInstalled = record.flag("projectInstalled");
    d.standaloneUps = record.at("upsOwner") == "standalone";
    d.monitorUps = record.at("upsOwner") == "monitor";
    require(d.standaloneUps || d.monitorUps || record.at("upsOwner") == "none", "未知 UPS 所有者");
    d.varLibStation = present(stationStatePath);
    d.etcStation = present(stationConfigPath);
    d.residualWitness = present(upsOwnerPath);
    for (auto path : {"/opt/gateway-2.0","/etc/gateway-2.0","/var/lib/gateway-2.0","/data/gateway-2.0"})
        if (present(path)) d.standaloneInstalled = true;
    for (auto path : {"/opt/modbus-gateway/bin/StationUpsGuard","/opt/modbus-gateway/bin/StationUpgradeGuard",
                      "/opt/modbus-gateway/config/station","/opt/modbus-gateway/runtime/station",
                      "/opt/modbus-gateway/bin/station-upgrade-guard","/opt/modbus-gateway/lib/libstation-witness.so"})
        if (present(path)) d.projectInstalled = true;
    for (auto path : {"/opt/modbus-gateway/bin/station_policy.py","/opt/modbus-gateway/bin/station_journal.py",
                      "/opt/modbus-gateway/bin/station-history","/opt/modbus-gateway/bin/station-event-projection",
                      "/opt/modbus-gateway/bin/station-mirror","/opt/modbus-gateway/bin/station_package.py"})
        if (present(path)) d.projectInstalled = true;
    for (auto root : {"/etc/systemd/system","/lib/systemd/system","/usr/lib/systemd/system","/run/systemd/system",
                      "/usr/local/lib/systemd/system","/etc/systemd/system.control","/run/systemd/system.control",
                      "/run/systemd/transient","/run/systemd/generator","/run/systemd/generator.early",
                      "/run/systemd/generator.late","/etc/systemd/system.attached","/run/systemd/system.attached"}) {
        struct stat info{};
        if (lstat(root, &info)) {
            requireAvailable(errno == ENOENT, "无法检查单元搜索根");
            continue;
        }
        // 只接受系统自带的 /lib 到 /usr/lib 别名，不能让搜索根指向其他目录。
        const auto real = std::filesystem::canonical(root);
        require(real == root || (std::string(root) == "/lib/systemd/system" && real == "/usr/lib/systemd/system"),
                "单元搜索根别名冲突 " + std::string(root));
        int error = 0;
        auto pinned = linux_detail::directoryAt(real.string(), false, 0, &error);
        require(error != EACCES && error != ENOTDIR && error != ELOOP, "单元搜索根不可信");
        requireAvailable(pinned && !fstat(pinned.number, &info), "无法核实单元搜索根");
        require((info.st_mode & 0500) == 0500, "单元搜索根不可信 " + std::string(root));
        for (const auto& file : std::filesystem::directory_iterator("/proc/self/fd/" + std::to_string(pinned.number))) {
            auto unit = file.path().filename().string();
            if (unit.rfind("station-", 0) == 0 || unit.rfind("gateway-station", 0) == 0)
                d.standaloneInstalled = true;
        }
        requireAvailable(std::filesystem::canonical(root) == real && linux_detail::sameFile(pinned.number,
                         linux_detail::directoryAt(real.string(), false, 0).number), "单元搜索根发生变化");
    }
    require(!site.binding.controlledNodes.count(d.node), "该实物已登记受控节点");
    checked(checkMode(d));
}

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
            !allows(endpoint.terminal, "open"))
            return Error{ErrorCode::PermissionDenied, endpoint.terminal, "未授权端子"};
        if (endpoint.generation != policy->generation(endpoint.device))
            return Error{ErrorCode::StaleManifest, endpoint.terminal, "装机记录已换代或无法复核"};
        return physical.at(endpoint.terminal);
    }
    Result<Keys> resolve(const std::string& name) const override {
        if (name.rfind("/dev/", 0) == 0) return LinuxHardwareProbe().serialKeys(name);
        if (name.rfind("gpio:", 0) == 0) return Keys{name};
        if (name == profile.network.modem) {
            auto live = LinuxHardwareProbe().scan();
            if (!live) return live.error();
            if (live.value().network.count(name))
                return Keys{"net:" + live.value().network.at(name).physical};
        }
        for (const auto& bus : profile.can) {
            if (name != bus.candidate) continue;
            auto index = if_nametoindex(name.c_str());
            auto live = LinuxHardwareProbe().scan();
            if (!live) return live.error();
            if (!index || index != if_nametoindex(name.c_str()))
                return Error{ErrorCode::ReadbackFailed, name, "暂时无法确认接口编号"};
            if (live.value().network.count(name))
                return Keys{"ifindex:" + std::to_string(index), "net:" + live.value().network.at(name).physical};
        }
        return Error{ErrorCode::MissingCapability, name, "未找到所需设备"};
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
    Result<std::unique_ptr<AccessGuard>> grant(const Endpoint& endpoint, Action action) const override {
        auto keys = approved(profile.board, endpoint);
        if (!keys) return keys.error();
        if (keys.value() != endpoint.keys)
            return Error{ErrorCode::WrongBoard, endpoint.terminal, "端子位置与授权不符"};
        const char* label = action == Action::Transmit ? "transmit" :
                            action == Action::Configure ? "configure" :
                            action == Action::Output ? "output" : nullptr;
        if (!label || !allows(endpoint.terminal, label))
            return Error{ErrorCode::PermissionDenied, endpoint.terminal, "未授权该操作"};
        return std::unique_ptr<AccessGuard>(new Grant(policy->revision, ioctlApproved(profile.board, endpoint, {})));
    }
    Result<Lock> tryAcquire(const Keys& keys, Generation generation) override {
        return locks.tryAcquire(keys, generation);
    }
};

bool validDeviceKey(const std::string& key) {
    auto split = key.find(':', 4);
    if (key.rfind("dev:", 0) != 0 || split == std::string::npos) return false;
    auto valid = [](const std::string& text) {
        unsigned value = 0;
        auto end = text.data() + text.size();
        auto result = std::from_chars(text.data(), end, value);
        return result.ec == std::errc{} && result.ptr == end && std::to_string(value) == text;
    };
    return valid(key.substr(4, split - 4)) && valid(key.substr(split + 1));
}

LinuxLine lineBinding(const Fields& fields, const DigitalLine& line) {
    const auto prefix = "line." + line.terminal + ".";
    LinuxLine result;
    if (line.backend == DigitalBackend::SysfsGpio) {
        require(fields.number(prefix + "base") <= 65535, "GPIO 起始号无效");
        result.sysfsBase = fields.number(prefix + "base");
        result.sysfsParent = fields.at(prefix + "parent");
        result.sysfsLineParent = fields.at(prefix + "lineParent");
        result.exclusiveHandover = fields.flag(prefix + "handover");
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
        require(fields.number(prefix + "lines") > 0 && fields.number(prefix + "lines") <= 65536, "GPIO 数量无效");
        result.lines = fields.number(prefix + "lines");
    }
    for (const auto& parent : {result.sysfsParent, result.sysfsLineParent})
        require(parent.empty() || linux_detail::safePath("/" + parent), "设备父路径无效");
    for (const auto& key : result.deviceKeys)
        require(validDeviceKey(key), "字符设备号格式无效");
    if (!result.path.empty()) {
        const std::string prefix = line.backend == DigitalBackend::InputKeys ? "/dev/input/event" : "/dev/gpiochip";
        require(result.path.rfind(prefix, 0) == 0 && result.path.size() > prefix.size() &&
                result.path.find_first_not_of("0123456789", prefix.size()) == std::string::npos,
                "设备节点与后端不匹配");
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
    binding.approved = fields.flag("approved");
    inventory(*policy, site);
    const auto& bytes = policy->profile.original;
    require(linux_detail::sha256Hex(bytes) == binding.profileDigest, "描述文件摘要与装机记录不符");
    site.record = {checked(parseProfile(bytes, ValidationMode::Draft)), binding.profileDigest, true};
    const auto& profile = site.record.profile;
    require(profile.commissioned, "草稿不可投运");
    Keys schema{"device","vendor","product","carrierRevision","wiringRevision","generation","profileId",
                "approved","profileSha256","inventorySha256","evidenceSource"};
    if (policy->manufacturer) schema.insert("manufacturerSha256");
    if (fields.at("evidenceSource") != "manufacturer") schema.insert("eepromBus");
    if (!profile.network.atPort.empty()) schema.insert("atKeys");
    if (!profile.network.modem.empty()) schema.insert("modem");
    auto validateKeys = [&](const std::string& key, const Keys& prefixes) {
        for (const auto& value : fields.list(key)) {
            auto split = value.find(':');
            require(split != std::string::npos && prefixes.count(value.substr(0, split)) &&
                    value.back() != ':' && value.size() <= 512 && value.find("..") == std::string::npos,
                    "物理键无效 " + key);
            if (value.rfind("dev:", 0) == 0) require(validDeviceKey(value), "串口设备号格式无效");
            if (value.rfind("ifindex:", 0) == 0)
                require(value[8] != '0' && value.find_first_not_of("0123456789", 8) == std::string::npos &&
                        (value.size() < 18 || (value.size() == 18 && value.substr(8) <= "2147483647")), "接口索引无效");
        }
    };
    if (schema.count("atKeys")) validateKeys("atKeys", {"dev","controller"});
    if (schema.count("eepromBus")) require(linux_detail::safePath("/" + fields.at("eepromBus")), "EEPROM 路径无效");
    auto endpoint = [&](const std::string& terminal, const Keys& actions) {
        if (!fields.entries.count("allow." + terminal)) return false;
        const auto granted = fields.list("allow." + terminal);
        require(granted.count("open") && (!granted.count("ioctl") || granted.count("external")),
                "缺端子打开或外接授权");
        for (const auto& action : granted) require(actions.count(action), "端子动作无效 " + action);
        schema.insert("allow." + terminal);
        schema.insert("keys." + terminal);
        for (const auto& key : fields.list("keys." + terminal))
            require(key.find(':') > 0 && key.find(':') != std::string::npos && key.back() != ':' &&
                    key.size() <= 512, "物理键格式无效");
        return true;
    };
    for (const auto& port : profile.serial) if (port.enabled) {
        schema.insert("keys." + port.terminal);
        validateKeys("keys." + port.terminal, {"dev","controller"});
        endpoint(port.terminal, {"open","configure","transmit","external","ioctl"});
    }
    for (const auto& port : profile.can)
        if (endpoint(port.terminal, {"open","transmit"})) validateKeys("keys." + port.terminal, {"ifindex","net"});
    Keys gpios;
    for (const auto& line : profile.digital) {
        Keys actions{"open"};
        if (line.writable) actions.insert("output");
        if (line.backend == DigitalBackend::SysfsGpio && line.writable) actions.insert("replace-input");
        if (!endpoint(line.terminal, actions)) continue;
        validateKeys("keys." + line.terminal, {"gpio","input"});
        auto prefix = "line." + line.terminal + ".";
        schema.insert(prefix + "gpio");
        auto gpio = fields.number(prefix + "gpio");
        require(gpio <= 65535 && gpios.insert(std::to_string(gpio)).second, "GPIO 映射重复或越界");
        if (line.backend == DigitalBackend::SysfsGpio)
            schema.insert({prefix + "base", prefix + "parent", prefix + "lineParent", prefix + "handover"});
        else {
            schema.insert({prefix + "path", prefix + "deviceKeys"});
            require(linux_detail::safePath(fields.at(prefix + "path")) &&
                    fields.at(prefix + "path").rfind("/dev/", 0) == 0, "设备路径无效");
        }
        if (line.backend == DigitalBackend::InputKeys)
            schema.insert({prefix + "parent", prefix + "inverted"});
        else schema.insert(prefix + "lines");
        lineBinding(fields, line);
    }
    fields.exact(schema);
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
    if (policy->manufacturer) {
        const auto& record = policy->manufacturer->original;
        Fields factory(record);
        factory.exact({"device","vendor","product","carrierRevision","wiringRevision","generation"});
        require(factory.number("generation") == policy->revision, "厂家台账代次不符");
        require(linux_detail::sha256Hex(record) == fields.at("manufacturerSha256") &&
                factory.at("device") == site.evidence.device, "厂家台账与芯片不匹配");
        site.evidence.manufacturer = factory.board();
    }
    require(policy->revision != 0, "装机代次无效");
    requireAvailable(policy->generation(binding.device) == policy->revision, "装机读取期间发生换代");
    return site;
}

std::string Inspection::installationFiles() const {
    auto policy = std::static_pointer_cast<const Installation>(state);
    std::string result;
    auto append = [&](const Pinned& item) {
        struct stat info{};
        require(!fstat(item.file.number, &info), "无法固定装机文件身份");
        if (!result.empty()) result += ",";
        result += item.name + ":" + std::to_string(info.st_dev) + ":" + std::to_string(info.st_ino) +
                  ":" + linux_detail::sha256Hex(item.original);
    };
    append(policy->binding);
    append(policy->profile);
    append(policy->inventory);
    if (policy->manufacturer) append(*policy->manufacturer);
    return result;
}

Detection Inspection::detectBoard() const {
    auto detection = detect(evidence, {record}, binding, state, DetectionPurpose::Startup);
    if (!detection && detection.error().code == ErrorCode::Unrecognized)
        throw BridgeError("HAL " + detection.error().reason);
    return checked(std::move(detection));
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
