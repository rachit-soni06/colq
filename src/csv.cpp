#include <charconv>
#include <fstream>
#include <iterator>

#include "colq/storage.hpp"

namespace colq {
namespace {

// Splits CSV text into rows of fields. Handles quotes ("" is an escaped quote), commas and newlines inside quotes,
// CRLF line endings and a UTF-8 byte-order mark. Blank lines are skipped.
std::vector<std::vector<std::string>> parse_rows(const std::string& s) {
    std::vector<std::vector<std::string>> rows;
    std::vector<std::string> row;
    std::string field;
    bool in_quotes = false, field_started = false;
    std::size_t i = (s.size() >= 3 && s.compare(0, 3, "\xEF\xBB\xBF") == 0) ? 3 : 0;

    auto end_field = [&] {
        row.push_back(std::move(field));
        field.clear();
        field_started = false;
    };
    auto end_row = [&] {
        end_field();
        if (!(row.size() == 1 && row[0].empty())) rows.push_back(std::move(row));   // skip blank lines
        row.clear();
    };

    for (; i < s.size(); ++i) {
        char c = s[i];
        if (in_quotes) {
            if (c == '"') {
                if (i + 1 < s.size() && s[i + 1] == '"') { field += '"'; ++i; }
                else in_quotes = false;
            } else {
                field += c;
            }
        } else if (c == '"' && !field_started) {
            in_quotes = true;
            field_started = true;
        } else if (c == ',') {
            end_field();
        } else if (c == '\n') {
            end_row();
        } else if (c == '\r') {
            if (i + 1 < s.size() && s[i + 1] == '\n') ++i;
            end_row();
        } else {
            field += c;
            field_started = true;
        }
    }
    if (in_quotes) throw Error("CSV ends inside a quoted field");
    if (field_started || !field.empty() || !row.empty()) end_row();
    return rows;
}

bool parse_int(const std::string& s, std::int64_t& out) {
    if (s.empty()) return false;
    auto [p, ec] = std::from_chars(s.data(), s.data() + s.size(), out);
    return ec == std::errc() && p == s.data() + s.size();
}

bool parse_double(const std::string& s, double& out) {
    if (s.empty()) return false;
    for (char c : s)                                         // keep "nan", "inf", "infinity" as text
        if (!(c >= '0' && c <= '9') && c != '-' && c != '+' && c != '.' && c != 'e' && c != 'E') return false;
    auto [p, ec] = std::from_chars(s.data(), s.data() + s.size(), out);   // rejects a leading '+', like parse_int
    return ec == std::errc() && p == s.data() + s.size();
}

}  // namespace

Table read_csv(const std::string& path) {
    std::ifstream in(path, std::ios::binary);
    if (!in) throw Error("cannot open: " + path);
    std::string text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    auto rows = parse_rows(text);
    if (rows.empty()) throw Error("CSV is empty: " + path);

    const auto& header = rows[0];
    const std::size_t ncols = header.size();
    for (std::size_t r = 1; r < rows.size(); ++r)
        if (rows[r].size() != ncols)
            throw Error("CSV row " + std::to_string(r + 1) + " has " + std::to_string(rows[r].size()) +
                        " fields, expected " + std::to_string(ncols));

    Table t;
    t.columns.resize(ncols);
    for (std::size_t c = 0; c < ncols; ++c) {
        Column& col = t.columns[c];
        col.name = header[c];

        bool all_int = true, all_double = true;
        std::int64_t iv;
        double dv;
        for (std::size_t r = 1; r < rows.size() && (all_int || all_double); ++r) {
            const std::string& cell = rows[r][c];
            if (all_int && !parse_int(cell, iv)) all_int = false;
            if (all_double && !parse_double(cell, dv)) all_double = false;
        }
        const std::size_t n = rows.size() - 1;
        if (all_int && n > 0) {
            col.type = Type::Int64;
            col.ints.reserve(n);
            for (std::size_t r = 1; r < rows.size(); ++r) { parse_int(rows[r][c], iv); col.ints.push_back(iv); }
        } else if (all_double && n > 0) {
            col.type = Type::Double;
            col.doubles.reserve(n);
            for (std::size_t r = 1; r < rows.size(); ++r) { parse_double(rows[r][c], dv); col.doubles.push_back(dv); }
        } else {
            col.type = Type::String;
            col.strings.reserve(n);
            for (std::size_t r = 1; r < rows.size(); ++r) col.strings.push_back(std::move(rows[r][c]));
        }
    }
    return t;
}

}  // namespace colq
