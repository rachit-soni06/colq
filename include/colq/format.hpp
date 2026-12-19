#pragma once
// On-disk layout (all integers little-endian, which is what x86 and ARM-in-LE-mode give us):
//
//   [chunk bytes ...]            column chunks, written column by column
//   [footer]                     schema + where every chunk lives + min/max per chunk
//   [trailer, 24 bytes]          u64 footer_offset | u64 footer_checksum | 8-byte magic "COLQ0002"
//
// A reader looks at the trailer first, loads the footer, then reads only the chunks of the columns a query
// needs. That is the whole point of a columnar file: a query on 2 of 20 columns touches ~10% of the bytes.
//
// Chunk payload: one byte naming the encoding, then
//   int64  plain      : rows * 8 bytes
//          packed     : i64 minimum | u8 width (0,1,2,4) | rows * width bytes of (value - minimum)
//   double plain      : rows * 8 bytes
//   string plain      : rows * u32 lengths, then all string bytes back to back
//          dictionary : u32 n | n * u32 lengths | their bytes | u8 width (1,2,4) | rows * width-byte indexes
// The writer picks whichever is smaller.
#include <cstdint>
#include <string>
#include <vector>

#include "colq/types.hpp"

namespace colq {

inline constexpr char kMagic[9] = "COLQ0002";
inline constexpr std::uint32_t kVersion = 2;
inline constexpr std::uint32_t kDefaultChunkRows = 65536;
inline constexpr std::size_t kTrailerBytes = 24;

struct ChunkMeta {
    std::uint64_t offset = 0;
    std::uint64_t bytes = 0;
    std::uint32_t rows = 0;
    std::uint64_t checksum = 0;
    // "Zone map": lets a query skip a whole chunk when its filter cannot match. Unused for strings.
    // A double chunk containing NaN is recorded as -inf..inf.
    std::int64_t min_i = 0, max_i = 0;
    double min_d = 0, max_d = 0;
};

struct ColumnMeta {
    std::string name;
    Type type = Type::Int64;
    std::vector<ChunkMeta> chunks;
};

struct FileMeta {
    std::uint64_t total_rows = 0;
    std::uint32_t chunk_rows = kDefaultChunkRows;
    std::vector<ColumnMeta> columns;
};

std::uint64_t checksum64(const char* data, std::size_t n);  // XXH64, seed 0

// Encode rows [begin, end) of a column into a chunk payload and fill in its zone map.
std::string encode_chunk(const Column& col, std::size_t begin, std::size_t end, ChunkMeta& meta, bool compress = true);
// Decode a payload and append its values to `out`. Throws colq::Error if the bytes are inconsistent.
void decode_chunk(Type type, const char* data, std::size_t n, std::uint32_t rows, Column& out);

std::string serialize_footer(const FileMeta& meta);
FileMeta parse_footer(const char* data, std::size_t n);

}  // namespace colq
