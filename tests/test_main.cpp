#include <cmath>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iostream>
#include <limits>

#include "colq/storage.hpp"
#include "harness.hpp"

using namespace colq;

static void write_text(const std::string& path, const std::string& text) {
    std::ofstream(path, std::ios::binary) << text;
}
static std::string read_bytes(const std::string& path) {
    std::ifstream in(path, std::ios::binary);
    return {std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
}

static Table sample(std::size_t rows) {
    Table t;
    t.columns.resize(3);
    t.columns[0].name = "id";     t.columns[0].type = Type::Int64;
    t.columns[1].name = "score";  t.columns[1].type = Type::Double;
    t.columns[2].name = "label";  t.columns[2].type = Type::String;
    for (std::size_t i = 0; i < rows; ++i) {
        t.columns[0].ints.push_back(static_cast<std::int64_t>(i) * 3 - 20);
        t.columns[1].doubles.push_back(static_cast<double>(i) / 4.0 - 1.5);
        t.columns[2].strings.push_back(i % 5 == 0 ? "" : "row-" + std::to_string(i) + (i % 7 == 0 ? " caf\xC3\xA9, \"x\"" : ""));
    }
    return t;
}

TEST(roundtrip_across_many_chunks) {
    TempFile f("roundtrip.colq");
    Table t = sample(50);
    write_table(f.path, t, 7);                       // 50 rows in chunks of 7 -> 8 chunks per column
    Reader r(f.path);
    CHECK(r.meta().total_rows == 50);
    CHECK(r.meta().columns.size() == 3);
    CHECK(r.meta().columns[0].chunks.size() == 8);
    CHECK(r.meta().columns[0].chunks.back().rows == 1);
    CHECK(r.read_column(0).ints == t.columns[0].ints);
    CHECK(r.read_column(1).doubles == t.columns[1].doubles);
    CHECK(r.read_column(2).strings == t.columns[2].strings);
    CHECK(r.find("score") == 1 && r.find("nope") == -1);
}

TEST(extreme_values_survive) {
    TempFile f("extreme.colq");
    Table t;
    t.columns.resize(2);
    t.columns[0].name = "i"; t.columns[0].type = Type::Int64;
    t.columns[0].ints = {std::numeric_limits<std::int64_t>::min(), 0, std::numeric_limits<std::int64_t>::max()};
    t.columns[1].name = "d"; t.columns[1].type = Type::Double;
    t.columns[1].doubles = {-0.0, 1e-308, 1.7976931348623157e308};
    write_table(f.path, t);
    Reader r(f.path);
    CHECK(r.read_column(0).ints == t.columns[0].ints);
    Column d = r.read_column(1);
    CHECK(d.doubles == t.columns[1].doubles && std::signbit(d.doubles[0]));
}

TEST(empty_table_roundtrips) {
    TempFile f("empty.colq");
    Table t = sample(0);
    write_table(f.path, t);
    Reader r(f.path);
    CHECK(r.meta().total_rows == 0);
    CHECK(r.read_column(0).size() == 0 && r.read_column(2).size() == 0);
}

TEST(zone_maps_record_min_and_max_per_chunk) {
    TempFile f("zones.colq");
    Table t = sample(20);
    write_table(f.path, t, 10);
    Reader r(f.path);
    const auto& c = r.meta().columns[0].chunks;      // ids: -20, -17, ..., 37
    CHECK(c.size() == 2);
    CHECK(c[0].min_i == -20 && c[0].max_i == 7);
    CHECK(c[1].min_i == 10 && c[1].max_i == 37);
    const auto& d = r.meta().columns[1].chunks;
    CHECK(d[0].min_d == -1.5 && d[1].max_d == 3.25);
}

TEST(checksum_matches_xxh64) {                                   // values from the official xxhsum tool
    CHECK(checksum64("", 0) == 0xEF46DB3751D8E999ull);
    CHECK(checksum64("abc", 3) == 0x44BC2CF5AD770999ull);
    std::string s;
    for (int i = 0; i < 101; ++i) s += static_cast<char>('a' + i % 26);
    CHECK(checksum64(s.data(), s.size()) == 0xa4b6a0a94b98ab61ull);
}

TEST(every_encoding_roundtrips) {
    TempFile f("encodings.colq");
    const auto lo = std::numeric_limits<std::int64_t>::min(), hi = std::numeric_limits<std::int64_t>::max();
    Table t;
    t.columns = {{"constant", Type::Int64, {}, {}, {}}, {"byte", Type::Int64, {}, {}, {}}, {"short", Type::Int64, {}, {}, {}},
                 {"int", Type::Int64, {}, {}, {}},      {"wide", Type::Int64, {}, {}, {}}, {"edge", Type::Int64, {}, {}, {}},
                 {"repeats", Type::String, {}, {}, {}}, {"unique", Type::String, {}, {}, {}},
                 {"many", Type::String, {}, {}, {}}};
    for (std::int64_t i = 0; i < 2000; ++i) {
        t.columns[0].ints.push_back(-7);
        t.columns[1].ints.push_back(-100 + i % 256);
        t.columns[2].ints.push_back(i * 30);
        t.columns[3].ints.push_back(i * 100000);
        t.columns[4].ints.push_back(i % 2 ? lo : hi);
        t.columns[5].ints.push_back(hi - i % 3);                 // packed next to the top of the range
        t.columns[6].strings.push_back(i % 3 ? "a fairly long repeated value" : "");
        t.columns[7].strings.push_back(std::to_string(i));
        t.columns[8].strings.push_back("word-number-" + std::to_string(i % 300));   // needs 2-byte indexes
    }
    write_table(f.path, t);
    Reader r(f.path);
    for (int c = 0; c < 6; ++c) CHECK(r.read_column(c).ints == t.columns[static_cast<std::size_t>(c)].ints);
    for (int c = 6; c < 9; ++c) CHECK(r.read_column(c).strings == t.columns[static_cast<std::size_t>(c)].strings);
    CHECK(r.meta().columns[0].chunks[0].bytes == 1 + 8 + 1);
    CHECK(r.meta().columns[1].chunks[0].bytes == 1 + 8 + 1 + 2000);
    CHECK(r.meta().columns[6].chunks[0].bytes < 2100);
}

TEST(damaged_payloads_with_valid_checksums_are_rejected) {
    const Column strings{"s", Type::String, {}, {}, {"aa", "aa", "aa", "aa", "aa", "aa"}};
    const Column ints{"i", Type::Int64, {1, 2, 3}, {}, {}};
    for (const Column* col : {&strings, &ints}) {
        ChunkMeta meta;
        const std::string good = encode_chunk(*col, 0, col->size(), meta);
        Column out;
        for (std::size_t keep = 0; keep < good.size(); ++keep)   // every truncation
            CHECK_THROWS(decode_chunk(col->type, good.data(), keep, meta.rows, out));
        std::string bad = good;
        bad[0] = 9;
        CHECK_THROWS(decode_chunk(col->type, bad.data(), bad.size(), meta.rows, out));
        if (col == &strings) {
            bad = good;
            bad.back() = 5;                                      // index past the dictionary
            CHECK_THROWS(decode_chunk(col->type, bad.data(), bad.size(), meta.rows, out));
        }
    }
}

TEST(reading_one_column_touches_only_that_column) {
    TempFile f("selective.colq");
    write_table(f.path, sample(1000), 100);
    Reader all(f.path), one(f.path);
    for (int c = 0; c < 3; ++c) all.read_column(c);
    one.read_column(0);
    CHECK(one.bytes_read() == 10 * (1 + 8 + 1 + 100 * 2));    // 10 packed chunks, each spanning < 65536
    CHECK(one.bytes_read() < all.bytes_read() / 2);
}

TEST(mismatched_column_lengths_are_rejected) {
    TempFile f("ragged.colq");
    Table t = sample(5);
    t.columns[1].doubles.pop_back();
    CHECK_THROWS(write_table(f.path, t));
}

TEST(csv_types_are_inferred) {
    TempFile f("types.csv");
    write_text(f.path, "a,b,c,d,e\n1,1.5,x,-7,nan\n2,2,y,+8,inf\n3,-1e3,z,9,3\n");
    Table t = read_csv(f.path);
    CHECK(t.rows() == 3);
    CHECK(t.columns[0].type == Type::Int64);
    CHECK(t.columns[1].type == Type::Double);      // "2" is fine inside a double column
    CHECK(t.columns[2].type == Type::String);
    CHECK(t.columns[3].type == Type::String);      // "+8" is not strict int64: stays text rather than guessing
    CHECK(t.columns[4].type == Type::String);      // "nan"/"inf" stay text
    CHECK(t.columns[1].doubles[2] == -1000.0);
}

TEST(csv_quotes_newlines_crlf_bom_and_blank_lines) {
    TempFile f("quotes.csv");
    write_text(f.path, std::string("\xEF\xBB\xBF") + "name,note\r\n\"Smith, J\",\"said \"\"hi\"\"\"\r\n\r\n\"two\nlines\",plain\r\n");
    Table t = read_csv(f.path);
    CHECK(t.columns[0].name == "name");              // the BOM must not end up in the first header
    CHECK(t.rows() == 2);
    CHECK(t.columns[0].strings[0] == "Smith, J");
    CHECK(t.columns[1].strings[0] == "said \"hi\"");
    CHECK(t.columns[0].strings[1] == "two\nlines");
}

TEST(csv_empty_cell_makes_a_string_column) {
    TempFile f("empty_cell.csv");
    write_text(f.path, "a,b\n1,2\n,3\n");
    Table t = read_csv(f.path);
    CHECK(t.columns[0].type == Type::String && t.columns[0].strings[1].empty());
    CHECK(t.columns[1].type == Type::Int64);
}

TEST(csv_errors) {
    TempFile f("bad.csv");
    write_text(f.path, "a,b\n1,2\n3\n");
    CHECK_THROWS(read_csv(f.path));                  // ragged row
    write_text(f.path, "a,b\n1,\"unterminated\n");
    CHECK_THROWS(read_csv(f.path));
    write_text(f.path, "");
    CHECK_THROWS(read_csv(f.path));
    CHECK_THROWS(read_csv(f.path + ".missing"));
}

TEST(csv_to_colq_and_back) {
    TempFile csv("pipeline.csv"), col("pipeline.colq");
    write_text(csv.path, "team,runs,rate\nIndia,180,9.0\nAustralia,150,7.5\n");
    write_table(col.path, read_csv(csv.path));
    Reader r(col.path);
    CHECK(r.read_column(0).strings == (std::vector<std::string>{"India", "Australia"}));
    CHECK(r.read_column(1).ints == (std::vector<std::int64_t>{180, 150}));
    CHECK(r.read_column(2).doubles == (std::vector<double>{9.0, 7.5}));
}

TEST(corruption_is_detected) {
    TempFile f("corrupt.colq"), g("corrupt2.colq");
    write_table(f.path, sample(100), 25);
    const std::string good = read_bytes(f.path);

    {   // a flipped byte inside a data chunk
        std::string bad = good;
        bad[10] ^= 0x40;
        write_text(g.path, bad);
        Reader r(g.path);                            // the footer is fine, so opening works...
        CHECK_THROWS(r.read_column(0));              // ...but the chunk checksum catches it
    }
    {   // a flipped byte inside the footer
        std::string bad = good;
        bad[bad.size() - kTrailerBytes - 5] ^= 0x01;
        write_text(g.path, bad);
        CHECK_THROWS(Reader(g.path));
    }
    {   // truncated file (lost the trailer)
        write_text(g.path, good.substr(0, good.size() - 10));
        CHECK_THROWS(Reader(g.path));
    }
    {   // not a colq file at all
        write_text(g.path, std::string(200, 'x'));
        CHECK_THROWS(Reader(g.path));
        write_text(g.path, "tiny");
        CHECK_THROWS(Reader(g.path));
    }
    {   // a trailer pointing outside the file
        std::string bad = good;
        std::uint64_t huge = 1ull << 60;
        std::memcpy(&bad[bad.size() - kTrailerBytes], &huge, 8);
        write_text(g.path, bad);
        CHECK_THROWS(Reader(g.path));
    }
}
