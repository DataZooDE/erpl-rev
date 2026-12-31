// Pieces shared by every erpl-rev subcommand.
//
// These all began life inside sap_setup.cpp's anonymous namespace, which was
// fine while `setup` and `doctor` were the only commands. They are here now
// because a terminal prompt, a config file and a connection flag are not
// setup's private business -- every command needs them, and the alternative to
// moving them was copying them.
#pragma once

#include <filesystem>
#include <functional>
#include <map>
#include <string>

#include "adt.hpp"

namespace erpl_rev::cli {

// ---------------------------------------------------------------------------
// Terminal
// ---------------------------------------------------------------------------

enum class Status { Ok, Warn, Fail, Unknown };

// The six-character badge a check line starts with, e.g. "[  ok  ]".
const char *Mark(Status s);

bool IsTty();
std::string Env(const char *key);

// Prompt with a default; an empty line takes the default.
std::string Prompt(const std::string &label, const std::string &fallback);

// Read a secret without echoing it. A password typed in the clear is a password
// shoulder-surfed, and one passed as a flag is visible in the process list to
// every user on the box.
std::string PromptSecret(const std::string &label);

bool Confirm(const std::string &question, bool assume_yes);

// The one line of `output` starting with `prefix`, or empty. Deciding anything
// from a substring found *somewhere* in a tool's output is how a diagnostic
// echo of an expected value turns into a false pass.
std::string LineStartingWith(const std::string &output, const std::string &prefix);

// ---------------------------------------------------------------------------
// Network
// ---------------------------------------------------------------------------

// Can this machine open a TCP connection there? Answered before anything is
// deployed, because "the destination exists but nothing ever connects" is the
// most expensive failure to debug after the fact.
bool TcpReachable(const std::string &host, const std::string &port);

// A loopback TCP port nothing is listening on, or 0 if one cannot be found.
// Used to pick the near end of an optional tunnel forward so the operator never
// has to keep a port number in step with anything. Inherently a hint rather than
// a reservation -- the port is released before the caller binds it -- which is
// fine here because the only racer would be another process on the same host,
// and the forward fails loudly at boot if it loses.
int FreeLoopbackPort();

// How the outside world sees this machine; "<this-host>" if it cannot be told.
std::string LocalHostname();

// ---------------------------------------------------------------------------
// Config file: `key = value`, one per line, `#` comments. Deliberately not a
// TOML/YAML parser -- this holds a handful of scalars, and adding a dependency
// and a parse-error surface to store a handful of scalars is a poor trade.
// ---------------------------------------------------------------------------

using ConfigMap = std::map<std::string, std::string>;

std::filesystem::path ConfigPath();
ConfigMap ReadConfig();
bool WriteConfig(const ConfigMap &kv);

// Write `body` to `p` at mode 0600, atomically. The obvious version --
// truncate, write, chmod -- leaves a window in which a file holding a secret
// is world-readable, and a truncated file if the process dies mid-write.
// Exposed because `setup` scaffolds an init-file that may carry a tunnel key.
bool WriteSecretFile(const std::filesystem::path &p, const std::string &body);

// ---------------------------------------------------------------------------
// Connection options, shared by every command that can reach SAP.
//
// `setup::Options` derives from this, so `--sap-host` and friends are declared
// once and mean the same thing everywhere.
// ---------------------------------------------------------------------------

struct ConnOptions {
    std::string host, port, client, user, password;
    // "came from the command line", so the resolver can tell an explicit empty
    // value from an absent one.
    bool host_set = false, port_set = false, client_set = false;
    bool user_set = false, password_set = false;

    bool dry_run = false;
    bool non_interactive = false;
    bool assume_yes = false;
    bool json = false;        // legacy alias for --format json
    int timeout_s = 600;      // erpl-adt --timeout; its own default of 120 truncates real work
    std::string adt_path;     // --adt-path: an explicit erpl-adt executable
};

// Consume one connection/behaviour flag. Returns false if the key is none of
// ours, so the caller can offer it to the next module and ultimately report it
// as unknown.
bool ParseConnOption(const std::string &key,
                     const std::function<std::string()> &take_value, ConnOptions &o);

// The precedence rule, in one place: flag (set and non-empty) > environment >
// config file > built-in default.
std::string Pick(const ConfigMap &cfg, const std::string &flag, bool flag_set,
                 const char *env_key, const char *cfg_key, const std::string &def);

// Resolve host/port/client/user/password only. Prompts for user and password
// when allowed and still missing.
void ResolveConn(ConnOptions &o, const ConfigMap &cfg, bool allow_prompt);

adt::Conn ToAdtConn(const ConnOptions &o);

// ---------------------------------------------------------------------------
// The destination: the one name of a server. More than one server can work at
// one SAP system, each with its own name and its own database.
// ---------------------------------------------------------------------------

constexpr const char *kDefaultDestination = "ERPL_REV";

// Turns `name` into capital letters. "" when it is allowed, else why not.
std::string CheckDestination(std::string &name);
std::string CheckProgramId(const std::string &program_id, const std::string &destination);

// What a command works with: the name asked for (flag or environment), else
// what the server says, else ERPL_REV. `why` is set when the two differ.
std::string ResolveDestination(const std::string &asked, const std::string &server,
                               const std::string &where, std::string &why);

// A program id given at the same or a higher level than the destination wins;
// otherwise the program id is the destination.
std::string ResolveProgramId(const std::string &flag_pid, const std::string &flag_dest,
                             const std::string &env_pid, const std::string &env_dest,
                             const std::string &cfg_pid);

// The database file of a server that is not given one, so that two servers in
// one folder do not take the same: erpl-rev.duckdb, erpl-rev-ERPL_REV_QA.duckdb.
std::string DefaultDbPath(const std::string &destination);

// The background job of this server: ERPL_REV_DELTA, ERPL_REV_QA_DAEMON, ...
std::string JobName(const std::string &destination, const std::string &what);

// Eight random hex characters, new with each start of a server.
std::string NewServerId();

// The answer to STFC_CONNECTION, at most 255 characters. SAP asks once more than
// `registrations` to find a second server under the same name.
std::string PingAnswer(const std::string &request, const std::string &id, int registrations,
                       const std::string &destination);

// ---------------------------------------------------------------------------
// Server state file -- how a CLI process finds the running server.
//
// This exists because of one awkward fact: when quack generates its own token,
// that token lives *only* in a startup log line. Without a file to read it
// from, `erpl-rev sql` cannot authenticate against a server started with no
// arguments -- which is the configuration almost everyone will have.
//
// Written 0600 (it holds the token), atomically, at quack start; removed at
// shutdown. A stale file whose pid is dead is treated as absent and deleted.
// ---------------------------------------------------------------------------

struct ServerState {
    std::string db_path;
    std::string quack_listen;   // e.g. "quack:localhost:9494"
    std::string quack_token;
    std::string version;
    std::string started_at;     // ISO-8601 UTC
    long pid = 0;
    std::string destination = kDefaultDestination;
};

// One file per destination: server.json for ERPL_REV, else server-<name>.json.
// $XDG_RUNTIME_DIR/erpl-rev/server.json, else $XDG_STATE_HOME, else
// ~/.local/state; %LOCALAPPDATA%\erpl-rev\server.json on Windows.
std::filesystem::path ServerStatePath(const std::string &destination = kDefaultDestination);

bool WriteServerState(const ServerState &s);

// False when the file is absent, unparseable, or names a pid that is no longer
// alive -- in the last case the stale file is removed first.
bool ReadServerState(ServerState &out, const std::string &destination = kDefaultDestination);

// The running server a command means. With a name, that one. Without: ERPL_REV
// and no other. `why` is set when it does not run but other servers do.
bool FindServerState(const std::string &destination, ServerState &out, std::string &why);

// Removes the file only if this process wrote it, or nobody alive did.
void RemoveServerState(const std::string &destination = kDefaultDestination);

// Is this pid a live process owned by us?
bool ProcessAlive(long pid);

} // namespace erpl_rev::cli
