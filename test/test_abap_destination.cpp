// More than one server at one SAP system: every call, job and report of the
// delivered ABAP has to stay with the server of its session.
//
// There is no ABAP compiler here. These read the delivered sources as text:
// they show that no place was forgotten, not that the code compiles or works.
#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <regex>
#include <sstream>
#include <string>
#include <string_view>
#include <vector>

#include "abap_assets.hpp"

using namespace erpl_rev;

namespace {

// The source without its comments: full lines starting with * and the rest of
// a line after a double quote outside a literal.
std::string Code(std::string_view text) {
    std::string out;
    char quote = 0;
    bool comment = false, start = true;
    for (char c : text) {
        if (c == '\n') { out += c; quote = 0; comment = false; start = true; continue; }
        if (start && c == '*') comment = true;
        start = false;
        if (comment) continue;
        if (quote) { if (c == quote) quote = 0; }
        else if (c == '\'' || c == '`' || c == '|') quote = c;
        else if (c == '"') { comment = true; continue; }
        out += c;
    }
    return out;
}

std::string Source(const std::string &name) {
    for (const auto &a : abap::ProductionAssets())
        if (a.name == name) return Code(a.text);
    FAIL("no such asset " << name);
    return {};
}

const std::vector<std::string> kReports = {"Z_ERPL_REV_REPLICATE", "Z_ERPL_REV_DELTA",
                                           "Z_ERPL_REV_DAEMON", "Z_ERPL_REV_SQL",
                                           "Z_ERPL_REV_REPL_WORKER"};

} // namespace

TEST_CASE("abap: no call goes to a fixed destination", "[destination][abap]") {
    const std::regex dest(R"(\bDESTINATION\s+([^\s.]+))");
    for (const auto &a : abap::ProductionAssets()) {
        // The probe asks each destination by name; the setup class creates ERPL_REV.
        if (a.name == "ZCL_ERPL_REV_DIAG" || a.name == "ZCL_ERPL_REV_SETUP" ||
            a.name == "ZCL_ERPL_REV_MKFM") continue;
        const std::string code = Code(a.text);
        for (std::sregex_iterator i(code.begin(), code.end(), dest), end; i != end; ++i) {
            const std::string to = (*i)[1];
            INFO(a.name << ": DESTINATION " << to);
            // probe_server pings the destination it is given.
            CHECK((to == "gv_dest" || to == "zcl_erpl_rev_util=>gv_dest" ||
                   (to == "iv_dest" && a.name == "ZCL_ERPL_REV_UTIL")));
        }
    }
}

TEST_CASE("abap: no job has a fixed name", "[destination][abap]") {
    const std::regex job(R"(['`|]ERPL_REV_(DELTA|DAEMON|CYCLE)\b)");
    for (const auto &a : abap::ProductionAssets()) {
        INFO(a.name);
        CHECK_FALSE(std::regex_search(Code(a.text), job));
    }
}

TEST_CASE("abap: a submitted report gets the destination", "[destination][abap]") {
    const std::regex submit(
        R"(SUBMIT\s+z_erpl_rev_(replicate|delta|daemon|sql|repl_worker)\b([^.]*)\.)",
        std::regex::icase);
    int seen = 0;
    for (const auto &a : abap::ProductionAssets()) {
        const std::string code = Code(a.text);
        for (std::sregex_iterator i(code.begin(), code.end(), submit), end; i != end; ++i) {
            ++seen;
            INFO(a.name << ": " << i->str());
            CHECK(std::regex_search(i->str(), std::regex(R"(p_rfcd\s*=\s*(zcl_erpl_rev_util=>)?gv_dest)")));
        }
    }
    CHECK(seen == 4);
}

TEST_CASE("abap: every report takes the destination before its first call", "[destination][abap]") {
    for (const auto &name : kReports) {
        INFO(name);
        const std::string code = Source(name);
        CHECK(std::regex_search(code, std::regex(R"(p_rfcd\s+TYPE rfcdest DEFAULT 'ERPL_REV')")));
        // The console runs its queries on the screen and never leaves it.
        const auto from = code.find(name == "Z_ERPL_REV_SQL" ? "\nAT SELECTION-SCREEN.\n"
                                                             : "\nSTART-OF-SELECTION.");
        REQUIRE(from != std::string::npos);
        std::smatch use, call;
        const std::string events = code.substr(from);
        REQUIRE(std::regex_search(events, use, std::regex(R"(use_destination\( p_rfcd \))")));
        if (std::regex_search(events, call,
                              std::regex(R"(PERFORM |CALL FUNCTION 'Z_DUCKDB|zcl_erpl_rev_(delta|cdc)=>|zcl_erpl_rev_util=>(query|replicate))")))
            CHECK(use.position() < call.position());
    }
}

TEST_CASE("abap: each server has its own APE subscription", "[destination][abap]") {
    const std::string delta = Source("ZCL_ERPL_REV_DELTA") + Source("ZCL_ERPL_REV_APE");
    CHECK(delta.find("iv_sub = is_state-subscriber_process") == std::string::npos);
    CHECK(delta.find("iv_sub = ls_state-subscriber_process") == std::string::npos);
    CHECK(delta.find("{ is_state-subscriber_process }") == std::string::npos);
    CHECK(delta.find("METHOD ape_sub_name.") != std::string::npos);
}

TEST_CASE("abap: every way to load or to run a cycle first asks whether one server answers",
          "[destination][abap]") {
    struct Way { const char *cls; const char *method; const char *before; };
    const Way ways[] = {
        {"ZCL_ERPL_REV_UTIL", "replicate", "describe_table("},
        {"ZCL_ERPL_REV_UTIL", "replicate_parallel", "describe_table("},
        {"ZCL_ERPL_REV_UTIL", "replicate_portions", "describe_table("},
        {"ZCL_ERPL_REV_UTIL", "replicate_native", "execute_query("},
        {"ZCL_ERPL_REV_CDC", "provision", "SELECT "},
        {"ZCL_ERPL_REV_CDC", "repair_exec", "exec_native("},
        {"ZCL_ERPL_REV_CDC", "teardown", "plan("},
        {"ZCL_ERPL_REV_CDC", "run", "plan("},
        {"ZCL_ERPL_REV_DELTA", "run", "state("},
        {"ZCL_ERPL_REV_DELTA", "run", "try_lease("},
        {"ZCL_ERPL_REV_CLIDRV", "drain", "claim("},
    };
    for (const auto &w : ways) {
        const std::string cls = w.cls, name = w.method;
        INFO(cls << "=>" << name << " before " << w.before);
        const std::string all = Source(cls);
        const auto at = all.find("METHOD " + name + ".");
        REQUIRE(at != std::string::npos);
        const std::string body = all.substr(at, all.find("ENDMETHOD.", at) - at);
        const auto asks = body.find("check_server(");
        CHECK(asks != std::string::npos);
        CHECK(asks < body.find(w.before));
    }
    // The reports with work of their own.
    const std::string delta = Source("Z_ERPL_REV_DELTA");
    const auto asks = delta.find("zcl_erpl_rev_util=>check_server( )");
    REQUIRE(asks != std::string::npos);
    CHECK(delta.rfind("=>schedule(") < asks);   // removing a job goes on working
    CHECK(asks < delta.find("PERFORM drain_cli"));
    const std::string daemon = Source("Z_ERPL_REV_DAEMON");
    const auto from = daemon.find("\nSTART-OF-SELECTION.");
    const auto d = daemon.find("zcl_erpl_rev_util=>check_server( )", from);
    REQUIRE(d != std::string::npos);
    CHECK(daemon.find("use_destination( p_rfcd )", from) < d);
    CHECK(d < daemon.find("PERFORM ", from));
}

namespace {

std::string Method(const std::string &asset, const std::string &name) {
    const std::string all = Source(asset);
    const auto at = all.find("METHOD " + name + ".");
    REQUIRE(at != std::string::npos);
    return all.substr(at, all.find("ENDMETHOD.", at) - at);
}

bool Has(const std::string &text, const std::string &part) {
    return text.find(part) != std::string::npos;
}

} // namespace

TEST_CASE("The periodic job gets its interval in the types SAP takes", "[abap][schedule]") {
    // JOB_CLOSE takes minutes, hours and days as digits of a fixed length. A number of
    // type i ends with CX_SY_DYN_CALL_ILLEGAL_TYPE, and two digits hold no 120 minutes.
    const std::string body = Method("ZCL_ERPL_REV_DELTA", "schedule");
    CHECK(body.find("prdmins = lv_min") == std::string::npos);
    for (const char *f : {"prdmins", "prdhours", "prddays"}) {
        INFO(f);
        CHECK(body.find("TYPE tbtcjob-" + std::string(f)) != std::string::npos);
        CHECK(body.find(std::string(f) + " = lv_") != std::string::npos);
    }
    CHECK(body.find("lv_min MOD 60") != std::string::npos);
    // Nothing half made stays behind when the last step fails.
    const auto close = body.find("CALL FUNCTION 'JOB_CLOSE'");
    REQUIRE(close != std::string::npos);
    CHECK(body.find("ERROR: every", 0) < close);
}

TEST_CASE("abap: a destination is ERPL_REV or ERPL_REV_<something>", "[destination][abap]") {
    const std::string use = Method("ZCL_ERPL_REV_UTIL", "use_destination");
    CHECK(Has(use, "NP 'ERPL_REV_*'"));
    CHECK(Has(use, "strlen( lv_d ) > 25"));
    CHECK(Has(use, "CS '__'"));
    CHECK(Has(use, "CP '*_'"));
    CHECK(Has(use, "CN 'ABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_'"));
    CHECK(Has(use, "or a name that starts with ERPL_REV_"));
    // No name holds two underscores, so two servers never build the same one.
    CHECK(Has(Method("ZCL_ERPL_REV_DELTA", "ape_sub_name"),
              "|{ rv }__{ substring_after( val = lv_dest sub = `ERPL_REV_` ) }|"));
}

TEST_CASE("abap: after a refused destination the session has no server", "[destination][abap]") {
    const std::string use = Method("ZCL_ERPL_REV_UTIL", "use_destination");
    const auto set = use.find("gv_dest = 'ERPL_REV_?'.");
    REQUIRE(set != std::string::npos);
    CHECK(set == use.find("gv_dest = "));
    CHECK(set < use.find("rv_error ="));
}

TEST_CASE("abap: the periodic job of a deleted destination stops", "[destination][abap]") {
    const std::string delta = Source("Z_ERPL_REV_DELTA");
    CHECK(Has(delta, "lv_name CP 'ERPL_REV_*_DELTA'"));
    const auto use = delta.find("use_destination(");
    REQUIRE(use != std::string::npos);
    CHECK(delta.find("use_destination( p_rfcd )") == use);
    CHECK(delta.find("use_destination(", use + 1) == std::string::npos);
}

TEST_CASE("abap: the server field is offered when there is another server, and its label fits",
          "[destination][abap]") {
    for (const char *name : {"Z_ERPL_REV_REPLICATE", "Z_ERPL_REV_DELTA", "Z_ERPL_REV_DAEMON",
                             "Z_ERPL_REV_SQL"}) {
        INFO(name);
        const std::string code = Source(name);
        std::smatch width, text;
        REQUIRE(std::regex_search(code, width, std::regex(R"(COMMENT 1\((\d+)\) c_rfcd\b)")));
        REQUIRE(std::regex_search(code, text, std::regex(R"(\bc_rfcd\s*=\s*'([^']*)')")));
        CHECK(text[1].length() <= std::stoi(width[1]));
    }
    const std::string other = Method("ZCL_ERPL_REV_UTIL", "has_other_servers");
    CHECK(Has(other, "LIKE 'ERPL/_REV/_%'"));
    CHECK(Has(other, "lv_n > 0"));
}

// ERPL_REV with SALES__QA and ERPL_REV_QA with SALES would share one subscription.
TEST_CASE("abap: a new APE subscriber name is not one that is taken", "[destination][abap]") {
    const std::string reg = Method("ZCL_ERPL_REV_DELTA", "register");
    // A name the target already holds stays usable, __ or not.
    const auto fresh = reg.find("IF is_state-subscriber_process <> state( is_state-target )-subscriber_process.");
    REQUIRE(fresh != std::string::npos);
    const auto two = reg.find("IF lv_new CS '__'.");
    REQUIRE(two != std::string::npos);
    CHECK(fresh < two);
    CHECK(Has(reg, "upper(subscriber_process)=upper('{ q( lv_new ) }')"));
    CHECK(Has(reg, "upper(source_from)=upper('{ q( is_state-source_from ) }')"));
    CHECK(Has(reg, "AND target<>'{ q( is_state-target ) }'"));
    CHECK(Has(reg, "is already the subscriber name of target"));
    CHECK(two < reg.find("INSERT INTO _erpl_rev_delta_state"));
}

// A type 3 destination ERPL_REV_QA is refused; the next call must not go to it.
TEST_CASE("abap: a destination is taken only after every check", "[destination][abap]") {
    const std::string use = Method("ZCL_ERPL_REV_UTIL", "use_destination");
    const auto last = use.rfind("rv_error =");
    REQUIRE(last != std::string::npos);
    const auto take = use.find("gv_dest = lv_d.");
    REQUIRE(take != std::string::npos);
    CHECK(last < take);
}

// A worker started by hand, or late, cannot rely on what its coordinator asked.
TEST_CASE("abap: a parallel worker asks check_server too", "[destination][abap]") {
    const std::string body = Method("ZCL_ERPL_REV_UTIL", "replicate");
    const auto asks = body.find("check_server(");
    REQUIRE(asks != std::string::npos);
    CHECK_FALSE(Has(body.substr(0, asks), "IF "));
}

// SAP hands the calls to the registrations of a program ID in a ring, so one
// server answers as many times in a row as it registered itself.
TEST_CASE("abap: a second server under one name is always found", "[destination][abap]") {
    const std::string util = Source("ZCL_ERPL_REV_UTIL");
    const auto from = util.find("METHOD probe_server.");
    REQUIRE(from != std::string::npos);
    const std::string probe = util.substr(from, util.find("ENDMETHOD.", from) - from);
    CHECK(probe.find("sub = `regs=`") != std::string::npos);
    CHECK(probe.find("lv_ask = lv_regs + 1.") != std::string::npos);
    CHECK(probe.find("WHILE lv_n < lv_ask.") != std::string::npos);
    // SAP refuses asynchronous calls to a registered server.
    CHECK(probe.find("STARTING NEW TASK") == std::string::npos);
    // A load asks as often as doctor does.
    for (const auto &a : abap::ProductionAssets()) {
        INFO(a.name);
        CHECK(Code(a.text).find("iv_rounds") == std::string::npos);
    }
}

TEST_CASE("abap: a full load looks at the source before it drops its target", "[abap][reload]") {
    for (const char *name : {"replicate", "replicate_portions", "replicate_native"}) {
        INFO(name);
        const std::string body = Method("ZCL_ERPL_REV_UTIL", name);
        const auto drop = body.find("|DROP TABLE IF EXISTS { iv_target }");
        const auto look = body.find("check_reload(");
        REQUIRE(drop != std::string::npos);
        REQUIRE(look != std::string::npos);
        CHECK(look < drop);
    }
    // Both calls of the server: the limit first, and the count only when there is one.
    const std::string check = Method("ZCL_ERPL_REV_UTIL", "check_reload");
    CHECK(Has(check, "'RELOAD_CHECK'"));
    CHECK(Has(check, "SELECT COUNT(*)"));
    // The stages of a cycle are empty before each run; their own commit looks at the rows.
    CHECK(Has(Method("ZCL_ERPL_REV_DELTA", "run_watermark"), "iv_allow_empty = abap_true"));
    CHECK(Has(Method("ZCL_ERPL_REV_DELTA", "run_snapshot"), "iv_allow_empty = abap_true"));
    CHECK(Has(Method("ZCL_ERPL_REV_CDC", "run"), "iv_allow_empty = abap_true"));
}

TEST_CASE("abap: triggers are dropped only after the server agreed", "[abap][cdc]") {
    const std::string body = Method("ZCL_ERPL_REV_CDC", "provision");
    const auto ask = body.find("iv_action = 'PROVISION'");
    REQUIRE(ask != std::string::npos);
    CHECK(ask < body.find("exec_native("));
    CHECK(Has(body, "iv_replace = abap_true"));
    CHECK(Has(Method("ZCL_ERPL_REV_CLIDRV", "execute"), "iv_key = 'replace'"));
}

TEST_CASE("abap: a parallel load knows a number column", "[abap]") {
    const std::string body = Method("ZCL_ERPL_REV_UTIL", "replicate_parallel");
    CHECK(Has(body, "is_number( "));
    CHECK(Has(body, "BETWEEN { lv_los } AND { lv_his }"));
    CHECK(Has(Method("ZCL_ERPL_REV_CLIDRV", "execute"), R"("part_numeric":true)"));
    CHECK(Has(Method("ZCL_ERPL_REV_CLIDRV", "execute"), R"("part_date":true)"));
    CHECK(Has(body, "'DATS'"));
}

TEST_CASE("abap: a mass run compares what it loaded with the source", "[abap][driver]") {
    const std::string body = Method("ZCL_ERPL_REV_CLIDRV", "execute");
    const auto from = body.find("WHEN 'mass_run'."), to = body.find("WHEN 'cdc_provision'.");
    REQUIRE(from < to);
    const std::string branch = body.substr(from, to - from);
    const auto load = branch.find("replicate_portions(");
    REQUIRE(load != std::string::npos);
    // Counted again afterwards: the source may have moved while the jobs ran.
    CHECK(branch.find("SELECT COUNT(*)", load) != std::string::npos);
    CHECK(branch.find("is not complete", load) != std::string::npos);
    CHECK(branch.find("ls_mr-rows_affected < ", load) != std::string::npos);
}

TEST_CASE("abap: the driver loads in parallel when it is asked to", "[abap][driver]") {
    const std::string body = Method("ZCL_ERPL_REV_CLIDRV", "execute");
    const auto from = body.find("WHEN 'replicate'."), to = body.find("WHEN 'sync_register'.");
    REQUIRE(from < to);
    const std::string branch = body.substr(from, to - from);
    for (const char *part : {"'parallel'", "'jobs'", "'part_col'", "pick_partition_col(",
                             "recommend_jobs(", "replicate_parallel("}) {
        INFO(part);
        CHECK(Has(branch, part));
    }
}

TEST_CASE("abap: the periodic job pauses a failing target too", "[abap][schedule]") {
    const std::string body = Method("ZCL_ERPL_REV_DELTA", "due");
    CHECK(Has(body, "fail_count"));
    CHECK(Has(body, "parked_until"));
    CHECK(Has(body, "'BLOCKED'"));
}

TEST_CASE("abap: a refused APE_FULL run leaves no subscription behind", "[abap][ape]") {
    const std::string body = Method("ZCL_ERPL_REV_APE", "run_full");
    const auto stop = body.find("stop_graph( lv_uuid )");
    const auto erase = body.find("erase_for_graph( lv_uuid )");
    REQUIRE(stop != std::string::npos);
    REQUIRE(erase != std::string::npos);
    CHECK(body.find("RETURN.", stop) > erase);
}

TEST_CASE("abap: a trigger target runs wherever a target is run", "[abap][cdc]") {
    // sync run, the periodic job and the daemon: all through this method, so the
    // lease keeps two of them from using one stage.
    const std::string run = Method("ZCL_ERPL_REV_DELTA", "run");
    const auto cdc = run.find("zcl_erpl_rev_cdc=>run(");
    REQUIRE(cdc != std::string::npos);
    CHECK(run.find("try_lease(") < cdc);
    CHECK_FALSE(Has(Source("Z_ERPL_REV_DAEMON"), "zcl_erpl_rev_cdc=>run("));
    // Setup creates and activates one object after the other.
    std::vector<std::string_view> order;
    for (const auto &a : erpl_rev::abap::ProductionAssets()) order.push_back(a.name);
    CHECK(std::find(order.begin(), order.end(), "ZCL_ERPL_REV_CDC") <
          std::find(order.begin(), order.end(), "ZCL_ERPL_REV_DELTA"));
}

TEST_CASE("abap: no delivered code calls a server asynchronously", "[abap][async]") {
    // SAP refuses STARTING NEW TASK at a registered external server, in a dialog
    // and in a background job. Each package paid for a refused call before it was sent.
    const std::regex async(R"(\bSTARTING\s+NEW\s+TASK\b|\bRECEIVE\s+RESULTS\b)", std::regex::icase);
    for (const auto &a : abap::ProductionAssets()) {
        INFO(a.name);
        CHECK_FALSE(std::regex_search(Code(a.text), async));
    }
    const std::string body = Method("ZCL_ERPL_REV_UTIL", "replicate");
    CHECK(Has(body, "ingest_bxml("));
    CHECK_FALSE(Has(body, "pipe_"));
}

// The replication engine came with S/4HANA. A class that names a type, a class or
// a table of it cannot be activated without it.
TEST_CASE("abap: only ZCL_ERPL_REV_APE names the replication engine", "[abap][ape][release]") {
    const std::regex engine(R"(\b(dhape|dhamb|dhbas|cl_dhape|if_dhape|i_apisforcloud|cl_dd_ddl_annotation)\w*)",
                            std::regex::icase);
    int own = 0;
    for (const auto &a : abap::ProductionAssets()) {
        // A name in a literal or in a message needs no such object.
        const std::string code = std::regex_replace(
            Code(a.text), std::regex(R"('[^'\n]*'|\|[^|\n]*\|)"), "''");
        INFO(a.name);
        if (a.name == "ZCL_ERPL_REV_APE") { own += std::regex_search(code, engine); continue; }
        std::smatch m;
        CHECK((std::regex_search(code, m, engine) ? m.str() : std::string()) == "");
        // A fixed name of the class would take every caller down with it.
        CHECK_FALSE(std::regex_search(code, std::regex(R"(\bzcl_erpl_rev_ape\b)", std::regex::icase)));
    }
    CHECK(own == 1);
}

TEST_CASE("abap: the delta class calls the engine class by name, and only with an engine",
          "[abap][ape][release]") {
    const std::string delta = Source("ZCL_ERPL_REV_DELTA");
    CHECK(Has(delta, "c_ape TYPE string VALUE 'ZCL_ERPL_REV_APE'"));
    for (const char *name : {"register", "run", "drop"}) {
        INFO(name);
        const std::string body = Method("ZCL_ERPL_REV_DELTA", name);
        const auto call = body.find("(c_ape)=>");
        REQUIRE(call != std::string::npos);
        const auto asks = body.find("ape_missing( )");
        REQUIRE(asks != std::string::npos);
        CHECK(asks < call);
        CHECK(body.find("cx_sy_dyn_call_error", call) != std::string::npos);
    }
    // With an engine but no class, the subscription would stay in SAP for nobody.
    CHECK(Has(Method("ZCL_ERPL_REV_DELTA", "drop"), "drop refused, its subscription"));
    const std::string missing = Method("ZCL_ERPL_REV_DELTA", "ape_missing");
    CHECK(Has(missing, "FROM tfdir"));
    CHECK(Has(missing, "no APE/DHAPE engine"));
    std::vector<std::string_view> order;
    for (const auto &a : abap::ProductionAssets()) order.push_back(a.name);
    // It uses the types of the delta class.
    CHECK(std::find(order.begin(), order.end(), "ZCL_ERPL_REV_DELTA") <
          std::find(order.begin(), order.end(), "ZCL_ERPL_REV_APE"));
}

TEST_CASE("abap: no statement needs a release after 7.40", "[abap][release]") {
    // PCRE came with 7.55, in FIND and REPLACE as well as in the string functions.
    const std::regex pcre(R"(\bPCRE\b|\bpcre\s*=)");
    for (const auto &a : abap::ProductionAssets()) {
        INFO(a.name);
        std::istringstream in(Code(a.text));
        for (std::string line; std::getline(in, line);)
            if (std::regex_search(line, pcre)) CHECK(line == "");
    }
}
