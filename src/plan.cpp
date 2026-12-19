#include <algorithm>

#include "plan.hpp"

namespace colq {
namespace {

const char* fn_name(AggFn f) {
    switch (f) {
        case AggFn::Count: return "count";
        case AggFn::Sum: return "sum";
        case AggFn::Min: return "min";
        case AggFn::Max: return "max";
        case AggFn::Avg: return "avg";
    }
    return "?";
}

struct Binder {
    const Reader& reader;
    std::vector<int>& columns;

    std::size_t slot(const std::string& name) {
        const int c = reader.find(name);
        if (c < 0) throw Error("no such column: " + name);
        const auto it = std::find(columns.begin(), columns.end(), c);
        if (it != columns.end()) return static_cast<std::size_t>(it - columns.begin());
        columns.push_back(c);
        return columns.size() - 1;
    }

    Type type(std::size_t s) const { return reader.meta().columns[static_cast<std::size_t>(columns[s])].type; }

    BoundPredicate bind(const Predicate& p) {
        BoundPredicate out;
        out.kind = p.kind;
        switch (p.kind) {
            case Predicate::Kind::Compare:
                out.op = p.op;
                out.slot = slot(p.column);
                if (std::holds_alternative<std::monostate>(p.literal)) throw Error("cannot compare with NULL");
                if ((type(out.slot) == Type::String) != std::holds_alternative<std::string>(p.literal))
                    throw Error("type mismatch comparing column '" + p.column + "'");
                out.literal = p.literal;
                return out;
            case Predicate::Kind::And:
            case Predicate::Kind::Or:
                if (p.children.empty()) throw Error("AND/OR needs at least one condition");
                break;
            case Predicate::Kind::Not:
                if (p.children.size() != 1) throw Error("NOT needs exactly one condition");
                break;
        }
        for (const auto& c : p.children) out.children.push_back(bind(c));
        return out;
    }
};

}  // namespace

Plan make_plan(const Reader& reader, const Query& query) {
    if (!query.select.empty() && !query.aggregates.empty())
        throw Error("cannot mix plain columns and aggregates without GROUP BY");

    Plan plan;
    Binder binder{reader, plan.columns};
    if (query.where) plan.where = binder.bind(*query.where);

    if (!query.aggregates.empty()) {
        for (const auto& a : query.aggregates) {
            BoundAggregate b{a.fn, {}, Type::Int64};
            if (!a.column.empty()) {
                b.slot = binder.slot(a.column);
                b.type = binder.type(*b.slot);
                if (b.type == Type::String && (a.fn == AggFn::Sum || a.fn == AggFn::Avg))
                    throw Error(std::string(fn_name(a.fn)) + " needs a numeric column: " + a.column);
            } else if (a.fn != AggFn::Count) {
                throw Error(std::string(fn_name(a.fn)) + " needs a column");
            }
            plan.names.push_back(std::string(fn_name(a.fn)) + "(" + (a.column.empty() ? "*" : a.column) + ")");
            plan.aggregates.push_back(b);
        }
    } else {
        plan.names = query.select;
        if (plan.names.empty())
            for (const auto& c : reader.meta().columns) plan.names.push_back(c.name);
        for (const auto& name : plan.names) plan.output.push_back(binder.slot(name));
    }
    return plan;
}

}  // namespace colq
