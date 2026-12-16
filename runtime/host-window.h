// Window of the translated game: creation, presentation of the indexed image, and input state.
#pragma once

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>

#include <cstdint>

namespace guest {

HWND CreateGameWindow(const char* className, const char* title, DWORD exStyle, DWORD style, int x, int y, int w, int h,
    HWND parent);
HWND GameWindow();

// Logical resolution requested by the game (SetDisplayMode).
void SetGameResolution(int width, int height);
int GameWidth();
int GameHeight();

// Presents an 8-bit image (with the given palette) or a 16-bit one (RGB 5:6:5).
void PresentFrame(const uint8_t* pixels, int width, int height, int pitch, int bpp, const PALETTEENTRY* palette);

// Converts a client-area point to game coordinates; false if it lies outside the image.
bool ClientToGame(int x, int y, int& gx, int& gy);

void NotifyWindowEvent(HWND hwnd, UINT msg);
// Window options (system menu, Alt+Enter, resizing). true = message handled.
bool HandleWindowCommand(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp);
// Applies size, fullscreen and scaling from CurrentSettings(); fullscreen is the desired state.
void ApplyVideoSettings(bool fullscreen);
// Settings window (modal, on top of the game; the game is paused while it is open).
void ShowSettingsDialog();
void PauseAudio(bool paused);
// Pauses the clock reported to the game (timeGetTime).
void BeginGamePause();
void EndGamePause();
bool PresentationOwnsPaint(HWND hwnd);
SHORT GameAsyncKeyState(int vk);

} // namespace guest
