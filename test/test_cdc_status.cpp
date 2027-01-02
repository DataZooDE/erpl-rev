// Trigger status, derived rather than stored.
//
// The registry says which objects SHOULD exist; a catalogue probe says which do.
// The status is the comparison. A stored enum cannot notice a trigger dropped
// out of band -- by a system copy, a transport, or a DBA -- and that is exactly
// the case that matters, because a cycle running against a trigger set with a
// missing trigger advances its position past changes nothing captured.

#include <catch2/catch_test_macros.hpp>

#include "cdc_dialect.hpp"
#include "cdc_status.hpp"

using namespace erpl_rev::cdc;

namespace {
Expected Set() {
    Expected e;
    e.log_table = "ZCDC_SFLIGHT_LOG";
    e.seq_name = "ZCDC_SFLIGHT_SEQ";
    e.triggers = {"ZCDC_SFLIGHT_I", "ZCDC_SFLIGHT_U", "ZCDC_SFLIGHT_D"};
    return e;
}
}  // namespace

TEST_CASE("cdc_status: everything present is ACTIVE", "[cdcstatus]") {
    Probe p;
    p.tables = {"ZCDC_SFLIGHT_LOG"};
    p.sequences = {"ZCDC_SFLIGHT_SEQ"};
    p.enabled_triggers = {"ZCDC_SFLIGHT_I", "ZCDC_SFLIGHT_U", "ZCDC_SFLIGHT_D"};

    const auto s = Derive(Set(), p, /*deactivated=*/false);
    CHECK(s.status == Status::Active);
    CHECK(s.missing.empty());
}

TEST_CASE("cdc_status: a missing trigger is INCONSISTENT and is NAMED", "[cdcstatus]") {
    // "Something is wrong" is not actionable. The object is.
    Probe p;
    p.tables = {"ZCDC_SFLIGHT_LOG"};
    p.sequences = {"ZCDC_SFLIGHT_SEQ"};
    p.enabled_triggers = {"ZCDC_SFLIGHT_I", "ZCDC_SFLIGHT_D"};   // U was dropped

    const auto s = Derive(Set(), p, false);
    CHECK(s.status == Status::Inconsistent);
    REQUIRE(s.missing.size() == 1);
    CHECK(s.missing[0] == "ZCDC_SFLIGHT_U");
    CHECK(Explain(s).find("ZCDC_SFLIGHT_U") != std::string::npos);
}

TEST_CASE("cdc_status: a disabled trigger counts as missing", "[cdcstatus]") {
    // It exists in the catalogue and captures nothing, which is the worst of
    // both: present enough to look healthy, inert in fact.
    Probe p;
    p.tables = {"ZCDC_SFLIGHT_LOG"};
    p.sequences = {"ZCDC_SFLIGHT_SEQ"};
    p.enabled_triggers = {"ZCDC_SFLIGHT_I", "ZCDC_SFLIGHT_D"};
    p.disabled_triggers = {"ZCDC_SFLIGHT_U"};

    const auto s = Derive(Set(), p, false);
    CHECK(s.status == Status::Inconsistent);
    CHECK(s.missing[0] == "ZCDC_SFLIGHT_U");
}

TEST_CASE("cdc_status: a missing shadow table or sequence is INCONSISTENT",
          "[cdcstatus]") {
    Probe p;
    p.sequences = {"ZCDC_SFLIGHT_SEQ"};
    p.enabled_triggers = {"ZCDC_SFLIGHT_I", "ZCDC_SFLIGHT_U", "ZCDC_SFLIGHT_D"};
    CHECK(Derive(Set(), p, false).status == Status::Inconsistent);

    Probe q;
    q.tables = {"ZCDC_SFLIGHT_LOG"};
    q.enabled_triggers = {"ZCDC_SFLIGHT_I", "ZCDC_SFLIGHT_U", "ZCDC_SFLIGHT_D"};
    CHECK(Derive(Set(), q, false).status == Status::Inconsistent);
}

TEST_CASE("cdc_status: deliberately deactivated is DISABLED, not INCONSISTENT",
          "[cdcstatus]") {
    // Mass deactivation before an upgrade removes the triggers on purpose. That
    // must not read as breakage, or every upgrade raises a false alarm.
    Probe p;
    p.tables = {"ZCDC_SFLIGHT_LOG"};       // kept: the position lives with it
    p.sequences = {"ZCDC_SFLIGHT_SEQ"};

    const auto s = Derive(Set(), p, /*deactivated=*/true);
    CHECK(s.status == Status::Disabled);
}

TEST_CASE("cdc_status: a repair plan contains only what is missing", "[cdcstatus]") {
    // Re-running the whole provision DDL would recreate the shadow table and
    // reset the position, throwing away captured changes.
    Probe p;
    p.tables = {"ZCDC_SFLIGHT_LOG"};
    p.sequences = {"ZCDC_SFLIGHT_SEQ"};
    p.enabled_triggers = {"ZCDC_SFLIGHT_I"};

    const auto s = Derive(Set(), p, false);
    const std::vector<std::string> all = {
        "CREATE SEQUENCE ZCDC_SFLIGHT_SEQ ...",
        "CREATE TABLE ZCDC_SFLIGHT_LOG ...",
        "CREATE TRIGGER ZCDC_SFLIGHT_I ...",
        "CREATE TRIGGER ZCDC_SFLIGHT_U ...",
        "CREATE TRIGGER ZCDC_SFLIGHT_D ...",
    };
    const auto plan = RepairPlan(s, all);
    REQUIRE(plan.size() == 2);
    CHECK(plan[0].find("ZCDC_SFLIGHT_U") != std::string::npos);
    CHECK(plan[1].find("ZCDC_SFLIGHT_D") != std::string::npos);
    for (const auto &stmt : plan) {
        CHECK(stmt.find("CREATE TABLE") == std::string::npos);
        CHECK(stmt.find("CREATE SEQUENCE") == std::string::npos);
    }
}

TEST_CASE("cdc_status: orphans are objects the registry does not know", "[cdcstatus]") {
    // Left behind by a target that was removed, or by a system copy. They keep
    // firing and filling a shadow table nobody drains.
    Probe p;
    p.tables = {"ZCDC_SFLIGHT_LOG", "ZCDC_GONE_LOG"};
    p.sequences = {"ZCDC_SFLIGHT_SEQ", "ZCDC_GONE_SEQ"};
    p.enabled_triggers = {"ZCDC_SFLIGHT_I", "ZCDC_SFLIGHT_U", "ZCDC_SFLIGHT_D",
                          "ZCDC_GONE_I"};

    const auto orphans = FindOrphans({Set()}, p);
    CHECK(orphans.size() == 3);
    for (const auto &o : orphans) CHECK(o.find("GONE") != std::string::npos);
}

TEST_CASE("cdc_status: only ZCDC_ objects are ever considered orphans",
          "[cdcstatus]") {
    // The probe sees the whole schema. Dropping a customer object because it was
    // not in our registry would be catastrophic and entirely our fault.
    Probe p;
    p.tables = {"ZCDC_SFLIGHT_LOG", "MARA", "ZCUSTOMER_DATA"};
    p.sequences = {"ZCDC_SFLIGHT_SEQ"};
    p.enabled_triggers = {"ZCDC_SFLIGHT_I", "ZCDC_SFLIGHT_U", "ZCDC_SFLIGHT_D"};

    CHECK(FindOrphans({Set()}, p).empty());
}

TEST_CASE("cdc_status: the HANA probe only ever looks at ZCDC_ objects",
          "[cdcstatus]") {
    // The probe runs against a customer's production schema. It must be
    // impossible for it to return, and therefore for orphan cleanup to consider,
    // anything outside our namespace.
    erpl_rev::HanaDialect d;
    for (const auto &sql : {d.ProbeTablesSql(), d.ProbeSequencesSql(), d.ProbeTriggersSql()}) {
        CHECK(sql.find("ZCDC") != std::string::npos);
        CHECK(sql.find("CURRENT_SCHEMA") != std::string::npos);
    }
    // An invalid trigger has to be distinguishable from a valid one.
    CHECK(d.ProbeTriggersSql().find("IS_VALID") != std::string::npos);
}

TEST_CASE("cdc_status: AnyDB refuses to probe, as it refuses to plan", "[cdcstatus]") {
    erpl_rev::AnyDbDialect d;
    CHECK_THROWS(d.ProbeTablesSql());
    CHECK_THROWS(d.Plan({}));
}

TEST_CASE("cdc: a list with several names is read completely", "[cdc][status]") {
    const std::string p = R"({"tables":["ZCDC_A_LOG","ZCDC_B_LOG"],"sequences":[],)"
                          R"("triggers":["ZCDC_A_D","ZCDC_A_I","ZCDC_A_U"],"log_table":"x"})";
    CHECK(erpl_rev::cdc::NameList(p, "tables") ==
          std::vector<std::string>{"ZCDC_A_LOG", "ZCDC_B_LOG"});
    CHECK(erpl_rev::cdc::NameList(p, "triggers").size() == 3);
    CHECK(erpl_rev::cdc::NameList(p, "sequences").empty());
    CHECK(erpl_rev::cdc::NameList(p, "disabled_triggers").empty());
}

TEST_CASE("cdc: every server has its own trigger names", "[cdc][destination]") {
    using erpl_rev::cdc::BelongsTo;
    erpl_rev::HanaDialect d;
    std::vector<erpl_rev::CdcPlan> plans;
    for (const std::string server : {"ERPL_REV", "ERPL_REV_QA", "ERPL_REV_QA_X"}) {
        erpl_rev::CdcSpec spec;
        spec.source = "/BIC/AZSALES00";
        spec.keys = {"MANDT"};
        erpl_rev::NameCdcObjects(server, spec);
        plans.push_back(d.Plan(spec));
        CHECK(BelongsTo(server, plans.back().log_table));
    }
    CHECK(plans[0].log_table == "ZCDC__BIC_AZSALES00_LOG");
    CHECK(plans[1].log_table == "ZCD_ERPL_REV_QA___BIC_AZSALES00_LOG");
    CHECK(plans[1].seq_name == "ZCD_ERPL_REV_QA___BIC_AZSALES00_SEQ");
    CHECK_FALSE(BelongsTo("ERPL_REV_QA", plans[0].log_table));
    CHECK_FALSE(BelongsTo("ERPL_REV", plans[1].log_table));
    CHECK_FALSE(BelongsTo("ERPL_REV_QA", plans[2].log_table));
    CHECK(BelongsTo("ERPL_REV_QA", ""));   // nothing registered yet

    // Each probe sees its own objects only.
    CHECK(d.ProbeTablesSql() == d.ProbeTablesSql("ERPL_REV"));
    CHECK(d.ProbeTablesSql("ERPL_REV").find("'ZCDC/_%'") != std::string::npos);
    for (const auto &sql : {d.ProbeTablesSql("ERPL_REV_QA"), d.ProbeSequencesSql("ERPL_REV_QA"),
                            d.ProbeTriggersSql("ERPL_REV_QA")}) {
        CHECK(sql.find("'ZCD/_ERPL/_REV/_QA/_/_%' ESCAPE '/'") != std::string::npos);
        CHECK(sql.find("CURRENT_SCHEMA") != std::string::npos);
    }
}

TEST_CASE("cdc: the advice for a copied database names server and mode", "[cdc][destination]") {
    using erpl_rev::cdc::ForeignTriggers;
    const std::string cmd = "erpl-rev cdc provision --target cdc_wm --mode ";
    auto ends = [](const std::string &s, const std::string &end) {
        return s.size() >= end.size() && s.compare(s.size() - end.size(), end.size(), end) == 0;
    };
    const std::string qa = "ERPL_REV_QA", other = "ZCDC_SFLIGHT_LOG";
    CHECK(ForeignTriggers(qa, "cdc_wm", "ZCD_ERPL_REV_QA__SFLIGHT_LOG", "KEYS_IUD").empty());
    const auto text = ForeignTriggers(qa, "cdc_wm", other, "KEYS_IUD");
    CHECK(text.find("another server") != std::string::npos);
    CHECK(ends(text, cmd + "KEYS_IUD --destination ERPL_REV_QA"));
    // Without --mode, provision would set up DELETE_ONLY.
    CHECK(ends(ForeignTriggers(qa, "cdc_wm", other, ""), cmd + "DELETE_ONLY --destination ERPL_REV_QA"));
    // The command line knows only the new spelling.
    CHECK(ends(ForeignTriggers(qa, "cdc_wm", other, "FULL_IUD"),
               cmd + "IMAGE_IUD --destination ERPL_REV_QA"));
    CHECK(ends(ForeignTriggers("ERPL_REV", "cdc_wm", "ZCD_ERPL_REV_QA__SFLIGHT_LOG", "IMAGE_IUD"),
               cmd + "IMAGE_IUD --destination ERPL_REV"));
}

TEST_CASE("cdc: provisioning a target that captures already is refused", "[cdc][provision]") {
    using erpl_rev::cdc::AlreadyCapturing;
    const std::string log = "ZCDC_SFLIGHT_LOG";
    for (const char *status : {"SEEDED", "ACTIVE", "INCONSISTENT", "ERROR"}) {
        const auto why = AlreadyCapturing("ERPL_REV", "cdc_wm", "SFLIGHT", log, status);
        INFO(status);
        CHECK(why.find("'cdc_wm' already captures changes of SFLIGHT") != std::string::npos);
        CHECK(why.find(status) != std::string::npos);
        CHECK(why.find("erpl-rev cdc repair --target cdc_wm") != std::string::npos);
        CHECK(why.find("--replace") != std::string::npos);
    }
    // Never set up, set up by half, or taken down: nothing can get lost.
    for (const char *status : {"", "PROVISIONED", "DISABLED"})
        CHECK(AlreadyCapturing("ERPL_REV", "cdc_wm", "SFLIGHT", log, status).empty());
    // A copied database names the triggers of the other server; this one has none yet.
    CHECK(AlreadyCapturing("ERPL_REV_QA", "cdc_wm", "SFLIGHT", log, "ACTIVE").empty());
    // The other commands name the server they are for.
    CHECK(AlreadyCapturing("ERPL_REV_QA", "cdc_wm", "SFLIGHT", "ZCD_ERPL_REV_QA__SFLIGHT_LOG", "ACTIVE")
              .find("--destination ERPL_REV_QA") != std::string::npos);
}
