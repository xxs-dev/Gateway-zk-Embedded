#include "edge_gateway/hal/linux/hardware.hpp"
#include "file.hpp"
#include "digest.hpp"

#include <algorithm>
#include <charconv>
#include <filesystem>
#include <dirent.h>
#include <sstream>
#include <sys/sysmacros.h>

namespace edge_gateway::hal {
namespace {
namespace fs = std::filesystem;
using namespace linux_detail;

fs::path resolve(const fs::path& path, int* failure = nullptr) {
    std::error_code error;
    auto target = fs::canonical(path, error);
    if (failure && error) *failure = error.value();
    return target;
}

fs::path root(const std::string& configured, const char* standard, int* failure = nullptr) {
    const auto path = configured == "/" ? standard : configured;
    if (!directoryAt(path, configured != "/", geteuid(), failure)) return {};
    return path;
}

std::string relativeTarget(const fs::path& base, const fs::path& path, int* failure = nullptr) {
    auto target = resolve(path, failure);
    if (base.empty() || target.empty()) return {};
    const auto relative = target.lexically_relative(base);
    if (relative.empty() || *relative.begin() == ".." || relative == ".") return {};
    return relative.string();
}

// 对控制器、驱动和总线目录也核对真实目录句柄，不能只看链接末尾的名称。
std::string directoryTarget(const fs::path& base, const fs::path& path, int* failure = nullptr) {
    const auto name = relativeTarget(base, path, failure);
    if (name.empty()) return {};
    auto directory = directoryAt(base / name, true, geteuid(), failure);
    if (!directory) return {};
    File visible(open(path.c_str(), O_PATH | O_DIRECTORY | O_CLOEXEC));
    if (visible && sameFile(directory.number, visible.number)) return name;
    if (failure) *failure = visible ? ESTALE : errno;
    return {};
}

// 允许内核的类设备软链，解析后从可信根重新逐段打开。先拿路径句柄判类型，避免打开串口等设备。
File attributeFile(const fs::path& base, const fs::path& path, int* failure = nullptr) {
    auto failed = [&](int error) {
        if (failure) *failure = error;
        return File();
    };
    auto name = relativeTarget(base, path, failure);
    if (name.empty()) return File();
    auto absolute = base / name;
    auto parent = directoryAt(absolute.parent_path(), true, geteuid(), failure);
    if (!parent) return File();
    File pinned(openat(parent.number, absolute.filename().c_str(), O_PATH | O_NOFOLLOW | O_CLOEXEC));
    struct stat info{};
    if (!pinned || fstat(pinned.number, &info)) return failed(errno);
    if (!S_ISREG(info.st_mode)) return File();
    File file(open(("/proc/self/fd/" + std::to_string(pinned.number)).c_str(), O_RDONLY | O_CLOEXEC | O_NONBLOCK));
    if (!file) return failed(errno);
    auto current = directoryAt(absolute.parent_path(), true, geteuid(), failure);
    if (!current) return File();
    File visible(openat(current.number, absolute.filename().c_str(), O_PATH | O_NOFOLLOW | O_CLOEXEC));
    if (!sameFile(pinned.number, file.number) || !sameFile(parent.number, current.number) ||
        !sameFile(pinned.number, visible.number) || relativeTarget(base, path) != name) return failed(ESTALE);
    return file;
}

std::string attribute(const fs::path& base, const fs::path& path, int* failure = nullptr) {
    auto file = attributeFile(base, path, failure);
    std::string bytes;
    if (!file) return {};
    if (!readAll(file.number, bytes, 65536)) {
        if (failure) *failure = errno;
        return {};
    }
    return bytes;
}

std::string trim(std::string text) {
    const auto begin = text.find_first_not_of(" \t\r\n");
    if (begin == std::string::npos) return {};
    return text.substr(begin, text.find_last_not_of(" \t\r\n") - begin + 1);
}

std::vector<std::string> properties(const std::string& bytes) {
    if (bytes.empty() || bytes.back() != '\0') return {};
    std::vector<std::string> result;
    for (size_t begin = 0; begin < bytes.size();) {
        const auto end = bytes.find('\0', begin);
        auto item = bytes.substr(begin, end - begin);
        if (item.empty() || std::any_of(item.begin(), item.end(), [](unsigned char ch) { return ch < 32; }))
            return {};
        result.push_back(std::move(item));
        begin = end + 1;
    }
    return result;
}

std::string identity(const std::string& info) {
    std::map<std::string, std::string> fields;
    std::istringstream lines(info);
    for (std::string line; std::getline(lines, line);) {
        auto separator = line.find_first_of(":=");
        if (separator == std::string::npos) continue;
        auto key = trim(line.substr(0, separator));
        if (key != "sunxi_serial" && key != "sunxi_chipid" && key != "chipid") continue;
        auto value = trim(line.substr(separator + 1));
        if (value.compare(0, 2, "0x") == 0 || value.compare(0, 2, "0X") == 0) value.erase(0, 2);
        for (auto& ch : value) if (ch >= 'A' && ch <= 'F') ch += 'a' - 'A';
        if (value.size() < 8 || value.size() > 128 ||
            value.find_first_not_of("0123456789abcdef") != std::string::npos ||
            value.find_first_not_of('0') == std::string::npos || value.find_first_not_of('f') == std::string::npos ||
            !fields.emplace(key, value).second) return {};
    }
    for (auto key : {"sunxi_serial", "sunxi_chipid", "chipid"})
        if (fields.count(key)) return "sunxi-" + sha256Hex(std::string(key) + "=" + fields.at(key));
    return {};
}

// 约定首行为 GWID、版本、厂家、产品、底板、线束和前六项的 SHA-256，以制表符分隔。
// 自校验通过只生成诊断候选，强身份还要独立核对受保护装机记录。
std::optional<BoardId> readBoardId(const std::string& bytes) {
    const auto end = bytes.find('\n');
    if (end == std::string::npos || end > 1024) return {};
    const auto line = bytes.substr(0, end);
    auto split = line.rfind('\t');
    if (split == std::string::npos || line.substr(split + 1) != sha256Hex(line.substr(0, split))) return {};
    std::istringstream payload(line.substr(0, split));
    std::string magic, version;
    BoardId board;
    for (auto field : {&magic, &version, &board.vendor, &board.product, &board.carrierRevision, &board.wiringRevision})
        if (!std::getline(payload, *field, '\t') || !component(*field) || field->find('@') != std::string::npos)
            return {};
    if (!payload.eof() || magic != "GWID" || version != "1") return {};
    return board;
}

bool numbered(const std::string& name, const std::string& prefix) {
    return name.size() > prefix.size() && name.compare(0, prefix.size(), prefix) == 0 &&
           name.find_first_not_of("0123456789", prefix.size()) == std::string::npos;
}

Keys entries(const fs::path& directory) {
    Keys names;
    auto pinned = directoryAt(directory, true);
    if (!pinned) return {};
    std::error_code error;
    for (fs::directory_iterator entry("/proc/self/fd/" + std::to_string(pinned.number), error), end; entry != end; entry.increment(error)) {
        if (error) return {};
        names.insert(entry->path().filename().string());
    }
    return error ? Keys{} : names;
}

// 只允许类目录本身缺失。父目录不可信、无法打开或枚举中断都不能证明设备为空。
ClassDirectory readClass(const fs::path& classes, const char* name, Keys& entries) {
    using State = ClassDirectory::State;
    int failure = 0;
    auto parent = directoryAt(classes, true, geteuid(), &failure);
    if (!parent) return {State::Error, failure};
    File child(openat(parent.number, name, directoryFlags));
    if (!child) {
        int error = errno;
        return {error == ENOENT ? State::Missing : State::Error, error};
    }
    if (!trusted(child.number, geteuid(), &failure)) return {State::Error, failure};
    auto stream = fdopendir(child.number);
    if (!stream) return {State::Error, errno};
    child.number = -1;
    struct Close {
        DIR* stream;
        ~Close() { closedir(stream); }
    } close{stream};
    Keys complete;
    for (;;) {
        errno = 0;
        auto item = readdir(stream);
        if (!item) {
            if (errno) return {State::Error, errno};
            break;
        }
        std::string entry(item->d_name);
        if (entry != "." && entry != "..") complete.insert(entry);
    }
    entries.swap(complete);
    return {entries.empty() ? State::Empty : State::Present, 0};
}

std::string driver(const fs::path& sys, const fs::path& path) {
    return fs::path(directoryTarget(sys, path / "driver")).filename().string();
}

// 非必需芯片只提供诊断候选。装机要求芯片时，系统读取错误不能当作身份不匹配。
Result<void> inspectEeprom(const fs::path& sys, const std::optional<ApprovedEeprom>& approved, LinuxTopology& result) {
    const auto chip = sys / "bus/i2c/devices/6-0050";
    int failure = 0;
    auto unavailable = [&]() -> Result<void> {
        if (!approved || !failure || failure == ENOENT || failure == ENOTDIR || failure == ELOOP ||
            failure == EACCES || failure == EPERM || failure == EINVAL || failure == EFBIG) return {};
        return Error{ErrorCode::ReadbackFailed, "EEPROM", "暂时无法读取芯片身份"};
    };
    const auto bus = directoryTarget(sys, chip, &failure);
    if (bus.empty() || directoryTarget(sys, chip / "driver", &failure) != "bus/i2c/drivers/at24" ||
        relativeTarget(sys, chip / "eeprom", &failure) != bus + "/eeprom") return unavailable();
    auto file = attributeFile(sys, chip / "eeprom", &failure);
    if (!file) return unavailable();
    struct stat info{};
    if (fstat(file.number, &info)) {
        failure = errno;
        return unavailable();
    }
    std::string line;
    while (line.size() <= 1024) {
        char byte;
        const auto count = read(file.number, &byte, 1);
        if (count < 0 && errno == EINTR) continue;
        if (count != 1) {
            failure = count < 0 || line.size() < static_cast<size_t>(info.st_size) ? EIO : 0;
            return unavailable();
        }
        line += byte;
        if (byte == '\n') break;
    }
    result.eepromCandidate = readBoardId(line);
    if (!result.eepromCandidate || !approved || approved->device != result.board.device ||
        approved->busPath != bus || approved->model != "24c256" || approved->capacity != 32768 ||
        info.st_size != 32768 || !(*result.eepromCandidate == approved->board)) return {};
    if (relativeTarget(sys, chip / "name", &failure) != bus + "/name" ||
        trim(attribute(sys, chip / "name", &failure)) != approved->model ||
        directoryTarget(sys, chip, &failure) != bus) return unavailable();
    result.board.eeprom = approved->board;
    result.board.eepromSource = EvidenceSource::At24c256;
    return {};
}

bool peripherals(const fs::path& sys, LinuxTopology& result, Keys& facts) {
    for (const auto& name : entries(sys / "class/net")) {
        const auto interface = sys / "class/net" / name;
        auto target = directoryTarget(sys, interface / "device");
        if (target.empty()) continue;
        auto& network = result.network[name];
        network.devicePath = target;
        network.physical = "net-" + sha256Hex(target);
        auto carrier = trim(attribute(sys, interface / "carrier"));
        if (carrier == "1" || carrier == "0") network.carrier = carrier == "1";
        // 链路状态和接口别名变化不能改变板卡拓扑。
        facts.insert(network.physical);
    }
    Keys labels;
    for (const auto& name : entries(sys / "class/gpio")) {
        if (!numbered(name, "gpiochip")) continue;
        const auto chip = sys / "class/gpio" / name;
        auto label = trim(attribute(sys, chip / "label"));
        auto count = trim(attribute(sys, chip / "ngpio"));
        unsigned lines = 0;
        auto parsed = std::from_chars(count.data(), count.data() + count.size(), lines);
        if (parsed.ec != std::errc{} || parsed.ptr != count.data() + count.size() || !lines || label.empty()) continue;
        auto bound = driver(sys, chip / "device");
        if (!labels.insert(label).second) return false;
        if (label == "4-0021") {
            const auto parent = directoryTarget(sys, chip / "device");
            const auto actual = directoryTarget(sys, sys / "bus/i2c/devices/4-0021");
            if (parent.empty() || parent != actual || bound != "pca953x" || lines != 16 ||
                directoryTarget(sys, chip / "device/driver") != "bus/i2c/drivers/pca953x") return false;
        }
        result.gpio.emplace(name, GpioEvidence{label, bound, lines});
        facts.insert("gpio:" + label + ":" + count + ":" + bound);
    }
    for (const auto& name : entries(sys / "class/input")) {
        if (!numbered(name, "event")) continue;
        auto device = sys / "class/input" / name / "device";
        auto input = trim(attribute(sys, device / "name"));
        if (input != "din-keys" && input != "input-keys") continue;
        auto& evidence = result.inputs[name];
        evidence.deviceName = input;
        const auto target = directoryTarget(sys, device / "device/driver");
        evidence.driver = fs::path(target).filename().string();
        if (target == "bus/platform/drivers/gpio-keys") evidence.owner = InputOwner::InputDriver;
        facts.insert("input:" + input + ":" + evidence.driver);
    }
    return true;
}
}

Result<Keys> LinuxHardwareProbe::serialKeys(const std::string& path) const {
    const Error unknown{ErrorCode::Unrecognized, path, "无法核对串口设备和控制器"};
    auto dev = root(roots_.devRoot, "/dev");
    auto sys = root(roots_.sysfsRoot, "/sys");
    if (dev.empty() || sys.empty() || path.compare(0, 5, "/dev/") || !safePath(path) || !component(path.substr(5)))
        return unknown;
    const auto name = relativeTarget(dev, dev / path.substr(5));
    if (!component(name) || name.compare(0, 3, "tty")) return unknown;
    struct stat info{};
    auto directory = directoryAt(dev, true);
    File node(openat(directory.number, name.c_str(), O_PATH | O_NOFOLLOW | O_CLOEXEC));
    File visible(openat(directory.number, path.substr(5).c_str(), O_PATH | O_CLOEXEC));
    if (!node || fstat(node.number, &info) || !sameFile(node.number, visible.number) ||
        !sameFile(directory.number, directoryAt(dev, true).number) ||
        relativeTarget(dev, dev / path.substr(5)) != name) return unknown;
    unsigned majorNumber, minorNumber;
    if (S_ISCHR(info.st_mode)) {
        majorNumber = major(info.st_rdev);
        minorNumber = minor(info.st_rdev);
    } else if (S_ISREG(info.st_mode) && dev != "/dev" && roots_.simulatedDevices.count(name)) {
        std::tie(majorNumber, minorNumber) = roots_.simulatedDevices.at(name);
    } else return unknown;
    const auto number = std::to_string(majorNumber) + ":" + std::to_string(minorNumber);
    auto tty = sys / "class/tty" / name;
    auto controller = directoryTarget(sys, tty / "device");
    if (controller.empty() || trim(attribute(sys, tty / "dev")) != number) return unknown;
    Keys result{"dev:" + number, "controller:" + controller};
    if (numbered(name, "ttyAS")) result.insert("controller:uart" + name.substr(5));
    return result;
}

Result<LinuxTopology> LinuxHardwareProbe::scan() const {
    auto sys = root(roots_.sysfsRoot, "/sys");
    auto proc = root(roots_.procRoot, "/proc");
    auto dev = root(roots_.devRoot, "/dev");
    if (sys.empty() || proc.empty() || dev.empty())
        return Error{ErrorCode::Unrecognized, "roots", "缺少探测目录"};
    LinuxTopology result;
    auto& board = result.board;
    auto tree = resolve(proc / "device-tree");
    // 内核的 /proc/device-tree 通常指向 /sys/firmware/devicetree/base。
    if (tree.empty() || (directoryTarget(proc, tree).empty() && directoryTarget(sys, tree).empty()))
        return Error{ErrorCode::Unrecognized, "device-tree", "缺少设备树"};
    auto model = properties(attribute(tree, tree / "model"));
    board.compatible = properties(attribute(tree, tree / "compatible"));
    board.device = identity(attribute(sys, sys / "class/sunxi_info/sys_info"));
    if (model.size() != 1 || board.compatible.empty() || board.device.empty())
        return Error{ErrorCode::Unrecognized, "identity", "缺少完整设备树或芯片标识"};
    board.model = model.front();
    if (auto chip = inspectEeprom(sys, approved_, result); !chip) return chip.error();
    Keys facts;
    for (const auto& name : entries(dev)) {
        if (!numbered(name, "ttyAS") && !numbered(name, "ttySP")) continue;
        auto keys = serialKeys("/dev/" + name);
        if (!keys) return keys.error();
        for (const auto& key : keys.value())
            if (key.compare(0, 11, "controller:") == 0) facts.insert(key);
        result.serial.emplace(name, keys.value());
    }
    if (!peripherals(sys, result, facts) || result.serial.empty() || result.gpio.empty() || result.network.empty())
        return Error{ErrorCode::Unrecognized, "topology", "外设拓扑不完整"};
    // 定向读取外接设备，按现场键单独复核。外接设备不参与板载控制器集合的计算。
    for (const auto& path : serialTargets_) {
        auto keys = serialKeys(path);
        if (!keys) return keys.error();
        const auto inserted = result.serial.emplace(path.substr(5), keys.value());
        if (!inserted.second && inserted.first->second != keys.value())
            return Error{ErrorCode::StaleManifest, path, "采集期间串口发生变化"};
    }
    board.mappings.emplace();
    for (const auto& item : result.serial) board.mappings->serial.emplace("/dev/" + item.first, item.second);
    for (const auto& item : result.network) board.mappings->network.emplace(item.first, item.second.physical);
    result.factCount = facts.size();
    std::string topology;
    for (const auto& fact : facts) topology += std::to_string(fact.size()) + ":" + fact;
    board.topology = "linux-" + sha256Hex(topology);
    return result;
}

V11Nodes LinuxHardwareProbe::v11Nodes() const {
    V11Nodes nodes;
    int failure = 0;
    const auto sys = root(roots_.sysfsRoot, "/sys", &failure);
    if (sys.empty()) {
        nodes.drmDirectory = nodes.backlightDirectory = {ClassDirectory::State::Error, failure};
        return nodes;
    }
    const auto classes = sys / "class";
    for (const auto& name : entries(classes / "rtc"))
        if (numbered(name, "rtc")) nodes.rtc[name] = trim(attribute(sys, classes / "rtc" / name / "name"));
    for (const auto& name : entries(classes / "watchdog"))
        if (numbered(name, "watchdog")) nodes.watchdog[name] = driver(sys, classes / "watchdog" / name / "device");
    for (const auto& name : entries(classes / "net"))
        nodes.networkTypes[name] = trim(attribute(sys, classes / "net" / name / "type"));
    for (const auto& name : entries(sys / "bus/i2c/devices"))
        if (name.find("-00") != std::string::npos) nodes.i2c[name] = driver(sys, sys / "bus/i2c/devices" / name);
    nodes.leds = entries(classes / "leds");
    Keys drm;
    nodes.drmDirectory = readClass(classes, "drm", drm);
    nodes.backlightDirectory = readClass(classes, "backlight", nodes.backlights);
    for (const auto& name : drm)
        if (name.find('-') != std::string::npos) nodes.displays.insert(name);
    // 设备树每个单元是大端 32 位。只读固定的四项，不按用户给出的路径打开设备。
    for (int i = 1; i <= 4; ++i) {
        const auto key = sys / "firmware/devicetree/base/din-keys" / ("di-" + std::to_string(i));
        auto label = properties(attribute(sys, key / "label"));
        auto code = attribute(sys, key / "linux,code");
        if (label.size() != 1 || label.front() != "DI_" + std::to_string(i) || code.size() != 4) continue;
        unsigned value = 0;
        for (unsigned char byte : code) value = (value << 8) | byte;
        nodes.keyCodes.emplace(label.front(), value);
    }
    return nodes;
}

Result<BoardEvidence> LinuxHardwareProbe::inspect() const {
    auto result = scan();
    if (!result) return result.error();
    return result.value().board;
}

}
