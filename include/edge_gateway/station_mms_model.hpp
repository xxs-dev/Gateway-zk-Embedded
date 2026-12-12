#pragma once
#include "edge_gateway/station_ccu_egress_gate.hpp"

namespace edge_gateway::mms {
// Typed SCL import boundary: one selected IED, resolved type templates, ordered FCDA members.
// No internal point numbers, register addresses or runtime command bodies in the engineering input.
struct Attribute {
    std::string name, type, fc, unit, logicalDevice, pointCode, commandId;
    int multiplier = 0; // decimal exponent, engineering value = wire value * 10^multiplier
    bool sbo = false;
};
struct Object {
    std::string name, cdc;
    std::vector<Attribute> values;
    bool quality = false, timestamp = false;
};
struct Node {
    std::string lnClass, instance, nameSpace;
    std::vector<Object> objects;
};
struct LogicalDevice {
    std::string name;
    std::vector<Node> nodes;
};
struct DataSet {
    std::string name;
    std::vector<std::string> members; // LD/LN.DO.DA; order is significant
};
struct ReportControl {
    std::string name, dataSet;
};
struct Scl {
    std::string format, ied, edition, revision;
    CcuId generation = 0;
    std::vector<LogicalDevice> devices;
    std::vector<DataSet> dataSets;
    std::vector<ReportControl> reports;
};
struct Point {
    std::string node, logicalDevice, pointCode, reference, cdc, type, fc, unit;
    int multiplier = 0;
    std::uint32_t maxAgeMs = 0;
    std::string commandId; // empty = no control permission
    CcuId authorityId = 0; // approved SAS1 time authority for readable points
};
struct Command {
    PhysicalResourceKey resource;
    double min = 0, max = 0;
    unsigned qualifier = 0;
    std::int64_t selectMs = 0, deadlineMs = 0;
};
struct Catalog {
    std::string ied, edition, revision, standardNamespace;
    CcuId generation = 0;
    // Exact class inventory for this edition and separately signed owner extensions.
    std::set<std::string> standardClasses;
    std::map<std::string, std::string> extensions;
    std::vector<Point> points;
    std::map<std::string, Command> commands;
};
struct Artifacts {
    std::string cid, mapping, cidSha256, mappingSha256, signingDigest;
};
class Model {
  public:
    static Artifacts compile(const Scl &, const Catalog &);
    // The expected digest must come from the independently authenticated project manifest.
    static Model load(const Scl &, const Catalog &, const Artifacts &, const std::string &expectedDigest);
    const std::string &digest() const { return digest_; }
    CcuId generation() const { return generation_; }
    const auto &directory() const { return points_; }
    const auto &dataSets() const { return sets_; }
    const auto &reports() const { return reports_; }

  private:
    friend class Server;
    Model() = default;
    Artifacts build(const Scl &, const Catalog &);
    std::string digest_;
    CcuId generation_ = 0;
    std::map<std::string, Point> points_;
    std::map<std::string, Command> commands_;
    std::map<std::string, std::vector<std::string>> sets_;
    std::map<std::string, std::string> reports_;
};
} // namespace edge_gateway::mms
