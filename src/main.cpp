#include <algorithm>
#include <charconv>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <functional>
#include <iostream>
#include <string>

#include "colq/query.hpp"

using namespace colq;

namespace {

void usage() {
    std::cerr << "usage:\n"
                 "  colq import <in.csv> <out.colq> [--plain]   convert CSV to the columnar format\n"
                 "  colq info   <file.colq>             schema, row count, chunks and size\n"
                 "  colq head   <file.colq> [n]         print the first n rows (default 10)\n"
                 "  colq sql    <file.colq> \"SELECT ... FROM t ...\" [--engine row|vector] [--threads n] [--no-skip]\n"
                 "  colq query  <file.colq> [options]   run a query given as options\n"
                 "      --select a,b          columns to print (default: all)\n"
                 "      --agg count,sum:x     aggregates: count, count:x, sum:x, min:x, max:x, avg:x\n"
                 "      --where x gt 5        eq ne lt le gt ge; repeat to AND conditions\n"
                 "      --limit n             at most n result rows\n"
                 "      --engine row|vector   how to execute (default: vector)\n"
                 "      --threads n           vector engine threads (default: one per core, at most 8)\n"
                 "      --no-skip             read every chunk, ignoring the zone maps\n";
}

std::string csv_field(const std::string& s) {
    if (s.find_first_of(",\"\r\n") == std::string::npos) return s;
    std::string q = "\"";
    for (char c : s) q += c == '"' ? std::string("\"\"") : std::string(1, c);
    return q + '"';
}

std::string cell(const Column& c, std::size_t i) {
    switch (c.type) {
        case Type::Int64: return std::to_string(c.ints[i]);
        case Type::Double: { char b[64]; std::snprintf(b, sizeof b, "%.10g", c.doubles[i]); return b; }
        case Type::String: return csv_field(c.strings[i]);
    }
    return {};
}

int cmd_import(const std::string& in, const std::string& out, bool compress) {
    Table t = read_csv(in);
    write_table(out, t, kDefaultChunkRows, compress);
    std::cout << "wrote " << out << ": " << t.rows() << " rows, " << t.columns.size() << " columns\n";
    return 0;
}

int cmd_info(const std::string& path) {
    Reader r(path);
    const auto& m = r.meta();
    std::cout << path << ": " << m.total_rows << " rows, " << m.columns.size() << " columns, chunk size "
              << m.chunk_rows << " rows\n";
    for (const auto& c : m.columns) {
        std::uint64_t bytes = 0;
        for (const auto& ch : c.chunks) bytes += ch.bytes;
        std::cout << "  " << c.name << "  " << type_name(c.type) << "  " << c.chunks.size() << " chunk(s)  " << bytes
                  << " bytes\n";
    }
    return 0;
}

int cmd_head(const std::string& path, std::size_t n) {
    Reader r(path);
    const auto& m = r.meta();
    n = std::min<std::size_t>(n, std::min<std::size_t>(m.total_rows, m.chunk_rows));   // only chunk 0 is read here
    std::vector<Column> cols;
    if (m.total_rows == 0) {
        for (std::size_t c = 0; c < m.columns.size(); ++c) std::cout << (c ? "," : "") << m.columns[c].name;
        std::cout << '\n';
        return 0;
    }
    for (std::size_t c = 0; c < m.columns.size(); ++c) cols.push_back(r.read_chunk(static_cast<int>(c), 0));
    for (std::size_t c = 0; c < cols.size(); ++c) std::cout << (c ? "," : "") << cols[c].name;
    std::cout << '\n';
    for (std::size_t i = 0; i < n; ++i) {
        for (std::size_t c = 0; c < cols.size(); ++c) std::cout << (c ? "," : "") << cell(cols[c], i);
        std::cout << '\n';
    }
    return 0;
}

std::string text(const Value& v) {
    if (auto* i = std::get_if<std::int64_t>(&v)) return std::to_string(*i);
    if (auto* d = std::get_if<double>(&v)) { char b[64]; std::snprintf(b, sizeof b, "%.10g", *d); return b; }
    if (auto* s = std::get_if<std::string>(&v)) return csv_field(*s);
    return "NULL";
}

std::vector<std::string> split(const std::string& s) {
    std::vector<std::string> parts(1);
    for (char c : s)
        if (c == ',') parts.emplace_back();
        else parts.back() += c;
    return parts;
}

template <class T>
bool parse_all(const std::string& s, T& out) {
    auto [p, ec] = std::from_chars(s.data(), s.data() + s.size(), out);
    return !s.empty() && ec == std::errc() && p == s.data() + s.size();
}

// The literal takes its type from the column, so `--where code eq 007` works on a text column.
Predicate condition(const Reader& r, const std::string& column, const std::string& op, const std::string& value) {
    static const std::pair<const char*, CmpOp> ops[] = {{"eq", CmpOp::Eq}, {"ne", CmpOp::Ne}, {"lt", CmpOp::Lt},
                                                        {"le", CmpOp::Le}, {"gt", CmpOp::Gt}, {"ge", CmpOp::Ge}};
    const auto it = std::find_if(std::begin(ops), std::end(ops), [&](const auto& o) { return op == o.first; });
    if (it == std::end(ops)) throw Error("unknown operator: " + op);
    const int c = r.find(column);
    if (c < 0) throw Error("no such column: " + column);
    Value literal = value;
    if (r.meta().columns[static_cast<std::size_t>(c)].type != Type::String) {
        std::int64_t i;
        double d;
        if (parse_all(value, i)) literal = i;
        else if (parse_all(value, d)) literal = d;
        else throw Error("not a number: " + value);
    }
    return Predicate::compare(column, it->second, std::move(literal));
}

struct Engine {
    bool row = false;
    unsigned threads = 0;   // 0: let the engine choose
    bool skip = true;

    // Handles --engine and --threads; returns false for any other option.
    bool option(const std::string& name, const std::function<const std::string&()>& value) {
        if (name == "--no-skip") {
            skip = false;
        } else if (name == "--engine") {
            const std::string& v = value();
            if (v != "row" && v != "vector") throw Error("--engine must be row or vector");
            row = v == "row";
        } else if (name == "--threads") {
            const std::string& v = value();
            auto [p, ec] = std::from_chars(v.data(), v.data() + v.size(), threads);
            if (ec != std::errc() || p != v.data() + v.size() || threads < 1 || threads > 256)
                throw Error("--threads needs a number from 1 to 256");
        } else {
            return false;
        }
        return true;
    }

    Result run(Reader& r, Query q) const {
        q.skip_chunks = skip;
        if (row) return run_row(r, q);
        return threads ? run_vector(r, q, threads) : run_vector(r, q);
    }
};

int run_and_print(Reader& r, const Query& q, const Engine& engine) {
    const auto start = std::chrono::steady_clock::now();
    const Result res = engine.run(r, q);
    const std::chrono::duration<double, std::milli> took = std::chrono::steady_clock::now() - start;
    for (std::size_t c = 0; c < res.names.size(); ++c) std::cout << (c ? "," : "") << csv_field(res.names[c]);
    std::cout << '\n';
    for (const auto& row : res.rows) {
        for (std::size_t c = 0; c < row.size(); ++c) std::cout << (c ? "," : "") << text(row[c]);
        std::cout << '\n';
    }
    std::cerr << res.rows.size() << " row(s), " << r.bytes_read() << " bytes of column data read, " << took.count() << " ms\n";
    return 0;
}

int cmd_query(const std::string& path, const std::vector<std::string>& args) {
    Reader r(path);
    Query q;
    Engine engine;
    std::vector<Predicate> where;
    for (std::size_t i = 0; i < args.size(); ++i) {
        const std::string& opt = args[i];
        auto value = [&]() -> const std::string& {
            if (++i >= args.size()) throw Error("missing value for " + opt);
            return args[i];
        };
        if (opt == "--select") {
            q.select = split(value());
        } else if (opt == "--agg") {
            static const std::pair<const char*, AggFn> fns[] = {
                {"count", AggFn::Count}, {"sum", AggFn::Sum}, {"min", AggFn::Min}, {"max", AggFn::Max}, {"avg", AggFn::Avg}};
            for (const auto& spec : split(value())) {
                const auto colon = spec.find(':');
                const std::string name = spec.substr(0, colon);
                const auto it = std::find_if(std::begin(fns), std::end(fns), [&](const auto& f) { return name == f.first; });
                if (it == std::end(fns)) throw Error("unknown aggregate: " + name);
                q.aggregates.push_back({it->second, colon == std::string::npos ? "" : spec.substr(colon + 1)});
            }
        } else if (opt == "--where") {
            const std::string column = value(), op = value();
            where.push_back(condition(r, column, op, value()));
        } else if (opt == "--limit") {
            std::uint64_t n;
            if (!parse_all(value(), n)) throw Error("--limit needs a whole number");
            q.limit = n;
        } else if (!engine.option(opt, value)) {
            throw Error("unknown option: " + opt);
        }
    }
    if (!where.empty()) q.where = Predicate::all_of(std::move(where));

    return run_and_print(r, q, engine);
}

int cmd_sql(const std::string& path, const std::string& sql, const std::vector<std::string>& args) {
    Engine engine;
    for (std::size_t i = 0; i < args.size(); ++i) {
        const std::string& opt = args[i];
        auto value = [&]() -> const std::string& {
            if (++i >= args.size()) throw Error("missing value for " + opt);
            return args[i];
        };
        if (!engine.option(opt, value)) throw Error("unknown option: " + opt);
    }
    Reader r(path);
    return run_and_print(r, parse_sql(sql), engine);
}

}  // namespace

int main(int argc, char** argv) {
    try {
        if (argc >= 4 && std::string(argv[1]) == "import") {
            if (argc > 5 || (argc == 5 && std::string(argv[4]) != "--plain")) throw Error("unknown option for import");
            return cmd_import(argv[2], argv[3], argc == 4);
        }
        if (argc >= 3 && std::string(argv[1]) == "info") return cmd_info(argv[2]);
        if (argc >= 3 && std::string(argv[1]) == "head")
            return cmd_head(argv[2], argc >= 4 ? std::stoul(argv[3]) : 10);
        if (argc >= 4 && std::string(argv[1]) == "sql") return cmd_sql(argv[2], argv[3], {argv + 4, argv + argc});
        if (argc >= 3 && std::string(argv[1]) == "query") return cmd_query(argv[2], {argv + 3, argv + argc});
        usage();
        return 2;
    } catch (const std::exception& e) {
        std::cerr << "error: " << e.what() << '\n';
        return 1;
    }
}
