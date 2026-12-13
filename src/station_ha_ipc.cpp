#include "edge_gateway/station_ha_ipc.hpp"
#include "station_daemon.hpp"

namespace edge_gateway {
using namespace daemon;
bool StationHaGrant::live(const std::string &peer, CcuId expected) const {
    return term && term == expected && !peer.empty() && owner == peer && stationMonotonicMs() < untilMonoMs;
}
StationHaClient::StationHaClient(std::string station, std::string socket, std::string peer, std::string keyFile)
    : station_(std::move(station)), ipc_(socket, peer, keyFile, 150) {
    Fd dir;
    checkSocketPath(socket, dir);
    readFile(keyFile, true);
}
std::optional<StationHaGrant> StationHaClient::request(const std::string &op, CcuId term) const {
    auto reply = ipc_.call(op, Writer().beginObject().field("stationId", station_)
                                  .field("term", std::to_string(term)).endObject().text());
    if (!reply.ok)
        return {};
    auto v = parseJson(reply.payload);
    require(text(v, "stationId") == station_);
    return StationHaGrant{text(v, "owner"), number(text(v, "term")), integer(v, "untilMonoMs")};
}
void runStationHaWitness(const std::string &configPath, bool validate) {
    auto v = config(configPath);
    fields(v, {"stationId", "socketPath", "hmacKeyFile", "termLedger", "leaseMs", "nodeA", "nodeB"});
    const auto station = id(v, "stationId"), path = text(v, "socketPath");
    const auto peers = localPeers({id(v, "nodeA"), id(v, "nodeB"), "ccu"});
    const auto key = readFile(text(v, "hmacKeyFile"), true);
    const auto duration = positive(v, "leaseMs", 10000);
    require(duration >= 200);
    Fd ledger, parent;
    checkSocketPath(path, parent);
    ledgerFile(ledger, text(v, "termLedger"));
    if (validate)
        return;
    // Keep the commissioned inode locked across all grants. A restart forgets the owner, not the
    // durable high-water mark. Never reply to a new claim until the next term has reached disk.
    struct stat st{};
    require(!flock(ledger.n, LOCK_EX | LOCK_NB) && !fstat(ledger.n, &st));
    StationHaGrant grant{"", static_cast<CcuId>(st.st_size), 0};
    bool failed = false;
    auto expire = [&] {
        if (failed)
            throw std::runtime_error("term reservation failed");
        if (stationMonotonicMs() >= grant.untilMonoMs) {
            grant.owner.clear();
            grant.untilMonoMs = 0;
        }
    };
    auto handle = [&](const std::string &peer, const std::string &op, const JsonValue &body) {
        fields(body, {"stationId", "term"});
        require(text(body, "stationId") == station && (op == "query" || peer != "ccu"));
        auto term = number(text(body, "term"));
        expire();
        if (op == "claim") {
            require(grant.owner.empty() && grant.term == term && term < INT64_MAX);
            failed = true;
            require(!ftruncate(ledger.n, term + 1) && !fsync(ledger.n));
            failed = false;
            grant = {peer, term + 1, stationMonotonicMs() + duration};
        } else if (op == "renew" || op == "release") {
            require(grant.live(peer, term));
            if (op == "renew")
                grant.untilMonoMs = stationMonotonicMs() + duration;
            else
                grant = {"", term, 0};
        } else
            require(op == "query" && !term);
        return CcuIpcReply{true, "", Writer().beginObject().field("stationId", station).field("owner", grant.owner)
            .field("term", std::to_string(grant.term)).fieldInt("untilMonoMs", grant.untilMonoMs).endObject().text()};
    };
    serve(path, peers, key, handle, false, stopping, expire);
}
} // namespace edge_gateway
