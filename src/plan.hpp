#pragma once
// Name resolution and type checking shared by both engines, so they accept and reject exactly the same queries.
// Columns the query touches get a "slot"; only those are read from the file.
#include <optional>
#include <string>
#include <string_view>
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

// False only if the zone maps prove that no row of this chunk passes the filter.
bool chunk_may_match(const Plan& plan, const FileMeta& meta, std::size_t chunk);

// For ORDER BY with a small LIMIT: now and then throw away rows that can no longer make the result, so that memory
// stays proportional to the limit. Call after appending a row.
void trim_rows(const Plan& plan, std::uint64_t limit, std::vector<std::vector<Value>>& rows);

// ORDER BY, then LIMIT, then drop the columns that were only there for sorting.
void finish_rows(const Plan& plan, std::uint64_t limit, std::vector<std::vector<Value>>& rows);

// Append one group-by value to a hash key. Equal values give equal bytes (all NaNs are one group, as are +0 and -0).
void append_key(std::string& key, std::int64_t v);
void append_key(std::string& key, double v);
void append_key(std::string& key, std::string_view v);

}  // namespace colq
