#pragma once

#include "edge_gateway/hal/board.hpp"

#include <stdexcept>
#include <mutex>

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
    std::function<void()> duringTime, duringGeneration;
    Deadline now() const override {
        if (duringTime) duringTime();
        return time;
    }
    Generation generation(const std::string&) const override {
        if (duringGeneration) duringGeneration();
        return current;
    }
    Deadline commitTime() const noexcept override { return time; }
};

// 表内每组键共用一个不可复用的编号，旧句柄析构时不能释放后来接管的同名键。
struct LockTable {
    std::mutex mutex;
    std::map<std::string, Generation> owners;
    Generation next = 0;
    std::map<Generation, std::weak_ptr<WaitCancellation>> waiting;

    void eraseGroup(Generation id) {
        auto entry = waiting.find(id);
        if (entry != waiting.end()) {
            if (auto reader = entry->second.lock()) reader->signal();
            waiting.erase(entry);
        }
        for (auto entry = owners.begin(); entry != owners.end();) {
            if (entry->second == id) entry = owners.erase(entry);
            else ++entry;
        }
    }
    void revoke(const std::string& key) {
        std::lock_guard guard(mutex);
        if (owners.count(key)) eraseGroup(owners.at(key));
    }
    bool empty() { std::lock_guard guard(mutex); return owners.empty(); }
    auto size() { std::lock_guard guard(mutex); return owners.size(); }
    auto count(const std::string& key) { std::lock_guard guard(mutex); return owners.count(key); }
};

struct TableProtection : LockProtection {
    std::unique_lock<std::mutex> held;
    LockTable& table;
    Generation number;
    TableProtection(LockTable& active, Generation id) : held(active.mutex), table(active), number(id) {}
    void notifyOnRelease(std::weak_ptr<WaitCancellation> reader) override {
        table.waiting[number] = std::move(reader);
    }
};

struct Locked : LockHandle {
    std::shared_ptr<LockTable> table;
    Keys keys;
    Generation generation, id;
    std::function<void()> duringCheck;
    Locked(std::shared_ptr<LockTable> active, Keys group, Generation current, Generation number)
        : table(std::move(active)), keys(std::move(group)), generation(current), id(number) {}
    ~Locked() override { release(); }
    void release() noexcept override {
        if (!id) return;
        std::lock_guard guard(table->mutex);
        table->eraseGroup(id);
    }
    Protection protect(const Keys& expected, Generation current) const override {
        if (keys != expected || generation != current) return {};
        // 模拟各键查询可能耗时。查询完才一次锁表，整组核对后保持到动作结束。
        for (std::size_t i = 0; i < keys.size(); ++i) if (duringCheck) duringCheck();
        auto guard = std::make_unique<TableProtection>(*table, id);
        for (const auto& key : keys)
            if (!table->owners.count(key) || table->owners.at(key) != id) return {};
        return guard;
    }
};

struct Locks : ExclusiveLocks {
    std::shared_ptr<LockTable> active = std::make_shared<LockTable>();
    unsigned calls = 0;
    std::function<void()> duringCheck;
    unsigned failInsertAt = 0;
    Result<Lock> tryAcquire(const Keys& keys, Generation generation) override {
        // 句柄先于表锁构造，异常或抢占失败时一定先解表锁，再析构句柄。
        auto lock = std::make_unique<Locked>(active, keys, generation, 0);
        lock->duringCheck = [this] { if (duringCheck) duringCheck(); };
        std::lock_guard guard(active->mutex);
        ++calls;
        for (const auto& key : keys)
            if (active->owners.count(key)) return Error{ErrorCode::Busy, key, "已占用"};
        const auto id = ++active->next;
        unsigned inserted = 0;
        try {
            for (const auto& key : keys) {
                if (++inserted == failInsertAt) throw std::bad_alloc();
                active->owners.emplace(key, id);
            }
        } catch (...) {
            active->eraseGroup(id);
            throw;
        }
        lock->id = id;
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
