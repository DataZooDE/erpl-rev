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
                          "ERPL_REV_GWSERV=1 " + env + " timeout 30 " + Quoted(ERPL_REV_PROGRAM);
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
#endif
