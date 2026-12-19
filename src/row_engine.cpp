// Row-at-a-time ("Volcano") execution: each operator pulls one row from its child through a virtual call, and every
// value in the row is a tagged variant. Simple and general; the per-row overhead is what vectorisation removes.
#include <cmath>
#include <memory>
#include <string_view>
#include <type_traits>
#include <unordered_map>

#include "plan.hpp"

namespace colq {

std::partial_ordering compare_int_double(std::int64_t a, double b) {
    if (std::isnan(b)) return std::partial_ordering::unordered;
    constexpr double two63 = 9223372036854775808.0;
    if (b >= two63) return std::partial_ordering::less;
    if (b < -two63) return std::partial_ordering::greater;
    const double f = std::floor(b);
    const auto fi = static_cast<std::int64_t>(f);
    if (a != fi) return a <=> fi;
    return f < b ? std::partial_ordering::less : std::partial_ordering::equivalent;
}

namespace {

// A value inside a row. Strings point into the scan's current chunk, so they are only valid until the next row.
using Cell = std::variant<std::monostate, std::int64_t, double, std::string_view>;
using Row = std::vector<Cell>;

Value to_value(const Cell& c) {
    if (auto* i = std::get_if<std::int64_t>(&c)) return *i;
    if (auto* d = std::get_if<double>(&c)) return *d;
    if (auto* s = std::get_if<std::string_view>(&c)) return std::string(*s);
    return std::monostate{};
}

// Both sides are already known to be comparable (both numbers or both strings).
std::partial_ordering compare(const Cell& a, const Value& b) {
    if (auto* s = std::get_if<std::string_view>(&a)) return *s <=> std::string_view(std::get<std::string>(b));
    if (auto* i = std::get_if<std::int64_t>(&a)) {
        if (auto* j = std::get_if<std::int64_t>(&b)) return *i <=> *j;
        return compare_int_double(*i, std::get<double>(b));
    }
    const double d = std::get<double>(a);
    if (auto* j = std::get_if<std::int64_t>(&b)) return 0 <=> compare_int_double(*j, d);
    return d <=> std::get<double>(b);
}

// --- predicates, bound to row slots -------------------------------------------------------------------------------

struct Test {
    virtual ~Test() = default;
    virtual bool matches(const Row& row) const = 0;
};

struct CompareTest : Test {
    std::size_t slot;
    CmpOp op;
    Value literal;
    CompareTest(std::size_t s, CmpOp o, Value l) : slot(s), op(o), literal(std::move(l)) {}
    bool matches(const Row& row) const override {
        const auto c = compare(row[slot], literal);
        switch (op) {
            case CmpOp::Eq: return c == 0;
            case CmpOp::Ne: return c != 0;
            case CmpOp::Lt: return c < 0;
            case CmpOp::Le: return c <= 0;
            case CmpOp::Gt: return c > 0;
            case CmpOp::Ge: return c >= 0;
        }
        return false;
    }
};

struct AndOrTest : Test {
    bool is_and;
    std::vector<std::unique_ptr<Test>> children;
    explicit AndOrTest(bool a) : is_and(a) {}
    bool matches(const Row& row) const override {
        for (const auto& c : children)
            if (c->matches(row) != is_and) return !is_and;
        return is_and;
    }
};

struct NotTest : Test {
    std::unique_ptr<Test> child;
    explicit NotTest(std::unique_ptr<Test> c) : child(std::move(c)) {}
    bool matches(const Row& row) const override { return !child->matches(row); }
};

// Turn the bound predicate into a tree of virtual Test objects.
std::unique_ptr<Test> build(const BoundPredicate& p) {
    switch (p.kind) {
        case Predicate::Kind::Compare: return std::make_unique<CompareTest>(p.slot, p.op, p.literal);
        case Predicate::Kind::And:
        case Predicate::Kind::Or: {
            auto t = std::make_unique<AndOrTest>(p.kind == Predicate::Kind::And);
            for (const auto& c : p.children) t->children.push_back(build(c));
            return t;
        }
        case Predicate::Kind::Not: return std::make_unique<NotTest>(build(p.children[0]));
    }
    throw Error("unknown predicate");
}

// --- operators ------------------------------------------------------------------------------------------------------

struct Operator {
    virtual ~Operator() = default;
    virtual bool next(Row& row) = 0;   // false when there are no more rows
};

// Reads only the columns in `columns`, one chunk of each at a time.
class Scan : public Operator {
public:
    Scan(Reader& reader, const Plan& plan) : reader_(reader), plan_(plan), columns_(plan.columns) {}

    bool next(Row& row) override {
        while (pos_ == rows_) {
            const auto& all = reader_.meta().columns;
            if (all.empty() || chunk_ == all[0].chunks.size()) return false;
            if (!chunk_may_match(plan_, reader_.meta(), chunk_)) {
                ++chunk_;
                continue;
            }
            rows_ = all[0].chunks[chunk_].rows;
            data_.clear();
            for (int c : columns_) {
                data_.push_back(reader_.read_chunk(c, chunk_));
                if (data_.back().size() != rows_) throw Error("corrupt file: columns have different chunk sizes");
            }
            ++chunk_;
            pos_ = 0;
        }
        row.resize(data_.size());
        for (std::size_t s = 0; s < data_.size(); ++s) {
            const Column& col = data_[s];
            switch (col.type) {
                case Type::Int64: row[s] = col.ints[pos_]; break;
                case Type::Double: row[s] = col.doubles[pos_]; break;
                case Type::String: row[s] = std::string_view(col.strings[pos_]); break;
            }
        }
        ++pos_;
        return true;
    }

private:
    Reader& reader_;
    const Plan& plan_;
    std::vector<int> columns_;
    std::vector<Column> data_;
    std::size_t chunk_ = 0, pos_ = 0, rows_ = 0;
};

class Filter : public Operator {
public:
    Filter(std::unique_ptr<Operator> child, std::unique_ptr<Test> test)
        : child_(std::move(child)), test_(std::move(test)) {}

    bool next(Row& row) override {
        while (child_->next(row))
            if (test_->matches(row)) return true;
        return false;
    }

private:
    std::unique_ptr<Operator> child_;
    std::unique_ptr<Test> test_;
};

class Project : public Operator {
public:
    Project(std::unique_ptr<Operator> child, std::vector<std::size_t> slots)
        : child_(std::move(child)), slots_(std::move(slots)) {}

    bool next(Row& row) override {
        if (!child_->next(in_)) return false;
        row.resize(slots_.size());
        for (std::size_t i = 0; i < slots_.size(); ++i) row[i] = in_[slots_[i]];
        return true;
    }

private:
    std::unique_ptr<Operator> child_;
    std::vector<std::size_t> slots_;
    Row in_;
};

// --- aggregates -----------------------------------------------------------------------------------------------------

struct AggState {
    AggFn fn;
    std::optional<std::size_t> slot;   // empty for COUNT(*)
    Type type = Type::Int64;
    std::int64_t count = 0, isum = 0;
    double dsum = 0;
    Value best;                        // MIN / MAX so far
    Wide wide = 0;                     // AVG of integers

    void add(const Row& row) {
        ++count;
        if (fn == AggFn::Count) return;
        const Cell& c = row[*slot];
        if (fn == AggFn::Sum && type == Type::Int64) {
            if (__builtin_add_overflow(isum, std::get<std::int64_t>(c), &isum)) throw Error("integer overflow in SUM");
        } else if (fn == AggFn::Avg && type == Type::Int64) {
            wide += std::get<std::int64_t>(c);
        } else if (fn == AggFn::Sum || fn == AggFn::Avg) {
            dsum += std::get<double>(c);
        } else if (count == 1 || (fn == AggFn::Min ? compare(c, best) < 0 : compare(c, best) > 0)) {
            best = to_value(c);
        }
    }

    Value result() const {
        if (fn == AggFn::Count) return count;
        if (count == 0) return std::monostate{};
        if (fn == AggFn::Sum) return type == Type::Int64 ? Value(isum) : Value(dsum);
        if (fn == AggFn::Avg) return (type == Type::Int64 ? static_cast<double>(wide) : dsum) / static_cast<double>(count);
        return best;
    }
};

// Hash aggregation: one set of aggregate states per distinct group key, in order of first appearance.
struct Group {
    std::vector<Value> keys;
    std::vector<AggState> states;
};

std::vector<Group> aggregate(Operator& input, const Plan& plan) {
    std::vector<AggState> initial;
    for (const auto& a : plan.aggregates) initial.push_back({a.fn, a.slot, a.type, 0, 0, 0, {}, 0});

    std::vector<Group> groups;
    if (plan.group_slots.empty()) groups.push_back({{}, initial});   // one row of results even for no input
    std::unordered_map<std::string, std::size_t> index;
    std::string key;
    Row row;
    while (input.next(row)) {
        std::size_t g = 0;
        if (!plan.group_slots.empty()) {
            key.clear();
            for (const std::size_t s : plan.group_slots)
                std::visit([&](const auto& v) {
                    if constexpr (!std::is_same_v<std::decay_t<decltype(v)>, std::monostate>) append_key(key, v);
                }, row[s]);
            const auto [it, added] = index.try_emplace(key, groups.size());
            if (added) {
                Group group{{}, initial};
                for (const std::size_t s : plan.group_slots) group.keys.push_back(to_value(row[s]));
                groups.push_back(std::move(group));
            }
            g = it->second;
        }
        for (auto& a : groups[g].states)
            if (a.fn != AggFn::None) a.add(row);
    }
    return groups;
}

}  // namespace

Result run_row(Reader& reader, const Query& query) {
    const Plan bound = make_plan(reader, query);
    Result result;
    result.names = bound.names;
    const std::uint64_t limit = query.limit.value_or(UINT64_MAX);
    if (limit == 0) return result;

    std::unique_ptr<Operator> plan = std::make_unique<Scan>(reader, bound);
    if (bound.where) plan = std::make_unique<Filter>(std::move(plan), build(*bound.where));

    if (bound.grouped) {
        for (const auto& group : aggregate(*plan, bound)) {
            auto& out = result.rows.emplace_back();
            for (std::size_t i = 0; i < bound.aggregates.size(); ++i)
                out.push_back(bound.aggregates[i].fn == AggFn::None ? group.keys[bound.aggregates[i].key]
                                                                    : group.states[i].result());
        }
    } else {
        plan = std::make_unique<Project>(std::move(plan), bound.output);
        const std::uint64_t wanted = bound.order.empty() ? limit : UINT64_MAX;   // sorting needs every row
        Row row;
        while (result.rows.size() < wanted && plan->next(row)) {
            auto& out = result.rows.emplace_back();
            out.reserve(row.size());
            for (const auto& c : row) out.push_back(to_value(c));
            trim_rows(bound, limit, result.rows);
        }
    }
    finish_rows(bound, limit, result.rows);
    return result;
}

}  // namespace colq
