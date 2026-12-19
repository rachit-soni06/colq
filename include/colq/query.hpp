#pragma once
// A query as plain data, independent of how it is executed, so that the row-at-a-time engine and the vectorised
// engine can run the same Query and be compared. Follows SQLite's rules where the two overlap.
//
// Not supported: arithmetic, column-to-column comparisons, HAVING, DISTINCT, joins.
#include <compare>
#include <cstdint>
#include <optional>
#include <string>
#include <variant>
#include <vector>

#include "colq/storage.hpp"

namespace colq {

// An owned result or literal value. monostate is SQL NULL, which only an aggregate over no rows can produce.
using Value = std::variant<std::monostate, std::int64_t, double, std::string>;

enum class CmpOp { Eq, Ne, Lt, Le, Gt, Ge };

// Either a comparison `column <op> literal`, or AND / OR / NOT over other predicates.
struct Predicate {
    enum class Kind { Compare, And, Or, Not };
    Kind kind = Kind::Compare;
    CmpOp op = CmpOp::Eq;
    std::string column;
    Value literal;
    std::vector<Predicate> children;

    static Predicate compare(std::string column, CmpOp op, Value literal) {
        return {Kind::Compare, op, std::move(column), std::move(literal), {}};
    }
    static Predicate all_of(std::vector<Predicate> c) { return {Kind::And, CmpOp::Eq, {}, {}, std::move(c)}; }
    static Predicate any_of(std::vector<Predicate> c) { return {Kind::Or, CmpOp::Eq, {}, {}, std::move(c)}; }
    static Predicate negate(Predicate p) { return {Kind::Not, CmpOp::Eq, {}, {}, {std::move(p)}}; }
};

// None marks a plain column in the result of a grouped query (it must be one of the GROUP BY columns).
enum class AggFn { Count, Sum, Min, Max, Avg, None };

struct Aggregate {
    AggFn fn = AggFn::Count;
    std::string column;   // empty only for Count, meaning COUNT(*)
};

struct OrderKey {
    Aggregate expr;       // what to sort by; it does not have to be part of the result
    bool descending = false;
};

// A query is "grouped" if it has aggregates or GROUP BY. A grouped query returns one row per group (exactly one row
// when there is no GROUP BY); its result columns are `aggregates`, or `select` if that is empty. Otherwise the result
// is the selected columns of every matching row, and an empty `select` means all columns. `select` and `aggregates`
// cannot both be given. Without ORDER BY, rows come out in file order and groups in order of first appearance.
struct Query {
    std::vector<std::string> select;
    std::vector<Aggregate> aggregates;
    std::optional<Predicate> where;
    std::optional<std::uint64_t> limit;
    std::vector<std::string> group_by = {};
    std::vector<OrderKey> order_by = {};
    std::vector<std::string> names = {};   // result column names; empty for the defaults
    bool skip_chunks = true;               // use zone maps; turned off only to measure what they are worth
};

// The default result column name, such as "runs" or "sum(runs)".
std::string default_name(const Aggregate& a);

// Parse a SELECT statement (see src/sql.cpp for the grammar). Throws colq::Error on anything else.
Query parse_sql(const std::string& sql);

struct Result {
    std::vector<std::string> names;
    std::vector<std::vector<Value>> rows;
};

// Exact comparison of an int64 with a double (converting the int to double would be wrong above 2^53).
std::partial_ordering compare_int_double(std::int64_t a, double b);

// Execute one row at a time. This is the baseline. Throws colq::Error on unknown columns, type mismatches and
// integer overflow in SUM.
Result run_row(Reader& reader, const Query& query);

// Execute in batches with typed loops. Same results and errors as run_row.
Result run_vector(Reader& reader, const Query& query);
// The same, decoding and filtering up to `threads` chunks at a time (the default is one per core, at most 8).
Result run_vector(Reader& reader, const Query& query, unsigned threads);

}  // namespace colq
