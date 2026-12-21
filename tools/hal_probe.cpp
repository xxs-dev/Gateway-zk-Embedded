#include "edge_gateway/hal/linux/hardware.hpp"
#include "edge_gateway/hal/linux/storage.hpp"
#include "edge_gateway/hal/linux/system.hpp"
#include "../src/hal/linux/file.hpp"
#include "../src/maintenance_v2/v2_json.hpp"

#include <iostream>

namespace {
using namespace edge_gateway::hal;
using edge_gateway::maintenance_v2::Writer;

int failure(const std::string& reason) {
    std::cout << Writer().beginObject().fieldBool("ok", false).field("error", reason).endObject().text() << '\n';
    return 2;
}

void inventory(Writer& out, const LinuxTopology& live, const V11Nodes& nodes) {
    out.field("model", live.board.model).fieldStrings("compatible", live.board.compatible)
        .field("topology", live.board.topology).fieldInt("factCount", live.factCount)
        .fieldBool("eepromVerified", live.board.eeprom.has_value());
    out.key("serial").beginObject();
    for (const auto& [name, keys] : live.serial) out.fieldStrings(name, {keys.begin(), keys.end()});
    out.endObject().key("network").beginObject();
    for (const auto& [name, device] : live.network) {
        out.key(name).beginObject().field("controller", device.devicePath).field("physical", device.physical)
            .key("carrier");
        if (device.carrier) out.boolean(*device.carrier);
        else out.null();
        out.endObject();
    }
    out.endObject().key("gpio").beginObject();
    for (const auto& [name, chip] : live.gpio)
        out.key(name).beginObject().field("label", chip.label).field("driver", chip.driver)
            .fieldInt("lines", chip.lines).endObject();
    out.endObject().key("input").beginObject();
    for (const auto& [name, input] : live.inputs)
        out.key(name).beginObject().field("name", input.deviceName).field("driver", input.driver)
            .fieldBool("owned", input.owner == InputOwner::InputDriver).endObject();
    out.endObject().key("keyCodes").beginObject();
    for (const auto& [name, code] : nodes.keyCodes) out.fieldInt(name, code);
    out.endObject();
    auto attributes = [&](const char* group, const auto& values) {
        out.key(group).beginObject();
        for (const auto& [name, value] : values) out.field(name, value);
        out.endObject();
    };
    attributes("rtc", nodes.rtc);
    attributes("watchdog", nodes.watchdog);
    attributes("i2c", nodes.i2c);
    attributes("networkTypes", nodes.networkTypes);
    out.fieldStrings("leds", {nodes.leds.begin(), nodes.leds.end()})
        .fieldStrings("displays", {nodes.displays.begin(), nodes.displays.end()})
        .fieldStrings("backlights", {nodes.backlights.begin(), nodes.backlights.end()});
}

bool systemStatus(Writer& out) {
    constexpr auto source = "/dev/mmcblk0p5";
    // 自建内核把根卷写作 /dev/root，且未必存在同名节点。先核对真实块设备号，
    // 再允许这个挂载表别名，不能把其他分区当作 TF 根卷。
    struct stat device{}, root{};
    const bool sameDevice = !lstat(source, &device) && S_ISBLK(device.st_mode) &&
                            !stat("/", &root) && device.st_rdev == root.st_dev;
    const char* origin = source;
    auto volume = LinuxStorageBackend("/", origin).inspectVolume();
    if (!volume && sameDevice && volume.error().code == ErrorCode::WrongVolume) {
        origin = "/dev/root";
        volume = LinuxStorageBackend("/", origin).inspectVolume();
    }
    out.key("root").beginObject().field("expectedSource", source).fieldBool("sameDevice", sameDevice);
    if (volume) out.field("mountSource", origin);
    if (volume) out.field("filesystem", volume.value().filesystem).fieldInt("availableBytes", volume.value().availableBytes);
    else out.field("error", volume.error().reason);
    out.endObject();

    // 登录用户可能无权查看 chrony 套接字。服务在运行也不能当作授时成功。
    auto clock = LinuxClockBackend().sample("");
    out.key("clock").beginObject();
    if (clock) out.fieldBool("timesyncFlag", clock.value().timesyncFlag)
        .fieldBool("chronydSocketVerified", clock.value().chronydSocket)
        .fieldBool("witnessed", clock.value().witnessed(std::chrono::steady_clock::now()));
    else out.field("error", clock.error().reason);
    out.endObject();
    bool healthy = sameDevice && volume && volume.value().filesystem == "ext4" && clock;
    out.key("systemd").beginObject();
    LinuxSystemdProbe systemd;
    for (auto unit : {"chrony.service", "systemd-networkd.service", "sshd.service"}) {
        auto result = systemd.query(unit);
        out.key(unit).beginObject();
        if (result) {
            const auto& state = result.value();
            out.field("load", state.load).field("active", state.active).field("sub", state.sub)
                .field("unitFile", state.unitFile);
            healthy &= state.load == "loaded" && state.active == "active" && state.sub == "running";
        } else {
            healthy = false;
            out.field("error", result.error().reason);
        }
        out.endObject();
    }
    out.endObject();
    return healthy;
}
}

int main(int argc, char**) try {
    // 仅从标准输入接收草案，避免把用户指定的设备路径当作配置文件打开。
    if (argc != 1 || isatty(STDIN_FILENO)) return failure("用法：edge_gateway_hal_probe < draft.json");
    std::string bytes;
    if (!linux_detail::readAll(STDIN_FILENO, bytes, 1024 * 1024)) return failure("草案过大或读取失败");
    const auto profile = parseProfile(bytes, ValidationMode::Draft);
    if (!profile) return failure(profile.error().reason);
    const LinuxHardwareProbe probe;
    const auto scan = probe.scan();
    if (!scan) return failure(scan.error().reason);
    const auto nodes = probe.v11Nodes();
    const auto mismatches = v11Mismatches(profile.value(), scan.value(), nodes);
    Writer out;
    out.beginObject().field("profileId", profile.value().profileId)
        .fieldBool("commissioned", profile.value().commissioned)
        .fieldStrings("mismatches", {mismatches.begin(), mismatches.end()});
    inventory(out, scan.value(), nodes);
    const bool ok = systemStatus(out) && mismatches.empty();
    std::cout << out.fieldBool("ok", ok).endObject().text() << '\n';
    return ok ? 0 : 1;
} catch (const std::exception&) {
    return failure("无法完成只读探测");
}
