#include "adt.hpp"

#include <array>
#include <vector>
#include <cstdio>
#include <cstdlib>
#include <filesystem>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <sys/wait.h>   // WIFEXITED / WEXITSTATUS on the pclose status
#define ERPL_POPEN  popen
#define ERPL_PCLOSE pclose
#endif

namespace erpl_rev::adt {
namespace {

// Quote one argv element for the platform launcher.
//
// On Windows we call CreateProcessA directly (bypassing cmd.exe), so we use
// exact CommandLineToArgvW / MSVCRT quoting: `%` is literal and never expanded,
// while spaces, tabs, quotes and trailing backslashes are escaped precisely.
// On POSIX popen goes through /bin/sh, so single quotes protect everything
// except a single quote itself.
std::string Quote(const std::string &s) {
#ifdef _WIN32
    for (char ch : s) {
        if (ch == '\n' || ch == '\r') return std::string();
    }
    if (s.empty()) return "\"\"";
    bool needs_quotes = false;
    for (char ch : s) {
        if (ch == ' ' || ch == '\t' || ch == '"') {
            needs_quotes = true;
            break;
        }
    }
    if (!needs_quotes) return s;

    std::string out = "\"";
    size_t backslashes = 0;
    for (char ch : s) {
        if (ch == '\\') {
            backslashes++;
        } else if (ch == '"') {
            out.append(backslashes * 2 + 1, '\\');
            out += '"';
            backslashes = 0;
        } else {
            if (backslashes > 0) {
                out.append(backslashes, '\\');
                backslashes = 0;
            }
            out += ch;
        }
    }
    if (backslashes > 0) out.append(backslashes * 2, '\\');
    out += '"';
    return out;
#else
    std::string out = "'";
    for (char ch : s) {
        if (ch == '\'') out += "'\\''";
        else out += ch;
    }
    return out + "'";
#endif
}

// Returns empty if any element could not be quoted safely; the caller must
// treat that as a refusal to run, never as an empty command line.
std::string Join(const std::vector<std::string> &argv, bool &ok) {
    std::string cmd;
    ok = true;
    for (size_t i = 0; i < argv.size(); i++) {
        const std::string q = Quote(argv[i]);
        if (q.empty() && !argv[i].empty()) { ok = false; return std::string(); }
        if (i) cmd += ' ';
        cmd += q;
    }
    return cmd;
}

} // namespace

Result RunCapture(const std::vector<std::string> &argv) {
    Result r;
    if (argv.empty()) {
        r.spawn_failed = true;
        return r;
    }
    // An explicit path that does not exist is a missing tool, on every
    // platform. Without this the verdict depends on the shell: POSIX sh exits
    // 127 ("command not found", detected below) but Windows CreateProcess fails
    // with ERROR_FILE_NOT_FOUND. Bare names ("erpl-adt", "uvx") still go
    // through PATH lookup.
    if (argv[0].find_first_of("/\\") != std::string::npos) {
        std::error_code ec;
        if (!std::filesystem::exists(argv[0], ec) || ec) {
            r.spawn_failed = true;
            r.output = "erpl-rev: '" + argv[0] +
                       "' does not exist: missing tool or bad --adt-path";
            return r;
        }
    }
    bool quotable = false;
    const std::string joined = Join(argv, quotable);
    if (!quotable) {
        r.spawn_failed = true;
        r.output = "erpl-rev: an argument contains a character that cannot be quoted "
                   "safely (newline/CR). Refusing to run.";
        return r;
    }
#ifdef _WIN32
    SECURITY_ATTRIBUTES sa{};
    sa.nLength = sizeof(sa);
    sa.bInheritHandle = TRUE;

    HANDLE read_pipe = nullptr;
    HANDLE write_pipe = nullptr;
    if (!CreatePipe(&read_pipe, &write_pipe, &sa, 0)) {
        r.spawn_failed = true;
        r.output = "erpl-rev: CreatePipe failed (Win32 error " +
                   std::to_string(GetLastError()) + ")";
        return r;
    }
    SetHandleInformation(read_pipe, HANDLE_FLAG_INHERIT, 0);

    HANDLE nul_in = CreateFileA("NUL", GENERIC_READ,
                                FILE_SHARE_READ | FILE_SHARE_WRITE, &sa,
                                OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);

    STARTUPINFOA si{};
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdInput = (nul_in != INVALID_HANDLE_VALUE) ? nul_in : nullptr;
    si.hStdOutput = write_pipe;
    si.hStdError = write_pipe;

    PROCESS_INFORMATION pi{};
    std::vector<char> mutable_cmd(joined.begin(), joined.end());
    mutable_cmd.push_back('\0');

    const BOOL started = CreateProcessA(
        nullptr, mutable_cmd.data(), nullptr, nullptr, TRUE,
        CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi);
    const DWORD start_err = started ? 0 : GetLastError();

    // Close the parent's copies of child handles immediately so ReadFile sees
    // EOF as soon as the child exits.
    CloseHandle(write_pipe);
    if (nul_in != INVALID_HANDLE_VALUE) CloseHandle(nul_in);

    if (!started) {
        CloseHandle(read_pipe);
        r.spawn_failed = true;
        r.output = "erpl-rev: failed to start '" + argv[0] +
                   "' (Win32 error " + std::to_string(start_err) + ")";
        return r;
    }

    std::array<char, 4096> buf{};
    DWORD nread = 0;
    while (ReadFile(read_pipe, buf.data(), static_cast<DWORD>(buf.size()),
                    &nread, nullptr) && nread > 0) {
        r.output.append(buf.data(), nread);
    }
    CloseHandle(read_pipe);

    WaitForSingleObject(pi.hProcess, INFINITE);
    DWORD exit_code = static_cast<DWORD>(-1);
    GetExitCodeProcess(pi.hProcess, &exit_code);
    CloseHandle(pi.hProcess);
    CloseHandle(pi.hThread);
    r.exit_code = static_cast<int>(exit_code);
    return r;
#else
    // 2>&1: erpl-adt writes diagnostics to stderr, and a caller trying to work
    // out why a step failed needs them interleaved with the rest.
    const std::string cmd = joined + " 2>&1";
    FILE *p = ERPL_POPEN(cmd.c_str(), "r");
    if (!p) {
        r.spawn_failed = true;
        return r;
    }
    std::array<char, 4096> buf{};
    while (std::fgets(buf.data(), static_cast<int>(buf.size()), p)) r.output += buf.data();
    const int rc = ERPL_PCLOSE(p);
    r.exit_code = (rc == -1) ? -1 : (WIFEXITED(rc) ? WEXITSTATUS(rc) : -1);
    // 127 is the shell's "command not found": the tool is absent rather than
    // failing, which callers report very differently.
    if (r.exit_code == 127) r.spawn_failed = true;
    return r;
#endif
}

// How to invoke erpl-adt on this machine.
//
// `uvx erpl-adt` is the normal answer and needs no setup: uv downloads the
// tool from PyPI on first use. But erpl-rev also ships as a standalone binary
// and in Docker, where uv may be absent, and the old code simply assumed it --
// which meant every SAP-touching command failed with "command not found"
// wearing a costume.
//
// Resolved once and cached: an explicit override, then a plain erpl-adt on
// PATH (the pip/Homebrew/Docker install), then uvx.
static std::vector<std::string> g_launcher;
static bool g_launcher_resolved = false;
static std::string g_launcher_override;

void SetToolPath(const std::string &path) {
    g_launcher_override = path;
    g_launcher_resolved = false;
}

const std::vector<std::string> &Launcher() {
    if (g_launcher_resolved) return g_launcher;
    g_launcher_resolved = true;

    auto works = [](const std::vector<std::string> &argv) {
        auto probe = argv;
        probe.push_back("--version");
        return RunCapture(probe).ok();
    };

    if (!g_launcher_override.empty() && works({g_launcher_override})) {
        g_launcher = {g_launcher_override};
    } else if (works({"erpl-adt"})) {
        g_launcher = {"erpl-adt"};
    } else {
        // Last, because it is the slowest: uvx re-resolves the environment on
        // every call even when the wheel is already cached.
        g_launcher = {"uvx", "erpl-adt"};
    }
    return g_launcher;
}

std::string ToolHint() {
    return "erpl-adt is required for the SAP side. Install it with one of:\n"
           "    uv tool install erpl-adt     (or have `uv` on PATH; uvx fetches it)\n"
           "    pip install erpl-adt\n"
           "  or point at an existing binary with --adt-path.";
}

bool ToolAvailable() { return !ToolVersion().empty(); }

std::string ToolVersion() { return ProbeTool().version; }

ToolProbe ProbeTool(std::vector<std::string> argv) {
    if (argv.empty()) argv = Launcher();
    bool quotable = false;
    const std::string what = Join(argv, quotable);
    argv.push_back("--version");
    auto r = RunCapture(argv);
    ToolProbe p;
    if (!r.ok()) {
        if (r.spawn_failed) {
            p.diagnostic = "the erpl-adt launcher could not be started (" + what +
                           "): missing tool or bad --adt-path";
        } else {
            // The launcher ran but --version failed: a broken uv cache or a
            // failed download looks exactly like this. Surface what it said.
            auto nl = r.output.find('\n');
            std::string first =
                nl == std::string::npos ? r.output : r.output.substr(0, nl);
            while (!first.empty() && (first.back() == '\r' || first.back() == ' ' ||
                                      first.back() == '\t'))
                first.pop_back();
            p.ran = true;
            p.diagnostic = "`" + what + " --version` failed (exit " +
                           std::to_string(r.exit_code) + ")" +
                           (first.empty() ? " with no output" : ": " + first);
        }
        return p;
    }
    p.ran = true;
    // Trim to the first line; the version banner may be followed by other output.
    auto nl = r.output.find('\n');
    p.version = nl == std::string::npos ? r.output : r.output.substr(0, nl);
    while (!p.version.empty() && (p.version.back() == '\r' || p.version.back() == ' '))
        p.version.pop_back();
    return p;
}

Result Run(const Conn &c, const std::vector<std::string> &args) {
    std::vector<std::string> argv = Launcher();
    for (const std::string &a : {std::string("--host"), c.host,
                                 std::string("--port"), c.port,
                                 std::string("--user"), c.user,
                                 std::string("--client"), c.client,
                                 // --password-env, never --password: an argument
                                 // is visible in the process list to every user
                                 // on the machine.
                                 std::string("--password-env"),
                                 std::string("ERPL_REV_SAP_PASSWORD"),
                                 std::string("--timeout"), std::to_string(c.timeout_s)})
        argv.push_back(a);
    argv.insert(argv.end(), args.begin(), args.end());

    // Pass the password through the environment for the child only.
#ifdef _WIN32
    _putenv_s("ERPL_REV_SAP_PASSWORD", c.password.c_str());
#else
    setenv("ERPL_REV_SAP_PASSWORD", c.password.c_str(), 1);
#endif
    auto r = RunCapture(argv);
#ifdef _WIN32
    _putenv_s("ERPL_REV_SAP_PASSWORD", "");
#else
    unsetenv("ERPL_REV_SAP_PASSWORD");
#endif
    return r;
}

Result CreateObject(const Conn &c, const std::string &adt_type, const std::string &name,
                    const std::string &package, const std::string &description,
                    const std::string &transport) {
    std::vector<std::string> a{"object", "create", "--type", adt_type, "--name", name,
                               "--package", package, "--description", description};
    if (!transport.empty()) { a.push_back("--transport"); a.push_back(transport); }
    return Run(c, a);
}

Result WriteSource(const Conn &c, const std::string &name, const std::string &file,
                   const std::string &src_type, const std::string &transport) {
    std::vector<std::string> a{"source", "write", name};
    if (!src_type.empty()) { a.push_back("--type"); a.push_back(src_type); }
    a.push_back("--file");
    a.push_back(file);
    a.push_back("--activate");
    if (!transport.empty()) { a.push_back("--transport"); a.push_back(transport); }
    return Run(c, a);
}

Result RunClass(const Conn &c, const std::string &name) {
    return Run(c, {"object", "run", name});
}

Result DeleteObject(const Conn &c, const std::string &uri) {
    return Run(c, {"object", "delete", uri});
}

bool ActivationSucceeded(const Result &r) {
    if (r.spawn_failed) return false;
    const std::string &o = r.output;
    auto has = [&](const char *needle) { return o.find(needle) != std::string::npos; };
    return has("Activated") || has("Nothing to activate");
}

} // namespace erpl_rev::adt
