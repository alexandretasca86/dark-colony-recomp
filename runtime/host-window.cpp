// Window and presentation: the game's indexed image is converted and scaled with its aspect ratio preserved.
#include "host-window.h"
#include "guest-runtime.h"
#include "host-settings.h"

#include <shellapi.h>

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <mutex>
#include <vector>

namespace guest {

namespace {
HWND g_window = nullptr;
int g_width = 640, g_height = 480;
std::mutex g_frameLock;
std::vector<uint8_t> g_frame; // last frame (rows aligned to 4 bytes)
int g_frameW = 0, g_frameH = 0, g_frameBpp = 8;
PALETTEENTRY g_palette[256] = {};
bool g_haveFrame = false;

struct Dib {
    BITMAPINFOHEADER header;
    union {
        RGBQUAD colors[256];
        DWORD masks[3];
    };
};

RECT ImageRect(HWND hwnd)
{
    RECT client{};
    GetClientRect(hwnd, &client);
    const int cw = client.right, ch = client.bottom;
    const int w = g_frameW ? g_frameW : g_width, h = g_frameH ? g_frameH : g_height;
    if (cw <= 0 || ch <= 0 || w <= 0 || h <= 0) return RECT{0, 0, 0, 0};
    int dw = cw, dh = ch;
    switch (CurrentSettings().scale) {
    case ScaleMode::Stretch:
        break;
    case ScaleMode::Integer: {
        const int k = std::max(1, std::min(cw / w, ch / h));
        dw = w * k;
        dh = h * k;
        if (dw > cw || dh > ch) { dw = std::min(dw, cw); dh = std::min(dh, ch); }
        break;
    }
    case ScaleMode::Fit:
        dh = cw * h / w;
        if (dh > ch) {
            dh = ch;
            dw = ch * w / h;
        }
        break;
    }
    const int x = (cw - dw) / 2, y = (ch - dh) / 2;
    return RECT{x, y, x + dw, y + dh};
}

// ---- fullscreen, size and window menu

WINDOWPLACEMENT g_windowedPlacement{sizeof(WINDOWPLACEMENT)};
constexpr DWORD kWindowStyle = WS_OVERLAPPEDWINDOW | WS_CLIPCHILDREN;

enum MenuId : UINT {
    kMenuSize1 = 0x1010, kMenuSize2 = 0x1020, kMenuSize3 = 0x1030, kMenuFullscreen = 0x1040,
    kMenuFit = 0x1050, kMenuStretch = 0x1060, kMenuInteger = 0x1070, kMenuSmooth = 0x1080, kMenuSettings = 0x1090,
};

void ApplyClientSize(int w, int h)
{
    RECT r{0, 0, w, h};
    AdjustWindowRectEx(&r, kWindowStyle, FALSE, static_cast<DWORD>(GetWindowLongPtrW(g_window, GWL_EXSTYLE)));
    SetWindowPos(g_window, nullptr, 0, 0, r.right - r.left, r.bottom - r.top, SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE);
}

void SetFullscreen(bool on)
{
    auto& s = CurrentSettings();
    const bool currently = (GetWindowLongPtrW(g_window, GWL_STYLE) & WS_POPUP) != 0;
    if (on == currently) return;
    if (on) {
        GetWindowPlacement(g_window, &g_windowedPlacement);
        MONITORINFO mi{sizeof(mi)};
        GetMonitorInfoW(MonitorFromWindow(g_window, MONITOR_DEFAULTTONEAREST), &mi);
        SetWindowLongPtrW(g_window, GWL_STYLE, WS_POPUP | WS_VISIBLE | WS_CLIPCHILDREN);
        SetWindowPos(g_window, HWND_TOP, mi.rcMonitor.left, mi.rcMonitor.top, mi.rcMonitor.right - mi.rcMonitor.left,
            mi.rcMonitor.bottom - mi.rcMonitor.top, SWP_FRAMECHANGED | SWP_SHOWWINDOW);
    } else {
        SetWindowLongPtrW(g_window, GWL_STYLE, kWindowStyle | WS_VISIBLE);
        SetWindowPos(g_window, nullptr, 0, 0, 0, 0, SWP_FRAMECHANGED | SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER);
        if (g_windowedPlacement.length) SetWindowPlacement(g_window, &g_windowedPlacement);
        else ApplyClientSize(s.width, s.height);
    }
    s.fullscreen = on;
    InvalidateRect(g_window, nullptr, TRUE);
}

void UpdateMenu()
{
    HMENU m = GetSystemMenu(g_window, FALSE);
    const auto& s = CurrentSettings();
    CheckMenuItem(m, kMenuFullscreen, MF_BYCOMMAND | (s.fullscreen ? MF_CHECKED : MF_UNCHECKED));
    CheckMenuRadioItem(m, kMenuFit, kMenuInteger,
        s.scale == ScaleMode::Fit ? kMenuFit : s.scale == ScaleMode::Stretch ? kMenuStretch : kMenuInteger, MF_BYCOMMAND);
    CheckMenuItem(m, kMenuSmooth, MF_BYCOMMAND | (s.smooth ? MF_CHECKED : MF_UNCHECKED));
}

void BuildMenu()
{
    HMENU m = GetSystemMenu(g_window, FALSE);
    AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(m, MF_STRING, kMenuSize1, L"Size 640 × 480");
    AppendMenuW(m, MF_STRING, kMenuSize2, L"Size 1280 × 960");
    AppendMenuW(m, MF_STRING, kMenuSize3, L"Size 1920 × 1440");
    AppendMenuW(m, MF_STRING, kMenuFullscreen, L"Fullscreen\tAlt+Enter");
    AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(m, MF_STRING, kMenuFit, L"Scaling: keep aspect ratio");
    AppendMenuW(m, MF_STRING, kMenuStretch, L"Scaling: stretch");
    AppendMenuW(m, MF_STRING, kMenuInteger, L"Scaling: integer multiples");
    AppendMenuW(m, MF_STRING, kMenuSmooth, L"Smooth image");
    AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(m, MF_STRING, kMenuSettings, L"Video and control settings...");
    UpdateMenu();
}

void Draw(HDC dc)
{
    std::lock_guard lock(g_frameLock);
    RECT client{};
    GetClientRect(g_window, &client);
    if (!g_haveFrame) {
        FillRect(dc, &client, static_cast<HBRUSH>(GetStockObject(BLACK_BRUSH)));
        return;
    }
    const RECT r = ImageRect(g_window);
    // Black borders around the image.
    HBRUSH black = static_cast<HBRUSH>(GetStockObject(BLACK_BRUSH));
    RECT band;
    band = {0, 0, client.right, r.top}; FillRect(dc, &band, black);
    band = {0, r.bottom, client.right, client.bottom}; FillRect(dc, &band, black);
    band = {0, r.top, r.left, r.bottom}; FillRect(dc, &band, black);
    band = {r.right, r.top, client.right, r.bottom}; FillRect(dc, &band, black);
    Dib dib{};
    dib.header.biSize = sizeof(BITMAPINFOHEADER);
    dib.header.biWidth = g_frameW;
    dib.header.biHeight = -g_frameH;
    dib.header.biPlanes = 1;
    dib.header.biBitCount = static_cast<WORD>(g_frameBpp);
    if (g_frameBpp == 16) {
        dib.header.biCompression = BI_BITFIELDS;
        dib.masks[0] = 0xF800;
        dib.masks[1] = 0x07E0;
        dib.masks[2] = 0x001F;
    } else {
        dib.header.biCompression = BI_RGB;
        dib.header.biClrUsed = 256;
        for (int i = 0; i < 256; ++i) dib.colors[i] = RGBQUAD{g_palette[i].peBlue, g_palette[i].peGreen, g_palette[i].peRed, 0};
    }
    SetStretchBltMode(dc, CurrentSettings().smooth ? HALFTONE : COLORONCOLOR);
    SetBrushOrgEx(dc, 0, 0, nullptr);
    StretchDIBits(dc, r.left, r.top, r.right - r.left, r.bottom - r.top, 0, 0, g_frameW, g_frameH, g_frame.data(),
        reinterpret_cast<BITMAPINFO*>(&dib), DIB_RGB_COLORS, SRCCOPY);
}
} // namespace

HWND CreateGameWindow(const char* className, const char* title, DWORD exStyle, DWORD, int, int, int, int, HWND parent)
{
    // Regular resizable window, regardless of the fullscreen style requested by the game.
    const DWORD style = kWindowStyle;
    RECT r{0, 0, CurrentSettings().width, CurrentSettings().height};
    AdjustWindowRectEx(&r, style, FALSE, exStyle & ~WS_EX_TOPMOST);
    g_window = CreateWindowExA(exStyle & ~WS_EX_TOPMOST, className, title ? title : "Dark Colony", style, CW_USEDEFAULT,
        CW_USEDEFAULT, r.right - r.left, r.bottom - r.top, parent, nullptr, GetModuleHandleW(nullptr), nullptr);
    if (g_window) {
        BuildMenu();
        if (CurrentSettings().fullscreen) {
            CurrentSettings().fullscreen = false;
            ShowWindow(g_window, SW_SHOW);
            SetFullscreen(true);
        }
    }
    return g_window;
}

HWND GameWindow() { return g_window; }

void SetGameResolution(int width, int height)
{
    g_width = width;
    g_height = height;
}
int GameWidth() { return g_width; }
int GameHeight() { return g_height; }

namespace {
// Diagnostics: DC_SNAPSHOT_DIR saves a 24-bit BMP every DC_SNAPSHOT_MS milliseconds of presentation.
void Snapshot()
{
    static const char* dir = std::getenv("DC_SNAPSHOT_DIR");
    if (!dir) return;
    static const DWORD every = std::getenv("DC_SNAPSHOT_MS") ? static_cast<DWORD>(std::atoi(std::getenv("DC_SNAPSHOT_MS"))) : 2000;
    static DWORD last = 0;
    static int index = 0;
    const DWORD now = GetTickCount();
    if (last && now - last < every) return;
    last = now;
    const int w = g_frameW, h = g_frameH;
    const int srcStride = ((w * g_frameBpp / 8) + 3) & ~3;
    const int dstStride = (w * 3 + 3) & ~3;
    std::vector<uint8_t> out(static_cast<size_t>(dstStride) * h);
    for (int y = 0; y < h; ++y) {
        const uint8_t* src = &g_frame[static_cast<size_t>(y) * srcStride];
        uint8_t* dst = &out[static_cast<size_t>(h - 1 - y) * dstStride];
        for (int x = 0; x < w; ++x) {
            uint8_t r, g, b;
            if (g_frameBpp == 16) {
                const uint16_t v = static_cast<uint16_t>(src[x * 2] | (src[x * 2 + 1] << 8));
                r = static_cast<uint8_t>(((v >> 11) & 31) * 255 / 31);
                g = static_cast<uint8_t>(((v >> 5) & 63) * 255 / 63);
                b = static_cast<uint8_t>((v & 31) * 255 / 31);
            } else {
                const PALETTEENTRY& e = g_palette[src[x]];
                r = e.peRed; g = e.peGreen; b = e.peBlue;
            }
            dst[x * 3] = b; dst[x * 3 + 1] = g; dst[x * 3 + 2] = r;
        }
    }
    char path[MAX_PATH];
    std::snprintf(path, sizeof(path), "%s\\frame-%04d.bmp", dir, index++);
    FILE* f = std::fopen(path, "wb");
    if (!f) return;
    BITMAPFILEHEADER fh{};
    BITMAPINFOHEADER ih{};
    ih.biSize = sizeof(ih); ih.biWidth = w; ih.biHeight = h; ih.biPlanes = 1; ih.biBitCount = 24;
    ih.biSizeImage = static_cast<DWORD>(out.size());
    fh.bfType = 0x4D42;
    fh.bfOffBits = sizeof(fh) + sizeof(ih);
    fh.bfSize = fh.bfOffBits + ih.biSizeImage;
    std::fwrite(&fh, sizeof(fh), 1, f);
    std::fwrite(&ih, sizeof(ih), 1, f);
    std::fwrite(out.data(), 1, out.size(), f);
    std::fclose(f);
}
} // namespace

void PresentFrame(const uint8_t* pixels, int width, int height, int pitch, int bpp, const PALETTEENTRY* palette)
{
    {
        std::lock_guard lock(g_frameLock);
        const int rowBytes = width * bpp / 8;
        const int stride = (rowBytes + 3) & ~3;
        g_frame.resize(static_cast<size_t>(stride) * height);
        for (int y = 0; y < height; ++y) std::memcpy(&g_frame[static_cast<size_t>(y) * stride], pixels + static_cast<ptrdiff_t>(y) * pitch, rowBytes);
        g_frameW = width;
        g_frameH = height;
        g_frameBpp = bpp;
        if (palette) std::memcpy(g_palette, palette, sizeof(g_palette));
        g_haveFrame = true;
        Snapshot();
    }
    if (g_window) {
        HDC dc = GetDC(g_window);
        Draw(dc);
        ReleaseDC(g_window, dc);
    }
}

bool ClientToGame(int x, int y, int& gx, int& gy)
{
    if (!g_window) return false;
    const RECT r = ImageRect(g_window);
    const int w = r.right - r.left, h = r.bottom - r.top;
    if (w <= 0 || h <= 0) return false;
    gx = std::clamp(static_cast<int>((x - r.left) * g_width / w), 0, g_width - 1);
    gy = std::clamp(static_cast<int>((y - r.top) * g_height / h), 0, g_height - 1);
    return x >= r.left && x < r.right && y >= r.top && y < r.bottom;
}

void NotifyWindowEvent(HWND hwnd, UINT msg)
{
    if (hwnd != g_window) return;
    if (msg == WM_SIZE) InvalidateRect(hwnd, nullptr, FALSE);
}

void ApplyVideoSettings(bool fullscreen)
{
    if (!g_window) return;
    const auto& s = CurrentSettings();
    if (fullscreen != s.fullscreen) SetFullscreen(fullscreen);
    if (!CurrentSettings().fullscreen) ApplyClientSize(s.width, s.height);
    UpdateMenu();
    InvalidateRect(g_window, nullptr, TRUE);
}

bool HandleWindowCommand(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp)
{
    if (hwnd != g_window) return false;
    auto& s = CurrentSettings();
    if ((msg == WM_SYSKEYDOWN || msg == WM_SYSKEYUP) && wp == VK_RETURN) {
        if (msg == WM_SYSKEYDOWN && !(lp & (1 << 30))) {
            SetFullscreen(!s.fullscreen);
            UpdateMenu();
            SaveSettings();
        }
        return true;
    }
    if (msg == WM_EXITSIZEMOVE && !s.fullscreen) {
        RECT c{};
        GetClientRect(hwnd, &c);
        s.width = c.right;
        s.height = c.bottom;
        SaveSettings();
        return false;
    }
    if (msg != WM_SYSCOMMAND) return false;
    switch (static_cast<UINT>(wp & 0xFFF0)) {
    case kMenuSize1: case kMenuSize2: case kMenuSize3: {
        const int k = (static_cast<int>(wp & 0xFFF0) - kMenuSize1) / 0x10 + 1;
        SetFullscreen(false);
        s.width = 640 * k;
        s.height = 480 * k;
        ApplyClientSize(s.width, s.height);
        break;
    }
    case kMenuFullscreen: SetFullscreen(!s.fullscreen); break;
    case kMenuFit: s.scale = ScaleMode::Fit; break;
    case kMenuStretch: s.scale = ScaleMode::Stretch; break;
    case kMenuInteger: s.scale = ScaleMode::Integer; break;
    case kMenuSmooth: s.smooth = !s.smooth; break;
    case kMenuSettings:
        ShowSettingsDialog();
        return true;
    default:
        return false;
    }
    UpdateMenu();
    SaveSettings();
    InvalidateRect(hwnd, nullptr, TRUE);
    return true;
}

bool PresentationOwnsPaint(HWND hwnd)
{
    if (hwnd != g_window) return false;
    PAINTSTRUCT ps;
    HDC dc = BeginPaint(hwnd, &ps);
    Draw(dc);
    EndPaint(hwnd, &ps);
    return true;
}

SHORT GameAsyncKeyState(int vk)
{
    if (!g_window || GetForegroundWindow() != g_window) return 0;
    return GetAsyncKeyState(vk);
}

} // namespace guest
