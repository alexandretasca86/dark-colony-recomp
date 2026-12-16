// InstallShield 3 archives (.z): the index and the PKWARE DCL "implode" decompressor.
// The decompressor follows the algorithm of blast.c by Mark Adler (zlib contrib/blast).
#pragma once

#include <cstdint>
#include <cstring>
#include <stdexcept>
#include <string>
#include <vector>

namespace prepare {

struct Is3Entry {
    std::string path; // lower case, backslashes, relative to the installation folder
    uint32_t size = 0;
    uint32_t packed = 0;
    uint32_t offset = 0;
};

inline uint16_t Is3U16(const std::vector<uint8_t>& a, size_t p) { return static_cast<uint16_t>(a.at(p) | a.at(p + 1) << 8); }
inline uint32_t Is3U32(const std::vector<uint8_t>& a, size_t p) { return Is3U16(a, p) | static_cast<uint32_t>(Is3U16(a, p + 2)) << 16; }

// Header: signature at 0, offset of the table of contents at 0x29, directory count at 0x31.
// The table lists the directories (file count, record size, name), then the files of each
// directory in order (sizes and data offset at +3, record size at +0x17, name at +0x1D).
inline std::vector<Is3Entry> Is3Index(const std::vector<uint8_t>& a)
{
    if (a.size() < 0x33 || Is3U32(a, 0) != 0x8C655D13u) throw std::runtime_error("not an InstallShield 3 archive");
    size_t p = Is3U32(a, 0x29);
    const unsigned directoryCount = Is3U16(a, 0x31);
    std::vector<std::pair<std::string, unsigned>> directories;
    for (unsigned i = 0; i < directoryCount; ++i) {
        const unsigned files = Is3U16(a, p), record = Is3U16(a, p + 2), nameLength = Is3U16(a, p + 4);
        if (record == 0 || p + 6 + nameLength > a.size()) throw std::runtime_error("damaged archive directory table");
        directories.emplace_back(std::string(reinterpret_cast<const char*>(&a[p + 6]), nameLength), files);
        p += record;
    }
    std::vector<Is3Entry> entries;
    for (const auto& [directory, files] : directories) {
        for (unsigned k = 0; k < files; ++k) {
            Is3Entry e;
            e.size = Is3U32(a, p + 3);
            e.packed = Is3U32(a, p + 7);
            e.offset = Is3U32(a, p + 0xB);
            const unsigned record = Is3U16(a, p + 0x17), nameLength = a.at(p + 0x1D);
            if (record == 0 || p + 0x1E + nameLength > a.size()) throw std::runtime_error("damaged archive file table");
            std::string name(reinterpret_cast<const char*>(&a[p + 0x1E]), nameLength);
            e.path = directory.empty() ? name : directory + "\\" + name;
            for (auto& ch : e.path) ch = static_cast<char>(ch >= 'A' && ch <= 'Z' ? ch - 'A' + 'a' : ch);
            entries.push_back(std::move(e));
            p += record;
        }
    }
    return entries;
}

namespace detail {

struct Huffman {
    short count[14] = {};
    std::vector<short> symbol;
    explicit Huffman(std::initializer_list<uint8_t> compact)
    {
        std::vector<uint8_t> lengths;
        for (uint8_t b : compact) lengths.insert(lengths.end(), (b >> 4) + 1, static_cast<uint8_t>(b & 15));
        for (uint8_t n : lengths) ++count[n];
        short offs[14] = {};
        for (int n = 1; n < 13; ++n) offs[n + 1] = static_cast<short>(offs[n] + count[n]);
        symbol.assign(lengths.size(), 0);
        for (size_t sym = 0; sym < lengths.size(); ++sym) {
            if (lengths[sym]) symbol[offs[lengths[sym]]++] = static_cast<short>(sym);
        }
    }
};

class BitReader {
public:
    BitReader(const uint8_t* data, size_t size) : data_(data), size_(size) {}
    unsigned Bits(int need)
    {
        while (left_ < need) {
            if (pos_ >= size_) throw std::runtime_error("compressed data ends early");
            buf_ |= static_cast<uint32_t>(data_[pos_++]) << left_;
            left_ += 8;
        }
        const unsigned v = buf_ & ((1u << need) - 1);
        buf_ >>= need;
        left_ -= need;
        return v;
    }
    int Decode(const Huffman& h)
    {
        int code = 0, first = 0, index = 0;
        for (int length = 1; length < 14; ++length) {
            code |= static_cast<int>(Bits(1) ^ 1); // codes are stored inverted
            const int count = h.count[length];
            if (code < first + count) return h.symbol[index + code - first];
            index += count;
            first = (first + count) << 1;
            code <<= 1;
        }
        throw std::runtime_error("invalid Huffman code");
    }

private:
    const uint8_t* data_;
    size_t size_, pos_ = 0;
    uint32_t buf_ = 0;
    int left_ = 0;
};

} // namespace detail

inline std::vector<uint8_t> Explode(const uint8_t* data, size_t size, size_t expected)
{
    using detail::Huffman;
    static const Huffman lit({11, 124, 8, 7, 28, 7, 188, 13, 76, 4, 10, 8, 12, 10, 12, 10, 8, 23, 8, 9, 7, 6, 7, 8, 7, 6, 55, 8, 23,
                              24, 12, 11, 7, 9, 11, 12, 6, 7, 22, 5, 7, 24, 6, 11, 9, 6, 7, 22, 7, 11, 38, 7, 9, 8, 25, 11, 8, 11,
                              9, 12, 8, 12, 5, 38, 5, 38, 5, 11, 7, 5, 6, 21, 6, 10, 53, 8, 7, 24, 10, 27, 44, 253, 253, 253, 252,
                              252, 252, 13, 12, 45, 12, 45, 12, 61, 12, 45, 44, 173});
    static const Huffman len({2, 35, 36, 53, 38, 23});
    static const Huffman dist({2, 20, 53, 230, 247, 151, 248});
    static const short base[16] = {3, 2, 4, 5, 6, 7, 8, 9, 10, 12, 16, 24, 40, 72, 136, 264};
    static const uint8_t extra[16] = {0, 0, 0, 0, 0, 0, 0, 0, 1, 2, 3, 4, 5, 6, 7, 8};

    detail::BitReader r(data, size);
    const unsigned literalCoded = r.Bits(8), dictBits = r.Bits(8);
    if (literalCoded > 1 || dictBits < 4 || dictBits > 6) throw std::runtime_error("invalid implode header");
    std::vector<uint8_t> out;
    out.reserve(expected);
    for (;;) {
        if (r.Bits(1)) {
            const int sym = r.Decode(len);
            const unsigned length = static_cast<unsigned>(base[sym]) + r.Bits(extra[sym]);
            if (length == 519) break; // end of stream
            const int shift = length == 2 ? 2 : static_cast<int>(dictBits);
            // Two reads from the bit stream: keep them in separate statements, because the operands
            // of + have no defined evaluation order.
            const size_t high = static_cast<size_t>(r.Decode(dist)) << shift;
            const size_t distance = high + r.Bits(shift) + 1;
            if (distance > out.size()) throw std::runtime_error("distance past the start of the data");
            for (unsigned i = 0; i < length; ++i) out.push_back(out[out.size() - distance]);
        } else {
            out.push_back(static_cast<uint8_t>(literalCoded ? r.Decode(lit) : static_cast<int>(r.Bits(8))));
        }
        if (out.size() > expected) throw std::runtime_error("data longer than the declared size");
    }
    if (out.size() != expected) throw std::runtime_error("data shorter than the declared size");
    return out;
}

} // namespace prepare
