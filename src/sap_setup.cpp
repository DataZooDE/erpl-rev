#include "sap_setup.hpp"
#include "rfc_contract.hpp"

#ifndef _WIN32
#include <fcntl.h>
#include <unistd.h>
#endif

#include "abap_assets.hpp"
#include "abap_codegen.hpp"
#include "abap_skeletons.hpp"
#include "adt.hpp"
#include "cli_common.hpp"
#include "json_util.hpp"
#include "tunnel.hpp"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <map>
#include <sstream>

#ifdef _WIN32
// winsock2 must precede windows.h, or windows.h pulls in the winsock 1.1
// declarations and every socket symbol collides.
#include <winsock2.h>
#include <ws2tcpip.h>   // addrinfo / getaddrinfo
#include <io.h>         // _isatty
#include <windows.h>
#else
#include <netdb.h>
#include <sys/socket.h>
#include <termios.h>
#include <unistd.h>
#endif

namespace erpl_rev::setup {
namespace {

// ---------------------------------------------------------------------------
// Credential resolution: flags > env > config > prompt.
// ---------------------------------------------------------------------------

void Resolve(Options &o, bool allow_prompt) {
    const auto cfg = cli::ReadConfig();
    cli::ResolveConn(o, cfg, allow_prompt);
    o.package    = cli::Pick(cfg, o.package, o.package_set, "ERPL_REV_PACKAGE", "package", "");
    const std::string env_dest = cli::Env("ERPL_REV_DESTINATION");
    const std::string flag_dest = o.destination;
    o.destination = !flag_dest.empty() ? flag_dest : env_dest;
    if (o.destination.empty()) o.destination = cli::kDefaultDestination;
    for (char &ch : o.destination)
        ch = static_cast<char>(std::toupper(static_cast<unsigned char>(ch)));
    const auto saved = cfg.find("program_id");
    o.program_id = cli::ResolveProgramId(o.program_set ? o.program_id : "", flag_dest,
                                         cli::Env("ERPL_REV_PROGRAM_ID"), env_dest,
                                         saved == cfg.end() ? "" : saved->second);
    // gwhost defaults to the already-resolved host, so it must come after it.
    o.gwhost     = cli::Pick(cfg, o.gwhost, o.gwhost_set, "ERPL_REV_GWHOST", "gwhost", o.host);
    o.gwserv     = cli::Pick(cfg, o.gwserv, o.gwserv_set, "ERPL_REV_GWSERV", "gwserv", "3300");
    o.tunnel_secret = cli::Pick(cfg, o.tunnel_secret, o.tunnel_secret_set,
                                "ERPL_REV_TUNNEL_SECRET", "tunnel_secret", "");
}

// Having typed a host, a client and a user once, nobody wants to type them
// again. Offer to keep them -- but never assume: this writes a file naming a
// system and an account, and doing that unasked is a surprise.
//
// The password is excluded unless --save-password was passed explicitly, and
// even then it is called out. A config file is not a credential store.
void OfferToSave(const Options &o) {
    auto cfg = cli::ReadConfig();
    const bool already =
        cfg.count("host") && cfg["host"] == o.host &&
        cfg.count("client") && cfg["client"] == o.client &&
        cfg.count("user") && cfg["user"] == o.user &&
        (o.save_password ? cfg.count("password") > 0 : cfg.count("password") == 0);
    if (already) return;

    const auto path = cli::ConfigPath();
    if (path.empty()) return;
    if (!cli::Confirm("Save these connection settings to " + path.string() + "?", false)) return;

    cfg["host"] = o.host;
    cfg["port"] = o.port;
    cfg["client"] = o.client;
    cfg["user"] = o.user;
    cfg["gwhost"] = o.gwhost;
    cfg["gwserv"] = o.gwserv;
    cfg["program_id"] = o.program_id;
    // Persist the tunnel secret NAME (never a credential -- the secret itself
    // lives in the server's --init-file) so a later `doctor` knows not to claim
    // it probed a gateway it cannot reach from here.
    if (!o.tunnel_secret.empty()) cfg["tunnel_secret"] = o.tunnel_secret;
    if (!o.package.empty()) cfg["package"] = o.package;
    // Consent to store a password is given per run, not inherited from whatever
    // is already in the file: without this, one --save-password keeps the secret
    // alive through every later save that did not ask for it.
    cfg.erase("password");
    if (o.save_password) {
        cfg["password"] = o.password;
        std::cout << "  ! --save-password: the password goes into " << path.string()
                  << " in clear text (0600). Prefer SAP_PASSWORD in the environment.\n";
    }
    if (cli::WriteConfig(cfg)) std::cout << "  Saved " << path.string() << "\n";
    else std::cout << "  Could not write " << path.string() << " — carrying on.\n";
}

// The gateway service name SAP expects in the destination: sapgwNN, derived from
// the numeric port. This is the value hardcoded as `sapgw00` in the shipped
// ABAP -- wrong on every instance that is not 00, and it fails later as an empty
// SYSTEM_FAILURE rather than anything that names the cause.
std::string GwService(const std::string &gwserv) {
    if (gwserv.rfind("sapgw", 0) == 0) return gwserv;
    if (gwserv.size() == 4 && gwserv.rfind("33", 0) == 0) return "sapgw" + gwserv.substr(2);
    return gwserv;
}

// ---------------------------------------------------------------------------
// Can this machine reach the gateway at all? Answered before anything is
// deployed, because "the destination exists but nothing ever connects" is the
// most expensive failure to debug after the fact.
// ---------------------------------------------------------------------------

} // namespace

namespace {

bool Second(const std::string &destination) {
    return !destination.empty() && destination != cli::kDefaultDestination;
}

std::string NameOf(const std::string &destination) {
    return destination.empty() ? cli::kDefaultDestination : destination;
}

const ServerSeen *FindServer(const Diagnosis &d, const std::string &name) {
    for (const auto &s : d.servers)
        if (s.name == name) return &s;
    return nullptr;
}

// The value of `key` in an RFCDES option string, or "".
std::string OptionOf(const std::string &opts, const std::string &key) {
    const std::string all = "," + opts;
    const auto at = all.find("," + key + "=");
    if (at == std::string::npos) return {};
    const auto from = at + key.size() + 2;
    return all.substr(from, all.find(',', from) - from);
}

// It answers, and says it is the server the destination is named after. A
// server from before names says nothing, which is right for ERPL_REV only.
bool Answers(const ServerSeen &s) {
    return s.rc == 0 && (s.says == s.name ||
                         (s.says == "-" && s.name == cli::kDefaultDestination));
}

// The rights with which a user may start class `cls` through ADT.
std::string StartRights(const std::string &cls) {
    return "S_DEVELOP (ACTVT 03 and 16,\n"
           "        OBJTYPE CLAS, OBJNAME " + cls + ") and S_ABPLNGVS (ACTVT 16,\n"
           "        ABP_LNG_VS one blank), beside the rights for ADT.";
}

bool In(const std::vector<std::string> &list, std::string_view name) {
    return std::find(list.begin(), list.end(), name) != list.end();
}

std::string Listed(const std::vector<std::string> &names) {
    std::string out;
    for (const auto &n : names) out += (out.empty() ? "" : ", ") + n;
    return out;
}

// A release is numbers and dots, like 2026.12.28. "dev" and "unknown" are not.
bool IsRelease(const std::string &v) {
    return !v.empty() && std::isdigit(static_cast<unsigned char>(v.front())) &&
           v.find_first_not_of("0123456789.") == std::string::npos;
}

// Both are releases and `a` is the later one; compared number by number.
bool Newer(const std::string &a, const std::string &b) {
    if (!IsRelease(a) || !IsRelease(b)) return false;
    auto numbers = [](const std::string &v) {
        std::vector<long> out;
        std::istringstream in(v);
        for (std::string part; std::getline(in, part, '.');)
            out.push_back(std::atol(part.c_str()));
        return out;
    };
    return numbers(a) > numbers(b);
}

} // namespace

void ReadProbe(const std::string &output, const std::string &destination, Diagnosis &d) {
    d.lists_servers = !cli::LineStartingWith(output, "destinations count=").empty();
    // "the probe is not deployed" and "no destination ERPL_REV" both say "does
    // not exist"; only a probe of this version lists the destinations.
    d.probe_present = d.lists_servers || output.find("does not exist") == std::string::npos;
    // SAP reports a refused start as ordinary output. Every probe writes subrc=
    // or, at least, the answer of the server.
    d.probe_refused.clear();
    if (d.probe_present && !d.lists_servers && output.find("resp=[") == std::string::npos &&
        cli::LineStartingWith(output, "subrc=").empty()) {
        d.probe_refused = output.substr(0, 300);
        d.probe_refused.erase(d.probe_refused.find_last_not_of(" \t\r\n") + 1);
        if (d.probe_refused.empty()) d.probe_refused = "(no output)";
    }
    const std::string fm = cli::LineStartingWith(output, "functions count=");
    if (!fm.empty()) d.functions = std::atoi(fm.c_str() + std::strlen("functions count="));

    d.servers.clear();
    std::istringstream in(output);
    for (std::string line; std::getline(in, line);) {
        if (line.rfind("server=", 0) != 0) continue;
        auto field = [&](const std::string &key) {
            const auto at = (" " + line).find(" " + key + "=");
            if (at == std::string::npos) return std::string();
            const auto from = at + key.size() + 1;
            return line.substr(from, line.find(' ', from) - from);
        };
        ServerSeen s;
        s.name = field("server");
        s.rc = std::atoi(field("rc").c_str());
        s.id = field("id");
        s.says = field("says");
        s.two = field("two") == "1";
        const auto ob = line.find("opts=["), cb = line.rfind(']');
        if (ob != std::string::npos && cb != std::string::npos && cb > ob)
            s.opts = line.substr(ob + 6, cb - ob - 6);
        d.servers.push_back(std::move(s));
    }

    // With the list, the name in the answer is compared, for ERPL_REV too.
    // An older probe says no more than that something answered.
    if (d.lists_servers) {
        const ServerSeen *s = FindServer(d, destination.empty() ? cli::kDefaultDestination
                                                                : destination);
        d.destination_ok = s && Answers(*s);
    } else {
        d.destination_ok = !Second(destination) && output.find("PONG") != std::string::npos;
    }
}

bool SameSource(std::string_view name, const std::string &ours, const std::string &theirs) {
    // What setup renders into an object is not a difference: cut it out.
    std::vector<std::pair<std::string, char>> rendered;
    if (name == "ZCL_ERPL_REV_SETUP") rendered = {{"program = '", '\''}, {"gwservice = '", '\''}};
    if (name == "ZCL_ERPL_REV_DIAG") rendered = {{"abap version=", '|'}};
    auto plain = [&](const std::string &source) {
        std::string out;
        std::istringstream in(source);
        for (std::string line; std::getline(in, line);) {
            line.erase(line.find_last_not_of(" \t\r") + 1);
            for (const auto &[before, end] : rendered) {
                const auto at = line.find(before);
                if (at == std::string::npos) continue;
                const auto from = at + before.size(), to = line.find(end, from);
                if (to != std::string::npos) line.erase(from, to - from);
            }
            out += line + "\n";
        }
        out.erase(out.find_last_not_of('\n') + 1);
        return out;
    };
    return plain(ours) == plain(theirs);
}

std::string ReleaseOf(const std::string &diag_source) {
    const std::string before = "|abap version=";
    const auto at = diag_source.find(before);
    if (at == std::string::npos) return {};
    const auto from = at + before.size();
    const std::string v = diag_source.substr(from, diag_source.find('|', from) - from);
    return IsRelease(v) ? v : "";
}

std::string HandoutName(const std::string &destination) {
    return "erpl-rev-basis-handout" + (Second(destination) ? "-" + destination : "") + ".md";
}

// ---------------------------------------------------------------------------
// Options parsing / help
// ---------------------------------------------------------------------------

bool ParseOption(const std::string &key, bool, const std::function<std::string()> &take,
                 Options &o) {
    // The connection flags are shared with every other command; only the
    // setup-specific ones are decided here.
    if (cli::ParseConnOption(key, take, o)) return true;
    if (key == "--package")         { o.package = take();    o.package_set = true; }
    else if (key == "--transport")  { o.transport = take();  o.transport_set = true; }
    else if (key == "--program-id") { o.program_id = take(); o.program_set = true; }
    else if (key == "--destination") { o.destination = take(); }
    else if (key == "--gwhost")     { o.gwhost = take();     o.gwhost_set = true; }
    else if (key == "--gwserv")     { o.gwserv = take();     o.gwserv_set = true; }
    else if (key == "--tunnel-secret") { o.tunnel_secret = take(); o.tunnel_secret_set = true; }
    else if (key == "--server-host")   { o.server_host = take(); o.server_host_set = true; }
    else if (key == "--print-runbook")  { o.print_runbook = true; }
    else if (key == "--save-password")  { o.save_password = true; }
    else return false;
    return true;
}

void PrintHelp() {
    std::printf(
        "\nCommands:\n"
        "  serve (default)          Run the RFC server.\n"
        "  doctor                   Diagnose the SAP-side setup. Never writes.\n"
        "  setup                    Diagnose, show what will change, do it, verify it.\n"
        "  sql <statement>          Run DuckDB SQL against the running server.\n"
        "  sync <ls|show|create|run|run-due|schedule>\n"
        "                           Manage and run delta sync jobs.\n"
        "  replicate --table T      Full-load a SAP table (submits a background job).\n"
        "  abap export <dir>        Write the embedded ABAP sources out as files.\n"
        "\nsetup / doctor options:\n"
        "  --sap-host <h>           ADT host   (env SAP_HOST, default localhost)\n"
        "  --sap-port <p>           ADT port   (env SAP_PORT, default 50000)\n"
        "  --sap-client <nnn>       SAP client (env SAP_CLIENT, default 001)\n"
        "  --sap-user <u>           SAP user   (env SAP_USER; prompted if unset)\n"
        "                           The password comes from SAP_PASSWORD or a prompt --\n"
        "                           never a flag, which the process list would expose.\n"
        "  --package <pkg>          Target ABAP package ($TMP, or e.g. ZERPL_CORE)\n"
        "  --transport <id>         Workbench request to record the objects on. Required\n"
        "                           whenever --package is transportable, and rejected for\n"
        "                           $TMP. The package and the request must already exist;\n"
        "                           an ABAP developer creates both (SE80 / SE09).\n"
        "  --program-id <id>        Gateway PROGRAM_ID (default: the destination)\n"
        "  --destination <name>     A second server at the same SAP system (default ERPL_REV).\n"
        "                           setup then creates only that destination.\n"
        "  --gwhost <h>             Gateway host (default: the SAP host)\n"
        "  --gwserv <p>             Gateway service/port (default 3300)\n"
        "  --server-host <h>        The host the SERVER registers from. This is what the\n"
        "                           Basis handout's reginfo HOST= names. Defaults to this\n"
        "                           machine -- correct only when the server runs here too.\n"
        "  --tunnel-secret <name>   The erpl-tunnel secret the SERVER reaches the gateway\n"
        "                           through, if any. doctor then reports gateway\n"
        "                           reachability as unknown instead of probing a local\n"
        "                           forward it does not hold and calling that success.\n"
        "  --dry-run                Show the change set and stop. Writes nothing.\n"
        "  --non-interactive        Never prompt; fail instead. For CI. This is not\n"
        "                           consent to change the system -- add --yes for that.\n"
        "  --print-runbook          Print the manual steps and the Basis handout, then stop.\n"
        "  --json                   Machine-readable diagnosis (doctor).\n"
        "  --save-password          When offered to save the connection settings, include\n"
        "                           the password (clear text, 0600). Prefer SAP_PASSWORD.\n"
        "  -y, --yes                Confirm in advance; required to change the system\n"
        "                           when there is no terminal to ask on.\n");
}

// ---------------------------------------------------------------------------
// Diagnosis
// ---------------------------------------------------------------------------

const Check *Diagnosis::Find(const std::string &id) const {
    for (const auto &c : checks) if (c.id == id) return &c;
    return nullptr;
}

bool Diagnosis::AnyFailed() const {
    return std::any_of(checks.begin(), checks.end(),
                       [](const Check &c) { return c.status == Status::Fail; });
}

namespace {

// The class for APE_FULL and APE_DELTA. SAP activates it only where the
// replication engine is, and nothing else needs it.
constexpr const char *kEngineClass = "ZCL_ERPL_REV_APE";
constexpr const char *kNoEngine = "APE_FULL and APE_DELTA cannot run here; everything else can";

// Read every object setup writes and sort it: missing, different, not readable.
// Only "not found" means missing; a failed read says nothing about the object.
void CompareObjects(const adt::Conn &conn, Diagnosis &d) {
    for (const auto &a : abap::ProductionAssets()) {
        const std::string name(a.name);
        std::vector<std::string> args{"source", "read", name};
        if (!a.src_type.empty()) {
            args.push_back("--type");
            args.push_back(std::string(a.src_type));
        }
        args.push_back("--json");   // warnings on stderr cannot get into the source
        const auto r = adt::Run(conn, args);
        const auto at = r.output.find("{\"source\":");
        if (r.ok() && at != std::string::npos) {
            try {
                const auto row = json::ParseRows(
                    "[" + r.output.substr(at, r.output.find('\n', at) - at) + "]");
                const std::string &source = row.at(0).at(0).value;
                if (name == "ZCL_ERPL_REV_DIAG") d.release = ReleaseOf(source);
                // After a first activation that failed, SAP gives an empty class as the
                // active source. That is no other version of ours.
                std::string lower = source;
                for (char &c : lower) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
                if (name == kEngineClass && lower.find("endmethod") == std::string::npos)
                    d.missing.push_back(name);
                else if (!SameSource(a.name, std::string(a.text), source))
                    d.differ.push_back(name);
                continue;
            } catch (const std::exception &) {   // cut off: not read
            }
        } else if (r.exit_code == 2 &&
                   r.output.find("\"category\":\"not_found\"") != std::string::npos) {
            d.missing.push_back(name);
            continue;
        }
        d.unread.push_back(name);
        if (d.unread_why.empty()) d.unread_why = r.output.substr(0, 300);
    }
}

// The one line about the ABAP objects, once they were compared.
Check ObjectsCheck(const Diagnosis &d, const std::string &version) {
    Check c{"sap.objects", "erpl-rev ABAP objects deployed", "", "", Status::Ok};
    if (!d.unread.empty()) {
        c.status = Status::Unknown;
        c.detail = "could not read " + Listed(d.unread) + ": " + d.unread_why;
        c.remedy = "Check the network and that the user may display these objects.";
        return c;
    }
    if (d.differ.empty() && d.missing.empty()) {
        const auto n = abap::ProductionAssets().size();
        c.detail = "all " + std::to_string(d.no_engine ? n - 1 : n) + " are those of this program";
        return c;
    }
    c.status = Status::Warn;
    if (!d.differ.empty())
        c.detail = std::to_string(d.differ.size()) + " of another version: " + Listed(d.differ);
    if (!d.missing.empty())
        c.detail += (c.detail.empty() ? "" : "; ") + std::to_string(d.missing.size()) +
                    " missing: " + Listed(d.missing);
    c.remedy = "Run plain `erpl-rev setup`.";
    if (Newer(d.release, version)) {
        c.detail += "; SAP has release " + d.release + ", newer than this program (" + version + ")";
        c.remedy = "Upgrade the program to " + d.release + " or later.";
    }
    return c;
}

// `compare` reads every object, which takes a while; the first diagnosis of a run does.
Diagnosis Diagnose(const Options &o, bool compare) {
    Diagnosis d;
    auto add = [&](std::string id, std::string title, Status st, std::string detail,
                   std::string remedy = "") {
        d.checks.push_back({std::move(id), std::move(title), std::move(detail),
                            std::move(remedy), st});
    };

    // 1. Can we drive ADT at all? A missing launcher and a launcher that
    // fails (broken uv cache, failed download) need different remedies, so
    // they get different findings instead of one "uvx did not run".
    const adt::ToolProbe probe = adt::ProbeTool();
    d.have_uvx = !probe.version.empty();
    if (d.have_uvx) {
        add("local.adt", "erpl-adt available", Status::Ok, probe.version);
    } else if (!probe.ran) {
        add("local.adt", "erpl-adt available", Status::Fail, probe.diagnostic,
            "Install uv (https://docs.astral.sh/uv/) so setup can deploy the ABAP objects.\n"
            "        Without it, run `erpl-rev setup --print-runbook` and do the steps by hand.");
    } else {
        add("local.adt", "erpl-adt available", Status::Fail, probe.diagnostic,
            "The launcher ran but `erpl-adt --version` failed: a broken uv cache or a\n"
            "        failed download looks exactly like this. Try `uv cache clean`, check the\n"
            "        network, or point at a fixed binary with --adt-path.");
    }

    adt::Conn conn{o.host, o.port, o.client, o.user, o.password, false, 600};

    // 2. Does ADT answer, and are the credentials good?
    if (d.have_uvx) {
        auto r = adt::Run(conn, {"search", "ZCL_ERPL_REV_UTIL", "--max", "1"});
        d.adt_reachable = r.ok();
        if (d.adt_reachable) {
            add("sap.adt", "ADT reachable, credentials accepted", Status::Ok,
                o.host + ":" + o.port + " client " + o.client + " as " + o.user);
        } else {
            add("sap.adt", "ADT reachable, credentials accepted", Status::Fail,
                r.output.substr(0, 300),
                "Check --sap-host/--sap-port/--sap-client and the credentials.\n"
                "        The ADT service must be active (SICF: /sap/bc/adt).");
        }
    } else {
        add("sap.adt", "ADT reachable, credentials accepted", Status::Unknown,
            "skipped: no erpl-adt");
    }

    // 3. Are the ABAP objects there, and are they the ones of this program?
    //    ZCL_ERPL_REV_UTIL stands for "there at all"; the comparison reads each.
    if (d.adt_reachable) {
        auto r = adt::Run(conn, {"search", "ZCL_ERPL_REV_UTIL", "--max", "5"});
        d.objects_present = r.ok() && r.output.find("ZCL_ERPL_REV_UTIL") != std::string::npos;
        if (compare) CompareObjects(conn, d);
        const auto engine_class = std::find(d.missing.begin(), d.missing.end(), kEngineClass);
        if (engine_class != d.missing.end()) {
            // Only a search that worked and found nothing says that it is not there.
            const auto e = adt::Run(conn, {"search", "DHAPE_GRAPH_MANAGER", "--max", "1"});
            d.no_engine = e.ok() && e.output.find("DHAPE_GRAPH_MANAGER") == std::string::npos;
            if (d.no_engine) d.missing.erase(engine_class);
        }
        if (compare && d.objects_present)
            d.checks.push_back(ObjectsCheck(d, o.version));
        else
            add("sap.objects", "erpl-rev ABAP objects deployed",
                d.objects_present ? Status::Ok : Status::Fail,
                d.objects_present ? "ZCL_ERPL_REV_UTIL found" : "ZCL_ERPL_REV_UTIL not found",
                d.objects_present ? "" : "Run `erpl-rev setup` to deploy them.");
        if (d.no_engine)
            add("sap.engine", "SAP's replication engine (DHAPE)", Status::Ok,
                std::string("not in this system, so ") + kEngineClass + " is left out: " + kNoEngine);
    } else {
        add("sap.objects", "erpl-rev ABAP objects deployed", Status::Unknown,
            "skipped: ADT not reachable");
    }

    // 4. The destination and the function modules live in RFCDES/TFDIR, not in
    //    the repository, so they can only be read by running the probe class --
    //    which setup deploys. Before that, the honest answer is "unknown", not
    //    "missing": reporting a definite state we have not observed is worse
    //    than admitting the gap.
    if (d.objects_present) {
        auto r = adt::RunClass(conn, "ZCL_ERPL_REV_DIAG");
        ReadProbe(r.output, o.destination, d);
        if (!r.ok()) d.probe_refused.clear();   // no answer of the class run at all
        // "the probe is not deployed" and "the round trip failed" are different
        // findings, and calling the first a failure sends people looking at the
        // gateway when nothing has been installed yet.
        const std::string title = "destination " + NameOf(o.destination) + " answers (round trip)";
        if (d.destination_ok) {
            add("sap.destination", title, Status::Ok, "STFC_CONNECTION returned PONG");
        } else if (!d.probe_present) {
            add("sap.destination", title, Status::Unknown,
                "probe class ZCL_ERPL_REV_DIAG is not deployed, so the round trip is untested",
                "`erpl-rev setup` deploys it and then proves the round trip.");
        } else if (!d.probe_refused.empty()) {
            add("sap.destination", title, Status::Fail,
                "SAP did not start ZCL_ERPL_REV_DIAG: " + d.probe_refused,
                "If a right is missing: " + StartRights("ZCL_ERPL_REV_DIAG"));
        } else {
            const ServerSeen *s = FindServer(d, NameOf(o.destination));
            add("sap.destination", title, Status::Fail,
                Second(o.destination) || d.lists_servers
                    ? (s ? "rc=" + std::to_string(s->rc) + ", the server there says it is " + s->says
                         : "there is no such destination")
                    : r.output.substr(0, 300),
                "The destination exists only if `erpl-rev setup` has created it, the server is\n"
                "        running, and the gateway permits the registration. `erpl-rev setup`\n"
                "        does the first; the handout covers the third.");
        }

        for (const auto &s : d.servers) {
            if (s.two)
                add("sap.two." + s.name, "one server under destination " + s.name, Status::Fail,
                    "two erpl-rev servers answer",
                    "Calls go to both, and loads fail or land in the wrong database. Stop one,\n"
                    "        or give it its own name: `erpl-rev setup --destination ERPL_REV_QA`,\n"
                    "        then start it with `erpl-rev --destination ERPL_REV_QA`.");
            else if (s.name != NameOf(o.destination) && !Answers(s))
                add("sap.other." + s.name, "destination " + s.name + " answers", Status::Warn,
                    "another server; rc=" + std::to_string(s.rc) + " says " + s.says);
        }

        // May this user start the driver, as sync and replicate do? Asked of the
        // probe, never tried: the driver would run whatever is in the queue. For
        // another server the CLI starts a temporary class, so the line below counts.
        if (!Second(o.destination)) {
            const std::string title_drv = "may start the driver class ZCL_ERPL_REV_CLIDRV";
            const std::string remedy =
                "sync, replicate and the other commands that SAP executes need: " +
                StartRights("ZCL_ERPL_REV_CLIDRV") +
                "\n        With --queue-only they need no right: the periodic job runs them.";
            const std::string line = cli::LineStartingWith(r.output, "driver ");
            if (!line.empty())
                add("sap.driver", title_drv,
                    DriverAuthFromProbe(r.output) == Status::Ok ? Status::Ok : Status::Warn,
                    line, remedy);
            else if (!d.probe_refused.empty())
                add("sap.driver", title_drv, Status::Unknown,
                    "only ZCL_ERPL_REV_DIAG can tell, and SAP did not start it", remedy);
        }

        // The probe also reports whether this user may create and activate a
        // class. Worth its own line: without it `setup` fails partway through
        // deploying -- and the symptom is an object-create error that names an
        // authorisation nobody was told they needed.
        const std::string au = cli::LineStartingWith(r.output, "s_develop ");
        d.develop_auth = DevelopAuthFromProbe(r.output);
        if (!au.empty()) {
            if (d.develop_auth == Status::Ok) {
                add("sap.develop", "may create and activate ABAP (S_DEVELOP)", Status::Ok,
                    au);
            } else {
                add("sap.develop", "may create and activate ABAP (S_DEVELOP)", Status::Fail,
                    au,
                    "setup deploys ABAP, so it needs S_DEVELOP for OBJTYPE=CLAS (ACTVT 01\n"
                    "        and 02). sync/replicate need it only without ZCL_ERPL_REV_CLIDRV or\n"
                    "        for another server: they then generate a temporary class.\n"
                    "        A communications user normally has none. Either run setup as a\n"
                    "        developer, or import the transport and use --print-abap to get\n"
                    "        the ABAP to run from SE38. See the Basis handout.");
            }
        }
    } else {
        add("sap.destination", "destination " + NameOf(o.destination) + " answers (round trip)",
            Status::Unknown, "skipped: probe class not deployed yet");
    }

    // 5. Can this machine even reach the gateway? Checked from here, because
    //    that is where the server will register from.
    if (!o.tunnel_secret.empty()) {
        // The forward lives inside the SERVER's DuckDB, not in this CLI process,
        // so there is nothing here to probe through. Probing anyway would connect
        // to the server's local end -- bound whether or not the far side is alive
        // -- and report a healthy gateway on the strength of a socket that proves
        // nothing. An honest Unknown beats a false Ok; this is the same stance
        // gateway.reginfo takes below for a thing it cannot read.
        d.gateway_unknown = true;
        add("gateway.reachable", "gateway reachable from the server",
            Status::Unknown,
            o.gwhost + ":" + o.gwserv + " through tunnel '" + o.tunnel_secret + "'",
            "Reached through an erpl-tunnel forward held by the server process, not\n"
            "        by this one, so it cannot be probed from here -- an actual\n"
            "        registration proves it. Check the server's boot log for\n"
            "        \"tunnel: gateway forward up\".");
    } else {
        d.gateway_reachable = cli::TcpReachable(o.gwhost, o.gwserv);
        add("gateway.reachable", "gateway reachable from this machine",
            d.gateway_reachable ? Status::Ok : Status::Fail,
            o.gwhost + ":" + o.gwserv,
            d.gateway_reachable ? "" :
            "Nothing can register until this host can open a TCP connection to the\n"
            "        gateway. Check the host/port (--gwhost/--gwserv), firewalls and routing.\n"
            "        If this host has no route to the gateway at all, the server can reach\n"
            "        it through a tunnel instead -- see --tunnel-secret.");
    }

    // The reginfo allow-list cannot be read remotely -- it is a file on the SAP
    // host. Say so plainly rather than leaving a silent gap in the report.
    add("gateway.reginfo", "gateway registration allow-list", Status::Unknown,
        "cannot be read remotely; proven only by an actual registration",
        "If registration is refused, add the reginfo line from the generated handout\n"
        "        and reload it in SMGW (no restart needed for a content change).");

    return d;
}

} // namespace

// ---------------------------------------------------------------------------
// Planning -- pure, so every branch is testable without an SAP system
// ---------------------------------------------------------------------------

std::string TransportConflict(const std::string &package, const std::string &transport) {
    const bool transportable = package != "$TMP";
    // Verified on A4H: SAP answers a transportable create with no request by
    // creating the object anyway, recording it on a request it invents, and
    // returning HTTP 500 that names neither cause. The invented request then
    // holds the name, so the retry fails too. Refuse before touching anything.
    if (transportable && transport.empty()) {
        return package + " is a transportable package, so every object created in "
               "it has to be recorded on a workbench request. Pass --transport <id>.\n"
               "        An ABAP developer creates the package and the request (SE80 / SE09);\n"
               "        both must exist before setup runs. To evaluate without a transport,\n"
               "        use --package $TMP (the default).";
    }
    if (!transportable && !transport.empty()) {
        return "$TMP is a local package: its objects are never transported, so they cannot "
               "be recorded on " + transport + ".\n"
               "        Drop --transport, or name a transportable package with --package.";
    }
    return "";
}

Plan MakePlan(const Diagnosis &d, const Options &o) {
    Plan p;
    p.target_package = o.package.empty() ? (d.stms_available ? "ZERPL_CORE" : "$TMP")
                                         : o.package;
    p.needs_transport = p.target_package != "$TMP";
    p.transport = o.transport;
    p.blocked = TransportConflict(p.target_package, p.transport);

    const bool second = Second(o.destination);
    // The probe of this version lists the destinations; an older or a missing
    // one does not.
    const bool older = d.objects_present && !d.lists_servers;
    // ABAP is shared: MKFM deletes and creates the modules, which would disturb
    // a running server, so with another one it runs only if some are missing.
    const bool modules_missing = d.functions < static_cast<int>(FunctionModuleNames().size());
    bool others = false;
    for (const auto &s : d.servers) others = others || s.name != NameOf(o.destination);

    // What to write: what differs or is missing. A diagnosis that could not look
    // (no ADT) lists nothing, and then a system without objects gets them all.
    const bool all = !d.objects_present && d.differ.empty() && d.missing.empty();
    auto wanted = [&](std::string_view name) {
        if (d.no_engine && name == kEngineClass) return false;
        return all || In(d.missing, name) || In(d.differ, name);
    };
    const auto &assets = abap::ProductionAssets();
    // The probe says which release wrote the objects, so it goes along with them.
    const bool stamp = IsRelease(o.version) && d.release != o.version &&
                       std::any_of(assets.begin(), assets.end(),
                                   [&](const abap::Asset &a) { return wanted(a.name); });
    std::vector<std::string> write;
    for (const auto &a : assets)
        if (wanted(a.name) || (stamp && a.name == "ZCL_ERPL_REV_DIAG"))
            write.emplace_back(a.name);
    // MKFM changed: the modules it made before may have an old signature.
    const bool mkfm_changed = d.mkfm_changed || In(d.differ, "ZCL_ERPL_REV_MKFM") ||
                              In(d.missing, "ZCL_ERPL_REV_MKFM");

    if (p.blocked.empty() && !d.unread.empty() && (!second || !d.objects_present))
        p.blocked = "Could not read " + Listed(d.unread) + " from SAP, so it is not known "
                    "whether they are current. Nothing was changed. erpl-adt says: " + d.unread_why;
    if (p.blocked.empty() && !write.empty() && Newer(d.release, o.version))
        p.blocked = "The ABAP objects in SAP were written by release " + d.release +
                    ", newer than this program (" + o.version + "). Upgrade the program to " +
                    d.release + " or later. Nothing was changed.";

    if (second) {
        // Without the engine class a server works; setup may not be able to help.
        const bool missing = std::any_of(d.missing.begin(), d.missing.end(),
                                         [](const std::string &n) { return n != kEngineClass; });
        if (!d.differ.empty() || (d.objects_present && (older || missing))) {
            if (p.blocked.empty())
                p.blocked = "The ABAP objects in SAP are older than this version, or they do not "
                            "run. All servers share them: run plain `erpl-rev setup` once, then "
                            "this again.";
        } else if (!d.objects_present) {
            p.objects = write;
            p.create_function_group = p.run_mkfm = true;
            p.create_destination = true;
        } else {
            p.create_function_group = p.run_mkfm = modules_missing;
            const ServerSeen *s = FindServer(d, o.destination);
            const bool same = s && OptionOf(s->opts, "H") == "%%RFCSERVER%%" &&
                              OptionOf(s->opts, "N") == o.program_id &&
                              OptionOf(s->opts, "g") == GwService(o.gwserv);
            if (s && !same && !o.program_set && !o.gwserv_set) {
                if (p.blocked.empty())
                    p.blocked = "Destination " + o.destination + " exists with other values: [" +
                                s->opts + "]. Wanted: program id " + o.program_id +
                                ", gateway service " + GwService(o.gwserv) +
                                ". It is changed only with --program-id or --gwserv.";
            } else {
                p.create_destination = !same;
            }
        }
    } else if (older) {
        // Older ABAP, or a probe that failed: what is missing is not known yet.
        // Only the objects now; the new ABAP is asked for the rest.
        p.objects = write;
        p.ask_again = true;
        if (write.empty() && p.blocked.empty())
            p.blocked = "The ABAP objects are those of this program, but ZCL_ERPL_REV_DIAG did "
                        "not answer, so nothing else is known and nothing was changed. Run it in "
                        "SAP to see why.";
    } else if (!d.objects_present) {
        p.objects = write;
        p.create_function_group = true;
        p.run_mkfm = true;
        p.run_setup_class = true;
    } else {
        p.objects = write;
        // An existing ERPL_REV is changed only with --program-id or --gwserv.
        const ServerSeen *own = FindServer(d, cli::kDefaultDestination);
        const bool there = own && OptionOf(own->opts, "H") == "%%RFCSERVER%%";
        const bool asked = o.program_set || o.gwserv_set;
        // Re-running MKFM and the setup class repairs a system that reaped
        // $TMP or never had them run.
        p.create_function_group = p.run_mkfm =
            modules_missing || (!d.destination_ok && !others);
        if (asked) {
            // The deployed setup class still carries the old baked-in values.
            p.refresh_setup_class = p.run_setup_class = true;
        } else if (!d.destination_ok && !there) {
            p.run_setup_class = true;
        }
        if (!asked && there &&
            (OptionOf(own->opts, "N") != o.program_id ||
             OptionOf(own->opts, "g") != GwService(o.gwserv))) {
            p.manual_steps.push_back(
                "The destination ERPL_REV has other values (program id " +
                OptionOf(own->opts, "N") + ", gateway service " + OptionOf(own->opts, "g") +
                ") than the ones resolved here (" + o.program_id + ", " + GwService(o.gwserv) +
                "). setup changes an existing ERPL_REV only with --program-id or --gwserv.");
        }
        if (mkfm_changed && !others) {
            p.create_function_group = p.run_mkfm = true;
        } else if (mkfm_changed && !p.run_mkfm) {
            p.mkfm_by_hand =
                "ZCL_ERPL_REV_MKFM changed, so the Z_DUCKDB_* function modules may have an old "
                "signature. setup does not run it while another server is there: stop the "
                "servers, then run `erpl-adt object run ZCL_ERPL_REV_MKFM`.";
            p.manual_steps.push_back(p.mkfm_by_hand);
        }
    }
    p.deploy_objects = !p.objects.empty();
    // A deploy of the setup class renders it anyway.
    if (In(p.objects, "ZCL_ERPL_REV_SETUP")) p.refresh_setup_class = false;

    // Two servers under one program ID share the calls of both destinations.
    // Checked whenever a destination is written, wherever the value comes from.
    if ((second || o.program_set || p.create_destination || p.run_setup_class) &&
        p.blocked.empty()) {
        for (const auto &s : d.servers)
            if (s.name != NameOf(o.destination) && OptionOf(s.opts, "N") == o.program_id) {
                p.blocked = "The destination " + s.name + " already uses the program id " +
                            o.program_id + ". Two servers under one program id split the calls "
                            "between them. Choose another --program-id.";
                break;
            }
    }

    if (p.target_package == "$TMP") {
        p.manual_steps.push_back(
            "$TMP is a local, non-transportable package and some systems reap it. "
            "Fine to evaluate with; use --package ZERPL_CORE for anything lasting.");
    }
    // Only when reachability was actually tested and failed. Under a tunnel it
    // was not tested at all, and telling the operator to fix a route this host
    // does not need would send them after the wrong thing.
    if (!d.gateway_reachable && !d.gateway_unknown) {
        p.manual_steps.push_back(
            "Make the gateway reachable from this host (" + o.gwhost + ":" + o.gwserv +
            ") -- nothing can register until then.");
    }
    p.manual_steps.push_back(
        "Add the reginfo line from " + HandoutName(o.destination) + " and reload it in SMGW.");
    p.manual_steps.push_back(
        "Create the RFC communication user and role from the handout, if this system "
        "requires a dedicated one.");

    p.nothing_to_do = !p.deploy_objects && !p.run_mkfm && !p.run_setup_class &&
                      !p.create_destination;
    return p;
}

const std::vector<std::string> &FunctionModuleNames() {
    // Read from the contract rather than repeated here. doctor verifying a set
    // of names the server does not actually register is worse than not
    // verifying: it reports health that does not exist.
    static const std::vector<std::string> kNames = GeneratedFmNames();
    return kNames;
}

namespace {

// Pull an exact `key=value` out of the comma-separated RFCDES option string.
// Exact, not prefix: `N=ERPL_REV` must not be satisfied by `N=ERPL_REV2`, and
// `g=sapgw0` must not be satisfied by `g=sapgw00`.
bool OptionEquals(const std::string &opts, const std::string &key,
                  const std::string &want) {
    size_t pos = 0;
    while (pos <= opts.size()) {
        const size_t comma = opts.find(',', pos);
        const size_t len = (comma == std::string::npos ? opts.size() : comma) - pos;
        const std::string tok = opts.substr(pos, len);
        const size_t eq = tok.find('=');
        if (eq != std::string::npos && tok.substr(0, eq) == key)
            return tok.substr(eq + 1) == want;
        if (comma == std::string::npos) break;
        pos = comma + 1;
    }
    return false;
}

} // namespace

bool SetupClassSucceeded(const std::string &output, const std::string &program_id,
                         const std::string &gwservice, std::string &why) {
    // The class ends with one line read back out of RFCDES, e.g.
    //   setup subrc=0 opts=[H=%%RFCSERVER%%,g=sapgw00,N=ERPL_REV,Y=2,...]
    // subrc is the SELECT's, so subrc=0 means the destination row really exists
    // -- a stronger statement than the swallowed FM return code.
    const std::string line = cli::LineStartingWith(output, "setup subrc=");
    if (line.empty()) {
        why = "ZCL_ERPL_REV_SETUP printed no result line (short dump?)";
        return false;
    }
    if (line.compare(0, 14, "setup subrc=0 ") != 0) {
        why = "the ERPL destination is not in RFCDES after the run";
        return false;
    }
    const size_t ob = line.find("opts=[");
    const size_t cb = ob == std::string::npos ? std::string::npos : line.rfind(']');
    if (ob == std::string::npos || cb == std::string::npos || cb < ob) {
        why = "could not read the destination options back from RFCDES";
        return false;
    }
    const std::string opts = line.substr(ob + 6, cb - (ob + 6));

    // H=%%RFCSERVER%% is registration mode. Without it the destination is in
    // "Start" mode, which fails much later as an empty SYSTEM_FAILURE.
    if (!OptionEquals(opts, "H", "%%RFCSERVER%%")) {
        why = "destination exists but is not in registration mode (method='R')";
        return false;
    }
    if (!OptionEquals(opts, "N", program_id)) {
        why = "destination PROGRAM_ID is not " + program_id;
        return false;
    }
    // Catches the shipped-`sapgw00`-on-instance-42 case at the moment it happens
    // rather than as a connection that never arrives.
    if (!OptionEquals(opts, "g", gwservice)) {
        why = "destination gateway service is not " + gwservice;
        return false;
    }
    return true;
}

Status DriverAuthFromProbe(const std::string &output) {
    const std::string line = cli::LineStartingWith(output, "driver ");
    if (line.empty()) return Status::Unknown;
    for (const char *granted : {" display=0", " start=0", " language=0"})
        if ((line + " ").find(std::string(granted) + " ") == std::string::npos) return Status::Fail;
    return Status::Ok;
}

Status DevelopAuthFromProbe(const std::string &output) {
    const std::string au = cli::LineStartingWith(output, "s_develop ");
    if (au.empty()) return Status::Unknown;
    const bool can_create = au.find("create=0") != std::string::npos;
    const bool can_change = au.find("change=0") != std::string::npos;
    return (can_create && can_change) ? Status::Ok : Status::Fail;
}

bool MkfmSucceeded(const std::string &output, const std::vector<std::string> &expected,
                   std::string &why) {
    // One `<NAME> tfdir subrc=0 fmode=R` line per module, read back from TFDIR
    // after the insert. fmode=R is the part that matters: a module that exists
    // but is not remote-enabled cannot be called over RFC at all.
    //
    // Bound to the name each time: counting bare `tfdir subrc=0 fmode=R`
    // fragments would accept one module reporting eight times.
    std::vector<std::string> missing;
    for (const auto &name : expected) {
        if (cli::LineStartingWith(output, name + " tfdir subrc=0 fmode=R").empty())
            missing.push_back(name);
    }
    if (!missing.empty()) {
        why = std::to_string(expected.size() - missing.size()) + " of " +
              std::to_string(expected.size()) +
              " Z_DUCKDB_* modules are remote-enabled in TFDIR; missing: ";
        for (size_t i = 0; i < missing.size(); i++) {
            if (i) why += ", ";
            why += missing[i];
        }
        return false;
    }
    return true;
}

// Where setup scaffolds boot SQL, next to the config file it already writes.
std::filesystem::path InitFilePath() {
    const auto cfg = cli::ConfigPath();
    return cfg.empty() ? std::filesystem::path() : cfg.parent_path() / "init.sql";
}

// The gateway is unreachable from here and no tunnel is configured. That is a
// fork in the road, not a failure to report and move past: either someone opens
// a route, or the server reaches the gateway through a tunnel. Setup is the only
// place that knows the diagnosis, so it is the right place to ask.
//
// Returns true when a tunnel was scaffolded (and o.tunnel_secret set), so the
// caller can re-render the handout knowing reginfo's HOST= is now the exit node.
bool OfferTunnel(Options &o, bool interactive) {
    std::cout
        << "\nThis machine cannot reach the gateway at " << o.gwhost << ":" << o.gwserv
        << ".\n"
           "Two ways forward:\n\n"
           "  1. A route. Ask for outbound TCP from this host to that one host and\n"
           "     port. Usually the cheapest fix, and it needs nothing from erpl-rev.\n"
           "  2. A tunnel. The server reaches the gateway through an erpl-tunnel\n"
           "     forward (Tailscale, NetBird or SSH). Also encrypts the leg, which\n"
           "     matters here: erpl-rev cannot configure SNC yet, so an off-box\n"
           "     deployment is otherwise cleartext. See docs/tunnel.md.\n\n";

    if (!interactive) {
        std::cout << "  Re-run with --tunnel-secret <name> to have setup scaffold option 2.\n\n";
        return false;
    }
    if (!cli::Confirm("Set up a tunnel now?", false)) {
        std::cout << "  Fine -- fix the route and re-run `erpl-rev doctor`.\n\n";
        return false;
    }

    // Mesh first, deliberately: erpl-tunnel's own security guide says the SSH
    // backend does not pin the server's host key, so a bastion is MITM-able while
    // presenting as encrypted. Offering it first would recommend the weakest one.
    const std::string backend_in = cli::Prompt(
        "  Backend — tailscale, netbird or ssh (mesh backends authenticate peers by\n"
        "  key; the SSH backend does not pin host keys)", "tailscale");
    tunnel::Backend backend;
    if (!tunnel::ParseBackend(backend_in, backend)) {
        std::cout << "  '" << backend_in << "' is not one of tailscale, netbird, ssh."
                     " Skipping.\n\n";
        return false;
    }

    tunnel::SecretSpec spec;
    spec.backend = backend;
    spec.secret = cli::Prompt("  Name for the secret", "sap_gateway");
    if (backend == tunnel::Backend::Ssh) {
        spec.hostname = cli::Prompt("  SSH bastion host", "");
        spec.ssh_user = cli::Prompt("  SSH user", "");
        spec.ssh_port = cli::Prompt("  SSH port", "22");
    } else {
        spec.hostname = cli::Prompt("  Node name for this server on the mesh",
                                    cli::LocalHostname());
        spec.state_dir = cli::Prompt("  Where to persist the node identity",
                                     "/var/lib/erpl/mesh");
    }
    // Never a flag, never echoed -- the same rule the SAP password follows. Empty
    // is allowed and renders a marked placeholder, which is the honest outcome
    // when the operator does not have the key to hand yet.
    spec.key = cli::PromptSecret(
        backend == tunnel::Backend::Ssh    ? "  SSH password (blank to fill in later)"
        : backend == tunnel::Backend::NetBird ? "  NetBird setup key (blank to fill in later)"
                                              : "  Tailscale auth key (blank to fill in later)");

    const auto path = InitFilePath();
    if (path.empty()) {
        std::cout << "  Cannot work out where to write the init file. Skipping.\n\n";
        return false;
    }
    // Append rather than overwrite: --init-file is also where ATTACH statements
    // and warehouse secrets live, and silently discarding those would be a much
    // worse bug than anything this feature fixes.
    std::string body;
    {
        std::ifstream in(path);
        if (in) body.assign(std::istreambuf_iterator<char>(in), {});
        if (!body.empty() && body.back() != '\n') body += "\n";
        if (!body.empty()) body += "\n";
    }
    body += tunnel::RenderSecretSql(spec);

    if (!cli::WriteSecretFile(path, body)) {
        std::cout << "  Could not write " << path.string() << ". Skipping.\n\n";
        return false;
    }
    o.tunnel_secret = spec.secret;

    std::cout << "\n  Wrote " << path.string() << " (mode 0600"
              << (spec.key.empty() ? ", with a placeholder key to fill in" : "") << ").\n"
              << "  Start the server with:\n\n"
              << "    erpl-rev serve --gwhost " << o.gwhost << " --gwserv " << o.gwserv
              << " \\\n         --tunnel-secret " << spec.secret
              << " --init-file " << path.string() << "\n\n"
              << "  The gateway keeps its name everywhere: --gwhost is the real gateway,\n"
              << "  and erpl-rev handles the forward and the local port itself.\n\n";
    return true;
}

namespace {
std::string OtherServers(const Diagnosis &d, const Options &o) {
    std::string out;
    for (const auto &s : d.servers)
        if (s.name != NameOf(o.destination))
            out += "- `" + OptionOf(s.opts, "N") + "` (destination " + s.name + ")\n";
    return out.empty() ? out : "Other servers at this system:\n\n" + out;
}
} // namespace

std::string RenderBasisHandout(const Diagnosis &d, const Options &o,
                               const std::string &server_host) {
    std::ostringstream s;
    s << "# erpl-rev — steps that need Basis rights\n\n"
      << "Generated by `erpl-rev setup` for SAP system " << o.host << ":" << o.port
      << " (client " << o.client << ").\n"
      // With --print-runbook nothing has run yet, so claiming otherwise would
      // send a Basis team looking for objects that are not there.
      << (d.checks.empty()
              ? "These are the parts a client cannot do; the rest is what `erpl-rev setup` will do.\n\n"
              : "Everything else has already been done; these are the parts a client cannot do.\n\n")
      << "## 1. Allow the gateway registration\n\n"
      << "The server registers the PROGRAM_ID `" << o.program_id << "` at gateway `"
      << o.gwhost << ":" << o.gwserv << "`.\n"
      << "Add to the `reginfo` file (SMGW → Goto → Expert Functions → External Security,\n"
      << "or the file named by the `gw/reg_info` profile parameter):\n\n"
      << "```\n"
      << "P TP=" << o.program_id << " HOST="
      // Under a tunnel the gateway sees the address the forward egresses from --
      // the exit node -- not this machine. Printing a gethostname() value as if it
      // were authoritative would generate a line that refuses the registration,
      // and the usual "fix" for that is the wildcard the deny line exists to
      // prevent. Say where the real value comes from instead.
      << (o.tunnel_secret.empty() ? server_host : std::string("<see below>"))
      << " ACCESS=" << o.gwhost << " CANCEL=" << o.gwhost << "\n"
      << "D TP=*\n"
      << "```\n\n"
      << "`TP` is the PROGRAM_ID exactly, no wildcards. Keep the trailing deny line,\n"
      << "or the allow-list permits everything.\n\n"
      << "This line is for the destination `" << NameOf(o.destination) << "`. Add it: the "
         "lines of the other servers stay, and it has to stand before `D TP=*`.\n"
      << OtherServers(d, o) << "\n"
      << (o.tunnel_secret.empty()
              ? "`HOST` is the machine erpl-rev runs on.\n\n"
              : "`HOST` **cannot be filled in from here.** This server reaches the gateway\n"
                "through a tunnel (`" + o.tunnel_secret + "`), so the gateway sees the address\n"
                "the forward egresses from -- an exit node or bastion -- not the erpl-rev\n"
                "host. Take the value from the registration attempt in SMGW (Goto → Logged\n"
                "On Clients / the gateway trace) rather than inferring it, and pin the ACL\n"
                "to that one address. Do not widen it to a wildcard.\n\n"
                "The tunnel itself is outside SAP: it lives in the erpl-rev process and\n"
                "changes nothing in the `ZERPL` package, the RFC user's role, or the\n"
                "destination.\n\n")
      << "**Reloading reginfo needs no restart**: SMGW → Goto → Expert Functions →\n"
      << "External Security → Reread.\n\n"
      << "## 2. Profile parameters — only if registration is still refused\n\n"
      << "`gw/acl_mode = 1` (enforce the ACL) with `gw/reg_info` pointing at the file\n"
      << "above. **Changing these two needs an instance restart**, unlike the file\n"
      << "content itself. With `acl_mode=1` and no reginfo, every registration is\n"
      << "denied — which looks exactly like a network problem from the client side.\n\n"
      << "## 3. RFC communication user and role\n\n"
      << "Not created automatically: creating authorisation objects unattended is not\n"
      << "something a deployment tool should do.\n\n"
      << "- SU01: a user of type **Communications Data** (not Dialog).\n"
      << "- PFCG role with `S_RFC`: `ACTVT=16`, `RFC_TYPE=FUGR`, `RFC_NAME=ZERPL_REV`.\n"
      << "  That grants exactly the nine `Z_DUCKDB_*` modules and nothing else.\n\n"
      << "This is an ABAP-side authorisation, not a login for the server. The server\n"
      << "registers at the gateway with a PROGRAM_ID and supplies no SAP credentials\n"
      << "at all -- `S_RFC` governs invoking the function group from inside SAP. It is\n"
      << "a different user from the one in section 4, and needs no developer rights.\n\n"

      << "## 4. The user that runs `erpl-rev setup` needs S_DEVELOP\n\n"
      << "`setup` creates and activates ABAP objects over ADT. So do the commands\n"
      << "`erpl-rev sync` and `erpl-rev replicate` where `ZCL_ERPL_REV_CLIDRV` is\n"
      << "missing or for a server other than `ERPL_REV`. This needs:\n\n"
      << "```\n"
      << "S_DEVELOP: OBJTYPE=CLAS, ACTVT=01 (create) and 02 (change)\n"
      << "           plus PROG/INTF/TABL for the initial deploy\n"
      << "```\n\n"
      << "This is a **developer** authorisation and is normally absent on production.\n"
      << "Two ways to live without it, both supported:\n\n"
      << "- Import the ABAP as a **transport** instead of letting setup deploy it\n"
      << "  (docs/INSTALL.md), then run only `erpl-rev doctor`, which never writes.\n"
      << "- Use `--print-abap` on any command to get the exact ABAP and run it from\n"
      << "  SE38/SE24 as a user who does have the rights.\n\n"
      << "A user who only runs `sync`, `replicate` and the like starts the class\n"
      << "`ZCL_ERPL_REV_CLIDRV`. Beside the rights for ADT, that needs:\n\n"
      << "```\n"
      << "S_DEVELOP:  ACTVT=03 and 16, OBJTYPE=CLAS, OBJNAME=ZCL_ERPL_REV_CLIDRV\n"
      << "            (also ZCL_ERPL_REV_DIAG, for `erpl-rev doctor`)\n"
      << "S_ABPLNGVS: ACTVT=16, ABP_LNG_VS=one blank (standard ABAP)\n"
      << "```\n\n"
      << "With `--queue-only` they need no right: the periodic job runs the command.\n\n"
      << "The user in whose name a load runs -- the one above, or the user of the periodic\n"
      << "job -- also needs the right to display its source. One of these is enough:\n\n"
      << "```\n"
      << "S_TABU_NAM: ACTVT=03, TABLE=<table, view or CDS view>\n"
      << "S_TABU_DIS: ACTVT=03, DICBERCLS=<authorisation group of the table>\n"
      << "```\n\n"
      << "Current status for `" << o.user << "`: "
      << (d.develop_auth == Status::Ok      ? "granted."
          : d.develop_auth == Status::Fail  ? "**NOT granted** — setup cannot deploy as this user."
                                            : "not determined (the probe class was not reachable).")
      << "\n\n"

      << "## What setup already did\n\n";
    for (const auto &c : d.checks) {
        if (c.status == Status::Ok) s << "- ok: " << c.title << " — " << c.detail << "\n";
    }
    s << "\n## What was still failing when this was written\n\n";
    bool any = false;
    for (const auto &c : d.checks) {
        if (c.status == Status::Fail) { s << "- " << c.title << ": " << c.detail << "\n"; any = true; }
    }
    if (!any) s << "- nothing\n";
    return s.str();
}

// ---------------------------------------------------------------------------
// doctor
// ---------------------------------------------------------------------------

namespace {

void PrintReport(const Diagnosis &d) {
    std::cout << "\nerpl-rev doctor\n\n";
    for (const auto &c : d.checks) {
        std::cout << "[" << cli::Mark(c.status) << "] " << c.title << "\n";
        if (!c.detail.empty()) std::cout << "        " << c.detail << "\n";
        if (c.status != Status::Ok && !c.remedy.empty())
            std::cout << "        → " << c.remedy << "\n";
    }
    std::cout << "\n";
}

std::string JsonEscape(const std::string &s) {
    std::string o;
    for (char ch : s) {
        switch (ch) {
            case '"':  o += "\\\""; break;
            case '\\': o += "\\\\"; break;
            case '\n': o += "\\n";  break;
            case '\r': break;
            case '\t': o += "\\t";  break;
            default:   o += ch;
        }
    }
    return o;
}

void PrintJson(const Diagnosis &d) {
    auto name = [](Status s) {
        switch (s) {
            case Status::Ok: return "ok";
            case Status::Warn: return "warn";
            case Status::Fail: return "fail";
            default: return "unknown";
        }
    };
    std::cout << "{\"ready\":" << (d.AnyFailed() ? "false" : "true") << ",\"checks\":[";
    for (size_t i = 0; i < d.checks.size(); i++) {
        const auto &c = d.checks[i];
        if (i) std::cout << ",";
        std::cout << "{\"id\":\"" << JsonEscape(c.id) << "\",\"status\":\"" << name(c.status)
                  << "\",\"title\":\"" << JsonEscape(c.title) << "\",\"detail\":\""
                  << JsonEscape(c.detail) << "\",\"remedy\":\"" << JsonEscape(c.remedy) << "\"}";
    }
    std::cout << "]}\n";
}

} // namespace

int RunDoctor(Options o) {
    Resolve(o, !o.non_interactive && cli::IsTty() && !o.json);
    if (const std::string bad = cli::CheckDestination(o.destination); !bad.empty()) {
        std::fprintf(stderr, "erpl-rev doctor: %s\n", bad.c_str());
        return 2;
    }
    const Diagnosis d = Diagnose(o, true);
    if (o.json) PrintJson(d);
    else {
        PrintReport(d);
        if (d.AnyFailed())
            std::cout << "Not ready. Run `erpl-rev setup` to fix what can be fixed\n"
                         "automatically, or `erpl-rev setup --print-runbook` to do it by hand.\n\n";
        else
            std::cout << "Ready.\n\n";
    }
    return d.AnyFailed() ? 1 : 0;
}

// ---------------------------------------------------------------------------
// setup
// ---------------------------------------------------------------------------

namespace {

// Write an embedded ABAP source to a temp file, substituting the values that are
// hardcoded in the shipped source. A classrun takes no parameters, so the only
// way to parameterise the destination's gateway service and program id is to
// template the source before deploying it.
std::filesystem::path Materialise(const abap::Asset &a, const Options &o,
                                  const std::filesystem::path &dir) {
    std::string src(a.text);
    auto sub = [&](const std::string &from, const std::string &to) {
        for (size_t p = 0; (p = src.find(from, p)) != std::string::npos; p += to.size())
            src.replace(p, from.size(), to);
    };
    sub("'sapgw00'", "'" + GwService(o.gwserv) + "'");
    // ZCL_ERPL_REV_SETUP belongs to ERPL_REV: another server never renders its
    // program id into it.
    if (!Second(o.destination) && o.program_id != "ERPL_REV") sub("program = 'ERPL_REV'", "program = '" + o.program_id + "'");
    // The release goes into the probe; a development build claims none.
    if (IsRelease(o.version)) sub("abap version=unknown", "abap version=" + o.version);

    const auto path = dir / a.file;
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    out.write(src.data(), static_cast<std::streamsize>(src.size()));
    return path;
}

} // namespace

int RunSetup(Options o) {
    const bool interactive = !o.non_interactive && cli::IsTty();
    Resolve(o, interactive);
    std::string bad = cli::CheckDestination(o.destination);
    if (bad.empty()) bad = cli::CheckProgramId(o.program_id, o.destination);
    if (!bad.empty()) {
        std::fprintf(stderr, "erpl-rev setup: %s\n", bad.c_str());
        return 2;
    }

    if (o.non_interactive && (o.user.empty() || o.password.empty())) {
        std::fprintf(stderr,
            "erpl-rev setup: --non-interactive needs SAP_USER and SAP_PASSWORD "
            "in the environment (or --sap-user).\n");
        return 2;
    }

    // Before the diagnosis, not after: this needs no SAP system to decide, and
    // making the operator wait out a full interrogation to be told a flag is
    // wrong is a poor trade.
    if (o.package_set || o.transport_set) {
        const std::string conflict = TransportConflict(
            o.package.empty() ? "$TMP" : o.package, o.transport);
        if (!conflict.empty()) {
            std::cout << "Refusing to run: " << conflict << "\n";
            return 2;
        }
    }

    // Nothing about a second server is saved: a later plain `setup` would point
    // ERPL_REV to it.
    if (interactive && !Second(o.destination)) OfferToSave(o);

    // The machine the SERVER registers from, not the one running setup. They are
    // the same often enough that defaulting to this hostname is right most of the
    // time, and wrong in exactly the layout the documentation draws: CLI on a
    // laptop, server on a host near SAP. When they differ, the handout named the
    // laptop -- so Basis allowed a machine that never registers and refused the
    // one that does, and the server still logs "listening" either way.
    const std::string server_host =
        o.server_host_set ? o.server_host : cli::LocalHostname();

    if (o.print_runbook) {
        Diagnosis empty;
        std::cout << RenderBasisHandout(empty, o, server_host);
        return 0;
    }

    std::cout << "Diagnosing " << o.host << ":" << o.port << " (client " << o.client << ")…\n";
    Diagnosis d = Diagnose(o, true);
    PrintReport(d);

    // Asked before the plan is printed, because the answer changes the reginfo
    // line in the handout the plan hands over.
    if (!d.gateway_reachable && !d.gateway_unknown && o.tunnel_secret.empty())
        OfferTunnel(o, interactive);

    Plan p = MakePlan(d, o);

    if (!p.blocked.empty()) {
        std::cout << "Refusing to run: " << p.blocked << "\n";
        return 2;
    }

    std::cout << "Planned changes\n\n";
    if (p.nothing_to_do) {
        std::cout << "  nothing — the SAP side is already set up.\n\n";
    } else {
        const std::string on_request =
            p.transport.empty() ? "" : " on request " + p.transport;
        if (p.deploy_objects)
            std::cout << "  · deploy " << p.objects.size() << " ABAP objects into "
                      << p.target_package << on_request << ": " << Listed(p.objects) << "\n";
        if (p.deploy_objects && IsRelease(d.release) && !IsRelease(o.version))
            std::cout << "  ! SAP has the objects of release " << d.release << ". This program is "
                         "a development build and cannot tell which is newer.\n";
        if (p.ask_again)
            std::cout << "  · then ask the new ABAP, and create only what is missing "
                         "(function modules, destination ERPL_REV)\n";
        if (p.ask_again && In(d.differ, "ZCL_ERPL_REV_MKFM"))
            std::cout << "  · and run ZCL_ERPL_REV_MKFM again, it changed (not while another "
                         "server is there)\n";
        if (p.create_function_group)
            std::cout << "  · create function group ZERPL_REV in " << p.target_package
                      << on_request << "\n";
        if (p.refresh_setup_class)
            std::cout << "  · re-render ZCL_ERPL_REV_SETUP for program id " << o.program_id
                      << " and redeploy it (the deployed copy still carries the old id)\n";
        if (p.run_setup_class)
            std::cout << "  · run ZCL_ERPL_REV_SETUP  (destination " << o.program_id
                      << ", gateway " << GwService(o.gwserv) << ", registration mode)\n";
        if (p.run_mkfm)
            std::cout << "  · run ZCL_ERPL_REV_MKFM   (the nine Z_DUCKDB_* function modules)\n";
        if (p.create_destination)
            std::cout << "  · create destination " << o.destination << " (program id "
                      << o.program_id << ", gateway " << GwService(o.gwserv)
                      << "); ERPL_REV stays as it is\n";
        if (!Second(o.destination) && o.program_set && o.program_id != "ERPL_REV")
            std::cout << "  ! --program-id points ERPL_REV to " << o.program_id
                      << " for everybody; a second server needs --destination.\n";
        std::cout << "\n";
    }
    if (!p.manual_steps.empty()) {
        std::cout << "Left for a human (setup cannot do these from a client)\n\n";
        for (const auto &m : p.manual_steps) std::cout << "  · " << m << "\n";
        std::cout << "\n";
    }

    if (o.dry_run) {
        std::cout << "--dry-run: nothing was changed.\n";
        return 0;
    }
    if (p.nothing_to_do) {
        std::cout << "Nothing to do.\n";
        return 0;
    }
    if (d.develop_auth == Status::Fail) {
        // Better to stop here than to create four objects and fail on the fifth,
        // leaving the system half-deployed and the user reading an ADT error
        // that never mentions the word authorisation.
        std::cout << "\nCannot deploy: " << o.user << " lacks S_DEVELOP for classes.\n"
                     "  setup creates and activates ABAP objects, which needs\n"
                     "  S_DEVELOP OBJTYPE=CLAS ACTVT=01 and 02.\n"
                     "  Either run setup as a developer, import the transport instead\n"
                     "  (docs/INSTALL.md), or use `erpl-rev setup --print-runbook` for the\n"
                     "  handout to give whoever does have the rights.\n";
        return 1;
    }
    if (!d.have_uvx || !d.adt_reachable) {
        std::cout << "Cannot deploy automatically (see the failures above).\n"
                     "Run `erpl-rev setup --print-runbook` for the manual steps.\n";
        return 1;
    }
    if (interactive) {
        if (!cli::Confirm("Apply these changes to " + o.host + "?", o.assume_yes)) {
            std::cout << "Aborted; nothing was changed.\n";
            return 1;
        }
    } else if (!o.assume_yes) {
        // Nobody was asked, so nobody consented. --non-interactive says "do not
        // prompt me", which is not the same as "yes, change my ERP system": a CI
        // job that grew a TTY-less shell should not start writing to production
        // because of it. Only -y/--yes means yes.
        std::cout << "Refusing to change " << o.host << " without confirmation: there is no\n"
                     "terminal to ask on. Re-run with --yes if that is what you meant, or\n"
                     "with --dry-run to see the plan only.\n";
        return 2;
    }

    // --- execute -----------------------------------------------------------
    adt::Conn conn{o.host, o.port, o.client, o.user, o.password, false, 600};
    std::error_code ec;
    const auto tmp = std::filesystem::temp_directory_path(ec) / "erpl-rev-abap";
    std::filesystem::create_directories(tmp, ec);

    int failures = 0;
    if (p.deploy_objects) {
        // The order below is not cosmetic: the interface precedes util because
        // replicate's signature references it, typemap precedes util because util
        // depends on it, and the worker report precedes the replicate report which
        // SUBMITs it. deploy-abap.sh learned each of these the hard way.
        for (const auto &a : abap::ProductionAssets()) {
            if (!In(p.objects, a.name)) continue;
            const auto file = Materialise(a, o, tmp);
            adt::CreateObject(conn, std::string(a.adt_type), std::string(a.name),
                              p.target_package, std::string(a.description), p.transport);
            auto w = adt::WriteSource(conn, std::string(a.name), file.string(),
                                      std::string(a.src_type), p.transport);
            const bool ok = adt::ActivationSucceeded(w);
            if (!ok && a.name == kEngineClass && !In(d.differ, a.name) &&
                w.output.find("Activation completed with") != std::string::npos) {
                // The source is in SAP, but an engine of another release can lack what it
                // uses. Where the class worked before, targets depend on it: a failure.
                std::cout << "  note " << a.name << " was not activated: " << kNoEngine << "\n"
                          << "        " << w.output.substr(0, 600) << "\n";
                continue;
            }
            std::cout << (ok ? "  ok   " : "  FAIL ") << a.name << "\n";
            if (!ok) {
                failures++;
                std::cout << "        " << w.output.substr(0, 200) << "\n";
            }
        }
    }
    if (p.ask_again) {
        // Once: the ABAP that is there now says what is missing.
        const bool mkfm_changed = In(d.differ, "ZCL_ERPL_REV_MKFM") ||
                                  In(d.missing, "ZCL_ERPL_REV_MKFM");
        d = Diagnose(o, false);
        d.mkfm_changed = mkfm_changed;
        p = MakePlan(d, o);
        p.deploy_objects = false;
        if (!d.lists_servers) {
            p = Plan{};
            p.blocked = "the new ABAP did not answer, so nothing else was changed. Look at "
                        "the objects in SAP and run setup again.";
        }
        if (!p.blocked.empty()) {
            std::cout << "  FAIL " << p.blocked << "\n";
            failures++;
            p = Plan{};
        }
        if (!p.mkfm_by_hand.empty()) std::cout << "  ! " << p.mkfm_by_hand << "\n";
    }
    if (p.create_function_group) {
        // Must exist before MKFM: RS_FUNCTIONMODULE_INSERT fails with
        // invalid_function_pool otherwise, and nothing else creates it.
        // The function group carries the transport for the nine RFC modules too:
        // RS_FUNCTIONMODULE_INSERT records nothing of its own (verified on A4H --
        // e071 has no row for the module), but a function module is a sub-object
        // of its group, so the group's R3TR entry takes the whole pool along.
        adt::CreateObject(conn, "FUGR/F", "ZERPL_REV", p.target_package,
                          "erpl-rev RFC function group", p.transport);
        std::cout << "  ok   function group ZERPL_REV\n";
    }
    if (p.refresh_setup_class) {
        // The deployed copy bakes in the old program id / gateway service;
        // re-render from the template with the requested values and overwrite
        // it, exactly like the full deploy does for every object.
        for (const auto &a : abap::ProductionAssets()) {
            if (a.name != "ZCL_ERPL_REV_SETUP") continue;
            const auto file = Materialise(a, o, tmp);
            adt::CreateObject(conn, std::string(a.adt_type), std::string(a.name),
                              p.target_package, std::string(a.description), p.transport);
            auto w = adt::WriteSource(conn, std::string(a.name), file.string(),
                                      std::string(a.src_type), p.transport);
            const bool ok = adt::ActivationSucceeded(w);
            std::cout << (ok ? "  ok   " : "  FAIL ") << a.name << " (re-rendered)\n";
            if (!ok) {
                failures++;
                std::cout << "        " << w.output.substr(0, 200) << "\n";
            }
        }
    }
    if (p.run_setup_class) {
        auto r = adt::RunClass(conn, "ZCL_ERPL_REV_SETUP");
        std::string why;
        const bool ok = r.ok() &&
            SetupClassSucceeded(r.output, o.program_id, GwService(o.gwserv), why);
        std::cout << (ok ? "  ok   " : "  FAIL ") << "ZCL_ERPL_REV_SETUP (destination)\n";
        if (!ok) {
            failures++;
            std::cout << "        " << (why.empty() ? r.output.substr(0, 300) : why) << "\n";
        }
    }
    if (p.run_mkfm) {
        auto r = adt::RunClass(conn, "ZCL_ERPL_REV_MKFM");
        std::string why;
        const bool ok = r.ok() && MkfmSucceeded(r.output, FunctionModuleNames(), why);
        std::cout << (ok ? "  ok   " : "  FAIL ") << "ZCL_ERPL_REV_MKFM (function modules)\n";
        if (!ok) {
            failures++;
            std::cout << "        " << (why.empty() ? r.output.substr(0, 300) : why) << "\n";
        }
    }

    if (p.create_destination) {
        const std::string nonce = abapgen::MakeNonce();
        abapgen::TempClassrun cls(conn, "E", nonce, false);
        std::string out, why = cls.Deploy(abapgen::RenderDestination(
                             o.destination, o.program_id, GwService(o.gwserv), nonce));
        if (why.empty()) why = cls.Run(out);
        const bool ok = why.empty() &&
            SetupClassSucceeded(out, o.program_id, GwService(o.gwserv), why);
        std::cout << (ok ? "  ok   " : "  FAIL ") << "destination " << o.destination << "\n";
        if (!ok) {
            failures++;
            std::cout << "        " << why << "\n";
        }
    }

    // --- the handout, always -----------------------------------------------
    Diagnosis after = Diagnose(o, false);
    const std::string handout = RenderBasisHandout(after, o, server_host);
    const auto hp = std::filesystem::current_path(ec) / HandoutName(o.destination);
    { std::ofstream h(hp, std::ios::trunc); h << handout; }
    std::cout << "\nWrote " << hp.string() << " — the steps that need Basis rights.\n";

    // --- verify -------------------------------------------------------------
    // "Deployed" is not "working". The only claim worth making is that a round
    // trip happened, so that is the one setup makes.
    const Check *rt = after.Find("sap.destination");
    if (rt && rt->status == Status::Ok) {
        std::cout << "\nRound trip verified: ABAP called out through " << NameOf(o.destination)
                  << " and got an answer.\n";
        return failures ? 1 : 0;
    }
    // At a first setup no server can answer yet: it needs what was just created.
    // So the work is done if the destination is there and only the answer is missing.
    const ServerSeen *own = FindServer(after, NameOf(o.destination));
    if (!failures && own && !own->two && own->rc != 0) {
        std::cout << "\nSetup is done. The server at " << NameOf(o.destination)
                  << " does not answer yet: start it, and if\n"
                     "the gateway refuses it, see the handout. Then run `erpl-rev doctor`.\n";
        return 0;
    }
    std::cout << "\nDeployed, but the round trip did NOT complete yet.\n"
                 "That is expected if the server is not running, or if the gateway has not\n"
                 "been told to accept the registration — see the handout, then start the\n"
                 "server and re-run `erpl-rev doctor`.\n";
    return 1;
}

} // namespace erpl_rev::setup
