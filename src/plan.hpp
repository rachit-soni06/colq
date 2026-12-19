#pragma once
// Name resolution and type checking shared by both engines, so they accept and reject exactly the same queries.
// Columns the query touches get a "slot"; only those are read from the file.
#include <optional>
#include <string>
#include <vector>

#include "colq/query.hpp"

namespace colq {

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
};

struct Plan {
    std::vector<int> columns;          // file column index for each slot
    std::vector<std::string> names;    // result column names
    std::vector<std::size_t> output;   // slots to project, when there are no aggregates
    std::vector<BoundAggregate> aggregates;
    std::optional<BoundPredicate> where;
};

Plan make_plan(const Reader& reader, const Query& query);

}  // namespace colq
