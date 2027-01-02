#include "abap_skeletons.hpp"

#include <cstdio>
#include <filesystem>
#include <fstream>

#include "abap_codegen.hpp"
#include "cli_common.hpp"

namespace erpl_rev::abapgen {

namespace {

// Every generated class prints its results with the same nonce, so a stale
// class from an earlier run cannot be mistaken for this one.
constexpr const char *kReplicate = R"ABAP(
CLASS $ERPL_CLASS$ DEFINITION PUBLIC FINAL CREATE PUBLIC.
  PUBLIC SECTION.
    INTERFACES if_oo_adt_classrun.
ENDCLASS.

CLASS $ERPL_CLASS$ IMPLEMENTATION.
  METHOD if_oo_adt_classrun~main.
    CONSTANTS lc_n TYPE string VALUE $ERPL_NONCE$.$ERPL_SERVER$
    DATA lv_jc TYPE tbtcjob-jobcount.
    " jobname is btcjob (CHAR 32), not a string. Passing an inline-declared
    " string here dumps inside JOB_OPEN rather than returning a subrc, which
    " surfaces as an opaque HTTP 500 from the classrun.
    DATA lv_jn TYPE btcjob.
    lv_jn = |ERPLCLI_{ sy-uzeit }|.

    " Submit the same report the SAP GUI runs, as a background job. The CLI
    " returns as soon as the job is queued: a full load can outlive any HTTP
    " read timeout, and a connection that dies mid-load must not look like a
    " failed load.
    CALL FUNCTION 'JOB_OPEN'
      EXPORTING jobname = lv_jn
      IMPORTING jobcount = lv_jc
      EXCEPTIONS OTHERS = 4.
    IF sy-subrc <> 0.
      out->write( |ERPL-CLI/{ lc_n } status=error| ).
      out->write( |ERPL-CLI/{ lc_n } error=JOB_OPEN failed subrc={ sy-subrc }| ).
      RETURN.
    ENDIF.

    SUBMIT z_erpl_rev_replicate
      WITH p_tab    = $ERPL_TABLE$
      WITH p_target = $ERPL_TARGET$
      WITH p_cols   = $ERPL_COLUMNS$
      WITH p_where  = $ERPL_WHERE$
      WITH p_cparm  = $ERPL_CDSPARAMS$
      WITH p_init   = $ERPL_INIT$
      WITH p_up     = $ERPL_UPSERT$
      WITH p_ins    = $ERPL_INSERT$
      WITH p_batch  = $ERPL_BATCH$
      WITH p_maxrow = $ERPL_MAXROWS$
      WITH p_trunc  = $ERPL_TRUNCATE$
      WITH p_verify = $ERPL_VERIFY$
      WITH p_par    = $ERPL_PARALLEL$
      WITH p_pcol   = $ERPL_PARTCOL$
      WITH p_jobs   = $ERPL_JOBS$
      WITH r_kd     = $ERPL_KIND_D$
      WITH r_kp     = $ERPL_KIND_P$
      WITH r_kt     = $ERPL_KIND_T$
      WITH p_dest   = $ERPL_DEST$
      WITH p_part   = $ERPL_PARTBY$$ERPL_SHRINK$$ERPL_RFCD$
      VIA JOB lv_jn NUMBER lv_jc AND RETURN.

    CALL FUNCTION 'JOB_CLOSE'
      EXPORTING jobcount = lv_jc jobname = lv_jn strtimmed = abap_true
      EXCEPTIONS OTHERS = 4.
    IF sy-subrc <> 0.
      out->write( |ERPL-CLI/{ lc_n } status=error| ).
      out->write( |ERPL-CLI/{ lc_n } error=JOB_CLOSE failed subrc={ sy-subrc }| ).
      RETURN.
    ENDIF.

    out->write( |ERPL-CLI/{ lc_n } status=submitted| ).
    out->write( |ERPL-CLI/{ lc_n } job={ lv_jn }| ).
    out->write( |ERPL-CLI/{ lc_n } jobcount={ lv_jc }| ).
    out->write( |ERPL-CLI/{ lc_n } target=$ERPL_TARGET_TXT$| ).
  ENDMETHOD.
ENDCLASS.
)ABAP";

constexpr const char *kRegister = R"ABAP(
CLASS $ERPL_CLASS$ DEFINITION PUBLIC FINAL CREATE PUBLIC.
  PUBLIC SECTION.
    INTERFACES if_oo_adt_classrun.
ENDCLASS.

CLASS $ERPL_CLASS$ IMPLEMENTATION.
  METHOD if_oo_adt_classrun~main.
    CONSTANTS lc_n TYPE string VALUE $ERPL_NONCE$.$ERPL_SERVER$

    " Registering through the ABAP API rather than writing the DuckDB table
    " from the CLI keeps one writer and reuses the granularity gate that
    " rejects, for instance, a date-only column on a sub-hourly cadence.
    DATA(lv_err) = zcl_erpl_rev_delta=>register( VALUE #(
$ERPL_REGFIELDS$ ) ).

    DATA(lv_e) = replace( val = lv_err
                          sub = cl_abap_char_utilities=>newline
                          with = ` ` occ = 0 ).
    out->write( |ERPL-CLI/{ lc_n } status={ COND string(
                   WHEN lv_err IS INITIAL THEN `ok` ELSE `error` ) }| ).
    out->write( |ERPL-CLI/{ lc_n } error={ lv_e }| ).
  ENDMETHOD.
ENDCLASS.
)ABAP";

constexpr const char *kSyncRun = R"ABAP(
CLASS $ERPL_CLASS$ DEFINITION PUBLIC FINAL CREATE PUBLIC.
  PUBLIC SECTION.
    INTERFACES if_oo_adt_classrun.
ENDCLASS.

CLASS $ERPL_CLASS$ IMPLEMENTATION.
  METHOD if_oo_adt_classrun~main.
    CONSTANTS lc_n TYPE string VALUE $ERPL_NONCE$.$ERPL_SERVER$
    DATA lt TYPE zcl_erpl_rev_delta=>tt_run.

    IF $ERPL_ONE_TARGET$ IS INITIAL.
      lt = zcl_erpl_rev_delta=>run_due( ).
    ELSE.
      APPEND zcl_erpl_rev_delta=>run( $ERPL_ONE_TARGET$ ) TO lt.
    ENDIF.

    out->write( |ERPL-CLI/{ lc_n } count={ lines( lt ) }| ).
    LOOP AT lt INTO DATA(ls).
      DATA(lv_e) = replace( val = ls-error
                            sub = cl_abap_char_utilities=>newline
                            with = ` ` occ = 0 ).
      out->write( |ERPL-CLI/{ lc_n } run={ ls-target }| &&
                  |;method={ ls-method };rows={ ls-rows }| &&
                  |;ins={ ls-ins };upd={ ls-upd };del={ ls-del }| &&
                  |;wm={ ls-wm };skipped={ ls-skipped };error={ lv_e }| ).
    ENDLOOP.
  ENDMETHOD.
ENDCLASS.
)ABAP";

constexpr const char *kSchedule = R"ABAP(
CLASS $ERPL_CLASS$ DEFINITION PUBLIC FINAL CREATE PUBLIC.
  PUBLIC SECTION.
    INTERFACES if_oo_adt_classrun.
ENDCLASS.

CLASS $ERPL_CLASS$ IMPLEMENTATION.
  METHOD if_oo_adt_classrun~main.
    CONSTANTS lc_n TYPE string VALUE $ERPL_NONCE$.$ERPL_SERVER$
    DATA lv_jc TYPE tbtcjob-jobcount.
    DATA lv_jn TYPE btcjob.
    lv_jn = |ERPLCLI_{ sy-uzeit }|.

    " Installing a periodic job means BP_JOB_DELETE and JOB_CLOSE, which dump in
    " the HTTP work process a classrun runs in. So this does what the SAP GUI
    " does -- runs report Z_ERPL_REV_DELTA with its scheduling flags -- as a
    " background job, where those calls are allowed.
    CALL FUNCTION 'JOB_OPEN'
      EXPORTING jobname = lv_jn
      IMPORTING jobcount = lv_jc
      EXCEPTIONS OTHERS = 4.
    IF sy-subrc <> 0.
      out->write( |ERPL-CLI/{ lc_n } msg=ERROR: JOB_OPEN subrc={ sy-subrc }| ).
      RETURN.
    ENDIF.

    SUBMIT z_erpl_rev_delta
      WITH p_sched = $ERPL_SCHED$
      WITH p_unsch = $ERPL_UNSCHED$
      WITH p_min   = $ERPL_MINUTES$$ERPL_RFCD$
      VIA JOB lv_jn NUMBER lv_jc AND RETURN.

    CALL FUNCTION 'JOB_CLOSE'
      EXPORTING jobcount = lv_jc jobname = lv_jn strtimmed = abap_true
      EXCEPTIONS OTHERS = 4.
    IF sy-subrc <> 0.
      out->write( |ERPL-CLI/{ lc_n } msg=ERROR: JOB_CLOSE subrc={ sy-subrc }| ).
      RETURN.
    ENDIF.

    out->write( |ERPL-CLI/{ lc_n } msg=submitted { lv_jn }| ).
  ENDMETHOD.
ENDCLASS.
)ABAP";

constexpr const char *kJobCheck = R"ABAP(
CLASS $ERPL_CLASS$ DEFINITION PUBLIC FINAL CREATE PUBLIC.
  PUBLIC SECTION.
    INTERFACES if_oo_adt_classrun.
ENDCLASS.

CLASS $ERPL_CLASS$ IMPLEMENTATION.
  METHOD if_oo_adt_classrun~main.
    CONSTANTS lc_n TYPE string VALUE $ERPL_NONCE$.
    DATA lv_n TYPE i.
    SELECT COUNT(*) INTO lv_n FROM tbtco
      WHERE jobname = '$ERPL_JOB$' AND status IN ('S','R','Y','P').
    out->write( |ERPL-CLI/{ lc_n } jobs={ lv_n }| ).
  ENDMETHOD.
ENDCLASS.
)ABAP";

constexpr const char *kDestination = R"ABAP(
CLASS $ERPL_CLASS$ DEFINITION PUBLIC FINAL CREATE PUBLIC.
  PUBLIC SECTION.
    INTERFACES if_oo_adt_classrun.
ENDCLASS.

CLASS $ERPL_CLASS$ IMPLEMENTATION.
  METHOD if_oo_adt_classrun~main.
    CALL FUNCTION 'RFC_MODIFY_TCPIP_DESTINATION'
      EXPORTING destination = $ERPL_DEST$ action = 'D' EXCEPTIONS OTHERS = 0.
    CALL FUNCTION 'RFC_MODIFY_TCPIP_DESTINATION'
      EXPORTING destination = $ERPL_DEST$ action = 'I'
                program = $ERPL_PROGRAM$ gwservice = $ERPL_GWSERV$ method = 'R'
      EXCEPTIONS OTHERS = 9.
    " The row is written by an update task: without COMMIT it is rolled back.
    COMMIT WORK AND WAIT.
    SELECT SINGLE rfcoptions FROM rfcdes WHERE rfcdest = $ERPL_DEST$ INTO @DATA(o).
    out->write( |setup subrc={ sy-subrc } opts=[{ o }]| ).
  ENDMETHOD.
ENDCLASS.
)ABAP";

constexpr const char *kQueueDriver = R"ABAP(
CLASS $ERPL_CLASS$ DEFINITION PUBLIC FINAL CREATE PUBLIC.
  PUBLIC SECTION.
    INTERFACES if_oo_adt_classrun.
ENDCLASS.

CLASS $ERPL_CLASS$ IMPLEMENTATION.
  METHOD if_oo_adt_classrun~main.$ERPL_SERVER$
    DATA(lt) = zcl_erpl_rev_clidrv=>drain( ).
    out->write( |ERPL-DRV count={ lines( lt ) }| ).
    LOOP AT lt INTO DATA(ls).
      out->write( |ERPL-DRV id={ ls-cmd_id };verb={ ls-verb };status={ ls-status }| &&
                  |;result={ ls-result };error={ ls-error }| ).
    ENDLOOP.
  ENDMETHOD.
ENDCLASS.
)ABAP";

// The class name is bound as a bare identifier, not a literal, so it is
// validated here rather than escaped.
void CheckClassName(const std::string &n) {
    if (n.size() > 30 || n.rfind("ZCL_ERPL_REV_CLI_", 0) != 0)
        throw std::logic_error("abapgen: bad generated class name " + n);
    for (char c : n)
        if (!(std::isalnum(static_cast<unsigned char>(c)) || c == '_'))
            throw std::logic_error("abapgen: bad generated class name " + n);
}

bool Other(const std::string &destination) {
    return !destination.empty() && destination != cli::kDefaultDestination;
}

// "choose the server, or stop". `report` is how this class says it failed.
std::string ServerBlock(const std::string &destination, const std::string &report) {
    if (!Other(destination)) return {};
    return "\n    DATA(lv_nodest) = zcl_erpl_rev_util=>use_destination( " +
           Backtick(destination, "--destination") + " ).\n"
           "    IF lv_nodest IS NOT INITIAL.\n" + report +
           "      RETURN.\n"
           "    ENDIF.";
}

std::string RfcdLine(const std::string &destination, const std::string &name) {
    if (!Other(destination)) return {};
    return "\n      WITH " + name + " = " + Backtick(destination, "--destination");
}

const char *const kErrorLines =
    "      out->write( |ERPL-CLI/{ lc_n } status=error| ).\n"
    "      out->write( |ERPL-CLI/{ lc_n } error={ lv_nodest }| ).\n";

} // namespace

std::string RenderReplicate(const ReplicateParams &p, const std::string &nonce) {
    const std::string cls = "ZCL_ERPL_REV_CLI_R" + nonce;
    CheckClassName(cls);
    const bool insert = (p.mode == "INSERT" || p.mode == "insert");

    Template t(kReplicate);
    t.Set("CLASS", cls).Set("NONCE", Backtick(nonce, "nonce"))
     .Set("TABLE", Backtick(p.table, "--table"))
     .Set("TARGET", Backtick(p.target, "--target"))
     .Set("TARGET_TXT", TemplateBody(p.target, "--target"))
     .Set("COLUMNS", Backtick(p.columns, "--columns"))
     .Set("WHERE", Backtick(p.where, "--where"))
     .Set("CDSPARAMS", Backtick(p.cds_params, "--cds-params"))
     .Set("INIT", Backtick(p.init, "--init"))
     .Set("UPSERT", Bool(!insert)).Set("INSERT", Bool(insert))
     .Set("BATCH", Int(p.batch)).Set("MAXROWS", Int(p.maxrows))
     .Set("TRUNCATE", Bool(p.truncate)).Set("VERIFY", Bool(p.verify))
     .Set("PARALLEL", Bool(p.parallel))
     .Set("PARTCOL", Backtick(p.part_col, "--part-col"))
     .Set("JOBS", Int(p.jobs))
     .Set("KIND_D", Bool(p.target_kind == "duckdb"))
     .Set("KIND_P", Bool(p.target_kind == "parquet"))
     .Set("KIND_T", Bool(p.target_kind == "table"))
     .Set("DEST", Backtick(p.dest, "--dest"))
     .Set("PARTBY", Backtick(p.partition_by, "--partition-by"))
     // Only when it is asked for: ABAP of before does not know the field.
     .Set("SHRINK", p.allow_empty ? "\n      WITH p_shrnk  = abap_true" : "")
     .Set("RFCD", RfcdLine(p.destination, "p_rfcd  "))
     .Set("SERVER", ServerBlock(p.destination, kErrorLines));
    return t.Render();
}

std::vector<RegisterField> RegisterFields(const SyncState &s) {
    auto str = [](const std::string &name, const std::string &v, const char *flag) {
        return RegisterField{name, v, Backtick(v, flag)};
    };
    auto num = [](const std::string &name, long long v) {
        return RegisterField{name, std::to_string(v), Int(v)};
    };
    return {
        str("target", s.target, "<target>"),
        str("method", s.method, "--method"),
        str("source_from", s.source_from, "--source"),
        str("keys", s.keys, "--keys"),
        str("chg_col", s.chg_col, "--chg-col"),
        str("time_col", s.time_col, "--time-col"),
        str("wm_kind", s.wm_kind, "--wm-kind"),
        str("wm_value", s.wm_value, "--wm-value"),
        num("safety_secs", s.safety_secs),
        num("safety_units", s.safety_units),
        str("cadence", s.cadence, "--cadence"),
        str("extra", s.extra, "--extra"),
        // Left EMPTY when the operator did not say, so the server writes NULL
        // and the upsert leaves the stored value alone.
        str("log_enabled", s.log_enabled, "--log"),
        str("load_type_default", s.load_type_default, "--load-type-default"),
        str("allow_empty_reload", s.allow_empty_reload, "--allow-empty-reload"),
        // APE knobs (BRD FR-1). Same rule: unset travels as empty, and the
        // server coalesces it to the stored value on re-registration.
        str("subscriber_process", s.subscriber_process, "--subscriber-process"),
        num("chunk_size", s.chunk_size),
        str("wireformat", s.wireformat, "--wireformat"),
        str("allow_unreleased", s.allow_unreleased, "--allow-unreleased"),
        str("columns", s.columns, "--columns"),
    };
}

std::string RenderSyncRegister(const SyncState &s, const std::string &nonce,
                               const std::string &destination) {
    const std::string cls = "ZCL_ERPL_REV_CLI_C" + nonce;
    CheckClassName(cls);
    Template t(kRegister);
    std::string body;
    for (const auto &f : RegisterFields(s)) {
        body += "      " + f.name;
        body += std::string(18 > f.name.size() ? 18 - f.name.size() : 1, ' ');
        body += "= " + f.abap + "\n";
    }
    if (!body.empty()) body.pop_back();
    t.Set("CLASS", cls).Set("NONCE", Backtick(nonce, "nonce")).Set("REGFIELDS", body)
     .Set("SERVER", ServerBlock(destination, kErrorLines));
    return t.Render();
}

std::string RenderSyncRun(const std::string &target, const std::string &nonce,
                          const std::string &destination) {
    const std::string cls = "ZCL_ERPL_REV_CLI_S" + nonce;
    CheckClassName(cls);
    Template t(kSyncRun);
    t.Set("CLASS", cls).Set("NONCE", Backtick(nonce, "nonce"))
     .Set("ONE_TARGET", Backtick(target, "<target>"))
     // As a failed run line, so that it cannot read as "nothing was due".
     .Set("SERVER", ServerBlock(destination,
          "      out->write( |ERPL-CLI/{ lc_n } run=;error={ lv_nodest }| ).\n"));
    return t.Render();
}

std::string RenderJobCheck(const std::string &nonce, const std::string &destination) {
    const std::string cls = "ZCL_ERPL_REV_CLI_Q" + nonce;
    CheckClassName(cls);
    Template t(kJobCheck);
    t.Set("CLASS", cls).Set("NONCE", Backtick(nonce, "nonce"))
     .Set("JOB", TemplateBody(cli::JobName(destination, "DELTA"), "--destination"));
    return t.Render();
}

std::string RenderSchedule(long long minutes, bool remove, const std::string &nonce,
                           const std::string &destination) {
    const std::string cls = "ZCL_ERPL_REV_CLI_J" + nonce;
    CheckClassName(cls);
    Template t(kSchedule);
    t.Set("CLASS", cls).Set("NONCE", Backtick(nonce, "nonce"))
     .Set("MINUTES", Int(minutes))
     .Set("SCHED", Bool(!remove)).Set("UNSCHED", Bool(remove))
     .Set("RFCD", RfcdLine(destination, "p_rfcd "))
     .Set("SERVER", ServerBlock(destination,
          "      out->write( |ERPL-CLI/{ lc_n } msg=ERROR: { lv_nodest }| ).\n"));
    return t.Render();
}

std::string RenderDestination(const std::string &destination, const std::string &program_id,
                              const std::string &gwservice, const std::string &nonce) {
    const std::string cls = "ZCL_ERPL_REV_CLI_E" + nonce;
    CheckClassName(cls);
    Template t(kDestination);
    // '...' literals: the parameters of the module are of type C.
    t.Set("CLASS", cls).Set("DEST", Apostrophe(destination, "--destination"))
     .Set("PROGRAM", Apostrophe(program_id, "--program-id"))
     .Set("GWSERV", Apostrophe(gwservice, "--gwserv"));
    return t.Render();
}

std::string RenderQueueDriver(const std::string &destination, const std::string &nonce) {
    const std::string cls = "ZCL_ERPL_REV_CLI_D" + nonce;
    CheckClassName(cls);
    Template t(kQueueDriver);
    t.Set("CLASS", cls).Set("SERVER", ServerBlock(destination,
          "      out->write( |ERPL-DRV count=0| ).\n"
          "      out->write( |ERPL-DRV error={ lv_nodest }| ).\n"));
    return t.Render();
}

// ---------------------------------------------------------------------------
// TempClassrun
// ---------------------------------------------------------------------------

namespace {
std::string Lower(std::string s) {
    for (char &c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}
} // namespace

TempClassrun::TempClassrun(const adt::Conn &conn, const std::string &kind_letter,
                           const std::string &nonce, bool keep)
    : conn_(conn), name_("ZCL_ERPL_REV_CLI_" + kind_letter + nonce), keep_(keep) {}

std::string TempClassrun::DeleteHint() const {
    // A non-interactive run without SAP_USER must not render `--user  `:
    // name the variable to export, using the SAP_USER convention the README
    // documents for every other verb.
    const std::string user = conn_.user.empty() ? "$SAP_USER" : conn_.user;
    return "uvx erpl-adt --host " + conn_.host + " --port " + conn_.port +
           " --user " + user + " --client " + conn_.client +
           " object delete /sap/bc/adt/oo/classes/" + Lower(name_);
}

std::string ActivationHint(const std::string &source) {
    if (source.find("=>use_destination(") == std::string::npos) return {};
    return "The ABAP objects in SAP may be older and know only ERPL_REV. Upgrade them first "
           "(erpl-rev setup). ";
}

std::string TempClassrun::Deploy(const std::string &source) {
    auto r = adt::CreateObject(conn_, "CLAS/OC", name_, "$TMP",
                               "erpl-rev CLI (temporary)");
    // Only SAP contact can leave a half-created object behind: when the
    // helper itself could not start, nothing exists in SAP, warning about
    // cleanup is noise on top of the real failure, and everything downstream
    // (write, activate, run) needs the same helper -- so fail fast with the
    // true cause instead of a downstream "did not activate".
    if (r.spawn_failed) return "erpl-adt could not be started";
    created_ = true;   // set even on failure: a half-created object still needs removing

    std::error_code ec;
    const auto dir = std::filesystem::temp_directory_path(ec) / "erpl-rev-cli";
    std::filesystem::create_directories(dir, ec);
    const auto file = dir / (Lower(name_) + ".abap");
    {
        std::ofstream out(file, std::ios::binary | std::ios::trunc);
        if (!out) return "cannot write " + file.string();
        out << source;
    }

    auto w = adt::WriteSource(conn_, name_, file.string());
    std::filesystem::remove(file, ec);
    if (!adt::ActivationSucceeded(w)) {
        // What SAP said comes first: a caller may show the beginning only.
        const std::string &said = r.ok() ? w.output : r.output;
        return said.substr(0, 800) + "\n" + ActivationHint(source) +
               "the generated ABAP did not activate. Run the same command with "
               "--print-abap to see it.";
    }
    return {};
}

std::string TempClassrun::Run(std::string &out) {
    auto r = adt::RunClass(conn_, name_);
    out = r.output;
    if (r.spawn_failed) return "erpl-adt could not be started";
    return {};
}

TempClassrun::~TempClassrun() {
    if (!created_) return;
    if (keep_) {
        std::fprintf(stderr, "erpl-rev: kept %s (--keep-generated).\n  Remove it with: %s\n",
                     name_.c_str(), DeleteHint().c_str());
        return;
    }
    auto r = adt::DeleteObject(conn_, "/sap/bc/adt/oo/classes/" + Lower(name_));
    if (!r.ok()) {
        // Never silently leak an object into a customer's system.
        std::fprintf(stderr,
                     "erpl-rev: WARNING could not delete the temporary class %s.\n"
                     "  Remove it with: %s\n",
                     name_.c_str(), DeleteHint().c_str());
    }
}

} // namespace erpl_rev::abapgen
