// Pure-integer NEON kernels. Angles are BAM: int16, 32768 = pi (1 rad = 10430.38), wrapping for free.
// fm[] = per-sample phase step in BAM. Static scratch buffers: single-threaded use only.
#ifndef FAST_INT_H
#define FAST_INT_H
#include <stdint.h>
#include <string.h>
#include <arm_neon.h>

#define FI_PRE    16
#define FI_WIN    976          // render reads up to k = 943 after the refined edge (edge <= +12)
#define FI_IMG_W  540
#define FI_ACT    164
#define FI_ACTLEN 770
#define FI_YN     776
#define FI_NG     68
#define FI_NB     135

// valid sync_h range in BAM. The low end was 4694 (0.45 rad) on the author's hardware,
// but a weak signal or a low-deviation camera gives ~3400 (0.33 rad) on every line and
// then fi_measure rejects the whole picture. Anything above noise is worth decoding.
#define FI_SYNCH_MIN 2200
#define FI_SYNCH_MAX 18000

typedef struct { int sync, bp, sync_h; int edge; int edge_found; int32_t bur_c, bur_s; } fi_meas_t;
typedef struct {
    int black;
    int gain_q16;
    int16_t rot_c, rot_s;
    int v_sign;
    int clipped;
    int yuv_out;      // pack [Y,U,V,0] instead of BGRA (NV12 display path)
} fi_line_t;

static const int16_t fi_sinq_tab[257] = {
0, 201, 402, 603, 804, 1005, 1206, 1407, 1608, 1809, 2009, 2210, 2410, 2611, 2811, 3012,
3212, 3412, 3612, 3811, 4011, 4210, 4410, 4609, 4808, 5007, 5205, 5404, 5602, 5800, 5998, 6195,
6393, 6590, 6786, 6983, 7179, 7375, 7571, 7767, 7962, 8157, 8351, 8545, 8739, 8933, 9126, 9319,
9512, 9704, 9896, 10087, 10278, 10469, 10659, 10849, 11039, 11228, 11417, 11605, 11793, 11980, 12167, 12353,
12539, 12725, 12910, 13094, 13279, 13462, 13645, 13828, 14010, 14191, 14372, 14553, 14732, 14912, 15090, 15269,
15446, 15623, 15800, 15976, 16151, 16325, 16499, 16673, 16846, 17018, 17189, 17360, 17530, 17700, 17869, 18037,
18204, 18371, 18537, 18703, 18868, 19032, 19195, 19357, 19519, 19680, 19841, 20000, 20159, 20317, 20475, 20631,
20787, 20942, 21096, 21250, 21403, 21554, 21705, 21856, 22005, 22154, 22301, 22448, 22594, 22739, 22884, 23027,
23170, 23311, 23452, 23592, 23731, 23870, 24007, 24143, 24279, 24413, 24547, 24680, 24811, 24942, 25072, 25201,
25329, 25456, 25582, 25708, 25832, 25955, 26077, 26198, 26319, 26438, 26556, 26674, 26790, 26905, 27019, 27133,
27245, 27356, 27466, 27575, 27683, 27790, 27896, 28001, 28105, 28208, 28310, 28411, 28510, 28609, 28706, 28803,
28898, 28992, 29085, 29177, 29268, 29358, 29447, 29534, 29621, 29706, 29791, 29874, 29956, 30037, 30117, 30195,
30273, 30349, 30424, 30498, 30571, 30643, 30714, 30783, 30852, 30919, 30985, 31050, 31113, 31176, 31237, 31297,
31356, 31414, 31470, 31526, 31580, 31633, 31685, 31736, 31785, 31833, 31880, 31926, 31971, 32014, 32057, 32098,
32137, 32176, 32213, 32250, 32285, 32318, 32351, 32382, 32412, 32441, 32469, 32495, 32521, 32545, 32567, 32589,
32609, 32628, 32646, 32663, 32678, 32692, 32705, 32717, 32728, 32737, 32745, 32752, 32757, 32761, 32765, 32766,
32767
};

#define FI_SC_INC32 1239729657u   // round(2^32 * 4433618.75 / 15.36e6): PAL subcarrier per sample
#define FI_SC_INC32_NTSC 1000913455u  // round(2^32 * 3579545.45 / 15.36e6): NTSC subcarrier

static int16_t fi_lo_c14[1024], fi_lo_s14[1024];
static int16_t fi_cx15[FI_NG * 8] __attribute__((aligned(16)));
static int16_t fi_sx15[FI_NG * 8] __attribute__((aligned(16)));
static int16_t fi_gbase[FI_NG];
static uint8_t fi_gidx[FI_NG][16] __attribute__((aligned(16)));
static int fi_kx[FI_NG * 8];

static int16_t fi_ybuf[FI_YN + 16] __attribute__((aligned(16)));
static int16_t fi_yq4[FI_NG * 8] __attribute__((aligned(16)));
static int16_t fi_ub[FI_NG * 8 + 8] __attribute__((aligned(16)));
static int16_t fi_vb[FI_NG * 8 + 8] __attribute__((aligned(16)));
static int16_t fi_mu[8 + 144] __attribute__((aligned(16)));
static int16_t fi_mv[8 + 144] __attribute__((aligned(16)));
static int16_t fi_cu[8 + 144] __attribute__((aligned(16)));
static int16_t fi_cv[8 + 144] __attribute__((aligned(16)));

static inline int fi_sinq(uint16_t b) {
    int quad = b >> 14;
    int idx = b & 0x3FFF;
    if (quad & 1) idx = 16384 - idx;
    int i = idx >> 6, f = idx & 63;
    int v = fi_sinq_tab[i] + (((fi_sinq_tab[i + (i < 256)] - fi_sinq_tab[i]) * f) >> 6);
    return (quad & 2) ? -v : v;
}

// Exact full-angle table of fi_sinq(): byte-identical to the interpolated path
// (proven over all 65536 angles) and ~24% faster after the one-time fill.
static int16_t fi_sin_full[65536];
static inline void fi_sincos_q14(uint16_t bam, int16_t *c, int16_t *s) {
    *s = (int16_t)((fi_sin_full[bam] + 1) >> 1);
    *c = (int16_t)((fi_sin_full[(uint16_t)(bam + 16384)] + 1) >> 1);
}

static inline uint16_t fi_atan2(int32_t y, int32_t x) {
    int64_t ax = x < 0 ? -(int64_t)x : x, ay = y < 0 ? -(int64_t)y : y;
    if (ax == 0 && ay == 0) return 0;
    int64_t mx = ax > ay ? ax : ay, mn = ax > ay ? ay : ax;
    int32_t q = (int32_t)((mn << 15) / mx);
    int32_t q2 = (q * q) >> 15;
    int32_t p = -3011 + ((q2 * 828) >> 15);
    p = 10382 + ((q2 * p) >> 15);
    int32_t a = (q * p) >> 15;
    if (ay > ax) a = 16384 - a;
    if (x < 0) a = 32768 - a;
    if (y < 0) a = -a;
    return (uint16_t)a;
}

// 255 / (2.15 * sync_h) in Q16
static inline int fi_gain_q16(int sync_h) {
    if (sync_h < 1000) sync_h = 1000;
    return (int)(1671168000 / (215 * sync_h));
}

static __attribute__((unused)) void fi_init(void) {
    for (int b = 0; b < 65536; b++) fi_sin_full[b] = (int16_t)fi_sinq((uint16_t)b);
    // The burst correlator and the chroma demodulator must use the selected
    // standard's subcarrier. PAL and NTSC differ by 0.85 MHz; using PAL's table in
    // NTSC mode demodulates the chroma at the wrong frequency (grey picture).
    const uint32_t inc = g_ntsc ? FI_SC_INC32_NTSC : FI_SC_INC32;
    for (int k = 0; k < 1024; k++) {
        uint16_t ph = (uint16_t)((inc * (uint32_t)k) >> 16);
        int16_t c, s;
        fi_sincos_q14(ph, &c, &s);
        fi_lo_c14[k] = c;
        fi_lo_s14[k] = (int16_t)-s;
    }
    for (int x = 0; x < FI_NG * 8; x++) {
        int xx = x < FI_IMG_W ? x : FI_IMG_W - 1;
        fi_kx[x] = FI_ACT + (xx * FI_ACTLEN) / FI_IMG_W;
        uint16_t ph = (uint16_t)((inc * (uint32_t)fi_kx[x]) >> 16);
        int c = fi_sinq((uint16_t)(ph + 16384)), s = fi_sinq(ph);
        fi_cx15[x] = (int16_t)(x < FI_IMG_W ? c : 0);
        fi_sx15[x] = (int16_t)(x < FI_IMG_W ? -s : 0);
    }
    for (int g = 0; g < FI_NG; g++) {
        int b = fi_kx[g * 8];
        fi_gbase[g] = (int16_t)b;
        for (int i = 0; i < 8; i++) {
            int o = fi_kx[g * 8 + i] - b;
            fi_gidx[g][2 * i] = (uint8_t)(2 * o);
            fi_gidx[g][2 * i + 1] = (uint8_t)(2 * o + 1);
        }
    }
    memset(fi_ybuf, 0, sizeof(fi_ybuf));
}

#ifndef FI_NEWTON
#define FI_NEWTON 1
#endif
static inline int16x8_t fi_vatan2(int16x8_t y, int16x8_t x) {
    int16x8_t ax = vabsq_s16(x), ay = vabsq_s16(y);
    int16x8_t mx = vmaxq_s16(ax, ay), mn = vminq_s16(ax, ay);
    int16x8_t sh = vsubq_s16(vreinterpretq_s16_u16(vclzq_u16(vreinterpretq_u16_s16(mx))), vdupq_n_s16(1));
    int16x8_t d = vshlq_s16(mx, sh);
    int16x8_t m = vshlq_s16(mn, sh);
    // 1/d in Q13: 48/17 - 32/17 d, then 2 Newton steps r += r*(1 - d*r)
    int16x8_t r = vsubq_s16(vdupq_n_s16(23130), vqrdmulhq_n_s16(d, 15420));
    int16x8_t e = vshlq_n_s16(vsubq_s16(vdupq_n_s16(8192), vqdmulhq_s16(d, r)), 2);
    r = vaddq_s16(r, vqrdmulhq_s16(r, e));
#if FI_NEWTON > 1
    e = vshlq_n_s16(vsubq_s16(vdupq_n_s16(8192), vqdmulhq_s16(d, r)), 2);
    r = vaddq_s16(r, vqrdmulhq_s16(r, e));
#endif
    int16x8_t q = vqshlq_n_s16(vqdmulhq_s16(m, r), 2);
    int16x8_t q2 = vqrdmulhq_s16(q, q);
    int16x8_t p = vaddq_s16(vdupq_n_s16(-3011), vqrdmulhq_n_s16(q2, 828));
    p = vaddq_s16(vdupq_n_s16(10382), vqrdmulhq_s16(q2, p));
    int16x8_t a = vqrdmulhq_s16(q, p);
    a = vbslq_s16(vcgtq_s16(ay, ax), vsubq_s16(vdupq_n_s16(16384), a), a);
    a = vbslq_s16(vcltq_s16(x, vdupq_n_s16(0)), vsubq_s16(vdupq_n_s16(-32768), a), a);
    return vbslq_s16(vcltq_s16(y, vdupq_n_s16(0)), vnegq_s16(a), a);
}

static __attribute__((unused)) void fi_fm_1x(const int16_t *iq, int16_t *fm, int n) {
    int16x8x2_t z0 = vld2q_s16(iq);
    int16x8_t prev = fi_vatan2(vdupq_n_s16(vgetq_lane_s16(z0.val[1], 0)),
                               vdupq_n_s16(vgetq_lane_s16(z0.val[0], 0)));
    const int16_t *p = iq + 2;
    int npf = n - 128;
    int i = 0;
    for (; i < npf; i += 16) {
        __builtin_prefetch((const char *)(p + 2 * i) + 512);
        int16x8x2_t z = vld2q_s16(p + 2 * i);
        int16x8x2_t w = vld2q_s16(p + 2 * i + 16);
        int16x8_t a = fi_vatan2(z.val[1], z.val[0]);
        int16x8_t b = fi_vatan2(w.val[1], w.val[0]);
        vst1q_s16(fm + i, vsubq_s16(a, vextq_s16(prev, a, 7)));
        vst1q_s16(fm + i + 8, vsubq_s16(b, vextq_s16(a, b, 7)));
        prev = b;
    }
    for (; i < n; i += 16) {
        int16x8x2_t z = vld2q_s16(p + 2 * i);
        int16x8x2_t w = vld2q_s16(p + 2 * i + 16);
        int16x8_t a = fi_vatan2(z.val[1], z.val[0]);
        int16x8_t b = fi_vatan2(w.val[1], w.val[0]);
        vst1q_s16(fm + i, vsubq_s16(a, vextq_s16(prev, a, 7)));
        vst1q_s16(fm + i + 8, vsubq_s16(b, vextq_s16(a, b, 7)));
        prev = b;
    }
}

static __attribute__((unused)) void fi_fm_2x(const int16_t *iq30, int16_t *fm, int n) {
    int16_t I0 = (int16_t)(iq30[0] + iq30[2]), Q0 = (int16_t)(iq30[1] + iq30[3]);
    int16x8_t prev = fi_vatan2(vdupq_n_s16(Q0), vdupq_n_s16(I0));
    const int16_t *p = iq30 + 4;
    int npf = n - 64;
    int i = 0;
    for (; i < npf; i += 16) {
        const char *q = (const char *)(p + 4 * i);
        __builtin_prefetch(q + 512);
        __builtin_prefetch(q + 576);
        int16x8x4_t z = vld4q_s16(p + 4 * i);
        int16x8x4_t w = vld4q_s16(p + 4 * i + 32);
        int16x8_t a = fi_vatan2(vaddq_s16(z.val[1], z.val[3]), vaddq_s16(z.val[0], z.val[2]));
        int16x8_t b = fi_vatan2(vaddq_s16(w.val[1], w.val[3]), vaddq_s16(w.val[0], w.val[2]));
        vst1q_s16(fm + i, vsubq_s16(a, vextq_s16(prev, a, 7)));
        vst1q_s16(fm + i + 8, vsubq_s16(b, vextq_s16(a, b, 7)));
        prev = b;
    }
    for (; i < n; i += 16) {
        int16x8x4_t z = vld4q_s16(p + 4 * i);
        int16x8x4_t w = vld4q_s16(p + 4 * i + 32);
        int16x8_t a = fi_vatan2(vaddq_s16(z.val[1], z.val[3]), vaddq_s16(z.val[0], z.val[2]));
        int16x8_t b = fi_vatan2(vaddq_s16(w.val[1], w.val[3]), vaddq_s16(w.val[0], w.val[2]));
        vst1q_s16(fm + i, vsubq_s16(a, vextq_s16(prev, a, 7)));
        vst1q_s16(fm + i + 8, vsubq_s16(b, vextq_s16(a, b, 7)));
        prev = b;
    }
}

// bur_c/bur_s: burst I/Q in BAM units at the refined edge; sync/bp levels at the nominal edge.
static inline int32x4_t fi_sum8(const int16_t *p, int32x4_t acc) {
    return vaddq_s32(acc, vpaddlq_s16(vld1q_s16(p)));
}
static inline int64x2_t fi_mac8(const int16_t *f, int k, int bp,
                                const int16_t *coef, int64x2_t acc) {
    int16x8_t v = vld1q_s16(f + k), kv = vld1q_s16(coef + k);
    int32x4_t cl = vsubq_s32(vmovl_s16(vget_low_s16(v)), vdupq_n_s32(bp));
    int32x4_t ch = vsubq_s32(vmovl_s16(vget_high_s16(v)), vdupq_n_s32(bp));
    int32x4_t pl = vmulq_s32(cl, vmovl_s16(vget_low_s16(kv)));
    int32x4_t ph = vmulq_s32(ch, vmovl_s16(vget_high_s16(kv)));
    acc = vaddq_s64(acc, vmovl_s32(vget_low_s32(pl)));
    acc = vaddq_s64(acc, vmovl_s32(vget_high_s32(pl)));
    acc = vaddq_s64(acc, vmovl_s32(vget_low_s32(ph)));
    acc = vaddq_s64(acc, vmovl_s32(vget_high_s32(ph)));
    return acc;
}
static inline int32_t fi_hadd_s32x4(int32x4_t v) {
    return vgetq_lane_s32(v, 0) + vgetq_lane_s32(v, 1) +
           vgetq_lane_s32(v, 2) + vgetq_lane_s32(v, 3);
}
static __attribute__((unused)) int fi_measure(const int16_t *fm, fi_meas_t *m) {
    int32x4_t has = vdupq_n_s32(0);
    for (int k = 15; k < 55; k += 8) has = fi_sum8(fm + k, has);
    int32_t ss = fi_hadd_s32x4(has);
    int32x4_t hab = vdupq_n_s32(0);
    for (int k = 122; k < 162; k += 8) hab = fi_sum8(fm + k, hab);
    int32_t sb = fi_hadd_s32x4(hab);
    int sync = ss / 40, bp = sb / 40;
    int sync_h = bp - sync;
    int mid = sync + sync_h / 2;
    int edge = 0, edge_found = 0;
    for (int k = -12; k <= 12; k++) {
        if (fm[k] >= mid && fm[k + 1] < mid) { edge = k; edge_found = 1; break; }
    }
    const int16_t *f = fm + edge;
    int64x2_t ac = vdupq_n_s64(0), asv = vdupq_n_s64(0);
    for (int k = 88; k < 120; k += 8) {
        ac = fi_mac8(f, k, bp, fi_lo_c14, ac);
        asv = fi_mac8(f, k, bp, fi_lo_s14, asv);
    }
    int64_t bc = vgetq_lane_s64(ac, 0) + vgetq_lane_s64(ac, 1);
    int64_t bs = vgetq_lane_s64(asv, 0) + vgetq_lane_s64(asv, 1);
    for (int k = 120; k < 122; k++) {
        int32_t c = f[k] - bp;
        bc += (int64_t)c * fi_lo_c14[k];
        bs += (int64_t)c * fi_lo_s14[k];
    }
    m->sync = sync;
    m->bp = bp;
    m->sync_h = sync_h;
    m->edge = edge;
    m->edge_found = edge_found;
    m->bur_c = (int32_t)(bc >> 14);
    m->bur_s = (int32_t)(bs >> 14);
    return edge_found && sync_h >= FI_SYNCH_MIN && sync_h <= FI_SYNCH_MAX;
}

// Chroma rotation: rot = -24576 * v_sign - atan2(bur_s, bur_c) in BAM;
// rot = (16384, 0) when there is no burst or v_sign == 0.
static inline void fi_rot_from_burst(const fi_meas_t *m, int v_sign, int16_t *rc, int16_t *rs) {
    int32_t ac = m->bur_c < 0 ? -m->bur_c : m->bur_c, as = m->bur_s < 0 ? -m->bur_s : m->bur_s;
    if (v_sign == 0 || (ac + as) < 2) {
        *rc = 16384;
        *rs = 0;
        return;
    }
    uint16_t rot = (uint16_t)(-24576 * v_sign - (int)fi_atan2(m->bur_s, m->bur_c));
    fi_sincos_q14(rot, rc, rs);
}

static inline int16x8_t fi_gather(const int16_t *base, int g) {
    const uint8_t *src = (const uint8_t *)(base + fi_gbase[g]);
    uint8x8x4_t t;
    uint8x16_t a = vld1q_u8(src), b = vld1q_u8(src + 16);
    t.val[0] = vget_low_u8(a);
    t.val[1] = vget_high_u8(a);
    t.val[2] = vget_low_u8(b);
    t.val[3] = vget_high_u8(b);
    uint8x16_t ix = vld1q_u8(fi_gidx[g]);
    uint8x8_t lo = vtbl4_u8(t, vget_low_u8(ix)), hi = vtbl4_u8(t, vget_high_u8(ix));
    return vreinterpretq_s16_u8(vcombine_u8(lo, hi));
}

static __attribute__((unused)) void fi_render(const int16_t *fm, uint32_t *bgra, const fi_line_t *p) {
    const int16_t *f = fm + FI_ACT;
#ifdef FI_FIR_LOADS
#define FI_T(q, o, c) vqrdmulhq_n_s16(vhaddq_s16(vld1q_s16((q) - (o)), vld1q_s16((q) + (o))), c)
    if (!p->clipped) {
        for (int j = 0; j < FI_YN; j += 16) {
            int jj = j + 16 <= FI_YN ? j : FI_YN - 16;
            const int16_t *q = f + jj, *r = f + jj + 8;
            int16x8_t y0 = vqaddq_s16(vqrdmulhq_n_s16(vld1q_s16(q), 8500), FI_T(q, 1, 13722));
            int16x8_t y1 = vqaddq_s16(vqrdmulhq_n_s16(vld1q_s16(r), 8500), FI_T(r, 1, 13722));
            int16x8_t z0 = vqaddq_s16(FI_T(q, 2, 7884), FI_T(q, 3, 2662));
            int16x8_t z1 = vqaddq_s16(FI_T(r, 2, 7884), FI_T(r, 3, 2662));
            vst1q_s16(fi_ybuf + jj, vqaddq_s16(y0, z0));
            vst1q_s16(fi_ybuf + jj + 8, vqaddq_s16(y1, z1));
        }
    } else {
        for (int j = 0; j < FI_YN; j += 16) {
            int jj = j + 16 <= FI_YN ? j : FI_YN - 16;
            const int16_t *q = f + jj, *r = f + jj + 8;
            int16x8_t y0 = vqaddq_s16(vqrdmulhq_n_s16(vld1q_s16(q), 6436), FI_T(q, 1, 11675));
            int16x8_t y1 = vqaddq_s16(vqrdmulhq_n_s16(vld1q_s16(r), 6436), FI_T(r, 1, 11675));
            int16x8_t z0 = vqaddq_s16(FI_T(q, 2, 8544), FI_T(q, 3, 4709));
            int16x8_t z1 = vqaddq_s16(FI_T(r, 2, 8544), FI_T(r, 3, 4709));
            y0 = vqaddq_s16(y0, FI_T(q, 4, 1404));
            y1 = vqaddq_s16(y1, FI_T(r, 4, 1404));
            vst1q_s16(fi_ybuf + jj, vqaddq_s16(y0, z0));
            vst1q_s16(fi_ybuf + jj + 8, vqaddq_s16(y1, z1));
        }
    }
#else
#define FI_T(P, C, N, o, c) vqrdmulhq_n_s16(vhaddq_s16(vextq_s16(P, C, 8 - (o)), vextq_s16(C, N, o)), c)
    {
        int16x8_t P = vld1q_s16(f - 8), C = vld1q_s16(f);
        if (!p->clipped) {
            int j = 0;
            for (; j + 32 <= FI_YN; j += 32) {
                int16x8_t N0 = vld1q_s16(f + j + 8), N1 = vld1q_s16(f + j + 16);
                int16x8_t N2 = vld1q_s16(f + j + 24), N3 = vld1q_s16(f + j + 32);
                int16x8_t y0 = vqrdmulhq_n_s16(C, 8500), y1 = vqrdmulhq_n_s16(N0, 8500);
                int16x8_t y2 = vqrdmulhq_n_s16(N1, 8500), y3 = vqrdmulhq_n_s16(N2, 8500);
                int16x8_t a0 = FI_T(P, C, N0, 1, 13722), a1 = FI_T(C, N0, N1, 1, 13722);
                int16x8_t a2 = FI_T(N0, N1, N2, 1, 13722), a3 = FI_T(N1, N2, N3, 1, 13722);
                int16x8_t b0 = FI_T(P, C, N0, 2, 7884), b1 = FI_T(C, N0, N1, 2, 7884);
                int16x8_t b2 = FI_T(N0, N1, N2, 2, 7884), b3 = FI_T(N1, N2, N3, 2, 7884);
                int16x8_t c0 = FI_T(P, C, N0, 3, 2662), c1 = FI_T(C, N0, N1, 3, 2662);
                int16x8_t c2 = FI_T(N0, N1, N2, 3, 2662), c3 = FI_T(N1, N2, N3, 3, 2662);
                vst1q_s16(fi_ybuf + j, vqaddq_s16(vqaddq_s16(y0, a0), vqaddq_s16(b0, c0)));
                vst1q_s16(fi_ybuf + j + 8, vqaddq_s16(vqaddq_s16(y1, a1), vqaddq_s16(b1, c1)));
                vst1q_s16(fi_ybuf + j + 16, vqaddq_s16(vqaddq_s16(y2, a2), vqaddq_s16(b2, c2)));
                vst1q_s16(fi_ybuf + j + 24, vqaddq_s16(vqaddq_s16(y3, a3), vqaddq_s16(b3, c3)));
                P = N2;
                C = N3;
            }
            for (; j < FI_YN; j += 8) {
                int16x8_t N = vld1q_s16(f + j + 8);
                int16x8_t y = vqaddq_s16(vqrdmulhq_n_s16(C, 8500), FI_T(P, C, N, 1, 13722));
                int16x8_t z = vqaddq_s16(FI_T(P, C, N, 2, 7884), FI_T(P, C, N, 3, 2662));
                vst1q_s16(fi_ybuf + j, vqaddq_s16(y, z));
                P = C;
                C = N;
            }
        } else {
            for (int j = 0; j < FI_YN; j += 8) {
                int16x8_t N = vld1q_s16(f + j + 8);
                int16x8_t y = vqaddq_s16(vqrdmulhq_n_s16(C, 6436), FI_T(P, C, N, 1, 11675));
                int16x8_t z = vqaddq_s16(FI_T(P, C, N, 2, 8544), FI_T(P, C, N, 3, 4709));
                y = vqaddq_s16(y, FI_T(P, C, N, 4, 1404));
                vst1q_s16(fi_ybuf + j, vqaddq_s16(y, z));
                P = C;
                C = N;
            }
        }
    }
#endif
#undef FI_T
#if defined(FI_STOP) && FI_STOP == 1
    return;
#endif
    const int16_t *ybase = fi_ybuf - FI_ACT;
    const int16x8_t vblack = vdupq_n_s16((int16_t)p->black);
    int g8 = p->gain_q16 * 8;
    if (g8 > 32767) g8 = 32767;
    const int16_t G = (int16_t)g8;
    const uint8x8_t a8 = vdup_n_u8(255);
    const uint8x8_t c128 = vdup_n_u8(128);

    if (p->v_sign == 0) {
        for (int g = 0; g < FI_NG; g++) {
            int16x8_t yg = fi_gather(ybase, g);
            int16x8_t yq = vqrdmulhq_n_s16(vqsubq_s16(yg, vblack), G);
            uint8x8_t y8 = vqrshrun_n_s16(yq, 4);
            uint8x8x4_t px;
            if (p->yuv_out) {
                px.val[0] = y8; px.val[1] = c128; px.val[2] = c128;
            } else {
                px.val[0] = y8; px.val[1] = y8; px.val[2] = y8;
            }
            px.val[3] = a8;
            if (g < FI_NG - 1) {
                vst4_u8((uint8_t *)(bgra + 8 * g), px);
            } else {
                uint32_t tmp[8];
                vst4_u8((uint8_t *)tmp, px);
                memcpy(bgra + 8 * g, tmp, 4 * (FI_IMG_W - 8 * g));
            }
        }
        return;
    }

    int32_t Aq = ((int32_t)p->rot_c * p->gain_q16) >> 10;
    int32_t Bq = ((int32_t)p->rot_s * p->gain_q16) >> 10;
    if (Aq > 32767) Aq = 32767; if (Aq < -32767) Aq = -32767;
    if (Bq > 32767) Bq = 32767; if (Bq < -32767) Bq = -32767;
    const int16_t A = (int16_t)Aq, B = (int16_t)Bq, nB = (int16_t)-Bq;
    const int16_t Av = (int16_t)(-p->v_sign * Aq), Bv = (int16_t)(-p->v_sign * Bq);
    for (int g = 0; g < FI_NG; g++) {
        int16x8_t yg = fi_gather(ybase, g);
        int16x8_t fg = fi_gather(fm, g);
        vst1q_s16(fi_yq4 + 8 * g, vqrdmulhq_n_s16(vqsubq_s16(yg, vblack), G));
        int16x8_t ch = vqsubq_s16(fg, yg);
        int16x8_t cr = vqrdmulhq_s16(ch, vld1q_s16(fi_cx15 + 8 * g));
        int16x8_t ci = vqrdmulhq_s16(ch, vld1q_s16(fi_sx15 + 8 * g));
        vst1q_s16(fi_ub + 8 * g, vqaddq_s16(vqrdmulhq_n_s16(cr, A), vqrdmulhq_n_s16(ci, nB)));
        vst1q_s16(fi_vb + 8 * g, vqaddq_s16(vqrdmulhq_n_s16(cr, Bv), vqrdmulhq_n_s16(ci, Av)));
    }
    (void)B;
#if defined(FI_STOP) && FI_STOP == 2
    return;
#endif
    for (int j = 0; j < 136; j += 8) {
        int16x8x4_t U = vld4q_s16(fi_ub + 4 * j);
        int16x8x4_t V = vld4q_s16(fi_vb + 4 * j);
        vst1q_s16(fi_mu + 8 + j, vhaddq_s16(vhaddq_s16(U.val[0], U.val[1]), vhaddq_s16(U.val[2], U.val[3])));
        vst1q_s16(fi_mv + 8 + j, vhaddq_s16(vhaddq_s16(V.val[0], V.val[1]), vhaddq_s16(V.val[2], V.val[3])));
    }
    fi_mu[8 - 1] = fi_mu[8];
    fi_mv[8 - 1] = fi_mv[8];
    fi_mu[8 + FI_NB] = fi_mu[8 + FI_NB - 1];
    fi_mv[8 + FI_NB] = fi_mv[8 + FI_NB - 1];
    for (int j = 0; j < 136; j += 8) {
        int16x8_t um = vld1q_s16(fi_mu + 7 + j), u0 = vld1q_s16(fi_mu + 8 + j), up = vld1q_s16(fi_mu + 9 + j);
        int16x8_t vm = vld1q_s16(fi_mv + 7 + j), v0 = vld1q_s16(fi_mv + 8 + j), vp = vld1q_s16(fi_mv + 9 + j);
        vst1q_s16(fi_cu + 8 + j, vhaddq_s16(vhaddq_s16(um, up), u0));
        vst1q_s16(fi_cv + 8 + j, vhaddq_s16(vhaddq_s16(vm, vp), v0));
    }
    {
        int t;
        t = 2 * fi_cu[8] - fi_cu[9];                     t = t > 32767 ? 32767 : (t < -32768 ? -32768 : t); fi_cu[7] = (int16_t)t;
        t = 2 * fi_cv[8] - fi_cv[9];                     t = t > 32767 ? 32767 : (t < -32768 ? -32768 : t); fi_cv[7] = (int16_t)t;
        t = 2 * fi_cu[8 + FI_NB - 1] - fi_cu[8 + FI_NB - 2]; t = t > 32767 ? 32767 : (t < -32768 ? -32768 : t); fi_cu[8 + FI_NB] = (int16_t)t;
        t = 2 * fi_cv[8 + FI_NB - 1] - fi_cv[8 + FI_NB - 2]; t = t > 32767 ? 32767 : (t < -32768 ? -32768 : t); fi_cv[8 + FI_NB] = (int16_t)t;
    }
    const int16x8_t lim = vdupq_n_s16(2240), nlim = vdupq_n_s16(-2240);
    for (int j = 0; j < 136; j += 8) {
        int16x8_t C = vld1q_s16(fi_cu + 8 + j);
        int16x8_t D = vqsubq_s16(vld1q_s16(fi_cu + 9 + j), vld1q_s16(fi_cu + 7 + j));
        int16x8x4_t o;
        o.val[0] = vmaxq_s16(vminq_s16(vqaddq_s16(C, vqrdmulhq_n_s16(D, -6144)), lim), nlim);
        o.val[1] = vmaxq_s16(vminq_s16(vqaddq_s16(C, vqrdmulhq_n_s16(D, -2048)), lim), nlim);
        o.val[2] = vmaxq_s16(vminq_s16(vqaddq_s16(C, vqrdmulhq_n_s16(D, 2048)), lim), nlim);
        o.val[3] = vmaxq_s16(vminq_s16(vqaddq_s16(C, vqrdmulhq_n_s16(D, 6144)), lim), nlim);
        vst4q_s16(fi_ub + 4 * j, o);
        C = vld1q_s16(fi_cv + 8 + j);
        D = vqsubq_s16(vld1q_s16(fi_cv + 9 + j), vld1q_s16(fi_cv + 7 + j));
        o.val[0] = vmaxq_s16(vminq_s16(vqaddq_s16(C, vqrdmulhq_n_s16(D, -6144)), lim), nlim);
        o.val[1] = vmaxq_s16(vminq_s16(vqaddq_s16(C, vqrdmulhq_n_s16(D, -2048)), lim), nlim);
        o.val[2] = vmaxq_s16(vminq_s16(vqaddq_s16(C, vqrdmulhq_n_s16(D, 2048)), lim), nlim);
        o.val[3] = vmaxq_s16(vminq_s16(vqaddq_s16(C, vqrdmulhq_n_s16(D, 6144)), lim), nlim);
        vst4q_s16(fi_vb + 4 * j, o);
    }
#if defined(FI_STOP) && FI_STOP == 3
    return;
#endif
    // YUV -> RGB in Q4: R = Y + 1.140V, G = Y - 0.395U - 0.581V, B = Y + 2.032U
    for (int g = 0; g < FI_NG; g++) {
        int16x8_t Y = vld1q_s16(fi_yq4 + 8 * g);
        int16x8_t U = vld1q_s16(fi_ub + 8 * g), V = vld1q_s16(fi_vb + 8 * g);
        uint8x8x4_t px;
        if (p->yuv_out) {
            // fi_render keeps U/V signed around 0 for its RGB formula; NV12
            // stores them offset by 128. Add 128<<4 before the Q4 -> u8 shift.
            const int16x8_t c128q4 = vdupq_n_s16(128 << 4);
            px.val[0] = vqrshrun_n_s16(Y, 4);
            px.val[1] = vqrshrun_n_s16(vqaddq_s16(U, c128q4), 4);
            px.val[2] = vqrshrun_n_s16(vqaddq_s16(V, c128q4), 4);
        } else {
            int16x8_t R = vqaddq_s16(Y, vqaddq_s16(V, vqrdmulhq_n_s16(V, 4588)));
            int16x8_t Gc = vqaddq_s16(Y, vqaddq_s16(vqrdmulhq_n_s16(U, -12943), vqrdmulhq_n_s16(V, -19038)));
            int16x8_t Bc = vqaddq_s16(Y, vqaddq_s16(vqaddq_s16(U, U), vqrdmulhq_n_s16(U, 1049)));
            px.val[0] = vqrshrun_n_s16(Bc, 4);
            px.val[1] = vqrshrun_n_s16(Gc, 4);
            px.val[2] = vqrshrun_n_s16(R, 4);
        }
        px.val[3] = a8;
        if (g < FI_NG - 1) {
            vst4_u8((uint8_t *)(bgra + 8 * g), px);
        } else {
            uint32_t tmp[8];
            vst4_u8((uint8_t *)tmp, px);
            memcpy(bgra + 8 * g, tmp, 4 * (FI_IMG_W - 8 * g));
        }
    }
}

#endif
