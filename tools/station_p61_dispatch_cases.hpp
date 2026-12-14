#pragma once
// Included in the P6-1 fixture namespace. Relay the real Gate's length-prefixed frames verbatim.
std::string receivePacket(int fd) {
    std::uint32_t size;
    REQUIRE(recv(fd, &size, 4, MSG_WAITALL) == 4);
    const auto count = ntohl(size);
    REQUIRE(count && count <= ccu_ipc::maxFrame);
    std::string packet(reinterpret_cast<const char *>(&size), 4);
    packet.resize(4 + count);
    REQUIRE(recv(fd, packet.data() + 4, count, MSG_WAITALL) == ssize_t(count));
    return packet;
}
void sendPacket(int fd, const std::string &packet) {
    REQUIRE(send(fd, packet.data(), packet.size(), MSG_NOSIGNAL) == ssize_t(packet.size()));
}
void acceptBridge(UnixListener &listener, Fd &fd) {
    pollfd p{listener.fd.n, POLLIN, 0};
    REQUIRE(poll(&p, 1, 2000) == 1);
    fd.reset(accept4(listener.fd.n, nullptr, nullptr, SOCK_CLOEXEC));
    timeval timeout{2, 0};
    REQUIRE(!setsockopt(fd.n, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout)));
}
void clockAndSlots(const JsonValue &rt, const std::string &socket, const std::string &key) {
    auto guard = std::make_shared<StationClockGuard>(6);
    auto past = stationMonotonicMs() - 11;
    station_test::recover(*guard, past);
    StationCoordDispatchIngress ingress(rt, "station", 1, guard);
    ingress.start();
    StationCoordDispatchClient client(socket, "dispatch", key);
    const auto deadline = stationMonotonicMs() + 3000;
    StationCoordDispatch d{1, -1, 1, "dispatch", deadline, 7, deadline};
    REQUIRE(client.dispatch(d).ok);
    auto command = ingress.command();
    auto permit = ingress.permit();
    REQUIRE(ingress.authorized(command) && permit.deadline() <= stationMonotonicMs() + 80);
    await([&] { return !ingress.command().trace; }, 300);
    REQUIRE(stationMonotonicMs() >= permit.deadline() && stationMonotonicMs() < deadline);
    std::atomic<bool> done{false};
    auto reader = std::async(std::launch::async, [&] {
        while (!done.load() && stationMonotonicMs() < deadline) {
            auto value = ingress.command();
            if (value.trace)
                REQUIRE(value.p == double(value.trace) && value.q == -value.p && value.lease == 7);
            std::this_thread::yield();
        }
    });
    for (unsigned i = 2; i <= 24; ++i) {
        d.traceId = i;
        d.activePowerKw = double(i);
        d.reactivePowerKvar = -double(i);
        REQUIRE(client.dispatch(d).ok);
    }
    done.store(true);
    reader.get();
    auto last = ingress.command();
    REQUIRE(last.trace == d.traceId && ingress.authorized(last));
    guard->notifyEvent(4, 11, 1, 0);
    REQUIRE(!ingress.authorized(last) && !ingress.command().trace && !ingress.permit().serial());
}
void pausedSubmit() {
    Gate gate;
    gate.grant();
    const auto &p = gate.path;
    const auto path = p + "/proxy/relay", socket = p + "/dispatch/in";
    const auto key = p + "/dispatch-key", file = p + "/permit";
    writeFile(key, randomBytes(32));
    writeFile(p + "/clock", "");
    auto peers = "[{\"peerId\":\"dispatch\"," + peer(getegid()).substr(1) + "]";
    writeFile(file, R"({"stationId":"station","mappingEpoch":1,"allowedPeers":)" + peers +
        ",\"clockEpochLedger\":" + quote(p + "/clock") + "}");
    auto config = canonicalJson(gate.config());
    config.replace(config.find(gate.socket), gate.socket.size(), path);
    auto rt = parseJson("{\"ccuIpc\":" + config +
        ",\"dispatchIngress\":{\"socketPath\":" + quote(socket) + ",\"hmacKeyFile\":" + quote(key) +
        ",\"commissioningFile\":" + quote(file) + ",\"allowedPeers\":" + peers + "}}");
    auto guard = std::make_shared<StationClockGuard>(7);
    auto past = stationMonotonicMs() - 11;
    station_test::recover(*guard, past);
    StationCoordDispatchIngress ingress(rt, "station", 1, guard);
    ingress.start();
    StationCoordDispatchClient client(socket, "dispatch", key);
    UnixListener relay;
    relay.start(path);
    StationCcuAsyncBridge bridge(field(rt, "ccuIpc"), "station", nullptr);
    const auto deadline = stationMonotonicMs() + 5000;
    CcuIntent intent{"client", "pending", "coord", {*bridge.resources().begin(), 4, 0}, {}, deadline};
    auto selection = bridge.select(intent, 2000, [] { return true; });
    for (auto op : {"health", "open", "select"}) {
        Fd fromBridge, toGate;
        acceptBridge(relay, fromBridge);
        connectLocal(toGate, gate.socket);
        sendPacket(fromBridge.n, receivePacket(toGate.n));
        auto packet = receivePacket(fromBridge.n);
        auto envelope = parseJson(packet.substr(4));
        REQUIRE(text(field(envelope, "body"), "operation") == op);
        sendPacket(toGate.n, packet);
        sendPacket(fromBridge.n, receivePacket(toGate.n));
    }
    const auto selected = selection.get();
    REQUIRE(selected.selectId && selected.outcome == I104Outcome::Executed);
    const auto seq = number(text(gate.health(), "logSeq"));
    StationCoordDispatch d{4, 0, 1, "dispatch", deadline, 7, deadline};
    REQUIRE(client.dispatch(d).ok);
    const auto cmd = ingress.command();
    const auto until = ingress.permit().deadline();
    REQUIRE(ingress.authorized(cmd));
    auto result = bridge.operate(intent, selected.selectId, [&ingress, cmd] { return ingress.authorized(cmd); });
    {
        Fd fromBridge, toGate;
        acceptBridge(relay, fromBridge);
        connectLocal(toGate, gate.socket);
        const auto challenge = receivePacket(toGate.n);
        REQUIRE(challenge.size() == challengeSize + 4 && ingress.authorized(cmd));
        REQUIRE(client.revoke(d.leaseEpoch).ok && !ingress.authorized(cmd));
        sendPacket(fromBridge.n, challenge);
        refused(fromBridge.n); // even the first length byte must be absent
        REQUIRE(stationMonotonicMs() < until);
    }
    auto reply = result.get();
    REQUIRE(reply.outcome == I104Outcome::Failed && !reply.txId);
    REQUIRE(number(text(gate.health(), "logSeq")) == seq);
    REQUIRE(contents(gate.child->log).find("op=submit") == std::string::npos);

    ++d.leaseEpoch;
    ++d.traceId;
    REQUIRE(client.dispatch(d).ok);
    auto current = ingress.command();
    REQUIRE(ingress.authorized(current));
    REQUIRE(fs::remove(file));
    await([&] { return !fs::exists(socket); }, 500);
    REQUIRE(!ingress.authorized(current) && !ingress.command().trace && !ingress.permit().serial());
    REQUIRE(number(text(gate.health(), "logSeq")) == seq);
    gate.child->finish();
}
