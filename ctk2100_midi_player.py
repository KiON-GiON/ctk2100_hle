import argparse, math, os, struct, time, wave, zipfile
from collections import deque
from unicorn import *
from unicorn.arm_const import *

FS = 44100
STEPS = (0, 1, 2, -1)

def s16(x):
    x &= 0xFFFF
    return x - 0x10000 if x >= 0x8000 else x

def s8(x):
    return x - 0x100 if x >= 0x80 else x

def rate_step_4e4m(rate_byte):
    if rate_byte == 0xFF:
        return 1.0
    pe, pm = rate_byte >> 4, rate_byte & 0xF
    units_per_hw_sample = (((16 + pm) * (2.0 ** (pe - 1))) if pe > 0 else float(pm)) / 256.0
    return (units_per_hw_sample / 32767.0) * (42818.0 / FS)

def load_rom(rom_path=None):
    def _read_rom_file(path):
        if zipfile.is_zipfile(path):
            with zipfile.ZipFile(path) as z:
                for info in z.infolist():
                    if info.file_size == 2 * 1024 * 1024:
                        return z.read(info)
            raise ValueError(f"No 2 MB ROM found inside zip: {path}")
        with open(path, "rb") as f:
            data = f.read()
        if len(data) != 2 * 1024 * 1024:
            raise ValueError(f"Invalid ROM size ({len(data)} bytes, expected 2 MB): {path}")
        return data

    if rom_path is not None:
        if not os.path.isfile(rom_path):
            raise FileNotFoundError(f"ROM file not found: {rom_path}")
        return _read_rom_file(rom_path)

    script_dir = os.path.dirname(os.path.abspath(__file__))
    candidates = []
    for base_dir in (script_dir, os.getcwd()):
        for name in ("ctk2100.zip", "ctk2100.ic2", "ctk2100.bin", os.path.join("roms", "ctk2100.zip")):
            p = os.path.normpath(os.path.join(base_dir, name))
            if p not in candidates:
                candidates.append(p)
    for path in candidates:
        if os.path.isfile(path):
            return _read_rom_file(path)
    raise FileNotFoundError(
        "Could not find CTK-2100 ROM (ctk2100.zip / ctk2100.ic2 / roms/ctk2100.zip). "
        "Place it in the script folder or pass --rom <path>."
    )

def read_vlq(data, pos, end_pos):
    val = 0
    while pos < end_pos:
        b = data[pos]
        pos += 1
        val = (val << 7) | (b & 0x7F)
        if not (b & 0x80):
            return val, pos
    return val, pos

def parse_mid(path):
    with open(path, "rb") as f:
        data = f.read()
    if len(data) < 14 or data[:4] != b"MThd":
        raise ValueError("Invalid MIDI file (missing MThd header)")
    hdr_len = struct.unpack_from(">I", data, 4)[0]
    fmt, ntracks, division = struct.unpack_from(">HHH", data, 8)
    pos = 8 + hdr_len
    if division & 0x8000:
        fps_i = 256 - (division >> 8)
        fps = 29.97 if fps_i == 29 else float(fps_i)
        smpte_hz = fps * (division & 0xFF)
    else:
        smpte_hz = 0.0

    raw_events = []
    seq = 0
    for _ in range(ntracks):
        while pos + 8 <= len(data) and data[pos:pos + 4] != b"MTrk":
            ck_len = struct.unpack_from(">I", data, pos + 4)[0]
            pos += 8 + ck_len
        if pos + 8 > len(data):
            break
        trk_len = struct.unpack_from(">I", data, pos + 4)[0]
        pos += 8
        end_pos = min(len(data), pos + trk_len)
        abs_tick = 0
        running = 0
        track_cable = 1
        sysex_buf = bytearray()
        while pos < end_pos:
            delta, pos = read_vlq(data, pos, end_pos)
            abs_tick += delta
            if pos >= end_pos:
                break
            b = data[pos]
            if b == 0xFF:
                pos += 1
                if pos >= end_pos:
                    break
                mtype = data[pos]
                pos += 1
                mlen, pos = read_vlq(data, pos, end_pos)
                mdata = data[pos:pos + mlen]
                pos += mlen
                running = 0
                if mtype == 0x51 and mlen == 3:
                    tempo = (mdata[0] << 16) | (mdata[1] << 8) | mdata[2]
                    raw_events.append((abs_tick, seq, 1, tempo))
                    seq += 1
                elif mtype == 0x21 and mlen >= 1:
                    track_cable = 0 if mdata[0] == 0 else 1
                elif mtype == 0x2F:
                    break
            elif b in (0xF0, 0xF7):
                pos += 1
                slen, pos = read_vlq(data, pos, end_pos)
                sdata = data[pos:pos + slen]
                pos += slen
                running = 0
                if b == 0xF0:
                    sysex_buf = bytearray(b"\xf0")
                    sysex_buf.extend(sdata)
                elif sysex_buf:
                    sysex_buf.extend(sdata)
                if sysex_buf and sysex_buf.endswith(b"\xf7"):
                    if 3 <= len(sysex_buf) <= 256:
                        n_sx = len(sysex_buf)
                        for j in range(0, n_sx, 3):
                            rem = n_sx - j
                            if rem > 3:
                                pkt = [0x14, sysex_buf[j], sysex_buf[j + 1], sysex_buf[j + 2]]
                            else:
                                b0 = sysex_buf[j]
                                b1 = sysex_buf[j + 1] if rem > 1 else 0
                                b2 = sysex_buf[j + 2] if rem > 2 else 0
                                pkt = [0x10 | (4 + rem), b0, b1, b2]
                            raw_events.append((abs_tick, seq, 0, pkt))
                            seq += 1
                    sysex_buf.clear()
            elif b >= 0xF0:
                pos += 1
                running = 0
                if b == 0xF2:
                    pos += 2
                elif b in (0xF1, 0xF3):
                    pos += 1
            else:
                if b & 0x80:
                    status = b
                    pos += 1
                    running = status
                else:
                    if running == 0:
                        raise ValueError(f"Invalid running status at offset {pos}")
                    status = running
                cmd = status & 0xF0
                cb = track_cable << 4
                if cmd in (0xC0, 0xD0):
                    d1 = data[pos]
                    pos += 1
                    pkt = [cb | (cmd >> 4), status, d1, 0]
                else:
                    d1 = data[pos]
                    d2 = data[pos + 1]
                    pos += 2
                    if cmd == 0x90 and d2 == 0:
                        pkt = [cb | 0x08, 0x80 | (status & 0x0F), d1, 0]
                    else:
                        pkt = [cb | (cmd >> 4), status, d1, d2]
                raw_events.append((abs_tick, seq, 0, pkt))
                seq += 1
        pos = end_pos

    raw_events.sort(key=lambda x: (x[0], x[1]))
    events = {}
    cur_m = 0
    cur_sec = 0.0
    us_per_q = 500000
    for m_tick, _, kind, payload in raw_events:
        dt = m_tick - cur_m
        if dt > 0:
            cur_sec += (dt / smpte_hz) if smpte_hz else (dt * (us_per_q / (1_000_000.0 * division)))
            cur_m = m_tick
        if kind == 1:
            us_per_q = payload
        else:
            t_tick = int(round(cur_sec * 250.0))
            events.setdefault(t_tick, []).append(payload)

    return events, fmt, ntracks, division

def decode_fmt6(rom, pos_start, pos_end, v, e):
    out = []
    for pos in range(pos_start, pos_end):
        if pos % 2 == 0:
            b1 = rom[pos + 1] if pos + 1 < len(rom) else 0
            c = (rom[pos] & 1) | ((b1 & 1) << 1)
            e = max(0, min(7, e + STEPS[c]))
        d = s8(rom[pos]) >> 1
        v = s16(v + (d << e))
        out.append(v / 32768.0)
    return out, v, e

class StereoReverb:
    def __init__(self, feedback=0.84, damp=0.30, wet=1.1):
        self.fb, self.damp, self.wet = feedback, damp, wet
        self.dsp_active = False
        self.combs = [
            [[[0.0] * n, n, 0, 0.0] for n in (1116, 1277, 1422, 1617)],
            [[[0.0] * (n + 23), n + 23, 0, 0.0] for n in (1116, 1277, 1422, 1617)],
        ]
        self.aps = [
            [[[0.0] * n, n, 0] for n in (556, 441)],
            [[[0.0] * (n + 23), n + 23, 0] for n in (556, 441)],
        ]

    def set_dsp(self, reg62):
        mode = (reg62 >> 8) & 0xF
        level = reg62 & 0xFF
        if level == 0:
            if self.dsp_active:
                self.wet = 0.0
            return
        self.dsp_active = True
        if mode < 8:
            self.fb = 0.80 + mode * 0.015
            self.damp = 0.25
        else:
            self.fb = 0.87 + (mode - 8) * 0.013
            self.damp = 0.15
        self.wet = 0.3 * (level / 32.0)

    def process(self, in_l, in_r, out_l, out_r):
        fb, d1, d2, wet = self.fb, 1.0 - self.damp, self.damp, self.wet
        for ch_in, ch_out, combs, aps in ((in_l, out_l, self.combs[0], self.aps[0]),
                                          (in_r, out_r, self.combs[1], self.aps[1])):
            for i, x in enumerate(ch_in):
                y = 0.0
                for c in combs:
                    buf, n, idx, lp = c
                    v = buf[idx]
                    lp = v * d1 + lp * d2
                    buf[idx] = x + lp * fb
                    c[2] = idx + 1 if idx + 1 < n else 0
                    c[3] = lp
                    y += v
                y *= 0.5
                for a in aps:
                    buf, n, idx = a
                    b = buf[idx]
                    v = b - 0.5 * y
                    buf[idx] = y + 0.5 * v
                    y = v
                    a[2] = idx + 1 if idx + 1 < n else 0
                ch_out[i] += y * wet

class StereoChorus:
    def __init__(self, lfo_hz=0.65, base_ms=12.0, depth_ms=3.0, wet=0.0):
        self.size = 2048
        self.mask = self.size - 1
        self.buf_l = [0.0] * self.size
        self.buf_r = [0.0] * self.size
        self.widx = 0
        self.base = base_ms * 0.001 * FS
        self.depth = depth_ms * 0.001 * FS
        self.wet = wet
        w = 2.0 * math.pi * lfo_hz / FS
        self.dc, self.ds = math.cos(w), math.sin(w)
        self.lfo_c, self.lfo_s = 1.0, 0.0

    def process(self, in_l, in_r, out_l, out_r):
        buf_l, buf_r, mask = self.buf_l, self.buf_r, self.mask
        widx, base, depth, wet = self.widx, self.base, self.depth, self.wet
        dc, ds, c, s = self.dc, self.ds, self.lfo_c, self.lfo_s
        for i in range(len(in_l)):
            buf_l[widx] = in_l[i]
            buf_r[widx] = in_r[i]
            nc = c * dc - s * ds
            s = s * dc + c * ds
            c = nc
            dl = base + depth * s
            dr = base - depth * s
            pl = widx - dl
            il = int(math.floor(pl))
            fl = pl - il
            i0 = il & mask
            yl = buf_l[i0] + (buf_l[(i0 + 1) & mask] - buf_l[i0]) * fl
            pr = widx - dr
            ir = int(math.floor(pr))
            fr = pr - ir
            j0 = ir & mask
            yr = buf_r[j0] + (buf_r[(j0 + 1) & mask] - buf_r[j0]) * fr
            out_l[i] += yl * wet
            out_r[i] += yr * wet
            widx = (widx + 1) & mask
        inv = 1.0 / math.hypot(c, s)
        self.widx, self.lfo_c, self.lfo_s = widx, c * inv, s * inv

class OutputEQ:
    def __init__(self):
        self.s0 = [[0.0, 0.0], [0.0, 0.0]]
        self.s1 = [[0.0, 0.0, 0.0, 0.0], [0.0, 0.0, 0.0, 0.0]]
        self.s2 = [[0.0, 0.0, 0.0, 0.0], [0.0, 0.0, 0.0, 0.0]]
        self.s3 = [[0.0, 0.0], [0.0, 0.0]]

    def process(self, buf_l, buf_r):
        for buf, s0, s1, s2, s3 in ((buf_l, self.s0[0], self.s1[0], self.s2[0], self.s3[0]),
                                    (buf_r, self.s0[1], self.s1[1], self.s2[1], self.s3[1])):
            x0, y0 = s0
            x1a, x1b, y1a, y1b = s1
            x2a, x2b, y2a, y2b = s2
            x3, y3 = s3
            for i, x in enumerate(buf):
                y = 1.00159 * x - 0.97229 * x0 + 0.97391 * y0
                x0, y0 = x, y
                x = y
                y = 0.94476 * x - 1.44092 * x1a + 0.51862 * x1b + 1.44092 * y1a - 0.46344 * y1b
                x1b, x1a, y1b, y1a = x1a, x, y1a, y
                x = y
                y = 0.99060 * x - 1.93365 * x2a + 0.94519 * x2b + 1.93365 * y2a - 0.93582 * y2b
                x2b, x2a, y2b, y2a = x2a, x, y2a, y
                x = y
                y = 1.40607 * x - 0.79474 * x3 + 0.38867 * y3
                x3, y3 = x, y
                buf[i] = y
            s0[0], s0[1] = x0, y0
            s1[:] = [x1a, x1b, y1a, y1b]
            s2[:] = [x2a, x2b, y2a, y2b]
            s3[0], s3[1] = x3, y3

class AhlVoice:
    def __init__(self, idx):
        self.idx = idx
        self.active = False
        self.armed = False
        self.start_addr = self.loop_addr = self.end_addr = 0
        self.wave_gain = 1.0
        self.fmt = 6
        self.fmt_hw = 0
        self.init_exp = self.loop_exp = 0
        self.init_val = self.loop_val = 0
        self.pitch_reg = 0x10000
        self.pan_l = self.pan_r = 0.707
        self.rev_send = 0.0
        self.cho_send = 0.0
        self.env_cur = self.env_target = 0.0
        self.env_rate_byte = 0xFF
        self.env_moving = False
        self.env_irq_en = False
        self.env2_cur = self.env2_target = 1.0
        self.env2_rate = 0xFF
        self.env2_moving = False
        self.lp_y = 0.0
        self.lp_alpha = 1.0
        self.lp_res = False
        self.svf_a1 = self.svf_a2 = self.svf_a3 = 0.0
        self.svf_ic1 = self.svf_ic2 = 0.0
        self.atk_pcm = []
        self.loop_pcm = []
        self.phase = 0.0
        self.pitch_cur = float(0x10000)
        self.pitch_target = 0x10000
        self.pitch_rate = 0xFF
        self.pitch_flags = 0
        self.pitch_moving = False

    def key_on(self, rom, wave_cache):
        if self.end_addr <= self.start_addr or self.end_addr > len(rom) - 4:
            self.active = False
            return
        lv, le = (self.loop_val, self.loop_exp) if self.fmt_hw == 1 else (0, 0)
        key = (self.fmt, self.start_addr, self.loop_addr, self.end_addr,
               self.init_val, self.init_exp, lv, le)
        cached = wave_cache.get(key)
        if cached is not None:
            self.atk_pcm, self.loop_pcm = cached
        else:
            if self.fmt == 6:
                st, lp, en = self.start_addr + 2, self.loop_addr + 2, self.end_addr + 2
                if lp < st or lp > en:
                    lp = en
                atk, _, _ = decode_fmt6(rom, st, lp, self.init_val, self.init_exp)
                if en - 1 > lp:
                    lop, _, _ = decode_fmt6(rom, lp, en - 1, lv, le)
                    lop.append(lv / 32768.0)
                else:
                    lop = []
            else:
                st, lp, en = self.start_addr, self.loop_addr, self.end_addr
                if lp < st or lp > en:
                    lp = en
                atk = [s16(struct.unpack_from("<H", rom, p)[0]) / 32768.0 for p in range(st, lp - 1, 2)]
                lop = [s16(struct.unpack_from("<H", rom, p)[0]) / 32768.0 for p in range(lp, en - 1, 2)]
            if lop and self.loop_val == 0 and self.loop_exp == 0 and len(lop) <= 128 and max(abs(x) for x in lop) < 0.005:
                lop = []
            if lop and (self.fmt == 2 or (lv == 0 and le == 0)) and len(lop) <= 128 and max(abs(x) for x in lop) < 0.005:
                lop = []
            self.atk_pcm, self.loop_pcm = atk, lop
            wave_cache[key] = (atk, lop)
        self.lp_y = 0.0
        self.svf_ic1 = self.svf_ic2 = 0.0
        self.phase = 0.0
        self.pitch_cur = float(self.pitch_reg)
        self.pitch_moving = bool((self.pitch_flags & 0x00800000) and self.pitch_reg != self.pitch_target)
        self.active = True

    def render(self, n, out_l, out_r, rev_l, rev_r, cho_l, cho_r, env_fifo, pitch_fifo, wave_fifo):
        if not self.active or (not self.atk_pcm and not self.loop_pcm):
            return
        pitch_moving = self.pitch_moving
        pitch_cur = self.pitch_cur
        pitch_target = self.pitch_target
        if pitch_moving:
            if self.pitch_rate == 0xFF:
                p_step = float("inf")
            else:
                pe, pm = self.pitch_rate >> 4, self.pitch_rate & 0xF
                p_step = ((((16 + pm) * (2.0 ** (pe - 1))) if pe > 0 else float(pm)) / 1024.0) * (42818.0 / FS)
        else:
            p_step = 0.0
            step = (42818.0 / FS) * (2.0 ** ((self.pitch_reg - 0x10000) / 6144.0))
        n_atk = len(self.atk_pcm)
        n_loop = len(self.loop_pcm)

        env_step = rate_step_4e4m(self.env_rate_byte) if self.env_moving else 0.0
        env2_step = rate_step_4e4m(self.env2_rate) if self.env2_moving else 0.0

        atk_pcm, loop_pcm = self.atk_pcm, self.loop_pcm
        phase = self.phase
        env_cur, env_target, env_moving = self.env_cur, self.env_target, self.env_moving
        env2_cur, env2_target, env2_moving = self.env2_cur, self.env2_target, self.env2_moving
        lp_y, lp_alpha = self.lp_y, self.lp_alpha
        lp_res = self.lp_res
        if lp_res:
            a1, a2, a3 = self.svf_a1, self.svf_a2, self.svf_a3
            ic1, ic2 = self.svf_ic1, self.svf_ic2
        pan_l, pan_r, rev_send = self.pan_l * self.wave_gain, self.pan_r * self.wave_gain, self.rev_send
        cho_send = self.cho_send

        for i in range(n):
            if env_moving:
                diff = env_target - env_cur
                e_step = env_step if (diff > 0 or self.env_rate_byte == 0xFF) else (env_step * max(env_cur, 1.0 / 2048.0))
                if abs(diff) <= e_step:
                    env_cur = env_target
                    env_moving = False
                    if self.env_irq_en:
                        env_fifo.append(self.idx)
                    if env_target == 0.0 and not self.env_irq_en:
                        self.active = False
                        break
                else:
                    env_cur += e_step if diff > 0 else -e_step
            if env2_moving:
                d2 = env2_target - env2_cur
                if abs(d2) <= env2_step:
                    env2_cur = env2_target
                    env2_moving = False
                else:
                    env2_cur += env2_step if d2 > 0 else -env2_step
            if pitch_moving:
                dp = pitch_target - pitch_cur
                if abs(dp) <= p_step:
                    pitch_cur = float(pitch_target)
                    self.pitch_reg = pitch_target
                    pitch_moving = False
                    if self.pitch_flags & 0x00400000:
                        pitch_fifo.append(self.idx)
                else:
                    pitch_cur += p_step if dp > 0 else -p_step
                    self.pitch_reg = int(round(pitch_cur))
                step = (42818.0 / FS) * (2.0 ** ((pitch_cur - 0x10000) / 6144.0))

            idx = int(phase)
            frac = phase - idx
            if idx < n_atk:
                s0 = atk_pcm[idx]
                s1 = atk_pcm[idx + 1] if idx + 1 < n_atk else (loop_pcm[0] if n_loop else 0.0)
            elif n_loop:
                lidx = (idx - n_atk) % n_loop
                s0 = loop_pcm[lidx]
                s1 = loop_pcm[(lidx + 1) % n_loop]
            else:
                self.active = False
                wave_fifo.append(self.idx)
                break

            samp = (s0 + (s1 - s0) * frac) * env_cur * env2_cur
            if lp_res:
                v3 = samp - ic2
                v1 = a1 * ic1 + a2 * v3
                v2 = ic2 + a2 * ic1 + a3 * v3
                ic1 = 2.0 * v1 - ic1
                ic2 = 2.0 * v2 - ic2
                samp = v2
            elif lp_alpha < 1.0:
                lp_y += lp_alpha * (samp - lp_y)
                samp = lp_y
            pl = samp * pan_l
            pr = samp * pan_r
            out_l[i] += pl
            out_r[i] += pr
            if rev_send > 0.0:
                rev_l[i] += pl * rev_send
                rev_r[i] += pr * rev_send
            if cho_send > 0.0:
                cho_l[i] += pl * cho_send
                cho_r[i] += pr * cho_send
            phase += step
            if phase >= n_atk + n_loop and n_loop:
                phase -= n_loop

        self.phase = phase
        self.env_cur, self.env_moving = env_cur, env_moving
        self.env2_cur, self.env2_moving = env2_cur, env2_moving
        self.lp_y = lp_y
        if lp_res:
            self.svf_ic1, self.svf_ic2 = ic1, ic2
        self.pitch_cur, self.pitch_moving = pitch_cur, pitch_moving

def limit_sample(x):
    if x > 0.90:
        return 0.90 + 0.10 * math.tanh((x - 0.90) / 0.10)
    if x < -0.90:
        return -0.90 - 0.10 * math.tanh((-x - 0.90) / 0.10)
    return x

def render_midi(mid_path, wav_path, rom_path=None):
    events, fmt, ntracks, division = parse_mid(mid_path)
    total_ticks = max(events.keys(), default=0) + 500
    print(f"MIDI: {mid_path} (SMF fmt={fmt}, tracks={ntracks}, div={division}, dur={total_ticks / 250.0:.2f}s)")

    rom = load_rom(rom_path)
    wave_cache = {}
    mu = Uc(UC_ARCH_ARM, UC_MODE_ARM)
    for ba in (0x00000000, 0x08000000, 0x10000000, 0x18000000):
        mu.mem_map(ba, 0x00200000, UC_PROT_ALL if ba == 0 else (UC_PROT_READ | UC_PROT_EXEC))
        mu.mem_write(ba, rom)
    for addr, sz in ((0x1FFD0000, 0x20000), (0x1FFF0000, 0x1000), (0x2A003000, 0x1000), (0x50000000, 0x1000), (0xFFFFF000, 0x1000)):
        mu.mem_map(addr, sz, UC_PROT_ALL)

    ram_on = False
    sram0 = bytearray(0x10000)
    vic_en = vic_raw = vic_sel = vic_def = 0
    vic_vect, vic_ctl = [0] * 16, [0] * 16
    synth_ready = False
    master_vol_l = master_vol_r = 1.0
    reverb = StereoReverb()
    chorus = StereoChorus()
    eq = OutputEQ()
    v_lo = v_hi = e_lo = e_hi = 0
    voices = [AhlVoice(i) for i in range(48)]
    env_fifo = deque()
    pitch_fifo = deque()
    wave_fifo = deque()

    def clear_ch_fifos(ch_id):
        for q in (env_fifo, pitch_fifo, wave_fifo):
            while ch_id in q:
                q.remove(ch_id)


    def get_cur_vect():
        if (vic_raw >> 21) & 1:
            return 0x18000174
        pending = vic_raw & vic_en & ~vic_sel
        for s in range(16):
            if (vic_ctl[s] & 0x20) and ((pending >> (vic_ctl[s] & 0x1F)) & 1):
                return vic_vect[s]
        return vic_def

    def on_read_usb(uc, access, addr, size, value, ud):
        uc.mem_write(addr, b"\x00\x00\x00\x00")

    def on_read_vic(uc, access, addr, size, value, ud):
        if addr == 0xFFFFF000: uc.mem_write(addr, struct.pack("<I", vic_raw & vic_en & ~vic_sel))
        elif addr == 0xFFFFF008: uc.mem_write(addr, struct.pack("<I", vic_raw))
        elif addr == 0xFFFFF010: uc.mem_write(addr, struct.pack("<I", vic_en))
        elif addr == 0xFFFFF030: uc.mem_write(addr, struct.pack("<I", get_cur_vect()))

    def on_read_timer(uc, access, addr, size, value, ud):
        if addr in (0x2A003514, 0x2A003524):
            uc.mem_write(addr, b"\x01\x00\x00\x00")

    def on_read_audio(uc, access, addr, size, value, ud):
        if addr == 0x1FFF0022:
            status = 0
            if pitch_fifo: status |= 0x0800
            if wave_fifo: status |= 0x0400
            uc.mem_write(addr, struct.pack("<H", status))
        elif addr == 0x1FFF0028:
            v = (0x8000 | wave_fifo.popleft()) if wave_fifo else 0
            uc.mem_write(addr, struct.pack("<H", v))
        elif addr == 0x1FFF002A:
            v = (0x8000 | pitch_fifo.popleft()) if pitch_fifo else 0
            uc.mem_write(addr, struct.pack("<H", v))
        elif addr == 0x1FFF0046:
            ch_f = env_fifo.popleft() if env_fifo else -1
            v = (0x8000 | (ch_f << 3) | 1) if ch_f >= 0 else 0
            uc.mem_write(addr, struct.pack("<H", v))

    def on_write(uc, access, addr, size, value, ud):
        nonlocal ram_on, vic_en, vic_raw, vic_sel, vic_def, v_lo, v_hi, e_lo, e_hi, master_vol_l, master_vol_r
        if addr == 0x2A003E00:
            new_on = bool(value & 1)
            if new_on != ram_on:
                if new_on: uc.mem_write(0, bytes(sram0))
                else: sram0[:] = uc.mem_read(0, 0x10000); uc.mem_write(0, rom[:0x10000])
                ram_on = new_on
        elif addr == 0xFFFFF00C: vic_sel = value
        elif addr == 0xFFFFF010: vic_en |= value
        elif addr == 0xFFFFF014: vic_en &= ~value
        elif addr == 0xFFFFF034: vic_def = value
        elif addr == 0xFFFFF2C8: vic_raw &= ~value
        elif 0xFFFFF100 <= addr < 0xFFFFF140: vic_vect[(addr - 0xFFFFF100) >> 2] = value
        elif 0xFFFFF200 <= addr < 0xFFFFF240: vic_ctl[(addr - 0xFFFFF200) >> 2] = value
        elif addr == 0x1FFF0062:
            reverb.set_dsp(value)
        elif synth_ready:
            if 0x1FFE0000 <= addr < 0x1FFE0300:
                ch = (addr - 0x1FFE0000) >> 4
                off = addr & 0xF
                if off == 4: voices[ch].loop_exp = value & 7
                elif off == 8: voices[ch].loop_val = s16((value >> 8) & 0xFFFF)
            elif addr == 0x1FFE0448:
                master_vol_l = max(0.0, s16(value) / 32767.0)
            elif addr == 0x1FFE044A:
                master_vol_r = max(0.0, s16(value) / 32767.0)
            elif addr in (0x1FFF0000, 0x1FFF0008): v_lo = value & 0xFFFF
            elif addr in (0x1FFF0002, 0x1FFF000A): v_hi = (value & 0xFFFF) << 16
            elif addr in (0x1FFF0006, 0x1FFF000E):
                ch_reg = 0x1FFF0004 if addr == 0x1FFF0006 else 0x1FFF000C
                ch = struct.unpack("<H", uc.mem_read(ch_reg, 2))[0]
                if value & 0x4000:
                    if ch < 48:
                        v = voices[ch]
                        val = v_hi | v_lo
                        reg = value & 7
                        if reg == 0: v.loop_addr = val >> 8
                        elif reg == 1:
                            v.end_addr = val >> 8
                            v.wave_gain = (val & 0xFF) / 32.0
                        elif reg == 2:
                            v.start_addr = val >> 8
                            v.armed = True
                        elif reg == 3:
                            cmd = value & 0xCFFF
                            if cmd == 0x4063:
                                if val & 0x00020000:
                                    clear_ch_fifos(ch)
                                    v.key_on(rom, wave_cache)
                                    v.armed = False
                                elif val & 0x00040000:
                                    for av in voices:
                                        if av.armed:
                                            clear_ch_fifos(av.idx)
                                            av.key_on(rom, wave_cache)
                                            av.armed = False
                            elif cmd == 0x4043:
                                v.pitch_flags = (v.pitch_flags & ~0x00C00000) | (val & 0x00C00000)
                                v.pitch_moving = bool(v.active and (v.pitch_flags & 0x00800000) and round(v.pitch_cur) != v.pitch_target)
                            elif cmd == 0x4053 or (cmd == 0x4003 and val == 0):
                                clear_ch_fifos(ch)
                                v.active = False
                                v.armed = False
                                v.pitch_moving = False
                            else:
                                v.pitch_reg = val & 0x1FFFF
                                v.pitch_cur = float(v.pitch_reg)
                                v.pitch_flags = val & 0xFFFE0000
                                v.pitch_moving = bool(v.active and (v.pitch_flags & 0x00800000) and v.pitch_reg != v.pitch_target)
                        elif reg == 4:
                            fmt_hw = (val >> 20) & 0xF
                            v.fmt_hw = fmt_hw
                            v.fmt = 6 if fmt_hw in (0, 1) else 2
                            v.pitch_target = val & 0x1FFFF
                            v.pitch_rate = (val >> 24) & 0xFF
                            v.pitch_moving = bool(v.active and (v.pitch_flags & 0x00800000) and round(v.pitch_cur) != v.pitch_target)
                        elif reg == 5: v.init_exp = val & 7
                        elif reg == 6: v.init_val = s16((val >> 8) & 0xFFFF)
                else:
                    out_addr = 0x1FFF0000 if addr == 0x1FFF0006 else 0x1FFF0008
                    ret = (voices[ch].pitch_reg | (0x00020000 if voices[ch].active else 0)) if (ch < 48 and (value & 7) == 3) else 0
                    uc.mem_write(out_addr, struct.pack("<I", ret))
            elif addr == 0x1FFF0040: e_lo = value & 0xFFFF
            elif addr == 0x1FFF0042: e_hi = (value & 0xFFFF) << 16
            elif addr == 0x1FFF0044:
                ch, sub = (value >> 3) & 0x3F, value & 7
                if value & 0x4000:
                    if ch < 48:
                        v = voices[ch]
                        val = e_hi | e_lo
                        if sub == 0:
                            c = (val >> 24) & 0x7F
                            if c == 0:
                                v.lp_alpha = 1.0
                                v.lp_res = False
                            else:
                                cut = c & 0x78
                                res_nib = 7 - (c & 7)
                                fc = 20000.0 * (2.0 ** ((cut - 120) / 24.0))
                                if res_nib > 0:
                                    g = math.tan(math.pi * min(fc, FS * 0.45) / FS)
                                    k = 1.75 - res_nib * 0.20
                                    v.svf_a1 = 1.0 / (1.0 + g * (g + k))
                                    v.svf_a2 = g * v.svf_a1
                                    v.svf_a3 = g * v.svf_a2
                                    v.lp_res = True
                                else:
                                    v.lp_res = False
                                    v.lp_alpha = 1.0 - math.exp(-2.0 * math.pi * fc / FS)
                        elif sub == 2:
                            mask = value & 0x3C00
                            if mask == 0x0000:
                                v.env2_cur = (val & 0x7FFF) / 32767.0
                            if mask in (0x0000, 0x3400):
                                lvl = (val >> 24) & 0x7F
                                e, m = lvl >> 4, lvl & 0xF
                                lin = ((16 + m) << (e + 3)) if e > 0 else (m << 4)
                                v.env2_target = min(1.0, lin / 32767.0)
                                v.env2_rate = (val >> 16) & 0xFF
                            if val & 0x80000000:
                                if v.env2_rate == 0xFF:
                                    v.env2_cur = v.env2_target
                                    v.env2_moving = False
                                else:
                                    v.env2_moving = True
                            else:
                                v.env2_moving = False
                        elif sub == 3:
                            v.pan_l = (val & 0x3FF) / 1023.0
                            v.cho_send = ((val >> 10) & 0x3F) / 63.0
                            v.pan_r = ((val >> 16) & 0x3FF) / 1023.0
                            v.rev_send = ((val >> 26) & 0x3F) / 63.0
                        elif sub == 4:
                            mask = value & 0x3C00
                            if mask == 0x0000:
                                v.env_cur = (val & 0x7FFF) / 32767.0
                            if mask in (0x0000, 0x3400):
                                lvl = (val >> 24) & 0x7F
                                e, m = lvl >> 4, lvl & 0xF
                                lin = ((16 + m) << (e + 3)) if e > 0 else (m << 4)
                                v.env_target = min(1.0, lin / 32767.0)
                                v.env_rate_byte = (val >> 16) & 0xFF
                            if mask in (0x0000, 0x1C00, 0x3400):
                                v.env_irq_en = bool(val & 0x8000)
                                if not v.env_irq_en:
                                    while ch in env_fifo:
                                        env_fifo.remove(ch)
                            if val & 0x80000000:
                                if v.env_rate_byte == 0xFF:
                                    v.env_cur = v.env_target
                                    v.env_moving = False
                                    if v.env_irq_en:
                                        env_fifo.append(ch)
                                    if v.env_target == 0.0 and not v.env_irq_en:
                                        v.active = False
                                else:
                                    v.env_moving = True
                            else:
                                v.env_moving = False
                else:
                    if ch < 48 and sub == 4:
                        lvl = int(max(0, min(0x7FFF, round(voices[ch].env_cur * 0x7FFF))))
                        if (value & 0x3800) == 0x3800 and voices[ch].active and voices[ch].env_moving:
                            lvl |= 0x80000000
                    elif ch < 48 and sub == 2:
                        lvl = int(max(0, min(0x7FFF, round(voices[ch].env2_cur * 32767.0))))
                        if (value & 0x3800) == 0x3800 and voices[ch].active and voices[ch].env2_moving:
                            lvl |= 0x80000000
                    else:
                        lvl = 0
                    uc.mem_write(0x1FFF0040, struct.pack("<I", lvl))

    mu.hook_add(UC_HOOK_MEM_READ, on_read_usb, begin=0x50000000, end=0x50000FFF)
    mu.hook_add(UC_HOOK_MEM_READ, on_read_vic, begin=0xFFFFF000, end=0xFFFFFFFF)
    mu.hook_add(UC_HOOK_MEM_READ, on_read_timer, begin=0x2A003500, end=0x2A00353F)
    mu.hook_add(UC_HOOK_MEM_READ, on_read_audio, begin=0x1FFF0000, end=0x1FFF00FF)
    mu.hook_add(UC_HOOK_MEM_WRITE, on_write, begin=0x1FFE0000, end=0xFFFFFFFF)

    cur_t = -1

    def on_unmapped(uc, access, addr, size, value, ud):
        rlist = (UC_ARM_REG_R0, UC_ARM_REG_R1, UC_ARM_REG_R2, UC_ARM_REG_R3, UC_ARM_REG_R4, UC_ARM_REG_R5,
                 UC_ARM_REG_R6, UC_ARM_REG_R7, UC_ARM_REG_R8, UC_ARM_REG_R9, UC_ARM_REG_R10, UC_ARM_REG_R11, UC_ARM_REG_R12)
        regs = " ".join(f"R{i}={uc.reg_read(r):08X}" for i, r in enumerate(rlist))
        print(f"\n[UNMAPPED t={cur_t}] acc={access} addr={addr:08X} sz={size} val={value:08X} ")
        print(" ", regs)
        return False

    mu.hook_add(UC_HOOK_MEM_READ_UNMAPPED | UC_HOOK_MEM_WRITE_UNMAPPED | UC_HOOK_MEM_FETCH_UNMAPPED, on_unmapped)


    fast_delay = False
    def on_delay_56(uc, addr, size, ud):
        if ram_on and addr == 0x56 and fast_delay and uc.reg_read(UC_ARM_REG_R0) > 2:
            uc.reg_write(UC_ARM_REG_R0, 2)

    mu.hook_add(UC_HOOK_CODE, on_delay_56, begin=0x00000056, end=0x00000058)
    mu.emu_start(0, 0x1FFFFFFF, count=3000000)
    fast_delay = True
    mu.mem_write(0x60, struct.pack("<I", 5))
    mu.hook_add(UC_HOOK_CODE, lambda uc, a, s, u: uc.reg_write(UC_ARM_REG_R0, 3), begin=0x18002D10, end=0x18002D10)

    midi_hit = [False]
    proc_flags = [False, False]  # [in_midi_proc, in_keyon_proc]
    mu.hook_add(UC_HOOK_CODE, lambda uc, a, s, u: (midi_hit.__setitem__(0, True), proc_flags.__setitem__(0, True)), begin=0x18002E58, end=0x18002E58)
    mu.hook_add(UC_HOOK_CODE, lambda uc, a, s, u: proc_flags.__setitem__(0, False), begin=0x1800029A, end=0x1800029A)
    mu.hook_add(UC_HOOK_CODE, lambda uc, a, s, u: proc_flags.__setitem__(1, True), begin=0x180006D8, end=0x180006D8)
    mu.hook_add(UC_HOOK_CODE, lambda uc, a, s, u: proc_flags.__setitem__(1, False), begin=0x180006EE, end=0x180006EE)

    def wait_irq_safe():
        for _ in range(512):
            pc_now = mu.reg_read(UC_ARM_REG_PC)
            cpsr_now = mu.reg_read(UC_ARM_REG_CPSR)
            in_mmio = (
                (0x1800086E <= pc_now <= 0x1800092A)
                or (0x180009CC <= pc_now <= 0x18000A44)
                or (0x18000D80 <= pc_now <= 0x18000E0A)
            )
            if in_mmio or (synth_ready and (proc_flags[0] or proc_flags[1] or (cpsr_now & 0x80))):
                run_main(64)
            else:
                break

    def trigger_irq(bit):
        nonlocal vic_raw, v_lo, v_hi, e_lo, e_hi
        wait_irq_safe()
        vic_raw |= (1 << bit)
        cpsr_cur = mu.reg_read(UC_ARM_REG_CPSR)
        if (cpsr_cur & 0x80) == 0 and get_cur_vect() != 0:
            saved_bus = (v_lo, v_hi, e_lo, e_hi,
                         mu.mem_read(0x1FFF0004, 2), mu.mem_read(0x1FFF000C, 2))
            ret_pc = mu.reg_read(UC_ARM_REG_PC)
            sentinel = 0x1FFEFF00
            mu.reg_write(UC_ARM_REG_CPSR, (cpsr_cur & 0xF0000040) | 0x92)
            mu.reg_write(UC_ARM_REG_SPSR, cpsr_cur & ~0x20)
            mu.reg_write(UC_ARM_REG_LR, sentinel + 4)
            mu.emu_start(0x00000018, sentinel, count=200000)
            mu.reg_write(UC_ARM_REG_PC, ret_pc)
            mu.reg_write(UC_ARM_REG_CPSR, cpsr_cur)
            v_lo, v_hi, e_lo, e_hi = saved_bus[:4]
            mu.mem_write(0x1FFF0004, bytes(saved_bus[4]))
            mu.mem_write(0x1FFF000C, bytes(saved_bus[5]))
        vic_raw &= ~(1 << bit)

    def run_main(n_insn):
        pc_cur = mu.reg_read(UC_ARM_REG_PC)
        t_bit = 1 if (mu.reg_read(UC_ARM_REG_CPSR) & 0x20) else 0
        mu.emu_start(pc_cur | t_bit, 0x1FFFFFFF, count=n_insn)

    def tick(irqs):
        budgets = (50000, 5000, 5000) if len(irqs) == 3 else (20000,) * len(irqs)
        for b, n_in in zip(irqs, budgets):
            trigger_irq(b)
            run_main(n_in)

    t0 = time.perf_counter()
    print("Booting firmware...")
    for _ in range(500):
        tick((21, 22, 23))
        if midi_hit[0]:
            break
    for _ in range(300):
        tick((21, 22, 23))

    buf, sentinel = 0x1FFEFE00, 0x1FFEFF00
    def rb_used(ptr_addr):
        rb = struct.unpack("<I", mu.mem_read(ptr_addr, 4))[0]
        if rb == 0:
            return 0
        tail, head, size = struct.unpack("<III", mu.mem_read(rb, 12))
        return (head - tail) % size if size else 0

    def send_usb4(pkt):
        nonlocal fast_delay
        wait_irq_safe()
        fast_delay = False
        save_regs = (
            UC_ARM_REG_R0, UC_ARM_REG_R1, UC_ARM_REG_R2, UC_ARM_REG_R3,
            UC_ARM_REG_R12, UC_ARM_REG_LR, UC_ARM_REG_PC, UC_ARM_REG_CPSR,
        )
        vals = [mu.reg_read(r) for r in save_regs]
        mu.mem_write(buf, bytes(pkt))
        mu.reg_write(UC_ARM_REG_R0, buf)
        mu.reg_write(UC_ARM_REG_R1, 4)
        mu.reg_write(UC_ARM_REG_LR, sentinel | 1)
        mu.emu_start(0x180024C5, sentinel, count=200000)
        for r, v in zip(save_regs, vals):
            mu.reg_write(r, v)
        fast_delay = True

    synth_ready = True
    gain = 1.0
    chunk_buf = bytearray(((FS // 250) + 1) * 4)
    peak_val = 0
    t_emu = t_mix = t_rev = 0.0
    samp_cur = acc22 = acc23 = 0

    with wave.open(wav_path, "wb") as wf:
        wf.setnchannels(2)
        wf.setsampwidth(2)
        wf.setframerate(FS)

        for t in range(total_ticks):
            cur_t = t
            samp_next = ((t + 1) * FS + 125) // 250
            n_samp = samp_next - samp_cur
            samp_cur = samp_next
            pkts = events.get(t)
            te0 = time.perf_counter()
            if pkts:
                for i in range(0, len(pkts), 8):
                    for pkt in pkts[i:i + 8]:
                        send_usb4(pkt)
                    for _ in range(64):
                        run_main(8000)
                        if rb_used(0x0C48) == 0 and rb_used(0x00B0) == 0 and rb_used(0x00B4) == 0:
                            break
            trigger_irq(21)
            run_main(20000)
            acc22 += 220
            if acc22 >= 250:
                acc22 -= 250
                trigger_irq(22)
                run_main(2000)
            acc23 += 384
            while acc23 >= 250:
                acc23 -= 250
                trigger_irq(23)
                run_main(2500)
            te1 = time.perf_counter()
            t_emu += te1 - te0

            out_l = [0.0] * n_samp
            out_r = [0.0] * n_samp
            rev_l = [0.0] * n_samp
            rev_r = [0.0] * n_samp
            cho_l = [0.0] * n_samp
            cho_r = [0.0] * n_samp
            for v in voices:
                if v.active:
                    v.render(n_samp, out_l, out_r, rev_l, rev_r, cho_l, cho_r, env_fifo, pitch_fifo, wave_fifo)
            tm1 = time.perf_counter()
            t_mix += tm1 - te1

            chorus.process(cho_l, cho_r, out_l, out_r)
            reverb.process(rev_l, rev_r, out_l, out_r)
            eq.process(out_l, out_r)

            tr1 = time.perf_counter()
            t_rev += tr1 - tm1

            for i in range(n_samp):
                sl = int(limit_sample(out_l[i] * gain * master_vol_l) * 32767.0)
                sr = int(limit_sample(out_r[i] * gain * master_vol_r) * 32767.0)
                if abs(sl) > peak_val: peak_val = abs(sl)
                if abs(sr) > peak_val: peak_val = abs(sr)
                struct.pack_into("<hh", chunk_buf, i * 4, sl, sr)
            wf.writeframes(chunk_buf[:n_samp * 4])

            if (t + 1) % 1250 == 0 or t + 1 == total_ticks:
                act = sum(1 for v in voices if v.active)
                print(f"  [{(t + 1) / 250.0:5.1f}s / {total_ticks / 250.0:5.1f}s] voices={act:2d} waves={len(wave_cache)}")

    dt_all = time.perf_counter() - t0
    dur = total_ticks / 250.0
    print(f"\nSaved: {wav_path} | Peak: {peak_val} / 32767")
    print(f"Total time: {dt_all:.2f}s ({dur / dt_all:.2f}x real-time) | Emu={t_emu:.2f}s Mix={t_mix:.2f}s Rev={t_rev:.2f}s")

if __name__ == "__main__":
    parser = argparse.ArgumentParser(description="Casio CTK-2100 HLE MIDI to WAV renderer")
    parser.add_argument("mid_in", help="Input MIDI file (.mid)")
    parser.add_argument("wav_out", nargs="?", help="Output WAV file (default: <mid_in>.wav)")
    parser.add_argument("--rom", dest="rom_path", default=None, help="Path to CTK-2100 ROM (.zip or 2 MB .ic2/.bin)")
    args = parser.parse_args()
    wav_out = args.wav_out or os.path.splitext(args.mid_in)[0] + ".wav"
    render_midi(args.mid_in, wav_out, args.rom_path)