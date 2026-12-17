#pragma once

#include "../../../src/hal/bridge/ota_records.hpp"
#include "edge_gateway/ota_service.hpp"
#include <filesystem>
#include <fstream>
#include <iostream>
#include <sys/file.h>
#include <thread>

namespace workflow {
namespace fs = std::filesystem;
using namespace edge_gateway;
using namespace edge_gateway::hal;
using namespace edge_gateway::hal::bridge;
using linux_detail::sha256Hex;
using namespace std::chrono_literals;
inline const fs::path etc = installation, staging = records::staging, root = records::root;
inline const std::string units = "can-driver@bus.service,dio-driver@io.service";
inline const std::string board = "device=chip01\nvendor=Tronlong\nproduct=MockBoard\ncarrierRevision=A\nwiringRevision=W1\ngeneration=3\n";

inline void put(const fs::path& file, const std::string& bytes) {
    std::ofstream out(file);
    out << bytes;
    out.close();
    require(out.good(), "无法写入测试文件 " + file.string());
}
inline std::string get(const fs::path& file) {
    std::ifstream input(file);
    return {std::istreambuf_iterator<char>(input), {}};
}
inline void command(const std::string& line) {
    require(!std::system(line.c_str()), "测试命令失败 " + line);
}
inline void denied(std::function<void()> call, const std::string& reason) {
    try { call(); }
    catch (const std::exception& e) {
        require(std::string(e.what()).find(reason) != std::string::npos, "拒绝点不符 " + std::string(e.what()));
        return;
    }
    throw std::runtime_error("没有阻断 " + reason);
}
void maintenance();
void direct(const std::string& token = {});
void legacyJobs(const std::string&, OtaConfig, OtaRequest);
void recoveryCases(const std::string&, OtaConfig, OtaRequest);
void oppositeMqtt(OtaConfig);
void scanDuringWitness(OtaConfig);
void proofCases(OtaService&,const OtaRequest&,const std::string&);
void interruptedReservation(const std::string&);
void machineView(OtaService&, const std::string&);
void invalidMachines(OtaService&, OtaRequest);
void slowWriter(OtaService&, OtaRequest, bool);
void finishWriter(OtaService&);
void stopDiscard(OtaService&, const OtaRequest&, bool before = false);
void failSync(const fs::path&, const std::function<void()>&);
void checkpoint(const std::string&, OtaService&, const std::string&);
void legacyRollback(OtaConfig, const OtaRequest&);
void upgrade(const std::string& name);
}
