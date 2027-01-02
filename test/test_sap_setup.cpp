// Tests for the pure half of `erpl-rev setup`: the planner and the handout.
//
// The planner is the piece that decides what to write into a customer's SAP
// system, so every branch of it is worth pinning down here rather than
// discovering against a live system. Both functions are deliberately free of
// I/O -- they take a Diagnosis and produce a decision -- which is what makes
// this testable at all.
#include <algorithm>
#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <sstream>

#include "abap_assets.hpp"
#include "abap_skeletons.hpp"
#include "adt.hpp"
#include "json_util.hpp"
#include "sap_setup.hpp"
#include "temp_path.hpp"

using namespace erpl_rev::setup;
using Catch::Matchers::ContainsSubstring;

namespace {

Options DefaultOptions() {
    Options o;
    o.host = "sap.example.com";
    o.port = "50000";
    o.client = "001";
    o.user = "ERPLREV";
    o.program_id = "ERPL_REV";
    o.gwhost = "sap.example.com";
    o.gwserv = "sapgw00";
    return o;
}

// A system where everything already works.
Diagnosis HealthyDiagnosis() {
    Diagnosis d;
    d.have_uvx = true;
    d.adt_reachable = true;
    d.objects_present = true;
    d.probe_present = true;
    d.destination_ok = true;
    d.gateway_reachable = true;
    d.lists_servers = true;
    d.functions = 10;
    return d;
}

bool HasStepContaining(const Plan &p, const std::string &needle) {
    for (const auto &s : p.manual_steps)
        if (s.find(needle) != std::string::npos) return true;
    return false;
}

} // namespace

TEST_CASE("a bare system gets the full deployment", "[setup]") {
    Diagnosis d;   // nothing present
    d.have_uvx = true;
    d.adt_reachable = true;
    const Plan p = MakePlan(d, DefaultOptions());

    CHECK(p.deploy_objects);
    CHECK(p.create_function_group);
    CHECK(p.run_mkfm);
    CHECK(p.run_setup_class);
    CHECK_FALSE(p.nothing_to_do);
}

TEST_CASE("a working system plans no writes at all", "[setup]") {
    const Plan p = MakePlan(HealthyDiagnosis(), DefaultOptions());

    CHECK(p.nothing_to_do);
    CHECK_FALSE(p.deploy_objects);
    CHECK_FALSE(p.run_mkfm);
    CHECK_FALSE(p.run_setup_class);
    // Idempotence is the property that matters: re-running setup against a
    // healthy system must not touch it.
}

TEST_CASE("objects present but round trip broken is repaired, not redeployed", "[setup]") {
    Diagnosis d = HealthyDiagnosis();
    d.destination_ok = false;
    const Plan p = MakePlan(d, DefaultOptions());

    CHECK_FALSE(p.deploy_objects);   // sources are fine; do not rewrite them
    CHECK(p.run_setup_class);        // the destination is what is missing
    CHECK(p.run_mkfm);
}

TEST_CASE("a missing probe class forces a deployment even when other objects exist", "[setup]") {
    // Regression: checking one representative object made a system deployed
    // before ZCL_ERPL_REV_DIAG existed look complete, so setup would plan to
    // prove a round trip using a class it had never deployed.
    Diagnosis d = HealthyDiagnosis();
    d.probe_present = d.lists_servers = false;   // a missing probe lists nothing
    d.missing = {"ZCL_ERPL_REV_DIAG"};
    d.destination_ok = false;
    const Plan p = MakePlan(d, DefaultOptions());

    CHECK(p.deploy_objects);
    // And nothing else yet: what is missing is not known without the new probe.
    CHECK(p.ask_again);
    CHECK_FALSE(p.create_function_group);
    CHECK_FALSE(p.run_mkfm);
    CHECK_FALSE(p.run_setup_class);
}

TEST_CASE("package selection follows STMS, and --package overrides it", "[setup]") {
    Diagnosis d;
    d.have_uvx = true;
    d.adt_reachable = true;

    SECTION("no transport routes: $TMP, with the reaping warning") {
        d.stms_available = false;
        const Plan p = MakePlan(d, DefaultOptions());
        CHECK(p.target_package == "$TMP");
        CHECK_FALSE(p.needs_transport);
        CHECK(HasStepContaining(p, "non-transportable"));
    }

    SECTION("transport routes exist: a real package") {
        d.stms_available = true;
        const Plan p = MakePlan(d, DefaultOptions());
        CHECK(p.target_package == "ZERPL_CORE");
        CHECK(p.needs_transport);
        CHECK_FALSE(HasStepContaining(p, "non-transportable"));
    }

    SECTION("an explicit --package wins over the diagnosis") {
        d.stms_available = false;
        Options o = DefaultOptions();
        o.package = "ZCUSTOM";
        o.package_set = true;
        const Plan p = MakePlan(d, o);
        CHECK(p.target_package == "ZCUSTOM");
        CHECK(p.needs_transport);
    }
}

// Verified against the A4H trial before this was written: creating a class in a
// transportable package with no --transport answers HTTP 500 -- *after* creating
// the object and recording it on a request SAP invented, which then holds the
// name so the retry fails too. None of that is visible in the error. Refusing
// beforehand is the only way the operator learns what is actually wrong.
TEST_CASE("a transportable package without a request is refused, not attempted", "[setup]") {
    Diagnosis d;
    d.have_uvx = true;
    d.adt_reachable = true;

    SECTION("transportable package, no transport: blocked") {
        Options o = DefaultOptions();
        o.package = "ZERPL_CORE";
        o.package_set = true;
        const Plan p = MakePlan(d, o);
        CHECK(p.needs_transport);
        CHECK(p.transport.empty());
        CHECK_FALSE(p.blocked.empty());
        CHECK_THAT(p.blocked, Catch::Matchers::ContainsSubstring("--transport"));
        CHECK_THAT(p.blocked, Catch::Matchers::ContainsSubstring("ZERPL_CORE"));
    }

    SECTION("transportable package with a request: allowed, and carried") {
        Options o = DefaultOptions();
        o.package = "ZERPL_CORE";
        o.package_set = true;
        o.transport = "A4HK900160";
        o.transport_set = true;
        const Plan p = MakePlan(d, o);
        CHECK(p.blocked.empty());
        CHECK(p.transport == "A4HK900160");
    }

    SECTION("$TMP with a request: blocked, because local objects never transport") {
        Options o = DefaultOptions();
        o.package = "$TMP";
        o.package_set = true;
        o.transport = "A4HK900160";
        o.transport_set = true;
        const Plan p = MakePlan(d, o);
        CHECK_FALSE(p.needs_transport);
        CHECK_FALSE(p.blocked.empty());
        CHECK_THAT(p.blocked, Catch::Matchers::ContainsSubstring("A4HK900160"));
    }

    SECTION("the default path is untouched: $TMP, no request, not blocked") {
        const Plan p = MakePlan(d, DefaultOptions());
        CHECK(p.target_package == "$TMP");
        CHECK(p.blocked.empty());
    }
}

TEST_CASE("an unreachable gateway is called out as a blocker", "[setup]") {
    Diagnosis d = HealthyDiagnosis();
    d.gateway_reachable = false;
    d.destination_ok = false;
    const Plan p = MakePlan(d, DefaultOptions());

    CHECK(HasStepContaining(p, "gateway reachable"));
    CHECK(HasStepContaining(p, "sapgw00"));
}

TEST_CASE("the reginfo and RFC-user steps are always handed over", "[setup]") {
    // These two cannot be done over ADT at all, so they must appear even for a
    // system that otherwise needs nothing -- the Basis team still has to have
    // done them, and setup has no way to check.
    const Plan p = MakePlan(HealthyDiagnosis(), DefaultOptions());
    CHECK(HasStepContaining(p, "reginfo"));
    CHECK(HasStepContaining(p, "RFC communication user"));
}

TEST_CASE("the handout is filled in for the system that was diagnosed", "[setup]") {
    Options o = DefaultOptions();
    o.program_id = "ERPL_PROD";
    o.gwserv = "sapgw42";
    const std::string h = RenderBasisHandout(HealthyDiagnosis(), o, "ingest01.corp");

    // The whole point is that nothing is left for the reader to compose.
    CHECK_THAT(h, ContainsSubstring("TP=ERPL_PROD"));
    CHECK_THAT(h, ContainsSubstring("HOST=ingest01.corp"));
    CHECK_THAT(h, ContainsSubstring("sapgw42"));
    CHECK_THAT(h, ContainsSubstring("sap.example.com:50000"));
    CHECK_THAT(h, ContainsSubstring("D TP=*"));      // the deny line, or the ACL is moot
    CHECK_THAT(h, ContainsSubstring("RFC_NAME=ZERPL_REV"));
    CHECK_THAT(h, ContainsSubstring("restart"));     // acl_mode needs one; say so
}

TEST_CASE("the handout names the right each load needs for its source", "[setup]") {
    const std::string h = RenderBasisHandout(HealthyDiagnosis(), DefaultOptions(), "ingest01.corp");
    CHECK_THAT(h, ContainsSubstring("S_TABU_NAM: ACTVT=03") && ContainsSubstring("S_TABU_DIS: ACTVT=03") &&
                      ContainsSubstring("the user of the periodic"));
}

TEST_CASE("the handout reports failures rather than claiming success", "[setup]") {
    Diagnosis d = HealthyDiagnosis();
    d.destination_ok = false;
    Check c;
    c.id = "sap.roundtrip";
    c.title = "destination ERPL_REV answers (round trip)";
    c.detail = "subrc=2 CM_ALLOCATE_FAILURE_RETRY";
    c.status = Status::Fail;
    d.checks.push_back(c);

    const std::string h = RenderBasisHandout(d, DefaultOptions(), "ingest01.corp");
    CHECK_THAT(h, ContainsSubstring("CM_ALLOCATE_FAILURE_RETRY"));
}

// ---------------------------------------------------------------------------
// Classrun outcome parsing. Both ABAP classes exit 0 whatever happens, so these
// two functions are the only thing standing between a failed deployment and
// setup reporting success. The strings below are verbatim from a live A4H run.
// ---------------------------------------------------------------------------

TEST_CASE("a good ZCL_ERPL_REV_SETUP run is recognised", "[setup]") {
    const std::string out =
        "setup subrc=0 opts=[H=%%RFCSERVER%%,g=sapgw00,N=ERPL_REV,Y=2,h=2,y=-2,z=-2,W=Y,]";
    std::string why;
    CHECK(SetupClassSucceeded(out, "ERPL_REV", "sapgw00", why));
    CHECK(why.empty());
}

TEST_CASE("ZCL_ERPL_REV_SETUP failures are not mistaken for success", "[setup]") {
    std::string why;

    SECTION("the destination was never written") {
        // RFC_MODIFY_TCPIP_DESTINATION failed; EXCEPTIONS OTHERS = 9 swallowed it
        // and the class still exited 0.
        CHECK_FALSE(SetupClassSucceeded("setup subrc=4 opts=[]", "ERPL_REV", "sapgw00", why));
        CHECK_THAT(why, ContainsSubstring("RFCDES"));
    }
    SECTION("created in Start mode instead of registration mode") {
        CHECK_FALSE(SetupClassSucceeded(
            "setup subrc=0 opts=[g=sapgw00,N=ERPL_REV,]", "ERPL_REV", "sapgw00", why));
        CHECK_THAT(why, ContainsSubstring("registration mode"));
    }
    SECTION("gateway service does not match this instance") {
        // The shipped ABAP says sapgw00; on instance 42 that silently produces a
        // destination nothing ever connects to.
        CHECK_FALSE(SetupClassSucceeded(
            "setup subrc=0 opts=[H=%%RFCSERVER%%,g=sapgw00,N=ERPL_REV,]",
            "ERPL_REV", "sapgw42", why));
        CHECK_THAT(why, ContainsSubstring("sapgw42"));
    }
    SECTION("wrong program id") {
        CHECK_FALSE(SetupClassSucceeded(
            "setup subrc=0 opts=[H=%%RFCSERVER%%,g=sapgw00,N=OTHER,]",
            "ERPL_REV", "sapgw00", why));
    }
    SECTION("short dump: no result line at all") {
        CHECK_FALSE(SetupClassSucceeded("Internal Server Error", "ERPL_REV", "sapgw00", why));
        CHECK_THAT(why, ContainsSubstring("short dump"));
    }
}

TEST_CASE("MKFM is judged by TFDIR, not by the insert return code", "[setup]") {
    std::string out;
    // Driven by the contract rather than a fourth copy of the name list, so
    // adding an FM does not silently leave this test asserting the old set.
    const auto names = FunctionModuleNames();
    const auto total = std::to_string(names.size());
    // subrc=3 is "already exists" -- a perfectly good outcome on a re-run.
    for (const auto &n : names) {
        out += std::string(n) + " insert subrc=3 [FL/050] already exists\n";
        out += std::string(n) + " tfdir subrc=0 fmode=R\n";
    }
    std::string why;
    CHECK(MkfmSucceeded(out, FunctionModuleNames(), why));

    SECTION("a module that exists but is not remote-enabled does not count") {
        // fmode blank: callable in ABAP, invisible over RFC.
        auto broken = out;
        const auto p = broken.find("Z_DUCKDB_CLOSE tfdir subrc=0 fmode=R");
        broken.replace(p, 36, "Z_DUCKDB_CLOSE tfdir subrc=0 fmode= ");
        CHECK_FALSE(MkfmSucceeded(broken, FunctionModuleNames(), why));
        CHECK_THAT(why, ContainsSubstring(std::to_string(names.size() - 1) + " of " + total));
    }
    SECTION("invalid_function_pool: nothing was created, class still exited 0") {
        CHECK_FALSE(MkfmSucceeded("Z_DUCKDB_QUERY insert subrc=4 invalid_function_pool\n",
                                  FunctionModuleNames(), why));
    }
}


// ---------------------------------------------------------------------------
// False-pass regressions. Every input below was accepted by the first version
// of these parsers, which matched loose substrings anywhere in the output and
// counted anonymous fragments. A parser that decides whether a customer's ERP
// was configured correctly has to be exact.
// ---------------------------------------------------------------------------

TEST_CASE("RFCDES options are matched as exact tokens, not prefixes", "[setup]") {
    std::string why;

    SECTION("a longer PROGRAM_ID must not satisfy a shorter one") {
        CHECK_FALSE(SetupClassSucceeded(
            "setup subrc=0 opts=[H=%%RFCSERVER%%,g=sapgw00,N=ERPL_REV2,]",
            "ERPL_REV", "sapgw00", why));
    }
    SECTION("a longer gateway service must not satisfy a shorter one") {
        // Expecting sapgw0 on a destination pointing at sapgw00 is a real
        // mismatch: instance 0 is not instance 00's gateway.
        CHECK_FALSE(SetupClassSucceeded(
            "setup subrc=0 opts=[H=%%RFCSERVER%%,g=sapgw00,N=ERPL_REV,]",
            "ERPL_REV", "sapgw0", why));
    }
    SECTION("values echoed elsewhere in the output do not count") {
        // The destination is empty; the expected values appear only in a
        // diagnostic line. Reading them from anywhere would report success on a
        // system with no usable destination at all.
        CHECK_FALSE(SetupClassSucceeded(
            "setup subrc=0 opts=[]\n"
            "debug: H=%%RFCSERVER%% N=ERPL_REV g=sapgw00\n",
            "ERPL_REV", "sapgw00", why));
    }
}

TEST_CASE("MKFM lines are bound to module names", "[setup]") {
    // One module reporting eight times is not eight modules.
    std::string out;
    for (int i = 0; i < 8; i++) out += "Z_DUCKDB_QUERY tfdir subrc=0 fmode=R\n";
    std::string why;
    CHECK_FALSE(MkfmSucceeded(out, FunctionModuleNames(), why));
    CHECK_THAT(why, ContainsSubstring("Z_DUCKDB_CLOSE"));   // names what is absent
}

// ---------------------------------------------------------------------------
// S_DEVELOP. setup creates and activates ABAP, and sync/replicate generate a
// temporary class, so both need a developer authorisation that a production
// service user normally does not have. Getting this verdict wrong either
// blocks a capable user or lets setup fail halfway through a deploy.
// ---------------------------------------------------------------------------

TEST_CASE("the S_DEVELOP verdict is read from the probe", "[setup]") {
    // subrc 0 from AUTHORITY-CHECK means granted.
    CHECK(DevelopAuthFromProbe("s_develop create=0 change=0 user=DEVELOPER") == Status::Ok);

    SECTION("create refused") {
        CHECK(DevelopAuthFromProbe("s_develop create=4 change=0 user=SVC") == Status::Fail);
    }
    SECTION("change refused") {
        CHECK(DevelopAuthFromProbe("s_develop create=0 change=4 user=SVC") == Status::Fail);
    }
    SECTION("both refused") {
        CHECK(DevelopAuthFromProbe("s_develop create=4 change=4 user=SVC") == Status::Fail);
    }
    SECTION("an older probe that does not report it is Unknown, not Ok") {
        // Silence must never read as permission: a probe deployed before this
        // check existed says nothing, and guessing Ok would let setup start
        // writing and fail partway.
        CHECK(DevelopAuthFromProbe("subrc=0\nmsg=[]\necho=[hi]") == Status::Unknown);
        CHECK(DevelopAuthFromProbe("") == Status::Unknown);
    }
    SECTION("the marker is only honoured at the start of a line") {
        CHECK(DevelopAuthFromProbe("note: s_develop create=0 change=0") == Status::Unknown);
    }
}

// ---------------------------------------------------------------------------
// The handout under a tunnel
//
// reginfo's HOST= is matched against the source address the GATEWAY observes. With
// a tunnel that is the exit node, not this machine, so printing a gethostname()
// value as if it were authoritative generates a line that refuses the registration
// -- and the usual field fix for a refused registration is the wildcard the deny
// line exists to prevent. Better to say where the real value comes from.
// ---------------------------------------------------------------------------

TEST_CASE("without a tunnel the handout still names this host", "[setup]") {
    Options o = DefaultOptions();
    const std::string h = RenderBasisHandout(HealthyDiagnosis(), o, "ingest01.corp");
    CHECK_THAT(h, ContainsSubstring("HOST=ingest01.corp"));
    CHECK_THAT(h, ContainsSubstring("`HOST` is the machine erpl-rev runs on."));
}

TEST_CASE("under a tunnel the handout refuses to guess HOST=", "[setup]") {
    Options o = DefaultOptions();
    o.tunnel_secret = "sap";
    const std::string h = RenderBasisHandout(HealthyDiagnosis(), o, "ingest01.corp");

    // The inferred hostname must not appear as the ACL value at all.
    CHECK_THAT(h, !ContainsSubstring("HOST=ingest01.corp"));
    CHECK_THAT(h, ContainsSubstring("HOST=<see below>"));
    // ... and the reader is told where to get it, and warned off the wildcard.
    CHECK_THAT(h, ContainsSubstring("SMGW"));
    CHECK_THAT(h, ContainsSubstring("wildcard"));
    CHECK_THAT(h, ContainsSubstring("sap"));          // names the tunnel secret
    // ACCESS/CANCEL still name the real gateway, not the forward's local end.
    CHECK_THAT(h, ContainsSubstring("ACCESS=sap.example.com"));
}

TEST_CASE("an explicit --program-id re-renders the setup class on a healthy system",
          "[setup]") {
    // The program id is baked into ZCL_ERPL_REV_SETUP at deploy time. On a
    // healthy system whose objects were deployed under another id, setup
    // would otherwise re-run the stale class, which re-asserts the old id
    // and fails the destination check against the requested one.
    Diagnosis d = HealthyDiagnosis();
    Options o = DefaultOptions();
    o.program_id = "UXAGY";
    o.program_set = true;
    const Plan p = MakePlan(d, o);

    CHECK(p.refresh_setup_class);
    CHECK(p.run_setup_class);       // the fresh class, not the stale one
    CHECK_FALSE(p.deploy_objects);  // the sources are fine; only the id is stale
    CHECK_FALSE(p.nothing_to_do);
}

// ---------------------------------------------------------------------------
// A second server at the same SAP system: `setup --destination`.
// ---------------------------------------------------------------------------

namespace {

Options SecondOptions() {
    Options o = DefaultOptions();
    o.destination = o.program_id = "ERPL_REV_QA";
    return o;
}

std::string ServerLine(const std::string &name, int rc = 0, const std::string &says = "",
                       bool two = false, const std::string &pid = "",
                       const std::string &gw = "sapgw00") {
    return "server=" + name + " rc=" + std::to_string(rc) + " id=1a2b3c4d says=" +
           (says.empty() ? name : says) + " two=" + (two ? "1" : "0") +
           " opts=[H=%%RFCSERVER%%,g=" + gw + ",N=" + (pid.empty() ? name : pid) + ",Y=2]\n";
}

std::string Probe(const std::string &lines, int count, int functions = 10) {
    return "subrc=0\necho=[hi] resp=[PONG from erpl-rev: hi]\ns_develop create=0 change=0 user=X\n"
           "destinations count=" + std::to_string(count) + "\nfunctions count=" +
           std::to_string(functions) + "\n" + lines;
}

// A complete system with the server ERPL_REV.
Diagnosis Seen(const std::string &output, const std::string &destination) {
    Diagnosis d = HealthyDiagnosis();
    d.probe_present = d.destination_ok = false;
    ReadProbe(output, destination, d);
    return d;
}

} // namespace

TEST_CASE("the probe's output: old form, new form, two servers, silent other", "[setup][destination]") {
    const Diagnosis old = Seen("subrc=0\nresp=[PONG from erpl-rev: hi]\n", "ERPL_REV");
    CHECK(old.probe_present);
    CHECK(old.destination_ok);
    CHECK_FALSE(old.lists_servers);

    const Diagnosis d = Seen(Probe(ServerLine("ERPL_REV") + ServerLine("ERPL_REV_QA", 2), 2),
                             "ERPL_REV");
    CHECK(d.lists_servers);
    CHECK(d.destination_ok);
    CHECK(d.functions == 10);
    REQUIRE(d.servers.size() == 2);
    CHECK(d.servers[1].name == "ERPL_REV_QA");
    CHECK(d.servers[1].rc == 2);
    CHECK_THAT(d.servers[1].opts, ContainsSubstring("N=ERPL_REV_QA"));

    CHECK_FALSE(Seen(Probe(ServerLine("ERPL_REV_QA", 2), 1), "ERPL_REV_QA").destination_ok);
    CHECK_FALSE(Seen(Probe(ServerLine("ERPL_REV_QA", 0, "ERPL_REV"), 1), "ERPL_REV_QA").destination_ok);
    CHECK(Seen(Probe(ServerLine("ERPL_REV", 0, "-", true), 1), "ERPL_REV").servers[0].two);
    // No destination ERPL_REV at all: the probe is there all the same.
    const Diagnosis gone = Seen("msg=[destination ERPL_REV does not exist]\n" +
                                    Probe(ServerLine("ERPL_REV_QA"), 1).substr(8),
                                "ERPL_REV_QA");
    CHECK(gone.probe_present);
}

TEST_CASE("setup of a second server creates its destination and nothing else", "[setup][destination]") {
    const Plan p = MakePlan(Seen(Probe(ServerLine("ERPL_REV"), 1), "ERPL_REV_QA"), SecondOptions());
    CHECK(p.blocked.empty());
    CHECK(p.create_destination);
    CHECK_FALSE(p.deploy_objects);
    CHECK_FALSE(p.create_function_group);
    CHECK_FALSE(p.run_mkfm);
    CHECK_FALSE(p.run_setup_class);
    CHECK_FALSE(p.refresh_setup_class);
    CHECK(HasStepContaining(p, "erpl-rev-basis-handout-ERPL_REV_QA.md"));

    // It is there with the same values: nothing to do.
    const auto both = Probe(ServerLine("ERPL_REV") + ServerLine("ERPL_REV_QA"), 2);
    CHECK(MakePlan(Seen(both, "ERPL_REV_QA"), SecondOptions()).nothing_to_do);

    // With other values: stop and show them, unless asked to change them.
    const auto other = Probe(ServerLine("ERPL_REV_QA", 0, "", false, "OTHER"), 1);
    Options o = SecondOptions();
    CHECK_THAT(MakePlan(Seen(other, "ERPL_REV_QA"), o).blocked, ContainsSubstring("N=OTHER"));
    o.program_set = true;
    CHECK(MakePlan(Seen(other, "ERPL_REV_QA"), o).create_destination);

    // Older ABAP is shared with ERPL_REV: not upgraded on the way.
    const Plan old = MakePlan(Seen("resp=[PONG from erpl-rev: hi]\n", "ERPL_REV_QA"), SecondOptions());
    CHECK_THAT(old.blocked, ContainsSubstring("erpl-rev setup"));

    // A bare system: everything, but never the setup class of ERPL_REV.
    Diagnosis bare;
    bare.have_uvx = bare.adt_reachable = true;
    const Plan all = MakePlan(bare, SecondOptions());
    CHECK(all.deploy_objects);
    CHECK(all.run_mkfm);
    CHECK(all.create_destination);
    CHECK_FALSE(all.run_setup_class);
}

TEST_CASE("plain setup gives older ABAP the objects first and then asks it", "[setup][destination]") {
    // Working or not, and also when the probe failed: nothing but the objects.
    for (const std::string answer : {"resp=[PONG from erpl-rev: hi]\n",
                                     "msg=[partner not reached]\n", "HTTP 500 Internal Error\n"}) {
        INFO(answer);
        Options o = DefaultOptions();
        for (const bool given : {false, true}) {
            o.program_set = given;
            Diagnosis d = Seen(answer, "ERPL_REV");
            d.differ = {"ZCL_ERPL_REV_DIAG"};
            const Plan p = MakePlan(d, o);
            CHECK(p.deploy_objects);
            CHECK(p.ask_again);
            CHECK_FALSE(p.create_function_group);
            CHECK_FALSE(p.run_mkfm);
            CHECK_FALSE(p.run_setup_class);
            CHECK_FALSE(p.nothing_to_do);
        }
    }
    const Plan now = MakePlan(Seen(Probe(ServerLine("ERPL_REV"), 1), "ERPL_REV"), DefaultOptions());
    CHECK(now.nothing_to_do);
    CHECK_FALSE(now.ask_again);
}

TEST_CASE("plain setup changes an existing ERPL_REV only when asked", "[setup][destination]") {
    auto plan = [](const std::string &lines, int count, int functions, const Options &o) {
        return MakePlan(Seen(Probe(lines, count, functions), "ERPL_REV"), o);
    };
    // There, in registration mode, but silent: no setup class. MKFM only when
    // no other server is there, or modules are missing.
    const auto silent = ServerLine("ERPL_REV", 2);
    const auto two = silent + ServerLine("ERPL_REV_QA");
    CHECK_FALSE(plan(silent, 1, 10, DefaultOptions()).run_setup_class);
    CHECK(plan(silent, 1, 10, DefaultOptions()).run_mkfm);
    CHECK_FALSE(plan(two, 2, 10, DefaultOptions()).run_setup_class);
    CHECK_FALSE(plan(two, 2, 10, DefaultOptions()).run_mkfm);
    CHECK(plan(two, 2, 9, DefaultOptions()).run_mkfm);
    // Not there: the setup class creates it.
    CHECK(plan(ServerLine("ERPL_REV_QA"), 1, 10, DefaultOptions()).run_setup_class);
    // Given values are written, whether the server answers or not.
    for (const auto &lines : {silent, ServerLine("ERPL_REV")}) {
        Options o = DefaultOptions();
        o.gwserv_set = true;
        const Plan p = plan(lines, 1, 10, o);
        CHECK(p.refresh_setup_class);
        CHECK(p.run_setup_class);
    }
    // Everything answers but modules are missing.
    const Plan some = plan(ServerLine("ERPL_REV"), 1, 9, DefaultOptions());
    CHECK(some.create_function_group);
    CHECK(some.run_mkfm);
    CHECK_FALSE(some.run_setup_class);
    // Other values than the resolved ones are shown, not changed.
    const Plan other = plan(ServerLine("ERPL_REV", 0, "", false, "MINE", "sapgw42"), 1, 10,
                            DefaultOptions());
    CHECK(other.nothing_to_do);
    CHECK(HasStepContaining(other, "program id MINE, gateway service sapgw42"));
    CHECK(HasStepContaining(other, "only with --program-id or --gwserv"));
    CHECK_FALSE(HasStepContaining(plan(ServerLine("ERPL_REV"), 1, 10, DefaultOptions()),
                                  "only with --program-id"));
}

TEST_CASE("the handout of a second server keeps the other lines", "[setup][destination]") {
    const Diagnosis d = Seen(Probe(ServerLine("ERPL_REV") + ServerLine("ERPL_REV_QA"), 2),
                             "ERPL_REV_QA");
    const std::string h = RenderBasisHandout(d, SecondOptions(), "ingest01.corp");
    CHECK_THAT(h, ContainsSubstring("P TP=ERPL_REV_QA HOST=ingest01.corp") &&
                      ContainsSubstring("`ERPL_REV_QA`") &&
                      ContainsSubstring("lines of the other servers stay") &&
                      ContainsSubstring("`ERPL_REV` (destination ERPL_REV)") &&
                      ContainsSubstring("before `D TP=*`"));
    CHECK(HandoutName("ERPL_REV_QA") == "erpl-rev-basis-handout-ERPL_REV_QA.md");
    CHECK(HandoutName("ERPL_REV") == "erpl-rev-basis-handout.md");
}

TEST_CASE("the class that creates one destination", "[setup][destination]") {
    const std::string s = erpl_rev::abapgen::RenderDestination("ERPL_REV_QA", "ERPL_REV_QA",
                                                               "sapgw42", "0123456789");
    CHECK_THAT(s, ContainsSubstring("CLASS ZCL_ERPL_REV_CLI_E0123456789 DEFINITION") &&
                      ContainsSubstring("destination = 'ERPL_REV_QA' action = 'I'") &&
                      ContainsSubstring("program = 'ERPL_REV_QA' gwservice = 'sapgw42'") &&
                      ContainsSubstring("setup subrc="));
    CHECK(s.find("'ERPL_REV'") == std::string::npos);
}

TEST_CASE("the probe compares the name for ERPL_REV too", "[setup][destination]") {
    CHECK_FALSE(Seen(Probe(ServerLine("ERPL_REV", 0, "ERPL_REV_QA"), 1), "ERPL_REV").destination_ok);
    CHECK(Seen(Probe(ServerLine("ERPL_REV", 0, "-"), 1), "ERPL_REV").destination_ok);
    // An older probe lists nothing: the answer is all there is.
    CHECK(Seen("resp=[PONG from erpl-rev: hi]\n", "ERPL_REV").destination_ok);
}

TEST_CASE("a program id that another destination has is refused", "[setup][destination]") {
    const auto two = Probe(ServerLine("ERPL_REV") + ServerLine("ERPL_REV_QA"), 2);
    Options o = DefaultOptions();
    o.program_id = "ERPL_REV_QA";
    o.program_set = true;
    CHECK_THAT(MakePlan(Seen(two, "ERPL_REV"), o).blocked, ContainsSubstring("ERPL_REV_QA"));

    Options second = SecondOptions();
    second.destination = "ERPL_REV_T2";
    second.program_id = "MINE";
    second.program_set = true;
    const auto mine = Probe(ServerLine("ERPL_REV", 0, "", false, "MINE"), 1);
    CHECK_THAT(MakePlan(Seen(mine, "ERPL_REV_T2"), second).blocked,
               ContainsSubstring("destination ERPL_REV "));
    // Without --program-id nothing changes for what is there already.
    CHECK(MakePlan(Seen(two, "ERPL_REV"), DefaultOptions()).blocked.empty());
}

// ERPL_REV_PROGRAM_ID or the config file give the value: program_set stays false.
TEST_CASE("a taken program id is refused wherever it comes from", "[setup][destination]") {
    const auto two = Probe(ServerLine("ERPL_REV") + ServerLine("ERPL_REV_QA"), 2);
    Options o = DefaultOptions();
    o.program_id = "ERPL_REV_QA";
    o.gwserv_set = true;   // rewrites ERPL_REV
    CHECK_THAT(MakePlan(Seen(two, "ERPL_REV"), o).blocked, ContainsSubstring("ERPL_REV_QA"));
    o.gwserv_set = false;  // creates ERPL_REV
    const auto other = Probe(ServerLine("ERPL_REV_QA"), 1);
    CHECK_THAT(MakePlan(Seen(other, "ERPL_REV"), o).blocked, ContainsSubstring("ERPL_REV_QA"));
    // Nothing is written: an ERPL_REV that is there stays, and nothing stops.
    CHECK(MakePlan(Seen(two, "ERPL_REV"), o).blocked.empty());
}

// ---------------------------------------------------------------------------
// Upgrades: the objects in SAP against the ones in the program.
// ---------------------------------------------------------------------------

namespace {

std::string Text(const char *name) { return std::string(erpl_rev::abap::Find(name)->text); }

std::string With(std::string s, const std::string &from, const std::string &to) {
    const auto at = s.find(from);
    REQUIRE(at != std::string::npos);
    return s.replace(at, from.size(), to);
}

// A complete and working system whose objects were written by `release`.
Diagnosis Upgradable(std::vector<std::string> differ, const std::string &release = "") {
    Diagnosis d = Seen(Probe(ServerLine("ERPL_REV"), 1), "ERPL_REV");
    d.differ = std::move(differ);
    d.release = release;
    return d;
}

Options Release(const std::string &v, Options o = DefaultOptions()) {
    o.version = v;
    return o;
}

using Names = std::vector<std::string>;

} // namespace

TEST_CASE("the same source: line ends and rendered values do not count", "[setup][upgrade]") {
    const std::string util = Text("ZCL_ERPL_REV_UTIL");
    std::string crlf;
    for (char c : util) crlf += c == '\n' ? std::string("  \r\n") : std::string(1, c);
    CHECK(SameSource("ZCL_ERPL_REV_UTIL", util, crlf + "\r\n\r\n"));
    CHECK_FALSE(SameSource("ZCL_ERPL_REV_UTIL", util, util + "\" one more line\n"));
    CHECK_FALSE(SameSource("ZCL_ERPL_REV_UTIL", util, With(util, "CLASS", " CLASS")));

    const std::string setup = Text("ZCL_ERPL_REV_SETUP");
    const std::string other = With(With(setup, "program = 'ERPL_REV'", "program = 'MINE'"),
                                   "'sapgw00'", "'sapgw42'");
    CHECK(SameSource("ZCL_ERPL_REV_SETUP", setup, other));
    CHECK_FALSE(SameSource("ZCL_ERPL_REV_SETUP", setup,
                           With(other, "method = 'R'", "method = 'S'")));

    const std::string diag = Text("ZCL_ERPL_REV_DIAG");
    CHECK(SameSource("ZCL_ERPL_REV_DIAG", diag,
                     With(diag, "abap version=unknown", "abap version=2026.12.29")));
    // A class without the line is from before.
    CHECK_FALSE(SameSource("ZCL_ERPL_REV_DIAG", diag,
                           With(diag, "out->write( |abap version=unknown| ).", "")));
}

TEST_CASE("the raw probe claims no release", "[setup][upgrade]") {
    const std::string diag = Text("ZCL_ERPL_REV_DIAG");
    CHECK_THAT(diag, ContainsSubstring("out->write( |abap version=unknown| )."));
    CHECK(ReleaseOf(diag).empty());
    CHECK(ReleaseOf(With(diag, "version=unknown", "version=2026.9.26.1")) == "2026.9.26.1");
    CHECK(ReleaseOf("").empty());
}

TEST_CASE("setup writes only what differs or is missing, in asset order", "[setup][upgrade]") {
    Diagnosis d = Upgradable({"ZCL_ERPL_REV_CDC", "ZCL_ERPL_REV_UTIL"});
    d.missing = {"ZCL_ERPL_REV_DELTA"};
    const Plan p = MakePlan(d, DefaultOptions());
    CHECK(p.blocked.empty());
    CHECK(p.deploy_objects);
    CHECK(p.objects == Names{"ZCL_ERPL_REV_UTIL", "ZCL_ERPL_REV_CDC", "ZCL_ERPL_REV_DELTA"});
    CHECK_FALSE(p.ask_again);
    CHECK_FALSE(p.run_mkfm);
    CHECK_FALSE(p.run_setup_class);
    CHECK_FALSE(p.nothing_to_do);

    const Plan none = MakePlan(Upgradable({}), DefaultOptions());
    CHECK(none.nothing_to_do);
    CHECK(none.objects.empty());
}

TEST_CASE("a release stamps the probe when it writes anything", "[setup][upgrade]") {
    const Diagnosis d = Upgradable({"ZCL_ERPL_REV_UTIL"}, "2026.12.28");
    CHECK(MakePlan(d, Release("2026.12.29")).objects ==
          Names{"ZCL_ERPL_REV_UTIL", "ZCL_ERPL_REV_DIAG"});
    // The same release, or no release: the probe stays.
    CHECK(MakePlan(d, Release("2026.12.28")).objects == Names{"ZCL_ERPL_REV_UTIL"});
    CHECK(MakePlan(d, Release("dev")).objects == Names{"ZCL_ERPL_REV_UTIL"});
    // Nothing to write: not for the number alone.
    CHECK(MakePlan(Upgradable({}, "2026.12.28"), Release("2026.12.29")).nothing_to_do);
}

TEST_CASE("an older program does not write over newer objects", "[setup][upgrade]") {
    for (const char *newer : {"2026.12.29", "2027.1.1", "2026.12.28.1"}) {
        INFO(newer);
        const Plan p = MakePlan(Upgradable({"ZCL_ERPL_REV_UTIL"}, newer), Release("2026.12.28"));
        CHECK_THAT(p.blocked, ContainsSubstring(newer) && ContainsSubstring("2026.12.28") &&
                                  ContainsSubstring("Upgrade the program"));
        Options second = Release("2026.12.28", SecondOptions());
        CHECK_THAT(MakePlan(Upgradable({"ZCL_ERPL_REV_UTIL"}, newer), second).blocked,
                   ContainsSubstring("Upgrade the program"));
    }
    // 2026.9 is older than 2026.12: numbers, not text.
    CHECK(MakePlan(Upgradable({"ZCL_ERPL_REV_UTIL"}, "2026.9.26"), Release("2026.12.1"))
              .blocked.empty());
    // Nothing to write, nothing to refuse; a development build cannot compare.
    CHECK(MakePlan(Upgradable({}, "2027.1.1"), Release("2026.12.28")).blocked.empty());
    CHECK(MakePlan(Upgradable({"ZCL_ERPL_REV_UTIL"}, "2027.1.1"), Release("dev")).blocked.empty());
}

TEST_CASE("a second server never writes shared objects", "[setup][upgrade]") {
    const auto both = Probe(ServerLine("ERPL_REV") + ServerLine("ERPL_REV_QA"), 2);
    Diagnosis d = Seen(both, "ERPL_REV_QA");
    CHECK(MakePlan(d, SecondOptions()).nothing_to_do);
    for (auto *list : {&d.differ, &d.missing}) {
        *list = {"ZCL_ERPL_REV_CDC"};
        const Plan p = MakePlan(d, SecondOptions());
        CHECK_THAT(p.blocked, ContainsSubstring("run plain `erpl-rev setup` once"));
        CHECK_FALSE(p.deploy_objects);
        list->clear();
    }
}

TEST_CASE("an object that could not be read is not written", "[setup][upgrade]") {
    Diagnosis d = Upgradable({"ZCL_ERPL_REV_UTIL"});
    d.unread = {"ZCL_ERPL_REV_DIAG"};
    d.unread_why = "no authorisation";
    const Plan p = MakePlan(d, DefaultOptions());
    CHECK_THAT(p.blocked, ContainsSubstring("ZCL_ERPL_REV_DIAG") &&
                              ContainsSubstring("no authorisation"));
    // A second server writes no shared object anyway.
    Diagnosis two = Seen(Probe(ServerLine("ERPL_REV"), 1), "ERPL_REV_QA");
    two.unread = d.unread;
    const Plan q = MakePlan(two, SecondOptions());
    CHECK(q.blocked.empty());
    CHECK(q.create_destination);
    CHECK_FALSE(q.deploy_objects);
}

TEST_CASE("a changed MKFM runs again, unless another server is there", "[setup][upgrade]") {
    const Plan p = MakePlan(Upgradable({"ZCL_ERPL_REV_MKFM"}), DefaultOptions());
    CHECK(p.run_mkfm);
    CHECK(p.create_function_group);
    CHECK(p.mkfm_by_hand.empty());

    Diagnosis two = Seen(Probe(ServerLine("ERPL_REV") + ServerLine("ERPL_REV_QA"), 2), "ERPL_REV");
    two.differ = {"ZCL_ERPL_REV_MKFM"};
    const Plan q = MakePlan(two, DefaultOptions());
    CHECK(q.objects == Names{"ZCL_ERPL_REV_MKFM"});
    CHECK_FALSE(q.run_mkfm);
    CHECK_THAT(q.mkfm_by_hand, ContainsSubstring("ZCL_ERPL_REV_MKFM"));
    CHECK(HasStepContaining(q, q.mkfm_by_hand));

    // The second plan of one run: the objects are written, the change is remembered.
    Diagnosis after = Upgradable({});
    after.mkfm_changed = true;
    CHECK(MakePlan(after, DefaultOptions()).run_mkfm);
}

// ---------------------------------------------------------------------------
// The whole of doctor and setup, against a stand-in for erpl-adt: a script that
// answers from files and notes every call. POSIX only.
// ---------------------------------------------------------------------------
#ifndef _WIN32

namespace {

namespace fs = std::filesystem;

std::string Slurp(const fs::path &p) {
    std::ifstream in(p, std::ios::binary);
    return {std::istreambuf_iterator<char>(in), {}};
}

struct StandIn {
    fs::path dir = erpl_rev_test::TmpDbPath("adt") + ".d";
    fs::path was = fs::current_path();
    std::vector<std::pair<std::string, std::string>> env;

    StandIn() {
        fs::create_directories(dir / "sap");
        fs::create_directories(dir / "run");
        std::ofstream(dir / "erpl-adt") << R"SH(#!/bin/sh
d=$(dirname "$0")
[ "$1" = --version ] && { echo "erpl-adt 0.0.0"; exit 0; }
while [ "${1#--}" != "$1" ]; do shift 2; done
echo "$*" >> "$d/calls.log"
case "$1 $2" in
  "search DHAPE_GRAPH_MANAGER") [ -f "$d/no_engine" ] || echo DHAPE_GRAPH_MANAGER; exit 0 ;;
  "search "*) [ -f "$d/sap/ZCL_ERPL_REV_UTIL" ] && echo ZCL_ERPL_REV_UTIL; exit 0 ;;
  "source read")
    [ -f "$d/sap/$3.fail" ] && { echo '{"error":{"category":"authorization","message":"not allowed","exit_code":1}}'; exit 1; }
    [ -f "$d/sap/$3" ] || { echo '{"error":{"category":"not_found","message":"Object not found","exit_code":2}}'; exit 2; }
    cat "$d/sap/$3" ;;
  "source write")
    n=$3
    while [ "$1" != --file ]; do shift; done
    cp "$2" "$d/written_$n"
    [ -f "$d/locked_$n" ] && { echo "Error: LockObject (HTTP 403)"; echo "  Object is being edited"; exit 1; }
    [ -f "$d/refuse_$n" ] && { echo "Source written: $n"; echo "Activation completed with 1 error(s)"
      echo "  Activation was cancelled."; echo "  $n main:9:1: Type \"DHAPE_T_GRAPH_MSG\" is unknown."; exit 1; }
    echo Activated ;;
  "object run") cat "$d/run/$3" ;;
esac
)SH";
        fs::permissions(dir / "erpl-adt", fs::perms::owner_all);
        // No config file and no variable of the machine that runs the tests.
        for (const char *name : {"XDG_CONFIG_HOME", "ERPL_REV_DESTINATION", "ERPL_REV_PROGRAM_ID",
                                 "ERPL_REV_PACKAGE", "ERPL_REV_TUNNEL_SECRET", "ERPL_REV_GWSERV"}) {
            const char *v = std::getenv(name);
            env.emplace_back(name, v ? v : "");
            unsetenv(name);
        }
        setenv("XDG_CONFIG_HOME", dir.c_str(), 1);
        // The gateway check connects for real: port 1 is closed. Not a flag, because
        // --gwserv asks setup to change the destination.
        setenv("ERPL_REV_GWSERV", "1", 1);
        fs::current_path(dir);   // setup writes its handout here
        erpl_rev::adt::SetToolPath((dir / "erpl-adt").string());
        for (const auto &a : erpl_rev::abap::ProductionAssets())
            Has(std::string(a.name), std::string(a.text));
        Answer(Probe(ServerLine("ERPL_REV"), 1, static_cast<int>(FunctionModuleNames().size())));
    }
    ~StandIn() {
        erpl_rev::adt::SetToolPath("");
        unsetenv("XDG_CONFIG_HOME");
        unsetenv("ERPL_REV_GWSERV");
        for (const auto &[name, v] : env)
            if (!v.empty()) setenv(name.c_str(), v.c_str(), 1);
        std::error_code ec;
        fs::current_path(was, ec);
        fs::remove_all(dir, ec);
    }

    void Has(const std::string &name, const std::string &source) const {
        std::ofstream(dir / "sap" / name, std::ios::trunc)
            << "{\"source\":" << erpl_rev::json::QuoteString(source) << "}\n";
    }
    void Answer(const std::string &probe) const {
        std::ofstream(dir / "run" / "ZCL_ERPL_REV_DIAG", std::ios::trunc) << probe;
    }
    Options Args() const {
        Options o;
        o.host = o.gwhost = "127.0.0.1";
        o.port = "1";
        o.user = "nobody";
        o.password = "none";
        o.host_set = o.port_set = o.user_set = o.password_set = true;
        o.gwhost_set = true;
        o.non_interactive = true;
        return o;
    }
    // The calls that change something: everything but reading.
    std::vector<std::string> Writes() const {
        std::istringstream in(Slurp(dir / "calls.log"));
        std::vector<std::string> out;
        for (std::string line; std::getline(in, line);) {
            std::istringstream words(line);
            std::string a, b, c, type, flag, name;
            words >> a >> b >> c >> type >> flag >> name;   // object create --type T --name N
            if (a == "source" && b == "write") out.push_back("write " + c);
            if (a == "object" && b == "create") out.push_back("create " + name);
            if (a == "object" && b == "run" && c != "ZCL_ERPL_REV_DIAG") out.push_back("run " + c);
        }
        return out;
    }
};

struct Said { int code; std::string out; };

Said Call(int (*command)(Options), const Options &o) {
    std::ostringstream out;
    auto *was = std::cout.rdbuf(out.rdbuf());
    const int code = command(o);
    std::cout.rdbuf(was);
    return {code, out.str()};
}

} // namespace

TEST_CASE("doctor says which objects are of another version", "[setup][upgrade][standin]") {
    StandIn sap;
    Said r = Call(RunDoctor, sap.Args());
    CHECK_THAT(r.out, ContainsSubstring("all 15 are those of this program"));

    sap.Has("ZCL_ERPL_REV_UTIL", "old\n");
    sap.Has("ZCL_ERPL_REV_CDC", "old\n");
    fs::remove(sap.dir / "sap" / "Z_ERPL_REV_SQL");
    r = Call(RunDoctor, sap.Args());
    INFO(r.out);
    CHECK_THAT(r.out, ContainsSubstring("[ warn ] erpl-rev ABAP objects deployed") &&
                          ContainsSubstring("2 of another version: ZCL_ERPL_REV_UTIL, "
                                            "ZCL_ERPL_REV_CDC") &&
                          ContainsSubstring("1 missing: Z_ERPL_REV_SQL") &&
                          ContainsSubstring("plain `erpl-rev setup`"));
    CHECK(sap.Writes().empty());
    CHECK_THAT(Slurp(sap.dir / "calls.log"),
               ContainsSubstring("source read ZIF_ERPL_REV_PROGRESS --type INTF") &&
                   ContainsSubstring("source read ZCL_ERPL_REV_UTIL --json"));
}

TEST_CASE("setup writes the objects that differ and nothing else", "[setup][upgrade][standin]") {
    StandIn sap;
    sap.Has("ZCL_ERPL_REV_CDC", "old\n");
    sap.Has("ZCL_ERPL_REV_UTIL", "old\n");
    sap.Has("ZCL_ERPL_REV_DIAG",
            With(Text("ZCL_ERPL_REV_DIAG"), "version=unknown", "version=2026.12.28"));
    Options o = sap.Args();
    o.version = "2026.12.29";
    o.dry_run = true;
    Said r = Call(RunSetup, o);
    INFO(r.out);
    CHECK(r.code == 0);
    CHECK_THAT(r.out, ContainsSubstring("deploy 3 ABAP objects into $TMP: ZCL_ERPL_REV_UTIL, "
                                        "ZCL_ERPL_REV_CDC, ZCL_ERPL_REV_DIAG"));
    CHECK(sap.Writes().empty());

    o.dry_run = false;
    o.assume_yes = true;
    r = Call(RunSetup, o);
    INFO(r.out);
    CHECK(sap.Writes() == Names{"create ZCL_ERPL_REV_UTIL", "write ZCL_ERPL_REV_UTIL",
                                "create ZCL_ERPL_REV_CDC", "write ZCL_ERPL_REV_CDC",
                                "create ZCL_ERPL_REV_DIAG", "write ZCL_ERPL_REV_DIAG"});
    CHECK(ReleaseOf(Slurp(sap.dir / "written_ZCL_ERPL_REV_DIAG")) == "2026.12.29");
}

TEST_CASE("setup with equal objects does nothing", "[setup][upgrade][standin]") {
    StandIn sap;
    Options o = sap.Args();
    o.assume_yes = true;
    const Said r = Call(RunSetup, o);
    INFO(r.out);
    CHECK(r.code == 0);
    CHECK_THAT(r.out, ContainsSubstring("nothing — the SAP side is already set up."));
    CHECK(sap.Writes().empty());
}

TEST_CASE("a system without the replication engine does not get its class", "[setup][ape][standin]") {
    StandIn sap;
    fs::remove(sap.dir / "sap" / "ZCL_ERPL_REV_APE");
    sap.Has("ZCL_ERPL_REV_UTIL", "old\n");
    Options o = sap.Args();
    o.assume_yes = true;

    std::ofstream(sap.dir / "no_engine") << "x";
    Said r = Call(RunDoctor, sap.Args());
    INFO(r.out);
    CHECK_THAT(r.out, !ContainsSubstring("missing: ZCL_ERPL_REV_APE"));
    r = Call(RunSetup, o);
    INFO(r.out);
    CHECK(r.code == 0);
    CHECK(sap.Writes() == Names{"create ZCL_ERPL_REV_UTIL", "write ZCL_ERPL_REV_UTIL"});

    // Nothing else to write: then there is nothing to do, every time.
    fs::remove(sap.dir / "calls.log");
    sap.Has("ZCL_ERPL_REV_UTIL", Text("ZCL_ERPL_REV_UTIL"));
    r = Call(RunDoctor, sap.Args());
    CHECK_THAT(r.out, ContainsSubstring("APE_FULL and APE_DELTA cannot run here"));
    r = Call(RunSetup, o);
    CHECK_THAT(r.out, ContainsSubstring("nothing — the SAP side is already set up."));
    CHECK(sap.Writes().empty());

    // With the engine it is an object like the others.
    fs::remove(sap.dir / "no_engine");
    fs::remove(sap.dir / "calls.log");
    r = Call(RunSetup, o);
    CHECK(sap.Writes() == Names{"create ZCL_ERPL_REV_APE", "write ZCL_ERPL_REV_APE"});
}

TEST_CASE("a bare system without the engine gets everything but its class", "[setup][ape]") {
    Diagnosis d;
    d.have_uvx = d.adt_reachable = d.gateway_reachable = true;
    d.no_engine = true;
    const Plan p = MakePlan(d, DefaultOptions());
    CHECK(p.objects.size() == erpl_rev::abap::ProductionAssets().size() - 1);
    CHECK(std::find(p.objects.begin(), p.objects.end(), "ZCL_ERPL_REV_APE") == p.objects.end());
}

TEST_CASE("setup goes on when only the engine class is not activated", "[setup][ape][standin]") {
    // An engine of another release can lack what the class uses.
    StandIn sap;
    fs::remove(sap.dir / "sap" / "ZCL_ERPL_REV_APE");
    std::ofstream(sap.dir / "refuse_ZCL_ERPL_REV_APE") << "x";
    Options o = sap.Args();
    o.assume_yes = true;
    Said r = Call(RunSetup, o);
    INFO(r.out);
    CHECK(r.code == 0);
    CHECK_THAT(r.out, ContainsSubstring("note ZCL_ERPL_REV_APE") &&
                          ContainsSubstring("\"DHAPE_T_GRAPH_MSG\" is unknown") &&
                          ContainsSubstring("APE_FULL and APE_DELTA cannot run here"));
    // Any other object still fails the run.
    sap.Has("ZCL_ERPL_REV_CDC", "old\n");
    std::ofstream(sap.dir / "refuse_ZCL_ERPL_REV_CDC") << "x";
    r = Call(RunSetup, o);
    CHECK(r.code == 1);
}

TEST_CASE("only an engine that does not fit the class is no fault", "[setup][ape][standin]") {
    StandIn sap;
    Options o = sap.Args();
    o.assume_yes = true;
    // Not a word about the engine: somebody has the class open, or may not write it.
    fs::remove(sap.dir / "sap" / "ZCL_ERPL_REV_APE");
    std::ofstream(sap.dir / "locked_ZCL_ERPL_REV_APE") << "x";
    Said r = Call(RunSetup, o);
    INFO(r.out);
    CHECK(r.code == 1);
    CHECK_THAT(r.out, ContainsSubstring("FAIL ZCL_ERPL_REV_APE") &&
                          ContainsSubstring("Object is being edited"));
    // The class worked here before, so its targets stop: that is a fault.
    fs::remove(sap.dir / "locked_ZCL_ERPL_REV_APE");
    sap.Has("ZCL_ERPL_REV_APE", "CLASS zcl_erpl_rev_ape IMPLEMENTATION.\n  METHOD run.\n  ENDMETHOD.\n");
    std::ofstream(sap.dir / "refuse_ZCL_ERPL_REV_APE") << "x";
    r = Call(RunSetup, o);
    CHECK(r.code == 1);
    CHECK_THAT(r.out, ContainsSubstring("FAIL ZCL_ERPL_REV_APE"));
}

TEST_CASE("an engine class that was never active counts as missing", "[setup][ape][standin]") {
    // What SAP gives as the active source after a first activation that failed.
    StandIn sap;
    sap.Has("ZCL_ERPL_REV_APE", "class ZCL_ERPL_REV_APE definition\r\n  public\r\n  create private .\r\n"
                                "ENDCLASS.\r\nCLASS ZCL_ERPL_REV_APE IMPLEMENTATION.\r\nENDCLASS.");
    Said r = Call(RunDoctor, sap.Args());
    INFO(r.out);
    CHECK_THAT(r.out, ContainsSubstring("1 missing: ZCL_ERPL_REV_APE") &&
                          !ContainsSubstring("of another version"));
    // A working class that somebody formatted in lower case is not an empty one.
    sap.Has("ZCL_ERPL_REV_APE", "class zcl_erpl_rev_ape implementation.\n  method run.\n  endmethod.\nendclass.");
    r = Call(RunDoctor, sap.Args());
    CHECK_THAT(r.out, ContainsSubstring("1 of another version: ZCL_ERPL_REV_APE"));
    sap.Has("ZCL_ERPL_REV_APE", "class ZCL_ERPL_REV_APE definition.\nENDCLASS.");
    // It keeps nobody from a server of their own; another missing object does.
    Options o = DefaultOptions();
    o.destination = o.program_id = "ERPL_REV_QA";
    Diagnosis d = Seen(Probe(ServerLine("ERPL_REV") + ServerLine("ERPL_REV_QA", 2), 2), "ERPL_REV_QA");
    d.missing = {"ZCL_ERPL_REV_APE"};
    CHECK(MakePlan(d, o).blocked == "");
    d.missing.push_back("ZCL_ERPL_REV_CDC");
    CHECK_THAT(MakePlan(d, o).blocked, ContainsSubstring("run plain `erpl-rev setup` once"));
    // Left by a transport in a system without the engine: nothing is missing.
    std::ofstream(sap.dir / "no_engine") << "x";
    r = Call(RunDoctor, sap.Args());
    CHECK_THAT(r.out, !ContainsSubstring("missing: ") &&
                          ContainsSubstring("ZCL_ERPL_REV_APE is left out"));
}

TEST_CASE("a bare system without the engine hears that its class is left out",
          "[setup][ape][standin]") {
    StandIn sap;
    fs::remove_all(sap.dir / "sap");
    fs::create_directories(sap.dir / "sap");
    std::ofstream(sap.dir / "no_engine") << "x";
    Options o = sap.Args();
    o.dry_run = true;
    const Said r = Call(RunSetup, o);
    INFO(r.out);
    CHECK_THAT(r.out, ContainsSubstring("ZCL_ERPL_REV_APE is left out") &&
                          ContainsSubstring("APE_FULL and APE_DELTA cannot run here"));
}

TEST_CASE("setup refuses newer objects, unread ones and a second server's",
          "[setup][upgrade][standin]") {
    StandIn sap;
    sap.Has("ZCL_ERPL_REV_UTIL", "new\n");
    Options o = sap.Args();
    o.assume_yes = true;

    sap.Has("ZCL_ERPL_REV_DIAG",
            With(Text("ZCL_ERPL_REV_DIAG"), "version=unknown", "version=2027.1.1"));
    o.version = "2026.12.29";
    Said r = Call(RunSetup, o);
    CHECK(r.code == 2);
    CHECK_THAT(r.out, ContainsSubstring("Upgrade the program to 2027.1.1"));
    CHECK_THAT(r.out, ContainsSubstring("newer than this program"));   // the check above it

    Options second = o;
    second.destination = "ERPL_REV_QA";
    second.version = "2027.1.1";
    r = Call(RunSetup, second);
    CHECK(r.code == 2);
    CHECK_THAT(r.out, ContainsSubstring("run plain `erpl-rev setup` once"));

    o.version = "2027.1.1";
    std::ofstream(sap.dir / "sap" / "ZCL_ERPL_REV_DELTA.fail") << "x";
    r = Call(RunSetup, o);
    CHECK(r.code == 2);
    CHECK_THAT(r.out, ContainsSubstring("Could not read ZCL_ERPL_REV_DELTA") &&
                          ContainsSubstring("not allowed"));
    CHECK(sap.Writes().empty());
}

TEST_CASE("objects from before the server list: write, ask, run MKFM", "[setup][upgrade][standin]") {
    StandIn sap;
    sap.Has("ZCL_ERPL_REV_MKFM", "old\n");
    sap.Has("ZCL_ERPL_REV_DIAG", "old\n");
    // The old probe lists nothing until it is written again.
    sap.Answer("resp=[PONG from erpl-rev: hi]\n");
    std::ofstream(sap.dir / "new_probe")
        << Probe(ServerLine("ERPL_REV"), 1, static_cast<int>(FunctionModuleNames().size()));
    std::string script = Slurp(sap.dir / "erpl-adt");
    std::ofstream(sap.dir / "erpl-adt", std::ios::trunc)
        << With(script, "echo Activated", "cp \"$d/new_probe\" \"$d/run/ZCL_ERPL_REV_DIAG\"; echo Activated");
    std::ofstream mkfm(sap.dir / "run" / "ZCL_ERPL_REV_MKFM");
    for (const auto &n : FunctionModuleNames()) mkfm << n << " tfdir subrc=0 fmode=R\n";
    mkfm.close();

    Options o = sap.Args();
    o.assume_yes = true;
    const Said r = Call(RunSetup, o);
    INFO(r.out);
    CHECK(sap.Writes() == Names{"create ZCL_ERPL_REV_MKFM", "write ZCL_ERPL_REV_MKFM",
                                "create ZCL_ERPL_REV_DIAG", "write ZCL_ERPL_REV_DIAG",
                                "create ZERPL_REV", "run ZCL_ERPL_REV_MKFM"});
}

TEST_CASE("setup that did its work ends well, also without a running server",
          "[setup][standin]") {
    // At the first setup no server can answer yet: it needs what setup creates.
    StandIn sap;
    sap.Has("ZCL_ERPL_REV_CDC", "old\n");
    sap.Answer(Probe(ServerLine("ERPL_REV", 1, "-"), 1, static_cast<int>(FunctionModuleNames().size())));
    std::ofstream mkfm(sap.dir / "run" / "ZCL_ERPL_REV_MKFM");
    for (const auto &n : FunctionModuleNames()) mkfm << n << " tfdir subrc=0 fmode=R\n";
    mkfm.close();
    Options o = sap.Args();
    o.assume_yes = true;
    Said r = Call(RunSetup, o);
    INFO(r.out);
    CHECK(r.code == 0);
    CHECK_THAT(r.out, ContainsSubstring("does not answer yet") && ContainsSubstring("erpl-rev doctor"));

    // Two servers under one name is a fault, not a server that is still to come.
    sap.Answer(Probe(ServerLine("ERPL_REV", 1, "-", true), 1, static_cast<int>(FunctionModuleNames().size())));
    r = Call(RunSetup, o);
    INFO(r.out);
    CHECK(r.code != 0);
}

TEST_CASE("doctor says whether the user may start the driver class", "[setup][driver][standin]") {
    StandIn sap;
    const std::string healthy = Probe(ServerLine("ERPL_REV"), 1, 10);
    Options o = sap.Args();

    sap.Answer(healthy + "driver display=0 start=0 language=0\n");
    Said r = Call(RunDoctor, o);
    INFO(r.out);
    CHECK_THAT(r.out, ContainsSubstring("[  ok  ] may start the driver class ZCL_ERPL_REV_CLIDRV"));

    for (const std::string refused : {"display=0 start=4 language=0", "display=4 start=0 language=0",
                                      "display=0 start=0 language=12"}) {
        sap.Answer(healthy + "driver " + refused + "\n");
        r = Call(RunDoctor, o);
        INFO(r.out);
        CHECK_THAT(r.out, ContainsSubstring("[ warn ] may start the driver class ZCL_ERPL_REV_CLIDRV") &&
                              ContainsSubstring("S_ABPLNGVS") && ContainsSubstring("ACTVT 03 and 16"));
    }

    // The probe of an older release does not say it, so neither does doctor.
    sap.Answer(healthy);
    r = Call(RunDoctor, o);
    CHECK(r.out.find("may start the driver class") == std::string::npos);
    CHECK(sap.Writes().empty());   // the driver itself is never started: it would run the queue
}

TEST_CASE("doctor repeats what SAP says when it does not start the probe", "[setup][driver][standin]") {
    StandIn sap;
    sap.Answer("You are not authorized to execute this object\n");
    const Said r = Call(RunDoctor, sap.Args());
    INFO(r.out);
    CHECK_THAT(r.out, ContainsSubstring("SAP did not start ZCL_ERPL_REV_DIAG: You are not authorized "
                                        "to execute this object"));
    CHECK_THAT(r.out, ContainsSubstring("may start the driver class ZCL_ERPL_REV_CLIDRV") &&
                          ContainsSubstring("S_ABPLNGVS"));
    // Not ready, but nothing sends people to the gateway for a missing right.
    CHECK_THAT(r.out, ContainsSubstring("[ FAIL ] destination ERPL_REV"));
    CHECK(r.out.find("the gateway permits the registration") == std::string::npos);
}
#endif
