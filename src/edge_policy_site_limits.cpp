#include "edge_gateway/edge_policy_site_limits.hpp"
#include "edge_gateway/json_value.hpp"
#include "ota_query_sha256.hpp"

#include <algorithm>
#include <cstring>
#include <fstream>
#include <iomanip>
#include <map>
#include <stdexcept>
#ifndef _WIN32
#include <sys/stat.h>
#include <unistd.h>
#include <dirent.h>
#endif

namespace edge_gateway {
namespace {
using json::JsonValue;
using ota_query_detail::sha256Hex;

void check(bool ok, const char* path) {
    if (!ok) throw std::runtime_error(std::string("站级限值校验失败 ") + path);
}
const JsonValue& field(const JsonValue& object, const char* name) {
    const auto* value = object.find(name);
    check(value != nullptr, name);
    return *value;
}
double number(const JsonValue& value, const char* path, double low, double high, bool open = false) {
    check(value.isNumber(), path);
    const double x = value.asNumber();
    check((open ? x > low : x >= low) && x <= high, path);
    return x;
}
long long integer(const JsonValue& value, const char* path, double low, double high) {
    check(value.isIntegerToken(), path);
    return static_cast<long long>(number(value, path, low, high));
}
bool choice(const JsonValue& parent, const char* name, const char* first, const char* second) {
    const auto& text = field(parent, name).asString();
    check(text == first || text == second, name);
    return text == second;
}
void identifier(const JsonValue& parent, const char* name, char (&out)[65]) {
    const auto& text = field(parent, name).asString();
    check(!text.empty() && text.size() <= 64 && text.find_first_not_of(
        "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_-") == std::string::npos, name);
    std::memcpy(out, text.c_str(), text.size()+1);
}
template<std::size_t N>
void readArray(const JsonValue& object, const char* name, std::array<double,N>& out,
               double low, double high, bool open = false) {
    const auto& items = field(object, name).asArray().values;
    check(items.size() == N, name);
    for (unsigned i=0; i<N; ++i) out[i] = number(*items[i], name, low, high, open);
}
void readArray(const JsonValue& object, const char* name, std::array<bool,6>& out) {
    const auto& items = field(object, name).asArray().values;
    check(items.size() == out.size(), name);
    for (unsigned i=0; i<out.size(); ++i) out[i] = items[i]->asBool();
}
void readSegments(const JsonValue& tariff, SiteLimits& limits) {
    const auto& rows = field(tariff, "segments").asArray().values;
    check(!rows.empty() && rows.size() <= 96, "tariff.segments");
    int minute = 0;
    for (const auto& row : rows) {
        const auto& values = row->asArray().values;
        check(values.size() == 3, "tariff.segments");
        auto& target = limits.tariff.segments[limits.tariff.count++];
        for (int i=0; i<3; ++i) target[i] = integer(*values[i], "tariff.segments", 0, i==2 ? 3 : 1440);
        check(target[0] == minute && target[1] > minute, "tariff.segments");
        minute = target[1];
    }
    check(minute == 1440, "tariff.segments");
}

// 键按字典序排列，数值用可往返的精度。只在加载时计算，文件验签仍使用原文摘要。
void appendContract(std::ostream& out,const JsonValue& value) {
    if (value.isObject()) {
        std::map<std::string,const JsonValue*> fields;
        for (const auto& member:value.asObject().values) fields.emplace(member.key,member.value.get());
        out << '{';
        for (const auto& field:fields) {
            out << field.first << '=';
            appendContract(out,*field.second);
        }
        out << '}';
    } else if (value.isArray()) {
        out << '[';
        for (const auto& item:value.asArray().values) appendContract(out,*item);
        out << ']';
    } else if (value.isNumber()) out << value.asNumber() << ',';
    else if (value.isBool()) out << (value.asBool() ? "T" : "F");
    else out << '"' << value.asString() << '"';
}

void crossCheck(SiteLimits& d, const SiteLimits* approved) {
    const auto& c=d.capacity;
    const auto& s=d.soc;
    const auto& v=d.voltage;
    const auto& f=d.adaptive;
    check(c.gridKva <= c.transformerKva && c.ratedKw <= c.pcsKva, "capacity");
    check(c.qMarginKvar < c.gridUseKva && c.gridUseKva <= c.gridPhaseKva &&
          c.gridPhaseKva <= c.gridKva && 3*c.gridUseKva <= c.gridKva, "capacity.gridUseKva");
    check(c.qMarginKvar < c.pcsUseKva && c.pcsUseKva <= c.pcsPhaseKva &&
          c.pcsPhaseKva <= c.pcsKva && 3*c.pcsUseKva <= c.pcsKva, "capacity.pcsUseKva");
    check(std::max(c.importKw,c.exportKw) <= c.gridKva && c.rampPhaseKw <= c.pcsPhaseKva &&
          std::max({c.chargeKw,c.dischargeKw,v.auxKw,d.s5.reserveKw}) <= c.ratedKw, "capacity.ratedKw");
    check(s.socMin+.1 <= s.socLowRelease && s.socLowRelease <= s.socDischargeRampEnd &&
          s.socDischargeRampEnd < s.socChargeRampStart && s.socChargeRampStart <= s.socHighRelease &&
          s.socHighRelease <= s.socMax-.1 && s.socMin+.5 <= s.socDischargeRampEnd &&
          s.socChargeRampStart <= s.socMax-.5 && s.maxSpread < s.socMax-s.socMin, "soc");
    check(v.uHardMin < v.uDerateLow && v.uDerateLow < v.uDeepLow && v.uDeepLow < v.uLowTrigger &&
          v.uLowTrigger+.5 <= v.uLowExit && v.uLowExit < v.uHighExit && v.uHighExit+.5 <= v.uHighEnter &&
          v.uHighEnter < v.uBoost && v.uBoost < v.uDerateHigh && v.uDerateHigh < v.uHardMax, "voltage");
    for (double u : {v.uChargeMin,v.uChargeAux,v.uChargeSpread})
        check(v.uLowTrigger < u && u < v.uHighExit, "voltage.uCharge");
    for (const auto& gain : {d.s1.gain,d.s2.gain,d.s4.gain})
        check(std::is_sorted(gain.begin(),gain.end()), "gain");
    check(d.s1.startKw <= d.s1.stepKw && d.s1.stepKw <= d.s1.boostStepKw &&
          d.s1.boostStepKw <= d.s1.limitKw && d.s1.limitKw <= c.ratedKw, "s1.stepKw");
    check(d.s4.stepKw <= d.s4.limitKw && d.s4.limitKw <= c.ratedKw && d.s4.marginKw <= c.gridKva, "s4.stepKw");
    for (double gain : {d.s2.gainAlert,d.s2.gainDeep})
        check(d.s2.gain[0] <= gain && gain <= d.s2.gain[2], "s2.gain");
    for (unsigned i=0;i<2;++i)
        check(d.s2.stepKw[i] <= d.s2.limitKw[i] && d.s2.limitKw[i] <= c.pcsUseKva &&
              d.s2.stepKw[0] <= d.s2.stepKw[1] && d.s2.limitKw[0] <= d.s2.limitKw[1], "s2.stepKw");
    check(d.s3.demandKw <= c.transformerKva, "s3.demandKw");
    check(s.socMin < d.s5.reserveSoc && d.s5.reserveSoc < s.socMax, "s5.reserveSoc");
    for (double p : d.s5.planKw) check(-c.dischargeKw <= p && p <= c.chargeKw, "s5.planKw");
    check(-c.dischargeKw <= d.s6.maintenanceKw && d.s6.maintenanceKw <= c.chargeKw, "s6.maintenanceKw");
    for (int i=0;i<6;++i) check(!d.enabled[i] || d.weight[i]>0, "weight");
    check(std::is_sorted(d.tariff.price.begin(),d.tariff.price.end()), "tariff.price");
    check(f.minSlope < f.nominalSlope && f.nominalSlope < f.maxSlope && f.crossMax <= f.maxSlope, "adaptive");
    if (approved) {
        check(!std::strcmp(d.siteId,approved->siteId) && !std::strcmp(d.machineCode,approved->machineCode) &&
              d.bindingVersion == approved->bindingVersion && d.periodMs == approved->periodMs, "binding");
        check(c.transformerKva <= approved->capacity.transformerKva, "capacity.transformerKva");
        check(c.gridKva <= approved->capacity.gridKva, "capacity.gridKva");
        check(c.gridPhaseKva <= approved->capacity.gridPhaseKva, "capacity.gridPhaseKva");
        check(c.gridUseKva <= approved->capacity.gridUseKva, "capacity.gridUseKva");
        check(c.pcsKva <= approved->capacity.pcsKva, "capacity.pcsKva");
        check(c.pcsPhaseKva <= approved->capacity.pcsPhaseKva, "capacity.pcsPhaseKva");
        check(c.pcsUseKva <= approved->capacity.pcsUseKva, "capacity.pcsUseKva");
        check(c.ratedKw <= approved->capacity.ratedKw, "capacity.ratedKw");
        check(c.energyKwh <= approved->capacity.energyKwh, "capacity.energyKwh");
        check(c.importKw <= approved->capacity.importKw, "capacity.importKw");
        check(c.exportKw <= approved->capacity.exportKw, "capacity.exportKw");
        check(c.chargeKw <= approved->capacity.chargeKw, "capacity.chargeKw");
        check(c.dischargeKw <= approved->capacity.dischargeKw, "capacity.dischargeKw");
        check(c.dcFactor <= approved->capacity.dcFactor, "capacity.dcFactor");
        check(c.rampPhaseKw <= approved->capacity.rampPhaseKw, "capacity.rampPhaseKw");
        check(c.qMarginKvar >= approved->capacity.qMarginKvar, "capacity.qMarginKvar");
        check(s.socMin >= approved->soc.socMin && s.socMax <= approved->soc.socMax, "soc");
        check(v.uHardMin >= approved->voltage.uHardMin && v.uHardMax <= approved->voltage.uHardMax, "voltage");
        check(f.settleMs >= approved->adaptive.settleMs, "adaptive.settleMs");
    }
    const auto& hard = approved ? approved->capacity : c;
    d.hardTransformer=hard.transformerKva;
    d.hardPcs=hard.pcsKva;
    d.hardPcsPhase=hard.pcsPhaseKva;
}

#ifndef _WIN32
void trusted(const std::string& path, bool directory) {
    struct stat info{};
    check(lstat(path.c_str(), &info)==0 && info.st_uid==0 && !(info.st_mode & 0022) &&
          (directory ? S_ISDIR(info.st_mode) : (S_ISREG(info.st_mode) && info.st_nlink==1)), path.c_str());
}
std::string target(const std::string& root) {
    char buffer[12]{};
    const auto len=readlink((root+"/current").c_str(),buffer,sizeof(buffer));
    check(len>0 && len<=10, "current");
    const std::string name(buffer,len);
    check(name.find_first_not_of("0123456789")==std::string::npos, "current");
    return name;
}
#endif
std::string readFile(const std::string& path) {
    std::ifstream in(path,std::ios::binary|std::ios::ate);
    const auto length=in.tellg();
    check(length>0 && length<=32768, path.c_str());
    std::string bytes(static_cast<std::size_t>(length),'\0');
    in.seekg(0);
    check(in.read(&bytes[0],length) && in.peek()==EOF,path.c_str());
    return bytes;
}
} // namespace

static SiteLimits parseDocument(const std::string& raw, const SiteLimits* approved, bool isApproval) {
    check(raw.size()<=32768 && raw.compare(0,3,"\xef\xbb\xbf")!=0,"UTF-8");
    const auto root=json::JsonParser(raw,8,4096).parse();
    SiteLimits d{};
    // 每层同时核对键数和全部必填键，重复键也会导致数量不符或缺键。
    std::size_t expected=root.find("headroomRelease") ? 21 : 20;
    for (auto key : {"maxAgeMs","fastMaxAgeMs","bmsMaxAgeMs","slowMeterMaxAgeMs","groupMaxSkewMs",
                     "slowHoldTicks","readbackToleranceKw","heldQToleranceKvar","branchReadbackToleranceKw",
                     "readbackRampAllowance","readbackDebounceCycles"})
        if (root.find(key)) ++expected;
    check(root.asObject().values.size()==expected,"root");
    const auto optionalInt=[&](const char* key,int low,int high,int fallback) {
        const auto* item=root.find(key);
        return item ? integer(*item,key,low,high) : fallback;
    };
    const auto optionalNumber=[&](const char* key,double low,double high,double fallback) {
        const auto* item=root.find(key);
        return item ? number(*item,key,low,high) : fallback;
    };
    d.format = integer(field(root, "format"), "format", 1, 1);
    identifier(root, "siteId", d.siteId);
    identifier(root, "machineCode", d.machineCode);
    d.revision = integer(field(root, "revision"), "revision", 1, 4294967295);
    d.bindingVersion = integer(field(root, "bindingVersion"), "bindingVersion", 1, 4294967295);
    d.periodMs = integer(field(root, "periodMs"), "periodMs", 500, 10000);
    d.maxAgeMs = root.find("maxAgeMs") ? integer(field(root, "maxAgeMs"), "maxAgeMs", 100, 30000) : 3500;
    d.maxSkewMs = integer(field(root, "maxSkewMs"), "maxSkewMs", 0, 5000);
    const auto& capacity = field(root, "capacity");
    d.fastMaxAgeMs=optionalInt("fastMaxAgeMs",500,15000,5000);
    d.bmsMaxAgeMs=optionalInt("bmsMaxAgeMs",1000,60000,15000);
    d.slowMeterMaxAgeMs=optionalInt("slowMeterMaxAgeMs",1000,60000,25000);
    d.groupMaxSkewMs=optionalInt("groupMaxSkewMs",200,10000,2000);
    d.slowHoldTicks=optionalInt("slowHoldTicks",0,15,3);
    d.readbackToleranceKw=optionalNumber("readbackToleranceKw",0.05,3,0.05);
    d.branchReadbackToleranceKw=optionalNumber("branchReadbackToleranceKw",0.05,3,d.readbackToleranceKw);
    d.readbackRampAllowance=optionalNumber("readbackRampAllowance",0,2,1.0);
    d.readbackDebounceCycles=optionalInt("readbackDebounceCycles",1,10,3);
    check(capacity.asObject().values.size() == 17, "capacity");
    d.capacity.transformerKva = number(field(capacity, "transformerKva"), "transformerKva", 0, 100000, true);
    d.capacity.gridKva = number(field(capacity, "gridKva"), "gridKva", 0, 100000, true);
    d.capacity.gridPhaseKva = number(field(capacity, "gridPhaseKva"), "gridPhaseKva", 0, 100000, true);
    d.capacity.gridUseKva = number(field(capacity, "gridUseKva"), "gridUseKva", 0, 100000, true);
    d.capacity.pcsKva = number(field(capacity, "pcsKva"), "pcsKva", 0, 100000, true);
    d.capacity.pcsPhaseKva = number(field(capacity, "pcsPhaseKva"), "pcsPhaseKva", 0, 100000, true);
    d.capacity.pcsUseKva = number(field(capacity, "pcsUseKva"), "pcsUseKva", 0, 100000, true);
    d.capacity.ratedKw = number(field(capacity, "ratedKw"), "ratedKw", 0, 100000, true);
    d.capacity.energyKwh = number(field(capacity, "energyKwh"), "energyKwh", 0, 100000, true);
    d.capacity.importKw = number(field(capacity, "importKw"), "importKw", 0, 100000);
    d.capacity.exportKw = number(field(capacity, "exportKw"), "exportKw", 0, 100000);
    d.capacity.chargeKw = number(field(capacity, "chargeKw"), "chargeKw", 0, 100000);
    d.capacity.dischargeKw = number(field(capacity, "dischargeKw"), "dischargeKw", 0, 100000);
    d.capacity.dcFactor = number(field(capacity, "dcFactor"), "dcFactor", 0.5, 1);
    d.capacity.rampPhaseKw = number(field(capacity, "rampPhaseKw"), "rampPhaseKw", 0.1, 100000);
    d.capacity.qMarginKvar = number(field(capacity, "qMarginKvar"), "qMarginKvar", 0, 100000, true);
    d.heldQToleranceKvar=optionalNumber("heldQToleranceKvar",.1,3,d.capacity.qMarginKvar);
    check(field(capacity, "qMode").asString() == "hold", "qMode");
    const auto& soc = field(root, "soc");
    check(soc.asObject().values.size() == 8, "soc");
    check(field(soc, "mode").asString() == "dualConservative", "mode");
    d.soc.socMin = number(field(soc, "socMin"), "socMin", 0, 100);
    d.soc.socLowRelease = number(field(soc, "socLowRelease"), "socLowRelease", 0, 100);
    d.soc.socDischargeRampEnd = number(field(soc, "socDischargeRampEnd"), "socDischargeRampEnd", 0, 100);
    d.soc.socChargeRampStart = number(field(soc, "socChargeRampStart"), "socChargeRampStart", 0, 100);
    d.soc.socHighRelease = number(field(soc, "socHighRelease"), "socHighRelease", 0, 100);
    d.soc.socMax = number(field(soc, "socMax"), "socMax", 0, 100);
    d.soc.maxSpread = number(field(soc, "maxSpread"), "maxSpread", 0.1, 10);
    const auto& voltage = field(root, "voltage");
    check(voltage.asObject().values.size() == 16, "voltage");
    d.voltage.uHardMin = number(field(voltage, "uHardMin"), "uHardMin", 150, 300);
    d.voltage.uDerateLow = number(field(voltage, "uDerateLow"), "uDerateLow", 150, 300);
    d.voltage.uDeepLow = number(field(voltage, "uDeepLow"), "uDeepLow", 150, 300);
    d.voltage.uLowTrigger = number(field(voltage, "uLowTrigger"), "uLowTrigger", 150, 300);
    d.voltage.uLowExit = number(field(voltage, "uLowExit"), "uLowExit", 150, 300);
    d.voltage.uChargeMin = number(field(voltage, "uChargeMin"), "uChargeMin", 150, 300);
    d.voltage.uChargeAux = number(field(voltage, "uChargeAux"), "uChargeAux", 150, 300);
    d.voltage.uChargeSpread = number(field(voltage, "uChargeSpread"), "uChargeSpread", 150, 300);
    d.voltage.spreadV = number(field(voltage, "spreadV"), "spreadV", 0, 30, true);
    d.voltage.auxKw = number(field(voltage, "auxKw"), "auxKw", 0, 100000);
    d.voltage.uHighExit = number(field(voltage, "uHighExit"), "uHighExit", 150, 300);
    d.voltage.uHighEnter = number(field(voltage, "uHighEnter"), "uHighEnter", 150, 300);
    d.voltage.uBoost = number(field(voltage, "uBoost"), "uBoost", 150, 300);
    d.voltage.uDerateHigh = number(field(voltage, "uDerateHigh"), "uDerateHigh", 150, 300);
    d.voltage.uHardMax = number(field(voltage, "uHardMax"), "uHardMax", 150, 300);
    d.voltage.recoverCycles = integer(field(voltage, "recoverCycles"), "recoverCycles", 2, 60);
    const auto& s1 = field(root, "s1");
    check(s1.asObject().values.size() == 5, "s1");
    readArray(s1, "gain", d.s1.gain, 0, 5, true);
    d.s1.startKw = number(field(s1, "startKw"), "startKw", 0, 100000);
    d.s1.stepKw = number(field(s1, "stepKw"), "stepKw", 0.1, 100000);
    d.s1.boostStepKw = number(field(s1, "boostStepKw"), "boostStepKw", 0.1, 100000);
    d.s1.limitKw = number(field(s1, "limitKw"), "limitKw", 0.1, 100000);
    const auto& s2 = field(root, "s2");
    check(s2.asObject().values.size() == 7, "s2");
    readArray(s2, "gain", d.s2.gain, 0, 0.5, true);
    d.s2.gainAlert = number(field(s2, "gainAlert"), "gainAlert", 0, 0.5, true);
    d.s2.gainDeep = number(field(s2, "gainDeep"), "gainDeep", 0, 0.5, true);
    d.s2.deadV = number(field(s2, "deadV"), "deadV", 0, 3);
    d.s2.retain = number(field(s2, "retain"), "retain", 0, 0.99);
    readArray(s2, "stepKw", d.s2.stepKw, 0.1, 100000);
    readArray(s2, "limitKw", d.s2.limitKw, 0.1, 100000);
    const auto& s3 = field(root, "s3");
    check(s3.asObject().values.size() == 2, "s3");
    d.s3.demandKw = number(field(s3, "demandKw"), "demandKw", 0, 100000, true);
    d.s3.windowMin = integer(field(s3, "windowMin"), "windowMin", 15, 15);
    const auto& s4 = field(root, "s4");
    check(s4.asObject().values.size() == 5, "s4");
    d.s4.trueExport = choice(s4, "mode", "highOnly", "trueExport");
    d.s4.marginKw = number(field(s4, "marginKw"), "marginKw", 0.1, 100000);
    readArray(s4, "gain", d.s4.gain, 0, 1, true);
    d.s4.stepKw = number(field(s4, "stepKw"), "stepKw", 0.1, 100000);
    d.s4.limitKw = number(field(s4, "limitKw"), "limitKw", 0.1, 100000);
    const auto& s5 = field(root, "s5");
    check(s5.asObject().values.size() == 4, "s5");
    d.s5.tou = choice(s5, "mode", "reserve", "tou");
    d.s5.reserveSoc = number(field(s5, "reserveSoc"), "reserveSoc", 0, 100);
    d.s5.reserveKw = number(field(s5, "reserveKw"), "reserveKw", 0, 100000);
    readArray(s5, "planKw", d.s5.planKw, -100000, 100000);
    const auto& s6 = field(root, "s6");
    check(s6.asObject().values.size() == 1, "s6");
    d.s6.maintenanceKw = number(field(s6, "maintenanceKw"), "maintenanceKw", -100000, 100000);
    readArray(root, "enabled", d.enabled);
    readArray(root, "weight", d.weight, 0, 1);
    const auto& tariff = field(root, "tariff");
    check(tariff.asObject().values.size() == 3, "tariff");
    d.tariff.utcOffsetMin = integer(field(tariff, "utcOffsetMin"), "utcOffsetMin", -720, 840);
    readArray(tariff, "price", d.tariff.price, 0, 10);
    readSegments(tariff, d);
    const auto& adaptive = field(root, "adaptive");
    check(adaptive.asObject().values.size() == 8, "adaptive");
    d.adaptive.enabled = field(adaptive, "enabled").asBool();
    check(!d.adaptive.enabled || isApproval || (approved && approved->adaptive.enabled), "adaptive.enabled");
    d.adaptive.lambda = number(field(adaptive, "lambda"), "lambda", 0.98, 0.9999);
    d.adaptive.minDeltaKw = number(field(adaptive, "minDeltaKw"), "minDeltaKw", 0.5, 10);
    d.adaptive.settleMs = integer(field(adaptive, "settleMs"), "settleMs", 500, 30000);
    d.adaptive.minSlope = number(field(adaptive, "minSlope"), "minSlope", 0.01, 5);
    d.adaptive.nominalSlope = number(field(adaptive, "nominalSlope"), "nominalSlope", 0.01, 5);
    d.adaptive.maxSlope = number(field(adaptive, "maxSlope"), "maxSlope", 0.01, 5);
    d.adaptive.crossMax = number(field(adaptive, "crossMax"), "crossMax", 0, 5);
    auto& n=d.headroomRelease;
    n={false,1020,510,75,65,.5,.3,12,.2,236,239};
    if (const auto* block=root.find("headroomRelease")) {
        std::size_t count=0;
        for (auto key:{"enabled","startMinuteOfDay","endMinuteOfDay","enterSocPct","exitSocPct",
                       "exportGuardKw","reverseRetreatKw","maxDischargeKw","rampPhaseKw","uMaxHoldV","uMaxRetreatV"})
            if (block->find(key)) ++count;
        check(block->asObject().values.size()==count,"headroomRelease");
        if (const auto* value=block->find("enabled")) n.enabled=value->asBool();
        if (const auto* value=block->find("startMinuteOfDay")) n.startMinuteOfDay=integer(*value,"startMinuteOfDay",0,1439);
        if (const auto* value=block->find("endMinuteOfDay")) n.endMinuteOfDay=integer(*value,"endMinuteOfDay",0,1439);
        if (const auto* value=block->find("enterSocPct")) n.enterSocPct=number(*value,"enterSocPct",0,100);
        if (const auto* value=block->find("exitSocPct")) n.exitSocPct=number(*value,"exitSocPct",0,100);
        if (const auto* value=block->find("exportGuardKw")) n.exportGuardKw=number(*value,"exportGuardKw",0,100000);
        if (const auto* value=block->find("reverseRetreatKw")) n.reverseRetreatKw=number(*value,"reverseRetreatKw",0,100000);
        if (const auto* value=block->find("maxDischargeKw")) n.maxDischargeKw=number(*value,"maxDischargeKw",0.1,100000);
        if (const auto* value=block->find("rampPhaseKw")) n.rampPhaseKw=number(*value,"rampPhaseKw",0.1,100000);
        if (const auto* value=block->find("uMaxHoldV")) n.uMaxHoldV=number(*value,"uMaxHoldV",150,300);
        if (const auto* value=block->find("uMaxRetreatV")) n.uMaxRetreatV=number(*value,"uMaxRetreatV",150,300);
        check(n.startMinuteOfDay!=n.endMinuteOfDay && n.exitSocPct<n.enterSocPct &&
              n.uMaxHoldV<n.uMaxRetreatV,"headroomRelease");
        if (n.enabled) check(d.soc.socMin<n.exitSocPct && n.enterSocPct<=d.soc.socMax &&
            n.maxDischargeKw<=d.capacity.dischargeKw && n.rampPhaseKw<=d.capacity.rampPhaseKw &&
            d.voltage.uLowExit<n.uMaxHoldV && n.uMaxRetreatV<d.voltage.uHardMax &&
            std::max(n.exportGuardKw,n.reverseRetreatKw)<=d.capacity.gridKva,"headroomRelease");
    }
    crossCheck(d,approved);
    std::ostringstream contract;
    contract.imbue(std::locale::classic());
    contract << std::setprecision(17);
    for (auto key:{"capacity","soc","voltage","s1","s2","s3","s4","s5","s6","enabled","weight","tariff","adaptive"})
        appendContract(contract,field(root,key));
    // 关闭时保留原契约。开启时按键名排序写入补齐后的值，与 Python 一致。
    if (n.enabled) {
        contract << "{enabled=T"
                 << "endMinuteOfDay=" << n.endMinuteOfDay << ","
                 << "enterSocPct=" << n.enterSocPct << ","
                 << "exitSocPct=" << n.exitSocPct << ","
                 << "exportGuardKw=" << n.exportGuardKw << ","
                 << "maxDischargeKw=" << n.maxDischargeKw << ","
                 << "rampPhaseKw=" << n.rampPhaseKw << ","
                 << "reverseRetreatKw=" << n.reverseRetreatKw << ","
                 << "startMinuteOfDay=" << n.startMinuteOfDay << ","
                 << "uMaxHoldV=" << n.uMaxHoldV << ","
                 << "uMaxRetreatV=" << n.uMaxRetreatV << "," << "}";
    }
    std::memcpy(d.modelContractSha,sha256Hex(contract.str()).c_str(),65);
    std::memcpy(d.sha,sha256Hex(raw).c_str(),65);
    return d;
}

SiteLimits parseSiteLimits(const std::string& raw, const SiteLimits* approved) {
    return parseDocument(raw, approved, false);
}

SiteLimits checkSiteLimits(const std::string& path,const std::string& approvedPath,const std::string& machine) {
    const auto approved=parseDocument(readFile(approvedPath),nullptr,true);
    check(approved.machineCode==machine,"machineCode");
    return parseSiteLimits(readFile(path),&approved);
}

SiteLimitsStore::Read::Read(SiteLimitsStore& store) noexcept : store_(store),slot_(-1) {
    for (int attempt=0;attempt<3;++attempt) {
        const int index=store_.active_.load();
        if (index<0) break;
        ++store_.readers_[index];
        if (store_.active_.load()==index) {
            slot_=index;
            break;
        }
        --store_.readers_[index];
    }
}
SiteLimitsStore::Read::~Read() noexcept {
    if (slot_>=0) --store_.readers_[slot_];
}
const SiteLimits* SiteLimitsStore::Read::get() const noexcept {
    return slot_<0 ? nullptr : &store_.slots_[slot_];
}

bool SiteLimitsStore::reload(const std::string& root,const std::string& machine,std::string& error) {
    error.clear();
#ifndef _WIN32
    try {
        trusted(root,true);
        const auto name=target(root);
        const auto path=root+"/"+name;
        trusted(path,true);
        trusted(root+"/approved.json",false);
        for (const char* file : {"policy_site_limits.json","FILES.sha256","manifest.json","manifest.sig",".verified"})
            trusted(path+"/"+file,false);
        DIR* directory=opendir(path.c_str());
        check(directory!=nullptr,"revision");
        unsigned count=0;
        while (readdir(directory)) ++count;
        closedir(directory);
        check(count==7,"revision");
        const auto approvedBytes=readFile(root+"/approved.json");
        const auto approved=parseDocument(approvedBytes,nullptr,true);
        const auto next=parseSiteLimits(readFile(path+"/policy_site_limits.json"),&approved);
        check(machine==next.machineCode && name==std::to_string(next.revision),"machineCode/revision");
        check(readFile(path+"/FILES.sha256")==std::string(next.sha)+"  policy_site_limits.json\n","FILES.sha256");
        const auto manifestBytes=readFile(path+"/manifest.json");
        const auto manifest=json::JsonParser(manifestBytes,8,128).parse();
        check(field(manifest,"packageType").asString()=="policyLimits" &&
              field(manifest,"operation").asString()=="apply" &&
              field(manifest,"machineCode").asString()==machine &&
              field(manifest,"siteId").asString()==next.siteId &&
              field(manifest,"revision").asNumber()==next.revision &&
              field(manifest,"sha256").asString()==next.sha &&
              field(manifest,"filesSha256").asString()==sha256Hex(readFile(path+"/FILES.sha256")) &&
              field(manifest,"approvedSha256").asString()==sha256Hex(approvedBytes),"manifest");
        trusted(root+"/transaction.json",false);
        const auto record=json::JsonParser(readFile(root+"/transaction.json"),8,128).parse();
        const auto& phase=field(record,"phase").asString();
        // 掉电跨过软链切换但日志未落盘时等待发布器重验，不能自行认领新代。
        if (phase=="committed") {
            check(field(record,"revision").asNumber()==next.revision &&
                  field(record,"sha256").asString()==next.sha,"transaction.revision");
        } else {
            check((phase=="aborted" || phase=="prepared" || phase=="staged" || phase=="renamed") &&
                  field(record,"baseSha").asString()==next.sha,"transaction.baseSha");
        }
        const auto receipt=sha256Hex(approvedBytes)+"\n"+sha256Hex(manifestBytes)+"\n"+
            sha256Hex(readFile(path+"/manifest.sig"))+"\n"+next.sha+"\n"+name+"\n";
        check(readFile(path+"/.verified")==receipt && name==target(root),".verified/current");
        const int old=active_.load();
        if (old>=0) {
            const auto& prior=slots_[old];
            check(next.revision>=prior.revision && !std::strcmp(prior.siteId,next.siteId) &&
                  next.bindingVersion==prior.bindingVersion && next.periodMs==prior.periodMs,"revision/binding");
            if (next.revision==prior.revision) {
                check(!std::strcmp(next.sha,prior.sha),"revision.sha");
                return true;
            }
        }
        const int slot=old==0 ? 1 : 0;
        check(!readers_[slot].load(),"busy");
        slots_[slot]=next;
        active_.store(slot);
        return true;
    } catch (const std::exception& failure) {
        error=failure.what();
    }
#else
    error="站级发布只支持 Linux";
#endif
    return false;
}
} // namespace edge_gateway
