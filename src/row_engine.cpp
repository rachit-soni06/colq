// Row-at-a-time ("Volcano") execution: each operator pulls one row from its child through a virtual call, and every
// value in the row is a tagged variant. Simple and general; the per-row overhead is what vectorisation removes.
#include <cmath>
#include <memory>
#include <string_view>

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
    Scan(Reader& reader, std::vector<int> columns) : reader_(reader), columns_(std::move(columns)) {}

    bool next(Row& row) override {
        while (pos_ == rows_) {
            const auto& all = reader_.meta().columns;
            if (all.empty() || chunk_ == all[0].chunks.size()) return false;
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

    void add(const Row& row) {
        ++count;
        if (fn == AggFn::Count) return;
        const Cell& c = row[*slot];
        if (fn == AggFn::Sum && type == Type::Int64) {
            if (__builtin_add_overflow(isum, std::get<std::int64_t>(c), &isum)) throw Error("integer overflow in SUM");
        } else if (fn == AggFn::Sum || fn == AggFn::Avg) {
            dsum += type == Type::Int64 ? static_cast<double>(std::get<std::int64_t>(c)) : std::get<double>(c);
        } else if (count == 1 || (fn == AggFn::Min ? compare(c, best) < 0 : compare(c, best) > 0)) {
            best = to_value(c);
        }
    }

    Value result() const {
        if (fn == AggFn::Count) return count;
        if (count == 0) return std::monostate{};
        if (fn == AggFn::Sum) return type == Type::Int64 ? Value(isum) : Value(dsum);
        if (fn == AggFn::Avg) return dsum / static_cast<double>(count);
        return best;
    }
};

}  // namespace

Result run_row(Reader& reader, const Query& query) {
    const Plan bound = make_plan(reader, query);
    Result result;
    result.names = bound.names;

    std::vector<AggState> aggs;
    for (const auto& a : bound.aggregates) aggs.push_back({a.fn, a.slot, a.type, 0, 0, 0, {}});

    std::unique_ptr<Operator> plan = std::make_unique<Scan>(reader, bound.columns);
    if (bound.where) plan = std::make_unique<Filter>(std::move(plan), build(*bound.where));

    const std::uint64_t limit = query.limit.value_or(UINT64_MAX);
    Row row;
    if (!aggs.empty()) {
        if (limit == 0) return result;
        while (plan->next(row))
            for (auto& a : aggs) a.add(row);
        result.rows.emplace_back();
        for (const auto& a : aggs) result.rows.back().push_back(a.result());
    } else {
        plan = std::make_unique<Project>(std::move(plan), bound.output);
        while (result.rows.size() < limit && plan->next(row)) {
            auto& out = result.rows.emplace_back();
            out.reserve(row.size());
            for (const auto& c : row) out.push_back(to_value(c));
        }
    }
    return result;
}

}  // namespace colq
