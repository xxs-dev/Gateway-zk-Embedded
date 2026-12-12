#pragma once
#include "station_telemetry_wire.hpp"
#include <dlfcn.h>
#include <variant>

namespace edge_gateway::telemetry::detail {
// Same runtime ABI as the edge SQLite writers. Bind binary frames as blobs, not C strings.
struct sqlite3;
struct sqlite3_stmt;
struct Sql {
    void *lib = dlopen("libsqlite3.so.0", RTLD_NOW | RTLD_LOCAL);
    template <class T> T load(const char *name) {
        check(lib != nullptr);
        auto fn = reinterpret_cast<T>(dlsym(lib, name));
        check(fn != nullptr);
        return fn;
    }
    using Stmt = sqlite3_stmt *;
    int (*open)(const char *, sqlite3 **) = load<decltype(open)>("sqlite3_open");
    int (*close)(sqlite3 *) = load<decltype(close)>("sqlite3_close");
    int (*prepare)(sqlite3 *, const char *, int, Stmt *,
                   const char **) = load<decltype(prepare)>("sqlite3_prepare_v2");
    int (*integer)(Stmt, int, long long) = load<decltype(integer)>("sqlite3_bind_int64");
    int (*blob)(Stmt, int, const void *, int, void (*)(void *)) = load<decltype(blob)>("sqlite3_bind_blob");
    int (*step)(Stmt) = load<decltype(step)>("sqlite3_step");
    int (*finish)(Stmt) = load<decltype(finish)>("sqlite3_finalize");
    int (*columns)(Stmt) = load<decltype(columns)>("sqlite3_column_count");
    int (*type)(Stmt, int) = load<decltype(type)>("sqlite3_column_type");
    long long (*number)(Stmt, int) = load<decltype(number)>("sqlite3_column_int64");
    const void *(*data)(Stmt, int) = load<decltype(data)>("sqlite3_column_blob");
    int (*size)(Stmt, int) = load<decltype(size)>("sqlite3_column_bytes");
};
using Value = std::variant<Number, Bytes>;
struct Row : std::vector<Value> {
    Number n(std::size_t i = 0) const { return std::get<Number>(at(i)); }
    const Bytes &bytes(std::size_t i = 0) const { return std::get<Bytes>(at(i)); }
};
class Database {
    static const Sql &api() {
        static const Sql sql;
        return sql;
    }
    const Sql &sql = api();
    sqlite3 *db = nullptr;

  public:
    Database(const Database &) = delete;
    explicit Database(const std::string &path) {
        check(path.size() > 1 && path.front() == '/' && path.find('\0') == path.npos);
        try {
            check(sql.open(path.c_str(), &db) == 0);
            run("PRAGMA busy_timeout=3000");
            check(run("PRAGMA journal_mode=DELETE").at(0).bytes() == "delete");
            run("PRAGMA synchronous=EXTRA"); // sync rollback journal, database and parent directory
            check(run("PRAGMA synchronous").at(0).n() == 3);
            run("CREATE TABLE IF NOT EXISTS elapsed(id INTEGER PRIMARY KEY,ms INTEGER NOT NULL)");
        } catch (...) {
            if (db)
                sql.close(db);
            throw;
        }
    }
    ~Database() { sql.close(db); }
    std::vector<Row> run(const char *query, std::initializer_list<Value> args = {}) const {
        Sql::Stmt s = nullptr;
        check(sql.prepare(db, query, -1, &s, nullptr) == 0);
        std::unique_ptr<sqlite3_stmt, decltype(sql.finish)> guard(s, sql.finish);
        int index = 0;
        for (const auto &arg : args) {
            ++index;
            if (auto n = std::get_if<Number>(&arg))
                check(!sql.integer(s, index, *n));
            else {
                const auto &v = std::get<Bytes>(arg);
                check(!sql.blob(s, index, v.data(), static_cast<int>(v.size()), nullptr));
            }
        }
        std::vector<Row> rows;
        for (;;) {
            int rc = sql.step(s);
            if (rc == 101)
                return rows;
            check(rc == 100);
            Row row;
            for (int i = 0; i < sql.columns(s); ++i) {
                if (sql.type(s, i) == 1)
                    row.emplace_back(Number(sql.number(s, i)));
                else {
                    auto data = static_cast<const char *>(sql.data(s, i));
                    check(data != nullptr);
                    row.emplace_back(Bytes(data, sql.size(s, i)));
                }
            }
            rows.push_back(std::move(row));
        }
    }
    Number tick(const Clock &clock) const {
        auto now = time(clock);
        auto last = run("SELECT ms FROM elapsed WHERE id=1");
        check(last.empty() || last.front().n() <= now);
        run("INSERT OR REPLACE INTO elapsed VALUES(1,?)", {now});
        return now;
    }
};
struct Transaction {
    const Database &db;
    bool active = true;
    explicit Transaction(const Database &d) : db(d) { db.run("BEGIN IMMEDIATE"); }
    void commit() {
        db.run("COMMIT");
        active = false;
    }
    ~Transaction() {
        if (active)
            try {
                db.run("ROLLBACK");
            } catch (...) {
            }
    }
};
inline Bytes group(Source s, Number epoch) {
    validate(s);
    positive(epoch);
    Bytes out;
    put(out, s.stationId);
    put(out, s.sourceId);
    put(out, static_cast<unsigned char>(s.stream), 1);
    put(out, epoch);
    return out;
}
} // namespace edge_gateway::telemetry::detail
