#include "common.hpp"
#include "edge_gateway/hal/linux/hardware.hpp"
#include "../../../src/hal/linux/digest.hpp"

namespace hal_test {
namespace {
using namespace std::string_literals;
using edge_gateway::hal::linux_detail::sha256Hex;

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
            linkDirectory(sys / "bus/i2c/devices/4-0021", gpio / "gpiochip496/device");
            fs::create_directories(sys / "bus/i2c/devices/2-0021");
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

// 用独立脚本从固定的 UART 清单、网口设备路径和芯片记录计算，不回填探针结果。
constexpr auto legacyTopology = "linux-7a535ba9cb581e701f1e47db2b5ad8bcf0474e73716a48bc83dcba24c0a49279";
constexpr auto customTopology = "linux-33adabb7eb6056450deaf99bb4a81284d7e15538b961d19c8534f1647e0ec9b7";

ProfileRecord legacyProfile() {
    auto profile = parseProfile(get(fs::path(HAL_FIXTURES) / "commissioned.json"), ValidationMode::Commissioned).value();
    auto draft = parseProfile(get(fs::path(HAL_PROFILES) / "zhongke/draft.json"), ValidationMode::Draft).value();
    profile.profileId = "test-legacy";
    profile.board = {draft.board.vendor, "TestProduct", "TestCarrier", "TestWiring"};
    profile.modelHint = draft.modelHint;
    profile.compatible = draft.compatible;
    profile.topology = legacyTopology;
    profile.serial.front().candidate = "/dev/ttyAS3";
    profile.network.wiredCandidates = {"ens0", "ens1"};
    profile.network.roles = {{NetworkRole::Uplink, "ens1"}, {NetworkRole::Maintenance, "ens0"}};
    profile.network.physical = {
        {"ens0", "net-4ee3c330d5b3f1e740c9c9ca76d62bcf892a5efbd24ec09cb79f010d69af5c2c"},
        {"ens1", "net-5677a05074fb386697cbb98371ebe7135b687e4cac8248a9fc80a55b1466b68b"}};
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
    CHECK(board.topology == legacyTopology);
    {
        GroupedLocale grouped;
        auto again = LinuxHardwareProbe(tree.roots).inspect().value();
        CHECK(again.device == board.device && again.topology == board.topology);
    }
    CHECK(board.model == "SZR-EMS-E1" && board.compatible.size() == 2 && scan.serial.size() == 21);
    CHECK(scan.network.size() == 4 && scan.network.at("ens1").carrier == true && scan.gpio.size() == 2);
    CHECK(!board.eeprom && !board.manufacturer && board.device == "sunxi-" + sha256Hex("sunxi_serial=01234567abcdef00"));
    auto state = std::make_shared<State>();
    auto record = legacyProfile();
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
    auto old = legacyProfile();
    auto draft = parseProfile(get(fs::path(HAL_PROFILES) / "tronlong/draft.json"), ValidationMode::Draft).value();
    CHECK(!draft.commissioned && draft.modelHint == scan.board.model);
    ProfileRecord review{draft, "draft", true};
    fails(detect(scan.board, {old, review}, {}, state), ErrorCode::Unrecognized);
    Binding legacy{scan.board.device, old.profile.profileId, old.digest, old.profile.board, 3, true, false, {}};
    fails(detect(scan.board, {old, review}, legacy, state), ErrorCode::WrongBoard);
    CHECK(scan.board.topology == customTopology);
    review.profile.topology = customTopology;
    fails(detect(scan.board, {old, review}, {}, state), ErrorCode::PendingConfirmation);
    const auto payload = "GWID\t1\tTronlong\tTestProduct\tV1.1\tTestHarness"s;
    fs::remove(tree.eeprom);
    put(tree.eeprom, payload + "\t" + sha256Hex(payload) + "\n" + std::string(120, '\xff'));
    auto candidate = tree.inspect();
    CHECK(candidate.eepromCandidate && !candidate.board.eeprom);
    review.profile.board = *candidate.eepromCandidate;
    Binding binding{scan.board.device, draft.profileId, review.digest, review.profile.board, 3, true, false, {}};
    fails(detect(candidate.board, {old, review}, binding, state), ErrorCode::MissingCapability);
    // 保持有效的旧机绑定和原包，单独改变物料板号。
    auto physical = Tree(true).inspect().board;
    physical.manufacturer = old.profile.board;
    auto known = detect(physical, {old}, legacy, state);
    CHECK(known && checkRelease(legacyPackage(known.value())));
    auto attempted = legacyPackage(known.value());
    attempted.material.board = review.profile.board;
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
    auto old = legacyProfile();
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
    const std::vector<unsigned> expected{3, 4, 5, 7, 2, 8, 9, 6, 12, 11};
    for (size_t index = 0; index < expected.size(); ++index) {
        auto id = std::to_string(expected[index]);
        const Keys physical{"controller:devices/serial" + id, "controller:uart" + id, "dev:240:" + id};
        CHECK(serial.at("ttySP" + std::to_string(index + 1)) == physical);
    }
    CHECK(serial.at("ttySP1") == serial.at("ttyAS3") && serial.at("ttySP1").count("dev:240:3"));
    CHECK(serial.at("ttySP9") == serial.at("ttyAS12") && serial.at("ttySP10") == serial.at("ttyAS11"));
    linkDirectory(tree.sys / "devices/mac1", tree.sys / "class/net/alias/device");
    auto next = tree.inspect();
    CHECK(next.network.at("ens1").physical == next.network.at("alias").physical);
    CHECK(next.network.at("ens0").physical != next.network.at("alias").physical);
    auto profile = legacyProfile().profile;
    profile.network.physical["ens0"] = next.network.at("ens1").physical;
    profile.network.physical["ens1"] = next.network.at("ens0").physical;
    CHECK(validate(profile, ValidationMode::Commissioned));
    profile.network.physical["ens1"] = next.network.at("alias").physical;
    fails(validate(profile, ValidationMode::Commissioned), ErrorCode::InvalidProfile);
    CHECK(before.board.topology == next.board.topology);
    fs::create_symlink(tree.proc / "device-tree/model", tree.dev / "escape");
    CHECK(!LinuxHardwareProbe(tree.roots).serialKeys("/dev/escape"));
    fs::remove(tree.sys / "class/tty/ttyAS3/dev");
    CHECK(!LinuxHardwareProbe(tree.roots).scan());
}

void eepromOrigin() {
    Tree tree(false);
    const auto device = LinuxHardwareProbe(tree.roots).inspect().value().device;
    ApprovedEeprom trusted{device, "bus/i2c/devices/6-0050", "24c256", 32768,
                            {"Tronlong", "Other", "V1.1", "Harness"}};
    auto writeBoard = [&](const std::string& product, size_t capacity) {
        auto payload = "GWID\t1\tTronlong\t" + product + "\tV1.1\tHarness";
        auto bytes = payload + "\t" + sha256Hex(payload) + "\n";
        bytes.resize(capacity, '\xff');
        put(tree.eeprom, bytes);
    };
    LinuxHardwareProbe probe(tree.roots, trusted);
    writeBoard("Other", 256);
    CHECK(!probe.inspect().value().eeprom);
    writeBoard("Other", 32768);
    put(tree.eeprom.parent_path() / "name", "24c02\n");
    CHECK(!probe.inspect().value().eeprom);
    put(tree.eeprom.parent_path() / "name", "24c256\n");
    auto wrong = trusted;
    wrong.busPath = "bus/i2c/devices/0-0050";
    CHECK(!LinuxHardwareProbe(tree.roots, wrong).inspect().value().eeprom);
    writeBoard("Forged", 32768);
    CHECK(!probe.inspect().value().eeprom);
    writeBoard("Other", 32768);
    auto weak = LinuxHardwareProbe(tree.roots).scan().value();
    CHECK(weak.eepromCandidate && !weak.board.eeprom);
    auto strong = probe.inspect().value();
    CHECK(strong.eeprom && strong.eepromSource == EvidenceSource::At24c256);
    auto record = legacyProfile();
    auto& profile = record.profile;
    profile.board = trusted.board;
    profile.modelHint = "TLT536-EVM HDMI";
    profile.topology = customTopology;
    profile.sources.insert(EvidenceSource::At24c256);
    profile.digital.clear();
    profile.serial.clear();
    profile.network.wiredCandidates = {"eth0", "eth1"};
    profile.network.roles = {{NetworkRole::Uplink, "eth1"}, {NetworkRole::Maintenance, "eth0"}};
    const auto expected = profile.network.physical;
    profile.network.physical = {{"eth0", expected.at("ens0")}, {"eth1", expected.at("ens1")}};
    auto other = record;
    other.profile.board.product = "Alternative";
    other.profile.profileId = "another";
    auto state = std::make_shared<State>();
    Binding binding{device, profile.profileId, record.digest, profile.board, 3, true, false, {}};
    fails(detect(weak.board, {record, other}, binding, state), ErrorCode::Ambiguous);
    auto identified = detect(strong, {record, other}, binding, state);
    CHECK(identified && identified.value().strongIdentity());
    put(tree.eeprom, std::string(32768, 'A'));
    CHECK(!probe.scan().value().eepromCandidate);
}

void hardwarePaths() {
    Tree tree(true);
    LinuxHardwareProbe probe(tree.roots);
    fs::create_symlink("ttySP12", tree.dev / "ttySP11");
    fs::create_symlink("ttySP11", tree.dev / "ttySP12");
    for (auto path : {"/dev/../dev/ttyAS3", "/dev//dev/ttyAS3", "/dev/./ttyAS3", "/dev/ttySP11"})
        CHECK(!probe.serialKeys(path));
    fs::remove(tree.dev / "ttySP11");
    fs::remove(tree.dev / "ttySP12");
    fs::rename(tree.tree, tree.sys / "firmware");
    fs::create_directory_symlink(tree.sys / "firmware", tree.tree);
    CHECK(probe.inspect());
    // 恰在路径句柄转为只读句柄前换掉父目录，即使新旧文件内容相同也应拒绝。
    beforeAttributeOpen = [&] {
        fs::rename(tree.sys / "firmware", tree.sys / "saved");
        fs::copy(tree.sys / "saved", tree.sys / "firmware", fs::copy_options::recursive);
    };
    CHECK(!probe.inspect() && !beforeAttributeOpen);
    CHECK(probe.inspect());
    auto parent = tree.sys / "class/sunxi_info";
    auto outside = tree.tmp.path / "copied";
    fs::rename(parent, outside);
    fs::create_directory_symlink(outside, parent);
    CHECK(!probe.inspect());
    auto bad = tree.roots;
    bad.devRoot = tree.tmp.path / "dev-link";
    fs::create_directory_symlink(tree.dev, bad.devRoot);
    CHECK(!LinuxHardwareProbe(bad).serialKeys("/dev/ttyAS3"));
}

void inputOwnership() {
    Tree tree(false);
    LinuxHardwareProbe probe(tree.roots);
    auto input = tree.sys / "class/input/event14/device/device/driver";
    auto keys = probe.scan().value().inputs.at("event14");
    CHECK(keys.deviceName == "din-keys" && keys.driver == "gpio-keys" && keys.owner == InputOwner::InputDriver);
    fs::remove(input);
    CHECK(probe.scan().value().inputs.at("event14").owner == InputOwner::Unknown);
    linkDirectory(tree.sys / "bus/platform/drivers/not-keys", input);
    CHECK(probe.scan().value().inputs.at("event14").owner == InputOwner::Unknown);
    fs::remove(input);
    linkDirectory(tree.sys / "fake/gpio-keys", input);
    CHECK(probe.scan().value().inputs.at("event14").owner == InputOwner::Unknown);
    auto chip = tree.sys / "class/gpio/gpiochip496/device";
    fs::remove(chip);
    CHECK(!probe.scan());
    linkDirectory(tree.sys / "bus/i2c/devices/2-0021", chip);
    CHECK(!probe.scan());
    fs::remove(chip);
    linkDirectory(tree.sys / "bus/i2c/devices/4-0021", chip);
    fs::remove(chip / "driver");
    linkDirectory(tree.sys / "fake/pca953x", chip / "driver");
    CHECK(!probe.scan());
    fs::remove(chip / "driver");
    linkDirectory(tree.sys / "bus/i2c/drivers/pca953x", chip / "driver");
    CHECK(probe.scan());
    put(tree.sys / "class/gpio/gpiochip0/label", "4-0021");
    CHECK(!probe.scan());
}

struct SampleSource : ReleaseSource {
    LinuxHardwareProbe probe;
    ReleaseSample sampleData;
    std::function<void()> duringPrepare;
    int changes = 0;
    explicit SampleSource(const LinuxProbeRoots& roots) : probe(roots) {}
    Result<CommittedChange> lookup(const ChangeKey&) const override {
        return Error{ErrorCode::Unrecognized, "history", "无提交"};
    }
    Result<ReleaseSample> read() {
        auto board = probe.inspect();
        if (!board) return board.error();
        sampleData.evidence = board.value();
        sampleData.evidence.manufacturer = sampleData.binding.board;
        return sampleData;
    }
    Result<ReleaseSample> sample(const LockHandle&) override {
        ++sampleData.sequence;
        return read();
    }
    struct Pending : PreparedChange {
        SampleSource& source;
        explicit Pending(SampleSource& owner) : source(owner) {}
        Result<ReleaseSample> resampleExclusive() override { return source.read(); }
        Result<CommitReceipt> commitOnce(const ChangeIdentity&) override {
            ++source.changes;
            return CommitReceipt{CommitOutcome::AppliedFirst, {1, std::chrono::system_clock::now()}};
        }
    };
    Result<std::unique_ptr<PreparedChange>> prepare(const LockHandle&, const ProtectedMaterial&, std::uint64_t) override {
        duringPrepare();
        return std::unique_ptr<PreparedChange>(new Pending(*this));
    }
};

void frozenPorts() {
    struct Audit : ReleaseJournal {
        void append(const ReleaseEvent&) override {}
    } journal;
    for (int scenario = 0; scenario < 5; ++scenario) {
        Tree tree(true);
        SampleSource source(tree.roots);
        auto& sample = source.sampleData;
        auto record = legacyProfile();
        // 清单直接使用 SP，改指后仍能解析到真串口，必须比较首次采样时冻结的底层键。
        record.profile.serial.front().candidate = "/dev/ttySP1";
        record.profile.serial.front().aliases.clear();
        sample.records = {record};
        sample.revision = 1;
        auto board = tree.inspect().board;
        board.manufacturer = record.profile.board;
        sample.binding = {board.device, record.profile.profileId, record.digest, record.profile.board, 3, true, false, {}};
        auto detected = detect(board, sample.records, sample.binding, std::make_shared<State>());
        CHECK(detected);
        sample.request = legacyPackage(detected.value());
        Locks locks;
        auto ticket = ReleaseTicket::begin(sample.request, locks, journal, source);
        CHECK(ticket);
        source.duringPrepare = [&] {
            if (scenario < 2) {
                fs::remove(tree.dev / "ttySP1");
                fs::create_symlink("ttyAS4", tree.dev / "ttySP1");
                if (scenario == 1) {
                    fs::remove(tree.dev / "ttySP2");
                    fs::create_symlink("ttyAS3", tree.dev / "ttySP2");
                }
            } else if (scenario == 2) {
                auto net = tree.sys / "class/net";
                fs::rename(net / "ens0", net / "saved");
                fs::rename(net / "ens1", net / "ens0");
                fs::rename(net / "saved", net / "ens1");
            } else if (scenario == 3) {
                linkDirectory(tree.sys / "devices/mac1", tree.sys / "class/net/extra/device");
                fs::create_symlink("ttyAS4", tree.dev / "ttySP20");
                fs::remove(tree.sys / "class/net/ens1/carrier");
                put(tree.sys / "class/net/ens1/carrier", "0\n");
            } else {
                source.probe = LinuxHardwareProbe([&] {
                    auto roots = tree.roots;
                    roots.simulatedDevices["ttyAS3"] = {241, 3};
                    return roots;
                }());
                fs::remove(tree.sys / "class/tty/ttyAS3/dev");
                put(tree.sys / "class/tty/ttyAS3/dev", "241:3\n");
            }
        };
        auto applied = ticket.value().applyFirst();
        if (scenario == 3) CHECK(applied && source.changes == 1);
        else {
            fails(applied, ErrorCode::StaleManifest);
            CHECK(source.changes == 0);
        }
    }
}
}

Cases hardwareTests() {
    return {{"frozen_ports", frozenPorts}, {"eeprom_origin", eepromOrigin}, {"hardware_paths", hardwarePaths},
            {"input_ownership", inputOwnership}, {"zhongke_22_6", zhongke}, {"com26_v11", com26}, {"invalid_identity", invalidIdentity}, {"aliases", aliases}};
}
}
