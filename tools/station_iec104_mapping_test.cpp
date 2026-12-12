#include "edge_gateway/station_iec104_mapping.hpp"
#include "station_iec104_fixture.hpp"
#include <limits>
#include <iostream>
using namespace edge_gateway;
int main() {
    try {
        auto json = test104::mapping();
        auto m = I104Mapping::compile(json);
        REQUIRE(m.points.size() == 8 && m.catalog.size() == 3 && m.digest.size() == 64);
        auto bad = [&](std::string before, std::string after) {
            auto s = json;
            auto pos = s.find(before);
            REQUIRE(pos != s.npos);
            s.replace(pos, before.size(), after);
            try {
                I104Mapping::compile(s);
            } catch (const std::exception &) {
                return;
            }
            throw std::runtime_error("accepted invalid " + after);
        };
        for (auto k : {"index", "pointIndex", "registerAddress", "address", "register"})
            bad("\"ca\":1", std::string("\"") + k + "\":2,\"ca\":1");
        for (auto ca : {"0", "65535", "-1", "1.5"})
            bad("\"ca\":1", "\"ca\":" + std::string(ca));
        for (auto generation : {"1.00000000000000001", "1e2", "9007199254740992"})
            bad("\"mappingGeneration\":1", "\"mappingGeneration\":" + std::string(generation));
        bad("\"schemaVersion\":1", "\"schemaVersion\":1.0");
        bad("\"allowedDirections\":[1,2]", "\"allowedDirections\":[1e0,2]");
        for (auto ioa : {"0", "16777216", "10.00000000000000001", "1e2"})
            bad("\"ioa\":10", "\"ioa\":" + std::string(ioa));
        bad("\"ioa\":11", "\"ioa\":10");
        bad("\"periodMs\":5000", "\"periodMs\":5e3");
        bad("\"selectTtlMs\":50", "\"selectTtlMs\":50.0");
        bad("\"commandDeadlineMs\":150", "\"commandDeadlineMs\":15e1");
        bad("\"scale\":2", "\"scale\":0");
        bad("\"scale\":2", "\"scale\":NaN");
        bad("\"offset\":1", "\"offset\":1e500");
        bad("\"deadband\":2", "\"deadband\":-1");
        bad("\"min\":0,\"max\":1", "\"min\":2,\"max\":1");
        bad("\"min\":-100,\"max\":100,\"scale\"", "\"min\":-101,\"max\":100,\"scale\"");
        bad("\"commandRef\":\"Sc\"", "\"commandRef\":\"missing\"");
        bad("\"commandRef\":\"Sc\",", "");
        bad("\"selectRequired\":true", "\"selectRequired\":false");
        bad("\"access\":\"dispatch\"", "\"access\":\"read\"");
        bad("\"unit\":\"kW\"", "\"unit\":\"MW\"");
        bad("\"schemaVersion\":1", "\"schemaVersion\":1,\"schemaVersion\":1");
        bad("\"allowedDirections\":[1,2]", "\"allowedDirections\":[0,2]");
        auto &p = m.points.at({true, 1, 22});
        REQUIRE(p.toWire(3) == -5 && p.fromWire(-5) == 3 && !p.fromWire(1000));
        REQUIRE(!p.fromWire(std::numeric_limits<double>::quiet_NaN()) &&
                !p.fromWire(std::numeric_limits<double>::infinity()));
        auto read = m.points.at({false, 1, 10});
        REQUIRE(!read.toWire(std::numeric_limits<double>::max()));
        auto over = p;
        over.scale = 1e-310;
        REQUIRE(!over.fromWire(100));
        return 0;
    } catch (const std::exception &e) {
        std::cerr << e.what() << '\n';
        return 1;
    }
}
