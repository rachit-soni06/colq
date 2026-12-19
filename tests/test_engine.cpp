#include <cmath>
#include <limits>
#include <random>

#include "colq/query.hpp"
#include "harness.hpp"

using namespace colq;

namespace {

struct File {
    std::string path;
    File(const std::string& name, const Table& t, std::uint32_t chunk_rows) {
        path = (fs::temp_directory_path() / ("colq_engine_" + name)).string();
        write_table(path, t, chunk_rows);
    }
    ~File() { std::error_code ec; fs::remove(path, ec); }
};

Column ints(std::string name, std::vector<std::int64_t> v) { return {std::move(name), Type::Int64, std::move(v), {}, {}}; }
Column doubles(std::string name, std::vector<double> v) { return {std::move(name), Type::Double, {}, std::move(v), {}}; }
Column strings(std::string name, std::vector<std::string> v) { return {std::move(name), Type::String, {}, {}, std::move(v)}; }

Table scores() {
    return {{strings("team", {"IND", "AUS", "IND", "ENG", "AUS"}), ints("runs", {180, 150, 95, 201, 150}),
             doubles("rate", {9.0, 7.5, 6.25, 10.5, 8.0})}};
}

using Rows = std::vector<std::vector<Value>>;
Value I(std::int64_t v) { return v; }
Value D(double v) { return v; }
Value S(const char* v) { return std::string(v); }
const Value Null{};

// Runs on both engines, checks that they agree on the rows and the bytes read, and returns the answer.
Result run(const File& f, const Query& q) {
    Reader r(f.path), v(f.path);
    Result row = run_row(r, q);
    const Result vec = run_vector(v, q);
    CHECK(row.names == vec.names);
    CHECK(row.rows == vec.rows);
    CHECK(r.bytes_read() == v.bytes_read());
    for (unsigned threads : {1u, 3u}) {
        Reader again(f.path);
        CHECK(run_vector(again, q, threads).rows == vec.rows);
    }
    return row;
}

}  // namespace

TEST(query_selects_all_columns_in_file_order) {
    File f("all.colq", scores(), 2);
    const Result r = run(f, {});
    CHECK(r.names == (std::vector<std::string>{"team", "runs", "rate"}));
    CHECK(r.rows.size() == 5);
    CHECK(r.rows[3] == (std::vector<Value>{S("ENG"), I(201), D(10.5)}));
}

TEST(query_filters_and_projects) {
    File f("filter.colq", scores(), 2);
    Query q;
    q.select = {"rate", "team", "rate"};
    q.where = Predicate::any_of({Predicate::compare("team", CmpOp::Eq, S("ENG")),
                                 Predicate::all_of({Predicate::compare("runs", CmpOp::Lt, I(160)),
                                                    Predicate::negate(Predicate::compare("team", CmpOp::Eq, S("IND")))})});
    CHECK(run(f, q).rows == (Rows{{D(7.5), S("AUS"), D(7.5)}, {D(10.5), S("ENG"), D(10.5)}, {D(8.0), S("AUS"), D(8.0)}}));
    q.limit = 2;
    CHECK(run(f, q).rows.size() == 2);
    q.limit = 0;
    CHECK(run(f, q).rows.empty());
}

TEST(query_aggregates) {
    File f("agg.colq", scores(), 2);
    Query q;
    q.aggregates = {{AggFn::Count, ""},     {AggFn::Sum, "runs"},  {AggFn::Min, "runs"}, {AggFn::Max, "rate"},
                    {AggFn::Avg, "runs"},   {AggFn::Min, "team"},  {AggFn::Max, "team"}, {AggFn::Sum, "rate"}};
    const Result r = run(f, q);
    CHECK(r.names[0] == "count(*)" && r.names[1] == "sum(runs)");
    CHECK(r.rows == (Rows{{I(5), I(776), I(95), D(10.5), D(776.0 / 5), S("AUS"), S("IND"), D(41.25)}}));
    q.where = Predicate::compare("runs", CmpOp::Gt, I(1000));   // nothing matches: COUNT is 0, the rest are NULL
    CHECK(run(f, q).rows == (Rows{{I(0), Null, Null, Null, Null, Null, Null, Null}}));
}

TEST(query_reads_only_the_columns_it_needs) {
    File f("pruning.colq", scores(), 2);
    Query q;
    q.aggregates = {{AggFn::Sum, "runs"}};
    q.where = Predicate::compare("runs", CmpOp::Ge, I(0));
    Reader r(f.path);
    run_row(r, q);
    std::uint64_t runs_bytes = 0;
    for (const auto& chunk : r.meta().columns[1].chunks) runs_bytes += chunk.bytes;
    CHECK(r.bytes_read() == runs_bytes);                         // `runs` once, though it is used twice
    Query count;
    count.aggregates = {{AggFn::Count, ""}};
    Reader r2(f.path);
    CHECK(run_row(r2, count).rows == (Rows{{I(5)}}));
    CHECK(r2.bytes_read() == 0);
}

TEST(query_on_an_empty_table) {
    File f("empty.colq", Table{{ints("x", {})}}, 4);
    CHECK(run(f, {}).rows.empty());
    Query q;
    q.aggregates = {{AggFn::Count, ""}, {AggFn::Max, "x"}};
    CHECK(run(f, q).rows == (Rows{{I(0), Null}}));
}

TEST(query_compares_ints_and_doubles_exactly) {
    const std::int64_t big = (std::int64_t{1} << 53) + 1;        // not representable as a double
    CHECK(compare_int_double(big, 9007199254740992.0) > 0);
    CHECK(compare_int_double(3, 3.0) == 0);
    CHECK(compare_int_double(3, 3.5) < 0);
    CHECK(compare_int_double(-3, -3.5) > 0);
    CHECK(compare_int_double(std::numeric_limits<std::int64_t>::max(), 9223372036854775808.0) < 0);
    CHECK(compare_int_double(std::numeric_limits<std::int64_t>::min(), -9223372036854775808.0) == 0);
    CHECK(compare_int_double(0, std::nan("")) != 0);

    File f("exact.colq", Table{{ints("n", {big}), doubles("d", {2.5})}}, 4);
    Query q;
    q.where = Predicate::compare("n", CmpOp::Eq, D(9007199254740992.0));
    CHECK(run(f, q).rows.empty());
    q.where = Predicate::compare("d", CmpOp::Gt, I(2));
    CHECK(run(f, q).rows.size() == 1);
}

TEST(query_errors) {
    File f("errors.colq", scores(), 2);
    auto fails = [&](Query q) { CHECK_THROWS(run(f, q)); };
    fails({{"nope"}, {}, {}, {}});
    fails({{"team"}, {{AggFn::Count, ""}}, {}, {}});
    fails({{}, {{AggFn::Sum, "team"}}, {}, {}});
    fails({{}, {{AggFn::Max, ""}}, {}, {}});
    fails({{}, {}, Predicate::compare("team", CmpOp::Eq, I(1)), {}});
    fails({{}, {}, Predicate::compare("runs", CmpOp::Eq, S("1")), {}});
    fails({{}, {}, Predicate::compare("runs", CmpOp::Eq, Null), {}});
    fails({{}, {}, Predicate::all_of({}), {}});

    File big("overflow.colq", Table{{ints("x", {std::numeric_limits<std::int64_t>::max(), 1})}}, 4);
    Query q;
    q.aggregates = {{AggFn::Sum, "x"}};
    CHECK_THROWS(run(big, q));
    Reader r(big.path);
    CHECK_THROWS(run_vector(r, q));
}

// Random data and thresholds, checked against a few lines of plain C++, across several chunk sizes.
TEST(query_matches_brute_force_on_random_data) {
    std::mt19937 rng(7);
    std::uniform_int_distribution<int> value(-50, 50);
    std::vector<std::int64_t> a, b;
    for (int i = 0; i < 1000; ++i) { a.push_back(value(rng)); b.push_back(value(rng)); }

    for (std::uint32_t chunk : {1u, 7u, 1000u, 4096u}) {
        File f("random.colq", Table{{ints("a", a), ints("b", b)}}, chunk);
        for (int trial = 0; trial < 5; ++trial) {
            const int x = value(rng), y = value(rng);
            std::int64_t count = 0, sum = 0;
            for (std::size_t i = 0; i < a.size(); ++i)
                if (a[i] > x && b[i] <= y) { ++count; sum += b[i]; }
            Query q;
            q.aggregates = {{AggFn::Count, ""}, {AggFn::Sum, "b"}};
            q.where = Predicate::all_of({Predicate::compare("a", CmpOp::Gt, I(x)), Predicate::compare("b", CmpOp::Le, I(y))});
            CHECK(run(f, q).rows == (Rows{{I(count), count ? I(sum) : Null}}));
        }
    }
}

TEST(query_engines_treat_nan_alike) {                            // not covered by the SQLite comparison
    const double nan = std::nan("");
    File f("nan.colq", Table{{doubles("d", {1.0, nan, 3.0}), ints("n", {1, 2, 3})}}, 2);
    for (CmpOp op : {CmpOp::Eq, CmpOp::Ne, CmpOp::Lt, CmpOp::Le, CmpOp::Gt, CmpOp::Ge}) {
        for (const Value& literal : {I(1), D(1.0), D(nan)}) {
            for (const char* column : {"d", "n"}) {
                Query q;
                q.select = {"n"};
                q.where = Predicate::compare(column, op, literal);
                run(f, q);
            }
        }
    }
}

TEST(query_group_by_and_order_by) {
    File f("group.colq", scores(), 2);
    Query q = parse_sql("SELECT team, count(*), sum(runs) AS total FROM t GROUP BY team");
    Result r = run(f, q);                                        // groups in order of first appearance
    CHECK(r.names == (std::vector<std::string>{"team", "count(*)", "total"}));
    CHECK(r.rows == (Rows{{S("IND"), I(2), I(275)}, {S("AUS"), I(2), I(300)}, {S("ENG"), I(1), I(201)}}));

    r = run(f, parse_sql("select team from t group by team order by sum(runs) desc limit 2;"));
    CHECK(r.names == (std::vector<std::string>{"team"}));       // the sort column is not part of the result
    CHECK(r.rows == (Rows{{S("AUS")}, {S("IND")}}));
    r = run(f, parse_sql("SELECT max(rate) AS best, team FROM t GROUP BY team ORDER BY best"));
    CHECK(r.rows == (Rows{{D(8.0), S("AUS")}, {D(9.0), S("IND")}, {D(10.5), S("ENG")}}));
    r = run(f, parse_sql("SELECT team, runs FROM t ORDER BY runs DESC, team LIMIT 3"));
    CHECK(r.rows == (Rows{{S("ENG"), I(201)}, {S("IND"), I(180)}, {S("AUS"), I(150)}}));
    r = run(f, parse_sql("SELECT team FROM t ORDER BY rate"));   // sorted by a column that is not selected
    CHECK(r.rows.front() == (std::vector<Value>{S("IND")}) && r.rows.back() == (std::vector<Value>{S("ENG")}));

    CHECK(run(f, parse_sql("SELECT team, count(*) FROM t WHERE runs > 999 GROUP BY team")).rows.empty());
    CHECK(run(f, parse_sql("SELECT count(*) FROM t GROUP BY team, runs, rate")).rows.size() == 5);
    CHECK_THROWS(run(f, parse_sql("SELECT runs, count(*) FROM t GROUP BY team")));
    CHECK_THROWS(run(f, parse_sql("SELECT team FROM t ORDER BY count(*)")));
    CHECK_THROWS(run(f, parse_sql("SELECT team, count(*) FROM t")));
}

TEST(sql_conditions_and_literals) {
    File f("sql.colq", scores(), 2);
    const auto count = [&](const std::string& where) {
        return std::get<std::int64_t>(run(f, parse_sql("SELECT count(*) FROM t WHERE " + where)).rows[0][0]);
    };
    CHECK(count("team = 'IND' OR team = 'ENG' AND runs < 100") == 2);       // AND binds tighter than OR
    CHECK(count("(team = 'IND' OR team = 'ENG') AND runs < 100") == 1);
    CHECK(count("NOT team = 'IND' AND runs >= 150") == 3);                  // and NOT tighter than AND
    CHECK(count("runs > -5 and rate <= 7.5e0 and \"team\" <> 'x''y'") == 2);
    CHECK(count("runs != 150") == 3 && count("runs == 150") == 2);
}

TEST(sql_rejects_bad_input) {
    for (const char* bad : {"", "SELECT", "SELECT a", "SELECT a FROM", "SELECT a, FROM t", "SELECT a FROM t WHERE",
                            "SELECT a FROM t WHERE a", "SELECT a FROM t WHERE a = b", "SELECT a FROM t WHERE (a = 1",
                            "SELECT a FROM t WHERE a = 'x", "SELECT a FROM t LIMIT -1", "SELECT a FROM t LIMIT 1.5",
                            "SELECT a FROM t extra", "SELECT med(a) FROM t", "SELECT sum(*) FROM t",
                            "SELECT * FROM t GROUP BY a", "SELECT a FROM t WHERE a = 1e", "DELETE FROM t", "SELECT a@ FROM t"})
        CHECK_THROWS(parse_sql(bad));
    CHECK_THROWS(parse_sql("SELECT a FROM t WHERE " + std::string(100000, '(') + "a = 1"));
}

TEST(query_avg_of_huge_integers_is_exact) {
    const auto max = std::numeric_limits<std::int64_t>::max();
    File f("avg.colq", Table{{ints("g", {1, 1, 1}), ints("x", {max, 3, -max})}}, 2);
    CHECK(run(f, parse_sql("SELECT avg(x) FROM t")).rows == (Rows{{D(1.0)}}));
    CHECK(run(f, parse_sql("SELECT avg(x) FROM t GROUP BY g")).rows == (Rows{{D(1.0)}}));
}

TEST(query_skips_chunks_that_cannot_match) {
    std::vector<std::int64_t> id;
    std::vector<double> d;
    for (int i = 0; i < 100; ++i) { id.push_back(i); d.push_back(i + 0.5); }
    d[5] = std::nan("");                                         // its chunk must never be skipped for !=
    File f("skip.colq", Table{{ints("id", id), doubles("d", d)}}, 10);
    // every chunk of a column has the same size here, so bytes read tells us how many chunks were read
    const auto chunks_read = [&](const std::string& where, std::size_t column) {
        const Query q = parse_sql("SELECT count(*) FROM t WHERE " + where);
        run(f, q);
        Reader r(f.path);
        run_row(r, q);
        return r.bytes_read() / r.meta().columns[column].chunks[0].bytes;
    };
    CHECK(chunks_read("id = 42", 0) == 1);
    CHECK(chunks_read("id < 10", 0) == 1);
    CHECK(chunks_read("id <= 10", 0) == 2);
    CHECK(chunks_read("id > 89.5", 0) == 1);
    CHECK(chunks_read("id >= 1000", 0) == 0);
    CHECK(chunks_read("id < 5 OR id > 95", 0) == 2);
    CHECK(chunks_read("id > 20 AND id < 29", 0) == 1);
    CHECK(chunks_read("NOT id = 42", 0) == 10);                  // nothing can be proved through NOT
    CHECK(chunks_read("d > 95", 1) == 2);                        // the NaN chunk is recorded as unbounded
    CHECK(run(f, parse_sql("SELECT count(*) FROM t WHERE d <> 5")).rows == (Rows{{I(100)}}));
}

TEST(query_order_by_with_limit_on_many_rows) {                   // enough rows to trigger trimming
    std::vector<std::int64_t> id, key;
    for (int i = 0; i < 30000; ++i) { id.push_back(i); key.push_back((i * 7919) % 100); }
    File f("topn.colq", Table{{ints("id", id), ints("k", key)}}, 4096);
    Result all = run(f, parse_sql("SELECT id, k FROM t ORDER BY k DESC"));
    all.rows.resize(25);                                         // ties keep file order
    CHECK(run(f, parse_sql("SELECT id, k FROM t ORDER BY k DESC LIMIT 25")).rows == all.rows);
}

TEST(query_switches_change_the_work_but_not_the_answer) {
    std::vector<std::int64_t> id;
    std::vector<std::string> word;
    for (int i = 0; i < 1000; ++i) { id.push_back(i); word.push_back(i % 2 ? "alpha-alpha" : "beta-beta"); }
    const Table table{{ints("id", id), strings("w", word)}};
    File small("switch.colq", table, 100);
    TempFile plain("switch_plain.colq");
    write_table(plain.path, table, 100, false);

    Query q = parse_sql("SELECT w, count(*) FROM t WHERE id < 150 GROUP BY w");
    Reader a(small.path), b(small.path), c(plain.path);
    const auto expected = run_vector(a, q).rows;
    CHECK(run_vector(c, q).rows == expected);
    CHECK(c.bytes_read() > 2 * a.bytes_read());
    q.skip_chunks = false;
    CHECK(run_vector(b, q).rows == expected);
    CHECK(run_row(b, q).rows == expected);
    CHECK(b.bytes_read() > 8 * a.bytes_read());
}

// Thousands of groups, so that the group table grows several times and ORDER BY ... LIMIT trims while collecting.
TEST(query_many_groups) {
    std::mt19937 rng(11);
    std::vector<std::int64_t> id, v;
    std::vector<std::string> word, other;
    std::vector<double> d;
    for (int i = 0; i < 60000; ++i) {
        id.push_back(i % 20000);
        word.push_back("key-" + std::to_string(i % 20000));
        v.push_back(static_cast<int>(rng() % 100));
        other.push_back(std::to_string(rng() % 1000));
        d.push_back(static_cast<int>(rng() % 64) / 8.0);
    }
    File f("groups.colq", Table{{ints("id", id), strings("w", word), ints("v", v), strings("o", other), doubles("d", d)}},
           7000);
    const std::string aggregates = "count(*), sum(v), min(v), max(o), min(o), avg(v), sum(d), max(d), avg(d)";
    for (const char* key : {"id", "w", "id, w", "d, id"}) {
        const std::string select = "SELECT " + std::string(key) + ", " + aggregates + " FROM t GROUP BY " + key;
        const Result all = run(f, parse_sql(select));
        CHECK(all.rows.size() >= 20000);
        const std::string ordered = select + " ORDER BY sum(v) DESC, max(o)";   // many ties
        Rows sorted = run(f, parse_sql(ordered)).rows;
        sorted.resize(30);
        CHECK(run(f, parse_sql(ordered + " LIMIT 30")).rows == sorted);
    }
    // one group checked by hand
    std::int64_t sum = 0;
    for (int i = 5; i < 60000; i += 20000) sum += v[static_cast<std::size_t>(i)];
    CHECK(run(f, parse_sql("SELECT count(*), sum(v) FROM t WHERE id = 5 GROUP BY w")).rows == (Rows{{I(3), I(sum)}}));
}
