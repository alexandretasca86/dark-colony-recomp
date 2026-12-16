// Emulated DirectDraw for the translated code: 8-bit surfaces in guest memory,
// palettes and presentation in the host window.
#include "host-com.h"
#include "host-window.h"

#include <algorithm>
#include <string>
#include <cstdio>
#include <cstdlib>
#include <mmsystem.h>
#include <mutex>
#include <vector>

#pragma comment(lib, "winmm.lib")

using namespace guest;

namespace {

constexpr uint32_t DD_OK = 0;
constexpr uint32_t DDERR_GENERIC = 0x80004005u;
constexpr uint32_t DDERR_INVALIDPARAMS = 0x80070057u;
constexpr uint32_t DDERR_NOTFOUND = 0x887600FFu;
constexpr uint32_t DDERR_UNSUPPORTED = 0x80004001u;
constexpr uint32_t E_NOINTERFACE_ = 0x80004002u;

// DDSURFACEDESC fields in use (version 1, 108 bytes)
constexpr uint32_t DDSD_CAPS = 0x1, DDSD_HEIGHT = 0x2, DDSD_WIDTH = 0x4, DDSD_PITCH = 0x8, DDSD_BACKBUFFERCOUNT = 0x20,
                   DDSD_LPSURFACE = 0x800, DDSD_PIXELFORMAT = 0x1000, DDSD_CKSRCBLT = 0x10000;
constexpr uint32_t DDSCAPS_BACKBUFFER = 0x4, DDSCAPS_COMPLEX = 0x8, DDSCAPS_FLIP = 0x10, DDSCAPS_FRONTBUFFER = 0x20,
                   DDSCAPS_OFFSCREENPLAIN = 0x40, DDSCAPS_PALETTE = 0x100, DDSCAPS_PRIMARYSURFACE = 0x200,
                   DDSCAPS_SYSTEMMEMORY = 0x800, DDSCAPS_VIDEOMEMORY = 0x4000, DDSCAPS_VISIBLE = 0x8000,
                   DDSCAPS_LOCALVIDMEM = 0x10000000;
constexpr uint32_t DDPF_PALETTEINDEXED8 = 0x20, DDPF_RGB = 0x40;
constexpr uint32_t DDBLT_COLORFILL = 0x400, DDBLT_KEYSRC = 0x8000, DDBLT_KEYSRCOVERRIDE = 0x10000;
constexpr uint32_t DDBLTFAST_SRCCOLORKEY = 0x1;
constexpr uint32_t DDCKEY_SRCBLT = 0x8;

std::recursive_mutex g_ddLock;

struct Palette : HostObject {
    PALETTEENTRY entries[256] = {};
};

struct Surface : HostObject {
    uint32_t width = 0, height = 0, pitch = 0, bpp = 8;
    uint32_t pixels = 0; // guest address
    uint32_t caps = 0;
    Surface* attached = nullptr; // back buffer of the flip chain
    Palette* palette = nullptr;
    bool hasSrcKey = false;
    uint32_t srcKey = 0;
    HDC dc = nullptr;
    HBITMAP dib = nullptr;
    HGDIOBJ oldBitmap = nullptr;
    uint8_t* dibBits = nullptr;
    bool IsPrimary() const { return (caps & DDSCAPS_PRIMARYSURFACE) != 0; }
};

struct DirectDraw : HostObject {};
struct Clipper : HostObject {
    uint32_t hwnd = 0;
};

uint32_t g_ddVtable = 0, g_surfaceVtable = 0, g_paletteVtable = 0, g_clipperVtable = 0;
Surface* g_primary = nullptr;
uint32_t g_displayBpp = 8;
PALETTEENTRY g_defaultPalette[256];

void Present()
{
    if (!g_primary) return;
    const PALETTEENTRY* pal = g_primary->palette ? g_primary->palette->entries : g_defaultPalette;
    PresentFrame(Ptr(g_primary->pixels), static_cast<int>(g_primary->width), static_cast<int>(g_primary->height),
        static_cast<int>(g_primary->pitch), static_cast<int>(g_primary->bpp), pal);
}

Surface* NewSurface(uint32_t w, uint32_t h, uint32_t caps, uint32_t bpp)
{
    auto* s = new Surface;
    s->width = w;
    s->height = h;
    s->bpp = bpp;
    s->pitch = (w * (bpp / 8) + 3) & ~3u;
    s->caps = caps;
    s->pixels = GuestAlloc(std::max<uint32_t>(1, s->pitch * h), 16);
    std::memset(Ptr(s->pixels), 0, s->pitch * h);
    WrapObject(s, g_surfaceVtable);
    return s;
}

void WritePixelFormat(uint32_t pf, uint32_t bpp)
{
    std::memset(Ptr(pf), 0, 32);
    Wr32(pf, 32);
    if (bpp == 8) {
        Wr32(pf + 4, DDPF_PALETTEINDEXED8 | DDPF_RGB);
        Wr32(pf + 12, 8);
    } else {
        Wr32(pf + 4, DDPF_RGB);
        Wr32(pf + 12, bpp);
        Wr32(pf + 16, 0xF800);
        Wr32(pf + 20, 0x07E0);
        Wr32(pf + 24, 0x001F);
    }
}

void FillDesc(uint32_t d, const Surface& s, bool withPointer)
{
    std::memset(Ptr(d + 4), 0, 104);
    Wr32(d + 0, 108);
    Wr32(d + 4, DDSD_CAPS | DDSD_HEIGHT | DDSD_WIDTH | DDSD_PITCH | DDSD_PIXELFORMAT | (withPointer ? DDSD_LPSURFACE : 0));
    Wr32(d + 8, s.height);
    Wr32(d + 12, s.width);
    Wr32(d + 16, s.pitch);
    if (withPointer) Wr32(d + 36, s.pixels);
    WritePixelFormat(d + 72, s.bpp);
    Wr32(d + 104, s.caps);
}

struct Rect {
    int left, top, right, bottom;
};

Rect ReadRect(uint32_t a, const Surface& s)
{
    if (!a) return {0, 0, static_cast<int>(s.width), static_cast<int>(s.height)};
    return {static_cast<int>(Rd32(a)), static_cast<int>(Rd32(a + 4)), static_cast<int>(Rd32(a + 8)), static_cast<int>(Rd32(a + 12))};
}

// Nearest-neighbour scaled copy with optional colour key; clips to the surface bounds.
template <class T>
void CopyT(Surface& dst, Rect dr, Surface& src, Rect sr, bool useKey, uint32_t key)
{
    const int dw = dr.right - dr.left, dh = dr.bottom - dr.top, sw = sr.right - sr.left, sh = sr.bottom - sr.top;
    if (dw <= 0 || dh <= 0 || sw <= 0 || sh <= 0) return;
    // Temporary row: source and destination may be the same surface.
    std::vector<T> line(static_cast<size_t>(dw));
    std::vector<uint8_t> valid(static_cast<size_t>(dw));
    for (int y = 0; y < dh; ++y) {
        const int dy = dr.top + y;
        if (dy < 0 || dy >= static_cast<int>(dst.height)) continue;
        const int sy = sr.top + y * sh / dh;
        if (sy < 0 || sy >= static_cast<int>(src.height)) continue;
        const uint32_t srow = src.pixels + static_cast<uint32_t>(sy) * src.pitch;
        const uint32_t drow = dst.pixels + static_cast<uint32_t>(dy) * dst.pitch;
        for (int x = 0; x < dw; ++x) {
            const int sx = sr.left + x * sw / dw;
            valid[x] = sx >= 0 && sx < static_cast<int>(src.width);
            line[x] = valid[x] ? Rd<T>(srow + static_cast<uint32_t>(sx) * sizeof(T)) : T{};
        }
        for (int x = 0; x < dw; ++x) {
            const int dx = dr.left + x;
            if (!valid[x] || dx < 0 || dx >= static_cast<int>(dst.width)) continue;
            if (useKey && line[x] == static_cast<T>(key)) continue;
            Wr<T>(drow + static_cast<uint32_t>(dx) * sizeof(T), line[x]);
        }
    }
}

void Copy(Surface& dst, Rect dr, Surface& src, Rect sr, bool useKey, uint32_t key)
{
    if (dst.bpp != src.bpp) {
        Log("Blt between different bit depths (%u -> %u) ignored\n", src.bpp, dst.bpp);
        return;
    }
    if (dst.bpp == 16) CopyT<uint16_t>(dst, dr, src, sr, useKey, key);
    else CopyT<uint8_t>(dst, dr, src, sr, useKey, key);
}

void Fill(Surface& dst, Rect r, uint32_t color)
{
    r.left = std::max(r.left, 0);
    r.top = std::max(r.top, 0);
    r.right = std::min(r.right, static_cast<int>(dst.width));
    r.bottom = std::min(r.bottom, static_cast<int>(dst.height));
    for (int y = r.top; y < r.bottom; ++y) {
        const uint32_t row = dst.pixels + static_cast<uint32_t>(y) * dst.pitch;
        for (int x = r.left; x < r.right; ++x) {
            if (dst.bpp == 16) Wr16(row + static_cast<uint32_t>(x) * 2, static_cast<uint16_t>(color));
            else Wr8(row + static_cast<uint32_t>(x), static_cast<uint8_t>(color));
        }
    }
}

// ---------------------------------------------------------------- IDirectDraw

void DD_QueryInterface(Cpu& c)
{
    Log("IDirectDraw::QueryInterface\n");
    if (Arg(c, 2)) Wr32(Arg(c, 2), 0);
    Return(c, E_NOINTERFACE_, 3);
}

void DD_SetCooperativeLevel(Cpu& c)
{
    Log("IDirectDraw::SetCooperativeLevel(%08X, %08X)\n", Arg(c, 1), Arg(c, 2));
    Return(c, DD_OK, 3);
}

void DD_SetDisplayMode(Cpu& c)
{
    Log("IDirectDraw::SetDisplayMode(%u, %u, %u)\n", Arg(c, 1), Arg(c, 2), Arg(c, 3));
    SetGameResolution(static_cast<int>(Arg(c, 1)), static_cast<int>(Arg(c, 2)));
    g_displayBpp = Arg(c, 3) == 16 ? 16 : 8;
    Return(c, DD_OK, 4);
}

void DD_RestoreDisplayMode(Cpu& c) { Return(c, DD_OK, 1); }

void DD_CreateSurface(Cpu& c)
{
    std::lock_guard lock(g_ddLock);
    const uint32_t desc = Arg(c, 1), out = Arg(c, 2);
    const uint32_t flags = Rd32(desc + 4);
    uint32_t caps = (flags & DDSD_CAPS) ? Rd32(desc + 104) : 0;
    uint32_t w = (flags & DDSD_WIDTH) ? Rd32(desc + 12) : 0;
    uint32_t h = (flags & DDSD_HEIGHT) ? Rd32(desc + 8) : 0;
    if (caps & DDSCAPS_PRIMARYSURFACE) {
        w = static_cast<uint32_t>(GameWidth());
        h = static_cast<uint32_t>(GameHeight());
    }
    if (!w || !h) {
        Log("IDirectDraw::CreateSurface without dimensions (flags %08X, caps %08X)\n", flags, caps);
        Return(c, DDERR_INVALIDPARAMS, 4);
        return;
    }
    const uint32_t bpp = (flags & DDSD_PIXELFORMAT) && Rd32(desc + 72 + 12) ? Rd32(desc + 72 + 12) : g_displayBpp;
    Surface* s = NewSurface(w, h, caps | DDSCAPS_VIDEOMEMORY | DDSCAPS_LOCALVIDMEM, bpp);
    if (flags & DDSD_CKSRCBLT) {
        s->hasSrcKey = true;
        s->srcKey = Rd32(desc + 64);
    }
    if (caps & DDSCAPS_PRIMARYSURFACE) {
        s->caps |= DDSCAPS_FRONTBUFFER | DDSCAPS_VISIBLE;
        g_primary = s;
        if ((flags & DDSD_BACKBUFFERCOUNT) && Rd32(desc + 20)) {
            s->attached = NewSurface(w, h, DDSCAPS_BACKBUFFER | DDSCAPS_FLIP | DDSCAPS_COMPLEX | DDSCAPS_VIDEOMEMORY, bpp);
        }
    }
    Log("IDirectDraw::CreateSurface(%ux%u, %u bits, caps %08X, back buffer %s) -> %08X\n", w, h, bpp, caps, s->attached ? "yes" : "no", s->guestThis);
    Wr32(out, s->guestThis);
    Return(c, DD_OK, 4);
}

void DD_CreatePalette(Cpu& c)
{
    const uint32_t entries = Arg(c, 2), out = Arg(c, 3);
    auto* p = new Palette;
    if (entries) std::memcpy(p->entries, Ptr(entries), sizeof(p->entries));
    WrapObject(p, g_paletteVtable);
    Wr32(out, p->guestThis);
    Return(c, DD_OK, 4);
}

void DD_CreateClipper(Cpu& c)
{
    auto* k = new Clipper;
    WrapObject(k, g_clipperVtable);
    Wr32(Arg(c, 2), k->guestThis);
    Return(c, DD_OK, 4);
}

void DD_GetCaps(Cpu& c)
{
    // DDCAPS: only the declared size is zero-filled; no hardware capabilities are advertised.
    for (unsigned k = 1; k <= 2; ++k) {
        const uint32_t caps = Arg(c, k);
        if (caps) {
            const uint32_t size = Rd32(caps);
            if (size > 4 && size < 0x400) std::memset(Ptr(caps + 4), 0, size - 4);
        }
    }
    Return(c, DD_OK, 3);
}

void DD_GetDisplayMode(Cpu& c)
{
    Surface fake;
    fake.width = static_cast<uint32_t>(GameWidth());
    fake.height = static_cast<uint32_t>(GameHeight());
    fake.bpp = g_displayBpp;
    fake.pitch = fake.width * (fake.bpp / 8);
    FillDesc(Arg(c, 1), fake, false);
    Return(c, DD_OK, 2);
}

void DD_EnumDisplayModes(Cpu& c)
{
    const uint32_t context = Arg(c, 3), callback = Arg(c, 4);
    const uint32_t desc = GuestAlloc(108, 4);
    static const uint32_t modes[][3] = {{640, 480, 8}, {640, 480, 16}, {800, 600, 8}, {800, 600, 16}};
    for (const auto& m : modes) {
        Surface fake;
        fake.width = m[0];
        fake.height = m[1];
        fake.bpp = m[2];
        fake.pitch = m[0] * (m[2] / 8);
        FillDesc(desc, fake, false);
        if (!CallGuest(c, callback, {desc, context})) break;
    }
    Return(c, DD_OK, 5);
}

void DD_WaitForVerticalBlank(Cpu& c)
{
    static LARGE_INTEGER frequency{}, last{};
    if (!frequency.QuadPart) QueryPerformanceFrequency(&frequency);
    LARGE_INTEGER now;
    QueryPerformanceCounter(&now);
    const double elapsed = static_cast<double>(now.QuadPart - last.QuadPart) / static_cast<double>(frequency.QuadPart);
    if (elapsed < 1.0 / 60.0) Sleep(static_cast<DWORD>((1.0 / 60.0 - elapsed) * 1000.0));
    QueryPerformanceCounter(&last);
    Return(c, DD_OK, 3);
}

void DD_FlipToGDISurface(Cpu& c) { Return(c, DD_OK, 1); }

// ---------------------------------------------------------------- IDirectDrawSurface

Surface* Self(Cpu& c) { return Unwrap<Surface>(Arg(c, 0)); }

void S_QueryInterface(Cpu& c)
{
    Log("IDirectDrawSurface::QueryInterface\n");
    if (Arg(c, 2)) Wr32(Arg(c, 2), 0);
    Return(c, E_NOINTERFACE_, 3);
}

void S_GetAttachedSurface(Cpu& c)
{
    Surface* s = Self(c);
    if (!s || !s->attached) {
        Return(c, DDERR_NOTFOUND, 3);
        return;
    }
    Wr32(Arg(c, 2), s->attached->guestThis);
    Return(c, DD_OK, 3);
}

void S_GetSurfaceDesc(Cpu& c)
{
    Surface* s = Self(c);
    FillDesc(Arg(c, 1), *s, false);
    Return(c, DD_OK, 2);
}

void S_GetCaps(Cpu& c)
{
    Wr32(Arg(c, 1), Self(c)->caps);
    Return(c, DD_OK, 2);
}

void S_GetPixelFormat(Cpu& c)
{
    WritePixelFormat(Arg(c, 1), Self(c)->bpp);
    Return(c, DD_OK, 2);
}

void S_Lock(Cpu& c)
{
    Surface* s = Self(c);
    const uint32_t rect = Arg(c, 1), desc = Arg(c, 2);
    FillDesc(desc, *s, true);
    if (g_traceImports) Log("  Lock(%08X: %ux%u, %u bits, pitch %u, pixels %08X)\n", s->guestThis, s->width, s->height, s->bpp, s->pitch, s->pixels);
    if (rect) {
        const Rect r = ReadRect(rect, *s);
        Wr32(desc + 36, s->pixels + static_cast<uint32_t>(r.top) * s->pitch + static_cast<uint32_t>(r.left) * (s->bpp / 8));
    }
    Return(c, DD_OK, 5);
}

void S_Unlock(Cpu& c)
{
    Surface* s = Self(c);
    if (s && s->IsPrimary()) Present();
    Return(c, DD_OK, 2);
}

// DirectDraw's Flip waited for the vertical retrace; the game advances the camera and other animations
// per frame, so the pace must stay close to 60 frames per second.
void WaitForRefresh()
{
    static LARGE_INTEGER frequency{}, next{};
    static bool initialized = false;
    if (!initialized) {
        QueryPerformanceFrequency(&frequency);
        QueryPerformanceCounter(&next);
        timeBeginPeriod(1);
        initialized = true;
    }
    const LONGLONG period = frequency.QuadPart / 60;
    LARGE_INTEGER now;
    QueryPerformanceCounter(&now);
    if (now.QuadPart - next.QuadPart > period * 4) next = now; // large delay: do not try to catch up
    next.QuadPart += period;
    for (;;) {
        QueryPerformanceCounter(&now);
        const LONGLONG remaining = next.QuadPart - now.QuadPart;
        if (remaining <= 0) break;
        const LONGLONG ms = remaining * 1000 / frequency.QuadPart;
        if (ms > 1) Sleep(static_cast<DWORD>(ms - 1));
        else YieldProcessor();
    }
}

void S_Flip(Cpu& c)
{
    WaitForRefresh();
    std::lock_guard lock(g_ddLock);
    Surface* s = Self(c);
    if (s && s->attached) std::swap(s->pixels, s->attached->pixels);
    Present();
    Return(c, DD_OK, 3);
}

void S_Blt(Cpu& c)
{
    std::lock_guard lock(g_ddLock);
    Surface* dst = Self(c);
    const uint32_t dstRect = Arg(c, 1), srcThis = Arg(c, 2), srcRect = Arg(c, 3), flags = Arg(c, 4), fx = Arg(c, 5);
    if (flags & DDBLT_COLORFILL) {
        Fill(*dst, ReadRect(dstRect, *dst), Rd32(fx + 80));
    } else if (Surface* src = Unwrap<Surface>(srcThis)) {
        bool useKey = false;
        uint32_t key = 0;
        if (flags & DDBLT_KEYSRCOVERRIDE) {
            useKey = true;
            key = Rd32(fx + 92);
        } else if ((flags & DDBLT_KEYSRC) && src->hasSrcKey) {
            useKey = true;
            key = src->srcKey;
        }
        Copy(*dst, ReadRect(dstRect, *dst), *src, ReadRect(srcRect, *src), useKey, key);
    }
    if (dst->IsPrimary()) Present();
    Return(c, DD_OK, 6);
}

void S_BltFast(Cpu& c)
{
    std::lock_guard lock(g_ddLock);
    Surface* dst = Self(c);
    const int x = static_cast<int>(Arg(c, 1)), y = static_cast<int>(Arg(c, 2));
    Surface* src = Unwrap<Surface>(Arg(c, 3));
    const uint32_t flags = Arg(c, 5);
    if (src) {
        const Rect sr = ReadRect(Arg(c, 4), *src);
        const Rect dr{x, y, x + sr.right - sr.left, y + sr.bottom - sr.top};
        Copy(*dst, dr, *src, sr, (flags & DDBLTFAST_SRCCOLORKEY) && src->hasSrcKey, src->srcKey);
    }
    if (dst->IsPrimary()) Present();
    Return(c, DD_OK, 6);
}

void S_SetColorKey(Cpu& c)
{
    Surface* s = Self(c);
    const uint32_t flags = Arg(c, 1), key = Arg(c, 2);
    if (flags & DDCKEY_SRCBLT) {
        s->hasSrcKey = key != 0;
        if (key) s->srcKey = Rd32(key);
    }
    Return(c, DD_OK, 3);
}

void S_GetColorKey(Cpu& c)
{
    Surface* s = Self(c);
    if (!s->hasSrcKey) {
        Return(c, 0x88760086u /* DDERR_NOCOLORKEY */, 3);
        return;
    }
    Wr32(Arg(c, 2), s->srcKey);
    Wr32(Arg(c, 2) + 4, s->srcKey);
    Return(c, DD_OK, 3);
}

void S_SetPalette(Cpu& c)
{
    Surface* s = Self(c);
    s->palette = Unwrap<Palette>(Arg(c, 1));
    if (s->IsPrimary()) Present();
    Return(c, DD_OK, 2);
}

void S_GetPalette(Cpu& c)
{
    Surface* s = Self(c);
    if (!s->palette) {
        Return(c, 0x88760083u /* DDERR_NOPALETTEATTACHED */, 2);
        return;
    }
    Wr32(Arg(c, 1), s->palette->guestThis);
    Return(c, DD_OK, 2);
}

void S_SetClipper(Cpu& c) { Return(c, DD_OK, 2); }
void S_IsLost(Cpu& c) { Return(c, DD_OK, 1); }
void S_Restore(Cpu& c) { Return(c, DD_OK, 1); }
void S_GetBltStatus(Cpu& c) { Return(c, DD_OK, 2); }
void S_GetFlipStatus(Cpu& c) { Return(c, DD_OK, 2); }

void S_GetDC(Cpu& c)
{
    std::lock_guard lock(g_ddLock);
    Surface* s = Self(c);
    if (!s->dc) {
        struct {
            BITMAPINFOHEADER h;
            union {
                RGBQUAD colors[256];
                DWORD masks[3];
            };
        } bi{};
        bi.h.biSize = sizeof(BITMAPINFOHEADER);
        bi.h.biWidth = static_cast<LONG>(s->pitch / (s->bpp / 8));
        bi.h.biHeight = -static_cast<LONG>(s->height);
        bi.h.biPlanes = 1;
        bi.h.biBitCount = static_cast<WORD>(s->bpp);
        if (s->bpp == 16) {
            bi.h.biCompression = BI_BITFIELDS;
            bi.masks[0] = 0xF800;
            bi.masks[1] = 0x07E0;
            bi.masks[2] = 0x001F;
        } else {
            bi.h.biClrUsed = 256;
            const PALETTEENTRY* pal = (g_primary && g_primary->palette) ? g_primary->palette->entries : g_defaultPalette;
            for (int i = 0; i < 256; ++i) bi.colors[i] = RGBQUAD{pal[i].peBlue, pal[i].peGreen, pal[i].peRed, 0};
        }
        void* bits = nullptr;
        s->dib = CreateDIBSection(nullptr, reinterpret_cast<BITMAPINFO*>(&bi), DIB_RGB_COLORS, &bits, nullptr, 0);
        s->dibBits = static_cast<uint8_t*>(bits);
        s->dc = CreateCompatibleDC(nullptr);
        s->oldBitmap = SelectObject(s->dc, s->dib);
    }
    std::memcpy(s->dibBits, Ptr(s->pixels), static_cast<size_t>(s->pitch) * s->height);
    Wr32(Arg(c, 1), static_cast<uint32_t>(reinterpret_cast<uintptr_t>(s->dc)));
    Return(c, DD_OK, 2);
}

void S_ReleaseDC(Cpu& c)
{
    std::lock_guard lock(g_ddLock);
    Surface* s = Self(c);
    if (s->dc) {
        GdiFlush();
        std::memcpy(Ptr(s->pixels), s->dibBits, static_cast<size_t>(s->pitch) * s->height);
    }
    if (s->IsPrimary()) Present();
    Return(c, DD_OK, 2);
}

// ---------------------------------------------------------------- IDirectDrawPalette

void P_GetEntries(Cpu& c)
{
    Palette* p = Unwrap<Palette>(Arg(c, 0));
    const uint32_t start = Arg(c, 2), count = Arg(c, 3), out = Arg(c, 4);
    for (uint32_t i = 0; i < count && start + i < 256; ++i) std::memcpy(Ptr(out + i * 4), &p->entries[start + i], 4);
    Return(c, DD_OK, 5);
}

void P_SetEntries(Cpu& c)
{
    Palette* p = Unwrap<Palette>(Arg(c, 0));
    const uint32_t start = Arg(c, 2), count = Arg(c, 3), in = Arg(c, 4);
    for (uint32_t i = 0; i < count && start + i < 256; ++i) std::memcpy(&p->entries[start + i], Ptr(in + i * 4), 4);
    if (g_primary && g_primary->palette == p) Present();
    Return(c, DD_OK, 5);
}

// ---------------------------------------------------------------- IDirectDrawClipper

void K_SetHWnd(Cpu& c)
{
    Unwrap<Clipper>(Arg(c, 0))->hwnd = Arg(c, 2);
    Return(c, DD_OK, 3);
}

void BuildTables()
{
    if (g_ddVtable) return;
    for (int i = 0; i < 256; ++i) g_defaultPalette[i] = PALETTEENTRY{static_cast<BYTE>(i), static_cast<BYTE>(i), static_cast<BYTE>(i), 0};
    g_ddVtable = BuildVtable("IDirectDraw", {
        {"QueryInterface", DD_QueryInterface}, {"AddRef", ComAddRef}, {"Release", ComRelease}, {"Compact", nullptr},
        {"CreateClipper", DD_CreateClipper}, {"CreatePalette", DD_CreatePalette}, {"CreateSurface", DD_CreateSurface},
        {"DuplicateSurface", nullptr}, {"EnumDisplayModes", DD_EnumDisplayModes}, {"EnumSurfaces", nullptr},
        {"FlipToGDISurface", DD_FlipToGDISurface}, {"GetCaps", DD_GetCaps}, {"GetDisplayMode", DD_GetDisplayMode},
        {"GetFourCCCodes", nullptr}, {"GetGDISurface", nullptr}, {"GetMonitorFrequency", nullptr}, {"GetScanLine", nullptr},
        {"GetVerticalBlankStatus", nullptr}, {"Initialize", nullptr}, {"RestoreDisplayMode", DD_RestoreDisplayMode},
        {"SetCooperativeLevel", DD_SetCooperativeLevel}, {"SetDisplayMode", DD_SetDisplayMode},
        {"WaitForVerticalBlank", DD_WaitForVerticalBlank}});
    g_surfaceVtable = BuildVtable("IDirectDrawSurface", {
        {"QueryInterface", S_QueryInterface}, {"AddRef", ComAddRef}, {"Release", ComRelease}, {"AddAttachedSurface", nullptr},
        {"AddOverlayDirtyRect", nullptr}, {"Blt", S_Blt}, {"BltBatch", nullptr}, {"BltFast", S_BltFast},
        {"DeleteAttachedSurface", nullptr}, {"EnumAttachedSurfaces", nullptr}, {"EnumOverlayZOrders", nullptr},
        {"Flip", S_Flip}, {"GetAttachedSurface", S_GetAttachedSurface}, {"GetBltStatus", S_GetBltStatus},
        {"GetCaps", S_GetCaps}, {"GetClipper", nullptr}, {"GetColorKey", S_GetColorKey}, {"GetDC", S_GetDC},
        {"GetFlipStatus", S_GetFlipStatus}, {"GetOverlayPosition", nullptr}, {"GetPalette", S_GetPalette},
        {"GetPixelFormat", S_GetPixelFormat}, {"GetSurfaceDesc", S_GetSurfaceDesc}, {"Initialize", nullptr},
        {"IsLost", S_IsLost}, {"Lock", S_Lock}, {"ReleaseDC", S_ReleaseDC}, {"Restore", S_Restore},
        {"SetClipper", S_SetClipper}, {"SetColorKey", S_SetColorKey}, {"SetOverlayPosition", nullptr},
        {"SetPalette", S_SetPalette}, {"Unlock", S_Unlock}, {"UpdateOverlay", nullptr}, {"UpdateOverlayDisplay", nullptr},
        {"UpdateOverlayZOrder", nullptr}});
    g_paletteVtable = BuildVtable("IDirectDrawPalette", {
        {"QueryInterface", nullptr}, {"AddRef", ComAddRef}, {"Release", ComRelease}, {"GetCaps", nullptr},
        {"GetEntries", P_GetEntries}, {"Initialize", nullptr}, {"SetEntries", P_SetEntries}});
    g_clipperVtable = BuildVtable("IDirectDrawClipper", {
        {"QueryInterface", nullptr}, {"AddRef", ComAddRef}, {"Release", ComRelease}, {"GetClipList", nullptr},
        {"GetHWnd", nullptr}, {"Initialize", nullptr}, {"IsClipListChanged", nullptr}, {"SetClipList", nullptr},
        {"SetHWnd", K_SetHWnd}});
}

} // namespace

HOST_IMPORT("DDRAW.dll", DirectDrawCreate)
{
    BuildTables();
    auto* dd = new DirectDraw;
    WrapObject(dd, g_ddVtable);
    Wr32(Arg(c, 1), dd->guestThis);
    Log("DirectDrawCreate -> %08X\n", dd->guestThis);
    Return(c, DD_OK, 3);
}
