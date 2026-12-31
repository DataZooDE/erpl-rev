// Several `erpl-rev sync run <target>` at once.
//
// Each CLI queues a command and starts its own driver, so the server sees real
// concurrent connections running the driver's statements. These run exactly the
// statements ZCL_ERPL_REV_CLIDRV and ZCL_ERPL_REV_DELTA send, on real threads
// against a real DuckDB.
#include <catch2/catch_test_macros.hpp>

#include "cycle.hpp"
#include "duckdb_bridge.hpp"
#include "duckdb.hpp"
#include "json_util.hpp"

#include <atomic>
#include <map>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

using namespace erpl_rev;

namespace {

// ZCL_ERPL_REV_CLIDRV=>claim
const char *const kClaim =
    "UPDATE _erpl_rev_cli_cmd SET status = 'RUNNING', claimed_ts = now() "
    "WHERE cmd_id = ( SELECT cmd_id FROM _erpl_rev_cli_cmd "
    "                 WHERE status = 'PENDING' ORDER BY cmd_id LIMIT 1 ) "
    "RETURNING cmd_id, verb, params";

// ZCL_ERPL_REV_DELTA=>try_lease
std::string Lease(const std::string &target) {
    return "UPDATE _erpl_rev_delta_state SET status='RUNNING', lease_ts=now() "
           "WHERE target='" + target + "' AND NOT (coalesce(status,'') = 'RUNNING' "
           "AND lease_ts IS NOT NULL AND lease_ts >= now() - INTERVAL '3600' SECOND) "
           "RETURNING target";
}

struct Errors {
    std::mutex mtx;
    std::vector<std::string> list;
    void Add(const std::string &e) {
        std::lock_guard<std::mutex> lk(mtx);
        list.push_back(e);
    }
    std::string First() { return list.empty() ? std::string() : list.front(); }
};

// Start all threads at once, so the statements really do overlap.
template <class F>
void Race(int n, F body) {
    std::atomic<int> waiting{n};
    std::vector<std::thread> ts;
    for (int i = 0; i < n; ++i)
        ts.emplace_back([&, i] {
            --waiting;
            while (waiting.load() > 0) std::this_thread::yield();
            body(i);
        });
    for (auto &t : ts) t.join();
}

}  // namespace

TEST_CASE("concurrent drivers claim every queued command exactly once", "[concurrency]") {
    DuckDbBridge db;
    constexpr int kCommands = 300;
    db.Execute("INSERT INTO _erpl_rev_cli_cmd (cmd_id, verb, params) "
               "SELECT nextval('_erpl_rev_cli_seq'), 'sync_run', '{}' FROM range(" +
               std::to_string(kCommands) + ")");

    Errors errors;
    std::mutex mtx;
    std::map<std::string, int> claimed;
    Race(8, [&](int) {
        for (;;) {
            try {
                const auto r = db.Query(kClaim);
                if (r.rows.empty()) {
                    // Empty must mean drained, not a swallowed failure.
                    const auto left = db.Query("SELECT count(*) AS c FROM _erpl_rev_cli_cmd "
                                               "WHERE status='PENDING'");
                    if (left.rows[0] == R"({"c":0})") return;
                    errors.Add("claim returned nothing with commands pending");
                    return;
                }
                std::lock_guard<std::mutex> lk(mtx);
                ++claimed[r.rows[0]];
            } catch (const std::exception &e) {
                errors.Add(e.what());
                return;
            }
        }
    });

    INFO(errors.First());
    CHECK(errors.list.empty());
    CHECK(claimed.size() == kCommands);
    for (const auto &[row, n] : claimed) {
        INFO(row);
        CHECK(n == 1);
    }
}

TEST_CASE("concurrent cycles of different targets all succeed", "[concurrency]") {
    DuckDbBridge db;
    constexpr int kTargets = 8;
    constexpr int kRounds = 15;
    for (int i = 0; i < kTargets; ++i) {
        const std::string t = "c" + std::to_string(i);
        db.Execute("CREATE TABLE " + t + "(id INTEGER PRIMARY KEY, v VARCHAR)");
        db.Execute("INSERT INTO _erpl_rev_delta_state "
                   "(target, method, source_from, keys, log_enabled) VALUES ('" + t +
                   "','SNAPSHOT','SRC','id',true)");
    }

    Errors errors;
    Race(kTargets, [&](int i) {
        const std::string t = "c" + std::to_string(i);
        try {
            for (int round = 0; round < kRounds; ++round) {
                if (db.Query(Lease(t)).rows.size() != 1) errors.Add("no lease for " + t);
                db.Execute("DROP TABLE IF EXISTS " + t + "__snap");
                db.Execute("CREATE TABLE " + t + "__snap AS SELECT range::INTEGER AS id, "
                           "'r" + std::to_string(round) + "' AS v FROM range(50)");
                db.SnapshotMerge(t, t + "__snap", {"id"});
                db.Query("UPDATE _erpl_rev_delta_state SET rows_applied=50, "
                         "last_run_ts=now(), status='IDLE', last_error=NULL WHERE target='" +
                         t + "'");
                db.Query("UPDATE _erpl_rev_delta_state SET status='IDLE', last_error=NULL, "
                         "fail_count = 0, active_run_id = NULL WHERE target='" + t +
                         "' AND coalesce(status,'') <> 'BLOCKED'");
                db.Query("INSERT INTO _erpl_rev_run_stats (target,source,run_type,method,"
                         "status) VALUES ('" + t + "','SRC','DELTA','SNAPSHOT','SUCCESS')");
            }
        } catch (const std::exception &e) {
            errors.Add(t + ": " + e.what());
        }
    });

    INFO(errors.First());
    CHECK(errors.list.empty());
}

TEST_CASE("concurrent watermark cycles of different targets all commit", "[concurrency]") {
    DuckDbBridge db;
    constexpr int kTargets = 8;
    for (int i = 0; i < kTargets; ++i) {
        const std::string t = "w" + std::to_string(i);
        db.Execute("INSERT INTO _erpl_rev_delta_state (target, method, source_from, keys, "
                   "chg_col, wm_kind, log_enabled) VALUES ('" + t +
                   "','WATERMARK','SRC','id','seq','INT',true)");
    }

    Errors errors;
    Race(kTargets, [&](int i) {
        const std::string t = "w" + std::to_string(i);
        try {
            auto con = db.Connect();
            for (int round = 0; round < 15; ++round) {
                const auto b = cycle::Begin(con, t, LoadType::Delta, 1800000000 + round, "");
                db.Execute("CREATE TABLE " + b.stage_table + " AS SELECT range::INTEGER AS id, " +
                           std::to_string(round) + " AS seq FROM range(50)");
                cycle::Commit(con, t, b.run_id, {});
            }
        } catch (const std::exception &e) {
            errors.Add(t + ": " + e.what());
        }
    });

    INFO(errors.First());
    CHECK(errors.list.empty());
}

TEST_CASE("concurrent lease takes of one target give the lease to one", "[concurrency]") {
    DuckDbBridge db;
    db.Execute("INSERT INTO _erpl_rev_delta_state (target, method, source_from, keys) "
               "VALUES ('one','SNAPSHOT','SRC','id')");
    for (int round = 0; round < 50; ++round) {
        db.Execute("UPDATE _erpl_rev_delta_state SET status='IDLE' WHERE target='one'");
        Errors errors;
        std::atomic<int> got{0};
        Race(6, [&](int) {
            try {
                got += static_cast<int>(db.Query(Lease("one")).rows.size());
            } catch (const std::exception &e) {
                errors.Add(e.what());
            }
        });
        INFO(errors.First());
        REQUIRE(errors.list.empty());
        REQUIRE(got.load() == 1);
    }
}

// RETURNING turns an UPDATE of a keyed table into delete+insert, so the lease and
// the claim rewrite the row. That must hold while a reader (`top`, a
// subscriber) still has an older snapshot open.
TEST_CASE("the lease can be retaken while an older reader is open", "[concurrency]") {
    DuckDbBridge db;
    db.Execute("INSERT INTO _erpl_rev_delta_state (target, method, source_from, keys) "
               "VALUES ('held','SNAPSHOT','SRC','id')");
    auto reader = db.Connect();
    reader.BeginTransaction();
    REQUIRE_FALSE(reader.Query("SELECT * FROM _erpl_rev_delta_state")->HasError());
    for (int round = 0; round < 5; ++round) {
        REQUIRE(db.Query(Lease("held")).rows.size() == 1);
        CHECK(db.Query(Lease("held")).rows.empty());
        db.Query("UPDATE _erpl_rev_delta_state SET status='IDLE' WHERE target='held'");
    }
    reader.Commit();
}

TEST_CASE("an error while a statement's rows are being read is reported", "[concurrency]") {
    DuckDbBridge db;
    // Large and single-threaded, so the failing row is far beyond what DuckDB
    // buffers before handing over the first one.
    db.Execute("SET threads=1");
    db.Execute("CREATE TABLE late AS SELECT range AS i FROM range(3000000)");
    // Fails only after the first rows are out: a silent short result would read
    // as success to every caller.
    CHECK_THROWS(db.Query("SELECT CASE WHEN i = 2900000 THEN error('late failure') "
                          "ELSE i END AS i FROM late"));
}
