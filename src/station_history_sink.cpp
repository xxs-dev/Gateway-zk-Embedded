#include "station_history_codec.hpp"
#include "edge_gateway/sqlite_sample_writer.hpp"
#include <algorithm>
#include <cctype>
#include <set>

namespace edge_gateway::history {
using namespace detail;
struct LegacyHistorySink::Impl {
    Number source, mapping;
    std::map<Number, std::uint32_t> indices;
    SqliteSampleWriter writer;
    Impl(std::string path, Number id, Number epoch, std::map<Number, std::uint32_t> mappingTable,
         int days, StorageSpaceProbe probe)
        : source(id), mapping(epoch), indices(std::move(mappingTable)),
          writer(std::move(path), "", days,
              SqliteSampleWriter::kDefaultMinFreeBytes, std::move(probe)) {}
};
LegacyHistorySink::LegacyHistorySink(std::string path, Number id, Number epoch,
                                     std::map<Number, std::uint32_t> indices, int days, StorageSpaceProbe probe) {
    // Only ordinary filenames are supported. URI options (including escaped ones) can select memory VFSes.
    auto name = path;
    std::transform(name.begin(), name.end(), name.begin(), [](unsigned char c) { return std::tolower(c); });
    if (name.find_first_not_of(" \t\n\r\f\v") == name.npos || name.find('\0') != name.npos ||
        name == ":memory:" || name.rfind("file:", 0) == 0 || id <= 0 || epoch <= 0 || days <= 0)
        throw std::invalid_argument("legacy history configuration");
    std::set<std::uint32_t> unique;
    for (const auto &entry : indices)
        if (entry.first <= 0 || !unique.insert(entry.second).second)
            throw std::invalid_argument("ambiguous legacy mapping");
    if (indices.empty())
        throw std::invalid_argument("empty legacy mapping");
    impl_ = std::make_unique<Impl>(std::move(path), id, epoch, std::move(indices), days, std::move(probe));
}
LegacyHistorySink::~LegacyHistorySink() = default;
void LegacyHistorySink::cleanupExpiredSamples(Number nowMs) {
    impl_->writer.cleanupExpiredSamples(nowMs);
}
Result LegacyHistorySink::submit(const Batch &b) {
    if (!valid(b) || b.key.stream != Stream::Telemetry)
        return PermanentReject{"not legacy telemetry"};
    std::vector<PersistentPointSample> rows;
    std::set<std::pair<Number, Number>> seen;
    for (const auto &s : b.samples) {
        auto index = impl_->indices.find(s.pointCode);
        if (s.sourceId != impl_->source || s.mappingEpoch != impl_->mapping || !s.deviceTsMs ||
            index == impl_->indices.end() || s.valueQuality || s.timeQuality ||
            !seen.emplace(s.pointCode, *s.deviceTsMs).second)
            return PermanentReject{"not representable by legacy point_index/ts"};
        rows.push_back({index->second, s.engineeringValue, *s.deviceTsMs,
                        std::uint64_t(s.sampleSeq)});
    }
    try {
        impl_->writer.writeSamples(rows);
        return CommittedWatermark{b.key};
    } catch (const std::exception &) {
        return Retryable{"legacy write failed"};
    }
}

struct ReferenceSink::Impl {
    Database db;
    explicit Impl(const std::string &path) : db(path) {
        db.run("CREATE TABLE IF NOT EXISTS samples(id BLOB PRIMARY KEY,body BLOB NOT NULL)");
        db.run("CREATE TABLE IF NOT EXISTS commits(q INTEGER,k INTEGER,n INTEGER,digest BLOB NOT NULL,"
               "PRIMARY KEY(q,k,n))");
    }
};
ReferenceSink::ReferenceSink(std::string path) : impl_(std::make_unique<Impl>(path)) {}
ReferenceSink::~ReferenceSink() = default;
Number ReferenceSink::rows() const {
    return impl_->db.run("SELECT count(*) FROM samples").at(0).n();
}
Number ReferenceSink::watermark(Number q, Stream k) const {
    return impl_->db.run("SELECT coalesce(max(n),0) FROM commits WHERE q=? AND k=?", {q, Number(k)}).at(0).n();
}
Result ReferenceSink::submit(const Batch &b) {
    if (!valid(b))
        return PermanentReject{"invalid history batch"};
    try {
        auto &db = impl_->db;
        Transaction tx(db);
        const auto [q, k, n] = b.key;
        auto digest = sha(encode(b.samples));
        auto prior = db.run("SELECT digest FROM commits WHERE q=? AND k=? AND n=?", {q, Number(k), n});
        if (!prior.empty()) {
            if (prior.front().bytes() != digest)
                return PermanentReject{"batch key conflict"};
        } else {
            for (const auto &s : b.samples) {
                auto body = encode(s);
                auto key = body.substr(0, keyBytes);
                auto found = db.run("SELECT body FROM samples WHERE id=?", {key});
                if (found.empty())
                    db.run("INSERT INTO samples VALUES(?,?)", {key, body});
                else if (found.front().bytes() != body)
                    return PermanentReject{"sample key conflict"};
            }
            db.run("INSERT INTO commits VALUES(?,?,?,?)", {q, Number(k), n, digest});
        }
        tx.commit();
        return CommittedWatermark{b.key};
    } catch (const std::exception &) {
        return Retryable{"reference transaction failed"};
    }
}

bool compatible(const Backend &a, const Backend &b) {
    if (a.engine != b.engine || a.schema != 1 || b.schema != a.schema || a.license.empty() ||
        a.license != b.license || a.serverVersion != b.serverVersion ||
        a.extensionVersion != b.extensionVersion || !a.haLicensed || !b.haLicensed ||
        !a.rollupLicensed || !b.rollupLicensed || !a.compressionLicensed || !b.compressionLicensed)
        return false;
    auto pinned = [](const std::string &s) {
        return s.find('.') != s.npos && s.front() != '.' && s.back() != '.' &&
               s.find("..") == s.npos && s.find_first_not_of("0123456789.") == s.npos;
    };
    return pinned(a.serverVersion) && ((a.engine == Engine::Timescale && pinned(a.extensionVersion)) ||
           (a.engine == Engine::TDengine && a.extensionVersion.empty()));
}

std::string timescaleSchema() {
    return R"SQL(CREATE TABLE history_schema(version integer PRIMARY KEY CHECK(version=1));
INSERT INTO history_schema VALUES (1);
CREATE TABLE history_raw (
 source_id bigint NOT NULL, point_code bigint NOT NULL, mapping_epoch bigint NOT NULL,
 source_epoch bigint NOT NULL, sample_seq bigint NOT NULL, stream smallint NOT NULL,
 engineering double precision NOT NULL, device_ms bigint, received_ms bigint NOT NULL,
 value_quality bigint NOT NULL, time_quality bigint NOT NULL, event_time timestamptz NOT NULL,
 PRIMARY KEY (source_id,point_code,mapping_epoch,source_epoch,sample_seq,stream,event_time));
SELECT create_hypertable('history_raw','event_time');
CREATE MATERIALIZED VIEW history_minute WITH (timescaledb.continuous) AS
 SELECT time_bucket(INTERVAL '1 minute',event_time) AS bucket,source_id,point_code,mapping_epoch,
 min(engineering) AS minimum,max(engineering) AS maximum,avg(engineering) AS average,
 count(*) AS samples,count(*) FILTER (WHERE value_quality<>0 OR time_quality<>0) AS bad_count
 FROM history_raw WHERE stream=0 GROUP BY 1,2,3,4 WITH NO DATA;
CREATE TABLE history_ids(source_id bigint,point_code bigint,mapping_epoch bigint,source_epoch bigint,
 sample_seq bigint,stream smallint,digest bytea NOT NULL,
 PRIMARY KEY(source_id,point_code,mapping_epoch,source_epoch,sample_seq,stream));
CREATE TABLE history_commits(queue_id bigint,stream smallint,seq bigint,digest bytea NOT NULL,
 PRIMARY KEY(queue_id,stream,seq));
CREATE TABLE history_watermark(queue_id bigint,stream smallint,seq bigint NOT NULL,PRIMARY KEY(queue_id,stream));
CREATE TABLE history_gap(queue_id bigint,stream smallint,first_ms bigint,last_ms bigint,lost bigint,reason text);
CREATE TABLE history_archive(start_ms bigint,end_ms bigint,rows_saved bigint,checksum bytea NOT NULL,
 PRIMARY KEY(start_ms,end_ms));)SQL";
}

std::string timescaleInsert(std::size_t rows) {
    if (!rows || rows > 5000)
        throw std::invalid_argument("history batch size");
    // Only generated ordinal numbers become SQL. NULL on a digest mismatch aborts the entire statement.
    std::string sql = R"SQL(WITH input_rows(src,pt,mapping,epoch,seq,val,device,received,vq,tq,digest) AS (VALUES )SQL";
    const char *types[] = {"bigint","bigint","bigint","bigint","bigint","double precision","bigint",
                           "bigint","bigint","bigint","bytea"};
    std::size_t parameter = 4;
    for (std::size_t i = 0; i < rows; ++i) {
        sql += i ? ",(" : "(";
        for (const auto *type : types) {
            sql += "$" + std::to_string(++parameter) + "::" + type + ",";
        }
        sql.back() = ')';
    }
    return sql + R"SQL(), batch_guard AS (
 INSERT INTO history_commits VALUES($1::bigint,$2::smallint,$3::bigint,$4::bytea)
 ON CONFLICT(queue_id,stream,seq) DO UPDATE SET digest=CASE WHEN history_commits.digest=excluded.digest
 THEN excluded.digest END WHERE history_commits.digest<>excluded.digest RETURNING queue_id,stream,seq),
 sample_guard AS (
 INSERT INTO history_ids SELECT src,pt,mapping,epoch,i.seq,b.stream,i.digest FROM input_rows i CROSS JOIN batch_guard b WHERE true
 ON CONFLICT(source_id,point_code,mapping_epoch,source_epoch,sample_seq,stream) DO UPDATE SET digest=
 CASE WHEN history_ids.digest=excluded.digest THEN excluded.digest END WHERE history_ids.digest<>excluded.digest RETURNING *),
 written AS (
 INSERT INTO history_raw SELECT src,pt,mapping,epoch,i.seq,g.stream,val,device,received,vq,tq,
 to_timestamp(coalesce(device,received)/1000.0) FROM input_rows i JOIN sample_guard g ON
 (src,pt,mapping,epoch,i.seq)=(g.source_id,g.point_code,g.mapping_epoch,g.source_epoch,g.sample_seq)
 ON CONFLICT DO NOTHING)
INSERT INTO history_watermark SELECT queue_id,stream,seq FROM batch_guard WHERE true
 ON CONFLICT(queue_id,stream) DO UPDATE SET seq=greatest(history_watermark.seq,excluded.seq);)SQL";
}
} // namespace edge_gateway::history
