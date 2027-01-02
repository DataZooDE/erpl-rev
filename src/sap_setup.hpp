// `erpl-rev setup` and `erpl-rev doctor`.
//
// Getting the binary is now one command; getting the SAP side ready was an
// afternoon of reading four documents. These two commands close that gap as far
// as it can honestly be closed:
//
//   doctor  diagnoses the system and never writes to it. "Never writes" means
//           no repository object, destination, config or table is created or
//           changed: the only thing it executes on the system is the classrun
//           ZCL_ERPL_REV_DIAG, whose whole body is a STFC_CONNECTION ping.
//   setup   diagnoses, shows what it intends to change, asks, does it, and then
//           proves a round trip actually worked before claiming success.
//           `--dry-run` stops after printing the plan and is read-only in the
//           same sense as doctor. Every write is preceded by either a terminal
//           confirmation or an explicit `--yes`; `--non-interactive` alone means
//           "do not prompt", not "yes".
//
// Two things genuinely cannot be automated from a client, and pretending
// otherwise would produce confusing failures rather than a working system: the
// gateway's `reginfo` allow-list (an OS file, or SMGW in the GUI) and the
// `gw/acl_mode` / `gw/reg_info` profile parameters (which need an instance
// restart). For those, setup emits a filled-in handout for whoever holds Basis
// rights -- the exact lines, for this host, with nothing left to compose.
#pragma once

#include <functional>

#include "cli_common.hpp"
#include <string>
#include <string_view>
#include <vector>

#ifndef ERPL_REV_VERSION
#define ERPL_REV_VERSION "dev"
#endif

namespace erpl_rev::setup {

// Resolved from flags > environment > config file > prompt. The *_set flags
// record "came from the command line" so the resolver can apply that precedence
// without confusing an explicit empty value with an absent one.
struct Options : cli::ConnOptions {
    std::string package;      // "$TMP" or e.g. ZERPL_CORE; empty = decide by diagnosis
    // The workbench request every created object is recorded on. Required for a
    // transportable package and meaningless for $TMP: SAP refuses to record a
    // local object on a request, and refuses to create a transportable one
    // without one -- with an HTTP 500 that names neither cause.
    std::string transport;
    std::string program_id;   // gateway PROGRAM_ID, default ERPL_REV
    std::string gwhost, gwserv;
    // The name of the server this call is about; empty = ERPL_REV.
    std::string destination;
    bool package_set = false, program_set = false, transport_set = false;
    bool gwhost_set = false, gwserv_set = false;
    // Name of the erpl-tunnel secret the SERVER reaches the gateway through,
    // if any. Empty is the normal case. doctor cannot probe such a gateway --
    // the forward lives in the server process, not this one -- so this exists
    // to stop it claiming it can.
    std::string tunnel_secret;
    bool tunnel_secret_set = false;
    // The host the SERVER will register from, which is what the Basis handout's
    // reginfo HOST= must name. Defaults to this machine's hostname, which is
    // right only when the CLI and the server run in the same place -- and the
    // documented layout is that they often do not. Getting this wrong hands
    // Basis a line that allows the wrong machine and refuses the right one.
    std::string server_host;
    bool server_host_set = false;

    bool print_runbook = false;
    bool save_password = false;
    // The release this program is; no flag, a test sets it.
    std::string version = ERPL_REV_VERSION;
};

// Consume one option if it belongs to setup/doctor. Returns false if the flag is
// none of ours, so the caller can report it as unknown.
bool ParseOption(const std::string &key, bool has_inline,
                 const std::function<std::string()> &take_value, Options &o);

// Help text for the setup/doctor flags, appended to the main --help.
void PrintHelp();

// Exit codes: 0 ready / work done, 1 something needs attention, 2 misuse.
int RunDoctor(Options o);
int RunSetup(Options o);

// ---------------------------------------------------------------------------
// Exposed for tests: the diagnosis model and the pure functions over it. The
// planner and the runbook are decided entirely by these structs, so every branch
// can be exercised without an SAP system.
// ---------------------------------------------------------------------------

// The check model is setup's, but the status vocabulary is shared with every
// other command that prints a report line.
using Status = cli::Status;

struct Check {
    std::string id;      // stable identifier, e.g. "sap.adt"
    std::string title;   // one line, what was checked
    std::string detail;  // what was found
    std::string remedy;  // what to do about it; empty when Ok
    Status status = Status::Unknown;
};

// One erpl-rev destination as ZCL_ERPL_REV_DIAG saw it.
struct ServerSeen {
    std::string name, id, says, opts;
    int rc = 0;
    bool two = false;   // two servers answer under it
};

struct Diagnosis {
    std::vector<ServerSeen> servers;
    bool lists_servers = false;   // the probe is of this version or newer
    int functions = 0;            // Z_DUCKDB_* modules present
    // The ABAP objects as they are in SAP, compared with those of this program.
    // `unread` could not be read, so nothing is known about them.
    std::vector<std::string> missing, differ, unread;
    std::string unread_why;
    std::string release;          // that wrote the objects in SAP; "" if not said
    bool mkfm_changed = false;    // carried over to the second plan of one run
    std::vector<Check> checks;
    bool have_uvx = false;
    bool adt_reachable = false;
    bool objects_present = false;
    bool no_engine = false;       // SAP's replication engine (APE/DHAPE) is not there
    bool probe_present = false;   // ZCL_ERPL_REV_DIAG, the round-trip probe
    std::string probe_refused;    // SAP's answer when it is there and did not start
    bool destination_ok = false;
    bool gateway_reachable = false;
    // True when reachability could not be established either way, because the
    // gateway is reached through a tunnel this process does not hold. Distinct
    // from `not reachable`: it must not produce a remedy telling the operator
    // to go and look at firewalls.
    bool gateway_unknown = false;
    bool stms_available = false;
    // Can the ADT user create and activate a class? setup deploys ABAP, and the
    // sync/replicate commands generate one, so both need S_DEVELOP. Unknown
    // until the probe class is deployed and has been asked.
    Status develop_auth = Status::Unknown;

    const Check *Find(const std::string &id) const;
    bool AnyFailed() const;
};

// What setup intends to do, derived from a Diagnosis. Pure; no I/O.
struct Plan {
    bool deploy_objects = false;
    std::vector<std::string> objects;   // the ones to write, in the order of the assets
    std::string mkfm_by_hand;           // the step left when MKFM must not run now
    bool create_function_group = false;
    bool run_mkfm = false;
    bool run_setup_class = false;
    // Re-render and redeploy just ZCL_ERPL_REV_SETUP before running it. The
    // program id and gateway service are baked into that class at deploy
    // time, so a system deployed under other values would otherwise re-run
    // the stale class, which re-asserts the old values and fails the check
    // against the requested ones.
    bool refresh_setup_class = false;
    // Create the destination of another server than ERPL_REV, and only that.
    bool create_destination = false;
    // The ABAP in SAP is older: deploy, then diagnose and plan once more.
    bool ask_again = false;
    std::string target_package;        // resolved "$TMP" or ZERPL_CORE
    bool needs_transport = false;      // the package is transportable
    std::string transport;             // the request to record on; empty for $TMP
    // Why setup must not run at all. Non-empty means the flags contradict each
    // other badly enough that proceeding would half-create objects on the SAP
    // system -- which is exactly what a missing transport does.
    std::string blocked;
    std::vector<std::string> manual_steps;  // what a human must still do, in order
    bool nothing_to_do = false;
};

Plan MakePlan(const Diagnosis &d, const Options &o);

// What the output of ZCL_ERPL_REV_DIAG says, with `destination` the server
// asked about: probe_present, destination_ok, lists_servers, functions, servers.
void ReadProbe(const std::string &output, const std::string &destination, Diagnosis &d);

// Is the source in SAP the one of this program? CR, trailing blanks and empty
// lines at the end do not count, nor do the values setup renders into an object.
bool SameSource(std::string_view name, const std::string &ours, const std::string &theirs);

// The release named in the source of ZCL_ERPL_REV_DIAG, "" if it names none.
std::string ReleaseOf(const std::string &diag_source);

// erpl-rev-basis-handout.md, with the name for another server than ERPL_REV.
std::string HandoutName(const std::string &destination);

// Why --package and --transport cannot both be honoured, or "" when they can.
// Pure and diagnosis-free, so setup can refuse a bad pair of flags before it
// spends twenty seconds interrogating the SAP system about it.
std::string TransportConflict(const std::string &package, const std::string &transport);

// The Basis handout, rendered from the diagnosis. `server_host` is how the SAP
// gateway will see this machine -- it goes into the reginfo line verbatim.
std::string RenderBasisHandout(const Diagnosis &d, const Options &o,
                               const std::string &server_host);

// The Z_DUCKDB_* modules ZCL_ERPL_REV_MKFM is expected to leave behind, by
// name. Counting them is not enough: one module reporting success eight times
// counts the same as eight modules reporting once.
const std::vector<std::string> &FunctionModuleNames();

// Did the classruns actually do their job?
//
// Neither ABAP class fails the process when its work fails: ZCL_ERPL_REV_SETUP
// swallows RFC_MODIFY_TCPIP_DESTINATION behind `EXCEPTIONS OTHERS = 9` and
// ZCL_ERPL_REV_MKFM catches cx_root, so both exit 0 having achieved nothing.
// Trusting the exit code would let setup report success over a system with no
// destination and no function modules. Both classes do print what they found
// afterwards, so the outcome is read out of the output instead.
//
// `why` receives a human-readable reason when the answer is false.
bool SetupClassSucceeded(const std::string &output, const std::string &program_id,
                         const std::string &gwservice, std::string &why);
bool MkfmSucceeded(const std::string &output, const std::vector<std::string> &expected,
                   std::string &why);

// May the user start ZCL_ERPL_REV_CLIDRV? From the `driver ` line of the same
// output; Unknown when there is none.
Status DriverAuthFromProbe(const std::string &output);

// Read the S_DEVELOP verdict out of ZCL_ERPL_REV_DIAG's output. Unknown when
// the probe said nothing about it -- an older probe, or one that never ran.
Status DevelopAuthFromProbe(const std::string &output);

} // namespace erpl_rev::setup
