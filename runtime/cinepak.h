// Cinepak (cvid) decoder for the game's videos. Keeps an internal RGB frame, needed for
// frames that update only part of the image, and converts it to the requested format.
#pragma once

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <vector>

#include "guest-cpu.h"

namespace guest {

class CinepakDecoder {
public:
    // outInfo points to the output BITMAPINFOHEADER in guest memory (for the 8-bit palette).
    bool Decode(const uint8_t* data, uint32_t size, uint8_t* bits, int width, int height, int bpp, uint32_t outInfo)
    {
        if (size < 10) return false;
        const uint8_t flags = data[0];
        const int frameW = Be16(data + 4), frameH = Be16(data + 6);
        const int strips = Be16(data + 8);
        if (frameW > 0 && frameH > 0 && (frameW != w_ || frameH != h_)) Resize(frameW, frameH);
        if (!w_) Resize(width, std::abs(height));
        const uint8_t* p = data + 10;
        const uint8_t* end = data + size;
        int y0 = 0;
        for (int i = 0; i < strips && p + 12 <= end; ++i) {
            Strip& s = strips_[std::min(i, 31)];
            if (i > 0 && !(flags & 0x01)) {
                std::memcpy(s.v4, strips_[std::min(i - 1, 31)].v4, sizeof(s.v4));
                std::memcpy(s.v1, strips_[std::min(i - 1, 31)].v1, sizeof(s.v1));
            }
            int top = Be16(p + 4), bottom = Be16(p + 8);
            const int left = Be16(p + 6), right = Be16(p + 10);
            if (!top) {
                top = y0;
                bottom = y0 + Be16(p + 8);
            }
            int length = Be24(p + 1) - 12;
            p += 12;
            if (length < 0) return false;
            const uint8_t* stripEnd = std::min(p + length, end);
            DecodeStrip(s, p, stripEnd, left, top, right, bottom);
            p = stripEnd;
            y0 = bottom;
        }
        Convert(bits, width, height, bpp, outInfo);
        return true;
    }

private:
    struct Entry {
        uint8_t y[4];
        int8_t u, v;
    };
    struct Strip {
        Entry v1[256];
        Entry v4[256];
    };

    int w_ = 0, h_ = 0;
    std::vector<uint8_t> rgb_; // 3 bytes per pixel, top-down
    Strip strips_[32] = {};
    std::vector<uint8_t> map_;  // RGB 5:5:5 -> palette index cache
    uint8_t mapPalette_[1024] = {};

    static int Be16(const uint8_t* p) { return (p[0] << 8) | p[1]; }
    static int Be24(const uint8_t* p) { return (p[0] << 16) | (p[1] << 8) | p[2]; }
    static uint32_t Be32(const uint8_t* p) { return (uint32_t(p[0]) << 24) | (uint32_t(p[1]) << 16) | (uint32_t(p[2]) << 8) | p[3]; }

    void Resize(int w, int h)
    {
        w_ = w;
        h_ = h;
        rgb_.assign(static_cast<size_t>(w) * h * 3, 0);
    }

    static void Codebook(Entry* book, int id, const uint8_t* p, const uint8_t* end)
    {
        const int n = (id & 0x04) ? 4 : 6;
        uint32_t flag = 0, mask = 0;
        for (int i = 0; i < 256; ++i) {
            if (id & 0x01) {
                mask >>= 1;
                if (!mask) {
                    if (p + 4 > end) return;
                    flag = Be32(p);
                    p += 4;
                    mask = 0x80000000u;
                }
                if (!(flag & mask)) continue;
            }
            if (p + n > end) return;
            Entry& e = book[i];
            for (int k = 0; k < 4; ++k) e.y[k] = *p++;
            if (n == 6) {
                e.u = static_cast<int8_t>(*p++);
                e.v = static_cast<int8_t>(*p++);
            } else {
                e.u = 0;
                e.v = 0;
            }
        }
    }

    void Put(int x, int y, uint8_t luma, int u, int v)
    {
        if (x < 0 || y < 0 || x >= w_ || y >= h_) return;
        uint8_t* o = &rgb_[(static_cast<size_t>(y) * w_ + x) * 3];
        o[0] = Clamp(luma + 2 * v);           // R
        o[1] = Clamp(luma - (u / 2) - v);     // G
        o[2] = Clamp(luma + 2 * u);           // B
    }
    static uint8_t Clamp(int v) { return static_cast<uint8_t>(std::clamp(v, 0, 255)); }

    void DecodeStrip(Strip& s, const uint8_t* p, const uint8_t* end, int x1, int y1, int x2, int y2)
    {
        while (p + 4 <= end) {
            const int id = p[0];
            int size = Be24(p + 1) - 4;
            p += 4;
            if (size < 0) return;
            const uint8_t* chunkEnd = std::min(p + size, end);
            switch (id) {
            case 0x20: case 0x21: case 0x24: case 0x25: Codebook(s.v4, id, p, chunkEnd); break;
            case 0x22: case 0x23: case 0x26: case 0x27: Codebook(s.v1, id, p, chunkEnd); break;
            case 0x30: case 0x31: case 0x32: Vectors(s, id, p, chunkEnd, x1, y1, x2, y2); return;
            default: break;
            }
            p = chunkEnd;
        }
    }

    void Vectors(Strip& s, int id, const uint8_t* p, const uint8_t* end, int x1, int y1, int x2, int y2)
    {
        uint32_t flag = 0, mask = 0;
        for (int y = y1; y < y2; y += 4) {
            for (int x = x1; x < x2; x += 4) {
                if (id & 0x01) {
                    mask >>= 1;
                    if (!mask) {
                        if (p + 4 > end) return;
                        flag = Be32(p);
                        p += 4;
                        mask = 0x80000000u;
                    }
                    if (!(flag & mask)) continue; // block kept from the previous frame
                }
                bool v1 = (id & 0x02) != 0;
                if (!v1) {
                    mask >>= 1;
                    if (!mask) {
                        if (p + 4 > end) return;
                        flag = Be32(p);
                        p += 4;
                        mask = 0x80000000u;
                    }
                    v1 = !(flag & mask);
                }
                if (v1) {
                    if (p + 1 > end) return;
                    const Entry& e = s.v1[*p++];
                    for (int dy = 0; dy < 4; ++dy) {
                        for (int dx = 0; dx < 4; ++dx) {
                            Put(x + dx, y + dy, e.y[(dy / 2) * 2 + dx / 2], e.u, e.v);
                        }
                    }
                } else {
                    if (p + 4 > end) return;
                    for (int q = 0; q < 4; ++q) {
                        const Entry& e = s.v4[p[q]];
                        const int bx = x + (q & 1) * 2, by = y + (q >> 1) * 2;
                        Put(bx, by, e.y[0], e.u, e.v);
                        Put(bx + 1, by, e.y[1], e.u, e.v);
                        Put(bx, by + 1, e.y[2], e.u, e.v);
                        Put(bx + 1, by + 1, e.y[3], e.u, e.v);
                    }
                    p += 4;
                }
            }
        }
    }

    uint8_t Nearest(const uint8_t* pal, int r, int g, int b) const
    {
        int best = 0, bestDistance = 1 << 30;
        for (int i = 0; i < 256; ++i) {
            const int dr = pal[i * 4 + 2] - r, dg = pal[i * 4 + 1] - g, db = pal[i * 4 + 0] - b;
            const int d = dr * dr * 3 + dg * dg * 4 + db * db * 2;
            if (d < bestDistance) {
                bestDistance = d;
                best = i;
            }
        }
        return static_cast<uint8_t>(best);
    }

    void Convert(uint8_t* bits, int width, int height, int bpp, uint32_t outInfo)
    {
        const bool bottomUp = height > 0;
        const int h = std::min(std::abs(height), h_), w = std::min(width, w_);
        const int stride = ((width * bpp + 31) / 32) * 4;
        if (bpp == 8) {
            // Map to the palette that follows the output BITMAPINFOHEADER.
            const uint32_t headerSize = Rd32(outInfo);
            const uint8_t* pal = Ptr(outInfo + headerSize);
            if (map_.empty() || std::memcmp(mapPalette_, pal, sizeof(mapPalette_)) != 0) {
                std::memcpy(mapPalette_, pal, sizeof(mapPalette_));
                map_.assign(32768, 0);
                for (int k = 0; k < 32768; ++k) map_[k] = Nearest(pal, ((k >> 10) & 31) * 255 / 31, ((k >> 5) & 31) * 255 / 31, (k & 31) * 255 / 31);
            }
        }
        for (int y = 0; y < h; ++y) {
            const uint8_t* src = &rgb_[static_cast<size_t>(y) * w_ * 3];
            uint8_t* dst = bits + static_cast<ptrdiff_t>(bottomUp ? (std::abs(height) - 1 - y) : y) * stride;
            for (int x = 0; x < w; ++x) {
                const uint8_t r = src[x * 3], g = src[x * 3 + 1], b = src[x * 3 + 2];
                switch (bpp) {
                case 8: dst[x] = map_[((r >> 3) << 10) | ((g >> 3) << 5) | (b >> 3)]; break;
                case 16: {
                    const uint16_t v = static_cast<uint16_t>(((r >> 3) << 10) | ((g >> 3) << 5) | (b >> 3));
                    std::memcpy(dst + x * 2, &v, 2);
                    break;
                }
                case 24: dst[x * 3] = b; dst[x * 3 + 1] = g; dst[x * 3 + 2] = r; break;
                case 32: dst[x * 4] = b; dst[x * 4 + 1] = g; dst[x * 4 + 2] = r; dst[x * 4 + 3] = 0; break;
                default: break;
                }
            }
        }
    }
};

} // namespace guest
