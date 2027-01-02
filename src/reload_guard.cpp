#include "reload_guard.hpp"

#include <stdexcept>

#include "duckdb.hpp"

namespace erpl_rev::reload {

std::string Check(duckdb::Connection &con, const std::string &target, bool filtered,
                  long long rows) {
    // The registration of a delta target speaks for every load of it.
    std::string name = target;
    for (std::string::size_type at = 0; (at = name.find('\'', at)) != std::string::npos; at += 2)
        name.insert(at, "'");
    const auto reg = con.Query(
        "SELECT 1 FROM _erpl_rev_delta_state WHERE lower(target)=lower('" + name +
        "') AND allow_empty_reload");
    const bool allowed = !reg->HasError() && reg->RowCount() > 0;

    const auto n = con.Query("SELECT count(*) FROM " + target);
    const long long held =
        n->HasError() ? 0 : n->Collection().GetRows().GetValue(0, 0).GetValue<int64_t>();
    const long long need = allowed ? 0 : RowsNeeded(held, filtered);
    if (rows >= 0 && rows < need)
        throw std::runtime_error(Message(target, held, rows,
                                         "run the load again with --allow-empty-reload "
                                         "(in the report: Target may shrink)."));
    return "{\"held\":" + std::to_string(held) + ",\"min_rows\":" + std::to_string(need) + "}";
}

}  // namespace erpl_rev::reload
