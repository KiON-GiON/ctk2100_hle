# Casio CTK-2100 — Song Bank (`CMLF`), Rhythm Bank (`ELMT`) & MIDI Capture Technical Documentation

## 1. Overview & Terminology (`CMLF` / `CMF` / `ELMT`)

This document details the internal ROM storage formats, sequencer timing, auto-accompaniment chord engine, and Unicorn HLE MIDI capture architecture discovered in the **Casio CTK-2100** firmware (`ctk2100.ic2`).

* **What is `CMLF`?**
  `CMLF` (`0x43 0x4D 0x4C 0x46`) is the undocumented 4-byte ASCII magic signature stored at the start of every built-in Song Bank entry in ROM (`0x181B56B5..0x181F8672`). Its exact expansion is not published by Casio (likely *CASIO MIDI/Music Library File*, acting as Casio's internal wrapper around their **CMF / CASIO MIDI File** song format and User SMF containers).
* **What is `ELMT`?**
  `ELMT` (`0x45 0x4C 0x4D 0x54`) is the standard Casio rhythm element chunk signature used inside Casio style containers (`.AC7` / `.CKF` / `.Z00`). Each built-in CTK-2100 rhythm contains 6 `ELMT` sections (`Normal`, `Variation`, `Fill-In 1`, `Fill-In 2`, `Intro`, `Ending`).

---

## 2. Song Bank Format (`0x181B54D5..0x181F8672`)

* **ROM Base & Handle:** Base pointer `0x181B54D5` (loaded at `0x1800F0FC` from literal `0x1800F4D8`; end address `0x181F8639` at `0x1800F4D4`), accessed via ROM handle `0x057C` (`0x180108FE` checks `cmp r5, #0x6E` for `110` built-in songs `0..109`, switching to handle `0x0580` for User Songs `>= 110`).
* **Index Table (`0x181B54D5..0x181B56B4`):** Array of `u32` offsets relative to `0x181B54D5` (e.g., `0x01E0 -> 0x181B56B5` Song `0` `'Twinkle'`, `0x0901 -> 0x181B5DD6` Song `1` `'Lightly'`, ..., `0x042DAE -> 0x181F8283` Song `109` `'Exe 2-10'`).
* **Chained Contiguous Storage:** All **110** songs sit contiguously from `0x181B56B5` to `0x181F8672` without 4-byte alignment padding (`next_song = cur + total_size`).

### 2.1 `CMLF` Wrapper (`0x3A = 58` bytes)
Skipped by `adds r0, #0x3A` in `0x1800F462`, `0x1800F522`, and `0x1800F540`:

| Offset | Size | Field |
| :--- | :--- | :--- |
| `+0x00` | `4 B` | Magic `"CMLF"` (`43 4D 4C 46`). |
| `+0x04` | `u32` | `total_size` including the `0x3A`-byte wrapper (e.g., `0x0721 = 1825` B for `Twinkle`; `+0x04 == 0x5D` marks an error/unused slot in `0x1800F444`). |
| `+0x08` | `4 B` | Format tag ASCII `"0002"` (`30 30 30 32`) on ROM Song Bank entries (User SMF uploads inside `CMLF` are parsed via `0x1800F162`/`0x1800F1CC`/`0x1800F33A`). |
| `+0x0C` | `5 B` | Zeroes (`00 00 00 00 00`). |
| `+0x11` | `9 B` | ASCII `"A        "` (`41 20*8`). |
| `+0x1A` | `32 B` | `0xFF` padding (`0xFF * 32`). |

### 2.2 `CMLF` Song Payload (`base + 0x3A`)
| Offset (from Payload) | Offset (from `CMLF`) | Field |
| :--- | :--- | :--- |
| `+0x00` | `+0x3A` | `u32 payload_size` (`total_size - 0x3A`, e.g., `0x06E7` for `Twinkle`). |
| `+0x04` | `+0x3E` | `u32 0x00000000`. |
| `+0x08..+0x13` | `+0x42..+0x4D` | 12-byte space-padded ASCII title (read by `0x1800F150`). |
| `+0x14` | `+0x4E` | Time signature byte `(numerator << 3) | denom_pow2` (read by `0x1800F4A4`, decoded at `0x1800F9B4..F9B8`; e.g., `0x22` = `4/4`, `0x1A` = `3/4`). |
| `+0x5C..+0x6B` | `+0x96..+0xA5` | 16 per-channel mix/volume bytes. |
| `+0x6C..+0x7B` | `+0xA6..+0xB5` | 16 per-channel send bytes. |
| `+0x9E` | `+0xD8` | `u32` offset to setup/conductor end (`0x00ED` in `Twinkle`, read by `0x1800F53C`). |
| `+0xA6..+0x125` | `+0xE0..+0x15F` | 16 track descriptors `(u32 offset, u32 length)` relative to `data_base = payload + 0x126` (`CMLF + 0x160`, verified in `0x1800F51E..0x1800F538`). |
| `+0x126..` | `+0x160..` | Track event streams (`[delta_u8] [event]`): notes `0x00..0x7F [note, vel_or_off]`, channel/program commands `0x80..0xEF`, long delta `0xFF <hi> <lo>`, End of Track `0xFC 00`. |

---

## 3. Rhythm Bank Format (`0x18175898..~0x181AF000`)

* **ROM Base & Handle:** Base `0x18175898` (loaded at `0x1800BBB4` via `0x1800BFB4`), accessed via ROM handle `0x054C` (`0x1800BBD0` / `0x1801E6CC`).
* **Index Table (`0x18175898`):** `u16 count = 0x0096` (**150** built-in rhythms, `[0] Funk 8Bt` @ `0x18175B02` .. `[149] Waltz 4` @ `0x181832BC`), followed by `150 × u32` offsets relative to `0x18175898` (read via `0x1800BBBA` at `(idx * 4) + 2`).
* **Per-Rhythm Header:**
  * Header marker (`FF 00 FF FF FF 07 00 00 06`) + `6 × u32` relative offsets pointing to the **6 `ELMT` sections** (`1..6`, indexed by `0x1800BD20`).
  * `0x08` + 8-byte ASCII LCD name (e.g. `"Funk 8Bt"`, `"8BeatPop"`).
  * `0x01 0x01 <sig>` (time signature `(num << 3) | denom_pow2`) + `0x02 0x01 <bpm>` (`u8` BPM, e.g. `114` for `Funk 8Bt`) + `FF 00`.
* **`ELMT` Sections (`0..5` -> `0x1800C6D6(0..5)`):**
  * `0` (`1`): `Normal` · `1` (`2`): `Variation` · `2` (`3`): `Fill-In 1` · `3` (`4`): `Fill-In 2` · `4` (`5`): `Intro` · `5` (`6`): `Ending` (stops at end via `0x1800C868` `cmp r5, #6`).
  * Each `ELMT` contains `"ELMT"`, `u16 chunk_len`, bar/beat/track metadata, and 16-bit phrase/mixer IDs (`20 <n> ...`, `21 <n> ...`, `22 <n> ...`, `FF 00`).
* **Phrase / Pattern Tables (`0x18184800..0x181AF000`):**
  * `0x18184800`: 6-byte mixer/program records referenced by `ELMT`.
  * `0x181857D0..`: 4-byte phrase pointer entries (`01 00 <u16_off>`) indexing raw phrase note streams (`0x18192C00..0x181AF000`), decoded by `0x1801E5E0` (`[cmd/note, vel, delta]`, `0xFF` long delta, `0xFC` end of phrase).

---

## 4. Sequencer Clock, Dynamic Tempo (`Timer 2`) & Auto-Accompaniment

### 4.1 Sequencer Execution & `Timer 2` (`0x2A003524`)
* `IRQ 23` ISR (`0x18001A1A`) increments `[0x0000009C]` monotonically; `0x18002E9C..0x18002EAE` polls the delta via `0x18001B06` and runs `0x180047B6 -> 0x1801457C`.
* **Dynamic Hardware Tempo (`0x180034C6`):** Although `0x18001A2E` initializes `Timer 2` reload to `0x37C0 = 14272` (`384 Hz`) at boot, the sequencer dynamically reprograms `0x2A003524` (reload) and `0x2A003528` (control) from the `512 * 42819 / 4 = 5,480,832 Hz` timer clock:
```math
  $$\text{IRQ23\_Hz} = \frac{5{,}480{,}832}{\text{reload}_{24}} = \frac{\text{BPM} \times 96}{60}$$
  ```
  Verified examples: `28545` $\rightarrow$ `192.00 Hz` (`120 BPM`), `32937` $\rightarrow$ `166.40 Hz` (`104 BPM` for `Twinkle`).
* **Musical Clock (`0x00003550`, stepped by `0x1800EF00`):**
  `ticks_per_beat` (`+0x06`) = `384 >> denom_pow2` (`0x1800EFC8`, `0x1800C34A`), so `ticks_per_meas` (`+0x02`) and `tick_in_meas` (`+0x00`) **always run at exact `96 PPQN` (quarter-note resolution)** regardless of time signature (`4/4` = `384`/bar, `3/4` = `288`/bar, `6/8` = `288`/bar).
  * `+0x04` (`u16`): `measure` · `+0x07` (`u8`): `beat` · `+0x08` (`u8`): `tick_in_beat` · `+0x09` (`u8`): `is_playing` (`0x1800F054`).
* **Sequencer Runtime (`0x00003A84`):** `+0x14` (`0x3A98`) = `clock_running`, `+0x15` (`0x3A99`) = `rhythm_armed` (`1` = `RhythmStep` + Accomp active via `0x18014934`).
* **Song State (`0x00003610`):** `0x1801022A` clears `[0x3610 + 0x54] = [0x3664]` to `0` upon Song Bank completion (`[0x3559]` waits for UI stop notification `0x39`).
* **Metronome / Count-In (`0x00003920`):** `0x180127C4` / `0x1800EF00` emit metronome clicks on `port 0, ch 7` (`notes 33, 34, 37, 42`); count-in runs for 1 measure before `[0x3550]` begins advancing.

### 4.2 Auto-Accompaniment & Chord State (`0x0000341A`, `0x0000636C`, `0x00000550`)
* **Accomp Enable:** `[0x0000341A]` (`[0x3404 + 0x16]`, read by `0x1800EC0A` at `0x1801DA58`). When `0`, `0x1801DA46` skips Bass and Chord 1..5 tracks (`0x00006610`, 8 tracks × `0x28`).
* **Active Chord (`0x0000636C`, defaults `0x1802AFF8`):** Written by `0x1801DD20(ptr)` (typically `0x00000550`, 8 bytes copied to `0x636C + 0x0C..0x13`, also calls `0x1801EB12` to arm chord tracks):
  * `+0x0C` (`buf[0]`): `chord_type` (`0..23`, indexing `0x18022B53` semitone-delta table).
  * `+0x0D` (`buf[1]`): `bass_root` (`0..11`, equal to `chord_root` in root position; slash-chord offsets via `0x18024AA4` + `0x18024BC4` + `0x18025B4A`).
  * `+0x10` (`buf[4]`): `chord_root` (`0 = C .. 11 = B`, `0xFF` = no chord held).
* **Chord Types (`0x18022B53`, Block 0, 24 × 12 B):**
  `0=Maj`, `1=m`, `2=sus4`, `3=aug`, `4=dim`, `5=b5`, `6=7`, `7=m7`, `8=M7`, `9=mM7`, `10=dim7`, `11=m7b5`, `13=aug7`, `14=augM7`, `15=6`, `16=m6`, `17=7sus4`, `18=add9`, `19=madd9`, `20=9`, `21=m9`, `22=7b5`, `23=sus2`.

---

## 5. Internal MIDI Pipeline & Capture Script (`ctk2100_dump_midi.py`)

* **Unified MIDI Bus (`0x180166BC` -> `0x1800651A` -> `0x18002D8C` -> `[0x000000B0]`):**
  All Song Bank (`0x1801136C..`), Rhythm (`0x1800C782..0x1800DC64`), Accompaniment (`0x1801DA46..0x1801E58C`), Keyboard, and Metronome events invoke `0x180166BC(port, status, d1, d2)`, which checks the channel-enable mask at `[0x18021D58 + 0x18]` and calls `0x1800651A`.
  * `0x1800651A` unpacks `sp[0..3] = [status_hi, ch_0_31, d1, d2]` (setting `ch |= 0x10` for `port == 1`), handles internal-only CCs `0x66..0x77` (`r7 = 0` at `0x180065EA..0x1800661C`), checks `0x180064E8` (`[0x18021BD8 + 0x30] != 0` or `[0x0000005C] & 1`), and pushes accepted events (`r0 == 1`, `r7 in (3, 4)`) to `[0x000000B0]` at **`0x180065B8`**.
* **HLE MIDI Capture (`ctk2100_dump_midi.py`):**
  * **Songs (`0..109`):** `0x18013388()` (Song Bank mode) $\rightarrow$ `0x180139EA(idx)` (`SelectSong`) $\rightarrow$ `0x18013040()` (`PlayStop`), capturing at `0x180065B8` until `[0x3664] == 0`.
  * **Rhythms (`0..149`):** `0x1800C7B4(idx)` $\rightarrow$ `0x1800D2D0()` $\rightarrow$ `0x1800D090(0x33B0/0x33D0)` $\rightarrow$ optional Accomp (`[0x341A] = 1` + `0x1801DD20(0x0550)`) $\rightarrow$ `0x1800C71E()` $\rightarrow$ `0x1800C6D6(sec)` $\rightarrow$ `0x18014934()` $\rightarrow$ `0x1800EFE8()` (`ClockStart`).
  * **Zero-Jitter `96 PPQN` Export:** Timestamps derive directly from `[0x3550]` (`measure * ticks_per_meas + tick_in_meas`), paired with the exact tempo (`Timer 2` BPM or `ELMT` BPM) and time signature (`FF 58`) into standard SMF Type-1 `.mid` files (including Casio `CC 0` Bank Select MSB, `Program Change`, `CC 7/10/11/64/91/93`, and `ch 9` drums).