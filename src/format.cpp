#include "colq/format.hpp"

#include <algorithm>
#include <cstring>

namespace colq {

const char* type_name(Type t) {
    switch (t) {
        case Type::Int64: return "int64";
        case Type::Double: return "double";
        case Type::String: return "string";
    }
    return "?";
}

std::size_t Column::size() const {
    switch (type) {
        case Type::Int64: return ints.size();
        case Type::Double: return doubles.size();
        case Type::String: return strings.size();
    }
    return 0;
}

int Table::find(const std::string& name) const {
    for (std::size_t i = 0; i < columns.size(); ++i)
        if (columns[i].name == name) return static_cast<int>(i);
    return -1;
}

std::uint64_t checksum64(const char* data, std::size_t n) {
    std::uint64_t h = 1469598103934665603ull;
    for (std::size_t i = 0; i < n; ++i) {
        h ^= static_cast<unsigned char>(data[i]);
        h *= 1099511628211ull;
    }
    return h;
}

namespace {

struct ByteWriter {
    std::string buf;
    template <class T>
    void put(T v) { buf.append(reinterpret_cast<const char*>(&v), sizeof v); }
    void put_str(const std::string& s) {
        put<std::uint32_t>(static_cast<std::uint32_t>(s.size()));
        buf += s;
    }
};

struct ByteReader {
    const char* p;
    std::size_t n;
    std::size_t pos = 0;
    void need(std::size_t k) const {
        if (k > n - pos) throw Error("file is truncated or corrupt (read past end)");
    }
    template <class T>
    T get() {
        need(sizeof(T));
        T v;
        std::memcpy(&v, p + pos, sizeof v);
        pos += sizeof v;
        return v;
    }
    std::string get_str() {
        auto len = get<std::uint32_t>();
        need(len);
        std::string s(p + pos, len);
        pos += len;
        return s;
    }
};

}  // namespace

std::string encode_chunk(const Column& col, std::size_t begin, std::size_t end, ChunkMeta& meta) {
    meta.rows = static_cast<std::uint32_t>(end - begin);
    std::string out;
    switch (col.type) {
        case Type::Int64: {
            out.resize((end - begin) * 8);
            if (end > begin) {
                std::memcpy(out.data(), col.ints.data() + begin, out.size());
                auto [lo, hi] = std::minmax_element(col.ints.begin() + begin, col.ints.begin() + end);
                meta.min_i = *lo;
                meta.max_i = *hi;
            }
            break;
        }
        case Type::Double: {
            out.resize((end - begin) * 8);
            if (end > begin) {
                std::memcpy(out.data(), col.doubles.data() + begin, out.size());
                auto [lo, hi] = std::minmax_element(col.doubles.begin() + begin, col.doubles.begin() + end);
                meta.min_d = *lo;
                meta.max_d = *hi;
            }
            break;
        }
        case Type::String: {
            ByteWriter w;
            for (std::size_t i = begin; i < end; ++i)
                w.put<std::uint32_t>(static_cast<std::uint32_t>(col.strings[i].size()));
            for (std::size_t i = begin; i < end; ++i) w.buf += col.strings[i];
            out = std::move(w.buf);
            break;
        }
    }
    meta.bytes = out.size();
    meta.checksum = checksum64(out.data(), out.size());
    return out;
}

void decode_chunk(Type type, const char* data, std::size_t n, std::uint32_t rows, Column& out) {
    switch (type) {
        case Type::Int64: {
            if (n != static_cast<std::size_t>(rows) * 8) throw Error("int64 chunk has the wrong size");
            std::size_t at = out.ints.size();
            out.ints.resize(at + rows);
            if (rows) std::memcpy(out.ints.data() + at, data, n);
            break;
        }
        case Type::Double: {
            if (n != static_cast<std::size_t>(rows) * 8) throw Error("double chunk has the wrong size");
            std::size_t at = out.doubles.size();
            out.doubles.resize(at + rows);
            if (rows) std::memcpy(out.doubles.data() + at, data, n);
            break;
        }
        case Type::String: {
            std::size_t header = static_cast<std::size_t>(rows) * 4;
            if (n < header) throw Error("string chunk is too small for its length table");
            std::size_t pos = header;
            out.strings.reserve(out.strings.size() + rows);
            for (std::uint32_t i = 0; i < rows; ++i) {
                std::uint32_t len;
                std::memcpy(&len, data + static_cast<std::size_t>(i) * 4, 4);
                if (len > n - pos) throw Error("string chunk lengths exceed the payload");
                out.strings.emplace_back(data + pos, len);
                pos += len;
            }
            if (pos != n) throw Error("string chunk has trailing bytes");
            break;
        }
    }
}

std::string serialize_footer(const FileMeta& meta) {
    ByteWriter w;
    w.put<std::uint32_t>(kVersion);
    w.put<std::uint32_t>(static_cast<std::uint32_t>(meta.columns.size()));
    w.put<std::uint64_t>(meta.total_rows);
    w.put<std::uint32_t>(meta.chunk_rows);
    for (const auto& c : meta.columns) {
        w.put_str(c.name);
        w.put<std::uint8_t>(static_cast<std::uint8_t>(c.type));
        w.put<std::uint32_t>(static_cast<std::uint32_t>(c.chunks.size()));
        for (const auto& ch : c.chunks) {
            w.put<std::uint64_t>(ch.offset);
            w.put<std::uint64_t>(ch.bytes);
            w.put<std::uint32_t>(ch.rows);
            w.put<std::uint64_t>(ch.checksum);
            w.put<std::int64_t>(ch.min_i);
            w.put<std::int64_t>(ch.max_i);
            w.put<double>(ch.min_d);
            w.put<double>(ch.max_d);
        }
    }
    return std::move(w.buf);
}

FileMeta parse_footer(const char* data, std::size_t n) {
    ByteReader r{data, n};
    if (r.get<std::uint32_t>() != kVersion) throw Error("unsupported file version");
    FileMeta m;
    auto ncols = r.get<std::uint32_t>();
    m.total_rows = r.get<std::uint64_t>();
    m.chunk_rows = r.get<std::uint32_t>();
    for (std::uint32_t i = 0; i < ncols; ++i) {
        ColumnMeta c;
        c.name = r.get_str();
        auto t = r.get<std::uint8_t>();
        if (t > static_cast<std::uint8_t>(Type::String)) throw Error("unknown column type in footer");
        c.type = static_cast<Type>(t);
        auto nchunks = r.get<std::uint32_t>();
        for (std::uint32_t j = 0; j < nchunks; ++j) {
            ChunkMeta ch;
            ch.offset = r.get<std::uint64_t>();
            ch.bytes = r.get<std::uint64_t>();
            ch.rows = r.get<std::uint32_t>();
            ch.checksum = r.get<std::uint64_t>();
            ch.min_i = r.get<std::int64_t>();
            ch.max_i = r.get<std::int64_t>();
            ch.min_d = r.get<double>();
            ch.max_d = r.get<double>();
            c.chunks.push_back(ch);
        }
        m.columns.push_back(std::move(c));
    }
    if (r.pos != n) throw Error("footer has trailing bytes");
    return m;
}

}  // namespace colq
