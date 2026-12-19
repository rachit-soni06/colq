#include <cstring>
#include <iterator>

#include "colq/storage.hpp"

namespace colq {

Reader::Reader(const std::string& path) : in_(path, std::ios::binary) {
    if (!in_) throw Error("cannot open: " + path);
    in_.seekg(0, std::ios::end);
    const std::uint64_t size = static_cast<std::uint64_t>(in_.tellg());
    if (size < kTrailerBytes) throw Error("not a colq file (too small): " + path);

    char trailer[kTrailerBytes];
    in_.seekg(static_cast<std::streamoff>(size - kTrailerBytes));
    in_.read(trailer, kTrailerBytes);
    if (!in_ || std::memcmp(trailer + 16, kMagic, 8) != 0) throw Error("not a colq file (bad magic): " + path);

    std::uint64_t footer_offset, footer_sum;
    std::memcpy(&footer_offset, trailer, 8);
    std::memcpy(&footer_sum, trailer + 8, 8);
    if (footer_offset > size - kTrailerBytes) throw Error("corrupt trailer: footer offset out of range");

    std::string footer(size - kTrailerBytes - footer_offset, '\0');
    in_.seekg(static_cast<std::streamoff>(footer_offset));
    in_.read(footer.data(), static_cast<std::streamsize>(footer.size()));
    if (!in_) throw Error("cannot read footer");
    if (checksum64(footer.data(), footer.size()) != footer_sum) throw Error("footer checksum mismatch (corrupt file)");
    meta_ = parse_footer(footer.data(), footer.size());

    for (const auto& c : meta_.columns)           // every chunk must lie inside the data area
        for (const auto& ch : c.chunks)
            if (ch.offset > footer_offset || ch.bytes > footer_offset - ch.offset)
                throw Error("corrupt footer: chunk lies outside the data area");
}

int Reader::find(const std::string& name) const {
    for (std::size_t i = 0; i < meta_.columns.size(); ++i)
        if (meta_.columns[i].name == name) return static_cast<int>(i);
    return -1;
}

Column Reader::read_chunk(int column, std::size_t chunk) {
    if (column < 0 || static_cast<std::size_t>(column) >= meta_.columns.size()) throw Error("no such column");
    const auto& cm = meta_.columns[static_cast<std::size_t>(column)];
    if (chunk >= cm.chunks.size()) throw Error("no such chunk");
    const ChunkMeta& ch = cm.chunks[chunk];

    std::string payload(ch.bytes, '\0');
    {
        const std::lock_guard lock(file_);
        in_.clear();
        in_.seekg(static_cast<std::streamoff>(ch.offset));
        in_.read(payload.data(), static_cast<std::streamsize>(payload.size()));
        if (!in_) throw Error("cannot read chunk of column '" + cm.name + "'");
        bytes_read_ += ch.bytes;
    }
    if (checksum64(payload.data(), payload.size()) != ch.checksum)
        throw Error("checksum mismatch in column '" + cm.name + "' (corrupt file)");

    Column out;
    out.name = cm.name;
    out.type = cm.type;
    decode_chunk(cm.type, payload.data(), payload.size(), ch.rows, out);
    return out;
}

Column Reader::read_column(int column) {
    if (column < 0 || static_cast<std::size_t>(column) >= meta_.columns.size()) throw Error("no such column");
    const auto& cm = meta_.columns[static_cast<std::size_t>(column)];
    Column all;
    all.name = cm.name;
    all.type = cm.type;
    for (std::size_t i = 0; i < cm.chunks.size(); ++i) {
        Column part = read_chunk(column, i);
        switch (cm.type) {
            case Type::Int64: all.ints.insert(all.ints.end(), part.ints.begin(), part.ints.end()); break;
            case Type::Double: all.doubles.insert(all.doubles.end(), part.doubles.begin(), part.doubles.end()); break;
            case Type::String:
                all.strings.insert(all.strings.end(), std::make_move_iterator(part.strings.begin()),
                                   std::make_move_iterator(part.strings.end()));
                break;
        }
    }
    return all;
}

}  // namespace colq
