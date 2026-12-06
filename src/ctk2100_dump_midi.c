#include "ctk_emu.h"

#include <ctype.h>
#include <math.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define PPQN 96

typedef struct {
    int tick;
    uint32_t seq;
    uint8_t ch32;
    uint8_t st;
    uint8_t d1;
    uint8_t d2;
} MidiEv;

typedef struct {
    MidiEv *items;
    size_t count;
    size_t cap;
} MidiEvVec;

typedef struct {
    int bar;
    uint8_t root;
    uint8_t bass;
    uint8_t ctype;
} ChordEntry;

typedef struct {
    ChordEntry *items;
    size_t count;
    size_t cap;
} ChordSched;

typedef struct {
    CtkEmu *emu;
    MidiEvVec events;
    bool capturing;
    bool in_setup;
    bool force_setup_emit;
    bool has_base_tick;
    int base_tick;
    uint32_t dropped;
    uint32_t diag_47b6;
    uint32_t diag_ef00;
} Capturer;

static int ascii_icmp(const char *a, const char *b) {
    while (*a && *b) {
        int ca = tolower((unsigned char)*a);
        int cb = tolower((unsigned char)*b);
        if (ca != cb) return ca - cb;
        a++;
        b++;
    }
    return tolower((unsigned char)*a) - tolower((unsigned char)*b);
}

static int parse_note_name(const char *s, size_t len) {
    static const struct { const char *n; int v; } map[] = {
        {"C", 0}, {"C#", 1}, {"DB", 1}, {"D", 2}, {"D#", 3}, {"EB", 3}, {"E", 4}, {"F", 5},
        {"F#", 6}, {"GB", 6}, {"G", 7}, {"G#", 8}, {"AB", 8}, {"A", 9}, {"A#", 10}, {"BB", 10}, {"B", 11}
    };
    char buf[8];
    if (len == 0 || len >= sizeof(buf)) return -1;
    for (size_t i = 0; i < len; i++) buf[i] = (char)toupper((unsigned char)s[i]);
    buf[len] = '\0';
    for (size_t i = 0; i < sizeof(map) / sizeof(map[0]); i++) {
        if (strcmp(buf, map[i].n) == 0) return map[i].v;
    }
    return -1;
}

static int parse_chord_type(const char *s) {
    static const struct { const char *k; int v; } map[] = {
        {"", 0}, {"maj", 0}, {"M", 0}, {"m", 1}, {"min", 1}, {"sus4", 2}, {"aug", 3}, {"+", 3},
        {"dim", 4}, {"b5", 5}, {"-5", 5}, {"7", 6}, {"m7", 7}, {"min7", 7}, {"M7", 8}, {"maj7", 8},
        {"mM7", 9}, {"m(maj7)", 9}, {"dim7", 10}, {"m7b5", 11}, {"m7-5", 11},
        {"aug7", 13}, {"7+5", 13}, {"augM7", 14}, {"6", 15}, {"m6", 16}, {"7sus4", 17},
        {"add9", 18}, {"madd9", 19}, {"9", 20}, {"m9", 21}, {"7b5", 22}, {"sus2", 23}
    };
    for (size_t i = 0; i < sizeof(map) / sizeof(map[0]); i++) {
        if (strcmp(s, map[i].k) == 0) return map[i].v;
    }
    return -1;
}

static void trim_copy(const char *src, size_t len, char *dst, size_t dst_sz) {
    while (len > 0 && (*src == ' ' || *src == '\t' || *src == '\r' || *src == '\n')) {
        src++;
        len--;
    }
    while (len > 0 && (src[len - 1] == ' ' || src[len - 1] == '\t' || src[len - 1] == '\r' || src[len - 1] == '\n')) {
        len--;
    }
    if (len >= dst_sz) len = dst_sz - 1;
    memcpy(dst, src, len);
    dst[len] = '\0';
}

static void parse_chord_spec(const char *spec, ChordSched *sched) {
    sched->items = NULL;
    sched->count = 0;
    sched->cap = 0;
    if (!spec || !*spec) return;

    const char *p = spec;
    bool has_colon = (strchr(spec, ':') != NULL);
    while (*p) {
        const char *comma = strchr(p, ',');
        size_t item_len = comma ? (size_t)(comma - p) : strlen(p);
        char item[128];
        if (item_len >= sizeof(item)) item_len = sizeof(item) - 1;
        memcpy(item, p, item_len);
        item[item_len] = '\0';

        int bar = 0;
        char *chord_part = item;
        if (has_colon) {
            char *colon = strchr(item, ':');
            if (!colon) {
                fprintf(stderr, "Invalid chord item: '%s'\n", item);
                exit(1);
            }
            *colon = '\0';
            bar = atoi(item);
            chord_part = colon + 1;
        }
        char chord_s[128];
        trim_copy(chord_part, strlen(chord_part), chord_s, sizeof(chord_s));

        char *slash = strchr(chord_s, '/');
        char bass_s[32] = {0};
        if (slash) {
            *slash = '\0';
            trim_copy(slash + 1, strlen(slash + 1), bass_s, sizeof(bass_s));
            trim_copy(chord_s, strlen(chord_s), chord_s, sizeof(chord_s));
        }

        if (!isalpha((unsigned char)chord_s[0])) {
            fprintf(stderr, "Invalid chord: '%s'\n", item);
            exit(1);
        }
        size_t rlen = 1;
        if (chord_s[1] == '#' || chord_s[1] == 'b') rlen = 2;
        int root = parse_note_name(chord_s, rlen);
        if (root < 0) {
            fprintf(stderr, "Invalid chord root: '%s'\n", item);
            exit(1);
        }
        char ctype_s[64];
        trim_copy(chord_s + rlen, strlen(chord_s + rlen), ctype_s, sizeof(ctype_s));
        int ctype = parse_chord_type(ctype_s);
        if (ctype < 0) {
            fprintf(stderr, "Unsupported chord type: '%s'\n", ctype_s);
            exit(1);
        }
        int bass = root;
        if (bass_s[0]) {
            bass = parse_note_name(bass_s, strlen(bass_s));
            if (bass < 0) {
                fprintf(stderr, "Invalid bass note: '%s'\n", bass_s);
                exit(1);
            }
        }

        size_t idx = sched->count;
        for (size_t i = 0; i < sched->count; i++) {
            if (sched->items[i].bar == bar) {
                idx = i;
                break;
            }
        }
        if (idx == sched->count) {
            if (sched->count == sched->cap) {
                sched->cap = sched->cap ? sched->cap * 2 : 16;
                sched->items = (ChordEntry *)realloc(sched->items, sched->cap * sizeof(ChordEntry));
            }
            sched->count++;
        }
        sched->items[idx].bar = bar;
        sched->items[idx].root = (uint8_t)root;
        sched->items[idx].bass = (uint8_t)bass;
        sched->items[idx].ctype = (uint8_t)ctype;

        if (!comma) break;
        p = comma + 1;
    }
}

static const ChordEntry *find_chord(const ChordSched *sched, int bar) {
    for (size_t i = 0; i < sched->count; i++) {
        if (sched->items[i].bar == bar) return &sched->items[i];
    }
    return NULL;
}

static void ev_push(MidiEvVec *v, int tick, uint8_t ch32, uint8_t st, uint8_t d1, uint8_t d2) {
    if (v->count == v->cap) {
        v->cap = v->cap ? v->cap * 2 : 4096;
        v->items = (MidiEv *)realloc(v->items, v->cap * sizeof(MidiEv));
    }
    MidiEv *e = &v->items[v->count];
    e->tick = tick;
    e->seq = (uint32_t)v->count;
    e->ch32 = ch32;
    e->st = st;
    e->d1 = d1;
    e->d2 = d2;
    v->count++;
}

typedef struct {
    uint8_t *data;
    size_t len;
    size_t cap;
} ByteBuf;

static void bb_reserve(ByteBuf *b, size_t extra) {
    if (b->len + extra <= b->cap) return;
    size_t nc = b->cap ? b->cap : 1024;
    while (nc < b->len + extra) nc *= 2;
    b->data = (uint8_t *)realloc(b->data, nc);
    b->cap = nc;
}

static void bb_push(ByteBuf *b, uint8_t v) {
    bb_reserve(b, 1);
    b->data[b->len++] = v;
}

static void bb_append(ByteBuf *b, const void *src, size_t n) {
    bb_reserve(b, n);
    memcpy(b->data + b->len, src, n);
    b->len += n;
}

static void bb_vlq(ByteBuf *b, uint32_t val) {
    uint8_t tmp[5];
    int n = 0;
    tmp[n++] = (uint8_t)(val & 0x7Fu);
    val >>= 7;
    while (val) {
        tmp[n++] = (uint8_t)((val & 0x7Fu) | 0x80u);
        val >>= 7;
    }
    for (int i = n - 1; i >= 0; i--) bb_push(b, tmp[i]);
}

static int cmp_ev_ch_seq(const void *pa, const void *pb) {
    const MidiEv *a = (const MidiEv *)pa;
    const MidiEv *b = (const MidiEv *)pb;
    if (a->ch32 != b->ch32) return (int)a->ch32 - (int)b->ch32;
    return (a->seq < b->seq) ? -1 : (a->seq > b->seq ? 1 : 0);
}

static void write_smf(const char *path, MidiEvVec *vec, int bpm, uint8_t sig_byte, int total_ticks) {
    uint8_t num = sig_byte ? (uint8_t)(sig_byte >> 3) : 4;
    if (num < 1) num = 1;
    uint8_t den = sig_byte ? (uint8_t)(sig_byte & 7) : 2;
    if (bpm < 20) bpm = 20;
    int us_per_q = (int)llround(60000000.0 / (double)bpm);
    if (us_per_q < 100000) us_per_q = 100000;

    ByteBuf sorted_trks[32];
    size_t n_tracks = 1;
    memset(sorted_trks, 0, sizeof(sorted_trks));

    ByteBuf t0 = {0};
    uint8_t ts_ev[7] = { 0x00, 0xFF, 0x58, 0x04, num, den, 24 };
    bb_append(&t0, ts_ev, 7);
    bb_push(&t0, 8);
    uint8_t tm_ev[7] = {
        0x00, 0xFF, 0x51, 0x03,
        (uint8_t)((us_per_q >> 16) & 0xFF),
        (uint8_t)((us_per_q >> 8) & 0xFF),
        (uint8_t)(us_per_q & 0xFF)
    };
    bb_append(&t0, tm_ev, 7);
    bb_append(&t0, "\x00\xFF\x2F\x00", 4);
    sorted_trks[0] = t0;

    if (vec->count > 0) {
        qsort(vec->items, vec->count, sizeof(MidiEv), cmp_ev_ch_seq);
    }

    size_t pos = 0;
    while (pos < vec->count) {
        uint8_t ch32 = vec->items[pos].ch32;
        size_t end = pos;
        bool has_note_on = false;
        while (end < vec->count && vec->items[end].ch32 == ch32) {
            if (vec->items[end].st == 0x90 && vec->items[end].d2 > 0) has_note_on = true;
            end++;
        }
        if (has_note_on && n_tracks < 32) {
            uint8_t port = (uint8_t)(ch32 >> 4);
            uint8_t ch = (uint8_t)(ch32 & 0x0Fu);
            ByteBuf tb = {0};
            char name[32];
            snprintf(name, sizeof(name), "%s Ch %d", port ? "Song" : "Kbd/Rhy", ch + 1);
            size_t nlen = strlen(name);
            bb_append(&tb, "\x00\xFF\x03", 3);
            bb_vlq(&tb, (uint32_t)nlen);
            bb_append(&tb, name, nlen);
            uint8_t port_ev[5] = { 0x00, 0xFF, 0x21, 0x01, port };
            bb_append(&tb, port_ev, 5);

            int last_tick = 0;
            bool active[128];
            memset(active, 0, sizeof(active));
            for (size_t i = pos; i < end; i++) {
                const MidiEv *ev = &vec->items[i];
                int dt = ev->tick - last_tick;
                if (dt < 0) dt = 0;
                last_tick = ev->tick;
                bb_vlq(&tb, (uint32_t)dt);
                if (ev->st == 0xC0 || ev->st == 0xD0) {
                    uint8_t msg[2] = { (uint8_t)(ev->st | ch), ev->d1 };
                    bb_append(&tb, msg, 2);
                } else {
                    uint8_t msg[3] = { (uint8_t)(ev->st | ch), ev->d1, ev->d2 };
                    bb_append(&tb, msg, 3);
                    if (ev->st == 0x90 && ev->d2 > 0) active[ev->d1] = true;
                    else if (ev->st == 0x80 || (ev->st == 0x90 && ev->d2 == 0)) active[ev->d1] = false;
                }
            }
            int end_tick = (last_tick > total_ticks) ? last_tick : total_ticks;
            for (int n = 0; n < 128; n++) {
                if (active[n]) {
                    int dt = end_tick - last_tick;
                    if (dt < 0) dt = 0;
                    last_tick = end_tick;
                    bb_vlq(&tb, (uint32_t)dt);
                    uint8_t off_ev[3] = { (uint8_t)(0x80u | ch), (uint8_t)n, 0 };
                    bb_append(&tb, off_ev, 3);
                }
            }
            bb_append(&tb, "\x00\xFF\x2F\x00", 4);
            sorted_trks[n_tracks++] = tb;
        }
        pos = end;
    }

    FILE *f = fopen(path, "wb");
    if (!f) {
        fprintf(stderr, "Error writing '%s'\n", path);
        exit(1);
    }
    uint8_t mthd[14] = {
        'M', 'T', 'h', 'd', 0, 0, 0, 6,
        0, 1,
        (uint8_t)((n_tracks >> 8) & 0xFF), (uint8_t)(n_tracks & 0xFF),
        (uint8_t)((PPQN >> 8) & 0xFF), (uint8_t)(PPQN & 0xFF)
    };
    fwrite(mthd, 1, 14, f);
    for (size_t i = 0; i < n_tracks; i++) {
        uint32_t len = (uint32_t)sorted_trks[i].len;
        uint8_t hdr[8] = {
            'M', 'T', 'r', 'k',
            (uint8_t)((len >> 24) & 0xFF), (uint8_t)((len >> 16) & 0xFF),
            (uint8_t)((len >> 8) & 0xFF), (uint8_t)(len & 0xFF)
        };
        fwrite(hdr, 1, 8, f);
        fwrite(sorted_trks[i].data, 1, len, f);
        free(sorted_trks[i].data);
    }
    fclose(f);
}

/* --- Firmware Capture Hooks --- */

static int musical_tick(const CtkEmu *e) {
    uint16_t tk_m = ctk_sram_u16(e, 0x3550u);
    uint16_t tpm = ctk_sram_u16(e, 0x3552u);
    uint16_t meas = ctk_sram_u16(e, 0x3554u);
    return (int)meas * (tpm ? (int)tpm : 384) + (int)tk_m;
}

static void on_hook_47b6(uc_engine *uc, uint64_t addr, uint32_t sz, void *ud) {
    (void)uc; (void)addr; (void)sz;
    ((Capturer *)ud)->diag_47b6++;
}

static void on_hook_ef00(uc_engine *uc, uint64_t addr, uint32_t sz, void *ud) {
    (void)uc; (void)addr; (void)sz;
    ((Capturer *)ud)->diag_ef00++;
}

static void on_midi_emit(uc_engine *uc, uint64_t addr, uint32_t sz, void *ud) {
    (void)addr; (void)sz;
    Capturer *c = (Capturer *)ud;
    if (!c->capturing) return;

    uint32_t r0 = 0, r7 = 0;
    uc_reg_read(uc, UC_ARM_REG_R0, &r0);
    uc_reg_read(uc, UC_ARM_REG_R7, &r7);
    if (r7 == 0) return;
    if (r0 != 1u) {
        c->dropped++;
        return;
    }
    uint32_t sp = 0;
    uc_reg_read(uc, UC_ARM_REG_SP, &sp);
    uint8_t msg[4];
    if (sp <= 0xFFFCu) {
        memcpy(msg, c->emu->low64k + sp, 4);
    } else {
        uc_mem_read(uc, sp, msg, 4);
    }
    uint8_t st = msg[0], ch32 = msg[1], d1 = msg[2], d2 = msg[3];
    if (st < 0xF0u) {
        if (ch32 == 7u && (st == 0x80u || st == 0x90u) && (d1 == 33u || d1 == 34u || d1 == 37u || d1 == 42u)) {
            return;
        }
        if (c->in_setup && st == 0xB0u && (d1 == 0x78u || d1 == 0x79u || d1 == 0x7Bu)) {
            return;
        }
        int mtick = 0;
        if (!c->in_setup) {
            int raw_tk = musical_tick(c->emu);
            if (!c->has_base_tick) {
                c->base_tick = raw_tk;
                c->has_base_tick = true;
            }
            mtick = raw_tk - c->base_tick;
            if (mtick < 0) mtick = 0;
        }
        ev_push(&c->events, mtick, ch32, st, (uint8_t)(d1 & 0x7Fu), (uint8_t)(d2 & 0x7Fu));
    }
}

static void on_msg_post(uc_engine *uc, uint64_t addr, uint32_t sz, void *ud) {
    (void)addr; (void)sz;
    Capturer *c = (Capturer *)ud;
    if (!c->force_setup_emit) return;
    uint32_t r0 = 0;
    uc_reg_read(uc, UC_ARM_REG_R0, &r0);
    if (r0 == 0x15u || r0 == 0x49u || r0 == 0x4Cu || r0 == 0x4Du || r0 == 0x50u || r0 == 0x55u || r0 == 0x56u) {
        uint32_t r1 = 0;
        uc_reg_read(uc, UC_ARM_REG_R1, &r1);
        r1 |= 0x80u;
        uc_reg_write(uc, UC_ARM_REG_R1, &r1);
    }
}

static void song_info(const uint8_t *rom, int idx, char *name_out, uint8_t *sig_out, int *bpm_out) {
    uint32_t off = ctk_rom_u32(rom, 0x1B54D5u + (uint32_t)idx * 4u);
    uint32_t base = 0x1B54D5u + off;
    char raw[13];
    for (int i = 0; i < 12; i++) {
        uint8_t b = rom[base + 0x42u + i];
        raw[i] = (b < 0x80u) ? (char)b : '?';
    }
    trim_copy(raw, 12, name_out, 32);
    *sig_out = rom[base + 0x4Eu];
    *bpm_out = (int)ctk_rom_u16(rom, base + 0x80u);
}

static void rhythm_info(const uint8_t *rom, int idx, char *name_out, uint8_t *sig_out, int *bpm_out) {
    uint32_t off = ctk_rom_u32(rom, 0x175898u + 2u + (uint32_t)idx * 4u);
    uint32_t base = 0x175898u + off;
    uint32_t elmt = 0;
    for (uint32_t p = base; p + 4u <= base + 64u; p++) {
        if (memcmp(rom + p, "ELMT", 4) == 0) {
            elmt = p;
            break;
        }
    }
    if (!elmt) {
        strcpy(name_out, "untitled");
        *sig_out = 0x22;
        *bpm_out = 120;
        return;
    }
    char raw[9];
    for (int i = 0; i < 8; i++) {
        uint8_t b = rom[elmt - 16u + i];
        raw[i] = (b < 0x80u) ? (char)b : '?';
    }
    trim_copy(raw, 8, name_out, 32);
    *sig_out = rom[elmt - 6u];
    *bpm_out = (int)rom[elmt - 3u];
}

static void safe_name(const char *src, char *dst, size_t dst_sz) {
    char tmp[64];
    size_t n = 0;
    bool prev_us = false;
    for (size_t i = 0; src[i] && n + 1 < sizeof(tmp); i++) {
        unsigned char ch = (unsigned char)src[i];
        if (isalnum(ch) || ch == '.' || ch == '_' || ch == '-') {
            tmp[n++] = (char)ch;
            prev_us = (ch == '_');
        } else if (!prev_us && n > 0) {
            tmp[n++] = '_';
            prev_us = true;
        }
    }
    while (n > 0 && tmp[n - 1] == '_') n--;
    tmp[n] = '\0';
    if (n == 0) strncpy(dst, "untitled", dst_sz);
    else strncpy(dst, tmp, dst_sz);
    dst[dst_sz - 1] = '\0';
}

static void set_chord(CtkEmu *e, const ChordEntry *ch) {
    uint8_t buf[8] = { ch->ctype, ch->bass, 0, 0, ch->root, 0, 0, 0 };
    uc_mem_write(e->uc, 0x0550u, buf, 8);
    ctk_emu_call_thumb(e, 0x1801DD20u, 0x0550u, 0, 0, 0);
}

static void capture_song(Capturer *c, int song_idx, const char *out_path, double max_sec) {
    CtkEmu *e = c->emu;
    char name[32];
    uint8_t sig = 0;
    int bpm = 120;
    song_info(e->rom, song_idx, name, &sig, &bpm);
    printf("Capturing Song %03d: '%s' (sig=0x%02X, hdr_bpm=%d)\n", song_idx, name, sig, bpm);

    c->events.count = 0;
    c->dropped = 0;
    ctk_emu_call_thumb(e, 0x18013388u, 0, 0, 0, 0);
    for (int i = 0; i < 5; i++) ctk_emu_step_tick(e);

    c->capturing = true;
    c->in_setup = true;
    c->force_setup_emit = true;
    ctk_emu_call_thumb(e, 0x180139EAu, (uint32_t)song_idx, 0, 0, 0);
    for (int i = 0; i < 5; i++) ctk_emu_step_tick(e);

    c->in_setup = false;
    c->has_base_tick = false;
    c->base_tick = 0;
    e->diag_irq23_req = 0;
    e->diag_irq23_ran = 0;
    c->diag_47b6 = 0;
    c->diag_ef00 = 0;
    e->count_irq23_diag = true;

    ctk_emu_call_thumb(e, 0x18013040u, 0, 0, 0, 0);
    uint64_t t_start = e->cur_t;
    bool has_music_start = false;
    uint64_t t_music_start = 0, t_music_end = t_start;
    bool seen_active = false;
    int last_mt = musical_tick(e);
    int stall = 0, idle_after_stop = 0;

    int max_ticks = (int)(250.0 * max_sec);
    for (int i = 0; i < max_ticks; i++) {
        ctk_emu_step_tick(e);
        uint8_t song_active = ctk_sram_u8(e, 0x3664u);
        uint8_t playing_3550 = ctk_sram_u8(e, 0x3559u);
        int mt_now = musical_tick(e);
        if (mt_now != last_mt) {
            if (!has_music_start) {
                has_music_start = true;
                t_music_start = e->cur_t;
            } else if (c->force_setup_emit) {
                c->force_setup_emit = false;
            }
            t_music_end = e->cur_t;
            last_mt = mt_now;
            stall = 0;
        } else if (has_music_start) {
            stall++;
        }
        if (song_active) seen_active = true;
        if ((seen_active && song_active == 0) || (has_music_start && stall >= 250)) {
            idle_after_stop++;
            if (idle_after_stop >= 25) break;
        } else if (!playing_3550 && !seen_active && (e->cur_t - t_start > 500)) {
            break;
        }
    }
    c->capturing = false;
    c->force_setup_emit = false;
    e->count_irq23_diag = false;
    ctk_emu_call_thumb(e, 0x1800F018u, 0, 0, 0, 0);

    int mtick = last_mt - (c->has_base_tick ? c->base_tick : 0);
    if (mtick < 0) mtick = 0;
    double dt_s = has_music_start ? ((double)(t_music_end - t_music_start) / 250.0)
                                  : ((double)(e->cur_t - t_start) / 250.0);
    double eff_bpm = (dt_s > 0.0 && mtick > 0) ? (((double)mtick / PPQN) / (dt_s / 60.0)) : (double)bpm;
    uint32_t reg9c = ctk_sram_u32(e, 0x9Cu);
    int timer_bpm = (int)llround(e->irq23_hz * 60.0 / (double)PPQN);
    printf("  events=%zu dropped=%u mticks=%d dur=%.2fs eff_bpm=%.1f timer_bpm=%d\n",
           c->events.count, c->dropped, mtick, dt_s, eff_bpm, timer_bpm);
    printf("  diag: irq23_req=%u irq23_ran=%u call_47b6=%u call_ef00=%u reg9C=%u\n",
           e->diag_irq23_req, e->diag_irq23_ran, c->diag_47b6, c->diag_ef00, reg9c);
    size_t preview = c->events.count < 10 ? c->events.count : 10;
    for (size_t i = 0; i < preview; i++) {
        const MidiEv *ev = &c->events.items[i];
        printf("    (%d, %u, %u, %u, %u)\n", ev->tick, ev->ch32, ev->st, ev->d1, ev->d2);
    }
    int out_bpm = (timer_bpm >= 20 && timer_bpm <= 300) ? timer_bpm : bpm;
    write_smf(out_path, &c->events, out_bpm, sig, mtick);
    printf("  Saved: %s\n", out_path);
}

static void capture_rhythm(Capturer *c, int rhy_idx, const char *out_path,
                           int bars, double max_sec, int section, const ChordSched *sched) {
    CtkEmu *e = c->emu;
    char name[32];
    uint8_t sig = 0;
    int bpm = 120;
    rhythm_info(e->rom, rhy_idx, name, &sig, &bpm);
    printf("Capturing Rhythm %03d: '%s' (sig=0x%02X, bpm=%d, sec=%d)\n", rhy_idx, name, sig, bpm, section);

    c->events.count = 0;
    c->dropped = 0;
    ctk_emu_call_thumb(e, 0x1800F018u, 0, 0, 0, 0);
    c->capturing = true;
    c->in_setup = true;
    c->force_setup_emit = true;
    ctk_emu_call_thumb(e, 0x1800C7B4u, (uint32_t)rhy_idx, 0, 0, 0);
    ctk_emu_call_thumb(e, 0x1800D2D0u, 0, 0, 0, 0);
    ctk_emu_call_thumb(e, 0x1800D090u, 0x33B0u, 0, 0, 0);
    ctk_emu_call_thumb(e, 0x1800D090u, 0x33D0u, 0, 0, 0);
    for (int i = 0; i < 5; i++) ctk_emu_step_tick(e);

    uint8_t acomp_on = (sched->count > 0) ? 1u : 0u;
    uc_mem_write(e->uc, 0x341Au, &acomp_on, 1);
    const ChordEntry *c0 = find_chord(sched, 0);
    if (c0) set_chord(e, c0);

    c->in_setup = false;
    c->has_base_tick = true;
    c->base_tick = 0;
    e->diag_irq23_req = 0;
    e->diag_irq23_ran = 0;
    c->diag_47b6 = 0;
    c->diag_ef00 = 0;

    ctk_emu_call_thumb(e, 0x1800C71Eu, 0, 0, 0, 0);
    ctk_emu_call_thumb(e, 0x1800C6D6u, (uint32_t)section, 0, 0, 0);
    ctk_emu_call_thumb(e, 0x18014934u, 0, 0, 0, 0);
    ctk_emu_call_thumb(e, 0x1800EFE8u, 0, 0, 0, 0);

    uint64_t t_start = e->cur_t;
    int last_meas = -1;
    bool rearmed_chord = false;
    int max_ticks = (int)(250.0 * max_sec);
    for (int i = 0; i < max_ticks; i++) {
        ctk_emu_step_tick(e);
        if (sched->count > 0 && !rearmed_chord && ctk_sram_u8(e, 0x6610u + 0x16u) != 0) {
            if (c0) set_chord(e, c0);
            rearmed_chord = true;
        }
        int meas = (int)ctk_sram_u16(e, 0x3554u);
        if (meas != last_meas) {
            last_meas = meas;
            if (meas >= 1) c->force_setup_emit = false;
            const ChordEntry *cm = find_chord(sched, meas);
            if (cm) set_chord(e, cm);
        }
        if (meas >= bars) break;
    }

    c->capturing = false;
    c->force_setup_emit = false;
    ctk_emu_call_thumb(e, 0x1800F018u, 0, 0, 0, 0);

    int mtick = musical_tick(e);
    double dt_s = (double)(e->cur_t - t_start) / 250.0;
    double eff_bpm = (dt_s > 0.0 && mtick > 0) ? (((double)mtick / PPQN) / (dt_s / 60.0)) : (double)bpm;
    printf("  events=%zu dropped=%u mticks=%d dur=%.2fs eff_bpm=%.1f hdr_bpm=%d\n",
           c->events.count, c->dropped, mtick, dt_s, eff_bpm, bpm);
    write_smf(out_path, &c->events, bpm, sig, mtick);
    printf("  Saved: %s\n", out_path);
}

static int parse_section(const char *s) {
    static const struct { const char *name; int id; } secs[] = {
        {"normal", 0}, {"var", 1}, {"fill1", 2}, {"fill2", 3}, {"intro", 4}, {"ending", 5}
    };
    bool all_digit = (*s != '\0');
    for (const char *p = s; *p; p++) {
        if (!isdigit((unsigned char)*p)) { all_digit = false; break; }
    }
    if (all_digit) return atoi(s);
    for (size_t i = 0; i < sizeof(secs) / sizeof(secs[0]); i++) {
        if (ascii_icmp(s, secs[i].name) == 0) return secs[i].id;
    }
    fprintf(stderr, "Invalid section: '%s'\n", s);
    exit(1);
}

static void print_help(const char *prog) {
    printf("Usage: %s [options]\n"
           "  --rom <path>       Path to CTK-2100 ROM (.zip or 2 MB .ic2/.bin)\n"
           "  --song <idx>       Song Bank index (0..109)\n"
           "  --rhythm <idx>     Rhythm index (0..149)\n"
           "  --all-songs        Dump all 110 Song Bank tunes\n"
           "  --all-rhythms      Dump all 150 Rhythms\n"
           "  --bars <n>         Bars to capture for rhythm (default: 8)\n"
           "  --section <sec>    normal, var, fill1, fill2, intro, ending (or 0..5)\n"
           "  --chord <spec>     Chord or bar progression (e.g. 'C', '0:C,2:F,3:G7')\n"
           "  --max-sec <sec>    Safety timeout in seconds (default: 180)\n"
           "  --out <path>       Output .mid path (single song/rhythm)\n"
           "  --out-dir <dir>    Output directory for --all-songs / --all-rhythms\n", prog);
}

int main(int argc, char **argv) {
    const char *rom_path = NULL;
    int song = -1, rhythm = -1;
    bool all_songs = false, all_rhythms = false;
    int bars = 8;
    const char *section_s = "normal";
    const char *chord_s = NULL;
    double max_sec = 180.0;
    const char *out = NULL;
    const char *out_dir = ".";

    for (int i = 1; i < argc; i++) {
        const char *a = argv[i];
        if (strcmp(a, "-h") == 0 || strcmp(a, "--help") == 0) { print_help(argv[0]); return 0; }
        else if (strcmp(a, "--rom") == 0 && i + 1 < argc) rom_path = argv[++i];
        else if (strcmp(a, "--song") == 0 && i + 1 < argc) song = atoi(argv[++i]);
        else if (strcmp(a, "--rhythm") == 0 && i + 1 < argc) rhythm = atoi(argv[++i]);
        else if (strcmp(a, "--all-songs") == 0) all_songs = true;
        else if (strcmp(a, "--all-rhythms") == 0) all_rhythms = true;
        else if (strcmp(a, "--bars") == 0 && i + 1 < argc) bars = atoi(argv[++i]);
        else if (strcmp(a, "--section") == 0 && i + 1 < argc) section_s = argv[++i];
        else if (strcmp(a, "--chord") == 0 && i + 1 < argc) chord_s = argv[++i];
        else if (strcmp(a, "--max-sec") == 0 && i + 1 < argc) max_sec = atof(argv[++i]);
        else if (strcmp(a, "--out") == 0 && i + 1 < argc) out = argv[++i];
        else if (strcmp(a, "--out-dir") == 0 && i + 1 < argc) out_dir = argv[++i];
        else { fprintf(stderr, "Unknown or incomplete argument: %s\n", a); return 1; }
    }

    if (!all_songs && !all_rhythms && song < 0 && rhythm < 0) {
        print_help(argv[0]);
        return 0;
    }

    int sec_id = parse_section(section_s);
    ChordSched sched;
    parse_chord_spec(chord_s, &sched);

    double t0 = ctk_now_sec();
    uint8_t *rom = ctk_load_rom(rom_path, argv[0]);
    CtkEmuConfig cfg = {0};
    CtkEmu *emu = ctk_emu_create(rom, &cfg);

    Capturer cap = {0};
    cap.emu = emu;

    uc_hook h1 = 0, h2 = 0, h3 = 0, h4 = 0;
    uc_hook_add(emu->uc, &h1, UC_HOOK_CODE, on_hook_47b6, &cap, 0x180047B6u, 0x180047B6u);
    uc_hook_add(emu->uc, &h2, UC_HOOK_CODE, on_hook_ef00, &cap, 0x1800EF00u, 0x1800EF00u);
    uc_hook_add(emu->uc, &h3, UC_HOOK_CODE, on_midi_emit, &cap, 0x180065B8u, 0x180065B8u);
    uc_hook_add(emu->uc, &h4, UC_HOOK_CODE, on_msg_post,  &cap, 0x180050BAu, 0x180050BAu);

    ctk_emu_boot(emu, 150);

    char path[1024], raw_nm[32], snm[64];
    uint8_t sig;
    int bpm;
    if (all_songs) {
        ctk_mkdir_p(out_dir);
        for (int i = 0; i < 110; i++) {
            song_info(rom, i, raw_nm, &sig, &bpm);
            safe_name(raw_nm, snm, sizeof(snm));
            snprintf(path, sizeof(path), "%s/song_%03d_%s.mid", out_dir, i, snm);
            capture_song(&cap, i, path, max_sec);
        }
    } else if (all_rhythms) {
        ctk_mkdir_p(out_dir);
        for (int i = 0; i < 150; i++) {
            rhythm_info(rom, i, raw_nm, &sig, &bpm);
            safe_name(raw_nm, snm, sizeof(snm));
            snprintf(path, sizeof(path), "%s/rhythm_%03d_%s.mid", out_dir, i, snm);
            capture_rhythm(&cap, i, path, bars, max_sec, sec_id, &sched);
        }
    } else if (song >= 0) {
        if (out) {
            capture_song(&cap, song, out, max_sec);
        } else {
            snprintf(path, sizeof(path), "song_%03d.mid", song);
            capture_song(&cap, song, path, max_sec);
        }
    } else if (rhythm >= 0) {
        if (out) {
            capture_rhythm(&cap, rhythm, out, bars, max_sec, sec_id, &sched);
        } else {
            snprintf(path, sizeof(path), "rhythm_%03d.mid", rhythm);
            capture_rhythm(&cap, rhythm, path, bars, max_sec, sec_id, &sched);
        }
    }

    printf("Done in %.2fs\n", ctk_now_sec() - t0);

    free(cap.events.items);
    free(sched.items);
    ctk_emu_destroy(emu);
    free(rom);
    return 0;
}