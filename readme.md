# Casio CTK-2100 HLE MIDI Renderer & Dumper

A High-Level Emulation (HLE) synthesizer, offline MIDI-to-WAV renderer, and internal Song/Rhythm MIDI extractor for the **Casio CTK-2100** keyboard. It executes the original 2 MB **ARM7TDMI** firmware inside **Unicorn Engine**, emulates the proprietary **AHL** synthesizer hardware (48 voices, PCM16/DPCM decoding, ADSR & pitch envelopes, resonant TPT SVF filter, stereo chorus, and stereo reverb) in Python, and captures the built-in Song Bank (`CMLF`) and Rhythm Bank (`ELMT`) directly into standard `.mid` files.

## Requirements

* Python 3.8+
* [`unicorn`](https://www.unicorn-engine.org/) (`pip install unicorn`)
* Casio CTK-2100 2 MB firmware ROM (**not included**)

## Setup

Place your CTK-2100 ROM in the same folder as the script (or inside `roms/ctk2100.zip`), or pass it explicitly via `--rom`:

* Supported automatic paths (checked in script folder and current working directory):
  * `ctk2100.zip` (containing the 2 MB binary)
  * `ctk2100.ic2` (raw 2 MB binary)
  * `roms/ctk2100.zip`

## Usage

### MIDI-to-WAV Renderer (`ctk2100_midi_player.py`)

```bash
python ctk2100_midi_player.py input.mid [output.wav] [--rom /path/to/ctk2100.zip]
```

#### Examples

```bash
# ROM placed in the same directory; outputs song.wav
python ctk2100_midi_player.py song.mid

# Custom output file and custom ROM location
python ctk2100_midi_player.py song.mid rendered_song.wav --rom ~/roms/ctk2100.ic2
```

### Song Bank & Rhythm MIDI Dumper (`ctk2100_dump_midi.py`)

Captures the internal 110 **Song Bank** tunes (`0..109`) and 150 **Rhythms** (`0..149`, with selectable sections and auto-accompaniment chords) by hooking the firmware's internal MIDI emitter at exact `96 PPQN` timing.

```bash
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
python ctk2100_dump_midi.py --song 0 --rom ~/roms/ctk2100.zip

# Dump Rhythm #0 (Funk 8Bt) with accompaniment chord progression
python ctk2100_dump_midi.py --rhythm 0 --section normal --chord "0:C,2:F,3:G7" --bars 4

# Batch dump all 110 built-in songs
python ctk2100_dump_midi.py --all-songs --out-dir songs_mid
```

## Features

* Runs the unmodified Casio CTK-2100 RTOS and MIDI parser via Unicorn (`ARM7TDMI`, 100 Hz tick).
* 48-voice polyphonic AHL hardware emulation (`44100 Hz` stereo 16-bit WAV output).
* 8-bit DPCM (`fmt=6`) and 16-bit PCM (`fmt=2`) wave decoding with exact loop closure.
* `3e4m` levels, quadratic volume law, and verified `4e4m` envelope (`ENV2`/`ENV4`) and pitch (`Reg 4`) rate scaling.
* Zero-delay-feedback (TPT) 2-pole resonant low-pass SVF filter (`ENV0`) + stereo chorus & reverb (`ENV3`).
* Built-in `CMLF` Song Bank (110 tunes) and `ELMT` Rhythm Bank (150 styles + auto-accompaniment chord engine) extraction to SMF Type-1 `.mid` (`96 PPQN`, preserving Casio `CC 0` Bank Select MSB, Program Changes, and mix/FX CCs).

## Reverse-Engineering Helper (`dump_audio_hw.py`)

`dump_audio_hw.py` is a companion analysis script (optionally using `capstone` for Thumb disassembly) used to inspect ROM tables, tone zones, ADSR profiles, and firmware routines.

## Further Reading

* [`technical_doc.md`](technical_doc.md) — Memory map, RTOS/IRQs, AHL MMIO protocol, empirical envelope/pitch math, and open research topics.
* [`song_rhythm_format.md`](song_rhythm_format.md) — `CMLF` Song Bank, `ELMT` Rhythm Bank, `Timer 2` dynamic tempo, auto-accompaniment chord tables, and internal MIDI capture pipeline.

## License & Disclaimer

This project's source code and technical documentation are licensed under the **MIT License** — see [`LICENSE`](LICENSE) for details. The external dependency [`unicorn`](https://www.unicorn-engine.org/) is installed separately by the user and remains governed by its own license (GPLv2).

**Disclaimer:**
* This is an independent reverse-engineering and preservation project for educational and research purposes. It is **not affiliated with, endorsed by, sponsored by, or associated with Casio Computer Co., Ltd.** or Renesas Electronics / NEC Corporation.
* "Casio", "CTK-2100", "AHL", and related names are trademarks or registered trademarks of their respective owners, used strictly for identification and compatibility purposes.
* **No firmware ROMs, wave samples, or copyrighted MIDI/audio files are included in this repository.** Users must supply a firmware dump extracted from hardware they legitimately own.
* **AI disclosure:** This project was made with **Gemini 4 Hydrogen**.