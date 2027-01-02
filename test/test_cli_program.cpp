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
#include <sstream>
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

// ---------------------------------------------------------------------------
// The driver class, started through a stand-in for erpl-adt that finds the
// class and answers the class run with a given console output and HTTP 200.
// ---------------------------------------------------------------------------

namespace {

struct DriverRun { Run run; std::string row; };

DriverRun WithDriver(const std::string &console, std::vector<std::string> args,
                     const std::string &meanwhile = "") {
    Home h;
    const auto file = h.File("d.duckdb", "ERPL_REV");
    std::ofstream(h.dir / "console.txt") << console;
    std::ofstream(h.dir / "erpl-adt") << "#!/bin/sh\n"
        "case \"$*\" in\n"
        "  *' search '*) echo ZCL_ERPL_REV_CLIDRV ;;\n"
        "  *' object run '*) " << meanwhile << "\n cat " << Quoted((h.dir / "console.txt").string())
        << " ;;\n  *) echo 'erpl-adt 0.0.0' ;;\nesac\n";
    fs::permissions(h.dir / "erpl-adt", fs::perms::owner_all);
    args.insert(args.end(), {"--yes", "--db", file, "--adt-path", (h.dir / "erpl-adt").string()});
    DriverRun d;
    d.run = h.Program(args);
    erpl_rev::DuckDbBridge db(file);
    d.row = db.Query("SELECT status, coalesce(error,'') AS error, finished_ts IS NOT NULL AS over "
                     "FROM _erpl_rev_cli_cmd").rows.at(0);
    return d;
}

const std::string kRefused = "You are not authorized to execute this object\n";

} // namespace

TEST_CASE("program: a driver that SAP does not start is reported in SAP's words", "[program][driver]") {
    for (const std::vector<std::string> &args : std::vector<std::vector<std::string>>{
             {"sync", "run", "t"},
             {"sync", "create", "t", "--method", "SNAPSHOT", "--source", "T006", "--keys", "MANDT"},
             {"replicate", "--table", "T006"}}) {
        const DriverRun d = WithDriver(kRefused, args);
        INFO(args[0] << ": " << d.run.out << "\n" << d.row);
        CHECK(d.run.code == 1);
        CHECK_THAT(d.run.out, ContainsSubstring("You are not authorized to execute this object"));
        CHECK_THAT(d.run.out, ContainsSubstring("ZCL_ERPL_REV_CLIDRV") &&
                                  ContainsSubstring("S_DEVELOP") &&
                                  ContainsSubstring("S_ABPLNGVS") &&
                                  ContainsSubstring("--queue-only"));
        CHECK(d.run.out.find("PENDING") == std::string::npos);
        // It failed, so no later run of the driver may execute it.
        CHECK_THAT(d.run.out, ContainsSubstring("will not run later"));
        CHECK_THAT(d.row, ContainsSubstring(R"("status":"ERROR")") &&
                              ContainsSubstring("You are not authorized") &&
                              ContainsSubstring(R"("over":true)"));
    }
}

TEST_CASE("program: a class run without any output is not a bare PENDING", "[program][driver]") {
    const DriverRun d = WithDriver("", {"sync", "run", "t"});
    INFO(d.run.out << "\n" << d.row);
    CHECK(d.run.code == 1);
    CHECK_THAT(d.run.out, ContainsSubstring("did not start") && ContainsSubstring("no output"));
    CHECK(d.run.out.find("PENDING") == std::string::npos);
}

TEST_CASE("program: a driver that cannot reach the server takes the command back",
          "[program][driver]") {
    const DriverRun d = WithDriver("ERPL-DRV count=1\nERPL-DRV id=;verb=;status=ERROR;result=;"
                                   "error=RFC subrc=2 no connection\n", {"sync", "run", "t"});
    INFO(d.run.out << "\n" << d.row);
    CHECK(d.run.code == 1);
    CHECK_THAT(d.run.out, ContainsSubstring("RFC subrc=2 no connection"));
    CHECK(d.run.out.find("S_DEVELOP") == std::string::npos);   // the driver did start
    CHECK_THAT(d.row, ContainsSubstring(R"("status":"ERROR")"));
}

TEST_CASE("program: a driver busy with older commands leaves this one waiting",
          "[program][driver]") {
    // One drain takes 20 commands. What another command says is not about this one.
    const DriverRun d = WithDriver("ERPL-DRV count=2\n"
                                   "ERPL-DRV id=901;verb=sync_run;status=DONE;result=x;error=\n"
                                   "ERPL-DRV id=902;verb=sync_run;status=ERROR;result=;error=other\n",
                                   {"sync", "run", "t"});
    INFO(d.run.out << "\n" << d.row);
    CHECK(d.run.code == 3);
    CHECK_THAT(d.run.out, ContainsSubstring("still waiting"));
    CHECK(d.run.out.find("other") == std::string::npos);
    CHECK_THAT(d.row, ContainsSubstring(R"("status":"PENDING")"));
}

TEST_CASE("program: a refused start does not hide what the periodic job did",
          "[program][driver]") {
    // The periodic job ran the command before SAP answered.
    const DriverRun d = WithDriver(
        kRefused, {"sync", "run", "t"},
        "DO_NOT_TRACK=1 " + Quoted(ERPL_REV_PROGRAM) + " sql --db \"$HOME/d.duckdb\" --quiet "
        "\"UPDATE _erpl_rev_cli_cmd SET status='DONE', result='rows=7', finished_ts=now()\" "
        ">/dev/null 2>&1");
    INFO(d.run.out << "\n" << d.row);
    CHECK(d.run.code == 0);
    CHECK_THAT(d.run.out, ContainsSubstring("rows=7"));
    CHECK_THAT(d.row, ContainsSubstring(R"("status":"DONE")"));
}

TEST_CASE("program: a load says when its target may shrink", "[program][reload]") {
    for (const bool allowed : {false, true}) {
        for (std::vector<std::string> args : std::vector<std::vector<std::string>>{
                 {"replicate", "--table", "T006"},
                 {"mass", "run", "--target", "t", "--source", "T006", "--part-col", "MANDT"}}) {
            Home h;
            const auto file = h.File("q.duckdb", "ERPL_REV");
            if (allowed) args.push_back("--allow-empty-reload");
            args.insert(args.end(), {"--yes", "--queue-only", "--db", file});
            const Run r = h.Program(args);
            INFO(r.out);
            CHECK(r.code == 3);   // queued, not run
            erpl_rev::DuckDbBridge db(file);
            const auto row = db.Query("SELECT params FROM _erpl_rev_cli_cmd").rows.at(0);
            CHECK_THAT(row, ContainsSubstring(std::string("allow_empty_reload\\\":\\\"") +
                                              (allowed ? "true" : "false")));
        }
    }
}

TEST_CASE("program: cdc provision starts over only when it is said", "[program][cdc]") {
    for (const bool replace : {false, true}) {
        Home h;
        const auto file = h.File("q.duckdb", "ERPL_REV");
        std::vector<std::string> args = {"cdc", "provision", "--target", "t", "--yes", "--queue-only",
                                         "--db", file};
        if (replace) args.push_back("--replace");
        const Run r = h.Program(args);
        INFO(r.out);
        CHECK(r.code == 3);   // queued, not run
        erpl_rev::DuckDbBridge db(file);
        CHECK(db.Query("SELECT params::JSON->>'replace' AS r FROM _erpl_rev_cli_cmd").rows.at(0) ==
              (replace ? R"({"r":"true"})" : R"({"r":"false"})"));
    }
}

TEST_CASE("program: replicate hands the parallel options on", "[program][args]") {
    Home h;
    const auto file = h.File("q.duckdb", "ERPL_REV");
    const Run r = h.Program({"replicate", "--table", "T006", "--jobs", "3", "--part-col", "MSEHI",
                             "--yes", "--queue-only", "--db", file});
    INFO(r.out);
    CHECK(r.code == 3);   // queued, not run
    erpl_rev::DuckDbBridge db(file);
    const auto row = db.Query("SELECT params::JSON->>'parallel' AS p, params::JSON->>'jobs' AS j, "
                              "params::JSON->>'part_col' AS c FROM _erpl_rev_cli_cmd").rows.at(0);
    CHECK(row == R"({"p":"true","j":"3","c":"MSEHI"})");
}

TEST_CASE("program: replicate refuses parallel options that would do nothing", "[program][args]") {
    Home h;
    const auto file = h.File("q.duckdb", "ERPL_REV");
    for (const std::vector<std::string> &with : std::vector<std::vector<std::string>>{
             {"--no-truncate"}, {"--maxrows", "10"}}) {
        std::vector<std::string> args = {"replicate", "--table", "T006", "--parallel", "--yes",
                                         "--queue-only", "--db", file};
        args.insert(args.end(), with.begin(), with.end());
        const Run r = h.Program(args);
        INFO(r.out);
        CHECK(r.code == 2);
        CHECK_THAT(r.out, ContainsSubstring(with[0]) && ContainsSubstring("--parallel"));
    }
}

TEST_CASE("program: the commands of docs/cdc.md are taken", "[program][cdc]") {
    Home h;
    const auto file = h.File("q.duckdb", "ERPL_REV");
    // As the page shows them, the part that SAP executes apart.
    std::ifstream in(std::string(ERPL_REV_SOURCE_DIR) + "/docs/cdc.md");
    std::string line, all;
    int seen = 0;
    while (std::getline(in, line)) {
        while (!line.empty() && line.back() == '\\') {
            line.pop_back();
            std::string more;
            std::getline(in, more);
            line += more;
        }
        if (line.rfind("erpl-rev sync ", 0) != 0 && line.rfind("erpl-rev cdc ", 0) != 0 &&
            line.rfind("erpl-rev replicate ", 0) != 0) continue;
        std::vector<std::string> args;
        std::istringstream words(line.substr(0, line.find(" #")));
        for (std::string w; words >> w;) args.push_back(w);
        args.erase(args.begin());
        args.insert(args.end(), {"--yes", "--queue-only", "--db", file});
        const Run r = h.Program(args);
        INFO(line << "\n" << r.out);
        CHECK(r.code == 3);   // queued, not run
        ++seen;
    }
    CHECK(seen >= 4);
}

TEST_CASE("program: sync schedule takes whole minutes only", "[program][args]") {
    Home h;
    const auto file = h.File("q.duckdb", "ERPL_REV");
    for (const std::string every : {"abc", "0", "-5", "5x", "1.5", "99999999999999999999"}) {
        const Run r = h.Program({"sync", "schedule", "--every", every, "--yes", "--queue-only",
                                 "--db", file});
        INFO(every << ": " << r.out);
        CHECK(r.code == 2);
        CHECK_THAT(r.out, ContainsSubstring(every));
    }
    CHECK_THAT(Count(file, "_erpl_rev_cli_cmd"), ContainsSubstring(":0"));
    CHECK(h.Program({"sync", "schedule", "--every", "5", "--yes", "--queue-only", "--db", file})
              .code == 3);   // queued, not run
}

TEST_CASE("program: --version prints one line and starts nothing", "[program][cli]") {
    Home h;
    const Run r = h.Program({"--version"});
    CHECK(r.code == 0);
    CHECK(r.out == std::string("erpl-rev ") + ERPL_REV_VERSION + "\n");
    CHECK_THAT(h.Program({"--help"}).out, ContainsSubstring("--version"));
}
#endif
