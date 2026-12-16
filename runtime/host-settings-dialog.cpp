// Settings window on top of the game: video and controls, with OK and Cancel.
// Opened by the configurable key (F10 by default) or from the window menu. While it is open,
// the game thread stays blocked inside the host call and audio is paused.
#include "guest-runtime.h"
#include "host-settings.h"
#include "host-window.h"

#include <commctrl.h>
#include <windowsx.h>

#include <algorithm>
#include <string>
#include <vector>

#pragma comment(lib, "comctl32.lib")
#pragma comment(linker, "\"/manifestdependency:type='win32' name='Microsoft.Windows.Common-Controls' version='6.0.0.0' processorArchitecture='*' publicKeyToken='6595b64144ccf1df' language='*'\"")

namespace guest {

namespace {

// Known game commands, by original key. The descriptions come from the game's button table
// (intrface\bdf.txt) and from the in-match key dispatch at 0x00409F66.
struct Command {
    uint8_t original; // 0 = open this window (runtime action)
    const wchar_t* group;
    const wchar_t* description;
};

const Command kCommands[] = {
    {VK_UP, L"Camera", L"Scroll camera up"},
    {VK_DOWN, L"Camera", L"Scroll camera down"},
    {VK_LEFT, L"Camera", L"Scroll camera left"},
    {VK_RIGHT, L"Camera", L"Scroll camera right"},
    {VK_SPACE, L"Camera", L"Center on selected unit"},
    {'A', L"Units", L"Attack-move"},
    {'M', L"Units", L"Move without attacking"},
    {'S', L"Units", L"Stop"},
    {'W', L"Units", L"Waypoints"},
    {'P', L"Units", L"Patrol (per the button table)"},
    {VK_RETURN, L"Units", L"Special action (dig, deploy, teleport, missile, virus)"},
    {'D', L"Units", L"D key command (unconfirmed)"},
    {'E', L"Units", L"E key command (unconfirmed)"},
    {'J', L"Units", L"J key command (unconfirmed)"},
    {'Q', L"Units", L"Q key command (unconfirmed)"},
    {'T', L"Units", L"T key command (unconfirmed)"},
    {'1', L"Groups", L"Group 1"}, {'2', L"Groups", L"Group 2"}, {'3', L"Groups", L"Group 3"},
    {'4', L"Groups", L"Group 4"}, {'5', L"Groups", L"Group 5"}, {'6', L"Groups", L"Group 6"},
    {'7', L"Groups", L"Group 7"}, {'8', L"Groups", L"Group 8"}, {'9', L"Groups", L"Group 9"},
    {'0', L"Groups", L"Group 0"},
    {'O', L"Game", L"Options screen"},
    {VK_ESCAPE, L"Game", L"Pause / cancel / skip cutscene"},
    {VK_F11, L"Game", L"Load game"},
    {VK_F12, L"Game", L"Save game"},
    {'X', L"Game", L"Surrender (per the button table)"},
    {VK_LBUTTON, L"Mouse", L"Left button: select and command"},
    {VK_RBUTTON, L"Mouse", L"Right button"},
    {VK_MBUTTON, L"Mouse", L"Middle button"},
    {0, L"Runtime", L"Open these settings"},
};
constexpr int kCount = static_cast<int>(sizeof(kCommands) / sizeof(kCommands[0]));

enum : int {
    IdTab = 100, IdSize, IdFullscreen, IdFit, IdStretch, IdInteger, IdSmooth, IdList, IdChange, IdReset, IdResetAll,
    IdOk, IdCancel, IdCapture, IdCaptureCancel, IdSizeLabel, IdScaleGroup, IdHint,
};

struct State {
    HWND dialog = nullptr, tab = nullptr, list = nullptr, capture = nullptr;
    std::vector<HWND> video, controls;
    std::vector<uint8_t> binding; // physical key of each command
    int capturing = -1;
    bool done = false, accepted = false;
    HFONT font = nullptr;
} g;

std::wstring Widen(const std::string& s) { return std::wstring(s.begin(), s.end()); }

std::wstring KeyLabel(uint8_t vk)
{
    switch (vk) {
    case VK_UP: return L"Up arrow";
    case VK_DOWN: return L"Down arrow";
    case VK_LEFT: return L"Left arrow";
    case VK_RIGHT: return L"Right arrow";
    case VK_SPACE: return L"Space";
    case VK_RETURN: return L"Enter";
    case VK_ESCAPE: return L"Esc";
    case VK_LBUTTON: return L"Left button";
    case VK_RBUTTON: return L"Right button";
    case VK_MBUTTON: return L"Middle button";
    case 0: return L"(none)";
    default: {
        const std::string n = InputName(vk);
        return n.empty() ? L"Code " + std::to_wstring(vk) : Widen(n);
    }
    }
}

// Reads the physical key of each command from the current settings.
void LoadBindings()
{
    const auto& s = CurrentSettings();
    g.binding.assign(kCount, 0);
    std::vector<bool> used(256, false);
    for (int i = 0; i < kCount; ++i) {
        const uint8_t o = kCommands[i].original;
        if (!o) {
            g.binding[i] = s.settingsKey;
            used[s.settingsKey] = true;
            continue;
        }
        // Prefers a physical key other than the original one that is bound to this command.
        uint8_t chosen = 0;
        for (int p = 1; p < 256; ++p) if (p != o && s.map[p] == o && !used[p]) { chosen = static_cast<uint8_t>(p); break; }
        if (!chosen && s.map[o] == o && !used[o]) chosen = o;
        g.binding[i] = chosen;
        if (chosen) used[chosen] = true;
    }
    // Commands without a key get the original key of whoever took theirs, if it is free (swap).
    for (int i = 0; i < kCount; ++i) {
        if (g.binding[i] || !kCommands[i].original) continue;
        for (int j = 0; j < kCount; ++j) {
            if (g.binding[j] == kCommands[i].original && kCommands[j].original && !used[kCommands[j].original]) {
                g.binding[i] = kCommands[j].original;
                used[kCommands[j].original] = true;
                break;
            }
        }
    }
}

void RefreshList()
{
    for (int i = 0; i < kCount; ++i) {
        std::wstring mine = KeyLabel(g.binding[i]);
        LVITEMW item{};
        item.iItem = i;
        item.iSubItem = 3;
        item.mask = LVIF_TEXT;
        item.pszText = mine.data();
        SendMessageW(g.list, LVM_SETITEMTEXTW, i, reinterpret_cast<LPARAM>(&item));
    }
}

HWND Make(const wchar_t* cls, const wchar_t* text, DWORD style, int x, int y, int w, int h, int id, std::vector<HWND>* page)
{
    HWND c = CreateWindowExW(0, cls, text, WS_CHILD | style, x, y, w, h, g.dialog, reinterpret_cast<HMENU>(static_cast<intptr_t>(id)),
        GetModuleHandleW(nullptr), nullptr);
    SendMessageW(c, WM_SETFONT, reinterpret_cast<WPARAM>(g.font), TRUE);
    if (page) page->push_back(c);
    return c;
}

void ShowPage(int page)
{
    for (HWND h : g.video) ShowWindow(h, page == 0 ? SW_SHOW : SW_HIDE);
    for (HWND h : g.controls) ShowWindow(h, page == 1 ? SW_SHOW : SW_HIDE);
}

void Assign(int index, uint8_t key)
{
    // The chosen key is taken from whoever used it, who gets this command's previous key (swap).
    const uint8_t previous = g.binding[index];
    for (int j = 0; j < kCount; ++j) {
        if (j != index && g.binding[j] == key) g.binding[j] = previous;
    }
    g.binding[index] = key;
    RefreshList();
}

void EndCapture(int key)
{
    if (g.capturing >= 0 && key > 0) Assign(g.capturing, static_cast<uint8_t>(key));
    g.capturing = -1;
    if (g.capture) {
        DestroyWindow(g.capture);
        g.capture = nullptr;
    }
    EnableWindow(g.dialog, TRUE);
    SetForegroundWindow(g.dialog);
    SetFocus(g.list);
}

LRESULT CALLBACK CaptureProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp)
{
    switch (msg) {
    case WM_KEYDOWN: case WM_SYSKEYDOWN: {
        int vk = static_cast<int>(wp);
        if (vk == VK_SHIFT || vk == VK_CONTROL || vk == VK_MENU) vk = static_cast<int>(wp);
        EndCapture(vk);
        return 0;
    }
    case WM_LBUTTONDOWN: case WM_RBUTTONDOWN: case WM_MBUTTONDOWN: {
        POINT p{GET_X_LPARAM(lp), GET_Y_LPARAM(lp)};
        RECT cancel{};
        GetWindowRect(GetDlgItem(hwnd, IdCaptureCancel), &cancel);
        MapWindowPoints(nullptr, hwnd, reinterpret_cast<POINT*>(&cancel), 2);
        if (msg == WM_LBUTTONDOWN && PtInRect(&cancel, p)) return 0;
        EndCapture(msg == WM_LBUTTONDOWN ? VK_LBUTTON : msg == WM_RBUTTONDOWN ? VK_RBUTTON : VK_MBUTTON);
        return 0;
    }
    case WM_COMMAND:
        if (LOWORD(wp) == IdCaptureCancel) EndCapture(0);
        return 0;
    case WM_CLOSE:
        EndCapture(0);
        return 0;
    case WM_GETDLGCODE:
        return DLGC_WANTALLKEYS;
    default:
        return DefWindowProcW(hwnd, msg, wp, lp);
    }
}

void BeginCapture()
{
    const int index = static_cast<int>(SendMessageW(g.list, LVM_GETNEXTITEM, static_cast<WPARAM>(-1), LVNI_SELECTED));
    if (index < 0) return;
    g.capturing = index;
    static bool registered = false;
    if (!registered) {
        WNDCLASSW wc{};
        wc.lpfnWndProc = CaptureProc;
        wc.hInstance = GetModuleHandleW(nullptr);
        wc.hCursor = LoadCursor(nullptr, IDC_ARROW);
        wc.hbrBackground = reinterpret_cast<HBRUSH>(COLOR_WINDOW + 1);
        wc.lpszClassName = L"DcCaptureKey";
        RegisterClassW(&wc);
        registered = true;
    }
    RECT r{};
    GetWindowRect(g.dialog, &r);
    const int w = 420, h = 170;
    g.capture = CreateWindowExW(WS_EX_DLGMODALFRAME | WS_EX_TOPMOST, L"DcCaptureKey", L"Change key",
        WS_POPUP | WS_CAPTION | WS_VISIBLE, r.left + (r.right - r.left - w) / 2, r.top + (r.bottom - r.top - h) / 2, w, h, g.dialog,
        nullptr, GetModuleHandleW(nullptr), nullptr);
    const std::wstring text = std::wstring(L"Command: ") + kCommands[index].description +
        L"\n\nPress the new key, or click here with the mouse button you want.";
    HWND label = CreateWindowExW(0, L"STATIC", text.c_str(), WS_CHILD | WS_VISIBLE | SS_NOTIFY, 14, 12, w - 34, 80, g.capture,
        nullptr, GetModuleHandleW(nullptr), nullptr);
    SendMessageW(label, WM_SETFONT, reinterpret_cast<WPARAM>(g.font), TRUE);
    EnableWindow(label, FALSE); // clicks on the text reach the capture window
    HWND cancel = CreateWindowExW(0, L"BUTTON", L"Cancel", WS_CHILD | WS_VISIBLE | BS_PUSHBUTTON, w - 120, h - 72, 96, 28,
        g.capture, reinterpret_cast<HMENU>(static_cast<intptr_t>(IdCaptureCancel)), GetModuleHandleW(nullptr), nullptr);
    SendMessageW(cancel, WM_SETFONT, reinterpret_cast<WPARAM>(g.font), TRUE);
    EnableWindow(g.dialog, FALSE);
    SetFocus(g.capture);
}

void ResetSelected(bool all)
{
    if (all) {
        for (int i = 0; i < kCount; ++i) g.binding[i] = kCommands[i].original ? kCommands[i].original : static_cast<uint8_t>(VK_F10);
        RefreshList();
        return;
    }
    const int index = static_cast<int>(SendMessageW(g.list, LVM_GETNEXTITEM, static_cast<WPARAM>(-1), LVNI_SELECTED));
    if (index >= 0) Assign(index, kCommands[index].original ? kCommands[index].original : static_cast<uint8_t>(VK_F10));
}

void Accept()
{
    auto& s = CurrentSettings();
    // Video
    const int size = static_cast<int>(SendMessageW(GetDlgItem(g.dialog, IdSize), CB_GETCURSEL, 0, 0));
    if (size >= 0 && size <= 2) {
        s.width = 640 * (size + 1);
        s.height = 480 * (size + 1);
    }
    const bool fullscreen = IsDlgButtonChecked(g.dialog, IdFullscreen) == BST_CHECKED;
    s.scale = IsDlgButtonChecked(g.dialog, IdStretch) == BST_CHECKED ? ScaleMode::Stretch
        : IsDlgButtonChecked(g.dialog, IdInteger) == BST_CHECKED ? ScaleMode::Integer : ScaleMode::Fit;
    s.smooth = IsDlgButtonChecked(g.dialog, IdSmooth) == BST_CHECKED;
    // Controls: physical key -> original key. Physical keys with no command assigned have no effect
    // when their original key was given to another command.
    std::array<uint8_t, 256> map{};
    for (int i = 0; i < 256; ++i) map[i] = static_cast<uint8_t>(i);
    for (int i = 0; i < kCount; ++i) {
        const uint8_t o = kCommands[i].original, p = g.binding[i];
        if (!o) {
            if (p) s.settingsKey = p;
            continue;
        }
        if (p) map[p] = o;
    }
    // An original key that is no longer in any command, whose physical key was used by another one,
    // has already been redirected above; the rest keep their original behaviour.
    s.map = map;
    ApplyVideoSettings(fullscreen);
    SaveAllSettings();
    Log("Settings confirmed from the window: %dx%d, %s, scale %d, smoothing %d\n", s.width, s.height,
        s.fullscreen ? "fullscreen" : "window", static_cast<int>(s.scale), s.smooth ? 1 : 0);
}

LRESULT CALLBACK DialogProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp)
{
    switch (msg) {
    case WM_NOTIFY: {
        const auto* n = reinterpret_cast<const NMHDR*>(lp);
        if (n->idFrom == IdTab && n->code == TCN_SELCHANGE) ShowPage(static_cast<int>(SendMessageW(g.tab, TCM_GETCURSEL, 0, 0)));
        if (n->idFrom == IdList && n->code == NM_DBLCLK) BeginCapture();
        return 0;
    }
    case WM_COMMAND:
        switch (LOWORD(wp)) {
        case IdChange: BeginCapture(); break;
        case IdReset: ResetSelected(false); break;
        case IdResetAll: ResetSelected(true); break;
        case IdOk: g.accepted = true; g.done = true; break;
        case IdCancel: case IDCANCEL: g.done = true; break;
        }
        return 0;
    case WM_CLOSE:
        g.done = true;
        return 0;
    default:
        break;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

void Build()
{
    const auto& s = CurrentSettings();
    NONCLIENTMETRICSW ncm{sizeof(ncm)};
    SystemParametersInfoW(SPI_GETNONCLIENTMETRICS, sizeof(ncm), &ncm, 0);
    g.font = CreateFontIndirectW(&ncm.lfMessageFont);

    // Video tab
    Make(L"STATIC", L"Window size:", SS_LEFT, 30, 56, 160, 20, IdSizeLabel, &g.video);
    HWND size = Make(WC_COMBOBOXW, L"", CBS_DROPDOWNLIST | WS_TABSTOP | WS_VSCROLL, 200, 52, 220, 200, IdSize, &g.video);
    const std::wstring current = L"Current (" + std::to_wstring(s.width) + L" × " + std::to_wstring(s.height) + L")";
    for (const wchar_t* t : {L"640 × 480", L"1280 × 960", L"1920 × 1440"}) SendMessageW(size, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(t));
    SendMessageW(size, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(current.c_str()));
    int sel = 3;
    for (int k = 1; k <= 3; ++k) if (s.width == 640 * k && s.height == 480 * k) sel = k - 1;
    SendMessageW(size, CB_SETCURSEL, sel, 0);
    Make(L"BUTTON", L"Fullscreen (also Alt+Enter)", BS_AUTOCHECKBOX | WS_TABSTOP, 30, 92, 360, 22, IdFullscreen, &g.video);
    Make(L"BUTTON", L"Image scaling", BS_GROUPBOX, 30, 128, 480, 112, IdScaleGroup, &g.video);
    Make(L"BUTTON", L"Keep 4:3 aspect ratio", BS_AUTORADIOBUTTON | WS_GROUP | WS_TABSTOP, 46, 150, 400, 22, IdFit, &g.video);
    Make(L"BUTTON", L"Stretch to fill the window", BS_AUTORADIOBUTTON, 46, 176, 400, 22, IdStretch, &g.video);
    Make(L"BUTTON", L"Integer multiples only (equal-sized pixels)", BS_AUTORADIOBUTTON, 46, 202, 440, 22, IdInteger, &g.video);
    Make(L"BUTTON", L"Smooth image", BS_AUTOCHECKBOX | WS_TABSTOP | WS_GROUP, 30, 254, 360, 22, IdSmooth, &g.video);
    CheckDlgButton(g.dialog, IdFullscreen, s.fullscreen ? BST_CHECKED : BST_UNCHECKED);
    CheckDlgButton(g.dialog, s.scale == ScaleMode::Stretch ? IdStretch : s.scale == ScaleMode::Integer ? IdInteger : IdFit, BST_CHECKED);
    CheckDlgButton(g.dialog, IdSmooth, s.smooth ? BST_CHECKED : BST_UNCHECKED);

    // Controls tab
    g.list = Make(WC_LISTVIEWW, L"", LVS_REPORT | LVS_SINGLESEL | LVS_SHOWSELALWAYS | WS_BORDER | WS_TABSTOP, 22, 48, 596, 300,
        IdList, &g.controls);
    SendMessageW(g.list, LVM_SETEXTENDEDLISTVIEWSTYLE, 0, LVS_EX_FULLROWSELECT | LVS_EX_GRIDLINES);
    const struct { const wchar_t* title; int width; } columns[] = {
        {L"Group", 80}, {L"Command", 260}, {L"Original key", 115}, {L"Your key", 115}};
    for (int i = 0; i < 4; ++i) {
        LVCOLUMNW col{};
        col.mask = LVCF_TEXT | LVCF_WIDTH | LVCF_SUBITEM;
        col.pszText = const_cast<wchar_t*>(columns[i].title);
        col.cx = columns[i].width;
        col.iSubItem = i;
        SendMessageW(g.list, LVM_INSERTCOLUMNW, i, reinterpret_cast<LPARAM>(&col));
    }
    for (int i = 0; i < kCount; ++i) {
        LVITEMW item{};
        item.mask = LVIF_TEXT;
        item.iItem = i;
        item.pszText = const_cast<wchar_t*>(kCommands[i].group);
        SendMessageW(g.list, LVM_INSERTITEMW, 0, reinterpret_cast<LPARAM>(&item));
        std::wstring desc = kCommands[i].description;
        std::wstring orig = kCommands[i].original ? KeyLabel(kCommands[i].original) : L"—";
        item.iSubItem = 1;
        item.pszText = desc.data();
        SendMessageW(g.list, LVM_SETITEMTEXTW, i, reinterpret_cast<LPARAM>(&item));
        item.iSubItem = 2;
        item.pszText = orig.data();
        SendMessageW(g.list, LVM_SETITEMTEXTW, i, reinterpret_cast<LPARAM>(&item));
    }
    Make(L"BUTTON", L"Change key...", BS_PUSHBUTTON | WS_TABSTOP, 22, 356, 130, 28, IdChange, &g.controls);
    Make(L"BUTTON", L"Reset this", BS_PUSHBUTTON | WS_TABSTOP, 160, 356, 120, 28, IdReset, &g.controls);
    Make(L"BUTTON", L"Reset all", BS_PUSHBUTTON | WS_TABSTOP, 288, 356, 120, 28, IdResetAll, &g.controls);
    Make(L"STATIC", L"Double-click a command to change its key. If the key is already in use, the two commands swap keys.",
        SS_LEFT, 22, 390, 596, 20, IdHint, &g.controls);
    LoadBindings();
    RefreshList();

    // Shared
    // Button-style tabs without a panel: the controls sit on the window's own background.
    g.tab = Make(WC_TABCONTROLW, L"", WS_VISIBLE | WS_CLIPSIBLINGS | TCS_BUTTONS | TCS_FLATBUTTONS, 14, 10, 300, 28, IdTab, nullptr);
    TCITEMW t{};
    t.mask = TCIF_TEXT;
    t.pszText = const_cast<wchar_t*>(L"Video");
    SendMessageW(g.tab, TCM_INSERTITEMW, 0, reinterpret_cast<LPARAM>(&t));
    t.pszText = const_cast<wchar_t*>(L"Controls");
    SendMessageW(g.tab, TCM_INSERTITEMW, 1, reinterpret_cast<LPARAM>(&t));
    SetWindowPos(g.tab, HWND_BOTTOM, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE);
    Make(L"BUTTON", L"OK", BS_DEFPUSHBUTTON | WS_VISIBLE | WS_TABSTOP, 420, 430, 100, 30, IdOk, nullptr);
    Make(L"BUTTON", L"Cancel", BS_PUSHBUTTON | WS_VISIBLE | WS_TABSTOP, 530, 430, 100, 30, IdCancel, nullptr);
    ShowPage(0);
}

} // namespace

void ShowSettingsDialog()
{
    if (g.dialog) return;
    INITCOMMONCONTROLSEX icc{sizeof(icc), ICC_TAB_CLASSES | ICC_LISTVIEW_CLASSES | ICC_STANDARD_CLASSES};
    InitCommonControlsEx(&icc);
    static bool registered = false;
    if (!registered) {
        WNDCLASSW wc{};
        wc.lpfnWndProc = DialogProc;
        wc.hInstance = GetModuleHandleW(nullptr);
        wc.hCursor = LoadCursor(nullptr, IDC_ARROW);
        wc.hbrBackground = GetSysColorBrush(COLOR_BTNFACE);
        wc.lpszClassName = L"DcSettings";
        if (!RegisterClassW(&wc)) Log("Settings window: RegisterClass failed (error %lu)\n", GetLastError());
        registered = true;
    }
    HWND owner = GameWindow();
    // On top of the game, also in fullscreen.
    RECT area{};
    GetWindowRect(owner, &area);
    RECT frame{0, 0, 640, 470};
    AdjustWindowRectEx(&frame, WS_CAPTION | WS_SYSMENU, FALSE, WS_EX_DLGMODALFRAME);
    const int w = frame.right - frame.left, h = frame.bottom - frame.top;
    g = State{};
    g.dialog = CreateWindowExW(WS_EX_DLGMODALFRAME | WS_EX_TOPMOST, L"DcSettings", L"Dark Colony — Settings",
        WS_POPUP | WS_CAPTION | WS_SYSMENU, area.left + (area.right - area.left - w) / 2,
        area.top + (area.bottom - area.top - h) / 2, w, h, owner, nullptr, GetModuleHandleW(nullptr), nullptr);
    if (!g.dialog) {
        Log("Settings window: creation failed (error %lu)\n", GetLastError());
        return;
    }
    Build();
    ShowWindow(g.dialog, SW_SHOW);
    EnableWindow(owner, FALSE);
    PauseAudio(true);
    BeginGamePause();
    Log("Settings window opened\n");

    MSG m;
    while (!g.done && GetMessageW(&m, nullptr, 0, 0) > 0) {
        if (g.capturing >= 0) {
            // While capturing, keys go to the capture window without dialog handling.
            if (g.capture && (m.message == WM_KEYDOWN || m.message == WM_SYSKEYDOWN)) m.hwnd = g.capture;
            TranslateMessage(&m);
            DispatchMessageW(&m);
            continue;
        }
        if (m.message == WM_KEYDOWN && m.wParam == VK_ESCAPE) {
            g.done = true;
            continue;
        }
        if (!IsDialogMessageW(g.dialog, &m)) {
            TranslateMessage(&m);
            DispatchMessageW(&m);
        }
    }
    if (g.accepted) Accept();
    EnableWindow(owner, TRUE);
    DestroyWindow(g.dialog);
    DeleteObject(g.font);
    g.dialog = nullptr;
    EndGamePause();
    PauseAudio(false);
    SetForegroundWindow(owner);
    Log("Settings window closed (%s)\n", g.accepted ? "confirmed" : "cancelled");
}

} // namespace guest
