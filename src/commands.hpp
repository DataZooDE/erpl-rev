// The subcommands that operate a running erpl-rev.
//
// Everything the product can do was reachable only from SAP GUI: a report to
// run SQL, a report to load a table, a report to register and run sync jobs.
// On a headless server none of that is reachable, which is what these close.
#pragma once

#include <chrono>
#include <functional>
#include <string>
#include <utility>
#include <vector>

#include "cli_common.hpp"
#include "table_render.hpp"
#include "tui_model.hpp"

#ifndef ERPL_REV_NO_TUI
#include <ftxui/dom/elements.hpp>
#endif

namespace erpl_rev::cmd {

struct Options : cli::ConnOptions {
    // Where the data is. Empty means "work it out" -- see dbc::Detect.
    std::string db_path;
    std::string quack_url;
    std::string quack_token;
    // Which server, by name. Empty until UseServer has asked it.
    std::string destination;

    render::Format format = render::Format::Table;
    bool format_set = false;

    long long limit = -1;      // -1 = per-format default, 0 = unbounded
    bool count = false;        // drain for an exact total
    std::string file;          // sql --file
    bool print_abap = false;
    bool keep_generated = false;
    bool quiet = false;
    // Queue the command and return without contacting SAP at all. The periodic
    // ERPL_REV_DELTA job drains the queue, so this path needs no SAP
    // authorisation whatsoever -- not even the right to run a classrun.
    bool queue_only = false;

    // Positional words after the verb, in order.
    std::vector<std::string> args;
};

bool ParseOption(const std::string &key, const std::function<std::string()> &take,
                 Options &o);

void PrintHelp();

// Which erpl-rev server this command works with: --destination, else
// ERPL_REV_DESTINATION, else what the server says, else ERPL_REV. Fills
// o.destination and returns 0, or says why not and returns the exit code.
int UseServer(Options &o);

// The start of a `sql` command printed for the person to type next: it always
// names the server, so that a variable in that shell cannot pick another one.
std::string SqlCommand(const Options &o);

// Exit codes: 0 verified success, 1 verified failure, 2 misuse, 3 unknown.
// Build the JSON a queued command carries. Exposed for tests: these values are
// user input, and they travel through a SQL literal and then an ABAP JSON
// reader, so the escaping has to survive both.
std::string BuildParams(const std::vector<std::pair<std::string, std::string>> &kv);

// The first `--word` in `args` that subcommand `sub` never reads, or "" when
// every one of them is recognised. `sub` is the command as typed: "replicate",
// "sync create", "sync schedule", ...
//
// main() collects these words without knowing them -- sync and replicate mirror
// a many-tab SAP selection screen, and redeclaring thirty flags there would
// duplicate the whole surface -- so the check has to live with the command that
// does know them. Exposed for tests.
std::string UnknownFlag(const std::vector<std::string> &args, const std::string &sub);

// Whether `sync create --method` names a runnable delta method, matched
// case-insensitively. CDC is deliberately absent: the trigger tier has its own
// `erpl-rev cdc` verb. Exposed for tests.
bool IsSyncMethod(const std::string &method);

// Did the driver class run at all? It always writes a line that begins with
// `ERPL-DRV`. SAP reports a refused start as ordinary console output with HTTP
// 200, so the class run alone proves nothing. Exposed for tests.
bool DriverRan(const std::string &output);

// The error with which the driver itself stopped, before it claimed a command
// (`ERPL-DRV id=;...;error=..` or `ERPL-DRV error=..`), or "" when there is
// none. A line with an id is about that command, which may be another one than
// ours. When the RFC leg fails, the row stays PENDING and says nothing, while
// this line says everything. Exposed for tests.
std::string DriverErrorFromOutput(const std::string &output);

// A queued command's row, as the CLI reads it back.
struct CommandState {
    std::string status, result, error;
};

// Read a command's row through `read` until no driver is executing it any more,
// or `limit` has passed. Drivers running at the same time share one queue, so
// the command this CLI queued may well be running in another CLI's driver when
// its own driver returns: RUNNING then means "not yet", not "failed". Returns
// false when the row could not be read. PENDING is not waited for: after a
// driver has drained the queue, it means nothing claimed the command. Exposed
// for tests.
bool AwaitCommand(const std::function<bool(CommandState &)> &read, CommandState &out,
                  std::chrono::milliseconds limit, std::chrono::milliseconds poll);

// Single-verb entry points, exposed for tests so dry-run and validation can
// be asserted without a server: with --dry-run they must return 0 having
// written nothing and contacted nothing.
int SyncSetWm(Options &o, const std::string &target);
int SyncPreview(Options &o, const std::string &target);
int SyncValidate(Options &o, const std::string &target);
int SyncUnpark(Options &o, const std::string &target);
int SyncDrop(Options &o, const std::string &target);

// Whether `sync <sub>` can touch SAP. The read-only verbs inspect local
// DuckDB state only and must not trigger credential resolution (which prompts
// on an interactive terminal). Exposed for tests.
bool SyncNeedsSapConn(const std::string &sub);

// The `sync --help` / `sync <sub> --help` text. Returned, not printed, so
// tests can assert on the exact words operators read. Unknown subs get the
// overview rather than an error: asking for help must never fail.
std::string SyncHelpText(const std::string &sub);

int RunSql(Options o);
int RunSync(Options o);

// The operator verbs. Everything they do reaches DuckDB, but they go through
// the SAP command queue like every other verb: one path for all operator
// commands, drained by the ABAP driver, which then calls a server-side PLAN
// action. The work still happens in one server-side transaction -- the queue
// carries the request, not the work.
int RunDaemon(Options o);   // start | stop | status
int RunSub(Options o);      // create | advance | ls
int RunRetain(Options o);   // prune a target's change log
int RunCdc(Options o);      // status | repair
int RunMass(Options o);     // run --split
int RunTop(Options o);      // the replication monitor

// The monitor's one frame as an element tree, factored out of RunTop so a
// script can assert on exactly what `--once` prints: rendering through
// Screen::Create(Dimension::Fit) like the real path, not a second formatter
// that could drift from the first. `throughput_box` is the graph pane
// builder (unused when `graph_on` is false); `term_cols` is the live width,
// ignored when `once` fixes the frame at 80.
#ifndef ERPL_REV_NO_TUI
ftxui::Element RenderTopDocument(const tui::Snapshot &snap, int selected,
                                 const std::string &action_note, bool graph_on,
                                 const std::function<ftxui::Element(int)> &throughput_box,
                                 bool once, int term_cols);
#endif

// `abap export <dir>` -- write the embedded ABAP sources out as files, for any
// delivery route that is not `setup` pushing them over ADT.
int RunAbap(Options o);
int RunReplicate(Options o);

} // namespace erpl_rev::cmd
