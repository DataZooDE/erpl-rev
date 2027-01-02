// `erpl-rev sync` and `erpl-rev replicate` — the CLI counterparts of the
// Z_ERPL_REV_DELTA and Z_ERPL_REV_REPLICATE reports.
//
// Reading job state is a local question and goes straight to DuckDB. Anything
// that makes SAP *read source data* has to run in SAP, and the only ABAP entry
// point erpl-adt offers is a parameterless class -- so those go through a
// generated, deployed, deleted classrun.
#include <algorithm>
#include <chrono>
#include <cstdio>
#include <iterator>
#include <thread>

#include "abap_codegen.hpp"
#include "abap_skeletons.hpp"
#include <cctype>

#include "commands.hpp"
#include "load_type.hpp"
#include "ape_validate.hpp"
#include "db_client.hpp"
#include "json_util.hpp"

namespace erpl_rev::cmd {

std::string BuildParams(const std::vector<std::pair<std::string, std::string>> &kv) {
    std::string j = "{";
    for (const auto &[k, v] : kv) {
        if (j.size() > 1) j += ",";
        j += json::QuoteString(k) + ":" + json::QuoteString(v);
    }
    return j + "}";
}

bool SyncNeedsSapConn(const std::string &sub) {
    return sub != "ls" && sub != "show";
}

std::string SyncHelpText(const std::string &sub) {
    if (sub == "create") {
        return
            "erpl-rev sync create <target> --method M --source S --keys K [flags]\n"
            "  Register a sync target. Methods: SNAPSHOT, WATERMARK, INSERT_ONLY,\n"
            "  CHANGEDOC, CDC (then `erpl-rev cdc provision`), APE_FULL, APE_DELTA.\n"
            "  --source S             SAP table, CDS entity (APE) or query.\n"
            "  --keys K               Comma-separated key columns.\n"
            "  --chg-col C            CHANGEDOC change-pointer column.\n"
            "  --wm-kind DATE|TIMESTAMP  WATERMARK column kind.\n"
            "  --wm-value V           WATERMARK start position.\n"
            "  --cadence <spec>       e.g. hourly (default), minutely.\n"
            "  --columns a,b          Load only these columns (client-side projection).\n"
            "  --time-col C           INSERT_ONLY commit-timestamp column.\n"
            "  --safety-secs N / --safety-units U\n"
            "  --load-type-default T  Fallback load type for the first cycle.\n"
            "  --subscriber-process P APE subscriber process.\n"
            "  --chunk-size N         Rows per package.\n"
            "  --wireformat F         Transfer format.\n"
            "  --extra K=V            Extra driver parameter (repeatable).\n"
            "  --log / --no-log       Per-cycle logging.\n"
            "  --allow-empty-reload / --no-allow-empty-reload\n"
            "                         Let an empty read empty the target\n"
            "                         (SNAPSHOT, APE_FULL, a full reload).\n"
            "  --allow-unreleased     Skip the release gate (audited).\n"
            "  Server flags: --dry-run (describe only), -y/--yes,\n"
            "  --non-interactive, --db, --quack-url, --quack-token.\n";
    }
    return
        "erpl-rev sync <sub> [flags]   (`sync <sub> --help` prints the flags)\n"
        "  ls                     List registered targets with lag and health.\n"
        "  show <target>          One target in detail.\n"
        "  create                 Register a target (see `sync create --help`).\n"
        "  run <target>           Replicate now.\n"
        "  preview <target>       Sample rows without writing.\n"
        "  validate <target>      Cell-by-cell parity check.\n"
        "  set-wm <target>        Move the watermark.\n"
        "  schedule               Periodic runs.\n"
        "  unpark <target>        Release a parked target.\n"
        "  drop <target>          Erase subscription and state (keeps the table).\n";
}

bool IsSyncMethod(const std::string &method) {
    static const char *kMethods[] = {"SNAPSHOT", "WATERMARK", "INSERT_ONLY",
                                     "CHANGEDOC", "CDC", "APE_FULL", "APE_DELTA"};
    std::string upper = method;
    for (auto &c : upper)
        c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
    for (const char *k : kMethods)
        if (upper == k) return true;
    return false;
}

bool DriverRan(const std::string &output) {
    return !cli::LineStartingWith(output, "ERPL-DRV").empty();
}

std::string DriverErrorFromOutput(const std::string &output) {
    for (const char *own : {"ERPL-DRV id=;", "ERPL-DRV error="}) {
        const std::string line = cli::LineStartingWith(output, own);
        if (line.empty()) continue;
        // To the end of the output: the driver stops after this line, and a
        // message of SAP may have several.
        const size_t at = output.find("error=", output.find(line));
        if (at == std::string::npos) continue;
        std::string err = output.substr(at + 6);
        err.erase(err.find_last_not_of("\r\n") + 1);
        return err;
    }
    return {};
}

std::string UnknownFlag(const std::vector<std::string> &args, const std::string &sub) {
    // name, takes_value. A value-taking flag's value is the next word, and a
    // value may itself look like a flag (`--where=--x`), so it is skipped
    // rather than examined.
    struct Spec { const char *name; bool takes_value; };
    static const Spec kReplicate[] = {
        {"--table", true},        {"--target", true},     {"--columns", true},
        {"--where", true},        {"--cds-params", true}, {"--init", true},
        {"--mode", true},         {"--part-col", true},   {"--dest", true},
        {"--partition-by", true}, {"--target-kind", true}, {"--batch", true},
        {"--maxrows", true},      {"--jobs", true},       {"--wait", true},
        {"--parallel", false},    {"--no-verify", false}, {"--no-truncate", false},
        {"--detach", false},      {"--allow-empty-reload", false},
    };
    static const Spec kSyncCreate[] = {
        {"--method", true},   {"--source", true},  {"--keys", true},
        {"--chg-col", true},  {"--wm-kind", true}, {"--wm-value", true},
        {"--cadence", true},  {"--extra", true},   {"--safety-secs", true},
        {"--time-col", true}, {"--safety-units", true},
        {"--log", false},     {"--no-log", false},
        {"--load-type-default", true},
        {"--allow-empty-reload", false}, {"--no-allow-empty-reload", false},
        {"--subscriber-process", true}, {"--chunk-size", true},
        {"--wireformat", true}, {"--allow-unreleased", false},
        {"--columns", true},
    };
    static const Spec kSyncSchedule[] = {
        {"--every", true}, {"--remove", false},
    };
    // `run` selects which of the four load types the cycle is. Note the value is
    // NOT validated here -- this table only knows flag names -- so the caller
    // checks it against load_type.hpp before anything contacts SAP.
    static const Spec kSyncRun[] = {
        {"--load-type", true},
    };
    static const Spec kSyncSetWm[]  = { {"--wm-value", true} };
    static const Spec kSyncPreview[] = { {"--rows", true} };
    static const Spec kSyncValidate[] = { {"--full", false}, {"--sample-rows", true} };
    static const Spec kDaemon[]     = { {"--tick", true}, {"--workers", true} };
    static const Spec kSub[]        = { {"--target", true}, {"--sink", true},
                                        {"--dedup-keys", true} };
    static const Spec kMass[]       = { {"--split", true}, {"--limit-rows", true},
                                        {"--target", true}, {"--source", true},
                                        {"--limit-mb", true}, {"--time-unit", true},
                                        {"--part-col", true},
                                        {"--allow-empty-reload", false},
                                        {"--jobs", true}, {"--server-group", true} };
    static const Spec kCdc[]        = { {"--target", true}, {"--all", false},
                                        {"--mode", true}, {"--reconcile", false},
                                        {"--replace", false} };
    static const Spec kRetain[]     = { {"--target", true}, {"--window-days", true} };

    const Spec *known = nullptr;
    size_t count = 0;
    if (sub == "replicate")           { known = kReplicate;    count = std::size(kReplicate); }
    else if (sub == "sync create")    { known = kSyncCreate;   count = std::size(kSyncCreate); }
    else if (sub == "sync schedule")  { known = kSyncSchedule; count = std::size(kSyncSchedule); }
    else if (sub == "sync run" || sub == "sync run-due")
                                      { known = kSyncRun;      count = std::size(kSyncRun); }
    else if (sub == "sync set-wm")    { known = kSyncSetWm;    count = std::size(kSyncSetWm); }
    else if (sub == "sync preview")   { known = kSyncPreview;  count = std::size(kSyncPreview); }
    else if (sub == "sync validate") { known = kSyncValidate; count = std::size(kSyncValidate); }
    // unpark takes a target and nothing else, so any flag is unknown.
    else if (sub == "sync unpark")   { known = nullptr;      count = 0; }
    // drop takes a target and nothing else, so any flag is unknown.
    else if (sub == "sync drop")     { known = nullptr;      count = 0; }
    else if (sub.rfind("daemon", 0) == 0) { known = kDaemon; count = std::size(kDaemon); }
    else if (sub.rfind("sub", 0) == 0)    { known = kSub;    count = std::size(kSub); }
    else if (sub == "retain")             { known = kRetain; count = std::size(kRetain); }
    else if (sub.rfind("cdc", 0) == 0)    { known = kCdc;    count = std::size(kCdc); }
    else if (sub.rfind("mass", 0) == 0)   { known = kMass;   count = std::size(kMass); }
    else if (sub.rfind("daemon", 0) == 0)  { known = kDaemon;  count = std::size(kDaemon); }
    else if (sub.rfind("sub", 0) == 0)     { known = kSub;     count = std::size(kSub); }
    else if (sub.rfind("mass", 0) == 0)    { known = kMass;    count = std::size(kMass); }
    else if (sub.rfind("cdc", 0) == 0)     { known = kCdc;     count = std::size(kCdc); }
    else if (sub.rfind("retain", 0) == 0)  { known = kRetain;  count = std::size(kRetain); }
    // ls / show read no flags of their own; count stays 0, so any `--word` at
    // all is unknown -- which is the right answer for them.

    for (size_t i = 0; i < args.size(); i++) {
        if (args[i].rfind("--", 0) != 0) continue;   // a positional, e.g. the target
        const Spec *hit = nullptr;
        for (size_t k = 0; k < count; k++)
            if (args[i] == known[k].name) { hit = &known[k]; break; }
        if (!hit) return args[i];
        if (hit->takes_value) i++;
    }
    return {};
}

namespace {

// --dry-run and --print-abap show and change nothing.
bool Preview(const Options &o) { return o.dry_run || o.print_abap; }

// Ask before changing anything, exactly as setup does. --non-interactive means
// "do not prompt me", never "yes".
int ConsentGate(const Options &o, const std::string &what) {
    if (o.assume_yes || Preview(o)) return 0;
    // Also for ERPL_REV: the person may have meant another server.
    const std::string at = " (server " + o.destination + ")";
    if (cli::IsTty() && !o.non_interactive) {
        if (cli::Confirm(what + at + "?", false)) return 0;
        std::printf("Aborted; nothing was changed.\n");
        return 1;
    }
    std::printf("Refusing to %s%s without confirmation: there is no terminal to ask\n"
                "on. Re-run with --yes if that is what you meant, or with --dry-run\n"
                "to see what would happen.\n", what.c_str(), at.c_str());
    return 2;
}

// Queue a command as data and let ZCL_ERPL_REV_CLIDRV run it.
//
// This is the path that needs no right to create or change ABAP: the parameters
// go into a DuckDB table as JSON and are read by a class that is already
// deployed, so nothing is generated, created or deleted in SAP. Falls back to the
// codegen path when the driver is not there (issue #85).
//
// Returns the command id, or 0 if the queue could not be written.
long long QueueCommand(Options &o, const std::string &verb, const std::string &params_json,
                       std::string &why) {
    try {
        const auto ep = dbc::Detect(o.db_path, o.quack_url, o.quack_token, o.destination);
        auto db = dbc::Db::Open(ep);
        const QueryResult r = db.Query(
            "INSERT INTO _erpl_rev_cli_cmd (cmd_id, verb, params) VALUES "
            "(nextval('_erpl_rev_cli_seq'), " + dbc::SqlLiteral(verb) + ", " +
            dbc::SqlLiteral(params_json) + ") RETURNING cmd_id");
        if (r.rows.empty()) { why = "the command queue accepted no row"; return 0; }
        const auto colon = r.rows[0].find(':');
        return colon == std::string::npos ? 0 : std::atoll(r.rows[0].substr(colon + 1).c_str());
    } catch (const std::exception &e) {
        why = e.what();
        return 0;
    }
}

// Read a finished command back out of the queue.
bool CommandResult(Options &o, long long id, std::string &status,
                   std::string &result, std::string &error) {
    try {
        const auto ep = dbc::Detect(o.db_path, o.quack_url, o.quack_token, o.destination);
        auto db = dbc::Db::Open(ep);
        const QueryResult r = db.Query(
            "SELECT status, coalesce(result,'') AS result, coalesce(error,'') AS error "
            "FROM _erpl_rev_cli_cmd WHERE cmd_id = " + std::to_string(id));
        if (r.rows.empty()) return false;
        // ParseRows, not a hand-rolled scan. The previous one took the first '"'
        // after the key and the next '"' after that, so a result value
        // containing an escaped quote was cut at the first one. Harmless while
        // every result was a plain sentence; it truncated every operator
        // command whose result is JSON to three characters.
        const auto parsed = json::ParseRows("[" + r.rows[0] + "]");
        if (parsed.empty()) return false;
        for (const auto &c : parsed[0]) {
            if (c.key == "status") status = c.value;
            else if (c.key == "result") result = c.value;
            else if (c.key == "error") error = c.value;
        }
        return !status.empty();
    } catch (...) {
        return false;
    }
}

// Take a command back that no driver has claimed, so that no later run of the
// driver executes what was reported as failed. False when it was claimed in the
// meantime, or when the queue could not be written; `why` then says which.
bool WithdrawCommand(Options &o, long long id, const std::string &error, std::string &why) {
    try {
        const auto ep = dbc::Detect(o.db_path, o.quack_url, o.quack_token, o.destination);
        auto db = dbc::Db::Open(ep);
        return !db.Query("UPDATE _erpl_rev_cli_cmd SET status = 'ERROR', finished_ts = now(), "
                         "error = " + dbc::SqlLiteral(error) + " WHERE cmd_id = " +
                         std::to_string(id) + " AND status = 'PENDING' RETURNING cmd_id")
                    .rows.empty();
    } catch (const std::exception &e) {
        why = e.what();
        return false;
    }
}

// What to tell a person whose driver class SAP did not start. SAP's own words
// come first: they are in the language of the user, so nothing here tries to
// recognise them.
std::string NotStarted(const Options &o, const std::string &output) {
    std::string said = output.substr(0, 800);
    said.erase(said.find_last_not_of(" \t\r\n") + 1);
    const bool second = !o.destination.empty() && o.destination != cli::kDefaultDestination;
    return "SAP did not start the driver class" +
           std::string(second ? "" : " ZCL_ERPL_REV_CLIDRV") + ". " +
           (said.empty() ? "It gave no output." : "It answered:\n  " + said) +
           "\nIf a right is missing, " + (o.user.empty() ? "the SAP user" : o.user) +
           " needs, beside the rights for ADT:\n" +
           (second ? "  S_DEVELOP   ACTVT 01, 02, 03, 06 and 16, OBJTYPE CLAS, "
                     "OBJNAME ZCL_ERPL_REV_CLI_*\n"
                   : "  S_DEVELOP   ACTVT 03 and 16, OBJTYPE CLAS, OBJNAME ZCL_ERPL_REV_CLIDRV\n") +
           "  S_ABPLNGVS  ACTVT 16, ABP_LNG_VS one blank (standard ABAP)\n"
           "With --queue-only the periodic " + cli::JobName(o.destination, "DELTA") +
           " job runs the command, and the CLI needs no right in SAP.";
}

// Deploy, run, and read back a nonce-tagged result. `out` gets the raw console
// output so a caller can show it when the parse finds nothing.
int RunGenerated(const Options &o, const std::string &kind, const std::string &source,
                 const std::string &nonce, std::string &out) {
    if (o.print_abap) {
        std::fputs(source.c_str(), stdout);
        return 0;
    }
    // Same nonce as the render: the class name is baked into the source.
    abapgen::TempClassrun cls(cli::ToAdtConn(o), kind, nonce, o.keep_generated);
    const std::string err = cls.Deploy(source);
    if (!err.empty()) {
        std::fprintf(stderr, "erpl-rev: %s\n", err.c_str());
        return 1;
    }
    const std::string rerr = cls.Run(out);
    if (!rerr.empty()) {
        std::fprintf(stderr, "erpl-rev: %s\n", rerr.c_str());
        return 1;
    }
    if (abapgen::ResultLines(out, nonce).empty()) {
        // Exit code 0 from erpl-adt proves nothing: a classrun answers HTTP 500
        // with a body on a short dump, and that body can contain anything.
        std::fprintf(stderr,
                     "erpl-rev: the ABAP produced no result line for this run.\n%s\n",
                     out.substr(0, 800).c_str());
        return 1;
    }
    return 0;
}

bool HasFlag(const Options &o, const std::string &name) {
    return std::find(o.args.begin(), o.args.end(), name) != o.args.end();
}

std::string Field(const Options &o, const std::string &name, const std::string &def = "") {
    for (size_t i = 0; i + 1 < o.args.size(); i++)
        if (o.args[i] == name) return o.args[i + 1];
    return def;
}

// Reject a `--flag` this subcommand does not read, rather than ignore it.
// Ignoring is worse than it sounds: a flag that silently does nothing looks
// like it worked. `replicate --queue-only` on a build predating that flag
// printed no complaint and quietly took the generated-ABAP path instead --
// the command appeared to run, against a different code path than asked for.
int RefuseUnknownFlags(const Options &o, const std::string &sub) {
    const std::string bad = UnknownFlag(o.args, sub);
    if (bad.empty()) return 0;
    std::fprintf(stderr, "erpl-rev %s: unknown option '%s'. Try --help.\n",
                 sub.c_str(), bad.c_str());
    return 2;
}

// Is the pre-deployed driver available? Cheap and cached: one ADT search.
bool DriverAvailable(const Options &o) {
    static int cached = -1;
    if (cached >= 0) return cached == 1;
    auto r = adt::Run(cli::ToAdtConn(o), {"search", "ZCL_ERPL_REV_CLIDRV"});
    cached = (r.ok() && r.output.find("ZCL_ERPL_REV_CLIDRV") != std::string::npos) ? 1 : 0;
    return cached == 1;
}

// ZCL_ERPL_REV_CLIDRV takes no parameter, so for another server than ERPL_REV a
// temporary class names it and drains its queue. That needs S_DEVELOP.
adt::Result RunDriver(const Options &o) {
    if (o.destination.empty() || o.destination == cli::kDefaultDestination)
        return adt::RunClass(cli::ToAdtConn(o), "ZCL_ERPL_REV_CLIDRV");
    const std::string nonce = abapgen::MakeNonce();
    abapgen::TempClassrun cls(cli::ToAdtConn(o), "D", nonce, o.keep_generated);
    adt::Result r;
    std::string err = cls.Deploy(abapgen::RenderQueueDriver(o.destination, nonce));
    if (err.empty()) err = cls.Run(r.output);
    if (!err.empty()) {
        r.exit_code = 1;
        r.output = err;
    } else {
        r.exit_code = 0;
    }
    return r;
}

// Queue a command, then get it executed: ask the driver to run now if we may,
// otherwise leave it for the periodic heartbeat. Reports which happened,
// because "queued, the job will pick it up within a minute" is a different
// answer from "done" and should not be dressed up as one.
int RunViaDriver(Options &o, const std::string &verb, const std::string &params) {
    // Here for every verb that has no preview of its own.
    if (Preview(o)) {
        std::printf("Would queue the command %s %s for server %s. Nothing was changed.\n",
                    verb.c_str(), params.c_str(), o.destination.c_str());
        return 0;
    }
    std::string why;
    const long long id = QueueCommand(o, verb, params, why);
    if (id == 0) {
        std::fprintf(stderr, "erpl-rev: could not queue the command: %s\n", why.c_str());
        return 1;
    }

    if (o.queue_only) {
        // Deliberately no SAP call: this is the path for a caller with no SAP
        // authorisation at all.
        std::printf("Queued as command %lld. The periodic %s job will run it.\n"
                    "  %s \"SELECT status, result, error FROM _erpl_rev_cli_cmd "
                    "WHERE cmd_id = %lld\"\n",
                    id, cli::JobName(o.destination, "DELTA").c_str(), SqlCommand(o).c_str(), id);
        return 3;   // queued; the outcome is not known yet
    }

    auto r = RunDriver(o);
    if (!r.ok()) {
        // Never cut off: the advice must stand beside what SAP said.
        std::string needs;
        if (!o.destination.empty() && o.destination != cli::kDefaultDestination)
            needs = "  " + o.destination +
                    " needs the ABAP objects of this version and a user with S_DEVELOP.\n";
        std::printf("Queued as command %lld. Could not run the driver directly\n"
                    "  (%s),\n"
                    "%s"
                    "  so the periodic %s job will pick it up. Watch it with:\n"
                    "    %s \"SELECT * FROM _erpl_rev_cli_cmd WHERE cmd_id = %lld\"\n",
                    id, r.output.substr(0, 300).c_str(), needs.c_str(),
                    cli::JobName(o.destination, "DELTA").c_str(), SqlCommand(o).c_str(), id);
        return 3;   // queued, outcome not yet known
    }

    CommandState st;
    const auto read = [&](CommandState &s) {
        return CommandResult(o, id, s.status, s.result, s.error);
    };
    if (!AwaitCommand(read, st, std::chrono::seconds(o.timeout_s), std::chrono::seconds(1))) {
        std::fprintf(stderr, "erpl-rev: command %lld left no result row.\n", id);
        return 1;
    }
    if (st.status == "PENDING") {
        // Nothing claimed the command although the class run "succeeded".
        const bool ran = DriverRan(r.output);
        const std::string msg = ran ? DriverErrorFromOutput(r.output) : NotStarted(o, r.output);
        if (msg.empty()) {
            std::printf("Command %lld is still waiting: the driver was busy with older commands.\n"
                        "  The next run of the driver executes it. Watch it with:\n"
                        "    %s \"SELECT * FROM _erpl_rev_cli_cmd WHERE cmd_id = %lld\"\n",
                        id, SqlCommand(o).c_str(), id);
            return 3;   // queued, outcome not yet known
        }
        if (WithdrawCommand(o, id, msg, why)) {
            std::fprintf(stderr, "erpl-rev: %s\nCommand %lld was taken back and will not run later.\n",
                         msg.c_str(), id);
            return 1;
        }
        if (!why.empty()) {
            std::fprintf(stderr, "erpl-rev: %s\nCommand %lld could not be taken back (%s), so a later "
                                 "run of the driver may execute it.\n",
                         msg.c_str(), id, why.c_str());
            return 1;
        }
        // Another driver, such as the periodic job, claimed it just now.
        if (!AwaitCommand(read, st, std::chrono::seconds(o.timeout_s), std::chrono::seconds(1))) {
            std::fprintf(stderr, "erpl-rev: command %lld left no result row.\n", id);
            return 1;
        }
    }
    const std::string &status = st.status, &result = st.result, &error = st.error;
    if (status == "RUNNING") {
        std::printf("Command %lld is still being executed by another driver. Watch it with:\n"
                    "    %s \"SELECT * FROM _erpl_rev_cli_cmd WHERE cmd_id = %lld\"\n",
                    id, SqlCommand(o).c_str(), id);
        return 3;   // outcome not yet known
    }
    if (status != "DONE") {
        std::fprintf(stderr, "erpl-rev: %s\n", (error.empty() ? status : error).c_str());
        return 1;
    }
    std::printf("%s\n", result.c_str());
    return 0;
}

} // namespace

bool AwaitCommand(const std::function<bool(CommandState &)> &read, CommandState &out,
                  std::chrono::milliseconds limit, std::chrono::milliseconds poll) {
    const auto until = std::chrono::steady_clock::now() + limit;
    for (;;) {
        if (!read(out)) return false;
        if (out.status != "RUNNING" || std::chrono::steady_clock::now() >= until) return true;
        std::this_thread::sleep_for(poll);
    }
}

// ---------------------------------------------------------------------------
// sync ls / show — read-only, local
// ---------------------------------------------------------------------------

static int SyncList(Options &o) {
    const auto ep = dbc::Detect(o.db_path, o.quack_url, o.quack_token, o.destination);
    if (!o.quiet) std::fprintf(stderr, "erpl-rev: %s\n", ep.why.c_str());
    auto db = dbc::Db::Open(ep);
    // `due` mirrors zcl_erpl_rev_delta=>due: micro:<s> -> s seconds, hourly ->
    // 3600, nightly -> 86400, manual -> never.
    const QueryResult r = db.Query(
        "SELECT target, method, source_from, cadence, status, "
        "       last_run_ts, rows_applied, "
        "       CASE WHEN cadence = 'manual' THEN false "
        "            WHEN last_run_ts IS NULL THEN true "
        "            ELSE epoch(now() - last_run_ts) >= "
        "                 CASE WHEN cadence LIKE 'micro:%' "
        "                        THEN TRY_CAST(substr(cadence, 7) AS BIGINT) "
        "                      WHEN cadence = 'hourly'  THEN 3600 "
        "                      WHEN cadence = 'nightly' THEN 86400 "
        "                      ELSE NULL END END AS due, "
        "       last_error "
        "FROM _erpl_rev_delta_state ORDER BY target",
        o.limit < 0 ? 0 : o.limit);
    std::fputs(render::Render(r, o.format).c_str(), stdout);
    return 0;
}

static int SyncShow(Options &o, const std::string &target) {
    const auto ep = dbc::Detect(o.db_path, o.quack_url, o.quack_token, o.destination);
    if (!o.quiet) std::fprintf(stderr, "erpl-rev: %s\n", ep.why.c_str());
    auto db = dbc::Db::Open(ep);
    const QueryResult s = db.Query(
        "SELECT * FROM _erpl_rev_delta_state WHERE target = " + dbc::SqlLiteral(target));
    if (s.rows.empty()) {
        std::fprintf(stderr, "erpl-rev: no sync job named '%s'.\n", target.c_str());
        return 1;
    }
    std::fputs(render::Render(s, o.format).c_str(), stdout);

    const QueryResult h = db.Query(
        "SELECT started_at, run_type, method, status, rows_applied, duration_ms, error_text "
        "FROM erpl_rev_run_stats WHERE target = " + dbc::SqlLiteral(target) +
        " ORDER BY started_at DESC LIMIT 10");
    if (!h.rows.empty()) {
        std::printf("\nrecent runs\n");
        std::fputs(render::Render(h, o.format).c_str(), stdout);
    }

    // A CDS view can hold the condition that decides which rows leave SAP, so
    // show the text in force. A server from before v12 has no such table.
    try {
        const QueryResult d = db.Query(
            // Two first runs at once can both start a row with the same text:
            // what counts is since when no other text was in force.
            "WITH d AS (SELECT d.* FROM _erpl_rev_source_def d JOIN _erpl_rev_delta_state s "
            "ON d.source = upper(trim(s.source_from)) WHERE s.target = " +
            dbc::SqlLiteral(target) + "), "
            "newest AS (FROM d ORDER BY first_used_ts DESC LIMIT 1) "
            "SELECT CAST(min(d.first_used_ts) AS VARCHAR) AS since, any_value(n.definition) AS definition "
            "FROM d, newest n WHERE d.first_used_ts > coalesce((SELECT max(o.first_used_ts) FROM d o "
            "WHERE o.fingerprint <> n.fingerprint), '-infinity'::TIMESTAMPTZ) HAVING count(*) > 0");
        for (const auto &row : json::ParseRows("[" + (d.rows.empty() ? "" : d.rows[0]) + "]")) {
            // SAP appends its own notes to the text when it activates a view.
            std::string text = row.at(1).value.substr(0, row.at(1).value.find("/*+[internal]"));
            text.erase(text.find_last_not_of(" \r\n") + 1);
            std::printf("\nsource definition, in force since %s\n%s\n",
                        row.at(0).value.c_str(), text.c_str());
        }
    } catch (const std::exception &e) {
        std::fprintf(stderr, "erpl-rev: the source definition cannot be read: %s\n", e.what());
    }
    return 0;
}

// ---------------------------------------------------------------------------
// sync create / run / schedule — SAP
// ---------------------------------------------------------------------------

static int SyncCreate(Options &o, const std::string &target) {
    abapgen::SyncState st;
    st.target      = target;
    st.method      = Field(o, "--method");
    st.source_from = Field(o, "--source");
    st.keys        = Field(o, "--keys");
    st.chg_col     = Field(o, "--chg-col");
    st.wm_kind     = Field(o, "--wm-kind");
    st.wm_value    = Field(o, "--wm-value");
    st.cadence     = Field(o, "--cadence", "nightly");
    st.extra       = Field(o, "--extra");
    st.time_col    = Field(o, "--time-col");
    const std::string safety = Field(o, "--safety-secs");
    if (!safety.empty()) st.safety_secs = std::atoll(safety.c_str());
    const std::string units = Field(o, "--safety-units");
    if (!units.empty()) st.safety_units = std::atoll(units.c_str());
    // Tri-state: --log, --no-log, or neither. "Neither" has to survive all the
    // way to the server as NULL, or every registration asserts the flag and a
    // re-registration for an unrelated reason turns a target's change log off.
    auto tri = [&](const char *on, const char *off) -> std::string {
        if (HasFlag(o, on)) return "true";
        if (HasFlag(o, off)) return "false";
        return "";
    };
    st.log_enabled        = tri("--log", "--no-log");
    st.allow_empty_reload = tri("--allow-empty-reload", "--no-allow-empty-reload");
    st.subscriber_process = Field(o, "--subscriber-process");
    const std::string chunk = Field(o, "--chunk-size");
    if (!chunk.empty()) st.chunk_size = std::atoll(chunk.c_str());
    st.wireformat         = Field(o, "--wireformat");
    st.columns            = Field(o, "--columns");
    // Present-tense opt-in (BRD §6 AC-4): stated on this call or the release
    // gate re-enforces. No --no- form: absence is the safe default.
    st.allow_unreleased   = HasFlag(o, "--allow-unreleased") ? "true" : "";
    st.load_type_default  = Field(o, "--load-type-default");
    if (!st.load_type_default.empty() && st.load_type_default != "D" &&
        st.load_type_default != "F" && st.load_type_default != "I" &&
        st.load_type_default != "L") {
        std::fprintf(stderr,
                     "erpl-rev sync create: --load-type-default must be D, F, I or L.\n");
        return 2;
    }

    if (st.method.empty() || st.source_from.empty() || st.keys.empty()) {
        std::fprintf(stderr,
                     "erpl-rev sync create: --method, --source and --keys are required.\n");
        return 2;
    }

    // Before any consent prompt or SAP contact: a typo should cost an error,
    // not a password prompt and a persisted row that fails two steps later at
    // run.
    if (!IsSyncMethod(st.method)) {
        std::fprintf(stderr,
                     "erpl-rev sync create: unknown method '%s'.\n"
                     "  Valid methods: SNAPSHOT, WATERMARK, INSERT_ONLY, CHANGEDOC, "
                     "CDC, APE_FULL, APE_DELTA.\n",
                     st.method.c_str());
        return 2;
    }

    // Static APE rules fire here, before any consent prompt or SAP contact: a
    // typo should cost an error, not a password prompt and a prepared graph.
    // sync create has no filter channel, so has_filter stays false; the
    // refusal is armed for the graph-spec builder that does (Phase 2).
    if (ape::IsApeMethod(st.method)) {
        ape::ApeRegistration ar;
        ar.method = st.method;
        ar.source = st.source_from;
        ar.keys = st.keys;
        ar.subscriber_process = st.subscriber_process;
        ar.cadence = st.cadence;
        ar.wireformat = st.wireformat;
        ar.chunk_size = st.chunk_size;
        ar.columns = st.columns;
        const std::string err = ape::ValidateRegistration(ar);
        if (!err.empty()) {
            std::fprintf(stderr, "erpl-rev sync create: %s\n", err.c_str());
            return 2;
        }
    }

    if (!o.print_abap && !o.dry_run && (o.queue_only || DriverAvailable(o))) {
        if (const int rc = ConsentGate(o, "Register sync job '" + st.target + "' on " + o.host))
            return rc;
        // Rendered from the SAME list as the generated-ABAP path, so the two
        // writers of this surface cannot drift again. Backticks are the ABAP
        // literal form; the queue carries plain values.
        // The RAW form, from the same list the generated-ABAP path renders. This
        // used to take the rendered ABAP and strip the backticks back off to
        // recover the value it had started with -- which works only while every
        // rendering is trivially reversible, and a tri-state flag is not.
        std::vector<std::pair<std::string, std::string>> kv;
        for (const auto &f : abapgen::RegisterFields(st)) kv.push_back({f.name, f.raw});
        const std::string j = BuildParams(kv);
        return RunViaDriver(o, "sync_register", j);
    }
    const std::string nonce = abapgen::MakeNonce();
    const std::string src = abapgen::RenderSyncRegister(st, nonce, o.destination);
    if (o.print_abap) { std::fputs(src.c_str(), stdout); return 0; }
    if (o.dry_run) {
        // Configuration syntax only: whether the SAP source exists is proven
        // at the first cycle, not here, and nothing is written.
        std::printf("Would register sync job '%s' (%s over %s).\n"
                    "  Configuration syntax only; the SAP source is not checked.\n",
                    st.target.c_str(), st.method.c_str(), st.source_from.c_str());
        return 0;
    }
    if (const int rc = ConsentGate(o, "Register sync job '" + st.target + "' on " + o.host))
        return rc;

    std::string out;
    if (const int rc = RunGenerated(o, "C", src, nonce, out)) return rc;

    const std::string status = abapgen::ResultField(out, nonce, "status");
    const std::string err = abapgen::ResultField(out, nonce, "error");
    if (status != "ok") {
        std::fprintf(stderr, "erpl-rev sync create: rejected by SAP: %s\n", err.c_str());
        return 1;
    }
    std::printf("Registered '%s'.\n", st.target.c_str());
    return 0;
}

static int SyncRun(Options &o, const std::string &target) {
    // The flag whitelist above passes any value through, so this is the only
    // thing between `--load-type Z` and a run that quietly does the wrong thing.
    // Checked before the consent gate: a typo should cost an error, not a
    // password prompt and a wrong job.
    std::string load_type = Field(o, "--load-type");
    if (!load_type.empty()) {
        if (!IsValidLoadTypeCode(load_type)) {
            std::fprintf(stderr, "erpl-rev sync run: %s\n",
                         [&] { try { ParseLoadType(load_type); } catch (const std::exception &e) {
                                   return std::string(e.what()); } return std::string(); }().c_str());
            return 2;
        }
        load_type = LoadTypeCode(ParseLoadType(load_type));
    }
    if (!o.print_abap && !o.dry_run && (o.queue_only || DriverAvailable(o))) {
        if (const int rc = ConsentGate(o, target.empty()
                                              ? "Run every due sync job on " + o.host
                                              : "Run sync job '" + target + "' on " + o.host))
            return rc;
        return RunViaDriver(o, "sync_run",
                            BuildParams({{"target", target}, {"load_type", load_type}}));
    }
    const std::string nonce = abapgen::MakeNonce();
    const std::string src = abapgen::RenderSyncRun(target, nonce, o.destination);
    if (o.print_abap) { std::fputs(src.c_str(), stdout); return 0; }
    if (o.dry_run) {
        std::printf("Would run %s.\n",
                    target.empty() ? "every due sync job" : ("sync job '" + target + "'").c_str());
        return 0;
    }
    if (const int rc = ConsentGate(o, target.empty()
                                          ? "Run every due sync job on " + o.host
                                          : "Run sync job '" + target + "' on " + o.host))
        return rc;

    std::string out;
    if (const int rc = RunGenerated(o, "S", src, nonce, out)) return rc;

    int failures = 0, ran = 0;
    for (const auto &[k, v] : abapgen::ResultLines(out, nonce)) {
        if (k != "run") continue;
        ran++;
        std::printf("  %s\n", v.c_str());
        if (v.find(";error=") != std::string::npos &&
            v.substr(v.rfind(";error=") + 7).size() > 0)
            failures++;
    }
    if (ran == 0) std::printf("Nothing was due.\n");
    return failures ? 1 : 0;
}

static int SyncSchedule(Options &o) {
    const bool remove = HasFlag(o, "--remove");
    const std::string every = Field(o, "--every");
    if (!remove && every.empty()) {
        std::fprintf(stderr, "erpl-rev sync schedule: --every <minutes> or --remove.\n");
        return 2;
    }
    // All of it, and nothing that the job could not be planned with.
    const bool whole = every.size() <= 6 && every.find_first_not_of("0123456789") == std::string::npos;
    const long long minutes = every.empty() ? 1 : (whole ? std::atoll(every.c_str()) : 0);
    if (minutes < 1) {
        std::fprintf(stderr, "erpl-rev sync schedule: --every %s is not a whole number of minutes "
                             "from 1 on.\n", every.c_str());
        return 2;
    }
    const std::string job = cli::JobName(o.destination, "DELTA");

    if (!o.print_abap && !o.dry_run && (o.queue_only || DriverAvailable(o))) {
        if (const int rc = ConsentGate(o, std::string(remove ? "Remove" : "Install") +
                                              " the periodic job on " + o.host))
            return rc;
        const std::string j = BuildParams({{"minutes", std::to_string(minutes)},
                                           {"remove", remove ? "true" : "false"}});
        return RunViaDriver(o, "schedule", j);
    }
    const std::string nonce = abapgen::MakeNonce();
    const std::string src = abapgen::RenderSchedule(minutes, remove, nonce, o.destination);
    if (o.print_abap) { std::fputs(src.c_str(), stdout); return 0; }
    if (o.dry_run) {
        std::printf("Would %s the periodic job %s%s.\n",
                    remove ? "remove" : "install", job.c_str(),
                    remove ? "" : (" every " + std::to_string(minutes) + " min").c_str());
        return 0;
    }
    if (const int rc = ConsentGate(o, std::string(remove ? "Remove" : "Install") +
                                          " the periodic job on " + o.host))
        return rc;

    std::string out;
    if (const int rc = RunGenerated(o, "J", src, nonce, out)) return rc;

    const std::string msg = abapgen::ResultField(out, nonce, "msg");
    if (msg.rfind("ERROR:", 0) == 0) {
        std::fprintf(stderr, "erpl-rev sync schedule: %s\n", msg.c_str());
        return 1;
    }

    // "Submitted" is not "scheduled": the work happens in a background job that
    // can abort after this command has already returned. Ask SAP what actually
    // exists before claiming anything.
    std::printf("%s — verifying…\n", msg.c_str());
    std::this_thread::sleep_for(std::chrono::seconds(12));

    const std::string qn = abapgen::MakeNonce();
    std::string qout;
    if (const int rc = RunGenerated(o, "Q", abapgen::RenderJobCheck(qn, o.destination), qn, qout))
        return rc;
    const long long jobs = std::atoll(abapgen::ResultField(qout, qn, "jobs").c_str());

    if (remove && jobs == 0) { std::printf("Periodic job removed.\n"); return 0; }
    if (!remove && jobs >= 1) {
        std::printf("Periodic job %s is scheduled (every %lld min).\n", job.c_str(), minutes);
        return 0;
    }
    std::fprintf(stderr,
        "erpl-rev sync schedule: the job was submitted but SAP still reports %lld\n"
        "  periodic %s job(s) — the scheduling step did not take effect.\n"
        "  Check SM37 for an aborted ERPLCLI_* job, or do it from the GUI:\n"
        "  SE38 -> Z_ERPL_REV_DELTA -> %s.\n",
        jobs, job.c_str(), remove ? "p_unsch" : "p_sched + p_min");
    return 1;
}

int SyncSetWm(Options &o, const std::string &target);
int SyncPreview(Options &o, const std::string &target);
int SyncValidate(Options &o, const std::string &target);
int SyncUnpark(Options &o, const std::string &target);
int SyncDrop(Options &o, const std::string &target);

int RunSync(Options o) {
    const std::string sub = o.args.empty() ? "" : o.args.front();
    const std::string arg = o.args.size() > 1 && o.args[1].rfind("--", 0) != 0
                                ? o.args[1] : std::string();
    // -h/--help after the verb asks about the verb, not the server: answer
    // here, before flag validation can refuse the very flag being asked about.
    for (const auto &a : o.args)
        if (a == "--help" || a == "-h") {
            std::printf("%s", SyncHelpText(sub).c_str());
            return 0;
        }

    // Before anything that prompts or contacts SAP: a typo'd flag should cost
    // the user an error message, not a password prompt and a wrong job.
    if (const int rc = RefuseUnknownFlags(o, "sync " + sub)) return rc;
    if (const int rc = UseServer(o)) return rc;

    const auto cfg = cli::ReadConfig();
    // --queue-only never contacts SAP, so it must not prompt for a password to
    // write a row into a local database. Neither do the read-only verbs, for
    // the same reason: ls/show inspect local DuckDB state only.
    if (SyncNeedsSapConn(sub))
        cli::ResolveConn(o, cfg, !o.queue_only && !o.non_interactive && cli::IsTty());

    try {
        if (sub == "ls")            return SyncList(o);
        if (sub == "show")          return SyncShow(o, arg);
        if (sub == "create")        return SyncCreate(o, arg);
        if (sub == "run")           return SyncRun(o, arg);
        if (sub == "run-due")       return SyncRun(o, "");
        if (sub == "schedule")      return SyncSchedule(o);
        if (sub == "set-wm")        return SyncSetWm(o, arg);
        if (sub == "preview")       return SyncPreview(o, arg);
        if (sub == "validate")      return SyncValidate(o, arg);
        if (sub == "unpark")        return SyncUnpark(o, arg);
        if (sub == "drop")          return SyncDrop(o, arg);
    } catch (const abapgen::UnsafeValue &e) {
        std::fprintf(stderr, "erpl-rev: %s\n", e.what());
        return 2;
    } catch (const std::exception &e) {
        std::fprintf(stderr, "erpl-rev: %s\n", e.what());
        return 1;
    }
    std::fprintf(stderr,
                 "erpl-rev sync: expected ls, show, create, run, run-due, schedule, "
                 "set-wm, preview, validate, unpark or drop.\n");
    return 2;
}

int SyncSetWm(Options &o, const std::string &target) {
    const std::string wm = Field(o, "--wm-value");
    if (target.empty() || wm.empty()) {
        std::fprintf(stderr, "erpl-rev sync set-wm <target> --wm-value V\n"
                             "  Moves the target's position. The next cycle re-reads from "
                             "there.\n");
        return 2;
    }
    if (o.dry_run) {
        std::printf("Would set the watermark of '%s' to %s.\n", target.c_str(), wm.c_str());
        return 0;
    }
    if (const int rc = ConsentGate(o, "Set the watermark of '" + target + "' to " + wm)) return rc;
    return RunViaDriver(o, "set_wm", BuildParams({{"target", target}, {"wm_value", wm}}));
}

int SyncPreview(Options &o, const std::string &target) {
    if (target.empty()) {
        std::fprintf(stderr, "erpl-rev sync preview <target> [--rows N]\n");
        return 2;
    }
    if (o.dry_run) {
        std::printf("Would preview %s rows of '%s'.\n", Field(o, "--rows", "20").c_str(),
                    target.c_str());
        return 0;
    }
    return RunViaDriver(o, "preview",
                        BuildParams({{"target", target}, {"rows", Field(o, "--rows", "20")}}));
}

int SyncValidate(Options &o, const std::string &target) {
    if (target.empty()) {
        std::fprintf(stderr, "erpl-rev sync validate <target> [--full] [--sample-rows N]\n"
                             "  Compares the replica against SAP cell by cell. A replica that "
                             "is the\n  right size and the wrong content passes every count "
                             "check there is.\n");
        return 2;
    }
    if (o.dry_run) {
        std::printf("Would validate parity for '%s' (%s, %s rows).\n", target.c_str(),
                    HasFlag(o, "--full") ? "full" : "sample",
                    Field(o, "--sample-rows", "1000").c_str());
        return 0;
    }
    return RunViaDriver(o, "validate", BuildParams({
        {"target", target},
        {"mode", HasFlag(o, "--full") ? "full" : "sample"},
        {"sample_rows", Field(o, "--sample-rows", "1000")}}));
}

int SyncUnpark(Options &o, const std::string &target) {
    if (target.empty()) {
        std::fprintf(stderr, "erpl-rev sync unpark <target>\n"
                             "  Releases a parked target and clears its backoff.\n");
        return 2;
    }
    if (o.dry_run) {
        std::printf("Would release parked target '%s' and clear its backoff.\n", target.c_str());
        return 0;
    }
    return RunViaDriver(o, "unpark", BuildParams({{"target", target}}));
}

int SyncDrop(Options &o, const std::string &target) {
    if (target.empty()) {
        std::fprintf(stderr, "erpl-rev sync drop <target>\n"
                             "  Erases the SAP-side subscription and removes the local\n"
                             "  state row (FR-9). Refuses a target with a cycle in flight.\n"
                             "  The DuckDB target table itself is kept.\n");
        return 2;
    }
    if (o.dry_run) {
        std::printf("Would erase the subscription and state row of '%s' "
                    "(the DuckDB target table itself is kept).\n",
                    target.c_str());
        return 0;
    }
    return RunViaDriver(o, "sync_drop", BuildParams({{"target", target}}));
}

// ---------------------------------------------------------------------------
// daemon | sub | retain -- the operator verbs
//
// The engine behind these has been unit-tested since it was written and could
// not be invoked: no verb reached publish::Advance, publish::Retain or the
// daemon's control row, so subscriptions, retention and "is the daemon alive"
// were reachable only by hand-written SQL. The flag tables for them existed and
// were consulted by nothing, and the tests asserting on those tables passed
// while proving nothing about a reachable path.
// ---------------------------------------------------------------------------

int RunDaemon(Options o) {
    const std::string sub = o.args.empty() ? "" : o.args[0];
    if (const int rc = RefuseUnknownFlags(o, "daemon " + sub)) return rc;
    if (const int rc = UseServer(o)) return rc;
    const auto cfg = cli::ReadConfig();
    cli::ResolveConn(o, cfg, !o.queue_only && !o.non_interactive && cli::IsTty());

    if (sub == "start") {
        const std::string tick = Field(o, "--tick"), workers = Field(o, "--workers");
        return RunViaDriver(o, "daemon_start",
                            BuildParams({{"tick_secs", tick}, {"max_workers", workers}}));
    }
    if (sub == "stop")   return RunViaDriver(o, "daemon_stop", BuildParams({}));
    if (sub == "status") return RunViaDriver(o, "daemon_status", BuildParams({}));

    std::fprintf(stderr, "erpl-rev daemon: expected start, stop or status.\n");
    return 2;
}

int RunSub(Options o) {
    const std::string sub = o.args.empty() ? "" : o.args[0];
    const std::string name = o.args.size() > 1 ? o.args[1] : "";
    if (const int rc = RefuseUnknownFlags(o, "sub " + sub)) return rc;
    if (const int rc = UseServer(o)) return rc;
    const auto cfg = cli::ReadConfig();
    cli::ResolveConn(o, cfg, !o.queue_only && !o.non_interactive && cli::IsTty());

    if (sub == "create") {
        const std::string target = Field(o, "--target"), sink = Field(o, "--sink");
        if (name.empty() || target.empty() || sink.empty()) {
            std::fprintf(stderr, "erpl-rev sub create <name> --target T --sink SPEC\n"
                                 "  SPEC is PARQUET:/path:FULL or TABLE:name:APPEND.\n");
            return 2;
        }
        return RunViaDriver(o, "subs", BuildParams({{"op", "create"}, {"name", name},
                                                    {"target", target}, {"sink", sink}}));
    }
    if (sub == "advance") {
        if (name.empty()) { std::fprintf(stderr, "erpl-rev sub advance <name>\n"); return 2; }
        return RunViaDriver(o, "subs", BuildParams({{"op", "advance"}, {"name", name}}));
    }
    if (sub == "ls") return RunViaDriver(o, "subs", BuildParams({{"op", "ls"}}));

    std::fprintf(stderr, "erpl-rev sub: expected create, advance or ls.\n");
    return 2;
}

int RunMass(Options o) {
    const std::string sub = o.args.empty() ? "" : o.args[0];
    if (const int rc = RefuseUnknownFlags(o, "mass " + sub)) return rc;
    if (const int rc = UseServer(o)) return rc;
    const auto cfg = cli::ReadConfig();
    cli::ResolveConn(o, cfg, !o.queue_only && !o.non_interactive && cli::IsTty());

    if (sub != "run") {
        std::fprintf(stderr, "erpl-rev mass run --target T --source S --part-col C "
                             "[--split STRATEGY]\n"
                             "  [--allow-empty-reload]\n"
                             "  STRATEGY is records (default), size, time, fiscal, list or key.\n");
        return 2;
    }
    const std::string target = Field(o, "--target"), source = Field(o, "--source");
    if (target.empty() || source.empty()) {
        std::fprintf(stderr, "erpl-rev mass run: --target and --source are required.\n");
        return 2;
    }
    if (const int rc = ConsentGate(o, "Mass load '" + source + "' into '" + target + "'"))
        return rc;
    return RunViaDriver(o, "mass_run", BuildParams({
        {"target", target}, {"source", source},
        {"strategy", Field(o, "--split", "records")},
        {"part_col", Field(o, "--part-col")},
        {"limit_rows", Field(o, "--limit-rows", "100000")},
        {"limit_mb", Field(o, "--limit-mb")},
        {"time_unit", Field(o, "--time-unit")},
        {"allow_empty_reload", HasFlag(o, "--allow-empty-reload") ? "true" : "false"}}));
}

int RunCdc(Options o) {
    const std::string sub = o.args.empty() ? "" : o.args[0];
    if (const int rc = RefuseUnknownFlags(o, "cdc " + sub)) return rc;
    if (const int rc = UseServer(o)) return rc;
    const auto cfg = cli::ReadConfig();
    cli::ResolveConn(o, cfg, !o.queue_only && !o.non_interactive && cli::IsTty());

    const std::string target = Field(o, "--target");
    if ((sub == "status" || sub == "repair") && target.empty()) {
        std::fprintf(stderr, "erpl-rev cdc %s --target T\n", sub.c_str());
        return 2;
    }
    if (sub == "status")
        return RunViaDriver(o, "cdc_status", BuildParams({{"target", target}}));
    if (sub == "repair") {
        if (const int rc = ConsentGate(o, "Recreate the missing trigger objects of '" +
                                              target + "'"))
            return rc;
        return RunViaDriver(o, "cdc_repair", BuildParams({{"target", target}}));
    }
    // provision: the one step of the trigger tier that had no CLI at all, so the
    // tier a data engineer needs for physical deletes could only be reached by
    // writing ABAP. The source and the keys are NOT parameters here -- they are
    // already in the registry from `sync create`, and asking for them twice is
    // asking for two answers that can disagree.
    if (sub == "provision") {
        if (target.empty()) {
            std::fprintf(stderr,
                         "erpl-rev cdc provision --target T [--mode MODE] [--replace]\n"
                         "  Register the target first:\n"
                         "    erpl-rev sync create --target T --method CDC "
                         "--source ZTAB --keys CLIENT,ID\n");
            return 2;
        }
        std::string mode = Field(o, "--mode", "DELETE_ONLY");
        for (auto &c : mode) c = static_cast<char>(::toupper(static_cast<unsigned char>(c)));
        if (mode != "DELETE_ONLY" && mode != "KEYS_IUD" && mode != "IMAGE_IUD") {
            std::fprintf(stderr,
                         "erpl-rev cdc provision: --mode must be DELETE_ONLY, KEYS_IUD "
                         "or IMAGE_IUD (got '%s').\n"
                         "  DELETE_ONLY  deletes only; pair it with a watermark target\n"
                         "  KEYS_IUD     all three ops; logs the key, re-reads the row\n"
                         "  IMAGE_IUD    all three ops; logs the whole row image\n",
                         mode.c_str());
            return 2;
        }
        // This creates real database triggers on a real source table, which is
        // the most consequential thing any CLI verb here does to SAP.
        const bool replace = HasFlag(o, "--replace");
        if (const int rc = ConsentGate(
                o, (replace ? "Drop the triggers and the log of '" + target +
                                  "', with the changes not fetched yet, and create "
                            : std::string("Create ")) +
                       mode + " database triggers on the source of '" + target + "' (" + o.host + ")"))
            return rc;
        return RunViaDriver(o, "cdc_provision",
                            BuildParams({{"target", target}, {"mode", mode},
                                         {"replace", replace ? "true" : "false"}}));
    }
    std::fprintf(stderr, "erpl-rev cdc: expected provision, status or repair.\n");
    return 2;
}

int RunRetain(Options o) {
    if (const int rc = RefuseUnknownFlags(o, "retain")) return rc;
    if (const int rc = UseServer(o)) return rc;
    const auto cfg = cli::ReadConfig();
    cli::ResolveConn(o, cfg, !o.queue_only && !o.non_interactive && cli::IsTty());

    const std::string target = Field(o, "--target");
    if (target.empty()) {
        std::fprintf(stderr, "erpl-rev retain --target T [--window-days N]\n");
        return 2;
    }
    // Days on the command line, seconds on the wire: an operator thinks in days
    // and the engine's window is a duration.
    const std::string days = Field(o, "--window-days", "0");
    const long long secs = std::atoll(days.c_str()) * 86400;
    return RunViaDriver(o, "retain",
                        BuildParams({{"target", target}, {"window_secs", std::to_string(secs)}}));
}

// ---------------------------------------------------------------------------
// replicate
// ---------------------------------------------------------------------------

int RunReplicate(Options o) {
    // Before anything that prompts or contacts SAP: a typo'd flag should cost
    // the user an error message, not a password prompt and a wrong load.
    if (const int rc = RefuseUnknownFlags(o, "replicate")) return rc;
    if (const int rc = UseServer(o)) return rc;

    const auto cfg = cli::ReadConfig();
    cli::ResolveConn(o, cfg, !o.queue_only && !o.non_interactive && cli::IsTty());

    abapgen::ReplicateParams p;
    p.destination = o.destination;
    p.table       = Field(o, "--table");
    p.target      = Field(o, "--target");
    p.columns     = Field(o, "--columns");
    p.where       = Field(o, "--where");
    p.cds_params  = Field(o, "--cds-params");
    p.init        = Field(o, "--init");
    p.mode        = Field(o, "--mode", "UPSERT");
    p.part_col    = Field(o, "--part-col");
    p.dest        = Field(o, "--dest");
    p.partition_by = Field(o, "--partition-by");
    p.target_kind = Field(o, "--target-kind", "duckdb");
    const std::string batch = Field(o, "--batch"), maxrows = Field(o, "--maxrows"),
                      jobs = Field(o, "--jobs");
    if (!batch.empty())   p.batch = std::atoll(batch.c_str());
    if (!maxrows.empty()) p.maxrows = std::atoll(maxrows.c_str());
    if (!jobs.empty())    { p.jobs = std::atoll(jobs.c_str()); p.parallel = p.jobs > 1; }
    for (const auto &a : o.args) {
        if (a == "--parallel")  p.parallel = true;
        if (a == "--no-verify") p.verify = false;
        if (a == "--no-truncate") p.truncate = false;
        if (a == "--allow-empty-reload") p.allow_empty = true;
    }
    if (p.table.empty()) {
        std::fprintf(stderr, "erpl-rev replicate: --table is required.\n");
        return 2;
    }
    // The portions are loaded into an empty target and have no common limit.
    if (p.parallel && (!p.truncate || p.maxrows > 0)) {
        std::fprintf(stderr, "erpl-rev replicate: %s does not go together with --parallel/--jobs.\n",
                     p.truncate ? "--maxrows" : "--no-truncate");
        return 2;
    }
    if (p.target.empty()) {
        p.target = p.table;
        for (char &c : p.target) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    }

    try {
        if (!o.print_abap && !o.dry_run && (o.queue_only || DriverAvailable(o))) {
            if (const int rc = ConsentGate(o, "Load " + p.table + " into " + p.target +
                                                  " from " + o.host))
                return rc;
            const std::string j = BuildParams({
                {"table", p.table}, {"target", p.target}, {"columns", p.columns},
                {"where", p.where}, {"cds_params", p.cds_params}, {"init", p.init},
                {"mode", p.mode}, {"batch", std::to_string(p.batch)},
                {"maxrows", std::to_string(p.maxrows)},
                {"parallel", p.parallel ? "true" : "false"},
                {"jobs", std::to_string(p.jobs)}, {"part_col", p.part_col},
                {"truncate", p.truncate ? "true" : "false"},
                {"allow_empty_reload", p.allow_empty ? "true" : "false"}});
            // The driver runs replicate synchronously inside the classrun, which
            // is fine for the common case; --detach and the background-job path
            // remain available through the codegen route for very long loads.
            return RunViaDriver(o, "replicate", j);
        }
        const std::string nonce = abapgen::MakeNonce();
        const std::string src = abapgen::RenderReplicate(p, nonce);
        if (o.print_abap) { std::fputs(src.c_str(), stdout); return 0; }
        if (o.dry_run) {
            std::printf("Would load %s -> %s%s.\n", p.table.c_str(), p.target.c_str(),
                        p.parallel ? " (parallel)" : "");
            std::fputs(src.c_str(), stdout);
            return 0;
        }
        if (const int rc = ConsentGate(o, "Load " + p.table + " into " + p.target +
                                              " from " + o.host))
            return rc;

        std::string out;
        if (const int rc = RunGenerated(o, "R", src, nonce, out)) return rc;

        if (abapgen::ResultField(out, nonce, "status") != "submitted") {
            std::fprintf(stderr, "erpl-rev replicate: %s\n",
                         abapgen::ResultField(out, nonce, "error").c_str());
            return 1;
        }
        const std::string job = abapgen::ResultField(out, nonce, "job");
        std::printf("Submitted as SAP background job %s.\n", job.c_str());

        if (HasFlag(o, "--detach")) {
            std::printf("Watch it with: %s \"SELECT * FROM erpl_rev_run_stats "
                        "WHERE target = '%s' ORDER BY started_at DESC LIMIT 5\"\n",
                        SqlCommand(o).c_str(), p.target.c_str());
            return 0;
        }

        // Poll DuckDB rather than holding an HTTP connection: the load can run
        // for hours, and a dropped connection must not look like a failed load.
        const std::string wait_s = Field(o, "--wait");
        const long long wait = wait_s.empty() ? 3600 : std::atoll(wait_s.c_str());
        const auto ep = dbc::Detect(o.db_path, o.quack_url, o.quack_token, o.destination);
        auto db = dbc::Db::Open(ep);
        const auto t0 = std::chrono::steady_clock::now();
        while (true) {
            std::this_thread::sleep_for(std::chrono::seconds(2));
            const auto elapsed = std::chrono::duration_cast<std::chrono::seconds>(
                                     std::chrono::steady_clock::now() - t0).count();
            long long rows = 0;
            try {
                const QueryResult c = db.Query(
                    "SELECT count(*) AS n FROM " + dbc::SqlIdentifier(p.target));
                if (!c.rows.empty()) {
                    const auto pos = c.rows[0].find(':');
                    if (pos != std::string::npos)
                        rows = std::atoll(c.rows[0].substr(pos + 1).c_str());
                }
            } catch (...) {
                // The target is created inside the run; "does not exist" is 0 rows.
            }
            const QueryResult st = db.Query(
                "SELECT status, rows_applied, duration_ms, error_text "
                "FROM erpl_rev_run_stats WHERE target = " + dbc::SqlLiteral(p.target) +
                " ORDER BY started_at DESC LIMIT 1");
            if (!st.rows.empty() && st.rows[0].find("\"status\"") != std::string::npos &&
                elapsed > 2) {
                std::fputs(render::Render(st, o.format).c_str(), stdout);
                return st.rows[0].find("SUCCESS") != std::string::npos ? 0 : 1;
            }
            if (!o.quiet && cli::IsTty())
                std::fprintf(stderr, "\r  %s: %lld rows (%llds) ", p.target.c_str(),
                             rows, static_cast<long long>(elapsed));
            if (elapsed >= wait) {
                std::fprintf(stderr,
                    "\nerpl-rev: job %s has not reported completion after %llds.\n"
                    "  It may still be running -- SAP keeps working after this command\n"
                    "  gives up. Watch it with:\n"
                    "    %s \"SELECT * FROM erpl_rev_run_stats ORDER BY "
                    "started_at DESC LIMIT 5\"\n",
                    job.c_str(), wait, SqlCommand(o).c_str());
                return 3;   // unknown, deliberately not 1
            }
        }
    } catch (const abapgen::UnsafeValue &e) {
        std::fprintf(stderr, "erpl-rev: %s\n", e.what());
        return 2;
    } catch (const std::exception &e) {
        std::fprintf(stderr, "erpl-rev: %s\n", e.what());
        return 1;
    }
}

} // namespace erpl_rev::cmd
