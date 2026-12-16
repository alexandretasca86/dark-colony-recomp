// USER32, GDI32 and WINMM for the translated code.
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <mmsystem.h>

#include "guest-runtime.h"
#include "host-settings.h"
#include "host-window.h"

#include <atomic>
#include <cstdlib>
#include <deque>
#include <map>
#include <mutex>
#include <string>

using namespace guest;

namespace {

HANDLE H(uint32_t v) { return reinterpret_cast<HANDLE>(static_cast<intptr_t>(static_cast<int32_t>(v))); }
HWND W(uint32_t v) { return static_cast<HWND>(H(v)); }
uint32_t G(const void* h) { return static_cast<uint32_t>(reinterpret_cast<uintptr_t>(h)); }
const char* S(uint32_t a) { return a ? reinterpret_cast<const char*>(Ptr(a)) : nullptr; }
// Resources identified by number (MAKEINTRESOURCE) are below 0x10000.
const char* ResourceName(uint32_t a) { return a < 0x10000 ? MAKEINTRESOURCEA(a) : S(a); }

std::mutex g_classLock;
std::map<std::string, uint32_t> g_classProcs; // class -> guest window procedure
std::map<HWND, uint32_t> g_windowProcs;
uint32_t g_createStruct = 0;

uint32_t GuestProcFor(HWND hwnd)
{
    std::lock_guard lock(g_classLock);
    auto it = g_windowProcs.find(hwnd);
    if (it != g_windowProcs.end()) return it->second;
    char name[256] = {};
    GetClassNameA(hwnd, name, sizeof(name));
    auto c = g_classProcs.find(name);
    if (c == g_classProcs.end()) return 0;
    g_windowProcs[hwnd] = c->second;
    return c->second;
}

// Messages whose parameters are values (not host pointers) can be forwarded to the guest procedure.
bool ForwardToGuest(UINT msg)
{
    switch (msg) {
    case WM_CREATE: case WM_DESTROY: case WM_MOVE: case WM_SIZE: case WM_ACTIVATE: case WM_SETFOCUS:
    case WM_KILLFOCUS: case WM_ENABLE: case WM_PAINT: case WM_CLOSE: case WM_QUIT: case WM_ERASEBKGND:
    case WM_SHOWWINDOW: case WM_ACTIVATEAPP: case WM_SETCURSOR: case WM_MOUSEACTIVATE:
    case WM_KEYDOWN: case WM_KEYUP: case WM_CHAR: case WM_SYSKEYDOWN: case WM_SYSKEYUP: case WM_SYSCHAR:
    case WM_COMMAND: case WM_SYSCOMMAND: case WM_TIMER:
    case WM_MOUSEMOVE: case WM_LBUTTONDOWN: case WM_LBUTTONUP: case WM_LBUTTONDBLCLK: case WM_RBUTTONDOWN:
    case WM_RBUTTONUP: case WM_RBUTTONDBLCLK: case WM_MBUTTONDOWN: case WM_MBUTTONUP:
    case WM_ENTERSIZEMOVE: case WM_EXITSIZEMOVE: case WM_NCACTIVATE: case WM_PALETTECHANGED: case WM_QUERYNEWPALETTE:
    case MM_MCINOTIFY:
        return true;
    default:
        return msg >= WM_USER && msg < 0xC000;
    }
}

LRESULT CALLBACK HostWindowProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp)
{
    if (msg == WM_SIZE || msg == WM_PAINT) NotifyWindowEvent(hwnd, msg);
    if (HandleWindowCommand(hwnd, msg, wp, lp)) return 0;
    const uint32_t proc = GuestProcFor(hwnd);
    if (!proc || !ForwardToGuest(msg)) return DefWindowProcA(hwnd, msg, wp, lp);
    if (msg == WM_PAINT && PresentationOwnsPaint(hwnd)) {
        ValidateRect(hwnd, nullptr);
        return 0;
    }
    uint32_t guestLp = static_cast<uint32_t>(lp);
    if (msg >= WM_MOUSEFIRST && msg <= WM_MBUTTONDBLCLK && hwnd == GameWindow()) {
        int gx = 0, gy = 0;
        ClientToGame(static_cast<short>(LOWORD(lp)), static_cast<short>(HIWORD(lp)), gx, gy);
        guestLp = static_cast<uint32_t>(MAKELPARAM(gx, gy));
    }
    if (msg == WM_CREATE) {
        const auto* cs = reinterpret_cast<const CREATESTRUCTA*>(lp);
        if (!g_createStruct) g_createStruct = GuestAlloc(48, 4);
        Wr32(g_createStruct + 0, 0);
        Wr32(g_createStruct + 4, G(cs->hInstance) ? kImageBase : 0);
        Wr32(g_createStruct + 8, G(cs->hMenu));
        Wr32(g_createStruct + 12, G(cs->hwndParent));
        Wr32(g_createStruct + 16, static_cast<uint32_t>(cs->cy));
        Wr32(g_createStruct + 20, static_cast<uint32_t>(cs->cx));
        Wr32(g_createStruct + 24, static_cast<uint32_t>(cs->y));
        Wr32(g_createStruct + 28, static_cast<uint32_t>(cs->x));
        Wr32(g_createStruct + 32, static_cast<uint32_t>(cs->style));
        Wr32(g_createStruct + 36, 0);
        Wr32(g_createStruct + 40, 0);
        Wr32(g_createStruct + 44, cs->dwExStyle);
        guestLp = g_createStruct;
    }
    const uint32_t r = CallGuest(CurrentCpu(), proc, {G(hwnd), msg, static_cast<uint32_t>(wp), guestLp});
    return static_cast<LRESULT>(static_cast<int32_t>(r));
}

} // namespace

// ---------------------------------------------------------------- USER32

HOST_IMPORT("USER32.dll", CharUpperBuffA)
{
    Return(c, CharUpperBuffA(reinterpret_cast<char*>(Ptr(Arg(c, 0))), Arg(c, 1)), 2);
}

HOST_IMPORT("USER32.dll", RegisterClassA)
{
    const uint32_t wc = Arg(c, 0);
    WNDCLASSA host{};
    host.style = Rd32(wc + 0);
    host.lpfnWndProc = HostWindowProc;
    host.cbClsExtra = static_cast<int>(Rd32(wc + 8));
    host.cbWndExtra = static_cast<int>(Rd32(wc + 12));
    host.hInstance = GetModuleHandleW(nullptr);
    // Windows 9x tolerated invalid handles; here they are dropped.
    ICONINFO probe{};
    host.hIcon = static_cast<HICON>(H(Rd32(wc + 20)));
    if (host.hIcon && !GetIconInfo(host.hIcon, &probe)) host.hIcon = nullptr;
    if (probe.hbmColor) DeleteObject(probe.hbmColor);
    if (probe.hbmMask) DeleteObject(probe.hbmMask);
    probe = {};
    host.hCursor = static_cast<HCURSOR>(H(Rd32(wc + 24)));
    if (host.hCursor && !GetIconInfo(host.hCursor, &probe)) host.hCursor = nullptr;
    if (probe.hbmColor) DeleteObject(probe.hbmColor);
    if (probe.hbmMask) DeleteObject(probe.hbmMask);
    host.hbrBackground = static_cast<HBRUSH>(H(Rd32(wc + 28)));
    const std::string name = Rd32(wc + 36) < 0x10000 ? "#" + std::to_string(Rd32(wc + 36)) : ReadString(Rd32(wc + 36));
    host.lpszClassName = name.c_str();
    {
        std::lock_guard lock(g_classLock);
        g_classProcs[name] = Rd32(wc + 4);
    }
    const ATOM atom = RegisterClassA(&host);
    Log("RegisterClassA(\"%s\", procedure %08X, style %08X, icon %08X, cursor %08X, background %08X) -> %u (error %u)\n", name.c_str(), Rd32(wc + 4), Rd32(wc), Rd32(wc + 20), Rd32(wc + 24), Rd32(wc + 28), atom, atom ? 0 : GetLastError());
    Return(c, atom, 1);
}

HOST_IMPORT("USER32.dll", CreateWindowExA)
{
    const uint32_t exStyle = Arg(c, 0), cls = Arg(c, 1), title = Arg(c, 2), style = Arg(c, 3);
    const int x = static_cast<int>(Arg(c, 4)), y = static_cast<int>(Arg(c, 5));
    const int w = static_cast<int>(Arg(c, 6)), h = static_cast<int>(Arg(c, 7));
    const std::string className = cls < 0x10000 ? "#" + std::to_string(cls) : ReadString(cls);
    HWND hwnd = CreateGameWindow(className.c_str(), S(title), exStyle, style, x, y, w, h, W(Arg(c, 8)));
    Log("CreateWindowExA(\"%s\", style %08X, %d,%d %dx%d) -> %p\n", className.c_str(), style, x, y, w, h, hwnd);
    Return(c, G(hwnd), 12);
}

HOST_IMPORT("USER32.dll", DefWindowProcA)
{
    Return(c, static_cast<uint32_t>(DefWindowProcA(W(Arg(c, 0)), Arg(c, 1), Arg(c, 2),
                  static_cast<LPARAM>(static_cast<int32_t>(Arg(c, 3))))), 4);
}

HOST_IMPORT("USER32.dll", DestroyWindow) { Return(c, DestroyWindow(W(Arg(c, 0))), 1); }
HOST_IMPORT("USER32.dll", ShowWindow) { Return(c, ShowWindow(W(Arg(c, 0)), static_cast<int>(Arg(c, 1))), 2); }
HOST_IMPORT("USER32.dll", UpdateWindow) { Return(c, UpdateWindow(W(Arg(c, 0))), 1); }
HOST_IMPORT("USER32.dll", PostQuitMessage) { PostQuitMessage(static_cast<int>(Arg(c, 0))); Return(c, 0, 1); }

namespace {

// Game input: the host drains every message from the Windows queue, applies the key and button
// remapping, and stores input messages in its own queue. The game's filtered queries
// (mouse 0x200-0x209, keyboard 0x100-0x108, WM_SYSCOMMAND, WM_DESTROY) are served from it.
// Each query also reads the Windows queue without a filter; otherwise Windows would mark the window
// as "Not Responding".
struct InputMessage {
    UINT message;
    WPARAM wParam;
    LPARAM lParam;
    DWORD time;
    POINT pt;
    uint8_t source; // physical key of a remapped WM_KEYDOWN; 0 for everything else
};
std::deque<InputMessage> g_input;

// The game's internal events: a 256-entry ring buffer at 0x4C0520, with the write index at 0x474610 and
// the read index at 0x474614. Each delivered key becomes at most one event, stored right afterwards at the
// current write position; for each position, this records the physical key that produced it when it was remapped.
constexpr uint32_t kEventWriteIndex = 0x474610u;
constexpr uint32_t kEventReadIndex = 0x474614u;
uint8_t g_eventSource[256];

bool IsMouseVk(uint8_t vk) { return vk == VK_LBUTTON || vk == VK_RBUTTON || vk == VK_MBUTTON; }

LPARAM GameCursor()
{
    POINT p;
    GetCursorPos(&p);
    ScreenToClient(GameWindow(), &p);
    int gx = 0, gy = 0;
    ClientToGame(p.x, p.y, gx, gy);
    return MAKELPARAM(gx, gy);
}

UINT ButtonMessage(uint8_t vk, bool down)
{
    switch (vk) {
    case VK_RBUTTON: return down ? WM_RBUTTONDOWN : WM_RBUTTONUP;
    case VK_MBUTTON: return down ? WM_MBUTTONDOWN : WM_MBUTTONUP;
    default: return down ? WM_LBUTTONDOWN : WM_LBUTTONUP;
    }
}

void Queue(const MSG& m, UINT message, WPARAM wp, LPARAM lp, uint8_t source = 0)
{
    if (message == WM_MOUSEMOVE && !g_input.empty() && g_input.back().message == WM_MOUSEMOVE) {
        g_input.back() = {message, wp, lp, m.time, m.pt, 0}; // consecutive moves are coalesced, as in the Windows queue
        return;
    }
    g_input.push_back({message, wp, lp, m.time, m.pt, source});
}

void QueueKey(const MSG& m, bool down, bool repeat)
{
    const uint8_t physical = static_cast<uint8_t>(m.wParam);
    const uint8_t target = MapInput(physical);
    if (IsMouseVk(target)) {
        if (!repeat) Queue(m, ButtonMessage(target, down), 0, GameCursor());
        return;
    }
    UINT message = m.message;
    LPARAM lp = m.lParam;
    if (target != physical) lp = (lp & ~0x00FF0000) | (static_cast<LPARAM>(MapVirtualKeyW(target, MAPVK_VK_TO_VSC)) << 16);
    Queue(m, message, target, lp, down && target != physical ? physical : 0);
}

void QueueButton(const MSG& m, uint8_t physical, bool down, bool doubleClick)
{
    if (physical == CurrentSettings().settingsKey) {
        if (down && !doubleClick) ShowSettingsDialog();
        return;
    }
    const uint8_t target = MapInput(physical);
    if (!IsMouseVk(target)) {
        const LPARAM lp = 1 | (static_cast<LPARAM>(MapVirtualKeyW(target, MAPVK_VK_TO_VSC)) << 16) | (down ? 0 : (3 << 30));
        Queue(m, down ? WM_KEYDOWN : WM_KEYUP, target, lp);
        return;
    }
    int gx = 0, gy = 0;
    ClientToGame(static_cast<short>(LOWORD(m.lParam)), static_cast<short>(HIWORD(m.lParam)), gx, gy);
    UINT message = ButtonMessage(target, down);
    if (doubleClick && down) message = target == VK_RBUTTON ? WM_RBUTTONDBLCLK : target == VK_MBUTTON ? WM_MBUTTONDBLCLK : WM_LBUTTONDBLCLK;
    Queue(m, message, m.wParam, MAKELPARAM(gx, gy));
}

void PumpWindowMessages()
{
    MSG m;
    while (PeekMessageA(&m, nullptr, 0, 0, PM_REMOVE)) {
        if (m.message == WM_QUIT) {
            PostQuitMessage(static_cast<int>(m.wParam));
            return;
        }
        const bool game = m.hwnd == GameWindow();
        if (game && (m.message == WM_SYSKEYDOWN || m.message == WM_SYSKEYUP) && m.wParam == VK_RETURN) {
            HandleWindowCommand(m.hwnd, m.message, m.wParam, m.lParam); // Alt+Enter: fullscreen
            continue;
        }
        if (game && m.message >= 0x100 && m.message <= 0x108) {
            // Settings key: opens the window and never reaches the game.
            if ((m.message == WM_KEYDOWN || m.message == WM_SYSKEYDOWN || m.message == WM_KEYUP || m.message == WM_SYSKEYUP) &&
                static_cast<uint8_t>(m.wParam) == CurrentSettings().settingsKey) {
                if ((m.message == WM_KEYDOWN || m.message == WM_SYSKEYDOWN) && !(m.lParam & (1 << 30))) ShowSettingsDialog();
                continue;
            }
            if (m.message == WM_KEYDOWN || m.message == WM_SYSKEYDOWN || m.message == WM_KEYUP || m.message == WM_SYSKEYUP) {
                TranslateMessage(&m); // typed text comes from the physical keys
                const bool down = m.message == WM_KEYDOWN || m.message == WM_SYSKEYDOWN;
                QueueKey(m, down, down && (m.lParam & (1 << 30)));
            } else {
                Queue(m, m.message, m.wParam, m.lParam);
            }
            continue;
        }
        if (game && m.message >= WM_MOUSEFIRST && m.message <= 0x209) {
            switch (m.message) {
            case WM_MOUSEMOVE: {
                int gx = 0, gy = 0;
                ClientToGame(static_cast<short>(LOWORD(m.lParam)), static_cast<short>(HIWORD(m.lParam)), gx, gy);
                Queue(m, WM_MOUSEMOVE, m.wParam, MAKELPARAM(gx, gy));
                break;
            }
            case WM_LBUTTONDOWN: QueueButton(m, VK_LBUTTON, true, false); break;
            case WM_LBUTTONUP: QueueButton(m, VK_LBUTTON, false, false); break;
            case WM_LBUTTONDBLCLK: QueueButton(m, VK_LBUTTON, true, true); break;
            case WM_RBUTTONDOWN: QueueButton(m, VK_RBUTTON, true, false); break;
            case WM_RBUTTONUP: QueueButton(m, VK_RBUTTON, false, false); break;
            case WM_RBUTTONDBLCLK: QueueButton(m, VK_RBUTTON, true, true); break;
            case WM_MBUTTONDOWN: QueueButton(m, VK_MBUTTON, true, false); break;
            case WM_MBUTTONUP: QueueButton(m, VK_MBUTTON, false, false); break;
            case WM_MBUTTONDBLCLK: QueueButton(m, VK_MBUTTON, true, true); break;
            default: Queue(m, m.message, m.wParam, m.lParam); break;
            }
            continue;
        }
        if (game && (m.message == WM_SYSCOMMAND || m.message == WM_DESTROY)) {
            // Window menu items arrive through the queue as WM_SYSCOMMAND and belong to the host, not the game.
            if (m.message == WM_SYSCOMMAND && HandleWindowCommand(m.hwnd, m.message, m.wParam, m.lParam)) continue;
            Queue(m, m.message, m.wParam, m.lParam);
            continue;
        }
        TranslateMessage(&m);
        DispatchMessageA(&m);
    }
}
} // namespace

HOST_IMPORT("USER32.dll", PeekMessageA)
{
    const uint32_t out = Arg(c, 0);
    const UINT first = Arg(c, 2), last = Arg(c, 3), remove = Arg(c, 4);
    PumpWindowMessages();
    auto it = g_input.begin();
    for (; it != g_input.end(); ++it) {
        if ((first == 0 && last == 0) || (it->message >= first && it->message <= last)) break;
    }
    if (it == g_input.end()) {
        Return(c, 0, 5);
        return;
    }
    Wr32(out + 0, G(GameWindow()));
    Wr32(out + 4, it->message);
    Wr32(out + 8, static_cast<uint32_t>(it->wParam));
    Wr32(out + 12, static_cast<uint32_t>(it->lParam));
    Wr32(out + 16, it->time);
    Wr32(out + 20, static_cast<uint32_t>(it->pt.x));
    Wr32(out + 24, static_cast<uint32_t>(it->pt.y));
    if (remove & PM_REMOVE) {
        g_eventSource[Rd32(kEventWriteIndex) & 0xFF] = it->source;
        g_input.erase(it);
    }
    Return(c, 1, 5);
}

namespace guest {

// Hook at the entry of routine 0x421874, which delivers each keyboard event to the focused text field
// (EAX = form, EDX = event {type, code, pressed}). A remapped key would reach the field as its target
// key (W bound to the up arrow would type nothing, and the left arrow deletes); here the event is turned
// back into the physical key's character, as the game would produce it without remapping.
void HostHook_TextFieldEvent(Cpu& c)
{
    const uint32_t form = c.r[0], event = c.r[2];
    if (static_cast<int32_t>(Rd32(form + 0x4318)) < 0) return; // no field has focus
    const uint32_t slot = Rd32(kEventReadIndex) & 0xFF;
    const uint8_t physical = g_eventSource[slot];
    if (!physical) return;
    g_eventSource[slot] = 0;
    const uint32_t type = Rd32(event);
    if (type != 1 && type != 2) return; // 1: arrows and page keys; 2: characters
    const bool shift = (GetAsyncKeyState(VK_SHIFT) & 0x8000) != 0;
    uint32_t ch = 0;
    if (physical >= 'A' && physical <= 'Z') ch = shift ? physical : physical + ('a' - 'A');
    else if ((physical >= '0' && physical <= '9') || physical == VK_SPACE) ch = physical;
    else if (physical == VK_BACK) ch = 8;
    else if (physical == VK_RETURN) ch = 13;
    if (!ch) return;
    Wr32(event + 0, 2);
    Wr32(event + 4, ch);
    Wr32(event + 8, 1);
}

} // namespace guest

HOST_IMPORT("USER32.dll", GetAsyncKeyState)
{
    // The original key is down if any physical input bound to it is down.
    const uint8_t wanted = static_cast<uint8_t>(Arg(c, 0));
    SHORT state = 0;
    if (GameWindow() && GetForegroundWindow() == GameWindow()) {
        for (int p = 1; p < 256; ++p) {
            if (MapInput(static_cast<uint8_t>(p)) == wanted) state |= GetAsyncKeyState(p);
        }
    }
    Return(c, static_cast<uint32_t>(static_cast<int32_t>(state)), 1);
}

HOST_IMPORT("USER32.dll", LoadIconA)
{
    const uint32_t inst = Arg(c, 0), name = Arg(c, 1);
    HICON icon = inst ? nullptr : LoadIconA(nullptr, ResourceName(name));
    if (!icon) icon = LoadIconA(nullptr, IDI_APPLICATION);
    Return(c, G(icon), 2);
}

HOST_IMPORT("USER32.dll", LoadImageA)
{
    const uint32_t inst = Arg(c, 0), name = Arg(c, 1), type = Arg(c, 2);
    const int cx = static_cast<int>(Arg(c, 3)), cy = static_cast<int>(Arg(c, 4));
    const uint32_t flags = Arg(c, 5);
    HANDLE h = nullptr;
    if (flags & LR_LOADFROMFILE) h = LoadImageA(nullptr, S(name), type, cx, cy, flags);
    else if (!inst) h = LoadImageA(nullptr, ResourceName(name), type, cx, cy, flags);
    Log("LoadImageA(%s, type %u, flags %08X) -> %p\n", name < 0x10000 ? ("#" + std::to_string(name)).c_str() : S(name), type, flags, h);
    Return(c, G(h), 6);
}

HOST_IMPORT("USER32.dll", SetCursor) { Return(c, G(SetCursor(static_cast<HCURSOR>(H(Arg(c, 0))))), 1); }

HOST_IMPORT("USER32.dll", MessageBoxA)
{
    const std::string text = ReadString(Arg(c, 1)), caption = ReadString(Arg(c, 2));
    Log("MessageBoxA(\"%s\", \"%s\")\n", caption.c_str(), text.c_str());
    Return(c, static_cast<uint32_t>(MessageBoxA(W(Arg(c, 0)), text.c_str(), caption.c_str(), Arg(c, 3))), 4);
}

// ---------------------------------------------------------------- GDI32

HOST_IMPORT("GDI32.dll", GetStockObject) { Return(c, G(GetStockObject(static_cast<int>(Arg(c, 0)))), 1); }
HOST_IMPORT("GDI32.dll", CreateCompatibleDC) { Return(c, G(CreateCompatibleDC(static_cast<HDC>(H(Arg(c, 0))))), 1); }
HOST_IMPORT("GDI32.dll", DeleteDC) { Return(c, DeleteDC(static_cast<HDC>(H(Arg(c, 0)))), 1); }
HOST_IMPORT("GDI32.dll", DeleteObject) { Return(c, DeleteObject(H(Arg(c, 0))), 1); }
HOST_IMPORT("GDI32.dll", SelectObject)
{
    Return(c, G(SelectObject(static_cast<HDC>(H(Arg(c, 0))), H(Arg(c, 1)))), 2);
}
HOST_IMPORT("GDI32.dll", GetObjectA)
{
    const uint32_t h = Arg(c, 0), size = Arg(c, 1), out = Arg(c, 2);
    BITMAP bm{};
    if (GetObjectType(H(h)) == OBJ_BITMAP && GetObjectA(H(h), sizeof(bm), &bm)) {
        // 32-bit BITMAP: 6 fields of 32/16 bits and the pointer to the pixels.
        if (out && size >= 24) {
            Wr32(out + 0, static_cast<uint32_t>(bm.bmType));
            Wr32(out + 4, static_cast<uint32_t>(bm.bmWidth));
            Wr32(out + 8, static_cast<uint32_t>(bm.bmHeight));
            Wr32(out + 12, static_cast<uint32_t>(bm.bmWidthBytes));
            Wr16(out + 16, bm.bmPlanes);
            Wr16(out + 18, bm.bmBitsPixel);
            Wr32(out + 20, 0);
        }
        Return(c, 24, 3);
        return;
    }
    Return(c, 0, 3);
}
HOST_IMPORT("GDI32.dll", BitBlt)
{
    Return(c, BitBlt(static_cast<HDC>(H(Arg(c, 0))), static_cast<int>(Arg(c, 1)), static_cast<int>(Arg(c, 2)),
                  static_cast<int>(Arg(c, 3)), static_cast<int>(Arg(c, 4)), static_cast<HDC>(H(Arg(c, 5))),
                  static_cast<int>(Arg(c, 6)), static_cast<int>(Arg(c, 7)), Arg(c, 8)), 9);
}
HOST_IMPORT("GDI32.dll", StretchBlt)
{
    Return(c, StretchBlt(static_cast<HDC>(H(Arg(c, 0))), static_cast<int>(Arg(c, 1)), static_cast<int>(Arg(c, 2)),
                  static_cast<int>(Arg(c, 3)), static_cast<int>(Arg(c, 4)), static_cast<HDC>(H(Arg(c, 5))),
                  static_cast<int>(Arg(c, 6)), static_cast<int>(Arg(c, 7)), static_cast<int>(Arg(c, 8)),
                  static_cast<int>(Arg(c, 9)), Arg(c, 10)), 11);
}
HOST_IMPORT("GDI32.dll", GetPixel)
{
    Return(c, GetPixel(static_cast<HDC>(H(Arg(c, 0))), static_cast<int>(Arg(c, 1)), static_cast<int>(Arg(c, 2))), 3);
}
HOST_IMPORT("GDI32.dll", SetPixel)
{
    Return(c, SetPixel(static_cast<HDC>(H(Arg(c, 0))), static_cast<int>(Arg(c, 1)), static_cast<int>(Arg(c, 2)), Arg(c, 3)), 4);
}

// ---------------------------------------------------------------- WINMM

// Game clock: the time the settings window was open is subtracted, so the simulation does not
// "catch up" on that interval when it resumes.
namespace {
std::atomic<uint32_t> g_pausedMs{0};
std::atomic<uint32_t> g_pauseStart{0};
std::atomic<bool> g_paused{false};
} // namespace

namespace guest {
void BeginGamePause()
{
    if (g_paused.exchange(true)) return;
    g_pauseStart = timeGetTime();
}
void EndGamePause()
{
    if (!g_paused.exchange(false)) return;
    const uint32_t elapsed = timeGetTime() - g_pauseStart;
    g_pausedMs += elapsed;
    Log("Game clock: %u ms of pause subtracted (total %u ms)\n", elapsed, g_pausedMs.load());
}
} // namespace guest

HOST_IMPORT("WINMM.dll", timeGetTime)
{
    // While paused, the clock stays frozen at the moment the pause began.
    const uint32_t now = g_paused ? g_pauseStart.load() : timeGetTime();
    static const bool trace = std::getenv("DC_TRACE_CLOCK") != nullptr;
    static uint32_t last = 0;
    const uint32_t value = now - g_pausedMs;
    if (trace && value - last > 500) Log("  timeGetTime jump of %u ms (thread %u)\n", value - last, c.threadIndex);
    if (trace) last = value;
    Return(c, value, 0);
}

HOST_IMPORT("WINMM.dll", auxGetNumDevs) { Return(c, 0, 0); }
HOST_IMPORT("WINMM.dll", auxGetDevCapsA) { Return(c, MMSYSERR_BADDEVICEID, 3); }
HOST_IMPORT("WINMM.dll", auxSetVolume) { Return(c, MMSYSERR_BADDEVICEID, 2); }
HOST_IMPORT("WINMM.dll", mixerGetNumDevs) { Return(c, 0, 0); }
HOST_IMPORT("WINMM.dll", mixerOpen) { Return(c, MMSYSERR_BADDEVICEID, 5); }
HOST_IMPORT("WINMM.dll", mixerClose) { Return(c, MMSYSERR_INVALHANDLE, 1); }
HOST_IMPORT("WINMM.dll", mixerGetLineInfoA) { Return(c, MMSYSERR_INVALHANDLE, 3); }
HOST_IMPORT("WINMM.dll", mixerGetLineControlsA) { Return(c, MMSYSERR_INVALHANDLE, 3); }
HOST_IMPORT("WINMM.dll", mixerGetControlDetailsA) { Return(c, MMSYSERR_INVALHANDLE, 3); }
HOST_IMPORT("WINMM.dll", mixerSetControlDetails) { Return(c, MMSYSERR_INVALHANDLE, 3); }
