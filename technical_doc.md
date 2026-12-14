# Casio CTK-2100 HLE Synthesizer — Technical Documentation

## 1. Overview

This project implements a High-Level Emulation (HLE) soft-synth for the **Casio CTK-2100** portable keyboard. The original **ARM7TDMI** firmware (`ctk2100.ic2`, 2 MB external NOR flash) is executed directly inside **Unicorn Engine**, while hardware MMIO accesses to the proprietary **AHL (Acoustic & Highly-compressed Large-waveform)** audio block are intercepted and rendered in real time to 16-bit stereo PCM (`44100 Hz`).

---

## 2. SoC & Memory Map

* **SoC:** Renesas / NEC `uPD800468P-012` (ARM7TDMI, ARMv4T little-endian, 48.000 MHz CPU clock).
* **External Flash ROM (`ctk2100.ic2`, 2 MB):** Mapped at `0x18000000..0x181FFFFF` (mirrored at `0x00000000`, `0x08000000`, `0x10000000` at boot).
* **Internal SRAM (64 KB):** `0x00000000..0x0000FFFF` (overlay toggled via bit 0 of `0x2A003E00`).
  * `0x00000060`: Global `IRQ 21` 250 Hz (`4 ms`) tick counter (forced to `5` at boot before VIC IRQs start; `0x180002B8` accumulates `0x06666666 / 0x10000000 = 0.4` per tick to trigger a `100 Hz` sub-task at `0x18003BF4`).
  * `0x0000005C`: System/DSP state flags (`bit 0` = Song/Demo mode, `bit 4` = >50 ticks, `bit 10 (0x0400)` = DSP unmuted >125 ticks = `0.5 s` after boot).
  * `0x00000068`: USB MIDI stream & timeout state (`+0x00` `[0x00B0]` message buffer `0x114` bytes / `260` usable; `+0x04` active flag & `+0x08` last-tick timestamp polled for `> 75` ticks = `300 ms` timeout in `0x180006FE -> 0x1800A092`).
  * `0x00000074`: DSP control state (`+0x00/+0x02` current/target master volume `reg 0x24/0x25`, `+0x04` `0x1FFF0064` shadow, `+0x08` 50-step `0..0x31` crossfade counter, `+0x0C/+0x10/+0x14` prev/cur/target DSP preset word).
  * `0x00000098`: Timer state (`+0x04` = `[0x9C]` monotonic counter incremented by `IRQ 23` and polled via diff by `0x18001B06`).
  * `0x000000B0` / `0x000000B4` / `0x00000C48`: MIDI ring buffer pointers (`struct { u32 tail, head, size, data_ptr }`, initialized via `0x18001B4C` -> `0x18008150`):
  * `[0x00000C50]`: USB MIDI SysEx/message assembler buffer (`0x190 = 400` bytes total, `384` usable; filled by `0x18001DEA` -> `0x18007FD0`).
  * `0x00000104`: VIC critical-section IRQ mask state (`0x18002134` / `0x18002148` save/restore VIC mask via `0x18001328`, not `CPSR.I`).
    * `[0x00000C48]`: USB MIDI IN raw byte buffer (`0xC8 = 200` bytes total, `184` usable bytes; written by `0x180024C4` -> `0x18001BBA`, overflow flags OR'd into `[0x00000148]`, drained by `0x18001DEA`).
    * `[0x000000B0]`: Internal MIDI stream buffer (`0x12C = 300` bytes total, `284` usable bytes; popped by `0x18000768` -> `0x18001C1C`).
    * `[0x000000B4]`: Parsed 4-byte MIDI event queue (`0xC8 = 200` bytes total, `184` usable bytes; `0x18001C7E` drops events when `< 8` bytes free, ~44 events max; popped 1 event per main-loop iteration by `0x18002E5E` -> `0x18001CCC`).
  * `0x000028A0 + ch * 2`: Previous `ENV4` linear target (`u16`) checked by `0x18006D56` to select Attack UP (`0x18006920`) vs. Decay/Release DOWN (`0x18007AE6`, 2× faster) rate encoding; cleared by `0x180069BA`.
  * `0x00004198`: Pending FIFO callback bitmasks (`+0x10` = `ENV4` bitmap set by `0x1800A30C(1, ch)` and processed by `0x1801B972`).
  * `0x0000034C`: Base wave pointer (`0x18073320`).
  * `0x00000518`: `IRQ 21` round-robin dividers (`+0x04` reload `3` = `48 ms` LFO step/fade/waveform `0x1800A1BE`; `+0x0C` reload `3` = `48 ms` `ENV2` + Tremolo `0x1800A218`; `+0x10` reload `3` = `48 ms` Pitch/Vibrato `0x1800A262`; `+0x18` reload `0x19 = 25` ticks = `100 ms` LFO slot GC `0x1800A684`).
  * `0x00000868`: `IRQ 21` deferred callback bitmask dispatched by `0x180094B8` (`bit 0` = `wave_fifo` `0x1800AB4C`, `bit 1` = `ENV4` ADSR `0x1801B972`, `bit 3` = `0x180088D0`, `bit 4` = `pitch_fifo` `0x1800B8C8`).
  * `0x00002A50..0x00002C8F` (`48 × 12` bytes) & `0x00002C90 + ch * 0x20`: LFO phase accumulators, rates, delay/fade-in, and Tremolo/Vibrato outputs.
  * `0x00004198`: Pending FIFO callback bitmasks (`+0x00` = `wave_fifo`, `+0x10` = `ENV4`, `+0x50` = `pitch_fifo`).
  * `0x000043DA + mch * 0xE`: Per-MIDI-channel scaled Pitch Bend & RPN Fine/Coarse Tune.
  * `0x0000459C + mch * 0x20`: Per-MIDI-channel Sostenuto (`CC66`) held-key bitmask (`+0x10`).
  * `0x000062EC + mch * 4`: Pointer to current `0x1802EE18` tone table entry per MIDI channel.
  * `0x00000384..0x000003A4`: Wave-sync & dirty-register / FIFO-lock bitmasks (`0x0384` = `0x034C + 0x38` `wave_fifo` completion bitmap cleared in `0x18006A80`, set in `0x1800779A`, polled by `0x180069A2` to release suspended `ENV4` stage `0x0B`; `0x038C` = oscillator regs, `0x0394`/`0x039C` = `ENV2`/`ENV4`, `0x03A4` = `env_fifo` lock checked at `0x18007848`).
  * `0x00001CA0 + ch * 0x1C`: Oscillator shadow registers (48 voices).
  * `0x000021E0 + ch * 0x10`: DPCM loop shadow parameters (mirrored to `0x1FFE0000`).
  * `0x000024E0 + ch * 0x14`: `ENV0..ENV4` shadow words (5 x 32-bit per voice).
  * `0x00004A2C + ch * 0x3C`: RTOS voice state (`+0x02` note, `+0x03` transposed note, `+0x06` vel, `+0x07` MIDI ch `0..31`, `+0x0F` ADSR profile/layer, `+0x10` `wave_sync_stage` `0..3` from `BASE1 + 0xB0`, `+0x12` mode `0/1/2`, `+0x18` `MAP` patch ID, `+0x1A` `BASE1`/drum index, `+0x1C` `BASE2` `wave_id`, `+0x20` base pitch, `+0x26/+0x28/+0x2A/+0x2C` post-`wave_fifo` loop pitch glide state).
  * `0x0000556C + ch * 0x30`: Voice ADSR/Pitch/LFO state (`+0x03` ADSR stage, `+0x24/+0x2D` pitch envelope state).
  * `0x00005E6C + mch * 0x24`: Per-MIDI-channel state (`CC7`, `CC10`, `CC11`, `CC64`, `CC91`, `CC93`, etc.).
* **Audio / DSP RAM:**
  * `0x1FFE0000..0x1FFE02FF` (`+ ch * 16`): `+0x04` `loop_exp`, `+0x08` `loop_val` (DPCM loop decoder state).
  * `0x1FFE0400..0x1FFE047E`: 64 signed 16-bit DSP registers (`reg 0x00..0x3F`, written via `0x18000E4C`). At boot, `0x18000BBC` copies `reg 0x00..0x25` (`0x4C` bytes) from `0x18072CBC`:
    * `reg 0x00..0x0F` (`0x1FFE0400..041E`): 4-stage cascaded output speaker compensation EQ (3 + 5 + 5 + 3 taps; bypassed via `0x18020DBC` in diagnostic mode `0x1800281A`).
    * `reg 0x10..0x23` (`0x1FFE0420..0446`): 20 static ASIC DSP internal coefficients (`reg 0x1A..0x1D` cleared by `0x18000C54`).
    * `reg 0x24..0x25` (`0x1FFE0448..044A`): Master volume L/R (`0x7FFF`, ramped ±100/tick by `0x18000E5C`).
    * `reg 0x39` (`0x1FFE0472`): Read-only DSP hardware status/level register (`ldrsh` at `0x18000C3C`).
  * `0x1FFE8400..0x1FFEDFFF` (`0x5C00` bytes): Wave RAM upload buffer (initialized from `0x181F8AB2..0x181FE6B2` in `0x180079BA`, writable via `0x18007A54` for User Sampling).
* **Peripherals & Audio MMIO:**
  * `0xFFFFF000..0xFFFFFFFF`: Vectored Interrupt Controller (VIC).
  * `0x2A003500..0x2A00353F`: Hardware timers (`Timer 0` @ `0x3500` reload `0x55A0 = 21920` $\rightarrow$ `IRQ 21`; `Timer 1` @ `0x3510` reload `0x6150 = 24912` $\rightarrow$ `IRQ 22`; `Timer 2` @ `0x3520` reload `0x37C0 = 14272` at boot $\rightarrow$ `IRQ 23`, configured by `0x18001A2E`, with reload `0x2A003524` / control `0x2A003528` dynamically reprogrammed via `0x180034C6` for sequencer tempo `(BPM * 96) / 60 Hz`); `0x2A003E00` SRAM remap register.
  * `0x50000000..0x50000FFF`: USB controller (stubbed; MIDI packets are injected directly into `0x180024C5`).
  * `0x1FFF0000..0x1FFF00FF`: AHL synthesizer bus, FIFOs, envelopes, and DSP control (`0x1FFF0060/62/64`).
  * `0x00000550` / `0x0000636C`: Active chord staging buffer (`8 B`) and Accomp chord state (`+0x0C` type, `+0x0D` bass root, `+0x10` root `0..11`/`0xFF`), updated via `0x1801DD20`.
  * `0x000032EC` / `0x00006610`: Rhythm player state (`+0x08` section `1..6`, `+0x0C` arm, `+0x16` rhythm ID) and `8 × 0x28` rhythm track slots.
  * `0x00003404..0x0000341A`: UI/Synth mode (`+0x08` `[0x340C]`: `0` = Normal/Rhythm, `1` = Song Bank, `5` = Demo) and Accomp ON/OFF (`+0x16` `[0x341A]`, read by `0x1800EC0A`).
  * `0x00003550` / `0x00003920` / `0x00003A84`: Musical clock (`96 PPQN`: `+0x00` `tick_in_meas`, `+0x02` `ticks_per_meas`, `+0x04` `measure`, `+0x09` `playing`), metronome/count-in clock (`0x3920`), and sequencer runtime (`+0x14` `clock_running`, `+0x15` `rhythm_armed`).
  * `0x00003610` / `0x00003684`: ROM Song Bank (`0x3610`, `+0x54 = [0x3664]` active flag) and User Song (`0x3684`) player states.

---

## 3. RTOS Execution, IRQs, and MMIO Atomicity

* **Boot Bypass:** At startup, SRAM `[0x60]` is forced to `5` and `0x18002D10` returns `R0 = 3` so the firmware reaches the main MIDI loop (`0x18002E58`) without external LCD/panel/USB hardware; `300` additional ticks run after `midi_hit` so `[0x5C] bit 10` (`> 125` ticks) unmutes the DSP and initial reverb settles before tick `0`.
* **IRQ Scheduling (`250 Hz / 220 Hz / 384 Hz`):** Timer reloads configured at `0x18001A2E` (`21920`, `24912`, `14272`) derive from the audio/timer clock (`512 * 42819 Hz / 4`):
  * **`IRQ 21` (`250 Hz`, `4 ms`):** Verified by `0x180002FE` (`div 250`), `0x180002B8` (`0.4` accumulator $\rightarrow 100\text{ Hz}$ task `0x18003BF4`), and `0x1800A2B0` (`12` ticks = `48 ms` per voice group).
  * **`IRQ 22` (`220 Hz`):** Callback `0x18000372` is a `bx lr` no-op after init.
  * **`IRQ 23` (`384 Hz` at boot, dynamic `BPM * 96 / 60 Hz`):** Increments `[0x9C]`, driving the main-loop sequencer task `0x180047B6 -> 0x1801457C` via `0x18001B06` (`0x18002EAA`). Writes to `0x2A003524` adjust `IRQ 23` frequency (`5,480,832 / reload`, e.g., `28545` = `192 Hz` @ `120 BPM`, `32937` = `166.40 Hz` @ `104 BPM`).
    * The emulator steps at `250 Hz` (`176`/`177` samples per tick with exact fractional tracking @ `44100 Hz`), accumulating `IRQ 22` (`220/250`) and `IRQ 23` (`irq23_hz/250`, `384` default) phases per tick, with main-loop instruction budgets `(30000 if pkts else 20000)` after `IRQ 21`, `2000` after `IRQ 22`, and `2500` per `IRQ 23`.
* **Main Loop vs. `IRQ 21` & Atomicity Windows:**
  * The main loop (`0x1800048C` $\rightarrow$ `0x18000282`) drains `[0x0C48]` $\rightarrow$ `[0x00B0]` (`0x18001BB2`), pops **at most 1 MIDI event** from `[0x00B4]` via `0x18002E58` (dispatching `0x18006100` and `IRQ 23` task `0x180047B6`, returning to `0x1800029A`), and runs `0x180006D8` (`0x18000768` `[0x00B0]` $\rightarrow$ `[0x00B4]` + `0x180078B6` Key-On dispatcher, exiting at `0x180006EE`). Meanwhile, `IRQ 21` (`0x18000346` $\rightarrow$ `0x180006F0`) drives `0x1800A2B0` (`12`-tick `48 ms` `ENV2` round-robin `0x1800A218` $\rightarrow$ `0x180089CE` + `0x18008978`) and `0x18007998` (FIFO drain + `0x18007B6A` dirty-bit flush).
  * **Critical Non-Atomic Firmware Sequences (Why `0x18002E58` and `0x180006D8` Must Complete Before IRQs):**
    1. **`ENV4` / `[0x039C]` Split Update (`0x18006D56` vs. `0x18006DD0`):** ADSR transitions (`0x1801B436`, `0x1801B492`, `0x1801B540`, `0x1801B5B6`, `0x1801B926`) call `0x18006D56` (which writes `rate`/`target` and immediately sets dirty bit `[0x039C]` via `0x18006D00` while `RUN=0, IRQ_EN=0`) *before* calling `0x18006DD0(ch, 0xC000)` (`RUN=1, IRQ_EN=1`, which exits via `0x18006AB8` without re-marking `[0x039C]`) with IRQs enabled. Preempting between them with `IRQ 21` causes `0x18007B6A` to flush `mov=0, irq=0` and clear `[0x039C]`, permanently freezing the voice at its current envelope level.
    2. **`ENV2` Key-On Split Update (`0x18008A78` vs. `0x1800A218`):** Key-On (`0x18008E20` $\rightarrow$ `0x18008A78`) writes `[0x556C + 6]` (`vel^2`) at `0x18008AD2` *before* writing `[0x4A2C + 0x30]` (`CC7*CC11`) at `0x18008B44` and `env2_cur` (`0x18006C7C`) at `0x18008B6C`. Preempting inside that window lets `IRQ 21` (`0x1800A218`) compute an unscaled `vel^2` target with `RUN=1`, producing sudden attack spikes on soft `CC7/CC11` channels (e.g., `GM PC 49` Strings) until the next `48 ms` pass corrects it.
  * **Emulator Synchronization & USB Injection:**
    * Before `trigger_irq()` or `send_usb4()`, `wait_irq_safe()` finishes active `0x18002E58` (`0x1800029A`), `0x180006D8` (`0x180006EE`), MMIO bus transactions (`0x1800086E..092A`, `0x180009CC..0A44`, `0x18000D80..0E0A`), and IRQ-disabled critical sections (`CPSR & 0x80`, e.g., `0x18002134..2148`), while `trigger_irq()` preserves bus latches and writes `SPSR = cpsr_cur & ~0x20`.
    * `send_usb4()` preserves `R12` (AAPCS scratch), uses `0x1FFEFE00` (outside Wave RAM `0x1FFE8400..0x1FFEDFFF`), and MIDI bursts are fed in `<= 8`-packet batches drained until `[0x0C48]`, `[0x00B0]`, and `[0x00B4]` are empty so Note-Offs are never dropped.
* **ARM IRQ Prologue & VIC Dispatch (`0x18000174` / `0x180014C4`):** `0x18000174` is the ARM IRQ prologue that switches to SVC mode (`CPSR = 0x93`) and calls `0x180014C4` (which services the `IRQ 21` descriptor `0x18020FBC`, clears `0xFFFFF2C8`, and enables nested IRQs while running `0x180019E4 -> 0x18000346 -> 0x180006F0`). `0x18001538`/`0x1800155C` dispatch `IRQ 22` (`0x18001A02`) and `IRQ 23` (`0x18001A1A`).
* **`100 Hz` Sub-task (`0x18003BF4` -> `0x18008600`):** Pure UI/LCD state timer (`0x500` / `0x2900`); does not modify synth or LFO state.
* **Lock Functions (`0x18002134` / `0x18002148`):** Save/restore VIC interrupt masks via `0x18001328` (not `CPSR.I`).
* **Synchronous `IRQ 21` FIFO & ADSR Dispatch (`0x18007998` -> `0x1800772E` -> `0x180094B8`):** `0x1800772E` drains `wave_fifo` (`0x1800AB94`), `pitch_fifo` (`0x1800ABAC`), and `env_fifo` (`0x1800A326`, gated by `[0x03A4]` lock `0x18007848`), then `0x180094B8` dispatches `0x1800AB4C` (wave end), `0x1801B972` (ADSR state machine), and `0x1800B8C8` (pitch step) synchronously inside `IRQ 21`.
  * **USB MIDI SysEx Forwarding (`0x180024C4` -> `0x18001DEA` -> `0x1801BCA6`):** `send_usb4` accepts USB-MIDI SysEx packets (`CIN = 4/5/6/7`, `1..3` bytes) on any cable into `[0x0C48]`. `0x18001DEA` assembles messages in `[0x0C50]` (`0x18007FD0`), passes them through `0x18007C2E`/`0x18007E82` (both always return `0`), and forwards them via `0x18002D8C` to `[0x00B0] -> 0x18000768 -> 0x18009B4A -> 0x1801BCA6` (max `260` bytes in `[0x0068]`). Supported SysEx: GM On/Off/GM2 (`0x1800A0B8`/`A182`/`A184`), GS Reset (`0x1800A186`), GM Master Vol/Tune (`0x1801BB56`), GM2 Reverb (`F0 7F 7F 04 05 01 01 01 01 01 PP VV F7`), and Casio SysEx (`F0 44 ...` -> `0x18003BEC`).
  * **Internal Sequencer MIDI Bus (`0x180166BC` -> `0x1800651A` -> `0x18002D8C` -> `[0x000000B0]`):** All internal Song Bank, Rhythm, Auto-Accompaniment, Keyboard, and Metronome events flow through `0x180166BC(port, status, d1, d2)` into `0x1800651A`, which formats `[status_hi, ch_0_31, d1, d2]` (passing `0x180064E8` at `0x180065B8`) and pushes to `[0x000000B0]`. (See `song_rhythm_format.md` for `CMLF`/`ELMT` layouts and HLE MIDI extraction.)

---

## 4. AHL Hardware MMIO Protocol

### 4.1 Oscillator Bus (`0x1FFF0000..0x1FFF000F`)
Two parallel 16-bit (`strh`) write ports: Bus 0 (`lo=0x00, hi=0x02, ch=0x04, cmd=0x06`) and Bus 1 (`lo=0x08, hi=0x0A, ch=0x0C, cmd=0x0E`). Both write (`0x1800086E`) and read (`0x18000908`) routines poll busy bit `15` (`0x8000`) of `0x1FFF0006` via `0x18000D80`.

> **Important (`0x1800086E`):** Single-register writes set `0x4000` in `cmd` (`0x40xx`), while batched writes (`count >= 2`) set `0x70xx` on Bus 0 and `0x50xx` on Bus 1. Consumers must mask `cmd & 0xCFFF` to strip the `0x3000` bus-pairing bits.

| Reg (`cmd & 7`) | Write Payload (`val = (hi << 16) \| lo`) | Hardware Meaning |
| :--- | :--- | :--- |
| **Reg 0** | `val >> 8` | Absolute ROM address of loop start. |
| **Reg 1** | `val >> 8` (end), `val & 0xFF` (gain) | Absolute ROM end address + `wave_gain = (val & 0xFF) / 32.0`. |
| **Reg 2** | `val >> 8` | Attack start ROM address (arms voice for batch Key-On). |
| **Reg 3** | `cmd & 0xCFFF`: `0x4003`, `0x4043`, `0x4053`, `0x4063` | • `bits 16..0`: Logarithmic pitch (`0x10000` = unity, `6144` units/octave = `512`/semitone).<br>• `bit 23` (`0x00800000`): Continuous pitch ramp enable toward `Reg 4` (`0x4043` updates bits `23..22` only; `0x1800748A` writes `Reg 4` *before* `0x1800750E` writes `0x4043`, so `pitch_rate == 0xFF` instant jumps must resolve during `render()`, not immediately inside `on_write`).<br>• `bit 22` (`0x00400000`): `PITCH_IRQ_EN` / `pitch_fifo` enable (cleared by `0x1800B564` on ramps `> 48 ms`, set by `0x1800B572`/`B57E` on `<= 48 ms`; gates `pitch_fifo` emission when the pitch ramp completes).<br>• `0x4063`: Key-On (`0x20000` single voice, `0x40000` all armed voices).<br>• `0x4053`: `wave_fifo` ack/stop (only emitted by `0x1800778E`; stops one-shot waves with `n_loop == 0`, while looping waves stay active).<br>• `0x4003` with `val == 0`: Voice reset/stop. |
| **Reg 4** | `16..0` target, `23..20` fmt, `31..24` rate | Pitch ramp target (`16..0`), `0x18006A66` flags (`19..17`, from `([BASE2 + slot*8 + 0x12] >> 3) & 7`), format (`23..20`: `0/1` = DPCM `fmt=6` verified at `0x18007288..72C6`, `3/5` = PCM16 `fmt=2`), and `4e4m` pitch rate (`31..24`). |
| **Reg 5 / 6** | `val & 7` / `s16(val >> 8)` | Initial DPCM `init_exp` (written only for `fmt in (0, 1)`) and `init_val`. |

* **Channel `0x30` (`48`) Global Control:** In addition to voice channels `0..47`, `0x1800762C` addresses pseudo-channel `ch = 0x30` for global audio/DSP block control (`0x18007516` writes `cmd = 0x4003, val = 0`; `0x18007B4E` writes `cmd = 0x4063, val = 0` or `0x20000`; `0x18007B30` reads `cmd = 0x00F3`). Voice handlers must check `ch < 48` so `ch = 0x30` does not affect voices.
* **Reads (`cmd & 0x4000 == 0`):** On `reg == 3` (`0x18006BE2`, `0x18007B30`), returns `pitch_reg | (0x00020000 if active else 0)` for `ch < 48` (and `0` for `ch = 0x30`, satisfying `bits 18..17 == 0` in `0x18007B44..7B48`).
* **Key-On Arming Sequence (`0x180078B6`):** `0x18006E8C` initializes `ENV0=0`, `Reg 3=0`, `ENV1=0`, and loads `ENV2`/`ENV4` with `RUN=0, IRQ_EN=0` before `0x4063` fires; `0x180078B6` then calls `0x18007344(ch)` (`mask=0x1C00`) to arm `RUN`/`IRQ_EN` and clear dirty bits `[0x038C..0x03A4]`.
* **`pitch_rate == 0xFF` & `pitch_fifo` (`0x1800B572`/`B57E`/`B582` -> `0x1800B8C8`):** When a pitch envelope segment has `time_ms == 0`, `0x1800B4BA` writes `Reg 4` `pitch_rate = 0xFF` and `0x4043` `0x00C00000` (`RUN | PITCH_IRQ_EN`). Resolving `pitch_rate == 0xFF` inside `render()` must still push `ch` to `pitch_fifo` when `bit 22` is set so `0x1800ABAC -> 0x1800B8C8` immediately advances to the next pitch segment.
* **`Reg 4` `fmt_hw` Mapping & Firmware `loop_val` Stack Bug (`0x18006A2E`, `0x180072C4..72FA`):** `BASE2+0x46` bits `10..7` (`(u16 >> 7) & 0xF`) remap via `0x18006A2E` to `Reg 4` `fmt_hw`: `4 -> 0` (DPCM init-only), `6 -> 1` (DPCM with loop state), `1 -> 5` (PCM16), `else -> 3` (PCM16). `0x18006E8C` loads `init_val/init_exp` for `fmt_hw in (0, 1)` and **only writes `loop_val` (`[sp+0x2c]`) for `fmt_hw == 1`**; for `fmt_hw != 1`, `0x180072E8` zeroes `loop_exp` (`[sp+0x28]`) but leaves `[sp+0x2c]` uninitialized on the stack, leaking the previous voice's `loop_val` into `0x1FFE0008`. Hardware ignores `0x1FFE0000` unless `fmt_hw == 1`; HLE must gate `loop_val`/`loop_exp` on `fmt_hw == 1` (preventing spurious DC offsets on dual-layer tones like `PC 17, 19, 89, 98`).
* **User Sampling Relocation (`0x18006ED8..7086`):** Only `start_addr` in `0x073320..0x073323` (`MSB 63` `T=400..413`) triggers relocation: `0x73320..0x73322` (`T=401..403`) map to the 3 preloaded ROM slots in `0x1F8AB2..0x1FE6B2`, and `0x73323` (`T=400, 404..413`) maps to User Wave RAM (`0x1FFE8400..0x1FFEDFFF`, 24-bit bus `0x0FE8400..0x0FEDFFD`), all with `fmt=6, init_exp=2, wave_gain=4.0` and `loop_addr = end_addr - 7` (from `0x18006FE0` -> `0x1800706A`). Normal ROM waves (`> 0x73323`) skip `0x18006FE0` (`0x18006EE6`) and use `end_addr` verbatim.

### 4.2 FIFOs & Voice End Signaling
* `0x1FFF0022`: `bit 10` (`0x0400`) = `wave_fifo` pending (`0x1FFF0028` returns `0x8000 | ch`, firing once per Key-On when `phase` first reaches `end_addr` even on looping waves; `0x1800776E` writes `0x4053` without clearing SRAM `[0x1CA0 + 0x0C]` `bits 18..17`, sets `[0x00000384]` bit `ch`, and queues `0x1800AB94 -> 0x1800AB4C`, resuming `ENV4` `stg = 0x0B` via `0x1801B8FA` and triggering loop pitch retune via `0x1800B13C`); `bit 11` (`0x0800`) = `pitch_fifo` pending (`0x1FFF002A` returns `0x8000 | ch`, gated by `Reg 3` `bit 22`, triggering `0x1800ABAC` at `0x180077C8`).
* `0x1FFF0046` (`env_fifo`): Read directly at `0x180077F4`, returns `0x8000 | (ch << 3) | 1`.
* **Per-channel FIFO clearing:** When resetting or re-triggering a voice (`0x4063`, `0x4003 val=0`), stale entries for `ch` must be purged from all three FIFOs (`clear_ch_fifos`) to prevent voice-stealing / ADSR state desynchronization. On `0x4053` (`0x1800778E`), only remove stale `wave_fifo` entries for `ch` (and stop the voice only if `n_loop == 0`): never call `clear_ch_fifos`, because `0x1800772E` drains `wave_fifo` (`0x1800776E`) *before* `pitch_fifo` (`0x180077C8`) and `env_fifo` (`0x180077F4`) in the same pass, so wiping all FIFOs on `0x4053` would discard simultaneous pitch/ADSR events and freeze the voice's envelope.

### 4.3 Envelope Bus (`0x1FFF0040..0x1FFF0044`)
32-bit value written via `0x1FFF0040` (lo), `0x1FFF0042` (hi), `0x1FFF0044` (`cmd`):
* `ch = (cmd >> 3) & 0x3F`, `sub = cmd & 7`, `mask = cmd & 0x3C00`:
  * `0x0000`: Full write (including current level `cur`).
  * `0x1C00` (`0x18007344`): Writes `bit 31` (`RUN`) and `bit 15` (`IRQ_EN`) only.
  * `0x3400` (`0x180073CE`): Writes `target`, `rate`, `bit 31`, `bit 15` while preserving `cur`.
* **Reads (`sub == 2` or `sub == 4`):** Returns `cur` (`bits 14..0`), with `bit 31` set if `mask == 0x3800` and the envelope is active & moving.

| Sub | Hardware Function |
| :--- | :--- |
| **`ENV0` (`sub=0`)** | Static low-pass filter (`0x18006E18`, no temporal envelope): `bits 30..24 = (cutoff & 0x78) \| (7 - (res >> 4))`; `0` = bypass (`cutoff >= 0x7F`), minimum `8` when `cutoff < 0x7F`. Driven solely via `0x1800A3BA` (`0x1800A414` melodic `BASE1`, `0x1800A456` drum `0x1806B584`) using `cutoff = base_cut - depth * (1 - tbl[vel]/128)` (`LUT[0x08]` linear). |
| **`ENV1` (`sub=1`)** | Cleared to `0` on Key-On (`0x180070B8`). |
| **`ENV2` (`sub=2`)** | Channel/expression/velocity volume, 15-bit linear (`0..32767`). `target` is `3e4m` (`bits 30..24`), `rate` is `4e4m` (`bits 23..16`), `bit 31` = `RUN`. Driven from quadratic ROM table `0x18022438` (`y = 2i^2`) via `0x1800898E` (`0..0xFFFF`) + `0x1801ADC0` + `0x1800695A`. |
| **`ENV3` (`sub=3`)** | `pan_l` (`9..0`), `cho_send` (`15..10`), `pan_r` (`25..16`), `rev_send` (`31..26`). Panning uses 14-bit sine/cosine table `0x18029594`. |
| **`ENV4` (`sub=4`)** | 7-segment ADSR, 15-bit linear (`0..32767`). `target` `3e4m` (`30..24`), `rate` `4e4m` (`23..16`), `bit 31` = `RUN`, **`bit 15` = `IRQ_EN / FIFO_EN`** (set to `0` by `0x180069BA` on fast release/end-of-release to suppress `env_fifo`). Attack (`cur < target`) steps linearly; Decay/Release (`cur > target`) decays exponentially (`step * max(cur, 1/2048)`). |

### 4.4 DSP Control Bus (`0x1FFF0060..64`) & Register File (`0x1FFE0400..044A`)

* **`0x1FFF0060..64` (`0x18000A8C` / `0x18000AE8`):**
  * `0x1FFF0060`: DSP A / Chorus (`bits 11..8` mode, `bits 7..0` level, `bit 15` busy flag polled by `0x18000E30`). **Unused on CTK-2100** (no hardware Chorus; `0x18000D6A`/`0D6C` are `bx lr` stubs, only sync bit `0x1000` is written).
  * `0x1FFF0062`: DSP B / Reverb (`bits 11..8` mode `0x0..0xE`, `bits 7..0` level/feedback `0x00..0x40` crossfaded over 50 steps `0x31` by `0x18000B56`, `bit 15 = 1`, `bit 12 = 1`).
  * `0x1FFF0064`: `bit 2` (`0x0004`) set from `bit 12` of the preset table `0x18020D90`.
* **11 Reverb Presets (`0x18020D90`, selected by `0x18000D0A` as `val // 12`):**
  * `0`: `0x0000` (Off) · `1`: `0x1020` · `2`: `0x0420` · `3`: `0x1530` · `4`: `0x0820` · `5`: `0x1930` · `6`: `0x1B20` · `7`: `0x0B28` · `8`: `0x0C30` · `9`: `0x0D40` · `10`: `0x1E40`
* **Static DSP Coefficients (`0x18072CBC` $\rightarrow$ `0x1FFE0400..044A`, `reg 0x00..0x25`):**
  * `reg 0x00..0x0F` (Speaker EQ, `Q14` `0x4000 = 1.0`, Stage 0 pole `Q15`): `[19A4 E71C 7CA9 | 3C77 A3C8 4262 5C38 C4AE | 3F66 843F 78FC 7BC1 8837 | 59FD CD23 31C0]`; bypassed in `0x18020DBC` as `[0800 0000 0000 | 4000 0000 0000 0000 0000 | 4000 ... | 4000 0000 0000]`.
  * `reg 0x10..0x23`: `[7000 0200 7FC0 2000 0001 2000 0010 8000 E000 0400 0000 0000 0000 0000 7FF8 0400 0000 4000 0000 0000]`.
  * `reg 0x24..0x25`: `[7FFF 7FFF]` (master L/R).
* **DSP Crossfader (`0x18000CD2` -> `0x18000B56`):** Activated once `[0x5C]` `bit 10` sets (`t > 125` ticks). Runs a 225-tick (`900 ms`) transition: ticks `0..49` fade out old reverb level, ticks `50..174` hold `level = 0` (`500 ms` delay drain), ticks `175..224` fade in new preset. Note that in GM2 Reverb SysEx (`F0 7F 7F 04 05 01 01 01 01 01 PP VV F7`), `PP = 01` (Reverb Time) selects `0x18020D90[VV // 12]` via `0x18000D0A`, while `PP = 00` toggles `bit 24` (`0x1FFF0064` `bit 2`) via `0x18000D4C`.

---

## 5. Verified Empirical Data: Envelopes, Pitch Rates & Wave Formats

### 5.1 Hardware Sample Rate (`F_HW`)
Hardcoded directly in ROM at `0x1800B576`/`0x1800B586` as **`0x0000A743` = `42819 Hz`** (and corroborated by `BASE2` pitch offsets `w=23` @ `16004 Hz` $\rightarrow$ `42972 Hz`, `w=118` @ `32008 Hz` $\rightarrow$ `43113 Hz`). The emulator uses `42818.0` / `42819.0` resampled to `FS = 44100 Hz`.

### 5.2 `3e4m` Level Encoding (`ENV2` & `ENV4` Target)
7-bit target `lvl` (`e = lvl >> 4`, `m = lvl & 0xF`):
```
lin = ((16 + m) << (e + 3)) if e > 0 else (m << 4)   # range 0..31744 (15-bit)
```
Confirmed in `0x1800695A` + `0x1801ADC0`: `0x8000` (half of 16-bit full scale) $\rightarrow$ `0x2800` (log) $\rightarrow$ `3e4m = 0x70` (`16384`, half of 15-bit full scale).
* **`0x1801ADC0` (`lin16 -> log14`) & `0x1801ADE8` (`lin21 -> 10-bit`):** `0x1801ADC0` maps `0..0xFFFF` to `0x0000..0x2FFF`, which `0x1800695A` encodes into `3e4m` (`0..0x7F`, max `31744`).

### 5.3 `4e4m` Rate Math: `ENV2/ENV4` vs. Pitch `Reg 4` (Crucial Difference!)
All three rate encoders handle **`pe == 0` (`0x01..0x0F`) as denormal (`pm`)**, and **`0xFF` as instant jump**, while `pe >= 1` uses `(16 + pm) * 2^(pe - 1)`. However, firmware scaling proves **`ENV2`/`ENV4` advance 4× faster per hardware sample than `Reg 4` pitch**:

1. **`ENV2` / `ENV4` (`0x18006920` Up / `0x18007AE6` Down, divisor `/ 256.0`):**
   * `0x1801ADE8` encodes linear rates into 10-bit `4e6m`. `0x18006920` (`rate_up_4e4m`) encodes `input / 2` (`e_out = e_in + 1`), whereas `0x18007AE6` (`rate_down_4e4m`) encodes `input * 1` (`e_out = e_in + 2`, 2× faster).
   * `0x18006C1A` (`ENV2`) **only** calls `0x18006920` in both directions because `ENV2` is symmetric linear; in `0x18008A4A` (48 ms round-robin `ENV2` smoother), `r0 = (Δ_16 * 29) >> 8 = (Δ_15 * 29) / 128` passes through `0x1801ADE8` and `0x18006920` (`/ 2`), yielding `(16 + pm) * 2^(pe - 1) = (Δ_15 * 29) / 256`.
   * Dividing by **`256.0`** @ `42818 Hz` yields `256 * 256 / (29 * 42818) = 52.8 ms` (matching the 48 ms `IRQ 21` round-robin period and verified on `PC 48` Strings attack, `PC 4` Rhodes decay, `PC 88`, `PC 96`, and `PC 49`):
   ```
   val = ((16 + pm) * (2.0 ** (pe - 1))) if pe > 0 else float(pm)
   env_step = ((val / 256.0) / 32767.0) * (42818.0 / FS)
   ```
   * `0x18006D56` (`ENV4`) calls `0x18006920` (`r0 / 2`) when `prev_target < new_target` (linear Attack) and `0x18007AE6` (`r0 * 1`) when `prev_target >= new_target` (exponential Decay/Release in silicon: `e_step = env_step * max(env_cur, 1.0 / 2048.0)` down to `-66 dB` = smallest nonzero `3e4m` before closing cleanly to `0`).

2. **Pitch `Reg 4` (`0x1800B48A`, divisor `/ 1024.0`):**
   * `0x1800B48A` encodes `(16 + pm) * 2^(pe - 1) = r0` without the `/ 2` shift of `0x18006920`.
   * `0x1800B58A..B594` explicitly computes `r0 = (Δ * 1000 * 1024) / (time_ms * 42819)` (and `(510 * Δ) / 1024` for the 48 ms `0x30` step), proving `Reg 4` divides by **`1024.0`**:
   ```
   val = ((16 + pm) * (2.0 ** (pe - 1))) if pe > 0 else float(pm)
   p_step = (val / 1024.0) * (42818.0 / FS)
   ```
* **Anti-Zero Clamps:** Both `0x18006920` (Attack UP) and `0x18007AE6` (Decay/Release DOWN) force `pm = 1` whenever `(out & 0xF) == 0` (`0x00` is never emitted). Similarly, `0x1800B59A..B5AA` clamps pitch `4e4m` to `>= 0x01` and increments `0 < rate < 0xFF` by `+1`.

### 5.4 Pitch Envelopes & Key-Off Slide (`0x1800B20E`, `0x1800B408`, `0x1800B4BA`, `0x18028308`)
* `BASE1 + 0x04..0x0F` holds 3 `(u16 target, u16 rate)` pitch segments centered at `0x2000` (`(val - 0x2000) << 2` in `6144`/octave units).
* Segment 1 (`+0x08/+0x0A`) runs at Key-On; Segment 2 (`+0x0C/+0x0E`) triggers on Key-Off (`0x1800939E`), e.g., upward +1 octave slide in `GM PC=84` (*Charang*, `T482/483`) and Casio SFX tones (`T558..562`).
* Both `0x1800B20E` (pitch env) and `0x1800B13C` (post-`wave_fifo` loop pitch glide/retune from `BASE2 + 0x02/+0x04`, called solely at `0x1800AB7C`, e.g., `-3` on `PC 5` `wid=231` and `+0x600` = +1 octave on `BASE2[237]`) divide `time_ms` by `0x30` (`48 ms`, rounded via `+0x18`).

### 5.5 DPCM (`fmt=6`) and PCM16 (`fmt=2`) Decoding
* **Wave Bank Start:** `0x18073320`.
* **`fmt=6` (8-bit DPCM):** Attack decodes `start_addr + 2` to `loop_addr + 2` from `(init_val, init_exp)`. Loop decodes `loop_addr + 2` to `end_addr + 1` from `(loop_val, loop_exp)`, closing cleanly with `[loop_val / 32768.0]` (ignoring the trailing return byte at `end_addr + 2`). Step exponents update on even byte offsets via `STEPS = (0, 1, 2, -1)` clamped to `0..7`.

### 5.6 7-Segment `ENV4` ADSR & LFO Engine
* **7-Segment ADSR (`0x1801B3B8..0x1801C20C`, `BASE1 + 0xB8`, stride `0x1C`):**
  * `seg 0`: Initial `ENV4 cur` written directly via `0x18006E00` (`0x1801B9D4`/`BA5E`), not ramped from `0`.
  * `seg 1..4`: Attack (`seg 1`, `0x1801B9D4`/`BA5E`, scaled by `ftr[0xD]` via `0x1800A368`, e.g. `LUT[0x23]` `[64..127]` on `PC 48/49` Strings) and Decay stages (`seg 2..4`, `0x1801B610` with `CC64` half-pedaling/`CC66` sostenuto and `0x1801B540`/`B5B6`, key-follow scaled by `ftr[0xC]`, e.g. `LUT[0x41]`).
  * `seg 5..6`: 2-stage Release (`0x1801B436`/`B492`), plus fast release `0x1801B908` (`0x18028408`/`28508`) and drum choke `0x1801C1F6` (`rate 0x397`).
  * ROM `rate == 0` substitutes `0x03FF` (`4e4m = 0xFF` instant jump); voices with `seg 5 == 0 and seg 6 == 0` (`0x1801B4EC`) terminate immediately after `seg 4`.
* **Dual LFO (`0x1800A1BE..0x1800A684`):** Stepped every `48 ms` inside `IRQ 21` (`0x1800A5A4` phase step via `0x18022638`, `0x1800A5F0` delay & fade-in, `0x1800A64A` waveform interp). Modulates `ENV2` (Tremolo `0x1800A49C`) and pitch (Vibrato `0x1800A50C` + `0x18022738`), scaled by `CC1` (`0x1800AF80`).
* **Wave-Sync Hold (`stg = 0x0B`, `0x1801B3B8` / `0x1801B8FA`):** `0x1800AEAE` copies the low nibble of `BASE1 + 0xB0 + prof*2` into `[0x4A2C + 0x10]` (`54/580` entries nonzero, including `GM PC 2, 5, 6, 14, 34, 41/42 lyr 1, 46, 108, 113..127`). When `1 <= [0x4A2C + 0x10] <= 3` and `stg` reaches that value (e.g., `stg = 1` peak on `PC 5`), `0x1801B3B8` checks `0x180069A2(ch)` (`[0x00000384]`); while `0`, it freezes `ENV4` in `stg = 0x0B` (`11`) until `wave_fifo` sets `0x00000384` and `0x1800AB42 -> 0x1801B8FA` restores the stage to start `seg 2..4` decay (or Key-Off `0x180093F4` transitions to `seg 5` Release).

---

## 6. Key ROM Tables

* `0x18027200..0x18028100`: Abbreviated LCD ASCII tone names (`St.GrPno`, `GrandPno`, `RockOrg1`, etc.).
* `0x18020D90`: 11-entry (`u32`) Reverb preset table (`0` = Off, `1..10` = Casio reverb types).
* `0x18020DBC`: Bypass speaker EQ table (`0x20` bytes, `b0 = 0x4000`, used by `0x1800281A`).
* `0x18072CBC`: Default DSP boot block (`0x4C` bytes: 4-stage speaker EQ + 20 static DSP coeffs + `0x7FFF` master vol).
* `0x18022438`: Quadratic volume curve (`y = 2i^2`).
* `0x18022538` / `0x18022838`: LFO tables.
* `0x18028308`: Pitch envelope time table (ms).
* `0x18029408`: Key-pan / velocity / key-scaling LUT pointer table (`tbl[0]` L-to-R, `tbl[1]` R-to-L, `tbl[2]` flat `0x80`, `tbl[0x08]` linear `0..127` cutoff velocity curve, `tbl[0x23]` `64..127`, `tbl[0x41]` `96..160`).
* `0x18029594`: 14-bit stereo pan sine/cosine table.
* `0x18029794`: `MAP_EXTRA` (dual-layer / `mode == 1` tone overrides, e.g., Casio `001 STEREO GRAND PIANO`).
* `0x1803130C`: `MELODIC_MAP` (400 entries, stride `0x40`; **`GM PC 0..127` starts at index `219`**). Note: GM single-layer pianos (`PC 0, 1, 2, 4, 5`) are mono-centered (`pan=0x40`, `key_pan=tbl[2]`) and rely on `CC91`/`CC93` for stereo width, whereas 24-polyphony tones (`PC 3`, `PC 18`, `PC 88`, and Casio `MSB > 0` presets like `MAP[15]` `001 STEREO GRAND PIANO`) use dual layers.
  * `GM PC=81` (*Saw Lead*, `MELODIC_MAP[300]`): dual-layer `BASE1[476]` (`+4` semitones $\rightarrow 0$ in `51 ms`, level `0x47`) + `BASE1[477]` (`-4` semitones $\rightarrow 0$ in `51 ms`, level `0x7F`, dominant upward pitch slide).
* `0x1803770C`: `MAP_DRUM`.
* `0x1803FBB4`: `BASE1` (580 tones, stride `0x134`): `+0x10..+0xAF` (`16 × 10`-byte key-split regions: `u16 wid`, `u16 flags`, `u8 key_lo`, `u8 key_hi`, ...), `+0xB0..+0xB7` (`4 × u16`, low nibble = `wave_sync_stage`), `+0xB8..+0x127` (`4 × 0x1C`-byte 7-segment ADSR profiles), `+0x12C/+0x12D` key-follow indices.
* `0x1806B584`: Drum table (140 entries, stride `0x38`).
* `0x1806D424`: `BASE2` wave headers (270 entries, stride `0x4C`): `+0x00` `s16` initial pitch offset (`0x1800B5D2`), `+0x02/+0x04` `s16` post-`wave_fifo` loop pitch target/time (`0x1800B13C`), `+0x0C..+0x2B` attack/init slots (`+0x0C` `start` delta, `+0x10` `init_val`, `+0x12` `init_exp` + `Reg 4` `19..17`), `+0x2C..+0x43` loop/end slots (`+0x2C >> 8` `loop` delta, `+0x30` `end` delta, `+0x34` `loop_val`, `+0x36` `loop_exp`), `+0x44` root/rate, `+0x46` `(u16 >> 7) & 0xF` format, `+0x48` `wave_gain`.
* `0x1807244C`: `BASE3` (stride `8`): `+0x00` `u32` base wave offset added to `[0x034C]` (`0x073320`) + `BASE2` deltas (`0x1800ABE2` / `0x1800ACA0`).
* `0x181F8AB2..0x181FE6B2`: Initial `0x5C00`-byte User Wave RAM block copied to `0x1FFE8400` in `0x180079BA`.
* `0x180223D8`: SysEx pattern table (`13`-byte stride, `0x18007C2E`).
* `0x18022638` / `0x18022738` / `0x18022938`: LFO phase increment, vibrato curve, and tuning tables.
* `0x18025DE4` / `0x18025E64` / `0x18025EE4`: Bank MSB flags (Melodic `128`B, Drum `128`B) and Melodic bank slot index (`128`B; `13` active slots: `MSB 0..9, 16, 32, 63`).
* `0x18025F64..0x18026C64`: `13` Melodic bank tables (`128 × u16 tone_id` per bank).
* `0x18026C64`: Drum kit bank table (`128 × u16 tone_id`, used by MIDI ch `8, 9, 0x19` and fallback banks).
* `0x18028208`: `256`-byte note clamp/transpose LUT.
* `0x18028408` / `0x18028508`: Fast release rate tables (`0x1801B908`).
* `0x1802EE18` (`430` entries up to `0x1803130C`, stride `0x16`): Master tone directory (`+0x02` `u16 map_id`, `+0x04` `(b >> 1) & 0xF = mode`).
* `0x18022A4C` / `0x18022B20` / `0x1802AFF8`: Default RAM initializers for Rhythm state (`0x32EC`), Accomp state (`0x33B0/0x33D0`), and Chord state (`0x636C`).
* `0x18022B53` / `0x18023D53` / `0x18023F93` / `0x18024AA4` / `0x18024BC4` / `0x18025B4A`: Accompaniment chord-transposition semitone tables (`24` root-position chord types at `0x18022B53`, slash-chord tables at `0x18024AA4`/`0x18024BC4`, chromatic mod-12 LUT at `0x18025B4A`).
* `0x18175898..~0x181AF000`: Rhythm Bank (`u16 count = 150` + `u32` offsets), `ELMT` headers (`0x18175B02..0x181834xx`), mixer table (`0x18184800`), phrase offset table (`0x181857D0..`), and rhythm phrase data (`~0x1818F000..0x181AF000`).
* `0x181B54D5..0x181F8672`: Song Bank (`u32` offset index `0x181B54D5..0x181B56B4` + `110` contiguous `CMLF` song containers ending right before User Wave RAM at `0x181F8AB2`).

> **Note:** `MELODIC_MAP`, `MAP_EXTRA`, `MAP_DRUM` and other names were created in the **dump_audio_hw.py** script for easier inspecting.

---

## 7. Known Limitations & Areas for Future Research

1. **ASIC Sample Interpolation (Unverifiable from External ROM):** Sample interpolation happens in hardwired silicon inside the `uPD800468P-012` audio block. The HLE currently uses linear interpolation (`s0 + (s1 - s0) * frac`); whether real hardware uses linear or multi-point interpolation cannot be determined from `ctk2100.ic2` alone.
2. **DSP Engine (`0x1FFF0060..64`, `0x1FFE0400..47E`):** The ROM-side DSP driver (`0x18000A8C..0x18000E94`), `0x1FFE0400..044A` coefficient layout, and all 11 reverb presets (`0x18020D90`) are decoded. Firmware confirms **CTK-2100 has no hardware Chorus** (`0x18000D6A`/`0D6C` are `bx lr` stubs), so `StereoChorus` is disabled (`wet = 0.0`) to match hardware behavior rather than over-chorusing `ENV3` `cho_send > 0`. Dynamic `StereoReverb` (`0x1FFF0062`) and Master Volume (`0x1FFE0448/044A`) are implemented, though the `uPD800468P-012` silicon reverb topology (`mode 0x0..0xE`, `0x1FFF0064 bit 2`) cannot be read from ROM and is approximated empirically by ear in `StereoReverb` (`fb = 0.80 + mode*0.015, damp = 0.25` for `mode < 8`; `fb = 0.87 + (mode - 8)*0.013, damp = 0.15` for `mode >= 8`; `wet = 0.3 * (level / 32.0)`, comb mix `y *= 0.5`). Firmware references also show `0x18072CBC` (4-stage output EQ: Stage 0 sub-bass/headroom, Stage 1 `-2.0 dB` @ ~1 kHz, Stage 2 `-3.1 dB` @ ~240 Hz, Stage 3 `+4.0 dB` high-shelf) is loaded once at boot (`0x18000BBC`) with **no headphone-detect switch** (`0x18020DBC` bypass is only called by factory diagnostics `0x1800281A`).
3. **`ENV0` Filter Calibration (Empirical / Unverified on Hardware):** The firmware side (`0x1800A414` melodic / `0x1800A456` drum -> `0x1800A3BA` -> `0x18006E18`) is 100% verified and outputs velocity-scaled `cut` values (`48..64` on soft Strings, `88..96` on medium-velocity `PC 61` Brass Section) and `res = 64` (`res_nib = 4`) on standard Drums, Rhodes, and Brass via linear `LUT[0x08]`. However, the filter DSP itself lives inside `uPD800468P-012` silicon and cannot be derived from ROM; the current curve `fc = 20000.0 * (2.0 ** ((cut - 120) / 24.0))` and SVF damping `k` mapping in `ctk2100_midi_player.py` are **purely empirical approximations tuned by ear** (without black-box hardware audio measurements).
4. **Internal Demos, Rhythm Patterns & Auto-Accompaniment:** Resolved for Song Bank & Rhythms. All 110 `CMLF` Song Bank tunes (`0x181B54D5..0x181F8672`) and 150 `ELMT` Rhythms (`0x18175898..`)—including `Normal/Variation/Fill/Intro/Ending` sections and `0x0000636C` auto-accompaniment chords—are captured cleanly to SMF Type-1 `.mid` files via `ctk2100_dump_midi.py` (hooking `0x180065B8` at `96 PPQN` via `0x00003550`).
5. **Real-Time Performance:** Pure-Python per-sample DSP (`StereoReverb`, 48-voice loop) currently runs offline; moving the audio render loop to C/Cython/NumPy would allow live low-latency MIDI playback.