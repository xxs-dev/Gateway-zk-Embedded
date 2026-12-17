#include "common.hpp"
#include "edge_gateway/hal/linux/hardware.hpp"
#include "../../../src/ota_query_sha256.hpp"

namespace hal_test {
namespace {
using namespace std::string_literals;
using edge_gateway::ota_query_detail::sha256Hex;

void linkDirectory(const fs::path& target, const fs::path& link) {
    fs::create_directories(target);
    fs::create_directories(link.parent_path());
    fs::create_directory_symlink(target, link);
}

// 固定两次现场记录中的设备名和串口映射。控制器路径、主次号、序列号均为模拟值。
struct Tree {
    Temporary tmp;
    fs::path sys = tmp.path / "sys", dev = tmp.path / "dev", proc = tmp.path / "proc";
    fs::path tree = proc / "device-tree", eeprom = sys / "bus/i2c/devices/6-0050/eeprom";
    LinuxProbeRoots roots{sys, dev, proc, {}};
    explicit Tree(bool legacy) {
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
            fs::create_directories(sys / "bus/i2c/devices/2-0021");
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

ProfileRecord legacyProfile(const BoardEvidence& evidence) {
    auto profile = parseProfile(get(fs::path(HAL_FIXTURES) / "commissioned.json"), ValidationMode::Commissioned).value();
    auto draft = parseProfile(get(fs::path(HAL_PROFILES) / "zhongke/draft.json"), ValidationMode::Draft).value();
    profile.profileId = "test-legacy";
    profile.board = {draft.board.vendor, "TestProduct", "TestCarrier", "TestWiring"};
    profile.modelHint = draft.modelHint;
    profile.compatible = draft.compatible;
    profile.topology = evidence.topology;
    profile.sources = draft.sources;
    return {profile, "test-profile-digest", true};
}

ReleaseRequest legacyPackage(const Detection& detected) {
    ReleaseRequest request;
    request.detected = detected;
    request.deployment = deployment(ReleaseMode::AllInOne);
    request.deployment.node = detected.device;
    request.installedMode = ReleaseMode::AllInOne;
    request.task = "task";
    request.entry = Entry::LegacyUpdater;
    request.trustedEntry = request.privilegedChannelBlocked = request.preservesGuard = true;
    request.legacyInventoryApproved = true;
    auto& approval = request.approval;
    approval.device = detected.device;
    approval.board = detected.board;
    approval.stage = request.stage = Stage::OtaUpdate;
    approval.mode = request.installedMode;
    approval.role = Role::Legacy;
    approval.generation = detected.generation;
    approval.approvalId = "approved";
    approval.profileDigest = detected.digest;
    approval.layout = request.layout = "layout";
    approval.source = request.running = {"1", 1};
    approval.target = request.material.target = {"2", 2};
    approval.packageDigest = request.material.digest = "original";
    approval.originalLegacyPackage = approval.independent = approval.trusted = true;
    request.material.protectedHandle = std::make_shared<ProtectedMaterial>();
    request.material.signatureVerified = true;
    return request;
}

void zhongke() {
    CHECK(sha256Hex("abc") == "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad");
    Tree tree(true);
    auto scan = tree.inspect();
    auto& board = scan.board;
    CHECK(board.model == "SZR-EMS-E1" && board.compatible.size() == 2 && scan.serial.size() == 21);
    CHECK(scan.network.size() == 4 && scan.network.at("ens1").carrier == true && scan.gpio.size() == 2);
    CHECK(!board.eeprom && !board.manufacturer && board.device == "sunxi-" + sha256Hex("sunxi_serial=01234567abcdef00"));
    auto state = std::make_shared<State>();
    auto record = legacyProfile(board);
    Binding binding{board.device, record.profile.profileId, record.digest, record.profile.board, 3, true, false, {}};
    fails(detect(board, {record}, {}, state), ErrorCode::PendingConfirmation);
    auto weak = detect(board, {record}, binding, state);
    CHECK(weak && weak.value().board.vendor == "Zhongke");
    fails(checkRelease(legacyPackage(weak.value())), ErrorCode::PermissionDenied);
    // 单独模拟已核实的出厂证据。设备树本身不能放行无板型旧包。
    board.manufacturer = record.profile.board;
    auto strong = detect(board, {record}, binding, state);
    CHECK(strong && checkRelease(legacyPackage(strong.value())));
    auto wrong = legacyPackage(strong.value());
    wrong.approval.board.vendor = "Tronlong";
    fails(checkRelease(wrong), ErrorCode::WrongBoard);
}

void com26() {
    Tree tree(false);
    auto scan = tree.inspect();
    CHECK(scan.board.model == "TLT536-EVM HDMI" && scan.serial.size() == 14 && !scan.board.eeprom);
    CHECK(scan.gpio.at("gpiochip496").driver == "pca953x" && scan.gpio.at("gpiochip496").label == "4-0021");
    CHECK(scan.inputs.at("event14").owner == InputOwner::InputDriver && scan.network.at("eth0").carrier == false);
    CHECK(scan.serial.at("ttyAS16").count("controller:uart16"));
    auto state = std::make_shared<State>();
    auto old = legacyProfile(Tree(true).inspect().board);
    auto draft = parseProfile(get(fs::path(HAL_PROFILES) / "tronlong/draft.json"), ValidationMode::Draft).value();
    CHECK(!draft.commissioned && draft.modelHint == scan.board.model);
    ProfileRecord review{draft, "draft", true};
    fails(detect(scan.board, {old, review}, {}, state), ErrorCode::Unrecognized);
    Binding legacy{scan.board.device, old.profile.profileId, old.digest, old.profile.board, 3, true, false, {}};
    fails(detect(scan.board, {old, review}, legacy, state), ErrorCode::WrongBoard);
    review.profile.topology = scan.board.topology;
    fails(detect(scan.board, {old, review}, {}, state), ErrorCode::PendingConfirmation);
    const auto payload = "GWID\t1\tTronlong\tTestProduct\tV1.1\tTestHarness"s;
    fs::remove(tree.eeprom);
    put(tree.eeprom, payload + "\t" + sha256Hex(payload) + "\n" + std::string(120, '\xff'));
    auto identified = tree.inspect().board;
    CHECK(identified.eeprom && identified.eepromSource == EvidenceSource::At24c256);
    review.profile.board = *identified.eeprom;
    fails(detect(identified, {old, review}, {}, state), ErrorCode::MissingCapability);
    auto attempted = legacyPackage(Detection{});
    attempted.detected.device = identified.device;
    attempted.detected.board = *identified.eeprom;
    attempted.detected.profileId = review.profile.profileId;
    fails(checkRelease(attempted), ErrorCode::WrongBoard);
}

void invalidIdentity() {
    Tree tree(false);
    LinuxHardwareProbe probe(tree.roots);
    for (std::string header : {"WRONG\t1", "GWID\t2", "GWID\t1"}) {
        auto payload = header + "\tTronlong\tProduct\tV1.1\tWire";
        put(tree.eeprom, payload + "\t" + sha256Hex(payload + (header == "GWID\t1" ? "!" : "")) + "\n");
        CHECK(!probe.inspect().value().eeprom);
    }
    auto old = legacyProfile(Tree(true).inspect().board);
    auto info = tree.sys / "class/sunxi_info/sys_info";
    put(info, "sunxi_chipid = 0xABCD1234\n");
    CHECK(probe.inspect().value().device == "sunxi-" + sha256Hex("sunxi_chipid=abcd1234"));
    put(info, "sunxi_serial: 00000000\n");
    fails(probe.inspect(), ErrorCode::Unrecognized);
    put(info, "sunxi_serial: 12345678\n");
    put(tree.tree / "model", "unknown\0"s);
    fails(detect(probe.inspect().value(), {old}, {}, std::make_shared<State>()), ErrorCode::Unrecognized);
    put(tree.tree / "compatible", "allwinner,t536");
    fails(probe.inspect(), ErrorCode::Unrecognized);
    fs::remove(tree.tree / "model");
    fails(probe.inspect(), ErrorCode::Unrecognized);
}

void aliases() {
    Tree tree(true);
    auto before = tree.inspect();
    auto& serial = before.serial;
    CHECK(serial.at("ttySP1") == serial.at("ttyAS3") && serial.at("ttySP1").count("dev:240:3"));
    CHECK(serial.at("ttySP9") == serial.at("ttyAS12") && serial.at("ttySP10") == serial.at("ttyAS11"));
    linkDirectory(tree.sys / "devices/mac1", tree.sys / "class/net/alias/device");
    auto next = tree.inspect();
    CHECK(next.network.at("ens1").physical == next.network.at("alias").physical);
    CHECK(next.network.at("ens0").physical != next.network.at("alias").physical);
    auto profile = legacyProfile(next.board).profile;
    profile.network.physical["eth0"] = next.network.at("ens1").physical;
    profile.network.physical["eth1"] = next.network.at("ens0").physical;
    CHECK(validate(profile, ValidationMode::Commissioned));
    profile.network.physical["eth1"] = next.network.at("alias").physical;
    fails(validate(profile, ValidationMode::Commissioned), ErrorCode::InvalidProfile);
    CHECK(before.board.topology == next.board.topology);
    fs::create_symlink(tree.proc / "device-tree/model", tree.dev / "escape");
    CHECK(!LinuxHardwareProbe(tree.roots).serialKeys("/dev/escape"));
    fs::remove(tree.sys / "class/tty/ttyAS3/dev");
    CHECK(!LinuxHardwareProbe(tree.roots).scan());
}
}

Cases hardwareTests() {
    return {{"zhongke_22_6", zhongke}, {"com26_v11", com26}, {"invalid_identity", invalidIdentity}, {"aliases", aliases}};
}
}
