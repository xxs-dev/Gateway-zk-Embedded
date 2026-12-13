#include "../src/station_ccu_ipc_internal.hpp"
#include "edge_gateway/station_time_sync.hpp"
#include <arpa/inet.h>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <poll.h>
#include <sys/un.h>
#include <sys/wait.h>

namespace {
using namespace edge_gateway;
using namespace edge_gateway::ccu_ipc;
namespace fs = std::filesystem;
#define CHECK(x) do { if (!(x)) throw std::runtime_error("line " + std::to_string(__LINE__) + ": " #x); } while (0)
const std::string resource = R"({"physicalDeviceId":"pcs1","controlDimension":"ActivePower"})";
std::string object(const std::string &key, const std::string &value) {
    return "{" + quote(key) + ":" + quote(value) + "}";
}
void writeFile(const std::string &path, const std::string &data) {
    std::ofstream out(path, std::ios::binary);
    out << data;
    out.close();
    CHECK(out && chmod(path.c_str(), 0600) == 0);
}
struct Fixture {
    std::string executable, root, socket, key, config;
    pid_t pid = -1;
    explicit Fixture(std::string exe) : executable(std::move(exe)) {
        auto base = std::getenv("GATEWAY_MIGRATION_TEST_BACKUP_DIR");
        root = std::string(base ? base : "/var/tmp") + "/ipc-XXXXXX";
        CHECK(mkdtemp(root.data()));
        for (auto name : {"/ledger", "/anchor", "/run"})
            CHECK(mkdir((root + name).c_str(), 0700) == 0);
        socket = root + "/run/gate.sock";
        key = root + "/hmac";
        config = root + "/config.json";
        writeFile(key, randomBytes(48));
    }
    ~Fixture() {
        if (pid > 0) {
            kill(pid, SIGKILL);
            waitpid(pid, nullptr, 0);
        }
        fs::remove_all(root);
    }
    void configure(bool provision, const std::string &mode = "loopbackSim", int gidOffset = 0,
                   const std::string &extra = "") {
        auto uid = std::to_string(geteuid()), gid = std::to_string(getegid() + gidOffset);
        auto ids = ",\"uid\":" + uid + ",\"gid\":" + gid + "}";
        auto body = "{\"stationId\":\"S1\",\"ledgerDir\":" + quote(root + "/ledger") +
            ",\"anchorDir\":" + quote(root + "/anchor") + ",\"socketPath\":" + quote(socket) +
            ",\"hmacKeyFile\":" + quote(key) + ",\"allowedUids\":[" + uid +
            "],\"allowedPeers\":[{\"peerId\":\"a\"" + ids + ",{\"peerId\":\"b\"" + ids +
            "],\"conflictGraph\":{\"mappingEpoch\":1,\"resources\":[" + resource + "],\"couplings\":[]}";
        if (!mode.empty())
            body += ",\"adapterMode\":" + quote(mode);
        if (provision)
            body += ",\"provisionEmpty\":true";
        writeFile(config, body + extra + "}");
    }
    void spawn(const char *flag = nullptr) {
        CHECK(pid == -1);
        pid = fork();
        CHECK(pid >= 0);
        if (!pid) {
            execl(executable.c_str(), executable.c_str(), "--config", config.c_str(), flag, nullptr);
            _exit(127);
        }
    }
    void wait(int code, int signal = 0) {
        int status = 0;
        CHECK(pid > 0);
        if (signal)
            CHECK(kill(pid, signal) == 0);
        CHECK(waitpid(pid, &status, 0) == pid);
        pid = -1;
        CHECK(WIFEXITED(status) && WEXITSTATUS(status) == code);
        CHECK(!fs::exists(socket));
    }
    void start(bool once = false) {
        spawn(once ? "--once" : nullptr);
        struct stat st{};
        for (int i = 0; i < 500; ++i) {
            if (lstat(socket.c_str(), &st) == 0 && (st.st_mode & 0777) == 0600 && S_ISSOCK(st.st_mode))
                return;
            usleep(10000);
        }
        throw std::runtime_error("daemon startup timeout");
    }
    StationCcuIpcClient client(std::string peer = "a") const { return {socket, peer, key}; }
};
struct Raw {
    Fd fd;
    std::string challenge;
    explicit Raw(int socket) { fd.reset(socket); }
    explicit Raw(const Fixture &f) {
        fd.reset(socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0));
        timeval timeout{3, 0};
        CHECK(setsockopt(fd.n, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout)) == 0);
        sockaddr_un addr{};
        addr.sun_family = AF_UNIX;
        CHECK(f.socket.size() < sizeof(addr.sun_path));
        std::memcpy(addr.sun_path, f.socket.c_str(), f.socket.size() + 1);
        CHECK(connect(fd.n, reinterpret_cast<sockaddr *>(&addr), sizeof(addr)) == 0);
        challenge = receive();
        CHECK(challenge.size() == challengeSize);
    }
    std::string receive() {
        std::uint32_t size;
        CHECK(recv(fd.n, &size, 4, MSG_WAITALL) == 4);
        size = ntohl(size);
        CHECK(size > 0 && size <= maxFrame);
        std::string bytes(size, '\0');
        CHECK(recv(fd.n, bytes.data(), size, MSG_WAITALL) == static_cast<ssize_t>(size));
        return bytes;
    }
    void sendFrame(const std::string &bytes, std::uint32_t overrideSize = 0) {
        auto length = htonl(overrideSize ? overrideSize : static_cast<std::uint32_t>(bytes.size()));
        auto frame = std::string(reinterpret_cast<const char *>(&length), 4) + bytes;
        CHECK(send(fd.n, frame.data(), frame.size(), MSG_NOSIGNAL) == static_cast<ssize_t>(frame.size()));
    }
    void refused() {
        char c;
        auto n = recv(fd.n, &c, 1, 0);
        CHECK(n == 0 || (n < 0 && errno == ECONNRESET));
    }
    std::string signedHealth(const Fixture &f, unsigned nonce, int age = 0) const {
        auto body = "{\"nonce\":\"" + std::to_string(nonce) +
            "\",\"operation\":\"health\",\"payload\":{},\"peerId\":\"a\",\"timestampMs\":" +
            std::to_string(stationWallMs() - age) + "}";
        auto tag = mac(readFile(f.key, true), pack({"StationCcuGate-v1", "request", challenge, body}));
        return "{\"body\":" + body + ",\"tag\":" + quote(tag) + "}";
    }
};
JsonValue success(const StationCcuIpcClient &c, const std::string &op, const std::string &args = "{}") {
    auto r = c.call(op, args);
    if (!r.ok)
        throw std::runtime_error(op + ": " + r.error);
    return parseJson(r.payload);
}
std::string authentication(Fixture &f) {
    Raw valid(f);
    auto data = valid.signedHealth(f, 20);
    valid.sendFrame(data);
    CHECK(!valid.receive().empty());
    for (int i = 0; i < 7; ++i) {
        Raw r(f);
        auto bad = r.signedHealth(f, 21);
        bad[bad.size() - 3] = bad[bad.size() - 3] == '0' ? '1' : '0';
        switch (i) {
        case 0: r.sendFrame("{}"); break;
        case 1: r.sendFrame(bad); break;
        case 2: r.sendFrame(data); break;
        case 3: r.sendFrame(r.signedHealth(f, 20)); break;
        case 4: r.sendFrame(r.signedHealth(f, 19)); break;
        case 5: r.sendFrame(r.signedHealth(f, 21, 10000)); break;
        case 6: r.sendFrame({}, maxFrame + 1); break;
        }
        r.refused();
    }
    CHECK(!f.client("unlisted").call("health").ok);
    Raw slow(f);
    CHECK(send(slow.fd.n, "x", 1, MSG_NOSIGNAL) == 1);
    auto before = stationMonotonicMs();
    success(f.client(), "health");
    CHECK(stationMonotonicMs() - before < 1000);
    slow.refused();
    return data;
}
std::string transact(Fixture &f, bool dry, bool pending = false) {
    auto c = f.client();
    auto term = object("term", "1");
    auto opened = success(c, "open", term);
    CHECK(!f.client("b").call("close", term).ok);
    CHECK(!c.call("open", term).ok);
    auto base = "{\"term\":\"1\",\"intent\":{\"sessionId\":\"s1\",\"resource\":" + resource +
        ",\"target\":\"2.75\",\"qualifier\":0,\"deadlineMonoMs\":" +
        std::to_string(integer(opened, "leaseUntilMonoMs") - 10) + "},";
    auto select = base + "\"ttlMs\":8000}";
    CHECK(!f.client("b").call("select", select).ok);
    auto selected = success(c, "select", select);
    CHECK(!c.call("select", select).ok);
    auto submit = base + "\"selectId\":" + quote(text(selected, "selectId")) + "}";
    auto changed = submit;
    changed.replace(changed.find("2.75"), 4, "3.75");
    CHECK(!c.call("submit", changed).ok);
    auto tx = text(success(c, "submit", submit), "txId");
    CHECK(!c.call("submit", submit).ok);
    auto query = object("txId", tx);
    auto row = success(c, "query", query);
    CHECK(text(row, "state") == "MaybeSent" && text(row, "attemptNo") == "1");
    if (pending)
        return query;
    auto proof = "{\"txId\":" + quote(tx) + ",\"proof\":";
    auto evidence = ",\"attemptNo\":\"1\",\"deviceCommandSeq\":" + quote(tx) + "}";
    CHECK(!c.call("reconcile", proof + "\"fake\"" + evidence).ok);
    success(c, "reconcile", proof + quote(text(row, "receipt")) + evidence);
    row = success(c, "query", query);
    CHECK(text(row, "state") == (dry ? "ProvenNotSent" : "ConfirmedUnstable"));
    CHECK(!c.call("finish", proof + "\"fake\"}").ok);
    if (!dry) {
        success(c, "finish", proof + quote(text(row, "stable")) + "}");
        CHECK(text(success(c, "query", query), "state") == "Completed");
    }
    success(c, "close", term);
    return query;
}
void clientFailures(Fixture &f) {
    Fd listener;
    listener.reset(socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0));
    sockaddr_un addr{};
    addr.sun_family = AF_UNIX;
    CHECK(f.socket.size() < sizeof(addr.sun_path));
    std::memcpy(addr.sun_path, f.socket.c_str(), f.socket.size() + 1);
    CHECK(bind(listener.n, reinterpret_cast<sockaddr *>(&addr), sizeof(addr)) == 0);
    CHECK(chmod(f.socket.c_str(), 0600) == 0 && listen(listener.n, 4) == 0);
    StationCcuIpcClient impatient(f.socket, "a", f.key, 75);
    CHECK(impatient.call("health").error == "timeout");
    Raw expired(accept(listener.n, nullptr, nullptr));
    auto child = fork();
    CHECK(child >= 0);
    if (!child) {
        Raw fake(accept(listener.n, nullptr, nullptr));
        fake.sendFrame(randomBytes(challengeSize));
        fake.sendFrame(fake.receive()); // reflect a valid request, not an authenticated response
        _exit(0);
    }
    auto result = f.client().call("health");
    int status = 0;
    CHECK(waitpid(child, &status, 0) == child && WIFEXITED(status) && !WEXITSTATUS(status));
    CHECK(!result.ok && result.error == "unauthenticated-response");
    fs::remove(f.socket);
}
void run(const std::string &exe) {
    Fixture f(exe);
    clientFailures(f);
    f.configure(false);
    f.spawn(); f.wait(1);
    f.configure(true, "physical");
    f.spawn("--validate"); f.wait(1);
    f.configure(true, "dryRun", 0, ",\"extra\":true");
    f.spawn("--validate"); f.wait(1);
    f.configure(true);
    CHECK(chmod(f.key.c_str(), 0644) == 0);
    f.spawn(); f.wait(1);
    writeFile(f.key, randomBytes(31));
    f.spawn(); f.wait(1);
    writeFile(f.key, randomBytes(48));
    fs::rename(f.key, f.key + ".real");
    fs::create_symlink(f.key + ".real", f.key);
    f.spawn(); f.wait(1);
    fs::remove(f.key);
    fs::rename(f.key + ".real", f.key);
    auto anchorDir = f.root + "/anchor";
    CHECK(chmod(anchorDir.c_str(), 0755) == 0);
    f.spawn(); f.wait(1);
    CHECK(chmod(anchorDir.c_str(), 0700) == 0);
    {
        FileMonotonicAnchor held(anchorDir);
        f.spawn(); f.wait(1);
    }
    f.spawn("--validate"); f.wait(0);
    CHECK(fs::is_empty(f.root + "/ledger") && fs::is_empty(f.root + "/anchor"));
    f.start();
    auto captured = authentication(f);
    auto query = transact(f, false);
    auto seq = number(text(success(f.client(), "health"), "logSeq"));
    f.wait(0, SIGTERM);
    auto anchor = f.root + "/anchor/ccu.watermark";
    auto oldHead = readFile(anchor, true);
    f.configure(false);
    f.start();
    Raw replay(f);
    replay.sendFrame(captured);
    replay.refused();
    auto h = success(f.client(), "health");
    CHECK(!field(h, "open").asBool() && text(h, "term") == "1" && number(text(h, "logSeq")) > seq);
    CHECK(text(success(f.client(), "query", query), "state") == "Completed");
    CHECK(!f.client().call("open", object("term", "1")).ok);
    success(f.client(), "open", object("term", "2"));
    f.wait(0, SIGINT);
    f.configure(false, "loopbackSim", 1);
    f.start();
    CHECK(!f.client().call("health").ok);
    f.wait(0, SIGTERM);
    f.configure(false);
    f.start(true);
    success(f.client(), "health");
    f.wait(0);
    auto original = readFile(anchor, true);
    writeFile(anchor, oldHead);
    f.spawn(); f.wait(1);
    CHECK(readFile(anchor, true) == oldHead);
    writeFile(anchor, original);
    writeFile(anchor + ".new", original);
    f.spawn(); f.wait(1);
    CHECK(readFile(anchor + ".new", true) == original);
    fs::remove(anchor + ".new");
    auto corrupt = original;
    corrupt.back() ^= 1;
    writeFile(anchor, corrupt);
    f.spawn(); f.wait(1);
    CHECK(readFile(anchor, true) == corrupt);
    writeFile(anchor, original);
    writeFile(f.root + "/ledger/ledger.db", randomBytes(128));
    f.spawn(); f.wait(1);
    CHECK(readFile(anchor, true) == original);
    Fixture dry(exe);
    dry.configure(true, "");
    dry.start();
    CHECK(text(success(dry.client(), "health"), "adapterMode") == "dryRun");
    transact(dry, true);
    dry.wait(0, SIGTERM);
    Fixture busy(exe);
    busy.configure(true);
    busy.start();
    auto unresolved = transact(busy, false, true);
    CHECK(kill(busy.pid, SIGKILL) == 0);
    int status = 0;
    CHECK(waitpid(busy.pid, &status, 0) == busy.pid && WIFSIGNALED(status));
    busy.pid = -1;
    busy.configure(false);
    busy.spawn();
    for (int i = 0; i < 500 && !busy.client().call("health").ok; ++i)
        usleep(10000);
    CHECK(text(success(busy.client(), "query", unresolved), "state") == "Unknown");
    busy.wait(0, SIGTERM);
}
} // namespace
int main(int argc, char **argv) {
    umask(0077);
    try {
        run(argc > 1 ? argv[1] : (fs::absolute(argv[0]).parent_path() / "StationCcuGate").string());
        std::cout << "station_ccu_ipc: PASS\n";
        return 0;
    } catch (const std::exception &e) {
        std::cerr << "station_ccu_ipc: " << e.what() << '\n';
        return 1;
    }
}
