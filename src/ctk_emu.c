#include "ctk_emu.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <direct.h>
#include <windows.h>
#else
#include <sys/stat.h>
#include <time.h>
#endif

#define SENTINEL 0x1FFEFF00u

static uint32_t rd_le32(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static uint16_t rd_le16(const uint8_t *p) {
    return (uint16_t)p[0] | ((uint16_t)p[1] << 8);
}

static uint64_t rd_le_sz(const uint8_t *p, unsigned sz) {
    uint64_t v = 0;
    for (unsigned i = 0; i < sz; i++) v |= (uint64_t)p[i] << (8u * i);
    return v;
}

static void wr_le_sz(uint8_t *p, unsigned sz, uint64_t v) {
    for (unsigned i = 0; i < sz; i++) p[i] = (uint8_t)((v >> (8u * i)) & 0xFFu);
}

/* --- Minimal ZIP + RFC1951 DEFLATE + CRC32 ROM Loader --- */

static uint32_t crc32_ieee(const uint8_t *data, size_t len) {
    uint32_t crc = 0xFFFFFFFFu;
    for (size_t i = 0; i < len; i++) {
        crc ^= data[i];
        for (int b = 0; b < 8; b++) {
            crc = (crc & 1u) ? ((crc >> 1) ^ 0xEDB88320u) : (crc >> 1);
        }
    }
    return crc ^ 0xFFFFFFFFu;
}

typedef struct {
    const uint8_t *in;
    size_t in_len;
    size_t in_pos;
    uint32_t bitbuf;
    int bitcnt;
    uint8_t *out;
    size_t out_len;
    size_t out_pos;
} InflateState;

typedef struct {
    int count[16];
    int symbol[288];
} HuffTree;

static int inf_bits(InflateState *s, int n) {
    while (s->bitcnt < n) {
        if (s->in_pos >= s->in_len) return -1;
        s->bitbuf |= (uint32_t)s->in[s->in_pos++] << s->bitcnt;
        s->bitcnt += 8;
    }
    int val = (int)(s->bitbuf & ((1u << n) - 1u));
    s->bitbuf >>= n;
    s->bitcnt -= n;
    return val;
}

static int huff_build(HuffTree *h, const int *lengths, int n_syms) {
    int offs[16];
    memset(h->count, 0, sizeof(h->count));
    for (int i = 0; i < n_syms; i++) {
        if (lengths[i] < 0 || lengths[i] > 15) return -1;
        h->count[lengths[i]]++;
    }
    if (h->count[0] == n_syms) return 0;
    int left = 1;
    for (int len = 1; len <= 15; len++) {
        left <<= 1;
        left -= h->count[len];
        if (left < 0) return -1;
    }
    offs[1] = 0;
    for (int len = 1; len < 15; len++) {
        offs[len + 1] = offs[len] + h->count[len];
    }
    for (int sym = 0; sym < n_syms; sym++) {
        int l = lengths[sym];
        if (l != 0) h->symbol[offs[l]++] = sym;
    }
    return 0;
}

static int huff_decode(InflateState *s, const HuffTree *h) {
    int code = 0, first = 0, index = 0;
    for (int len = 1; len <= 15; len++) {
        int bit = inf_bits(s, 1);
        if (bit < 0) return -1;
        code |= bit;
        int c = h->count[len];
        if (code - c < first) return h->symbol[index + (code - first)];
        index += c;
        first += c;
        first <<= 1;
        code <<= 1;
    }
    return -1;
}

static int inf_codes(InflateState *s, const HuffTree *litlen, const HuffTree *dist) {
    static const uint16_t len_base[29] = {
        3, 4, 5, 6, 7, 8, 9, 10, 11, 13, 15, 17, 19, 23, 27, 31,
        35, 43, 51, 59, 67, 83, 99, 115, 131, 163, 195, 227, 258
    };
    static const uint8_t len_extra[29] = {
        0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2, 2,
        3, 3, 3, 3, 4, 4, 4, 4, 5, 5, 5, 5, 0
    };
    static const uint16_t dist_base[30] = {
        1, 2, 3, 4, 5, 7, 9, 13, 17, 25, 33, 49, 65, 97, 129, 193,
        257, 385, 513, 769, 1025, 1537, 2049, 3073, 4097, 6145, 8193, 12289, 16385, 24577
    };
    static const uint8_t dist_extra[30] = {
        0, 0, 0, 0, 1, 1, 2, 2, 3, 3, 4, 4, 5, 5, 6, 6,
        7, 7, 8, 8, 9, 9, 10, 10, 11, 11, 12, 12, 13, 13
    };
    for (;;) {
        int sym = huff_decode(s, litlen);
        if (sym < 0) return -1;
        if (sym < 256) {
            if (s->out_pos >= s->out_len) return -1;
            s->out[s->out_pos++] = (uint8_t)sym;
        } else if (sym == 256) {
            return 0;
        } else {
            sym -= 257;
            if (sym >= 29) return -1;
            int ex = inf_bits(s, len_extra[sym]);
            if (ex < 0) return -1;
            uint32_t mlen = (uint32_t)len_base[sym] + (uint32_t)ex;
            int dsym = huff_decode(s, dist);
            if (dsym < 0 || dsym >= 30) return -1;
            int dex = inf_bits(s, dist_extra[dsym]);
            if (dex < 0) return -1;
            uint32_t mdist = (uint32_t)dist_base[dsym] + (uint32_t)dex;
            if (mdist > s->out_pos || s->out_pos + mlen > s->out_len) return -1;
            for (uint32_t i = 0; i < mlen; i++) {
                s->out[s->out_pos] = s->out[s->out_pos - mdist];
                s->out_pos++;
            }
        }
    }
}

static int deflate_decompress(const uint8_t *in, size_t in_len, uint8_t *out, size_t out_len) {
    static const uint8_t cl_order[19] = {
        16, 17, 18, 0, 8, 7, 9, 6, 10, 5, 11, 4, 12, 3, 13, 2, 14, 1, 15
    };
    InflateState s = { in, in_len, 0, 0, 0, out, out_len, 0 };
    int bfinal = 0;
    do {
        bfinal = inf_bits(&s, 1);
        int btype = inf_bits(&s, 2);
        if (bfinal < 0 || btype < 0) return -1;
        if (btype == 0) {
            s.bitbuf = 0;
            s.bitcnt = 0;
            if (s.in_pos + 4 > s.in_len) return -1;
            uint16_t len = rd_le16(s.in + s.in_pos);
            uint16_t nlen = rd_le16(s.in + s.in_pos + 2);
            s.in_pos += 4;
            if ((uint16_t)(len ^ 0xFFFFu) != nlen) return -1;
            if (s.in_pos + len > s.in_len || s.out_pos + len > s.out_len) return -1;
            memcpy(s.out + s.out_pos, s.in + s.in_pos, len);
            s.in_pos += len;
            s.out_pos += len;
        } else if (btype == 1) {
            int ll[288], dl[30];
            for (int i = 0; i <= 143; i++) ll[i] = 8;
            for (int i = 144; i <= 255; i++) ll[i] = 9;
            for (int i = 256; i <= 279; i++) ll[i] = 7;
            for (int i = 280; i <= 287; i++) ll[i] = 8;
            for (int i = 0; i < 30; i++) dl[i] = 5;
            HuffTree lt, dt;
            if (huff_build(&lt, ll, 288) != 0 || huff_build(&dt, dl, 30) != 0) return -1;
            if (inf_codes(&s, &lt, &dt) != 0) return -1;
        } else if (btype == 2) {
            int hlit = inf_bits(&s, 5);
            int hdist = inf_bits(&s, 5);
            int hclen = inf_bits(&s, 4);
            if (hlit < 0 || hdist < 0 || hclen < 0) return -1;
            hlit += 257;
            hdist += 1;
            hclen += 4;
            if (hlit > 286 || hdist > 30) return -1;
            int cl[19];
            memset(cl, 0, sizeof(cl));
            for (int i = 0; i < hclen; i++) {
                int v = inf_bits(&s, 3);
                if (v < 0) return -1;
                cl[cl_order[i]] = v;
            }
            HuffTree ct;
            if (huff_build(&ct, cl, 19) != 0) return -1;
            int lengths[286 + 30];
            int total = hlit + hdist;
            int idx = 0;
            while (idx < total) {
                int sym = huff_decode(&s, &ct);
                if (sym < 0) return -1;
                if (sym < 16) {
                    lengths[idx++] = sym;
                } else {
                    int rep_val = 0, rep_cnt = 0;
                    if (sym == 16) {
                        if (idx == 0) return -1;
                        int b = inf_bits(&s, 2);
                        if (b < 0) return -1;
                        rep_val = lengths[idx - 1];
                        rep_cnt = 3 + b;
                    } else if (sym == 17) {
                        int b = inf_bits(&s, 3);
                        if (b < 0) return -1;
                        rep_cnt = 3 + b;
                    } else {
                        int b = inf_bits(&s, 7);
                        if (b < 0) return -1;
                        rep_cnt = 11 + b;
                    }
                    if (idx + rep_cnt > total) return -1;
                    while (rep_cnt--) lengths[idx++] = rep_val;
                }
            }
            if (lengths[256] == 0) return -1;
            HuffTree lt, dt;
            if (huff_build(&lt, lengths, hlit) != 0) return -1;
            if (huff_build(&dt, lengths + hlit, hdist) != 0) return -1;
            if (inf_codes(&s, &lt, &dt) != 0) return -1;
        } else {
            return -1;
        }
    } while (!bfinal);
    return (s.out_pos == out_len) ? 0 : -1;
}

static uint8_t *read_rom_file(const char *path) {
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    fseek(f, 0, SEEK_END);
    long sz_l = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (sz_l <= 0) {
        fclose(f);
        return NULL;
    }
    size_t sz = (size_t)sz_l;
    uint8_t *buf = (uint8_t *)malloc(sz);
    if (!buf || fread(buf, 1, sz, f) != sz) {
        free(buf);
        fclose(f);
        return NULL;
    }
    fclose(f);

    if (sz >= 22 && buf[0] == 'P' && buf[1] == 'K') {
        size_t min_pos = (sz > 65557) ? (sz - 65557) : 0;
        size_t eocd = 0;
        bool found = false;
        for (size_t p = sz - 22;; p--) {
            if (rd_le32(buf + p) == 0x06054B50u) {
                eocd = p;
                found = true;
                break;
            }
            if (p == min_pos) break;
        }
        if (!found) {
            free(buf);
            return NULL;
        }
        uint16_t entries = rd_le16(buf + eocd + 10);
        uint32_t cd_off = rd_le32(buf + eocd + 16);
        size_t pos = cd_off;
        for (uint16_t i = 0; i < entries; i++) {
            if (pos + 46 > sz || rd_le32(buf + pos) != 0x02014B50u) break;
            uint16_t method = rd_le16(buf + pos + 10);
            uint32_t crc = rd_le32(buf + pos + 16);
            uint32_t csize = rd_le32(buf + pos + 20);
            uint32_t usize = rd_le32(buf + pos + 24);
            uint16_t fn_len = rd_le16(buf + pos + 28);
            uint16_t ex_len = rd_le16(buf + pos + 30);
            uint16_t cm_len = rd_le16(buf + pos + 32);
            uint32_t lh_off = rd_le32(buf + pos + 42);
            pos += (size_t)46 + fn_len + ex_len + cm_len;

            if (usize == CTK_ROM_SIZE) {
                if ((size_t)lh_off + 30 > sz || rd_le32(buf + lh_off) != 0x04034B50u) {
                    free(buf);
                    return NULL;
                }
                uint16_t lfn = rd_le16(buf + lh_off + 26);
                uint16_t lex = rd_le16(buf + lh_off + 28);
                size_t doff = (size_t)lh_off + 30 + lfn + lex;
                if (doff + csize > sz) {
                    free(buf);
                    return NULL;
                }
                uint8_t *rom = (uint8_t *)malloc(CTK_ROM_SIZE);
                if (!rom) {
                    free(buf);
                    return NULL;
                }
                bool ok = false;
                if (method == 0 && csize == CTK_ROM_SIZE) {
                    memcpy(rom, buf + doff, CTK_ROM_SIZE);
                    ok = true;
                } else if (method == 8) {
                    ok = (deflate_decompress(buf + doff, csize, rom, CTK_ROM_SIZE) == 0);
                }
                free(buf);
                if (!ok || crc32_ieee(rom, CTK_ROM_SIZE) != crc) {
                    free(rom);
                    return NULL;
                }
                return rom;
            }
        }
        free(buf);
        return NULL;
    }

    if (sz != CTK_ROM_SIZE) {
        free(buf);
        return NULL;
    }
    return buf;
}

uint8_t *ctk_load_rom(const char *rom_path, const char *argv0) {
    if (rom_path) {
        uint8_t *r = read_rom_file(rom_path);
        if (!r) {
            fprintf(stderr, "Error: Failed to load 2 MB ROM from '%s'\n", rom_path);
            exit(1);
        }
        return r;
    }
    static const char *names[] = { "ctk2100.zip", "ctk2100.ic2", "ctk2100.bin", "roms/ctk2100.zip" };
    for (size_t i = 0; i < sizeof(names) / sizeof(names[0]); i++) {
        uint8_t *r = read_rom_file(names[i]);
        if (r) return r;
    }
    if (argv0) {
        const char *slash1 = strrchr(argv0, '/');
        const char *slash2 = strrchr(argv0, '\\');
        const char *slash = (slash1 > slash2) ? slash1 : slash2;
        if (slash) {
            size_t dlen = (size_t)(slash - argv0 + 1);
            char path[1024];
            for (size_t i = 0; i < sizeof(names) / sizeof(names[0]); i++) {
                if (dlen + strlen(names[i]) + 1 < sizeof(path)) {
                    memcpy(path, argv0, dlen);
                    strcpy(path + dlen, names[i]);
                    uint8_t *r = read_rom_file(path);
                    if (r) return r;
                }
            }
        }
    }
    fprintf(stderr, "Error: ROM not found; pass --rom <path>.\n");
    exit(1);
}

/* --- VIC & MMIO Callbacks --- */

static uint32_t get_cur_vect(const CtkEmu *e) {
    uint32_t pending = e->vic_raw & e->vic_en & ~e->vic_sel;
    if ((pending >> 21) & 1u) return 0x18000174u;
    for (int s = 0; s < 16; s++) {
        if ((e->vic_ctl[s] & 0x20u) && ((pending >> (e->vic_ctl[s] & 0x1Fu)) & 1u)) {
            return e->vic_vect[s];
        }
    }
    return e->vic_def;
}

static uint64_t mmio_usb_read(uc_engine *uc, uint64_t off, unsigned size, void *ud) {
    (void)uc; (void)off; (void)size; (void)ud;
    return 0;
}

static void mmio_usb_write(uc_engine *uc, uint64_t off, unsigned size, uint64_t val, void *ud) {
    (void)uc; (void)off; (void)size; (void)val; (void)ud;
}

static uint64_t mmio_vic_read(uc_engine *uc, uint64_t off, unsigned size, void *ud) {
    (void)uc; (void)size;
    CtkEmu *e = (CtkEmu *)ud;
    if (off == 0x000) return e->vic_raw & e->vic_en & ~e->vic_sel;
    if (off == 0x008) return e->vic_raw;
    if (off == 0x010) return e->vic_en;
    if (off == 0x030) return get_cur_vect(e);
    return 0;
}

static void mmio_vic_write(uc_engine *uc, uint64_t off, unsigned size, uint64_t val, void *ud) {
    (void)uc; (void)size;
    CtkEmu *e = (CtkEmu *)ud;
    uint32_t v = (uint32_t)val;
    if (off == 0x00C) e->vic_sel = v;
    else if (off == 0x010) e->vic_en |= v;
    else if (off == 0x014) e->vic_en &= ~v;
    else if (off == 0x034) e->vic_def = v;
    else if (off == 0x2C8) e->vic_raw &= ~v;
    else if (off >= 0x100 && off < 0x140) e->vic_vect[(off - 0x100) >> 2] = v;
    else if (off >= 0x200 && off < 0x240) e->vic_ctl[(off - 0x200) >> 2] = v;
}

static uint64_t mmio_2a003_read(uc_engine *uc, uint64_t off, unsigned size, void *ud) {
    (void)uc;
    CtkEmu *e = (CtkEmu *)ud;
    if (off == 0x514 || off == 0x524) return 1;
    if (off + size <= sizeof(e->io_2a003)) return rd_le_sz(e->io_2a003 + off, size);
    return 0;
}

static void mmio_2a003_write(uc_engine *uc, uint64_t off, unsigned size, uint64_t val, void *ud) {
    CtkEmu *e = (CtkEmu *)ud;
    if (off + size <= sizeof(e->io_2a003)) wr_le_sz(e->io_2a003 + off, size, val);
    if (off == 0xE00) {
        bool new_on = (val & 1u) != 0;
        if (new_on != e->ram_on) {
            if (new_on) {
                uc_mem_write(uc, 0, e->sram0, 0x10000);
            } else {
                memcpy(e->sram0, e->low64k, 0x10000);
                uc_mem_write(uc, 0, e->rom, 0x10000);
            }
            e->ram_on = new_on;
        }
    } else if (off == 0x524 && (val & 0xFFFFu) > 0) {
        e->irq23_hz = 5480832.0 / (double)(val & 0xFFFFu);
    }
}

static uint64_t mmio_1ffe_read(uc_engine *uc, uint64_t off, unsigned size, void *ud) {
    (void)uc;
    CtkEmu *e = (CtkEmu *)ud;
    if (off + size <= sizeof(e->dsp_ram)) return rd_le_sz(e->dsp_ram + off, size);
    return 0;
}

static void mmio_1ffe_write(uc_engine *uc, uint64_t off, unsigned size, uint64_t val, void *ud) {
    (void)uc;
    CtkEmu *e = (CtkEmu *)ud;
    if (off + size <= sizeof(e->dsp_ram)) wr_le_sz(e->dsp_ram + off, size, val);
    if (e->cfg.audio_mmio && e->cfg.on_1ffe_write) {
        e->cfg.on_1ffe_write(e->cfg.user, (uint32_t)off, size, val);
    }
}

static uint64_t mmio_1fff_read(uc_engine *uc, uint64_t off, unsigned size, void *ud) {
    (void)uc;
    CtkEmu *e = (CtkEmu *)ud;
    if (e->cfg.audio_mmio && e->cfg.on_1fff_read) {
        return e->cfg.on_1fff_read(e->cfg.user, (uint32_t)off, size);
    }
    if (off + size <= sizeof(e->io_1fff)) return rd_le_sz(e->io_1fff + off, size);
    return 0;
}

static void mmio_1fff_write(uc_engine *uc, uint64_t off, unsigned size, uint64_t val, void *ud) {
    (void)uc;
    CtkEmu *e = (CtkEmu *)ud;
    if (off + size <= sizeof(e->io_1fff)) wr_le_sz(e->io_1fff + off, size, val);
    if (e->cfg.audio_mmio && e->cfg.on_1fff_write) {
        e->cfg.on_1fff_write(e->cfg.user, (uint32_t)off, size, val);
    }
}

static bool on_unmapped(uc_engine *uc, uc_mem_type type, uint64_t addr, int size, int64_t val, void *ud) {
    CtkEmu *e = (CtkEmu *)ud;
    (void)val;
    uint32_t pc = 0, lr = 0;
    uc_reg_read(uc, UC_ARM_REG_PC, &pc);
    uc_reg_read(uc, UC_ARM_REG_LR, &lr);
    fprintf(stderr, "\n[UNMAPPED] type=%d addr=0x%08X sz=%d PC=0x%08X LR=0x%08X\n",
            (int)type, (uint32_t)addr, size, pc, lr);
    fprintf(stderr, "  0x54C=0x%08X 0x9C8=0x%08X\n",
            ctk_sram_u32(e, 0x54C), ctk_sram_u32(e, 0x9C8));
    return false;
}

static void on_delay_56(uc_engine *uc, uint64_t addr, uint32_t size, void *ud) {
    (void)addr; (void)size;
    CtkEmu *e = (CtkEmu *)ud;
    if (e->ram_on && e->fast_delay) {
        uint32_t r0 = 0;
        uc_reg_read(uc, UC_ARM_REG_R0, &r0);
        if (r0 > 2u) {
            r0 = 2u;
            uc_reg_write(uc, UC_ARM_REG_R0, &r0);
        }
    }
}

static void on_panel_poll(uc_engine *uc, uint64_t addr, uint32_t size, void *ud) {
    (void)addr; (void)size; (void)ud;
    uint32_t r0 = 3u;
    uc_reg_write(uc, UC_ARM_REG_R0, &r0);
}

static void on_boot_midi_hit(uc_engine *uc, uint64_t addr, uint32_t size, void *ud) {
    (void)uc; (void)addr; (void)size;
    CtkEmu *e = (CtkEmu *)ud;
    e->midi_hit = true;
}

#define CHECK_UC(expr) do { \
    uc_err _err = (expr); \
    if (_err != UC_ERR_OK) { \
        fprintf(stderr, "Unicorn error (%s:%d): %s\n", __FILE__, __LINE__, uc_strerror(_err)); \
        exit(1); \
    } \
} while (0)

CtkEmu *ctk_emu_create(const uint8_t *rom, const CtkEmuConfig *cfg) {
    CtkEmu *e = (CtkEmu *)calloc(1, sizeof(CtkEmu));
    if (!e) return NULL;
    e->rom = rom;
    if (cfg) e->cfg = *cfg;
    e->irq23_hz = 384.0;

    e->low_rom_hi = (uint8_t *)malloc(0x1F0000u);
    if (!e->low_rom_hi) {
        free(e);
        return NULL;
    }
    memcpy(e->low64k, rom, 0x10000u);
    memcpy(e->low_rom_hi, rom + 0x10000u, 0x1F0000u);

    CHECK_UC(uc_open(UC_ARCH_ARM, UC_MODE_ARM, &e->uc));

    CHECK_UC(uc_mem_map_ptr(e->uc, 0x00000000u, 0x010000u, UC_PROT_ALL, e->low64k));
    CHECK_UC(uc_mem_map_ptr(e->uc, 0x00010000u, 0x1F0000u, UC_PROT_ALL, e->low_rom_hi));

    static const uint32_t mir_bases[3] = { 0x08000000u, 0x10000000u, 0x18000000u };
    for (int i = 0; i < 3; i++) {
        CHECK_UC(uc_mem_map_ptr(e->uc, mir_bases[i], CTK_ROM_SIZE, UC_PROT_READ | UC_PROT_EXEC, (void *)rom));
    }

    CHECK_UC(uc_mem_map(e->uc, 0x1FFD0000u, 0x10000u, UC_PROT_ALL));
    CHECK_UC(uc_mmio_map(e->uc, 0x1FFE0000u, 0x1000u, mmio_1ffe_read, e, mmio_1ffe_write, e));
    CHECK_UC(uc_mem_map(e->uc, 0x1FFE1000u, 0xF000u, UC_PROT_ALL));
    CHECK_UC(uc_mmio_map(e->uc, 0x1FFF0000u, 0x1000u, mmio_1fff_read, e, mmio_1fff_write, e));
    CHECK_UC(uc_mmio_map(e->uc, 0x2A003000u, 0x1000u, mmio_2a003_read, e, mmio_2a003_write, e));
    CHECK_UC(uc_mmio_map(e->uc, 0x50000000u, 0x1000u, mmio_usb_read, e, mmio_usb_write, e));
    CHECK_UC(uc_mmio_map(e->uc, 0xFFFFF000u, 0x1000u, mmio_vic_read, e, mmio_vic_write, e));

    uc_hook h_unmap = 0, h_delay = 0, h_panel = 0;
    CHECK_UC(uc_hook_add(e->uc, &h_unmap,
        UC_HOOK_MEM_READ_UNMAPPED | UC_HOOK_MEM_WRITE_UNMAPPED | UC_HOOK_MEM_FETCH_UNMAPPED,
        on_unmapped, e, 1, 0));
    CHECK_UC(uc_hook_add(e->uc, &h_delay, UC_HOOK_CODE, on_delay_56, e, 0x00000056u, 0x00000058u));
    CHECK_UC(uc_hook_add(e->uc, &h_panel, UC_HOOK_CODE, on_panel_poll, e, 0x18002D10u, 0x18002D10u));

    return e;
}

void ctk_emu_destroy(CtkEmu *e) {
    if (!e) return;
    if (e->uc) uc_close(e->uc);
    free(e->low_rom_hi);
    free(e);
}

void ctk_emu_trigger_irq(CtkEmu *e, int bit) {
    if (bit == 23 && e->count_irq23_diag) e->diag_irq23_req++;
    e->vic_raw |= (1u << bit);
    uint32_t cpsr = 0;
    uc_reg_read(e->uc, UC_ARM_REG_CPSR, &cpsr);
    if ((cpsr & 0x80u) == 0 && (e->vic_raw & e->vic_en & ~e->vic_sel) != 0 && get_cur_vect(e) != 0) {
        if (bit == 23 && e->count_irq23_diag) e->diag_irq23_ran++;
        uint8_t bus_save[32];
        if (e->cfg.on_irq_save) e->cfg.on_irq_save(e->cfg.user, bus_save);

        uint32_t ret_pc = 0;
        uc_reg_read(e->uc, UC_ARM_REG_PC, &ret_pc);
        uint32_t irq_cpsr = (cpsr & 0xF0000040u) | 0x92u;
        uint32_t spsr = cpsr & ~0x20u;
        uint32_t lr = SENTINEL + 4u;
        uc_reg_write(e->uc, UC_ARM_REG_CPSR, &irq_cpsr);
        uc_reg_write(e->uc, UC_ARM_REG_SPSR, &spsr);
        uc_reg_write(e->uc, UC_ARM_REG_LR, &lr);

        CHECK_UC(uc_emu_start(e->uc, 0x00000018u, SENTINEL, 0, e->count_mode ? 200000u : 0u));

        uc_reg_write(e->uc, UC_ARM_REG_PC, &ret_pc);
        uc_reg_write(e->uc, UC_ARM_REG_CPSR, &cpsr);
        if (e->cfg.on_irq_restore) e->cfg.on_irq_restore(e->cfg.user, bus_save);
    }
    e->vic_raw &= ~(1u << bit);
}

uint32_t ctk_emu_rb_used(const CtkEmu *e, uint32_t ptr_addr) {
    uint32_t rb = ctk_sram_u32(e, ptr_addr);
    if (rb == 0 || rb + 12u > 0x10000u) return 0;
    uint32_t tail = ctk_sram_u32(e, rb);
    uint32_t head = ctk_sram_u32(e, rb + 4u);
    uint32_t size = ctk_sram_u32(e, rb + 8u);
    if (size == 0) return 0;
    return (head >= tail) ? (head - tail) : (size - (tail - head));
}

void ctk_emu_drain_main(CtkEmu *e) {
    for (int iter = 0; iter < 512; iter++) {
        if (ctk_sram_u32(e, 0x5Cu) & 4u) break;
        CHECK_UC(uc_emu_start(e->uc, 0x1800048Cu | 1u, 0x18000490u, 0, 0));
        if (ctk_emu_rb_used(e, 0x0C48u) == 0 &&
            ctk_emu_rb_used(e, 0x00B0u) == 0 &&
            ctk_emu_rb_used(e, 0x00B4u) == 0 &&
            ctk_sram_u32(e, 0x9Cu) == ctk_sram_u32(e, 0xA0u) &&
            ctk_sram_u32(e, 0x60u) == ctk_sram_u32(e, 0x98u)) {
            break;
        }
    }
}

void ctk_emu_step_tick(CtkEmu *e) {
    ctk_emu_trigger_irq(e, 21);
    ctk_emu_drain_main(e);
    e->acc22 += 220.0;
    if (e->acc22 >= 250.0) {
        e->acc22 -= 250.0;
        ctk_emu_trigger_irq(e, 22);
    }
    e->acc23 += e->irq23_hz;
    while (e->acc23 >= 250.0) {
        e->acc23 -= 250.0;
        ctk_emu_trigger_irq(e, 23);
        ctk_emu_drain_main(e);
    }
    e->cur_t++;
}

void ctk_emu_boot(CtkEmu *e, int settle_ticks) {
    /* Stop right before the [0x60] > 4 boot spin loop */
    CHECK_UC(uc_emu_start(e->uc, 0u, 0x18000418u, 0, 0));
    uint32_t five = 5u;
    CHECK_UC(uc_mem_write(e->uc, 0x60u, &five, 4));
    e->fast_delay = true;

    uc_hook h_boot_hit = 0;
    CHECK_UC(uc_hook_add(e->uc, &h_boot_hit, UC_HOOK_CODE, on_boot_midi_hit, e, 0x18002E58u, 0x18002E58u));
    e->count_mode = true;

    for (int i = 0; i < 500 && !e->midi_hit; i++) {
        static const int irqs[3] = { 21, 22, 23 };
        static const uint32_t budgets[3] = { 50000u, 5000u, 5000u };
        for (int k = 0; k < 3; k++) {
            ctk_emu_trigger_irq(e, irqs[k]);
            uint32_t pc = 0, cpsr = 0;
            uc_reg_read(e->uc, UC_ARM_REG_PC, &pc);
            uc_reg_read(e->uc, UC_ARM_REG_CPSR, &cpsr);
            uint32_t t = (cpsr & 0x20u) ? 1u : 0u;
            CHECK_UC(uc_emu_start(e->uc, pc | t, 0x1FFFFFFFu, 0, budgets[k]));
        }
    }
    uc_hook_del(e->uc, h_boot_hit);

    uint32_t pc = 0, cpsr = 0;
    uc_reg_read(e->uc, UC_ARM_REG_PC, &pc);
    uc_reg_read(e->uc, UC_ARM_REG_CPSR, &cpsr);
    if (pc != 0x18000490u) {
        uint32_t t = (cpsr & 0x20u) ? 1u : 0u;
        CHECK_UC(uc_emu_start(e->uc, pc | t, 0x18000490u, 0, 500000u));
    }
    e->count_mode = false;

    for (int i = 0; i < settle_ticks; i++) {
        ctk_emu_step_tick(e);
    }
}

uint32_t ctk_emu_call_thumb(CtkEmu *e, uint32_t addr, uint32_t r0, uint32_t r1, uint32_t r2, uint32_t r3) {
    static const int regs[8] = {
        UC_ARM_REG_R0, UC_ARM_REG_R1, UC_ARM_REG_R2, UC_ARM_REG_R3,
        UC_ARM_REG_R12, UC_ARM_REG_LR, UC_ARM_REG_PC, UC_ARM_REG_CPSR
    };
    uint32_t saved[8];
    for (int i = 0; i < 8; i++) uc_reg_read(e->uc, regs[i], &saved[i]);

    uint32_t args[4] = { r0, r1, r2, r3 };
    for (int i = 0; i < 4; i++) uc_reg_write(e->uc, regs[i], &args[i]);
    uint32_t lr = SENTINEL | 1u;
    uc_reg_write(e->uc, UC_ARM_REG_LR, &lr);

    CHECK_UC(uc_emu_start(e->uc, addr | 1u, SENTINEL, 0, 0));

    uint32_t pc_end = 0, ret = 0;
    uc_reg_read(e->uc, UC_ARM_REG_PC, &pc_end);
    uc_reg_read(e->uc, UC_ARM_REG_R0, &ret);

    for (int i = 0; i < 8; i++) uc_reg_write(e->uc, regs[i], &saved[i]);
    if (pc_end != SENTINEL) {
        fprintf(stderr, "  [WARN] call_thumb(0x%08X) ended at PC=0x%08X\n", addr, pc_end);
    }
    return ret;
}

void ctk_emu_send_usb4(CtkEmu *e, const uint8_t pkt[4]) {
    e->fast_delay = false;
    static const int regs[8] = {
        UC_ARM_REG_R0, UC_ARM_REG_R1, UC_ARM_REG_R2, UC_ARM_REG_R3,
        UC_ARM_REG_R12, UC_ARM_REG_LR, UC_ARM_REG_PC, UC_ARM_REG_CPSR
    };
    uint32_t saved[8];
    for (int i = 0; i < 8; i++) uc_reg_read(e->uc, regs[i], &saved[i]);

    const uint32_t buf = 0x1FFEFE00u;
    CHECK_UC(uc_mem_write(e->uc, buf, pkt, 4));
    uint32_t r0 = buf, r1 = 4u, lr = SENTINEL | 1u;
    uc_reg_write(e->uc, UC_ARM_REG_R0, &r0);
    uc_reg_write(e->uc, UC_ARM_REG_R1, &r1);
    uc_reg_write(e->uc, UC_ARM_REG_LR, &lr);

    CHECK_UC(uc_emu_start(e->uc, 0x180024C5u, SENTINEL, 0, 0));

    for (int i = 0; i < 8; i++) uc_reg_write(e->uc, regs[i], &saved[i]);
    e->fast_delay = true;
}

int ctk_mkdir_p(const char *path) {
    if (!path || !*path) return 0;
    char tmp[1024];
    size_t len = strlen(path);
    if (len >= sizeof(tmp)) return -1;
    memcpy(tmp, path, len + 1);
    for (size_t i = 1; i < len; i++) {
        if (tmp[i] == '/' || tmp[i] == '\\') {
            char c = tmp[i];
            if (i == 2 && tmp[1] == ':') { continue; }
            tmp[i] = '\0';
#ifdef _WIN32
            if (_mkdir(tmp) != 0 && errno != EEXIST) return -1;
#else
            if (mkdir(tmp, 0755) != 0 && errno != EEXIST) return -1;
#endif
            tmp[i] = c;
        }
    }
#ifdef _WIN32
    if (_mkdir(tmp) != 0 && errno != EEXIST) return -1;
#else
    if (mkdir(tmp, 0755) != 0 && errno != EEXIST) return -1;
#endif
    return 0;
}

double ctk_now_sec(void) {
#ifdef _WIN32
    static LARGE_INTEGER freq;
    static int init = 0;
    if (!init) {
        QueryPerformanceFrequency(&freq);
        init = 1;
    }
    LARGE_INTEGER now;
    QueryPerformanceCounter(&now);
    return (double)now.QuadPart / (double)freq.QuadPart;
#else
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + (double)ts.tv_nsec * 1e-9;
#endif
}