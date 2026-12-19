// Differential test: random tables and random queries, run by SQLite and by both colq engines; the answers must
// agree. NaN is left out because SQLite stores it as NULL.
#include <sqlite3.h>

#include <algorithm>
#include <cmath>
#include <limits>
#include <optional>
#include <random>

#include "colq/query.hpp"
#include "harness.hpp"

using namespace colq;

namespace {

using Rows = std::vector<std::vector<Value>>;

struct Db {
    sqlite3* db = nullptr;
    Db() { require(sqlite3_open(":memory:", &db)); }
    ~Db() { sqlite3_close(db); }
    void require(int rc) const {
        if (rc != SQLITE_OK) throw std::runtime_error(std::string("sqlite: ") + sqlite3_errmsg(db));
    }
    void exec(const std::string& sql) { require(sqlite3_exec(db, sql.c_str(), nullptr, nullptr, nullptr)); }
};

struct Statement {
    sqlite3_stmt* s = nullptr;
    Statement(const Db& d, const std::string& sql) { d.require(sqlite3_prepare_v2(d.db, sql.c_str(), -1, &s, nullptr)); }
    ~Statement() { sqlite3_finalize(s); }
    void bind(int i, const Value& v) {
        if (auto* n = std::get_if<std::int64_t>(&v)) sqlite3_bind_int64(s, i, *n);
        else if (auto* d = std::get_if<double>(&v)) sqlite3_bind_double(s, i, *d);
        else {
            const auto& text = std::get<std::string>(v);
            sqlite3_bind_text(s, i, text.data(), static_cast<int>(text.size()), SQLITE_TRANSIENT);
        }
    }
    Value column(int i) const {
        switch (sqlite3_column_type(s, i)) {
            case SQLITE_INTEGER: return static_cast<std::int64_t>(sqlite3_column_int64(s, i));
            case SQLITE_FLOAT: return sqlite3_column_double(s, i);
            case SQLITE_TEXT:
                return std::string(reinterpret_cast<const char*>(sqlite3_column_text(s, i)),
                                   static_cast<std::size_t>(sqlite3_column_bytes(s, i)));
            default: return std::monostate{};
        }
    }
};

// Empty result means SQLite reported an error while running (integer overflow is the only one expected).
std::optional<Rows> run_sqlite(const Db& db, const std::string& sql, const std::vector<Value>& params) {
    Statement st(db, sql);
    for (std::size_t i = 0; i < params.size(); ++i) st.bind(static_cast<int>(i) + 1, params[i]);
    Rows rows;
    int rc;
    while ((rc = sqlite3_step(st.s)) == SQLITE_ROW) {
        auto& row = rows.emplace_back();
        for (int c = 0; c < sqlite3_column_count(st.s); ++c) row.push_back(st.column(c));
    }
    if (rc != SQLITE_DONE) return std::nullopt;
    return rows;
}

struct Random {
    std::mt19937 rng;
    explicit Random(unsigned seed) : rng(seed) {}
    int in(int lo, int hi) { return std::uniform_int_distribution<int>(lo, hi)(rng); }
    std::int64_t integer() {
        // mostly small (so that comparisons hit), sometimes around the limits of doubles and int64
        static const std::int64_t edges[] = {(std::int64_t{1} << 53) - 1, std::int64_t{1} << 53, (std::int64_t{1} << 53) + 1,
                                             std::numeric_limits<std::int64_t>::max(),
                                             std::numeric_limits<std::int64_t>::min()};
        return in(0, 19) == 0 ? edges[in(0, 4)] : in(-20, 20);
    }
    double real() { return in(0, 19) == 0 ? 9007199254740992.0 : in(-160, 160) / 8.0; }
    std::string text() {
        static const char* words[] = {"", "a", "ab", "b", "B", "10", "9", "caf\xC3\xA9", "x,\"y\"", "it's"};
        return words[in(0, 9)];
    }
};

// Columns: i (small ints, safe to SUM), j (includes huge ints), d (doubles), s (strings).
Table random_table(Random& r, std::size_t rows) {
    Table t;
    t.columns = {{"i", Type::Int64, {}, {}, {}}, {"j", Type::Int64, {}, {}, {}},
                 {"d", Type::Double, {}, {}, {}}, {"s", Type::String, {}, {}, {}}};
    for (std::size_t k = 0; k < rows; ++k) {
        t.columns[0].ints.push_back(r.in(-20, 20));
        t.columns[1].ints.push_back(r.integer());
        t.columns[2].doubles.push_back(r.real());
        t.columns[3].strings.push_back(r.text());
    }
    return t;
}

void load(Db& db, const Table& t) {
    db.exec("CREATE TABLE t(i INTEGER, j INTEGER, d REAL, s TEXT)");
    db.exec("BEGIN");
    Statement st(db, "INSERT INTO t VALUES(?,?,?,?)");
    for (std::size_t k = 0; k < t.rows(); ++k) {
        st.bind(1, t.columns[0].ints[k]);
        st.bind(2, t.columns[1].ints[k]);
        st.bind(3, t.columns[2].doubles[k]);
        st.bind(4, t.columns[3].strings[k]);
        sqlite3_step(st.s);
        sqlite3_reset(st.s);
    }
    db.exec("COMMIT");
}

const char* column_names[] = {"i", "j", "d", "s"};

// Builds the predicate and, alongside it, the same condition as SQL with its parameters.
Predicate random_predicate(Random& r, int depth, std::string& sql, std::vector<Value>& params) {
    const int kind = depth >= 3 ? 0 : r.in(0, 5);
    if (kind <= 2) {
        static const char* ops[] = {"=", "<>", "<", "<=", ">", ">="};
        const int column = r.in(0, 3), op = r.in(0, 5);
        Value literal;
        if (column == 3) literal = r.text();
        else if (r.in(0, 1)) literal = r.integer();
        else literal = r.real();
        sql += std::string(column_names[column]) + " " + ops[op] + " ?";
        params.push_back(literal);
        return Predicate::compare(column_names[column], static_cast<CmpOp>(op), literal);
    }
    if (kind == 5) {
        sql += "NOT (";
        Predicate child = random_predicate(r, depth + 1, sql, params);
        sql += ")";
        return Predicate::negate(std::move(child));
    }
    std::vector<Predicate> children;
    const int n = r.in(1, 3);
    for (int c = 0; c < n; ++c) {
        sql += c ? (kind == 3 ? " AND (" : " OR (") : "(";
        children.push_back(random_predicate(r, depth + 1, sql, params));
        sql += ")";
    }
    return kind == 3 ? Predicate::all_of(std::move(children)) : Predicate::any_of(std::move(children));
}

struct RandomQuery {
    Query query;
    std::string sql;
    std::vector<Value> params;
};

RandomQuery random_query(Random& r) {
    RandomQuery q;
    std::string list;
    if (r.in(0, 1)) {
        static const char* fns[] = {"count", "sum", "min", "max", "avg"};
        const int n = r.in(1, 4);
        for (int k = 0; k < n; ++k) {
            const int fn = r.in(0, 4);
            int column = r.in(0, 3);
            if ((fn == 1 || fn == 4) && column == 3) column = r.in(0, 2);
            const bool star = fn == 0 && r.in(0, 1);
            q.query.aggregates.push_back({static_cast<AggFn>(fn), star ? "" : column_names[column]});
            list += std::string(k ? ", " : "") + fns[fn] + "(" + (star ? "*" : column_names[column]) + ")";
        }
    } else {
        const int n = r.in(1, 4);
        for (int k = 0; k < n; ++k) {
            const char* name = column_names[r.in(0, 3)];
            q.query.select.push_back(name);
            list += std::string(k ? ", " : "") + name;
        }
    }
    q.sql = "SELECT " + list + " FROM t";
    if (r.in(0, 4)) {
        q.sql += " WHERE ";
        q.query.where = random_predicate(r, 0, q.sql, q.params);
    }
    if (q.query.aggregates.empty()) {
        q.sql += " ORDER BY rowid";
        if (r.in(0, 3) == 0) {
            q.query.limit = static_cast<std::uint64_t>(r.in(0, 30));
            q.sql += " LIMIT " + std::to_string(*q.query.limit);
        }
    }
    return q;
}

// Exact, except that SQLite sums doubles with error compensation, so SUM and AVG may differ in the last bits.
bool same(const Rows& a, const Rows& b) {
    if (a.size() != b.size()) return false;
    for (std::size_t r = 0; r < a.size(); ++r) {
        if (a[r].size() != b[r].size()) return false;
        for (std::size_t c = 0; c < a[r].size(); ++c) {
            const auto *x = std::get_if<double>(&a[r][c]), *y = std::get_if<double>(&b[r][c]);
            if (x && y) {
                if (std::abs(*x - *y) > 1e-9 * std::max(std::abs(*x), std::abs(*y))) return false;
            } else if (a[r][c] != b[r][c]) {
                return false;
            }
        }
    }
    return true;
}

std::optional<Rows> run_engine(Result (*engine)(Reader&, const Query&), const std::string& path, const Query& q) {
    Reader reader(path);
    try {
        return engine(reader, q).rows;
    } catch (const Error&) {
        return std::nullopt;
    }
}

// The same kind of random query as text, so that it also goes through colq's SQL parser.
std::string literal_text(const Value& v) {
    if (auto* n = std::get_if<std::int64_t>(&v)) return std::to_string(*n);
    if (auto* d = std::get_if<double>(&v)) {
        char b[64];
        std::snprintf(b, sizeof b, "%.17g", *d);
        return b;
    }
    std::string q = "'";
    for (char c : std::get<std::string>(v)) q += c == '\'' ? std::string("''") : std::string(1, c);
    return q + "'";
}

// Whether two results hold the same rows in any order. Sorting both first is not enough, because sums that differ in
// the last bits can sort differently.
bool same_in_any_order(const Rows& a, Rows b) {
    if (a.size() != b.size()) return false;
    for (std::size_t i = 0; i < a.size(); ++i) {
        std::size_t j = i;
        while (j < b.size() && !same({a[i]}, {b[j]})) ++j;
        if (j == b.size()) return false;
        std::swap(b[i], b[j]);
    }
    return true;
}

struct SqlQuery {
    std::string sql;
    bool ordered = false;
};

SqlQuery random_sql(Random& r) {
    std::string where;
    if (r.in(0, 2)) {
        std::vector<Value> params;
        std::string text;
        random_predicate(r, 0, text, params);
        std::size_t p = 0;
        where = " WHERE ";
        for (char c : text) where += c == '?' ? literal_text(params[p++]) : std::string(1, c);
    }

    SqlQuery q;
    std::vector<std::string> keys, list, order;
    const bool grouped = r.in(0, 3) != 0;
    if (grouped) {
        const int nkeys = r.in(1, 3), first = r.in(0, 3);
        for (int k = 0; k < nkeys; ++k) keys.push_back(column_names[(first + k) % 4]);
        for (const auto& k : keys)
            if (r.in(0, 2)) list.push_back(k);
        static const char* fns[] = {"count", "sum", "min", "max", "avg"};
        for (int n = r.in(list.empty() ? 1 : 0, 3); n > 0; --n) {
            const int fn = r.in(0, 4);
            int column = r.in(0, 3);
            if ((fn == 1 || fn == 4) && column == 3) column = r.in(0, 2);
            list.push_back(std::string(fns[fn]) + "(" + (fn == 0 && r.in(0, 1) ? "*" : column_names[column]) + ")");
        }
    } else {
        for (int n = r.in(1, 3); n > 0; --n) list.push_back(column_names[r.in(0, 3)]);
    }
    q.ordered = !grouped || r.in(0, 2) != 0;
    if (q.ordered) {
        const auto direction = [&] { return r.in(0, 1) ? " DESC" : " ASC"; };
        if (grouped) {
            if (r.in(0, 1)) order.push_back(std::string(r.in(0, 1) ? "count(*)" : "min(i)") + direction());
            for (const auto& k : keys) order.push_back(k + direction());   // every group key: no ties left
        } else {
            if (r.in(0, 1)) order.push_back(std::string(column_names[r.in(0, 3)]) + direction());   // maybe unselected
            for (const auto& c : list) order.push_back(c + direction());
        }
    }

    const auto join = [](const std::vector<std::string>& v) {
        std::string out;
        for (const auto& s : v) out += (out.empty() ? "" : ", ") + s;
        return out;
    };
    q.sql = "SELECT " + join(list) + " FROM t" + where;
    if (grouped) q.sql += " GROUP BY " + join(keys);
    if (q.ordered) {
        q.sql += " ORDER BY " + join(order);
        // ties between rows that differ only in an unselected sort column would make LIMIT ambiguous
        if (r.in(0, 2) == 0) q.sql += " LIMIT " + std::to_string(r.in(0, 20));
    }
    return q;
}

}  // namespace

TEST(engines_agree_with_sqlite_on_random_queries) {
    int queries = 0, overflows = 0, wrong = 0;
    // table sizes and chunk sizes chosen to cross batch (2048) and chunk boundaries
    const std::pair<std::size_t, std::uint32_t> shapes[] = {{0, 16},    {1, 16},      {300, 1},       {500, 7},
                                                            {2048, 2048}, {5000, 3000}, {10000, 65536}};
    unsigned seed = 1;
    for (const auto& [rows, chunk] : shapes) {
        Random r(seed++);
        const std::string path = (fs::temp_directory_path() / "colq_differential.colq").string();
        const Table table = random_table(r, rows);
        write_table(path, table, chunk);
        Db db;
        load(db, table);
        for (int k = 0; k < 400 && wrong < 3; ++k) {
            const RandomQuery q = random_query(r);
            const auto expected = run_sqlite(db, q.sql, q.params);
            const auto row = run_engine(run_row, path, q.query);
            const auto vec = run_engine(run_vector, path, q.query);
            ++queries;
            if (!expected) ++overflows;
            const auto agrees = [&](const std::optional<Rows>& got) {
                return got.has_value() == expected.has_value() && (!got || same(*got, *expected));
            };
            if (!agrees(row) || !agrees(vec)) {
                ++wrong;
                std::cerr << "  " << (agrees(row) ? "vector" : "row") << " engine differs: rows=" << rows
                          << " chunk=" << chunk << " #" << k << "  " << q.sql << "\n";
            }
        }
        std::error_code ec;
        fs::remove(path, ec);
    }
    std::cout << "  " << queries << " random queries, " << overflows << " expected overflow errors\n";
    CHECK(wrong == 0);
}

TEST(sql_group_by_and_order_by_agree_with_sqlite) {
    int queries = 0, overflows = 0, wrong = 0;
    const std::pair<std::size_t, std::uint32_t> shapes[] = {{0, 16},    {1, 16},      {300, 1},       {500, 7},
                                                            {2048, 2048}, {5000, 3000}, {10000, 65536}};
    unsigned seed = 100;
    for (const auto& [rows, chunk] : shapes) {
        Random r(seed++);
        const std::string path = (fs::temp_directory_path() / "colq_differential_sql.colq").string();
        const Table table = random_table(r, rows);
        write_table(path, table, chunk);
        Db db;
        load(db, table);
        for (int k = 0; k < 300 && wrong < 3; ++k) {
            const SqlQuery q = random_sql(r);
            auto expected = run_sqlite(db, q.sql, {});
            const Query parsed = parse_sql(q.sql);
            auto row = run_engine(run_row, path, parsed);
            auto vec = run_engine(run_vector, path, parsed);
            ++queries;
            if (!expected) ++overflows;
            if (row != vec) {   // our two engines must agree exactly, order included
                ++wrong;
                std::cerr << "  engines differ: rows=" << rows << " #" << k << "  " << q.sql << "\n";
                continue;
            }
            // SQLite stops at LIMIT, so it can miss an overflow in a later group; colq computes every group first.
            const auto limit_at = q.sql.find(" LIMIT ");
            if (!row && expected && limit_at != std::string::npos && !run_sqlite(db, q.sql.substr(0, limit_at), {}))
                continue;
            if (!q.ordered) {   // any order is allowed: sort both to make matching quick
                if (expected) std::sort(expected->begin(), expected->end());
                if (row) std::sort(row->begin(), row->end());
            }
            const bool agree = row.has_value() == expected.has_value() &&
                               (!row || (q.ordered ? same(*row, *expected) : same_in_any_order(*row, *expected)));
            if (!agree) {
                ++wrong;
                std::cerr << "  differs from SQLite: rows=" << rows << " chunk=" << chunk << " #" << k << "  " << q.sql << "\n";
            }
        }
        std::error_code ec;
        fs::remove(path, ec);
    }
    std::cout << "  " << queries << " random SQL queries, " << overflows << " expected overflow errors\n";
    CHECK(wrong == 0);
}
