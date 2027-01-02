// Whether a read may replace what a target holds.
//
// A wrong filter, a missing right or a wrong client reads like a source that
// lost its rows, and the two cannot be told apart from here. So a read that
// would take away all rows, or most of them, is refused, unless the operator
// said that it is right (allow_empty_reload).
#pragma once

#include <string>

namespace duckdb { class Connection; }

namespace erpl_rev::reload {

// Below this size a big share is few rows: three rows of five may well go.
constexpr long long kSmallTarget = 100;

// The fewest rows a read has to give before it may replace `held` rows; 0 means
// any number will do. `filtered`: the read has a filter or a row limit of its
// own, which may not be the one of the last time, so only an empty read counts.
inline long long RowsNeeded(long long held, bool filtered) {
    if (held <= 0) return 0;
    if (filtered || held < kSmallTarget) return 1;
    return (held + 1) / 2;
}

inline bool Refused(long long held, long long rows, bool filtered) {
    return rows < RowsNeeded(held, filtered);
}

inline std::string Message(const std::string &target, long long held, long long rows,
                           const std::string &how_to_allow) {
    return "the source gave " +
           (rows <= 0 ? std::string("no rows")
                      : "only " + std::to_string(rows) + (rows == 1 ? " row" : " rows")) +
           " while target " + target + " holds " + std::to_string(held) +
           "; the target was not changed. Look at the filter, the client and the rights of "
           "the SAP user first. If the source really has so few rows, " + how_to_allow;
}

// Asked by a full load before it drops its target. Returns
// {"held":N,"min_rows":M}: the load counts its source and asks again with
// `rows`, or goes on at once when M is 0. Throws when `rows` is too few.
// `rows` < 0: not counted yet. A target that cannot be read holds nothing.
std::string Check(duckdb::Connection &con, const std::string &target, bool filtered,
                  long long rows);

}  // namespace erpl_rev::reload
