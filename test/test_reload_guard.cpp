// A full load asks the server before it drops its target.
#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>

#include <duckdb.hpp>

#include "duckdb_bridge.hpp"
#include "reload_guard.hpp"
#include "temp_path.hpp"

using namespace erpl_rev;
using Catch::Matchers::ContainsSubstring;

TEST_CASE("reload: how many rows a read has to give", "[reload]") {
    CHECK(reload::RowsNeeded(0, false) == 0);      // nothing to lose
    CHECK(reload::RowsNeeded(1, false) == 1);
    CHECK(reload::RowsNeeded(99, false) == 1);     // a small table may shrink
    CHECK(reload::RowsNeeded(100, false) == 50);
    CHECK(reload::RowsNeeded(201, false) == 101);
    CHECK(reload::RowsNeeded(5000000000LL, false) == 2500000000LL);
    CHECK(reload::RowsNeeded(1000, true) == 1);    // another filter may give fewer
}

TEST_CASE("reload: a load that would empty or halve its target is refused", "[reload]") {
    DuckDbBridge db;
    auto con = db.Connect();
    CHECK(reload::Check(con, "t", false, -1) == R"({"held":0,"min_rows":0})");   // no such table
    CHECK(reload::Check(con, "t", false, 0) == R"({"held":0,"min_rows":0})");
    db.Execute("CREATE TABLE t AS SELECT range AS id FROM range(1000)");
    CHECK(reload::Check(con, "t", false, -1) == R"({"held":1000,"min_rows":500})");
    CHECK(reload::Check(con, "t", true, -1) == R"({"held":1000,"min_rows":1})");
    CHECK_NOTHROW(reload::Check(con, "t", false, 500));
    CHECK_NOTHROW(reload::Check(con, "t", true, 1));
    CHECK_THROWS_WITH(reload::Check(con, "t", false, 499),
                      ContainsSubstring("only 499 rows") && ContainsSubstring("t holds 1000") &&
                          ContainsSubstring("--allow-empty-reload"));
    CHECK_THROWS_WITH(reload::Check(con, "t", true, 0), ContainsSubstring("no rows"));

    // A target registered with the option, in any spelling.
    db.Execute("INSERT INTO _erpl_rev_delta_state (target, method, source_from, keys, "
               "allow_empty_reload) VALUES ('T','SNAPSHOT','SRC','id',true)");
    CHECK(reload::Check(con, "t", false, 0) == R"({"held":1000,"min_rows":0})");
}

TEST_CASE("reload: a published file is looked at like a table", "[reload]") {
    DuckDbBridge db;
    auto con = db.Connect();
    const std::string file = erpl_rev_test::TmpDbPath("reload") + ".parquet";
    const std::string rel = "read_parquet('" + file + "')";
    CHECK(reload::Check(con, rel, false, 0) == R"({"held":0,"min_rows":0})");    // not there yet
    db.Execute("COPY (SELECT range AS id FROM range(10)) TO '" + file + "' (FORMAT parquet)");
    CHECK_THROWS_WITH(reload::Check(con, rel, false, 0), ContainsSubstring("holds 10"));
    std::remove(file.c_str());
}
