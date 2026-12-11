#include "edge_gateway/json_value.hpp"
#include "edge_gateway/station_dual_lan.hpp"
#include "maintenance_v2/v2_process.hpp"
#include <filesystem>
#include <fstream>
#ifdef __linux__
#include <cstring>
#include <linux/ethtool.h>
#include <linux/sockios.h>
#include <net/if.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <unistd.h>
#endif

namespace edge_gateway {
#ifdef __linux__
namespace {
namespace fs = std::filesystem;
using json::JsonValue;
JsonValue ip(const LinuxLanReadout &io, std::vector<std::string> args) {
    if (io.readIpJson)
        return json::JsonParser(io.readIpJson(args), 12, 16000).parse();
    args.insert(args.begin(), {"/sbin/ip", "-j"});
    auto r = maintenance_v2::runCommand(args, 800, 65536, {}, true);
    if (r.exitCode != 0 || r.timedOut || r.output.size() >= 65536)
        throw std::runtime_error("no route evidence");
    return json::JsonParser(r.output, 12, 16000).parse();
}
std::string token(const fs::path &p) {
    std::ifstream f(p);
    std::string s;
    f >> s;
    return s;
}
std::string field(const JsonValue &row, const char *key) {
    auto p = row.find(key);
    return p ? p->asString() : std::string();
}
bool wiredGigabit(const std::string &name) {
    if (name.size() >= IFNAMSIZ)
        return false;
    int fd = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    if (fd < 0)
        return false;
    ifreq req{};
    std::memcpy(req.ifr_name, name.c_str(), name.size() + 1);
    ethtool_cmd caps{};
    caps.cmd = ETHTOOL_GSET;
    req.ifr_data = reinterpret_cast<char *>(&caps);
    const bool ok =
        ioctl(fd, SIOCETHTOOL, &req) == 0 &&
        (caps.port == PORT_TP || caps.port == PORT_MII || caps.port == PORT_FIBRE || caps.port == PORT_DA) &&
        (caps.supported & SUPPORTED_1000baseT_Full || ethtool_cmd_speed(&caps) == 1000);
    close(fd);
    return ok;
}
bool checkAddress(const LinuxLanReadout &io, const std::string &dev, const std::string &required) {
    const auto rows = ip(io, {"-4", "address", "show", "dev", dev});
    bool found = false;
    for (const auto &row : rows.asArray().values) {
        auto addresses = row->find("addr_info");
        if (!addresses || field(*row, "ifname") != dev)
            return false;
        for (auto &a : addresses->asArray().values) {
            auto prefix = a->find("prefixlen");
            if (!prefix || field(*a, "local") + "/" + std::to_string(int(prefix->asNumber())) != required)
                return false;
            found = true;
        }
    }
    return found;
}
bool illegalRoute(const LinuxLanReadout &io, const DualLanConfig &c, const char *family) {
    auto rows = ip(io, {family, "route", "show", "table", "all"});
    for (auto &row : rows.asArray().values) {
        auto dst = field(*row, "dst");
        if (dst.empty())
            throw std::runtime_error("unknown route");
        if (dst != "default" && dst != "0.0.0.0/0" && dst != "::/0")
            continue;
        auto type = field(*row, "type");
        if (type == "unreachable" || type == "blackhole" || type == "prohibit" || type == "throw")
            continue;
        if (row->find("multipath") || row->find("nexthops") || row->find("nhid") || row->find("encap") ||
            !c.allowedDefaults.count({field(*row, "dev"), field(*row, "gateway")}))
            return true;
    }
    return false;
}
bool bridged(const fs::path &dev, std::set<fs::path> &visited) {
    if (!visited.insert(dev).second)
        return false;
    if (fs::exists(dev / "bridge") || fs::exists(dev / "brport"))
        return true;
    for (auto &p : fs::directory_iterator(dev)) {
        auto s = p.path().filename().string();
        if (s.compare(0, 6, "upper_") == 0 && bridged(dev.parent_path() / s.substr(6), visited))
            return true;
    }
    return false;
}
} // namespace
#endif
LanObservation readLinuxDualLan(const DualLanConfig &c, const BusinessProbe &probe, const LinuxLanReadout &io) {
    LanObservation o;
#ifdef __linux__
    if (!validDualLanConfig(c))
        return o;
    try {
        const fs::path net = io.netClass;
        o.forbiddenDefault = illegalRoute(io, c, "-4") || illegalRoute(io, c, "-6");
        if (o.forbiddenDefault)
            return o;
        bool bond = c.mode == LanMode::ActiveBackupBonding;
        std::set<fs::path> visited;
        for (int i = 0; i < 2; ++i) {
            const auto &m = c.members[i];
            auto dev = net / m.interface;
            if (bridged(dev, visited)) {
                o.bridged = true;
                return o;
            }
            // Reject virtual/WWAN/wireless ports and unverifiable topology rather than inferring independence.
            if (token(dev / "type") != "1" || !fs::exists(dev / "device") || fs::exists(dev / "wireless") ||
                fs::exists(dev / "device/wwan") ||
                !(io.wiredGigabit ? io.wiredGigabit(m.interface) : wiredGigabit(m.interface)))
                return o;
            auto master = dev / "master";
            if (bond ? (!fs::is_symlink(master) || fs::read_symlink(master).filename() != c.bond)
                     : fs::is_symlink(master))
                return o;
            const auto carrier = token(dev / "carrier");
            if (carrier != "1" && carrier != "0")
                return o;
            o.links[i].carrier = carrier == "1";
            if ((!bond || i == 0) && !checkAddress(io, bond ? c.bond : m.interface, m.addressCidr))
                return o;
        }
        if (bond) {
            auto dir = net / c.bond / "bonding";
            std::ifstream f(dir / "slaves");
            std::string a, b, extra;
            if (token(dir / "mode") != "active-backup" || !(f >> a >> b) || (f >> extra) ||
                std::set<std::string>{a, b} !=
                    std::set<std::string>{c.members[0].interface, c.members[1].interface})
                return o;
            auto active = token(dir / "active_slave");
            o.bondActive = active == c.members[0].interface   ? LanPath::A
                           : active == c.members[1].interface ? LanPath::B
                                                              : LanPath::None;
        }
        for (int i = 0; i < 2; ++i)
            if (o.links[i].carrier && probe)
                static_cast<LanBusinessSample &>(o.links[i]) = probe(c.members[i]);
        o.topologyVerified = true;
    } catch (const std::exception &) { /* Unknown evidence never grants permission. */
    }
#else
    (void)c;
    (void)probe;
    (void)io;
#endif
    return o;
}
} // namespace edge_gateway
