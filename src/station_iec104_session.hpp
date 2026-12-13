#pragma once
#include "station_iec104_wire.hpp"
#include <deque>
#include <variant>
#include <unistd.h>

namespace edge_gateway::i104 {
using Key = std::pair<unsigned, unsigned>;
struct Fd {
    int fd = -1;
    explicit Fd(int f = -1) : fd(f) {}
    ~Fd() {
        if (fd >= 0)
            ::close(fd);
    }
    Fd(const Fd &) = delete;
    Fd &operator=(const Fd &) = delete;
};
// Point pointers are stable within an approved mapping; reload destroys sessions before replacing it.
struct QueuedData {
    const I104Point *point;
    unsigned oa, cause;
    Sample observation; // Immutable W record (or missing at W), with live, revocable fences.
    CcuId serial = 0;
};
using Outbound = std::variant<Bytes, QueuedData>;
struct Selection {
    CcuId id;
    CcuIntent intent;
    Bytes canonical;
    bool awaiting = false;
};
struct Baseline {
    i104::PointValue value;
    std::int64_t time;
    CcuId serial = 0;
};
struct Session {
    explicit Session(int f) : socket(f) {}
    Fd socket;
    std::string id, group, subject;
    std::set<unsigned> oas;
    bool active = false, everStarted = false, close = false, resyncNeeded = false;
    std::int64_t opened = 0, activity = 0, t2Since = 0;
    std::optional<std::int64_t> testAt;
    unsigned vs = 0, vr = 0, ack = 0, received = 0;
    std::deque<std::int64_t> unacked;
    Bytes input, out;
    size_t outPos = 0;
    std::deque<Outbound> ordered, urgent;
    std::map<Key, Outbound> analog;
    struct Subscription {
        unsigned oa;
        CcuId generation, water, eventCursor;
    };
    std::map<unsigned, Subscription> subscribed;
    size_t giRemaining = 0;
    // Only one I-frame may be serialized ahead of the transport. U/S replies may follow it.
    std::optional<QueuedData> sending;
    CcuId generation = 0, serial = 0;
    PointValue encoded;
    std::map<Key, Baseline> sent, staged;
    bool flush(const I104Listener &, CcuId mappingGeneration, std::int64_t now);
    std::map<Key, Selection> selections;
    struct Pending {
        Bytes act;
        bool reportedUnknown = false;
    };
    std::map<CcuId, Pending> pending;
    template<class Confirm> void complete(I104IntentPort &port, I104Diagnostics &diag, std::int64_t now,
                                          Confirm confirm) {
        if (port.deferred()) {
            for (auto it = selections.begin(); it != selections.end();) {
                auto &selection = it->second;
                bool expired = now >= selection.intent.commandDeadlineMonoMs;
                if (selection.awaiting) {
                    auto status = expired ? I104Outcome::Failed : port.outcome(selection.id);
                    if (status == I104Outcome::Pending) { ++it; continue; }
                    auto act = selection.canonical;
                    act.at(act.size() - 1) |= 128;
                    bool rejected = status != I104Outcome::Executed;
                    confirm(act, 7, rejected);
                    if (rejected) ++diag.rejected;
                    if (status == I104Outcome::Unknown) ++diag.unknownTransactions;
                    selection.awaiting = false;
                    expired |= rejected;
                }
                if (expired) {
                    port.cancel(selection.id);
                    it = selections.erase(it);
                } else ++it;
            }
        }
        for (auto it = pending.begin(); it != pending.end();) {
            auto result = port.outcome(it->first);
            if (result == I104Outcome::Pending) { ++it; continue; }
            if (port.deferred()) {
                confirm(it->second.act, 7, result != I104Outcome::Executed);
                if (result == I104Outcome::Executed) ++diag.acceptedTransactions;
                else ++diag.rejected;
            }
            if (result == I104Outcome::Executed) confirm(it->second.act, 10, false);
            else if (result == I104Outcome::Failed) ++diag.failedTransactions;
            else {
                if (!it->second.reportedUnknown) ++diag.unknownTransactions;
                it->second.reportedUnknown = true;
                if (!port.deferred()) { ++it; continue; }
            }
            it = pending.erase(it);
        }
    }
};
} // namespace edge_gateway::i104
