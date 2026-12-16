# Dark Colony static recompiler

A tool that turns your own copy of **Dark Colony** (SSI, 1997) into a native Windows x64 executable.

The game's `dc.exe` is a 32-bit x86 program written for Windows 95 and DirectX 3–5. It hangs, runs too fast or fails to start on current Windows. This tool translates the whole program to C++ **ahead of time** and compiles it into a 64-bit executable. That executable runs the game's own logic, with a small runtime that stands in for the old Windows and DirectX services.

The translation runs on your machine, from your files. This repository contains no game code or data: you need an original copy of Dark Colony.

## Status

- The full campaign flow works: intro video, menus, briefings, missions, victory and defeat videos, save and load, sound effects and CD music.
- A complete mission has been played through to victory on Windows 11 x64.
- Multiplayer (DirectPlay) has not been tested.
- Only one revision of `dc.exe` is supported (see [Supported game version](#supported-game-version)).

## What you get

- **Presentation options**: window or borderless fullscreen, any window size, aspect-preserving, stretched or integer scaling, sharp or smoothed pixels.
- **Key and mouse remapping**: any key or mouse button can stand in for any other, for example WASD for camera scrolling. Text fields such as save names still receive the letters you actually type.
- **In-game settings window** (F10 by default): change video options and controls while playing. The game pauses while it is open.
- **CD music** from a BIN/CUE image of the game CD, without mounting it.
- Fixes for problems of the original on modern Windows: the "Not responding" hang in the menus, camera scrolling far too fast, and missing Cinepak video support on 64-bit Windows.

## Requirements

- Windows 10 or 11, 64-bit.
- Visual Studio 2022 or the Build Tools for Visual Studio, with the **Desktop development with C++** workload (MSVC x64 tools and a Windows SDK).
- An installed copy of Dark Colony with the supported `dc.exe`.
- Optional: Python 3, to extract `dc.exe` from the CD's installer archives.

## Supported game version

The translator works on one specific `dc.exe`. It is the executable that the CD installer copies to the game folder:

```
SHA-256  61f2c76f038a6927defde80a3b848eaed80cb6ac9e596837c25d4840da89646d
size     566272 bytes
```

To get the hash of your copy, run this in a command prompt:

```cmd
certutil -hashfile "C:\Games\Dark Colony\dc.exe" SHA256
```

The `Dc\dc.exe` file that sits uncompressed on the CD is **not** the installed program. On the copies examined it was a damaged duplicate of it. If you cannot run the original installer, extract the real executable from the CD's InstallShield archives:

```cmd
python tools\is3-extract.py E:\first.z
python tools\is3-extract.py E:\first.z dc.exe C:\Games\Dark Colony\dc.exe
```

The first command lists the archive; the second extracts one entry. `first.z`, `second.z` and `third.z` each contain a copy of `dc.exe`.

## Building

From a command prompt in this folder:

```cmd
build-native.cmd "C:\Games\Dark Colony\dc.exe" "C:\Games\Dark Colony Native"
```

The first argument is your installed `dc.exe`. The second is an output folder; it is created if it does not exist. The script:

1. builds the translator (`build\lift-program.exe`) if needed;
2. translates `dc.exe` into C++ under `<output>\gen` (about 3,100 functions);
3. compiles the generated code and the runtime, and links `<output>\dc-native.exe`.

A full build takes a few minutes. After changing only the runtime, add `--runtime-only` to recompile it and relink without translating again.

The generated code and the executable come from your `dc.exe`. Keep them for your own use and do not redistribute them.

## Running

Pass the path of your installed `dc.exe`:

```cmd
"C:\Games\Dark Colony Native\dc-native.exe" "C:\Games\Dark Colony\dc.exe"
```

`dc-native.exe` reads `dc.exe` only as data: it checks the hash, loads its data sections and resources, and runs the translated code. No x86 instruction from the original executable is executed. The game folder becomes the working directory, so saves and settings of the original game stay where they were.

The game still reads part of its content (videos, encyclopedia) from the CD, like the original. Keep the CD in the drive or mount an image of it. The encyclopedia is also looked up in an `encyclo` folder inside the game folder first, which helps if the files on your CD are damaged (see [Known issues](#known-issues)).

A log of each run is written next to `dc-native.exe` as `dc-native.log`. A second instance running at the same time writes `dc-native-<process id>.log`.

## Settings

Settings live in `dc-native.ini`, next to `dc-native.exe`. The file is created with comments on first run. You can edit it in any text editor or use the in-game window.

### In-game settings window

Press **F10** (configurable) to open it on top of the game. You can also open it from the window menu: right-click the title bar. The game is paused while the window is open.

- **Video** tab: window size, fullscreen, scaling mode and smoothing.
- **Controls** tab: the game's commands with their original keys and the key you use. Double-click a command, then press a key or mouse button to assign it. If the key is already in use, the two commands swap keys.

**OK** applies and saves the changes. **Cancel** or Esc discards them. F12 is not used for this window because it is the game's own save key.

The window menu also offers 1×, 2× and 3× sizes, fullscreen, the scaling modes, smoothing, and a shortcut that opens `dc-native.ini` in Notepad. **Alt+Enter** toggles fullscreen.

### `[Video]`

| Key | Values | Default |
| --- | --- | --- |
| `Width`, `Height` | size of the game area in the window, in pixels (the game draws at 640×480) | `1280`, `960` |
| `Mode` | `Window`, or `Fullscreen` (borderless, on the monitor of the window) | `Window` |
| `Scale` | `Fit` keeps 4:3, `Stretch` fills the area, `Integer` uses whole multiples of 640×480 | `Fit` |
| `Filter` | `Sharp` (crisp pixels) or `Smooth` (interpolated) | `Sharp` |

Resizing the window, the window menu and Alt+Enter rewrite this section, keeping your comments and controls.

### `[Controls]`

Each line maps a physical key or button to what the game receives: `Physical=Original`.

```ini
[Controls]
; WASD scrolls the camera; the original arrow keys take over W, A, S and D.
W=Up
A=Left
S=Down
D=Right
Up=W
Left=A
Down=S
Right=D
```

Names: letters and digits, `F1`–`F12`, `Up`, `Down`, `Left`, `Right`, `Space`, `Enter`, `Escape`, `Tab`, `Shift`, `Ctrl`, `Alt`, `Home`, `End`, `PageUp`, `PageDown`, `Insert`, `Delete`, `Backspace`, `Num0`–`Num9`, `Mouse1`, `Mouse2`, `Mouse3`. Keys and mouse buttons can be mapped to each other in any combination. A key mapped to a mouse button clicks at the current pointer position.

The game's main mission shortcuts are: `A` move and attack, `M` move without attacking, `S` stop, `P` patrol, `W` waypoints, `O` options, `X` surrender, `F11` load, `F12` save, and `Enter` for special actions.

### `[Interface]`

`SettingsKey` is the key that opens the settings window (`F10` by default).

### `[Media]`

`CdAudio` is the path of a `.cue` file of a BIN/CUE image of the game CD with its audio tracks. The game's music then plays from that image, as the original played the CD's audio tracks. A folder named `music` next to the game data, with 16-bit PCM WAV files named by track number, also works. Without either, the game runs without music, as it does with a CD that has no audio tracks.

## Known issues

- Some copies of the CD have damaged files. On the copies examined, four encyclopedia models (`atril.spr`, `beon.spr`, `cybo.spr`, `expl.spr`) and two videos (`COUNCIL.AVI`, `ULTIMATE.AVI`) were damaged. The original game fails on them as well: the translated program keeps the original behaviour. Copying an intact `encyclo` folder into the game folder fixes the encyclopedia.
- The game's font has no accented letters.
- Commands `D`, `E`, `J`, `Q` and `T` are handled by the game during missions, but their purpose has not been confirmed.
- CD music from MDF/MDS images is not supported yet; use BIN/CUE.
- DirectInput and multiplayer (DirectPlay) have not been exercised.
- The settings window cannot be opened during the intro video, which reads the keyboard directly.

## How it works

See [docs/technical-notes.md](docs/technical-notes.md) for the design of the translator and the runtime, and for what was learned about the game along the way.

## Repository layout

| Path | Contents |
| --- | --- |
| `lift-program.cpp` | the translator: code discovery and C++ generation |
| `x86-decoder.h` | the x86-32 instruction decoder used by the translator |
| `pe32-image.h` | reads the PE file: headers, sections, relocations and imports |
| `extra-roots.txt` | extra code entry points that discovery cannot find on its own |
| `runtime/` | the runtime linked with the generated code: CPU model, memory, Win32, DirectDraw, DirectSound, AVI/Cinepak, MCI CD audio and settings |
| `tools/is3-extract.py` | lists and extracts files from InstallShield 3 `.z` archives |
| `build-lifter.cmd`, `build-native.cmd` | build scripts |
| `LICENSE` | the MIT License |

## License

The source code in this repository is released under the [MIT License](LICENSE).

The license covers this project's own code and documentation only. It grants no rights over Dark Colony. The C++ code and the executable that the tool generates are derived from your copy of the game: keep them for your own use and do not redistribute them.

## Legal

Dark Colony is a trademark of its respective owners. This project is not affiliated with or endorsed by them. It distributes no game code or data. To use it, you need your own legally obtained copy of the game.

The `.z` decompressor in `tools/is3-extract.py` follows the algorithm of `blast.c` by Mark Adler (zlib `contrib/blast`).
