#pragma once
#include "edge_gateway/station_ccu_egress_gate.hpp"
#include <map>
#include <optional>
#include <set>

namespace edge_gateway {
enum class I104Type : unsigned {
    Sp = 1,
    Dp = 3,
    Me = 13,
    SpTime = 30,
    DpTime = 31,
    Sc = 45,
    Dc = 46,
    Se = 50,
    Gi = 100,
    Clock = 103
};
struct I104CatalogEntry {
    PhysicalResourceKey resource;
    I104Type type{};
    std::set<unsigned> directions, qualifiers;
    std::string unit;
    double min = 0, max = 0;
    int selectTtlMs = 0, commandDeadlineMs = 0;
};
struct I104Point {
    unsigned ca = 0, ioa = 0;
    I104Type type{};
    std::string device, pointCode, unit, commandRef;
    double scale = 1, offset = 0, deadband = 0, min = 0, max = 0;
    int periodMs = 0;
    bool command() const { return type == I104Type::Sc || type == I104Type::Dc || type == I104Type::Se; }
    bool event() const { return type == I104Type::SpTime || type == I104Type::DpTime; }
    std::optional<float> toWire(double engineering) const;
    std::optional<double> fromWire(double wire) const;
};
// Only compile bytes delivered by an external signed configuration/approval boundary.
struct I104Mapping {
    CcuId generation = 0;
    std::string digest;
    std::map<std::string, I104CatalogEntry> catalog;
    std::map<std::tuple<bool, unsigned, unsigned>, I104Point> points;
    std::set<unsigned> commonAddresses;
    static I104Mapping compile(const std::string &approvedJson);
};
} // namespace edge_gateway
