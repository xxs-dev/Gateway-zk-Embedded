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
Cases wiringTests();
Cases releaseTests();

struct State : LiveState {
    Deadline time = Deadline{} + 20s;
    Generation current = 3;
    Deadline now() const override { return time; }
    Generation generation(const std::string&) const override { return current; }
};

struct Locked : LockHandle {
    std::shared_ptr<Keys> active;
    std::string key;
    Generation generation;
    std::function<void()> duringCheck;
    Locked(std::shared_ptr<Keys> held, std::string name, Generation current)
        : active(std::move(held)), key(std::move(name)), generation(current) {}
    ~Locked() override { active->erase(key); }
    bool holds(const std::string& name, Generation current) const override {
        if (duringCheck) duringCheck();
        return key == name && generation == current && active->count(key);
    }
};

struct Locks : ExclusiveLocks {
    std::shared_ptr<Keys> active = std::make_shared<Keys>();
    unsigned calls = 0;
    std::function<void()> duringCheck;
    Result<Lock> tryAcquire(const std::string& key, Generation generation) override {
        ++calls;
        if (!active->insert(key).second) return Error{ErrorCode::Busy, key, "已占用"};
        auto lock = std::make_unique<Locked>(active, key, generation);
        lock->duringCheck = [this] { if (duringCheck) duringCheck(); };
        return Lock(std::move(lock));
    }
};

struct Fixture {
    ProfileRecord record;
    BoardEvidence evidence;
    Binding binding;
    std::shared_ptr<State> state = std::make_shared<State>();
    Fixture();
    Result<Detection> bound() const { return detect(evidence, {record}, binding, state); }
};
}
