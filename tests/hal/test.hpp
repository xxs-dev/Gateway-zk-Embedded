#pragma once

#include "edge_gateway/hal/board.hpp"

#include <stdexcept>

namespace hal_test {
using namespace edge_gateway::hal;
using namespace std::chrono_literals;

#define CHECK(condition) do { if (!(condition)) throw std::runtime_error( \
    std::string(__FILE__) + ":" + std::to_string(__LINE__) + " " #condition); } while (false)

template<class T>
void fails(const Result<T>& result, ErrorCode code) {
    CHECK(!result);
    if (result.error().code != code)
        throw std::runtime_error(result.error().resource + " " + result.error().reason);
}

using Cases = std::map<std::string, void (*)()>;
Cases profileTests();
Cases backendTests();
Cases transportTests();
Cases releaseTests();

struct Locks : ExclusiveLocks {
    std::shared_ptr<std::set<std::string>> active = std::make_shared<std::set<std::string>>();
    Result<Lease> tryAcquire(const std::string& key, Generation generation) override {
        if (!active->insert(key).second) return Error{ErrorCode::Busy, key, "已占用"};
        return Lease(key, generation, [held = active, key] { held->erase(key); });
    }
};

struct Fixture {
    ProfileRecord record;
    BoardEvidence evidence;
    Binding binding;
    Deadline now = Deadline{} + 20s;
    Fixture();
    Result<Detection> bound() const { return detect(evidence, {record}, binding, now); }
};
}
