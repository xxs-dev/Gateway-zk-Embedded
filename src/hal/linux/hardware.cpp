#include "edge_gateway/hal/linux/hardware.hpp"
#include "file.hpp"
#include "digest.hpp"

#include <algorithm>
#include <charconv>
#include <deque>
#include <filesystem>
#include <dirent.h>
#include <linux/rtnetlink.h>
#include <mutex>
#include <sstream>
#include <sys/inotify.h>
#include <sys/socket.h>
#include <sys/sysmacros.h>

namespace edge_gateway::hal {
namespace {
namespace fs = std::filesystem;
using namespace linux_detail;

fs::path resolve(const fs::path& path, int* failure = nullptr) {
    std::error_code error;
    auto target = fs::canonical(path, error);
    if (failure) *failure = error.value();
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

struct DirectoryCheck {
    File target;
    bool absent = false;
    bool rejected = false;
};

// 只在首次解析时允许可选目录缺失。已解析出的目标打不开时保留系统错误号。
std::string directoryTarget(const fs::path& base, const fs::path& path, int* failure = nullptr,
                            DirectoryCheck* check = nullptr) {
    const auto name = relativeTarget(base, path, failure);
    if (name.empty()) {
        if (check) check->absent = failure && *failure == ENOENT;
        return {};
    }
    auto directory = directoryAt(base / name, true, geteuid(), failure, check ? &check->rejected : nullptr);
    if (!directory) return {};
    File visible(open(path.c_str(), O_PATH | O_DIRECTORY | O_CLOEXEC));
    if (!visible) {
        if (failure) *failure = errno;
        return {};
    }
    if (!sameFile(directory.number, visible.number, failure)) return {};
    if (check) check->target = std::move(visible);
    return name;
}

// 允许内核的类设备软链，解析后从可信根重新逐段打开。先拿路径句柄判类型，避免打开串口等设备。
File attributeFile(const fs::path& base, const fs::path& path, int* failure = nullptr,
                   bool* rejected = nullptr, bool allowMissing = false) {
    auto failed = [&](int error) {
        if (failure) *failure = error;
        return File();
    };
    auto name = relativeTarget(base, path, failure);
    if (name.empty()) {
        // 只允许属性最初就不存在，复核时消失仍是采集失败。
        if (allowMissing && failure && *failure == ENOENT) *failure = 0;
        return File();
    }
    auto absolute = base / name;
    auto parent = directoryAt(absolute.parent_path(), true, geteuid(), failure, rejected);
    if (!parent) return File();
    File pinned(openat(parent.number, absolute.filename().c_str(), O_PATH | O_NOFOLLOW | O_CLOEXEC));
    struct stat info{};
    if (!pinned || fstat(pinned.number, &info)) return failed(errno);
    if (!S_ISREG(info.st_mode)) return File();
    File file(open(("/proc/self/fd/" + std::to_string(pinned.number)).c_str(), O_RDONLY | O_CLOEXEC | O_NONBLOCK));
    if (!file) return failed(errno);
    auto current = directoryAt(absolute.parent_path(), true, geteuid(), failure, rejected);
    if (!current) return File();
    File visible(openat(current.number, absolute.filename().c_str(), O_PATH | O_NOFOLLOW | O_CLOEXEC));
    if (!visible) return failed(errno);
    if (!sameFile(pinned.number, file.number, failure) || !sameFile(parent.number, current.number, failure) ||
        !sameFile(pinned.number, visible.number, failure)) return File();
    int error = 0;
    if (relativeTarget(base, path, &error) != name) return failed(error ? error : ESTALE);
    return file;
}

std::string attribute(const fs::path& base, const fs::path& path, int* failure = nullptr,
                      bool* rejected = nullptr, bool allowMissing = false) {
    auto file = attributeFile(base, path, failure, rejected, allowMissing);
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

ClassDirectory readNames(File child, Keys& entries) {
    using State = ClassDirectory::State;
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

// 只允许类目录本身缺失。父目录不可信、无法打开或枚举中断都不能证明设备为空。
ClassDirectory readClass(const fs::path& classes, const char* name, Keys& entries, File* pinned = nullptr) {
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
    if (pinned) {
        *pinned = File(fcntl(child.number, F_DUPFD_CLOEXEC, 0));
        if (!*pinned) return {State::Error, errno};
    }
    return readNames(std::move(child), entries);
}

Error readError(const fs::path& path, int failure) {
    return {ErrorCode::ReadbackFailed, path.string(),
            "无法完整核对设备目录或属性，错误号 " + std::to_string(failure ? failure : ESTALE)};
}

std::string driver(const fs::path& sys, const fs::path& path) {
    return fs::path(directoryTarget(sys, path / "driver")).filename().string();
}

// 非必需芯片只提供诊断候选。装机要求芯片时，系统读取错误不能当作身份不匹配。
Result<void> inspectEeprom(const fs::path& sys, const std::optional<ApprovedEeprom>& approved, LinuxTopology& result) {
    const auto chip = sys / "bus/i2c/devices/6-0050";
    int failure = 0;
    bool rejected = false;
    auto unavailable = [&]() -> Result<void> {
        if (!approved || !failure || rejected || failure == EFBIG) return {};
        return readError(chip, failure);
    };
    DirectoryCheck first, driver;
    const auto bus = directoryTarget(sys, chip, &failure, &first);
    if (first.absent || first.rejected) return {};
    if (bus.empty()) return unavailable();
    const auto bound = directoryTarget(sys, chip / "driver", &failure, &driver);
    if (driver.absent || driver.rejected) return {};
    if (bound != "bus/i2c/drivers/at24") return unavailable();
    if (relativeTarget(sys, chip / "eeprom", &failure) != bus + "/eeprom")
        return failure == ENOENT ? Result<void>{} : unavailable();
    auto file = attributeFile(sys, chip / "eeprom", &failure, &rejected);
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
            failure = count < 0 ? errno : (line.size() < static_cast<size_t>(info.st_size) ? EIO : 0);
            return unavailable();
        }
        line += byte;
        if (byte == '\n') break;
    }
    result.eepromCandidate = readBoardId(line);
    if (!result.eepromCandidate || !approved || approved->device != result.board.device ||
        approved->busPath != bus || approved->model != "24c256" || approved->capacity != 32768 ||
        info.st_size != 32768 || !(*result.eepromCandidate == approved->board)) return {};
    if (relativeTarget(sys, chip / "name", &failure) != bus + "/name")
        return failure == ENOENT ? Result<void>{} : unavailable();
    if (trim(attribute(sys, chip / "name", &failure, &rejected)) != approved->model) return unavailable();
    DirectoryCheck last;
    const auto current = directoryTarget(sys, chip, &failure, &last);
    if (last.rejected) return {};
    if (current != bus || !sameFile(first.target.number, last.target.number, &failure))
        return readError(chip, failure);
    result.board.eeprom = approved->board;
    result.board.eepromSource = EvidenceSource::At24c256;
    return {};
}

// 句柄保留到整轮扫描结束，防止同名替换后旧的设备号和 inode 被重新使用。
struct NetworkDevice {
    File parent, link;
    DirectoryCheck physical;
    std::string target;
};

struct NetworkSnapshot {
    File directory, changes, links;
    Keys names;
    std::map<std::string, NetworkDevice> interfaces;
    std::map<fs::path, File> paths;
    std::mutex checking;
    std::optional<Error> failure;

    // 直接监听已固定的目录，避免按名字加监听时指向另一个同名对象。
    Result<void> watch(const File& file, const fs::path& path, bool children) const {
        const auto pinned = "/proc/self/fd/" + std::to_string(file.number);
        const unsigned entries = IN_CREATE | IN_DELETE | IN_MOVED_FROM | IN_MOVED_TO;
        const auto mask = IN_ONLYDIR | IN_MASK_ADD | IN_DELETE_SELF | IN_MOVE_SELF | (children ? entries : 0);
        if (inotify_add_watch(changes.number, pinned.c_str(), mask) < 0) return readError(path, errno);
        return {};
    }

    // 从固定的父目录打开每一项。先监听目录再找子项，移动后复原也会留下通知。
    Result<void> pin(const fs::path& path, bool children) {
        if (paths.count(path)) return {};
        const auto parent = path.parent_path();
        File item(path == "/" ? open("/", directoryFlags) :
                  openat(paths.at(parent).number, path.filename().c_str(), O_PATH | O_NOFOLLOW | O_CLOEXEC));
        struct stat info{};
        if (!item || fstat(item.number, &info)) return readError(path, errno);
        if (S_ISDIR(info.st_mode)) {
            if (auto check = watch(item, path, children); !check) return check;
        } else if (!children || !S_ISLNK(info.st_mode)) {
            return readError(path, ENOTDIR);
        }
        paths.emplace(path, std::move(item));
        return {};
    }

    // 规范路径会丢掉软链跳转前的目录和被 .. 抵消的目录。逐段保留这些对象，
    // 再与内核直接打开的可见目标比对。仿真根之外不允许作为跳转中转点。
    Result<fs::path> trace(const fs::path& sys, const fs::path& path) {
        const auto relative = path.lexically_relative(sys);
        std::deque<fs::path> pending(relative.begin(), relative.end());
        auto current = sys;
        unsigned jumps = 0;
        while (!pending.empty()) {
            auto part = pending.front();
            pending.pop_front();
            if (part.empty() || part == ".") continue;
            if (part == "..") {
                if (current == sys) return readError(path, EXDEV);
                current = current.parent_path();
                continue;
            }
            auto next = current / part;
            if (auto check = pin(next, true); !check) return check.error();
            const auto& item = paths.at(next);
            struct stat info{};
            if (fstat(item.number, &info)) return readError(next, errno);
            if (S_ISDIR(info.st_mode)) {
                current = next;
                continue;
            }
            if (++jumps > 40) return readError(next, ELOOP);
            char bytes[4096];
            const auto count = readlinkat(item.number, "", bytes, sizeof bytes);
            if (count < 0) return readError(next, errno);
            if (count == sizeof bytes) return readError(next, ENAMETOOLONG);
            fs::path target(std::string(bytes, count));
            if (target.is_absolute()) {
                target = target.lexically_relative(sys);
                if (target.empty()) return readError(next, EXDEV);
                current = sys;
            }
            pending.insert(pending.begin(), target.begin(), target.end());
        }
        return current;
    }

    Result<void> verifyPaths() const {
        for (const auto& item : paths) {
            struct stat before{}, after{};
            if (fstat(item.second.number, &before) || lstat(item.first.c_str(), &after))
                return readError(item.first, errno);
            if (before.st_dev != after.st_dev || before.st_ino != after.st_ino)
                return readError(item.first, ESTALE);
        }
        return {};
    }

    // 只重试被信号打断的读取。首次读到通知、队列溢出或读错就放弃整轮结果。
    Result<void> unchanged(const fs::path& net) const {
        char events[4096];
        ssize_t count;
        if (links) {
            do {
                count = recv(links.number, events, sizeof events, MSG_DONTWAIT);
            } while (count < 0 && errno == EINTR);
            if (count >= 0 || errno != EAGAIN) return readError(net, count < 0 ? errno : ESTALE);
        }
        do {
            count = read(changes.number, events, sizeof events);
        } while (count < 0 && errno == EINTR);
        if (count >= 0 || errno != EAGAIN) return readError(net, count < 0 ? errno : ESTALE);
        return {};
    }
};

Result<void> networkDevice(const fs::path& sys, const fs::path& interface, NetworkDevice& device,
                           NetworkSnapshot* monitor = nullptr) {
    const auto path = interface / "device";
    int failure = 0;
    fs::path traced;
    if (monitor) {
        auto parent = monitor->trace(sys, interface);
        if (!parent) return parent.error();
        traced = parent.value();
    }
    device.parent = File(open(interface.c_str(), O_PATH | O_DIRECTORY | O_CLOEXEC));
    if (!device.parent) return readError(interface, errno);
    if (monitor && !sameFile(monitor->paths.at(traced).number, device.parent.number, &failure))
        return readError(interface, failure);
    constexpr int flags = O_PATH | O_NOFOLLOW | O_CLOEXEC;
    device.link = File(openat(device.parent.number, "device", flags));
    if (!device.link && errno != ENOENT) return readError(path, errno);
    if (device.link) {
        if (monitor) {
            auto target = monitor->trace(sys, path);
            if (!target) return target.error();
            traced = target.value();
        }
        device.target = directoryTarget(sys, path, &failure, &device.physical);
        if (device.target.empty()) return readError(path, failure);
        if (monitor && (traced != sys / device.target ||
            !sameFile(monitor->paths.at(traced).number, device.physical.target.number, &failure)))
            return readError(path, failure);
    }
    File current(open(interface.c_str(), O_PATH | O_DIRECTORY | O_CLOEXEC));
    if (!current) return readError(interface, errno);
    if (!sameFile(device.parent.number, current.number, &failure)) return readError(interface, failure);
    File visible(openat(current.number, "device", flags));
    if (!visible) {
        if (device.link || errno != ENOENT) return readError(path, errno);
    } else if (!device.link || !sameFile(device.link.number, visible.number, &failure)) {
        return readError(path, failure);
    }
    return {};
}

// 再从可见路径打开类目录和每个接口。没有物理链接的接口也必须复核。
Result<void> verifyNames(const fs::path& sys, const NetworkSnapshot& snapshot) {
    const auto net = sys / "class/net";
    File directory;
    Keys current;
    auto listing = readClass(sys / "class", "net", current, &directory);
    if (listing.errorNumber) return readError(net, listing.errorNumber);
    int failure = 0;
    if (current != snapshot.names || !sameFile(snapshot.directory.number, directory.number, &failure))
        return readError(net, failure);
    return {};
}

Result<void> verifyInterfaces(const fs::path& sys, const NetworkSnapshot& snapshot) {
    const auto net = sys / "class/net";
    int failure = 0;
    for (const auto& item : snapshot.interfaces) {
        const auto path = net / item.first;
        const auto& before = item.second;
        NetworkDevice after;
        if (auto check = networkDevice(sys, path, after); !check) return check;
        if (!sameFile(before.parent.number, after.parent.number, &failure) ||
            bool(before.link) != bool(after.link) || before.target != after.target)
            return readError(path, failure);
        if (before.link && (!sameFile(before.link.number, after.link.number, &failure) ||
            !sameFile(before.physical.target.number, after.physical.target.number, &failure)))
            return readError(path / "device", failure);
    }
    return {};
}

Result<void> verifyNetwork(const fs::path& sys, const NetworkSnapshot& snapshot) {
    if (auto check = verifyNames(sys, snapshot); !check) return check;
    if (auto check = verifyInterfaces(sys, snapshot); !check) return check;
    // 处理靠后的接口时，已经核过的接口可能被换掉。整轮结束后从头核对，再查监听队列。
    if (auto check = verifyNames(sys, snapshot); !check) return check;
    if (auto check = verifyInterfaces(sys, snapshot); !check) return check;
    if (auto check = verifyNames(sys, snapshot); !check) return check;
    if (auto check = snapshot.verifyPaths(); !check) return check;
    return snapshot.unchanged(sys / "class/net");
}

Result<void> readNetwork(const fs::path& sys, NetworkSnapshot& snapshot) {
    const auto classes = sys / "class";
    const auto path = classes / "net";
    snapshot.changes = File(inotify_init1(IN_CLOEXEC | IN_NONBLOCK));
    if (!snapshot.changes) return readError(path, errno);
    // 内核增删网口不保证产生普通目录事件。真实 sysfs 还要从枚举前订阅内核的接口通知。
    if (sys == "/sys") {
        snapshot.links = File(socket(AF_NETLINK, SOCK_RAW | SOCK_CLOEXEC | SOCK_NONBLOCK, NETLINK_ROUTE));
        if (!snapshot.links) return readError(path, errno);
        sockaddr_nl address{};
        address.nl_family = AF_NETLINK;
        address.nl_groups = RTMGRP_LINK;
        if (bind(snapshot.links.number, reinterpret_cast<sockaddr*>(&address), sizeof address))
            return readError(path, errno);
    }
    // 根以上只关心目录本身，避免 /tmp 中无关文件的增删干扰隔离扫描。
    fs::path prefix;
    for (const auto& part : path) {
        prefix /= part;
        if (auto check = snapshot.pin(prefix, prefix == sys || prefix == classes || prefix == path); !check)
            return check;
    }
    auto net = readClass(classes, "net", snapshot.names, &snapshot.directory);
    if (net.errorNumber) return readError(path, net.errorNumber);
    int failure = 0;
    if (!sameFile(snapshot.paths.at(path).number, snapshot.directory.number, &failure))
        return readError(path, failure);
    for (const auto& name : snapshot.names) {
        auto check = networkDevice(sys, path / name, snapshot.interfaces[name], &snapshot);
        if (!check) return check;
    }
    return {};
}

Result<void> peripherals(const fs::path& sys, LinuxTopology& result, Keys& facts, NetworkSnapshot& snapshot) {
    const auto classes = sys / "class";
    const Error invalid{ErrorCode::Unrecognized, "gpio", "控制器标签或驱动不符"};
    Keys chips, inputs;
    if (auto check = readNetwork(sys, snapshot); !check) return check;
    for (const auto& item : snapshot.interfaces) {
        const auto& name = item.first;
        const auto& device = item.second;
        const auto interface = classes / "net" / name;
        if (!device.link) continue;
        auto& network = result.network[name];
        network.devicePath = device.target;
        network.physical = "net-" + sha256Hex(network.devicePath);
        // 未启用的接口可能不提供载波状态。它不参与物理键或拓扑摘要。
        auto carrier = trim(attribute(sys, interface / "carrier"));
        if (carrier == "1" || carrier == "0") network.carrier = carrier == "1";
        facts.insert(network.physical);
    }
    auto gpio = readClass(classes, "gpio", chips);
    if (gpio.errorNumber) return readError(classes / "gpio", gpio.errorNumber);
    Keys labels;
    for (const auto& name : chips) {
        if (!numbered(name, "gpiochip")) continue;
        const auto chip = sys / "class/gpio" / name;
        int failure = 0;
        auto label = trim(attribute(sys, chip / "label", &failure));
        if (failure) return readError(chip / "label", failure);
        auto count = trim(attribute(sys, chip / "ngpio", &failure));
        if (failure) return readError(chip / "ngpio", failure);
        unsigned lines = 0;
        auto parsed = std::from_chars(count.data(), count.data() + count.size(), lines);
        if (parsed.ec != std::errc{} || parsed.ptr != count.data() + count.size() || !lines || label.empty()) return invalid;
        DirectoryCheck driverCheck;
        const auto target = directoryTarget(sys, chip / "device/driver", &failure, &driverCheck);
        if (failure && !driverCheck.absent) return readError(chip / "device/driver", failure);
        auto bound = fs::path(target).filename().string();
        if (!labels.insert(label).second) return invalid;
        if (label == "4-0021") {
            if (failure) return readError(chip / "device/driver", failure);
            const auto parent = directoryTarget(sys, chip / "device", &failure);
            if (failure) return readError(chip / "device", failure);
            const auto actual = directoryTarget(sys, sys / "bus/i2c/devices/4-0021", &failure);
            if (failure) return readError("4-0021", failure);
            if (parent.empty() || parent != actual || lines != 16 ||
                target != "bus/i2c/drivers/pca953x") return invalid;
        }
        result.gpio.emplace(name, GpioEvidence{label, bound, lines});
        facts.insert("gpio:" + label + ":" + count + ":" + bound);
    }
    auto events = readClass(classes, "input", inputs);
    if (events.state == ClassDirectory::State::Error) return readError(classes / "input", events.errorNumber);
    for (const auto& name : inputs) {
        if (!numbered(name, "event")) continue;
        auto device = sys / "class/input" / name / "device";
        int failure = 0;
        auto input = trim(attribute(sys, device / "name", &failure));
        if (failure) return readError(device / "name", failure);
        if (input != "din-keys" && input != "input-keys") continue;
        auto& evidence = result.inputs[name];
        evidence.deviceName = input;
        DirectoryCheck driverCheck;
        const auto target = directoryTarget(sys, device / "device/driver", &failure, &driverCheck);
        if (failure && !driverCheck.absent) return readError(device / "device/driver", failure);
        evidence.driver = fs::path(target).filename().string();
        if (target == "bus/platform/drivers/gpio-keys") evidence.owner = InputOwner::InputDriver;
        facts.insert("input:" + input + ":" + evidence.driver);
    }
    return {};
}
}

Result<Keys> LinuxHardwareProbe::serialKeys(const std::string& path) const {
    const Error unknown{ErrorCode::Unrecognized, path, "无法核对串口设备和控制器"};
    int failure = 0;
    auto dev = root(roots_.devRoot, "/dev", &failure);
    if (failure) return readError("/dev", failure);
    auto sys = root(roots_.sysfsRoot, "/sys", &failure);
    if (failure) return readError("/sys", failure);
    if (dev.empty() || sys.empty() || path.compare(0, 5, "/dev/") || !safePath(path) || !component(path.substr(5)))
        return unknown;
    const auto name = relativeTarget(dev, dev / path.substr(5), &failure);
    if (failure) return readError(path, failure);
    if (!component(name) || name.compare(0, 3, "tty")) return unknown;
    struct stat info{};
    auto directory = directoryAt(dev, true, geteuid(), &failure);
    if (!directory) return readError(dev, failure);
    File node(openat(directory.number, name.c_str(), O_PATH | O_NOFOLLOW | O_CLOEXEC));
    if (!node) return readError(path, errno);
    File visible(openat(directory.number, path.substr(5).c_str(), O_PATH | O_CLOEXEC));
    if (!visible) return readError(path, errno);
    if (fstat(node.number, &info)) return readError(path, errno);
    if (!sameFile(node.number, visible.number, &failure)) return readError(path, failure);
    auto current = directoryAt(dev, true, geteuid(), &failure);
    if (!current || !sameFile(directory.number, current.number, &failure) ||
        relativeTarget(dev, dev / path.substr(5), &failure) != name) return readError(path, failure);
    unsigned majorNumber, minorNumber;
    if (S_ISCHR(info.st_mode)) {
        majorNumber = major(info.st_rdev);
        minorNumber = minor(info.st_rdev);
    } else if (S_ISREG(info.st_mode) && dev != "/dev" && roots_.simulatedDevices.count(name)) {
        std::tie(majorNumber, minorNumber) = roots_.simulatedDevices.at(name);
    } else return unknown;
    const auto number = std::to_string(majorNumber) + ":" + std::to_string(minorNumber);
    auto tty = sys / "class/tty" / name;
    auto controller = directoryTarget(sys, tty / "device", &failure);
    if (failure) return readError(tty / "device", failure);
    auto actual = trim(attribute(sys, tty / "dev", &failure));
    if (failure) return readError(tty / "dev", failure);
    if (controller.empty() || actual != number) return unknown;
    Keys result{"dev:" + number, "controller:" + controller};
    if (numbered(name, "ttyAS")) result.insert("controller:uart" + name.substr(5));
    return result;
}

Result<ResourceManager::NetworkCheck> LinuxHardwareProbe::watchNetwork() const {
    int failure = 0;
    auto sys = root(roots_.sysfsRoot, "/sys", &failure);
    if (sys.empty()) return readError("/sys", failure);
    auto snapshot = std::make_shared<NetworkSnapshot>();
    if (auto check = readNetwork(sys, *snapshot); !check) return check.error();
    return ResourceManager::NetworkCheck([sys, snapshot]() -> Result<void> {
        // 闭包可能被复制。一次失败后保留首个错误，不能因通知已被读取而让旧快照重新生效。
        std::lock_guard<std::mutex> guard(snapshot->checking);
        if (snapshot->failure) return *snapshot->failure;
        auto result = verifyNetwork(sys, *snapshot);
        if (!result) snapshot->failure = result.error();
        return result;
    });
}

Result<LinuxTopology> LinuxHardwareProbe::scan() const {
    int failure = 0;
    auto sys = root(roots_.sysfsRoot, "/sys", &failure);
    if (sys.empty()) return readError("/sys", failure);
    auto proc = root(roots_.procRoot, "/proc", &failure);
    if (proc.empty()) return readError("/proc", failure);
    auto dev = root(roots_.devRoot, "/dev", &failure);
    if (dev.empty()) return readError("/dev", failure);
    LinuxTopology result;
    auto& board = result.board;
    auto tree = resolve(proc / "device-tree", &failure);
    if (failure) return readError("device-tree", failure);
    // 先确定设备树所属的根，只做一次目录核验，避免再次打开掩盖第一次的读错。
    const auto relative = tree.lexically_relative(proc);
    const auto& base = !relative.empty() && *relative.begin() != ".." ? proc : sys;
    const auto verified = directoryTarget(base, proc / "device-tree", &failure);
    if (verified.empty() || verified != tree.lexically_relative(base).string())
        return readError("device-tree", failure);
    auto model = properties(attribute(tree, tree / "model", &failure, nullptr, true));
    if (failure) return readError(tree / "model", failure);
    board.compatible = properties(attribute(tree, tree / "compatible", &failure, nullptr, true));
    if (failure) return readError(tree / "compatible", failure);
    board.device = identity(attribute(sys, sys / "class/sunxi_info/sys_info", &failure, nullptr, true));
    if (failure) return readError("sys_info", failure);
    if (model.size() != 1 || board.compatible.empty() || board.device.empty())
        return Error{ErrorCode::Unrecognized, "identity", "缺少完整设备树或芯片标识"};
    board.model = model.front();
    if (auto chip = inspectEeprom(sys, approved_, result); !chip) return chip.error();
    Keys facts;
    Keys devices;
    auto parent = directoryAt(dev, true, geteuid(), &failure);
    if (!parent) return readError(dev, failure);
    auto listing = readNames(std::move(parent), devices);
    if (listing.errorNumber) return readError(dev, listing.errorNumber);
    for (const auto& name : devices) {
        if (!numbered(name, "ttyAS") && !numbered(name, "ttySP")) continue;
        auto keys = serialKeys("/dev/" + name);
        if (!keys) return keys.error();
        for (const auto& key : keys.value())
            if (key.compare(0, 11, "controller:") == 0) facts.insert(key);
        result.serial.emplace(name, keys.value());
    }
    NetworkSnapshot snapshot;
    if (auto complete = peripherals(sys, result, facts, snapshot); !complete) return complete.error();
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
    if (auto check = verifyNetwork(sys, snapshot); !check) return check.error();
    if (result.serial.empty() || result.gpio.empty() || result.network.empty())
        return Error{ErrorCode::Unrecognized, "topology", "外设拓扑不完整"};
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
