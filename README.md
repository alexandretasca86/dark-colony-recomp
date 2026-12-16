# Dark Colony static recompiler

A tool that turns your own copy of **Dark Colony** (SSI, 1997) into a native Windows x64 executable.

The game's `dc.exe` is a 32-bit x86 program written for Windows 95 and DirectX 3–5. It hangs, runs too fast or fails to start on current Windows. This tool translates the whole program to C++ **ahead of time** and compiles it into a 64-bit executable. That executable runs the game's own logic, with a small runtime that stands in for the old Windows and DirectX services.

The translation runs on your machine, from your files. This repository contains no game code or data: you need an original copy of Dark Colony.

## Status

Current version: **1.0.0**.

- The full campaign flow works: intro video, menus, briefings, missions, victory and defeat videos, save and load, sound effects and CD music.
- A complete mission has been played through to victory on Windows 11 x64.
- Multiplayer (DirectPlay) has not been tested.
- Only one revision of `dc.exe` is supported (see [Supported game version](#supported-game-version)).

## What you get

- **Presentation options**: window or borderless fullscreen, any window size, aspect-preserving, stretched or integer scaling, sharp or smoothed pixels.
- **Key and mouse remapping**: any key or mouse button can stand in for any other, for example WASD for camera scrolling. Text fields such as save names still receive the letters you actually type.
- **In-game settings window** (F10 by default): change video options and controls while playing. The game pauses while it is open.
- **Built straight from the CD image**: no installation and no mounted disc. Several damaged copies of the CD can be combined.
- **CD music** from a BIN/CUE image of the game CD.
- Fixes for problems of the original on modern Windows: the "Not responding" hang in the menus, camera scrolling far too fast, and missing Cinepak video support on 64-bit Windows.

## Requirements

- Windows 10 or 11, 64-bit.
- Visual Studio 2022 or the Build Tools for Visual Studio, with the **Desktop development with C++** workload (MSVC x64 tools and a Windows SDK).
- An image of the Dark Colony CD: `.iso`, `.cue` with `.bin`/`.iso` (BIN/CUE), or `.mds`/`.mdf`. The game does not need to be installed, and the image does not need to be mounted.

## Quick start: from the CD image

1. Put an image of your Dark Colony CD in the **`cd_image_goes_here`** folder: an `.iso`, a `.cue` with its `.bin`/`.iso` files, or an `.mds` with its `.mdf`.
2. Run **`build-from-cd.cmd`** (double-click it, or run it from a command prompt in this folder). It takes a few minutes.
3. Start the game with **`output\dc-native.exe`**.

The script:

1. builds the translator (`build\lift-program.exe`) and the preparer (`build\dc-prepare.exe`);
2. prepares the game in `output\game` from the image (see below);
3. translates `dc.exe` into C++ under `output\gen` (about 3,100 functions), compiles it with the runtime, and links `output\dc-native.exe`.

`dc-native.exe` finds the game in the `game` folder next to it. You can move the whole `output` folder anywhere. If your image has music (BIN/CUE with audio tracks), the music is read from the image itself, so keep the image where it was.

To choose other folders, pass the output folder and then the images, or folders of images:

```cmd
build-from-cd.cmd "C:\Games\Dark Colony Native" "C:\Images\Dark Colony.cue"
```

### What the preparation does

`dc-prepare` reads the image directly. It does not install or mount anything.

- **Installation.** It extracts the complete installation from the CD's `third.z` archive into `output\game`. This is what the original installer copies for its largest install, `dc.exe` included. The extracted `dc.exe` must be the supported revision (see below).
- **Content that stays on the CD.** The game reads videos (`avi`), the encyclopedia (`encyclo`) and the briefing voices (`mission\*.wav`) from the CD. These are copied into the same folder, and each file is checked against a list of known good copies (`prepare/cd-files.h`).
- **Settings.** `dc-native.ini` is written with `CdFolder=game`: the runtime then serves the game's CD drive from that folder, as read-only media. If the image is a BIN/CUE with audio tracks, `CdAudio` points to it, and the game's music plays from the image.

Old disc images often have read errors. If you have **several copies** of the CD, put them all in `cd_image_goes_here`, or pass them all on the command line.

Each file is then taken from a copy that decompresses correctly or matches the known good file. The report lists any file that is damaged or missing in every copy. Saved games in `output\game\save` are kept if you prepare again into the same folder.

## Supported game version

The translator works on one specific `dc.exe`: the one the CD's installer archives contain.

```
SHA-256  61f2c76f038a6927defde80a3b848eaed80cb6ac9e596837c25d4840da89646d
size     566272 bytes
```

The `Dc\dc.exe` file that sits uncompressed on the CD is **not** this program. On the copies examined it was a damaged duplicate of it, so the preparer always takes `dc.exe` from the archives.

## Alternative: from an installed game

If Dark Colony is already installed, you can build from its `dc.exe` directly:

```cmd
build-native.cmd "C:\Games\Dark Colony\dc.exe" "C:\Games\Dark Colony Native"
"C:\Games\Dark Colony Native\dc-native.exe" "C:\Games\Dark Colony\dc.exe"
```

To check the hash of an installed copy, run `certutil -hashfile "C:\Games\Dark Colony\dc.exe" SHA256`.

In this case the game reads videos, encyclopedia and voices from its CD drive, like the original. Keep the CD in the drive or mount an image of it. Alternatively, set `CdFolder` in `dc-native.ini` to a folder with a copy of the CD's `Dc` folder.

After changing only the runtime, add `--runtime-only` to `build-native.cmd` to recompile it and relink without translating again.

## Running

`dc-native.exe` reads `dc.exe` only as data: it checks the hash, loads its data sections and resources, and runs the translated code. No x86 instruction from the original executable is executed. The game folder becomes the working directory, so saved games stay in its `save` folder.

The generated code and the executable come from your copy of the game. Keep them for your own use and do not redistribute them.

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

`CdFolder` is a folder that stands in for the game CD, relative to `dc-native.ini`. The preparer sets it to `game`. The game's CD drive (the letter in `hbnfufl.a01`) is then served from that folder, which behaves as read-only media. Without it, the game reads its CD drive like the original.

`CdAudio` is the path of a `.cue` file of a BIN/CUE image of the game CD with its audio tracks. The game's music then plays from that image, as the original played the CD's audio tracks. A folder named `music` next to the game data, with 16-bit PCM WAV files named by track number, also works. Without either, the game runs without music, as it does with a CD that has no audio tracks.

## Known issues

- Some copies of the CD have damaged files. On the copies examined, 16 encyclopedia files of one copy and two videos (`COUNCIL.AVI`, `ULTIMATE.AVI`) of every copy were damaged. The original game fails on damaged encyclopedia models as well: the translated program keeps the original behaviour. Giving the preparer another copy of the CD fixes what that copy has intact. No good copy of `COUNCIL.AVI` and `ULTIMATE.AVI` is known, so they are copied unverified.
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
| `prepare/` | `dc-prepare`: reads CD images (ISO 9660 over ISO, BIN/CUE, MDF), extracts the InstallShield 3 archives, and checks the CD files against known good copies |
| `cd_image_goes_here/` | where you put your CD image (its contents are never committed) |
| `build-from-cd.cmd` | the one-step build from CD images |
| `build-lifter.cmd`, `build-prepare.cmd`, `build-native.cmd` | build scripts for the translator, the preparer and the native executable |
| `LICENSE` | the MIT License |

## License

The source code in this repository is released under the [MIT License](LICENSE).

The license covers this project's own code and documentation only. It grants no rights over Dark Colony. The C++ code and the executable that the tool generates are derived from your copy of the game: keep them for your own use and do not redistribute them.

## Legal

Dark Colony is a trademark of its respective owners. This project is not affiliated with or endorsed by them. It distributes no game code or data. To use it, you need your own legally obtained copy of the game.

The `.z` decompressor in `prepare/installshield3.h` follows the algorithm of `blast.c` by Mark Adler (zlib `contrib/blast`).
