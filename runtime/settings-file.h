// dc-native.ini: the default text and a line-based editor. Shared by the runtime and by dc-prepare,
// which fills in [Media] for a game prepared from the CD image.
#pragma once

#include <algorithm>
#include <cctype>
#include <sstream>
#include <string>
#include <vector>

namespace settings_file {

inline constexpr const char kDefaultText[] =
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
    "; CdFolder: folder that stands in for the game CD (videos, encyclopedia, briefing voices), relative\n"
    "; to this file. dc-prepare sets it; without it, the game reads its CD drive as the original did.\n"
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

inline std::string Trim(const std::string& s)
{
    const auto b = s.find_first_not_of(" \t\r");
    if (b == std::string::npos) return {};
    return s.substr(b, s.find_last_not_of(" \t\r") - b + 1);
}

inline std::string Lower(std::string s)
{
    std::transform(s.begin(), s.end(), s.begin(), [](unsigned char ch) { return static_cast<char>(std::tolower(ch)); });
    return s;
}

inline std::vector<std::string> DefaultLines()
{
    std::vector<std::string> lines;
    std::istringstream in(kDefaultText);
    std::string line;
    while (std::getline(in, line)) lines.push_back(line);
    return lines;
}

// Sets key=value in a section: replaces an active line for the key, or adds one after the section's
// last non-blank line. Creates the section at the end if it does not exist.
inline void SetValue(std::vector<std::string>& lines, const std::string& section, const std::string& key, const std::string& value)
{
    const std::string wantSection = Lower(section), wantKey = Lower(key);
    std::string current;
    size_t insertAt = std::string::npos;
    for (size_t i = 0; i < lines.size(); ++i) {
        const std::string t = Trim(lines[i]);
        if (!t.empty() && t.front() == '[' && t.back() == ']') {
            current = Lower(t.substr(1, t.size() - 2));
            if (current == wantSection) insertAt = i + 1;
            continue;
        }
        if (current != wantSection) continue;
        if (!t.empty()) insertAt = i + 1;
        if (t.empty() || t[0] == ';') continue;
        const auto eq = t.find('=');
        if (eq != std::string::npos && Lower(Trim(t.substr(0, eq))) == wantKey) {
            lines[i] = key + "=" + value;
            return;
        }
    }
    if (insertAt == std::string::npos) {
        if (!lines.empty() && !Trim(lines.back()).empty()) lines.push_back("");
        lines.push_back("[" + section + "]");
        insertAt = lines.size();
    }
    lines.insert(lines.begin() + static_cast<std::ptrdiff_t>(insertAt), key + "=" + value);
}

} // namespace settings_file
