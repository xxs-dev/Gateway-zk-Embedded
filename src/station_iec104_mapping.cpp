#include "edge_gateway/station_iec104_mapping.hpp"
#include "maintenance_v2/v2_json.hpp"
#include "ota_query_sha256.hpp"
#include "station_ccu_codec.hpp"
#include <algorithm>
#include <cmath>
#include <limits>

namespace edge_gateway {
namespace {
using J = json::JsonValue;
void need(bool ok, const std::string &msg) {
    if (!ok)
        throw std::invalid_argument("104 mapping: " + msg);
}
void fields(const J &obj, std::set<std::string> allowed) {
    for (const auto &f : obj.asObject().values)
        need(allowed.erase(f.key) == 1, "duplicate/unsupported field: " + f.key);
}
const J &req(const J &obj, const char *key) {
    auto p = obj.find(key);
    need(p, std::string("missing ") + key);
    return *p;
}
std::string text(const J &o, const char *k) {
    auto s = req(o, k).asString();
    need(!s.empty() && s.size() <= 63 && s.find_first_of("\r\n\t") == std::string::npos &&
             s.find('\0') == std::string::npos,
         k);
    return s;
}
int integer(const J &v, int lo, int hi) {
    need(v.isUnsignedIntegerToken(), "unsigned integer token required");
    auto n = v.asNumber();
    need(n >= lo && n <= hi && n == std::floor(n), "integer out of range");
    return static_cast<int>(n);
}
double number(const J &o, const char *k, double fallback, bool required = false) {
    auto v = o.find(k);
    need(!required || v, k);
    auto n = v ? v->asNumber() : fallback;
    need(std::isfinite(n), k);
    return n;
}
I104Type type(const J &o) {
    static const std::map<std::string, I104Type> names = {
        {"M_SP_NA_1", I104Type::Sp},     {"M_DP_NA_1", I104Type::Dp},     {"M_ME_NC_1", I104Type::Me},
        {"M_SP_TB_1", I104Type::SpTime}, {"M_DP_TB_1", I104Type::DpTime}, {"C_SC_NA_1", I104Type::Sc},
        {"C_DC_NA_1", I104Type::Dc},     {"C_SE_NC_1", I104Type::Se}};
    return names.at(text(o, "type"));
}
std::set<unsigned> codes(const J &o, const char *k, int low, int high) {
    std::set<unsigned> out;
    for (auto &v : req(o, k).asArray().values)
        need(out.insert(integer(*v, low, high)).second, k);
    need(!out.empty(), k);
    return out;
}
} // namespace
std::optional<float> I104Point::toWire(double e) const {
    if (!std::isfinite(e) || !std::isfinite(scale) || scale == 0 || !std::isfinite(offset) || e < min ||
        e > max)
        return {};
    double w = e * scale + offset;
    if (!std::isfinite(w) || std::fabs(w) > std::numeric_limits<float>::max())
        return {};
    return static_cast<float>(w);
}
std::optional<double> I104Point::fromWire(double w) const {
    if (!std::isfinite(w) || !std::isfinite(scale) || scale == 0 || !std::isfinite(offset))
        return {};
    double e = (w - offset) / scale;
    if (!std::isfinite(e) || e < min || e > max)
        return {};
    return e;
}
I104Mapping I104Mapping::compile(const std::string &bytes) {
    need(bytes.size() <= 4 * 1024 * 1024, "mapping too large");
    const auto root = maintenance_v2::parseJson(bytes, 180000);
    fields(root, {"schemaVersion", "mappingGeneration", "commandCatalog", "points"});
    integer(req(root, "schemaVersion"), 1, 1);
    I104Mapping m;
    const auto &generation = req(root, "mappingGeneration");
    need(generation.isUnsignedIntegerToken(), "mappingGeneration must contain only digits");
    auto gen = generation.asNumber();
    need(gen > 0 && gen < 9007199254740992. && gen == std::floor(gen), "invalid mappingGeneration");
    m.generation = static_cast<CcuId>(gen);
    m.digest = ota_query_detail::sha256Hex(bytes);
    for (const auto &item : req(root, "commandCatalog").asObject().values) {
        const auto &o = *item.value;
        fields(o, {"type", "stationId", "physicalDeviceId", "controlDimension", "allowedDirections",
                   "allowedQualifiers", "selectRequired", "selectTtlMs", "commandDeadlineMs", "min", "max",
                   "unit"});
        I104CatalogEntry c;
        c.type = type(o);
        need(c.type == I104Type::Sc || c.type == I104Type::Dc || c.type == I104Type::Se, "catalog type");
        static const std::map<std::string, ControlDimension> dims = {
            {"activePower", ControlDimension::ActivePower},
            {"reactivePower", ControlDimension::ReactivePower},
            {"breaker", ControlDimension::Breaker},
            {"mode", ControlDimension::Mode},
            {"protectionDomain", ControlDimension::ProtectionDomain}};
        c.resource = {text(o, "stationId"), text(o, "physicalDeviceId"),
                      dims.at(text(o, "controlDimension"))};
        need(ccu_detail::identifier(c.resource.stationId) &&
                 ccu_detail::identifier(c.resource.physicalDeviceId),
             "invalid physical resource identity");
        // SC: wire 0/1; DC: wire 1/2; SE: 0=negative, 1=zero, 2=positive engineering target.
        c.directions =
            codes(o, "allowedDirections", c.type == I104Type::Dc ? 1 : 0, c.type == I104Type::Sc ? 1 : 2);
        c.qualifiers = codes(o, "allowedQualifiers", 0, c.type == I104Type::Se ? 127 : 3);
        need(req(o, "selectRequired").asBool(), "SBO required");
        c.selectTtlMs = integer(req(o, "selectTtlMs"), 1, INT32_MAX);
        c.commandDeadlineMs = integer(req(o, "commandDeadlineMs"), 1, INT32_MAX);
        c.min = number(o, "min", 0, true);
        c.max = number(o, "max", 0, true);
        c.unit = text(o, "unit");
        need(c.min <= c.max, "catalog range");
        need(!item.key.empty() && m.catalog.emplace(item.key, std::move(c)).second, "catalog id");
    }
    for (const auto &v : req(root, "points").asArray().values) {
        const auto &o = *v;
        fields(o, {"ca", "ioa", "type", "device", "pointCode", "access", "unit", "scale", "offset", "min",
                   "max", "periodMs", "deadband", "soe", "commandRef", "selectRequired"});
        I104Point p;
        p.ca = integer(req(o, "ca"), 1, 65534);
        p.ioa = integer(req(o, "ioa"), 1, 16777215);
        p.type = type(o);
        p.device = text(o, "device");
        p.pointCode = text(o, "pointCode");
        need(text(o, "access") == (p.command() ? "dispatch" : "read"), "type/access");
        p.unit = o.find("unit") ? text(o, "unit") : "";
        p.scale = number(o, "scale", 1);
        p.offset = number(o, "offset", 0);
        p.deadband = number(o, "deadband", 0, p.type == I104Type::Me);
        need(p.scale != 0 && p.deadband >= 0, "scale/deadband");
        p.min = number(o, "min", -std::numeric_limits<double>::max(), p.command());
        p.max = number(o, "max", std::numeric_limits<double>::max(), p.command());
        need(p.min <= p.max, "point range");
        if (p.type != I104Type::Me && p.type != I104Type::Se)
            need(p.scale == 1 && p.offset == 0 && !p.deadband, "discrete transform");
        if (p.event())
            need(text(o, "soe") == "deviceEvent", "SOE requires event source");
        else
            need(!o.find("soe"), "unexpected soe");
        if (o.find("periodMs") || p.type == I104Type::Me)
            p.periodMs = integer(req(o, "periodMs"), 1, INT32_MAX);
        if (p.command()) {
            p.commandRef = text(o, "commandRef");
            const auto &c = m.catalog.at(p.commandRef);
            need(c.type == p.type && c.unit == p.unit && p.min >= c.min && p.max <= c.max &&
                     req(o, "selectRequired").asBool(),
                 "command binding");
        } else
            need(!o.find("commandRef") && !o.find("selectRequired"), "write fields on read point");
        need(m.points.emplace(std::make_tuple(p.command(), p.ca, p.ioa), p).second,
             "duplicate directional CA/IOA");
        m.commonAddresses.insert(p.ca);
    }
    need(!m.points.empty(), "no points");
    return m;
}
} // namespace edge_gateway
