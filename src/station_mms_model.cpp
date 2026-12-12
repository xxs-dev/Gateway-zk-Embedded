#include "edge_gateway/station_mms_model.hpp"
#include "ota_query_sha256.hpp"
#include "station_ccu_codec.hpp"
#include <algorithm>
#include <cmath>
#include <iomanip>
#include <locale>
#include <sstream>

namespace edge_gateway::mms {
namespace {
using ccu_detail::identifier;
using ccu_detail::pack;
using ota_query_detail::sha256Hex;
using std::to_string;
void need(bool ok, const std::string &what) {
    if (!ok)
        throw std::invalid_argument("MMS model: " + what);
}
bool name(const std::string &s) {
    return identifier(s) && s.size() <= 63 && s.find('.') == s.npos;
}
bool ns(const std::string &s) {
    return !s.empty() && s.size() <= 128 &&
           s.find_first_not_of("ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789.:_/-") == s.npos;
}
std::string numeric(double d) {
    std::ostringstream out;
    out.imbue(std::locale::classic());
    out << std::hexfloat << d;
    return out.str();
}
void checkNode(const Node &n, const Catalog &c) {
    static const std::set<std::string> known{"LLN0", "LPHD", "MMXU", "DSTO", "ZBAT", "ZINV", "GGIO"};
    need(known.count(n.lnClass) && ns(n.nameSpace), "unknown class/namespace");
    if (n.lnClass == "LLN0")
        need(n.instance.empty(), "LLN0 instance");
    else
        need(!n.instance.empty() && n.instance.size() <= 5 && n.instance[0] != '0' &&
                 n.instance.find_first_not_of("0123456789") == n.instance.npos,
             "LN instance");
    if (n.nameSpace == c.standardNamespace)
        need(c.standardClasses.count(n.lnClass), "class absent from selected edition");
    else {
        auto ext = c.extensions.find(n.lnClass);
        need(ext != c.extensions.end() && ext->second == n.nameSpace, "unapproved owner extension");
    }
}
void checkPoint(const Point &p, const Attribute &a, const Object &o, const std::string &ref) {
    need(p.reference == ref && p.cdc == o.cdc && p.type == a.type && p.fc == a.fc && p.unit == a.unit &&
             p.multiplier == a.multiplier && p.commandId == a.commandId && a.sbo == !a.commandId.empty(),
         "catalog mismatch: " + ref);
    need(name(o.cdc) && name(a.unit) && std::abs(static_cast<long long>(a.multiplier)) <= 12 &&
             (a.type == "FLOAT32" || a.type == "FLOAT64" || a.type == "INT32" || a.type == "BOOLEAN"),
         "unsupported engineering type/unit");
    if (a.sbo)
        need(a.fc == "CO" && name(a.commandId), "only catalog SBO controls");
    else
        need((a.fc == "MX" || a.fc == "ST") && p.maxAgeMs && p.authorityId && o.quality && o.timestamp,
             "read needs q/t and age limit");
    if (a.type == "BOOLEAN")
        need(!a.multiplier && a.unit == "none", "boolean scaling");
}
} // namespace
Artifacts Model::build(const Scl &s, const Catalog &c) {
    need(s.format == "SCD" || s.format == "ICD" || s.format == "CID", "unsupported input");
    need(name(s.ied) && s.ied == c.ied && identifier(s.edition) && s.edition == c.edition &&
             identifier(s.revision) && s.revision == c.revision && s.generation && s.generation <= UINT32_MAX &&
             s.generation == c.generation &&
             ns(c.standardNamespace), "version/IED mismatch");
    need(!s.devices.empty() && !c.points.empty() && c.points.size() <= 65536, "empty/oversized catalog");
    generation_ = s.generation;
    using Key = std::pair<std::string, std::string>;
    std::map<Key, const Point *> byCode;
    for (const auto &p : c.points) {
        need(identifier(p.node) && p.node.size() < 32 && identifier(p.logicalDevice) &&
                 p.logicalDevice.size() < 32 && identifier(p.pointCode) && p.pointCode.size() < 64 &&
                 byCode.emplace(Key{p.logicalDevice, p.pointCode}, &p).second, "invalid/duplicate point");
    }
    // Canonical order for unordered declarations; preserve FCDA order within each DataSet.
    std::map<std::string, std::map<std::string, const Node *>> devices;
    for (const auto &d : s.devices) {
        need(name(d.name) && !devices.count(d.name), "duplicate/invalid LD");
        auto &nodes = devices[d.name];
        for (const auto &n : d.nodes) {
            checkNode(n, c);
            need(nodes.emplace(n.lnClass + n.instance, &n).second, "duplicate LN");
        }
        need(nodes.count("LLN0"), "missing LLN0");
    }
    std::string nodeTypes, objectTypes, body;
    std::map<std::string, std::pair<std::string, std::string>> fcda;
    for (const auto &[ld, nodes] : devices) {
        body += "<LDevice inst=\"" + ld + "\">";
        for (const auto &[ln, node] : nodes) {
            const auto &n = *node;
            const auto type = ld + "." + ln;
            auto fields = " lnClass=\"" + n.lnClass + "\" inst=\"" + n.instance + "\" lnType=\"" + type + "\"";
            auto priv = "<Private type=\"station.namespace\">" + n.nameSpace + "</Private>";
            if (ln == "LLN0")
                body += "<LN0" + fields + ">" + priv + (ld == devices.begin()->first ? "@SETS@" : "") + "</LN0>";
            else
                body += "<LN" + fields + ">" + priv + "</LN>";
            std::map<std::string, const Object *> objects;
            for (const auto &o : n.objects)
                need(name(o.name) && objects.emplace(o.name, &o).second, "duplicate/invalid DO");
            std::string lnType = "<LNodeType id=\"" + type + "\" lnClass=\"" + n.lnClass + "\">", doTypes;
            for (const auto &[object, obj] : objects) {
                const auto &o = *obj;
                const auto dt = type + "." + object;
                lnType += "<DO name=\"" + object + "\" type=\"" + dt + "\"/>";
                doTypes += "<DOType id=\"" + dt + "\" cdc=\"" + o.cdc + "\">";
                std::map<std::string, const Attribute *> attrs;
                for (const auto &a : o.values)
                    need(name(a.name) && a.name != "q" && a.name != "t" && attrs.emplace(a.name, &a).second,
                         "duplicate/invalid DA");
                need(!attrs.empty(), "empty DO");
                std::string statusFc;
                for (const auto &[da, attr] : attrs) {
                    const auto &a = *attr;
                    auto ref = ld + "/" + ln + "." + object + "." + da;
                    auto it = byCode.find({a.logicalDevice, a.pointCode});
                    need(it != byCode.end(), "missing pointCode: " + ref);
                    const auto &p = *it->second;
                    checkPoint(p, a, o, ref);
                    need(points_.emplace(ref, p).second, "duplicate reference");
                    if (a.sbo) {
                        auto cmd = c.commands.find(a.commandId);
                        need(cmd != c.commands.end() && commands_.emplace(a.commandId, cmd->second).second,
                             "missing/aliased command");
                    } else {
                        need(statusFc.empty() || statusFc == a.fc, "inconsistent q/t FC");
                        statusFc = a.fc;
                    }
                    auto member = "<FCDA ldInst=\"" + ld + "\" lnClass=\"" + n.lnClass + "\" lnInst=\"" +
                                  n.instance + "\" doName=\"" + object + "\" daName=\"";
                    auto end = "\" fc=\"" + a.fc + "\"/>";
                    fcda[ref] = {member + da + end, member + "q" + end + member + "t" + end};
                    doTypes += "<DA name=\"" + da + "\" bType=\"" + a.type + "\" fc=\"" + a.fc +
                               "\" desc=\"" + a.unit + ":" + to_string(a.multiplier) + (a.sbo ? ":SBO" : "") + "\"/>";
                }
                if (!statusFc.empty())
                    doTypes += "<DA name=\"q\" bType=\"Quality\" fc=\"" + statusFc +
                               "\"/><DA name=\"t\" bType=\"Timestamp\" fc=\"" + statusFc + "\"/>";
                doTypes += "</DOType>";
            }
            nodeTypes += lnType + "</LNodeType>";
            objectTypes += doTypes;
        }
        body += "</LDevice>";
    }
    need(points_.size() == byCode.size(), "unmapped catalog point");
    for (const auto &ds : s.dataSets)
        need(name(ds.name) && !ds.members.empty() && sets_.emplace(ds.name, ds.members).second, "bad DataSet");
    std::string sets;
    for (const auto &[id, members] : sets_) {
        std::set<std::string> seen, qualities;
        sets += "<DataSet name=\"" + id + "\">";
        for (const auto &ref : members) {
            need(points_.count(ref) && points_.at(ref).commandId.empty() && seen.insert(ref).second,
                 "duplicate, control or absent FCDA");
            const auto &member = fcda.at(ref);
            sets += member.first;
            if (qualities.insert(member.second).second)
                sets += member.second;
        }
        sets += "</DataSet>";
    }
    for (const auto &rc : s.reports)
        need(name(rc.name) && sets_.count(rc.dataSet) && reports_.emplace(rc.name, rc.dataSet).second, "bad RCB");
    for (const auto &[id, ds] : reports_)
        sets += "<ReportControl name=\"" + id + "\" datSet=\"" + ds + "\" confRev=\"" + to_string(generation_) +
                "\" buffered=\"false\"><TrgOps dchg=\"true\" qchg=\"true\"/></ReportControl>";
    body.replace(body.find("@SETS@"), 6, sets);
    Artifacts out;
    out.cid = "<SCL xmlns=\"http://www.iec.ch/61850/2003/SCL\"><Header id=\"" + s.ied + "\" version=\"" +
              s.edition + "\" revision=\"" + s.revision + "\"/><IED name=\"" + s.ied +
              "\"><AccessPoint name=\"S1\"><Server>" + body + "</Server></AccessPoint></IED><DataTypeTemplates>" +
              nodeTypes + objectTypes + "</DataTypeTemplates></SCL>";
    out.cidSha256 = sha256Hex(out.cid);
    out.mapping = pack({"station-mms-v1", to_string(generation_), out.cidSha256, c.standardNamespace});
    for (const auto &[ref, p] : points_)
        out.mapping += pack({"point", ref, p.node, p.logicalDevice, p.pointCode, p.type, p.cdc, p.fc, p.unit,
                             to_string(p.multiplier), to_string(p.maxAgeMs), p.commandId, to_string(p.authorityId)});
    for (const auto &[id, cmd] : commands_) {
        const auto &r = cmd.resource;
        need(identifier(r.stationId) && identifier(r.physicalDeviceId) &&
                 r.controlDimension >= ControlDimension::ActivePower && r.controlDimension <= ControlDimension::ProtectionDomain &&
                 std::isfinite(cmd.min) && std::isfinite(cmd.max) && cmd.min <= cmd.max && cmd.selectMs > 0 &&
                 cmd.deadlineMs > 0, "invalid frozen command");
        out.mapping += pack({"command", id, r.stationId, r.physicalDeviceId, to_string(static_cast<int>(r.controlDimension)),
                             numeric(cmd.min), numeric(cmd.max), to_string(cmd.qualifier), to_string(cmd.selectMs),
                             to_string(cmd.deadlineMs)});
    }
    out.mappingSha256 = sha256Hex(out.mapping);
    digest_ = out.signingDigest = sha256Hex(pack({"MMS-CID-MAP-v1", out.cidSha256, out.mappingSha256}));
    return out;
}
Artifacts Model::compile(const Scl &s, const Catalog &c) {
    return Model().build(s, c);
}
Model Model::load(const Scl &s, const Catalog &c, const Artifacts &a, const std::string &expectedDigest) {
    Model m;
    auto verified = m.build(s, c);
    need(verified.cid == a.cid && verified.mapping == a.mapping && verified.cidSha256 == a.cidSha256 &&
             verified.mappingSha256 == a.mappingSha256 && verified.signingDigest == a.signingDigest &&
             a.signingDigest == expectedDigest, "CID/mapping/signature digest mismatch");
    return m;
}
} // namespace edge_gateway::mms
