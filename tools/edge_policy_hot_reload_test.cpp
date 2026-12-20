#include "edge_gateway/edge_policy_model_store.hpp"
#include "../src/ota_query_sha256.hpp"
#include "edge_gateway/graph_ems_engine.hpp"
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iostream>
#include <new>
#include <sstream>
#include <thread>
#include <sys/stat.h>
#include <unistd.h>

// 只在测试进程统计当前线程的分配，避免把并发加载文件的分配算到推理上。
static thread_local std::size_t allocations = 0;
void* operator new(std::size_t size) {
    ++allocations;
    if (auto* ptr = std::malloc(size ? size : 1)) return ptr;
    throw std::bad_alloc();
}
void* operator new[](std::size_t size) { return ::operator new(size); }
void operator delete(void* ptr) noexcept { std::free(ptr); }
void operator delete[](void* ptr) noexcept { std::free(ptr); }
void operator delete(void* ptr, std::size_t) noexcept { std::free(ptr); }
void operator delete[](void* ptr, std::size_t) noexcept { std::free(ptr); }

using namespace edge_gateway;
using ota_query_detail::sha256Hex;
namespace {
#define CHECK(expr) do { if (!(expr)) { std::cerr << "失败行 " << __LINE__ << '\n'; std::exit(1); } } while (false)
void writeFile(const std::string& path, const std::string& data) {
    std::ofstream out(path, std::ios::binary);
    CHECK(out << data);
}

void linkTo(const std::string& root, const std::string& name) {
    CHECK(symlink(("releases/" + name).c_str(), (root + "/next").c_str()) == 0);
    CHECK(rename((root + "/next").c_str(), (root + "/current").c_str()) == 0);
}

void checkShadow(EdgePolicyModelStore& store) {
    MemoryStoreConfig memory;
    memory.sharedMemoryName = "policy_shadow_" + std::to_string(getpid());
    memory.maxLatestPoints = 80;
    memory.maxPendingWrites = 8;
    memory.maxPersistentSamples = 32;
    {
        MemoryPointStore points(memory);
        PointStoreRouter router;
        router.addStore(memory.sharedMemoryName, points);
        GraphEmsNodeConfig node;
        node.id = "shadow";
        node.type = "policyModel";
        node.params = {{"ratedKw","30"},{"featureIndexes.count","48"},{"activeOutput","49"},
            {"versionOutput","50"},{"inferenceUsOutput","51"},{"clipDeltaKwOutput","52"},
            {"fallbackReasonOutput","53"},{"rollbackReasonOutput","54"}};
        for (unsigned i = 0; i < 54; ++i) {
            PointStoreRoute route;
            route.index = i + 1;
            route.protocolType = "ems_virtual";
            route.sharedMemoryName = memory.sharedMemoryName;
            route.machineCode = "test";
            route.meterCode = "EMS";
            route.pointCode = "p" + std::to_string(i);
            router.addRoute(route);
            if (i >= 48) continue;
            node.params["featureIndexes." + std::to_string(i)] = std::to_string(route.index);
            PointValue point;
            point.index = route.index;
            point.ts = 10;
            point.quality = 1;
            point.value = i == 18 ? 50 : i == 19 || i == 20 ? 30 :
                          i >= 24 && i < 27 ? -1 : i >= 27 && i < 30 ? 1 : 0;
            CHECK(router.putLatestByIndex(point).accepted);
        }
        GraphEmsConfig config;
        config.nodes.push_back(node);
        GraphEmsEngine engine(config, router);
        GraphEmsEngineOptions options;
        options.policyStore = &store;
        engine.setOptions(options);
        auto result = engine.runOnce(10);
        CHECK(result.deviceWrites == 0 && result.latestWrites == 6 && result.errors.empty());
        CHECK(router.peekPendingWrites().empty() && engine.policyObservation().version == 1);
        CHECK(router.getLatestByIndex(49, 10)->value == 1 && router.getLatestByIndex(50, 10)->value == 1);
        CHECK(router.getLatestByIndex(52, 10)->value == 1 && router.getLatestByIndex(53, 10)->value == 0);
    }
    MemoryPointStore::cleanupOrphanedSegment(memory.sharedMemoryName);
}

void fixture(const std::string& path, unsigned version, const std::string& expected = "2",
             const std::string& sign = "positiveCharge", const std::string& schema = "0xc172b13b") {
    std::string bytes(120, '\0');
    auto put = [&](unsigned at, std::uint32_t value) { std::memcpy(&bytes[at], &value, 4); };
    bytes.replace(0, 8, "GWEBDT01");
    put(8, 1); put(12, version); put(16, kPolicySchemaHash); put(20, (7<<16) | 48);
    put(24, 1); put(28, 1); put(32, 1);
    put(36, 0xc43f5bed); // 单个常数叶子的载荷校验值。
    put(64, 0x3f800000); put(104, 0xffff); put(116, 0x40000000);
    writeFile(path + "/model.ebdt", bytes);
    std::ostringstream vectors;
    vectors << R"({"schemaHash":"0xc172b13b","signConvention":"positiveCharge","vectors":[{"name":"sample","features":[)";
    for (int i = 0; i < 48; ++i)
        vectors << (i ? "," : "") << (i == 18 ? 50 : i == 19 || i == 20 ? 30 : i >= 24 && i < 27 ? -1 :
            i >= 27 && i < 30 ? 1 : 0);
    vectors << "],\"valid\":[1";
    for (int i = 1; i < 48; ++i) vectors << ",1";
    vectors << "],\"expected\":[" << expected << ",0,0,0,0,0,1]}]}";
    writeFile(path + "/golden_vectors.json", vectors.str());
    const auto manifest = std::string(R"({"manifestVersion":1,"modelVersion":)") + std::to_string(version) +
        R"(,"modelFile":"model.ebdt","modelSha256":")" + sha256Hex(bytes) +
        R"(","goldenVectorsFile":"golden_vectors.json","goldenVectorsSha256":")" + sha256Hex(vectors.str()) +
        R"(","schemaHash":")" + schema + R"(","signConvention":")" + sign +
        R"(","featureCount":48,"outputCount":7,"maxTolerance":0.0001,"allowedMachineCodes":["test"]})";
    writeFile(path + "/model_manifest.json", manifest);
    writeFile(path + "/.verified", sha256Hex(manifest));
}
}

int main(int argc, char** argv) {
    umask(0022);
    if (argc == 2) {
        fixture(argv[1], 1);
        return 0;
    }
    char name[] = "/tmp/policy-XXXXXX";
    CHECK(mkdtemp(name));
    const std::string root(name);
    CHECK(!mkdir((root + "/releases").c_str(), 0755));
    const auto a = root + "/releases/a", b = root + "/releases/b";
    CHECK(!mkdir(a.c_str(), 0755) && !mkdir(b.c_str(), 0755));
    EdgePolicyModelStore store(getuid());
    PolicyFeatureFrame frame{};
    frame.signConvention = PolicySignConvention::PositiveCharge;
    CHECK(!store.infer(frame).valid);
    fixture(a, 1);
    linkTo(root, "a");
    CHECK(!store.reload(root, "other", 10));
    CHECK(store.reload(root, "test", 10));
    CHECK(std::atomic<std::uint32_t>{0}.is_lock_free() && std::atomic<std::uint64_t>{0}.is_lock_free());
    const auto before = allocations;
    const auto first = store.infer(frame);
    for (unsigned i = 0; i < 1000; ++i) CHECK(store.infer(frame).valid);
    CHECK(allocations == before);
    CHECK(first.valid && first.version == 1 && first.action.p[0].kw == 2);
    checkShadow(store);
    linkTo(root, "b");
    fixture(b, 2, "2.00011");
    CHECK(!store.reload(root, "test", 12));
    fixture(b, 2, "2", "positiveDischarge");
    CHECK(!store.reload(root, "test", 12));
    fixture(b, 2, "2", "positiveCharge", "0xdeadbeef");
    CHECK(!store.reload(root, "test", 12));
    fixture(b, 2);
    writeFile(b + "/model.ebdt", "bad");
    CHECK(!store.reload(root, "test", 12));
    fixture(b, 2);
    writeFile(b + "/golden_vectors.json", "[]");
    CHECK(!store.reload(root, "test", 12));
    fixture(b, 2);
    writeFile(b + "/.verified", "bad");
    CHECK(!store.reload(root, "test", 12) && store.infer(frame).version == 1);
    fixture(b, 2, "2.00009");
    CHECK(store.reload(root, "test", 20));
    const auto second = store.infer(frame);
    CHECK(second.version == 2);
    fixture(b, 3, "3");
    CHECK(!store.reload(root, "test", 21));
    store.reportFault(first.generation, PolicyFallbackReason::Timeout, 22);
    CHECK(!store.processRollback());
    store.reportFault(second.generation, PolicyFallbackReason::Drift, 23);
    CHECK(store.processRollback() && store.infer(frame).version == 1);
    CHECK(store.rollbackReason() == PolicyFallbackReason::Drift);
    fixture(b, 2, "2.00009");
    CHECK(!store.reload(root, "test", 24));
    fixture(b, 3);
    CHECK(store.reload(root, "test", 25) && store.infer(frame).version == 3);
    store.reportFault(store.infer(frame).generation, PolicyFallbackReason::Timeout, 25 + store.kObservationMs);
    CHECK(!store.processRollback());
    EdgePolicyModelStore single(getuid());
    CHECK(single.reload(root, "test", 26));
    single.reportFault(single.infer(frame).generation, PolicyFallbackReason::LowConfidence, 27);
    CHECK(single.processRollback() && !single.infer(frame).valid);
    CHECK(!single.reload(root, "test", 28));
    std::atomic<bool> running{true};
    std::thread reader([&] {
        while (running.load()) {
            const auto result = store.infer(frame);
            CHECK(result.valid && (result.version == 1 || result.version == 3) && result.action.p[0].kw == 2);
            std::this_thread::yield();
        }
    });
    unsigned switched = 0;
    for (int i = 0; i < 100; ++i) {
        linkTo(root, i % 2 ? "b" : "a");
        if (store.reload(root, "test", 30 + i)) ++switched;
    }
    running.store(false);
    reader.join();
    CHECK(switched);
    for (const auto& dir : {a, b}) {
        for (const auto* file : {"/model.ebdt", "/golden_vectors.json", "/model_manifest.json", "/.verified"})
            CHECK(!unlink((dir + file).c_str()));
        CHECK(!rmdir(dir.c_str()));
    }
    CHECK(!unlink((root + "/current").c_str()));
    CHECK(store.reload(root, "test", 200) && !store.infer(frame).valid);
    CHECK(!rmdir((root + "/releases").c_str()) && !rmdir(name));
    std::cout << "并发切换 " << switched << " 次，坏包拒载、回退和观察窗检查通过\n";
}
