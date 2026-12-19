#pragma once
#include <cstddef>
#include <cstdint>
#include <stdexcept>
#include <string>
#include <vector>

namespace colq {

enum class Type : std::uint8_t { Int64 = 0, Double = 1, String = 2 };

const char* type_name(Type t);

// One column held in memory. Only the vector matching `type` is used.
struct Column {
    std::string name;
    Type type = Type::Int64;
    std::vector<std::int64_t> ints;
    std::vector<double> doubles;
    std::vector<std::string> strings;

    std::size_t size() const;
};

struct Table {
    std::vector<Column> columns;

    std::size_t rows() const { return columns.empty() ? 0 : columns[0].size(); }
    // Index of the column with this name, or -1.
    int find(const std::string& name) const;
};

struct Error : std::runtime_error {
    using std::runtime_error::runtime_error;
};

}  // namespace colq
