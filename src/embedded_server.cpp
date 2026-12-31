#include "embedded_server.hpp"
#include "cli_common.hpp"
#include "db_client.hpp"

#include "logging.hpp"
#include "rfc_handlers.hpp"
#include "sap_uc.hpp"
#include "erpl_sapnwrfc.hpp"

#include <algorithm>
#include <chrono>
#include <exception>
#include <string>
#include <vector>

namespace erpl_rev {

namespace {

constexpr size_t kMaxRecentLogs = 100;

int64_t NowEpochMs() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::system_clock::now().time_since_epoch())
        .count();
}

void OnEmbeddedStateChange(RFC_SERVER_HANDLE, RFC_STATE_CHANGE *change) {
    if (!change) return;
    log::get().Info("server", "rfc server state changed",
                    {{"old_state", static_cast<long long>(change->oldState)},
                     {"new_state", static_cast<long long>(change->newState)}});
}

} // namespace

EmbeddedServer::EmbeddedServer() = default;

EmbeddedServer::~EmbeddedServer() {
    Stop();
    log::get().SetSink({});
}

void EmbeddedServer::PushLog(const std::string &line) {
    std::lock_guard<std::mutex> lk(state_mu_);
    logs_.push_back(line);
    while (logs_.size() > kMaxRecentLogs) {
        logs_.pop_front();
    }
}

bool EmbeddedServer::Start(const EmbeddedConfig &cfg, std::string &err_out) {
    std::lock_guard<std::mutex> op_lk(op_mu_);
    {
        std::lock_guard<std::mutex> st_lk(state_mu_);
        if (running_ || server_ != nullptr) {
            err_out = "erpl-rev server is already running";
            return false;
        }
    }

    if (cfg.program_id.empty()) {
        err_out = "program_id is required";
        std::lock_guard<std::mutex> st_lk(state_mu_);
        state_ = "error";
        last_error_ = err_out;
        return false;
    }
    if (cfg.gwhost.empty() || cfg.gwserv.empty()) {
        err_out = "gwhost and gwserv are required";
        std::lock_guard<std::mutex> st_lk(state_mu_);
        state_ = "error";
        last_error_ = err_out;
        return false;
    }

    std::string destination = cfg.destination;
    std::string bad = cli::CheckDestination(destination);
    if (bad.empty()) bad = cli::CheckProgramId(cfg.program_id, destination);
    if (!bad.empty()) {
        err_out = bad;
        std::lock_guard<std::mutex> st_lk(state_mu_);
        state_ = "error";
        last_error_ = err_out;
        return false;
    }

    const int reg_count = std::clamp(cfg.reg_count, 1, 16);
    {
        std::lock_guard<std::mutex> st_lk(state_mu_);
        state_ = "starting";
        program_id_ = cfg.program_id;
        gwhost_ = cfg.gwhost;
        gwserv_ = cfg.gwserv;
        reg_count_ = reg_count;
        db_path_ = cfg.db_path;
        last_error_.clear();
        started_at_ms_ = 0;
    }

    log::get().SetSink([this](const std::string &line) { PushLog(line); });

    RFC_SERVER_HANDLE server = nullptr;
    bool handlers_installed = false;
    try {
        unsigned maj = 0, min = 0, patch = 0;
        const SAP_UC *ver = RfcGetVersion(&maj, &min, &patch);
        const std::string ver_str = ver ? uc2std(ver)
                                        : (std::to_string(maj) + "." + std::to_string(min) + "." + std::to_string(patch));
        {
            std::lock_guard<std::mutex> st_lk(state_mu_);
            rfc_version_ = ver_str;
        }

        // Before anything writes: migrations, init SQL and handlers come after.
        dbc::RefuseForeignDatabase(dbc::DatabaseOwner(cfg.db_path), destination);
        InstallHandlers(cfg.db_path, cfg.init_sql);
        handlers_installed = true;
        SetServerIdentity(destination, cfg.program_id, reg_count);

        auto uprog = std2uc(cfg.program_id);
        auto ugwh = std2uc(cfg.gwhost);
        auto ugws = std2uc(cfg.gwserv);
        auto uregc = std2uc(std::to_string(reg_count));

        std::vector<RFC_CONNECTION_PARAMETER> params = {
            {cU("program_id"), uprog.data()},
            {cU("gwhost"), ugwh.data()},
            {cU("gwserv"), ugws.data()},
            {cU("reg_count"), uregc.data()},
        };

        RFC_ERROR_INFO info{};
        server = RfcCreateServer(params.data(), static_cast<unsigned>(params.size()), &info);
        if (!server) {
            throw_rfc("RfcCreateServer", info);
        }

        RfcAddServerStateChangedListener(server, OnEmbeddedStateChange, &info);

        if (RfcLaunchServer(server, &info) != RFC_OK) {
            throw_rfc("RfcLaunchServer", info);
        }

        {
            std::lock_guard<std::mutex> st_lk(state_mu_);
            server_ = server;
            running_ = true;
            state_ = "running";
            started_at_ms_ = NowEpochMs();
            last_error_.clear();
        }

        log::get().Info("server", "embedded server listening",
                        {{"program_id", cfg.program_id},
                         {"gwhost", cfg.gwhost},
                         {"gwserv", cfg.gwserv},
                         {"reg_count", static_cast<long long>(reg_count)}});
        err_out.clear();
        return true;
    } catch (const std::exception &e) {
        err_out = e.what();
    } catch (...) {
        err_out = "unknown error starting embedded erpl-rev server";
    }

    if (server) {
        RFC_ERROR_INFO cleanup_info{};
        RfcDestroyServer(server, &cleanup_info);
    }
    if (handlers_installed) {
        ShutdownHandlers();
    }
    {
        std::lock_guard<std::mutex> st_lk(state_mu_);
        server_ = nullptr;
        running_ = false;
        state_ = "error";
        last_error_ = err_out;
        started_at_ms_ = 0;
    }
    log::get().Error("server", "embedded server failed to start", {{"error", err_out}});
    return false;
}

void EmbeddedServer::Stop() {
    std::lock_guard<std::mutex> op_lk(op_mu_);
    RFC_SERVER_HANDLE h = nullptr;
    {
        std::lock_guard<std::mutex> st_lk(state_mu_);
        if (!server_ && !running_) {
            if (state_ != "error") {
                state_ = "stopped";
            }
            return;
        }
        h = server_;
        server_ = nullptr;
        running_ = false;
    }

    if (h) {
        RFC_ERROR_INFO info{};
        RfcShutdownServer(h, 5, &info);
        RfcDestroyServer(h, &info);
    }
    ShutdownHandlers();

    {
        std::lock_guard<std::mutex> st_lk(state_mu_);
        state_ = "stopped";
        started_at_ms_ = 0;
    }
    log::get().Info("server", "embedded server stopped");
}

EmbeddedStatus EmbeddedServer::Status() const {
    std::lock_guard<std::mutex> st_lk(state_mu_);
    EmbeddedStatus s;
    s.running = running_;
    s.state = state_;
    s.program_id = program_id_;
    s.gwhost = gwhost_;
    s.gwserv = gwserv_;
    s.reg_count = reg_count_;
    s.db_path = db_path_;
    s.rfc_version = rfc_version_;
    s.last_error = last_error_;
    s.started_at_ms = started_at_ms_;
    s.recent_logs.assign(logs_.begin(), logs_.end());
    return s;
}

} // namespace erpl_rev
