#pragma once
#include <stdexcept>
#include <string>
#define REQUIRE(x)                                                                                           \
    do {                                                                                                     \
        if (!(x))                                                                                            \
            throw std::runtime_error(std::string(__FILE__) + ":" + std::to_string(__LINE__) + ": " #x);      \
    } while (false)
namespace test104 {
inline std::string mapping(unsigned generation = 1) {
    std::string json =
        R"({"schemaVersion":1,"mappingGeneration":)" + std::to_string(generation) + R"(,"commandCatalog":{)";
    for (std::string type : {"Sc", "Dc", "Se"}) {
        auto se = type == "Se";
        auto dc = type == "Dc";
        if (type != "Sc")
            json += ",";
        json +=
            '"' + type + R"(":{"type":")" +
            (se   ? "C_SE_NC_1"
             : dc ? "C_DC_NA_1"
                  : "C_SC_NA_1") +
            R"(","stationId":"station","physicalDeviceId":"pcs","controlDimension":"activePower","allowedDirections":)" +
            (se   ? "[0,1,2]"
             : dc ? "[1,2]"
                  : "[0,1]") +
            R"(,"allowedQualifiers":[0,1],"selectRequired":true,"selectTtlMs":50,"commandDeadlineMs":150,"min":-100,"max":100,"unit":"kW"})";
    }
    json +=
        R"(},"points":[{"ca":1,"ioa":10,"type":"M_ME_NC_1","device":"device","pointCode":"P","unit":"kW","scale":2,"offset":1,"deadband":2,"periodMs":5000,"access":"read"},
{"ca":1,"ioa":11,"type":"M_SP_NA_1","device":"device","pointCode":"S","access":"read"},
{"ca":1,"ioa":12,"type":"M_DP_NA_1","device":"device","pointCode":"D","access":"read"},
{"ca":1,"ioa":13,"type":"M_SP_TB_1","device":"device","pointCode":"S","soe":"deviceEvent","access":"read"},
{"ca":1,"ioa":14,"type":"M_DP_TB_1","device":"device","pointCode":"D","soe":"deviceEvent","access":"read"},
{"ca":1,"ioa":20,"type":"C_SC_NA_1","device":"EMS_CORE","pointCode":"SC","access":"dispatch","commandRef":"Sc","selectRequired":true,"unit":"kW","min":0,"max":1},
{"ca":1,"ioa":21,"type":"C_DC_NA_1","device":"EMS_CORE","pointCode":"DC","access":"dispatch","commandRef":"Dc","selectRequired":true,"unit":"kW","min":0,"max":3},
{"ca":1,"ioa":22,"type":"C_SE_NC_1","device":"EMS_CORE","pointCode":"SE","access":"dispatch","commandRef":"Se","selectRequired":true,"unit":"kW","min":-100,"max":100,"scale":-2,"offset":1}]})";
    return json;
}
} // namespace test104
