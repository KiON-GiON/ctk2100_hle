# Casio CTK-2100 HLE MIDI Renderer & Dumper

A High-Level Emulation (HLE) synthesizer, offline MIDI-to-WAV renderer, and internal Song/Rhythm MIDI dumper for the **Casio CTK-2100** keyboard. It executes the original 2 MB **ARM7TDMI** firmware inside **Unicorn Engine**, emulates the proprietary **AHL** synthesizer hardware (48 voices, PCM16/DPCM decoding, ADSR & pitch envelopes, resonant TPT SVF filter, stereo chorus, stereo reverb, and output speaker EQ), and captures the built-in Song Bank (`CMLF`) and Rhythm Bank (`ELMT`) directly into standard `.mid` files.

The project provides two implementations sharing the same emulation architecture:
* **Native C11 executables (`src/`):** High-performance port (`~16–21×` real-time rendering) linking directly against `libunicorn` using `uc_mmio_map`, zero-overhead JIT execution (`count=0`), and native C audio DSP. Ideal for end-user binary releases without requiring Python.
* **Python reference scripts (`*.py`):** Kept as the **development and reverse-engineering baseline** for fast iteration, debugging, and prototyping new firmware/DSP findings before porting verified features to C.

## Requirements

* **Pre-built C Releases (Windows x64):** No Python installation required — just the executables (`ctk2100_midi_player.exe`, `ctk2100_dump_midi.exe`), `unicorn.dll`, and your ROM.
* **Building from source (C):** C11 compiler (Visual Studio 2022 MSVC, MinGW-w64, GCC, or Clang), CMake 3.16+, and Unicorn Engine `>= 2.0.1` (automatically detected from `pip install unicorn`, or passed via `-DUNICORN_DIR=...`).
* **Python reference scripts:** Python 3.8+ and [`unicorn`](https://www.unicorn-engine.org/) (`pip install unicorn`). `capstone` is optional for Thumb disassembly in `dump_audio_hw.py`.
* **Firmware:** Casio CTK-2100 2 MB firmware ROM (**not included**).

## Setup

Place your CTK-2100 ROM in the same folder as the executable/script (or inside `roms/ctk2100.zip`), or pass it explicitly via `--rom`:

* Supported automatic paths (checked in working directory and executable/script folder):
  * `ctk2100.zip` (containing the 2 MB binary; supported natively by both C and Python via built-in DEFLATE + CRC-32 loader)
  * `ctk2100.ic2` / `ctk2100.bin` (raw 2 MB binary)
  * `roms/ctk2100.zip`

## Building from Source (C)

CMake automatically locates Unicorn's `include/` and `lib/` directories from your active Python `unicorn` package (or via `-DUNICORN_DIR=<path>`). On Windows, if the Python package only provides the static `unicorn.lib`, CMake dynamically links against `unicorn.dll` instead (directly on MinGW, or by generating a lightweight `unicorn_dll.lib` import library from `unicorn.dll`'s exports via `lib.exe` on MSVC) and copies `unicorn.dll` next to the executables so both binaries stay small and share a single DLL.

```bash
# Visual Studio 2022 (from x64 Native Tools Command Prompt)
cmake -B build -A x64
cmake --build build --config Release

# MSYS2 MinGW64 / GCC / Clang
cmake -B build_mingw -G "MinGW Makefiles" -DCMAKE_BUILD_TYPE=Release
cmake --build build_mingw
```

*(If CMake cannot auto-detect Python's `unicorn` package, pass `-DUNICORN_DIR=/path/to/unicorn` during configuration.)*

## Usage

### MIDI-to-WAV Renderer

**C binary (`ctk2100_midi_player`):**
```bash
ctk2100_midi_player input.mid [output.wav] [--rom /path/to/ctk2100.zip] [--gain <val>] [--no-eq]
```

* `--rom <path>`: Path to CTK-2100 ROM (`.zip` or 2 MB `.ic2`/`.bin`)
* `--gain <val>`: Linear output gain multiplier before soft-limiting (default: `1.0`)
* `--no-eq`: Bypass the firmware's 4-stage output speaker compensation EQ for a flat frequency response

**Python baseline (`ctk2100_midi_player.py`):**
```bash
python ctk2100_midi_player.py input.mid [output.wav] [--rom /path/to/ctk2100.zip]
```

#### Examples

```bash
# ROM placed in the working directory; outputs song.wav
ctk2100_midi_player song.mid

# Boost quiet MIDI files and bypass speaker EQ
ctk2100_midi_player song.mid rendered_song.wav --gain 2.0 --no-eq --rom ~/roms/ctk2100.ic2

# Python reference run
python ctk2100_midi_player.py song.mid rendered_song.wav --rom ~/roms/ctk2100.zip
```

### Song Bank & Rhythm MIDI Dumper

Captures the internal 110 **Song Bank** tunes (`0..109`) and 150 **Rhythms** (`0..149`, with selectable sections and auto-accompaniment chords) by hooking the firmware's internal MIDI emitter at exact `96 PPQN` timing.

```bash
# C binary
ctk2100_dump_midi [--song N | --rhythm N | --all-songs | --all-rhythms] [options]

# Python baseline
python ctk2100_dump_midi.py [--song N | --rhythm N | --all-songs | --all-rhythms] [options]
```

#### Options & Examples

* `--rom <path>`: Path to CTK-2100 ROM (`.zip` or 2 MB `.ic2`/`.bin`)
* `--section <sec>`: Rhythm section (`normal`, `var`, `fill1`, `fill2`, `intro`, `ending`, or `0..5`)
* `--chord <spec>`: Single chord (`C`, `Am7`, `C/G`) or per-bar progression (`"0:C,2:F,3:G7"`) to trigger Bass & Chord accompaniment tracks
* `--bars N`: Number of bars to capture for rhythms (default: `8`)
* `--max-sec S`: Safety timeout in seconds (default: `180`)
* `--out <file>` / `--out-dir <dir>`: Output file (single mode) or directory (batch mode)

```bash
# Dump Song #0 (Twinkle)
ctk2100_dump_midi --song 0 --rom ~/roms/ctk2100.zip

# Dump Rhythm #0 (Funk 8Bt) with accompaniment chord progression
ctk2100_dump_midi --rhythm 0 --section normal --chord "0:C,2:F,3:G7" --bars 4

# Batch dump all 110 built-in songs
ctk2100_dump_midi --all-songs --out-dir songs_mid
```

## Development Workflow (Python Baseline → C Port)

1. **Prototype in Python (`*.py`):** New reverse-engineered firmware behaviors, SysEx commands, or DSP adjustments are implemented and verified first in `ctk2100_midi_player.py` / `ctk2100_dump_midi.py` with the help of `dump_audio_hw.py`.
2. **Port to C (`src/`):** Once validated, changes are ported to the shared `ctk_emu` core (`src/ctk_emu.c`, `src/ctk_emu.h`) and the C tools (`src/ctk2100_midi_player.c`, `src/ctk2100_dump_midi.c`) for native speed and standalone distribution.

## Features

* Runs the unmodified Casio CTK-2100 RTOS and MIDI parser via Unicorn (`ARM7TDMI`, `250 Hz` main tick + `384 Hz`/dynamic `Timer 2` sequencer clock).
* 48-voice polyphonic AHL hardware emulation (`44100 Hz` stereo 16-bit WAV output).
* 8-bit DPCM (`fmt=6`) and 16-bit PCM (`fmt=2`) wave decoding with exact loop closure.
* `3e4m` levels, quadratic volume law, and verified `4e4m` envelope (`ENV2`/`ENV4`) and pitch (`Reg 4`) rate scaling.
* Zero-delay-feedback (TPT) 2-pole resonant low-pass SVF filter (`ENV0`), stereo pan & reverb sends (`ENV3`), stereo reverb (`0x1FFF0062`), and toggleable 4-stage output speaker EQ (DSP registers `0x00..0x0F`).
* Built-in `CMLF` Song Bank (110 tunes) and `ELMT` Rhythm Bank (150 styles + auto-accompaniment chord engine) extraction to SMF Type-1 `.mid` (`96 PPQN`, preserving Casio `CC 0` Bank Select MSB, Program Changes, and mix/FX CCs).
* Native `.zip` (DEFLATE + CRC-32) and raw 2 MB ROM loading in both Python and C without external compression libraries.

## Reverse-Engineering Helper (`dump_audio_hw.py`)

`dump_audio_hw.py` is a companion analysis script (optionally using `capstone` for Thumb disassembly) used to inspect ROM tables, tone zones, ADSR profiles, and firmware routines.

## Further Reading

* [`technical_doc.md`](technical_doc.md) — Memory map, RTOS/IRQs, AHL MMIO protocol, empirical envelope/pitch math, and open research topics.
* [`song_rhythm_format.md`](song_rhythm_format.md) — `CMLF` Song Bank, `ELMT` Rhythm Bank, `Timer 2` dynamic tempo, auto-accompaniment chord tables, and internal MIDI capture pipeline.

## License & Disclaimer

This project's original source code (`*.py`, `src/*.c`, `src/*.h`, `CMakeLists.txt`) and technical documentation are licensed under the **MIT License** — see [`LICENSE`](LICENSE) for details.

The external dependency [`unicorn`](https://www.unicorn-engine.org/) is licensed under **GPLv2**. When running the Python scripts, `unicorn` is installed separately by the user. Pre-built binary releases link dynamically against `unicorn.dll` / `libunicorn` and are distributed as combined works under the terms of **GPLv2**.

**Disclaimer:**
* This is an independent reverse-engineering and preservation project for educational and research purposes. It is **not affiliated with, endorsed by, sponsored by, or associated with Casio Computer Co., Ltd.** or Renesas Electronics / NEC Corporation.
* "Casio", "CTK-2100", "AHL", and related names are trademarks or registered trademarks of their respective owners, used strictly for identification and compatibility purposes.
* **No firmware ROMs, wave samples, or copyrighted MIDI/audio files are included in this repository.** Users must supply a firmware dump extracted from hardware they legitimately own.
* **AI disclosure:** This project was made with **Gemini 4 Hydrogen**.