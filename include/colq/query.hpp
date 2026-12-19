#pragma once
// A query as plain data, independent of how it is executed, so that the row-at-a-time engine and the vectorised
// engine can run the same Query and be compared. Follows SQLite's rules where the two overlap.
//
// Not supported yet: GROUP BY, ORDER BY, arithmetic, column-to-column comparisons.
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

enum class AggFn { Count, Sum, Min, Max, Avg };

struct Aggregate {
    AggFn fn = AggFn::Count;
    std::string column;   // empty only for Count, meaning COUNT(*)
};

// With aggregates the result is a single row. Otherwise it is the selected columns of every matching row, in file
// order; an empty `select` means all columns. `select` and `aggregates` cannot both be given.
struct Query {
    std::vector<std::string> select;
    std::vector<Aggregate> aggregates;
    std::optional<Predicate> where;
    std::optional<std::uint64_t> limit;
};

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

}  // namespace colq
