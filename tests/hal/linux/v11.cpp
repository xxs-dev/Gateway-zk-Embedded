#include "common.hpp"
#include "edge_gateway/hal/linux/hardware.hpp"

#include <dirent.h>
#include <cerrno>

namespace {
int openFailure = 0;
int readFailure = 0;
}
extern "C" DIR* __real_fdopendir(int);
extern "C" struct dirent* __real_readdir(DIR*);

// 只在测试指定的那一次打开或读取时注入错误，避免依赖进程是否有特权。
extern "C" DIR* __wrap_fdopendir(int fd) {
    if (openFailure && !--openFailure) {
        errno = EACCES;
        return nullptr;
    }
    return __real_fdopendir(fd);
}
extern "C" struct dirent* __wrap_readdir(DIR* stream) {
    if (readFailure && !--readFailure) {
        errno = EIO;
        return nullptr;
    }
    return __real_readdir(stream);
}

namespace hal_test {
void v11Contract() {
    Temporary root;
    auto sys = root.path / "sys";
    for (unsigned index = 0; index != 4; ++index) {
        auto number = std::to_string(index + 1);
        auto key = sys / "firmware/devicetree/base/din-keys" / ("di-" + number);
        put(key / "label", "DI_" + number + '\0');
        put(key / "linux,code", std::string{"\0\0\1", 3} + char(index));
        ensureDirectory(sys / "class/leds" / ("LED_" + number));
    }
    for (auto name : {"eth0", "eth1", "can0"})
        put(sys / "class/net" / name / "type", std::string(name) == "can0" ? "280\n" : "1\n");
    put(sys / "class/rtc/rtc0/name", "sunxi-rtc 7090000.rtc\n");
    put(sys / "class/rtc/rtc1/name", "rtc-pcf8563 6-0051\n");
    linkDirectory(sys / "bus/platform/drivers/sunxi-wdt", sys / "class/watchdog/watchdog0/device/driver");
    for (const auto& [bus, driver] : std::map<std::string, std::string>{
            {"3-0040", "htu21"}, {"4-0021", "pca953x"}, {"6-0050", "at24"}, {"6-0051", "rtc-pcf8563"}})
        linkDirectory(sys / "bus/i2c/drivers" / driver, sys / "bus/i2c/devices" / bus / "driver");
    LinuxHardwareProbe probe({sys, root.path, root.path, {}});
    auto nodes = probe.v11Nodes();
    const auto draft = parseProfile(get(fs::path(HAL_PROFILES) / "tronlong/draft.json"), ValidationMode::Draft).value();
    LinuxTopology live;
    live.board.model = "SOM-TLT536-B EMS V1.1";
    live.board.compatible = {"allwinner,t536", "arm,sun55iw6p1"};
    live.board.topology = "linux-32858fd968fe7836a46155ff3b47fbd83ed3224f81d35c510bfa97bc44590348";
    live.factCount = 25;
    for (int uart : {0, 1, 2, 3, 7, 8, 11, 15, 16}) live.serial["ttyAS" + std::to_string(uart)] = {};
    for (auto name : {"eth0", "eth1", "can0"}) live.network[name] = {};
    live.inputs["event23"] = {"din-keys", "gpio-keys", InputOwner::InputDriver};
    live.gpio["gpiochip496"] = {"4-0021", "pca953x", 16};
    CHECK(v11Mismatches(draft, live, nodes).empty());
    using State = ClassDirectory::State;
    CHECK(nodes.drmDirectory.state == State::Missing && nodes.drmDirectory.errorNumber == ENOENT);
    CHECK(nodes.backlightDirectory.state == State::Missing);
    auto drm = sys / "class/drm", backlight = sys / "class/backlight";
    ensureDirectory(drm);
    ensureDirectory(backlight);
    auto empty = probe.v11Nodes();
    CHECK(empty.drmDirectory.state == State::Empty && empty.backlightDirectory.state == State::Empty);
    CHECK(v11Mismatches(draft, live, empty).empty());
    ensureDirectory(drm / "card0-DSI-1");
    ensureDirectory(backlight / "panel");
    auto present = probe.v11Nodes();
    CHECK(present.drmDirectory.state == State::Present && present.backlightDirectory.state == State::Present);
    CHECK(v11Mismatches(draft, live, present).count("display"));
    readFailure = 2;
    auto interrupted = probe.v11Nodes();
    CHECK(!readFailure && interrupted.drmDirectory.errorNumber == EIO && interrupted.displays.empty());
    CHECK(v11Mismatches(draft, live, interrupted).count("drmDirectory"));
    fs::remove_all(drm);
    fs::remove_all(backlight);
    put(drm, "not a directory");
    ensureDirectory(backlight);
    openFailure = 1;
    auto denied = probe.v11Nodes();
    auto mismatches = v11Mismatches(draft, live, denied);
    CHECK(!openFailure && denied.backlightDirectory.errorNumber == EACCES);
    CHECK(denied.drmDirectory.errorNumber == ENOTDIR && mismatches.count("drmDirectory") &&
          mismatches.count("backlightDirectory"));
    auto changed = draft;
    std::swap(changed.serial[0].candidate, changed.serial[1].candidate);
    CHECK(v11Mismatches(changed, live, nodes).count("RS485_1"));
    live.inputs.begin()->second.owner = InputOwner::Unknown;
    live.board.topology += "0";
    live.serial.erase("ttyAS15");
    nodes.networkTypes["can0"] = "1";
    auto errors = v11Mismatches(draft, live, nodes);
    CHECK(errors.count("DI_1") && errors.count("topology") && errors.count("/dev/ttyAS15") && errors.count("can"));
    put(sys / "firmware/devicetree/base/din-keys/di-1/linux,code", "x");
    CHECK(!probe.v11Nodes().keyCodes.count("DI_1"));
}
}
