#pragma once
// Name resolution and type checking shared by both engines, so they accept and reject exactly the same queries.
// Columns the query touches get a "slot"; only those are read from the file.
#include <optional>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

#include "colq/query.hpp"

namespace colq {

// AVG of an integer column adds exactly (as SQLite does); this cannot overflow for fewer than 2^64 rows.
__extension__ typedef __int128 Wide;

struct BoundPredicate {
    Predicate::Kind kind = Predicate::Kind::Compare;
    CmpOp op = CmpOp::Eq;
    std::size_t slot = 0;
    Value literal;
    std::vector<BoundPredicate> children;
};

struct BoundAggregate {
    AggFn fn = AggFn::Count;
    std::optional<std::size_t> slot;   // empty for COUNT(*)
    Type type = Type::Int64;           // of the input column
    std::size_t key = 0;               // for AggFn::None: which GROUP BY column
};

struct Plan {
    std::vector<int> columns;          // file column index for each slot
    std::vector<std::string> names;    // names of the visible result columns
    bool grouped = false;
    bool skip_chunks = true;
    std::vector<std::size_t> output;   // slots to project, when not grouped
    std::vector<BoundAggregate> aggregates;   // result columns, when grouped
    std::vector<std::size_t> group_slots;
    std::optional<BoundPredicate> where;
    // Sorting: (result column, descending). Columns past names.size() exist only to be sorted by.
    std::vector<std::pair<std::size_t, bool>> order;
};

Plan make_plan(const Reader& reader, const Query& query);

// A value that borrows its string, so that it can be looked at without being copied.
using Cell = std::variant<std::monostate, std::int64_t, double, std::string_view>;
Value to_value(const Cell& c);
Cell view(const Value& v);
// Sort order: NULL first, then NaN, then everything else.
bool cell_less(const Cell& a, const Cell& b);

// False only if the zone maps prove that no row of this chunk passes the filter.
bool chunk_may_match(const Plan& plan, const FileMeta& meta, std::size_t chunk);

// Collects result rows and applies ORDER BY and LIMIT. With both, a row that cannot make the result is rejected
// before it is built, and the rows kept are trimmed now and then, so memory stays proportional to the limit.
class RowSink {
public:
    RowSink(const Plan& plan, std::uint64_t limit, std::vector<std::vector<Value>>& rows)
        : plan_(plan), limit_(limit), rows_(rows),
          width_(plan.grouped ? plan.aggregates.size() : plan.output.size()) {}

    // `get(i)` returns column i of the row as a Cell.
    template <class Get>
    void offer(const Get& get) {
        if (!cutoff_.empty() && !precedes_cutoff(get)) return;
        auto& row = rows_.emplace_back();
        row.reserve(width_);
        for (std::size_t i = 0; i < width_; ++i) row.push_back(to_value(get(i)));
        if (!plan_.order.empty() && rows_.size() >= 8192 && rows_.size() / 2 >= limit_) trim();
    }

    // Sort, cut to the limit, and drop the columns that were only there for sorting.
    void finish();

private:
    template <class Get>
    bool precedes_cutoff(const Get& get) const {
        for (const auto& [column, descending] : plan_.order) {
            const Cell x = get(column), y = view(cutoff_[column]);
            if (cell_less(x, y)) return !descending;
            if (cell_less(y, x)) return descending;
        }
        return false;   // a tie: the earlier row wins
    }
    void sort();
    void trim();

    const Plan& plan_;
    std::uint64_t limit_;
    std::vector<std::vector<Value>>& rows_;
    std::size_t width_;
    std::vector<Value> cutoff_;   // the last row that survived the latest trim
};

// Append one group-by value to a hash key. Equal values give equal bytes (all NaNs are one group, as are +0 and -0).
void append_key(std::string& key, std::int64_t v);
void append_key(std::string& key, double v);
void append_key(std::string& key, std::string_view v);

}  // namespace colq
