import argparse, os, re, struct, time, zipfile
from unicorn import *
from unicorn.arm_const import *

PPQN = 96
SECTIONS = {"normal": 0, "var": 1, "fill1": 2, "fill2": 3, "intro": 4, "ending": 5}
NOTE_MAP = {
    "C": 0, "C#": 1, "DB": 1, "D": 2, "D#": 3, "EB": 3, "E": 4, "F": 5,
    "F#": 6, "GB": 6, "G": 7, "G#": 8, "AB": 8, "A": 9, "A#": 10, "BB": 10, "B": 11,
}
CHORD_TYPES = {
    "": 0, "maj": 0, "M": 0, "m": 1, "min": 1, "sus4": 2, "aug": 3, "+": 3,
    "dim": 4, "b5": 5, "-5": 5, "7": 6, "m7": 7, "min7": 7, "M7": 8, "maj7": 8,
    "mM7": 9, "m(maj7)": 9, "dim7": 10, "m7b5": 11, "m7-5": 11,
    "aug7": 13, "7+5": 13, "augM7": 14, "6": 15, "m6": 16, "7sus4": 17,
    "add9": 18, "madd9": 19, "9": 20, "m9": 21, "7b5": 22, "sus2": 23,
}

def parse_chord_spec(spec):
    if not spec:
        return {}
    sched = {}
    items = spec.split(",") if ":" in spec else [f"0:{spec}"]
    for item in items:
        bar_s, chord_s = item.split(":", 1)
        chord_s = chord_s.strip()
        bass_s = None
        if "/" in chord_s:
            chord_s, bass_s = chord_s.split("/", 1)
        m = re.match(r"^([A-Ga-g][#b]?)(.*)$", chord_s.strip())
        if not m:
            raise ValueError(f"Invalid chord: {item!r}")
        root = NOTE_MAP[m.group(1).upper()]
        ctype = CHORD_TYPES.get(m.group(2).strip())
        if ctype is None:
            raise ValueError(f"Unsupported chord type: {m.group(2)!r} (supported: {', '.join(k for k in CHORD_TYPES if k)})")
        bass = NOTE_MAP[bass_s.strip().upper()] if bass_s else root
        sched[int(bar_s)] = (root, bass, ctype)
    return sched

def load_rom(rom_path=None):
    def _read(path):
        if zipfile.is_zipfile(path):
            with zipfile.ZipFile(path) as z:
                for info in z.infolist():
                    if info.file_size == 2 * 1024 * 1024:
                        return z.read(info)
            raise ValueError(f"No 2 MB ROM inside zip: {path}")
        with open(path, "rb") as f:
            data = f.read()
        if len(data) != 2 * 1024 * 1024:
            raise ValueError(f"Invalid ROM size: {path}")
        return data

    if rom_path:
        return _read(rom_path)
    base = os.path.dirname(os.path.abspath(__file__))
    for d in (base, os.getcwd()):
        for name in ("ctk2100.zip", "ctk2100.ic2", "ctk2100.bin", os.path.join("roms", "ctk2100.zip")):
            p = os.path.normpath(os.path.join(d, name))
            if os.path.isfile(p):
                return _read(p)
    raise FileNotFoundError("ROM not found; pass --rom <path>.")

def write_vlq(val):
    out = [val & 0x7F]
    val >>= 7
    while val:
        out.append((val & 0x7F) | 0x80)
        val >>= 7
    out.reverse()
    return bytes(out)

def write_smf(path, events, bpm, sig_byte, total_ticks):
    num = max(1, sig_byte >> 3) if sig_byte else 4
    den = (sig_byte & 7) if sig_byte else 2
    us_per_q = max(100000, int(round(60_000_000.0 / max(20, bpm))))

    tracks = []
    # Track 0: tempo & time signature
    t0 = bytearray()
    t0.extend(b"\x00\xFF\x58\x04" + bytes((num, den, 24, 8)))
    t0.extend(b"\x00\xFF\x51\x03" + us_per_q.to_bytes(3, "big"))
    t0.extend(b"\x00\xFF\x2F\x00")
    tracks.append(bytes(t0))

    by_ch = {}
    for seq, (tick, ch32, status_hi, d1, d2) in enumerate(events):
        by_ch.setdefault(ch32, []).append((tick, seq, status_hi, d1, d2))

    for ch32 in sorted(by_ch):
        if not any(st == 0x90 and d2 > 0 for _, _, st, _, d2 in by_ch[ch32]):
            continue
        port, ch = ch32 >> 4, ch32 & 0x0F
        tb = bytearray()
        name = f"{'Song' if port else 'Kbd/Rhy'} Ch {ch + 1}".encode("ascii")
        tb.extend(b"\x00\xFF\x03" + write_vlq(len(name)) + name)
        tb.extend(b"\x00\xFF\x21\x01" + bytes((port,)))
        last_tick = 0
        active_notes = set()
        for tick, _, st, d1, d2 in by_ch[ch32]:
            dt = max(0, tick - last_tick)
            last_tick = tick
            tb.extend(write_vlq(dt))
            if st in (0xC0, 0xD0):
                tb.extend(bytes((st | ch, d1)))
            else:
                tb.extend(bytes((st | ch, d1, d2)))
                if st == 0x90 and d2 > 0:
                    active_notes.add(d1)
                elif st == 0x80 or (st == 0x90 and d2 == 0):
                    active_notes.discard(d1)
        end_tick = max(last_tick, total_ticks)
        for note in sorted(active_notes):
            dt = max(0, end_tick - last_tick)
            last_tick = end_tick
            tb.extend(write_vlq(dt) + bytes((0x80 | ch, note, 0)))
        tb.extend(b"\x00\xFF\x2F\x00")
        tracks.append(bytes(tb))

    with open(path, "wb") as f:
        f.write(b"MThd" + struct.pack(">IHHH", 6, 1, len(tracks), PPQN))
        for trk in tracks:
            f.write(b"MTrk" + struct.pack(">I", len(trk)) + trk)

class CtkCapturer:
    def __init__(self, rom_path=None):
        self.diag = [0, 0, 0, 0]  # [irq23_req, irq23_ran, call_47b6, call_ef00]
        self.rom = load_rom(rom_path)
        self.mu = Uc(UC_ARCH_ARM, UC_MODE_ARM)
        for ba in (0x00000000, 0x08000000, 0x10000000, 0x18000000):
            self.mu.mem_map(ba, 0x00200000, UC_PROT_ALL if ba == 0 else (UC_PROT_READ | UC_PROT_EXEC))
            self.mu.mem_write(ba, self.rom)
        for addr, sz in ((0x1FFD0000, 0x20000), (0x1FFF0000, 0x1000), (0x2A003000, 0x1000), (0x50000000, 0x1000), (0xFFFFF000, 0x1000)):
            self.mu.mem_map(addr, sz, UC_PROT_ALL)

        self.ram_on = False
        self.sram0 = bytearray(0x10000)
        self.vic_en = self.vic_raw = self.vic_sel = self.vic_def = 0
        self.vic_vect, self.vic_ctl = [0] * 16, [0] * 16
        self.fast_delay = False
        self.midi_hit = False
        self.in_main_proc = False
        self.capturing = False
        self.in_setup = False
        self.force_setup_emit = False
        self.events = []
        self.dropped = 0
        self.timer_writes = []
        self.acc22 = self.acc23 = 0.0
        self.irq23_hz = 384.0
        self.cur_t = 0
        self.base_tick = None

        self._setup_hooks()
        self._boot()

    def _get_cur_vect(self):
        if (self.vic_raw >> 21) & 1:
            return 0x18000174
        pending = self.vic_raw & self.vic_en & ~self.vic_sel
        for s in range(16):
            if (self.vic_ctl[s] & 0x20) and ((pending >> (self.vic_ctl[s] & 0x1F)) & 1):
                return self.vic_vect[s]
        return self.vic_def

    def _musical_tick(self):
        tk_m, tpm, meas = struct.unpack("<HHH", self.mu.mem_read(0x3550, 6))
        return meas * (tpm if tpm else 384) + tk_m

    def _setup_hooks(self):
        mu = self.mu
        mu.hook_add(UC_HOOK_CODE, lambda u, a, s, d: self.diag.__setitem__(2, self.diag[2] + 1), begin=0x180047B6, end=0x180047B6)
        mu.hook_add(UC_HOOK_CODE, lambda u, a, s, d: self.diag.__setitem__(3, self.diag[3] + 1), begin=0x1800EF00, end=0x1800EF00)

        def on_unmapped(uc, acc, addr, sz, val, ud):
            pc = uc.reg_read(UC_ARM_REG_PC)
            lr = uc.reg_read(UC_ARM_REG_LR)
            h54c = struct.unpack("<I", uc.mem_read(0x54C, 4))[0]
            h9c8 = struct.unpack("<I", uc.mem_read(0x9C8, 4))[0]
            r32 = uc.mem_read(0x32EC, 0x3C)
            print(f"\n[UNMAPPED] acc={acc} addr=0x{addr:08X} sz={sz} PC=0x{pc:08X} LR=0x{lr:08X}")
            print(f"  0x54C=0x{h54c:08X} 0x9C8=0x{h9c8:08X} 32EC={r32[:16].hex()} 32EC+34={r32[0x34:0x3C].hex()}")
            for i in range(8):
                b = 0x6610 + i * 0x28
                off, act, hdl = struct.unpack("<IBI", uc.mem_read(b + 4, 4) + uc.mem_read(b + 0x16, 1) + uc.mem_read(b + 0x24, 4))
                print(f"  trk[{i}]: act={act} off=0x{off:08X} hdl=0x{hdl:08X}")
            return False

        mu.hook_add(UC_HOOK_MEM_READ_UNMAPPED | UC_HOOK_MEM_WRITE_UNMAPPED | UC_HOOK_MEM_FETCH_UNMAPPED, on_unmapped)

        def on_read_usb(uc, acc, addr, sz, val, ud):
            uc.mem_write(addr, b"\x00\x00\x00\x00")

        def on_read_vic(uc, acc, addr, sz, val, ud):
            if addr == 0xFFFFF000: uc.mem_write(addr, struct.pack("<I", self.vic_raw & self.vic_en & ~self.vic_sel))
            elif addr == 0xFFFFF008: uc.mem_write(addr, struct.pack("<I", self.vic_raw))
            elif addr == 0xFFFFF010: uc.mem_write(addr, struct.pack("<I", self.vic_en))
            elif addr == 0xFFFFF030: uc.mem_write(addr, struct.pack("<I", self._get_cur_vect()))

        def on_read_timer(uc, acc, addr, sz, val, ud):
            if addr in (0x2A003514, 0x2A003524):
                uc.mem_write(addr, b"\x01\x00\x00\x00")

        def on_write(uc, acc, addr, sz, val, ud):
            if addr == 0x2A003E00:
                new_on = bool(val & 1)
                if new_on != self.ram_on:
                    if new_on: uc.mem_write(0, bytes(self.sram0))
                    else: self.sram0[:] = uc.mem_read(0, 0x10000); uc.mem_write(0, self.rom[:0x10000])
                    self.ram_on = new_on
            elif 0x2A003500 <= addr <= 0x2A00353F:
                if addr == 0x2A003524 and (val & 0xFFFF) > 0:
                    self.irq23_hz = 5480832.0 / (val & 0xFFFF)
                if self.midi_hit:
                    self.timer_writes.append((self.cur_t, addr, val))
            elif addr == 0xFFFFF00C: self.vic_sel = val
            elif addr == 0xFFFFF010: self.vic_en |= val
            elif addr == 0xFFFFF014: self.vic_en &= ~val
            elif addr == 0xFFFFF034: self.vic_def = val
            elif addr == 0xFFFFF2C8: self.vic_raw &= ~val
            elif 0xFFFFF100 <= addr < 0xFFFFF140: self.vic_vect[(addr - 0xFFFFF100) >> 2] = val
            elif 0xFFFFF200 <= addr < 0xFFFFF240: self.vic_ctl[(addr - 0xFFFFF200) >> 2] = val

        def on_delay_56(uc, addr, sz, ud):
            if self.ram_on and self.fast_delay and uc.reg_read(UC_ARM_REG_R0) > 2:
                uc.reg_write(UC_ARM_REG_R0, 2)

        def on_midi_emit(uc, addr, sz, ud):
            if not self.capturing:
                return
            r0 = uc.reg_read(UC_ARM_REG_R0)
            r7 = uc.reg_read(UC_ARM_REG_R7)
            if r7 == 0:
                return
            if r0 != 1:
                self.dropped += 1
                return
            sp = uc.reg_read(UC_ARM_REG_SP)
            st, ch32, d1, d2 = uc.mem_read(sp, 4)
            if st < 0xF0:
                if ch32 == 7 and st in (0x80, 0x90) and d1 in (33, 34, 37, 42):
                    return
                if self.in_setup and st == 0xB0 and d1 in (0x78, 0x79, 0x7B):
                    return
                if self.in_setup:
                    mtick = 0
                else:
                    raw_tk = self._musical_tick()
                    if self.base_tick is None:
                        self.base_tick = raw_tk
                    mtick = max(0, raw_tk - self.base_tick)
                self.events.append((mtick, ch32, st, d1 & 0x7F, d2 & 0x7F))

        def on_msg_post(uc, addr, sz, ud):
            if self.force_setup_emit and uc.reg_read(UC_ARM_REG_R0) in (0x15, 0x49, 0x4C, 0x4D, 0x50, 0x55, 0x56):
                uc.reg_write(UC_ARM_REG_R1, uc.reg_read(UC_ARM_REG_R1) | 0x80)

        mu.hook_add(UC_HOOK_MEM_READ, on_read_usb, begin=0x50000000, end=0x50000FFF)
        mu.hook_add(UC_HOOK_MEM_READ, on_read_vic, begin=0xFFFFF000, end=0xFFFFFFFF)
        mu.hook_add(UC_HOOK_MEM_READ, on_read_timer, begin=0x2A003500, end=0x2A00353F)
        mu.hook_add(UC_HOOK_MEM_WRITE, on_write, begin=0x2A000000, end=0xFFFFFFFF)
        mu.hook_add(UC_HOOK_CODE, on_delay_56, begin=0x00000056, end=0x00000058)
        mu.hook_add(UC_HOOK_CODE, lambda u, a, s, d: u.reg_write(UC_ARM_REG_R0, 3), begin=0x18002D10, end=0x18002D10)
        mu.hook_add(UC_HOOK_CODE, lambda u, a, s, d: (setattr(self, "midi_hit", True), setattr(self, "in_main_proc", True)), begin=0x18002E58, end=0x18002E58)
        mu.hook_add(UC_HOOK_CODE, lambda u, a, s, d: setattr(self, "in_main_proc", False), begin=0x1800029A, end=0x1800029A)
        mu.hook_add(UC_HOOK_CODE, on_midi_emit, begin=0x180065B8, end=0x180065B8)
        mu.hook_add(UC_HOOK_CODE, on_msg_post, begin=0x180050BA, end=0x180050BA)

    def _run_main(self, n_insn):
        pc = self.mu.reg_read(UC_ARM_REG_PC)
        t = 1 if (self.mu.reg_read(UC_ARM_REG_CPSR) & 0x20) else 0
        try:
            self.mu.emu_start(pc | t, 0x1FFFFFFF, count=n_insn)
        except UcError as e:
            pc_e = self.mu.reg_read(UC_ARM_REG_PC)
            lr_e = self.mu.reg_read(UC_ARM_REG_LR)
            cpsr_e = self.mu.reg_read(UC_ARM_REG_CPSR)
            regs = " ".join(
                f"R{i}=0x{self.mu.reg_read(r):08X}"
                for i, r in enumerate((UC_ARM_REG_R0, UC_ARM_REG_R1, UC_ARM_REG_R2, UC_ARM_REG_R3))
            )
            print(f"\n[UcError] {e} PC=0x{pc_e:08X} LR=0x{lr_e:08X} CPSR=0x{cpsr_e:08X} {regs}")
            raise

    def _wait_safe(self):
        for _ in range(512):
            if self.in_main_proc or (self.mu.reg_read(UC_ARM_REG_CPSR) & 0x80):
                self._run_main(64)
            else:
                break

    def _trigger_irq(self, bit):
        self._wait_safe()
        if bit == 23 and self.capturing:
            self.diag[0] += 1
        self.vic_raw |= (1 << bit)
        cpsr = self.mu.reg_read(UC_ARM_REG_CPSR)
        if (cpsr & 0x80) == 0 and self._get_cur_vect() != 0:
            if bit == 23 and self.capturing:
                self.diag[1] += 1
            ret_pc = self.mu.reg_read(UC_ARM_REG_PC)
            sentinel = 0x1FFEFF00
            self.mu.reg_write(UC_ARM_REG_CPSR, (cpsr & 0xF0000040) | 0x92)
            self.mu.reg_write(UC_ARM_REG_SPSR, cpsr & ~0x20)
            self.mu.reg_write(UC_ARM_REG_LR, sentinel + 4)
            self.mu.emu_start(0x00000018, sentinel, count=200000)
            self.mu.reg_write(UC_ARM_REG_PC, ret_pc)
            self.mu.reg_write(UC_ARM_REG_CPSR, cpsr)
        self.vic_raw &= ~(1 << bit)

    def step_tick(self):
        self._trigger_irq(21)
        self._run_main(20000)
        self.acc22 += 220
        if self.acc22 >= 250:
            self.acc22 -= 250
            self._trigger_irq(22)
            self._run_main(2000)
        self.acc23 += self.irq23_hz
        while self.acc23 >= 250:
            self.acc23 -= 250
            self._trigger_irq(23)
            self._run_main(2500)
        self.cur_t += 1

    def _boot(self):
        self.mu.emu_start(0, 0x1FFFFFFF, count=3000000)
        self.fast_delay = True
        self.mu.mem_write(0x60, struct.pack("<I", 5))
        for _ in range(500):
            for b, n in ((21, 50000), (22, 5000), (23, 5000)):
                self._trigger_irq(b)
                self._run_main(n)
            if self.midi_hit:
                break
        for _ in range(150):
            self.step_tick()

    def call_thumb(self, addr, r0=0, r1=0, r2=0, r3=0):
        self._wait_safe()
        sentinel = 0x1FFEFF00
        regs = (UC_ARM_REG_R0, UC_ARM_REG_R1, UC_ARM_REG_R2, UC_ARM_REG_R3, UC_ARM_REG_R12, UC_ARM_REG_LR, UC_ARM_REG_PC, UC_ARM_REG_CPSR)
        saved = [self.mu.reg_read(r) for r in regs]
        for reg, val in zip(regs[:4], (r0, r1, r2, r3)):
            self.mu.reg_write(reg, val)
        self.mu.reg_write(UC_ARM_REG_LR, sentinel | 1)
        self.mu.emu_start(addr | 1, sentinel, count=2000000)
        pc_end = self.mu.reg_read(UC_ARM_REG_PC)
        ret = self.mu.reg_read(UC_ARM_REG_R0)
        for reg, val in zip(regs, saved):
            self.mu.reg_write(reg, val)
        if pc_end != sentinel:
            print(f"  [WARN] call_thumb(0x{addr:08X}) ended at PC=0x{pc_end:08X}")
        return ret

    def song_info(self, idx):
        off = struct.unpack_from("<I", self.rom, 0x1B54D5 + idx * 4)[0]
        base = 0x1B54D5 + off
        name = self.rom[base + 0x42 : base + 0x4E].decode("ascii", "replace").strip()
        sig = self.rom[base + 0x4E]
        bpm = struct.unpack_from("<H", self.rom, base + 0x80)[0]
        return name, sig, bpm

    def rhythm_info(self, idx):
        off = struct.unpack_from("<I", self.rom, 0x175898 + 2 + idx * 4)[0]
        base = 0x175898 + off
        elmt = self.rom.find(b"ELMT", base, base + 64)
        name = self.rom[elmt - 16 : elmt - 8].decode("ascii", "replace").strip()
        sig = self.rom[elmt - 6]
        bpm = self.rom[elmt - 3]
        return name, sig, bpm

    def capture_song(self, song_idx, out_path, max_sec=180.0):
        name, sig, bpm = self.song_info(song_idx)
        print(f"Capturing Song {song_idx:03d}: {name!r} (sig=0x{sig:02X}, hdr_bpm={bpm})")
        self.events.clear()
        self.dropped = 0
        self.timer_writes.clear()
        self.call_thumb(0x18013388)            # Enter Song Bank mode
        for _ in range(5):
            self.step_tick()
        self.capturing = True
        self.in_setup = True
        self.force_setup_emit = True
        self.call_thumb(0x180139EA, song_idx)  # SelectSong
        for _ in range(5):
            self.step_tick()
        self.in_setup = False
        self.base_tick = None
        self.diag = [0, 0, 0, 0]
        self.call_thumb(0x18013040)            # PlayStop -> Start
        t_start = self.cur_t
        t_music_start = None
        t_music_end = t_start
        seen_active = False
        last_mt = self._musical_tick()
        stall = 0
        idle_after_stop = 0
        for _ in range(int(250 * max_sec)):
            self.step_tick()
            song_active = self.mu.mem_read(0x3664, 1)[0]
            playing_3550 = self.mu.mem_read(0x3559, 1)[0]
            mt_now = self._musical_tick()
            if mt_now != last_mt:
                if t_music_start is None:
                    t_music_start = self.cur_t
                elif self.force_setup_emit:
                    self.force_setup_emit = False
                t_music_end = self.cur_t
                last_mt = mt_now
                stall = 0
            elif t_music_start is not None:
                stall += 1
            if song_active:
                seen_active = True
            if (seen_active and song_active == 0) or (t_music_start is not None and stall >= 250):
                idle_after_stop += 1
                if idle_after_stop >= 25:
                    break
            elif not playing_3550 and not seen_active and (self.cur_t - t_start > 500):
                break
        self.capturing = False
        self.force_setup_emit = False
        self.call_thumb(0x1800F018)            # ClockStop
        mtick = max(0, last_mt - (self.base_tick or 0))
        dt_s = ((t_music_end - t_music_start) / 250.0) if t_music_start else ((self.cur_t - t_start) / 250.0)
        eff_bpm = ((mtick / PPQN) / (dt_s / 60.0)) if (dt_s > 0 and mtick > 0) else bpm
        reg9c = struct.unpack("<I", self.mu.mem_read(0x9C, 4))[0]
        timer_bpm = round(self.irq23_hz * 60.0 / PPQN)
        print(f"  events={len(self.events)} dropped={self.dropped} mticks={mtick} dur={dt_s:.2f}s eff_bpm={eff_bpm:.1f} timer_bpm={timer_bpm}")
        print(f"  diag: irq23_req={self.diag[0]} irq23_ran={self.diag[1]} call_47b6={self.diag[2]} call_ef00={self.diag[3]} reg9C={reg9c}")
        for ev in self.events[:10]:
            print("   ", ev)
        write_smf(out_path, self.events, timer_bpm if 20 <= timer_bpm <= 300 else bpm, sig, mtick)
        print(f"  Saved: {out_path}")

    def set_chord(self, root, bass, ctype):
        self.mu.mem_write(0x0550, bytes((ctype & 0xFF, bass & 0xFF, 0, 0, root & 0xFF, 0, 0, 0)))
        self.call_thumb(0x1801DD20, 0x0550)

    def capture_rhythm(self, rhy_idx, out_path, bars=8, max_sec=30.0, section=0, chord_sched=None):
        name, sig, bpm = self.rhythm_info(rhy_idx)
        chord_sched = chord_sched or {}
        print(f"Capturing Rhythm {rhy_idx:03d}: {name!r} (sig=0x{sig:02X}, bpm={bpm}, sec={section})")
        self.events.clear()
        self.dropped = 0
        self.call_thumb(0x1800F018)            # ClockStop
        self.capturing = True
        self.in_setup = True
        self.force_setup_emit = True
        self.call_thumb(0x1800C7B4, rhy_idx)   # LoadRhythm
        self.call_thumb(0x1800D2D0)
        self.call_thumb(0x1800D090, 0x33B0)
        self.call_thumb(0x1800D090, 0x33D0)
        for _ in range(5):
            self.step_tick()
        self.mu.mem_write(0x341A, b"\x01" if chord_sched else b"\x00")
        if 0 in chord_sched:
            self.set_chord(*chord_sched[0])
        self.in_setup = False
        self.base_tick = 0
        self.diag = [0, 0, 0, 0]
        self.call_thumb(0x1800C71E)
        self.call_thumb(0x1800C6D6, section)
        self.call_thumb(0x18014934)
        self.call_thumb(0x1800EFE8)            # ClockStart
        t_start = self.cur_t
        last_meas = -1
        rearmed_chord = False
        for _ in range(int(250 * max_sec)):
            self.step_tick()
            if chord_sched and not rearmed_chord and self.mu.mem_read(0x6610 + 0x16, 1)[0] != 0:
                if 0 in chord_sched:
                    self.set_chord(*chord_sched[0])
                rearmed_chord = True
            meas = struct.unpack("<H", self.mu.mem_read(0x3554, 2))[0]
            if meas != last_meas:
                last_meas = meas
                if meas >= 1:
                    self.force_setup_emit = False
                if meas in chord_sched:
                    self.set_chord(*chord_sched[meas])
            if meas >= bars:
                break
        self.capturing = False
        self.force_setup_emit = False
        self.call_thumb(0x1800F018)            # ClockStop
        mtick = self._musical_tick()
        dt_s = (self.cur_t - t_start) / 250.0
        eff_bpm = ((mtick / PPQN) / (dt_s / 60.0)) if (dt_s > 0 and mtick > 0) else bpm
        print(f"  events={len(self.events)} dropped={self.dropped} mticks={mtick} dur={dt_s:.2f}s eff_bpm={eff_bpm:.1f} hdr_bpm={bpm}")
        write_smf(out_path, self.events, bpm, sig, mtick)
        print(f"  Saved: {out_path}")

def safe_name(s):
    return re.sub(r"[^A-Za-z0-9._-]+", "_", s).strip("_") or "untitled"

if __name__ == "__main__":
    ap = argparse.ArgumentParser(description="Capture Casio CTK-2100 Song Bank / Rhythms to MIDI")
    ap.add_argument("--rom", default=None, help="Path to CTK-2100 ROM (.zip or 2 MB .ic2)")
    ap.add_argument("--song", type=int, default=None, help="Song Bank index (0..109)")
    ap.add_argument("--rhythm", type=int, default=None, help="Rhythm index (0..149)")
    ap.add_argument("--all-songs", action="store_true", help="Dump all 110 Song Bank tunes")
    ap.add_argument("--all-rhythms", action="store_true", help="Dump all 150 Rhythms")
    ap.add_argument("--bars", type=int, default=8, help="Bars to capture for rhythm (default: 8)")
    ap.add_argument("--section", default="normal", help="Rhythm section: normal, var, fill1, fill2, intro, ending (or 0..5)")
    ap.add_argument("--chord", default=None, help="Chord or bar progression (e.g. 'C', 'Am7', or '0:C,2:F,3:G7')")
    ap.add_argument("--max-sec", type=float, default=180.0, help="Safety timeout in seconds (default: 180)")
    ap.add_argument("--out", default=None, help="Output .mid path (single song/rhythm)")
    ap.add_argument("--out-dir", default=".", help="Output directory for --all-songs / --all-rhythms")
    args = ap.parse_args()

    sec_id = int(args.section) if args.section.isdigit() else SECTIONS[args.section.lower()]
    chord_sched = parse_chord_spec(args.chord)

    cap = CtkCapturer(args.rom)
    if args.all_songs:
        os.makedirs(args.out_dir, exist_ok=True)
        for i in range(110):
            nm = safe_name(cap.song_info(i)[0])
            cap.capture_song(i, os.path.join(args.out_dir, f"song_{i:03d}_{nm}.mid"), args.max_sec)
    elif args.all_rhythms:
        os.makedirs(args.out_dir, exist_ok=True)
        for i in range(150):
            nm = safe_name(cap.rhythm_info(i)[0])
            cap.capture_rhythm(i, os.path.join(args.out_dir, f"rhythm_{i:03d}_{nm}.mid"), args.bars, args.max_sec, sec_id, chord_sched)
    elif args.song is not None:
        out = args.out or f"song_{args.song:03d}.mid"
        cap.capture_song(args.song, out, args.max_sec)
    elif args.rhythm is not None:
        out = args.out or f"rhythm_{args.rhythm:03d}.mid"
        cap.capture_rhythm(args.rhythm, out, args.bars, args.max_sec, sec_id, chord_sched)
    else:
        ap.print_help()