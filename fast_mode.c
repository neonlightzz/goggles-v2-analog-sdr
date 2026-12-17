// Fast mode (-F): follow the DMA ring on its 1 ms grid, PLL-lock to PAL lines, copy and decode only
// the wanted odd frame lines (field 1 -> even rows, field 2 -> odd rows), push the LCD in V-blanking.
#include "fast_int.h"

#define FW_N       1060       // 976-line + 96 samples of history + render tail
#define FW_PRE     96         // samples copied before the predicted line start
#define FW_IN      (FW_N + 1)
#define L_NOM_Q16  64424509LL                  // 983.04 samples/line in Q16
#define SC_INC32   1239729657u                 // PAL subcarrier phase per sample
#define SC_INC32_NTSC 1000913455u              // NTSC subcarrier phase per sample
#define BAM_135    24576
#define FRAME_LINES 625
#define DOOMED_US  110

// PAL and NTSC differ in line period, frame length, where the active window sits and
// whether there is a V-axis switch. All of it is data, so one loop serves both.
typedef struct {
    const char *name;
    int frame_lines;
    double line_samples;
    int v_a, v_b, v_span;            // frame lines carrying the two field V-syncs
    int f1_a, f1_b, f1_row0;         // field 1 active lines, row = fl - f1_row0
    int f2_a, f2_b, f2_row0;         // field 2 active lines
    int pair_a, pair_b, pair_c, pair_d;
    int img_h;                       // visible rows after bob interleave
    int ntsc;
} geo_t;

// PAL: 625 lines, 64.00 us, active 25..311 / 339..625, 288 rows, V switch per frame.
// NTSC: 525 lines at 2*fSC/455 exactly -> 63.555555 us = 976.213333 samples at
// 15.36 MSPS. (The old 976.60 value was 0.04 % fast and made the PLL walk
// ~0.39 samples every line, i.e. ~85 samples across a 220-line field.)
//
// The default NTSC window starts at line 42 because the blocking display push
// can overwrite the first active lines. -native uses the complete standard
// active window (240 lines/field -> 480 rows), which is the mode intended for
// picture quality.
static const geo_t GEO_PAL  = { "PAL",  625, 983.04, 3, 313, 310, 25, 311, 25, 339, 625, 338, 23, 337, 24, 336, 288, 0 };
static const geo_t GEO_NTSC = { "NTSC", 525, 976.213333333333, 3, 263, 260, 42, 261, 43, 304, 523, 304, 0, 0, 0, 0, 220, 1 };
static const geo_t GEO_NTSC_NATIVE = { "NTSC", 525, 976.213333333333, 3, 263, 260,
                                       22, 261, 22, 285, 524, 285, 0, 0, 0, 0, 240, 1 };

static inline int64_t now_us64(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000000 + ts.tv_nsec / 1000;
}

// ---------------------------------------------------------------------------
// DMA shadow ring (-shadow).
//
// The RF ring is uncached, so copying one line out of it costs ~57 us at
// 20 MHz / ~29 us at 10 MHz. The DW AXI DMAC (channel 2, idle) can copy a
// whole completed 60 KB / 1 ms subframe into a cacheable ION buffer in
// ~0.7-0.85 ms, in the background. The CPU then reads a line from cache in
// ~4-6 us. A four-slot shadow lets subframe N be decoded while the DMAC fills
// N+1; the ring slot stays valid for the next ~2 ms, so the copy races safely.
//
// Only enabled with -shadow, which also forces the 10 MHz scan path.
// ---------------------------------------------------------------------------
#define SH_SLOTS       4
#define SH_SPLIT       0x6000u   // 24 KB: bytes guaranteed written at the 0x6000 marker
#define SH_DMAC_BASE   0xF040C000UL
#define SH_RING_PHYS   0xFAD76780UL
#define SH_CH          2
#define SH_CB          (0x100u + SH_CH * 0x100u)
#define SH_R_CHEN      0x018
#define SH_R_CFGL      0x020
#define SH_R_CFGH      0x024
#define SH_R_LLP       0x028
#define SH_R_INTSTATUS 0x088
#define SH_R_INTCLEAR  0x098
#define SH_R_INTSIG    0x090
#define SH_R_INTENA    0x080

static struct {
    int on;
    const uint8_t *ring;         // virtual ring at 0xFAD76780
    int sub;                     // bytes per 1 ms subframe
    uint8_t *base;               // cached shadow virtual
    uint32_t base_phys;
    uint8_t *lli;
    uint32_t lli_phys;
    int memfd;
    volatile uint32_t *reg;
    int active;
    int active_r;
    int64_t a_active;
    int phase;                    // 0 idle, 1 first half in flight, 2 final in flight
    int split;                    // this slot is being filled as two halves
    int want1, want_full, pending2;
    int64_t a1, af;
    int r1, rf;
    int64_t t1, tf, t_lat;
    long lat_n, two, full;
    double lat_sum;
    int64_t ready[SH_SLOTS];     // logical subframe index held by each slot
    int64_t rmax;
    long starts, dones, errs, busy;
    long ver_ok, ver_bad, fallback, hits, direct;
} g_sh;

static inline uint32_t sh_rd(uint32_t off) { return g_sh.reg[off / 4]; }
static inline void sh_wr(uint32_t off, uint32_t v) { g_sh.reg[off / 4] = v; }
static inline void sh_put64(uint8_t *p, int off, uint32_t lo) {
    *(uint32_t *)(p + off) = lo;
    *(uint32_t *)(p + off + 4) = 0;
}

static void sh_build(uint32_t src, uint32_t dst, uint32_t bytes) {
    int n = (int)(bytes / 4096);
    uint8_t *l = g_sh.lli;
    for (int i = 0; i < n; i++) {
        uint8_t *e = l + i * 64;
        memset(e, 0, 64);
        sh_put64(e, 0x00, src + (uint32_t)i * 4096);
        sh_put64(e, 0x08, dst + (uint32_t)i * 4096);
        *(uint32_t *)(e + 0x10) = 4096 / 4 - 1;
        *(uint32_t *)(e + 0x20) = (1u << 18) | (1u << 14) | (2u << 11) | (2u << 8);
        uint32_t next = (i == n - 1) ? 0 : (g_sh.lli_phys + (uint32_t)(i + 1) * 64);
        sh_put64(e, 0x18, next);
        *(uint32_t *)(e + 0x24) = (1u << 31) | ((i == n - 1) ? (1u << 30) : 0u);
    }
    __sync_synchronize();
}

static void sh_stop(void) {
    uint32_t c = sh_rd(SH_R_CHEN);
    for (int i = 0; i < 20 && (c & (1u << SH_CH)); i++) {
        sh_wr(SH_R_CHEN, (c & ~(1u << SH_CH)) | (1u << (SH_CH + 8)));
        usleep(50);
        c = sh_rd(SH_R_CHEN);
    }
    sh_wr(SH_CB + SH_R_INTCLEAR, 0xFFFFFFFFu);
    sh_wr(SH_CB + SH_R_INTENA, 0);
    sh_wr(SH_CB + SH_R_INTSIG, 0);
}

static void sh_abort(void) {
    if (g_sh.active) { sh_stop(); g_sh.active = 0; }
    g_sh.phase = 0;
    g_sh.want1 = g_sh.want_full = g_sh.pending2 = 0;
    for (int i = 0; i < SH_SLOTS; i++) g_sh.ready[i] = -1;
    g_sh.rmax = -1;
}

static void sh_program(uint32_t src, uint32_t dst, uint32_t bytes, int64_t a, int r,
                       int phase, int first, int64_t t_lat) {
    int slot = (int)(a & (SH_SLOTS - 1));
    if (first) g_sh.ready[slot] = -1;   // never let a lagging reader see a refill
    sh_build(src, dst, bytes);
    // dir=1 both cleans and invalidates. Sync only the LLI range; on the first
    // transfer of a slot also invalidate that slot (not the whole shadow).
    uint32_t loff = g_sh.lli_phys - g_sh.base_phys;
    uint32_t lsz = (uint32_t)((bytes / 4096) * 64);
    if (g_shadow_sync_ext) {
        g_shadow_sync_ext(g_shadow_sync_mem, 1, loff, lsz);
        if (first)
            g_shadow_sync_ext(g_shadow_sync_mem, 1,
                              (uint32_t)slot * (uint32_t)g_sh.sub, (uint32_t)g_sh.sub);
    } else if (g_shadow_sync) g_shadow_sync(g_shadow_sync_mem, 1);
    else syscall(0xf0002, g_sh.lli, g_sh.lli + lsz, 0);
    sh_stop();
    sh_wr(SH_CB + SH_R_CFGL, 0x3 | (0x3 << 2));
    sh_wr(SH_CB + SH_R_CFGH, 0);
    sh_wr(SH_CB + SH_R_LLP, g_sh.lli_phys);
    sh_wr(SH_CB + SH_R_LLP + 4, 0);
    __sync_synchronize();
    uint32_t c = sh_rd(SH_R_CHEN);
    sh_wr(SH_R_CHEN, c | (1u << SH_CH) | (1u << (SH_CH + 8)));
    g_sh.active = 1;
    g_sh.active_r = r;
    g_sh.a_active = a;
    g_sh.phase = phase;
    g_sh.t_lat = t_lat;
    g_sh.split = (phase == 1) || (phase == 2 && bytes != (uint32_t)g_sh.sub);
    g_sh.starts++;
}

// Called when a slot's 0x6000 marker is seen: the first 24 KB are now written.
static void sh_request_half1(int64_t a, int r, int64_t t_lat) {
    if (!g_sh.on || !g_sh_split) return;
    g_sh.want1 = 1;
    g_sh.a1 = a;
    g_sh.r1 = r;
    g_sh.t1 = t_lat;
}

// Called when the slot is complete. If the first half is in hand, queue half 2;
// otherwise fall back to a full-slot copy (still correct, just not faster).
static void sh_complete(int64_t a, int r, int64_t t_lat) {
    if (!g_sh.on) return;
    if (g_sh.phase == 1 && g_sh.a_active == a && g_sh.active_r == r) {
        g_sh.pending2 = 1;
        return;
    }
    if (g_sh.phase == 2 && g_sh.active) { g_sh.busy++; return; }
    g_sh.want1 = 0;
    g_sh.want_full = 1;
    g_sh.af = a;
    g_sh.rf = r;
    g_sh.tf = t_lat;
}

static void sh_poll(void) {
    if (!g_sh.on) return;
    if (!g_sh.active) {
        // Older queued work first: finish the previous slot (full or half 2),
        // then start the newer slot's first half. One transfer at a time.
        if (g_sh.want_full) {
            int64_t a = g_sh.af; int r = g_sh.rf;
            g_sh.want_full = 0;
            sh_program(SH_RING_PHYS + (uint32_t)r * (uint32_t)g_sh.sub,
                       g_sh.base_phys + (uint32_t)(a & (SH_SLOTS - 1)) * (uint32_t)g_sh.sub,
                       (uint32_t)g_sh.sub, a, r, 2, 1, g_sh.tf);
        } else if (g_sh.pending2) {
            int64_t a = g_sh.a_active; int r = g_sh.active_r;
            g_sh.pending2 = 0;
            sh_program(SH_RING_PHYS + (uint32_t)r * (uint32_t)g_sh.sub + SH_SPLIT,
                       g_sh.base_phys + (uint32_t)(a & (SH_SLOTS - 1)) * (uint32_t)g_sh.sub + SH_SPLIT,
                       (uint32_t)g_sh.sub - SH_SPLIT, a, r, 2, 0, g_sh.t_lat);
        } else if (g_sh.want1) {
            int64_t a = g_sh.a1; int r = g_sh.r1;
            g_sh.want1 = 0;
            sh_program(SH_RING_PHYS + (uint32_t)r * (uint32_t)g_sh.sub,
                       g_sh.base_phys + (uint32_t)(a & (SH_SLOTS - 1)) * (uint32_t)g_sh.sub,
                       SH_SPLIT, a, r, 1, 1, g_sh.t1);
        }
        return;
    }
    uint32_t st = sh_rd(SH_CB + SH_R_INTSTATUS);
    int done = 0, err = 0;
    if (st & 2u) done = 1;
    else if (st & ~3u) err = 1;
    else if (!(sh_rd(SH_R_CHEN) & (1u << SH_CH))) done = 1;
    if (!done && !err) return;
    sh_wr(SH_CB + SH_R_INTCLEAR, 0xFFFFFFFFu);
    sh_stop();
    if (err) {
        g_sh.errs++;
        g_sh.active = 0;
        g_sh.phase = 0;
        g_sh.pending2 = 0;
        g_sh.want_full = 0;
        return;
    }
    if (g_sh.phase == 1) {
        g_sh.active = 0;   // first half done; half 2 (if complete) starts next poll
        return;
    }
    int64_t a = g_sh.a_active;
    int slot = (int)(a & (SH_SLOTS - 1));
    uint8_t *dst = g_sh.base + (size_t)slot * (size_t)g_sh.sub;
    g_sh.ready[slot] = a;
    if (a > g_sh.rmax) g_sh.rmax = a;
    g_sh.dones++;
    if (g_sh.split) g_sh.two++; else g_sh.full++;
    if (g_sh.lat_n < 1000000) {
        g_sh.lat_sum += (double)(now_us64() - g_sh.t_lat);
        g_sh.lat_n++;
    }
    // The source ring slot stays intact for ~2 ms after the copy starts.
    // Spot-check the first ~200 copies: cached shadow must equal the ring.
    if (g_sh.dones < 200 && g_sh.ring) {
        const uint8_t *rs = g_sh.ring + (size_t)g_sh.active_r * (size_t)g_sh.sub;
        int ok = 1;
        for (int k = 0; k < 512; k += 8)
            if (dst[k] != rs[k]) { ok = 0; break; }
        if (ok) g_sh.ver_ok++; else g_sh.ver_bad++;
    }
    g_sh.active = 0;
    g_sh.phase = 0;
}

static void shadow_init(const uint8_t *ring_virt, int sub, uint8_t *base,
                        uint32_t base_phys) {
    memset(&g_sh, 0, sizeof(g_sh));
    g_sh.ring = ring_virt;
    g_sh.sub = sub;
    g_sh.base = base;
    g_sh.base_phys = base_phys;
    g_sh.lli = base + (size_t)SH_SLOTS * (size_t)sub;
    g_sh.lli_phys = base_phys + (uint32_t)SH_SLOTS * (uint32_t)sub;
    for (int i = 0; i < SH_SLOTS; i++) g_sh.ready[i] = -1;
    g_sh.rmax = -1;
    g_sh.memfd = open("/dev/mem", O_RDWR | O_SYNC);
    if (g_sh.memfd < 0) { perror("shadow: /dev/mem"); return; }
    g_sh.reg = mmap(NULL, 0x1000, PROT_READ | PROT_WRITE, MAP_SHARED,
                    g_sh.memfd, SH_DMAC_BASE);
    if (g_sh.reg == MAP_FAILED) { perror("shadow: mmap dmac"); g_sh.reg = NULL; return; }
    sh_stop();
    // Mechanism self-test: DMAC a known pattern between two shadow slots.
    {
        uint8_t *s2 = base + 2 * sub, *s3 = base + 3 * sub;
        for (int i = 0; i < sub; i++) s2[i] = (uint8_t)(i * 13 + i / 7);
        memset(s3, 0, sub);
        sh_build(base_phys + 2 * (uint32_t)sub, base_phys + 3 * (uint32_t)sub, (uint32_t)sub);
        if (g_shadow_sync) g_shadow_sync(g_shadow_sync_mem, 1);
        sh_wr(SH_CB + SH_R_CFGL, 0x3 | (0x3 << 2));
        sh_wr(SH_CB + SH_R_CFGH, 0);
        sh_wr(SH_CB + SH_R_LLP, g_sh.lli_phys);
        sh_wr(SH_CB + SH_R_LLP + 4, 0);
        __sync_synchronize();
        uint32_t c = sh_rd(SH_R_CHEN);
        sh_wr(SH_R_CHEN, c | (1u << SH_CH) | (1u << (SH_CH + 8)));
        int done = 0, bad = 0;
        for (int t = 0; t < 100; t++) {
            usleep(200);
            uint32_t st = sh_rd(SH_CB + SH_R_INTSTATUS);
            if (st & 2u) { done = 1; break; }
            if (st & ~3u) { bad = 1; break; }
            if (!(sh_rd(SH_R_CHEN) & (1u << SH_CH))) { done = 1; break; }
        }
        sh_wr(SH_CB + SH_R_INTCLEAR, 0xFFFFFFFFu);
        sh_stop();
        if (g_shadow_sync) g_shadow_sync(g_shadow_sync_mem, 2);
        int match = 1;
        for (int i = 0; i < sub; i++) if (s3[i] != s2[i]) { match = 0; break; }
        printf("SHADOW selftest dma=%s verify=%s\n", bad ? "ERR" : (done ? "OK" : "HANG"),
               match ? "OK" : "FAIL");
        // Prove decoding straight from the cached slot gives identical FM.
        {
            const int fn = 1040;
            static int16_t fa[1200], fb[1200];
            static uint8_t tmpb[12000];
            size_t bytes = (size_t)fn * (sub == SUB_SIZE_10 ? 4u : 8u);
            memcpy(tmpb, s3, bytes + 256);
            if (sub == SUB_SIZE_10) {
                fi_fm_1x((const int16_t *)s3, fa, fn);
                fi_fm_1x((const int16_t *)tmpb, fb, fn);
            } else {
                fi_fm_2x((const int16_t *)s3, fa, fn);
                fi_fm_2x((const int16_t *)tmpb, fb, fn);
            }
            printf("SHADOW fm direct=%s\n", memcmp(fa, fb, (size_t)fn * 2) == 0 ? "OK" : "FAIL");
        }
    }
    g_sh.on = 1;
    printf("SHADOW dma ch%d on: sub=%d lli_phys=0x%08x compver=%08x\n",
           SH_CH, sub, g_sh.lli_phys, sh_rd(0x008));
    fflush(stdout);
}

// The DMA writes 1 ms slots on a fixed grid, but pauses ~3 ms every ~20 ms and resumes at slot 0.
// Slot starts are stamped on that grid, a = round((t - t_ref) / 1 ms), so sample indices survive pauses.
// The start marker is a word 0x6000 bytes in: slot 0's first 0x5A00 bytes are also rewritten when idle.
#define TRK_MARK_OFF 0x6000u

typedef struct {
    int64_t a;
    int64_t t;
    uint32_t mark, first, last0;
    int complete;
    int inv_done;
} slot_t;

typedef struct {
    const uint8_t *ring;
    const volatile uint32_t *r32;
    int bps;
    uint32_t sub_bytes;
    int delta_us;
    size_t mark_w[3], first_w[3], last_w[3];
    slot_t sl[3];
    int64_t t_ref;
    int have_ref;
    int64_t t_last_poll, t_last_start;
    int64_t a_cmax;
    long starts, ambiguous, partial, jumps, offgrid;
    int64_t pend_ts;
} trk_t;

static void trk_reset(trk_t *t) {
    t->delta_us = (int)((uint64_t)TRK_MARK_OFF * 1000u / t->sub_bytes);
    for (int i = 0; i < 3; i++) {
        t->mark_w[i] = SUB_START_W[i] + TRK_MARK_OFF / 4;
        t->first_w[i] = SUB_START_W[i];
        t->last_w[i] = SUB_END_W[i];
        t->sl[i].a = -1;
        t->sl[i].complete = 0;
        t->sl[i].inv_done = 0;
        t->sl[i].mark = t->r32[t->mark_w[i]];
    }
    t->have_ref = 0;
    t->pend_ts = 0;
    t->a_cmax = -1;
    t->t_last_poll = now_us64();
    t->t_last_start = t->t_last_poll;
    if (g_sh.on) {
        g_sh.rmax = -1;
        for (int i = 0; i < SH_SLOTS; i++) g_sh.ready[i] = -1;
    }
}

static inline int trk_find(const trk_t *t, int64_t a) {
    for (int r = 0; r < 3; r++)
        if (t->sl[r].complete && t->sl[r].a == a) return r;
    return -1;
}

static void trk_poll(trk_t *t) {
    sh_poll();
    int64_t now = now_us64();
    int64_t lo = t->t_last_poll - t->delta_us - 160, hi = now - t->delta_us + 160;
    int64_t gap = now - t->t_last_poll;
    t->t_last_poll = now;
    for (int r = 0; r < 3; r++) {
        uint32_t v = t->r32[t->mark_w[r]];
        slot_t *s = &t->sl[r];
        if (v != s->mark) {
            s->mark = v;
            s->first = t->r32[t->first_w[r]];
            s->last0 = t->r32[t->last_w[r]];
            s->complete = 0;
            s->inv_done = 0;
            s->a = -1;
            t->starts++;
            t->t_last_start = now;
            g_last_cycle_tick = (uint32_t)(now / 1000);
            if (!t->have_ref) {
                if (gap < 300) {
                    t->t_ref = now - t->delta_us - 1000000;
                    t->have_ref = 1;
                } else {
                    continue;
                }
            }
            int64_t a = -1;
            if (gap < 300) {
                int64_t ts = now - t->delta_us;
                int64_t kk = (ts - t->t_ref + 500) / 1000;
                int64_t err = ts - (t->t_ref + kk * 1000);
                if (err > 200 || err < -200) {
                    // A single off-grid start is a spurious write; a second one on the same new grid is a real jump.
                    int64_t dp = t->pend_ts ? (ts - t->pend_ts) % 1000 : 999;
                    if (dp < 0) dp += 1000;
                    if (t->pend_ts && ts - t->pend_ts >= 800 && ts - t->pend_ts < 20000 && (dp <= 200 || dp >= 800)) {
                        t->t_ref += err;
                        t->jumps++;
                        if (g_sh.on) sh_abort();
                        t->pend_ts = 0;
                        for (int q = 0; q < 3; q++) if (q != r) { t->sl[q].a = -1; t->sl[q].complete = 0; t->sl[q].inv_done = 0; }
                        t->a_cmax = -1;
                        kk = (ts - t->t_ref + 500) / 1000;
                    } else {
                        if (!t->pend_ts || ts - t->pend_ts >= 800) t->pend_ts = ts;
                        t->offgrid++;
                        continue;
                    }
                } else {
                    t->pend_ts = 0;
                }
                a = kk;
            } else {
                int64_t k0 = (lo - t->t_ref + 999) / 1000, k1 = (hi - t->t_ref) / 1000;
                if (k0 == k1) a = k0;
                else if (k1 > k0) {
                    int64_t prev = t->sl[(r + 2) % 3].a;
                    if (prev >= k0 - 1 && prev + 1 <= k1 && prev + 1 >= k0) a = prev + 1;
                }
            }
            if (a < 0) { t->ambiguous++; continue; }
            s->a = a;
            s->t = t->t_ref + a * 1000;
            if (gap < 300) {
                int64_t err = (now - t->delta_us) - s->t;
                t->t_ref += err / 16;
            }
            // The 0x6000 marker means the first 24 KB of this slot are written:
            // start the first half now so the shadow is ready earlier.
            if (g_sh.on) sh_request_half1(s->a, r, s->t + 400);
        } else if (!s->complete && s->a >= 0 && now >= s->t + 1030) {
            if (t->r32[t->last_w[r]] != s->last0) {
                s->complete = 1;
                if (s->a > t->a_cmax) t->a_cmax = s->a;
                if (g_sh.on) sh_complete(s->a, r, s->t + 400);
                if (g_kmod_fd >= 0) {
                    ioctl(g_kmod_fd, KMOD_IOC_INV(t->sub_bytes), g_kmod_off + (uint32_t)r * t->sub_bytes);
                    s->inv_done = 1;
                    g_kmod_inv_cnt++;
                }
            } else if (now > s->t + 1500) {
                s->a = -1;
                t->partial++;
            }
        }
    }
}

// the first word is rewritten the instant a slot restarts
static inline int trk_intact(const trk_t *t, int r) {
    if (r < 0) return 1;   // shadow copy: data is stable, no ring-overwrite race
    return t->r32[t->first_w[r]] == t->sl[r].first && t->r32[t->mark_w[r]] == t->sl[r].mark;
}

// Measured dead end, kept out of the hot path: PLD on this Device mapping is ignored
// (copy 61.5us off vs 60.2us on). Hiding the ring-read latency needs real software
// pipelining (issue the next line's vldm into registers, decode the current line, then
// store), not a prefetch hint. Left here as the documented experiment.
static inline void trk_prefetch_unused(const trk_t *t, int64_t s, int n) {
    int64_t a0 = s / DECIM_SAMPLES, a1 = (s + n - 1) / DECIM_SAMPLES;
    int q0 = trk_find(t, a0);
    if (q0 < 0) return;
    if (a1 != a0 && trk_find(t, a1) < 0) return;
    const uint8_t *p = t->ring + (uint32_t)q0 * t->sub_bytes +
                       (uint32_t)(s - a0 * DECIM_SAMPLES) * (uint32_t)t->bps;
    uint32_t bytes = (uint32_t)n * (uint32_t)t->bps;
    for (uint32_t i = 0; i < bytes; i += 64) {
        __asm__ volatile("pld [%0]" ::"r"(p + i));
    }
}

// Three 32-bit words in every 1 ms slot are slot markers, not I/Q. With the
// 10 MHz/4-byte format each is exactly one complex sample; a marker landing in
// an h-sync window adds a random phase step and makes that line fail. Replace a
// corrupted 4-byte sample with its neighbour after copying. Marker-containing
// windows are forced through this copy path instead of direct decoding.
static const int g_marker_repair = 0;
static void fix_slot_markers(uint8_t *dst, uint32_t first_byte, uint32_t bytes) {
    if (!g_marker_repair) return;
    const uint32_t off[3] = { 0u, SH_SPLIT, (uint32_t)g_sub - 4u };
    for (int i = 0; i < 3; i++) {
        uint32_t m = off[i];
        if (m < first_byte || m + 4 > first_byte + bytes) continue;
        uint32_t d = m - first_byte;
        if (d >= 4) memcpy(dst + d, dst + d - 4, 4);
        else if (bytes >= 8) memcpy(dst + d, dst + d + 4, 4);
    }
}

static inline int window_has_marker(uint32_t off, uint32_t bytes) {
    if (!g_marker_repair) return 0;
    const uint32_t m[3] = { 0u, SH_SPLIT, (uint32_t)g_sub - 4u };
    for (int i = 0; i < 3; i++)
        if (m[i] + 4 > off && m[i] < off + bytes) return 1;
    return 0;
}

static const int16_t *trk_copy(const trk_t *t, int64_t s, int n, uint8_t *dst, int *r0, int *r1) {
    int64_t a0 = s / DECIM_SAMPLES, a1 = (s + n - 1) / DECIM_SAMPLES;
    const uint8_t *base;
    int q0, q1, use_sh = 0;
    if (g_sh.on) {
        int i0 = (int)(a0 & (SH_SLOTS - 1)), i1 = (int)(a1 & (SH_SLOTS - 1));
        if (g_sh.ready[i0] == a0 && g_sh.ready[i1] == a1) {
            base = g_sh.base;
            q0 = i0;
            q1 = i1;
            *r0 = *r1 = -1;
            use_sh = 1;
            g_sh.hits++;
        } else {
            g_sh.fallback++;   // slot still filling: fall back to the live ring
        }
    }
    if (!use_sh) {
        q0 = trk_find(t, a0);
        q1 = (a1 == a0) ? q0 : trk_find(t, a1);
        *r0 = q0;
        *r1 = q1;
        if (q0 < 0 || q1 < 0) return NULL;
        if (g_kmod_ring && t->sl[q0].inv_done && t->sl[q1].inv_done) {
            base = g_kmod_ring;
            use_sh = 2;
        } else {
            base = t->ring;
        }
    }
    uint32_t off = (uint32_t)(s - a0 * DECIM_SAMPLES) * (uint32_t)t->bps;
    uint32_t b0 = (uint32_t)q0 * t->sub_bytes + off;
    uint32_t nb = (uint32_t)n * (uint32_t)t->bps;
    uint32_t al = b0 & ~63u, lead = b0 - al;
    uint32_t slot_al = al - (uint32_t)q0 * t->sub_bytes;  // marker offsets are slot-local
    if ((g_sim_ring && !use_sh) || use_sh == 2) {
        // The injected source is cached DDR just like the production shadow.
        // libc memcpy models that copy cost; the vldm loop is for uncached
        // /dev/mem and would make -sim look 6-8 us/line slower than hardware.
        if (a1 == a0) {
            uint32_t bytes = (lead + nb + 63u) & ~63u;
            memcpy(dst, base + al, bytes);
            fix_slot_markers(dst, slot_al, lead + nb);
        } else {
            uint32_t part1 = (uint32_t)(q0 + 1) * t->sub_bytes - al;
            memcpy(dst, base + al, part1);
            fix_slot_markers(dst, slot_al, part1);
            uint32_t rest = lead + nb - part1;
            memcpy(dst + part1, base + (uint32_t)q1 * t->sub_bytes, (rest + 63u) & ~63u);
            fix_slot_markers(dst + part1, 0, rest);
        }
        return (const int16_t *)(dst + lead);
    }
    if (a1 == a0) {
        vldm_copy(dst, base + al, (lead + nb + 63u) & ~63u);
        fix_slot_markers(dst, slot_al, lead + nb);
    } else {
        uint32_t part1 = (uint32_t)(q0 + 1) * t->sub_bytes - al;
        vldm_copy(dst, base + al, part1);
        fix_slot_markers(dst, slot_al, part1);
        uint32_t rest = lead + nb - part1;
        vldm_copy(dst + part1, base + (uint32_t)q1 * t->sub_bytes, (rest + 63u) & ~63u);
        fix_slot_markers(dst + part1, 0, rest);
    }
    return (const int16_t *)(dst + lead);
}

// Injected I/Q is in cacheable RAM, like the DMA shadow. Decode directly from
// it so -sim measures the production (shadow) copy budget, not the slow path.
static const int g_sim_direct_enable = 0;   // benchmark toggle; copy path is race-safe
static int g_sim_ds_slot = -1;
static uint32_t g_sim_ds_a = 0, g_sim_ds_b = 0;
static int sim_direct_ok(void) {
    if (g_sim_ds_slot < 0) return 1;
    const volatile uint32_t *r = (const volatile uint32_t *)g_sim_ring;
    int ok = r[SUB_START_W[g_sim_ds_slot]] == g_sim_ds_a &&
             r[SUB_START_W[g_sim_ds_slot] + 0x6000u / 4] == g_sim_ds_b;
    g_sim_ds_slot = -1;
    return ok;
}

// Fast path: decode straight out of the cached shadow when the whole window
// lies inside one shadow slot. The FM kernels over-read ~64 bytes, so require
// that margin; otherwise trk_copy() handles the crossing/copy case.
static const int16_t *trk_direct(const trk_t *t, int64_t s, int n, int *r0, int *r1) {
    int64_t a0 = s / DECIM_SAMPLES, a1 = (s + n - 1) / DECIM_SAMPLES;
    if (a1 != a0) return NULL;
    uint32_t off = (uint32_t)(s - a0 * DECIM_SAMPLES) * (uint32_t)t->bps;
    uint32_t need = (uint32_t)n * (uint32_t)t->bps + 128u;
    if (g_sh.on) {
        int i0 = (int)(a0 & (SH_SLOTS - 1));
        if (g_sh.ready[i0] != a0) return NULL;
        if (off + need > (uint32_t)g_sh.sub) return NULL;
        if (window_has_marker(off, need)) return NULL;
        g_sh.direct++;
        *r0 = *r1 = -1;
        return (const int16_t *)(g_sh.base + (size_t)i0 * (size_t)g_sh.sub + off);
    }
    if (g_kmod_ring) {
        int q0 = trk_find(t, a0);
        if (q0 < 0 || !t->sl[q0].inv_done) return NULL;
        if (off + need > t->sub_bytes) return NULL;
        if (window_has_marker(off, need)) return NULL;
        *r0 = q0;
        *r1 = q0;
        g_kmod_direct++;
        return (const int16_t *)(g_kmod_ring + (size_t)q0 * (size_t)t->sub_bytes + off);
    }
    if (g_sim_ring && g_sim_direct_enable) {
        int i0 = (int)(a0 % 3);
        if (off + need > (uint32_t)g_sub) return NULL;
        if (window_has_marker(off, need)) return NULL;
        const volatile uint32_t *r = (const volatile uint32_t *)g_sim_ring;
        g_sim_ds_slot = i0;
        g_sim_ds_a = r[SUB_START_W[i0]];
        g_sim_ds_b = r[SUB_START_W[i0] + 0x6000u / 4];
        *r0 = *r1 = -1;
        return (const int16_t *)(g_sim_ring + (size_t)i0 * (size_t)g_sub + off);
    }
    return NULL;
}

static int16_t g_fy0[IMG_H_MAX], g_fyn[IMG_H_MAX];

static void fast_disp_init(void) {
    memset(g_fyn, 0, sizeof(g_fyn));
    int vh = g_small_win ? 405 : VIEW_H;
    int vy0 = g_small_win ? 202 : 0;
    for (int fy = vh - 1; fy >= 0; fy--) {
        int sy = (fy * g_img_h) / vh;
        g_fy0[sy] = (int16_t)(vy0 + fy);
        g_fyn[sy]++;
    }
}

// PLDW 128 B ahead: the framebuffer is cached and every store miss waits for a DRAM read;
// prefetching for write overlaps those reads (~50 -> ~32 us per bob row).
static inline void row_store_pf(uint32_t *d, const uint32_t *s, int nw, int pf_bytes) {
    const uint8_t *pd = (const uint8_t *)d;
    int i = 0;
    for (; i + 16 <= nw; i += 16) {
        __builtin_prefetch(pd + i * 4 + pf_bytes, 1, 0);
        uint32x4_t a = vld1q_u32(s + i), b = vld1q_u32(s + i + 4), c = vld1q_u32(s + i + 8), e = vld1q_u32(s + i + 12);
        vst1q_u32(d + i, a); vst1q_u32(d + i + 4, b); vst1q_u32(d + i + 8, c); vst1q_u32(d + i + 12, e);
    }
    for (; i < nw; i++) d[i] = s[i];
}

// r1 = r0 + 1 in bob view: a field line covers its own row and the one below.
static uint8_t g_yrow[VIEW_W] __attribute__((aligned(16)));
static uint8_t g_yblend[VIEW_W] __attribute__((aligned(16)));
static uint8_t g_uvrow[VIEW_W] __attribute__((aligned(16)));
static uint8_t g_ycache[IMG_H_MAX][VIEW_W] __attribute__((aligned(16)));

// fi_render in yuv_out mode packs [Y,U,V,0] per pixel. Linearly interpolate
// horizontally (540 -> 1080) to eliminate 2x pixel-doubling blockiness.
static void build_nv12_rows(const uint32_t *src) {
    const uint8_t *s = (const uint8_t *)src;
    if (g_small_win) {
        // 1:1 native 540-wide pixels (no horizontal stretch!)
        int i = 0;
        for (; i + 8 <= IMG_W; i += 8) {
            uint8x8x4_t c = vld4_u8(s + i * 4);
            vst1_u8(g_yrow + i, c.val[0]);
        }
        for (; i < IMG_W; i++) g_yrow[i] = s[4 * i];
        // NV12 4:2:0 UV pairs: average adjacent pixels (270 pairs = 540 bytes)
        for (int p = 0; p < IMG_W; p += 2) {
            uint8_t u = (uint8_t)(((int)s[4 * p + 1] + (int)s[4 * (p + 1) + 1] + 1) >> 1);
            uint8_t v = (uint8_t)(((int)s[4 * p + 2] + (int)s[4 * (p + 1) + 2] + 1) >> 1);
            if (g_nv21) { g_uvrow[p] = v; g_uvrow[p + 1] = u; }
            else        { g_uvrow[p] = u; g_uvrow[p + 1] = v; }
        }
        return;
    }
    int i = 0;
    for (; i + 8 < IMG_W; i += 8) {
        uint8x8x4_t c = vld4_u8(s + i * 4);
        uint8x8x4_t cn = vld4_u8(s + (i + 1) * 4);
        uint8x8_t ymid = vrhadd_u8(c.val[0], cn.val[0]);
        uint8x8x2_t yy = vzip_u8(c.val[0], ymid);
        vst1q_u8(g_yrow + i * 2, vcombine_u8(yy.val[0], yy.val[1]));
        uint8x8x2_t uv;
        if (g_nv21) { uv.val[0] = c.val[2]; uv.val[1] = c.val[1]; }
        else        { uv.val[0] = c.val[1]; uv.val[1] = c.val[2]; }
        vst2_u8(g_uvrow + i * 2, uv);
    }
    for (; i < IMG_W; i++) {
        uint8_t y0 = s[4 * i];
        uint8_t y1 = (i + 1 < IMG_W) ? s[4 * (i + 1)] : y0;
        g_yrow[2 * i] = y0;
        g_yrow[2 * i + 1] = (uint8_t)(((int)y0 + (int)y1 + 1) >> 1);
        if (g_nv21) {
            g_uvrow[2 * i] = s[4 * i + 2];
            g_uvrow[2 * i + 1] = s[4 * i + 1];
        } else {
            g_uvrow[2 * i] = s[4 * i + 1];
            g_uvrow[2 * i + 1] = s[4 * i + 2];
        }
    }
}

static inline void blend_u8_row(uint8_t *dst, const uint8_t *a, const uint8_t *b, int n) {
    int i = 0;
    for (; i + 16 <= n; i += 16) {
        vst1q_u8(dst + i, vrhaddq_u8(vld1q_u8(a + i), vld1q_u8(b + i)));
    }
    for (; i < n; i++) dst[i] = (uint8_t)(((int)a[i] + (int)b[i] + 1) >> 1);
}

static void fast_blit_src_nv12(disp_ctx_t *dc, const uint32_t *src, int r0, int r1) {
    if (r1 >= g_img_h) r1 = g_img_h - 1;
    build_nv12_rows(src);
    int vx0 = g_small_win ? 450 : VIEW_X0;
    int vw  = g_small_win ? IMG_W : VIEW_W;
    if (g_prog288 && r0 >= 0 && r0 < IMG_H_MAX) {
        memcpy(g_ycache[r0], g_yrow, (size_t)vw);
    }
    int y0 = g_fy0[r0], y1 = g_fy0[r1] + g_fyn[r1];
    uint8_t *yp = dc->yuv + (size_t)y0 * FB_W + vx0;
    uint8_t *uvp = dc->yuv + (size_t)FB_W * FB_H +
                   (size_t)((y0 + 1) >> 1) * FB_W + vx0;
    int do_vblend = g_prog288 && (r0 == r1) && (y1 - y0 >= 2) && (r0 > 0) && g_row_valid[r0 - 1];
    if (do_vblend) blend_u8_row(g_yblend, g_ycache[r0 - 1], g_yrow, vw);
    for (int y = y0; y < y1; y++) {
        memcpy(yp, (do_vblend && y == y0) ? g_yblend : g_yrow, (size_t)vw);
        yp += FB_W;
        if ((y & 1) == 0) {
            memcpy(uvp, g_uvrow, (size_t)vw);
            uvp += FB_W;
        }
    }
}

static inline void expand_rgba_bilinear(uint32_t *dst, const uint32_t *src) {
    int sx = 0;
    for (; sx + 4 < IMG_W; sx += 4) {
        uint32x4_t p = vld1q_u32(src + sx);
        uint32x4_t pn = vld1q_u32(src + sx + 1);
        uint32x4_t mid = vreinterpretq_u32_u8(vrhaddq_u8(vreinterpretq_u8_u32(p), vreinterpretq_u8_u32(pn)));
        uint32x4x2_t z = vzipq_u32(p, mid);
        vst1q_u32(dst + sx * 2, z.val[0]);
        vst1q_u32(dst + sx * 2 + 4, z.val[1]);
    }
    uint32_t tail_n[4] = {
        src[IMG_W - 3], src[IMG_W - 2], src[IMG_W - 1], src[IMG_W - 1]
    };
    uint32x4_t p = vld1q_u32(src + sx);
    uint32x4_t pn = vld1q_u32(tail_n);
    uint32x4_t mid = vreinterpretq_u32_u8(vrhaddq_u8(vreinterpretq_u8_u32(p), vreinterpretq_u8_u32(pn)));
    uint32x4x2_t z = vzipq_u32(p, mid);
    vst1q_u32(dst + sx * 2, z.val[0]);
    vst1q_u32(dst + sx * 2 + 4, z.val[1]);
}

static void fast_blit_src_rgba(disp_ctx_t *dc, const uint32_t *src, int r0, int r1) {
    if (r1 >= g_img_h) r1 = g_img_h - 1;
    int y0 = g_fy0[r0], y1 = g_fy0[r1] + g_fyn[r1];
    if (g_small_win) {
        for (int y = y0; y < y1; y++)
            row_store_pf(dc->fb + y * FB_W + 450, src, IMG_W, 128);
        return;
    }
    expand_rgba_bilinear(g_rowexp, src);
    for (int y = y0; y < y1; y++)
        row_store_pf(dc->fb + y * FB_W + VIEW_X0, g_rowexp, VIEW_W, 128);
}

static void fast_blit_src(disp_ctx_t *dc, const uint32_t *src, int r0, int r1) {
    if (g_yuv_out) fast_blit_src_nv12(dc, src, r0, r1);
    else fast_blit_src_rgba(dc, src, r0, r1);
}

static int g_view_bob = 1;

static inline void fast_blit_row(disp_ctx_t *dc, int row) {
    fast_blit_src(dc, g_img[row], row, g_view_bob ? row + 1 : row);
}

// Rows of the finished field that were not decoded: average r-2/r+2 of this field, or
// (weave view) take r-1/r+1 from the previous field.
static int32_t g_row_fid[IMG_H_MAX];
static uint32_t g_fillrow[IMG_W] __attribute__((aligned(16)));
static long g_fill_avg = 0, g_fill_prev = 0, g_fill_none = 0;
// Coverage of the last pushed field: how many rows in each third were decoded
// this field. This distinguishes random misses from systematic ones (a permanently
// stale bottom third means the loop is always running out of budget).
static int g_push_fid = 0;
static int g_cov_top = 0, g_cov_mid = 0, g_cov_bot = 0, g_cov_maxage = 0;

static void avg_rows(uint32_t *d, const uint32_t *a, const uint32_t *b) {
    for (int x = 0; x < IMG_W; x += 4) {
        uint8x16_t va = vreinterpretq_u8_u32(vld1q_u32(a + x));
        uint8x16_t vb = vreinterpretq_u8_u32(vld1q_u32(b + x));
        vst1q_u32(d + x, vreinterpretq_u32_u8(vrhaddq_u8(va, vb)));
    }
}

static uint32_t g_sbuf[IMG_H][IMG_W] __attribute__((aligned(64)));
static uint32_t g_clean[IMG_H][IMG_W] __attribute__((aligned(64)));
static uint16_t g_sv_r0[VIEW_H], g_sv_r1[VIEW_H];
static uint8_t  g_sv_q[VIEW_H];
static long     g_steady_frames = 0, g_steady_glitches = 0, g_steady_snow = 0, g_steady_syncbad = 0;
static int64_t  g_steady_us_sum = 0, g_steady_us_max = 0;
static int      g_steady_hf_s = 8;

static inline int row_hf_score(const uint32_t *p) {
    int sum = 0;
    for (int x = 16; x < IMG_W - 20; x += 16) {
        int g0 = (int)((p[x] >> 8) & 255);
        int g1 = (int)((p[x + 4] >> 8) & 255);
        int d = g1 - g0;
        sum += d < 0 ? -d : d;
    }
    return sum >> 5;
}

static void flush_fb_l2(const uint32_t *fb, trk_t *tk) {
    // Evict dirty bottom-of-screen dc->fb cache lines from Cortex-A7 L1+L2 (~512 KB) to DDR
    // by streaming reads over the top 768 KB (already in DDR) before disp_push.
    volatile uint32_t sink = 0;
    const uint32_t *p = fb;
    for (int b = 0; b < 3; b++) {
        uint32_t acc = 0;
        for (int i = 0; i < 65536; i += 16) acc += p[i];
        sink ^= acc;
        p += 65536;
        if (tk) trk_poll(tk);
    }
    (void)sink;
}

static void steady_init(int img_h) {
    if (img_h > IMG_H) img_h = IMG_H;
    for (int y = 0; y < VIEW_H; y++) {
        float sy = ((float)y + 0.5f) * (float)img_h / (float)VIEW_H - 0.5f;
        if (sy < 0.0f) sy = 0.0f;
        if (sy > (float)(img_h - 1)) sy = (float)(img_h - 1);
        int r0 = (int)sy;
        int r1 = (r0 + 1 < img_h) ? (r0 + 1) : (img_h - 1);
        int q = (int)((sy - (float)r0) * 4.0f + 0.5f);
        if (q >= 4) { r0 = r1; q = 0; }
        g_sv_r0[y] = (uint16_t)r0;
        g_sv_r1[y] = (uint16_t)r1;
        g_sv_q[y] = (uint8_t)q;
    }
}

static inline void pal_1h_chroma_bgra(uint32_t *dst, const uint32_t *cur, const uint32_t *prev) {
    uint8_t *d = (uint8_t *)dst;
    const uint8_t *c = (const uint8_t *)cur;
    const uint8_t *p = (const uint8_t *)prev;
    const uint8x8_t a8 = vdup_n_u8(255);
    int i = 0;
    for (; i + 8 <= IMG_W; i += 8) {
        uint8x8x4_t vc = vld4_u8(c + i * 4);
        uint8x8x4_t vp = vld4_u8(p + i * 4);
        uint8x8_t yc = vhadd_u8(vc.val[1], vhadd_u8(vc.val[0], vc.val[2]));
        uint8x8_t yp = vhadd_u8(vp.val[1], vhadd_u8(vp.val[0], vp.val[2]));
        int16x8_t dy = vshrq_n_s16(vreinterpretq_s16_u16(vsubl_u8(yc, yp)), 1);
        uint8x8x4_t out;
        for (int ch = 0; ch < 3; ch++) {
            uint8x8_t avg = vrhadd_u8(vc.val[ch], vp.val[ch]);
            int16x8_t v = vaddq_s16(vreinterpretq_s16_u16(vmovl_u8(avg)), dy);
            out.val[ch] = vqmovun_s16(v);
        }
        out.val[3] = a8;
        vst4_u8(d + i * 4, out);
    }
    for (; i < IMG_W; i++) dst[i] = cur[i];
}

static inline void blend_rows_w256(uint32_t *dst, const uint32_t *a, const uint32_t *b, int w1) {
    uint8_t *d = (uint8_t *)dst;
    const uint8_t *pa = (const uint8_t *)a;
    const uint8_t *pb = (const uint8_t *)b;
    uint8x8_t vw0 = vdup_n_u8((uint8_t)(256 - w1));
    uint8x8_t vw1 = vdup_n_u8((uint8_t)w1);
    int n = IMG_W * 4;
    for (int i = 0; i + 8 <= n; i += 8) {
        uint16x8_t acc = vmull_u8(vld1_u8(pa + i), vw0);
        acc = vmlal_u8(acc, vld1_u8(pb + i), vw1);
        vst1_u8(d + i, vqrshrn_n_u16(acc, 8));
    }
}

static inline void blend_rows_q4(uint32_t *dst, const uint32_t *a, const uint32_t *b, int q) {
    if (q == 2) {
        avg_rows(dst, a, b);
        return;
    }
    for (int x = 0; x < IMG_W; x += 4) {
        uint8x16_t va = vreinterpretq_u8_u32(vld1q_u32(a + x));
        uint8x16_t vb = vreinterpretq_u8_u32(vld1q_u32(b + x));
        uint8x16_t mid = vrhaddq_u8(va, vb);
        uint8x16_t out = (q == 1) ? vrhaddq_u8(va, mid) : vrhaddq_u8(vb, mid);
        vst1q_u32(dst + x, vreinterpretq_u32_u8(out));
    }
}

static void steady_render_frame(disp_ctx_t *dc, trk_t *tk, int32_t fid) {
    int64_t t0 = now_us64();
    int h = g_img_h > IMG_H ? IMG_H : g_img_h;
    static uint8_t fresh[IMG_H];
    static int rm_r[IMG_H], rm_g[IMG_H], rm_b[IMG_H];
    static const uint32_t *row_ptr[IMG_H];
    for (int r = 0; r < h; r++) {
        row_ptr[r] = g_clean[r];
        fresh[r] = (g_row_fid[r] == fid) ? 1 : 0;
        const uint32_t *p = g_clean[r];
        int sr = 0, sg = 0, sb = 0;
        for (int x = 16; x < IMG_W - 16; x += 16) {
            uint32_t px = p[x];
            sb += (int)(px & 255);
            sg += (int)((px >> 8) & 255);
            sr += (int)((px >> 16) & 255);
        }
        rm_r[r] = sr >> 5;
        rm_g[r] = sg >> 5;
        rm_b[r] = sb >> 5;
    }
    // 3-channel RGB 1-row and 2-row streak killer (catches chroma bursts like B=255 and luma jumps
    // across BOTH fresh and stale hole rows without blurring real edges where neighbors differ).
    for (int r = 2; r < h - 2; r++) {
        int d1r = abs(rm_r[r] - ((rm_r[r - 1] + rm_r[r + 1]) >> 1));
        int d1g = abs(rm_g[r] - ((rm_g[r - 1] + rm_g[r + 1]) >> 1));
        int d1b = abs(rm_b[r] - ((rm_b[r - 1] + rm_b[r + 1]) >> 1));
        int d1 = d1r > d1g ? d1r : d1g; if (d1b > d1) d1 = d1b;
        int n1r = abs(rm_r[r - 1] - rm_r[r + 1]);
        int n1g = abs(rm_g[r - 1] - rm_g[r + 1]);
        int n1b = abs(rm_b[r - 1] - rm_b[r + 1]);
        int n1 = n1r > n1g ? n1r : n1g; if (n1b > n1) n1 = n1b;

        int d2r = abs(rm_r[r] - ((rm_r[r - 2] + rm_r[r + 2]) >> 1));
        int d2g = abs(rm_g[r] - ((rm_g[r - 2] + rm_g[r + 2]) >> 1));
        int d2b = abs(rm_b[r] - ((rm_b[r - 2] + rm_b[r + 2]) >> 1));
        int d2 = d2r > d2g ? d2r : d2g; if (d2b > d2) d2 = d2b;
        int n2r = abs(rm_r[r - 2] - rm_r[r + 2]);
        int n2g = abs(rm_g[r - 2] - rm_g[r + 2]);
        int n2b = abs(rm_b[r - 2] - rm_b[r + 2]);
        int n2 = n2r > n2g ? n2r : n2g; if (n2b > n2) n2 = n2b;

        if ((d1 > 28 && n1 < 22) || (d2 > 34 && n2 < 24)) {
            if (d1 > 28 && n1 < 22) {
                avg_rows(g_clean[r], g_clean[r - 1], g_clean[r + 1]);
            } else {
                avg_rows(g_clean[r], g_clean[r - 2], g_clean[r + 2]);
            }
            fresh[r] = 0;
            g_steady_glitches++;
        }
    }
    trk_poll(tk);

    int r = 0;
    while (r < h) {
        if (fresh[r]) { r++; continue; }
        int a = r;
        while (r < h && !fresh[r]) r++;
        int b = r - 1;
        int len = b - a + 1;
        if (a > 0 && b + 1 < h) {
            if (len <= 6) {
                for (int k = 0; k < len; k++) {
                    int w1 = ((k + 1) * 256) / (len + 1);
                    blend_rows_w256(g_sbuf[a + k], g_clean[a - 1], g_clean[b + 1], w1);
                    row_ptr[a + k] = g_sbuf[a + k];
                }
            } else {
                // Wide radio hole: keep sharp previous-field rows inside, feather 5 rows at both seams.
                static const int fw[5] = { 200, 160, 115, 72, 36 };
                for (int k = 0; k < 5 && a + k <= b; k++) {
                    blend_rows_w256(g_sbuf[a + k], g_clean[a + k], g_clean[a - 1], fw[k]);
                    row_ptr[a + k] = g_sbuf[a + k];
                    if (b - k > a + k) {
                        blend_rows_w256(g_sbuf[b - k], g_clean[b - k], g_clean[b + 1], fw[k]);
                        row_ptr[b - k] = g_sbuf[b - k];
                    }
                }
            }
        }
    }
    trk_poll(tk);
    // True quarter-pixel fractional H+V bilinear upscale 540x288 -> 1080x810 RGBA.
    uint32_t vrow[IMG_W] __attribute__((aligned(16)));
    for (int y = 0; y < VIEW_H; y++) {
        if ((y % 12) == 0) trk_poll(tk);
        int r0 = g_sv_r0[y], r1 = g_sv_r1[y], q = g_sv_q[y];
        const uint32_t *vsrc = row_ptr[r0];
        if (q != 0 && r0 != r1) {
            blend_rows_q4(vrow, row_ptr[r0], row_ptr[r1], q);
            vsrc = vrow;
        }
        expand_rgba_bilinear(g_rowexp, vsrc);
        row_store_pf(dc->fb + (size_t)y * FB_W + VIEW_X0, g_rowexp, VIEW_W, 128);
    }
    flush_fb_l2(dc->fb, tk);
    trk_poll(tk);
    int64_t dt = now_us64() - t0;
    g_steady_us_sum += dt;
    if (dt > g_steady_us_max) g_steady_us_max = dt;
    g_steady_frames++;
}

static void fast_fill_288p(disp_ctx_t *dc, int32_t fid) {
    for (int r = 0; r < g_img_h; r++) {
        if (g_row_fid[r] == fid) continue;
        // Only interpolate true 1-row gaps (both r-1 and r+1 decoded this field).
        // Never smear one row across 2..6 rows (that creates tall flat horizontal blocks);
        // wider gaps keep their sharp previous-field rows (20 ms old) instead.
        if (r > 0 && r + 1 < g_img_h &&
            g_row_fid[r - 1] == fid && g_row_fid[r + 1] == fid) {
            avg_rows(g_fillrow, g_img[r - 1], g_img[r + 1]);
            fast_blit_src(dc, g_fillrow, r, r);
            g_fill_avg++;
        } else {
            g_fill_none++;
        }
    }
}

// True PAL 1H chroma delay-line averaging for NV12 [Y,U,V,0] pixels: keeps sharp Y, averages U & V with prev row.
static inline void pal_1h_chroma_nv12(uint32_t *cur, const uint32_t *prev) {
    uint8_t *c = (uint8_t *)cur;
    const uint8_t *p = (const uint8_t *)prev;
    for (int i = 0; i + 8 <= IMG_W; i += 8) {
        uint8x8x4_t vc = vld4_u8(c + i * 4);
        uint8x8x4_t vp = vld4_u8(p + i * 4);
        vc.val[1] = vrhadd_u8(vc.val[1], vp.val[1]);
        vc.val[2] = vrhadd_u8(vc.val[2], vp.val[2]);
        vst4_u8(c + i * 4, vc);
    }
}

static void fast_fill_field(disp_ctx_t *dc, int parity, int32_t fid) {
    for (int r = parity; r < g_img_h; r += 2) {
        if (g_row_fid[r] == fid) continue;
        int up = (r >= 2 && g_row_fid[r - 2] == fid), dn = (r + 2 < g_img_h && g_row_fid[r + 2] == fid);
        if (up && dn) {
            avg_rows(g_fillrow, g_img[r - 2], g_img[r + 2]);
            fast_blit_src(dc, g_fillrow, r, g_view_bob ? r + 1 : r);
            g_fill_avg++;
            continue;
        }
        if (!g_view_bob) {
            int pu = (r >= 1 && g_row_fid[r - 1] == fid - 1), pd = (r + 1 < g_img_h && g_row_fid[r + 1] == fid - 1);
            if (pu && pd) { avg_rows(g_fillrow, g_img[r - 1], g_img[r + 1]); fast_blit_src(dc, g_fillrow, r, r); g_fill_prev++; continue; }
            if (pu || pd) { fast_blit_src(dc, g_img[pu ? r - 1 : r + 1], r, r); g_fill_prev++; continue; }
        }
        g_fill_none++;
    }
}

static int64_t g_t_hud_us = 0;
static int g_fast_pushes = 0;
static int64_t g_push_max_us = 0, g_hud_max_us = 0;
static long g_push_slow = 0;
static long g_push_skipped = 0;
static void fast_push(disp_ctx_t *dc) {
    int64_t t0 = now_us64();
    {
        int h3 = g_img_h / 3;
        int top = 0, mid = 0, bot = 0, maxage = 0;
        for (int r = 0; r < g_img_h; r++) {
            int age = g_push_fid - g_row_fid[r];
            if (age < 0 || age > 999) age = 999;
            if (age > maxage) maxage = age;
            if (age == 0) {
                if (r < h3) top++;
                else if (r < 2 * h3) mid++;
                else bot++;
            }
        }
        g_cov_top = top; g_cov_mid = mid; g_cov_bot = bot; g_cov_maxage = maxage;
    }
    if (t0 - g_t_hud_us >= 1000000) {
        g_t_hud_us = t0;
        hud_dynamic(dc->fb);
        int64_t th = now_us64() - t0;
        if (th > g_hud_max_us) g_hud_max_us = th;
    }
    if (dc->async) {
        pthread_mutex_lock(&dc->mu);
        // Never stop decoding for the display. If the push thread has not taken
        // the previous frame yet (a rare multi-ms display stall), skip this push
        // and keep filling the current back buffer; the front buffer stays valid.
        if (!dc->pending) {
            dc->p_mem = dc->mem_handle;
            memcpy(dc->p_desc_copy, dc->fb_desc, 120);
            dc->pending = 1;
            pthread_cond_signal(&dc->cv_work);
            void *tm = dc->mem_handle; dc->mem_handle = dc->mem_handle_b; dc->mem_handle_b = tm;
            uint32_t *tf = dc->fb; dc->fb = dc->fb_b; dc->fb_b = tf;
            if (g_yuv_out) {
                uint8_t *ty = dc->yuv; dc->yuv = dc->yuv_b; dc->yuv_b = ty;
            }
            uint8_t td[120];
            memcpy(td, dc->fb_desc, 120);
            memcpy(dc->fb_desc, dc->fb_desc_b, 120);
            memcpy(dc->fb_desc_b, td, 120);
            g_yplane = g_yuv_out ? dc->yuv : NULL;
        } else {
            g_push_skipped++;
        }
        pthread_mutex_unlock(&dc->mu);
    } else {
        if (!g_no_sync && dc->mem_sync) {
            dc->mem_sync(dc->mem_handle, 1);
        }
        int64_t t1 = now_us64();
        int prc = dc->disp_push(dc->disp_handle, dc->plane_id, dc->fb_desc);
        if (g_fast_dbg && g_fast_pushes == 0) {
            printf("FIRST PUSH rc=%d (yuv=%d small=%d steady=%d)\n", prc, g_yuv_out, g_small_win, g_steady);
            fflush(stdout);
        }
        int64_t t2 = now_us64();
        if (t2 - t0 > g_push_max_us) g_push_max_us = t2 - t0;
        if (t2 - t0 > 2000) g_push_slow++;
        g_sync_ms_sum += (t1 - t0) * 1e-3;
        g_push_ms_sum += (t2 - t1) * 1e-3;
    }
    g_blit_n++;
    g_fast_pushes++;
}

static void merge_luma_keep_chroma(uint32_t *dst, const uint32_t *lum) {
    for (int x = 0; x < IMG_W; x += 8) {
        uint8x8x4_t o = vld4_u8((const uint8_t *)(dst + x));
        uint8x8x4_t n = vld4_u8((const uint8_t *)(lum + x));
        // old luma ~ (29 B + 150 G + 77 R) >> 8
        uint16x8_t yo = vmull_u8(o.val[0], vdup_n_u8(29));
        yo = vmlal_u8(yo, o.val[1], vdup_n_u8(150));
        yo = vmlal_u8(yo, o.val[2], vdup_n_u8(77));
        int16x8_t d = vsubq_s16(vreinterpretq_s16_u16(vmovl_u8(n.val[1])),
                                vreinterpretq_s16_u16(vshrq_n_u16(yo, 8)));
        for (int c = 0; c < 3; c++) {
            int16x8_t v = vaddq_s16(vreinterpretq_s16_u16(vmovl_u8(o.val[c])), d);
            o.val[c] = vqmovun_s16(v);
        }
        o.val[3] = vdup_n_u8(255);
        vst4_u8((uint8_t *)(dst + x), o);
    }
}

// Same operation in the packed [Y,U,V,0] representation: take Y from the new
// luma render, keep U/V from the previous good colour line.
static void merge_luma_keep_chroma_nv12(uint32_t *dst, const uint32_t *lum) {
    for (int x = 0; x < IMG_W; x++)
        dst[x] = (lum[x] & 0xFFu) | (dst[x] & 0xFFFF00u);
}

typedef struct {
    long rendered, measured, lost_late, stale, bad, noise, clipped, mok;
    long vlocks, vchecks_ok, vchecks_bad, hacq_ok, hacq_fail, resyncs, stalls;
    long colour_lines, vpair_ok, vpair_bad, resync_acq, resync_vl, gap;
    long dg_wide, dg_snap, dg_reacq, late_reacq, doomed, period_seeded, vchk_fix;
    long fail_noedge, fail_synch, fail_edgeout;
    int edge_hist[25];
    long noise_age[4];
    long act_n[5];
    int64_t us_copy, us_fm, us_meas, us_render, us_blit;
    long prof_n;
} fstat_t;

static long g_acq_ok, g_acq_nopair, g_acq_copyfail, g_acq_intactfail, g_acq_badper;

static int64_t fast_acquire_h(const trk_t *t, int64_t a, uint8_t *cbuf, int16_t *afm, int *tip_out, int64_t *period_out,
                              int64_t lnom_q16) {
    int64_t s0 = a * DECIM_SAMPLES;
    const int n = DECIM_SAMPLES - 16;
    int r0, r1;
    const int16_t *iq = trk_copy(t, s0, n + 1, cbuf, &r0, &r1);
    if (!iq) { g_acq_copyfail++; return -1; }
    if (t->bps == 4) fi_fm_1x(iq, afm, n);
    else fi_fm_2x(iq, afm, n);
    if (!trk_intact(t, r0)) { g_acq_intactfail++; return -1; }
    // -dumpacq: write the raw demodulated slot (15360 int16) so the real line
    // period and sync layout can be measured offline instead of guessed.
    if (g_dump_acq && g_dump_acq_cnt < g_dump_acq_max) {
        int fd = open(g_dump_acq, O_WRONLY | O_CREAT | O_APPEND, 0644);
        if (fd >= 0) {
            ssize_t w = write(fd, afm, (size_t)n * sizeof(int16_t));
            (void)w;
            close(fd);
            g_dump_acq_cnt++;
        }
    }
    const int nb = n / 16;
    static int32_t bm[DECIM_SAMPLES / 16];
    int hist[64];
    memset(hist, 0, sizeof(hist));
    int j = 0;
    for (; j + 1 < nb; j += 2) {
        int32x4_t p0 = vaddq_s32(vpaddlq_s16(vld1q_s16(afm + 16 * j)),
                                 vpaddlq_s16(vld1q_s16(afm + 16 * j + 8)));
        bm[j] = fi_hadd_s32x4(p0) >> 4;
        int b0 = (bm[j] + 32768) >> 10;
        hist[b0 < 0 ? 0 : (b0 > 63 ? 63 : b0)]++;
        int32x4_t p1 = vaddq_s32(vpaddlq_s16(vld1q_s16(afm + 16 * j + 16)),
                                 vpaddlq_s16(vld1q_s16(afm + 16 * j + 24)));
        bm[j + 1] = fi_hadd_s32x4(p1) >> 4;
        int b1 = (bm[j + 1] + 32768) >> 10;
        hist[b1 < 0 ? 0 : (b1 > 63 ? 63 : b1)]++;
    }
    for (; j < nb; j++) {
        int32_t sacc = 0;
        for (int k = 0; k < 16; k++) sacc += afm[16 * j + k];
        bm[j] = sacc >> 4;
        int b = (bm[j] + 32768) >> 10;
        hist[b < 0 ? 0 : (b > 63 ? 63 : b)]++;
    }
    // Estimate the sync tip at the 2nd percentile and blanking at the 20th
    // percentile of 16-sample block means. The old code wanted the 20th but
    // tested `acc * 20 >= nb` (the 5th percentile), then added a fixed +3755
    // tuned to a strong camera. With a 1-2.5 k BAM sync height that threshold
    // sits above blanking, so every blank sample is "low" and no 3-7 block sync
    // run can exist. A midpoint threshold works across deviation/level.
    int acc = 0, bin_tip = 0, bin_bp = 0;
    int have_tip = 0, have_bp = 0;
    for (int b = 0; b < 64; b++) {
        acc += hist[b];
        if (!have_tip && acc * 100 >= nb * 2) { bin_tip = b; have_tip = 1; }
        if (!have_bp && acc * 5 >= nb) { bin_bp = b; have_bp = 1; break; }
    }
    int tip = (bin_tip << 10) - 32768 + 512;
    int bp  = (bin_bp  << 10) - 32768 + 512;
    int sync_h = bp - tip;
    if (sync_h < 400) sync_h = 400;     // noise-only slots still produce candidates
    int thr = tip + sync_h / 2 + g_acq_thr_adj;
    int starts[128], np = 0;
    int in_low = 0, j0 = 0;
    for (int j = 0; j < nb && np < 128; j++) {
        int low = bm[j] < thr;
        if (low && !in_low) { j0 = j; in_low = 1; }
        else if (!low && in_low) {
            int w = j - j0;
            if (w >= 3 && w <= 7) starts[np++] = j0;
            in_low = 0;
        }
    }
    for (int i = 0; i < np; i++) {
        int ok1 = 0, ok2 = 0;
        for (int k = i + 1; k < np; k++) {
            int d = starts[k] - starts[i];
            if (d >= 59 && d <= 64) ok1 = 1;
            if (d >= 120 && d <= 126) ok2 = 1;
        }
        if (ok1 && ok2) {
            if (g_fast_dbg) {
                // Raw sync spacing, independent of the PLL: PAL = 983.04 samples,
                // NTSC = 976.213 at 15.36 MSPS. Anything else means the capture rate
                // or the standard assumption is wrong.
                int shown = 0;
                for (int k = i + 1; k < np && shown < 6; k++) {
                    int d = starts[k] - starts[i];
                    if (d >= 50 && d <= 75 && (k == i + 1 || shown == 0 || 1)) {
                        printf("ACQ gap bin=%d samples=%d (%.3f us @15.36MSPS)\n",
                               d, d * 16, d * 16 / 15.36);
                        shown++;
                    }
                }
                printf("ACQ starts=%d tip=%d\n", np, tip);
                fflush(stdout);
            }
            int base = 16 * starts[i];
            int e = base + 8;
            for (int k = base - 16; k < base + 16; k++) {
                if (k < 0 || k + 8 >= n) continue;
                int m0 = (afm[k] + afm[k + 1] + afm[k + 2] + afm[k + 3]) >> 2;
                int m1 = (afm[k + 4] + afm[k + 5] + afm[k + 6] + afm[k + 7]) >> 2;
                if (m0 >= thr && m1 < thr) { e = k + 4; break; }
            }
            // Measure the line period from two refined edges instead of assuming the
            // nominal one: a 0.5-sample error per line is 260 samples of phase drift per
            // field, which is what kept unlocking the frame. Pick the follow-on start
            // closest to the nominal spacing, not simply the first one in range.
            if (period_out) {
                *period_out = 0;
                int want = (int)((lnom_q16 >> 16) / 16 + 0.5);           // ~61 bins for PAL and NTSC
                // A single integer line is too coarse: 976 vs the true 976.213
                // is 0.2 samples/line, i.e. 80 samples across a field, and the
                // err>>12 trim cannot remove it. Measure over ~8 line intervals;
                // one 16-sample-bin start still gives an exact line count.
                int target = want * 8;
                int bestk = -1, bestd = 1 << 30;
                for (int k = i + 1; k < np; k++) {
                    int d = starts[k] - starts[i];
                    if (d < target - want / 2 || d > target + want / 2) continue;
                    int ad = d > target ? d - target : target - d;
                    if (ad < bestd) { bestd = ad; bestk = k; }
                }
                if (bestk < 0) {
                    for (int k = i + 1; k < np; k++) {
                        int d = starts[k] - starts[i];
                        if (d < 55 || d > 70) continue;
                        int ad = d > want ? d - want : want - d;
                        if (ad < bestd) { bestd = ad; bestk = k; }
                    }
                }
                if (bestk > 0) {
                    int d = starts[bestk] - starts[i];
                    int nspan = (d + want / 2) / want;
                    if (nspan < 1) nspan = 1;
                    int bx = 16 * starts[bestk], ex = -1;
                    for (int q = bx - 16; q < bx + 16; q++) {
                        if (q < 0 || q + 8 >= n) continue;
                        int m0 = (afm[q] + afm[q + 1] + afm[q + 2] + afm[q + 3]) >> 2;
                        int m1 = (afm[q + 4] + afm[q + 5] + afm[q + 6] + afm[q + 7]) >> 2;
                        if (m0 >= thr && m1 < thr) { ex = q + 4; break; }
                    }
                    // Both edges refined: sample-accurate. Otherwise fall back to the bin grid.
                    int64_t per_q16 = (ex >= 0)
                        ? ((((int64_t)(ex - e)) << 16) + nspan / 2) / nspan
                        : ((((int64_t)16 * d) << 16) + nspan / 2) / nspan;
                    int per_int = (int)((per_q16 + 0x8000) >> 16);
                    if (per_int > 900 && per_int < 1050) *period_out = per_q16;
                    else g_acq_badper++;
                }
            }
            *tip_out = tip;
            g_acq_ok++;
            return s0 + 1 + e;
        }
    }
    g_acq_nopair++;
    return -1;
}

static inline int16_t wrap16(int v) { return (int16_t)(uint16_t)(v & 0xFFFF); }

// Coarse sync locator for a misaligned line. It derives the threshold from the
// line itself (the sync tip is the deepest 16-sample bin) instead of the running
// tip/bp estimates, which can be stale exactly when recovery is needed. A
// candidate must be a 48-128 sample low run followed by blanking-level samples,
// so a dark picture area cannot masquerade as sync.
static int find_sync_off(const int16_t *lfm, int tip, int bp) {
    (void)tip; (void)bp;
    enum { NB = FW_N / 16 };
    int bm[NB];
    int mn = 32767;
    int j = 0;
    for (; j + 1 < NB; j += 2) {
        int32x4_t p0 = vaddq_s32(vpaddlq_s16(vld1q_s16(lfm + 16 * j)),
                                 vpaddlq_s16(vld1q_s16(lfm + 16 * j + 8)));
        bm[j] = (vgetq_lane_s32(p0, 0) + vgetq_lane_s32(p0, 1) +
                 vgetq_lane_s32(p0, 2) + vgetq_lane_s32(p0, 3)) >> 4;
        if (bm[j] < mn) mn = bm[j];
        int32x4_t p1 = vaddq_s32(vpaddlq_s16(vld1q_s16(lfm + 16 * j + 16)),
                                 vpaddlq_s16(vld1q_s16(lfm + 16 * j + 24)));
        bm[j + 1] = (vgetq_lane_s32(p1, 0) + vgetq_lane_s32(p1, 1) +
                     vgetq_lane_s32(p1, 2) + vgetq_lane_s32(p1, 3)) >> 4;
        if (bm[j + 1] < mn) mn = bm[j + 1];
    }
    if (j < NB) {
        int32_t s = 0;
        for (int k = 0; k < 16; k++) s += lfm[16 * j + k];
        bm[j] = (int)(s >> 4);
        if (bm[j] < mn) mn = bm[j];
    }
    // Threshold halfway between the sync tip and the line's median level. This is
    // independent of stale running estimates and works for bright and dark scenes.
    int tmp[NB];
    memcpy(tmp, bm, sizeof(tmp));
    for (int i = 1; i < NB; i++) {
        int v = tmp[i], j = i - 1;
        while (j >= 0 && tmp[j] > v) { tmp[j + 1] = tmp[j]; j--; }
        tmp[j + 1] = v;
    }
    int mid = (mn + tmp[NB / 2]) / 2;
    int best = 0, bestmean = 1 << 30;
    for (int j = 1; j < NB - 5; j++) {
        if (bm[j] >= mid || bm[j - 1] < mid) continue;
        int w = 1;
        while (j + w < NB && bm[j + w] < mid) w++;
        if (w < 3 || w > 8) continue;
        int jb = j + w;
        if (jb + 2 >= NB || bm[jb] < mid || bm[jb + 1] < mid) continue;
        int mean = 0;
        for (int q = 0; q < w; q++) mean += bm[j + q];
        mean /= w;
        // The sync tip is the deepest qualifying low run. Picking the one nearest
        // the prediction fails exactly when the prediction is wrong.
        if (mean < bestmean) { bestmean = mean; best = 16 * j + 8 - FW_PRE; }
    }
    return best;
}

static inline uint16_t sc_phase_bam(int64_t s) {
    uint32_t inc = g_ntsc ? SC_INC32_NTSC : SC_INC32;
    return (uint16_t)(((uint32_t)((uint64_t)s * inc)) >> 16);
}

static void run_fast(disp_ctx_t *dc, const uint8_t *ring, const volatile uint32_t *r32,
                     int max_sec, const char *dump_ppm) {
    fstat_t st;
    memset(&st, 0, sizeof(st));
    const geo_t *G = g_ntsc ? ((g_native || g_prog288 || g_steady) ? &GEO_NTSC_NATIVE : &GEO_NTSC) : &GEO_PAL;
    int img_h = g_native ? 2 * G->img_h : G->img_h;
    g_img_h = img_h;
    fi_init();
    fast_disp_init();
    steady_init(img_h);

    uint8_t *cbuf = NULL;
    int16_t *afm = NULL;
    if (posix_memalign((void **)&cbuf, 64, 2 * SUB_SIZE_20 + 256) != 0) cbuf = NULL;
    if (posix_memalign((void **)&afm, 64, sizeof(int16_t) * DECIM_SAMPLES + 64) != 0) afm = NULL;
    static int16_t lfm[FW_N + 64] __attribute__((aligned(64)));
    static uint32_t lumrow[IMG_W + 8] __attribute__((aligned(16)));
    if (!cbuf || !afm) {
        fprintf(stderr, "fast: alloc failed\n");
        return;
    }

    trk_t tk;
    memset(&tk, 0, sizeof(tk));
    tk.ring = ring;
    tk.r32 = r32;
    tk.bps = g_bw10 ? 4 : 8;
    tk.sub_bytes = (uint32_t)g_sub;
    trk_reset(&tk);
    if (g_shadow && g_shadow_virt && g_shadow_phys)
        shadow_init(ring, (int)g_sub, g_shadow_virt, g_shadow_phys);
    int64_t acq_last = -1, t_prev_it = now_us64();
    long jumps_seen = 0;
    long wd_meas = 0, wd_mok = 0;

    const int clip_sum_thr = (int)g_clip_rms;
    enum { S_RING, S_ACQ, S_RUN } state = S_RING;
    // -forceL pins the line period (samples) and disables the frequency loop, so the
    // PAL (983.04) and NTSC (976.213) hypotheses can be compared on the same signal.
    int64_t Lnom = g_force_L > 0.0 ? (int64_t)(g_force_L * 65536.0)
                                   : (int64_t)(G->line_samples * 65536.0);
    int64_t P = 0, L = Lnom, Lc = 0;
    int64_t Lc_pushed = -1;
    int vlocked = 0;
    int64_t Lc3 = 0;
    int bad_run = 0;
    int late_run = 0;
    int dg_post = 0;
    int v_a_found = 0, v_b_found = 0;
    int cand_field = 0;      // render candidates seen in the current field
    int32_t fid = 1;
    for (int r = 0; r < IMG_H_MAX; r++) g_row_fid[r] = -100;
    // -native alternates the two fields on even/odd rows, a true weave.
    g_view_bob = (g_native || g_prog288) ? 0 : g_bob;
    int tip_s = -17523, bp_s = -9500, synch_s = 8031;
    int v_odd = g_ntsc ? -1 : 0;  // NTSC has no PAL V-switch: colour axes fixed
    int have_pair = 0;
    uint16_t th_pair = 0;
    int th_s = 0, th_d = 0, th_init = 0;
    int chan_seen = g_chan_idx;
    int64_t t_start = now_us64(), t_last_push = t_start, t_stat = t_start;
    long rendered_win = 0, frames_win = 0;
    int64_t stall_us = 0, stall_us_win = 0;

    img_blank();
    for (int r = 0; r < IMG_H; r++)
        for (int x = 0; x < IMG_W; x++) g_clean[r][x] = 0xFF000000u;
    fb_blank(dc);
    g_yplane = g_yuv_out ? dc->yuv : NULL;
    hud_static(dc->fb);
    if (dc->fb_b) {
        buf_blank(dc->fb_b);
        if (g_yuv_out) g_yplane = dc->yuv_b;
        hud_static(dc->fb_b);
        if (g_yuv_out) g_yplane = dc->yuv;
    }
    g_t_hud_us = 0;
    fast_push(dc);

    while (!g_quit) {
        int64_t now = now_us64();
        if (max_sec > 0 && now - t_start >= (int64_t)max_sec * 1000000) break;
        if (now - t_stat >= 1000000) {
            g_lps_disp = (int)(rendered_win * 1000000 / (now - t_stat));
            g_fps_disp = (float)(frames_win * 1000000 / (now - t_stat));
            g_rx_pct = (int)(100 - stall_us_win * 100 / (now - t_stat));
            if (g_fast_dbg) {
                static long p_late, p_meas, p_gap;
                static int64_t p_pmax;
                printf("FSEC st=%d vl=%d rend=%ld meas=%ld late=%ld gap=%ld pushes=%ld lag_sub=%lld pushmax=%lld\n",
                       (int)state, vlocked, rendered_win, st.measured - p_meas, st.lost_late - p_late, st.gap - p_gap, frames_win,
                       (long long)(tk.a_cmax - (P >> 16) / DECIM_SAMPLES), (long long)g_push_max_us);
                (void)p_pmax;
                p_late = st.lost_late; p_meas = st.measured; p_gap = st.gap;
                fflush(stdout);
            }
            rendered_win = frames_win = 0;
            stall_us_win = 0;
            t_stat = now;
        }
        if (g_chan_idx != chan_seen) {
            chan_seen = g_chan_idx;
            img_blank();
    for (int r = 0; r < IMG_H; r++)
        for (int x = 0; x < IMG_W; x++) g_clean[r][x] = 0xFF000000u;
            fb_clear_window(dc);
            vlocked = 0;
            g_vsync_locked = 0;
            state = S_RING;
        }
        // Health watchdog. If hundreds of measured lines pass but almost none
        // decode, the line PLL is stuck (or the camera came back with a new phase).
        // A clean H/V re-acquire is better than an endless stream of bad lines.
        if (vlocked && st.measured - wd_meas >= 400) {
            if ((st.mok - wd_mok) * 10 < (st.measured - wd_meas)) {
                st.dg_reacq++;
                state = S_ACQ;
                vlocked = 0;
                g_vsync_locked = 0;
                acq_last = -1;
            }
            wd_meas = st.measured;
            wd_mok = st.mok;
        }
        if (state != S_RUN || !vlocked) {
            if (now - t_last_push >= 40000) {
                fast_push(dc);
                frames_win++;
                t_last_push = now_us64();
            }
        }

        trk_poll(&tk);
        {
            int64_t dt_it = now - t_prev_it;
            t_prev_it = now;
            if (now - tk.t_last_start > 5000) { stall_us += dt_it; stall_us_win += dt_it; }
        }
        if (tk.jumps != jumps_seen) {
            jumps_seen = tk.jumps;
            if (state == S_RUN) { st.resyncs++; if (vlocked) st.resync_vl++; }
            // A ring-grid re-base is a sample-index re-base, not a loss of line
            // or field phase. The tracker has already corrected t_ref; keeping
            // P/L/Lc/vlocked lets the decoder walk across the missing subframes
            // and re-lock h-sync with one post-gap snap. Re-acquiring H and V
            // here used to throw away a good frame lock every few fields.
            dg_post = 1;
            if (state == S_RUN && vlocked) {
                acq_last = -1;
            } else if (state != S_RING) {
                state = S_ACQ;
                vlocked = 0;
                g_vsync_locked = 0;
                acq_last = -1;
            }
        }
        if (now - tk.t_last_start > 50000) {
            st.stalls++;
            if (state != S_RING) { st.resyncs++; if (vlocked) st.resync_vl++; }
            state = S_RING;
            vlocked = 0;
            g_vsync_locked = 0;
            trk_reset(&tk);
            continue;
        }
        int64_t amax = g_sh.on ? g_sh.rmax : tk.a_cmax;
        if (state == S_RING) {
            if (amax < 0) continue;
            state = S_ACQ;
        }
        if (state == S_ACQ) {
            if (amax < 0 || amax == acq_last) continue;
            acq_last = amax;
            int tip = 0;
            int64_t period_q16 = 0;
            int64_t e = fast_acquire_h(&tk, amax, cbuf, afm, &tip, &period_q16, Lnom);
            if (e < 0) { st.hacq_fail++; continue; }
            st.hacq_ok++;
            P = e << 16;
            L = Lnom;
            // Trust the measured period when it is sane: it is what the PLL would converge
            // to anyway, only 200x faster, and it stops the per-field unlock cycle.
            if (period_q16 > 0 && g_force_L <= 0.0) {
                // Accept a measurement within 1% of nominal. (Was 0.1%, which rejected
                // this NTSC camera at +0.14% -> L stayed nominal and the phase walked
                // ~1.5 samples/line, losing sync every field.)
                int64_t lo = Lnom - Lnom / 100, hi = Lnom + Lnom / 100;
                if (period_q16 >= lo && period_q16 <= hi) {
                    L = period_q16;
                    st.period_seeded++;
                }
            }
            Lc = 0;
            tip_s = tip;
            bad_run = 0;
            wd_meas = st.measured;
            wd_mok = st.mok;
            state = S_RUN;
            continue;
        }

        for (;;) {
            int64_t sp = P >> 16;
            int64_t ws = sp - (FW_PRE + 1);
            int64_t acmax = g_sh.on ? g_sh.rmax : tk.a_cmax;
            if ((ws + FW_IN - 1) / DECIM_SAMPLES > acmax) break;

            enum { A_SKIP, A_MEAS, A_VCHK, A_PAIR, A_RENDER } act = A_SKIP;
            int fl = 0, row = -1;
            if (vlocked) {
                int64_t d = (Lc - Lc3 + 2) % G->frame_lines;
                if (d < 0) d += G->frame_lines;
                fl = (int)d + 1;
                // V-sync is a 3-line waveform, not one line. Measure the whole window
                // and let the first hit confirm the field. Requiring the exact line made
                // a 2-line anchor error fail every check, which re-locked every few fields.
                if (fl == G->v_a - 1) v_a_found = 0;
                if (fl == G->v_b - 1) v_b_found = 0;
                if (fl == G->v_a + 7 && !v_a_found) st.vchecks_bad++;
                if (fl == G->v_b + 7 && !v_b_found) st.vchecks_bad++;
                int vwin_a = fl >= G->v_a - 1 && fl <= G->v_a + 6;
                int vwin_b = fl >= G->v_b - 1 && fl <= G->v_b + 6;
                // Push one line after the V checks (313, 3) so the ~2 ms push never makes them late.
                if ((fl == G->v_b + 1 || fl == G->v_a + 1) && Lc != Lc_pushed) {
                    Lc_pushed = Lc;
                    cand_field = 0;
                    if (g_steady) {
                        int do_present = ((fid & 1) == 0);
                        if (do_present) {
                            steady_render_frame(dc, &tk, fid);
                            g_push_fid = fid;
                            fast_push(dc);
                            frames_win++;
                            t_last_push = now_us64();
                            late_run = 0;
                            // Fast-forward P/Lc past lines that aged out during the ~13 ms render
                            // without tripping late_run or losing exact V-sync frame alignment.
                            trk_poll(&tk);
                            if (tk.have_ref) {
                                int64_t min_s = ((now_us64() - tk.t_ref - 2200) / 1000) * DECIM_SAMPLES;
                                int64_t cur_s = (P >> 16);
                                if (min_s > cur_s) {
                                    int64_t skip_n = ((min_s - cur_s) << 16) / L;
                                    if (skip_n > 0 && skip_n < 280) {
                                        P += skip_n * L;
                                        Lc += skip_n;
                                        dg_post = 1;
                                    }
                                }
                            }
                        }
                        fid++;
                        trk_poll(&tk);
                        have_pair = 0;
                        th_init = 0;
                        if (fl == G->v_a + 1 && !G->ntsc) v_odd = -v_odd;
                    } else {
                        // Bob already covers every row from the decoded line below it, so a
                        // missed row simply keeps the previous field instead of a fill pass.
                        if (g_prog288 && g_small_win) {
                            fast_fill_288p(dc, fid);
                        } else if (g_native) {
                            fast_fill_field(dc, 0, fid);
                            fast_fill_field(dc, 1, fid);
                        } else if (!g_view_bob) {
                            fast_fill_field(dc, fl == G->v_b + 1 ? 0 : 1, fid);
                        }
                        fid++;
                        g_push_fid = fid - 1;
                        fast_push(dc);
                        frames_win++;
                        t_last_push = now_us64();
                        trk_poll(&tk);
                        have_pair = 0;
                        th_init = 0;
                        // 625 lines/frame: the V-switch of odd lines flips every frame. NTSC has none.
                        if (fl == G->v_a + 1 && !G->ntsc) v_odd = -v_odd;
                    }
                }
                if (g_prog288) {
                    // True 288p progressive: BOTH fields render all 288 rows (0..287).
                    if (fl >= G->f1_a && fl <= G->f1_b) {
                        act = A_RENDER; row = fl - G->f1_a;
                    } else if (fl >= G->f2_a && fl <= G->f2_b) {
                        act = A_RENDER; row = fl - G->f2_a;
                    } else if (!G->ntsc && (fl == G->pair_a || fl == G->pair_b ||
                                          fl == G->pair_c || fl == G->pair_d)) act = A_PAIR;
                    if (act == A_RENDER && (row < 0 || row >= g_img_h)) act = A_SKIP;
                } else if (g_native) {
                    // True 2x weave: field 1 onto even, field 2 onto odd rows.
                    if (fl >= G->f1_a && fl <= G->f1_b) {
                        act = A_RENDER; row = 2 * (fl - G->f1_a);
                    } else if (fl >= G->f2_a && fl <= G->f2_b) {
                        act = A_RENDER; row = 2 * (fl - G->f2_a) + 1;
                    } else if (!G->ntsc && (fl == G->pair_a || fl == G->pair_b ||
                                          fl == G->pair_c || fl == G->pair_d)) act = A_PAIR;
                    if (act == A_RENDER && (row < 0 || row >= g_img_h)) act = A_SKIP;
                } else if (fl & 1) {
                    if (fl >= G->f1_a && fl <= G->f1_b) { act = A_RENDER; row = fl - G->f1_row0; }
                    else if (fl >= G->f2_a && fl <= G->f2_b) { act = A_RENDER; row = fl - G->f2_row0; }
                    else if (!G->ntsc && (fl == G->pair_a || fl == G->pair_b)) act = A_PAIR;
                } else if (!G->ntsc && (fl == G->pair_c || fl == G->pair_d)) {
                    act = A_PAIR;
                }
                if (act == A_RENDER && (!g_native || g_budget > 0)) {
                    int nf = (g_native || g_prog288) ? (G->f1_b - G->f1_a + 1)
                                                     : (G->f1_b - G->f1_a + 1) / 2;
                    if (nf < 1) nf = 1;
                    int def_b = g_steady ? (G->ntsc ? 180 : 208) : ((g_prog288 && g_kmod_ring) ? (g_small_win ? 180 : (G->ntsc ? 120 : 144)) : (g_prog288 ? 120 : nf));
                    int budget = g_budget > 0 ? g_budget : def_b;
                    if (budget > nf) budget = nf;
                    if (g_prog288 && !g_small_win && !g_steady && g_budget == 0) {
                        // Clean even/odd alternating 288p: every row refreshes every 40 ms with zero V-blank stall.
                        if ((row & 1) != (fid & 1)) act = A_SKIP;
                    } else if (budget < nf) {
                        int phase = (int)(((uint32_t)fid * 53u) % (uint32_t)nf);
                        int sel = ((cand_field * budget + phase) % nf) < budget;
                        if (!sel) act = A_SKIP;
                    }
                    cand_field++;
                }
                if (act == A_SKIP && ((vwin_a && !v_a_found) || (vwin_b && !v_b_found)))
                    act = A_VCHK;
            } else {
                // While H-locked but before the field map is known, inspect every
                // line. Sampling only one Lc parity can miss a sparse NTSC
                // vertical-sync pulse indefinitely (1-3 broad lines per field).
                act = A_MEAS;
            }
            st.act_n[act]++;

            // Slot a is rewritten when subframe a+3 starts: skip windows that would be overwritten mid-copy.
            int doomed_us = g_kmod_ring ? 45 : DOOMED_US;
            int late_lim = g_steady ? 900 : 300;
            if ((act == A_RENDER || act == A_MEAS) && !g_sh.on && tk.have_ref &&
                now_us64() + doomed_us > tk.t_ref + (ws / DECIM_SAMPLES + 3) * 1000) {
                st.doomed++;
                act = A_SKIP;
                if (++late_run > late_lim) { late_run = 0; st.late_reacq++; state = S_ACQ; vlocked = 0; g_vsync_locked = 0; break; }
            }
            if (act != A_SKIP) {
                int prof = ((st.measured & 7) == 0);
                int64_t t0 = prof ? now_us64() : 0;
                int r0 = -1, r1 = -1;
                const int16_t *iq = trk_direct(&tk, ws, FW_IN, &r0, &r1);
                int is_direct_kmod = (iq != NULL && g_kmod_ring != NULL);
                if (!iq) iq = trk_copy(&tk, ws, FW_IN, cbuf, &r0, &r1);
                if (!iq) {
                    if (!g_sh.on && ws / DECIM_SAMPLES < tk.a_cmax - 1) {
                        st.lost_late++;
                        // 300 late lines in a row (~40 ms): stuck behind the DMA, re-acquire.
                        if (++late_run > 300) { late_run = 0; st.late_reacq++; state = S_ACQ; vlocked = 0; g_vsync_locked = 0; break; }
                    } else { st.gap++; dg_post = 1; }
                    goto next_line;
                }
                late_run = 0;
                int64_t t1 = prof ? now_us64() : 0;
                // Verify the copy before spending ~21 us on FM. A slot overwritten
                // mid-copy, or an idle/paused slot full of zeros, is much cheaper to
                // reject from the raw I/Q than after demodulation.
                trk_poll(&tk);
                if (!trk_intact(&tk, r0) || !trk_intact(&tk, r1) || !sim_direct_ok()) {
                    st.stale++;
                    goto next_line;
                }
                int32_t asum = 0;
                const int step = 64 * (tk.bps / 2);
                int na = 0;
                for (int k = 0; k < FW_IN * (tk.bps / 2); k += step, na++)
                    asum += abs(iq[k]) + abs(iq[k + 1]);
                int is_clipped = (int64_t)asum * 10000 > (int64_t)clip_sum_thr * 12732 * na;
                int line_rms = (na > 0) ? (int)((int64_t)(asum / na) * 10000 / 12732) : 0;
                int squelch_thr = (g_squelch >= 0) ? g_squelch : ((g_steady && !g_sim_file) ? 450 : 5);
                if (line_rms < squelch_thr) {
                    int age = (r0 >= 0) ? (int)(tk.a_cmax - tk.sl[r0].a) : 3;
                    st.noise_age[age < 0 ? 0 : (age > 2 ? 3 : age)]++;
                    st.noise++;
                    goto next_line;
                }
                st.measured++;
                g_last_rms = (float)line_rms;
                if (tk.bps == 4) fi_fm_1x(iq, lfm, FW_N);
                else fi_fm_2x(iq, lfm, FW_N);
                if (is_direct_kmod && (!trk_intact(&tk, r0) || !trk_intact(&tk, r1))) {
                    st.stale++;
                    goto next_line;
                }
                int64_t t2 = prof ? now_us64() : 0;

                fi_meas_t m;
                int ok = fi_measure(lfm + FW_PRE, &m);
                int okl = ok && m.edge >= -12 && m.edge <= 12;
                // A broad NTSC vertical-sync line can still contain a serration
                // that fi_measure accepts as a normal h-sync, which bypasses the
                // field detector entirely. Require all three horizontal thirds
                // to be near the sync tip before calling it a picture line.
                int vbroad = 0;
                if (g_ntsc) {
                    const int16_t *v0 = lfm + FW_PRE;
                    int vmid = (tip_s + bp_s) >> 1;
                    // Cheap prefilter: a broad field-sync line is already at the
                    // sync tip at the predicted line start. Picture lines are at
                    // blanking there (h-sync starts later). Only candidates pay
                    // for the three-window check.
                    int vpre = 0;
                    for (int k = 0; k < 8; k++) vpre += v0[k];
                    if (vpre / 8 < vmid) {
                        int32_t va = 0, vm = 0, vb = 0;
                        for (int k = 150; k < 214; k++) va += v0[k];
                        for (int k = 400; k < 464; k++) vm += v0[k];
                        for (int k = 650; k < 714; k++) vb += v0[k];
                        if (va / 64 < vmid && vm / 64 < vmid && vb / 64 < vmid) {
                            vbroad = 1;
                            okl = 0;
                        }
                    }
                }
                int eoff = 0;
                // A DMA hole or a noisy patch can shift the line phase by tens of
                // samples. Locate the sync pulse coarsely on the whole copied line and
                // retry the measurement there. Doing this only after a normal failure
                // (and verifying the pulse shape) avoids false locks inside the picture.
                if (!okl && vlocked && (act == A_RENDER || act == A_PAIR)) {
                    int off = find_sync_off(lfm, tip_s, bp_s);
                    if (off != 0 && off >= -80 && off <= 64) {
                        fi_meas_t m2;
                        if (fi_measure(lfm + FW_PRE + off, &m2) && m2.edge >= -12 && m2.edge <= 12) {
                            m = m2;
                            eoff = off;
                            okl = 1;
                            st.dg_wide++;
                        }
                    }
                }
                int64_t t3 = prof ? now_us64() : 0;
                if (g_dump_lines && g_dump_lines_cnt < g_dump_lines_max && act == A_RENDER) {
                    int fd = open(g_dump_lines, O_WRONLY | O_CREAT | O_APPEND, 0644);
                    if (fd >= 0) {
                        int32_t h[12] = { 0x534C4E32, act, fl, okl, m.edge, m.sync_h, (int)state, vlocked,
                                          (int32_t)sp, (int32_t)(L >> 16), eoff, 0 };
                        ssize_t w = write(fd, h, sizeof(h));
                        w = write(fd, lfm, FW_N * sizeof(int16_t));
                        (void)w;
                        close(fd);
                        g_dump_lines_cnt++;
                    }
                }
                if (okl) {
                    st.mok++;
                    if (m.edge >= -12 && m.edge <= 12) st.edge_hist[m.edge + 12]++;
                } else if (!m.edge_found) {
                    st.fail_noedge++;
                } else if (m.sync_h < FI_SYNCH_MIN || m.sync_h > FI_SYNCH_MAX) {
                    st.fail_synch++;
                } else {
                    st.fail_edgeout++;
                }
                // Line 313 starts with a 2.35 us equalizing pulse that fi_measure sometimes accepts as a normal sync.
                if (act != A_VCHK && okl) {
                    int steady_bad_line = 0;
                    if (g_steady && act == A_RENDER && vlocked && st.rendered > 100) {
                        int sh_lim = synch_s / 2;
                        if (sh_lim < 2200) sh_lim = 2200;
                        if (abs(m.sync_h - synch_s) > sh_lim || abs(m.bp - bp_s) > 2500) {
                            steady_bad_line = 1;
                            g_steady_syncbad++;
                        }
                    }
                    // Phase-only PLL. The camera's line clock is fixed, and letting the
                    // frequency estimate wander (the old "L += err>>9" loop) destabilised
                    // the lock on a real VTX. A fixed nominal period leaves a small,
                    // constant phase offset that the 1/8 phase gain tracks.
                    int64_t err = ((sp + eoff + m.edge) << 16) - P;
                    // Ignore sub-3-sample edge jitter (weak/multipath video edges
                    // are noisy) and correct real drift slowly. Reacting to every
                    // edge made the whole line wobble horizontally.
                    const int64_t dead = 3LL << 16;
                    if (dg_post) {
                        P += err;
                        st.dg_snap++;
                    } else if (eoff) {
                        P += err >> 3;   // wide-search recovery: soft, a false sync must not jump the PLL
                    } else if (err > dead) {
                        P += (err - dead) >> 4;
                    } else if (err < -dead) {
                        P += (err + dead) >> 4;
                    } else {
                        P += err >> 6;   // narrow centre trim
                    }
                    // Very slow frequency trim with a tight clamp. A camera's line
                    // clock is nearly fixed; the old >>9 gain wandered to 973.9 and
                    // lost the lock. The phase loop carries the day-to-day tracking.
                    if (g_force_L <= 0.0 && (err > dead || err < -dead)) {
                        L += err >> 14;   // only large, persistent phase drift trims the line clock
                        int64_t lim = Lnom >> 6;             // +-1.56 % (camera timing tolerance)
                        if (L > Lnom + lim) L = Lnom + lim;
                        if (L < Lnom - lim) L = Lnom - lim;
                    }
                    tip_s += (m.sync - tip_s) >> 4;
                    bp_s += (m.bp - bp_s) >> 4;
                    synch_s += (m.sync_h - synch_s) >> 4;
                    bad_run = 0;
                    dg_post = 0;
                    if (act == A_MEAS || eoff || steady_bad_line) goto next_line;
                } else {
                    // V-blank line: classify by half-lines (A = first half at sync level, B = second half).
                    const int16_t *f0 = lfm + FW_PRE;
                    int32_t sa = 0, sb = 0;
                    for (int k = 150; k < 400; k++) sa += f0[k];
                    for (int k = 650; k < 890; k++) sb += f0[k];
                    int mid = (tip_s + bp_s) >> 1;
                    int lvl_a = sa / 250, lvl_b = sb / 240;
                    // A real field V-sync line has one half sitting on the sync tip and the
                    // other on the blanking level; nothing else in a picture does that. The old
                    // "below the midpoint" test fired on every dark picture line, and a lock
                    // taken there rotated the frame map (visible as flashing).
                    const int vband = 1800;
                    int a_tip = abs(lvl_a - tip_s) < vband, a_bp = abs(lvl_a - bp_s) < vband;
                    int b_tip = abs(lvl_b - tip_s) < vband, b_bp = abs(lvl_b - bp_s) < vband;
                    int A = a_tip && b_bp, B = a_bp && b_tip;
                    int kind = A ? 1 : (B ? 2 : 0);
                    // NTSC field V-sync is a BROAD (serrated) pulse, not PAL's half-line
                    // A/B: the half-level test can classify either field as A or B, so the
                    // field map flips by half a frame (the visible vertical bounce). Assign
                    // A/B deterministically from which V window the line is in.
                    if (g_ntsc) {
                        int broad = vbroad || ((lvl_a < mid) && (lvl_b < mid));
                        int in_a = fl >= G->v_a - 1 && fl <= G->v_a + 6;
                        int in_b = fl >= G->v_b - 1 && fl <= G->v_b + 6;
                        if (broad) {
                            if (g_fast_dbg) {
                                static int bdbg;
                                if (bdbg < 24) printf("VBROAD fl=%d vl=%d a=%d..%d b=%d..%d\n",
                                                      fl, vlocked, G->v_a - 1, G->v_a + 6,
                                                      G->v_b - 1, G->v_b + 6);
                                bdbg++;
                            }
                            if (!vlocked) {
                                // The first broad field-sync line can arrive at
                                // any fl: acquisition has line phase but no frame
                                // phase yet. Accept it provisionally as field A;
                                // the next pulse 260 lines later confirms B and
                                // makes the frame map absolute.
                                kind = 1;
                            } else if (in_a || in_b) {
                                kind = in_a ? 1 : 2;
                            }
                        }
                    }
                    if (g_fast_dbg && kind) {
                        static int dbg_n;
                        if (dbg_n < 12) {
                            dbg_n++;
                            printf("VCHK %s fl=%d Lc=%lld | tip=%d bp=%d sa=%d sb=%d\n",
                                   kind == 1 ? "A" : "B", fl, (long long)Lc, tip_s, bp_s, lvl_a, lvl_b);
                        }
                    }
                    // The V-blank spans several lines. Any detection inside the window
                    // confirms the field. Correct only gross drift: the detector can fire on
                    // any of the 3 sync lines, so a constant 1-3 line offset is harmless
                    // (~1% vertical shift) and correcting it every field would oscillate.
                    if (kind == 1) {                            // field V-sync A
                        int first = !v_a_found;
                        v_a_found = 1;
                        if (!vlocked) { Lc3 = Lc; vlocked = 1; st.vlocks++; }
                        else if (first) {
                            int err = fl - G->v_a;
                            if (err > G->frame_lines / 2) err -= G->frame_lines;
                            if (err < -G->frame_lines / 2) err += G->frame_lines;
                            if ((err >= 4 || err <= -4) && err <= 12 && err >= -12) { Lc3 += err; st.vchk_fix++; }
                            st.vchecks_ok++;
                        }
                    } else if (kind == 2) {                     // field V-sync B
                        int first = !v_b_found;
                        v_b_found = 1;
                        if (!vlocked) { Lc3 = Lc - G->v_span; vlocked = 1; st.vlocks++; }
                        else if (first) {
                            int err = fl - G->v_b;
                            if (err > G->frame_lines / 2) err -= G->frame_lines;
                            if (err < -G->frame_lines / 2) err += G->frame_lines;
                            if ((err >= 4 || err <= -4) && err <= 12 && err >= -12) { Lc3 += err; st.vchk_fix++; }
                            st.vchecks_ok++;
                        }
                    }
                    if (act == A_RENDER || act == A_PAIR) {
                        st.bad++;
                        // Long bad patches still deserve a clean re-acquire, but 600
                        // lines (~38 ms) avoids the constant churn of the old 240.
                        if (++bad_run > 600) { st.dg_reacq++; state = S_ACQ; vlocked = 0; g_vsync_locked = 0; break; }
                    }
                    if (!vlocked && ++bad_run > 60) { state = S_ACQ; break; }
                    goto next_line;
                }
                g_vsync_locked = vlocked;

                    int64_t sr = (P + 0x8000) >> 16;
                    int er = (int)(sr - sp);
                    if (er < -12) er = -12;
                    if (er > 12) er = 12;
                    sr = sp + er;
                uint16_t brel = fi_atan2(m.bur_s, m.bur_c);
                uint16_t babs = (uint16_t)(brel - sc_phase_bam(sp + m.edge));

                if (act == A_PAIR) {
                    if (fl == 23 || fl == 336) { th_pair = babs; have_pair = 1; }
                    else if (have_pair) {
                        int dphi = wrap16((int)babs - (int)th_pair);
                        // dphi in (-125,-55) deg -> v(earlier) = +1; (55,125) -> -1
                        int ve = 0;
                        if (dphi < -10012 && dphi > -22756) ve = 1;
                        else if (dphi > 10012 && dphi < 22756) ve = -1;
                        if (ve) {
                            v_odd = (fl == 24) ? ve : -ve;
                            st.vpair_ok++;
                        } else {
                            st.vpair_bad++;
                        }
                    }
                    goto next_line;
                }

                {
                    fi_line_t lp;
                    lp.black = bp_s;
                    lp.gain_q16 = fi_gain_q16(synch_s > 2000 ? synch_s : 2000);
                    lp.clipped = is_clipped;
                    lp.yuv_out = g_yuv_out;
                    lp.v_sign = 0;
                    lp.rot_c = 16384;
                    lp.rot_s = 0;
                    int v_line = G->ntsc ? v_odd : ((fl & 1) ? v_odd : -v_odd);
                    int colour = g_color_mode && !is_clipped && v_odd != 0;
                    if (colour) {
                        // In PAL, remove +-135 deg burst alternation before tracking subcarrier phase so BOTH even & odd lines track smoothly!
                        int b = G->ntsc ? (int)babs : (int)(uint16_t)(babs + BAM_135 * v_line);
                        if (!th_init) { th_s = b; th_d = 0; th_init = 1; }
                        else if (g_steady) {
                            // Keep PAL burst PLL rock-solid on weak RF: no runaway th_d frequency drift,
                            // and clamp noisy outlier burst kicks so hues never rotate into purple/green blobs.
                            int e2 = wrap16(b - th_s);
                            if (abs(e2) < 9000) th_s = (uint16_t)(th_s + (e2 >> 3));
                            else                th_s = (uint16_t)(th_s + (e2 >> 5));
                        } else {
                            int pred = th_s + th_d;
                            int e2 = wrap16(b - pred);
                            th_s = (uint16_t)(pred + (e2 >> 2));
                            th_d += e2 >> 5;
                        }
                        lp.v_sign = v_line;
                        uint16_t rot;
                        if (G->ntsc) {
                            uint16_t brel_s = (uint16_t)(th_s + sc_phase_bam(sr));
                            rot = (uint16_t)(32768 - (int)brel_s);
                        } else {
                            // Since th_s = brel - sc_phase + 135*v_line, rot = -135*v_line - brel = -(th_s + sc_phase)
                            rot = (uint16_t)(-(int)th_s - (int)sc_phase_bam(sr));
                        }
                        fi_sincos_q14(rot, &lp.rot_c, &lp.rot_s);
                        st.colour_lines++;
                    }
                    if (is_clipped) st.clipped++;
                    uint32_t *dst = g_img[row];
                    if (is_clipped && g_color_mode && g_row_valid[row]) {
                        fi_render(lfm + FW_PRE + er, lumrow, &lp);
                        if (g_yuv_out) merge_luma_keep_chroma_nv12(dst, lumrow);
                        else merge_luma_keep_chroma(dst, lumrow);
                    } else {
                        fi_render(lfm + FW_PRE + er, dst, &lp);
                        if (!G->ntsc && g_yuv_out && colour && row > 0 && g_row_valid[row - 1]) {
                            pal_1h_chroma_nv12(dst, g_img[row - 1]);
                        }
                    }
                    if (g_steady && row < IMG_H) {
                        int hf = row_hf_score(dst);
                        int is_snow = (g_row_valid[row] && hf > 24 && hf > g_steady_hf_s * 3);
                        int bad_col = (g_color_mode && !G->ntsc && v_odd == 0 && g_row_valid[row]);
                        if (is_snow || bad_col) {
                            g_steady_snow++;
                        } else {
                            g_steady_hf_s += (hf - g_steady_hf_s) >> 4;
                            if (g_steady_hf_s < 4) g_steady_hf_s = 4;
                            g_row_valid[row] = 1;
                            g_row_fid[row] = fid;
                            if (!G->ntsc && g_color_mode && row > 0 && g_row_fid[row - 1] == fid) {
                                pal_1h_chroma_bgra(g_clean[row], dst, g_img[row - 1]);
                            } else {
                                memcpy(g_clean[row], dst, IMG_W * 4);
                            }
                        }
                    } else {
                        g_row_valid[row] = 1;
                        g_row_fid[row] = fid;
                    }
                    trk_poll(&tk);
                    int64_t t4 = prof ? now_us64() : 0;
                    if (!g_steady) fast_blit_row(dc, row);
                    st.rendered++;
                    rendered_win++;
                    if (prof) {
                        int64_t t5 = now_us64();
                        st.us_copy += t1 - t0;
                        st.us_fm += t2 - t1;
                        st.us_meas += t3 - t2;
                        st.us_render += t4 - t3;
                        st.us_blit += t5 - t4;
                        st.prof_n++;
                    }
                }
            }
        next_line:
            P += L;
            Lc++;
            trk_poll(&tk);
        }
    }

    int64_t run_us = now_us64() - t_start;
    if (dump_ppm) {
        if (g_steady && dc->fb) save_fb_ppm(dump_ppm, dc->fb);
        else save_preview_ppm(dump_ppm);
    }
    double rs = run_us * 1e-6;
    printf("FAST run=%.1fs rendered=%ld (%.0f lines/s = %.1f full frames/s) measured=%ld mok=%ld (%.1f%%) "
           "rms=%.0f lost_late=%ld stale=%ld bad=%ld noise=%ld clipped=%ld colour=%ld\n",
           rs, st.rendered, st.rendered / rs, st.rendered / rs / img_h, st.measured, st.mok,
           st.measured ? 100.0 * st.mok / st.measured : 0.0, g_last_rms,
           st.lost_late, st.stale,
           st.bad, st.noise, st.clipped, st.colour_lines);
    printf("FAST acts: skip=%ld meas=%ld vchk=%ld pair=%ld render=%ld\n",
           st.act_n[0], st.act_n[1], st.act_n[2], st.act_n[3], st.act_n[4]);
    printf("FAST lock: vlocks=%ld vcheck ok/bad=%ld/%ld hacq ok/fail=%ld/%ld resyncs=%ld stalls(50ms)=%ld "
           "stall=%.1f%% vpair ok/bad=%ld/%ld pushes=%d (%.1f/s) slot_starts=%lld line_period=%.4f samples\n",
           st.vlocks, st.vchecks_ok, st.vchecks_bad, st.hacq_ok, st.hacq_fail, st.resyncs, st.stalls,
           100.0 * stall_us / run_us, st.vpair_ok, st.vpair_bad, g_fast_pushes, g_fast_pushes / rs,
           (long long)tk.starts, L / 65536.0);
    printf("FAST view: %s, missed rows filled: avg=%ld prev-field=%ld none=%ld | skipped before overwrite=%ld\n",
           g_prog288 ? "288p(progressive+bilinear)" : (g_view_bob ? "smooth(bob)" : "sharp(weave)"),
           g_fill_avg, g_fill_prev, g_fill_none, st.doomed);
    printf("FAST coverage: rows decoded in last field top/mid/bottom=%d/%d/%d (of %d/%d/%d), oldest row=%d fields\n",
           g_cov_top, g_cov_mid, g_cov_bot, g_img_h / 3, g_img_h / 3, g_img_h - 2 * (g_img_h / 3), g_cov_maxage);
    printf("FAST relock: phase snaps=%ld wide-search finds=%ld bad-run re-acquires=%ld late-run re-acquires=%ld\n", st.dg_snap, st.dg_wide, st.dg_reacq, st.late_reacq);
    printf("FAST trk: slot starts=%ld ambiguous=%ld partial=%ld grid_jumps=%ld offgrid=%ld | lines in DMA holes=%ld | push max=%lld us slow(>2ms)=%ld skipped=%ld hud max=%lld us\n",
           tk.starts, tk.ambiguous, tk.partial, tk.jumps, tk.offgrid, st.gap, (long long)g_push_max_us, g_push_slow, g_push_skipped, (long long)g_hud_max_us);
    printf("FAST acq: ok=%ld no_pair=%ld copy=%ld intact=%ld badperiod=%ld\n",
           g_acq_ok, g_acq_nopair, g_acq_copyfail, g_acq_intactfail, g_acq_badper);
    if (g_sh.on)
        printf("SHADOW dma: starts=%ld done=%ld two=%ld full=%ld err=%ld busy=%ld rlat=%.0fus hits=%ld fallback=%ld direct=%ld verify_ok=%ld verify_bad=%ld rmax=%lld\n",
               g_sh.starts, g_sh.dones, g_sh.two, g_sh.full, g_sh.errs, g_sh.busy,
               g_sh.lat_n ? g_sh.lat_sum / (double)g_sh.lat_n : 0.0,
               g_sh.hits, g_sh.fallback, g_sh.direct,
               g_sh.ver_ok, g_sh.ver_bad, (long long)g_sh.rmax);
    if (g_kmod_ring)
        printf("KMOD cached ring: slot_inv=%ld direct_lines=%ld\n", g_kmod_inv_cnt, g_kmod_direct);
    if (g_steady && g_steady_frames)
        printf("STEADY frames=%ld (%.1f fps) render_avg=%.2fms max=%.2fms glitches=%ld snow=%ld syncbad=%ld hf_s=%d\n",
               g_steady_frames, g_steady_frames / rs,
               (double)g_steady_us_sum / g_steady_frames * 1e-3, g_steady_us_max * 1e-3,
               g_steady_glitches, g_steady_snow, g_steady_syncbad, g_steady_hf_s);
    if (st.prof_n)
        printf("FAST per line (us, sampled 1/8): copy=%.1f fm=%.1f measure=%.1f render=%.1f blit=%.1f | "
               "push: sync=%.2f push=%.2f ms\n",
               (double)st.us_copy / st.prof_n, (double)st.us_fm / st.prof_n, (double)st.us_meas / st.prof_n,
               (double)st.us_render / st.prof_n, (double)st.us_blit / st.prof_n,
               g_sync_ms_sum / (g_blit_n ? g_blit_n : 1), g_push_ms_sum / (g_blit_n ? g_blit_n : 1));
    printf("FAST measure fails: noedge=%ld synch=%ld edgeout=%ld | noise slot age 0/1/2/3+=%ld/%ld/%ld/%ld\n",
           st.fail_noedge, st.fail_synch, st.fail_edgeout,
           st.noise_age[0], st.noise_age[1], st.noise_age[2], st.noise_age[3]);
    printf("FAST edge hist (-12..12):");
    for (int k = 0; k < 25; k++) printf(" %d:%d", k - 12, st.edge_hist[k]);
    printf("\n");
    if (g_sh.on) { sh_abort(); g_sh.on = 0; }
    free(cbuf);
    free(afm);
}

// Measure the uncached ring read path without touching the radio. The window is
// the same one trk_copy() uses: FW_IN complex samples at 4 B, rounded up to 64 B.
static void bench_ring_copy(const uint8_t *ring) {
    const size_t nb = ((size_t)FW_IN * 4 + 63u) & ~(size_t)63u;
    uint8_t *dst = NULL;
    if (posix_memalign((void **)&dst, 64, nb + 64) != 0) return;
    const uint8_t *src = ring + 0x1000;   // 64 B aligned inside the mapped ring
    const int N = 3000;
    struct { const char *name; void (*fn)(uint8_t *, const uint8_t *, size_t); } v[] = {
        { "1x64B serial", vldm_copy1 },
        { "4x64B MLP",    vldm_copy4 },
    };
    for (unsigned k = 0; k < sizeof(v) / sizeof(v[0]); k++) {
        for (int i = 0; i < 200; i++) v[k].fn(dst, src + (i & 15) * 64, nb);
        double t0 = thread_ms();
        for (int i = 0; i < N; i++) v[k].fn(dst, src + (i & 15) * 64, nb);
        double t1 = thread_ms();
        double us = (t1 - t0) * 1000.0 / N;
        printf("COPY %-14s %6zu B: %6.1f us (%5.1f MB/s)\n", v[k].name, nb, us, nb / us);
    }
    free(dst);
}

static void blit_neon_direct(disp_ctx_t *dc, const uint32_t *src, int r0, int r1) {
    int y0 = g_fy0[r0], y1 = g_fy0[r1] + g_fyn[r1];
    for (int y = y0; y < y1; y++) {
        uint32_t *d = dc->fb + y * FB_W + VIEW_X0;
        for (int sx = 0; sx < IMG_W; sx += 8) {
            uint32x4_t p0 = vld1q_u32(src + sx), p1 = vld1q_u32(src + sx + 4);
            uint32x4x2_t z0 = vzipq_u32(p0, p0), z1 = vzipq_u32(p1, p1);
            vst1q_u32(d + 2 * sx, z0.val[0]);
            vst1q_u32(d + 2 * sx + 4, z0.val[1]);
            vst1q_u32(d + 2 * sx + 8, z1.val[0]);
            vst1q_u32(d + 2 * sx + 12, z1.val[1]);
        }
    }
}

static void bench_888(disp_ctx_t *dc);
static void bench_pldw(disp_ctx_t *dc);
static void run_blitbench(disp_ctx_t *dc) {
    fast_disp_init();
    const int N = 2000;
    double t0, t1;
    for (int r = 0; r < IMG_H; r++) for (int x = 0; x < IMG_W; x++) g_img[r][x] = 0xFF000000u | (uint32_t)(r * 7 + x);
    t0 = thread_ms();
    for (int i = 0; i < N; i++) { int r = (i * 37) % (IMG_H - 1); fast_blit_src(dc, g_img[r], r, r); }
    t1 = thread_ms();
    printf("BLIT memcpy 1 row (~2.8 LCD rows): %.1f us\n", (t1 - t0) * 1000.0 / N);
    t0 = thread_ms();
    for (int i = 0; i < N; i++) { int r = (i * 37) % (IMG_H - 1); fast_blit_src(dc, g_img[r], r, r + 1); }
    t1 = thread_ms();
    printf("BLIT memcpy bob (~5.6 LCD rows): %.1f us\n", (t1 - t0) * 1000.0 / N);
    t0 = thread_ms();
    for (int i = 0; i < N; i++) { int r = (i * 37) % (IMG_H - 1); blit_neon_direct(dc, g_img[r], r, r); }
    t1 = thread_ms();
    printf("BLIT neon direct 1 row: %.1f us\n", (t1 - t0) * 1000.0 / N);
    t0 = thread_ms();
    for (int i = 0; i < N; i++) { int r = (i * 37) % (IMG_H - 1); blit_neon_direct(dc, g_img[r], r, r + 1); }
    t1 = thread_ms();
    printf("BLIT neon direct bob: %.1f us\n", (t1 - t0) * 1000.0 / N);
    t0 = thread_ms();
    for (int i = 0; i < N; i++) { int r = i % (IMG_H - 1); fast_blit_src(dc, g_img[r], r, r + 1); }
    t1 = thread_ms();
    printf("BLIT memcpy bob sequential rows: %.1f us\n", (t1 - t0) * 1000.0 / N);
    bench_888(dc);
    bench_pldw(dc);
    t0 = thread_ms();
    for (int i = 0; i < N; i++) { int r = (i * 37) % (IMG_H - 1); fast_blit_src(dc, g_img[r], r, r); }
    t1 = thread_ms();
    double rd = 0;
    t0 = thread_ms();
    for (int i = 0; i < 20; i++) { volatile uint32_t s = 0; for (int y = 0; y < FB_H; y += 1) s += dc->fb[y * FB_W + (i * 64) % FB_W]; rd += s; }
    t1 = thread_ms();
    printf("FB read 1 word/row x810: %.1f us per pass\n", (t1 - t0) * 1000.0 / 20);
    t0 = thread_ms();
    for (int i = 0; i < 20; i++) memset(dc->fb, i, (size_t)FB_W * FB_H * 4);
    t1 = thread_ms();
    printf("FB memset full 4.67 MB: %.2f ms (%.0f MB/s)\n", (t1 - t0) / 20, 4.6656 * 1000.0 / ((t1 - t0) / 20));
    t0 = thread_ms();
    for (int i = 0; i < 20; i++) cacheflush((long)dc->fb, (long)FB_W * FB_H * 4, 0);
    t1 = thread_ms();
    printf("cacheflush full 4.67 MB (clean): %.2f ms ret=%d\n", (t1 - t0) / 20,
           cacheflush((long)dc->fb, 64, 0));
    {
        double sum = 0;
        int ret = 0;
        for (int i = 0; i < 5; i++) {
            memset(dc->fb, i, (size_t)FB_W * FB_H * 4);
            double f0 = thread_ms();
            ret = cacheflush((long)dc->fb, (long)FB_W * FB_H * 4, 0);
            sum += thread_ms() - f0;
        }
        printf("cacheflush full 4.67 MB (dirty): %.2f ms ret=%d\n", sum / 5, ret);
    }
    t0 = thread_ms();
    for (int i = 0; i < 20; i++) dc->mem_sync(dc->mem_handle, 1);
    t1 = thread_ms();
    printf("mem_sync after nothing written: %.3f ms\n", (t1 - t0) / 20);
    t0 = thread_ms();
    for (int i = 0; i < 20; i++) { fast_blit_src(dc, g_img[5], 5, 5); dc->mem_sync(dc->mem_handle, 1); }
    t1 = thread_ms();
    printf("mem_sync after one row: %.3f ms\n", (t1 - t0) / 20);
    memset(dc->fb, 0, (size_t)FB_W * FB_H * 4);
    dc->mem_sync(dc->mem_handle, 1);
    dc->disp_push(dc->disp_handle, dc->plane_id, dc->fb_desc);
    (void)rd;
}

static void bench_888(disp_ctx_t *dc) {
    const int N = 2000;
    uint8_t *fb8 = (uint8_t *)dc->fb;
    static uint8_t exp3[VIEW_W * 3] __attribute__((aligned(16)));
    double t0 = thread_ms();
    for (int i = 0; i < N; i++) {
        int r = i % (IMG_H - 1);
        const uint32_t *src = g_img[r];
        for (int sx = 0; sx < IMG_W; sx += 8) {
            uint8x8x4_t p = vld4_u8((const uint8_t *)(src + sx));
            uint8x8x2_t b = vzip_u8(p.val[0], p.val[0]), g = vzip_u8(p.val[1], p.val[1]), rr = vzip_u8(p.val[2], p.val[2]);
            uint8x8x3_t o0 = { { b.val[0], g.val[0], rr.val[0] } }, o1 = { { b.val[1], g.val[1], rr.val[1] } };
            vst3_u8(exp3 + sx * 6, o0);
            vst3_u8(exp3 + sx * 6 + 24, o1);
        }
        int y0 = g_fy0[r], y1 = g_fy0[r + 1] + g_fyn[r + 1];
        for (int y = y0; y < y1; y++) memcpy(fb8 + (size_t)y * FB_W * 3 + VIEW_X0 * 3, exp3, VIEW_W * 3);
    }
    double t1 = thread_ms();
    printf("BLIT888 bob sequential: %.1f us\n", (t1 - t0) * 1000.0 / N);
}

static void bench_pldw(disp_ctx_t *dc) {
    const int N = 2000;
    static const int pfs[] = { 0, 128, 256, 512, 1024, 2048 };
    for (unsigned k = 0; k < sizeof(pfs) / sizeof(pfs[0]); k++) {
        double t0 = thread_ms();
        for (int i = 0; i < N; i++) {
            int r = i % (IMG_H - 1);
            const uint32_t *src = g_img[r];
            for (int sx = 0; sx < IMG_W; sx += 4) {
                uint32x4_t p = vld1q_u32(src + sx);
                uint32x4x2_t z = vzipq_u32(p, p);
                vst1q_u32(g_rowexp + sx * 2, z.val[0]);
                vst1q_u32(g_rowexp + sx * 2 + 4, z.val[1]);
            }
            int y0 = g_fy0[r], y1 = g_fy0[r + 1] + g_fyn[r + 1];
            for (int y = y0; y < y1; y++) row_store_pf(dc->fb + y * FB_W + VIEW_X0, g_rowexp, VIEW_W, pfs[k]);
        }
        double t1 = thread_ms();
        printf("BLIT pldw+%d bob sequential: %.1f us\n", pfs[k], (t1 - t0) * 1000.0 / N);
    }
}
