#include "split_planner.hpp"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <stdexcept>

namespace erpl_rev {
namespace split {

namespace {

std::string Upper(const std::string &s) {
    std::string r = s;
    for (char &c : r) c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
    return r;
}

// Combine the portion's own predicate with the caller's filter. Dropping the
// caller's WHERE would replicate rows they excluded on purpose, and a row count
// would not reveal it.
std::string WithUserFilter(const std::string &predicate, const std::string &user_where) {
    if (user_where.empty()) return predicate;
    if (predicate.empty()) return user_where;
    return "(" + user_where + ") AND " + predicate;
}

// Cutting on a column the caller has also constrained produces portions that
// overlap or collapse to nothing, and it surfaces as missing rows long after the
// run. Refuse it rather than produce a plausible-looking plan.
void RefuseFilterOnPartitionColumn(const SplitRequest &r) {
    if (r.user_where.empty() || r.part_col.empty()) return;
    const auto where = Upper(r.user_where);
    const auto col = Upper(r.part_col);
    if (where.find(col) != std::string::npos)
        throw std::runtime_error(
            "split: the filter already constrains " + r.part_col +
            ", which is also the partition column -- the portions would overlap or "
            "be empty. Split on another column, or fold the filter into the ranges.");
}

int DaysInMonth(int y, int m) {
    static const int d[] = {31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
    if (m == 2 && ((y % 4 == 0 && y % 100 != 0) || y % 400 == 0)) return 29;
    return d[m - 1];
}

std::string Dats(int y, int m, int d) {
    char buf[16];
    std::snprintf(buf, sizeof(buf), "%04d%02d%02d", y, m, d);
    return buf;
}

// Half-open [from, to): a closed range on both ends double-counts every boundary
// day. Against an idempotent merge that is invisible until the target's counts
// are compared with the source's.
std::string HalfOpen(const std::string &col, const std::string &from, const std::string &to) {
    return col + " >= '" + from + "' AND " + col + " < '" + to + "'";
}

// A value of the partition column as a literal. The values are source data and
// land in a dynamic Open SQL condition, so nothing but a number goes unquoted.
std::string Literal(const SplitRequest &r, const std::string &v) {
    if (!r.part_numeric) {
        std::string q = "'";
        for (char c : v) { if (c == '\'') q += "''"; else q += c; }
        return q + "'";
    }
    const auto digits = v.substr(!v.empty() && v[0] == '-');
    if (digits.empty() || digits.find_first_not_of("0123456789") != std::string::npos)
        throw std::runtime_error("split: '" + v + "' is not a whole number, but " + r.part_col +
                                 " is a number column");
    return v;
}

std::string Between(const SplitRequest &r, const std::string &from, const std::string &to) {
    return WithUserFilter(r.part_col + " >= " + Literal(r, from) + " AND " + r.part_col + " <= " +
                              Literal(r, to), r.user_where);
}

std::vector<Portion> FromRanges(const SplitRequest &r, const std::vector<Range> &ranges,
                                bool half_open) {
    std::vector<Portion> out;
    int n = 0;
    for (const auto &g : ranges) {
        Portion p;
        p.portion_no = ++n;
        p.predicate = half_open
                          ? WithUserFilter(HalfOpen(r.part_col, g.from, g.to), r.user_where)
                          : Between(r, g.from, g.to);
        out.push_back(p);
    }
    return out;
}

// Buckets are the smallest thing the source can filter on, so a portion is a run
// of whole buckets. A single bucket bigger than the limit becomes its own
// oversized portion -- the honest answer, rather than dropping it.
std::vector<Portion> ByBuckets(const SplitRequest &r, long long limit) {
    std::vector<Portion> out;
    if (r.histogram.empty() || limit <= 0) return out;

    size_t i = 0;
    int n = 0;
    while (i < r.histogram.size()) {
        const size_t start = i;
        long long rows = 0;
        do {
            rows += r.histogram[i].rows;
            ++i;
        } while (i < r.histogram.size() && rows + r.histogram[i].rows <= limit);

        Portion p;
        p.portion_no = ++n;
        p.est_rows = rows;
        p.predicate = Between(r, r.histogram[start].value, r.histogram[i - 1].value);
        out.push_back(p);
    }
    return out;
}

}  // namespace

// A date as SAP writes it, 20270131, as a number of days, and back. SAP's empty
// date 00000000 counts as the first day of the year 1. (Howard Hinnant's
// days_from_civil and civil_from_days; the calendar of <chrono> needs C++20.)
long long DayNumber(const std::string &v) {
    const long long all = v == "00000000" ? 10101 : std::stoll(v);
    long long y = all / 10000;
    const long long m = all / 100 % 100, d = all % 100;
    if (v.size() != 8 || m < 1 || m > 12 || d < 1 || d > 31)
        throw std::runtime_error("split: '" + v + "' is not a date");
    y -= m <= 2;
    const long long era = y / 400, yoe = y - era * 400;
    const long long doy = (153 * (m > 2 ? m - 3 : m + 9) + 2) / 5 + d - 1;
    return era * 146097 + yoe * 365 + yoe / 4 - yoe / 100 + doy;
}

std::string DateOf(long long days) {
    const long long era = days / 146097, doe = days - era * 146097;
    const long long yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
    const long long doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
    const long long mp = (5 * doy + 2) / 153, m = mp < 10 ? mp + 3 : mp - 9;
    const std::string t = std::to_string((yoe + era * 400 + (m <= 2)) * 10000 + m * 100 +
                                         doy - (153 * mp + 2) / 5 + 1);
    return std::string(8 - t.size(), '0') + t;
}

// Equal-width ranges over [range_min, range_max], as many as the row count and
// the per-portion limit imply. Boundaries are computed HERE, from facts ABAP
// supplied -- ABAP provides data, never a cut, which is what keeps one code path
// cutting every strategy.
//
// The arithmetic is on the numeric value, but the predicate keeps the source's
// text width: a NUMC document number compared as text sorts wrongly the moment
// a leading zero is dropped.
std::vector<Portion> ByEvenRanges(const SplitRequest &r, long long limit) {
    std::vector<Portion> out;
    if (limit <= 0 || r.total_rows <= 0 || r.range_min.empty() || r.range_max.empty())
        return out;
    auto digits = [&](const std::string &v) {
        const auto d = v.substr(r.part_numeric && v[0] == '-');
        return !d.empty() && d.find_first_not_of("0123456789") == std::string::npos;
    };
    if (!digits(r.range_min) || !digits(r.range_max)) {
        // A non-numeric column cannot be cut arithmetically. One portion over
        // the whole range is honest; pretending otherwise would produce
        // boundaries that do not partition the data.
        Portion p;
        p.portion_no = 1;
        p.est_rows = r.total_rows;
        p.predicate = Between(r, r.range_min, r.range_max);
        out.push_back(p);
        return out;
    }
    const long long lo = r.part_date ? DayNumber(r.range_min) : std::stoll(r.range_min);
    const long long hi = r.part_date ? DayNumber(r.range_max) : std::stoll(r.range_max);
    if (hi < lo) return out;
    const size_t width = r.part_numeric ? 0 : r.range_min.size();
    // Unsigned, because the range of an INT8 column may be all of it.
    using U = unsigned long long;
    const U last = static_cast<U>(hi) - static_cast<U>(lo);   // one less than the values in it
    U n = static_cast<U>((r.total_rows - 1) / limit) + 1;
    if (n - 1 > last) n = last + 1;
    const U step = last / n + 1;

    auto pad = [&](long long v) {
        // The ends as they came: an empty date stays one.
        if (r.part_date) return v == lo ? r.range_min : v == hi ? r.range_max : DateOf(v);
        std::string t = std::to_string(v);
        return t.size() >= width ? t : std::string(width - t.size(), '0') + t;
    };
    int no = 0;
    for (U at = 0;; at += step) {
        const bool end = last - at < step;
        const U to = end ? last : at + step - 1;
        Portion p;
        p.portion_no = ++no;
        p.est_rows = r.total_rows / static_cast<long long>(n);
        p.predicate = Between(r, pad(static_cast<long long>(static_cast<U>(lo) + at)),
                              pad(static_cast<long long>(static_cast<U>(lo) + to)));
        out.push_back(p);
        if (end) break;
    }
    return out;
}

std::vector<Portion> PlanSplit(const SplitRequest &r) {
    RefuseFilterOnPartitionColumn(r);

    switch (r.strategy) {
        case Strategy::List:
            return FromRanges(r, r.explicit_ranges, /*half_open=*/false);

        case Strategy::Fiscal:
            // ABAP resolved the fiscal-year variant into date ranges; from here
            // they are cut exactly like any other explicit range list.
            return FromRanges(r, r.periods, /*half_open=*/false);

        case Strategy::Records:
            if (!r.histogram.empty()) return ByBuckets(r, r.limit_rows);
            return ByEvenRanges(r, r.limit_rows);

        case Strategy::Size: {
            // Rows per portion derived from a measured bytes-per-row, taken from
            // a probe package rather than assumed.
            if (r.bytes_per_row <= 0 || r.limit_mb <= 0) return {};
            const long long rows = (r.limit_mb * 1024 * 1024) / r.bytes_per_row;
            if (!r.histogram.empty()) return ByBuckets(r, rows);
            return ByEvenRanges(r, rows);
        }

        case Strategy::Time: {
            std::vector<Range> ranges;
            if (r.time_from.size() < 8 || r.time_to.size() < 8) return {};
            int y = std::stoi(r.time_from.substr(0, 4));
            int m = std::stoi(r.time_from.substr(4, 2));
            int d = std::stoi(r.time_from.substr(6, 2));
            const std::string end = r.time_to;
            const std::string unit = r.time_unit.empty() ? "month" : r.time_unit;

            while (Dats(y, m, d) < end) {
                const std::string from = Dats(y, m, d);
                if (unit == "day") {
                    if (++d > DaysInMonth(y, m)) { d = 1; if (++m > 12) { m = 1; ++y; } }
                } else if (unit == "year") {
                    ++y; m = 1; d = 1;
                } else {
                    if (++m > 12) { m = 1; ++y; }
                    d = 1;
                }
                const std::string to = std::min(Dats(y, m, d), end);
                ranges.push_back({from, to});
            }

            std::vector<Portion> out;
            int n = 0;
            for (const auto &g : ranges) {
                Portion p;
                p.portion_no = ++n;
                p.predicate = WithUserFilter(HalfOpen(r.part_col, g.from, g.to), r.user_where);
                out.push_back(p);
            }
            return out;
        }

        case Strategy::Key:
        default:
            return FromRanges(r, r.explicit_ranges, /*half_open=*/false);
    }
}

}  // namespace split
}  // namespace erpl_rev
