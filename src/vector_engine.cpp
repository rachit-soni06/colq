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

Cell cell_at(const Column& col, std::size_t i) {
    switch (col.type) {
        case Type::Int64: return col.ints[i];
        case Type::Double: return col.doubles[i];
        case Type::String: return std::string_view(col.strings[i]);
    }
    return std::monostate{};
}

// An open-addressing hash table from a key to a group number. The keys themselves stay with the caller, one per group,
// so the table holds only numbers: no node and no second copy of the key for each group.
class GroupIndex {
public:
    // `equals(g)` says whether group g has this key. Returns the group, which is size() before the call if it is new.
    template <class Equals>
    std::uint32_t find_or_add(std::uint64_t hash, const Equals& equals) {
        if ((hashes_.size() + 1) * 2 > slots_.size()) grow();
        for (std::size_t at = hash & (slots_.size() - 1);; at = (at + 1) & (slots_.size() - 1)) {
            const std::uint32_t entry = slots_[at];
            if (entry == 0) {
                hashes_.push_back(hash);
                slots_[at] = static_cast<std::uint32_t>(hashes_.size());
                return slots_[at] - 1;
            }
            if (hashes_[entry - 1] == hash && equals(entry - 1)) return entry - 1;
        }
    }
    std::size_t size() const { return hashes_.size(); }

private:
    void grow() {
        slots_.assign(std::max<std::size_t>(1024, slots_.size() * 2), 0);
        for (std::size_t g = 0; g < hashes_.size(); ++g) {
            std::size_t at = hashes_[g] & (slots_.size() - 1);
            while (slots_[at] != 0) at = (at + 1) & (slots_.size() - 1);
            slots_[at] = static_cast<std::uint32_t>(g + 1);
        }
    }
    std::vector<std::uint32_t> slots_;    // group number + 1; 0 is empty
    std::vector<std::uint64_t> hashes_;   // per group
};

std::uint64_t hash_int(std::int64_t v) {   // spread neighbouring integers over the table
    std::uint64_t h = static_cast<std::uint64_t>(v) * 0x9E3779B97F4A7C15ull;
    return h ^ (h >> 32);
}

// Hash aggregation a batch at a time: first find the group of every selected row, then run one loop per aggregate.
// Everything about the groups is stored in flat arrays indexed by group number.
struct Groups {
    struct Totals {                  // one per result column; only the array its function and type need is used
        std::vector<std::int64_t> ints;
        std::vector<double> doubles;
        std::vector<Wide> wide;
        std::vector<std::string> strings;
    };

    const Plan& plan;
    GroupIndex index;
    std::vector<Column> keys;        // one per GROUP BY column, one value per group
    std::vector<std::string> encoded;   // per group; only for keys that are not one integer or one string
    std::vector<std::int64_t> size;  // rows per group, which is also every COUNT (there are no NULLs)
    std::vector<Totals> totals;
    std::vector<std::uint32_t> ids;  // group of each selected row in the current batch
    std::string key;
    bool encodes_ = false;            // whether `key` holds the bytes of the row being looked up

    explicit Groups(const Plan& p) : plan(p), keys(p.group_slots.size()), totals(p.aggregates.size()) {}

    // MIN and MAX start from the first row's value, sums from zero.
    void add_group(const std::vector<Column>& data, std::uint32_t row) {
        for (std::size_t k = 0; k < keys.size(); ++k) {
            const Column& col = data[plan.group_slots[k]];
            keys[k].type = col.type;
            if (col.type == Type::Int64) keys[k].ints.push_back(col.ints[row]);
            else if (col.type == Type::Double) keys[k].doubles.push_back(col.doubles[row]);
            else keys[k].strings.push_back(col.strings[row]);
        }
        size.push_back(0);
        for (std::size_t a = 0; a < totals.size(); ++a) {
            const BoundAggregate& agg = plan.aggregates[a];
            Totals& t = totals[a];
            if (agg.fn == AggFn::Sum && agg.type == Type::Int64) t.ints.push_back(0);
            else if (agg.fn == AggFn::Avg && agg.type == Type::Int64) t.wide.push_back(0);
            else if (agg.fn == AggFn::Sum || agg.fn == AggFn::Avg) t.doubles.push_back(0);
            else if (agg.fn == AggFn::Min || agg.fn == AggFn::Max) {
                const Column& col = data[*agg.slot];
                if (col.type == Type::Int64) t.ints.push_back(col.ints[row]);
                else if (col.type == Type::Double) t.doubles.push_back(col.doubles[row]);
                else t.strings.push_back(col.strings[row]);
            }
        }
    }

    template <class HashOf, class Equals>
    void find(const std::vector<Column>& data, const Selection& sel, const HashOf& hash_of, const Equals& equals) {
        for (std::size_t k = 0; k < sel.size(); ++k) {
            const std::uint32_t row = sel[k];
            const std::uint64_t hash = hash_of(row);
            const std::size_t before = index.size();
            ids[k] = index.find_or_add(hash, [&](std::uint32_t g) { return equals(g, row); });
            if (ids[k] == before) {
                add_group(data, row);
                if (encodes_) encoded.push_back(key);
            }
        }
    }

    void find_groups(const std::vector<Column>& data, const Selection& sel) {
        ids.resize(sel.size());
        const Column& first = data[plan.group_slots[0]];
        if (plan.group_slots.size() == 1 && first.type == Type::Int64) {
            find(data, sel, [&](std::uint32_t i) { return hash_int(first.ints[i]); },
                 [&](std::uint32_t g, std::uint32_t i) { return keys[0].ints[g] == first.ints[i]; });
        } else if (plan.group_slots.size() == 1 && first.type == Type::String) {
            find(data, sel, [&](std::uint32_t i) { return checksum64(first.strings[i].data(), first.strings[i].size()); },
                 [&](std::uint32_t g, std::uint32_t i) { return keys[0].strings[g] == first.strings[i]; });
        } else {
            encodes_ = true;
            find(data, sel,
                 [&](std::uint32_t i) {
                     key.clear();
                     for (const std::size_t s : plan.group_slots) {
                         const Column& col = data[s];
                         if (col.type == Type::Int64) append_key(key, col.ints[i]);
                         else if (col.type == Type::Double) append_key(key, col.doubles[i]);
                         else append_key(key, std::string_view(col.strings[i]));
                     }
                     return checksum64(key.data(), key.size());
                 },
                 [&](std::uint32_t g, std::uint32_t) { return encoded[g] == key; });
        }
    }

    void add(const std::vector<Column>& data, const Selection& sel) {
        find_groups(data, sel);
        for (std::size_t a = 0; a < totals.size(); ++a) {
            const BoundAggregate& agg = plan.aggregates[a];
            if (agg.fn == AggFn::None || agg.fn == AggFn::Count) continue;
            const Column& col = data[*agg.slot];
            Totals& t = totals[a];
            const auto each = [&](const auto& step) {
                for (std::size_t k = 0; k < sel.size(); ++k) step(ids[k], sel[k]);
            };
            const auto extreme = [&](const auto& values, auto& best) {
                if (agg.fn == AggFn::Min) each([&](auto g, auto i) { if (values[i] < best[g]) best[g] = values[i]; });
                else each([&](auto g, auto i) { if (best[g] < values[i]) best[g] = values[i]; });
            };
            if (agg.fn == AggFn::Sum && col.type == Type::Int64) {
                bool overflow = false;
                each([&](auto g, auto i) { overflow |= __builtin_add_overflow(t.ints[g], col.ints[i], &t.ints[g]); });
                if (overflow) throw Error("integer overflow in SUM");
            } else if (agg.fn == AggFn::Avg && col.type == Type::Int64) {
                each([&](auto g, auto i) { t.wide[g] += col.ints[i]; });
            } else if (agg.fn == AggFn::Sum || agg.fn == AggFn::Avg) {
                each([&](auto g, auto i) { t.doubles[g] += col.doubles[i]; });
            } else if (col.type == Type::Int64) {
                extreme(col.ints, t.ints);
            } else if (col.type == Type::Double) {
                extreme(col.doubles, t.doubles);
            } else {
                extreme(col.strings, t.strings);
            }
        }
        for (const std::uint32_t g : ids) ++size[g];
    }

    // Result column `a` of group `g`.
    Cell result(std::size_t g, std::size_t a) const {
        const BoundAggregate& agg = plan.aggregates[a];
        const Totals& t = totals[a];
        if (agg.fn == AggFn::None) return cell_at(keys[agg.key], g);
        if (agg.fn == AggFn::Count) return size[g];
        const bool is_int = agg.type == Type::Int64;
        if (agg.fn == AggFn::Avg)
            return (is_int ? static_cast<double>(t.wide[g]) : t.doubles[g]) / static_cast<double>(size[g]);
        if (is_int) return t.ints[g];
        if (agg.type == Type::Double) return t.doubles[g];
        return std::string_view(t.strings[g]);
    }
};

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
    Groups groups(plan);
    RowSink sink(plan, limit, result.rows);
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
                    sink.offer([&](std::size_t i) { return cell_at(chunk.data[plan.output[i]], sel[k]); });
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
        for (std::size_t g = 0; g < groups.size.size(); ++g)
            sink.offer([&](std::size_t i) { return groups.result(g, i); });
    } else if (plan.grouped) {
        std::vector<Value> values;
        for (const auto& a : aggs) values.push_back(a.result());
        sink.offer([&](std::size_t i) { return view(values[i]); });
    }
    sink.finish();
    return result;
}

}  // namespace colq
