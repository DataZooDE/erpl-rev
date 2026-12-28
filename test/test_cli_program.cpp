// The built program, run as a user runs it: its own home folder, no gateway
// (port 1 is closed) and no erpl-adt.
#ifndef _WIN32
#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>

#include <sys/wait.h>

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <vector>

#include "db_client.hpp"
#include "duckdb.hpp"
#include "temp_path.hpp"

using Catch::Matchers::ContainsSubstring;
namespace fs = std::filesystem;

namespace {

std::string Quoted(const std::string &s) {
    std::string out = "'";
    for (char c : s) out += c == '\'' ? std::string("'\\''") : std::string(1, c);
    return out + "'";
}

std::string Bytes(const fs::path &p) {
    std::ifstream in(p, std::ios::binary);
    return {std::istreambuf_iterator<char>(in), {}};
}

struct Run { int code; std::string out; };

struct Home {
    fs::path dir = erpl_rev_test::TmpDbPath("home") + ".d";
    Home() { fs::remove_all(dir); fs::create_directories(dir); }
    ~Home() { std::error_code ec; fs::remove_all(dir, ec); }

    Run Program(const std::vector<std::string> &args, const std::string &env = "") const {
        const std::string home = Quoted(dir.string());
        std::string cmd = "cd " + home + " && env -i PATH=/usr/bin:/bin HOME=" + home +
                          " XDG_RUNTIME_DIR=" + home + " DO_NOT_TRACK=1 "
                          "DATAZOO_DISABLE_TELEMETRY=1 SAP_HOST=127.0.0.1 SAP_PORT=1 "
                          "SAP_USER=nobody SAP_PASSWORD=none ERPL_REV_GWHOST=127.0.0.1 "
                          "ERPL_REV_GWSERV=1 " + env +
                          // macOS has no timeout command
                          " perl -e 'alarm 30; exec @ARGV or exit 127' " +
                          Quoted(ERPL_REV_PROGRAM);
        for (const auto &a : args) cmd += " " + Quoted(a);
        cmd += " </dev/null >out.txt 2>&1";
        const int rc = std::system(cmd.c_str());
        return {WIFEXITED(rc) ? WEXITSTATUS(rc) : -1, Bytes(dir / "out.txt")};
    }

    // A database file of the server `server`, closed again.
    std::string File(const std::string &name, const std::string &server) const {
        const auto file = (dir / name).string();
        erpl_rev::DuckDbBridge db(file);
        erpl_rev::dbc::WriteServerView(db, server, server);
        return file;
    }
};

// A file that no erpl-rev has made: one table, nothing else.
std::string Plain(const Home &h, const std::string &name) {
    const auto file = (h.dir / name).string();
    duckdb::DuckDB db(file);
    duckdb::Connection con(db);
    REQUIRE_FALSE(con.Query("CREATE TABLE orders AS SELECT 1 AS id")->HasError());
    REQUIRE_FALSE(con.Query("CHECKPOINT")->HasError());
    return file;
}

std::string Count(const std::string &file, const std::string &table) {
    erpl_rev::DuckDbBridge db(file);
    return db.Query("SELECT count(*) AS n FROM " + table).rows.at(0);
}

} // namespace

TEST_CASE("program: a preview never queues a command", "[program]") {
    Home h;
    const auto file = h.File("q.duckdb", "ERPL_REV");
    const std::vector<std::vector<std::string>> verbs = {
        {"cdc", "provision", "--target", "t"},
        {"cdc", "status", "--target", "t"},
        {"cdc", "repair", "--target", "t"},
        {"daemon", "start"},
        {"daemon", "stop"},
        {"daemon", "status"},
        {"sub", "create", "s", "--target", "t", "--sink", "TABLE:x:APPEND"},
        {"sub", "advance", "s"},
        {"sub", "ls"},
        {"retain", "--target", "t"},
        {"mass", "run", "--target", "t", "--source", "T006"},
        {"sync", "create", "t", "--method", "SNAPSHOT", "--source", "T006", "--keys", "MANDT"},
        {"sync", "run", "t"},
        {"sync", "schedule", "--every", "2"},
        {"sync", "set-wm", "t", "--wm-value", "1"},
        {"sync", "preview", "t"},
        {"sync", "validate", "t"},
        {"sync", "unpark", "t"},
        {"sync", "drop", "t"},
        {"replicate", "--table", "T006"}};
    for (const std::string preview : {"--dry-run", "--print-abap"}) {
        for (auto args : verbs) {
            args.insert(args.end(), {preview, "--queue-only", "--db", file,
                                     "--adt-path", "/nonexistent/adt"});
            const Run r = h.Program(args);
            INFO(preview << " " << args[0] << " " << args[1] << ": " << r.out);
            CHECK(r.code == 0);
        }
        // Without --yes and without a terminal there is nothing to ask either.
        const Run r = h.Program({"cdc", "provision", "--target", "t", preview, "--db", file,
                                 "--adt-path", "/nonexistent/adt"});
        INFO(r.out);
        CHECK(r.code == 0);
    }
    CHECK_THAT(Count(file, "_erpl_rev_cli_cmd"), ContainsSubstring(":0"));
}
TEST_CASE("program: a preview does not change the database file", "[program]") {
    Home h;
    for (const auto &file : {Plain(h, "plain.duckdb"), h.File("qa.duckdb", "ERPL_REV_QA")}) {
        const std::string before = Bytes(file);
        for (const std::string preview : {"--dry-run", "--print-abap"}) {
            const Run r = h.Program({"sql", preview, "--db", file, "SELECT 1"},
                                    "ERPL_REV_DUCKDB_INIT='CREATE TABLE seen AS SELECT 1'");
            INFO(preview << " " << file << ": " << r.out);
            CHECK(r.code == 0);
            CHECK((Bytes(file) == before));   // no dump of the file
        }
    }
    // The owner is still read: the preview names it.
    const Run r = h.Program({"cdc", "status", "--target", "t", "--dry-run", "--db",
                             (h.dir / "qa.duckdb").string()});
    CHECK_THAT(r.out, ContainsSubstring("server ERPL_REV_QA"));
}

TEST_CASE("program: a server leaves the database of another one as it was", "[program]") {
    Home h;
    const auto file = Plain(h, "prod.duckdb");
    {
        erpl_rev::DuckDbBridge db(file);
        erpl_rev::dbc::WriteServerView(db, "ERPL_REV", "ERPL_REV");
    }
    const std::string before = Bytes(file);
    const Run r = h.Program({"--destination", "ERPL_REV_QA", "--db", file, "--no-quack",
                             "--init-sql", "DELETE FROM orders"});
    INFO(r.out);
    CHECK(r.code == 1);
    CHECK_THAT(r.out, ContainsSubstring("belongs to the server ERPL_REV"));
    CHECK((Bytes(file) == before));   // no dump of the file
    CHECK_THAT(Count(file, "orders"), ContainsSubstring(":1"));
}
TEST_CASE("program: a bad destination stops every command", "[program]") {
    Home h;
    // A following option is not a value.
    for (const std::vector<std::string> &args : std::vector<std::vector<std::string>>{
             {"abap", "export", "out", "--destination", "--help"},
             {"abap", "export", "out", "--destination=--quiet"},
             {"abap", "export", "out", "--destination", "NOPE"},
             {"sql", "--destination", "--quiet", "SELECT 1"}}) {
        const Run r = h.Program(args);
        INFO(r.out);
        CHECK(r.code == 2);
        CHECK_FALSE(fs::exists(h.dir / "out"));
    }
    const Run r = h.Program({"abap", "export", "out"}, "ERPL_REV_DESTINATION=NOPE");
    CHECK(r.code == 2);
    CHECK_FALSE(fs::exists(h.dir / "out"));
    CHECK(h.Program({"abap", "export", "out", "--destination", "erpl_rev_qa"}).code == 0);
}
TEST_CASE("program: a printed follow-up command names ERPL_REV too", "[program]") {
    Home h;
    const auto file = h.File("f.duckdb", "ERPL_REV");
    const Run r = h.Program({"cdc", "status", "--target", "t", "--queue-only", "--db", file,
                             "--destination", "ERPL_REV"},
                            "ERPL_REV_DESTINATION=ERPL_REV_QA");
    INFO(r.out);
    CHECK(r.code == 3);
    CHECK_THAT(r.out, ContainsSubstring("erpl-rev sql --destination ERPL_REV \"SELECT"));
}

TEST_CASE("program: sync show prints the view text in force", "[program][cli]") {
    Home h;
    const auto file = h.File("s.duckdb", "ERPL_REV");
    {
        erpl_rev::DuckDbBridge db(file);
        db.Execute("INSERT INTO _erpl_rev_delta_state (target, method, source_from, keys) "
                   "VALUES ('de','SNAPSHOT','zerpl_c_flights_de','CARRID'), "
                   "('plain','SNAPSHOT','SFLIGHT','CARRID')");
        db.Execute("INSERT INTO _erpl_rev_source_def VALUES "
                   "('ZERPL_C_FLIGHTS_DE', 'old text', 'x', "
                   " TIMESTAMPTZ '2026-01-10 10:00:00+00', TIMESTAMPTZ '2026-01-11 10:00:00+00'), "
                   "('ZERPL_C_FLIGHTS_DE', 'define view' || chr(10) || '  where x = ''DE''' || chr(10) || "
                   "'/*+[internal] {' || chr(10) || '\"BASEINFO\":1}*/', 'y', "
                   " TIMESTAMPTZ '2026-02-10 10:00:00+00', TIMESTAMPTZ '2026-02-11 10:00:00+00')");
    }
    const Run r = h.Program({"sync", "show", "de", "--db", file});
    INFO(r.out);
    CHECK(r.code == 0);
    CHECK_THAT(r.out, ContainsSubstring("in force since 2026-02-10"));
    CHECK_THAT(r.out, ContainsSubstring("define view\n  where x = 'DE'"));
    CHECK(r.out.find("old text") == std::string::npos);
    CHECK(r.out.find("BASEINFO") == std::string::npos);

    const Run p = h.Program({"sync", "show", "plain", "--db", file});
    INFO(p.out);
    CHECK(p.code == 0);
    CHECK(p.out.find("in force") == std::string::npos);
}
#endif
