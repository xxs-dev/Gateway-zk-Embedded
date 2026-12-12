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
    Bytes encodeAt(std::int64_t now, int zone) const {
        return data(*point, oa, cause, encode(*point, observation, now, zone));
    }
};
using Outbound = std::variant<Bytes, QueuedData>;
struct Selection {
    CcuId id;
    CcuIntent intent;
    Bytes canonical;
};
struct Baseline {
    i104::PointValue value;
    std::int64_t time;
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
    std::map<Key, Baseline> baseline;
    std::map<Key, Selection> selections;
    struct Pending {
        Bytes act;
        bool reportedUnknown = false;
    };
    std::map<CcuId, Pending> pending;
};
} // namespace edge_gateway::i104
