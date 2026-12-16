// Reading and writing of dc-native.ini, next to the generated executable.
#include "host-settings.h"
#include "guest-runtime.h"

#include <algorithm>
#include <cctype>
#include <fstream>
#include <sstream>
#include <vector>

namespace guest {

namespace {

Settings g_settings;
std::vector<std::string> g_controlLines; // [Controls] lines kept when rewriting

struct NamedKey {
    const char* name;
    uint8_t vk;
};
const NamedKey kNames[] = {
    {"Mouse1", VK_LBUTTON}, {"Mouse2", VK_RBUTTON}, {"Mouse3", VK_MBUTTON},
    {"Backspace", VK_BACK}, {"Tab", VK_TAB}, {"Enter", VK_RETURN}, {"Shift", VK_SHIFT}, {"Ctrl", VK_CONTROL},
    {"Alt", VK_MENU}, {"Pause", VK_PAUSE}, {"CapsLock", VK_CAPITAL}, {"Escape", VK_ESCAPE}, {"Space", VK_SPACE},
    {"PageUp", VK_PRIOR}, {"PageDown", VK_NEXT}, {"End", VK_END}, {"Home", VK_HOME}, {"Left", VK_LEFT},
    {"Up", VK_UP}, {"Right", VK_RIGHT}, {"Down", VK_DOWN}, {"Insert", VK_INSERT}, {"Delete", VK_DELETE},
    {"Num0", VK_NUMPAD0}, {"Num1", VK_NUMPAD1}, {"Num2", VK_NUMPAD2}, {"Num3", VK_NUMPAD3}, {"Num4", VK_NUMPAD4},
    {"Num5", VK_NUMPAD5}, {"Num6", VK_NUMPAD6}, {"Num7", VK_NUMPAD7}, {"Num8", VK_NUMPAD8}, {"Num9", VK_NUMPAD9},
    {"NumMultiply", VK_MULTIPLY}, {"NumAdd", VK_ADD}, {"NumSubtract", VK_SUBTRACT}, {"NumDecimal", VK_DECIMAL},
    {"NumDivide", VK_DIVIDE}, {"F1", VK_F1}, {"F2", VK_F2}, {"F3", VK_F3}, {"F4", VK_F4}, {"F5", VK_F5},
    {"F6", VK_F6}, {"F7", VK_F7}, {"F8", VK_F8}, {"F9", VK_F9}, {"F10", VK_F10}, {"F11", VK_F11}, {"F12", VK_F12},
    {"Minus", VK_OEM_MINUS}, {"Plus", VK_OEM_PLUS}, {"Comma", VK_OEM_COMMA}, {"Period", VK_OEM_PERIOD},
};

std::string Lower(std::string s)
{
    for (auto& ch : s) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
    return s;
}

std::string Trim(const std::string& s)
{
    const auto a = s.find_first_not_of(" \t\r"), b = s.find_last_not_of(" \t\r");
    return a == std::string::npos ? std::string() : s.substr(a, b - a + 1);
}

} // namespace

int ParseInputName(const std::string& text);

namespace {

int ParseInput(const std::string& text) { return ParseInputName(text); }

int ParseInputImpl(const std::string& text)
{
    const std::string t = Lower(Trim(text));
    if (t.size() == 1 && std::isalnum(static_cast<unsigned char>(t[0]))) return std::toupper(static_cast<unsigned char>(t[0]));
    for (const auto& k : kNames) if (Lower(k.name) == t) return k.vk;
    return -1;
}

void ResetMap()
{
    for (int i = 0; i < 256; ++i) g_settings.map[i] = static_cast<uint8_t>(i);
}

const char* kDefaultFile =
    "; Settings for the recompiled Dark Colony.\n"
    "; This file is read when the game starts. Video options can also be changed from the window\n"
    "; menu (right-click the title bar) and with Alt+Enter (fullscreen).\n"
    "\n"
    "[Video]\n"
    "; Size of the game area inside the window, in pixels (the game renders at 640x480).\n"
    "Width=1280\n"
    "Height=960\n"
    "; Window or Fullscreen (borderless fullscreen).\n"
    "Mode=Window\n"
    "; Fit keeps the 4:3 aspect ratio, Stretch fills the whole area, Integer uses integer multiples only.\n"
    "Scale=Fit\n"
    "; Sharp (crisp pixels) or Smooth (smoothed image).\n"
    "Filter=Sharp\n"
    "\n"
    "[Media]\n"
    "; Music: CD image with the audio tracks (the .cue file of a BIN/CUE image).\n"
    "; Example: CdAudio=C:\\Games\\Dark Colony\\Dark Colony.cue\n"
    "; Without this line, the game looks for numbered WAVs in the \"music\" folder next to the data.\n"
    "\n"
    "[Interface]\n"
    "; Key that opens the settings window (video and controls) during the game.\n"
    "SettingsKey=F10\n"
    "\n"
    "[Controls]\n"
    "; Each line replaces a physical key or button with what the game receives:  Physical=Original\n"
    "; Names: letters and digits, F1-F12, Up, Down, Left, Right, Space, Enter, Escape, Tab, Shift, Ctrl,\n"
    "; Alt, Home, End, PageUp, PageDown, Insert, Delete, Backspace, Num0-Num9, Mouse1, Mouse2, Mouse3.\n"
    "; Typed text (for example, a save name) still comes from the physical keys.\n"
    "; The settings window (F10) edits this section.\n"
    "; Examples (remove the ';' to enable):\n"
    "; W=Up\n"
    "; S=Down\n"
    "; A=Left\n"
    "; D=Right\n"
    "; Mouse3=Escape\n";

} // namespace

Settings& CurrentSettings() { return g_settings; }

std::wstring SettingsPath()
{
    wchar_t path[MAX_PATH];
    GetModuleFileNameW(nullptr, path, MAX_PATH);
    std::wstring p = path;
    return p.substr(0, p.find_last_of(L"\\/") + 1) + L"dc-native.ini";
}

int ParseInputName(const std::string& text) { return ParseInputImpl(text); }

std::string InputName(uint8_t vk)
{
    if ((vk >= 'A' && vk <= 'Z') || (vk >= '0' && vk <= '9')) return std::string(1, static_cast<char>(vk));
    for (const auto& k : kNames) if (k.vk == vk) return k.name;
    return {};
}

void LoadSettings()
{
    ResetMap();
    std::ifstream in(SettingsPath());
    if (!in) {
        std::ofstream out(SettingsPath());
        out << kDefaultFile;
        Log("Settings created at %ls\n", SettingsPath().c_str());
        return;
    }
    std::string line, section;
    int lineNumber = 0;
    while (std::getline(in, line)) {
        ++lineNumber;
        if (lineNumber == 1 && line.compare(0, 3, "\xEF\xBB\xBF") == 0) line.erase(0, 3); // UTF-8 BOM
        const std::string t = Trim(line);
        if (t.empty() || t[0] == ';' || t[0] == '#') continue;
        if (t.front() == '[' && t.back() == ']') {
            section = Lower(t.substr(1, t.size() - 2));
            continue;
        }
        const auto eq = t.find('=');
        if (eq == std::string::npos) {
            Log("dc-native.ini line %d ignored: \"%s\"\n", lineNumber, t.c_str());
            continue;
        }
        const std::string key = Lower(Trim(t.substr(0, eq))), value = Trim(t.substr(eq + 1));
        if (section == "video") {
            const std::string v = Lower(value);
            if (key == "width") g_settings.width = std::clamp(std::atoi(value.c_str()), 320, 7680);
            else if (key == "height") g_settings.height = std::clamp(std::atoi(value.c_str()), 240, 4320);
            else if (key == "mode") g_settings.fullscreen = v == "fullscreen";
            else if (key == "scale") g_settings.scale = v == "stretch" ? ScaleMode::Stretch : v == "integer" ? ScaleMode::Integer : ScaleMode::Fit;
            else if (key == "filter") g_settings.smooth = v == "smooth";
            else Log("dc-native.ini line %d: unknown video option \"%s\"\n", lineNumber, key.c_str());
        } else if (section == "media") {
            if (key == "cdaudio" && !value.empty()) {
                const int n = MultiByteToWideChar(CP_UTF8, 0, value.c_str(), -1, nullptr, 0);
                std::wstring w(static_cast<size_t>(n > 0 ? n - 1 : 0), L'\0');
                if (n > 1) MultiByteToWideChar(CP_UTF8, 0, value.c_str(), -1, w.data(), n);
                g_settings.cdAudio = w;
            }
        } else if (section == "interface") {
            if (key == "settingskey") {
                const int vk = ParseInput(value);
                if (vk > 0) g_settings.settingsKey = static_cast<uint8_t>(vk);
            }
        } else if (section == "controls") {
            const int from = ParseInput(t.substr(0, eq)), to = ParseInput(value);
            if (from < 0 || to < 0) {
                Log("dc-native.ini line %d: unknown key or button in \"%s\"\n", lineNumber, t.c_str());
                continue;
            }
            g_settings.map[from] = static_cast<uint8_t>(to);
            Log("Control: %s sends %s\n", InputName(static_cast<uint8_t>(from)).c_str(), InputName(static_cast<uint8_t>(to)).c_str());
        }
    }
}

// Rewrites only the [Video] section, keeping the rest of the file (comments and controls).
void SaveSettings()
{
    std::vector<std::string> lines;
    {
        std::ifstream in(SettingsPath());
        std::string line;
        while (std::getline(in, line)) lines.push_back(line);
    }
    if (lines.empty()) {
        std::istringstream def(kDefaultFile);
        std::string line;
        while (std::getline(def, line)) lines.push_back(line);
    }
    const auto& s = g_settings;
    const std::pair<const char*, std::string> values[] = {
        {"width", std::to_string(s.width)},
        {"height", std::to_string(s.height)},
        {"mode", s.fullscreen ? "Fullscreen" : "Window"},
        {"scale", s.scale == ScaleMode::Stretch ? "Stretch" : s.scale == ScaleMode::Integer ? "Integer" : "Fit"},
        {"filter", s.smooth ? "Smooth" : "Sharp"},
    };
    std::string section;
    for (auto& line : lines) {
        const std::string t = Trim(line);
        if (!t.empty() && t.front() == '[' && t.back() == ']') {
            section = Lower(t.substr(1, t.size() - 2));
            continue;
        }
        if (section != "video" || t.empty() || t[0] == ';') continue;
        const auto eq = t.find('=');
        if (eq == std::string::npos) continue;
        const std::string key = Lower(Trim(t.substr(0, eq)));
        for (const auto& [name, value] : values) {
            if (key == name) line = Trim(t.substr(0, eq)) + "=" + value;
        }
    }
    std::ofstream out(SettingsPath(), std::ios::trunc);
    for (const auto& line : lines) out << line << "\n";
}

} // namespace guest

namespace guest {

// Rewrites [Video], [Interface] and the active [Controls] lines, keeping the comments.
void SaveAllSettings()
{
    SaveSettings();
    std::vector<std::string> lines;
    {
        std::ifstream in(SettingsPath());
        std::string line;
        while (std::getline(in, line)) {
            if (!line.empty() && line.back() == '\r') line.pop_back();
            lines.push_back(line);
        }
    }
    std::vector<std::string> out;
    std::string section;
    bool sawInterface = false, sawControls = false;
    auto controls = [] {
        std::vector<std::string> v;
        for (int p = 1; p < 256; ++p) {
            const uint8_t o = g_settings.map[p];
            if (o == p) continue;
            const std::string a = InputName(static_cast<uint8_t>(p)), b = InputName(o);
            if (!a.empty() && !b.empty()) v.push_back(a + "=" + b);
        }
        return v;
    };
    for (size_t i = 0; i < lines.size(); ++i) {
        const std::string t = Trim(lines[i]);
        if (!t.empty() && t.front() == '[' && t.back() == ']') {
            if (section == "controls") for (const auto& c : controls()) out.push_back(c);
            section = Lower(t.substr(1, t.size() - 2));
            if (section == "interface") sawInterface = true;
            if (section == "controls") sawControls = true;
            out.push_back(lines[i]);
            continue;
        }
        const bool active = !t.empty() && t[0] != ';' && t[0] != '#';
        if (section == "controls" && active) continue;                 // regenerated
        if (section == "interface" && active && Lower(t).rfind("settingskey", 0) == 0) {
            out.push_back("SettingsKey=" + InputName(g_settings.settingsKey));
            continue;
        }
        out.push_back(lines[i]);
    }
    if (section == "controls") for (const auto& c : controls()) out.push_back(c);
    if (!sawInterface) {
        out.push_back("");
        out.push_back("[Interface]");
        out.push_back("SettingsKey=" + InputName(g_settings.settingsKey));
    }
    if (!sawControls) {
        out.push_back("");
        out.push_back("[Controls]");
        for (const auto& c : controls()) out.push_back(c);
    }
    std::ofstream f(SettingsPath(), std::ios::trunc);
    for (const auto& l : out) f << l << "\n";
}

} // namespace guest
