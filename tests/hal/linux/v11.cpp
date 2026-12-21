#include "common.hpp"
#include "edge_gateway/hal/linux/hardware.hpp"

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
