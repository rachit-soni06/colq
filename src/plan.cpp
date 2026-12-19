#include <algorithm>
#include <cmath>
#include <limits>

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
        case AggFn::None: break;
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

std::string default_name(const Aggregate& a) {
    if (a.fn == AggFn::None) return a.column;
    return std::string(fn_name(a.fn)) + "(" + (a.column.empty() ? "*" : a.column) + ")";
}

Plan make_plan(const Reader& reader, const Query& query) {
    if (!query.select.empty() && !query.aggregates.empty())
        throw Error("give either plain columns or aggregates, not both");

    Plan plan;
    plan.grouped = !query.aggregates.empty() || !query.group_by.empty();
    Binder binder{reader, plan.columns};
    if (query.where) plan.where = binder.bind(*query.where);
    for (const auto& name : query.group_by) plan.group_slots.push_back(binder.slot(name));

    // The result columns, followed by any extra ones that ORDER BY needs.
    std::vector<Aggregate> items = query.aggregates;
    if (items.empty())
        for (const auto& name : query.select) items.push_back({AggFn::None, name});
    if (items.empty() && !plan.grouped)
        for (const auto& c : reader.meta().columns) items.push_back({AggFn::None, c.name});
    if (items.empty() && plan.grouped) throw Error("a grouped query needs a list of result columns");

    const std::size_t visible = items.size();
    for (const auto& key : query.order_by) {
        std::size_t i = 0;
        while (i < items.size() && !(items[i].fn == key.expr.fn && items[i].column == key.expr.column)) ++i;
        if (i == items.size()) items.push_back(key.expr);
        plan.order.emplace_back(i, key.descending);
    }

    for (const auto& a : items) {
        if (!plan.grouped) {
            if (a.fn != AggFn::None) throw Error("cannot ORDER BY an aggregate in a query without aggregates or GROUP BY");
            plan.output.push_back(binder.slot(a.column));
            continue;
        }
        BoundAggregate b{a.fn, {}, Type::Int64, 0};
        if (a.fn == AggFn::None) {
            const auto it = std::find(query.group_by.begin(), query.group_by.end(), a.column);
            if (it == query.group_by.end()) throw Error("column must appear in GROUP BY or inside an aggregate: " + a.column);
            b.key = static_cast<std::size_t>(it - query.group_by.begin());
        } else if (!a.column.empty()) {
            b.slot = binder.slot(a.column);
            b.type = binder.type(*b.slot);
            if (b.type == Type::String && (a.fn == AggFn::Sum || a.fn == AggFn::Avg))
                throw Error(std::string(fn_name(a.fn)) + " needs a numeric column: " + a.column);
        } else if (a.fn != AggFn::Count) {
            throw Error(std::string(fn_name(a.fn)) + " needs a column");
        }
        plan.aggregates.push_back(b);
    }

    if (!query.names.empty()) {
        if (query.names.size() != visible) throw Error("wrong number of column names");
        plan.names = query.names;
    } else {
        for (std::size_t i = 0; i < visible; ++i) plan.names.push_back(default_name(items[i]));
    }
    return plan;
}

namespace {

// NULL sorts first, then NaN, then everything else. A column holds one type, so numbers never meet strings.
bool value_less(const Value& a, const Value& b) {
    const auto rank = [](const Value& v) {
        if (std::holds_alternative<std::monostate>(v)) return 0;
        const auto* d = std::get_if<double>(&v);
        return d && std::isnan(*d) ? 1 : 2;
    };
    const int x = rank(a), y = rank(b);
    if (x != y) return x < y;
    return x == 2 && a < b;
}

void append_raw(std::string& key, const void* p, std::size_t n) { key.append(static_cast<const char*>(p), n); }

}  // namespace

void finish_rows(const Plan& plan, std::uint64_t limit, std::vector<std::vector<Value>>& rows) {
    if (!plan.order.empty()) {
        std::stable_sort(rows.begin(), rows.end(), [&](const auto& a, const auto& b) {
            for (const auto& [column, descending] : plan.order) {
                const Value &x = a[column], &y = b[column];
                if (value_less(x, y)) return !descending;
                if (value_less(y, x)) return descending;
            }
            return false;
        });
    }
    if (rows.size() > limit) rows.resize(static_cast<std::size_t>(limit));
    for (auto& row : rows) row.resize(plan.names.size());
}

void append_key(std::string& key, std::int64_t v) { append_raw(key, &v, sizeof v); }

void append_key(std::string& key, double v) {
    if (v == 0) v = 0;                                              // -0.0 becomes +0.0
    if (std::isnan(v)) v = std::numeric_limits<double>::quiet_NaN();
    append_raw(key, &v, sizeof v);
}

void append_key(std::string& key, std::string_view v) {
    const std::uint64_t n = v.size();                               // length first, so keys cannot run together
    append_raw(key, &n, sizeof n);
    key.append(v);
}

}  // namespace colq
