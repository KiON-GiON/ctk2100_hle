#include "ctk_emu.h"

#include <math.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define FS 44100
#define CTK_PI 3.14159265358979323846
#define MAX_CHUNK_SAMP ((FS / 250) + 4)

static const int STEPS[4] = { 0, 1, 2, -1 };

static inline int16_t s16(uint32_t x) {
    return (int16_t)(uint16_t)(x & 0xFFFFu);
}

static inline uint16_t rd_le16(const uint8_t *p) {
    return (uint16_t)p[0] | ((uint16_t)p[1] << 8);
}

static inline uint32_t rd_le32(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static inline void wr_le32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)(v & 0xFFu);
    p[1] = (uint8_t)((v >> 8) & 0xFFu);
    p[2] = (uint8_t)((v >> 16) & 0xFFu);
    p[3] = (uint8_t)((v >> 24) & 0xFFu);
}

static inline uint16_t rd_be16(const uint8_t *p) {
    return ((uint16_t)p[0] << 8) | (uint16_t)p[1];
}

static inline uint32_t rd_be32(const uint8_t *p) {
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | (uint32_t)p[3];
}

/* --- SMF Parser --- */

typedef struct {
    uint32_t m_tick;
    uint32_t seq;
    uint8_t kind; /* 0 = pkt, 1 = tempo */
    uint32_t tempo;
    uint8_t pkt[4];
} RawMidEv;

typedef struct {
    uint32_t t_tick;
    uint32_t seq;
    uint8_t pkt[4];
} TickPkt;

typedef struct {
    TickPkt *pkts;
    size_t count;
    uint32_t total_ticks;
    uint16_t fmt;
    uint16_t ntracks;
    uint16_t division;
} ParsedMidi;

static uint32_t read_vlq(const uint8_t *data, size_t *pos, size_t end_pos) {
    uint32_t val = 0;
    while (*pos < end_pos) {
        uint8_t b = data[(*pos)++];
        val = (val << 7) | (uint32_t)(b & 0x7Fu);
        if (!(b & 0x80u)) return val;
    }
    return val;
}

static int cmp_raw_ev(const void *pa, const void *pb) {
    const RawMidEv *a = (const RawMidEv *)pa;
    const RawMidEv *b = (const RawMidEv *)pb;
    if (a->m_tick != b->m_tick) return (a->m_tick < b->m_tick) ? -1 : 1;
    return (a->seq < b->seq) ? -1 : (a->seq > b->seq ? 1 : 0);
}

static int cmp_tick_pkt(const void *pa, const void *pb) {
    const TickPkt *a = (const TickPkt *)pa;
    const TickPkt *b = (const TickPkt *)pb;
    if (a->t_tick != b->t_tick) return (a->t_tick < b->t_tick) ? -1 : 1;
    return (a->seq < b->seq) ? -1 : (a->seq > b->seq ? 1 : 0);
}

static ParsedMidi parse_mid(const char *path) {
    FILE *f = fopen(path, "rb");
    if (!f) {
        fprintf(stderr, "Error: Cannot open MIDI file '%s'\n", path);
        exit(1);
    }
    fseek(f, 0, SEEK_END);
    long sz_l = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (sz_l < 14) {
        fclose(f);
        fprintf(stderr, "Error: Invalid MIDI file '%s'\n", path);
        exit(1);
    }
    size_t sz = (size_t)sz_l;
    uint8_t *data = (uint8_t *)malloc(sz);
    if (!data || fread(data, 1, sz, f) != sz) {
        free(data);
        fclose(f);
        fprintf(stderr, "Error reading '%s'\n", path);
        exit(1);
    }
    fclose(f);

    if (memcmp(data, "MThd", 4) != 0) {
        free(data);
        fprintf(stderr, "Error: Missing MThd header in '%s'\n", path);
        exit(1);
    }
    uint32_t hdr_len = rd_be32(data + 4);
    uint16_t fmt = rd_be16(data + 8);
    uint16_t ntracks = rd_be16(data + 10);
    uint16_t division = rd_be16(data + 12);
    size_t pos = 8u + hdr_len;

    double smpte_hz = 0.0;
    if (division & 0x8000u) {
        int fps_i = 256 - (division >> 8);
        double fps = (fps_i == 29) ? 29.97 : (double)fps_i;
        smpte_hz = fps * (double)(division & 0xFFu);
    } else if (division == 0) {
        free(data);
        fprintf(stderr, "Error: Invalid MIDI division 0\n");
        exit(1);
    }

    RawMidEv *raw = NULL;
    size_t raw_cnt = 0, raw_cap = 0;
    uint32_t seq = 0;

    uint8_t *sx = NULL;
    size_t sx_len = 0, sx_cap = 0;

    for (uint16_t ti = 0; ti < ntracks; ti++) {
        while (pos + 8u <= sz && memcmp(data + pos, "MTrk", 4) != 0) {
            uint32_t ck_len = rd_be32(data + pos + 4);
            pos += 8u + ck_len;
        }
        if (pos + 8u > sz) break;
        uint32_t trk_len = rd_be32(data + pos + 4);
        pos += 8u;
        size_t end_pos = pos + trk_len;
        if (end_pos > sz) end_pos = sz;

        uint32_t abs_tick = 0;
        uint8_t running = 0;
        uint8_t track_cable = 1;
        sx_len = 0;

        while (pos < end_pos) {
            uint32_t delta = read_vlq(data, &pos, end_pos);
            abs_tick += delta;
            if (pos >= end_pos) break;
            uint8_t b = data[pos];
            if (b == 0xFFu) {
                pos++;
                if (pos >= end_pos) break;
                uint8_t mtype = data[pos++];
                uint32_t mlen = read_vlq(data, &pos, end_pos);
                if (pos + mlen > end_pos) mlen = (uint32_t)(end_pos - pos);
                const uint8_t *mdata = data + pos;
                pos += mlen;
                running = 0;
                if (mtype == 0x51u && mlen == 3u) {
                    if (raw_cnt == raw_cap) {
                        raw_cap = raw_cap ? raw_cap * 2 : 4096;
                        raw = (RawMidEv *)realloc(raw, raw_cap * sizeof(RawMidEv));
                    }
                    RawMidEv *ev = &raw[raw_cnt++];
                    ev->m_tick = abs_tick;
                    ev->seq = seq++;
                    ev->kind = 1;
                    ev->tempo = ((uint32_t)mdata[0] << 16) | ((uint32_t)mdata[1] << 8) | (uint32_t)mdata[2];
                } else if (mtype == 0x21u && mlen >= 1u) {
                    track_cable = (mdata[0] == 0u) ? 0u : 1u;
                } else if (mtype == 0x2Fu) {
                    break;
                }
            } else if (b == 0xF0u || b == 0xF7u) {
                pos++;
                uint32_t slen = read_vlq(data, &pos, end_pos);
                if (pos + slen > end_pos) slen = (uint32_t)(end_pos - pos);
                const uint8_t *sdata = data + pos;
                pos += slen;
                running = 0;
                if (b == 0xF0u) {
                    sx_len = 0;
                    if (slen + 1u > sx_cap) {
                        sx_cap = slen + 64u;
                        sx = (uint8_t *)realloc(sx, sx_cap);
                    }
                    sx[sx_len++] = 0xF0u;
                    memcpy(sx + sx_len, sdata, slen);
                    sx_len += slen;
                } else if (sx_len > 0) {
                    if (sx_len + slen > sx_cap) {
                        sx_cap = sx_len + slen + 64u;
                        sx = (uint8_t *)realloc(sx, sx_cap);
                    }
                    memcpy(sx + sx_len, sdata, slen);
                    sx_len += slen;
                }
                if (sx_len > 0 && sx[sx_len - 1] == 0xF7u) {
                    if (sx_len >= 3 && sx_len <= 256) {
                        for (size_t j = 0; j < sx_len; j += 3) {
                            size_t rem = sx_len - j;
                            if (raw_cnt == raw_cap) {
                                raw_cap = raw_cap ? raw_cap * 2 : 4096;
                                raw = (RawMidEv *)realloc(raw, raw_cap * sizeof(RawMidEv));
                            }
                            RawMidEv *ev = &raw[raw_cnt++];
                            ev->m_tick = abs_tick;
                            ev->seq = seq++;
                            ev->kind = 0;
                            if (rem > 3) {
                                ev->pkt[0] = 0x14u;
                                ev->pkt[1] = sx[j];
                                ev->pkt[2] = sx[j + 1];
                                ev->pkt[3] = sx[j + 2];
                            } else {
                                ev->pkt[0] = (uint8_t)(0x10u | (4u + (uint8_t)rem));
                                ev->pkt[1] = sx[j];
                                ev->pkt[2] = (rem > 1) ? sx[j + 1] : 0u;
                                ev->pkt[3] = (rem > 2) ? sx[j + 2] : 0u;
                            }
                        }
                    }
                    sx_len = 0;
                }
            } else if (b >= 0xF0u) {
                pos++;
                running = 0;
                if (b == 0xF2u) pos += 2;
                else if (b == 0xF1u || b == 0xF3u) pos += 1;
            } else {
                uint8_t status;
                if (b & 0x80u) {
                    status = b;
                    pos++;
                    running = status;
                } else {
                    if (running == 0) {
                        free(sx);
                        free(raw);
                        free(data);
                        fprintf(stderr, "Error: Invalid running status at offset %zu\n", pos);
                        exit(1);
                    }
                    status = running;
                }
                uint8_t cmd = status & 0xF0u;
                uint8_t cb = (uint8_t)(track_cable << 4);
                if (raw_cnt == raw_cap) {
                    raw_cap = raw_cap ? raw_cap * 2 : 4096;
                    raw = (RawMidEv *)realloc(raw, raw_cap * sizeof(RawMidEv));
                }
                RawMidEv *ev = &raw[raw_cnt++];
                ev->m_tick = abs_tick;
                ev->seq = seq++;
                ev->kind = 0;
                if (cmd == 0xC0u || cmd == 0xD0u) {
                    uint8_t d1 = (pos < end_pos) ? data[pos++] : 0u;
                    ev->pkt[0] = (uint8_t)(cb | (cmd >> 4));
                    ev->pkt[1] = status;
                    ev->pkt[2] = d1;
                    ev->pkt[3] = 0u;
                } else {
                    uint8_t d1 = (pos < end_pos) ? data[pos++] : 0u;
                    uint8_t d2 = (pos < end_pos) ? data[pos++] : 0u;
                    if (cmd == 0x90u && d2 == 0u) {
                        ev->pkt[0] = (uint8_t)(cb | 0x08u);
                        ev->pkt[1] = (uint8_t)(0x80u | (status & 0x0Fu));
                        ev->pkt[2] = d1;
                        ev->pkt[3] = 0u;
                    } else {
                        ev->pkt[0] = (uint8_t)(cb | (cmd >> 4));
                        ev->pkt[1] = status;
                        ev->pkt[2] = d1;
                        ev->pkt[3] = d2;
                    }
                }
            }
        }
        pos = end_pos;
    }

    free(sx);
    free(data);

    if (raw_cnt > 0) qsort(raw, raw_cnt, sizeof(RawMidEv), cmp_raw_ev);

    TickPkt *pkts = (TickPkt *)malloc((raw_cnt ? raw_cnt : 1) * sizeof(TickPkt));
    size_t pkt_cnt = 0;
    uint32_t cur_m = 0, max_t = 0;
    double cur_sec = 0.0;
    uint32_t us_per_q = 500000u;

    for (size_t i = 0; i < raw_cnt; i++) {
        uint32_t dt = raw[i].m_tick - cur_m;
        if (dt > 0) {
            cur_sec += smpte_hz ? ((double)dt / smpte_hz)
                                : ((double)dt * ((double)us_per_q / (1000000.0 * (double)division)));
            cur_m = raw[i].m_tick;
        }
        if (raw[i].kind == 1) {
            us_per_q = raw[i].tempo;
        } else {
            uint32_t tt = (uint32_t)llround(cur_sec * 250.0);
            pkts[pkt_cnt].t_tick = tt;
            pkts[pkt_cnt].seq = raw[i].seq;
            memcpy(pkts[pkt_cnt].pkt, raw[i].pkt, 4);
            pkt_cnt++;
            if (tt > max_t) max_t = tt;
        }
    }
    free(raw);

    if (pkt_cnt > 0) qsort(pkts, pkt_cnt, sizeof(TickPkt), cmp_tick_pkt);

    ParsedMidi out;
    out.pkts = pkts;
    out.count = pkt_cnt;
    out.total_ticks = (pkt_cnt > 0 ? max_t : 0u) + 500u;
    out.fmt = fmt;
    out.ntracks = ntracks;
    out.division = division;
    return out;
}

/* --- Audio DSP & Wave Cache --- */

typedef struct {
    uint8_t fmt;
    uint32_t start_addr;
    uint32_t loop_addr;
    uint32_t end_addr;
    int16_t init_val;
    uint8_t init_exp;
    int16_t lv;
    uint8_t le;
} WaveKey;

typedef struct {
    WaveKey key;
    float *atk_pcm;
    int n_atk;
    float *loop_pcm;
    int n_loop;
    bool used;
} WaveEntry;

typedef struct {
    WaveEntry *entries;
    size_t cap;
    size_t count;
} WaveCache;

static uint64_t hash_wave_key(const WaveKey *k) {
    uint64_t h = 14695981039346656037ULL;
    const uint8_t *p = (const uint8_t *)k;
    for (size_t i = 0; i < sizeof(WaveKey); i++) {
        h ^= p[i];
        h *= 1099511628211ULL;
    }
    return h;
}

static bool wave_key_eq(const WaveKey *a, const WaveKey *b) {
    return memcmp(a, b, sizeof(WaveKey)) == 0;
}

static void wc_rehash(WaveCache *wc, size_t new_cap) {
    WaveEntry *ne = (WaveEntry *)calloc(new_cap, sizeof(WaveEntry));
    for (size_t i = 0; i < wc->cap; i++) {
        if (wc->entries[i].used) {
            size_t idx = (size_t)(hash_wave_key(&wc->entries[i].key) & (new_cap - 1));
            while (ne[idx].used) idx = (idx + 1) & (new_cap - 1);
            ne[idx] = wc->entries[i];
        }
    }
    free(wc->entries);
    wc->entries = ne;
    wc->cap = new_cap;
}

static const WaveEntry *wc_get(const WaveCache *wc, const WaveKey *k) {
    if (wc->cap == 0) return NULL;
    size_t idx = (size_t)(hash_wave_key(k) & (wc->cap - 1));
    while (wc->entries[idx].used) {
        if (wave_key_eq(&wc->entries[idx].key, k)) return &wc->entries[idx];
        idx = (idx + 1) & (wc->cap - 1);
    }
    return NULL;
}

static const WaveEntry *wc_put(WaveCache *wc, const WaveKey *k, float *atk, int n_atk, float *lop, int n_loop) {
    if (wc->cap == 0) wc_rehash(wc, 512);
    else if ((wc->count + 1) * 2 > wc->cap) wc_rehash(wc, wc->cap * 2);
    size_t idx = (size_t)(hash_wave_key(k) & (wc->cap - 1));
    while (wc->entries[idx].used) idx = (idx + 1) & (wc->cap - 1);
    WaveEntry *e = &wc->entries[idx];
    e->key = *k;
    e->atk_pcm = atk;
    e->n_atk = n_atk;
    e->loop_pcm = lop;
    e->n_loop = n_loop;
    e->used = true;
    wc->count++;
    return e;
}

static void wc_destroy(WaveCache *wc) {
    for (size_t i = 0; i < wc->cap; i++) {
        if (wc->entries[i].used) {
            free(wc->entries[i].atk_pcm);
            free(wc->entries[i].loop_pcm);
        }
    }
    free(wc->entries);
}

static void decode_fmt6(const uint8_t *rom, uint32_t pos_start, uint32_t pos_end,
                        int v, int e, float *out, int *out_v, int *out_e) {
    int idx = 0;
    for (uint32_t pos = pos_start; pos < pos_end; pos++) {
        if ((pos & 1u) == 0u) {
            uint8_t b1 = (pos + 1u < CTK_ROM_SIZE) ? rom[pos + 1u] : 0u;
            int c = (rom[pos] & 1) | ((b1 & 1) << 1);
            e += STEPS[c];
            if (e < 0) e = 0;
            else if (e > 7) e = 7;
        }
        int d = ((int)(int8_t)rom[pos]) >> 1;
        v = (int)(int16_t)(uint16_t)(v + (d << e));
        out[idx++] = (float)((double)v / 32768.0);
    }
    if (out_v) *out_v = v;
    if (out_e) *out_e = e;
}

typedef struct {
    int data[256];
    int head;
    int tail;
    int count;
} IntFifo;

static inline void fifo_push(IntFifo *q, int ch) {
    if (q->count >= 256) return;
    q->data[q->tail] = ch;
    q->tail = (q->tail + 1) & 255;
    q->count++;
}

static inline int fifo_pop(IntFifo *q) {
    if (q->count <= 0) return -1;
    int v = q->data[q->head];
    q->head = (q->head + 1) & 255;
    q->count--;
    return v;
}

static void fifo_remove(IntFifo *q, int ch) {
    int n = q->count;
    if (n <= 0) return;
    int tmp[256];
    int kept = 0;
    for (int i = 0; i < n; i++) {
        int v = q->data[(q->head + i) & 255];
        if (v != ch) tmp[kept++] = v;
    }
    q->head = 0;
    q->tail = kept;
    q->count = kept;
    if (kept > 0) memcpy(q->data, tmp, (size_t)kept * sizeof(int));
}

typedef struct {
    double *buf;
    int n;
    int idx;
    double lp;
} CombFilter;

typedef struct {
    double *buf;
    int n;
    int idx;
} AllpassFilter;

typedef struct {
    double fb, damp, wet;
    bool dsp_active;
    CombFilter combs[2][4];
    AllpassFilter aps[2][2];
} StereoReverb;

static void reverb_init(StereoReverb *r) {
    static const int comb_lens[4] = { 1116, 1277, 1422, 1617 };
    static const int ap_lens[2] = { 556, 441 };
    r->fb = 0.84;
    r->damp = 0.30;
    r->wet = 1.1;
    r->dsp_active = false;
    for (int ch = 0; ch < 2; ch++) {
        int off = ch ? 23 : 0;
        for (int i = 0; i < 4; i++) {
            int n = comb_lens[i] + off;
            r->combs[ch][i].n = n;
            r->combs[ch][i].idx = 0;
            r->combs[ch][i].lp = 0.0;
            r->combs[ch][i].buf = (double *)calloc((size_t)n, sizeof(double));
        }
        for (int i = 0; i < 2; i++) {
            int n = ap_lens[i] + off;
            r->aps[ch][i].n = n;
            r->aps[ch][i].idx = 0;
            r->aps[ch][i].buf = (double *)calloc((size_t)n, sizeof(double));
        }
    }
}

static void reverb_destroy(StereoReverb *r) {
    for (int ch = 0; ch < 2; ch++) {
        for (int i = 0; i < 4; i++) free(r->combs[ch][i].buf);
        for (int i = 0; i < 2; i++) free(r->aps[ch][i].buf);
    }
}

static void reverb_set_dsp(StereoReverb *r, uint32_t reg62) {
    uint32_t mode = (reg62 >> 8) & 0xFu;
    uint32_t level = reg62 & 0xFFu;
    if (level == 0u) {
        if (r->dsp_active) r->wet = 0.0;
        return;
    }
    r->dsp_active = true;
    if (mode < 8u) {
        r->fb = 0.80 + (double)mode * 0.015;
        r->damp = 0.25;
    } else {
        r->fb = 0.87 + (double)(mode - 8u) * 0.013;
        r->damp = 0.15;
    }
    r->wet = 0.3 * ((double)level / 32.0);
}

static void reverb_process(StereoReverb *r, int n_samp, const double *in_l, const double *in_r,
                           double *out_l, double *out_r) {
    const double fb = r->fb, d1 = 1.0 - r->damp, d2 = r->damp, wet = r->wet;
    for (int ch = 0; ch < 2; ch++) {
        const double *in = ch ? in_r : in_l;
        double *out = ch ? out_r : out_l;
        CombFilter *combs = r->combs[ch];
        AllpassFilter *aps = r->aps[ch];
        for (int i = 0; i < n_samp; i++) {
            double x = in[i];
            double y = 0.0;
            for (int c = 0; c < 4; c++) {
                CombFilter *cf = &combs[c];
                int idx = cf->idx;
                double v = cf->buf[idx];
                double lp = v * d1 + cf->lp * d2;
                cf->buf[idx] = x + lp * fb;
                cf->idx = (idx + 1 < cf->n) ? (idx + 1) : 0;
                cf->lp = lp;
                y += v;
            }
            y *= 0.5;
            for (int a = 0; a < 2; a++) {
                AllpassFilter *ap = &aps[a];
                int idx = ap->idx;
                double b = ap->buf[idx];
                double v = b - 0.5 * y;
                ap->buf[idx] = y + 0.5 * v;
                y = v;
                ap->idx = (idx + 1 < ap->n) ? (idx + 1) : 0;
            }
            out[i] += y * wet;
        }
    }
}

typedef struct {
    double buf_l[2048];
    double buf_r[2048];
    int widx;
    double base, depth, wet;
    double dc, ds, lfo_c, lfo_s;
} StereoChorus;

static void chorus_init(StereoChorus *c) {
    memset(c, 0, sizeof(*c));
    c->base = 12.0 * 0.001 * (double)FS;
    c->depth = 3.0 * 0.001 * (double)FS;
    c->wet = 0.0;
    double w = 2.0 * CTK_PI * 0.65 / (double)FS;
    c->dc = cos(w);
    c->ds = sin(w);
    c->lfo_c = 1.0;
    c->lfo_s = 0.0;
}

static void chorus_process(StereoChorus *ch, int n_samp, const double *in_l, const double *in_r,
                           double *out_l, double *out_r) {
    if (ch->wet == 0.0) return;
    int widx = ch->widx;
    double c = ch->lfo_c, s = ch->lfo_s;
    const double dc = ch->dc, ds = ch->ds, base = ch->base, depth = ch->depth, wet = ch->wet;
    const int mask = 2047;
    for (int i = 0; i < n_samp; i++) {
        ch->buf_l[widx] = in_l[i];
        ch->buf_r[widx] = in_r[i];
        double nc = c * dc - s * ds;
        s = s * dc + c * ds;
        c = nc;
        double dl = base + depth * s;
        double dr = base - depth * s;
        double pl = (double)widx - dl;
        int il = (int)floor(pl);
        double fl = pl - (double)il;
        int i0 = il & mask;
        double yl = ch->buf_l[i0] + (ch->buf_l[(i0 + 1) & mask] - ch->buf_l[i0]) * fl;
        double pr = (double)widx - dr;
        int ir = (int)floor(pr);
        double fr = pr - (double)ir;
        int j0 = ir & mask;
        double yr = ch->buf_r[j0] + (ch->buf_r[(j0 + 1) & mask] - ch->buf_r[j0]) * fr;
        out_l[i] += yl * wet;
        out_r[i] += yr * wet;
        widx = (widx + 1) & mask;
    }
    double inv = 1.0 / hypot(c, s);
    ch->widx = widx;
    ch->lfo_c = c * inv;
    ch->lfo_s = s * inv;
}

typedef struct {
    double s0[2][2];
    double s1[2][4];
    double s2[2][4];
    double s3[2][2];
} OutputEQ;

static void eq_process(OutputEQ *eq, int n_samp, double *buf_l, double *buf_r) {
    for (int ch = 0; ch < 2; ch++) {
        double *buf = ch ? buf_r : buf_l;
        double x0 = eq->s0[ch][0], y0 = eq->s0[ch][1];
        double x1a = eq->s1[ch][0], x1b = eq->s1[ch][1], y1a = eq->s1[ch][2], y1b = eq->s1[ch][3];
        double x2a = eq->s2[ch][0], x2b = eq->s2[ch][1], y2a = eq->s2[ch][2], y2b = eq->s2[ch][3];
        double x3 = eq->s3[ch][0], y3 = eq->s3[ch][1];
        for (int i = 0; i < n_samp; i++) {
            double x = buf[i];
            double y = 1.00159 * x - 0.97229 * x0 + 0.97391 * y0;
            x0 = x; y0 = y; x = y;
            y = 0.94476 * x - 1.44092 * x1a + 0.51862 * x1b + 1.44092 * y1a - 0.46344 * y1b;
            x1b = x1a; x1a = x; y1b = y1a; y1a = y; x = y;
            y = 0.99060 * x - 1.93365 * x2a + 0.94519 * x2b + 1.93365 * y2a - 0.93582 * y2b;
            x2b = x2a; x2a = x; y2b = y2a; y2a = y; x = y;
            y = 1.40607 * x - 0.79474 * x3 + 0.38867 * y3;
            x3 = x; y3 = y;
            buf[i] = y;
        }
        eq->s0[ch][0] = x0; eq->s0[ch][1] = y0;
        eq->s1[ch][0] = x1a; eq->s1[ch][1] = x1b; eq->s1[ch][2] = y1a; eq->s1[ch][3] = y1b;
        eq->s2[ch][0] = x2a; eq->s2[ch][1] = x2b; eq->s2[ch][2] = y2a; eq->s2[ch][3] = y2b;
        eq->s3[ch][0] = x3; eq->s3[ch][1] = y3;
    }
}

/* --- AHL 48 Voices --- */

typedef struct {
    int idx;
    bool active;
    bool armed;
    uint32_t start_addr, loop_addr, end_addr;
    double wave_gain;
    uint8_t fmt, fmt_hw;
    uint8_t init_exp, loop_exp;
    int16_t init_val, loop_val;
    uint32_t pitch_reg;
    double pan_l, pan_r, rev_send, cho_send;
    double env_cur, env_target;
    uint8_t env_rate_byte;
    bool env_moving, env_irq_en;
    double env2_cur, env2_target;
    uint8_t env2_rate;
    bool env2_moving;
    double lp_y, lp_alpha;
    bool lp_res;
    double svf_a1, svf_a2, svf_a3, svf_ic1, svf_ic2;
    const float *atk_pcm;
    int n_atk;
    const float *loop_pcm;
    int n_loop;
    double phase;
    double pitch_cur;
    uint32_t pitch_target;
    uint8_t pitch_rate;
    uint32_t pitch_flags;
    bool pitch_moving;
} AhlVoice;

typedef struct SynthState {
    CtkEmu *emu;
    const uint8_t *rom;
    WaveCache wave_cache;
    bool synth_ready;
    double master_vol_l, master_vol_r;
    StereoReverb reverb;
    StereoChorus chorus;
    OutputEQ eq;
    uint32_t v_lo, v_hi, e_lo, e_hi;
    AhlVoice voices[48];
    IntFifo env_fifo, pitch_fifo, wave_fifo;
} SynthState;

static void voice_init(AhlVoice *v, int idx) {
    memset(v, 0, sizeof(*v));
    v->idx = idx;
    v->wave_gain = 1.0;
    v->fmt = 6;
    v->pitch_reg = 0x10000u;
    v->pan_l = 0.707;
    v->pan_r = 0.707;
    v->env_rate_byte = 0xFFu;
    v->env2_cur = 1.0;
    v->env2_target = 1.0;
    v->env2_rate = 0xFFu;
    v->lp_alpha = 1.0;
    v->pitch_cur = 65536.0;
    v->pitch_target = 0x10000u;
    v->pitch_rate = 0xFFu;
}

static void clear_ch_fifos(SynthState *s, int ch_id) {
    fifo_remove(&s->env_fifo, ch_id);
    fifo_remove(&s->pitch_fifo, ch_id);
    fifo_remove(&s->wave_fifo, ch_id);
}

static void voice_key_on(AhlVoice *v, const uint8_t *rom, WaveCache *wc) {
    if (v->end_addr <= v->start_addr || v->end_addr > CTK_ROM_SIZE - 4u) {
        v->active = false;
        return;
    }
    int16_t lv = (v->fmt_hw == 1u) ? v->loop_val : 0;
    uint8_t le = (v->fmt_hw == 1u) ? v->loop_exp : 0u;
    WaveKey key;
    memset(&key, 0, sizeof(key));
    key.fmt = v->fmt;
    key.start_addr = v->start_addr;
    key.loop_addr = v->loop_addr;
    key.end_addr = v->end_addr;
    key.init_val = v->init_val;
    key.init_exp = v->init_exp;
    key.lv = lv;
    key.le = le;

    const WaveEntry *we = wc_get(wc, &key);
    if (!we) {
        float *atk = NULL, *lop = NULL;
        int n_atk = 0, n_loop = 0;
        if (v->fmt == 6u) {
            uint32_t st = v->start_addr + 2u, lp = v->loop_addr + 2u, en = v->end_addr + 2u;
            if (lp < st || lp > en) lp = en;
            n_atk = (int)(lp - st);
            if (n_atk > 0) {
                atk = (float *)malloc((size_t)n_atk * sizeof(float));
                decode_fmt6(rom, st, lp, v->init_val, v->init_exp, atk, NULL, NULL);
            }
            if (en > lp + 1u) {
                n_loop = (int)(en - lp);
                lop = (float *)malloc((size_t)n_loop * sizeof(float));
                decode_fmt6(rom, lp, en - 1u, lv, le, lop, NULL, NULL);
                lop[n_loop - 1] = (float)((double)lv / 32768.0);
            }
        } else {
            uint32_t st = v->start_addr, lp = v->loop_addr, en = v->end_addr;
            if (lp < st || lp > en) lp = en;
            n_atk = (lp > st + 1u) ? (int)((lp - st) / 2u) : 0;
            if (n_atk > 0) {
                atk = (float *)malloc((size_t)n_atk * sizeof(float));
                int k = 0;
                for (uint32_t p = st; p + 1u < lp; p += 2u) {
                    atk[k++] = (float)((double)s16(rd_le16(rom + p)) / 32768.0);
                }
                n_atk = k;
            }
            n_loop = (en > lp + 1u) ? (int)((en - lp) / 2u) : 0;
            if (n_loop > 0) {
                lop = (float *)malloc((size_t)n_loop * sizeof(float));
                int k = 0;
                for (uint32_t p = lp; p + 1u < en; p += 2u) {
                    lop[k++] = (float)((double)s16(rd_le16(rom + p)) / 32768.0);
                }
                n_loop = k;
            }
        }
        if (lop && n_loop <= 128 &&
            ((v->loop_val == 0 && v->loop_exp == 0) || v->fmt == 2u || (lv == 0 && le == 0))) {
            double max_a = 0.0;
            for (int i = 0; i < n_loop; i++) {
                double a = fabs((double)lop[i]);
                if (a > max_a) max_a = a;
            }
            if (max_a < 0.005) {
                free(lop);
                lop = NULL;
                n_loop = 0;
            }
        }
        we = wc_put(wc, &key, atk, n_atk, lop, n_loop);
    }
    v->atk_pcm = we->atk_pcm;
    v->n_atk = we->n_atk;
    v->loop_pcm = we->loop_pcm;
    v->n_loop = we->n_loop;
    v->lp_y = 0.0;
    v->svf_ic1 = 0.0;
    v->svf_ic2 = 0.0;
    v->phase = 0.0;
    v->pitch_cur = (double)v->pitch_reg;
    v->pitch_moving = ((v->pitch_flags & 0x00800000u) != 0u && v->pitch_reg != v->pitch_target);
    v->active = true;
}

static inline double rate_step_4e4m(uint8_t rate_byte) {
    if (rate_byte == 0xFFu) return 1.0;
    int pe = rate_byte >> 4;
    int pm = rate_byte & 0xFu;
    double units = (pe > 0) ? ((double)(16 + pm) * ldexp(1.0, pe - 1)) : (double)pm;
    return ((units / 256.0) / 32767.0) * (42819.0 / (double)FS);
}

static void voice_render(SynthState *s, AhlVoice *v, int n,
                         double *out_l, double *out_r, double *rev_l, double *rev_r,
                         double *cho_l, double *cho_r) {
    if (!v->active || (v->n_atk == 0 && v->n_loop == 0)) return;

    bool pitch_moving = v->pitch_moving;
    double pitch_cur = v->pitch_cur;
    uint32_t pitch_target = v->pitch_target;
    double p_step = 0.0, step = 0.0;
    if (pitch_moving) {
        if (v->pitch_rate == 0xFFu) {
            p_step = 1e30;
        } else {
            int pe = v->pitch_rate >> 4;
            int pm = v->pitch_rate & 0xFu;
            double units = (pe > 0) ? ((double)(16 + pm) * ldexp(1.0, pe - 1)) : (double)pm;
            p_step = (units / 1024.0) * (42819.0 / (double)FS);
        }
    } else {
        step = (42819.0 / (double)FS) * exp2(((double)v->pitch_reg - 65536.0) / 6144.0);
    }

    const int n_atk = v->n_atk, n_loop = v->n_loop;
    const float *atk_pcm = v->atk_pcm, *loop_pcm = v->loop_pcm;
    const double env_step = v->env_moving ? rate_step_4e4m(v->env_rate_byte) : 0.0;
    const double env2_step = v->env2_moving ? rate_step_4e4m(v->env2_rate) : 0.0;

    double phase = v->phase;
    double env_cur = v->env_cur, env_target = v->env_target;
    bool env_moving = v->env_moving;
    double env2_cur = v->env2_cur, env2_target = v->env2_target;
    bool env2_moving = v->env2_moving;
    double lp_y = v->lp_y;
    const double lp_alpha = v->lp_alpha;
    const bool lp_res = v->lp_res;
    const double a1 = v->svf_a1, a2 = v->svf_a2, a3 = v->svf_a3;
    double ic1 = v->svf_ic1, ic2 = v->svf_ic2;
    const double pan_l = v->pan_l * v->wave_gain;
    const double pan_r = v->pan_r * v->wave_gain;
    const double rev_send = v->rev_send;
    const double cho_send = v->cho_send;

    for (int i = 0; i < n; i++) {
        if (env_moving) {
            double diff = env_target - env_cur;
            double min_c = (env_cur > (1.0 / 2048.0)) ? env_cur : (1.0 / 2048.0);
            double e_step = (diff > 0.0 || v->env_rate_byte == 0xFFu) ? env_step : (env_step * min_c);
            if (fabs(diff) <= e_step) {
                env_cur = env_target;
                env_moving = false;
                if (v->env_irq_en) fifo_push(&s->env_fifo, v->idx);
                if (env_target == 0.0 && !v->env_irq_en) {
                    v->active = false;
                    break;
                }
            } else {
                env_cur += (diff > 0.0) ? e_step : -e_step;
            }
        }
        if (env2_moving) {
            double d2 = env2_target - env2_cur;
            if (fabs(d2) <= env2_step) {
                env2_cur = env2_target;
                env2_moving = false;
            } else {
                env2_cur += (d2 > 0.0) ? env2_step : -env2_step;
            }
        }
        if (pitch_moving) {
            double dp = (double)pitch_target - pitch_cur;
            if (fabs(dp) <= p_step) {
                pitch_cur = (double)pitch_target;
                v->pitch_reg = pitch_target;
                pitch_moving = false;
                if (v->pitch_flags & 0x00400000u) fifo_push(&s->pitch_fifo, v->idx);
            } else {
                pitch_cur += (dp > 0.0) ? p_step : -p_step;
                v->pitch_reg = (uint32_t)llround(pitch_cur);
            }
            step = (42819.0 / (double)FS) * exp2((pitch_cur - 65536.0) / 6144.0);
        }

        int idx = (int)phase;
        double frac = phase - (double)idx;
        double s0, s1;
        if (idx < n_atk) {
            s0 = (double)atk_pcm[idx];
            s1 = (idx + 1 < n_atk) ? (double)atk_pcm[idx + 1] : (n_loop ? (double)loop_pcm[0] : 0.0);
        } else if (n_loop) {
            int lidx = (idx - n_atk) % n_loop;
            s0 = (double)loop_pcm[lidx];
            s1 = (double)loop_pcm[(lidx + 1 < n_loop) ? (lidx + 1) : 0];
        } else {
            v->active = false;
            fifo_push(&s->wave_fifo, v->idx);
            break;
        }

        double samp = (s0 + (s1 - s0) * frac) * env_cur * env2_cur;
        if (lp_res) {
            double v3 = samp - ic2;
            double v1 = a1 * ic1 + a2 * v3;
            double v2 = ic2 + a2 * ic1 + a3 * v3;
            ic1 = 2.0 * v1 - ic1;
            ic2 = 2.0 * v2 - ic2;
            samp = v2;
        } else if (lp_alpha < 1.0) {
            lp_y += lp_alpha * (samp - lp_y);
            samp = lp_y;
        }

        double pl = samp * pan_l;
        double pr = samp * pan_r;
        out_l[i] += pl;
        out_r[i] += pr;
        if (rev_send > 0.0) {
            rev_l[i] += pl * rev_send;
            rev_r[i] += pr * rev_send;
        }
        if (cho_send > 0.0) {
            cho_l[i] += pl * cho_send;
            cho_r[i] += pr * cho_send;
        }
        phase += step;
        if (n_loop && phase >= (double)(n_atk + n_loop)) phase -= (double)n_loop;
    }

    v->phase = phase;
    v->env_cur = env_cur;
    v->env_moving = env_moving;
    v->env2_cur = env2_cur;
    v->env2_moving = env2_moving;
    v->lp_y = lp_y;
    if (lp_res) {
        v->svf_ic1 = ic1;
        v->svf_ic2 = ic2;
    }
    v->pitch_cur = pitch_cur;
    v->pitch_moving = pitch_moving;
}

/* --- MMIO Callbacks for 0x1FFE0000 and 0x1FFF0000 --- */

static void player_1ffe_write(void *user, uint32_t off, unsigned size, uint64_t val) {
    SynthState *s = (SynthState *)user;
    if (!s->synth_ready) return;
    if (off < 0x300u) {
        uint32_t ch = off >> 4;
        uint32_t sub = off & 0xFu;
        if (sub == 4u) s->voices[ch].loop_exp = (uint8_t)(val & 7u);
        else if (sub == 8u) s->voices[ch].loop_val = s16((uint32_t)((val >> 8) & 0xFFFFu));
    } else if (off == 0x448u && size == 4u) {
        double l = (double)s16((uint32_t)(val & 0xFFFFu)) / 32767.0;
        double r = (double)s16((uint32_t)((val >> 16) & 0xFFFFu)) / 32767.0;
        s->master_vol_l = l > 0.0 ? l : 0.0;
        s->master_vol_r = r > 0.0 ? r : 0.0;
    } else if (off == 0x448u) {
        double l = (double)s16((uint32_t)val) / 32767.0;
        s->master_vol_l = l > 0.0 ? l : 0.0;
    } else if (off == 0x44Au) {
        double r = (double)s16((uint32_t)val) / 32767.0;
        s->master_vol_r = r > 0.0 ? r : 0.0;
    }
}

static uint64_t player_1fff_read(void *user, uint32_t off, unsigned size) {
    SynthState *s = (SynthState *)user;
    if (off == 0x22u) {
        uint16_t st = 0;
        if (s->pitch_fifo.count > 0) st |= 0x0800u;
        if (s->wave_fifo.count > 0) st |= 0x0400u;
        return st;
    }
    if (off == 0x28u) {
        int ch = fifo_pop(&s->wave_fifo);
        return (ch >= 0) ? (uint64_t)(0x8000u | (uint32_t)ch) : 0ULL;
    }
    if (off == 0x2Au) {
        int ch = fifo_pop(&s->pitch_fifo);
        return (ch >= 0) ? (uint64_t)(0x8000u | (uint32_t)ch) : 0ULL;
    }
    if (off == 0x46u) {
        int ch = fifo_pop(&s->env_fifo);
        return (ch >= 0) ? (uint64_t)(0x8000u | ((uint32_t)ch << 3) | 1u) : 0ULL;
    }
    if (off + size <= sizeof(s->emu->io_1fff)) {
        uint64_t v = 0;
        for (unsigned i = 0; i < size; i++) v |= (uint64_t)s->emu->io_1fff[off + i] << (8u * i);
        return v;
    }
    return 0;
}

static void player_1fff_write(void *user, uint32_t off, unsigned size, uint64_t val64) {
    (void)size;
    SynthState *s = (SynthState *)user;
    uint32_t value = (uint32_t)val64;
    if (off == 0x62u) {
        reverb_set_dsp(&s->reverb, value);
        return;
    }
    if (!s->synth_ready) return;

    if (off == 0x00u || off == 0x08u) {
        s->v_lo = value & 0xFFFFu;
    } else if (off == 0x02u || off == 0x0Au) {
        s->v_hi = (value & 0xFFFFu) << 16;
    } else if (off == 0x06u || off == 0x0Eu) {
        uint32_t ch_off = (off == 0x06u) ? 0x04u : 0x0Cu;
        uint16_t ch = rd_le16(s->emu->io_1fff + ch_off);
        if (value & 0x4000u) {
            if (ch < 48u) {
                AhlVoice *v = &s->voices[ch];
                uint32_t val = s->v_hi | s->v_lo;
                uint32_t reg = value & 7u;
                if (reg == 0u) {
                    v->loop_addr = val >> 8;
                } else if (reg == 1u) {
                    v->end_addr = val >> 8;
                    v->wave_gain = (double)(val & 0xFFu) / 32.0;
                } else if (reg == 2u) {
                    v->start_addr = val >> 8;
                    v->armed = true;
                } else if (reg == 3u) {
                    uint32_t cmd = value & 0xCFFFu;
                    if (cmd == 0x4063u) {
                        if (val & 0x00020000u) {
                            clear_ch_fifos(s, ch);
                            voice_key_on(v, s->rom, &s->wave_cache);
                            v->armed = false;
                        } else if (val & 0x00040000u) {
                            for (int i = 0; i < 48; i++) {
                                if (s->voices[i].armed) {
                                    clear_ch_fifos(s, i);
                                    voice_key_on(&s->voices[i], s->rom, &s->wave_cache);
                                    s->voices[i].armed = false;
                                }
                            }
                        }
                    } else if (cmd == 0x4043u) {
                        v->pitch_flags = (v->pitch_flags & ~0x00C00000u) | (val & 0x00C00000u);
                        v->pitch_moving = (v->active && (v->pitch_flags & 0x00800000u) &&
                                           (uint32_t)llround(v->pitch_cur) != v->pitch_target);
                    } else if (cmd == 0x4053u || (cmd == 0x4003u && val == 0u)) {
                        clear_ch_fifos(s, ch);
                        v->active = false;
                        v->armed = false;
                        v->pitch_moving = false;
                    } else {
                        v->pitch_reg = val & 0x1FFFFu;
                        v->pitch_cur = (double)v->pitch_reg;
                        v->pitch_flags = val & 0xFFFE0000u;
                        v->pitch_moving = (v->active && (v->pitch_flags & 0x00800000u) &&
                                           v->pitch_reg != v->pitch_target);
                    }
                } else if (reg == 4u) {
                    uint8_t fmt_hw = (uint8_t)((val >> 20) & 0xFu);
                    v->fmt_hw = fmt_hw;
                    v->fmt = (fmt_hw == 0u || fmt_hw == 1u) ? 6u : 2u;
                    v->pitch_target = val & 0x1FFFFu;
                    v->pitch_rate = (uint8_t)((val >> 24) & 0xFFu);
                    v->pitch_moving = (v->active && (v->pitch_flags & 0x00800000u) &&
                                       (uint32_t)llround(v->pitch_cur) != v->pitch_target);
                } else if (reg == 5u) {
                    v->init_exp = (uint8_t)(val & 7u);
                } else if (reg == 6u) {
                    v->init_val = s16((val >> 8) & 0xFFFFu);
                }
            }
        } else {
            uint32_t out_off = (off == 0x06u) ? 0x00u : 0x08u;
            uint32_t ret = (ch < 48u && (value & 7u) == 3u)
                         ? (s->voices[ch].pitch_reg | (s->voices[ch].active ? 0x00020000u : 0u))
                         : 0u;
            wr_le32(s->emu->io_1fff + out_off, ret);
        }
    } else if (off == 0x40u) {
        s->e_lo = value & 0xFFFFu;
    } else if (off == 0x42u) {
        s->e_hi = (value & 0xFFFFu) << 16;
    } else if (off == 0x44u) {
        uint32_t ch = (value >> 3) & 0x3Fu;
        uint32_t sub = value & 7u;
        if (value & 0x4000u) {
            if (ch < 48u) {
                AhlVoice *v = &s->voices[ch];
                uint32_t val = s->e_hi | s->e_lo;
                if (sub == 0u) {
                    uint8_t c = (uint8_t)((val >> 24) & 0x7Fu);
                    if (c == 0u) {
                        v->lp_alpha = 1.0;
                        v->lp_res = false;
                    } else {
                        int cut = c & 0x78;
                        int res_nib = 7 - (c & 7);
                        double fc = 20000.0 * pow(2.0, (double)(cut - 120) / 24.0);
                        if (res_nib > 0) {
                            double fc_c = (fc < (double)FS * 0.45) ? fc : ((double)FS * 0.45);
                            double g = tan(CTK_PI * fc_c / (double)FS);
                            double k = 1.75 - (double)res_nib * 0.20;
                            v->svf_a1 = 1.0 / (1.0 + g * (g + k));
                            v->svf_a2 = g * v->svf_a1;
                            v->svf_a3 = g * v->svf_a2;
                            v->lp_res = true;
                        } else {
                            v->lp_res = false;
                            v->lp_alpha = 1.0 - exp(-2.0 * CTK_PI * fc / (double)FS);
                        }
                    }
                } else if (sub == 2u) {
                    uint32_t mask = value & 0x3C00u;
                    if (mask == 0x0000u) v->env2_cur = (double)(val & 0x7FFFu) / 32767.0;
                    if (mask == 0x0000u || mask == 0x3400u) {
                        uint32_t lvl = (val >> 24) & 0x7Fu;
                        uint32_t e = lvl >> 4, m = lvl & 0xFu;
                        uint32_t lin = (e > 0u) ? ((16u + m) << (e + 3u)) : (m << 4);
                        double tgt = (double)lin / 32767.0;
                        v->env2_target = (tgt < 1.0) ? tgt : 1.0;
                        v->env2_rate = (uint8_t)((val >> 16) & 0xFFu);
                    }
                    if (val & 0x80000000u) {
                        if (v->env2_rate == 0xFFu) {
                            v->env2_cur = v->env2_target;
                            v->env2_moving = false;
                        } else {
                            v->env2_moving = true;
                        }
                    } else {
                        v->env2_moving = false;
                    }
                } else if (sub == 3u) {
                    v->pan_l = (double)(val & 0x3FFu) / 1023.0;
                    v->cho_send = (double)((val >> 10) & 0x3Fu) / 63.0;
                    v->pan_r = (double)((val >> 16) & 0x3FFu) / 1023.0;
                    v->rev_send = (double)((val >> 26) & 0x3Fu) / 63.0;
                } else if (sub == 4u) {
                    uint32_t mask = value & 0x3C00u;
                    if (mask == 0x0000u) v->env_cur = (double)(val & 0x7FFFu) / 32767.0;
                    if (mask == 0x0000u || mask == 0x3400u) {
                        uint32_t lvl = (val >> 24) & 0x7Fu;
                        uint32_t e = lvl >> 4, m = lvl & 0xFu;
                        uint32_t lin = (e > 0u) ? ((16u + m) << (e + 3u)) : (m << 4);
                        double tgt = (double)lin / 32767.0;
                        v->env_target = (tgt < 1.0) ? tgt : 1.0;
                        v->env_rate_byte = (uint8_t)((val >> 16) & 0xFFu);
                    }
                    if (mask == 0x0000u || mask == 0x1C00u || mask == 0x3400u) {
                        v->env_irq_en = (val & 0x8000u) != 0u;
                        if (!v->env_irq_en) fifo_remove(&s->env_fifo, (int)ch);
                    }
                    if (val & 0x80000000u) {
                        if (v->env_rate_byte == 0xFFu) {
                            v->env_cur = v->env_target;
                            v->env_moving = false;
                            if (v->env_irq_en) fifo_push(&s->env_fifo, (int)ch);
                            if (v->env_target == 0.0 && !v->env_irq_en) v->active = false;
                        } else {
                            v->env_moving = true;
                        }
                    } else {
                        v->env_moving = false;
                    }
                }
            }
        } else {
            uint32_t lvl = 0;
            if (ch < 48u && sub == 4u) {
                int l = (int)llround(s->voices[ch].env_cur * 32767.0);
                if (l < 0) l = 0; else if (l > 0x7FFF) l = 0x7FFF;
                lvl = (uint32_t)l;
                if ((value & 0x3800u) == 0x3800u && s->voices[ch].active && s->voices[ch].env_moving) {
                    lvl |= 0x80000000u;
                }
            } else if (ch < 48u && sub == 2u) {
                int l = (int)llround(s->voices[ch].env2_cur * 32767.0);
                if (l < 0) l = 0; else if (l > 0x7FFF) l = 0x7FFF;
                lvl = (uint32_t)l;
                if ((value & 0x3800u) == 0x3800u && s->voices[ch].active && s->voices[ch].env2_moving) {
                    lvl |= 0x80000000u;
                }
            }
            wr_le32(s->emu->io_1fff + 0x40u, lvl);
        }
    }
}

static void player_irq_save(void *user, uint8_t *buf) {
    SynthState *s = (SynthState *)user;
    wr_le32(buf + 0, s->v_lo);
    wr_le32(buf + 4, s->v_hi);
    wr_le32(buf + 8, s->e_lo);
    wr_le32(buf + 12, s->e_hi);
    memcpy(buf + 16, s->emu->io_1fff + 0x04u, 2);
    memcpy(buf + 18, s->emu->io_1fff + 0x0Cu, 2);
}

static void player_irq_restore(void *user, const uint8_t *buf) {
    SynthState *s = (SynthState *)user;
    s->v_lo = rd_le32(buf + 0);
    s->v_hi = rd_le32(buf + 4);
    s->e_lo = rd_le32(buf + 8);
    s->e_hi = rd_le32(buf + 12);
    memcpy(s->emu->io_1fff + 0x04u, buf + 16, 2);
    memcpy(s->emu->io_1fff + 0x0Cu, buf + 18, 2);
}

static inline double limit_sample(double x) {
    if (x > 0.90) return 0.90 + 0.10 * tanh((x - 0.90) / 0.10);
    if (x < -0.90) return -0.90 - 0.10 * tanh((-x - 0.90) / 0.10);
    return x;
}

static void write_wav_header(FILE *wf, uint32_t data_bytes) {
    uint32_t riff_sz = 36u + data_bytes;
    uint32_t byte_rate = (uint32_t)FS * 4u;
    uint8_t hdr[44] = {
        'R', 'I', 'F', 'F',
        (uint8_t)(riff_sz & 0xFFu), (uint8_t)((riff_sz >> 8) & 0xFFu),
        (uint8_t)((riff_sz >> 16) & 0xFFu), (uint8_t)((riff_sz >> 24) & 0xFFu),
        'W', 'A', 'V', 'E',
        'f', 'm', 't', ' ',
        16, 0, 0, 0,
        1, 0,
        2, 0,
        (uint8_t)(FS & 0xFFu), (uint8_t)((FS >> 8) & 0xFFu),
        (uint8_t)((FS >> 16) & 0xFFu), (uint8_t)((FS >> 24) & 0xFFu),
        (uint8_t)(byte_rate & 0xFFu), (uint8_t)((byte_rate >> 8) & 0xFFu),
        (uint8_t)((byte_rate >> 16) & 0xFFu), (uint8_t)((byte_rate >> 24) & 0xFFu),
        4, 0,
        16, 0,
        'd', 'a', 't', 'a',
        (uint8_t)(data_bytes & 0xFFu), (uint8_t)((data_bytes >> 8) & 0xFFu),
        (uint8_t)((data_bytes >> 16) & 0xFFu), (uint8_t)((data_bytes >> 24) & 0xFFu)
    };
    fwrite(hdr, 1, 44, wf);
}

static void print_help(const char *prog) {
    printf("Usage: %s <mid_in> [wav_out] [--rom <path>] [--gain <val>] [--no-eq]\n", prog);
}

int main(int argc, char **argv) {
    const char *mid_path = NULL;
    const char *wav_arg = NULL;
    const char *rom_path = NULL;
    bool use_eq = true;
    double gain = 1.0;

    for (int i = 1; i < argc; i++) {
        const char *a = argv[i];
        if (strcmp(a, "-h") == 0 || strcmp(a, "--help") == 0) {
            print_help(argv[0]);
            return 0;
        } else if (strcmp(a, "--rom") == 0 && i + 1 < argc) {
            rom_path = argv[++i];
        } else if (strcmp(a, "--no-eq") == 0) {
            use_eq = false;
        } else if (strcmp(a, "--gain") == 0 && i + 1 < argc) {
            char *endp = NULL;
            gain = strtod(argv[++i], &endp);
            if (!endp || *endp != '\0' || !isfinite(gain) || gain < 0.0) {
                fprintf(stderr, "Error: Invalid --gain value '%s'\n", argv[i]);
                return 1;
            }
        } else if (!mid_path) {
            mid_path = a;
        } else if (!wav_arg) {
            wav_arg = a;
        } else {
            fprintf(stderr, "Unexpected argument: %s\n", a);
            return 1;
        }
    }
    if (!mid_path) {
        print_help(argv[0]);
        return 1;
    }

    char wav_path[1024];
    if (wav_arg) {
        snprintf(wav_path, sizeof(wav_path), "%s", wav_arg);
    } else {
        const char *dot = strrchr(mid_path, '.');
        const char *sl1 = strrchr(mid_path, '/');
        const char *sl2 = strrchr(mid_path, '\\');
        const char *sl = (sl1 > sl2) ? sl1 : sl2;
        size_t base_len = (dot && (!sl || dot > sl)) ? (size_t)(dot - mid_path) : strlen(mid_path);
        if (base_len + 5 > sizeof(wav_path)) base_len = sizeof(wav_path) - 5;
        memcpy(wav_path, mid_path, base_len);
        strcpy(wav_path + base_len, ".wav");
    }

    ParsedMidi mid = parse_mid(mid_path);
    printf("MIDI: %s (SMF fmt=%u, tracks=%u, div=%u, dur=%.2fs)\n",
           mid_path, mid.fmt, mid.ntracks, mid.division, (double)mid.total_ticks / 250.0);

    uint8_t *rom = ctk_load_rom(rom_path, argv[0]);

    SynthState synth;
    memset(&synth, 0, sizeof(synth));
    synth.rom = rom;
    synth.master_vol_l = 1.0;
    synth.master_vol_r = 1.0;
    reverb_init(&synth.reverb);
    chorus_init(&synth.chorus);
    for (int i = 0; i < 48; i++) voice_init(&synth.voices[i], i);

    CtkEmuConfig cfg = {0};
    cfg.audio_mmio = true;
    cfg.on_1ffe_write = player_1ffe_write;
    cfg.on_1fff_read = player_1fff_read;
    cfg.on_1fff_write = player_1fff_write;
    cfg.on_irq_save = player_irq_save;
    cfg.on_irq_restore = player_irq_restore;
    cfg.user = &synth;

    CtkEmu *emu = ctk_emu_create(rom, &cfg);
    synth.emu = emu;

    double t0 = ctk_now_sec();
    printf("Booting firmware...\n");
    ctk_emu_boot(emu, 300);
    synth.synth_ready = true;

    FILE *wf = fopen(wav_path, "wb");
    if (!wf) {
        fprintf(stderr, "Error: Cannot create WAV '%s'\n", wav_path);
        return 1;
    }
    setvbuf(wf, NULL, _IOFBF, 65536);
    write_wav_header(wf, 0);

    double out_l[MAX_CHUNK_SAMP], out_r[MAX_CHUNK_SAMP];
    double rev_l[MAX_CHUNK_SAMP], rev_r[MAX_CHUNK_SAMP];
    double cho_l[MAX_CHUNK_SAMP], cho_r[MAX_CHUNK_SAMP];
    uint8_t pcm_buf[MAX_CHUNK_SAMP * 4];

    int peak_val = 0;
    double t_emu = 0.0, t_mix = 0.0, t_rev = 0.0;
    uint32_t samp_cur = 0;
    uint32_t total_samples = 0;
    size_t pkt_idx = 0;

    for (uint32_t t = 0; t < mid.total_ticks; t++) {
        uint32_t samp_next = ((t + 1u) * (uint32_t)FS + 125u) / 250u;
        int n_samp = (int)(samp_next - samp_cur);
        samp_cur = samp_next;

        double te0 = ctk_now_sec();
        while (pkt_idx < mid.count && mid.pkts[pkt_idx].t_tick == t) {
            size_t end = pkt_idx + 8;
            if (end > mid.count) end = mid.count;
            while (pkt_idx < end && mid.pkts[pkt_idx].t_tick == t) {
                ctk_emu_send_usb4(emu, mid.pkts[pkt_idx].pkt);
                pkt_idx++;
            }
            ctk_emu_drain_main(emu);
        }
        ctk_emu_step_tick(emu);
        double te1 = ctk_now_sec();
        t_emu += te1 - te0;

        memset(out_l, 0, (size_t)n_samp * sizeof(double));
        memset(out_r, 0, (size_t)n_samp * sizeof(double));
        memset(rev_l, 0, (size_t)n_samp * sizeof(double));
        memset(rev_r, 0, (size_t)n_samp * sizeof(double));
        memset(cho_l, 0, (size_t)n_samp * sizeof(double));
        memset(cho_r, 0, (size_t)n_samp * sizeof(double));

        for (int i = 0; i < 48; i++) {
            if (synth.voices[i].active) {
                voice_render(&synth, &synth.voices[i], n_samp, out_l, out_r, rev_l, rev_r, cho_l, cho_r);
            }
        }
        double tm1 = ctk_now_sec();
        t_mix += tm1 - te1;
        chorus_process(&synth.chorus, n_samp, cho_l, cho_r, out_l, out_r);
        reverb_process(&synth.reverb, n_samp, rev_l, rev_r, out_l, out_r);
        if (use_eq) eq_process(&synth.eq, n_samp, out_l, out_r);

        double tr1 = ctk_now_sec();
        t_rev += tr1 - tm1;

        double gl = gain * synth.master_vol_l;
        double gr = gain * synth.master_vol_r;
        for (int i = 0; i < n_samp; i++) {
            int sl = (int)(limit_sample(out_l[i] * gl) * 32767.0);
            int sr = (int)(limit_sample(out_r[i] * gr) * 32767.0);
            int asl = sl < 0 ? -sl : sl;
            int asr = sr < 0 ? -sr : sr;
            if (asl > peak_val) peak_val = asl;
            if (asr > peak_val) peak_val = asr;
            pcm_buf[i * 4 + 0] = (uint8_t)(sl & 0xFF);
            pcm_buf[i * 4 + 1] = (uint8_t)((sl >> 8) & 0xFF);
            pcm_buf[i * 4 + 2] = (uint8_t)(sr & 0xFF);
            pcm_buf[i * 4 + 3] = (uint8_t)((sr >> 8) & 0xFF);
        }
        fwrite(pcm_buf, 4, (size_t)n_samp, wf);
        total_samples += (uint32_t)n_samp;

        if ((t + 1u) % 1250u == 0u || t + 1u == mid.total_ticks) {
            int act = 0;
            for (int i = 0; i < 48; i++) if (synth.voices[i].active) act++;
            printf("  [%5.1fs / %5.1fs] voices=%2d waves=%zu\n",
                   (double)(t + 1u) / 250.0, (double)mid.total_ticks / 250.0, act, synth.wave_cache.count);
        }
    }

    fseek(wf, 0, SEEK_SET);
    write_wav_header(wf, total_samples * 4u);
    fclose(wf);

    double dt_all = ctk_now_sec() - t0;
    double dur = (double)mid.total_ticks / 250.0;
    printf("\nSaved: %s | Peak: %d / 32767\n", wav_path, peak_val);
    printf("Total time: %.2fs (%.2fx real-time) | Emu=%.2fs Mix=%.2fs Rev=%.2fs\n",
           dt_all, dur / dt_all, t_emu, t_mix, t_rev);

    reverb_destroy(&synth.reverb);
    wc_destroy(&synth.wave_cache);
    ctk_emu_destroy(emu);
    free(mid.pkts);
    free(rom);
    return 0;
}