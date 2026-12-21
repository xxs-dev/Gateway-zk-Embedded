#pragma once

#include "common.hpp"
#include "edge_gateway/hal/linux/hardware.hpp"

namespace hal_test {
// 固定两次现场记录中的设备名和串口映射。控制器路径、主次号、序列号均为模拟值。
struct Tree {
    Temporary tmp;
    fs::path sys = tmp.path / "sys", dev = tmp.path / "dev", proc = tmp.path / "proc";
    fs::path tree = proc / "device-tree", eeprom = sys / "bus/i2c/devices/6-0050/eeprom";
    LinuxProbeRoots roots{sys, dev, proc, {}};
    explicit Tree(bool legacy) {
        using namespace std::string_literals;
        put(tree / "compatible", "allwinner,t536\0arm,sun55iw6p1\0"s);
        put(tree / "model", legacy ? "SZR-EMS-E1\0"s : "TLT536-EVM HDMI\0"s);
        put(sys / "class/sunxi_info/sys_info", "sunxi_serial : 01234567ABCDEF00\n");
        for (unsigned id : {0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 11, 12, 15, 16}) {
            if (legacy && (id == 1 || id >= 15)) continue;
            auto name = "ttyAS" + std::to_string(id);
            put(dev / name, "");
            roots.simulatedDevices[name] = {240, id};
            put(sys / "class/tty" / name / "dev", "240:" + std::to_string(id) + "\n");
            linkDirectory(sys / "devices" / ("serial" + std::to_string(id)), sys / "class/tty" / name / "device");
        }
        for (int id = 0; id < (legacy ? 4 : 2); ++id) {
            auto name = (legacy ? "ens" : "eth") + std::to_string(id);
            auto controller = (id < 2 ? "mac" : "usb") + std::to_string(id);
            linkDirectory(sys / "devices" / controller, sys / "class/net" / name / "device");
            put(sys / "class/net" / name / "carrier", id == 1 ? "1\n" : "0\n");
        }
        auto gpio = sys / "class/gpio";
        put(gpio / "gpiochip0/label", "main\n");
        put(gpio / "gpiochip0/ngpio", "352\n");
        put(gpio / "gpiochip352/label", "aux\n");
        put(gpio / "gpiochip352/ngpio", "64\n");
        if (legacy) {
            unsigned index = 0;
            for (auto id : {3, 4, 5, 7, 2, 8, 9, 6, 12, 11})
                fs::create_symlink("ttyAS" + std::to_string(id), dev / ("ttySP" + std::to_string(++index)));
        } else {
            put(gpio / "gpiochip496/label", "4-0021\n");
            put(gpio / "gpiochip496/ngpio", "16\n");
            linkDirectory(sys / "bus/i2c/drivers/pca953x", sys / "bus/i2c/devices/4-0021/driver");
            linkDirectory(sys / "bus/i2c/devices/4-0021", gpio / "gpiochip496/device");
            ensureDirectory(sys / "bus/i2c/devices/2-0021");
            put(eeprom.parent_path() / "name", "24c256\n");
            linkDirectory(sys / "bus/i2c/drivers/at24", eeprom.parent_path() / "driver");
            put(eeprom, std::string(32768, '\xff'));
            put(sys / "class/input/event14/device/name", "din-keys\n");
            linkDirectory(sys / "bus/platform/drivers/gpio-keys", sys / "class/input/event14/device/device/driver");
        }
    }

    std::map<std::string, std::string> snapshot() const {
        std::map<std::string, std::string> files;
        for (auto& entry : fs::recursive_directory_iterator(tmp.path)) {
            if (!entry.is_symlink() && entry.is_regular_file()) {
                fs::permissions(entry.path(), fs::perms::owner_read);
                files[entry.path()] = get(entry.path());
            }
        }
        return files;
    }

    LinuxTopology inspect() const {
        auto before = snapshot();
        auto result = LinuxHardwareProbe(roots).scan();
        CHECK(result && before == snapshot());
        return result.value();
    }
};
}
