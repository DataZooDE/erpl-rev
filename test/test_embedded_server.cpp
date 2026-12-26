// The embedded server refuses what the program refuses, before it registers or
// writes. The gateway is a closed port.
#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>

#include <filesystem>

#include "db_client.hpp"
#include "embedded_server.hpp"
#include "temp_path.hpp"

using Catch::Matchers::ContainsSubstring;

namespace {

erpl_rev::EmbeddedConfig Config(const std::string &destination, const std::string &db) {
    erpl_rev::EmbeddedConfig cfg;
    cfg.destination = destination;
    cfg.gwhost = "127.0.0.1";
    cfg.gwserv = "1";
    cfg.db_path = db;
    return cfg;
}

} // namespace

TEST_CASE("embedded: the database of another server is left as it was", "[embedded]") {
    const auto file = erpl_rev_test::TmpDbPath("embedded");
    {
        erpl_rev::DuckDbBridge db(file);
        db.Execute("CREATE TABLE orders AS SELECT 1 AS id");
        erpl_rev::dbc::WriteServerView(db, "ERPL_REV", "ERPL_REV");
    }
    auto cfg = Config("ERPL_REV_QA", file);
    cfg.program_id = "ERPL_REV_QA";
    cfg.init_sql = "DELETE FROM orders";
    erpl_rev::EmbeddedServer server;
    std::string err;
    CHECK_FALSE(server.Start(cfg, err));
    CHECK_THAT(err, ContainsSubstring("belongs to the server ERPL_REV"));
    server.Stop();
    erpl_rev::DuckDbBridge db(file);
    CHECK_THAT(db.Query("SELECT count(*) AS n FROM orders").rows.at(0), ContainsSubstring(":1"));
}

TEST_CASE("embedded: the program ID ERPL_REV is not for another server", "[embedded]") {
    const auto file = erpl_rev_test::TmpDbPath("embedded_pid");
    erpl_rev::EmbeddedServer server;
    std::string err;
    CHECK_FALSE(server.Start(Config("ERPL_REV_QA", file), err));   // program_id ERPL_REV
    CHECK_THAT(err, ContainsSubstring("ERPL_REV_PROGRAM_ID"));
    CHECK_FALSE(std::filesystem::exists(file));
}
