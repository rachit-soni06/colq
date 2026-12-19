// Vectorised execution: work on batches of kBatch rows at a time. A filter does not copy rows; it narrows a
// "selection vector" of the row positions still alive. Each kernel is a tight loop over one typed array, so the type
// and operator are decided once per batch instead of once per value.
#include <algorithm>
#include <functional>
#include <future>
#include <limits>
#include <numeric>
#include <string_view>
#include <thread>
#include <unordered_map>

#include "plan.hpp"

namespace colq {
namespace {

constexpr std::size_t kBatch = 2048;

using Selection = std::vector<std::uint32_t>;   // ascending row positions within the current chunk

// Keep the positions in `in` whose value passes. Writing unconditionally and advancing by the result of the test
// avoids an unpredictable branch per row.
template <class T, class Pred>
void select_where(const std::vector<T>& data, const Selection& in, Selection& out, Pred pred) {
    out.resize(in.size());
    std::size_t n = 0;
    for (const std::uint32_t i : in) {
        out[n] = i;
        n += pred(data[i]) ? 1 : 0;
    }
    out.resize(n);
}

// Calls f with the comparison functor for `op`, so each operator gets its own compiled loop.
template <class F>
void with_op(CmpOp op, F f) {
    switch (op) {
        case CmpOp::Eq: f(std::equal_to<>{}); break;
        case CmpOp::Ne: f(std::not_equal_to<>{}); break;
        case CmpOp::Lt: f(std::less<>{}); break;
        case CmpOp::Le: f(std::less_equal<>{}); break;
        case CmpOp::Gt: f(std::greater<>{}); break;
        case CmpOp::Ge: f(std::greater_equal<>{}); break;
    }
}

// An ordering as a number that the functors above can compare with zero. NaN stays NaN, so only != is true for it.
double sign(std::partial_ordering o) {
    if (o == std::partial_ordering::unordered) return std::numeric_limits<double>::quiet_NaN();
    return o < 0 ? -1.0 : o > 0 ? 1.0 : 0.0;
}

void compare_kernel(const Column& col, CmpOp op, const Value& literal, const Selection& in, Selection& out) {
    with_op(op, [&](auto cmp) {
        if (col.type == Type::String) {
            const std::string_view lit = std::get<std::string>(literal);
            select_where(col.strings, in, out, [=](const std::string& v) { return cmp(std::string_view(v), lit); });
        } else if (col.type == Type::Int64) {
            if (const auto* j = std::get_if<std::int64_t>(&literal)) {
                const std::int64_t lit = *j;
                select_where(col.ints, in, out, [=](std::int64_t v) { return cmp(v, lit); });
            } else {
                const double lit = std::get<double>(literal);
                select_where(col.ints, in, out, [=](std::int64_t v) { return cmp(sign(compare_int_double(v, lit)), 0.0); });
            }
        } else {
            if (const auto* j = std::get_if<std::int64_t>(&literal)) {
                const std::int64_t lit = *j;
                select_where(col.doubles, in, out, [=](double v) { return cmp(0.0, sign(compare_int_double(lit, v))); });
            } else {
                const double lit = std::get<double>(literal);
                select_where(col.doubles, in, out, [=](double v) { return cmp(v, lit); });
            }
        }
    });
}

// Returns the subset of `in` that satisfies the predicate, still in ascending order.
Selection apply(const BoundPredicate& p, const std::vector<Column>& data, const Selection& in) {
    Selection out;
    switch (p.kind) {
        case Predicate::Kind::Compare:
            compare_kernel(data[p.slot], p.op, p.literal, in, out);
            break;
        case Predicate::Kind::And:
            out = apply(p.children[0], data, in);
            for (std::size_t c = 1; c < p.children.size(); ++c) out = apply(p.children[c], data, out);
            break;
        case Predicate::Kind::Or: {
            Selection rest = in;   // rows no earlier branch has accepted
            for (const auto& child : p.children) {
                const Selection hit = apply(child, data, rest);
                Selection merged, left;
                std::set_union(out.begin(), out.end(), hit.begin(), hit.end(), std::back_inserter(merged));
                std::set_difference(rest.begin(), rest.end(), hit.begin(), hit.end(), std::back_inserter(left));
                out = std::move(merged);
                rest = std::move(left);
            }
            break;
        }
        case Predicate::Kind::Not: {
            const Selection hit = apply(p.children[0], data, in);
            std::set_difference(in.begin(), in.end(), hit.begin(), hit.end(), std::back_inserter(out));
            break;
        }
    }
    return out;
}

struct AggState {
    BoundAggregate agg;
    std::int64_t count = 0, isum = 0, imin = 0, imax = 0;
    double dsum = 0, dmin = 0, dmax = 0;
    std::string smin, smax;
    Wide wide = 0;   // AVG of integers

    template <class T, class Best>
    void extreme(const std::vector<T>& data, const Selection& sel, Best& best, bool want_min) {
        std::size_t k = 0;
        if (count == 0) best = data[sel[k++]];
        if (want_min) {
            for (; k < sel.size(); ++k)
                if (data[sel[k]] < best) best = data[sel[k]];
        } else {
            for (; k < sel.size(); ++k)
                if (best < data[sel[k]]) best = data[sel[k]];
        }
    }

    void add(const std::vector<Column>& data, const Selection& sel) {
        if (sel.empty()) return;
        if (agg.fn == AggFn::Sum || agg.fn == AggFn::Avg) {
            const Column& col = data[*agg.slot];
            if (agg.fn == AggFn::Sum && col.type == Type::Int64) {
                std::int64_t total = isum;
                bool overflow = false;
                for (const auto i : sel) overflow |= __builtin_add_overflow(total, col.ints[i], &total);
                if (overflow) throw Error("integer overflow in SUM");
                isum = total;
            } else if (col.type == Type::Int64) {
                Wide total = wide;
                for (const auto i : sel) total += col.ints[i];
                wide = total;
            } else {
                double total = dsum;
                for (const auto i : sel) total += col.doubles[i];
                dsum = total;
            }
        } else if (agg.fn == AggFn::Min || agg.fn == AggFn::Max) {
            const Column& col = data[*agg.slot];
            const bool lo = agg.fn == AggFn::Min;
            switch (col.type) {
                case Type::Int64: extreme(col.ints, sel, lo ? imin : imax, lo); break;
                case Type::Double: extreme(col.doubles, sel, lo ? dmin : dmax, lo); break;
                case Type::String: extreme(col.strings, sel, lo ? smin : smax, lo); break;
            }
        }
        count += static_cast<std::int64_t>(sel.size());
    }

    Value result() const {
        if (agg.fn == AggFn::Count) return count;
        if (count == 0) return std::monostate{};
        const bool is_int = agg.type == Type::Int64;
        if (agg.fn == AggFn::Sum) return is_int ? Value(isum) : Value(dsum);
        if (agg.fn == AggFn::Avg) return (is_int ? static_cast<double>(wide) : dsum) / static_cast<double>(count);
        const bool lo = agg.fn == AggFn::Min;
        if (is_int) return lo ? imin : imax;
        if (agg.type == Type::Double) return lo ? dmin : dmax;
        return lo ? smin : smax;
    }
};

// Add one row to the state of its group.
void add_row(AggState& s, const std::vector<Column>& data, std::uint32_t i) {
    const BoundAggregate& a = s.agg;
    if (a.fn == AggFn::Sum || a.fn == AggFn::Avg) {
        const Column& col = data[*a.slot];
        if (col.type == Type::Double) s.dsum += col.doubles[i];
        else if (a.fn == AggFn::Avg) s.wide += col.ints[i];
        else if (__builtin_add_overflow(s.isum, col.ints[i], &s.isum)) throw Error("integer overflow in SUM");
    } else if (a.fn == AggFn::Min || a.fn == AggFn::Max) {
        const Column& col = data[*a.slot];
        const bool lo = a.fn == AggFn::Min;
        const auto keep = [&](const auto& v, auto& best) {
            if (s.count == 0 || (lo ? v < best : best < v)) best = v;
        };
        switch (col.type) {
            case Type::Int64: keep(col.ints[i], lo ? s.imin : s.imax); break;
            case Type::Double: keep(col.doubles[i], lo ? s.dmin : s.dmax); break;
            case Type::String: keep(col.strings[i], lo ? s.smin : s.smax); break;
        }
    }
    ++s.count;
}

Value value_at(const Column& col, std::size_t i);

// Hash aggregation a batch at a time: first find the group of every selected row, then run one loop per aggregate.
struct Groups {
    const Plan& plan;
    std::vector<AggState> initial;
    std::vector<std::vector<Value>> keys;           // per group
    std::vector<std::vector<AggState>> states;      // per aggregate, then per group
    std::unordered_map<std::int64_t, std::uint32_t> by_int;   // used when grouping by one integer column
    std::unordered_map<std::string, std::uint32_t> by_bytes;  // one string column, or anything else
    std::vector<std::uint32_t> ids;                 // group of each selected row in the current batch
    std::string key;

    Groups(const Plan& p, const std::vector<AggState>& init) : plan(p), initial(init), states(init.size()) {}

    std::uint32_t add_group(const std::vector<Column>& data, std::uint32_t row) {
        auto& k = keys.emplace_back();
        for (const std::size_t s : plan.group_slots) k.push_back(value_at(data[s], row));
        for (std::size_t a = 0; a < initial.size(); ++a) states[a].push_back(initial[a]);
        return static_cast<std::uint32_t>(keys.size() - 1);
    }

    template <class Map, class KeyOf>
    void find(const std::vector<Column>& data, const Selection& sel, Map& map, KeyOf key_of) {
        for (std::size_t k = 0; k < sel.size(); ++k) {
            const auto [it, added] = map.try_emplace(key_of(sel[k]), static_cast<std::uint32_t>(keys.size()));
            if (added) add_group(data, sel[k]);
            ids[k] = it->second;
        }
    }

    void add(const std::vector<Column>& data, const Selection& sel) {
        ids.resize(sel.size());
        const Column& first = data[plan.group_slots[0]];
        if (plan.group_slots.size() == 1 && first.type == Type::Int64) {
            find(data, sel, by_int, [&](std::uint32_t i) { return first.ints[i]; });
        } else if (plan.group_slots.size() == 1 && first.type == Type::String) {
            find(data, sel, by_bytes, [&](std::uint32_t i) -> const std::string& { return first.strings[i]; });
        } else {
            find(data, sel, by_bytes, [&](std::uint32_t i) -> const std::string& {
                key.clear();
                for (const std::size_t s : plan.group_slots) {
                    const Column& col = data[s];
                    if (col.type == Type::Int64) append_key(key, col.ints[i]);
                    else if (col.type == Type::Double) append_key(key, col.doubles[i]);
                    else append_key(key, std::string_view(col.strings[i]));
                }
                return key;
            });
        }
        for (std::size_t a = 0; a < initial.size(); ++a) {
            if (initial[a].agg.fn == AggFn::None) continue;
            for (std::size_t k = 0; k < sel.size(); ++k) add_row(states[a][ids[k]], data, sel[k]);
        }
    }
};

Value value_at(const Column& col, std::size_t i) {
    switch (col.type) {
        case Type::Int64: return col.ints[i];
        case Type::Double: return col.doubles[i];
        case Type::String: return col.strings[i];
    }
    return std::monostate{};
}

// One chunk, decoded and filtered: the part of the work that is independent between chunks.
struct Loaded {
    std::vector<Column> data;
    Selection selected;
};

Loaded load_chunk(Reader& reader, const Plan& plan, std::size_t chunk) {
    Loaded out;
    const std::size_t rows = reader.meta().columns[0].chunks[chunk].rows;
    for (const int c : plan.columns) {
        out.data.push_back(reader.read_chunk(c, chunk));
        if (out.data.back().size() != rows) throw Error("corrupt file: columns have different chunk sizes");
    }
    Selection batch;
    for (std::size_t begin = 0; begin < rows; begin += kBatch) {
        batch.resize(std::min(kBatch, rows - begin));
        std::iota(batch.begin(), batch.end(), static_cast<std::uint32_t>(begin));
        const Selection passed = plan.where ? apply(*plan.where, out.data, batch) : batch;
        out.selected.insert(out.selected.end(), passed.begin(), passed.end());
    }
    return out;
}

}  // namespace

Result run_vector(Reader& reader, const Query& query) {
    return run_vector(reader, query, std::clamp(std::thread::hardware_concurrency(), 1u, 8u));
}

Result run_vector(Reader& reader, const Query& query, unsigned threads) {
    const Plan plan = make_plan(reader, query);
    Result result;
    result.names = plan.names;

    const std::uint64_t limit = query.limit.value_or(UINT64_MAX);
    if (limit == 0) return result;

    std::vector<AggState> aggs;
    for (const auto& a : plan.aggregates) aggs.push_back({a, 0, 0, 0, 0, 0, 0, 0, {}, {}, 0});
    const bool by_key = !plan.group_slots.empty();
    Groups groups(plan, aggs);
    const std::uint64_t wanted = plan.order.empty() ? limit : UINT64_MAX;   // sorting needs every row

    const auto& columns = reader.meta().columns;
    std::vector<std::size_t> chunks;
    for (std::size_t c = 0; !columns.empty() && c < columns[0].chunks.size(); ++c)
        if (chunk_may_match(plan, reader.meta(), c)) chunks.push_back(c);

    // Threads decode and filter a window of chunks; the results are then consumed here in file order, so the answer
    // does not depend on the thread count. A plain LIMIT may stop early, so it does not read ahead.
    const bool stops_early = !plan.grouped && wanted != UINT64_MAX;
    const std::size_t window = stops_early ? 1 : std::max(1u, threads);

    Selection sel;
    const auto consume = [&](const Loaded& chunk) {
        for (std::size_t begin = 0; begin < chunk.selected.size(); begin += kBatch) {
            const auto first = chunk.selected.begin() + static_cast<std::ptrdiff_t>(begin);
            sel.assign(first, first + static_cast<std::ptrdiff_t>(std::min(kBatch, chunk.selected.size() - begin)));
            if (by_key) {
                groups.add(chunk.data, sel);
            } else if (plan.grouped) {
                for (auto& a : aggs) a.add(chunk.data, sel);
            } else {
                for (std::size_t k = 0; k < sel.size() && result.rows.size() < wanted; ++k) {
                    auto& out = result.rows.emplace_back();
                    out.reserve(plan.output.size());
                    for (const std::size_t s : plan.output) out.push_back(value_at(chunk.data[s], sel[k]));
                    trim_rows(plan, limit, result.rows);
                }
            }
        }
    };

    for (std::size_t start = 0; start < chunks.size(); start += window) {
        if (!plan.grouped && result.rows.size() >= wanted) break;   // do not read chunks past the limit
        const std::size_t end = std::min(chunks.size(), start + window);
        if (end - start == 1) {
            consume(load_chunk(reader, plan, chunks[start]));
            continue;
        }
        std::vector<std::future<Loaded>> loading;
        for (std::size_t i = start; i < end; ++i)
            loading.push_back(std::async(std::launch::async, load_chunk, std::ref(reader), std::cref(plan), chunks[i]));
        for (auto& chunk : loading) consume(chunk.get());
    }

    if (by_key) {
        for (std::size_t g = 0; g < groups.keys.size(); ++g) {
            auto& out = result.rows.emplace_back();
            for (std::size_t i = 0; i < plan.aggregates.size(); ++i)
                out.push_back(plan.aggregates[i].fn == AggFn::None ? groups.keys[g][plan.aggregates[i].key]
                                                                   : groups.states[i][g].result());
        }
    } else if (plan.grouped) {
        result.rows.emplace_back();
        for (const auto& a : aggs) result.rows.back().push_back(a.result());
    }
    finish_rows(plan, limit, result.rows);
    return result;
}

}  // namespace colq
