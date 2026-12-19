#include "colq/format.hpp"

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstring>
#include <limits>
#include <string_view>
#include <unordered_map>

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

// XXH64 (seed 0). It mixes 32 bytes per round; a byte-at-a-time hash was the largest cost of reading a chunk.
std::uint64_t checksum64(const char* data, std::size_t n) {
    constexpr std::uint64_t p1 = 11400714785074694791ull, p2 = 14029467366897019727ull, p3 = 1609587929392839161ull,
                            p4 = 9650029242287828579ull, p5 = 2870177450012600261ull;
    const auto load = [](const char* at, std::size_t k) {
        std::uint64_t v = 0;
        std::memcpy(&v, at, k);   // little-endian, like the rest of the format
        return v;
    };
    const auto round = [&](std::uint64_t acc, std::uint64_t v) { return std::rotl(acc + v * p2, 31) * p1; };

    const char* p = data;
    const char* const end = data + n;
    std::uint64_t h = p5;
    if (n >= 32) {
        std::uint64_t v1 = p1 + p2, v2 = p2, v3 = 0, v4 = 0 - p1;
        for (; end - p >= 32; p += 32) {
            v1 = round(v1, load(p, 8));
            v2 = round(v2, load(p + 8, 8));
            v3 = round(v3, load(p + 16, 8));
            v4 = round(v4, load(p + 24, 8));
        }
        h = std::rotl(v1, 1) + std::rotl(v2, 7) + std::rotl(v3, 12) + std::rotl(v4, 18);
        for (const std::uint64_t v : {v1, v2, v3, v4}) h = (h ^ round(0, v)) * p1 + p4;
    }
    h += n;
    for (; end - p >= 8; p += 8) h = std::rotl(h ^ round(0, load(p, 8)), 27) * p1 + p4;
    if (end - p >= 4) {
        h = std::rotl(h ^ (load(p, 4) * p1), 23) * p2 + p3;
        p += 4;
    }
    for (; p < end; ++p) h = std::rotl(h ^ (static_cast<unsigned char>(*p) * p5), 11) * p1;
    h = (h ^ (h >> 33)) * p2;
    h = (h ^ (h >> 29)) * p3;
    return h ^ (h >> 32);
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

enum : char { kPlain = 0, kPacked = 1, kDictionary = 1 };

// Bytes needed to store any number in [0, max].
int width_for(std::uint64_t max) { return max == 0 ? 0 : max <= 0xFF ? 1 : max <= 0xFFFF ? 2 : max <= 0xFFFFFFFF ? 4 : 8; }

template <class T>
void unpack(const char* data, std::uint32_t rows, std::uint64_t base, std::int64_t* out) {
    for (std::uint32_t i = 0; i < rows; ++i) {
        T delta;
        std::memcpy(&delta, data + static_cast<std::size_t>(i) * sizeof(T), sizeof(T));
        out[i] = static_cast<std::int64_t>(base + delta);   // unsigned arithmetic wraps back into range
    }
}

std::string plain_strings(const Column& col, std::size_t begin, std::size_t end) {
    ByteWriter w;
    w.put<char>(kPlain);
    for (std::size_t i = begin; i < end; ++i) w.put<std::uint32_t>(static_cast<std::uint32_t>(col.strings[i].size()));
    for (std::size_t i = begin; i < end; ++i) w.buf += col.strings[i];
    return std::move(w.buf);
}

std::string dictionary_strings(const Column& col, std::size_t begin, std::size_t end) {
    std::unordered_map<std::string_view, std::uint32_t> codes;
    std::vector<std::string_view> words;
    std::vector<std::uint32_t> indexes;
    for (std::size_t i = begin; i < end; ++i) {
        const auto [it, added] = codes.try_emplace(col.strings[i], static_cast<std::uint32_t>(words.size()));
        if (added) words.push_back(col.strings[i]);
        indexes.push_back(it->second);
    }
    ByteWriter w;
    w.put<char>(kDictionary);
    w.put<std::uint32_t>(static_cast<std::uint32_t>(words.size()));
    for (const auto word : words) w.put<std::uint32_t>(static_cast<std::uint32_t>(word.size()));
    for (const auto word : words) w.buf += word;
    const int width = std::max(1, width_for(words.empty() ? 0 : words.size() - 1));
    w.put<std::uint8_t>(static_cast<std::uint8_t>(width));
    for (const std::uint32_t code : indexes) w.buf.append(reinterpret_cast<const char*>(&code), static_cast<std::size_t>(width));
    return std::move(w.buf);
}

// One loop per index width, so that reading an index is a plain load rather than a variable-length copy.
template <class T>
void look_up(const char* at, std::uint32_t rows, const std::vector<std::string_view>& words, std::vector<std::string>& out) {
    for (std::uint32_t i = 0; i < rows; ++i) {
        T code;
        std::memcpy(&code, at + static_cast<std::size_t>(i) * sizeof(T), sizeof(T));
        if (code >= words.size()) throw Error("string chunk refers to a word that is not in its dictionary");
        out.emplace_back(words[code]);
    }
}

void decode_strings(const char* data, std::size_t n, std::uint32_t rows, bool dictionary, std::vector<std::string>& out) {
    ByteReader r{data, n};
    const std::uint32_t count = dictionary ? r.get<std::uint32_t>() : rows;
    r.need(static_cast<std::size_t>(count) * 4);   // checked before allocating anything of that size
    std::vector<std::uint32_t> lengths(count);
    for (auto& len : lengths) len = r.get<std::uint32_t>();

    std::vector<std::string_view> words;
    words.reserve(count);
    for (const std::uint32_t len : lengths) {
        r.need(len);
        words.emplace_back(data + r.pos, len);
        r.pos += len;
    }
    if (!dictionary) {
        out.reserve(out.size() + rows);
        for (const auto word : words) out.emplace_back(word);
    } else {
        const std::size_t width = r.get<std::uint8_t>();
        if (width != 1 && width != 2 && width != 4) throw Error("string chunk has a bad index width");
        r.need(static_cast<std::size_t>(rows) * width);
        out.reserve(out.size() + rows);
        const char* at = data + r.pos;
        if (width == 1) look_up<std::uint8_t>(at, rows, words, out);
        if (width == 2) look_up<std::uint16_t>(at, rows, words, out);
        if (width == 4) look_up<std::uint32_t>(at, rows, words, out);
        r.pos += static_cast<std::size_t>(rows) * width;
    }
    if (r.pos != n) throw Error("string chunk has trailing bytes");
}

}  // namespace

std::string encode_chunk(const Column& col, std::size_t begin, std::size_t end, ChunkMeta& meta, bool compress) {
    const std::size_t rows = end - begin;
    meta.rows = static_cast<std::uint32_t>(rows);
    ByteWriter w;
    switch (col.type) {
        case Type::Int64: {
            if (rows) {
                auto [lo, hi] = std::minmax_element(col.ints.begin() + begin, col.ints.begin() + end);
                meta.min_i = *lo;
                meta.max_i = *hi;
            }
            const std::uint64_t base = static_cast<std::uint64_t>(meta.min_i);
            const int width = width_for(static_cast<std::uint64_t>(meta.max_i) - base);
            if (compress && width < 8) {
                w.put<char>(kPacked);
                w.put<std::int64_t>(meta.min_i);
                w.put<std::uint8_t>(static_cast<std::uint8_t>(width));
                for (std::size_t i = begin; i < end; ++i) {
                    const std::uint64_t delta = static_cast<std::uint64_t>(col.ints[i]) - base;
                    w.buf.append(reinterpret_cast<const char*>(&delta), static_cast<std::size_t>(width));
                }
            } else {
                w.put<char>(kPlain);
                for (std::size_t i = begin; i < end; ++i) w.put<std::int64_t>(col.ints[i]);
            }
            break;
        }
        case Type::Double: {
            if (rows) {
                const auto first = col.doubles.begin() + begin, last = col.doubles.begin() + end;
                if (std::any_of(first, last, [](double v) { return std::isnan(v); })) {
                    meta.min_d = -std::numeric_limits<double>::infinity();
                    meta.max_d = std::numeric_limits<double>::infinity();
                } else {
                    auto [lo, hi] = std::minmax_element(first, last);
                    meta.min_d = *lo;
                    meta.max_d = *hi;
                }
            }
            w.put<char>(kPlain);
            for (std::size_t i = begin; i < end; ++i) w.put<double>(col.doubles[i]);
            break;
        }
        case Type::String: {
            w.buf = plain_strings(col, begin, end);
            if (compress) {
                std::string packed = dictionary_strings(col, begin, end);
                if (packed.size() < w.buf.size()) w.buf = std::move(packed);
            }
            break;
        }
    }
    meta.bytes = w.buf.size();
    meta.checksum = checksum64(w.buf.data(), w.buf.size());
    return std::move(w.buf);
}

void decode_chunk(Type type, const char* data, std::size_t n, std::uint32_t rows, Column& out) {
    if (n == 0) throw Error("chunk is empty");
    const char encoding = data[0];
    ++data;
    --n;
    if (encoding != kPlain && encoding != kPacked) throw Error("unknown chunk encoding");
    switch (type) {
        case Type::Int64: {
            const std::size_t at = out.ints.size();
            if (encoding == kPlain) {
                if (n != static_cast<std::size_t>(rows) * 8) throw Error("int64 chunk has the wrong size");
                out.ints.resize(at + rows);
                if (rows) std::memcpy(out.ints.data() + at, data, n);
            } else {
                ByteReader r{data, n};
                const std::uint64_t base = static_cast<std::uint64_t>(r.get<std::int64_t>());
                const int width = r.get<std::uint8_t>();
                if (width != 0 && width != 1 && width != 2 && width != 4) throw Error("int64 chunk has a bad width");
                if (n - r.pos != static_cast<std::size_t>(rows) * static_cast<std::size_t>(width))
                    throw Error("int64 chunk has the wrong size");
                out.ints.resize(at + rows, static_cast<std::int64_t>(base));
                if (width == 1) unpack<std::uint8_t>(data + r.pos, rows, base, out.ints.data() + at);
                if (width == 2) unpack<std::uint16_t>(data + r.pos, rows, base, out.ints.data() + at);
                if (width == 4) unpack<std::uint32_t>(data + r.pos, rows, base, out.ints.data() + at);
            }
            break;
        }
        case Type::Double: {
            if (encoding != kPlain || n != static_cast<std::size_t>(rows) * 8) throw Error("double chunk has the wrong size");
            const std::size_t at = out.doubles.size();
            out.doubles.resize(at + rows);
            if (rows) std::memcpy(out.doubles.data() + at, data, n);
            break;
        }
        case Type::String: decode_strings(data, n, rows, encoding == kDictionary, out.strings); break;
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
