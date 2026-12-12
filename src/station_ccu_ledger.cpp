#include "edge_gateway/station_ccu_ledger.hpp"
#include "ota_query_sha256.hpp"
#include "station_ccu_codec.hpp"
#include <array>
#include <cerrno>
#include <dlfcn.h>
#include <fcntl.h>
#include <limits>
#include <linux/magic.h>
#include <mutex>
#include <sys/file.h>
#include <sys/stat.h>
#include <sys/vfs.h>
#include <unistd.h>

namespace edge_gateway {
using namespace ccu_detail;
namespace {
class MemoryAnchor final : public IMonotonicAnchor {
    std::mutex mutex_;
    std::optional<CcuWatermark> head_;

  public:
    std::optional<CcuWatermark> read() override {
        std::lock_guard<std::mutex> l(mutex_);
        return head_;
    }
    bool advance(const std::optional<CcuWatermark> &prev, const CcuWatermark &next) override {
        std::lock_guard<std::mutex> l(mutex_);
        if (!(head_ == prev) || next.logSeq != (prev ? prev->logSeq + 1 : 1) ||
            (prev && (next.stationId != prev->stationId || next.term < prev->term)))
            return false;
        head_ = next;
        return true;
    }
};
struct Fd {
    int n = -1;
    ~Fd() {
        if (n >= 0)
            ::close(n);
    }
    void reset(int v) {
        require(v >= 0);
        if (n >= 0)
            ::close(n);
        n = v;
    }
};
void safeDirectory(Fd &dir, const std::string &path) {
    require(path.size() > 1 && path.front() == '/' && path.back() != '/');
    dir.reset(::open("/", O_DIRECTORY | O_CLOEXEC | O_RDONLY));
    for (std::size_t i = 1; i < path.size();) {
        auto j = path.find('/', i);
        auto name = path.substr(i, j - i);
        require(!name.empty() && name != "." && name != ".." && name.find('\0') == name.npos);
        dir.reset(openat(dir.n, name.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW));
        struct stat st{};
        require(fstat(dir.n, &st) == 0 && (st.st_uid == 0 || st.st_uid == geteuid()));
        if (j == path.npos) {
            require(st.st_uid == geteuid() && (st.st_mode & 077) == 0);
            break;
        }
        require(!(st.st_mode & 022) || ((st.st_mode & S_ISVTX) && st.st_uid == 0));
        i = j + 1;
    }
    struct statfs fs{};
    require(fstatfs(dir.n, &fs) == 0 && (fs.f_type == EXT4_SUPER_MAGIC || fs.f_type == XFS_SUPER_MAGIC ||
                                         fs.f_type == BTRFS_SUPER_MAGIC));
    require(flock(dir.n, LOCK_EX | LOCK_NB) == 0);
}
bool safeFile(int dir, const std::string &name) {
    struct stat st{};
    if (fstatat(dir, name.c_str(), &st, AT_SYMLINK_NOFOLLOW) != 0) {
        require(errno == ENOENT);
        return false;
    }
    require(S_ISREG(st.st_mode) && st.st_uid == geteuid() && st.st_nlink == 1 && (st.st_mode & 077) == 0);
    return true;
}
// Same runtime SQLite ABI as the existing station writers. No new SDK/link dependency on 1.0.
struct sqlite3;
struct sqlite3_stmt;
struct Sql {
    void *lib = nullptr;
    int (*open)(const char *, sqlite3 **, int, const char *) = nullptr;
    int (*close)(sqlite3 *) = nullptr;
    int (*prepare)(sqlite3 *, const char *, int, sqlite3_stmt **, const char **) = nullptr;
    int (*bind)(sqlite3_stmt *, int, const char *, int, void (*)(void *)) = nullptr;
    int (*step)(sqlite3_stmt *) = nullptr;
    int (*finalize)(sqlite3_stmt *) = nullptr;
    int (*columns)(sqlite3_stmt *) = nullptr;
    const unsigned char *(*text)(sqlite3_stmt *, int) = nullptr;
    int (*bytes)(sqlite3_stmt *, int) = nullptr;
    template <class T> void sym(T &ptr, const char *name) {
        ptr = reinterpret_cast<T>(dlsym(lib, name));
        require(ptr != nullptr);
    }
    void load() {
        lib = dlopen("libsqlite3.so.0", RTLD_NOW | RTLD_LOCAL);
        require(lib);
        sym(open, "sqlite3_open_v2");
        sym(close, "sqlite3_close");
        sym(prepare, "sqlite3_prepare_v2");
        sym(bind, "sqlite3_bind_text");
        sym(step, "sqlite3_step");
        sym(finalize, "sqlite3_finalize");
        sym(columns, "sqlite3_column_count");
        sym(text, "sqlite3_column_text");
        sym(bytes, "sqlite3_column_bytes");
    }
    ~Sql() {
        if (lib)
            dlclose(lib);
    }
};
using Fields = std::vector<std::string>;
using Consume = std::function<void(const Fields &)>;
const std::string createLog =
    "CREATE TABLE tx_ledger(logSeq INTEGER PRIMARY KEY,txId INTEGER NOT NULL,parentTxId INTEGER NOT "
    "NULL,selectId INTEGER NOT NULL,attemptNo INTEGER NOT NULL,term INTEGER NOT NULL,state TEXT NOT "
    "NULL,conflictSet TEXT NOT NULL,mappingDigest TEXT NOT NULL,deviceCommandSeq TEXT NOT NULL,body TEXT NOT "
    "NULL,reason TEXT NOT NULL,evidence TEXT NOT NULL,meta TEXT NOT NULL,digest TEXT NOT NULL)";
const std::string createMeta =
    "CREATE TABLE gate_meta(singleton INTEGER PRIMARY KEY CHECK(singleton=1),stationId TEXT NOT NULL,term "
    "INTEGER NOT NULL,leaseEpoch INTEGER NOT NULL,mappingEpoch INTEGER NOT NULL,clockEpoch INTEGER NOT "
    "NULL,ownerId TEXT NOT NULL,mappingDigest TEXT NOT NULL,egressOpen INTEGER NOT NULL,logSeq INTEGER NOT "
    "NULL,digest TEXT NOT NULL)";
Fields metaFields(const CcuMeta &m) {
    return {std::to_string(m.term),
            std::to_string(m.leaseEpoch),
            std::to_string(m.mappingEpoch),
            std::to_string(m.clockEpoch),
            m.ownerId,
            m.mappingDigest,
            m.egressOpen ? "1" : "0"};
}
Fields rowFields(const CcuLedgerRow &r) {
    return {std::to_string(r.txId),
            std::to_string(r.parentTxId),
            std::to_string(r.selectId),
            std::to_string(r.attemptNo),
            std::to_string(r.term),
            r.state,
            r.conflictSet,
            r.mappingDigest,
            r.deviceCommandSeq,
            r.body,
            r.reason,
            r.evidence};
}
std::string digest(const std::string &station, const std::string &previous, const Fields &fields) {
    return ota_query_detail::sha256Hex(pack({"CCU-ledger-v1", station, previous, pack(fields)}));
}
} // namespace
std::shared_ptr<IMonotonicAnchor> makeMemoryCcuAnchorForTesting() { return std::make_shared<MemoryAnchor>(); }
bool CcuWatermark::operator==(const CcuWatermark &b) const {
    return stationId == b.stationId && term == b.term && logSeq == b.logSeq && digest == b.digest;
}
struct StationCcuLedger::Impl {
    Fd dir;
    Sql api;
    sqlite3 *db = nullptr;
    std::shared_ptr<IMonotonicAnchor> anchor;
    ~Impl() {
        if (db)
            api.close(db);
    }
    void sql(const std::string &query, const Fields &args = {}, const Consume &consume = {}) {
        struct Statement {
            Sql &api;
            sqlite3_stmt *p = nullptr;
            ~Statement() {
                if (p)
                    api.finalize(p);
            }
        } stmt{api};
        require(api.prepare(db, query.c_str(), -1, &stmt.p, nullptr) == 0);
        for (unsigned i = 0; i < args.size(); ++i)
            require(api.bind(stmt.p, i + 1, args[i].data(), static_cast<int>(args[i].size()), nullptr) == 0);
        int rc;
        while ((rc = api.step(stmt.p)) == 100) {
            Fields row;
            for (int i = 0; i < api.columns(stmt.p); ++i) {
                auto t = api.text(stmt.p, i);
                require(t);
                row.emplace_back(reinterpret_cast<const char *>(t), api.bytes(stmt.p, i));
            }
            if (consume)
                consume(row);
        }
        require(rc == 101);
    }
    Fields single(const std::string &q) {
        Fields f;
        sql(q, {}, [&](const Fields &r) {
            require(f.empty());
            f = r;
        });
        require(!f.empty());
        return f;
    }
};
StationCcuLedger::~StationCcuLedger() = default;
StationCcuLedger::StationCcuLedger(const std::string &path, const std::string &station,
                                   std::shared_ptr<IMonotonicAnchor> anchor, bool provision,
                                   const std::function<void(const CcuLedgerRow &)> &restore)
    : impl_(std::make_unique<Impl>()) {
    auto &s = *impl_;
    try {
        require(identifier(station) && anchor);
        s.anchor = std::move(anchor);
        head_.stationId = station;
        safeDirectory(s.dir, path);
        auto expected = s.anchor->read();
        bool exists = safeFile(s.dir.n, "ledger.db");
        for (auto suffix : {"-wal", "-shm", "-journal"})
            if (safeFile(s.dir.n, std::string("ledger.db") + suffix))
                require(exists);
        require(exists == expected.has_value() && (exists || provision));
        if (!exists) {
            Fd file;
            file.reset(
                openat(s.dir.n, "ledger.db", O_CREAT | O_EXCL | O_RDWR | O_NOFOLLOW | O_CLOEXEC, 0600));
        }
        s.api.load();
        auto file = "/proc/self/fd/" + std::to_string(s.dir.n) + "/ledger.db";
        require(s.api.open(file.c_str(), &s.db, 2, nullptr) == 0);
        require(s.single("PRAGMA journal_mode=WAL") == Fields{"wal"});
        s.sql("PRAGMA synchronous=FULL");
        require(s.single("PRAGMA synchronous") == Fields{"2"});
        if (!exists) {
            s.sql(createLog);
            s.sql(createMeta);
            healthy_ = true;
            CcuLedgerRow r;
            r.state = "Gate";
            r.reason = "commissioned closed";
            append(r, meta_);
            return;
        }
        require(s.single("PRAGMA integrity_check") == Fields{"ok"});
        Fields schema;
        s.sql("SELECT sql FROM sqlite_master ORDER BY name", {},
              [&](const Fields &f) { schema.push_back(f.at(0)); });
        require(schema == Fields{createMeta, createLog});
        std::string lastMeta;
        s.sql("SELECT * FROM tx_ledger ORDER BY logSeq", {}, [&](Fields row) {
            require(row.size() == 15 && number(row[0]) == head_.logSeq + 1);
            auto h = row.back();
            row.pop_back();
            require(h == digest(station, head_.digest, row));
            head_.digest = h;
            ++head_.logSeq;
            lastMeta = row[13];
            restore({number(row[1]), number(row[2]), number(row[3]), number(row[4]), number(row[5]), row[6],
                     row[7], row[8], row[9], row[10], row[11], row[12]});
        });
        auto f = s.single("SELECT * FROM gate_meta");
        require(f.size() == 11 && f[0] == "1" && f[1] == station && (f[8] == "0" || f[8] == "1"));
        meta_ = {number(f[2]), number(f[3]), number(f[4]), number(f[5]), f[6], f[7], f[8] == "1"};
        head_.term = meta_.term;
        require(head_.logSeq && number(f[9]) == head_.logSeq && head_.digest == f[10] &&
                lastMeta == pack(metaFields(meta_)) && *expected == head_);
        healthy_ = true;
    } catch (...) {
        healthy_ = false;
    }
}
bool StationCcuLedger::witnessed() {
    if (healthy_)
        try {
            auto a = impl_->anchor->read();
            healthy_ = a && *a == head_;
        } catch (...) {
            healthy_ = false;
        }
    return healthy_;
}
void StationCcuLedger::append(const CcuLedgerRow &r, const CcuMeta &m) {
    auto &s = *impl_;
    require(healthy_);
    try {
        require(head_.logSeq < INT64_MAX && m.term >= head_.term);
        auto prev = head_.logSeq ? std::optional<CcuWatermark>(head_) : std::nullopt;
        auto fields = rowFields(r);
        fields.insert(fields.begin(), std::to_string(head_.logSeq + 1));
        fields.push_back(pack(metaFields(m)));
        CcuWatermark next{head_.stationId, m.term, head_.logSeq + 1,
                          digest(head_.stationId, head_.digest, fields)};
        fields.push_back(next.digest);
        auto mf = metaFields(m);
        mf.insert(mf.begin(), head_.stationId);
        mf.push_back(std::to_string(next.logSeq));
        mf.push_back(next.digest);
        s.sql("BEGIN IMMEDIATE");
        s.sql("INSERT INTO tx_ledger VALUES(?,?,?,?,?,?,?,?,?,?,?,?,?,?,?)", fields);
        s.sql("INSERT OR REPLACE INTO gate_meta VALUES(1,?,?,?,?,?,?,?,?,?,?)", mf);
        s.sql("COMMIT");
        // A crash/fault between these durable commits leaves a mismatch, never an automatic repair.
        require(fsync(s.dir.n) == 0 && s.anchor->advance(prev, next));
        auto witnessed = s.anchor->read();
        require(witnessed && *witnessed == next);
        head_ = next;
        meta_ = m;
    } catch (...) {
        healthy_ = false;
        try {
            s.sql("ROLLBACK");
        } catch (...) {
        }
        throw;
    }
}
} // namespace edge_gateway
