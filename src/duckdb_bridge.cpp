#include "duckdb_bridge.hpp"
#include "control_schema.hpp"
#include "cycle.hpp"
#include "sql_name.hpp"
#include "transform_macros.hpp"

#include <map>
#include <set>
#include "payload.hpp"
#include "json_util.hpp"
#include "reload_guard.hpp"
#include "sxml_binary.hpp"

#include <chrono>
#include <cstdlib>
#include <future>
#include <mutex>
#include <random>
#include <sstream>
#include <stdexcept>
#include <thread>
#include <unordered_map>

#include "duckdb.hpp"
#include "duckdb/main/query_result_stream.hpp"

// Same guard as erpl_rev_telemetry.cpp: the version is a compile definition on
// the real targets, and this keeps the file compilable (and readable by tooling)
// without it.
#ifndef ERPL_REV_DUCKDB_VERSION
#define ERPL_REV_DUCKDB_VERSION "unknown"
#endif

namespace erpl_rev {

namespace {

// SQL single-quote escaping for string literals.
std::string SqlQuote(const std::string &s) {
    std::string out = "'";
    for (char c : s) { if (c == '\'') out += "''"; else out += c; }
    out += "'";
    return out;
}

// Render a parsed JSON cell as a SQL literal.
std::string CellToSql(const json::Cell &c) {
    if (c.is_null) return "NULL";
    if (c.is_string) return SqlQuote(c.value);
    return c.value;   // number/bool verbatim
}

// DuckDB folds unquoted identifiers to lower case; we lower-case BXML column
// names (which arrive upper-case from ABAP) to match the stored/target names.
std::string LowerName(const std::string &s) {
    std::string l = s;
    for (char &c : l) if (c >= 'A' && c <= 'Z') c = char(c - 'A' + 'a');
    return l;
}

// Sanitize a DuckDB column name into a valid ABAP component name so ABAP can
// build the result structure (cl_abap_structdescr) — else expression columns
// like count(*) ("count_star()") raise CX_SY_STRUCT_COMP_NAME. Uppercase; map
// any char outside [A-Z0-9_] to '_'; trim leading/trailing '_'; ensure a
// letter/underscore start; cap at 30 chars. The SAME sanitized name is used for
// both EV_COLUMNS and the BXML element, so they still bind. (Alias expression
// columns for prettier headers.)
std::string SanitizeColName(const std::string &s) {
    std::string u;
    for (char c : s) {
        char up = (c >= 'a' && c <= 'z') ? char(c - 'a' + 'A') : c;
        u += ((up >= 'A' && up <= 'Z') || (up >= '0' && up <= '9') || up == '_')
                 ? up : '_';
    }
    size_t a = u.find_first_not_of('_');
    size_t b = u.find_last_not_of('_');
    u = (a == std::string::npos) ? std::string() : u.substr(a, b - a + 1);
    if (u.empty()) u = "COL";
    if (!((u[0] >= 'A' && u[0] <= 'Z') || u[0] == '_')) u = "C" + u;
    if (u.size() > 30) u = u.substr(0, 30);
    return u;
}

// One cell as raw text for BXML (NULL -> empty element). DuckDB Value::ToString
// gives canonical text (ISO dates/times, plain decimals) that asXML `id`
// deserializes back into the matching ABAP type.
std::string CellText(duckdb::DataChunk &chunk, duckdb::idx_t col, duckdb::idx_t row) {
    auto v = chunk.GetValue(col, row);
    return v.IsNull() ? std::string() : v.ToString();
}

// A single-quoted SQL string literal with embedded quotes doubled.
std::string SqlLit(const std::string &s) {
    std::string r = "'";
    for (char c : s) { if (c == '\'') r += "''"; r += c; }
    return r + "'";
}

// The trigger-CDC state-machine transition guard.
bool AllowedCdcTransition(const std::string &from, const std::string &to) {
    // INCONSISTENT and ERROR are OBSERVATIONS, not steps in the lifecycle, and
    // they are reachable from anywhere.
    //
    // The lifecycle guard used to refuse them, which made the trigger tier
    // unable to record what the catalogue actually said: a trigger dropped out
    // of band left the target ACTIVE, `cdc status` threw "illegal transition
    // ACTIVE -> INCONSISTENT", and the target went on cycling and capturing
    // nothing. A status derived from probing the database cannot be constrained
    // by a state machine that assumes only this program changes it -- the whole
    // reason to probe is that something else did.
    if (to == "INCONSISTENT" || to == "ERROR") return true;
    // ...and a target observed broken must be able to come back once it is
    // repaired or re-provisioned.
    if (from == "INCONSISTENT" || from == "ERROR")
        return to == "ACTIVE" || to == "SEEDED" || to == "PROVISIONED" || to == "DISABLED";

    if (from == "PROVISIONED") return to == "SEEDED" || to == "DISABLED";
    if (from == "SEEDED")      return to == "ACTIVE" || to == "DISABLED";
    if (from == "ACTIVE")      return to == "ACTIVE" || to == "DISABLED";
    if (from == "DISABLED")    return to == "PROVISIONED";
    return false;
}

// Two transactions wrote the same row or catalog entry and this one lost.
struct WriteConflict : std::runtime_error {
    using std::runtime_error::runtime_error;
};

[[noreturn]] void ThrowQueryError(const duckdb::BaseQueryResult &r) {
    const std::string msg = "DuckDB query failed: " + r.GetError();
    if (r.GetErrorObject().Type() == duckdb::ExceptionType::TRANSACTION &&
        (msg.find("Conflict on") != std::string::npos ||
         msg.find("write-write conflict") != std::string::npos))
        throw WriteConflict(msg);
    throw std::runtime_error(msg);
}

[[noreturn]] void ThrowQueryError(const duckdb::ResultStreamBase &r) {
    const std::string msg = "DuckDB query failed: " + r.GetError();
    if (r.GetErrorObject().Type() == duckdb::ExceptionType::TRANSACTION &&
        (msg.find("Conflict on") != std::string::npos ||
         msg.find("write-write conflict") != std::string::npos))
        throw WriteConflict(msg);
    throw std::runtime_error(msg);
}

// DuckDB v2.0.1 replaced Connection::SendQuery (multi-statement chained ->next)
// with single-statement Connection::Submit + QueryResultStream. Run leading
// statements eagerly and submit the last statement, streaming only when safe
// for early cancellation (SELECT that writes nothing).
bool RunLeadingAndSubmitLast(
    duckdb::Connection &con, const std::string &sql,
    duckdb::unique_ptr<duckdb::QueryResult> &res_out,
    std::unique_ptr<duckdb::QueryResultStream<duckdb::ChunkFormat>> &stream_out) {
    auto stmts = con.ExtractStatements(sql);
    if (stmts.empty()) return false;
    for (size_t i = 0; i + 1 < stmts.size(); ++i) {
        auto lead = con.Query(std::move(stmts[i]));
        if (lead->HasError()) ThrowQueryError(*lead);
    }
    const auto st_type = stmts.back()->type;
    auto submitted = con.Submit(std::move(stmts.back()));
    if (submitted->HasError()) ThrowQueryError(*submitted);
    if (duckdb::StreamsByDefault(st_type, *submitted, /*reads_to_the_end=*/false)) {
        stream_out = std::make_unique<duckdb::QueryResultStream<duckdb::ChunkFormat>>(
            std::move(submitted));
    } else {
        // Materialize() only marks the result retained; Complete() actually
        // runs it now so DDL/DML without QUERY_RESULT execute and any error
        // (e.g. WriteConflict) is surfaced via ThrowQueryError instead of
        // throwing InvalidInputException from Fetch().
        submitted->Materialize();
        submitted->Complete();
        if (submitted->HasError()) ThrowQueryError(*submitted);
        res_out = std::move(submitted);
    }
    return true;
}

} // namespace

// A streaming cursor owns its OWN DuckDB connection (DuckDB permits only one
// active stream per connection) and the lazy result it pages through.
//
// Prefetch: after serving page N, a background task produces page N+1 into
// `pending` (one page ahead, double-buffered), so DuckDB fetch + BXML encode
// overlap the RFC round-trip and ABAP-side decode. At most two pages exist at
// once (one buffered + one building), so memory stays bounded. Only ONE thread
// ever touches `result` at a time: the foreground always .get()s `pending`
// (waiting for the background task) before touching `result` again, and the
// per-cursor `mtx` serialises concurrent FetchCursor calls.
//
// `pending` is declared LAST so it destructs FIRST: a std::async(launch::async)
// future blocks in its destructor until the task completes, guaranteeing the
// background task stops touching `result`/`con` before those are destroyed.
struct Cursor {
    std::unique_ptr<duckdb::Connection> con;
    duckdb::unique_ptr<duckdb::QueryResult> result;
    std::unique_ptr<duckdb::QueryResultStream<duckdb::ChunkFormat>> stream;
    std::vector<QueryColumn> columns;
    std::mutex mtx;          // serialises Fetch on this cursor
    bool done = false;
    long long page_rows = 0; // fixed at the first FetchCursor; prefetch reuses it
    std::future<CursorPage> pending;
};

namespace {

// Pull whole DataChunks (each <= STANDARD_VECTOR_SIZE) until `page_rows` is
// reached or the stream ends, and BXML-encode them. Touches only `cur` members
// and must be called single-threaded w.r.t. this cursor (see Cursor docs).
CursorPage ProducePage(Cursor &cur, long long page_rows) {
    CursorPage page;
    if (cur.done) { page.done = true; return page; }

    const duckdb::idx_t ncol = cur.columns.size();
    std::vector<std::string> colnames;
    colnames.reserve(ncol);
    for (auto &c : cur.columns) colnames.push_back(c.name);
    // Stream straight into BXML — no intermediate row-major string matrix. The
    // dominant case (every replicated SAP column is stored VARCHAR) reads the
    // string_t bytes flat, with zero Value allocation; BLOB / numeric / computed
    // columns keep the canonical Value::ToString() path so output is byte-identical.
    sxml::StreamEncoder enc(std::move(colnames));

    long long got = 0;
    while (page_rows <= 0 || got < page_rows) {
        duckdb::unique_ptr<duckdb::DataChunk> chunk;
        if (cur.stream) {
            chunk = cur.stream->Fetch();
            if (cur.stream->HasError())
                throw std::runtime_error("DuckDB query failed: " + cur.stream->GetError());
        } else {
            chunk = cur.result->Fetch();
            if (cur.result->HasError())
                throw std::runtime_error("DuckDB query failed: " + cur.result->GetError());
        }
        if (!chunk || chunk->size() == 0) { cur.done = true; break; }
        chunk->Flatten();   // guarantee FLAT vectors so string_t reads are direct
        const duckdb::idx_t n = chunk->size();
        for (duckdb::idx_t row = 0; row < n; row++) {
            enc.StartRow();
            for (duckdb::idx_t c = 0; c < ncol; c++) {
                auto &vec = chunk->data[c];
                if (vec.GetType().id() == duckdb::LogicalTypeId::VARCHAR) {
                    if (!duckdb::FlatVector::Validity(vec).RowIsValid(row)) {
                        enc.Cell(c, nullptr, 0);
                    } else {
                        auto &s = duckdb::FlatVector::GetData<duckdb::string_t>(vec)[row];
                        enc.Cell(c, s.GetData(), s.GetSize());
                    }
                } else {
                    std::string s = CellText(*chunk, c, row);
                    enc.Cell(c, s.data(), s.size());
                }
            }
            enc.EndRow();
            got++;
        }
    }
    page.fetched = got;
    page.done = cur.done;
    if (got > 0) page.bxml = enc.Finish();
    return page;
}

} // namespace

struct CursorStore {
    std::mutex mtx;
    std::unordered_map<std::string, std::shared_ptr<Cursor>> map;
    long long counter = 0;
    static constexpr size_t kMaxOpen = 64;
};

DuckDbBridge::DuckDbBridge(const std::string &path, const std::string &init_sql)
    : db_(std::make_unique<duckdb::DuckDB>(path.empty() ? nullptr : path.c_str())),
      cursors_(std::make_unique<CursorStore>()) {
    // GLOBAL engine config, inherited by every per-op connection. We never rely on
    // row insertion order (targets get a PRIMARY KEY; reads ORDER BY explicitly),
    // so preserve_insertion_order=false lowers memory and speeds large bulk ops.
    // Ops can tune further (memory_limit/threads/checkpoint_threshold/temp_directory)
    // via ERPL_REV_DUCKDB_INIT, e.g. "SET GLOBAL memory_limit='32GB'".
    duckdb::Connection con(*db_);
    auto r = con.Query("SET GLOBAL preserve_insertion_order=false");
    if (r->HasError())
        throw std::runtime_error("DuckDB config failed: " + r->GetError());

    // Remote (httpfs) reads of MANY files — e.g. a SQL-console read_parquet over a
    // long list like the 12/72-month NYC-taxi example — otherwise open a fresh TLS
    // connection per range request. With default httpfs_connection_caching=false
    // that is a handshake storm that, compounded by retries/CloudFront throttling,
    // hangs the server (and the synchronous SAP GUI) for minutes even though the
    // duckdb CLI runs the same query in seconds. Cache remote file metadata and
    // REUSE HTTP connections so multi-file remote reads stay fast.
    con.Query("SET GLOBAL enable_http_metadata_cache=true");   // core setting; offline-safe
    // httpfs_connection_caching only exists once httpfs is loaded. Load it from the
    // local extension cache (no INSTALL => no network, so an air-gapped boot just
    // skips this); a later remote query auto-loads it anyway.
    if (!con.Query("LOAD httpfs")->HasError())
        con.Query("SET GLOBAL httpfs_connection_caching=true");
    // Control schema: every table erpl-rev owns is created and evolved from the
    // one ordered migration list in control_schema.cpp, so a DuckDB file from an
    // older binary is migrated in place at boot rather than diverging. v1 of that
    // list is exactly the DDL that used to be inline here.
    //
    // Only the server migrates: the CLI reaches DuckDB over quack while the
    // server holds the file lock, so it must never run this.
    schema::Migrate(con, ERPL_REV_VERSION);

    // The run-stats view is CREATE OR REPLACE on every open rather than a
    // migration, so a view fix reaches existing files without a version bump.
    auto rview = con.Query(
        "CREATE OR REPLACE VIEW erpl_rev_run_stats AS SELECT "
        "run_id, ts AS finished_at, "
        "ts - (COALESCE(duration_ms,0) * INTERVAL '1 millisecond') AS started_at, "
        "target, source, run_type, method, status, duration_ms, "
        "rows_read, rows_ins, rows_upd, rows_del, "
        "(COALESCE(rows_ins,0)+COALESCE(rows_upd,0)+COALESCE(rows_del,0)) AS rows_applied, "
        "CASE WHEN duration_ms > 0 THEN "
        "(COALESCE(rows_ins,0)+COALESCE(rows_upd,0)+COALESCE(rows_del,0))*1000.0/duration_ms "
        "ELSE NULL END AS rows_per_sec, "
        "wm_from, wm_to, jobs, (status='SUCCESS') AS is_success, error_text "
        "FROM _erpl_rev_run_stats");
    if (rview->HasError())
        throw std::runtime_error("DuckDB run-stats view init failed: " + rview->GetError());

    // --- the operational views ----------------------------------------------
    //
    // What an operator asks is never "show me the run table"; it is "is
    // replication keeping up, and which target is the problem". These answer
    // exactly that, and every surface that displays them -- the CLI, the TUI,
    // the metrics endpoint, the ABAP screen -- reads the SAME view, so four
    // displays cannot disagree about whether a target is healthy.
    //
    // Views, not a rollup: nothing extra to write on the cycle path, nothing to
    // keep consistent, and they cannot drift from the truth because they are it.
    auto tview = con.Query(
        "CREATE OR REPLACE VIEW erpl_rev_targets AS SELECT "
        "target, method, coalesce(cadence,'manual') AS cadence, "
        "coalesce(status,'IDLE') AS status, "
        // NULL, not zero, when it has never run. A target registered and never
        // run is the commonest "why is there no data" call, and reporting it as
        // current sends the operator looking anywhere but at it.
        "CASE WHEN last_run_ts IS NULL THEN NULL "
        "     ELSE CAST(epoch(now()) - epoch(last_run_ts) AS BIGINT) END AS lag_seconds, "
        "last_run_ts, coalesce(rows_applied,0) AS last_rows, "
        // What the last cycle actually DID, three ways. rows_applied is their
        // sum, and a sum cannot tell a target that loaded a million rows from
        // one that deleted them -- which is the single most consequential
        // distinction an operator can draw from this view.
        //
        // Read from the run statistics rather than stored on the registry: a
        // stored copy is a second place for the truth to live, and the one
        // thing every surface here agrees on is that these are views over what
        // the engine already wrote. The cost is one windowed scan of a table
        // with one row per cycle, shared by the CLI, the TUI, the metrics
        // endpoint and the ABAP screen because they all read this view.
        "coalesce(r.rows_ins,0) AS last_ins, "
        "coalesce(r.rows_upd,0) AS last_upd, "
        "coalesce(r.rows_del,0) AS last_del, "
        "coalesce(fail_count,0) AS fail_count, last_error, "
        "coalesce(log_enabled,false) AS log_enabled, "
        "coalesce(wm_value,'') AS watermark, "
        // Three different operator actions, kept apart. Collapsing them into
        // one "unhealthy" flag makes the view useless for deciding what to DO:
        // a parked target needs unpark, a blocked one needs re-registering, a
        // failing one needs its error read.
        "(coalesce(status,'') = 'BLOCKED') AS is_blocked, "
        "(parked_until IS NOT NULL AND parked_until > now()) AS is_parked, "
        "park_reason, "
        // The trigger registry's own health, for the faults that are NOT a
        // failed cycle: a trigger dropped by a transport, a log table removed,
        // a provisioning that never finished. Those leave _erpl_rev_cdc outside
        // ACTIVE/SEEDED -- which silently stops the planner scheduling the
        // target -- while _erpl_rev_delta_state still says whatever the last
        // successful cycle said. The target simply goes quiet, and every
        // surface reports it healthy.
        //
        // NULL for a target that is not on the trigger tier, so a watermark
        // target reads as "no trigger registry", not as "trigger broken".
        "c.cdc_status_raw AS cdc_status, c.cdc_error_raw AS cdc_error, "
        // The per-target lease, so a cycle that died holding one is visible.
        // A RUNNING row whose lease aged past max_cycle_secs belongs to a dead
        // cycle: the planner reclaims it, but until then the target reads as
        // mid-run with a recent last_run_ts and zero failures.
        "CASE WHEN lease_ts IS NULL THEN NULL "
        "     ELSE CAST(epoch(now()) - epoch(lease_ts) AS BIGINT) END AS lease_age_s, "
        "(coalesce(status,'') = 'RUNNING' AND lease_ts IS NOT NULL "
        " AND lease_ts < now() - (coalesce(max_cycle_secs,3600) * INTERVAL '1 second')) "
        "AS is_stale_lease, "
        // The APE crash copy still waiting for APE_RECOVER: spill rows past
        // the merged position. At/below it is recovered history, not pending
        // work, so the comparison is strict.
        "(SELECT count(*) FROM _erpl_rev_ape_spill s WHERE s.target = "
        "_erpl_rev_delta_state.target "
        " AND s.batch_index > coalesce(_erpl_rev_delta_state.spill_batch,-1)) "
        "AS ape_spill_pending, "
        // Where a quiet subscription or a release-override use leaves its
        // observable trace. Both exit clean, so this stays advisory: exposed
        // here, but never part of is_healthy.
        "last_warning, "
        // A trigger target whose registry is not ACTIVE or SEEDED is NOT
        // healthy, whatever delta_state remembers of the last good cycle: the
        // planner will not schedule it, so it has stopped replicating. This is
        // the one place is_healthy has to know about the tier, and every
        // surface that reads this view inherits the answer.
        "(last_run_ts IS NOT NULL AND coalesce(fail_count,0) = 0 "
        " AND coalesce(status,'') <> 'BLOCKED' "
        " AND (c.cdc_status_raw IS NULL "
        "      OR c.cdc_status_raw IN ('ACTIVE','SEEDED')) "
        " AND (parked_until IS NULL OR parked_until <= now())"
        " AND NOT (coalesce(status,'') = 'RUNNING' AND lease_ts IS NOT NULL "
        "         AND lease_ts < now() - (coalesce(max_cycle_secs,3600) * INTERVAL '1 second')) "
        " AND (SELECT count(*) FROM _erpl_rev_ape_spill s WHERE s.target = "
        "_erpl_rev_delta_state.target "
        "     AND s.batch_index > coalesce(_erpl_rev_delta_state.spill_batch,-1)) = 0) "
        "AS is_healthy "
        "FROM _erpl_rev_delta_state "
        // LEFT JOIN, and the subquery renames its key: a target registered but
        // never run must still appear, with zeros rather than vanishing.
        "LEFT JOIN (SELECT target AS rs_target, rows_ins, rows_upd, rows_del, "
        "                  row_number() OVER (PARTITION BY target "
        "                                     ORDER BY run_id DESC) AS rn "
        "           FROM _erpl_rev_run_stats) r "
        "  ON r.rs_target = _erpl_rev_delta_state.target AND r.rn = 1 "
        // The subquery RENAMES its columns rather than joining the table
        // directly: _erpl_rev_cdc carries target, status and last_run_ts too,
        // and every one of those is a column this view already selects
        // unqualified. Same shape as the run-statistics join above, for the
        // same reason.
        "LEFT JOIN (SELECT target AS cdc_target, status AS cdc_status_raw, "
        "                  error AS cdc_error_raw "
        "           FROM _erpl_rev_cdc) c "
        "  ON c.cdc_target = _erpl_rev_delta_state.target");
    if (tview->HasError())
        throw std::runtime_error("DuckDB targets view init failed: " + tview->GetError());

    // One row, so no display has to aggregate client-side and get it subtly
    // different from the next display. "Nothing is replicating" is usually the
    // daemon rather than the targets, so its heartbeat is here too -- a stale
    // one says so directly instead of leaving the operator to infer it from
    // every target being late at once.
    auto hview = con.Query(
        "CREATE OR REPLACE VIEW erpl_rev_health AS SELECT "
        "(SELECT count(*) FROM erpl_rev_targets) AS targets, "
        "(SELECT count(*) FROM erpl_rev_targets WHERE is_healthy) AS healthy, "
        "(SELECT count(*) FROM erpl_rev_targets WHERE is_blocked) AS blocked, "
        "(SELECT count(*) FROM erpl_rev_targets WHERE is_parked) AS parked, "
        "(SELECT count(*) FROM erpl_rev_targets WHERE fail_count > 0) AS failing, "
        "(SELECT max(lag_seconds) FROM erpl_rev_targets) AS worst_lag_seconds, "
        "(SELECT count(*) FROM erpl_rev_targets WHERE lag_seconds IS NULL) AS never_run, "
        "(SELECT count(*) FROM erpl_rev_targets WHERE is_stale_lease) AS stale_leases, "
        "(SELECT coalesce(sum(ape_spill_pending),0) FROM erpl_rev_targets) AS ape_spill_pending, "
        "(SELECT count(*) FROM erpl_rev_targets WHERE last_warning IS NOT NULL "
        " AND last_warning <> '') AS warned, "
        "(SELECT coalesce(status,'STOPPED') FROM _erpl_rev_daemon WHERE id=1) AS daemon_status, "
        "(SELECT CASE WHEN heartbeat_ts IS NULL THEN NULL "
        "             ELSE CAST(epoch(now()) - epoch(heartbeat_ts) AS BIGINT) END "
        " FROM _erpl_rev_daemon WHERE id=1) AS daemon_heartbeat_age_s, "
        "(SELECT coalesce(ticks,0) FROM _erpl_rev_daemon WHERE id=1) AS daemon_ticks");
    if (hview->HasError())
        throw std::runtime_error("DuckDB health view init failed: " + hview->GetError());

    // Transformation macros, recreated on every open for the same reason as the
    // view above: a macro stored as versioned DDL in a customer's file could
    // never be corrected, so a bug found later would stay broken on every file
    // already created.
    auto macros = con.Query(TransformMacroSql());
    if (macros->HasError())
        throw std::runtime_error("DuckDB transform macros init failed: " + macros->GetError());

    // The currency macros depend on TCURX being replicated. DuckDB binds a macro
    // body eagerly, so referencing a missing table here would stop the server
    // booting; instead the macro is defined to raise a clear error, and the
    // failure lands on the query that needs it.
    bool have_tcurx = false;
    {
        auto t = con.Query("SELECT count(*) FROM duckdb_tables() WHERE lower(table_name)='tcurx'");
        have_tcurx = !t->HasError() && t->RowCount() > 0 &&
                     t->Collection().GetRows().GetValue(0, 0).GetValue<int64_t>() > 0;
    }
    auto cmac = con.Query(CurrencyMacroSql(have_tcurx));
    if (cmac->HasError())
        throw std::runtime_error("DuckDB currency macros init failed: " + cmac->GetError());

    // Boot init: explicit init_sql (CLI/--init-file) wins; else env fallback. Runs
    // INSTALL/LOAD/CREATE SECRET/ATTACH so replication can publish to external
    // targets (parquet object stores, postgres, ducklake, bigquery, iceberg).
    std::string init = init_sql;
    if (init.empty()) {
        if (const char *extra = std::getenv("ERPL_REV_DUCKDB_INIT"))
            init = extra;
    }
    if (!init.empty()) {
        auto e = con.Query(init);
        if (e->HasError())
            throw std::runtime_error("DuckDB init SQL failed: " + e->GetError());
    }

    // Checkpoint everything boot wrote (migrations, views, macros) out of the
    // WAL before serving anything. Migrate() already checkpoints its own DDL,
    // but the views and macros recreated below it are catalog writes too, and
    // any un-checkpointed boot DDL replays on the next open -- where
    // ALTER ... ADD COLUMN ... DEFAULT crashes outright (see Migrate). File
    // databases only: an in-memory engine has no WAL, and most test bridges
    // are in-memory.
    if (!path.empty()) {
        auto ck = con.Query("CHECKPOINT");
        if (ck->HasError())
            throw std::runtime_error("DuckDB checkpoint after boot failed: " + ck->GetError());
    }
}

DuckDbBridge::~DuckDbBridge() = default;

CursorOpen DuckDbBridge::OpenCursor(const std::string &sql) {
    auto cur = std::make_shared<Cursor>();
    cur->con = std::make_unique<duckdb::Connection>(*db_);
    duckdb::unique_ptr<duckdb::QueryResult> res;
    std::unique_ptr<duckdb::QueryResultStream<duckdb::ChunkFormat>> stream;
    if (!RunLeadingAndSubmitLast(*cur->con, sql, res, stream))
        throw std::runtime_error("DuckDB query failed: empty statement");
    const auto &names = stream ? stream->GetNames() : res->GetNames();
    const auto &types = stream ? stream->GetTypes() : res->GetTypes();
    std::unordered_map<std::string, int> seen;
    for (duckdb::idx_t c = 0; c < names.size(); c++) {
        std::string name = SanitizeColName(names[c].GetIdentifierName());
        if (int &n = seen[name]) {            // collision -> suffix _2, _3, …
            std::string suffix = "_" + std::to_string(++n);
            if (name.size() + suffix.size() > 30) name = name.substr(0, 30 - suffix.size());
            name += suffix;
        } else { n = 1; }
        cur->columns.push_back({name, types[c].ToString()});
    }
    cur->result = std::move(res);
    cur->stream = std::move(stream);

    std::lock_guard<std::mutex> lk(cursors_->mtx);
    if (cursors_->map.size() >= CursorStore::kMaxOpen)
        throw std::runtime_error("too many open cursors");
    std::string handle = "cur_" + std::to_string(++cursors_->counter);
    cursors_->map[handle] = cur;
    return {handle, cur->columns};
}

CursorPage DuckDbBridge::FetchCursor(const std::string &handle, long long page_rows) {
    std::shared_ptr<Cursor> cur;
    {
        std::lock_guard<std::mutex> lk(cursors_->mtx);
        auto it = cursors_->map.find(handle);
        if (it == cursors_->map.end())
            throw std::runtime_error("unknown cursor handle: " + handle);
        cur = it->second;
    }
    std::lock_guard<std::mutex> lk(cur->mtx);

    // Page size is fixed at the first FetchCursor (prefetch reuses it); later
    // page_rows changes are ignored so a buffered page stays valid.
    if (cur->page_rows == 0) cur->page_rows = page_rows;
    const long long pr = cur->page_rows;

    // Consume the prefetched page if one is in flight (this overlapped the RFC
    // round-trip); otherwise produce the first page synchronously.
    CursorPage page = cur->pending.valid() ? cur->pending.get()
                                           : ProducePage(*cur, pr);

    // Kick off prefetch of the NEXT page unless the stream is exhausted.
    if (!page.done) {
        Cursor *raw = cur.get();
        cur->pending = std::async(std::launch::async,
                                  [raw, pr] { return ProducePage(*raw, pr); });
    }
    return page;
}

void DuckDbBridge::CloseCursor(const std::string &handle) {
    // Take ownership of the cursor under the map lock, then RELEASE the lock before
    // letting it destruct: ~Cursor blocks in the pending-future destructor until the
    // background prefetch finishes touching result/con, and we must not hold the
    // shared cursor-map mutex while waiting (it would stall every other cursor op).
    std::shared_ptr<Cursor> cur;
    {
        std::lock_guard<std::mutex> lk(cursors_->mtx);
        auto it = cursors_->map.find(handle);
        if (it != cursors_->map.end()) { cur = std::move(it->second); cursors_->map.erase(it); }
    }
    // `cur` destructs here, outside the map lock.
}

// Run a statement on a given connection and throw on error. Each public bridge
// operation uses its OWN connection (DuckDB allows many concurrent connections on
// one database — the cursor prefetch already relies on this), so the operations
// are thread-safe WITHOUT a global lock, enabling parallel ingest and reads.
static void Exec(duckdb::Connection &con, const std::string &sql) {
    auto r = con.Query(sql);
    if (r->HasError())
        throw std::runtime_error("DuckDB execute failed: " + r->GetError());
}

void DuckDbBridge::Execute(const std::string &sql) {
    duckdb::Connection con(*db_);
    Exec(con, sql);
}

std::string DuckDbBridge::StartQuack(const std::string &listen, bool allow_other_host,
                                    const std::string &token) {
    // quack_serve's token generator calls DatabaseInstance::GetEncryptionUtil(false),
    // which autoloads httpfs. Install and load httpfs in the host before entering
    // quack.duckdb_extension so a missing httpfs cannot throw from
    // InstallExternalExtension across the static-libgcc / dynamic-libstdc++
    // boundary (SIGABRT on Linux) or raise InvalidConfigurationException on Windows.
    Execute("INSTALL httpfs");
    Execute("LOAD httpfs");

    // The quack extension is not bundled — pull it from the configured
    // extension repository (idempotent if already cached) and load it.
    Execute("INSTALL quack");
    Execute("LOAD quack");

    std::string sql = "CALL quack_serve(" + SqlQuote(listen);
    if (allow_other_host) sql += ", allow_other_hostname => true";
    if (!token.empty()) sql += ", token => " + SqlQuote(token);
    sql += ")";

    QueryResult r = Query(sql);   // returns the listening URI / HTTP URL / token
    std::string out = "[";
    for (size_t i = 0; i < r.rows.size(); i++) { if (i) out += ","; out += r.rows[i]; }
    out += "]";
    return out;
}

void DuckDbBridge::StartTunnel(const std::string &import_sql) {
    // From `community`, not a bare INSTALL: erpl_tunnel is published in DuckDB's
    // community-extensions repository, so this is a signed artifact over HTTPS --
    // the same trust story as the quack install above, and the reason no
    // allow_unsigned_extensions widening is needed anywhere in this process.
    try {
        Execute("INSTALL erpl_tunnel FROM community");
        Execute("LOAD erpl_tunnel");
    } catch (const std::exception &e) {
        throw std::runtime_error(
            std::string("cannot load the erpl_tunnel extension: ") + e.what() +
            "\n  A DuckDB extension is built against one exact engine version, and this"
            "\n  binary embeds DuckDB " ERPL_REV_DUCKDB_VERSION ". Check that a community"
            "\n  build exists for it, or drop --tunnel-secret and reach the gateway"
            "\n  directly (an outbound route to it is all the server needs).");
    }
    // tunnel_import returns (tunnel_id, message); run it as a query so a failure
    // message from the backend reaches the caller rather than being discarded.
    Query(import_sql);
}

std::string DuckDbBridge::TunnelInfo(const std::string &local_port) {
    // tunnels() is the extension's own view of its forwards. Matching on the
    // local port rather than the tunnel id keeps this independent of how
    // erpl-tunnel names things.
    QueryResult r = Query("SELECT * FROM tunnels() WHERE local_port = " + local_port);
    return r.rows.empty() ? std::string() : r.rows.front();
}

void DuckDbBridge::StopQuack(const std::string &listen) {
    Execute("CALL quack_stop(" + SqlQuote(listen) + ")");
}

QueryResult DuckDbBridge::Query(const std::string &sql, long long max_rows, bool want_total) {
    // Drivers running side by side write the same rows -- every one of them
    // claims the oldest queued command -- and DuckDB fails all but one writer.
    // A lone statement in its own transaction was then not applied at all, so
    // running it again is safe. Anything longer may have applied its earlier
    // statements and is never repeated.
    constexpr int kAttempts = 100;
    for (int attempt = 1;; ++attempt) {
        try {
            return QueryOnce(sql, max_rows, want_total);
        } catch (const WriteConflict &) {
            if (attempt >= kAttempts ||
                duckdb::Connection(*db_).ExtractStatements(sql).size() != 1)
                throw;
        }
        // Jittered, so the losers do not collide again in step.
        thread_local std::minstd_rand rng(std::random_device{}());
        const int ceiling_ms = attempt < 20 ? attempt : 20;
        std::this_thread::sleep_for(std::chrono::milliseconds(1 + rng() % ceiling_ms));
    }
}

QueryResult DuckDbBridge::QueryOnce(const std::string &sql, long long max_rows, bool want_total) {
    // Stream the result: RunLeadingAndSubmitLast runs any leading statements
    // eagerly and streams the LAST statement lazily when safe for early stop
    // (a capped `SELECT *` over a huge table no longer scans it all). With
    // want_total=true (or no cap), the full result is drained to report the exact
    // total. Non-result final statements (INSERT/DDL/…) materialize and return.
    duckdb::Connection con(*db_);
    duckdb::unique_ptr<duckdb::QueryResult> res;
    std::unique_ptr<duckdb::QueryResultStream<duckdb::ChunkFormat>> stream;
    QueryResult out;
    if (!RunLeadingAndSubmitLast(con, sql, res, stream))
        return out;

    const auto &props = stream ? stream->GetStatementProperties() : res->GetStatementProperties();
    if (props.return_type != duckdb::StatementReturnType::QUERY_RESULT)
        return out;

    const auto &names = stream ? stream->GetNames() : res->GetNames();
    const auto &types = stream ? stream->GetTypes() : res->GetTypes();
    const idx_t ncol = names.size();
    for (idx_t c = 0; c < ncol; c++)
        out.columns.push_back({names[c].GetIdentifierName(), types[c].ToString()});

    long long total = 0;   // rows seen (== shipped unless want_total drains past cap)
    bool more = false;     // at least one row exists beyond the cap
    bool stop = false;
    while (!stop) {
        duckdb::unique_ptr<duckdb::DataChunk> chunk;
        if (stream) {
            chunk = stream->Fetch();
            if (stream->HasError()) ThrowQueryError(*stream);
        } else {
            chunk = res->Fetch();
            if (res->HasError()) ThrowQueryError(*res);
        }
        if (!chunk || chunk->size() == 0) break;
        const idx_t nrow = chunk->size();
        for (idx_t row = 0; row < nrow; row++) {
            if (max_rows > 0 && (long long)out.rows.size() >= max_rows) {
                more = true;
                if (!want_total) { stop = true; break; }  // stop: the stream is cancelled on return
                total++;                                  // want_total: count the rest, no JSON
                continue;
            }
            total++;
            std::string obj = "{";
            for (idx_t c = 0; c < ncol; c++) {
                if (c) obj += ",";
                obj += json::QuoteString(out.columns[c].name);
                obj += ":";
                auto val = chunk->GetValue(c, row);
                if (val.IsNull()) {
                    obj += "null";
                } else {
                    auto id = types[c].id();
                    bool numeric =
                        id == duckdb::LogicalTypeId::TINYINT ||
                        id == duckdb::LogicalTypeId::SMALLINT ||
                        id == duckdb::LogicalTypeId::INTEGER ||
                        id == duckdb::LogicalTypeId::BIGINT ||
                        id == duckdb::LogicalTypeId::HUGEINT ||
                        id == duckdb::LogicalTypeId::UTINYINT ||
                        id == duckdb::LogicalTypeId::USMALLINT ||
                        id == duckdb::LogicalTypeId::UINTEGER ||
                        id == duckdb::LogicalTypeId::UBIGINT ||
                        id == duckdb::LogicalTypeId::FLOAT ||
                        id == duckdb::LogicalTypeId::DOUBLE ||
                        id == duckdb::LogicalTypeId::DECIMAL;
                    bool boolean = id == duckdb::LogicalTypeId::BOOLEAN;
                    if (numeric || boolean) obj += val.ToString();
                    else obj += json::QuoteString(val.ToString());
                }
            }
            obj += "}";
            out.rows.push_back(std::move(obj));
        }
    }
    out.truncated = more;
    // Exact total when drained (want_total or uncapped); otherwise a cap+1
    // sentinel so the caller still detects truncation (row_count > shipped)
    // without us scanning the whole result just to count it.
    out.row_count = want_total ? total : (more ? max_rows + 1 : total);
    return out;
}

namespace {

// Build one INSERT (… ON CONFLICT DO UPDATE for upsert) from column names and
// already-SQL-rendered cell literals (NULL / number / quoted string).
std::string BuildInsert(const std::string &target,
                        const std::vector<std::string> &cols,
                        const std::vector<std::string> &cell_sql,
                        IngestMode mode,
                        const std::vector<std::string> &key_cols) {
    std::ostringstream sql;
    sql << "INSERT INTO " << target << " (" << sqlname::QuoteList(cols) << ") VALUES (";
    for (size_t i = 0; i < cell_sql.size(); i++) { if (i) sql << ","; sql << cell_sql[i]; }
    sql << ")";
    if (mode == IngestMode::Upsert && !key_cols.empty()) {
        sql << " ON CONFLICT (" << sqlname::QuoteList(key_cols) << ") DO UPDATE SET ";
        bool first = true;
        for (auto &col : cols) {
            bool is_key = false;
            for (auto &k : key_cols) if (k == col) { is_key = true; break; }
            if (is_key) continue;
            if (!first) sql << ",";
            first = false;
            sql << sqlname::QuoteIdent(col) << "=excluded." << sqlname::QuoteIdent(col);
        }
    }
    return sql.str();
}

} // namespace

// The stage of a WATERMARK cycle, `<target>__stg_<run>`, is the same case: its
// first load reads the whole table. It holds the lease for its own run only.
//
// A full reload (SNAPSHOT) reads into `<target>__snap` for as long as the table
// takes, and the lease of its target lasts 600 s. A second run that finds it
// expired creates the same stage again under the first one, and the first merges
// what little is in it. So every package of a running reload keeps the lease,
// also those of its parallel workers. Once a minute is enough. If two packages
// renew it at once, one of them fails, and that is as good.
static void KeepLease(duckdb::Connection &con, const std::string &staging) {
    const std::string name = LowerName(staging);
    std::string::size_type end = name.size() > 6 ? name.size() - 6 : 0;
    std::string of_run;
    if (!end || name.compare(end, 6, "__snap") != 0) {
        end = name.rfind("__stg_");
        if (end == std::string::npos || end == 0) return;
        const std::string run = name.substr(end + 6);
        if (run.empty() || run.find_first_not_of("0123456789") != std::string::npos) return;
        of_run = " AND CAST(active_run_id AS VARCHAR) = '" + run + "'";
    }
    con.Query("UPDATE _erpl_rev_delta_state SET lease_ts = now() WHERE lower(target) = " +
              SqlLit(name.substr(0, end)) + of_run +
              " AND status = 'RUNNING' AND lease_ts < now() - INTERVAL 60 SECOND");
}

long long DuckDbBridge::Ingest(const std::string &target,
                               const std::string &json_rows,
                               IngestMode mode,
                               const std::vector<std::string> &key_cols,
                               const std::string &parquet_out,
                               const std::string &init_sql,
                               const std::string &ddl) {
    duckdb::Connection con(*db_);   // own connection (thread-safe, no global lock)
    // Optional setup, in order: user init SQL (e.g. LOAD/INSTALL), then the
    // typed CREATE TABLE, before any rows are inserted.
    if (!init_sql.empty()) Exec(con, init_sql);
    if (!ddl.empty()) Exec(con, ddl);
    KeepLease(con, target);

    auto rows = json::ParseRows(json_rows);
    if (rows.empty()) {
        if (!parquet_out.empty())
            Exec(con, "COPY " + target + " TO " + SqlQuote(parquet_out) + " (FORMAT PARQUET)");
        return 0;
    }

    // Column order is taken from the first row; all rows must share it.
    std::vector<std::string> cols;
    for (auto &cell : rows.front()) cols.push_back(cell.key);

    long long n = 0;
    for (auto &row : rows) {
        std::vector<std::string> cell_sql;
        cell_sql.reserve(row.size());
        for (auto &c : row) cell_sql.push_back(CellToSql(c));
        Exec(con, BuildInsert(target, cols, cell_sql, mode, key_cols));
        n++;
    }

    if (!parquet_out.empty())
        Exec(con, "COPY " + target + " TO " + SqlQuote(parquet_out) + " (FORMAT PARQUET)");
    return n;
}

long long DuckDbBridge::IngestBxml(const std::string &target,
                                   const std::string &bxml,
                                   IngestMode mode,
                                   const std::vector<std::string> &key_cols,
                                   const std::string &parquet_out,
                                   const std::string &init_sql,
                                   const std::string &ddl,
                                   const std::string &op_col) {
    // Own connection: the appended package and the statement that consumes it
    // run on it, so concurrent ingests (async pipeline / partitioned loads)
    // don't collide and don't serialize.
    // The package may arrive gzip-framed (the ABAP side compresses wide payloads;
    // see src/payload.hpp). Inflating here rather than in the RFC handler keeps
    // the unit suite on the same path the server takes. Bind by pointer so the
    // uncompressed path -- still the default, and up to ~180 MB -- is not copied
    // just to reach the decoder.
    std::string inflated;
    const std::string *payload = &bxml;
    if (IsCompressed(bxml)) {
        inflated = MaybeInflate(bxml);
        payload = &inflated;
    }

    duckdb::Connection con(*db_);
    if (!init_sql.empty()) Exec(con, init_sql);
    if (!ddl.empty()) Exec(con, ddl);
    KeepLease(con, target);

    // Streamed, not materialised. `Decode` would build the whole package as a
    // vector<vector<string>> first -- 21 million std::string allocations and
    // ~0.5 GiB resident for a 50k-row, 420-column package -- only for the loop
    // below to copy every cell straight back out into DuckDB's vectors. The
    // streaming form hands each row over as views into `bxml`, so the copy into
    // DuckDB is the only one that happens.
    sxml::Table tbl;   // columns only; rows never populated on this path

    // Bulk path (benchmarked ~250x the old per-row INSERT, see test/bench_ingest):
    // append the package's RAW string cells straight into a QueryAppender, whose
    // ColumnDataCollection is injected into ONE vectorized, atomic statement as a
    // never-materialized CTE named `src_rel`, with per-column casts in the
    // projection. This replaced a physical VARCHAR/BLOB staging TEMP table: that
    // table was written once and read once, but still paid full storage cost on
    // the way in -- string statistics, HyperLogLog distinct counts, UTF-8
    // analysis and dictionary compression, ~16% of ingest time in the flamegraph,
    // all of it discarded immediately afterwards.
    const std::string src_rel = "erpl_pkg";

    // Delta MERGE: the payload may carry a control op column (I/U/D). It is
    // appended (so the DELETE can read it) but is NOT a target column -- exclude
    // it from the INSERT column list and the projection. mode==Merge with no
    // op_col is a plain key-based upsert. Hoisted above the decode because the
    // statement has to exist before the first row is appended.
    const std::string opl = LowerName(op_col);
    const bool merge = (mode == IngestMode::Merge) && !opl.empty();
    auto is_op = [&](const std::string &c) { return !opl.empty() && LowerName(c) == opl; };
    const bool upsert = (mode == IngestMode::Upsert || mode == IngestMode::Merge) &&
                        !key_cols.empty();

    // Columns first, then rows -- the streaming decode calls back with the
    // column names once, before any row, which is exactly the order this needs:
    // the statement cannot be built until the columns are known, and the rows
    // can then be appended as they are parsed.
    std::vector<duckdb::LogicalType> coltypes;
    std::unique_ptr<duckdb::QueryAppender> app;
    duckdb::DataChunk chunk;
    size_t ncols = 0, nrows = 0, in_chunk = 0;

    auto on_columns = [&](const std::vector<std::string> &cols) {
        tbl.columns = cols;
        ncols = cols.size();

        // Target column types, in the BXML column order (target names fold to lower).
        auto desc = con.Query("SELECT * FROM " + target + " LIMIT 0");
        if (desc->HasError())
            throw std::runtime_error("DuckDB describe failed: " + desc->GetError());
        std::unordered_map<std::string, duckdb::LogicalType> tcol;
        for (duckdb::idx_t c = 0; c < desc->ColumnCount(); c++)
            tcol.emplace(LowerName(desc->ColumnName(c).GetIdentifierName()), desc->GetTypes()[c]);
        coltypes.reserve(ncols);
        for (auto &cn : cols) {
            auto it = tcol.find(LowerName(cn));
            coltypes.push_back(it != tcol.end()
                                   ? it->second
                                   : duckdb::LogicalType(duckdb::LogicalTypeId::VARCHAR));
        }

        // Appended package: BLOB for binary target columns, VARCHAR otherwise.
        duckdb::vector<duckdb::LogicalType> vtypes;
        vtypes.reserve(ncols);
        for (size_t i = 0; i < ncols; i++)
            vtypes.push_back(coltypes[i].id() == duckdb::LogicalTypeId::BLOB
                                 ? duckdb::LogicalType::BLOB
                                 : duckdb::LogicalType::VARCHAR);
        duckdb::vector<duckdb::Identifier> vnames;
        vnames.reserve(cols.size());
        for (const auto &cn : cols) {
            vnames.emplace_back(cn);
        }

        // One set-based statement with per-column casts (atomic: a bad cast
        // aborts the whole package and leaves the target unchanged).
        // Column names are quoted (PRIMARY, /BIC/ZF) and lower-cased; DuckDB
        // matches them case-insensitively, quoted or not.
        std::string proj;
        for (size_t i = 0; i < cols.size(); i++) {
            if (is_op(cols[i])) continue;
            if (!proj.empty()) proj += ",";
            const std::string cn = sqlname::QuoteIdent(LowerName(cols[i]));
            switch (coltypes[i].id()) {
                case duckdb::LogicalTypeId::BLOB:
                case duckdb::LogicalTypeId::VARCHAR:
                    proj += cn;                                                  // passthrough
                    break;
                case duckdb::LogicalTypeId::DATE:
                    // An initial/blank DATS has no valid date: the kernel renders it
                    // as "0000-00-00" (zero) or "    -  -  " (blank, 8 spaces). Map any
                    // date made up of nothing but blanks and dashes, plus the zero-date,
                    // to NULL; a genuinely malformed non-blank date still errors loudly.
                    // `trim(c,' -')` is the two-argument trim (strip that character set
                    // from both ends), exactly equivalent to the `trim(replace(c,'-',''))`
                    // this replaced -- both are empty iff every character is a blank or a
                    // dash -- but one pass over the cell instead of two, and no
                    // intermediate string. Worth it: it runs on every DATS cell of every
                    // row, and the pair showed up at 2.7% of ingest in the flamegraph.
                    proj += "CASE WHEN " + cn + "='0000-00-00' OR trim(" + cn +
                            ",' -') = '' THEN NULL ELSE " + cn + "::DATE END";
                    break;
                default:
                    proj += cn + "::" + coltypes[i].ToString();
                    break;
            }
            proj += " AS " + cn;   // name the projected column so a CTAS clone keeps it
        }
        std::string collist;
        for (size_t i = 0; i < cols.size(); i++) {
            if (is_op(cols[i])) continue;
            if (!collist.empty()) collist += ",";
            collist += sqlname::QuoteIdent(LowerName(cols[i]));
        }

        // Apply mode. Upsert/Merge with keys apply as one native, atomic
        // `MERGE INTO`. (DuckDB 1.5.4 fixes the bug that previously forced a
        // DELETE-then-INSERT workaround: #22825 made the INSERT…SELECT ON
        // CONFLICT column match case-insensitive -- our appended package carries
        // SAP's UPPERCASE names, so a conflict-resolving write used to mis-map
        // the arbiter and NULL the key -- and #23014 hardened MERGE INTO WHEN NOT
        // MATCHED binding.) The source projection casts the VARCHAR/BLOB cells to
        // the target types, so the ON keys are type-compatible and a bad cast
        // aborts the single statement, leaving the target unchanged.
        // (See test/test_duckdb_bridge.cpp merge cases.)
        std::string sql;
        if (upsert) {
            auto is_key = [&](const std::string &cn) {
                for (auto &k : key_cols) if (LowerName(k) == cn) return true;
                return false;
            };
            // ON predicate over the keys; SET list + INSERT value list over the non-key
            // (and non-op) columns. Keys are never updated.
            std::string on, setlist, svals;
            for (size_t i = 0; i < key_cols.size(); i++) {
                if (i) on += " AND ";
                const std::string k = sqlname::QuoteIdent(LowerName(key_cols[i]));
                on += "t." + k + " = s." + k;
            }
            for (size_t i = 0; i < cols.size(); i++) {
                if (is_op(cols[i])) continue;
                const std::string name = LowerName(cols[i]);
                const std::string cn = sqlname::QuoteIdent(name);
                if (!svals.empty()) svals += ",";
                svals += "s." + cn;
                if (is_key(name)) continue;
                if (!setlist.empty()) setlist += ",";
                setlist += cn + "=s." + cn;
            }
            // Source: the cast projection, plus the op control column for delta MERGE.
            std::string src = "SELECT " + proj;
            const std::string op = sqlname::QuoteIdent(opl);
            if (merge) src += ", " + op;
            src += " FROM " + src_rel;

            sql = "MERGE INTO " + target + " AS t USING (" + src + ") AS s ON " + on;
            if (merge) {
                // op_col (I/U/D) drives the action: delete D rows, upsert I/U rows.
                sql += " WHEN MATCHED AND lower(s." + op + ") = 'd' THEN DELETE";
                if (!setlist.empty())
                    sql += " WHEN MATCHED AND lower(s." + op + ") IN ('i','u') THEN UPDATE SET " + setlist;
                sql += " WHEN NOT MATCHED AND lower(s." + op + ") IN ('i','u') THEN INSERT (" +
                       collist + ") VALUES (" + svals + ")";
            } else {
                if (!setlist.empty()) sql += " WHEN MATCHED THEN UPDATE SET " + setlist;
                sql += " WHEN NOT MATCHED THEN INSERT (" + collist + ") VALUES (" + svals + ")";
            }
        } else {
            std::string sel = "SELECT " + proj + " FROM " + src_rel;
            if (merge) sel += " WHERE lower(" + sqlname::QuoteIdent(opl) + ") IN ('i','u')";   // exclude deletes
            sql = "INSERT INTO " + target + " (" + collist + ") " + sel;
        }

        app = std::make_unique<duckdb::QueryAppender>(con, sql, vtypes, vnames, duckdb::Identifier(src_rel));
        chunk.Initialize(duckdb::Allocator::DefaultAllocator(), vtypes);
        chunk.Reset();
    };

    // One row into the pending DataChunk; flush a full one. Cells are the
    // decoder's views into `bxml`, so AddStringOrBlob's copy is the only one.
    // (No NULLs: a decoded BXML cell is always present -- empty element = "".)
    auto on_row = [&](const std::vector<std::string_view> &vals) {
        for (size_t c = 0; c < ncols; c++) {
            duckdb::Vector &v = chunk.data[c];
            auto out = duckdb::FlatVector::GetDataMutable<duckdb::string_t>(v);
            std::string_view cell = c < vals.size() ? vals[c] : std::string_view();
            // AddStringOrBlob: no UTF-8 validation -- fits both VARCHAR text and
            // raw BLOB bytes.
            out[in_chunk] = duckdb::StringVector::AddStringOrBlob(v, cell.data(), cell.size());
        }
        ++in_chunk;
        ++nrows;
        if (in_chunk == STANDARD_VECTOR_SIZE) {
            chunk.SetCardinality(in_chunk);
            app->AppendDataChunk(chunk);
            chunk.Reset();
            in_chunk = 0;
        }
    };

    if (!payload->empty()) sxml::DecodeStreaming(*payload, on_columns, on_row);

    if (nrows == 0) {
        if (!parquet_out.empty())
            Exec(con, "COPY " + target + " TO " + SqlQuote(parquet_out) + " (FORMAT PARQUET)");
        return 0;
    }
    if (in_chunk) {
        chunk.SetCardinality(in_chunk);
        app->AppendDataChunk(chunk);
    }
    // A QueryAppender runs its statement once per flush, and BaseAppender flushes
    // on its own every DEFAULT_FLUSH_COUNT (204800) rows. Our packages are well
    // under that -- one flush, one statement -- but an oversized one must not be
    // able to half-apply, so the whole append is one explicit transaction.
    con.BeginTransaction();
    try {
        app->Close();
    } catch (...) {
        con.Rollback();
        throw;
    }
    con.Commit();

    if (!parquet_out.empty())
        Exec(con, "COPY " + target + " TO " + SqlQuote(parquet_out) + " (FORMAT PARQUET)");
    return static_cast<long long>(nrows);
}

SnapshotResult DuckDbBridge::SnapshotMerge(const std::string &target,
                                           const std::string &staging,
                                           const std::vector<std::string> &keys) {
    duckdb::Connection con(*db_);

    // From the first look at the stage to the last write everything sees one
    // state. The stage has a fixed name: a run whose lease ran out can still be
    // here while the next one creates it again, empty at first. Counted outside
    // the transaction, the rows below could be there and the merge find none.
    Exec(con, "BEGIN");
    struct Undo {
        duckdb::Connection &con;
        bool committed = false;
        ~Undo() { if (!committed) con.Query("ROLLBACK"); }
    } undo{con};

    // Column names (lowercased) and types of a table.
    auto describe = [&](const std::string &table) {
        auto d = con.Query("SELECT * FROM " + table + " LIMIT 0");
        if (d->HasError())
            throw std::runtime_error("DuckDB describe failed: " + d->GetError());
        std::vector<std::pair<std::string, std::string>> out;
        for (duckdb::idx_t c = 0; c < d->ColumnCount(); c++)
            out.emplace_back(LowerName(d->ColumnName(c).GetIdentifierName()), d->GetTypes()[c].ToString());
        return out;
    };
    auto target_cols = describe(target);
    const auto stage_cols = describe(staging);
    auto has = [](const std::vector<std::pair<std::string, std::string>> &cols,
                  const std::string &name) {
        for (const auto &c : cols)
            if (c.first == name) return true;
        return false;
    };

    // What the registration asks for: a change log, and possibly a column
    // subset. An unregistered target has neither.
    bool want_log = false, subset = false, allow_empty = false;
    {
        auto reg = con.Query("SELECT coalesce(log_enabled,false), coalesce(columns,''), "
                             "coalesce(allow_empty_reload,false) "
                             "FROM _erpl_rev_delta_state WHERE lower(target)=lower(" + SqlLit(target) + ")");
        if (reg->HasError())
            throw std::runtime_error("DuckDB snapshot registration read failed: " +
                                     reg->GetError());
        if (reg->RowCount() > 0) {
            want_log = reg->Collection().GetRows().GetValue(0, 0).GetValue<bool>();
            subset = !reg->Collection().GetRows().GetValue(1, 0).ToString().empty();
            allow_empty = reg->Collection().GetRows().GetValue(2, 0).GetValue<bool>();
        }
    }

    // A column the snapshot no longer carries cannot be merged without deciding
    // what happens to the values already replicated. Refuse before anything
    // changes, and say which one.
    std::string missing;
    for (const auto &c : target_cols)
        if (!has(stage_cols, c.first)) missing += (missing.empty() ? "" : ", ") + c.first;
    if (!missing.empty())
        throw std::runtime_error(
            "snapshot: target " + target + " has column(s) the source no longer delivers: " +
            missing + ". The target was not changed; drop the column(s), or drop the target "
            "and let the next run load it again.");

    // The source grew: widen the target by the same columns, inside the merge
    // transaction, so their values arrive in this run. A registered column
    // subset is a decision to not replicate the rest.
    SnapshotResult res;
    std::vector<std::string> widen;
    if (!subset)
        for (const auto &c : stage_cols)
            if (!has(target_cols, c.first)) {
                res.added_columns.push_back(c.first);
                widen.push_back("ALTER TABLE " + target + " ADD COLUMN " +
                                sqlname::QuoteIdent(c.first) + " " + c.second);
                target_cols.push_back(c);
            }

    std::vector<std::string> cols;
    for (const auto &c : target_cols) cols.push_back(c.first);
    auto is_key = [&](const std::string &name) {
        for (const auto &k : keys)
            if (LowerName(k) == name) return true;
        return false;
    };

    // Join predicate "a.k1 = b.k1 AND a.k2 = b.k2 …" for the anti-joins.
    auto key_join = [&](const std::string &a, const std::string &b) {
        std::string j;
        for (size_t i = 0; i < keys.size(); i++) {
            if (i) j += " AND ";
            const std::string k = sqlname::QuoteIdent(LowerName(keys[i]));
            j += a + "." + k + " = " + b + "." + k;
        }
        return j;
    };

    // Exact ins/upd/del counts, computed from the pre-merge sets (cheap key-only
    // anti-joins). ins = snapshot keys new to target; upd = keys in both;
    // del = target keys absent from the snapshot.
    {
        const std::string ej = key_join("t", "s");
        std::string q =
            "SELECT "
            "(SELECT count(*) FROM " + staging + " s WHERE NOT EXISTS "
              "(SELECT 1 FROM " + target + " t WHERE " + ej + ")) AS ins,"
            "(SELECT count(*) FROM " + staging + " s WHERE EXISTS "
              "(SELECT 1 FROM " + target + " t WHERE " + ej + ")) AS upd,"
            "(SELECT count(*) FROM " + target + " t WHERE NOT EXISTS "
              "(SELECT 1 FROM " + staging + " s WHERE " + ej + ")) AS del";
        auto cr = con.Query(q);
        if (cr->HasError())
            throw std::runtime_error("DuckDB snapshot count failed: " + cr->GetError());
        res.ins = cr->Collection().GetRows().GetValue(0, 0).GetValue<int64_t>();
        res.upd = cr->Collection().GetRows().GetValue(1, 0).GetValue<int64_t>();
        res.del = cr->Collection().GetRows().GetValue(2, 0).GetValue<int64_t>();
    }

    // No rows, or far fewer than the target has: the same rule as for a full
    // reload (cycle.cpp). A wrong filter or a missing right reads like a source
    // that lost its rows, and a delete cannot be taken back. Numbers of rows,
    // not keys: a table that is worked off and filled again loses nothing.
    const long long held = res.upd + res.del, read = res.ins + res.upd;
    if (!allow_empty && reload::Refused(held, read, false))
        throw std::runtime_error(
            "snapshot: " + reload::Message(target, held, read,
                                           "register the target with --allow-empty-reload and "
                                           "run it again."));

    // Reconcile the full snapshot onto the target with one native MERGE INTO:
    // update matched keys, insert new keys, delete target keys absent from the
    // snapshot — then drop the staging table, atomically. (HLD §4.3.)
    std::string setlist, collist, svals, tvals, changed;
    for (const auto &[name, type] : target_cols) {
        const std::string cn = sqlname::QuoteIdent(name);
        if (!collist.empty()) { collist += ","; svals += ","; tvals += ","; }
        collist += cn;
        svals += "s." + cn;
        tvals += "t." + cn;
        if (is_key(name)) continue;
        if (!setlist.empty()) { setlist += ","; changed += " OR "; }
        setlist += cn + "=s." + cn;
        // Compared as the target will store it.
        changed += "t." + cn + " IS DISTINCT FROM CAST(s." + cn + " AS " + type + ")";
    }
    std::string m = "MERGE INTO " + target + " AS t USING " + staging + " AS s ON " +
                    key_join("t", "s");
    if (!setlist.empty()) m += " WHEN MATCHED THEN UPDATE SET " + setlist;   // no-op if all-key
    m += " WHEN NOT MATCHED THEN INSERT (" + collist + ") VALUES (" + svals + ")";
    m += " WHEN NOT MATCHED BY SOURCE THEN DELETE";

    for (const auto &w : widen) Exec(con, w);

    // The change log, in the shape and with the meaning the watermark tier
    // gives it, and in the same transaction as the merge. Written BEFORE the
    // merge, which destroys what the three statements compare against. Only
    // real changes: a snapshot re-reads every row on every run.
    if (want_log) {
        cycle::EnsureChangeLog(con, target, cols);
        const std::string log = cycle::ChangeLogName(target);
        auto rq = con.Query("SELECT nextval('_erpl_rev_run_seq')");
        if (rq->HasError())
            throw std::runtime_error("snapshot: cannot allocate a run id: " + rq->GetError());
        const std::string run_id = std::to_string(rq->Collection().GetRows().GetValue(0, 0).GetValue<int64_t>());
        // _commit_ts stays NULL: a snapshot has no source clock.
        auto append = [&](const std::string &vals, const char *op, const std::string &from) {
            Exec(con, "INSERT INTO " + log + " (" + collist +
                      ", _seq, _op, _run_id, _commit_ts, _applied_at) SELECT " + vals +
                      ", nextval('" + log + "_seq'), '" + op + "', " + run_id +
                      ", NULL, now() " + from);
        };
        append(tvals, "D", "FROM " + target + " t WHERE NOT EXISTS (SELECT 1 FROM " +
                           staging + " s WHERE " + key_join("t", "s") + ")");
        if (!changed.empty())
            append(svals, "U", "FROM " + staging + " s JOIN " + target + " t ON " +
                               key_join("t", "s") + " WHERE " + changed);
        append(svals, "I", "FROM " + staging + " s WHERE NOT EXISTS (SELECT 1 FROM " +
                           target + " t WHERE " + key_join("t", "s") + ")");
    }

    Exec(con, m);
    Exec(con, "DROP TABLE " + staging);
    Exec(con, "COMMIT");
    undo.committed = true;
    return res;
}

// --- Trigger-CDC state machine ---------------------------------------------

CdcState DuckDbBridge::CdcGet(const std::string &target) {
    duckdb::Connection con(*db_);
    auto r = con.Query(
        "SELECT target, source, keys, platform, mode, log_table, status, position "
        "FROM _erpl_rev_cdc WHERE target = " + SqlLit(target));
    if (r->HasError())
        throw std::runtime_error("DuckDB cdc get failed: " + r->GetError());
    CdcState s;
    if (r->RowCount() == 0) return s;
    s.exists = true;
    s.target = r->Collection().GetRows().GetValue(0, 0).ToString();
    s.source = r->Collection().GetRows().GetValue(1, 0).ToString();
    s.keys = r->Collection().GetRows().GetValue(2, 0).ToString();
    s.platform = r->Collection().GetRows().GetValue(3, 0).ToString();
    s.mode = r->Collection().GetRows().GetValue(4, 0).ToString();
    auto lt = r->Collection().GetRows().GetValue(5, 0);
    s.log_table = lt.IsNull() ? std::string() : lt.ToString();
    s.status = r->Collection().GetRows().GetValue(6, 0).ToString();
    s.position = r->Collection().GetRows().GetValue(7, 0).GetValue<int64_t>();
    return s;
}

void DuckDbBridge::CdcRegister(const std::string &target, const std::string &source,
                               const std::string &keys, const std::string &platform,
                               const std::string &mode, const std::string &log_table) {
    duckdb::Connection con(*db_);
    // (Re)create the config in PROVISIONED with position reset — idempotent, and
    // the legal way back from DISABLED.
    Exec(con,
        "INSERT INTO _erpl_rev_cdc "
        "(target, source, keys, platform, mode, log_table, status, position, provisioned_ts) "
        "VALUES (" + SqlLit(target) + "," + SqlLit(source) + "," + SqlLit(keys) + "," +
        SqlLit(platform.empty() ? "HANA" : platform) + "," +
        SqlLit(mode.empty() ? "DELETE_ONLY" : mode) + "," + SqlLit(log_table) +
        ",'PROVISIONED',0,now()) "
        "ON CONFLICT (target) DO UPDATE SET source=excluded.source, keys=excluded.keys, "
        "platform=excluded.platform, mode=excluded.mode, log_table=excluded.log_table, "
        "status='PROVISIONED', position=0, provisioned_ts=now(), error=NULL");
}

void DuckDbBridge::CdcSetStatus(const std::string &target, const std::string &status) {
    CdcState s = CdcGet(target);
    if (!s.exists) throw std::runtime_error("CDC: no registration for " + target);
    if (s.status == status && status != "ACTIVE") return;   // no-op (ACTIVE re-stamps)
    if (!AllowedCdcTransition(s.status, status))
        throw std::runtime_error("CDC: illegal transition " + s.status + " -> " + status +
                                 " for " + target);
    duckdb::Connection con(*db_);
    std::string stamp;
    if (status == "SEEDED") stamp = ", seeded_ts=now()";
    else if (status == "ACTIVE") stamp = ", last_run_ts=now()";
    Exec(con, "UPDATE _erpl_rev_cdc SET status=" + SqlLit(status) + stamp +
              " WHERE target=" + SqlLit(target));
}

void DuckDbBridge::CdcAdvancePosition(const std::string &target, long long position) {
    CdcState s = CdcGet(target);
    if (!s.exists) throw std::runtime_error("CDC: no registration for " + target);
    if (position < s.position)
        throw std::runtime_error("CDC: position regression for " + target + " (" +
                                 std::to_string(position) + " < " + std::to_string(s.position) + ")");
    duckdb::Connection con(*db_);
    Exec(con, "UPDATE _erpl_rev_cdc SET position=" + std::to_string(position) +
              " WHERE target=" + SqlLit(target));
}

duckdb::Connection DuckDbBridge::Connect() { return duckdb::Connection(*db_); }

namespace {
// A failed trigger cycle, written where the OPERATOR will see it.
//
// The registry write above records the reason and stops the planner
// rescheduling the target -- both correct, and both invisible. Every operator
// surface (`top`, `sync ls`, the Prometheus gauges, the ABAP ALV report) is
// built from erpl_rev_targets, which is built from _erpl_rev_delta_state, and
// this path never touched it: a target whose cycles were failing reported
// IDLE, never run, 0 rows, no error, to all four of them at once. The registry
// knew and nobody who needed to know was told.
//
// fail_count moves too, so the failure is counted the way the watermark tier
// counts one and the two tiers can be read the same way. It is not what stops
// the retry loop here -- the planner's ACTIVE/SEEDED gate already does that --
// which is worth stating so nobody removes that gate believing this covers it.
//
// Unfenced, like the success path beside it: the trigger tier does not claim a
// target through active_run_id.
void CdcFailDeltaState(duckdb::Connection &con, const std::string &target,
                       const std::string &error) {
    con.Query("UPDATE _erpl_rev_delta_state SET status='ERROR', last_error=" +
              SqlLit(error) + ", fail_count=coalesce(fail_count,0)+1"
              " WHERE target=" + SqlLit(target));
}
}  // namespace

// Record any failed apply, wherever it was thrown, then rethrow.
//
// The inner function refuses a batch in several places BEFORE it opens a
// transaction -- images that do not carry a target column, a staging table that
// cannot be described, a missing registration. Those early refusals used to be
// recorded nowhere at all: not in _erpl_rev_cdc, which therefore stayed
// ACTIVE/SEEDED and kept the tick planner scheduling the target, and not in
// _erpl_rev_delta_state, which is what every operator surface is built from.
//
// A target in that state re-staged, re-refused and re-logged nothing on every
// single cycle, for as long as it existed, while `top`, `sync ls`, the
// Prometheus gauges and the ABAP ALV report all showed it idle and healthy.
//
// One place records, so no failure path can be added later that forgets to.
CdcApplyResult DuckDbBridge::CdcApply(const std::string &target, const std::string &staging,
                                      const std::vector<std::string> &keys,
                                      const std::string &images) {
    try {
        return CdcApplyInner(target, staging, keys, images);
    } catch (const std::exception &e) {
        const std::string why = std::string(e.what()).substr(0, 500);
        duckdb::Connection con(*db_);
        // The registry: also what stops the planner rescheduling a target whose
        // batch cannot be applied, so an early refusal now stops the loop the
        // way an in-transaction failure always did.
        con.Query("UPDATE _erpl_rev_cdc SET status='ERROR', error=" + SqlLit(why) +
                  ", last_run_ts=now() WHERE target=" + SqlLit(target));
        CdcFailDeltaState(con, target, why);
        throw;
    }
}

CdcApplyResult DuckDbBridge::CdcApplyInner(const std::string &target,
                                           const std::string &staging,
                                           const std::vector<std::string> &keys,
                                           const std::string &images) {
    CdcState st = CdcGet(target);
    if (!st.exists) throw std::runtime_error("CDC: no registration for " + target);
    CdcApplyResult res;
    res.prune_bound = st.position;   // nothing applied yet -> don't prune past here

    duckdb::Connection con(*db_);

    // Max consumed sequence in this batch (the new position / prune bound). An empty
    // staging table is a no-op: drop it and return with the position unchanged.
    auto mq = con.Query("SELECT max(\"_seq\") FROM " + staging);
    if (mq->HasError())
        throw std::runtime_error("CDC: staging read failed: " + mq->GetError());
    if (mq->RowCount() == 0 || mq->Collection().GetRows().GetValue(0, 0).IsNull()) {
        Exec(con, "DROP TABLE IF EXISTS " + staging);
        // Nothing to do is a run as well. The planner takes the target that waited
        // longest; without this a quiet one stays that for ever, and two of them
        // hold both slots on every tick. BLOCKED stays: only a person ends that. A
        // WATERMARK target with triggers for its deletes has runs of its own.
        Exec(con, "UPDATE _erpl_rev_cdc SET last_run_ts=now() WHERE target=" + SqlLit(target));
        Exec(con, "UPDATE _erpl_rev_delta_state SET last_run_ts=now(), rows_applied=0, "
                  "status='IDLE', fail_count=0, last_error=NULL WHERE target=" +
                  SqlLit(target) + " AND method='CDC' AND coalesce(status,'') <> 'BLOCKED'");
        return res;   // applied=false
    }
    const long long max_seq = mq->Collection().GetRows().GetValue(0, 0).GetValue<int64_t>();

    // Target + staging column metadata up front: the key match AND the upsert both
    // cast the log's SAP-raw NVARCHAR text to the target column TYPES.
    auto tcols = con.Query("SELECT * FROM " + target + " LIMIT 0");
    if (tcols->HasError()) throw std::runtime_error("CDC: target describe failed: " + tcols->GetError());
    auto scols = con.Query("SELECT * FROM " + staging + " LIMIT 0");
    if (scols->HasError()) throw std::runtime_error("CDC: staging describe failed: " + scols->GetError());
    // The probe already knows every staging column's TYPE; it used to keep only
    // the names. That discarded fact is exactly what tells the coercion below
    // whether a value still needs parsing.
    std::map<std::string, std::string> stype;
    for (duckdb::idx_t c = 0; c < scols->ColumnCount(); c++)
        stype[LowerName(scols->ColumnName(c).GetIdentifierName())] = scols->GetTypes()[c].ToString();
    auto in_staging = [&](const std::string &n) { return stype.count(n) > 0; };
    auto type_of = [&](const std::string &n) -> std::string {
        for (duckdb::idx_t c = 0; c < tcols->ColumnCount(); c++)
            if (LowerName(tcols->ColumnName(c).GetIdentifierName()) == n) return tcols->GetTypes()[c].ToString();
        return "VARCHAR";
    };

    // Cast a log text value to a target column type. SAP dates/times are YYYYMMDD /
    // HHMMSS (not ISO), so parse them with strptime; everything else casts directly
    // (a NUMC key '0017' -> INTEGER 17, a CHAR key as-is, a decimal string -> DECIMAL).
    auto upper = [](std::string t) {
        for (char &ch : t) if (ch >= 'a' && ch <= 'z') ch = char(ch - 'a' + 'A');
        return t;
    };
    auto cast_to = [&upper](const std::string &expr, const std::string &type) -> std::string {
        const std::string T = upper(type);
        if (T == "DATE") return "try_strptime(" + expr + ", '%Y%m%d')::DATE";
        if (T == "TIME") return "try_strptime(" + expr + ", '%H%M%S')::TIME";
        if (T.rfind("TIMESTAMP", 0) == 0)
            return "try_strptime(" + expr + ", '%Y%m%d%H%M%S')::" + type;
        // A RAW/LRAW column is a BLOB on the target (typemap: RAW -> BLOB), and
        // it reaches this side as HEX TEXT -- the log column is binary, but
        // everything between the log and here is text, so the read wraps it in
        // BINTOHEX (cdc_dialect.cpp). CAST('A1B2C3' AS BLOB) would reinterpret
        // the characters: six ASCII bytes spelling the word, not the three bytes
        // it names. unhex() reads it as what it is.
        //
        // The empty string is how a NULL arrives: the whole path is text, a
        // decoded BXML cell is always present, and BINTOHEX(NULL) renders as "".
        // Without this it would land as a zero-length BLOB, which is a different
        // value from absent -- the same distinction the DATE branch keeps by
        // letting try_strptime('') return NULL.
        //
        // unhex throws on a non-hex digit rather than returning NULL, so a log
        // cell that is neither empty nor hex fails the apply instead of writing
        // a plausible wrong value. That is the trade we want: the wrapper
        // records the reason on the target (cdc_error), and a corrupt payload
        // that applies quietly is the failure this whole case exists to stop.
        if (T == "BLOB")
            return "CASE WHEN " + expr + " = '' THEN NULL ELSE unhex(" + expr + ") END";
        return "CAST(" + expr + " AS " + type + ")";
    };

    // Coerce a value from the type it HAS to the type the target wants.
    //
    // cast_to above is a target-type function: it picks try_strptime from the
    // destination type alone, on the assumption that every source value is
    // SAP-raw text. That holds for the shadow log, whose columns are HANA
    // NVARCHAR. It does not hold for the KEYS_IUD images table, which the
    // ordinary replicate path already typed -- a DATS column arrives as a real
    // DATE -- and parsing a DATE as text is not merely wasteful, it does not
    // bind: try_strptime(DATE, VARCHAR) has no overload, so the whole apply
    // fails. Which is why KEYS_IUD has never completed a cycle.
    //
    // So the decision needs the SOURCE type too, and the probes above already
    // have it.
    auto coerce = [&upper, &cast_to](const std::string &expr, const std::string &from,
                                     const std::string &to) -> std::string {
        if (from.empty()) return cast_to(expr, to);      // unknown: assume text
        if (upper(from) == upper(to)) return expr;       // already right
        if (upper(from) != "VARCHAR") return "CAST(" + expr + " AS " + to + ")";
        return cast_to(expr, to);                        // text: parse it
    };

    // Lower-cased key list: the lookup key into the type maps. Quoted in SQL.
    std::vector<std::string> kl;
    for (auto &k : keys) kl.push_back(LowerName(k));
    const std::string keycsv = sqlname::QuoteList(kl);

    // Coalesce: the latest staging row per key (highest "_seq" wins). Out-of-order
    // or duplicate sequences resolve deterministically by the window order.
    const std::string coalesced =
        "(SELECT * FROM " + staging +
        " QUALIFY row_number() OVER (PARTITION BY " + keycsv + " ORDER BY \"_seq\" DESC)=1)";

    // Key match: target value = the log text cast to the target's key type. `a` is the
    // target side, `b` the (coalesced) staging side.
    // Images column metadata. Declared here because key_join below needs it;
    // filled once the keys-mode branch has probed the images relation.
    std::set<std::string> iset;
    std::map<std::string, std::string> itype;
    auto in_images = [&](const std::string &n) { return iset.count(n) > 0; };

    // The type a column HAS on the relation aliased `b`. In keys mode `b` is
    // upsert_src -- the typed images -- wherever it is built from them; on
    // every net_del / net_iu / vanished relation it is the log's text. Passing
    // this to coerce is what keeps one decision in one place instead of two
    // near-identical projections and three near-identical joins.
    auto src_type = [&](const std::string &n, bool from_images) -> std::string {
        const auto &m = from_images ? itype : stype;
        auto it = m.find(n);
        return it == m.end() ? std::string() : it->second;
    };

    // `from_images` says which relation `b` is bound to. It is false for the
    // log-derived relations (net_del, net_iu, vanished) and true wherever `b`
    // is upsert_src in keys mode. Getting it wrong is silent on an all-VARCHAR
    // key and fails to bind the moment a key has a DATS part.
    auto key_join = [&](const std::string &a, const std::string &b, bool from_images = false) {
        std::string j;
        for (size_t i = 0; i < kl.size(); i++) {
            if (i) j += " AND ";
            const std::string k = sqlname::QuoteIdent(kl[i]);
            j += a + "." + k + " = " +
                 coerce(b + "." + k, src_type(kl[i], from_images), type_of(kl[i]));
        }
        return j;
    };

    // Net-op subsets of the coalesced batch.
    const std::string net_del = "(SELECT * FROM " + coalesced + " c WHERE lower(c.\"_op\")='d')";
    const std::string net_iu  = "(SELECT * FROM " + coalesced + " c WHERE lower(c.\"_op\") IN ('i','u'))";

    // KEYS_IUD: the shadow log carries keys only and the row values come from a
    // second staging table the cycle filled by re-reading the source. The log is
    // still the only authority on WHICH keys changed and what the net op was --
    // the images are only a source of values.
    const bool keys_mode = !images.empty();
    if (keys_mode) {
        auto icols = con.Query("SELECT * FROM " + images + " LIMIT 0");
        if (icols->HasError())
            throw std::runtime_error("CDC: images describe failed: " + icols->GetError());
        for (duckdb::idx_t c = 0; c < icols->ColumnCount(); c++) {
            iset.insert(LowerName(icols->ColumnName(c).GetIdentifierName()));
            itype[LowerName(icols->ColumnName(c).GetIdentifierName())] = icols->GetTypes()[c].ToString();
        }
    }

    // Data columns to upsert = target columns also present in the value source
    // (so delete-only staging, which carries only keys, yields a keys-only
    // upsert == DO NOTHING).
    std::vector<std::string> dcols, dtypes;
    for (duckdb::idx_t c = 0; c < tcols->ColumnCount(); c++) {
        std::string n = LowerName(tcols->ColumnName(c).GetIdentifierName());
        // __erpl_* is this engine's own namespace: the keys-mode projection
        // carries the trigger's op and timestamp through as __erpl_op/__erpl_ts,
        // and a source column of that name would make the projection ambiguous
        // or feed the log the wrong value. Refuse rather than mis-replicate.
        if (n.rfind("__erpl_", 0) == 0)
            throw std::runtime_error(
                "CDC: " + target + " has a column named '" + n +
                "'; __erpl_ is reserved for replication control columns");
        const bool present = keys_mode ? in_images(n) : in_staging(n);
        if (present) { dcols.push_back(n); dtypes.push_back(tcols->GetTypes()[c].ToString()); }
    }

    // A target column the images do not carry would be WIPED, not left stale:
    // the keys-mode apply is delete-then-insert, so every changed key gets
    // NULL/default in that column and nothing says so. Refuse instead.
    //
    // The images select every source column, so after the drift watchdog is
    // pointed at the real target this should never fire -- which is exactly why
    // refusing is safe. It fires only when the target holds something the
    // source does not (a transform column, a hand-widened target), and silently
    // emptying that column is not a reasonable reading of the operator's
    // intent. DELETE_ONLY is excluded: its staging carries keys only by design,
    // so a keys-only upsert there is a deliberate no-op.
    if (keys_mode) {
        std::vector<std::string> missing;
        for (duckdb::idx_t c = 0; c < tcols->ColumnCount(); c++) {
            const std::string n = LowerName(tcols->ColumnName(c).GetIdentifierName());
            if (!n.empty() && n[0] == '_') continue;   // engine-owned
            if (std::find(dcols.begin(), dcols.end(), n) == dcols.end()) missing.push_back(n);
        }
        if (!missing.empty()) {
            std::string names;
            for (size_t i = 0; i < missing.size(); i++) { if (i) names += ", "; names += missing[i]; }
            throw std::runtime_error(
                "CDC: the re-read images for " + target + " are missing target column(s) " +
                names + "; a keys-mode apply is delete-then-insert, so applying this batch "
                "would empty them for every changed key. Check the source still has them, "
                "or re-seed the target.");
        }
    }

    // The rows to write, in KEYS mode: the images INNER JOINed to the net-I/U key
    // set. The join is what stops a key whose net op turned out to be a delete
    // from being resurrected because the re-read happened to catch it alive.
    std::string upsert_src = net_iu;
    if (keys_mode) {
        std::string on;
        for (size_t i = 0; i < kl.size(); i++) {
            if (i) on += " AND ";
            const std::string k = sqlname::QuoteIdent(kl[i]);
            on += "img." + k + " = " + cast_to("n." + k, type_of(kl[i]));
        }
        // The op and the trigger timestamp come from the LOG, not the images --
        // the images are only a source of values. Carried through so the change
        // log can be written from one relation; ins_sql names its columns
        // explicitly, so the extra ones cost it nothing.
        upsert_src = "(SELECT img.*, n.\"_op\" AS __erpl_op" +
                     (in_staging("_ts") ? std::string(", n.\"_ts\" AS __erpl_ts") : std::string()) +
                     " FROM " + images + " img JOIN " + net_iu + " n ON " + on + ")";
    }

    // ...and the mirror race: a key the log says was inserted or updated, which
    // the re-read could not find because it was deleted in between. Leaving the
    // old row in place would strand a stale row forever -- nothing will change
    // that key again, so no later cycle would revisit it. It is a delete.
    std::string vanished;
    if (keys_mode) {
        std::string on;
        for (size_t i = 0; i < kl.size(); i++) {
            if (i) on += " AND ";
            const std::string k = sqlname::QuoteIdent(kl[i]);
            on += "img." + k + " = " + cast_to("c." + k, type_of(kl[i]));
        }
        vanished = "(SELECT c.* FROM " + net_iu + " c WHERE NOT EXISTS ("
                   "SELECT 1 FROM " + images + " img WHERE " + on + "))";
    }

    // Counts (pre-apply, key-only anti-joins): del = net-deletes present in target;
    // ins = net-I/U keys new to target; upd = net-I/U keys already present.
    {
        const std::string dj = key_join("t", "c");
        auto cr = con.Query(
            "SELECT "
            "(SELECT count(*) FROM " + net_del + " c WHERE EXISTS (SELECT 1 FROM " + target +
              " t WHERE " + dj + ")) AS del,"
            "(SELECT count(*) FROM " + net_iu + " c WHERE NOT EXISTS (SELECT 1 FROM " + target +
              " t WHERE " + dj + ")) AS ins,"
            "(SELECT count(*) FROM " + net_iu + " c WHERE EXISTS (SELECT 1 FROM " + target +
              " t WHERE " + dj + ")) AS upd");
        if (cr->HasError()) throw std::runtime_error("CDC: count failed: " + cr->GetError());
        res.del = cr->Collection().GetRows().GetValue(0, 0).GetValue<int64_t>();
        res.ins = cr->Collection().GetRows().GetValue(1, 0).GetValue<int64_t>();
        res.upd = cr->Collection().GetRows().GetValue(2, 0).GetValue<int64_t>();

        if (keys_mode) {
            // Re-count against the images: a net-I/U key the re-read could not
            // find is applied as a delete, so it must be reported as one rather
            // than as an insert or update that silently did nothing.
            const std::string dj = key_join("t", "c");
            auto kr = con.Query(
                "SELECT "
                "(SELECT count(*) FROM " + vanished + " c WHERE EXISTS (SELECT 1 FROM " + target +
                  " t WHERE " + dj + ")) AS gone,"
                // `c` is upsert_src here -- the IMAGES -- while dj above is
                // bound to `vanished`, which is log text. One query, two
                // relations, two source types: the same dj served both and was
                // wrong for one of them.
                "(SELECT count(*) FROM " + upsert_src + " c WHERE NOT EXISTS (SELECT 1 FROM " +
                  target + " t WHERE " + key_join("t", "c", true) + ")) AS ins,"
                "(SELECT count(*) FROM " + upsert_src + " c WHERE EXISTS (SELECT 1 FROM " +
                  target + " t WHERE " + key_join("t", "c", true) + ")) AS upd");
            if (kr->HasError())
                throw std::runtime_error("CDC: keys-mode count failed: " + kr->GetError());
            res.del += kr->Collection().GetRows().GetValue(0, 0).GetValue<int64_t>();
            res.ins = kr->Collection().GetRows().GetValue(1, 0).GetValue<int64_t>();
            res.upd = kr->Collection().GetRows().GetValue(2, 0).GetValue<int64_t>();
        }
    }

    // Atomic apply: delete net-deletes, upsert net-I/U, advance position + mark ACTIVE,
    // drop staging. Any error rolls all of it back (position stays where it was).
    const std::string del_sql =
        "DELETE FROM " + target + " t WHERE EXISTS (SELECT 1 FROM " + net_del +
        " c WHERE " + key_join("t", "c") + ")";

    // Upsert the net inserts/updates as DELETE-then-INSERT (not ON CONFLICT): DuckDB's
    // ON CONFLICT NULLs the leading column of a composite key when the source is a
    // SELECT, so the whole engine uses delete-then-insert (same as the delta MERGE).
    std::string del_iu_sql, ins_sql;
    if (!dcols.empty()) {
        std::string collist, sellist;
        for (size_t i = 0; i < dcols.size(); i++) {
            if (i) { collist += ","; sellist += ","; }
            const std::string cn = sqlname::QuoteIdent(dcols[i]);
            collist += cn;
            // The log delivers every value as SAP-raw text; cast it to the target
            // column type for the insert (keys included, harmless for delete-only).
            sellist += coerce("c." + cn, src_type(dcols[i], keys_mode), dtypes[i]) +
                       " AS " + cn;
        }
        del_iu_sql = "DELETE FROM " + target + " t WHERE EXISTS (SELECT 1 FROM " + net_iu +
                     " c WHERE " + key_join("t", "c") + ")";
        ins_sql = "INSERT INTO " + target + " (" + collist + ") SELECT " + sellist +
                  " FROM " + upsert_src + " c";
    }

    // The change log, if this target has one. Written inside the SAME transaction
    // as the apply -- a log that records changes the target never received is
    // worse than no log. _commit_ts comes from the trigger's own timestamp, so
    // the trigger tier's latency is measurable exactly like the watermark tier's.
    // A real run id, from the same sequence the watermark tier uses. The log's
    // _run_id was a hard-coded 0, so anything joining it to _erpl_rev_run_stats
    // dropped every trigger-tier row -- and the two tiers write one shared log.
    long long run_id = 0;
    {
        auto rq = con.Query("SELECT nextval('_erpl_rev_run_seq')");
        if (rq->HasError() || rq->RowCount() == 0)
            throw std::runtime_error("CDC: cannot allocate a run id: " + rq->GetError());
        run_id = rq->Collection().GetRows().GetValue(0, 0).GetValue<int64_t>();
    }

    std::string log_sql, log_del_sql;
    // Provisioned INSIDE the apply transaction, below, not here. Both tiers make
    // the same promise: a change log appears on a target's first SUCCESSFUL
    // cycle, so an apply that rolls back leaves no half-made log behind and the
    // readers' "no table yet" handling means one thing rather than two.
    bool provision_log = false;
    {
        auto le = con.Query("SELECT count(*) FROM _erpl_rev_delta_state "
                            "WHERE target=" + SqlLit(target) +
                            " AND coalesce(log_enabled,false)");
        const bool want_log = !le->HasError() && le->RowCount() > 0 &&
                              le->Collection().GetRows().GetValue(0, 0).GetValue<int64_t>() > 0;
        if (want_log) {
            // The SAME name the watermark path uses. Built by hand here, these
            // diverged for any target whose name is not already a clean
            // identifier: CDC wrote one table while subscriptions and retention
            // read another, and the mismatch was invisible because the append is
            // skipped when the table is missing.
            const std::string logtab = cycle::ChangeLogName(target);
            // PROVISION it, do not probe for it. This used to skip the append
            // when the table was missing -- and nothing else in the tree creates
            // a log for a trigger target, so a log-enabled CDC target had no log
            // forever and every subscription on it published an empty stream and
            // reported success. One provisioner, shared with the watermark tier.
            provision_log = true;
            {
                std::string cl, sl;
                for (size_t i = 0; i < dcols.size(); ++i) {
                    if (i) { cl += ","; sl += ","; }
                    const std::string cn = sqlname::QuoteIdent(dcols[i]);
                    cl += cn;
                    sl += coerce("c." + cn, src_type(dcols[i], keys_mode), dtypes[i]);
                }
                if (!cl.empty()) {
                    const std::string src = keys_mode ? upsert_src : net_iu;
                    // The op and timestamp columns, spelled the way they
                    // actually arrive. These read c."_OP" and c."_TS" in upper
                    // case, while the shadow batch lands in DuckDB lower-cased
                    // -- which every other statement here already assumes
                    // (net_del filters on c."_op"). The append failed on every
                    // single apply (DuckDB itself ignores case, quoted or not);
                    // the failure
                    // was then swallowed as "best-effort", so a log-enabled
                    // trigger target wrote nothing and reported success.
                    const std::string op_src = keys_mode ? "c.__erpl_op" : "c.\"_op\"";
                    // The shadow batch carries the trigger's timestamp in both
                    // modes -- in keys mode it rides through upsert_src as
                    // __erpl_ts, gated on this same predicate.
                    const bool have_ts = in_staging("_ts");
                    const std::string ts_src =
                        !have_ts ? std::string("NULL")
                                 : (keys_mode ? std::string("c.__erpl_ts")
                                              : std::string("c.\"_ts\""));
                    // upper(): the shadow log writes 'i'/'u'/'d' while every
                    // reader of the change log -- the latency statistics, the
                    // stress harness, the subscription dedup -- filters on
                    // 'I'/'U'/'D'. A target replicated by both tiers otherwise
                    // ends up with two alphabets in one table.
                    //
                    // AT TIME ZONE 'UTC': the trigger's timestamp is a wall-clock
                    // value like every other, and letting it cast into a
                    // TIMESTAMPTZ column picks up the server's session zone --
                    // the same two-hour error the watermark path was fixed for.
                    const std::string commit_ts =
                        have_ts ? "(try_strptime(CAST(" + ts_src +
                                      " AS VARCHAR), '%Y%m%d%H%M%S') AT TIME ZONE 'UTC')"
                                : "NULL";
                    // The ENGINE's verdict, not the source's claim -- the same
                    // rule the watermark tier follows, so one subscriber reads
                    // both tiers the same way. The trigger says 'I' or 'U'
                    // about what happened at the source; what matters to a sink
                    // is whether the key was already in the target. A seeded
                    // target replaying an old 'I' for a key it already holds
                    // would otherwise make a subscriber conflict on insert.
                    //
                    // op_src is still consulted for nothing here, but the
                    // presence test is exactly the one res.ins/res.upd use.
                    (void)op_src;
                    const std::string tgt_has =
                        "EXISTS (SELECT 1 FROM " + target + " t WHERE " +
                        key_join("t", "c", keys_mode) + ")";
                    log_sql = "INSERT INTO " + logtab + " (" + cl +
                              ", _seq, _op, _run_id, _commit_ts, _applied_at) SELECT " + sl +
                              ", nextval('" + logtab + "_seq'), CASE WHEN " + tgt_has +
                              " THEN 'U' ELSE 'I' END, " + std::to_string(run_id) + ", " +
                              commit_ts + ", now() FROM " + src + " c";

                    // The deletes, which this never recorded at all: the append
                    // only ever read the net-I/U side. A trigger target's whole
                    // reason to exist is that it sees physical deletes, and they
                    // were the one op its change log did not carry -- so every
                    // subscriber kept rows the source had dropped.
                    std::string kcl, ksl;
                    for (size_t i = 0; i < kl.size(); ++i) {
                        if (i) { kcl += ","; ksl += ","; }
                        const std::string k = sqlname::QuoteIdent(kl[i]);
                        kcl += k;
                        ksl += cast_to("c." + k, type_of(kl[i]));
                    }
                    const std::string dts =
                        in_staging("_ts") ? "(try_strptime(CAST(c.\"_ts\" AS VARCHAR), "
                                            "'%Y%m%d%H%M%S') AT TIME ZONE 'UTC')"
                                          : "NULL";
                    // EVERY row that leaves the target, and only those.
                    //
                    // net_del alone was wrong twice over. It missed the mirror
                    // race -- a net-I/U key the re-read could not find is
                    // deleted from the target deliberately, and its op in the
                    // shadow log is 'U', so it appeared in neither append and
                    // left the target with no subscriber ever told. And it
                    // included keys the target never held (a seed whose
                    // snapshot post-dates the delete, the trigger row queued
                    // below the seeded position), inventing a delete record for
                    // a row nobody ever received -- which is the thing the
                    // comment above this block calls worse than no log at all.
                    //
                    // The EXISTS is the same anti-join `del_sql` and `res.del`
                    // already use, so `count(*) WHERE _op='D'` now equals
                    // `res.del` by construction rather than by coincidence.
                    const std::string del_src =
                        vanished.empty()
                            ? net_del
                            : ("(SELECT * FROM " + net_del + " UNION ALL BY NAME SELECT * FROM " +
                               vanished + ")");
                    log_del_sql = "INSERT INTO " + logtab + " (" + kcl +
                                  ", _seq, _op, _run_id, _commit_ts, _applied_at) SELECT " + ksl +
                                  ", nextval('" + logtab + "_seq'), 'D', " +
                                  std::to_string(run_id) + ", " + dts +
                                  ", now() FROM " + del_src + " c WHERE EXISTS (SELECT 1 FROM " +
                                  target + " t WHERE " + key_join("t", "c") + ")";
                }
            }
        }
    }

    Exec(con, "BEGIN");
    try {
        // NOT best-effort any more. This used to swallow the error on the
        // reasoning that a failed append must not fail the apply -- and the
        // append then failed on every apply, for a misspelled column, for as
        // long as the feature has existed, while every target reported success.
        // A log that silently stops recording is worse than an apply that
        // stops: the target stays right and the sink quietly goes wrong.
        auto append = [&](const std::string &sql) {
            if (sql.empty()) return;
            auto lr = con.Query(sql);
            if (lr->HasError())
                throw std::runtime_error("CDC: change-log append failed: " + lr->GetError());
        };

        // Provision, then append -- both inside the transaction, so a rolled-back
        // apply leaves no log table for a cycle that never happened.
        if (provision_log) cycle::EnsureChangeLog(con, target, dcols);

        // The delete records go FIRST, before anything leaves the target. They
        // are qualified by the row still being there -- so running them after
        // the deletes, which is where they used to sit, logged nothing at all.
        append(log_del_sql);

        Exec(con, del_sql);
        // del_iu removes every net-I/U key first; ins_sql then puts back only the
        // ones the re-read actually found. A key that vanished in between is
        // therefore deleted by construction, which is exactly what it should be.
        append(log_sql);
        if (!del_iu_sql.empty()) { Exec(con, del_iu_sql); Exec(con, ins_sql); }
        else if (keys_mode) {
            // No data columns in common with the images (a keys-only re-read):
            // still honour the vanished keys.
            Exec(con, "DELETE FROM " + target + " t WHERE EXISTS (SELECT 1 FROM " + vanished +
                      " c WHERE " + key_join("t", "c") + ")");
        }
        // The cycle, in the same statistics table the watermark tier writes, so
        // one view answers "what has this target been doing" for both tiers.
        Exec(con, "INSERT INTO _erpl_rev_run_stats (run_id, target, source, run_type, method, "
                  "status, rows_ins, rows_upd, rows_del) VALUES (" + std::to_string(run_id) +
                  "," + SqlLit(target) + "," + SqlLit(target) + ",'CDC','CDC','SUCCESS'," +
                  std::to_string(res.ins) + "," + std::to_string(res.upd) + "," +
                  std::to_string(res.del) + ")");
        Exec(con, "UPDATE _erpl_rev_cdc SET position=" + std::to_string(max_seq) +
                  ", last_run_ts=now(), status='ACTIVE' WHERE target=" + SqlLit(target));
        // ...and the same fields the watermark tier's commit sets, because
        // erpl_rev_targets -- the view behind `top`, `sync ls`, the Prometheus
        // gauges and the ALV report -- is built from _erpl_rev_delta_state, and
        // this path never wrote it. A trigger target replicated correctly and
        // reported "IDLE, never run, 0 rows" to every operator surface for as
        // long as it existed. shadow_rows is filled here too: the tick planner
        // uses it as the fast path for "work is waiting", and nothing had ever
        // assigned it.
        Exec(con, "UPDATE _erpl_rev_delta_state SET last_run_ts=now(), rows_applied=" +
                  std::to_string(res.ins + res.upd + res.del) +
                  ", status='IDLE', fail_count=0, last_error=NULL WHERE target=" +
                  SqlLit(target));
        Exec(con, "DROP TABLE " + staging);
        if (keys_mode) Exec(con, "DROP TABLE IF EXISTS " + images);
        Exec(con, "COMMIT");
    } catch (const std::exception &e) {
        Exec(con, "ROLLBACK");
        // Record WHY, outside the rolled-back transaction, and park the target.
        //
        // The rollback leaves the position unmoved and the status 'ACTIVE', the
        // staging table has a fixed name the next cycle recreates, and the
        // scheduler keeps selecting ACTIVE/SEEDED -- so a batch that cannot be
        // applied re-staged and re-failed every cycle, forever, with the reason
        // stored nowhere and the shadow log growing without bound. Throwing is
        // right; failing silently and indefinitely is not. The tick planner
        // already skips a target that is not ACTIVE or SEEDED, so this is what
        // stops the loop.
        // Rolled back here, RECORDED by the wrapper. Doing both here counted
        // the failure twice once the wrapper existed, and left the early
        // refusals -- which never reach this block -- recorded nowhere.
        throw;
    } catch (...) {
        Exec(con, "ROLLBACK");
        throw;
    }
    res.prune_bound = max_seq;
    res.applied = true;
    return res;
}

} // namespace erpl_rev
