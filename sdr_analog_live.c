#define _GNU_SOURCE
#define _FILE_OFFSET_BITS 64

#include <stdio.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <stdbool.h>
#include <math.h>
#include <fcntl.h>
#include <unistd.h>
#include <signal.h>
#include <errno.h>
#include <dlfcn.h>
#include <pthread.h>
#include <sched.h>
#include <time.h>
#include <sys/mman.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <linux/input.h>
#include <arm_neon.h>
#include <sys/system_properties.h>

// The I/Q ring starts at 0xFAD76780 (chain 0) and 0xFADD0780 (chain 1).
#define RING_MAP_PHYS    0xFAD76000ULL
#define RING_MAP_LEN     0xB5000
#define RING_OFF         0x780
#define KMOD_MAP_LEN     0xB5000u
#define KMOD_RING_A      0x780u
#define KMOD_RING_B      0x5A780u
#define KMOD_IOC_INV(len) (0x53520000u | ((len) / 64u))
#define SUB_SIZE_20      0x1E000
#define SUB_SIZE_10      0xF000
#define DECIM_SAMPLES    15360
#define FM_CHUNK_OUT     1024
#define BURST_MAX        24

#define FS_DECIM_HZ      15360000.0
#define FS_DECIM_KHZ     15360.0
#define PAL_SC_HZ        4433618.75

#define IMG_W            540
#define IMG_H            288
#define IMG_H_MAX        640   // -native: 2x field rows (PAL 576, NTSC 480)
#define FB_W             1440
#define FB_H             810
#define VIEW_X0          180
#define VIEW_W           1080
#define VIEW_H           810

#define KEY_GOGGLES_BACK   200
#define KEY_GOGGLES_DOWN   206
#define KEY_GOGGLES_UP     207
#define KEY_GOGGLES_CENTER 209

typedef struct {
    const char *name;
    int freq_mhz;
    uint16_t freq_idx;
} channel_t;

static const channel_t CHANNELS[] = {
    { "R1", 5658, 2472 },
    { "R2", 5695, 2509 },
    { "R3", 5732, 2546 },
    { "R4", 5769, 2583 },
    { "R5", 5806, 2620 },
    { "R6", 5843, 2657 },
    { "R7", 5880, 2694 },
    { "R8", 5917, 2731 },
};
#define NUM_CHANNELS 8

typedef struct {
    const char *name;
    void *attach;
    void *detach;
    void *reserved;
} duss_hal_obj_cfg_t;

typedef int (*fn_hal_init_t)(duss_hal_obj_cfg_t *cfg);
typedef int (*fn_hal_dev_open_t)(const char *name, void *param, void **dev);
typedef int (*fn_hal_dev_start_t)(void *dev, int flag);
typedef int (*fn_hal_disp_open_t)(void *dev, void **disp, int flag);
typedef int (*fn_hal_disp_reset_t)(void *disp);
typedef int (*fn_hal_disp_port_en_t)(void *disp, int port, int enable);
typedef int (*fn_hal_disp_acq_t)(void *disp, int type, int8_t *plane_id);
typedef int (*fn_hal_disp_reg_cb_t)(void *disp, int8_t plane_id, int (*cb)(void *, void *), void *ctx);
typedef int (*fn_hal_disp_blend_t)(void *disp, int8_t plane_id, void *blend_cfg);
typedef int (*fn_hal_disp_push_t)(void *disp, int8_t plane_id, void *fb_desc);
typedef int (*fn_hal_mem_alloc_t)(void *ion_dev, void **mem, uint32_t size, uint32_t align, uint32_t a4, uint32_t flags);
typedef int (*fn_hal_mem_map_t)(void *mem, void **virt);
typedef int (*fn_hal_mem_phys_t)(void *mem, uint32_t *phys);
typedef int (*fn_hal_mem_sync_t)(void *mem, int dir);

static int disp_pop_cb(void *a, void *b) {
    (void)a;
    (void)b;
    return 1;
}

static volatile sig_atomic_t g_quit = 0;
static volatile int g_chan_idx = 7;
static volatile int g_color_mode = 1;
static int g_bob = 1;
static int g_native = 0;   // -native: every field line into a 2x weave (full vertical res)
static int g_prog288 = 0;  // -prog / -288p: progressive single-field rows (288 PAL / 240 NTSC)
static int g_steady = 0;   // -steady: complete-frame reconstructor (~25 FPS PAL / ~30 FPS NTSC)
static int g_small_win = 0; // -small: 540x405 1:1 centered window; -full: 1080x810
static int g_squelch = -1; // -squelch <rms>: RF squelch threshold (-1 = auto)
static int g_yuv_out = 0;        // -yuv: write NV12 to the display plane
static int g_no_sync = 0;        // -nosync: skip the (always failing) ion cache ioctl
static uint32_t g_ion_flags = 0x17; // -ionuncached: allocate uncached ION (0x01)
static int g_nv21 = 0;           // -nv21: write V,U instead of U,V
static uint8_t *g_yplane = NULL;  // non-NULL in YUV mode; HUD writes luma here
static volatile int g_retune_now = 1;
static volatile float g_last_rms = 0.0f;
static volatile int g_vsync_locked = 0;
static volatile int g_lps_disp = 0;
static volatile float g_fps_disp = 0.0f;
static volatile int g_rx_pct = 0;
static double g_disp_cpu_ms = 0.0;
static volatile uint32_t g_last_cycle_tick = 0;
static volatile int g_retunes = 0;
static int g_keepalive_ms = 0;
static int g_accept_low_gain = 1;
static int g_skip_clipped = 0;
static int g_bw10 = 1;
static int g_watch = 0;
static int g_blitbench = 0;
static int g_copbench = 0;       // -copbench: measure ring-copy variants and exit
static int g_async_disp = 0;     // -async: double-buffered display push (experimental)
static int g_budget = 0;          // -budget: max decoded lines per field (0 = auto)
static int g_fast_dbg = 0;
static double g_force_L = 0.0;   // -forceL: pin the line period (samples), 0 = track
static int g_prefetch = 1;       // -nopf: disable the next-line ring prefetch
static const char *g_dump_acq = NULL;   // -dumpacq: append raw demodulated slots here
static int g_dump_acq_cnt = 0, g_dump_acq_max = 4;
static const char *g_dump_lines = NULL; // -dumplines: append processed lines for offline analysis
static int g_dump_lines_cnt = 0, g_dump_lines_max = 200;
// -sim <file>: feed raw 15.36 MSPS interleaved int16 I/Q from a file through the
// real fast decoder and display path. This validates line/frame lock, native
// rendering and NV12 output without depending on RF coupling or a transmitter.
static const char *g_sim_file = NULL;
static uint8_t *g_sim_data = NULL;
static size_t g_sim_bytes = 0;
static uint8_t *g_sim_ring = NULL;
static size_t SUB_START_W[3], SUB_END_W[3];   // ring marker word offsets
static int g_fast = 0;
static size_t g_sub = SUB_SIZE_10;
static int g_freq_off = 0;
// -f <MHz>: tune an explicit frequency instead of the R1..R8 table. The radio
// takes a 16-bit index where MHz = idx + 3186 (R1 2472 -> 5658, R8 2731 -> 5917),
// so this lets a Pluto reference probe any point of the front end's range.
static int g_custom_mhz = 0;
#define FREQ_IDX_OFFSET 3186
static uint16_t chan_freq_idx(int ch) {
    if (g_custom_mhz > 0) return (uint16_t)(g_custom_mhz - FREQ_IDX_OFFSET);
    return CHANNELS[ch].freq_idx;
}
static float g_clip_rms = 12000.0f;  // this VTX's sync_h is 8k-13k; 2800 falsely clipped 34% of lines
static double g_disp_period_ms = 40.0;

// -shadow: DMA the live ring into a cacheable ION ring, then decode from cache.
// Requires the 10 MHz scan path (watch mode only offers 20 MHz). See docs.
static int      g_shadow = 0;
static int      g_sh_split = 1;   // -shfull: force full-slot copies (latency A/B)
static int            g_kmod_want = 1;
static int            g_kmod_fd = -1;
static const uint8_t *g_kmod_map = NULL;
static const uint8_t *g_kmod_ring = NULL;
static uint32_t       g_kmod_off = KMOD_RING_A;
static int            g_kmod_chain = 0;
static const char    *g_kmod_dev = "/dev/sdrring";
static long           g_kmod_inv_cnt = 0;
static long           g_kmod_direct = 0;
static int      g_acq_thr_adj = 0;    // acquisition threshold. Live TinyWhoop test
                                     // (R8, 3 m, 25 mW, NTSC): 0 gave mok 60.2%/3192
                                     // lines/s vs -512 17.7%/253 in native+shadow.
                                     // -512 remains available via -acqthr -512.
static uint8_t *g_shadow_virt = NULL;
static uint32_t g_shadow_phys = 0;
static uint32_t g_shadow_bytes = 0;
static void    *g_shadow_mem = NULL;
static void    *g_shadow_sync_mem = NULL;
static int    (*g_shadow_sync)(void *, int) = NULL;
static int    (*g_shadow_sync_ext)(void *, int, uint32_t, uint32_t) = NULL;

static uint32_t g_img[IMG_H_MAX][IMG_W];
static uint8_t  g_row_valid[IMG_H_MAX];
static uint8_t  g_row_dirty[IMG_H_MAX];
static int      g_img_h = IMG_H;   // rows actually decoded: 288 for PAL, 240 for NTSC
static int      g_ntsc = 0;        // 0 = PAL (default), 1 = NTSC
static volatile int g_full_redraw = 1;

static void handle_sig(int sig) {
    (void)sig;
    g_quit = 1;
}

// ---------------------------------------------------------------------------
// Restore-on-exit. Every way out of this program (error return, Back key, -t,
// SIGINT/SIGTERM) must leave the goggles usable: watch mode exited and the DJI
// interface property back at 1. atexit() covers all of main()'s returns,
// including the early failure paths that used to leave the radio in watch mode.
// ---------------------------------------------------------------------------
static volatile int g_radio_on = 0;     // 1 once a receive command was sent
static int g_restore_done = 0;
static int g_no_restore = 0;
static const char *g_hb_path = "/tmp/sdr_analog.hb";
static int g_hb_on = 1;

static int prop_is(const char *name, const char *want) {
    char cur[PROP_VALUE_MAX] = { 0 };
    return __system_property_get(name, cur) > 0 && strcmp(cur, want) == 0;
}

// Set a system property and verify it stuck. __system_property_set() is a stub
// on newer bionic, so fall back to setprop(1) (we run as root) and re-read.
static int prop_force(const char *name, const char *val) {
    if (prop_is(name, val)) return 1;
    __system_property_set(name, val);
    for (int i = 0; i < 3; i++) {
        if (prop_is(name, val)) return 1;
        pid_t pid = fork();
        if (pid == 0) {
            int dn = open("/dev/null", O_WRONLY);
            if (dn >= 0) { dup2(dn, 1); dup2(dn, 2); close(dn); }
            execl("/system/bin/setprop", "setprop", name, val, (char *)NULL);
            _exit(127);
        } else if (pid > 0) {
            int st = 0;
            waitpid(pid, &st, 0);
        }
        usleep(200000);
    }
    return prop_is(name, val);
}


static double now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec * 1000.0 + ts.tv_nsec * 1e-6;
}

static double thread_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_THREAD_CPUTIME_ID, &ts);
    return ts.tv_sec * 1000.0 + ts.tv_nsec * 1e-6;
}

static void pin_cpu(int cpu) {
    cpu_set_t set;
    CPU_ZERO(&set);
    CPU_SET(cpu, &set);
    sched_setaffinity(0, sizeof(set), &set);
}

// The ring lives in uncached device memory. A load/store pair per 64 B serialises
// every read behind the previous store, which measured ~57 us for one 4 KB line.
// Issue 256 B of loads (four 64 B VLDM) before storing them: the Cortex-A7 can
// have several device reads in flight, so the bus latency overlaps instead of
// adding up. The tail keeps the simple form for short/unaligned copies.
static inline void vldm_copy1(uint8_t *dst, const uint8_t *src, size_t nbytes) {
    size_t chunks = nbytes / 64;
    __asm__ volatile (
        "1:\n"
        "vldm %0!, {d0-d7}\n"
        "vstm %1!, {d0-d7}\n"
        "subs %2, %2, #1\n"
        "bne 1b\n"
        : "+r"(src), "+r"(dst), "+r"(chunks)
        :
        : "d0", "d1", "d2", "d3", "d4", "d5", "d6", "d7", "memory", "cc"
    );
}

static inline void vldm_copy4(uint8_t *dst, const uint8_t *src, size_t nbytes) {
    size_t chunks = nbytes / 64;
    while (chunks >= 4) {
        __asm__ volatile (
            "vldm %0!, {d0-d7}\n\t"
            "vldm %0!, {d8-d15}\n\t"
            "vldm %0!, {d16-d23}\n\t"
            "vldm %0!, {d24-d31}\n\t"
            "vstm %1!, {d0-d7}\n\t"
            "vstm %1!, {d8-d15}\n\t"
            "vstm %1!, {d16-d23}\n\t"
            "vstm %1!, {d24-d31}\n\t"
            : "+r"(src), "+r"(dst)
            :
            : "d0", "d1", "d2", "d3", "d4", "d5", "d6", "d7",
              "d8", "d9", "d10", "d11", "d12", "d13", "d14", "d15",
              "d16", "d17", "d18", "d19", "d20", "d21", "d22", "d23",
              "d24", "d25", "d26", "d27", "d28", "d29", "d30", "d31",
              "memory"
        );
        chunks -= 4;
    }
    while (chunks--) {
        __asm__ volatile (
            "vldm %0!, {d0-d7}\n\t"
            "vstm %1!, {d0-d7}\n\t"
            : "+r"(src), "+r"(dst)
            :
            : "d0", "d1", "d2", "d3", "d4", "d5", "d6", "d7", "memory"
        );
    }
}

static inline void vldm_copy(uint8_t *dst, const uint8_t *src, size_t nbytes) {
    vldm_copy1(dst, src, nbytes);
}

static void send_mb_cmd(const char *cmd, const char *payload) {
    fflush(stdout);
    pid_t pid = fork();
    if (pid == 0) {
        int devnull = open("/dev/null", O_WRONLY);
        if (devnull >= 0) {
            dup2(devnull, STDOUT_FILENO);
            dup2(devnull, STDERR_FILENO);
            close(devnull);
        }
        execl("/system/bin/dji_mb_ctrl", "dji_mb_ctrl",
              "-S", "test", "-R", "diag",
              "-g", "14", "-t", "0",
              "-s", "9", "-c", cmd, "-a", "0",
              payload, (char *)NULL);
        _exit(127);
    } else if (pid > 0) {
        int st = 0;
        waitpid(pid, &st, 0);
    }
}

static void send_rf_scan_cmd(uint16_t freq_idx) {
    char payload[72];
    uint8_t lo = (uint8_t)(freq_idx & 0xFF);
    uint8_t hi = (uint8_t)((freq_idx >> 8) & 0xFF);
    if (g_watch) {
        // 0x09/0x41 Watch Mode: freq (tag 1), bw (tag 4, ignored: always 30.72 MSPS), watch_mode (tag 0x0A).
        snprintf(payload, sizeof(payload), "01%02x%02x0400000a0100", lo, hi);
        send_mb_cmd("0x41", payload);
        g_radio_on = 1;
        return;
    }
    int pos = snprintf(payload, sizeof(payload), "10%02x", g_bw10 ? 1 : 0);
    for (int i = 0; i < 16; i++) {
        pos += snprintf(payload + pos, sizeof(payload) - (size_t)pos, "%02x%02x", lo, hi);
    }
    send_mb_cmd("0x66", payload);
    g_radio_on = 1;
}

static void send_watch_exit(void) {
    if (g_watch && g_radio_on) send_mb_cmd("0x41", "0a0000");
    g_radio_on = 0;
}

static void restore_all(void) {
    if (g_restore_done) return;
    g_restore_done = 1;
    if (g_no_restore) return;
    send_watch_exit();
    int ok = prop_force("dji.glasses_wm150_service", "1");
    fprintf(stderr, "RESTORE watch=off dji_service=%s\n", ok ? "1" : "FAILED");
    fflush(stderr);
}


// One 0x09/0x66 scan keeps the ring cycling for ~2 s. Resend when no fresh subframe was seen for 60 ms.
// Deterministic ring writer for -sim. It reproduces the radio's 1 ms slot flow:
// a new 60 KB subframe is copied at each 1 ms boundary, the start+mark words are
// updated then, and the end word one slot later. The tracker and decoder above
// are unchanged, so timestamps, DMA-gap handling and the PLL see the same shape
// as live data (only the uncached /dev/mem read cost is absent).
static void *sim_ring_thread(void *arg) {
    (void)arg;
    struct sched_param sp;
    sp.sched_priority = 10;
    pthread_setschedparam(pthread_self(), SCHED_FIFO, &sp);
    struct timespec next;
    clock_gettime(CLOCK_MONOTONIC, &next);
    size_t pos = 0;
    int slot = 0, prev = -1;
    uint32_t seq = 1;
    for (;;) {
        next.tv_nsec += 1000000;
        while (next.tv_nsec >= 1000000000L) { next.tv_nsec -= 1000000000L; next.tv_sec++; }
        if (clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &next, NULL) != 0) break;
        if (g_quit) break;
        if (prev >= 0) *(uint32_t *)(g_sim_ring + SUB_END_W[prev] * 4) = seq;  // prior slot complete
        uint8_t *dst = g_sim_ring + (size_t)slot * g_sub;
        size_t left = g_sub, off = pos;
        while (left) {
            size_t n = g_sim_bytes - off;
            if (n > left) n = left;
            memcpy(dst + (g_sub - left), g_sim_data + off, n);
            left -= n;
            off = (off + n) % g_sim_bytes;
        }
        *(uint32_t *)(g_sim_ring + SUB_START_W[slot] * 4) = seq;
        *(uint32_t *)(g_sim_ring + (SUB_START_W[slot] + 0x6000u / 4) * 4) = seq;
        prev = slot;
        slot = (slot + 1) % 3;
        pos = (pos + g_sub) % g_sim_bytes;
        seq++;
    }
    return NULL;
}

static void *rf_tuner_thread(void *arg) {
    (void)arg;
    // Keep the radio fed even when the decode loop is busy: this thread only
    // sleeps and sends one command, so real-time priority cannot hog the core.
    struct sched_param sp;
    sp.sched_priority = 10;
    pthread_setschedparam(pthread_self(), SCHED_FIFO, &sp);
    double last_send = -10000.0;
    int last_ch = -1;
    while (!g_quit) {
        int ch = g_chan_idx;
        double now = now_ms();
        uint32_t idle = (uint32_t)now - g_last_cycle_tick;
        uint32_t idle_lim = g_watch ? 200u : 60u;
        double guard = g_watch ? 1000.0 : 450.0;
        int need_send = g_retune_now || (ch != last_ch) ||
                        (idle > idle_lim && (now - last_send) > guard) ||
                        (g_keepalive_ms > 0 && (now - last_send) >= (double)g_keepalive_ms);
        if (need_send) {
            g_retune_now = 0;
            last_ch = ch;
            send_rf_scan_cmd((uint16_t)(chan_freq_idx(ch) + g_freq_off));
            last_send = now_ms();
            g_retunes++;
        }
        usleep(10000);
    }
    return NULL;
}

// Accept subframe k only if its first word and the first word of k+1 changed 1.000 ms apart.
// Between scans only subframe 0 is rewritten; subframes 1/2 keep stale data for seconds.
static void init_ring_geometry(void) {
    for (int i = 0; i < 3; i++) {
        SUB_START_W[i] = (size_t)i * g_sub / 4;
        SUB_END_W[i] = ((size_t)(i + 1) * g_sub - 4) / 4;
    }
}

typedef struct {
    double t_a, t_b;
    uint32_t v_cur;
    uint32_t v_next;
    uint32_t v_next2;
    uint32_t end_next;
    uint32_t end_next2;
} fresh_t;

static int wait_fresh_sub(const volatile uint32_t *r32, double timeout_ms, fresh_t *fr) {
    uint32_t last[3];
    double t_st[3] = { -1.0, -1.0, -1.0 };
    for (int i = 0; i < 3; i++) last[i] = r32[SUB_START_W[i]];
    double t0 = now_ms();
    double t_prev = t0;
    for (;;) {
        double t = now_ms();
        if (t - t0 > timeout_ms) return -1;
        int tight = (t - t_prev) <= 0.05;
        t_prev = t;
        for (int i = 0; i < 3; i++) {
            uint32_t v = r32[SUB_START_W[i]];
            if (v == last[i]) continue;
            last[i] = v;
            int p = (i + 2) % 3;
            if (tight && t_st[p] > 0.0 && fabs(t - t_st[p] - 1.0) < 0.08) {
                int p2 = (i + 1) % 3;
                fr->t_a = t_st[p];
                fr->t_b = t;
                fr->v_cur = last[p];
                fr->v_next = last[i];
                fr->v_next2 = last[p2];
                fr->end_next = r32[SUB_END_W[i]];
                fr->end_next2 = r32[SUB_END_W[p2]];
                return p;
            }
            t_st[i] = tight ? t : -1.0;
        }
    }
}

static void *input_thread(void *arg) {
    (void)arg;
    int fd = open("/dev/input/event0", O_RDONLY | O_NONBLOCK);
    if (fd < 0) return NULL;
    struct input_event ev;
    while (!g_quit) {
        ssize_t n = read(fd, &ev, sizeof(ev));
        if (n == (ssize_t)sizeof(ev)) {
            if (ev.type == EV_KEY && ev.value == 1) {
                if (ev.code == KEY_GOGGLES_BACK) {
                    g_quit = 1;
                } else if (ev.code == KEY_GOGGLES_UP) {
                    g_chan_idx = (g_chan_idx + 1) % NUM_CHANNELS;
                    g_retune_now = 1;
                } else if (ev.code == KEY_GOGGLES_DOWN) {
                    g_chan_idx = (g_chan_idx + NUM_CHANNELS - 1) % NUM_CHANNELS;
                    g_retune_now = 1;
                } else if (ev.code == KEY_GOGGLES_CENTER) {
                    g_color_mode = !g_color_mode;
                }
            }
        } else {
            usleep(20000);
        }
    }
    close(fd);
    return NULL;
}

// Liveness beacon for the launcher's watchdog: one unix timestamp write per
// second (~11 B/s to tmpfs, no flash). If this stops, the launcher kills us and
// restores the goggles instead of leaving a frozen screen and no DJI interface.
static void *hb_thread(void *arg) {
    (void)arg;
    while (!g_quit) {
        char buf[24];
        int n = snprintf(buf, sizeof(buf), "%ld\n", (long)time(NULL));
        int fd = open(g_hb_path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
        if (fd >= 0) {
            ssize_t w = write(fd, buf, (size_t)n);
            (void)w;
            close(fd);
        }
        for (int i = 0; i < 10 && !g_quit; i++) usleep(100000);
    }
    return NULL;
}

static inline float fast_atan2(float y, float x) {
    float ax = fabsf(x);
    float ay = fabsf(y);
    float mn = ax < ay ? ax : ay;
    float mx = ax < ay ? ay : ax;
    float a = mn / (mx + 1e-6f);
    float s = a * a;
    float r = ((-0.0464964749f * s + 0.15931422f) * s - 0.327622764f) * s * a + a;
    if (ay > ax) r = 1.57079637f - r;
    if (x < 0.0f) r = 3.14159274f - r;
    return (y < 0.0f) ? -r : r;
}

typedef struct { int16x8_t lI, lQ; int init; } fmst_t;

// atan2 without octant swaps: r = (x - copysign(|y|, x)) / (|x| + |y|),
// a = pi/2 - copysign(pi/4, x) - atan(r), atan(r) ~ r(c1 + c3 r^2 + c5 r^4).
static inline float32x4_t atan2_fm(float32x4_t y, float32x4_t x) {
    const uint32x4_t sm = vdupq_n_u32(0x80000000u);
    float32x4_t ay = vabsq_f32(y);
    float32x4_t den = vaddq_f32(vaddq_f32(vabsq_f32(x), ay), vdupq_n_f32(1e-6f));
    float32x4_t num = vsubq_f32(x, vbslq_f32(sm, x, ay));
    float32x4_t inv = vrecpeq_f32(den);
    inv = vmulq_f32(vrecpsq_f32(den, inv), inv);
    float32x4_t r = vmulq_f32(num, inv);
    float32x4_t r2 = vmulq_f32(r, r);
    float32x4_t p = vmlaq_f32(vdupq_n_f32(-0.28871415f), r2, vdupq_n_f32(0.07936334f));
    p = vmlaq_f32(vdupq_n_f32(0.99536225f), r2, p);
    float32x4_t base = vsubq_f32(vdupq_n_f32(1.57079633f), vbslq_f32(sm, x, vdupq_n_f32(0.78539816f)));
    float32x4_t ang = vmlsq_f32(base, r, p);
    return vbslq_f32(sm, y, ang);
}

// conj(prev)*cur in int32: |I|,|Q| <= 8190 -> |re|,|im| < 2^27
static inline void fm8_i16(int16x8_t I, int16x8_t Q, int16x8_t pI, int16x8_t pQ, float *out) {
    int32x4_t re0 = vmlal_s16(vmull_s16(vget_low_s16(I), vget_low_s16(pI)), vget_low_s16(Q), vget_low_s16(pQ));
    int32x4_t im0 = vmlsl_s16(vmull_s16(vget_low_s16(Q), vget_low_s16(pI)), vget_low_s16(I), vget_low_s16(pQ));
    int32x4_t re1 = vmlal_s16(vmull_s16(vget_high_s16(I), vget_high_s16(pI)), vget_high_s16(Q), vget_high_s16(pQ));
    int32x4_t im1 = vmlsl_s16(vmull_s16(vget_high_s16(Q), vget_high_s16(pI)), vget_high_s16(I), vget_high_s16(pQ));
    vst1q_f32(out, atan2_fm(vcvtq_f32_s32(im0), vcvtq_f32_s32(re0)));
    vst1q_f32(out + 4, atan2_fm(vcvtq_f32_s32(im1), vcvtq_f32_s32(re1)));
}

static void fm_chunk_1x(const int16_t *iq, float *fm, uint16_t *amp, int n, fmst_t *st) {
    if (!st->init) {
        st->lI = vdupq_n_s16(iq[0]);
        st->lQ = vdupq_n_s16(iq[1]);
        st->init = 1;
    }
    int16x8_t lI = st->lI, lQ = st->lQ;
    for (int i = 0; i < n; i += 8) {
        int16x8x2_t a = vld2q_s16(iq + 2 * i);
        amp[i >> 3] = (uint16_t)(abs(vgetq_lane_s16(a.val[0], 0)) + abs(vgetq_lane_s16(a.val[1], 0)));
        fm8_i16(a.val[0], a.val[1], vextq_s16(lI, a.val[0], 7), vextq_s16(lQ, a.val[1], 7), fm + i);
        lI = a.val[0];
        lQ = a.val[1];
    }
    st->lI = lI;
    st->lQ = lQ;
}

static void fm_chunk_2x(const int16_t *iq, float *fm, uint16_t *amp, int n, fmst_t *st) {
    if (!st->init) {
        st->lI = vdupq_n_s16((int16_t)(iq[0] + iq[2]));
        st->lQ = vdupq_n_s16((int16_t)(iq[1] + iq[3]));
        st->init = 1;
    }
    int16x8_t lI = st->lI, lQ = st->lQ;
    for (int i = 0; i < n; i += 8) {
        int16x8x4_t a = vld4q_s16(iq + 4 * i);
        amp[i >> 3] = (uint16_t)(abs(vgetq_lane_s16(a.val[0], 0)) + abs(vgetq_lane_s16(a.val[1], 0)));
        int16x8_t aI = vaddq_s16(a.val[0], a.val[2]), aQ = vaddq_s16(a.val[1], a.val[3]);
        fm8_i16(aI, aQ, vextq_s16(lI, aI, 7), vextq_s16(lQ, aQ, 7), fm + i);
        lI = aI;
        lQ = aQ;
    }
    st->lI = lI;
    st->lQ = lQ;
}

static void fm_ref_1x(const int16_t *iq, float *fm, int n) {
    float pI = iq[0], pQ = iq[1];
    for (int i = 0; i < n; i++) {
        float I = iq[2 * i], Q = iq[2 * i + 1];
        fm[i] = atan2f(Q * pI - I * pQ, I * pI + Q * pQ);
        pI = I;
        pQ = Q;
    }
}

#define ACT_START 164
#define ACT_LEN   770
#define W_SC      (2.0 * M_PI * PAL_SC_HZ / FS_DECIM_HZ)
static float g_line_c[1024];
static float g_line_s[1024];
static int   g_kx[IMG_W + 8];
static float g_cx[IMG_W + 8];
static float g_sx[IMG_W + 8];

static void init_pal_tables(void) {
    double w = W_SC;
    for (int i = 0; i < 1024; i++) {
        g_line_c[i] = (float)cos(w * i);
        g_line_s[i] = (float)(-sin(w * i));
    }
    for (int x = 0; x < IMG_W + 8; x++) {
        int xx = x < IMG_W ? x : IMG_W - 1;
        g_kx[x] = ACT_START + (xx * ACT_LEN) / IMG_W;
        g_cx[x] = x < IMG_W ? g_line_c[g_kx[x]] : 0.0f;
        g_sx[x] = x < IMG_W ? g_line_s[g_kx[x]] : 0.0f;
    }
}

static const uint8_t FONT5X7[][5] = {
    {0x00,0x00,0x00,0x00,0x00},
    {0x3E,0x51,0x49,0x45,0x3E},
    {0x00,0x42,0x7F,0x40,0x00},
    {0x42,0x61,0x51,0x49,0x46},
    {0x21,0x41,0x45,0x4B,0x31},
    {0x18,0x14,0x12,0x7F,0x10},
    {0x27,0x45,0x45,0x45,0x39},
    {0x3C,0x4A,0x49,0x49,0x30},
    {0x01,0x71,0x09,0x05,0x03},
    {0x36,0x49,0x49,0x49,0x36},
    {0x06,0x49,0x49,0x29,0x1E},
    {0x7E,0x11,0x11,0x11,0x7E},
    {0x7F,0x49,0x49,0x49,0x36},
    {0x3E,0x41,0x41,0x41,0x22},
    {0x7F,0x41,0x41,0x22,0x1C},
    {0x7F,0x49,0x49,0x49,0x41},
    {0x7F,0x09,0x09,0x09,0x01},
    {0x3E,0x41,0x49,0x49,0x7A},
    {0x7F,0x08,0x08,0x08,0x7F},
    {0x00,0x41,0x7F,0x41,0x00},
    {0x20,0x40,0x41,0x3F,0x01},
    {0x7F,0x08,0x14,0x22,0x41},
    {0x7F,0x40,0x40,0x40,0x40},
    {0x7F,0x02,0x0C,0x02,0x7F},
    {0x7F,0x04,0x08,0x10,0x7F},
    {0x3E,0x41,0x41,0x41,0x3E},
    {0x7F,0x09,0x09,0x09,0x06},
    {0x3E,0x41,0x51,0x21,0x5E},
    {0x7F,0x09,0x19,0x29,0x46},
    {0x46,0x49,0x49,0x49,0x31},
    {0x01,0x01,0x7F,0x01,0x01},
    {0x3F,0x40,0x40,0x40,0x3F},
    {0x1F,0x20,0x40,0x20,0x1F},
    {0x3F,0x40,0x38,0x40,0x3F},
    {0x63,0x14,0x08,0x14,0x63},
    {0x07,0x08,0x70,0x08,0x07},
    {0x61,0x51,0x49,0x45,0x43},
    {0x00,0x36,0x36,0x00,0x00},
    {0x00,0x60,0x60,0x00,0x00},
    {0x20,0x10,0x08,0x04,0x02},
    {0x08,0x08,0x08,0x08,0x08},
};

static int glyph_idx(char c) {
    if (c >= '0' && c <= '9') return 1 + (c - '0');
    if (c >= 'A' && c <= 'Z') return 11 + (c - 'A');
    if (c >= 'a' && c <= 'z') return 11 + (c - 'a');
    if (c == ':') return 37;
    if (c == '.') return 38;
    if (c == '/') return 39;
    if (c == '-') return 40;
    return 0;
}

static inline uint8_t luma8(uint32_t c) {
    int r = (c >> 16) & 255, g = (c >> 8) & 255, b = c & 255;
    return (uint8_t)(((66 * r + 129 * g + 25 * b + 128) >> 8) + 16);
}

// HUD is drawn in the side panels. In NV12 mode only the Y plane exists for us,
// so colours become grey levels; the UV plane stays neutral outside the video.
static inline void fb_put(uint32_t *fb, size_t i, uint32_t col) {
    if (g_yplane) g_yplane[i] = luma8(col);
    else fb[i] = col;
}

static void draw_text(uint32_t *fb, int x, int y, const char *s, int scale, uint32_t col) {
    for (; *s; s++, x += 6 * scale) {
        int gi = glyph_idx(*s);
        const uint8_t *bm = FONT5X7[gi];
        for (int cx = 0; cx < 5; cx++) {
            uint8_t bits = bm[cx];
            for (int cy = 0; cy < 7; cy++) {
                if (bits & (1u << cy)) {
                    for (int sy = 0; sy < scale; sy++) {
                        int py = y + cy * scale + sy;
                        if (py < 0 || py >= FB_H) continue;
                        for (int sx = 0; sx < scale; sx++) {
                            int px = x + cx * scale + sx;
                            if (px >= 0 && px < FB_W) {
                                fb_put(fb, (size_t)py * FB_W + px, col);
                            }
                        }
                    }
                }
            }
        }
    }
}

static void fill_rect(uint32_t *fb, int x0, int y0, int w, int h, uint32_t col) {
    for (int y = y0; y < y0 + h && y < FB_H; y++) {
        if (y < 0) continue;
        size_t base = (size_t)y * FB_W + x0;
        for (int x = 0; x < w && (x0 + x) < FB_W; x++) {
            fb_put(fb, base + x, col);
        }
    }
}

static int find_nearest_valid_row(int sy) {
    if (g_row_valid[sy]) return sy;
    for (int d = 1; d < 12; d++) {
        if (sy - d >= 0 && g_row_valid[sy - d]) return sy - d;
        if (sy + d < IMG_H && g_row_valid[sy + d]) return sy + d;
    }
    return sy;
}

static void save_fb_ppm(const char *path, const uint32_t *fb) {
    FILE *f = fopen(path, "wb");
    if (!f) return;
    fprintf(f, "P6\n%d %d\n255\n", VIEW_W, VIEW_H);
    uint8_t line[VIEW_W * 3];
    for (int y = 0; y < VIEW_H; y++) {
        const uint32_t *src = fb + (size_t)y * FB_W + VIEW_X0;
        for (int x = 0; x < VIEW_W; x++) {
            uint32_t p = src[x];
            line[x * 3 + 0] = (uint8_t)((p >> 16) & 0xFF);
            line[x * 3 + 1] = (uint8_t)((p >> 8) & 0xFF);
            line[x * 3 + 2] = (uint8_t)(p & 0xFF);
        }
        fwrite(line, 1, (size_t)VIEW_W * 3, f);
    }
    fclose(f);
}

static void save_preview_ppm(const char *path) {
    FILE *f = fopen(path, "wb");
    if (!f) return;
    fprintf(f, "P6\n%d %d\n255\n", IMG_W, g_img_h);
    uint8_t line[IMG_W * 3];
    for (int y = 0; y < g_img_h; y++) {
        int ry = find_nearest_valid_row(y);
        const uint32_t *src = g_img[ry];
        for (int x = 0; x < IMG_W; x++) {
            uint32_t p = src[x];
            int R, G, B;
            if (g_yuv_out) {
                int Y = (int)(p & 0xFF);
                int U = (int)((p >> 8) & 0xFF) - 128;
                int V = (int)((p >> 16) & 0xFF) - 128;
                int c = (Y - 16) * 298;
                R = (c + 409 * V + 128) >> 8;
                G = (c - 100 * U - 208 * V + 128) >> 8;
                B = (c + 516 * U + 128) >> 8;
            } else {
                R = (p >> 16) & 0xFF; G = (p >> 8) & 0xFF; B = p & 0xFF;
            }
            if (R < 0) R = 0; if (R > 255) R = 255;
            if (G < 0) G = 0; if (G > 255) G = 255;
            if (B < 0) B = 0; if (B > 255) B = 255;
            line[x * 3 + 0] = (uint8_t)R;
            line[x * 3 + 1] = (uint8_t)G;
            line[x * 3 + 2] = (uint8_t)B;
        }
        fwrite(line, 1, (size_t)IMG_W * 3, f);
    }
    fclose(f);
}

static int64_t now_us64(void);
static double g_blit_ms_sum = 0.0, g_sync_ms_sum = 0.0, g_push_ms_sum = 0.0;

typedef struct {
    void *disp_handle;
    void *mem_handle;
    uint32_t *fb;
    int8_t plane_id;
    uint8_t fb_desc[120];
    fn_hal_mem_sync_t mem_sync;
    fn_hal_disp_push_t disp_push;
    // Optional second framebuffer + async push thread. With one buffer the
    // ~2 ms mem_sync+push blocks decoding exactly at the start of the active
    // window, losing the top rows of every field. Alternating buffers lets the
    // push thread clean/hand off buffer A while the decoder fills buffer B.
    void *mem_handle_b;
    uint32_t *fb_b;
    uint8_t *yuv;      // NV12 buffer (same ION block as fb) when g_yuv_out
    uint8_t *yuv_b;
    uint8_t fb_desc_b[120];
    int async;
    pthread_t th_push;
    pthread_mutex_t mu;
    pthread_cond_t cv_work;
    int pending, quit;
    void *p_mem;
    uint8_t p_desc_copy[120];
} disp_ctx_t;

static void fill_fb_desc(uint8_t *d, void *mem, uint32_t bytes) {
    memset(d, 0, 120);
    *(void **)(d + 0x0c) = mem;
    *(uint32_t *)(d + 0x10) = 0x4e2c;   // RGBA8888_GOGGLES_V2
    *(uint32_t *)(d + 0x20) = FB_W;
    *(uint32_t *)(d + 0x24) = FB_H;
    *(uint32_t *)(d + 0x28) = FB_W * 4;
    *(uint32_t *)(d + 0x30) = FB_H;
    *(uint32_t *)(d + 0x34) = bytes;
    *(uint32_t *)(d + 0x68) = 1;
}

// NV12 (DUSS_PIXFMT_YUV8_SP420_YUV = 2). Confirmed on hardware: the VOP plane
// scans this buffer directly, full 1440x810, no hardware scaling from the frame
// descriptor. Y plane then interleaved UV plane, both 1440-byte rows.
static void fill_fb_desc_nv12(uint8_t *d, void *mem) {
    memset(d, 0, 120);
    *(void **)(d + 0x0c) = mem;
    *(uint32_t *)(d + 0x10) = 2;
    *(uint32_t *)(d + 0x20) = FB_W;
    *(uint32_t *)(d + 0x24) = FB_H;
    *(uint32_t *)(d + 0x28) = FB_W;                 // Y stride
    *(uint32_t *)(d + 0x2c) = 0;                    // Y offset
    *(uint32_t *)(d + 0x30) = FB_H;                 // Y height
    *(uint32_t *)(d + 0x34) = FB_W * FB_H;          // Y bytes
    *(uint32_t *)(d + 0x38) = FB_W;                 // UV stride
    *(uint32_t *)(d + 0x3c) = FB_W * FB_H;          // UV offset
    *(uint32_t *)(d + 0x40) = FB_H / 2;             // UV height
    *(uint32_t *)(d + 0x44) = FB_W * FB_H / 2;      // UV bytes
    *(uint32_t *)(d + 0x68) = 2;                    // plane_count
}

// Blank whatever format the plane is currently in. Never touch 4.67 MB when
// the ION block only holds a 1.75 MB NV12 frame.
static void buf_blank(void *base) {
    if (!base) return;
    if (g_yuv_out) {
        memset(base, 16, (size_t)FB_W * FB_H);
        memset((uint8_t *)base + (size_t)FB_W * FB_H, 128, (size_t)FB_W * FB_H / 2);
    } else {
        uint32_t *p32 = (uint32_t *)base;
        size_t n32 = (size_t)FB_W * FB_H;
        for (size_t i = 0; i < n32; i++) p32[i] = 0xFF000000u;
    }
}

static void fb_blank(disp_ctx_t *dc) {
    if (g_yuv_out && dc->yuv) buf_blank(dc->yuv);
    else if (dc->fb) buf_blank(dc->fb);
}

// Clear only the 1080-wide video window (signal loss / channel change).
static void fb_clear_window(disp_ctx_t *dc) {
    if (g_yuv_out && dc->yuv) {
        for (int y = 0; y < FB_H; y++) {
            memset(dc->yuv + (size_t)y * FB_W + VIEW_X0, 16, VIEW_W);
            if ((y & 1) == 0)
                memset(dc->yuv + (size_t)FB_W * FB_H + (size_t)(y >> 1) * FB_W + VIEW_X0,
                       128, VIEW_W);
        }
    } else if (dc->fb) {
        for (int y = 0; y < FB_H; y++) {
            uint32_t *rowp = dc->fb + (size_t)y * FB_W + VIEW_X0;
            for (int x = 0; x < VIEW_W; x++) rowp[x] = 0xFF000000u;
        }
    }
}

static void img_blank(void) {
    if (g_yuv_out) {
        // Neutral "black" in NV12: Y=16, U=V=128. Zero would decode as green.
        for (int y = 0; y < g_img_h; y++)
            for (int x = 0; x < IMG_W; x++) g_img[y][x] = 0xFF808010u;
    } else {
        memset(g_img, 0, sizeof(g_img));
    }
}

static void *display_push_thread(void *arg) {
    disp_ctx_t *dc = (disp_ctx_t *)arg;
    for (;;) {
        pthread_mutex_lock(&dc->mu);
        while (!dc->quit && !dc->pending) pthread_cond_wait(&dc->cv_work, &dc->mu);
        if (dc->quit && !dc->pending) { pthread_mutex_unlock(&dc->mu); break; }
        void *mem = dc->p_mem;
        uint8_t desc[120];
        memcpy(desc, dc->p_desc_copy, 120);
        dc->pending = 0;
        pthread_mutex_unlock(&dc->mu);

        int64_t a = now_us64();
        if (!g_no_sync) dc->mem_sync(mem, 1);
        int64_t b = now_us64();
        dc->disp_push(dc->disp_handle, dc->plane_id, desc);
        int64_t c = now_us64();
        g_sync_ms_sum += (b - a) * 1e-3;
        g_push_ms_sum += (c - b) * 1e-3;
    }
    return NULL;
}


static uint32_t g_rowexp[VIEW_W] __attribute__((aligned(64)));
static double g_prof_copy = 0.0, g_prof_fm = 0.0, g_prof_dsync = 0.0, g_prof_dlines = 0.0, g_prof_lp = 0.0;
static long g_prof_nlines = 0;
static int g_blit_n = 0;

// A dynamic HUD line: clear only its own small box, then draw. The full panels
// and the static labels are painted once per framebuffer (hud_static), so the
// once-per-second update no longer costs a whole field.
static void hud_line(uint32_t *fb, int x, int y, const char *s, uint32_t col) {
    fill_rect(fb, x - 4, y - 2, 168, 18, 0xFF0A0C10);
    draw_text(fb, x, y, s, 2, col);
}

static void hud_static(uint32_t *fb) {
    int rx = VIEW_X0 + VIEW_W + 14;
    fill_rect(fb, 0, 0, VIEW_X0, FB_H, 0xFF0A0C10);
    fill_rect(fb, VIEW_X0 + VIEW_W, 0, FB_W - (VIEW_X0 + VIEW_W), FB_H, 0xFF0A0C10);
    for (int y = 0; y < FB_H; y++) {
        fb_put(fb, (size_t)y * FB_W + VIEW_X0 - 1, 0xFF303844);
        fb_put(fb, (size_t)y * FB_W + VIEW_X0 + VIEW_W, 0xFF303844);
    }
    draw_text(fb, 14, 28, "SDR ANALOG", 2, 0xFF38D4FF);
    draw_text(fb, 14, 52, "GV2 POC", 2, 0xFF8899AA);
    draw_text(fb, 14, 134, g_ntsc ? "MHZ NTSC" : "MHZ PAL", 2, 0xFF99AABB);
    draw_text(fb, rx, 28, "CONTROLS", 2, 0xFF38D4FF);
    draw_text(fb, rx, 76, "UP/DN: CH", 2, 0xFFDDDDDD);
    draw_text(fb, rx, 108, "OK: COLOR", 2, 0xFFDDDDDD);
    draw_text(fb, rx, 140, "BACK:EXIT", 2, 0xFFFF7766);
    draw_text(fb, rx, 730, "RAM ONLY", 2, 0xFF66CC88);
    draw_text(fb, rx, 756, "SAFE MODE", 2, 0xFF8899AA);
}

static void hud_dynamic(uint32_t *fb) {
    int ch_idx = g_chan_idx;
    int color_mode = g_color_mode;
    int vsync_locked = g_vsync_locked;
    float rms = g_last_rms;
    float fps = g_fps_disp;
    int lps = g_lps_disp;

    char buf[48];
    if (g_custom_mhz > 0)
        snprintf(buf, sizeof(buf), "F %d", g_custom_mhz);
    else
        snprintf(buf, sizeof(buf), "%s %d", CHANNELS[ch_idx].name, CHANNELS[ch_idx].freq_mhz);
    hud_line(fb, 14, 110, buf, 0xFFFFFFFF);
    hud_line(fb, 14, 190, color_mode ? "MODE:COLOR" : "MODE:B/W",
             color_mode ? 0xFF55FF88 : 0xFFDDDDDD);

    snprintf(buf, sizeof(buf), "FPS:%4.1f", fps);
    hud_line(fb, 14, 230, buf, 0xFFFFFF55);
    snprintf(buf, sizeof(buf), "LIN:%4d", lps);
    hud_line(fb, 14, 260, buf, 0xFFCCCCCC);
    snprintf(buf, sizeof(buf), "RMS:%4.0f", rms);
    hud_line(fb, 14, 290, buf, (rms > 25.0f) ? 0xFF55FF88 : 0xFFFF5555);
    hud_line(fb, 14, 320, vsync_locked ? "VSYNC:LOCK" : "VSYNC:SRCH",
             vsync_locked ? 0xFF55FF88 : 0xFFFFAA33);
    snprintf(buf, sizeof(buf), "RX:%3d", g_rx_pct);
    hud_line(fb, 14, 350, buf, (g_rx_pct >= 70) ? 0xFF55FF88 : 0xFFFFAA33);
    snprintf(buf, sizeof(buf), "BW:%dM%s", g_bw10 ? 10 : 20, g_shadow ? " SHD" : "");
    hud_line(fb, 14, 380, buf, 0xFF99AABB);
}

static void draw_hud_side(uint32_t *fb) {
    hud_static(fb);
    hud_dynamic(fb);
}

static void blit_and_push(disp_ctx_t *dc, int draw_hud) {
    uint32_t *fb = dc->fb;

    double tb0 = now_ms();
    int last_ry = -1;
    int full = draw_hud || g_full_redraw;
    g_full_redraw = 0;
    for (int fy = 0; fy < VIEW_H; fy++) {
        int sy = (fy * IMG_H) / VIEW_H;
        int ry = find_nearest_valid_row(sy);
        if (!full && !g_row_dirty[ry]) continue;
        if (ry != last_ry) {
            const uint32_t *src = g_img[ry];
            for (int sx = 0; sx < IMG_W; sx += 4) {
                uint32x4_t p = vld1q_u32(src + sx);
                uint32x4x2_t z = vzipq_u32(p, p);
                vst1q_u32(g_rowexp + sx * 2, z.val[0]);
                vst1q_u32(g_rowexp + sx * 2 + 4, z.val[1]);
            }
            last_ry = ry;
        }
        memcpy(fb + fy * FB_W + VIEW_X0, g_rowexp, VIEW_W * 4);
    }
    memset(g_row_dirty, 0, sizeof(g_row_dirty));
    g_blit_ms_sum += now_ms() - tb0;
    g_blit_n++;

    if (!draw_hud) {
        double ts0 = now_ms();
        if (!g_no_sync) dc->mem_sync(dc->mem_handle, 1);
        double ts1 = now_ms();
        dc->disp_push(dc->disp_handle, dc->plane_id, dc->fb_desc);
        g_sync_ms_sum += ts1 - ts0;
        g_push_ms_sum += now_ms() - ts1;
        return;
    }
    draw_hud_side(fb);
    if (!g_no_sync) dc->mem_sync(dc->mem_handle, 1);
    dc->disp_push(dc->disp_handle, dc->plane_id, dc->fb_desc);
}

static double g_t_frame = -1e9, g_t_hud = -1e9, g_t_fpswin = 0.0;
static int g_frames_win = 0;
static void maybe_display(disp_ctx_t *dc) {
    double t = now_ms();
    if (t - g_t_frame < g_disp_period_ms) return;
    g_t_frame = t;
    int hud = (t - g_t_hud) >= 500.0;
    if (hud) g_t_hud = t;
    double c0 = thread_ms();
    blit_and_push(dc, hud);
    g_disp_cpu_ms += thread_ms() - c0;
    g_frames_win++;
    if (t - g_t_fpswin >= 1000.0) {
        g_fps_disp = (float)(g_frames_win * 1000.0 / (t - g_t_fpswin));
        g_frames_win = 0;
        g_t_fpswin = t;
    }
}

static double wrap_phase(double dt, double period) {
    double r = fmod(dt, period);
    if (r < 0.0) r += period;
    if (r > period * 0.5) r -= period;
    return r;
}

static int g_burst = 16;
static double g_lag_max = 0.85;

typedef struct {
    double t_vsync_ref, field_period_ms, t_vsync_last_ok, t_vsync_cand;
    int have_vsync_cand, vsync_hits, vsync_relocks;
    float smooth_sync_h;
    int last_ch;
    long total_lines;
    int lines_in_win;
    double t_win;
    int frac_hist[8];
    double sum_dec_ms;
    int n_dec;
    float yfull[ACT_LEN + 16] __attribute__((aligned(16)));
    float y_g[IMG_W + 8] __attribute__((aligned(16)));
    float f_g[IMG_W + 8] __attribute__((aligned(16)));
    float y_ln[IMG_W + 8] __attribute__((aligned(16)));
    float u_ln[IMG_W + 8] __attribute__((aligned(16)));
    float v_ln[IMG_W + 8] __attribute__((aligned(16)));
    uint32_t rowbuf[IMG_W + 8] __attribute__((aligned(16)));
    float cu[IMG_W / 4 + 4], gu[IMG_W / 4 + 4], cv[IMG_W / 4 + 4], gv[IMG_W / 4 + 4];
} dec_state_t;

static dec_state_t g_dec;

static void box_lp4(const float *fm, float *lp4, float *b4, int ns) {
    int nb = ns / 4;
    for (int j = 0; j < nb; j += 4) {
        float32x4x4_t v = vld4q_f32(fm + 4 * j);
        vst1q_f32(b4 + j, vaddq_f32(vaddq_f32(v.val[0], v.val[1]), vaddq_f32(v.val[2], v.val[3])));
    }
    lp4[0] = b4[0] * 0.25f;
    const float32x4_t k = vdupq_n_f32(0.125f);
    int m = 1;
    for (; m + 4 <= nb; m += 4)
        vst1q_f32(lp4 + m, vmulq_f32(vaddq_f32(vld1q_f32(b4 + m - 1), vld1q_f32(b4 + m)), k));
    for (; m < nb; m++) lp4[m] = (b4[m - 1] + b4[m]) * 0.125f;
}

static void luma_run_neon(const float *__restrict f, float *__restrict y, int cnt, int clipped) {
    if (!clipped) {
        const float32x4_t a0 = vdupq_n_f32(0.25939f), a1 = vdupq_n_f32(0.20938f);
        const float32x4_t a2 = vdupq_n_f32(0.12030f), a3 = vdupq_n_f32(0.04062f);
        for (int i = 0; i < cnt; i += 8) {
            const float *p = f + i, *q = f + i + 4;
            float32x4_t s1 = vaddq_f32(vld1q_f32(p - 1), vld1q_f32(p + 1));
            float32x4_t t1 = vaddq_f32(vld1q_f32(q - 1), vld1q_f32(q + 1));
            float32x4_t s2 = vaddq_f32(vld1q_f32(p - 2), vld1q_f32(p + 2));
            float32x4_t t2 = vaddq_f32(vld1q_f32(q - 2), vld1q_f32(q + 2));
            float32x4_t s3 = vaddq_f32(vld1q_f32(p - 3), vld1q_f32(p + 3));
            float32x4_t t3 = vaddq_f32(vld1q_f32(q - 3), vld1q_f32(q + 3));
            float32x4_t acc = vmulq_f32(vld1q_f32(p), a0);
            float32x4_t acd = vmulq_f32(vld1q_f32(q), a0);
            acc = vmlaq_f32(acc, s1, a1);
            acd = vmlaq_f32(acd, t1, a1);
            acc = vmlaq_f32(acc, s2, a2);
            acd = vmlaq_f32(acd, t2, a2);
            acc = vmlaq_f32(acc, s3, a3);
            acd = vmlaq_f32(acd, t3, a3);
            vst1q_f32(y + i, acc);
            vst1q_f32(y + i + 4, acd);
        }
    } else {
        const float32x4_t a0 = vdupq_n_f32(0.19641f), a1 = vdupq_n_f32(0.17815f);
        const float32x4_t a2 = vdupq_n_f32(0.13037f), a3 = vdupq_n_f32(0.07185f);
        const float32x4_t a4 = vdupq_n_f32(0.02143f);
        for (int i = 0; i < cnt; i += 8) {
            const float *p = f + i, *q = f + i + 4;
            float32x4_t s1 = vaddq_f32(vld1q_f32(p - 1), vld1q_f32(p + 1));
            float32x4_t t1 = vaddq_f32(vld1q_f32(q - 1), vld1q_f32(q + 1));
            float32x4_t s2 = vaddq_f32(vld1q_f32(p - 2), vld1q_f32(p + 2));
            float32x4_t t2 = vaddq_f32(vld1q_f32(q - 2), vld1q_f32(q + 2));
            float32x4_t s3 = vaddq_f32(vld1q_f32(p - 3), vld1q_f32(p + 3));
            float32x4_t t3 = vaddq_f32(vld1q_f32(q - 3), vld1q_f32(q + 3));
            float32x4_t s4 = vaddq_f32(vld1q_f32(p - 4), vld1q_f32(p + 4));
            float32x4_t t4 = vaddq_f32(vld1q_f32(q - 4), vld1q_f32(q + 4));
            float32x4_t acc = vmulq_f32(vld1q_f32(p), a0);
            float32x4_t acd = vmulq_f32(vld1q_f32(q), a0);
            acc = vmlaq_f32(acc, s1, a1);
            acd = vmlaq_f32(acd, t1, a1);
            acc = vmlaq_f32(acc, s2, a2);
            acd = vmlaq_f32(acd, t2, a2);
            acc = vmlaq_f32(acc, s3, a3);
            acd = vmlaq_f32(acd, t3, a3);
            acc = vmlaq_f32(acc, s4, a4);
            acd = vmlaq_f32(acd, t4, a4);
            vst1q_f32(y + i, acc);
            vst1q_f32(y + i + 4, acd);
        }
    }
}

static inline uint8x8_t f2u8(float32x4_t a, float32x4_t b) {
    const float32x4_t h = vdupq_n_f32(0.5f);
    uint32x4_t ia = vcvtq_u32_f32(vaddq_f32(a, h));
    uint32x4_t ib = vcvtq_u32_f32(vaddq_f32(b, h));
    return vqmovn_u16(vcombine_u16(vqmovn_u32(ia), vqmovn_u32(ib)));
}

#define MAXPULSE 400
#ifdef PROF_LINES
static double g_pl[6];
#define PL_T(v) double v = thread_ms()
#define PL_ADD(i, a, b) g_pl[i] += (b) - (a)
#else
#define PL_T(v)
#define PL_ADD(i, a, b)
#endif
static void decode_seg(dec_state_t *d, const float *fm, const float *lp, const uint16_t *amp,
                       int n, double t_snap_start, int is_clipped, int chan) {
    int p_start[MAXPULSE], p_width[MAXPULSE];
    float b_re[MAXPULSE], b_im[MAXPULSE];
    double td0 = now_ms();

    if (chan != d->last_ch) {
        d->last_ch = chan;
        memset(g_img, 0, sizeof(g_img));
        memset(g_row_valid, 0, sizeof(g_row_valid));
        g_full_redraw = 1;
        g_vsync_locked = 0;
        d->vsync_hits = 0;
        d->have_vsync_cand = 0;
    }
    if (g_vsync_locked && (td0 - d->t_vsync_last_ok) > 4000.0) {
        g_vsync_locked = 0;
        d->have_vsync_cand = 0;
    }

    int hist[64];
    memset(hist, 0, sizeof(hist));
    int hcnt = 0;
    const int n4 = n / 4;
    for (int m = 25; m < n4 - 25; m += 3) {
        int b = (int)((lp[m] + 3.1416f) * (64.0f / 6.2832f));
        if (b < 0) b = 0;
        if (b > 63) b = 63;
        hist[b]++;
        hcnt++;
    }
    int acc_h = 0, bin_p5 = 16;
    for (int b = 0; b < 64; b++) {
        acc_h += hist[b];
        if (acc_h * 20 >= hcnt) { bin_p5 = b; break; }
    }
    float sync_tip_est = -3.1416f + (bin_p5 + 0.5f) * (6.2832f / 64.0f);
    float thresh = sync_tip_est + 0.36f;

    int np = 0;
    int in_low = 0, s0 = 0;
    for (int m = 8; m < n4 - 8; m++) {
        int low = (lp[m] < thresh);
        if (low && !in_low) {
            s0 = 4 * m;
            in_low = 1;
        } else if (!low && in_low) {
            int w = 4 * m - s0;
            if (w >= 16 && np < MAXPULSE) {
                p_start[np] = s0;
                p_width[np] = w;
                np++;
            }
            in_low = 0;
        }
    }

    // PAL V-sync: 2+ broad pulses ~492 samples apart, preceded by a narrow equalizing pulse.
    for (int i = 1; i + 1 < np; i++) {
        if (p_width[i - 1] <= 76 &&
            p_width[i] >= 296 && p_width[i] <= 484 &&
            p_width[i + 1] >= 296 && p_width[i + 1] <= 484) {
            int d1 = p_start[i + 1] - p_start[i];
            if (abs(d1 - 492) <= 28) {
                double t_v = t_snap_start + (p_start[i] / FS_DECIM_KHZ);
                if (!g_vsync_locked) {
                    d->t_vsync_ref = t_v;
                    d->t_vsync_last_ok = t_v;
                    g_vsync_locked = 1;
                    d->vsync_hits = 1;
                    d->have_vsync_cand = 0;
                } else {
                    double err = wrap_phase(t_v - d->t_vsync_ref, d->field_period_ms);
                    if (fabs(err) < 0.25) {
                        double elapsed = t_v - d->t_vsync_ref;
                        int n_fields = (int)llround(elapsed / d->field_period_ms);
                        if (n_fields >= 1 && n_fields <= 100) {
                            double meas_p = elapsed / (double)n_fields;
                            if (fabs(meas_p - 20.0) < 0.03) {
                                d->field_period_ms = d->field_period_ms * 0.8 + meas_p * 0.2;
                            }
                        }
                        d->t_vsync_ref = t_v;
                        d->t_vsync_last_ok = t_v;
                        d->vsync_hits++;
                        d->have_vsync_cand = 0;
                    } else if (d->have_vsync_cand &&
                               fabs(wrap_phase(t_v - d->t_vsync_cand, d->field_period_ms)) < 0.25) {
                        d->t_vsync_ref = t_v;
                        d->t_vsync_last_ok = t_v;
                        d->vsync_relocks++;
                        d->have_vsync_cand = 0;
                    } else {
                        d->t_vsync_cand = t_v;
                        d->have_vsync_cand = 1;
                    }
                }
                break;
            }
        }
    }

    int color_on = g_color_mode && !is_clipped;
    if (color_on) {
        for (int i = 0; i < np; i++) {
            int s = p_start[i];
            if (p_width[i] >= 52 && p_width[i] <= 108 && s + 160 < n) {
                float bp = 0.0f;
                for (int k = 122; k < 158; k++) bp += fm[s + k];
                bp *= (1.0f / 36.0f);
                float C = 0.0f, S = 0.0f;
                for (int k = 88; k < 122; k++) {
                    float c = fm[s + k] - bp;
                    C += c * g_line_c[k];
                    S += c * g_line_s[k];
                }
                double ph = fmod(W_SC * (double)s, 2.0 * M_PI);
                float cs = (float)cos(ph), sn = (float)sin(ph);
                b_re[i] = cs * C + sn * S;
                b_im[i] = -sn * C + cs * S;
            } else {
                b_re[i] = 0.0f;
                b_im[i] = 0.0f;
            }
        }
    }

    int snap_lines = 0;
    double td_l0 = now_ms();
    g_prof_dsync += td_l0 - td0;
    if (g_vsync_locked) {
        for (int i = 0; i < np; i++) {
            int w = p_width[i];
            if (w < 52 || w > 108) continue;
            int s_coarse = p_start[i];
            if (s_coarse < 15 || s_coarse + 975 >= n) continue;
            PL_T(pl0);

            int ok_prev = (i > 0) && (abs((s_coarse - p_start[i - 1]) - 983) <= 12);
            int ok_next = (i + 1 < np) && (abs((p_start[i + 1] - s_coarse) - 983) <= 12);
            if (!ok_prev && !ok_next) continue;

            float sync_sum = 0.0f;
            for (int k = 15; k < 55; k++) sync_sum += fm[s_coarse + k];
            float sync_v = sync_sum * (1.0f / 40.0f);
            float bp_sum = 0.0f;
            for (int k = 122; k < 162; k++) bp_sum += fm[s_coarse + k];
            float bp_v = bp_sum * (1.0f / 40.0f);

            float sync_h = bp_v - sync_v;
            if (sync_h < 0.45f || sync_h > 1.25f) continue;
            d->smooth_sync_h = d->smooth_sync_h * 0.96f + sync_h * 0.04f;

            float mid = sync_v + sync_h * 0.5f;
            int s = s_coarse;
            for (int k = s_coarse - 10; k <= s_coarse + 10; k++) {
                if (fm[k] >= mid && fm[k + 1] < mid) {
                    s = k;
                    break;
                }
            }
            if (s + 975 >= n) continue;

            float amin = 1e9f, asum = 0.0f;
            for (int k = 0; k < 960; k += 64) {
                float a = (float)amp[(s + k) >> 3];
                if (a < amin) amin = a;
                asum += a;
            }
            if (amin < (asum / 15.0f) * 0.12f) continue;

            double t_line = t_snap_start + (s / FS_DECIM_KHZ);
            double dt = fmod(t_line - d->t_vsync_ref, d->field_period_ms);
            if (dt < 0.0) dt += d->field_period_ms;
            double xl = dt / 0.064;
            d->frac_hist[(int)((xl - floor(xl)) * 8.0) & 7]++;
            int fline = (int)floor(xl + 0.30);
            if (fline < 24 || fline >= 24 + IMG_H) continue;
            int row = fline - 24;

            float white_span = d->smooth_sync_h * 2.15f;
            float inv_span = 255.0f / white_span;
            uint32_t *dst_row = g_img[row];
            const float *f0 = fm + s;

            PL_T(pl1);
            PL_ADD(0, pl0, pl1);
            luma_run_neon(f0 + ACT_START, d->yfull, ACT_LEN + 6, is_clipped);
            PL_T(pl2);
            PL_ADD(1, pl1, pl2);
            for (int x = 0; x < IMG_W; x++) {
                int k = g_kx[x];
                d->y_g[x] = d->yfull[k - ACT_START];
                d->f_g[x] = f0[k];
            }
            for (int x = IMG_W; x < IMG_W + 8; x++) {
                d->y_g[x] = bp_v;
                d->f_g[x] = bp_v;
            }

            PL_T(pl3);
            PL_ADD(2, pl2, pl3);
            float v_sign = 0.0f;
            if (color_on && ok_next) {
                float r0 = b_re[i], i0 = b_im[i];
                float r1 = b_re[i + 1], i1 = b_im[i + 1];
                if ((r0 * r0 + i0 * i0) > 1e-4f && (r1 * r1 + i1 * i1) > 1e-4f) {
                    float dr = r1 * r0 + i1 * i0;
                    float di = i1 * r0 - r1 * i0;
                    float dphi = fast_atan2(di, dr) * 57.29578f;
                    if (dphi > -125.0f && dphi < -55.0f) v_sign = 1.0f;
                    else if (dphi > 55.0f && dphi < 125.0f) v_sign = -1.0f;
                }
            }

            const float32x4_t vbp = vdupq_n_f32(bp_v);
            const float32x4_t vinv = vdupq_n_f32(inv_span);
            const uint8x8_t a8 = vdup_n_u8(255);
            if (!color_on || v_sign == 0.0f) {
                if (g_color_mode && is_clipped && g_row_valid[row]) {
                    memcpy(d->rowbuf, dst_row, IMG_W * 4);
                    const float32x4_t kr = vdupq_n_f32(0.299f), kg = vdupq_n_f32(0.587f), kb = vdupq_n_f32(0.114f);
                    for (int x = 0; x < IMG_W; x += 8) {
                        uint8x8x4_t o = vld4_u8((const uint8_t *)(d->rowbuf + x));
                        uint16x8_t b16 = vmovl_u8(o.val[0]), g16 = vmovl_u8(o.val[1]), r16 = vmovl_u8(o.val[2]);
                        float32x4_t bl = vcvtq_f32_u32(vmovl_u16(vget_low_u16(b16)));
                        float32x4_t bh = vcvtq_f32_u32(vmovl_u16(vget_high_u16(b16)));
                        float32x4_t gl = vcvtq_f32_u32(vmovl_u16(vget_low_u16(g16)));
                        float32x4_t gh = vcvtq_f32_u32(vmovl_u16(vget_high_u16(g16)));
                        float32x4_t rl = vcvtq_f32_u32(vmovl_u16(vget_low_u16(r16)));
                        float32x4_t rh = vcvtq_f32_u32(vmovl_u16(vget_high_u16(r16)));
                        float32x4_t yl = vmulq_f32(vsubq_f32(vld1q_f32(d->y_g + x), vbp), vinv);
                        float32x4_t yh = vmulq_f32(vsubq_f32(vld1q_f32(d->y_g + x + 4), vbp), vinv);
                        float32x4_t dl = vsubq_f32(yl, vmlaq_f32(vmlaq_f32(vmulq_f32(rl, kr), gl, kg), bl, kb));
                        float32x4_t dh = vsubq_f32(yh, vmlaq_f32(vmlaq_f32(vmulq_f32(rh, kr), gh, kg), bh, kb));
                        uint8x8x4_t px;
                        px.val[0] = f2u8(vaddq_f32(bl, dl), vaddq_f32(bh, dh));
                        px.val[1] = f2u8(vaddq_f32(gl, dl), vaddq_f32(gh, dh));
                        px.val[2] = f2u8(vaddq_f32(rl, dl), vaddq_f32(rh, dh));
                        px.val[3] = a8;
                        vst4_u8((uint8_t *)(d->rowbuf + x), px);
                    }
                } else {
                    for (int x = 0; x < IMG_W; x += 8) {
                        float32x4_t yl = vmulq_f32(vsubq_f32(vld1q_f32(d->y_g + x), vbp), vinv);
                        float32x4_t yh = vmulq_f32(vsubq_f32(vld1q_f32(d->y_g + x + 4), vbp), vinv);
                        uint8x8_t y8 = f2u8(yl, yh);
                        uint8x8x4_t px = { { y8, y8, y8, a8 } };
                        vst4_u8((uint8_t *)(d->rowbuf + x), px);
                    }
                }
            } else {
                float bv_r = 0.0f, bv_i = 0.0f;
                for (int k = 88; k < 122; k++) {
                    float c = f0[k] - bp_v;
                    bv_r += c * g_line_c[k];
                    bv_i += c * g_line_s[k];
                }
                float bmag = sqrtf(bv_r * bv_r + bv_i * bv_i);
                float rot_c = 1.0f, rot_s = 0.0f;
                if (bmag > 1e-4f) {
                    float ang_rot = (-2.35619449f * v_sign) - fast_atan2(bv_i, bv_r);
                    rot_c = cosf(ang_rot);
                    rot_s = sinf(ang_rot);
                }
                const float uv_scale = 2.0f * inv_span;
                const float32x4_t vrc = vdupq_n_f32(rot_c * uv_scale), vrs = vdupq_n_f32(rot_s * uv_scale);
                const float32x4_t vvs = vdupq_n_f32(-v_sign);
                for (int x = 0; x < IMG_W; x += 4) {
                    float32x4_t yv = vld1q_f32(d->y_g + x);
                    vst1q_f32(d->y_ln + x, vmulq_f32(vsubq_f32(yv, vbp), vinv));
                    float32x4_t ch = vsubq_f32(vld1q_f32(d->f_g + x), yv);
                    float32x4_t cr = vmulq_f32(ch, vld1q_f32(g_cx + x));
                    float32x4_t ci = vmulq_f32(ch, vld1q_f32(g_sx + x));
                    vst1q_f32(d->u_ln + x, vmlsq_f32(vmulq_f32(cr, vrc), ci, vrs));
                    vst1q_f32(d->v_ln + x, vmulq_f32(vmlaq_f32(vmulq_f32(cr, vrs), ci, vrc), vvs));
                }
                PL_T(pl4);
                PL_ADD(3, pl3, pl4);
                for (int x = IMG_W; x < IMG_W + 8; x++) {
                    d->u_ln[x] = 0.0f;
                    d->v_ln[x] = 0.0f;
                    d->y_ln[x] = 0.0f;
                }
                PL_T(pl5);
                PL_ADD(4, pl4, pl5);
                const int NB = IMG_W / 4;
                float bu[IMG_W / 4 + 4], bv[IMG_W / 4 + 4];
                for (int j = 0; j < NB; j += 4) {
                    float32x4x4_t U = vld4q_f32(d->u_ln + 4 * j);
                    float32x4x4_t V = vld4q_f32(d->v_ln + 4 * j);
                    vst1q_f32(bu + j, vaddq_f32(vaddq_f32(U.val[0], U.val[1]), vaddq_f32(U.val[2], U.val[3])));
                    vst1q_f32(bv + j, vaddq_f32(vaddq_f32(V.val[0], V.val[1]), vaddq_f32(V.val[2], V.val[3])));
                }
                for (int j = 0; j < NB; j++) {
                    float um = j > 0 ? bu[j - 1] : bu[0], up = j + 1 < NB ? bu[j + 1] : bu[NB - 1];
                    float vm = j > 0 ? bv[j - 1] : bv[0], vp = j + 1 < NB ? bv[j + 1] : bv[NB - 1];
                    d->cu[j] = (um + 2.0f * bu[j] + up) * (1.0f / 16.0f);
                    d->cv[j] = (vm + 2.0f * bv[j] + vp) * (1.0f / 16.0f);
                }
                for (int j = 0; j < NB; j++) {
                    int jm = j > 0 ? j - 1 : 0, jp = j + 1 < NB ? j + 1 : NB - 1;
                    float sc = (jp - jm) > 0 ? 1.0f / (float)(jp - jm) : 0.0f;
                    d->gu[j] = (d->cu[jp] - d->cu[jm]) * sc;
                    d->gv[j] = (d->cv[jp] - d->cv[jm]) * sc;
                }
                d->cu[NB] = d->cu[NB - 1];
                d->cv[NB] = d->cv[NB - 1];
                d->gu[NB] = 0.0f;
                d->gv[NB] = 0.0f;
                const float32x4_t kofs = { -0.375f, -0.125f, 0.125f, 0.375f };
                const float32x4_t lim = vdupq_n_f32(140.0f), nlim = vdupq_n_f32(-140.0f);
                const float32x4_t c_rv = vdupq_n_f32(1.140f), c_gu = vdupq_n_f32(-0.395f);
                const float32x4_t c_gv = vdupq_n_f32(-0.581f), c_bu = vdupq_n_f32(2.032f);
                for (int x = 0; x < IMG_W; x += 8) {
                    int j = x >> 2;
                    float32x4_t ul = vmlaq_f32(vld1q_dup_f32(d->cu + j), vld1q_dup_f32(d->gu + j), kofs);
                    float32x4_t uh = vmlaq_f32(vld1q_dup_f32(d->cu + j + 1), vld1q_dup_f32(d->gu + j + 1), kofs);
                    float32x4_t vl = vmlaq_f32(vld1q_dup_f32(d->cv + j), vld1q_dup_f32(d->gv + j), kofs);
                    float32x4_t vh = vmlaq_f32(vld1q_dup_f32(d->cv + j + 1), vld1q_dup_f32(d->gv + j + 1), kofs);
                    ul = vmaxq_f32(vminq_f32(ul, lim), nlim);
                    uh = vmaxq_f32(vminq_f32(uh, lim), nlim);
                    vl = vmaxq_f32(vminq_f32(vl, lim), nlim);
                    vh = vmaxq_f32(vminq_f32(vh, lim), nlim);
                    float32x4_t yl = vld1q_f32(d->y_ln + x), yh = vld1q_f32(d->y_ln + x + 4);
                    uint8x8x4_t px;
                    px.val[2] = f2u8(vmlaq_f32(yl, vl, c_rv), vmlaq_f32(yh, vh, c_rv));
                    px.val[1] = f2u8(vmlaq_f32(vmlaq_f32(yl, ul, c_gu), vl, c_gv),
                                     vmlaq_f32(vmlaq_f32(yh, uh, c_gu), vh, c_gv));
                    px.val[0] = f2u8(vmlaq_f32(yl, ul, c_bu), vmlaq_f32(yh, uh, c_bu));
                    px.val[3] = a8;
                    vst4_u8((uint8_t *)(d->rowbuf + x), px);
                }
            }
            PL_T(pl6);
            PL_ADD(5, pl3, pl6);
            memcpy(dst_row, d->rowbuf, IMG_W * 4);
            if (!g_row_valid[row]) g_full_redraw = 1;
            g_row_valid[row] = 1;
            g_row_dirty[row] = 1;
            snap_lines++;
        }
    }

    double td1 = now_ms();
    g_prof_dlines += td1 - td_l0;
    g_prof_nlines += snap_lines;
    d->sum_dec_ms += (td1 - td0);
    d->n_dec++;
    d->lines_in_win += snap_lines;
    d->total_lines += snap_lines;
    if (td1 - d->t_win >= 1000.0) {
        g_lps_disp = (int)(d->lines_in_win * 1000.0 / (td1 - d->t_win));
        d->lines_in_win = 0;
        d->t_win = td1;
    }
}

#include "fast_mode.c"

static int run_bench(const char *path) {
    FILE *f = fopen(path, "rb");
    if (!f) { perror(path); return 1; }
    int16_t *raw20 = NULL;
    if (posix_memalign((void **)&raw20, 64, SUB_SIZE_20) != 0) return 1;
    size_t got = fread(raw20, 1, SUB_SIZE_20, f);
    fclose(f);
    if (got != SUB_SIZE_20) { fprintf(stderr, "short file\n"); return 1; }
    int16_t *raw10 = NULL;
    if (posix_memalign((void **)&raw10, 64, SUB_SIZE_10) != 0) return 1;
    for (int i = 0; i < DECIM_SAMPLES; i++) {
        raw10[2 * i] = (int16_t)((raw20[4 * i] + raw20[4 * i + 2]) / 2);
        raw10[2 * i + 1] = (int16_t)((raw20[4 * i + 1] + raw20[4 * i + 3]) / 2);
    }
    float *fm = NULL, *lp = NULL;
    uint16_t *amp = malloc(sizeof(uint16_t) * DECIM_SAMPLES / 8);
    if (posix_memalign((void **)&fm, 64, sizeof(float) * DECIM_SAMPLES) != 0) return 1;
    if (posix_memalign((void **)&lp, 64, sizeof(float) * DECIM_SAMPLES) != 0) return 1;
    const int R = 200;

    volatile uint32_t sink;
    uint32_t a = 1;
    double c0 = thread_ms();
    for (int i = 0; i < 50000000; i++) {
        __asm__ volatile("add %0, %0, #1\n add %0, %0, #1\n add %0, %0, #1\n add %0, %0, #1" : "+r"(a));
    }
    double c1 = thread_ms();
    sink = a;
    (void)sink;
    printf("BENCH cpu ~%.0f MHz (200M dependent adds in %.1f ms)\n", 200000.0 / (c1 - c0), c1 - c0);

    double t0 = thread_ms();
    for (int r = 0; r < R; r++) {
        fmst_t st;
        memset(&st, 0, sizeof(st));
        for (int c = 0; c < DECIM_SAMPLES / FM_CHUNK_OUT; c++)
            fm_chunk_1x(raw10 + c * FM_CHUNK_OUT * 2, fm + c * FM_CHUNK_OUT, amp + c * FM_CHUNK_OUT / 8, FM_CHUNK_OUT, &st);
    }
    double t1 = thread_ms();
    for (int r = 0; r < R; r++) {
        fmst_t st;
        memset(&st, 0, sizeof(st));
        for (int c = 0; c < DECIM_SAMPLES / FM_CHUNK_OUT; c++)
            fm_chunk_2x(raw20 + c * FM_CHUNK_OUT * 4, fm + c * FM_CHUNK_OUT, amp + c * FM_CHUNK_OUT / 8, FM_CHUNK_OUT, &st);
    }
    double t2 = thread_ms();
    {
        fmst_t st;
        memset(&st, 0, sizeof(st));
        for (int c = 0; c < DECIM_SAMPLES / FM_CHUNK_OUT; c++)
            fm_chunk_1x(raw10 + c * FM_CHUNK_OUT * 2, fm + c * FM_CHUNK_OUT, amp + c * FM_CHUNK_OUT / 8, FM_CHUNK_OUT, &st);
        float *ref = malloc(sizeof(float) * DECIM_SAMPLES);
        fm_ref_1x(raw10, ref, DECIM_SAMPLES);
        double emax = 0.0, esum = 0.0;
        for (int i = 1; i < DECIM_SAMPLES; i++) {
            double e = fabs(fm[i] - ref[i]);
            if (e > M_PI) e = 2.0 * M_PI - e;
            if (e > emax) emax = e;
            esum += e;
        }
        printf("BENCH fm_1x vs atan2f: max err %.5f rad, mean %.6f rad\n", emax, esum / (DECIM_SAMPLES - 1));
        free(ref);
        memset(&st, 0, sizeof(st));
        for (int c = 0; c < DECIM_SAMPLES / FM_CHUNK_OUT; c++)
            fm_chunk_2x(raw20 + c * FM_CHUNK_OUT * 4, fm + c * FM_CHUNK_OUT, amp + c * FM_CHUNK_OUT / 8, FM_CHUNK_OUT, &st);
    }
    t2 = thread_ms();
    float b4tmp[DECIM_SAMPLES / 4];
    for (int r = 0; r < R; r++) box_lp4(fm, lp, b4tmp, DECIM_SAMPLES);
    double t3 = thread_ms();
    printf("BENCH per 1 ms subframe (thread CPU): fm_1x=%.3f fm_2x=%.3f box_lp4=%.3f ms\n",
           (t1 - t0) / R, (t2 - t1) / R, (t3 - t2) / R);

    memset(&g_dec, 0, sizeof(g_dec));
    g_dec.field_period_ms = 20.0;
    g_dec.smooth_sync_h = 0.77f;
    g_dec.last_ch = g_chan_idx;
    double t4 = thread_ms();
    for (int r = 0; r < R; r++) {
        g_vsync_locked = 1;
        g_dec.t_vsync_ref = -3.0 - (r % 16) * 1.0;
        g_dec.t_vsync_last_ok = now_ms();
        decode_seg(&g_dec, fm, lp, amp, DECIM_SAMPLES, 0.0, 0, g_chan_idx);
    }
    double t5 = thread_ms();
#ifdef PROF_LINES
    printf("BENCH line phases (us/line): measure=%.1f luma=%.1f gather=%.1f uv=%.1f box=%.1f colour_total=%.1f\n",
           1000 * g_pl[0] / g_dec.total_lines, 1000 * g_pl[1] / g_dec.total_lines, 1000 * g_pl[2] / g_dec.total_lines,
           1000 * g_pl[3] / g_dec.total_lines, 1000 * g_pl[4] / g_dec.total_lines, 1000 * g_pl[5] / g_dec.total_lines);
#endif
    printf("BENCH decode_seg colour: %.3f ms/sub, %ld lines -> %.1f us/line (sync part %.3f ms/sub)\n",
           (t5 - t4) / R, g_dec.total_lines, 1000.0 * g_prof_dlines / (g_prof_nlines ? g_prof_nlines : 1),
           g_prof_dsync / R);
    return 0;
}

static void usage(const char *a0) {
    fprintf(stderr,
        "usage: %s [options]\n"
        "  -F            fast line-locked decoder (recommended)\n"
        "  -W            passive watch mode (recommended)\n"
        "  -shadow       DMA-shadow the ring into cache and decode from DDR (10 MHz scan;\n"
        "                removes ~57us/line of uncached copy; needs ~0.5 MB RAM)\n"
        "  -c 1..8       start on channel R1..R8\n"
        "  -f <MHz>      tune an explicit frequency (3000..6000) instead of -c\n"
        "  -sim <file>   inject raw 15.36 MSPS int16 I/Q through the real fast decoder\n"
        "                and display path; no radio commands (synthetic/Pluto captures)\n"
        "  -t <sec>      stop after this many seconds (0 = until Back)\n"
        "  -p <file.ppm> save the last picture on exit\n"
        "  -bw           start in black and white\n"
        "  -sharp        weave both half-frames instead of bob\n"
        "  -bob          smooth bob view (default)\n"
        "  -prog / -288p progressive full-field decode (288 PAL / 240 NTSC rows)\n"
        "  -steady       complete-frame SteadyView reconstructor (~25 PAL / ~30 NTSC fps,\n"
        "                H+V bilinear RGBA, RGB streak killer, PAL 1H chroma, RF squelch)\n"
        "  -small / -full 540x405 1:1 window vs 1080x810 full height\n"
        "  -squelch <n>  RF RMS squelch threshold (default: 450 in live -steady, 5 else)\n"
        "  -kmod <dev>   use optional cached /dev/sdrring device if loaded (-nokmod disables)\n"
        "  -chain 0|1    select RX antenna ring (0 = 0xFAD76780, 1 = 0xFADD0780)\n"
        "  -native       decode EVERY field line into a 2x weave (576/480 rows);\n"
        "                field 1 even / field 2 odd, full vertical resolution\n"
        "  -yuv          NV12 display plane (less blit bandwidth, -F implied)\n"
        "  -nosync       skip duss_hal_mem_sync (it fails; test for stale frames)\n"
        "  -ionuncached  allocate ION display buffer uncached (flags=0x01)\n"
        "  -nv21         swap U/V in the NV12 blit (test red/blue order)\n"
        "  -Fdbg         print statistics every second\n"
        "  -hb <path>    liveness beacon file (default /tmp/sdr_analog.hb)\n"
        "  -nohb         do not write the liveness beacon\n"
        "  -norestore    leave dji.glasses_wm150_service alone on exit\n"
        "  -blitbench    measure screen write speed and exit\n"
        "  -budget <n>   max decoded lines per field (0 = auto)\n"
        "  -async        double-buffered display push (experimental)\n"
        "  -w 20|10      capture bandwidth\n"
        "  -o -5..5      frequency offset\n"
        "  -lg / -nolg   accept / reject low-gain bursts (default: accept)\n"
        "  -L <f> -b <n> -fps <n> -clip <rms> -noclip -r <ms>   tuning\n",
        a0);
}

// Strict integer parse: reject "12abc", "", and out-of-range values instead of
// silently turning them into 0 (atoi), which used to make "-t x" run forever.
static int arg_int(const char *s, int lo, int hi, int *out) {
    char *end = NULL;
    errno = 0;
    long v = strtol(s, &end, 10);
    if (end == s || *end != '\0' || errno != 0 || v < lo || v > hi) return 0;
    *out = (int)v;
    return 1;
}

static int arg_dbl(const char *s, double lo, double hi, double *out) {
    char *end = NULL;
    double v = strtod(s, &end);
    if (end == s || *end != '\0' || !(v >= lo && v <= hi)) return 0;
    *out = v;
    return 1;
}

int main(int argc, char **argv) {
    int max_sec = 0;
    const char *dump_ppm = NULL;
    atexit(restore_all);

    for (int i = 1; i < argc; i++) {
        const char *a = argv[i];
        int v = 0;
        double d = 0.0;
        if (a[0] != '-') {
            fprintf(stderr, "%s: unexpected argument '%s' (see -h)\n", argv[0], a);
            return 64;
        }
        if (strcmp(a, "-h") == 0 || strcmp(a, "--help") == 0) {
            usage(argv[0]);
            return 0;
        } else if (strcmp(a, "-t") == 0 && i + 1 < argc) {
            if (!arg_int(argv[++i], 0, 86400, &max_sec)) { fprintf(stderr, "-t: 0..86400 seconds\n"); return 64; }
        } else if (strcmp(a, "-p") == 0 && i + 1 < argc) {
            dump_ppm = argv[++i];
        } else if (strcmp(a, "-bw") == 0) {
            g_color_mode = 0;
        } else if (strcmp(a, "-lg") == 0) {
            g_accept_low_gain = 1;
        } else if (strcmp(a, "-nolg") == 0) {
            g_accept_low_gain = 0;
        } else if (strcmp(a, "-L") == 0 && i + 1 < argc) {
            if (!arg_dbl(argv[++i], 0.0, 1000.0, &d)) { fprintf(stderr, "-L: 0..1000\n"); return 64; }
            g_lag_max = (float)d;
        } else if (strcmp(a, "-b") == 0 && i + 1 < argc) {
            if (!arg_int(argv[++i], 1, BURST_MAX, &v)) { fprintf(stderr, "-b: 1..%d\n", BURST_MAX); return 64; }
            g_burst = v;
        } else if (strcmp(a, "-bench") == 0 && i + 1 < argc) {
            init_pal_tables();
            return run_bench(argv[++i]);
        } else if (strcmp(a, "-w") == 0 && i + 1 < argc) {
            if (!arg_int(argv[++i], 10, 20, &v)) { fprintf(stderr, "-w: 10 or 20\n"); return 64; }
            g_bw10 = (v != 20);
        } else if (strcmp(a, "-W") == 0) {
            g_watch = 1;
        } else if (strcmp(a, "-F") == 0) {
            g_fast = 1;
        } else if (strcmp(a, "-blitbench") == 0) {
            g_blitbench = 1;
            g_fast = 1;
        } else if (strcmp(a, "-copbench") == 0) {
            g_copbench = 1;
        } else if (strcmp(a, "-async") == 0) {
            g_async_disp = 1;
        } else if (strcmp(a, "-shadow") == 0) {
            g_shadow = 1;
            g_fast = 1;
            g_bw10 = 1;      // shadow ring only fits the 60 KB/ms 10 MHz stream
            g_watch = 0;     // watch mode is fixed at 20 MHz; use scan 0x66
        } else if (strcmp(a, "-shfull") == 0) {
            g_sh_split = 0;  // A/B: one full-slot copy instead of two halves
        } else if (strcmp(a, "-nokmod") == 0) {
            g_kmod_want = 0;
        } else if (strcmp(a, "-kmod") == 0 && i + 1 < argc) {
            g_kmod_want = 1;
            g_kmod_dev = argv[++i];
        } else if (strcmp(a, "-chain") == 0 && i + 1 < argc) {
            if (!arg_int(argv[++i], 0, 1, &v)) { fprintf(stderr, "-chain: 0 or 1\n"); return 64; }
            g_kmod_chain = v;
            g_kmod_off = v ? KMOD_RING_B : KMOD_RING_A;
        } else if (strcmp(a, "-acqthr") == 0 && i + 1 < argc) {
            if (!arg_int(argv[++i], -2000, 2000, &v)) { fprintf(stderr, "-acqthr: -2000..2000\n"); return 64; }
            g_acq_thr_adj = v;
        } else if (strcmp(a, "-budget") == 0 && i + 1 < argc) {
            if (!arg_int(argv[++i], 0, 288, &v)) { fprintf(stderr, "-budget: 0..288 lines/field\n"); return 64; }
            g_budget = v;
        } else if (strcmp(a, "-squelch") == 0 && i + 1 < argc) {
            if (!arg_int(argv[++i], 0, 10000, &v)) { fprintf(stderr, "-squelch: 0..10000\n"); return 64; }
            g_squelch = v;
        } else if (strcmp(a, "-Fdbg") == 0) {
            g_fast_dbg = 1;
        } else if (strcmp(a, "-sharp") == 0) {
            g_bob = 0;
            g_prog288 = 0;
            g_steady = 0;
        } else if (strcmp(a, "-bob") == 0) {
            g_bob = 1;
            g_prog288 = 0;
            g_steady = 0;
            g_native = 0;
        } else if (strcmp(a, "-prog") == 0 || strcmp(a, "-288p") == 0) {
            g_prog288 = 1;
            g_steady = 0;
            g_bob = 0;
            g_native = 0;
            g_fast = 1;
        } else if (strcmp(a, "-steady") == 0) {
            g_steady = 1;
            g_prog288 = 1;
            g_bob = 0;
            g_native = 0;
            g_small_win = 0;
            g_yuv_out = 0;
            g_no_sync = 1;
            g_fast = 1;
        } else if (strcmp(a, "-small") == 0) {
            g_small_win = 1;
        } else if (strcmp(a, "-full") == 0) {
            g_small_win = 0;
        } else if (strcmp(a, "-native") == 0) {
            g_native = 1;
            g_prog288 = 0;
            g_steady = 0;
            g_bob = 0;       // true weave: field 1 onto even rows, field 2 onto odd
            g_fast = 1;
        } else if (strcmp(a, "-yuv") == 0) {
            g_yuv_out = 1;
            g_steady = 0;
            g_fast = 1;
            // Double-buffering is opt-in: it caused a ~5 Hz pulse on this panel.
        } else if (strcmp(a, "-nosync") == 0) {
            g_no_sync = 1;
        } else if (strcmp(a, "-ionuncached") == 0) {
            g_ion_flags = 0x01;
            g_no_sync = 1;
        } else if (strcmp(a, "-nv21") == 0) {
            g_nv21 = 1;
        } else if (strcmp(a, "-o") == 0 && i + 1 < argc) {
            if (!arg_int(argv[++i], -5, 5, &v)) { fprintf(stderr, "-o: -5..5\n"); return 64; }
            g_freq_off = v;
        } else if (strcmp(a, "-fps") == 0 && i + 1 < argc) {
            if (!arg_int(argv[++i], 5, 60, &v)) { fprintf(stderr, "-fps: 5..60\n"); return 64; }
            g_disp_period_ms = 1000.0 / v;
        } else if (strcmp(a, "-clip") == 0 && i + 1 < argc) {
            if (!arg_dbl(argv[++i], 100.0, 20000.0, &d)) { fprintf(stderr, "-clip: 100..20000\n"); return 64; }
            g_clip_rms = (float)d;
        } else if (strcmp(a, "-noclip") == 0) {
            g_skip_clipped = 1;
        } else if (strcmp(a, "-r") == 0 && i + 1 < argc) {
            if (!arg_int(argv[++i], 0, 60000, &v)) { fprintf(stderr, "-r: 0..60000 ms\n"); return 64; }
            g_keepalive_ms = v;
        } else if (strcmp(a, "-c") == 0 && i + 1 < argc) {
            if (!arg_int(argv[++i], 1, NUM_CHANNELS, &v)) { fprintf(stderr, "-c: 1..%d\n", NUM_CHANNELS); return 64; }
            g_chan_idx = v - 1;
        } else if (strcmp(a, "-f") == 0 && i + 1 < argc) {
            if (!arg_int(argv[++i], 3000, 6000, &v)) { fprintf(stderr, "-f: 3000..6000 MHz\n"); return 64; }
            g_custom_mhz = v;
        } else if (strcmp(a, "-sim") == 0 && i + 1 < argc) {
            g_sim_file = argv[++i];
            g_fast = 1;
            g_bw10 = 1;
            g_watch = 0;
            g_shadow = 0;   // no physical ring to DMA; the injected ring is cacheable
        } else if (strcmp(a, "-nopf") == 0) {
            g_prefetch = 0;
        } else if (strcmp(a, "-ntsc") == 0) {
            g_ntsc = 1;
        } else if (strcmp(a, "-pal") == 0) {
            g_ntsc = 0;
        } else if (strcmp(a, "-forceL") == 0 && i + 1 < argc) {
            if (!arg_dbl(argv[++i], 500.0, 1200.0, &d)) { fprintf(stderr, "-forceL: 500..1200 samples\n"); return 64; }
            g_force_L = d;
        } else if (strcmp(a, "-dumpacq") == 0 && i + 1 < argc) {
            g_dump_acq = argv[++i];
        } else if (strcmp(a, "-dumplines") == 0 && i + 1 < argc) {
            g_dump_lines = argv[++i];
        } else if (strcmp(a, "-hb") == 0 && i + 1 < argc) {
            g_hb_path = argv[++i];
        } else if (strcmp(a, "-nohb") == 0) {
            g_hb_on = 0;
        } else if (strcmp(a, "-norestore") == 0) {
            g_no_restore = 1;
        } else {
            fprintf(stderr, "%s: unknown option '%s' (see -h)\n", argv[0], a);
            return 64;
        }
    }

    if (g_shadow) { g_bw10 = 1; g_watch = 0; }
    if (g_watch) g_bw10 = 0;
    g_sub = g_bw10 ? SUB_SIZE_10 : SUB_SIZE_20;
    init_ring_geometry();
    printf("sdr_analog_live (ring 0xFAD76780, %d MHz, %s, %s, %s)\n",
           g_bw10 ? 10 : 20, g_watch ? "Watch Mode 0x41" : "scan 0x66",
           g_fast ? "FAST: integer line-locked interlaced skip-line" : "burst: streaming copy+FM, NEON render",
           g_ntsc ? "NTSC 525/59.94" : "PAL 625/50");
    signal(SIGINT, handle_sig);
    signal(SIGTERM, handle_sig);
    signal(SIGHUP, handle_sig);          // adb session died: shut down instead of dying mid-push
    pthread_t th_hb;
    int have_hb = 0;
    if (g_hb_on && g_hb_path && pthread_create(&th_hb, NULL, hb_thread, NULL) == 0) have_hb = 1;
    pin_cpu(0);
    init_pal_tables();

    int mem_fd = -1;
    const uint8_t *ring_map = NULL;
    const uint8_t *ring = NULL;
    const volatile uint32_t *ring32 = NULL;
    if (g_sim_file) {
        FILE *sf = fopen(g_sim_file, "rb");
        if (!sf) { perror(g_sim_file); return 1; }
        if (fseek(sf, 0, SEEK_END) != 0) { fclose(sf); return 1; }
        long sz = ftell(sf);
        rewind(sf);
        if (sz < 1024 || (sz & 3)) {
            fprintf(stderr, "-sim: file must be raw interleaved int16 I/Q (size %% 4 == 0)\n");
            fclose(sf);
            return 1;
        }
        g_sim_bytes = (size_t)sz;
        if (posix_memalign((void **)&g_sim_data, 64, g_sim_bytes) != 0 || !g_sim_data) {
            fclose(sf);
            fprintf(stderr, "-sim: out of memory for %ld-byte file\n", sz);
            return 1;
        }
        if (fread(g_sim_data, 1, g_sim_bytes, sf) != g_sim_bytes) {
            fclose(sf);
            fprintf(stderr, "-sim: short read\n");
            return 1;
        }
        fclose(sf);
        if (posix_memalign((void **)&g_sim_ring, 64, 3 * g_sub) != 0 || !g_sim_ring) {
            fprintf(stderr, "-sim: out of memory for ring\n");
            return 1;
        }
        memset(g_sim_ring, 0, 3 * g_sub);
        ring = g_sim_ring;
        ring32 = (const volatile uint32_t *)ring;
        printf("SIM input %s: %zu bytes = %.3f ms of 15.36 MSPS I/Q\n",
               g_sim_file, g_sim_bytes, g_sim_bytes / 4.0 / 15360.0);
        fflush(stdout);
    } else {
        mem_fd = open("/dev/mem", O_RDONLY);
        if (mem_fd < 0) {
            perror("open /dev/mem");
            return 1;
        }
        ring_map = mmap64(NULL, RING_MAP_LEN, PROT_READ, MAP_SHARED, mem_fd, (off64_t)RING_MAP_PHYS);
        if (ring_map == MAP_FAILED) {
            perror("mmap64");
            close(mem_fd);
            return 1;
        }
        ring = ring_map + g_kmod_off;
        ring32 = (const volatile uint32_t *)ring;
        if (g_kmod_want && !g_shadow) {
            g_kmod_fd = open(g_kmod_dev, O_RDONLY);
            if (g_kmod_fd >= 0) {
                const uint8_t *km = mmap(NULL, KMOD_MAP_LEN, PROT_READ, MAP_SHARED, g_kmod_fd, 0);
                if (km != MAP_FAILED) {
                    g_kmod_map = km;
                    g_kmod_ring = km + g_kmod_off;
                    printf("KMOD cached ring active: %s (chain %d, phys 0x%X)\n",
                           g_kmod_dev, g_kmod_chain, (unsigned)(RING_MAP_PHYS + g_kmod_off));
                    fflush(stdout);
                } else {
                    perror("mmap sdrring");
                    close(g_kmod_fd);
                    g_kmod_fd = -1;
                }
            }
        }
    }

    if (g_copbench) {
        bench_ring_copy(ring);
        if (ring_map) munmap((void *)ring_map, RING_MAP_LEN);
        if (mem_fd >= 0) close(mem_fd);
        return 0;
    }

    dlopen("/system/lib/libduml_osal.so", RTLD_NOW | RTLD_GLOBAL);
    void *hal_h = dlopen("/system/lib/libduml_hal.so", RTLD_NOW | RTLD_GLOBAL);
    if (!hal_h) {
        fprintf(stderr, "dlopen libduml_hal.so failed: %s\n", dlerror());
        return 2;
    }

    fn_hal_init_t         hal_init       = (fn_hal_init_t)        dlsym(hal_h, "duss_hal_initialize");
    fn_hal_dev_open_t     hal_dev_open   = (fn_hal_dev_open_t)    dlsym(hal_h, "duss_hal_device_open");
    fn_hal_dev_start_t    hal_dev_start  = (fn_hal_dev_start_t)   dlsym(hal_h, "duss_hal_device_start");
    fn_hal_disp_open_t    hal_disp_open  = (fn_hal_disp_open_t)   dlsym(hal_h, "duss_hal_display_open");
    fn_hal_disp_reset_t   hal_disp_reset = (fn_hal_disp_reset_t)  dlsym(hal_h, "duss_hal_display_reset");
    fn_hal_disp_port_en_t hal_port_en    = (fn_hal_disp_port_en_t)dlsym(hal_h, "duss_hal_display_port_enable");
    fn_hal_disp_acq_t     hal_acq_plane  = (fn_hal_disp_acq_t)    dlsym(hal_h, "duss_hal_display_aquire_plane");
    fn_hal_disp_reg_cb_t  hal_reg_cb     = (fn_hal_disp_reg_cb_t) dlsym(hal_h, "duss_hal_display_register_frame_cycle_callback");
    fn_hal_disp_blend_t   hal_blend      = (fn_hal_disp_blend_t)  dlsym(hal_h, "duss_hal_display_plane_blending_set");
    fn_hal_disp_push_t    hal_disp_push  = (fn_hal_disp_push_t)   dlsym(hal_h, "duss_hal_display_push_frame");
    fn_hal_mem_alloc_t    hal_mem_alloc  = (fn_hal_mem_alloc_t)   dlsym(hal_h, "duss_hal_mem_alloc");
    fn_hal_mem_map_t      hal_mem_map    = (fn_hal_mem_map_t)     dlsym(hal_h, "duss_hal_mem_map");
    fn_hal_mem_phys_t     hal_mem_phys   = (fn_hal_mem_phys_t)    dlsym(hal_h, "duss_hal_mem_get_phys_addr");
    fn_hal_mem_sync_t     hal_mem_sync   = (fn_hal_mem_sync_t)    dlsym(hal_h, "duss_hal_mem_sync");

    duss_hal_obj_cfg_t hal_cfg[3] = {
        { "/dev/dji_display", dlsym(hal_h, "duss_hal_attach_disp"),    dlsym(hal_h, "duss_hal_detach_disp"),    NULL },
        { "/dev/ion",         dlsym(hal_h, "duss_hal_attach_ion_mem"), dlsym(hal_h, "duss_hal_detach_ion_mem"), NULL },
        { NULL, NULL, NULL, NULL }
    };
    hal_init(hal_cfg);

    uint32_t zero_param = 0;
    void *disp_dev = NULL, *disp_handle = NULL, *ion_dev = NULL;
    if (hal_dev_open("/dev/dji_display", &zero_param, &disp_dev) != 0) {
        fprintf(stderr, "hal_dev_open display failed\n");
        return 3;
    }
    if (hal_disp_open(disp_dev, &disp_handle, 0) != 0) {
        fprintf(stderr, "hal_disp_open failed\n");
        return 3;
    }
    if (hal_disp_reset(disp_handle) != 0) {
        fprintf(stderr, "hal_disp_reset failed\n");
        return 3;
    }
    if (hal_port_en(disp_handle, 3, 1) != 0) {
        fprintf(stderr, "hal_port_en failed\n");
        return 3;
    }
    if (hal_dev_open("/dev/ion", &zero_param, &ion_dev) != 0) {
        fprintf(stderr, "hal_dev_open ion failed\n");
        return 3;
    }
    if (hal_dev_start(ion_dev, 0) != 0) {
        fprintf(stderr, "hal_dev_start ion failed\n");
        return 3;
    }

    disp_ctx_t dc;
    memset(&dc, 0, sizeof(dc));
    dc.disp_handle = disp_handle;
    dc.plane_id = 1;
    dc.mem_sync = hal_mem_sync;
    dc.disp_push = hal_disp_push;

    if (hal_acq_plane(disp_handle, 6, &dc.plane_id) != 0) {
        fprintf(stderr, "hal_acq_plane failed\n");
        return 3;
    }
    if (!(g_yuv_out && g_fast) &&
        hal_reg_cb(disp_handle, dc.plane_id, disp_pop_cb, NULL) != 0) {
        fprintf(stderr, "hal_reg_cb failed\n");
        return 3;
    }
    const int yuv_mode = g_yuv_out && g_fast;
    uint8_t blend_cfg[24];
    memset(blend_cfg, 0, sizeof(blend_cfg));
    if (yuv_mode) {
        blend_cfg[0] = 1;                     // is_enable (needed for NV12 plane visibility)
        blend_cfg[8] = 1;                     // blending_alg
    }
    blend_cfg[9] = (uint8_t)dc.plane_id;  // order
    *(uint32_t *)(blend_cfg + 16) = 0x23f;
    if (hal_blend(disp_handle, dc.plane_id, blend_cfg) != 0) {
        fprintf(stderr, "hal_blend failed\n");
        return 3;
    }

    // Allocate the full RGBA-sized ION block even for NV12: the display import
    // was only proven with that size, and 4.66 MB is what the RGBA path used.
    const uint32_t fb_bytes = (uint32_t)FB_W * FB_H * 4;
    if (hal_mem_alloc(ion_dev, &dc.mem_handle, fb_bytes, 0x400, 0, g_ion_flags) != 0) {
        fprintf(stderr, "hal_mem_alloc failed (flags=0x%x)\n", g_ion_flags);
        return 3;
    }
    void *fb_virt = NULL;
    uint32_t fb_phys = 0;
    if (hal_mem_map(dc.mem_handle, &fb_virt) != 0 || !fb_virt) {
        fprintf(stderr, "hal_mem_map failed\n");
        return 3;
    }
    hal_mem_phys(dc.mem_handle, &fb_phys);
    dc.fb = (uint32_t *)fb_virt;
    dc.yuv = NULL;

    // duss_frame_buffer layout (from dji-moonlight-shim); 0x4e2c = RGBA8888_GOGGLES_V2.
    if (yuv_mode) {
        // Black pillarbox (limited-range Y=16) and neutral chroma outside the
        // 1080-wide video window; the decoder only writes decoded rows into it.
        memset(fb_virt, 16, (size_t)FB_W * FB_H);
        memset((uint8_t *)fb_virt + (size_t)FB_W * FB_H, 128, (size_t)FB_W * FB_H / 2);
        dc.yuv = (uint8_t *)fb_virt;
        g_yplane = dc.yuv;
        fill_fb_desc_nv12(dc.fb_desc, dc.mem_handle);
    } else {
        uint32_t *p32 = (uint32_t *)fb_virt;
        size_t n32 = (size_t)FB_W * FB_H;
        for (size_t i = 0; i < n32; i++) p32[i] = 0xFF000000u;
        fill_fb_desc(dc.fb_desc, dc.mem_handle, fb_bytes);
    }
    dc.fb_b = NULL;
    dc.yuv_b = NULL;
    dc.mem_handle_b = NULL;
    dc.async = 0;
    {
        void *fb2_virt = NULL;
        if (g_async_disp &&
            hal_mem_alloc(ion_dev, &dc.mem_handle_b, fb_bytes, 0x400, 0, g_ion_flags) == 0 &&
            hal_mem_map(dc.mem_handle_b, &fb2_virt) == 0 && fb2_virt) {
            dc.fb_b = (uint32_t *)fb2_virt;
            if (yuv_mode) {
                memset(fb2_virt, 16, (size_t)FB_W * FB_H);
                memset((uint8_t *)fb2_virt + (size_t)FB_W * FB_H, 128, (size_t)FB_W * FB_H / 2);
                dc.yuv_b = (uint8_t *)fb2_virt;
                fill_fb_desc_nv12(dc.fb_desc_b, dc.mem_handle_b);
            } else {
                fill_fb_desc(dc.fb_desc_b, dc.mem_handle_b, fb_bytes);
            }
            dc.async = 1;
        } else {
            dc.mem_handle_b = NULL;
            dc.fb_b = NULL;
            dc.yuv_b = NULL;
        }
    }
    printf("DISPLAY READY plane=%d fb=%p phys=0x%08x double=%d ion_flags=0x%x\n",
           dc.plane_id, fb_virt, fb_phys, dc.async, g_ion_flags);
    fflush(stdout);

    // -shadow: a cacheable ION ring of four 60 KB subframes plus an LLI scratch
    // area. The DMAC copies each completed ring slot here; the CPU then reads
    // DDR cache instead of uncached /dev/mem (5.6 us vs 57 us per line).
    if (g_shadow) {
        uint32_t shsize = 4u * SUB_SIZE_10 + 4096u;
        void *shv = NULL; uint32_t shp = 0;
        if (hal_mem_alloc(ion_dev, &g_shadow_mem, shsize, 0x400, 0, 0x17) == 0 &&
            hal_mem_map(g_shadow_mem, &shv) == 0 && shv &&
            hal_mem_phys(g_shadow_mem, &shp) == 0 && shp) {
            g_shadow_virt = (uint8_t *)shv;
            g_shadow_phys = shp;
            g_shadow_bytes = shsize;
            g_shadow_sync = hal_mem_sync;
            g_shadow_sync_ext = (int (*)(void *, int, uint32_t, uint32_t))
                                dlsym(hal_h, "duss_hal_mem_sync_ext");
            g_shadow_sync_mem = g_shadow_mem;
            printf("SHADOW ring virt=%p phys=0x%08x size=%u cache=on\n", shv, shp, shsize);
        } else {
            fprintf(stderr, "shadow alloc failed; using direct ring\n");
            g_shadow = 0;
        }
        fflush(stdout);
    }

    float *g_fm = NULL, *g_lp = NULL;
    uint16_t *g_amp = NULL;
    uint8_t *g_chunk = NULL;
    float *g_b4 = NULL;
    size_t chunk_bytes = 0;
    int n_chunks = 0;
    // Only the burst decoder needs these (~3.3 MB). On a 154 MB device that is a fifth
    // of the free memory, and fast mode keeps its own (small) buffers in run_fast().
    if (!g_fast) {
        if (posix_memalign((void **)&g_fm, 64, sizeof(float) * DECIM_SAMPLES * BURST_MAX) != 0) g_fm = NULL;
        if (posix_memalign((void **)&g_lp, 64, sizeof(float) * DECIM_SAMPLES * BURST_MAX) != 0) g_lp = NULL;
        if (posix_memalign((void **)&g_chunk, 64, 8192) != 0) g_chunk = NULL;
        g_amp = malloc(sizeof(uint16_t) * (DECIM_SAMPLES / 8) * BURST_MAX);
        g_b4 = malloc(sizeof(float) * (DECIM_SAMPLES / 4) * BURST_MAX);
        if (!g_fm || !g_lp || !g_amp || !g_chunk || !g_b4) {
            fprintf(stderr, "alloc failed\n");
            return 4;
        }
        chunk_bytes = g_bw10 ? (FM_CHUNK_OUT * 4) : (FM_CHUNK_OUT * 8);
        n_chunks = DECIM_SAMPLES / FM_CHUNK_OUT;
    }

    memset(g_img, 0, sizeof(g_img));
    memset(g_row_valid, 0, sizeof(g_row_valid));
    memset(&g_dec, 0, sizeof(g_dec));
    g_dec.field_period_ms = 19.9975;
    g_dec.smooth_sync_h = 0.77f;
    g_dec.last_ch = g_chan_idx;
    g_dec.t_win = now_ms();

    pthread_t th_rf, th_in, th_sim;
    int have_rf = 0, have_sim = 0;
    g_t_fpswin = now_ms();
    if (g_sim_file) {
        have_sim = (pthread_create(&th_sim, NULL, sim_ring_thread, NULL) == 0);
        if (!have_sim) { fprintf(stderr, "-sim: thread create failed\n"); return 4; }
    } else {
        have_rf = (pthread_create(&th_rf, NULL, rf_tuner_thread, NULL) == 0);
    }
    pthread_create(&th_in, NULL, input_thread, NULL);

    double t_app_start = now_ms();
    double t_last_strong_rms = t_app_start;
    double t_stat_win = t_app_start;
    int total_caps = 0, accepted = 0, chained = 0, burst_breaks = 0, bursts = 0, lag_stops = 0;
    int stale_drops = 0, agc_drops = 0, lowgain_drops = 0, clipped_snaps = 0;
    int stall_timeouts = 0;
    double stall_ms_win = 0.0, stall_ms_total = 0.0;
    double sum_cap_ms = 0.0, sum_wait_ms = 0.0, sum_burstwait_ms = 0.0;
    float rms_seen_max = 0.0f;
    int segments = 0;
    double t_snap[BURST_MAX];
    int ok_flag[BURST_MAX], clip_flag[BURST_MAX], chan_of[BURST_MAX];

    if (g_fast) {
        if (dc.async && !g_blitbench) {
            pthread_mutex_init(&dc.mu, NULL);
            pthread_cond_init(&dc.cv_work, NULL);
            dc.pending = dc.quit = 0;
            if (pthread_create(&dc.th_push, NULL, display_push_thread, &dc) != 0) {
                fprintf(stderr, "push thread failed; using synchronous display\n");
                dc.async = 0;
            } else {
                printf("DISPLAY async push thread started\n");
                fflush(stdout);
            }
        }
        if (g_blitbench) run_blitbench(&dc); else
        run_fast(&dc, ring, ring32, max_sec, dump_ppm);
        g_quit = 1;
        if (dc.async) {
            pthread_mutex_lock(&dc.mu);
            dc.quit = 1;
            pthread_cond_broadcast(&dc.cv_work);
            pthread_mutex_unlock(&dc.mu);
            pthread_join(dc.th_push, NULL);
            dc.async = 0;
        }
    } else {
    while (!g_quit) {
        maybe_display(&dc);
        double now = now_ms();
        if (max_sec > 0 && (now - t_app_start) >= max_sec * 1000.0) {
            break;
        }
        if (now - t_stat_win >= 1000.0) {
            g_rx_pct = (int)(100.0 * (1.0 - stall_ms_win / (now - t_stat_win)) + 0.5);
            stall_ms_win = 0.0;
            t_stat_win = now;
        }

        fresh_t fr;
        int q = wait_fresh_sub(ring32, 12.0, &fr);
        if (q < 0) {
            stall_timeouts++;
            double el = now_ms() - now;
            stall_ms_win += el;
            stall_ms_total += el;
            continue;
        }
        sum_wait_ms += now_ms() - now;
        g_last_cycle_tick = (uint32_t)fr.t_b;
        bursts++;

        // Subframe q is complete when its last word and the first word of q+1 changed;
        // it was not lapped if q's first word is unchanged after copy+FM.
        const double t_p = 0.5 * (fr.t_a + (fr.t_b - 1.0));
        uint32_t st_old[3], en_old[3];
        {
            int p1 = (q + 1) % 3, p2 = (q + 2) % 3;
            st_old[q] = fr.v_cur;    en_old[q] = 0;
            st_old[p1] = 0;          en_old[p1] = fr.end_next;
            st_old[p2] = fr.v_next2; en_old[p2] = fr.end_next2;
        }
        int n_cp = 0;
        int no_signal = 0;
        fmst_t fst;
        memset(&fst, 0, sizeof(fst));
        for (int j = 0; j < g_burst && !g_quit; j++) {
            int qn = (q + 1) % 3;
            double t_done = t_p + (double)(j + 1) * 1.0;
            if (j > 0) {
                int ok = 0;
                double tw0 = now_ms();
                for (;;) {
                    if (ring32[SUB_END_W[q]] != en_old[q] && ring32[SUB_START_W[qn]] != st_old[qn]) { ok = 1; break; }
                    if (now_ms() > t_done + 0.30) break;
                }
                sum_burstwait_ms += now_ms() - tw0;
                if (!ok) { burst_breaks++; break; }
                if (now_ms() - t_done > g_lag_max) { lag_stops++; break; }
            }
            uint32_t v_q = ring32[SUB_START_W[q]];
            double t_c0 = now_ms();
            const uint8_t *src = ring + (size_t)q * g_sub;
            float *fmo = g_fm + (size_t)j * DECIM_SAMPLES;
            uint16_t *ampo = g_amp + (size_t)j * (DECIM_SAMPLES / 8);
            uint32_t w_first = 0, w_last = 0;
            for (int c = 0; c < n_chunks; c++) {
                double tq0 = now_ms();
                vldm_copy(g_chunk, src + (size_t)c * chunk_bytes, chunk_bytes);
                double tq1 = now_ms();
                g_prof_copy += tq1 - tq0;
                if (c == 0) w_first = ((const uint32_t *)g_chunk)[0];
                if (c == n_chunks - 1) w_last = ((const uint32_t *)g_chunk)[chunk_bytes / 4 - 1];
                if (g_bw10) {
                    fm_chunk_1x((const int16_t *)g_chunk, fmo + c * FM_CHUNK_OUT, ampo + c * (FM_CHUNK_OUT / 8), FM_CHUNK_OUT, &fst);
                } else {
                    fm_chunk_2x((const int16_t *)g_chunk, fmo + c * FM_CHUNK_OUT, ampo + c * (FM_CHUNK_OUT / 8), FM_CHUNK_OUT, &fst);
                }
                g_prof_fm += now_ms() - tq1;
            }
            double t_cp = now_ms();
            sum_cap_ms += t_cp - t_c0;
            total_caps++;
            if (ring32[SUB_START_W[q]] != v_q) {
                stale_drops++;
                break;
            }
            st_old[q] = w_first;
            en_old[q] = w_last;
            t_snap[j] = t_p + (double)j * 1.0;
            g_last_cycle_tick = (uint32_t)t_done;
            if (j > 0) chained++;
            n_cp = j + 1;
            ok_flag[j] = 0;

            // mean(|I|+|Q|) ~= 1.27 x rms
            float rms_min = 1e9f, rms_max = 0.0f, rms_avg = 0.0f;
            const int blk = (DECIM_SAMPLES / 8) / 8;
            for (int b = 0; b < 8; b++) {
                uint32_t s = 0;
                const uint16_t *a = ampo + b * blk;
                for (int k = 0; k < blk; k++) s += a[k];
                float br = (float)s * (1.0f / (1.2732f * (float)blk));
                if (br < rms_min) rms_min = br;
                if (br > rms_max) rms_max = br;
                rms_avg += br;
            }
            rms_avg *= (1.0f / 8.0f);
            g_last_rms = rms_avg;
            if (rms_max > rms_seen_max) rms_seen_max = rms_max;

            int is_clipped = (rms_max > g_clip_rms);
            int accept = 1;
            if (rms_avg < 20.0f) {
                no_signal = 1;
                break;
            } else if (rms_min < rms_max * 0.45f) {
                agc_drops++;
                accept = 0;
            } else {
                int is_low_gain = (rms_avg < 45.0f);
                if (!is_low_gain) {
                    t_last_strong_rms = t_done;
                } else if (!g_accept_low_gain && g_vsync_locked && (t_done - t_last_strong_rms) < 300.0) {
                    lowgain_drops++;
                    accept = 0;
                }
                if (accept && is_clipped) {
                    clipped_snaps++;
                    if (g_skip_clipped) accept = 0;
                }
            }
            if (accept) {
                clip_flag[j] = is_clipped;
                chan_of[j] = g_chan_idx;
                ok_flag[j] = 1;
            }
            q = qn;
        }

        for (int j0 = 0; j0 < n_cp; ) {
            if (!ok_flag[j0]) { j0++; continue; }
            int j1 = j0 + 1;
            while (j1 < n_cp && ok_flag[j1] && clip_flag[j1] == clip_flag[j0]) j1++;
            int nseg = (j1 - j0) * DECIM_SAMPLES;
            const float *fm = g_fm + (size_t)j0 * DECIM_SAMPLES;
            float *lp = g_lp + (size_t)j0 * (DECIM_SAMPLES / 4);
            double tl0 = now_ms();
            box_lp4(fm, lp, g_b4, nseg);
            g_prof_lp += now_ms() - tl0;
            decode_seg(&g_dec, fm, lp, g_amp + (size_t)j0 * (DECIM_SAMPLES / 8), nseg, t_snap[j0],
                       clip_flag[j0], chan_of[j0]);
            accepted += j1 - j0;
            segments++;
            j0 = j1;
        }
        if (no_signal) usleep(2000);
    }

    struct timespec cpu_main;
    clock_gettime(CLOCK_THREAD_CPUTIME_ID, &cpu_main);
    g_quit = 1;

    if (dump_ppm) {
        save_preview_ppm(dump_ppm);
    }

    double run_ms = now_ms() - t_app_start;
    double main_cpu_ms = cpu_main.tv_sec * 1000.0 + cpu_main.tv_nsec * 1e-6;
    printf("EXIT caps=%d accepted=%d bursts=%d chained=%d lag_stops=%d burst_breaks=%d stale=%d agc_step=%d lowgain=%d clipped=%d\n",
           total_caps, accepted, bursts, chained, lag_stops, burst_breaks, stale_drops,
           agc_drops, lowgain_drops, clipped_snaps);
    printf("DEC lines=%ld lps_avg=%.0f segments=%d vsync=%d relock=%d period=%.4fms signal_decoded=%.1f%%\n",
           g_dec.total_lines, g_dec.total_lines * 1000.0 / run_ms, segments,
           g_dec.vsync_hits, g_dec.vsync_relocks, g_dec.field_period_ms, 100.0 * accepted / run_ms);
    printf("CPU main=%.0f%% display=%.0f%% | per burst: anchor_wait=%.2f ms | in-burst wait %.2f ms/sub | blit %.2f ms/frame\n",
           100.0 * main_cpu_ms / run_ms, 100.0 * g_disp_cpu_ms / run_ms,
           sum_wait_ms / (bursts ? bursts : 1), sum_burstwait_ms / (chained ? chained : 1),
           g_blit_ms_sum / (g_blit_n ? g_blit_n : 1));
    printf("RX stall_timeouts=%d stall=%.1f%% retunes=%d run=%.1fs bw=%dMHz mode=%s off=%+dMHz rms_max_seen=%.0f\n",
           stall_timeouts, 100.0 * stall_ms_total / run_ms, g_retunes, run_ms / 1000.0,
           g_bw10 ? 10 : 20, g_watch ? "watch" : "scan", g_freq_off, rms_seen_max);
    printf("LINE_FRAC_HIST(1/8 line bins) %d %d %d %d %d %d %d %d\n",
           g_dec.frac_hist[0], g_dec.frac_hist[1], g_dec.frac_hist[2], g_dec.frac_hist[3],
           g_dec.frac_hist[4], g_dec.frac_hist[5], g_dec.frac_hist[6], g_dec.frac_hist[7]);
    printf("AVG_MS cap(copy+fm)=%.2f/sub dec=%.2f/sub (fps=%.1f lps=%d rms=%.0f)\n",
           sum_cap_ms / (total_caps ? total_caps : 1),
           g_dec.sum_dec_ms / (accepted ? accepted : 1),
           g_fps_disp, g_lps_disp, g_last_rms);

    {
        double nc = total_caps ? total_caps : 1, na = accepted ? accepted : 1;
        printf("PROF per sub: copy=%.3f fm=%.3f | lp=%.3f dec_sync=%.3f dec_lines=%.3f (%.1f us/line) | per frame: blit=%.2f sync=%.2f push=%.2f ms\n",
               g_prof_copy / nc, g_prof_fm / nc, g_prof_lp / na, g_prof_dsync / na, g_prof_dlines / na,
               1000.0 * g_prof_dlines / (g_prof_nlines ? g_prof_nlines : 1),
               g_blit_ms_sum / (g_blit_n ? g_blit_n : 1), g_sync_ms_sum / (g_blit_n ? g_blit_n : 1),
               g_push_ms_sum / (g_blit_n ? g_blit_n : 1));
    }
    }
    if (have_rf) pthread_join(th_rf, NULL);
    if (have_sim) pthread_join(th_sim, NULL);
    pthread_join(th_in, NULL);
    if (have_hb) pthread_join(th_hb, NULL);
    send_watch_exit();

    fb_blank(&dc);
    if (!g_no_sync) dc.mem_sync(dc.mem_handle, 1);
    dc.disp_push(dc.disp_handle, dc.plane_id, dc.fb_desc);

    free(g_fm);
    free(g_lp);
    free(g_amp);
    free(g_chunk);
    free(g_b4);
    if (g_sim_file) {
        free(g_sim_ring);
        free(g_sim_data);
    } else {
        if (g_kmod_map) munmap((void *)g_kmod_map, KMOD_MAP_LEN);
        if (g_kmod_fd >= 0) close(g_kmod_fd);
        munmap((void *)ring_map, RING_MAP_LEN);
        close(mem_fd);
    }
    return 0;
}
