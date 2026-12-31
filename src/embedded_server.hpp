// Embedded in-process lifecycle API for hosting erpl-rev inside another binary
// (e.g. erpl-outpost). Unlike main.cpp, this never calls std::exit() and never
// installs process-global signal handlers.
#pragma once

#include <cstdint>
#include <deque>
#include <mutex>
#include <string>
#include <vector>

namespace erpl_rev {

struct EmbeddedConfig {
    std::string program_id = "ERPL_REV";
    std::string gwhost = "127.0.0.1";
    std::string gwserv = "3300";
    int reg_count = 2;
    std::string db_path;   // e.g. <data_dir>/erpl-rev.duckdb (empty => :memory:)
    std::string init_sql;  // optional boot SQL
    // The name ABAP calls this server by; see docs/server.md.
    std::string destination = "ERPL_REV";
};

struct EmbeddedStatus {
    bool running = false;
    std::string state = "stopped"; // "stopped" | "starting" | "running" | "error"
    std::string program_id;
    std::string gwhost;
    std::string gwserv;
    int reg_count = 0;
    std::string db_path;
    std::string rfc_version;
    std::string last_error;
    int64_t started_at_ms = 0;
    std::vector<std::string> recent_logs;
};

class EmbeddedServer {
public:
    EmbeddedServer();
    ~EmbeddedServer();
    EmbeddedServer(const EmbeddedServer &) = delete;
    EmbeddedServer &operator=(const EmbeddedServer &) = delete;

    // Start the registered RFC server and open DuckDbBridge at cfg.db_path.
    // Returns false and populates err_out on validation/connection/launch failure.
    bool Start(const EmbeddedConfig &cfg, std::string &err_out);

    // Gracefully stop the registered RFC server and close DuckDbBridge (idempotent).
    void Stop();

    // Non-blocking snapshot of the current server state and recent log tail.
    EmbeddedStatus Status() const;

private:
    void PushLog(const std::string &line);

    mutable std::mutex state_mu_;
    std::mutex op_mu_;
    void *server_ = nullptr; // RFC_SERVER_HANDLE
    bool running_ = false;
    std::string state_ = "stopped";
    std::string program_id_;
    std::string gwhost_;
    std::string gwserv_;
    int reg_count_ = 0;
    std::string db_path_;
    std::string rfc_version_;
    std::string last_error_;
    int64_t started_at_ms_ = 0;
    std::deque<std::string> logs_;
};

} // namespace erpl_rev
