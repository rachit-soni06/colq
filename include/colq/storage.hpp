#pragma once
#include <cstdint>
#include <fstream>
#include <mutex>
#include <string>

#include "colq/format.hpp"
#include "colq/types.hpp"

namespace colq {

// Write a whole table to a .colq file.
void write_table(const std::string& path, const Table& table, std::uint32_t chunk_rows = kDefaultChunkRows,
                 bool compress = true);

// Parse a CSV file (header row required). Column types are inferred: int64, else double, else string.
// Empty cells are not NULL: a column with any empty cell becomes a string column. (No NULL support yet.)
Table read_csv(const std::string& path);

class Reader {
public:
    explicit Reader(const std::string& path);

    const FileMeta& meta() const { return meta_; }
    int find(const std::string& name) const;

    Column read_chunk(int column, std::size_t chunk);   // checks the checksum; safe to call from several threads
    Column read_column(int column);                      // all chunks of one column, concatenated

    // How many bytes of chunk data were actually read from disk: shows what a column-only read saves.
    std::uint64_t bytes_read() const { return bytes_read_; }

private:
    std::mutex file_;   // guards in_ and bytes_read_
    std::ifstream in_;
    FileMeta meta_;
    std::uint64_t bytes_read_ = 0;
};

}  // namespace colq
