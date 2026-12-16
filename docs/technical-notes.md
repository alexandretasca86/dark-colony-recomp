# Technical notes

This document explains how the translator and the runtime work and records what was learned about Dark Colony's executable while making it run. Addresses refer to the supported `dc.exe` (SHA-256 `61f2c76f…89646d`, image base `0x00400000`).

## The game executable

- 32-bit PE for Windows 95, built with Watcom C in August 1997. Entry point `0x0044E026`; the window procedure is at `0x0042B78C`.
- Imports DirectDraw, DirectSound, DirectInput, DirectPlay, AVIFile/Video for Windows, WinMM, GDI32, USER32 and KERNEL32.
- The installed binary uses 93 distinct mnemonics: almost all integer instructions, a little x87 and no MMX or SSE.
- Watcom's register calling convention is used internally (arguments in EAX, EDX, EBX, ECX). Calls to Windows are stdcall, except a few cdecl ones such as `ICDecompress`.
- The code contains jump tables, data embedded in the code section, and a few overlapping instructions (a jump into the middle of `TEST AX,imm16` at `0x467B57`).
- `dc16.exe`, shipped alongside, is the 16-bit-colour version of the same game, not a 16-bit Windows program.

## Translator (`lift-program.cpp`)

The translator reads `dc.exe` and writes C++ for the whole program in one pass. It does not use Ghidra or any other external disassembler.

### Code discovery

Discovery starts from the PE entry point and follows:

- direct calls and jumps;
- jump tables, including the `shl reg,2; jmp [reg+table]` form, resolved from the bounds check that precedes them;
- relocated immediates that point into code;
- code pointers stored in data sections (relocations from data into code);
- tables of function pointers embedded in the code section: relocations in code that belong to no decoded instruction and no jump table;
- extra roots listed in `extra-roots.txt`.

The process repeats until no new routine appears. The supported executable yields about 3,100 routines and 129,000 instructions, slightly more than Ghidra finds.

The decoder (`x86-decoder.h`) was checked against Ghidra on the 123,805 instructions both decode. Lengths matched on all of them. Operands matched on all except the 170 that use segment registers, which the flat Win32 model turns into constant selectors.

### Generated code

Each routine becomes a C++ function `F_<address>(Cpu&)`, and each instruction becomes a few statements on the CPU state:

- General registers are a `uint32_t r[8]` array. Flags are computed eagerly by small templates (`Add`, `Sub`, `Logic`, `Inc`, `Shl`, ...).
- Memory is accessed through `Rd<T>`/`Wr<T>` on the guest address space.
- Branches become `goto` to labels named after the original addresses. Instructions that can be reached by fall-through from an overlapping instruction get a label too.
- A routine whose body includes code placed *before* its entry (shared epilogues) starts with `goto L_<entry>`.
- `CALL` pushes the original return address and calls the C++ function directly. `RET` pops it and returns.
- Indirect calls and jumps go through `Dispatch`, which looks the target up in a sorted table of all translated routines. Jump-table jumps become `switch` statements over the known targets.
- Bytes that cannot be decoded or are not supported become traps that log the address and stop with a diagnostic. They do not stop generation.

The output is split into files of about 6,000 instructions (`lifted-NNN.cpp`), plus `lifted.h`, `lifted-table.cpp` (address → function table and import slots) and `lift-report.txt`.

### Host hooks

`kHostHooks` lists game routines that call a runtime function on entry. A hook is emitted only if the bytes at the routine match a signature, so a different `dc.exe` never gets a hook in the wrong place. There is currently one hook: `HostHook_TextFieldEvent` at `0x421874`. See [Input](#input).

### Debugging the translation

- `LIFT_DUMP=1` writes `decoded.tsv`, the decoded instruction listing, for comparison with other tools.
- Building with `DC_NATIVE_FLAGS=-DGUEST_DEBUG_ESP` checks on every `RET` that ESP matches the value at entry and that the popped address is the one the caller pushed. Use `-D`, not `/D`, when running under Git Bash, which rewrites `/D...` as a path.
- `LIFT_CHECK_ALL=1` at generation time adds a stack check after every instruction (by default only after instructions that write ESP). The checks are active in `GUEST_DEBUG_ESP` builds.

## Runtime (`runtime/`)

### Memory and CPU

- At startup the runtime reserves 4 GiB of address space. Guest address `a` is host address `g_memory + a`.
- The PE sections are loaded at their original addresses, so 32-bit pointers and relocations need no adjustment. Stacks, the heap and the runtime's own arena are carved from the same space.
- Each guest thread has its own `Cpu` structure and its own stack and TIB.
- Imports point to host thunks at `0xFFF00000` and above. `Dispatch` sends those addresses to C++ implementations that read their arguments from the guest stack.
- `dc.exe` is used only as data. The runtime checks its SHA-256, loads its sections and resources, and runs the translated code. No original x86 instruction is executed.

### Win32

- **KERNEL32**: files, threads, critical sections, heap, time, and resources read from the image's `.rsrc`.
  - Handles that do not fit in 32 bits are kept in tables, and the guest receives 32-bit identifiers. For example, `FindFirstFile` handles are 64-bit pointers on x64.
- **USER32 and GDI32**: passed to Windows where possible. The translated window procedure is called through a bridge, and mouse coordinates are converted to the game's 640×480 space.
- **WinMM**: `timeGetTime` is the game's only clock. The runtime can freeze it, which is how the settings window pauses the game.

### Graphics: DirectDraw

DirectDraw objects are fake COM objects whose vtables point to host thunks.

- Surfaces of 8 and 16 bits live in guest memory. Palettes, `Blt`/`BltFast` with colour keys, `Flip`, `Lock` and `GetDC` are supported.
- Presentation scales the 640×480 frame into the window according to the video settings.
- `Flip` is paced at 60 frames per second. The original waited for the monitor's vertical retrace, and the game moves the camera once per frame. Without pacing the loop ran at about 200 frames per second, and camera scrolling became unusable.

### Sound: DirectSound

- `IDirectSound` and `IDirectSoundBuffer` are emulated. Buffers live in guest memory, and `Lock` returns direct pointers into them, as DirectSound did with device memory in 1997.
- A mixer thread sums the playing buffers, each with its own rate (8 or 16 bits, mono or stereo), and applies volume in hundredths of a decibel, pan and looping. Duplicated buffers share their data.
- Output goes through `waveOut` as 16-bit stereo at 44.1 kHz.
- The play cursor advances with the mixer, and the write cursor runs about 10 ms ahead.

### Video: AVIFile and Cinepak

The game plays its cutscenes through AVIFile and `ICDecompress`. 64-bit Windows has no Cinepak codec, so the runtime has its own RIFF/AVI reader and its own Cinepak decoder.

- `ICDecompress` is cdecl. Treating it as stdcall killed the decoding thread.
- Playback uses three guest threads linked by pipes and `SuspendThread`/`ResumeThread`. The playback clock follows the audio track, so the intro only plays correctly once DirectSound works.
- The intro looks greyish by design. The game doubles every pixel horizontally and draws only the even lines, over a dark video.

### CD music: MCI

The game plays music as CD audio tracks through MCI. The routines are in a service table filled around `0x0042CC9x`: open `cdaudio`, query the track count, play a track (TMSF, seek to the track and play with no end), stop, and a periodic status check that restarts the music when it stops.

The runtime emulates a `cdaudio` device:

- It supports `MCI_OPEN`, `SET`, `SEEK`, `PLAY` (with `FROM`, `TO`, `NOTIFY`), `STOP`, `PAUSE`, `RESUME`, `STATUS` and `CLOSE`.
- Tracks come from a BIN/CUE image (`[Media] CdAudio` or the `DC_CD_AUDIO` variable) or from numbered WAV files, and are mixed with the DirectSound output.
- Without a source of tracks, opening the device fails and the game continues without music, like the original with a CD that has no audio.

### Input

The game reads messages with `PeekMessageA`, always with filters. It runs five filtered calls per frame: mouse `0x200`–`0x209`, keyboard `0x100`–`0x108`, `WM_SYSCOMMAND`, `WM_SETCURSOR` and `WM_DESTROY`.

- **"Not responding"**: current Windows marks a window as hung when its thread never checks the queue without a filter, even if it is processing messages. This happened with the original executable too. The runtime adds an unfiltered `PM_NOREMOVE` check to every call.
- **Remapping**: the runtime drains the whole Windows queue on each call and applies the key and button mapping. It keeps input messages in its own queue, which serves the game's filters. `GetAsyncKeyState` answers for an original key by checking every physical input mapped to it.
- **Text fields**: the game does not use `WM_CHAR`.
  - `0x0042CE9C` turns each `WM_KEYDOWN` into an internal event stored in a 256-entry ring at `0x4C0520`, with the write index at `0x474610` and the read index at `0x474614`.
  - Letters become type-2 events carrying the character. Arrows and page keys become type-1 events (0 up, 1 down, 2 left, 3 right, 4 page down, 5 page up).
  - The text-field handler `0x421874` (form in EAX, focused field in `[EAX+0x4318]`, event in EDX) treats left-arrow as backspace and ignores the other arrows. A remapped W→Up typed nothing, and A→Left deleted.
  - When it hands over a remapped key-down, the runtime records the physical key for the ring slot about to be written. The hook on `0x421874` turns the event back into the physical key's character when a field has focus.
- **Window menu commands** arrive as `WM_SYSCOMMAND` through the queue. The host handles them before they reach the game, which only handles `SC_SCREENSAVE`.

### Settings

`host-settings.cpp` reads and writes `dc-native.ini` and rewrites only the sections it owns, so user comments survive. A UTF-8 BOM is accepted. `host-settings-dialog.cpp` is the F10 window, a modal Win32 dialog. While it is open the guest thread is blocked inside the host call, the clock is frozen, and the mixer outputs silence.

The commands list comes from two sources:

- the game's button table `intrface\bdf.txt`;
- the in-mission key dispatch at `0x00409F66`–`0x0040A25F`, which handles A, D, E, J, M, O, P, Q, S, T, W, Space and Enter.

A and M toggle the same pair of buttons (`0x21`/`0x23`) and a flag at `+0x46A7`: A turns attack mode on (move and attack), M turns it off.

## Game data notes

- **Where `dc.exe` comes from.** The CD holds three InstallShield 3 archives, one per install size: `first.z` (215 files, the small install), `second.z` (682, medium) and `third.z` (1,800, large). The lists `SMALL.LST`, `MEDIUM.LST` and `LARGE.LST` in the CD's `Dc` folder match them. Each contains `dc.exe` (566,272 bytes, PKWARE DCL "implode") and `dc16.exe`, and the `dc.exe` extracted from any of them has the supported hash. An installation made by the original installer is identical to the contents of `third.z`, except for `hbnfufl.a01`.
- **Archive format.** The header holds the offset of the table of contents at `0x29` and the directory count at `0x31`. The table lists the directories (file count, record size, name), then the files of each directory in order (sizes and data offset at `+3`, record size at `+0x17`, name at `+0x1D`). The same file name appears in several directories (`acar.spr` in `animate` and `sprites`), so the directory table matters.
- **How the game finds its CD.** The installer writes the CD drive letter to `hbnfufl.a01`. At start, `0x00405AA4` reads it and builds the prefix `"%c:\dc\"` (stored at `0x48F880`); the presence of the file `full` marks a full install. The media check `0x004059C0` then:
  1. opens `<CD>\dc\anim.dat` for reading: if that fails, there is no CD;
  2. opens the same file for writing, which must fail on a CD. On a writable folder this open empties `anim.dat`;
  3. creates `<CD>\dc\a<random number>`, which must also fail. On a writable folder the file is left behind, which explains the `Annnnn` files found on one copy of the CD.
- **Files read from the CD** in a full install: videos (`avi`), encyclopedia (`encyclo`, looked up in the installation folder first) and briefing voices (`mission\*.wav`). The rest of the CD's `Dc` folder repeats the installation, plus development leftovers (CVS folders, test scenarios).
- **Virtual CD.** With `[Media] CdFolder`, the runtime maps every path that starts with the drive letter from `hbnfufl.a01` followed by `\dc\` into that folder. Any open for writing, deletion or rename there fails with `ERROR_WRITE_PROTECT`, as on a CD-ROM, so the media check passes and nothing on the disc is changed.
- **Reading the images.** `prepare/disc-image.h` finds the sector layout from where the ISO 9660 volume descriptor lies: 2,048-byte sectors (ISO), 2,352 with data at 16 (Mode 1 raw) or 24 (Mode 2 Form 1, as in the MDF examined), or 2,336 with data at 8.
- **The loose `Dc\dc.exe` on the CD** has the same size and build date as the installed one, but differs by random bit errors concentrated in 31 of its 277 sectors. It is a damaged copy, not another revision.
- **Damaged files on CD copies.** Read errors in old disc images damaged some files:
  - encyclopedia sprites fail the game's own size check in `0x0044B048` ("Bad juice file") and stop the game, which is the original behaviour;
  - `COUNCIL.AVI` and `ULTIMATE.AVI` were damaged in every copy examined.
- The encyclopedia is looked up in the installation folder (`encyclo\*.spr`) before the CD.
- Mission briefings are plain text files in `scenario\<side>\*.txt`. Colour codes start with `~` and lines are wrapped by hand. The game font has no accented characters.

## Environment variables

| Variable | Effect |
| --- | --- |
| `DC_TRACE_IMPORTS=1` | log every imported call |
| `DC_TRACE_CLOCK=1` | log jumps of more than 0.5 s in the game clock |
| `DC_SNAPSHOT_DIR`, `DC_SNAPSHOT_MS` | save a presented frame as BMP into the folder every N ms (default 2000) |
| `DC_AUDIO_DUMP` | write the mixed audio as raw PCM |
| `DC_VIDEO_DUMP` | save one of every 50 decoded video frames as BMP into the folder |
| `DC_CD_AUDIO` | `.cue` file for CD music, an alternative to `[Media] CdAudio` |
| `LIFT_DUMP=1` | (translator) write `decoded.tsv` |
| `LIFT_CHECK_ALL=1` | (translator) emit a stack check after every instruction; active in builds with `GUEST_DEBUG_ESP` |
