#include "edge_gateway/hal/linux/hardware.hpp"
#include "file.hpp"
#include "../../ota_query_sha256.hpp"

#include <algorithm>
#include <charconv>
#include <filesystem>
#include <sstream>
#include <sys/sysmacros.h>

namespace edge_gateway::hal {
namespace {
namespace fs = std::filesystem;
using namespace linux_detail;
using ota_query_detail::sha256Hex;

fs::path resolve(const fs::path& path) {
    std::error_code error;
    return fs::canonical(path, error);
}

fs::path root(const std::string& configured, const char* standard) {
    if (configured.empty() || configured.find('\0') != std::string::npos) return {};
    return resolve(configured == "/" ? standard : configured);
}

std::string relativeTarget(const fs::path& base, const fs::path& path) {
    auto target = resolve(path);
    if (base.empty() || target.empty()) return {};
    const auto relative = target.lexically_relative(base);
    if (relative.empty() || *relative.begin() == ".." || relative == ".") return {};
    return relative.string();
}

std::string attribute(const fs::path& base, const fs::path& path) {
    auto name = relativeTarget(base, path);
    if (name.empty()) return {};
    auto absolute = base / name;
    struct stat info{};
    if (lstat(absolute.c_str(), &info) || !S_ISREG(info.st_mode)) return {};
    File file(open(absolute.c_str(), fileFlags | O_RDONLY));
    std::string bytes;
    if (!file || !readAll(file.number, bytes, 65536)) return {};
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
// 仅检验结构和完整性。尚未批准该格式的板卡不得在描述中启用此证据源。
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
    std::error_code error;
    for (fs::directory_iterator entry(directory, error), end; entry != end; entry.increment(error)) {
        if (error) return {};
        names.insert(entry->path().filename().string());
    }
    return error ? Keys{} : names;
}

std::string driver(const fs::path& sys, const fs::path& path) {
    return fs::path(relativeTarget(sys, path / "driver")).filename().string();
}

void peripherals(const fs::path& sys, LinuxTopology& result, Keys& facts) {
    for (const auto& name : entries(sys / "class/net")) {
        const auto interface = sys / "class/net" / name;
        auto target = relativeTarget(sys, interface / "device");
        if (target.empty()) continue;
        auto& network = result.network[name];
        network.devicePath = target;
        network.physical = "net-" + sha256Hex(target);
        auto carrier = trim(attribute(sys, interface / "carrier"));
        if (carrier == "1" || carrier == "0") network.carrier = carrier == "1";
        // 链路状态和接口别名变化不能改变板卡拓扑。
        facts.insert(network.physical);
    }
    for (const auto& name : entries(sys / "class/gpio")) {
        if (!numbered(name, "gpiochip")) continue;
        const auto chip = sys / "class/gpio" / name;
        auto label = trim(attribute(sys, chip / "label"));
        auto count = trim(attribute(sys, chip / "ngpio"));
        unsigned lines = 0;
        auto parsed = std::from_chars(count.data(), count.data() + count.size(), lines);
        if (parsed.ec != std::errc{} || parsed.ptr != count.data() + count.size() || !lines || label.empty()) continue;
        auto bound = driver(sys, chip / "device");
        if (bound.empty() && label == "4-0021") bound = driver(sys, sys / "bus/i2c/devices/4-0021");
        result.gpio.emplace(name, GpioEvidence{label, bound, lines});
        facts.insert("gpio:" + label + ":" + count + ":" + bound);
    }
    for (const auto& name : entries(sys / "class/input")) {
        if (!numbered(name, "event")) continue;
        auto device = sys / "class/input" / name / "device";
        auto input = trim(attribute(sys, device / "name"));
        if (input != "din-keys" && input != "input-keys") continue;
        auto& evidence = result.inputs[name];
        evidence.driver = driver(sys, device / "device");
        evidence.owner = InputOwner::InputDriver;
        facts.insert("input:" + input + ":" + evidence.driver);
    }
}
}

Result<Keys> LinuxHardwareProbe::serialKeys(const std::string& path) const {
    const Error unknown{ErrorCode::Unrecognized, path, "无法核对串口设备和控制器"};
    auto dev = root(roots_.devRoot, "/dev");
    auto sys = root(roots_.sysfsRoot, "/sys");
    if (dev.empty() || sys.empty() || path.compare(0, 5, "/dev/") || path.find('\0') != std::string::npos)
        return unknown;
    const auto name = relativeTarget(dev, dev / path.substr(5));
    if (!component(name) || name.compare(0, 3, "tty")) return unknown;
    struct stat info{};
    if (stat((dev / name).c_str(), &info)) return unknown;
    unsigned majorNumber, minorNumber;
    if (S_ISCHR(info.st_mode)) {
        majorNumber = major(info.st_rdev);
        minorNumber = minor(info.st_rdev);
    } else if (S_ISREG(info.st_mode) && dev != "/dev" && roots_.simulatedDevices.count(name)) {
        std::tie(majorNumber, minorNumber) = roots_.simulatedDevices.at(name);
    } else return unknown;
    const auto number = std::to_string(majorNumber) + ":" + std::to_string(minorNumber);
    auto tty = sys / "class/tty" / name;
    auto controller = relativeTarget(sys, tty / "device");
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
    if (tree.empty() || (relativeTarget(proc, tree).empty() && relativeTarget(sys, tree).empty()))
        return Error{ErrorCode::Unrecognized, "device-tree", "缺少设备树"};
    auto model = properties(attribute(tree, tree / "model"));
    board.compatible = properties(attribute(tree, tree / "compatible"));
    board.device = identity(attribute(sys, sys / "class/sunxi_info/sys_info"));
    if (model.size() != 1 || board.compatible.empty() || board.device.empty())
        return Error{ErrorCode::Unrecognized, "identity", "缺少完整设备树或芯片标识"};
    board.model = model.front();
    const auto eeprom = sys / "bus/i2c/devices/6-0050";
    if (driver(sys, eeprom) == "at24") {
        board.eeprom = readBoardId(attribute(sys, eeprom / "eeprom"));
        if (board.eeprom) board.eepromSource = EvidenceSource::At24c256;
    }
    Keys facts;
    for (const auto& name : entries(dev)) {
        if (!numbered(name, "ttyAS") && !numbered(name, "ttySP")) continue;
        auto keys = serialKeys("/dev/" + name);
        if (!keys) return keys.error();
        for (const auto& key : keys.value())
            if (key.compare(0, 11, "controller:") == 0) facts.insert(key);
        result.serial.emplace(name, keys.value());
    }
    peripherals(sys, result, facts);
    if (result.serial.empty() || result.gpio.empty() || result.network.empty())
        return Error{ErrorCode::Unrecognized, "topology", "外设拓扑不完整"};
    std::string topology;
    for (const auto& fact : facts) topology += std::to_string(fact.size()) + ":" + fact;
    board.topology = "linux-" + sha256Hex(topology);
    return result;
}

Result<BoardEvidence> LinuxHardwareProbe::inspect() const {
    auto result = scan();
    if (!result) return result.error();
    return result.value().board;
}

}
