// Settings of the generated build: video and key/button remapping (dc-native.ini).
#pragma once

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>

#include <array>
#include <cstdint>
#include <string>

namespace guest {

enum class ScaleMode { Fit, Stretch, Integer };

struct Settings {
    int width = 1280;   // game area inside the window
    int height = 960;
    bool fullscreen = false;
    ScaleMode scale = ScaleMode::Fit;
    bool smooth = false;
    // Remapping by virtual-key code (includes VK_LBUTTON, VK_RBUTTON and VK_MBUTTON): physical -> original.
    std::array<uint8_t, 256> map{};
    uint8_t settingsKey = VK_F10; // opens the settings window (never reaches the game)
    std::wstring cdAudio;         // BIN/CUE image with the CD music tracks
    std::wstring cdFolder;        // folder that stands in for the game CD (read-only); empty: the real drive
};

Settings& CurrentSettings();
void LoadSettings();
void SaveSettings();
// Also rewrites [Controls] (from map) and [Interface].
void SaveAllSettings();
int ParseInputName(const std::string& text);
std::wstring SettingsPath();

// Virtual-key code the game receives for a physical input.
inline uint8_t MapInput(uint8_t physical) { return CurrentSettings().map[physical]; }
// Name used in the file for a virtual-key code (empty if there is none).
std::string InputName(uint8_t vk);

} // namespace guest
