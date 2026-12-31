// Tests for the shared CLI helpers.
//
// Every test that touches the config or the environment does so inside a
// fixture that redirects HOME/XDG to a temp directory. Without that, these
// tests read -- and WriteConfig would overwrite -- the developer's real
// ~/.config/erpl-rev/config.
#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#ifdef _WIN32
#include <process.h>    // _getpid
#define ERPL_GETPID _getpid
#else
#include <unistd.h>
#define ERPL_GETPID getpid
#endif

#include "cli_common.hpp"
#include "db_client.hpp"
#include "commands.hpp"
#include "duckdb_bridge.hpp"
#include "temp_path.hpp"

using namespace erpl_rev::cli;
using Catch::Matchers::ContainsSubstring;

namespace {

// Sets environment variables for the duration of a test and restores whatever
// was there before, including "was not set at all".
class EnvGuard {
public:
    void Set(const char *k, const std::string &v) {
        const char *old = std::getenv(k);
        saved_.emplace_back(k, old ? std::optional<std::string>(old) : std::nullopt);
#ifdef _WIN32
        _putenv_s(k, v.c_str());
#else
        setenv(k, v.c_str(), 1);
#endif
    }
    void Unset(const char *k) {
        const char *old = std::getenv(k);
        saved_.emplace_back(k, old ? std::optional<std::string>(old) : std::nullopt);
#ifdef _WIN32
        _putenv_s(k, "");
#else
        unsetenv(k);
#endif
    }
    ~EnvGuard() {
        for (auto it = saved_.rbegin(); it != saved_.rend(); ++it) {
#ifdef _WIN32
            _putenv_s(it->first.c_str(), it->second ? it->second->c_str() : "");
#else
            if (it->second) setenv(it->first.c_str(), it->second->c_str(), 1);
            else unsetenv(it->first.c_str());
#endif
        }
    }

private:
    std::vector<std::pair<std::string, std::optional<std::string>>> saved_;
};

// A private config/state root, removed afterwards.
class TempHome {
public:
    TempHome() {
        dir_ = std::filesystem::temp_directory_path() /
               ("erpl-rev-test-" + std::to_string(ERPL_GETPID()) + "-" +
                std::to_string(counter_++));
        std::filesystem::create_directories(dir_);
        env_.Set("XDG_CONFIG_HOME", dir_.string());
        env_.Set("XDG_RUNTIME_DIR", dir_.string());
        env_.Set("XDG_STATE_HOME", dir_.string());
        env_.Set("APPDATA", dir_.string());
        env_.Set("LOCALAPPDATA", dir_.string());
        env_.Set("HOME", dir_.string());
    }
    ~TempHome() {
        std::error_code ec;
        std::filesystem::remove_all(dir_, ec);
    }
    const std::filesystem::path &path() const { return dir_; }

private:
    static int counter_;
    std::filesystem::path dir_;
    EnvGuard env_;
};
int TempHome::counter_ = 0;

} // namespace

TEST_CASE("precedence: flag beats env beats config beats default", "[cli]") {
    EnvGuard env;
    const ConfigMap cfg{{"host", "from-config"}};

    SECTION("flag wins over everything") {
        env.Set("SAP_HOST", "from-env");
        CHECK(Pick(cfg, "from-flag", true, "SAP_HOST", "host", "def") == "from-flag");
    }
    SECTION("env wins over config") {
        env.Set("SAP_HOST", "from-env");
        CHECK(Pick(cfg, "", false, "SAP_HOST", "host", "def") == "from-env");
    }
    SECTION("config wins over the default") {
        env.Unset("SAP_HOST");
        CHECK(Pick(cfg, "", false, "SAP_HOST", "host", "def") == "from-config");
    }
    SECTION("the default is the last resort") {
        env.Unset("SAP_HOST");
        CHECK(Pick({}, "", false, "SAP_HOST", "host", "def") == "def");
    }
    SECTION("a flag that was set but left empty does not win") {
        // The subtlety the *_set booleans exist for: `--sap-host ""` must not
        // beat the environment, or an empty value silently blanks the config.
        env.Set("SAP_HOST", "from-env");
        CHECK(Pick(cfg, "", true, "SAP_HOST", "host", "def") == "from-env");
    }
}

TEST_CASE("the config parser handles comments and odd lines", "[cli]") {
    TempHome home;
    const auto p = ConfigPath();
    std::filesystem::create_directories(p.parent_path());
    {
        std::ofstream out(p);
        out << "# a comment\n"
            << "  host = example.com  \n"
            << "no equals sign here\n"
            << "\n"
            << "client = 001 # trailing comment\n"
            << "= value with no key\n";
    }
    const auto cfg = ReadConfig();
    CHECK(cfg.at("host") == "example.com");
    CHECK(cfg.at("client") == "001");
    CHECK(cfg.count("no equals sign here") == 0);
}

TEST_CASE("config round-trips and is not world-readable", "[cli]") {
    TempHome home;
    ConfigMap in{{"host", "h"}, {"user", "u"}};
    REQUIRE(WriteConfig(in));
    const auto out = ReadConfig();
    CHECK(out.at("host") == "h");
    CHECK(out.at("user") == "u");
#ifndef _WIN32
    // It can hold a password, so it must never be readable by anyone else.
    const auto perms = std::filesystem::status(ConfigPath()).permissions();
    CHECK((perms & std::filesystem::perms::group_read) == std::filesystem::perms::none);
    CHECK((perms & std::filesystem::perms::others_read) == std::filesystem::perms::none);
#endif
}

TEST_CASE("LineStartingWith matches only at the start of a line", "[cli]") {
    const std::string s = "alpha=1\nbeta=2\nnot alpha=3";
    CHECK(LineStartingWith(s, "alpha=") == "alpha=1");
    CHECK(LineStartingWith(s, "beta=") == "beta=2");
    // A mid-line occurrence is not a match: reading a decision from anywhere in
    // the output is how an echo of an expected value becomes a false pass.
    CHECK(LineStartingWith("prefix not alpha=3", "alpha=").empty());
    // Last line without a trailing newline still matches.
    CHECK(LineStartingWith("a\nzed=9", "zed=") == "zed=9");
    CHECK(LineStartingWith("", "x").empty());
}

TEST_CASE("the server state file round-trips and hides its token", "[cli]") {
    TempHome home;
    ServerState in;
    in.db_path = "/tmp/x.duckdb";
    in.quack_listen = "quack:localhost:9494";
    in.quack_token = "s3cr3t";
    in.version = "test";
    in.pid = static_cast<long>(ERPL_GETPID());   // alive: ourselves
    REQUIRE(WriteServerState(in));

    ServerState out;
    REQUIRE(ReadServerState(out));
    CHECK(out.db_path == in.db_path);
    CHECK(out.quack_listen == in.quack_listen);
    CHECK(out.quack_token == in.quack_token);
    CHECK(out.pid == in.pid);
#ifndef _WIN32
    const auto perms = std::filesystem::status(ServerStatePath()).permissions();
    CHECK((perms & std::filesystem::perms::others_read) == std::filesystem::perms::none);
#endif
}

TEST_CASE("a state file naming a dead process is treated as absent", "[cli]") {
    TempHome home;
    ServerState in;
    in.quack_listen = "quack:localhost:9494";
    in.quack_token = "t";
    // A pid that cannot be running. Leaving such a file in place would make the
    // CLI dial a listener that is not there.
    in.pid = 0x7FFFFFF0;
    REQUIRE(WriteServerState(in));

    ServerState out;
    CHECK_FALSE(ReadServerState(out));
    // ... and it is cleaned up rather than left to confuse the next run.
    CHECK_FALSE(std::filesystem::exists(ServerStatePath()));
}

TEST_CASE("connection flags are consumed, unknown ones are not", "[cli]") {
    ConnOptions o;
    std::string next;
    auto take = [&]() { return next; };

    next = "sap.example.com";
    CHECK(ParseConnOption("--sap-host", take, o));
    CHECK(o.host == "sap.example.com");
    CHECK(o.host_set);

    CHECK(ParseConnOption("--dry-run", take, o));
    CHECK(o.dry_run);
    CHECK(ParseConnOption("-y", take, o));
    CHECK(o.assume_yes);

    CHECK_FALSE(ParseConnOption("--not-a-flag", take, o));
    // No password flag exists by design: an argument is visible in the process
    // list to every user on the machine.
    CHECK_FALSE(ParseConnOption("--sap-password", take, o));
}

TEST_CASE("sync create only accepts known delta methods", "[cli]") {
    // A typo persisted at registration fails two steps later at run with
    // "unknown delta method" -- or never, in dry-run. The gate belongs at
    // the API boundary, before SAP contact or a confirmation prompt.
    CHECK(erpl_rev::cmd::IsSyncMethod("SNAPSHOT"));
    CHECK(erpl_rev::cmd::IsSyncMethod("WATERMARK"));
    CHECK(erpl_rev::cmd::IsSyncMethod("INSERT_ONLY"));
    CHECK(erpl_rev::cmd::IsSyncMethod("CHANGEDOC"));
    CHECK(erpl_rev::cmd::IsSyncMethod("APE_FULL"));
    CHECK(erpl_rev::cmd::IsSyncMethod("APE_DELTA"));
    CHECK(erpl_rev::cmd::IsSyncMethod("snapshot"));   // case-insensitive
    CHECK_FALSE(erpl_rev::cmd::IsSyncMethod("BANANA"));
    // CDC has its own `erpl-rev cdc` verb; as a sync method it registers and
    // then fails at run, which is exactly the deferred failure above.
    CHECK_FALSE(erpl_rev::cmd::IsSyncMethod("CDC"));
    CHECK_FALSE(erpl_rev::cmd::IsSyncMethod(""));
}

TEST_CASE("sync verbs honor dry-run without writing", "[cli]") {
    // --dry-run must describe without writing: no queue row, no SAP contact,
    // no prompts. Each verb below used to fall straight into RunViaDriver,
    // which inserts a command row before doing anything else.
    const std::string db = erpl_rev_test::TmpDbPath("dryrun");
    auto opts = [&](const char *flag = nullptr) {
        erpl_rev::cmd::Options o;
        o.dry_run = true;
        o.assume_yes = true;
        o.non_interactive = true;
        o.db_path = db;
        if (flag) o.args.push_back(flag);
        return o;
    };
    {
        auto o = opts("--rows");
        o.args.push_back("5");
        CHECK(erpl_rev::cmd::SyncPreview(o, "t") == 0);
    }
    {
        auto o = opts();
        CHECK(erpl_rev::cmd::SyncValidate(o, "t") == 0);
    }
    {
        // set-wm takes its value from --wm-value, like the real CLI.
        erpl_rev::cmd::Options o = opts("--wm-value");
        o.args.push_back("20240101");
        CHECK(erpl_rev::cmd::SyncSetWm(o, "t") == 0);
    }
    {
        auto o = opts();
        CHECK(erpl_rev::cmd::SyncUnpark(o, "t") == 0);
    }
    {
        auto o = opts();
        CHECK(erpl_rev::cmd::SyncDrop(o, "t") == 0);
    }
    // And nothing was queued anywhere: opening the file fresh migrates it, so
    // any row found here could only have come from the calls above.
    erpl_rev::DuckDbBridge probe(db);
    CHECK(probe.Query("SELECT count(*) AS c FROM _erpl_rev_cli_cmd").rows[0] ==
          R"({"c":0})");
}

TEST_CASE("driver classrun errors surface instead of bare PENDING", "[cli]") {
    // When the RFC leg fails before the driver claims the queued command, the
    // DuckDB row stays PENDING and says nothing. The classrun console output
    // usually says everything (agreed format: ERPL-DRV ...;status=..;error=..),
    // so RunViaDriver prefers it over the row status.
    CHECK(erpl_rev::cmd::DriverErrorFromOutput(
              "ERPL-DRV id=;verb=sync_run;status=ERROR;result=;"
              "error=RFC subrc=2 Error when opening an RFC connection (CPIC-CALL: "
              "'ThSAPOCMINIT', communication rc: CM_ALLOCATE_FAILURE_RETRY (cmRc=2)).") ==
          "RFC subrc=2 Error when opening an RFC connection (CPIC-CALL: "
          "'ThSAPOCMINIT', communication rc: CM_ALLOCATE_FAILURE_RETRY (cmRc=2)).");
    CHECK(erpl_rev::cmd::DriverErrorFromOutput("ERPL-DRV id=3;status=DONE;") == "");
    CHECK(erpl_rev::cmd::DriverErrorFromOutput("some unrelated console noise") == "");
    // An error of another command in the same drain is not the driver's own.
    CHECK(erpl_rev::cmd::DriverErrorFromOutput(
              "ERPL-DRV count=1\nERPL-DRV id=3;verb=sync_run;status=ERROR;result=;error=other\n") == "");
    CHECK(erpl_rev::cmd::DriverErrorFromOutput(
              "ERPL-DRV count=0\nERPL-DRV error=no such server\n") == "no such server");
    CHECK(erpl_rev::cmd::DriverErrorFromOutput("") == "");
}

TEST_CASE("read-only sync verbs need no SAP connection", "[cli]") {
    // `sync ls` on an interactive terminal prompted for SAP user and password
    // before reading local DuckDB state it never uses for SAP. The dispatcher
    // skips credential resolution for the read-only verbs; this pins that
    // decision table.
    CHECK_FALSE(erpl_rev::cmd::SyncNeedsSapConn("ls"));
    CHECK_FALSE(erpl_rev::cmd::SyncNeedsSapConn("show"));
    CHECK(erpl_rev::cmd::SyncNeedsSapConn("create"));
    CHECK(erpl_rev::cmd::SyncNeedsSapConn("run"));
    CHECK(erpl_rev::cmd::SyncNeedsSapConn("preview"));
    CHECK(erpl_rev::cmd::SyncNeedsSapConn("validate"));
    CHECK(erpl_rev::cmd::SyncNeedsSapConn(""));
}

TEST_CASE("sync help answers about the verb", "[cli]") {
    // `sync create --help` used to print the generic server help: -h/--help
    // was claimed by the top-level parser wherever it appeared. The create
    // text must name the flags and the six methods; anything else (including
    // no sub, or a typo'd one) gets the verb overview -- asking for help must
    // never fail.
    using Catch::Matchers::ContainsSubstring;
    const std::string create = erpl_rev::cmd::SyncHelpText("create");
    CHECK_THAT(create, ContainsSubstring("--method"));
    CHECK_THAT(create, ContainsSubstring("SNAPSHOT"));
    CHECK_THAT(create, ContainsSubstring("APE_DELTA"));
    CHECK_THAT(create, ContainsSubstring("--dry-run"));
    const std::string overview = erpl_rev::cmd::SyncHelpText("");
    CHECK_THAT(overview, ContainsSubstring("ls"));
    CHECK_THAT(overview, ContainsSubstring("drop"));
    CHECK(erpl_rev::cmd::SyncHelpText("frobnicate") == overview);
}

// ---------------------------------------------------------------------------
// More than one server at one SAP system: each has a name, its destination.
// ---------------------------------------------------------------------------

TEST_CASE("destination: which names are allowed", "[cli][destination]") {
    for (std::string good : {"ERPL_REV", "ERPL_REV_QA", "erpl_rev_qa", "ERPL_REV_2",
                             "ERPL_REV_ABCDEFGHIJKLMNOP"}) {   // 25
        INFO(good);
        CHECK(CheckDestination(good).empty());
    }
    std::string lower = "erpl_rev_qa";
    CheckDestination(lower);
    CHECK(lower == "ERPL_REV_QA");
    for (std::string bad : {"", "QA", "ERPL_RE", "ERPL_REV_", "ERPL_REV__QA", "ERPL_REV-QA",
                            "ERPL_REV QA", "ERPL_REV'", "ERPL_REV_ABCDEFGHIJKLMNOPQ",   // 26
                            "ERPL_REV2", "ERPL_REVERSE", "ERPL_REV_QA_"}) {
        INFO(bad);
        CHECK_FALSE(CheckDestination(bad).empty());
    }
    CHECK(CheckProgramId("SOMETHING_ELSE", "ERPL_REV").empty());
    CHECK_FALSE(CheckProgramId("A B", "ERPL_REV").empty());
    CHECK_FALSE(CheckProgramId(std::string(65, 'A'), "ERPL_REV").empty());
    // The program ID ERPL_REV is that of the server ERPL_REV and of no other.
    CHECK(CheckProgramId("ERPL_REV", "ERPL_REV").empty());
    CHECK(CheckProgramId("ERPL_REV_QA", "ERPL_REV").empty());
    CHECK_THAT(CheckProgramId("ERPL_REV", "ERPL_REV_QA"),
               ContainsSubstring("belongs to the server ERPL_REV. Leave --program-id and "
                                 "ERPL_REV_PROGRAM_ID away, or give ERPL_REV_QA one of its own."));
}

TEST_CASE("destination: asked, then what the server says, then ERPL_REV", "[cli][destination]") {
    std::string why;
    CHECK(ResolveDestination("", "", "x", why) == "ERPL_REV");
    CHECK(why.empty());
    CHECK(ResolveDestination("", "ERPL_REV_QA", "x", why) == "ERPL_REV_QA");
    CHECK(ResolveDestination("ERPL_REV_QA", "", "x", why) == "ERPL_REV_QA");
    CHECK(ResolveDestination("ERPL_REV_QA", "ERPL_REV_QA", "x", why) == "ERPL_REV_QA");
    CHECK(why.empty());
    ResolveDestination("ERPL_REV_QA", "ERPL_REV", "server at quack:localhost:9494", why);
    CHECK(why == "The server at quack:localhost:9494 is ERPL_REV. You asked for ERPL_REV_QA. "
                 "Nothing was done.");
}

TEST_CASE("destination: the program id follows the name", "[cli][destination]") {
    // flag pid, flag destination, env pid, env destination, config pid
    CHECK(ResolveProgramId("", "", "", "", "") == "ERPL_REV");
    CHECK(ResolveProgramId("MINE", "", "", "", "") == "MINE");
    CHECK(ResolveProgramId("", "ERPL_REV_QA", "", "", "") == "ERPL_REV_QA");
    // A forgotten variable or a saved value does not win over --destination.
    CHECK(ResolveProgramId("", "ERPL_REV_QA", "OLD", "", "SAVED") == "ERPL_REV_QA");
    CHECK(ResolveProgramId("", "", "", "ERPL_REV_QA", "SAVED") == "ERPL_REV_QA");
    CHECK(ResolveProgramId("", "", "OLD", "ERPL_REV_QA", "") == "OLD");
    CHECK(ResolveProgramId("MINE", "ERPL_REV_QA", "", "", "") == "MINE");
    // The gateway tells small from capital letters; a destination is in capitals.
    CHECK(ResolveProgramId("", "erpl_rev_qa", "", "", "") == "ERPL_REV_QA");
    CHECK(ResolveProgramId("", "", "", "erpl_rev_qa", "") == "ERPL_REV_QA");
    CHECK(ResolveProgramId("MyRev", "erpl_rev_qa", "", "", "") == "MyRev");
    CHECK(ResolveProgramId("", "", "MyRev", "erpl_rev_qa", "") == "MyRev");
    CHECK(JobName("", "DELTA") == "ERPL_REV_DELTA");
    CHECK(JobName("ERPL_REV_QA", "DAEMON") == "ERPL_REV_QA_DAEMON");
}

TEST_CASE("destination: the ping answer keeps its start and ends with the name", "[cli][destination]") {
    CHECK(PingAnswer("hi", "1a2b3c4d", 5, "ERPL_REV_QA") ==
          "PONG from erpl-rev: hi [id=1a2b3c4d regs=5 destination=ERPL_REV_QA]");
    // RESPTEXT holds 255 characters: a long request is cut, the bracket stays.
    const auto a = PingAnswer(std::string(255, 'x'), "1a2b3c4d", 16, "ERPL_REV");
    CHECK(a.size() == 255);
    CHECK_THAT(a, Catch::Matchers::EndsWith(" [id=1a2b3c4d regs=16 destination=ERPL_REV]"));
    CHECK(NewServerId().size() == 8);
    CHECK(NewServerId() != NewServerId());
}

TEST_CASE("destination: one state file per server", "[cli][destination]") {
    TempHome home;
    ServerState a;
    a.quack_listen = "quack:localhost:9494";
    a.pid = static_cast<long>(ERPL_GETPID());
    ServerState b = a;
    b.destination = "ERPL_REV_QA";
    b.quack_listen = "quack:localhost:5555";
    ServerState c = b;
    c.destination = "ERPL_REV_T2";

    REQUIRE(WriteServerState(b));
    CHECK(ServerStatePath("ERPL_REV").filename() == "server.json");
    CHECK(ServerStatePath("ERPL_REV_QA").filename() == "server-ERPL_REV_QA.json");

    ServerState out;
    std::string why;
    // Without a name only ERPL_REV is meant, also when another one runs alone.
    CHECK_FALSE(FindServerState("", out, why));
    CHECK(why == "ERPL_REV does not run here. Running: ERPL_REV_QA. Name one with "
                 "--destination or ERPL_REV_DESTINATION. Nothing was done.");
    REQUIRE(WriteServerState(c));
    CHECK_FALSE(FindServerState("", out, why));
    CHECK_THAT(why, ContainsSubstring("Running: ERPL_REV_QA, ERPL_REV_T2."));
    // ERPL_REV runs: it is the one without a name.
    REQUIRE(WriteServerState(a));
    REQUIRE(FindServerState("", out, why));
    CHECK(out.destination == "ERPL_REV");
    REQUIRE(FindServerState("ERPL_REV_QA", out, why));
    CHECK(out.quack_listen == b.quack_listen);
    CHECK_FALSE(FindServerState("ERPL_REV_ZZ", out, why));
    CHECK(why.empty());

    // Stopping one leaves the others.
    RemoveServerState("ERPL_REV_QA");
    CHECK_FALSE(std::filesystem::exists(ServerStatePath("ERPL_REV_QA")));
    CHECK(std::filesystem::exists(ServerStatePath("ERPL_REV")));
    CHECK(std::filesystem::exists(ServerStatePath("ERPL_REV_T2")));
}

#ifndef _WIN32
TEST_CASE("destination: stopping a server leaves a file another process wrote", "[cli][destination]") {
    TempHome home;
    ServerState a;
    a.quack_listen = "quack:localhost:9494";
    a.pid = static_cast<long>(::getppid());   // alive, and not this process
    REQUIRE(WriteServerState(a));
    RemoveServerState("ERPL_REV");
    CHECK(std::filesystem::exists(ServerStatePath()));
}
#endif

TEST_CASE("destination: the server writes its name, opening the file does not", "[cli][destination]") {
    TempHome home;
    const auto file = (home.path() / "d.duckdb").string();
    auto ask = [&] {
        auto db = erpl_rev::dbc::Db::Open(erpl_rev::dbc::Detect(file, "", ""));
        return erpl_rev::dbc::ServerDestination(db);
    };
    CHECK(ask() == "ERPL_REV");   // no view: an older server, or none yet
    {
        erpl_rev::DuckDbBridge db(file);
        erpl_rev::dbc::WriteServerView(db, "ERPL_REV_QA", "ERPL_REV_QA");
    }
    CHECK(ask() == "ERPL_REV_QA");   // a command that opens the file keeps it
    CHECK(ask() == "ERPL_REV_QA");
}

namespace {

// UseServer as every command calls it, in an empty folder of its own.
struct Command {
    TempHome home;
    EnvGuard env;
    std::filesystem::path back = std::filesystem::current_path();
    Command() {
        env.Unset("ERPL_REV_DESTINATION");
        env.Unset("ERPL_REV_DB_PATH");
        std::filesystem::current_path(home.path());
    }
    ~Command() { std::filesystem::current_path(back); }
    bool Empty() const {
        for (const auto &e : std::filesystem::directory_iterator(home.path()))
            if (e.path().extension() == ".duckdb") return false;
        return true;
    }
    std::string File(const std::string &name, const std::string &server) {
        const auto file = (home.path() / name).string();
        erpl_rev::DuckDbBridge db(file);
        erpl_rev::dbc::WriteServerView(db, server, server);
        return file;
    }
    void Runs(const std::string &server) {
        ServerState st;
        st.destination = server;
        st.quack_listen = "quack:localhost:1";   // nobody answers there
        st.pid = static_cast<long>(ERPL_GETPID());
        REQUIRE(WriteServerState(st));
    }
};

} // namespace

TEST_CASE("destination: without a name a command means ERPL_REV only", "[cli][destination]") {
    Command c;
    c.Runs("ERPL_REV_QA");
    for (const bool preview : {false, true}) {
        erpl_rev::cmd::Options o;
        o.dry_run = preview;
        CHECK(erpl_rev::cmd::UseServer(o) == 2);
        CHECK(c.Empty());
    }
}

TEST_CASE("destination: a named server without server and database makes no file",
          "[cli][destination]") {
    Command c;
    for (const std::string db : {"", "t9.duckdb"}) {
        erpl_rev::cmd::Options o;
        o.destination = "ERPL_REV_T9";
        o.db_path = db;
        CHECK(erpl_rev::cmd::UseServer(o) == 2);
        CHECK(c.Empty());
    }
}

TEST_CASE("destination: a preview shows the server the command would use", "[cli][destination]") {
    Command c;
    erpl_rev::cmd::Options base;
    SECTION("asks an existing file") {
        base.db_path = c.File("t2.duckdb", "ERPL_REV_T2");
        for (const bool abap : {false, true}) {
            auto o = base;
            (abap ? o.print_abap : o.dry_run) = true;
            CHECK(erpl_rev::cmd::UseServer(o) == 0);
            CHECK(o.destination == "ERPL_REV_T2");
        }
    }
    SECTION("takes a name asked for without asking anybody") {
        auto o = base;
        o.dry_run = true;
        o.destination = "erpl_rev_t9";
        CHECK(erpl_rev::cmd::UseServer(o) == 0);
        CHECK(o.destination == "ERPL_REV_T9");
        CHECK(c.Empty());
    }
    SECTION("takes the name from the state file") {
        c.Runs("ERPL_REV");
        auto o = base;
        o.print_abap = true;
        CHECK(erpl_rev::cmd::UseServer(o) == 0);
        CHECK(o.destination == "ERPL_REV");
    }
    SECTION("goes on with ERPL_REV when it cannot ask") {
        const auto file = c.home.path() / "broken.duckdb";
        std::ofstream(file) << std::string(8192, 'x');
        auto o = base;
        o.db_path = file.string();
        o.dry_run = true;
        CHECK(erpl_rev::cmd::UseServer(o) == 0);
        CHECK(o.destination == "ERPL_REV");
    }
    SECTION("creates no file") {
        auto o = base;
        o.dry_run = true;
        CHECK(erpl_rev::cmd::UseServer(o) == 0);
        CHECK(o.destination == "ERPL_REV");
        CHECK(c.Empty());
    }
}

TEST_CASE("destination: a server never takes the database of another one", "[cli][destination]") {
    TempHome home;
    erpl_rev::DuckDbBridge db((home.path() / "d.duckdb").string());
    auto names = [&] { return db.Query("SELECT destination FROM erpl_rev_server").rows.at(0); };
    // A database without the view is fine, and so is the same name again.
    erpl_rev::dbc::WriteServerView(db, "ERPL_REV", "ERPL_REV");
    erpl_rev::dbc::WriteServerView(db, "ERPL_REV", "ERPL_REV");
    CHECK_THROWS_WITH(erpl_rev::dbc::WriteServerView(db, "ERPL_REV_QA", "ERPL_REV_QA"),
                      ContainsSubstring("belongs to the server ERPL_REV. Give ERPL_REV_QA its own "
                                        "file with --db") &&
                          ContainsSubstring("DROP VIEW erpl_rev_server"));
    CHECK_THAT(names(), ContainsSubstring("\"ERPL_REV\""));
    db.Execute("DROP VIEW erpl_rev_server");
    erpl_rev::dbc::WriteServerView(db, "ERPL_REV_QA", "ERPL_REV_QA");
    CHECK_THAT(names(), ContainsSubstring("ERPL_REV_QA"));
}

TEST_CASE("destination: the owner is read without writing, also from the log", "[cli][destination]") {
    TempHome home;
    const auto file = (home.path() / "d.duckdb").string();
    CHECK(erpl_rev::dbc::DatabaseOwner(file).empty());
    CHECK_FALSE(std::filesystem::exists(file));
    {
        erpl_rev::DuckDbBridge db(file);
        // As a server leaves it when it is killed: the change is only in the log.
        db.Execute("PRAGMA disable_checkpoint_on_shutdown");
        erpl_rev::dbc::WriteServerView(db, "ERPL_REV_QA", "ERPL_REV_QA");
    }
    const auto size = std::filesystem::file_size(file + ".wal");
    CHECK(size > 0);
    CHECK(erpl_rev::dbc::DatabaseOwner(file) == "ERPL_REV_QA");
    CHECK(std::filesystem::file_size(file + ".wal") == size);
}

TEST_CASE("destination: each server has its own default file", "[cli][destination]") {
    CHECK(DefaultDbPath("ERPL_REV") == "erpl-rev.duckdb");
    CHECK(DefaultDbPath("ERPL_REV_QA") == "erpl-rev-ERPL_REV_QA.duckdb");
    EnvGuard env;
    env.Unset("ERPL_REV_DB_PATH");
    TempHome home;
    CHECK(erpl_rev::dbc::Detect("", "", "", "ERPL_REV_QA").db_path ==
          "erpl-rev-ERPL_REV_QA.duckdb");
}

TEST_CASE("destination: a printed follow-up command names the server", "[cli][destination]") {
    erpl_rev::cmd::Options o;
    // ERPL_REV too: the shell that gets the command may name another server.
    CHECK(erpl_rev::cmd::SqlCommand(o) == "erpl-rev sql --destination ERPL_REV");
    o.destination = "ERPL_REV";
    CHECK(erpl_rev::cmd::SqlCommand(o) == "erpl-rev sql --destination ERPL_REV");
    o.destination = "ERPL_REV_QA";
    CHECK(erpl_rev::cmd::SqlCommand(o) == "erpl-rev sql --destination ERPL_REV_QA");
    // No command in the source writes `erpl-rev sql "SELECT` by itself.
    std::ifstream in(std::string(ERPL_REV_SOURCE_DIR) + "/src/cmd_sync.cpp");
    const std::string source{std::istreambuf_iterator<char>(in), {}};
    REQUIRE_FALSE(source.empty());
    CHECK(source.find("erpl-rev sql \\\"SELECT") == std::string::npos);
}
