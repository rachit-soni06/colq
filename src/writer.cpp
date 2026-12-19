#include <algorithm>
#include <cstring>
#include <fstream>

#include "colq/storage.hpp"

namespace colq {

void write_table(const std::string& path, const Table& table, std::uint32_t chunk_rows, bool compress) {
    if (chunk_rows == 0) throw Error("chunk_rows must be positive");
    const std::size_t rows = table.rows();
    for (const auto& c : table.columns)
        if (c.size() != rows) throw Error("column '" + c.name + "' has a different length from the others");

    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    if (!out) throw Error("cannot open for writing: " + path);

    FileMeta meta;
    meta.total_rows = rows;
    meta.chunk_rows = chunk_rows;
    std::uint64_t offset = 0;
    for (const auto& col : table.columns) {
        ColumnMeta cm;
        cm.name = col.name;
        cm.type = col.type;
        for (std::size_t begin = 0; begin < rows; begin += chunk_rows) {
            std::size_t end = std::min<std::size_t>(rows, begin + chunk_rows);
            ChunkMeta ch;
            std::string payload = encode_chunk(col, begin, end, ch, compress);
            ch.offset = offset;
            out.write(payload.data(), static_cast<std::streamsize>(payload.size()));
            offset += payload.size();
            cm.chunks.push_back(ch);
        }
        meta.columns.push_back(std::move(cm));
    }

    std::string footer = serialize_footer(meta);
    out.write(footer.data(), static_cast<std::streamsize>(footer.size()));

    char trailer[kTrailerBytes];
    std::uint64_t footer_offset = offset;
    std::uint64_t footer_sum = checksum64(footer.data(), footer.size());
    std::memcpy(trailer, &footer_offset, 8);
    std::memcpy(trailer + 8, &footer_sum, 8);
    std::memcpy(trailer + 16, kMagic, 8);
    out.write(trailer, kTrailerBytes);

    out.flush();
    if (!out) throw Error("write failed: " + path);
}

}  // namespace colq
