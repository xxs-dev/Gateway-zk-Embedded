#include "edge_gateway/station_dual_lan.hpp"
#include <atomic>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <stdexcept>
#include <thread>
#include <unistd.h>
using namespace edge_gateway;
namespace fs = std::filesystem;
void check(bool b, const char *msg) {
    if (!b)
        throw std::runtime_error(msg);
}
int main(int argc, char **argv) {
    char dir[] = "/tmp/station-lan-XXXXXX";
    check(mkdtemp(dir), "fixture");
    struct Clean {
        fs::path path;
        ~Clean() { fs::remove_all(path); }
    } clean{dir};
    DualLanConfig c;
    c.members[0] = {"lanA", "switchA", "feedA", "192.0.2.1/24", "192.0.2.2"};
    c.members[1] = {"lanB", "switchB", "feedB", "198.51.100.1/24", "198.51.100.2"};
    if (argc == 2) { // read-only real Linux inventory; fixture caller owns the namespace and changes its links
        auto o = readLinuxDualLan(c, {});
        auto h = StationDualLan(c).observe(o, 1);
        check(!h.allowNewCommands && h.dataStale && std::string(name(h.reason)) == argv[1],
              "live kernel denial");
        return 0;
    }
    check(validDualLanConfig(c), "approved independent A/B");
    auto bad = c;
    bad.members[1].addressCidr = "192.0.2.7/25";
    bad.members[1].peer = "192.0.2.8";
    check(!validDualLanConfig(bad), "overlapping address domains");
    bad = c;
    bad.members[1].powerDomain = "feedA";
    check(!validDualLanConfig(bad), "shared power");
    std::string route4 = "[]", route6 = "[]";
    bool blackhole = false, sw = true;
    LinuxLanReadout io;
    io.wiredGigabit = [](const std::string &) { return true; };
    io.netClass = dir;
    io.readIpJson = [&](const std::vector<std::string> &a) {
        if (a[1] == "route")
            return a[0] == "-4" ? route4 : route6;
        return std::string("[{\"ifname\":\"") + a.back() + "\",\"addr_info\":[{\"prefixlen\":24,\"local\":\"" +
               (a.back() == "lanB" ? "198.51.100.1" : "192.0.2.1") + "\"}]}]";
    };
    auto evidence = [&](const LanMember &m) {
        return LanBusinessSample{m.interface != "lanA" || sw, m.interface != "lanA" || !blackhole,
                                 m.interface == "lanA" && blackhole ? 1000 : 12, 8};
    };
    for (auto &m : c.members) {
        auto path = clean.path / m.interface;
        fs::create_directories(path / "device");
        std::ofstream(path / "type") << 1;
        std::ofstream(path / "carrier") << 1;
    }
    StationDualLan independent(c);
    auto poll = [&](auto &mode, unsigned t) { return mode.observe(readLinuxDualLan(c, evidence, io), t); };
    auto h = poll(independent, 1);
    check(h.state == LanState::Healthy && h.active == LanPath::A && h.physicallyIndependentDomains &&
              h.links[0].latencyMs == 8 && h.links[1].lossPermille == 12,
          "both wired paths measured");
    DualLanDeduplicator dedup(7);
    check(dedup.consumeTransaction(7, "fixed-id") && dedup.commitSample(7, "source", 3, 42),
          "first A delivery");
    blackhole = true;
    h = poll(independent, 10);
    check(h.state == LanState::DegradedSinglePath && h.links[0].carrier &&
              h.reason == LanReason::BusinessBlackhole && h.active == LanPath::B && h.lastSwitchMonoMs == 10 &&
              h.switches == 1,
          "carrier-up blackhole switches");
    check(!dedup.consumeTransaction(7, "fixed-id") && !dedup.commitSample(7, "source", 3, 42),
          "B same txn and sample not replayed");
    std::ofstream(clean.path / "lanB/carrier") << 0;
    h = poll(independent, 11);
    check(!h.allowNewCommands && h.dataStale && h.active == LanPath::None, "both paths lost");
    auto both = readLinuxDualLan(c, evidence, io);
    auto unplugged = both;
    unplugged.links[0].carrier = unplugged.links[1].carrier = false;
    auto dark = independent.observe(unplugged, 12);
    check(dark.reason == LanReason::BothPathsLost && !dark.allowNewCommands && dark.dataStale,
          "both cables unplugged");
    both.links[1].carrier = true;
    both.links[1].switchPath = true;
    check(independent.observe(both, 12).reason == LanReason::BothPathsLost, "dual business blackhole");
    fs::create_directories(clean.path / "br0/bridge");
    fs::create_directory_symlink("../br0", clean.path / "lanA/upper_br0");
    h = poll(independent, 13);
    check(!h.allowNewCommands && h.reason == LanReason::Bridged, "actual sysfs upper bridge rejected");
    fs::remove(clean.path / "lanA/upper_br0");
    route6 = R"([{"dst":"default","dev":"wwan0","gateway":"2001:db8::1","table":42}])";
    h = poll(independent, 14);
    check(h.reason == LanReason::ForbiddenDefault && !h.allowNewCommands, "non-main IPv6 default denied");
    route6 = "[]";
    c.allowedDefaults = {{"lanA", "192.0.2.254"}};
    route4 = R"([{"dst":"default","dev":"lanA","gateway":"192.0.2.253"}])";
    check(readLinuxDualLan(c, evidence, io).forbiddenDefault, "unapproved next hop on approved device");
    route4 = "[]";
    c.allowedDefaults.clear();
    c.mode = LanMode::ActiveBackupBonding;
    c.bond = "bond0";
    c.members[1].addressCidr = c.members[0].addressCidr;
    c.members[1].peer = c.members[0].peer;
    blackhole = false;
    auto bond = clean.path / "bond0/bonding";
    fs::create_directories(bond);
    std::ofstream(bond / "slaves") << "lanA lanB";
    std::ofstream(bond / "mode") << "active-backup 1";
    std::ofstream(bond / "active_slave") << "lanA";
    for (auto &m : c.members) {
        fs::create_directory_symlink("../bond0", clean.path / m.interface / "master");
        std::ofstream(clean.path / m.interface / "carrier") << 1;
    }
    StationDualLan bonding(c);
    h = poll(bonding, 15);
    check(h.state == LanState::Healthy && !h.physicallyIndependentDomains, "bond is a shared L2 domain");
    std::ofstream(clean.path / "lanA/carrier") << 0;
    check(poll(bonding, 16).reason == LanReason::BondNotSwitched, "never invent kernel failover");
    std::ofstream(bond / "active_slave") << "lanB";
    h = poll(bonding, 17);
    check(h.reason == LanReason::CarrierLost && h.active == LanPath::B && h.allowNewCommands,
          "bond unplug and kernel takeover");
    std::ofstream(clean.path / "lanA/carrier") << 1;
    sw = false;
    h = poll(bonding, 18);
    check(h.reason == LanReason::SwitchLost && h.state == LanState::DegradedSinglePath && h.switches == 1,
          "switch loss distinct from unplug");
    std::atomic<int> consumed{0};
    auto race = [&] {
        if (dedup.consumeTransaction(7, "race"))
            ++consumed;
    };
    std::thread a(race), b(race);
    a.join();
    b.join();
    check(consumed == 1, "atomic select/consume");
    check(dedup.advanceGeneration(8) && !dedup.advanceGeneration(7) && !dedup.consumeTransaction(7, "late"),
          "old generation rejected");
    std::cout << "dual-LAN topology, blackhole, policy and dedup verified\n";
}
