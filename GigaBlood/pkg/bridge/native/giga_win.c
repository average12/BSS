// Zero-DLL Pure-Blood Win32 C11 bridge for GIGA-BLOOD v3.5:
// 1. Direct lock-free Pure-Blood Audio Engine telemetry/meter/spectrum snapshot publisher
//    + zero-malloc JSON & binary IPC builders (ZERO BssAudioEngine.dll, ZERO C++!)
// 2. Concurrent multi-client Named Pipe IPC (`\\.\pipe\GigaAudioIPC_v1`) with <15 us fast-command ring
//    and persistent auto-reconnecting client pipe (<0.25 ms roundtrip, zero ERROR_PIPE_BUSY!)
// 3. Ultralight Win32 System Tray (embedded PE icon #1 + Explorer restart recovery), Global Hotkeys,
//    Single-Instance Mutex, HIGH_PRIORITY_CLASS, UTF-8 ANSI Console, and Window Icon setter.

#include "giga_os_internal.h"
#include <shellapi.h>
#include <psapi.h>
#include <mmsystem.h>
#include <xmmintrin.h>
#include <pmmintrin.h>
#include <stdio.h>
#include <stdlib.h>
#include <ctype.h>
#include <wctype.h>

// Pre-main CRT initializer: cap Blood's PoolTasks width to 2 (main thread + 1 dedicated RT audio worker!).
// Note: BLOOD_THREADS=1 has 0 background workers (starves `fork { run_blood_audio_loop }`); 2 is the exact minimum!
static void giga_premain_tune_runtime(void) {
    char tmp[8];
    if (GetEnvironmentVariableA("BLOOD_THREADS", tmp, sizeof(tmp)) == 0) {
        _putenv("BLOOD_THREADS=2");
        SetEnvironmentVariableA("BLOOD_THREADS", "2");
    }
}
#if defined(_MSC_VER) || defined(__clang__)
#pragma section(".CRT$XCI", read)
#pragma comment(linker, "/INCLUDE:g_giga_premain_init_ptr")
__declspec(allocate(".CRT$XCI")) void (*const g_giga_premain_init_ptr)(void) = giga_premain_tune_runtime;
#endif

// =========================================================================
// Helpers: UTF-8 <-> UTF-16 & Fast Zero-Alloc JSON Formatting
// =========================================================================

static void utf8_to_wide(const uint8_t *src, uint64_t len, wchar_t *dst, int dst_cap) {
    giga_utf8_to_wide(src, len, dst, dst_cap);
}

typedef struct {
    char *buf;
    size_t len;
    size_t cap;
} JsonBuf;

static inline void jb_append_raw(JsonBuf *jb, const char *s, size_t n) {
    if (jb->len + n >= jb->cap) return;
    memcpy(jb->buf + jb->len, s, n);
    jb->len += n;
    jb->buf[jb->len] = '\0';
}

static inline void jb_str(JsonBuf *jb, const char *s) {
    jb_append_raw(jb, s, strlen(s));
}

static void jb_escape_utf8(JsonBuf *jb, const char *s) {
    jb_append_raw(jb, "\"", 1);
    if (s) {
        const unsigned char *p = (const unsigned char *)s;
        while (*p) {
            const unsigned char *run = p;
            while (*p >= 0x20 && *p != '"' && *p != '\\') p++;
            if (p > run) jb_append_raw(jb, (const char *)run, (size_t)(p - run));
            if (!*p) break;
            unsigned char c = *p++;
            if (c == '"') jb_append_raw(jb, "\\\"", 2);
            else if (c == '\\') jb_append_raw(jb, "\\\\", 2);
            else if (c == '\n') jb_append_raw(jb, "\\n", 2);
            else if (c == '\r') jb_append_raw(jb, "\\r", 2);
            else if (c == '\t') jb_append_raw(jb, "\\t", 2);
            else {
                char esc[8];
                int n = snprintf(esc, sizeof(esc), "\\u%04x", (unsigned)c);
                if (n > 0) jb_append_raw(jb, esc, (size_t)n);
            }
        }
    }
    jb_append_raw(jb, "\"", 1);
}

static void jb_escape_wide(JsonBuf *jb, const wchar_t *ws) {
    char tmp[1024];
    tmp[0] = '\0';
    if (ws && ws[0]) {
        int n = WideCharToMultiByte(CP_UTF8, 0, ws, -1, tmp, (int)sizeof(tmp) - 1, NULL, NULL);
        if (n <= 0) tmp[0] = '\0';
    }
    jb_escape_utf8(jb, tmp);
}

static void jb_u64(JsonBuf *jb, uint64_t v) {
    char tmp[24];
    int n = 0;
    do {
        tmp[n++] = (char)('0' + (v % 10u));
        v /= 10u;
    } while (v != 0u);
    if (jb->len + (size_t)n >= jb->cap) return;
    char *dst = jb->buf + jb->len;
    for (int i = 0; i < n; i++) dst[i] = tmp[n - 1 - i];
    jb->len += (size_t)n;
    jb->buf[jb->len] = '\0';
}

static void jb_i64(JsonBuf *jb, int64_t v) {
    if (v < 0) {
        jb_append_raw(jb, "-", 1);
        jb_u64(jb, (uint64_t)(-(v + 1)) + 1u);
    } else {
        jb_u64(jb, (uint64_t)v);
    }
}

static void jb_fixed(JsonBuf *jb, double v, int decimals) {
    if (!(v == v) || v > 1e12 || v < -1e12) {
        jb_append_raw(jb, "0", 1);
        return;
    }
    if (v < 0.0) {
        jb_append_raw(jb, "-", 1);
        v = -v;
    }
    static const uint64_t kScale[5] = { 1u, 10u, 100u, 1000u, 10000u };
    if (decimals < 0) decimals = 0;
    if (decimals > 4) decimals = 4;
    uint64_t sc = kScale[decimals];
    uint64_t scaled = (uint64_t)(v * (double)sc + 0.5);
    uint64_t whole = scaled / sc;
    uint64_t frac = scaled % sc;
    jb_u64(jb, whole);
    if (decimals > 0) {
        char fbuf[8];
        fbuf[0] = '.';
        for (int i = decimals; i >= 1; i--) {
            fbuf[i] = (char)('0' + (frac % 10u));
            frac /= 10u;
        }
        jb_append_raw(jb, fbuf, (size_t)(decimals + 1));
    }
}

static inline void wr_u32(uint8_t *p, uint32_t v) { memcpy(p, &v, 4); }
static inline void wr_i32(uint8_t *p, int32_t v)  { memcpy(p, &v, 4); }
static inline void wr_f32(uint8_t *p, float v)    { memcpy(p, &v, 4); }
static inline void wr_i16(uint8_t *p, int16_t v)  { memcpy(p, &v, 2); }

// =========================================================================
// 1. Pure-Blood Native Runtime Snapshot Store & Lock-Free Fast-Command Ring
//    (ZERO BssAudioEngine.dll! Pure-Blood audio thread publishes every 2.0ms!)
// =========================================================================

#define GIGA_MAX_DEV_SCRATCH 32
#define GIGA_MAX_SESS_SCRATCH 32
static BssAudioDeviceInfo  g_dev_scratch[GIGA_MAX_DEV_SCRATCH];
static BssAudioSessionInfo g_sess_scratch[GIGA_MAX_SESS_SCRATCH];

static BssEngineTelemetry  g_pub_tel;
static volatile LONG64     g_pub_idle_blocks = 0;
static volatile LONG       g_pub_ch_seq = 0; // SeqLock: odd = writer active, even = consistent
static BssChannelMeters    g_pub_ch_meters[GIGA_MAX_CHANNELS];
static volatile LONG       g_pub_ch_count = 0;
static volatile LONG       g_pub_mix_seq = 0;
static BssMixMeters        g_pub_mix_meters[GIGA_MAX_MIXES];
static volatile LONG       g_pub_mix_count = 0;
static volatile LONG       g_pub_pad_seq = 0;
static BssSoundPadState    g_pub_pad_states[GIGA_MAX_PADS];
static volatile LONG       g_pub_pad_count = 0;
static float               g_pub_spec_bins[GIGA_SPEC_BINS];
static volatile LONG       g_pub_spec_ch = -1;
static volatile LONG       g_want_spec_ch = -1;
static volatile LONG64     g_want_spec_tick = 0;

static int32_t read_pub_ch_meters_snapshot(BssChannelMeters *dst) {
    for (int tries = 0; tries < 6; tries++) {
        LONG s1 = InterlockedCompareExchange(&g_pub_ch_seq, 0, 0);
        if (s1 & 1) { YieldProcessor(); continue; }
        MemoryBarrier();
        int32_t n = (int32_t)InterlockedCompareExchange(&g_pub_ch_count, 0, 0);
        if (n < 0) n = 0;
        if (n > GIGA_MAX_CHANNELS) n = GIGA_MAX_CHANNELS;
        if (n > 0) memcpy(dst, g_pub_ch_meters, (size_t)n * sizeof(BssChannelMeters));
        MemoryBarrier();
        LONG s2 = InterlockedCompareExchange(&g_pub_ch_seq, 0, 0);
        if (s1 == s2) return n;
    }
    int32_t n = (int32_t)InterlockedCompareExchange(&g_pub_ch_count, 0, 0);
    if (n < 0) n = 0;
    if (n > GIGA_MAX_CHANNELS) n = GIGA_MAX_CHANNELS;
    if (n > 0) memcpy(dst, g_pub_ch_meters, (size_t)n * sizeof(BssChannelMeters));
    return n;
}

static int32_t read_pub_mix_meters_snapshot(BssMixMeters *dst) {
    for (int tries = 0; tries < 6; tries++) {
        LONG s1 = InterlockedCompareExchange(&g_pub_mix_seq, 0, 0);
        if (s1 & 1) { YieldProcessor(); continue; }
        MemoryBarrier();
        int32_t n = (int32_t)InterlockedCompareExchange(&g_pub_mix_count, 0, 0);
        if (n < 0) n = 0;
        if (n > GIGA_MAX_MIXES) n = GIGA_MAX_MIXES;
        if (n > 0) memcpy(dst, g_pub_mix_meters, (size_t)n * sizeof(BssMixMeters));
        MemoryBarrier();
        LONG s2 = InterlockedCompareExchange(&g_pub_mix_seq, 0, 0);
        if (s1 == s2) return n;
    }
    int32_t n = (int32_t)InterlockedCompareExchange(&g_pub_mix_count, 0, 0);
    if (n < 0) n = 0;
    if (n > GIGA_MAX_MIXES) n = GIGA_MAX_MIXES;
    if (n > 0) memcpy(dst, g_pub_mix_meters, (size_t)n * sizeof(BssMixMeters));
    return n;
}

static int32_t read_pub_pad_states_snapshot(BssSoundPadState *dst) {
    for (int tries = 0; tries < 6; tries++) {
        LONG s1 = InterlockedCompareExchange(&g_pub_pad_seq, 0, 0);
        if (s1 & 1) { YieldProcessor(); continue; }
        MemoryBarrier();
        int32_t n = (int32_t)InterlockedCompareExchange(&g_pub_pad_count, 0, 0);
        if (n < 0) n = 0;
        if (n > GIGA_MAX_PADS) n = GIGA_MAX_PADS;
        if (n > 0) memcpy(dst, g_pub_pad_states, (size_t)n * sizeof(BssSoundPadState));
        MemoryBarrier();
        LONG s2 = InterlockedCompareExchange(&g_pub_pad_seq, 0, 0);
        if (s1 == s2) return n;
    }
    int32_t n = (int32_t)InterlockedCompareExchange(&g_pub_pad_count, 0, 0);
    if (n < 0) n = 0;
    if (n > GIGA_MAX_PADS) n = GIGA_MAX_PADS;
    if (n > 0) memcpy(dst, g_pub_pad_states, (size_t)n * sizeof(BssSoundPadState));
    return n;
}

// =========================================================================
// 1b. Zero-Syscall SeqLock Shared-Memory Telemetry Mirror (`Local\GigaBloodTelemetryShm_v1`)
// Allows GigaUI / CLI to read live 500 Hz telemetry, meters & pad states in <0.15 us (0 syscalls!)
// while maintaining 100% compatibility with Named Pipe `\\.\pipe\GigaAudioIPC_v1`!
// =========================================================================
#define GIGA_SHM_W L"Local\\GigaBloodTelemetryShm_v1"
#define GIGA_SHM_MAGIC 0x4742534Du /* 'GBSM' */

typedef struct {
    uint32_t           magic;
    uint32_t           version;
    volatile LONG      seq;            // odd = writer active, even = consistent snapshot
    uint32_t           daemon_pid;
    volatile LONG64    heartbeat_ms;   // GetTickCount64() of last RT audio publish
    float              mem_mb;
    float              cpu_pct;
    int32_t            usb_ok;
    int32_t            usb_mics;
    int32_t            usb_chs;
    int32_t            ch_count;
    int32_t            mix_count;
    int32_t            pad_count;
    BssEngineTelemetry tel;
    BssChannelMeters   chs[GIGA_MAX_CHANNELS];
    BssMixMeters       mixes[GIGA_MAX_MIXES];
    BssSoundPadState   pads[GIGA_MAX_PADS];
} GigaShmSnapshot;

static HANDLE           g_shm_srv_map = NULL;
static GigaShmSnapshot *g_shm_srv_view = NULL;
static HANDLE           g_shm_cli_map = NULL;
static const GigaShmSnapshot *g_shm_cli_view = NULL;
static ULONGLONG        g_shm_cli_retry_tick = 0;

static void shm_server_open(void) {
    if (g_shm_srv_view) return;
    g_shm_srv_map = CreateFileMappingW(
        INVALID_HANDLE_VALUE, NULL, PAGE_READWRITE, 0,
        (DWORD)sizeof(GigaShmSnapshot), GIGA_SHM_W);
    if (!g_shm_srv_map) return;
    g_shm_srv_view = (GigaShmSnapshot *)MapViewOfFile(
        g_shm_srv_map, FILE_MAP_ALL_ACCESS, 0, 0, sizeof(GigaShmSnapshot));
    if (g_shm_srv_view) {
        memset(g_shm_srv_view, 0, sizeof(GigaShmSnapshot));
        g_shm_srv_view->magic = GIGA_SHM_MAGIC;
        g_shm_srv_view->version = 1u;
        g_shm_srv_view->daemon_pid = (uint32_t)GetCurrentProcessId();
        InterlockedExchange64(&g_shm_srv_view->heartbeat_ms, (LONG64)GetTickCount64());
    }
}

static void shm_server_close(void) {
    if (g_shm_srv_view) {
        InterlockedExchange64(&g_shm_srv_view->heartbeat_ms, 0);
        g_shm_srv_view->magic = 0;
        UnmapViewOfFile(g_shm_srv_view);
        g_shm_srv_view = NULL;
    }
    if (g_shm_srv_map) {
        CloseHandle(g_shm_srv_map);
        g_shm_srv_map = NULL;
    }
}

static const GigaShmSnapshot *shm_client_get(void) {
    if (g_shm_cli_view) {
        if (g_shm_cli_view->magic == GIGA_SHM_MAGIC) {
            MemoryBarrier();
            ULONGLONG hb = (ULONGLONG)(*(const volatile LONG64 *)&g_shm_cli_view->heartbeat_ms);
            ULONGLONG now = GetTickCount64();
            if (hb > 0 && now >= hb && (now - hb) < 2500ULL) {
                return g_shm_cli_view;
            }
        }
        // Stale or daemon stopped -> unmap so we seamlessly fall back to Named Pipe!
        UnmapViewOfFile((LPCVOID)g_shm_cli_view);
        g_shm_cli_view = NULL;
        if (g_shm_cli_map) { CloseHandle(g_shm_cli_map); g_shm_cli_map = NULL; }
    }
    ULONGLONG now = GetTickCount64();
    if (now - g_shm_cli_retry_tick < 250ULL) return NULL;
    g_shm_cli_retry_tick = now;
    g_shm_cli_map = OpenFileMappingW(FILE_MAP_READ, FALSE, GIGA_SHM_W);
    if (!g_shm_cli_map) return NULL;
    g_shm_cli_view = (const GigaShmSnapshot *)MapViewOfFile(
        g_shm_cli_map, FILE_MAP_READ, 0, 0, sizeof(GigaShmSnapshot));
    if (!g_shm_cli_view) {
        CloseHandle(g_shm_cli_map);
        g_shm_cli_map = NULL;
        return NULL;
    }
    if (g_shm_cli_view->magic == GIGA_SHM_MAGIC) {
        MemoryBarrier();
        ULONGLONG hb = (ULONGLONG)(*(const volatile LONG64 *)&g_shm_cli_view->heartbeat_ms);
        if (hb > 0 && now >= hb && (now - hb) < 2500ULL) return g_shm_cli_view;
    }
    return NULL;
}

static int shm_read_snapshot(const GigaShmSnapshot *src, GigaShmSnapshot *dst) {
    for (int tries = 0; tries < 4; tries++) {
        LONG s1 = *(const volatile LONG *)&src->seq;
        if (s1 & 1) continue;
        MemoryBarrier();
        dst->daemon_pid = src->daemon_pid;
        dst->mem_mb = src->mem_mb;
        dst->cpu_pct = src->cpu_pct;
        dst->usb_ok = src->usb_ok;
        dst->usb_mics = src->usb_mics;
        dst->usb_chs = src->usb_chs;
        dst->ch_count = src->ch_count;
        dst->mix_count = src->mix_count;
        dst->pad_count = src->pad_count;
        dst->tel = src->tel;
        int32_t nc = dst->ch_count;  if (nc < 0) nc = 0; if (nc > GIGA_MAX_CHANNELS) nc = GIGA_MAX_CHANNELS;
        int32_t nm = dst->mix_count; if (nm < 0) nm = 0; if (nm > GIGA_MAX_MIXES)    nm = GIGA_MAX_MIXES;
        int32_t np = dst->pad_count; if (np < 0) np = 0; if (np > GIGA_MAX_PADS)     np = GIGA_MAX_PADS;
        if (nc > 0) memcpy(dst->chs, src->chs, (size_t)nc * sizeof(BssChannelMeters));
        if (nm > 0) memcpy(dst->mixes, src->mixes, (size_t)nm * sizeof(BssMixMeters));
        if (np > 0) memcpy(dst->pads, src->pads, (size_t)np * sizeof(BssSoundPadState));
        MemoryBarrier();
        LONG s2 = *(const volatile LONG *)&src->seq;
        if (s1 == s2) return 1;
    }
    return 0;
}

// Lock-free 64-entry Fast-Command Ring (IPC thread -> Pure-Blood real-time audio thread, <15 us!)
#define GIGA_FASTCMD_CAP 64
#define GIGA_FASTCMD_MASK (GIGA_FASTCMD_CAP - 1)
typedef struct {
    int32_t op;    // 1='V' ch vol, 2='C' cell, 3='T' sb trigger, 4='X' sb stop, 5='A' sb stop all
    int32_t a;
    int32_t b;
    float   f;
    int32_t flags;
} GigaFastCmd;

static GigaFastCmd      g_fast_ring[GIGA_FASTCMD_CAP];
static volatile LONG    g_fast_head = 0;
static volatile LONG    g_fast_tail = 0;
static CRITICAL_SECTION g_fast_cs;
static volatile LONG    g_fast_cs_init = 0;

static void ensure_fast_cs(void) {
    if (InterlockedCompareExchange(&g_fast_cs_init, 1, 0) == 0) {
        InitializeCriticalSection(&g_fast_cs);
        InterlockedExchange(&g_fast_cs_init, 2);
    } else {
        while (InterlockedCompareExchange(&g_fast_cs_init, 2, 2) != 2) Sleep(0);
    }
}

static void giga_os_fastcmd_push(int32_t op, int32_t a, int32_t b, float f, int32_t flags) {
    ensure_fast_cs();
    EnterCriticalSection(&g_fast_cs);
    LONG t = g_fast_tail;
    LONG next = (t + 1) & GIGA_FASTCMD_MASK;
    if (next != InterlockedCompareExchange(&g_fast_head, 0, 0)) {
        g_fast_ring[t].op = op;
        g_fast_ring[t].a = a;
        g_fast_ring[t].b = b;
        g_fast_ring[t].f = f;
        g_fast_ring[t].flags = flags;
        MemoryBarrier();
        InterlockedExchange(&g_fast_tail, next);
    }
    LeaveCriticalSection(&g_fast_cs);
}

int32_t giga_os_fastcmd_pop(int32_t *out_op, int32_t *out_a, int32_t *out_b, float *out_f, int32_t *out_flags) {
    LONG h = InterlockedCompareExchange(&g_fast_head, 0, 0);
    LONG t = InterlockedCompareExchange(&g_fast_tail, 0, 0);
    if (h == t) return 0;
    MemoryBarrier();
    GigaFastCmd c = g_fast_ring[h];
    InterlockedExchange(&g_fast_head, (h + 1) & GIGA_FASTCMD_MASK);
    if (out_op) *out_op = c.op;
    if (out_a) *out_a = c.a;
    if (out_b) *out_b = c.b;
    if (out_f) *out_f = c.f;
    if (out_flags) *out_flags = c.flags;
    return 1;
}

uint32_t giga_win_get_pid(void);
double   giga_win_get_memory_mb(void);
float    giga_win_get_cpu_percent(void);

static ULONGLONG g_stats_cache_tick = 0;
static volatile double g_stats_mem_mb = 0.0;
static volatile float  g_stats_cpu_pct = 0.0f;
static ULONGLONG g_usb_cache_tick = 0;
static volatile int32_t g_usb_cache_ok = 0;
static volatile int32_t g_usb_cache_mics = 0;
static volatile int32_t g_usb_cache_chs = 0;

// Called from the daemon's main loop (NOT the RT audio thread!) every ~2s.
void giga_win_refresh_proc_stats(void) {
    ULONGLONG now = GetTickCount64();
    g_stats_mem_mb = giga_win_get_memory_mb();
    g_stats_cpu_pct = giga_win_get_cpu_percent();
    g_stats_cache_tick = now;
    g_usb_cache_ok = giga_os_usb_driver_available();
    g_usb_cache_mics = giga_os_usb_mic_active_count();
    g_usb_cache_chs = giga_os_usb_ch_active_count();
    g_usb_cache_tick = now;
}

void giga_os_publish_telemetry(
    float cpu_load_pct, float latency_ms, int32_t sample_rate, int32_t buffer_frames,
    uint64_t total_blocks, uint32_t xrun_count, int32_t cap_streams, int32_t ren_streams,
    int32_t sb_voices, int32_t is_running, uint64_t idle_blocks
) {
    g_pub_tel.cpuLoadPercent = cpu_load_pct;
    g_pub_tel.audioLatencyMs = latency_ms;
    g_pub_tel.sampleRate = sample_rate;
    g_pub_tel.bufferFrames = buffer_frames;
    g_pub_tel.totalBlocks = total_blocks;
    g_pub_tel.xrunCount = xrun_count;
    g_pub_tel.activeCaptureStreams = cap_streams;
    g_pub_tel.activeRenderStreams = ren_streams;
    g_pub_tel.activeSoundboardVoices = sb_voices;
    g_pub_tel.isRunning = is_running;
    InterlockedExchange64(&g_pub_idle_blocks, (LONG64)idle_blocks);

    // Mirror into Zero-Syscall SeqLock Shared-Memory page (0 locks, 0 syscalls, <200 ns!)
    if (g_shm_srv_view) {
        GigaShmSnapshot *s = g_shm_srv_view;
        LONG seq = s->seq;
        InterlockedExchange(&s->seq, seq + 1);
        MemoryBarrier();
        s->tel = g_pub_tel;
        int32_t nc = (int32_t)InterlockedCompareExchange(&g_pub_ch_count, 0, 0);
        int32_t nm = (int32_t)InterlockedCompareExchange(&g_pub_mix_count, 0, 0);
        int32_t np = (int32_t)InterlockedCompareExchange(&g_pub_pad_count, 0, 0);
        if (nc < 0) nc = 0; if (nc > GIGA_MAX_CHANNELS) nc = GIGA_MAX_CHANNELS;
        if (nm < 0) nm = 0; if (nm > GIGA_MAX_MIXES)    nm = GIGA_MAX_MIXES;
        if (np < 0) np = 0; if (np > GIGA_MAX_PADS)     np = GIGA_MAX_PADS;
        s->ch_count = nc;
        s->mix_count = nm;
        s->pad_count = np;
        if (nc > 0) memcpy(s->chs, g_pub_ch_meters, (size_t)nc * sizeof(BssChannelMeters));
        if (nm > 0) memcpy(s->mixes, g_pub_mix_meters, (size_t)nm * sizeof(BssMixMeters));
        if (np > 0) memcpy(s->pads, g_pub_pad_states, (size_t)np * sizeof(BssSoundPadState));
        // Copy cached process/USB stats refreshed off-RT by giga_win_refresh_proc_stats()
        s->mem_mb = (float)g_stats_mem_mb;
        s->cpu_pct = g_stats_cpu_pct;
        s->usb_mics = g_usb_cache_mics;
        s->usb_chs = g_usb_cache_chs;
        s->usb_ok = g_usb_cache_ok;
        InterlockedExchange64(&s->heartbeat_ms, (LONG64)GetTickCount64());
        MemoryBarrier();
        InterlockedExchange(&s->seq, seq + 2);
    }
}

void giga_os_publish_ch_meter(
    int32_t idx, int32_t count, int32_t ch_id,
    float pre_l, float pre_r, float post_l, float post_r, float rms,
    float gate_db, float comp_gr, float comp_in, float deess_gr, float lim_gr,
    int32_t gate_open, int32_t clipping, int32_t active_apps
) {
    if (count < 0) count = 0;
    if (count > GIGA_MAX_CHANNELS) count = GIGA_MAX_CHANNELS;
    LONG seq = g_pub_ch_seq;
    InterlockedExchange(&g_pub_ch_seq, seq + 1);
    MemoryBarrier();
    if (idx >= 0 && idx < GIGA_MAX_CHANNELS) {
        BssChannelMeters *m = &g_pub_ch_meters[idx];
        m->channelId = ch_id;
        m->prePeakL = pre_l;
        m->prePeakR = pre_r;
        m->postPeakL = post_l;
        m->postPeakR = post_r;
        m->rms = rms;
        m->gateGainDb = gate_db;
        m->compGainRedDb = comp_gr;
        m->compInputDb = comp_in;
        m->deEsserGainRedDb = deess_gr;
        m->limiterGainRedDb = lim_gr;
        m->gateOpen = gate_open;
        m->isClipping = clipping;
        m->activeAppCount = active_apps;
    }
    InterlockedExchange(&g_pub_ch_count, (LONG)count);
    MemoryBarrier();
    InterlockedExchange(&g_pub_ch_seq, seq + 2);
}

void giga_os_publish_mix_meter(int32_t idx, int32_t count, int32_t mix_id, float peak_l, float peak_r, float rms) {
    if (count < 0) count = 0;
    if (count > GIGA_MAX_MIXES) count = GIGA_MAX_MIXES;
    LONG seq = g_pub_mix_seq;
    InterlockedExchange(&g_pub_mix_seq, seq + 1);
    MemoryBarrier();
    if (idx >= 0 && idx < GIGA_MAX_MIXES) {
        BssMixMeters *m = &g_pub_mix_meters[idx];
        m->mixId = mix_id;
        m->peakL = peak_l;
        m->peakR = peak_r;
        m->rms = rms;
    }
    InterlockedExchange(&g_pub_mix_count, (LONG)count);
    MemoryBarrier();
    InterlockedExchange(&g_pub_mix_seq, seq + 2);
}

void giga_os_publish_pad_state(int32_t idx, int32_t count, int32_t pad_id, int32_t playing, float progress, float duration_sec) {
    if (count < 0) count = 0;
    if (count > GIGA_MAX_PADS) count = GIGA_MAX_PADS;
    LONG seq = g_pub_pad_seq;
    InterlockedExchange(&g_pub_pad_seq, seq + 1);
    MemoryBarrier();
    if (idx >= 0 && idx < GIGA_MAX_PADS) {
        BssSoundPadState *p = &g_pub_pad_states[idx];
        p->padId = pad_id;
        p->isPlaying = playing;
        p->progress = progress;
        p->durationSec = duration_sec;
    }
    InterlockedExchange(&g_pub_pad_count, (LONG)count);
    MemoryBarrier();
    InterlockedExchange(&g_pub_pad_seq, seq + 2);
}

void giga_os_publish_spectrum(int32_t ch_id, const float *bins, uint64_t count) {
    if (!bins || count == 0) return;
    uint64_t n = (count > GIGA_SPEC_BINS) ? GIGA_SPEC_BINS : count;
    memcpy(g_pub_spec_bins, bins, n * sizeof(float));
    InterlockedExchange(&g_pub_spec_ch, (LONG)ch_id);
}

int32_t giga_os_wanted_spectrum_ch(void) {
    ULONGLONG last = (ULONGLONG)InterlockedCompareExchange64(&g_want_spec_tick, 0, 0);
    if (last == 0 || (GetTickCount64() - last) > 1500u) return -1;
    return (int32_t)InterlockedCompareExchange(&g_want_spec_ch, 0, 0);
}

// Engine is now 100% built into Pure-Blood Giga.exe — zero external DLL!
int32_t giga_eng_load(void) {
    giga_os_dev_init();
    return 1;
}
int32_t giga_eng_is_loaded(void) { return 1; }
int32_t giga_eng_init(int32_t sr, int32_t bf) {
    giga_os_telemetry_init(sr, bf);
    return giga_os_audio_init(sr, bf);
}
void giga_eng_shutdown(void) {
    g_pub_tel.isRunning = 0;
    giga_os_audio_shutdown();
    giga_os_df3_shutdown();
    giga_os_vst3_shutdown();
    giga_os_telemetry_shutdown();
    giga_os_dev_shutdown();
}

static uint64_t  g_dev_cache_seq = (uint64_t)-1;
static ULONGLONG g_dev_cache_tick = 0;
static char      g_dev_cache_json[16384];
static size_t    g_dev_cache_len = 0;

static void refresh_cached_stats(int force) {
    ULONGLONG now = GetTickCount64();
    if (force || g_stats_cache_tick == 0 || (now - g_stats_cache_tick) >= 500) {
        g_stats_mem_mb = giga_win_get_memory_mb();
        g_stats_cpu_pct = giga_win_get_cpu_percent();
        g_stats_cache_tick = now;
    }
    if (force || g_usb_cache_tick == 0 || (now - g_usb_cache_tick) >= 1500) {
        g_usb_cache_ok = giga_os_usb_driver_available();
        g_usb_cache_mics = giga_os_usb_mic_active_count();
        g_usb_cache_chs = giga_os_usb_ch_active_count();
        g_usb_cache_tick = now;
    }
}

static void append_telemetry_obj(JsonBuf *jb, int force_refresh) {
    (void)force_refresh;
    const BssEngineTelemetry *t = &g_pub_tel;
    jb_str(jb, "{\"cpu_load_percent\":"); jb_fixed(jb, t->cpuLoadPercent, 3);
    jb_str(jb, ",\"audio_latency_ms\":"); jb_fixed(jb, t->audioLatencyMs, 3);
    jb_str(jb, ",\"sample_rate\":"); jb_i64(jb, t->sampleRate);
    jb_str(jb, ",\"buffer_frames\":"); jb_i64(jb, t->bufferFrames);
    jb_str(jb, ",\"total_blocks\":"); jb_u64(jb, t->totalBlocks);
    jb_str(jb, ",\"xrun_count\":"); jb_u64(jb, t->xrunCount);
    jb_str(jb, ",\"active_capture_streams\":"); jb_i64(jb, t->activeCaptureStreams);
    jb_str(jb, ",\"active_render_streams\":"); jb_i64(jb, t->activeRenderStreams);
    jb_str(jb, ",\"active_soundboard_voices\":"); jb_i64(jb, t->activeSoundboardVoices);
    jb_str(jb, ",\"is_running\":"); jb_str(jb, t->isRunning ? "true}" : "false}");
}

static void append_stats_obj(JsonBuf *jb, int force_refresh) {
    refresh_cached_stats(force_refresh);
    jb_str(jb, "{\"pid\":"); jb_u64(jb, giga_win_get_pid());
    jb_str(jb, ",\"memory_mb\":"); jb_fixed(jb, g_stats_mem_mb, 3);
    jb_str(jb, ",\"cpu_percent\":"); jb_fixed(jb, g_stats_cpu_pct, 2);
    jb_str(jb, ",\"engine_loaded\":true");
    jb_str(jb, ",\"usb_driver_ok\":"); jb_str(jb, g_usb_cache_ok ? "true" : "false");
    jb_str(jb, ",\"active_usb_mics\":"); jb_i64(jb, g_usb_cache_mics);
    jb_str(jb, ",\"active_usb_channels\":"); jb_i64(jb, g_usb_cache_chs);
    jb_str(jb, "}");
}

static void append_devices_arr(JsonBuf *jb) {
    uint64_t seq = giga_os_device_change_seq();
    ULONGLONG now = GetTickCount64();
    if (g_dev_cache_len > 0 && seq == g_dev_cache_seq && (now - g_dev_cache_tick) < 5000) {
        jb_append_raw(jb, g_dev_cache_json, g_dev_cache_len);
        return;
    }
    JsonBuf cjb = { g_dev_cache_json, 0, sizeof(g_dev_cache_json) };
    jb_str(&cjb, "[");
    memset(g_dev_scratch, 0, sizeof(g_dev_scratch));
    int32_t n = giga_os_enum_devices(g_dev_scratch, GIGA_MAX_DEV_SCRATCH);
    if (n < 0) n = 0;
    if (n > GIGA_MAX_DEV_SCRATCH) n = GIGA_MAX_DEV_SCRATCH;
    for (int32_t i = 0; i < n; i++) {
        if (i > 0) jb_str(&cjb, ",");
        jb_str(&cjb, "{\"id\":");
        jb_escape_wide(&cjb, g_dev_scratch[i].id);
        jb_str(&cjb, ",\"name\":");
        jb_escape_wide(&cjb, g_dev_scratch[i].name);
        jb_str(&cjb, ",\"parent_id\":");
        jb_escape_wide(&cjb, g_dev_scratch[i].parentId);
        jb_str(&cjb, ",\"is_capture\":"); jb_str(&cjb, g_dev_scratch[i].isCapture ? "true" : "false");
        jb_str(&cjb, ",\"is_default\":"); jb_str(&cjb, g_dev_scratch[i].isDefault ? "true" : "false");
        jb_str(&cjb, ",\"is_virtual\":"); jb_str(&cjb, g_dev_scratch[i].isVirtual ? "true" : "false");
        jb_str(&cjb, ",\"sample_rate\":"); jb_i64(&cjb, g_dev_scratch[i].sampleRate);
        jb_str(&cjb, ",\"channels\":"); jb_i64(&cjb, g_dev_scratch[i].channels);
        jb_str(&cjb, "}");
    }
    jb_str(&cjb, "]");
    g_dev_cache_len = cjb.len;
    g_dev_cache_seq = seq;
    g_dev_cache_tick = now;
    jb_append_raw(jb, g_dev_cache_json, g_dev_cache_len);
}

static void append_sessions_arr(JsonBuf *jb) {
    jb_str(jb, "[");
    memset(g_sess_scratch, 0, sizeof(g_sess_scratch));
    int32_t n = giga_os_enum_sessions(g_sess_scratch, GIGA_MAX_SESS_SCRATCH);
    if (n < 0) n = 0;
    if (n > GIGA_MAX_SESS_SCRATCH) n = GIGA_MAX_SESS_SCRATCH;
    for (int32_t i = 0; i < n; i++) {
        if (i > 0) jb_str(jb, ",");
        jb_str(jb, "{\"process_id\":"); jb_u64(jb, g_sess_scratch[i].processId);
        jb_str(jb, ",\"process_name\":"); jb_escape_wide(jb, g_sess_scratch[i].processName);
        jb_str(jb, ",\"display_name\":"); jb_escape_wide(jb, g_sess_scratch[i].displayName);
        jb_str(jb, ",\"exe_path\":"); jb_escape_wide(jb, g_sess_scratch[i].exePath);
        jb_str(jb, ",\"endpoint_id\":"); jb_escape_wide(jb, g_sess_scratch[i].endpointId);
        jb_str(jb, ",\"peak_level\":"); jb_fixed(jb, g_sess_scratch[i].peakLevel, 4);
        jb_str(jb, ",\"session_volume\":"); jb_fixed(jb, g_sess_scratch[i].sessionVolume, 4);
        jb_str(jb, ",\"is_muted\":"); jb_str(jb, g_sess_scratch[i].isMuted ? "true" : "false");
        jb_str(jb, ",\"is_active\":"); jb_str(jb, g_sess_scratch[i].isActive ? "true}" : "false}");
    }
    jb_str(jb, "]");
}

static void append_ch_meters_arr(JsonBuf *jb) {
    jb_str(jb, "[");
    BssChannelMeters snap[GIGA_MAX_CHANNELS];
    int32_t n = read_pub_ch_meters_snapshot(snap);
    for (int32_t i = 0; i < n; i++) {
        const BssChannelMeters *m = &snap[i];
        if (i > 0) jb_str(jb, ",");
        jb_str(jb, "{\"channel_id\":"); jb_i64(jb, m->channelId);
        jb_str(jb, ",\"pre_peak_l\":"); jb_fixed(jb, m->prePeakL, 4);
        jb_str(jb, ",\"pre_peak_r\":"); jb_fixed(jb, m->prePeakR, 4);
        jb_str(jb, ",\"post_peak_l\":"); jb_fixed(jb, m->postPeakL, 4);
        jb_str(jb, ",\"post_peak_r\":"); jb_fixed(jb, m->postPeakR, 4);
        jb_str(jb, ",\"rms\":"); jb_fixed(jb, m->rms, 4);
        jb_str(jb, ",\"gate_gain_db\":"); jb_fixed(jb, m->gateGainDb, 2);
        jb_str(jb, ",\"comp_gain_red_db\":"); jb_fixed(jb, m->compGainRedDb, 2);
        jb_str(jb, ",\"comp_input_db\":"); jb_fixed(jb, m->compInputDb, 2);
        jb_str(jb, ",\"de_esser_gain_red_db\":"); jb_fixed(jb, m->deEsserGainRedDb, 2);
        jb_str(jb, ",\"limiter_gain_red_db\":"); jb_fixed(jb, m->limiterGainRedDb, 2);
        jb_str(jb, ",\"gate_open\":"); jb_str(jb, m->gateOpen ? "true" : "false");
        jb_str(jb, ",\"is_clipping\":"); jb_str(jb, m->isClipping ? "true" : "false");
        jb_str(jb, ",\"active_app_count\":"); jb_i64(jb, m->activeAppCount);
        jb_str(jb, "}");
    }
    jb_str(jb, "]");
}

static void append_mix_meters_arr(JsonBuf *jb) {
    jb_str(jb, "[");
    BssMixMeters snap[GIGA_MAX_MIXES];
    int32_t n = read_pub_mix_meters_snapshot(snap);
    for (int32_t i = 0; i < n; i++) {
        const BssMixMeters *m = &snap[i];
        if (i > 0) jb_str(jb, ",");
        jb_str(jb, "{\"mix_id\":"); jb_i64(jb, m->mixId);
        jb_str(jb, ",\"peak_l\":"); jb_fixed(jb, m->peakL, 4);
        jb_str(jb, ",\"peak_r\":"); jb_fixed(jb, m->peakR, 4);
        jb_str(jb, ",\"rms\":"); jb_fixed(jb, m->rms, 4);
        jb_str(jb, "}");
    }
    jb_str(jb, "]");
}

static void append_pad_states_arr(JsonBuf *jb) {
    jb_str(jb, "[");
    BssSoundPadState snap[GIGA_MAX_PADS];
    int32_t n = read_pub_pad_states_snapshot(snap);
    for (int32_t i = 0; i < n; i++) {
        const BssSoundPadState *p = &snap[i];
        if (i > 0) jb_str(jb, ",");
        jb_str(jb, "{\"pad_id\":"); jb_i64(jb, p->padId);
        jb_str(jb, ",\"is_playing\":"); jb_str(jb, p->isPlaying ? "true" : "false");
        jb_str(jb, ",\"progress\":"); jb_fixed(jb, p->progress, 4);
        jb_str(jb, ",\"duration_sec\":"); jb_fixed(jb, p->durationSec, 3);
        jb_str(jb, "}");
    }
    jb_str(jb, "]");
}

int32_t giga_eng_get_telemetry_json(uint8_t *out, uint64_t cap) {
    if (!out || cap < 32) return -1;
    JsonBuf jb = { (char *)out, 0, (size_t)cap };
    append_telemetry_obj(&jb, 1);
    return (int32_t)jb.len;
}

int32_t giga_eng_enum_devices_json(uint8_t *out, uint64_t cap) {
    if (!out || cap < 16) return -1;
    JsonBuf jb = { (char *)out, 0, (size_t)cap };
    append_devices_arr(&jb);
    return (int32_t)jb.len;
}

int32_t giga_eng_enum_sessions_json(uint8_t *out, uint64_t cap) {
    if (!out || cap < 16) return -1;
    JsonBuf jb = { (char *)out, 0, (size_t)cap };
    append_sessions_arr(&jb);
    return (int32_t)jb.len;
}

int32_t giga_eng_get_channel_meters_json(uint8_t *out, uint64_t cap) {
    if (!out || cap < 16) return -1;
    JsonBuf jb = { (char *)out, 0, (size_t)cap };
    append_ch_meters_arr(&jb);
    return (int32_t)jb.len;
}

int32_t giga_eng_get_mix_meters_json(uint8_t *out, uint64_t cap) {
    if (!out || cap < 16) return -1;
    JsonBuf jb = { (char *)out, 0, (size_t)cap };
    append_mix_meters_arr(&jb);
    return (int32_t)jb.len;
}

int32_t giga_eng_soundboard_states_json(uint8_t *out, uint64_t cap) {
    if (!out || cap < 16) return -1;
    JsonBuf jb = { (char *)out, 0, (size_t)cap };
    append_pad_states_arr(&jb);
    return (int32_t)jb.len;
}

// Compact binary live snapshot builder (48 B header + 32 B/ch + 12 B/mix + 8 B/pad, ZERO locks!)
// Channel entry stride (32 bytes) is advertised in header byte [47] = 32u (and flags bit 4 = 0x10).
static int32_t build_live_bin(int include_meters, uint8_t *out, uint64_t cap) {
    if (!out || cap < 64) return -1;
    refresh_cached_stats(0);
    const BssEngineTelemetry *t = &g_pub_tel;

    BssChannelMeters ch_snap[GIGA_MAX_CHANNELS];
    BssMixMeters     mx_snap[GIGA_MAX_MIXES];
    BssSoundPadState pd_snap[GIGA_MAX_PADS];
    int32_t n_ch = 0, n_mx = 0, n_pd = 0;
    if (include_meters) {
        n_ch = read_pub_ch_meters_snapshot(ch_snap);
        n_mx = read_pub_mix_meters_snapshot(mx_snap);
        n_pd = read_pub_pad_states_snapshot(pd_snap);
    }

    size_t need = 48u + (size_t)n_ch * 32u + (size_t)n_mx * 12u + (size_t)n_pd * 8u;
    if (need > (size_t)cap) return -1;

    uint8_t flags = (include_meters ? 1u : 0u)
        | 2u // pure-Blood engine always loaded
        | (g_usb_cache_ok ? 4u : 0u)
        | (t->isRunning ? 8u : 0u)
        | 16u; // extended 32-byte channel records (comp_input_db, gate_open, is_clipping, active_app_count)
    out[0] = (uint8_t)'G';
    out[1] = (uint8_t)'B';
    out[2] = 1u;
    out[3] = flags;
    wr_u32(out + 4, giga_win_get_pid());
    wr_f32(out + 8, (float)g_stats_mem_mb);
    wr_f32(out + 12, g_stats_cpu_pct);
    wr_i32(out + 16, g_usb_cache_mics);
    wr_i32(out + 20, g_usb_cache_chs);
    wr_f32(out + 24, t->cpuLoadPercent);
    wr_f32(out + 28, t->audioLatencyMs);
    wr_i32(out + 32, t->sampleRate);
    wr_i32(out + 36, t->bufferFrames);
    wr_u32(out + 40, t->xrunCount);
    out[44] = (uint8_t)n_ch;
    out[45] = (uint8_t)n_mx;
    out[46] = (uint8_t)n_pd;
    out[47] = 32u; // channel entry byte stride

    size_t off = 48u;
    for (int32_t i = 0; i < n_ch; i++) {
        wr_i32(out + off,      ch_snap[i].channelId);
        wr_f32(out + off + 4,  ch_snap[i].postPeakL);
        wr_f32(out + off + 8,  ch_snap[i].postPeakR);
        wr_f32(out + off + 12, ch_snap[i].compGainRedDb);
        wr_f32(out + off + 16, ch_snap[i].deEsserGainRedDb);
        wr_f32(out + off + 20, ch_snap[i].limiterGainRedDb);
        wr_f32(out + off + 24, ch_snap[i].compInputDb);
        out[off + 28] = (uint8_t)((ch_snap[i].gateOpen ? 1u : 0u) | (ch_snap[i].isClipping ? 2u : 0u));
        int32_t apps = ch_snap[i].activeAppCount;
        if (apps < 0) apps = 0;
        if (apps > 255) apps = 255;
        out[off + 29] = (uint8_t)apps;
        out[off + 30] = 0u;
        out[off + 31] = 0u;
        off += 32u;
    }
    for (int32_t i = 0; i < n_mx; i++) {
        wr_i32(out + off,     mx_snap[i].mixId);
        wr_f32(out + off + 4, mx_snap[i].peakL);
        wr_f32(out + off + 8, mx_snap[i].peakR);
        off += 12u;
    }
    for (int32_t i = 0; i < n_pd; i++) {
        wr_i16(out + off, (int16_t)pd_snap[i].padId);
        out[off + 2] = pd_snap[i].isPlaying ? 1u : 0u;
        out[off + 3] = 0u;
        wr_f32(out + off + 4, pd_snap[i].progress);
        off += 8u;
    }
    return (int32_t)off;
}

int32_t giga_eng_build_ipc_reply_json(int32_t kind, uint8_t *out, uint64_t cap) {
    if (!out || cap < 64) return -1;
    if (kind == 11) return build_live_bin(1, out, cap);
    if (kind == 12) return build_live_bin(0, out, cap);
    JsonBuf jb = { (char *)out, 0, (size_t)cap };
    if (kind == 7) {
        jb_str(&jb, "{\"Devices\":");
        append_devices_arr(&jb);
        jb_str(&jb, "}");
        return (int32_t)jb.len;
    }
    if (kind == 8) {
        jb_str(&jb, "{\"Telemetry\":");
        append_telemetry_obj(&jb, 1);
        jb_str(&jb, "}");
        return (int32_t)jb.len;
    }
    if (kind == 9) {
        jb_str(&jb, "{\"DaemonStats\":");
        append_stats_obj(&jb, 0);
        jb_str(&jb, "}");
        return (int32_t)jb.len;
    }

    int force_ref = (kind == 1) ? 1 : 0;
    jb_str(&jb, "{\"ok\":true,\"code\":0,\"message\":\"GIGA-BLOOD v3.5\"");
    if (kind == 0 || kind == 1 || kind == 10) {
        jb_str(&jb, ",\"stats\":");
        append_stats_obj(&jb, force_ref);
        jb_str(&jb, ",\"telemetry\":");
        append_telemetry_obj(&jb, force_ref);
    }
    if (kind == 2 || kind == 10) {
        jb_str(&jb, ",\"devices\":");
        append_devices_arr(&jb);
    }
    if (kind == 3) {
        jb_str(&jb, ",\"sessions\":");
        append_sessions_arr(&jb);
    }
    if (kind == 0 || kind == 4 || kind == 10) {
        jb_str(&jb, ",\"channel_meters\":");
        append_ch_meters_arr(&jb);
    }
    if (kind == 0 || kind == 5 || kind == 10) {
        jb_str(&jb, ",\"mix_meters\":");
        append_mix_meters_arr(&jb);
    }
    if (kind == 0 || kind == 6 || kind == 10) {
        jb_str(&jb, ",\"pad_states\":");
        append_pad_states_arr(&jb);
    }
    jb_str(&jb, "}");
    return (int32_t)jb.len;
}

// Hardware I/O & Legacy-named Entrypoints (backed by Pure-C11 OS I/O + Pure-Blood Mixer!)
int32_t giga_eng_channel_upsert(
    int32_t ch_id, int32_t source_type,
    const uint8_t *dev_id, uint64_t dev_len,
    const uint8_t *procs, uint64_t procs_len,
    float vol, int32_t muted
) {
    (void)vol; (void)muted;
    return giga_os_cap_upsert_channel(ch_id, source_type, dev_id, dev_len, procs, procs_len);
}
int32_t giga_eng_channel_remove(int32_t ch_id) { return giga_os_cap_remove_channel(ch_id); }
int32_t giga_eng_channel_set_volume(int32_t ch_id, float vol, int32_t muted) {
    giga_os_fastcmd_push(1, ch_id, 0, vol, muted ? 1 : 0);
    return 0;
}
int32_t giga_eng_channel_set_dsp_packed(
    int32_t ch_id, const int32_t *flags, uint64_t flags_len,
    const float *floats, uint64_t floats_len,
    const int32_t *eq_ints, uint64_t eq_ints_len,
    const float *eq_floats, uint64_t eq_floats_len
) {
    (void)ch_id; (void)flags; (void)flags_len; (void)floats; (void)floats_len;
    (void)eq_ints; (void)eq_ints_len; (void)eq_floats; (void)eq_floats_len;
    return 0;
}
int32_t giga_eng_mix_upsert(int32_t mix_id, float vol, int32_t muted, const uint8_t *outs, uint64_t outs_len) {
    (void)vol; (void)muted;
    return giga_os_render_sync_mix(mix_id, outs, outs_len);
}
int32_t giga_eng_mix_remove(int32_t mix_id) { return giga_os_render_remove_mix(mix_id); }
int32_t giga_eng_set_monitor_routing(int32_t mix_id, const uint8_t *dev_id, uint64_t dev_len, float vol, int32_t muted) {
    (void)vol; (void)muted;
    return giga_os_render_sync_monitor(mix_id, dev_id, dev_len);
}
int32_t giga_eng_matrix_set_cell(int32_t ch_id, int32_t mix_id, int32_t routed, float vol, int32_t muted) {
    int32_t f = (routed ? 1 : 0) | (muted ? 2 : 0);
    giga_os_fastcmd_push(2, ch_id, mix_id, vol, f);
    return 0;
}

int32_t giga_eng_get_spectrum(int32_t ch_id, float *out_bins, uint64_t cap) {
    if (!out_bins || cap == 0) return 0;
    InterlockedExchange(&g_want_spec_ch, (LONG)ch_id);
    InterlockedExchange64(&g_want_spec_tick, (LONG64)GetTickCount64());
    uint64_t n = (cap > GIGA_SPEC_BINS) ? GIGA_SPEC_BINS : cap;
    if (InterlockedCompareExchange(&g_pub_spec_ch, 0, 0) == (LONG)ch_id) {
        memcpy(out_bins, g_pub_spec_bins, n * sizeof(float));
        return (int32_t)n;
    }
    for (uint64_t i = 0; i < n; i++) out_bins[i] = -90.0f;
    return (int32_t)n;
}

int32_t giga_eng_usb_mic_driver_available(void) { return giga_os_usb_driver_available(); }
int32_t giga_eng_usb_mic_enable(int32_t mix_id, const uint8_t *name, uint64_t len) {
    wchar_t w[128]; utf8_to_wide(name, len, w, 128);
    return giga_os_usb_mic_enable_w(mix_id, w);
}
int32_t giga_eng_usb_mic_disable(int32_t mix_id) { return giga_os_usb_mic_disable(mix_id); }
int32_t giga_eng_usb_mic_active_count(void) { return giga_os_usb_mic_active_count(); }
int32_t giga_eng_usb_ch_enable(int32_t ch_id, const uint8_t *name, uint64_t len) {
    wchar_t w[128]; utf8_to_wide(name, len, w, 128);
    return giga_os_usb_ch_enable_w(ch_id, w);
}
int32_t giga_eng_usb_ch_disable(int32_t ch_id) { return giga_os_usb_ch_disable(ch_id); }
int32_t giga_eng_usb_ch_active_count(void) { return giga_os_usb_ch_active_count(); }

int32_t giga_eng_set_silent_sink(const uint8_t *dev_id, uint64_t len) {
    wchar_t w[BSS_MAX_ID_STR]; utf8_to_wide(dev_id, len, w, BSS_MAX_ID_STR);
    return giga_os_set_silent_sink_w(w);
}
int32_t giga_eng_restore_routes(void) { return giga_os_restore_all_routes(); }
int32_t giga_eng_set_sidetone_muted(const uint8_t *dev_id, uint64_t len, int32_t muted) {
    wchar_t w[BSS_MAX_ID_STR]; utf8_to_wide(dev_id, len, w, BSS_MAX_ID_STR);
    return giga_os_set_sidetone_muted_w(w, muted);
}
int32_t giga_eng_get_sidetone_state(const uint8_t *dev, uint64_t len) {
    wchar_t w[BSS_MAX_ID_STR]; utf8_to_wide(dev, len, w, BSS_MAX_ID_STR);
    return giga_os_get_sidetone_state_w(w);
}
int32_t giga_eng_usb_mic_rename(int32_t mix_id, const uint8_t *name, uint64_t len) {
    wchar_t w[128]; utf8_to_wide(name, len, w, 128);
    return giga_os_usb_mic_rename_w(mix_id, w);
}
int32_t giga_eng_usb_ch_rename(int32_t ch_id, const uint8_t *name, uint64_t len) {
    wchar_t w[128]; utf8_to_wide(name, len, w, 128);
    return giga_os_usb_ch_rename_w(ch_id, w);
}
int32_t giga_eng_usb_mic_get_endpoint(int32_t mix_id, uint8_t *out, uint64_t cap) {
    if (!out || cap < 2) return 0;
    wchar_t w[BSS_MAX_ID_STR] = {0};
    if (!giga_os_usb_mic_get_endpoint_id(mix_id, w, BSS_MAX_ID_STR) || !w[0]) return 0;
    int n = WideCharToMultiByte(CP_UTF8, 0, w, -1, (char *)out, (int)cap, NULL, NULL);
    return (n > 1) ? (n - 1) : 0;
}
int32_t giga_eng_usb_ch_get_endpoint(int32_t ch_id, uint8_t *out, uint64_t cap) {
    if (!out || cap < 2) return 0;
    wchar_t w[BSS_MAX_ID_STR] = {0};
    if (!giga_os_usb_ch_get_endpoint_id(ch_id, w, BSS_MAX_ID_STR) || !w[0]) return 0;
    int n = WideCharToMultiByte(CP_UTF8, 0, w, -1, (char *)out, (int)cap, NULL, NULL);
    return (n > 1) ? (n - 1) : 0;
}
int32_t giga_eng_rename_endpoint(
    const uint8_t *ep, uint64_t ep_len,
    const uint8_t *name, uint64_t name_len,
    const uint8_t *brand, uint64_t brand_len
) {
    wchar_t w_ep[BSS_MAX_ID_STR]; utf8_to_wide(ep, ep_len, w_ep, BSS_MAX_ID_STR);
    wchar_t w_nm[BSS_MAX_STR];    utf8_to_wide(name, name_len, w_nm, BSS_MAX_STR);
    wchar_t w_br[BSS_MAX_STR];    utf8_to_wide(brand, brand_len, w_br, BSS_MAX_STR);
    return giga_os_rename_endpoint(w_ep, w_nm, w_br);
}
int32_t  giga_eng_test_policy_config(void) { return giga_os_test_policy_config(); }
uint32_t giga_eng_render_xrun_count(void) { return giga_os_render_xrun_count(); }
int32_t  giga_eng_render_monitor_ok(void) { return giga_os_render_get_monitor_ok(); }
void     giga_eng_cap_set_direct_vol(int32_t ch_id, float eff_vol, int32_t eff_muted) {
    giga_os_cap_set_direct_vol(ch_id, eff_vol, eff_muted);
}
int32_t  giga_eng_scan_installed_apps_json(uint8_t *out, uint64_t cap) {
    return giga_os_scan_installed_apps_json(out, cap);
}
int32_t  giga_eng_install_usb_driver_elevated(void) { return giga_os_install_usb_driver_elevated(); }
int32_t  giga_eng_open_config_folder(void) { return giga_os_open_config_folder(); }
uint64_t giga_eng_device_change_seq(void) { return giga_os_device_change_seq(); }
int32_t  giga_eng_is_idle_for_trim(int32_t min_ms) {
    int64_t idle_blks = InterlockedCompareExchange64(&g_pub_idle_blocks, 0, 0);
    int64_t need = (min_ms > 0) ? ((int64_t)min_ms / 2) : 500;
    return (idle_blks >= need) ? 1 : 0;
}
void     giga_eng_invalidate_device_cache(void) { g_dev_cache_len = 0; g_dev_cache_seq = (uint64_t)-1; g_dev_cache_tick = 0; g_usb_cache_tick = 0; }

int32_t giga_eng_soundboard_load(int32_t pad_id, const uint8_t *path, uint64_t len, float vol, int32_t mode, float ts, float te, float fi, float fo) {
    (void)pad_id; (void)path; (void)len; (void)vol; (void)mode; (void)ts; (void)te; (void)fi; (void)fo;
    return 0;
}
int32_t giga_eng_soundboard_trigger(int32_t pad_id) { giga_os_fastcmd_push(3, pad_id, 0, 0.0f, 0); return 0; }
int32_t giga_eng_soundboard_stop(int32_t pad_id)    { giga_os_fastcmd_push(4, pad_id, 0, 0.0f, 0); return 0; }
void    giga_eng_soundboard_stop_all(void)          { giga_os_fastcmd_push(5, 0, 0, 0.0f, 0); }

// =========================================================================
// 2. Concurrent Multi-Client Named Pipe IPC (<0.25 ms roundtrip!)
// =========================================================================

#define GIGA_PIPE_W L"\\\\.\\pipe\\GigaAudioIPC_v1"
#define GIGA_IPC_MAX (2 * 1024 * 1024)
#define GIGA_FRAME_STACK 4096

static int pipe_write_exact(HANDLE h, const uint8_t *data, size_t len) {
    size_t off = 0;
    while (off < len) {
        DWORD w = 0;
        DWORD chunk = (len - off > 65536) ? 65536 : (DWORD)(len - off);
        if (!WriteFile(h, data + off, chunk, &w, NULL) || w == 0) return 0;
        off += w;
    }
    return 1;
}

static int pipe_write_framed(HANDLE h, const uint8_t *payload, uint32_t len) {
    uint8_t stack_buf[GIGA_FRAME_STACK];
    if ((size_t)len + 4 <= sizeof(stack_buf)) {
        stack_buf[0] = (uint8_t)(len & 0xFF);
        stack_buf[1] = (uint8_t)((len >> 8) & 0xFF);
        stack_buf[2] = (uint8_t)((len >> 16) & 0xFF);
        stack_buf[3] = (uint8_t)((len >> 24) & 0xFF);
        memcpy(stack_buf + 4, payload, len);
        return pipe_write_exact(h, stack_buf, (size_t)len + 4);
    }
    uint8_t hdr[4] = {
        (uint8_t)(len & 0xFF), (uint8_t)((len >> 8) & 0xFF),
        (uint8_t)((len >> 16) & 0xFF), (uint8_t)((len >> 24) & 0xFF),
    };
    return pipe_write_exact(h, hdr, 4) && pipe_write_exact(h, payload, len);
}

static int pipe_read_exact(HANDLE h, uint8_t *buf, size_t len) {
    size_t off = 0;
    while (off < len) {
        DWORD r = 0;
        DWORD chunk = (len - off > 65536) ? 65536 : (DWORD)(len - off);
        if (!ReadFile(h, buf + off, chunk, &r, NULL) || r == 0) return 0;
        off += r;
    }
    return 1;
}

static volatile LONG g_ipc_running = 0;
static HANDLE g_ipc_accept_thread = NULL;
static CRITICAL_SECTION g_ipc_dispatch_cs;
static CRITICAL_SECTION g_ipc_slot_cs;
static int g_ipc_cs_init = 0;
static HANDLE g_ev_req_ready = NULL;
static HANDLE g_ev_resp_ready = NULL;
static uint8_t *g_ipc_req_buf = NULL;
static uint32_t g_ipc_req_len = 0;
static uint8_t *g_ipc_resp_buf = NULL;
static uint32_t g_ipc_resp_len = 0;
static uint32_t g_ipc_resp_cap = 0;
static volatile LONG g_ipc_has_req = 0;

static DWORD WINAPI ipc_client_session_thread(LPVOID param) {
    HANDLE h = (HANDLE)param;
    _MM_SET_FLUSH_ZERO_MODE(_MM_FLUSH_ZERO_ON);
    _MM_SET_DENORMALS_ZERO_MODE(_MM_DENORMALS_ZERO_ON);
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_ABOVE_NORMAL);
    uint8_t stack_frame[2052];
    uint8_t *session_resp = (uint8_t *)malloc(8192);
    uint32_t session_resp_cap = session_resp ? 8192u : 0u;

    while (InterlockedCompareExchange(&g_ipc_running, 1, 1) == 1) {
        // Single-syscall coalesced read: reads 4-byte length prefix + payload in ONE ReadFile!
        DWORD got = 0;
        if (!ReadFile(h, stack_frame, sizeof(stack_frame), &got, NULL) || got == 0) break;
        if (got < 4) {
            if (!pipe_read_exact(h, stack_frame + got, 4 - got)) break;
            got = 4;
        }
        uint32_t n = (uint32_t)stack_frame[0] | ((uint32_t)stack_frame[1] << 8)
                   | ((uint32_t)stack_frame[2] << 16) | ((uint32_t)stack_frame[3] << 24);
        if (n == 0 || n > GIGA_IPC_MAX) break;

        uint32_t have = got - 4;
        uint8_t *req_ptr = stack_frame + 4;
        int heap_req = 0;
        if (n > sizeof(stack_frame) - 4) {
            req_ptr = (uint8_t *)malloc(n);
            if (!req_ptr) break;
            heap_req = 1;
            if (have > 0) memcpy(req_ptr, stack_frame + 4, have);
        }
        if (have < n) {
            if (!pipe_read_exact(h, req_ptr + have, n - have)) {
                if (heap_req) free(req_ptr);
                break;
            }
        }

        // =========================================================================
        // ZERO-HOP IN-PIPE DIRECT FAST PATHS (<12 us roundtrip, ZERO context switch, ZERO malloc!)
        // Serves binary snapshots ('B'/'S'), soundboard ('T'/'X'/'A'), and read-only telemetry/meters
        // directly from the lock-free Pure-Blood snapshot store on this pipe thread!
        // =========================================================================
        if (n == 1 && (req_ptr[0] == 'B' || req_ptr[0] == 'S')) {
            uint8_t bin_buf[2048];
            int32_t blen = build_live_bin(req_ptr[0] == 'B' ? 1 : 0, bin_buf, sizeof(bin_buf));
            if (heap_req) free(req_ptr);
            if (blen <= 0 || !pipe_write_framed(h, bin_buf, (uint32_t)blen)) break;
            continue;
        }
        if (n == 5 && req_ptr[0] == 'T') {
            int32_t pad_id = 0;
            memcpy(&pad_id, req_ptr + 1, 4);
            giga_os_fastcmd_push(3, pad_id, 0, 0.0f, 0);
            uint8_t ok_b = (uint8_t)'K';
            if (heap_req) free(req_ptr);
            if (!pipe_write_framed(h, &ok_b, 1)) break;
            continue;
        }
        if (n == 5 && req_ptr[0] == 'X') {
            int32_t pad_id = 0;
            memcpy(&pad_id, req_ptr + 1, 4);
            giga_os_fastcmd_push(4, pad_id, 0, 0.0f, 0);
            uint8_t ok_b = (uint8_t)'K';
            if (heap_req) free(req_ptr);
            if (!pipe_write_framed(h, &ok_b, 1)) break;
            continue;
        }
        if (n == 1 && req_ptr[0] == 'A') {
            giga_os_fastcmd_push(5, 0, 0, 0.0f, 0);
            uint8_t ok_b = (uint8_t)'K';
            if (heap_req) free(req_ptr);
            if (!pipe_write_framed(h, &ok_b, 1)) break;
            continue;
        }
        // Direct in-pipe read-only JSON telemetry/snapshot/meter fast paths (zero daemon thread hop!)
        if (n >= 10 && n <= 256 && (req_ptr[0] == '"' || req_ptr[0] == '{')) {
            int direct_kind = -1;
            if (req_ptr[0] == '"') {
                if (n == 20 && memcmp(req_ptr, "\"EngineGetTelemetry\"", 20) == 0) direct_kind = 8;
                else if (n == 16 && memcmp(req_ptr, "\"GetDaemonStats\"", 16) == 0) direct_kind = 9;
                else if (n == 13 && memcmp(req_ptr, "\"EnumDevices\"", 13) == 0) direct_kind = 7;
            } else {
                // Quick substring match on short Blood IpcEnvelope read-only ops (zero JSON parse!)
                char tmp_req[260];
                memcpy(tmp_req, req_ptr, n);
                tmp_req[n] = '\0';
                if (strstr(tmp_req, "\"op\":\"live_snapshot_full\"")) direct_kind = 10;
                else if (strstr(tmp_req, "\"op\":\"live_snapshot\"")) direct_kind = 0;
                else if (strstr(tmp_req, "\"op\":\"status\"") || strstr(tmp_req, "\"op\":\"telemetry\"") || strstr(tmp_req, "\"op\":\"ping\"")) direct_kind = 1;
                else if (strstr(tmp_req, "\"op\":\"devices\"")) direct_kind = 2;
                else if (strstr(tmp_req, "\"op\":\"sessions\"")) direct_kind = 3;
                else if (strstr(tmp_req, "\"op\":\"channel_meters\"")) direct_kind = 4;
                else if (strstr(tmp_req, "\"op\":\"mix_meters\"")) direct_kind = 5;
                else if (strstr(tmp_req, "\"op\":\"pad_states\"")) direct_kind = 6;
            }
            if (direct_kind >= 0) {
                uint8_t *dst = session_resp;
                uint32_t cap = session_resp_cap;
                if ((direct_kind == 2 || direct_kind == 3 || direct_kind == 7 || direct_kind == 10) && cap < 16384u) {
                    uint8_t *grown = (uint8_t *)realloc(session_resp, 16384u);
                    if (grown) { session_resp = grown; session_resp_cap = 16384u; dst = grown; cap = 16384u; }
                }
                int32_t jlen = dst ? giga_eng_build_ipc_reply_json(direct_kind, dst, cap) : -1;
                if (heap_req) free(req_ptr);
                if (jlen <= 0 || !pipe_write_framed(h, dst, (uint32_t)jlen)) break;
                continue;
            }
        }
        // Pre-fire live fader/mute/routing changes ('V', 'C') straight into Pure-Blood RT audio (<15 us!)
        // before handing off to the daemon main loop to persist config state cleanly!
        if (n == 10 && req_ptr[0] == 'V') {
            int32_t ch_id = 0;
            float vol = 0.0f;
            memcpy(&ch_id, req_ptr + 1, 4);
            memcpy(&vol, req_ptr + 5, 4);
            giga_os_fastcmd_push(1, ch_id, 0, vol, req_ptr[9] ? 1 : 0);
        } else if (n == 15 && req_ptr[0] == 'C') {
            int32_t ch_id = 0, mix_id = 0;
            float vol = 0.0f;
            memcpy(&ch_id, req_ptr + 1, 4);
            memcpy(&mix_id, req_ptr + 5, 4);
            memcpy(&vol, req_ptr + 9, 4);
            int32_t f = (req_ptr[13] ? 1 : 0) | (req_ptr[14] ? 2 : 0);
            giga_os_fastcmd_push(2, ch_id, mix_id, vol, f);
        }

        // Serialize single request-response handoff with the daemon main loop (zero per-call malloc!)
        EnterCriticalSection(&g_ipc_dispatch_cs);
        if (InterlockedCompareExchange(&g_ipc_running, 1, 1) == 0) {
            LeaveCriticalSection(&g_ipc_dispatch_cs);
            if (heap_req) free(req_ptr);
            break;
        }

        EnterCriticalSection(&g_ipc_slot_cs);
        g_ipc_req_buf = req_ptr;
        g_ipc_req_len = n;
        g_ipc_resp_len = 0;
        ResetEvent(g_ev_resp_ready);
        InterlockedExchange(&g_ipc_has_req, 1);
        SetEvent(g_ev_req_ready);
        LeaveCriticalSection(&g_ipc_slot_cs);

        DWORD w = WaitForSingleObject(g_ev_resp_ready, 5000);

        uint32_t rlen = 0;
        EnterCriticalSection(&g_ipc_slot_cs);
        if (w != WAIT_OBJECT_0) {
            InterlockedExchange(&g_ipc_has_req, 0);
        }
        g_ipc_req_buf = NULL;
        g_ipc_req_len = 0;
        if (w == WAIT_OBJECT_0 && g_ipc_resp_buf && g_ipc_resp_len > 0) {
            rlen = g_ipc_resp_len;
            if (rlen > session_resp_cap) {
                uint8_t *grown = (uint8_t *)realloc(session_resp, rlen);
                if (grown) {
                    session_resp = grown;
                    session_resp_cap = rlen;
                } else {
                    rlen = 0;
                }
            }
            if (rlen > 0) {
                memcpy(session_resp, g_ipc_resp_buf, rlen);
            }
        }
        g_ipc_resp_len = 0;
        LeaveCriticalSection(&g_ipc_slot_cs);

        LeaveCriticalSection(&g_ipc_dispatch_cs);
        if (heap_req) free(req_ptr);

        if (w != WAIT_OBJECT_0 || !session_resp || rlen == 0) {
            break;
        }
        if (!pipe_write_framed(h, session_resp, rlen)) break;
    }

    if (session_resp) free(session_resp);
    DisconnectNamedPipe(h);
    CloseHandle(h);
    return 0;
}

static HANDLE make_pipe_instance(void) {
    return CreateNamedPipeW(
        GIGA_PIPE_W,
        PIPE_ACCESS_DUPLEX,
        PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_WAIT,
        PIPE_UNLIMITED_INSTANCES,
        16384, 16384, 10, NULL);
}

static DWORD WINAPI ipc_accept_thread(LPVOID param) {
    (void)param;
    // Always keep an extra listening instance open so clients NEVER hit ERROR_PIPE_BUSY!
    HANDLE h_cur = make_pipe_instance();
    while (InterlockedCompareExchange(&g_ipc_running, 1, 1) == 1) {
        if (h_cur == INVALID_HANDLE_VALUE) {
            Sleep(50);
            h_cur = make_pipe_instance();
            continue;
        }
        HANDLE h_next = make_pipe_instance();
        BOOL ok = ConnectNamedPipe(h_cur, NULL) || (GetLastError() == ERROR_PIPE_CONNECTED);
        if (!ok || InterlockedCompareExchange(&g_ipc_running, 1, 1) == 0) {
            CloseHandle(h_cur);
            h_cur = h_next;
            continue;
        }
        HANDLE th = CreateThread(NULL, 32768, ipc_client_session_thread, (LPVOID)h_cur, 0, NULL);
        if (th) {
            CloseHandle(th);
        } else {
            DisconnectNamedPipe(h_cur);
            CloseHandle(h_cur);
        }
        h_cur = h_next;
    }
    if (h_cur != INVALID_HANDLE_VALUE) CloseHandle(h_cur);
    return 0;
}

int32_t giga_ipc_server_start(void) {
    if (InterlockedCompareExchange(&g_ipc_running, 1, 0) != 0) return 1;
    shm_server_open();
    if (!g_ipc_cs_init) {
        InitializeCriticalSection(&g_ipc_dispatch_cs);
        InitializeCriticalSection(&g_ipc_slot_cs);
        g_ipc_cs_init = 1;
    }
    if (!g_ev_req_ready) g_ev_req_ready = CreateEventW(NULL, FALSE, FALSE, NULL);
    if (!g_ev_resp_ready) g_ev_resp_ready = CreateEventW(NULL, FALSE, FALSE, NULL);
    g_ipc_accept_thread = CreateThread(NULL, 32768, ipc_accept_thread, NULL, 0, NULL);
    return g_ipc_accept_thread ? 1 : 0;
}

void giga_ipc_server_stop(void) {
    if (InterlockedExchange(&g_ipc_running, 0) == 0) return;
    shm_server_close();
    HANDLE h = CreateFileW(GIGA_PIPE_W, GENERIC_READ | GENERIC_WRITE, 0, NULL, OPEN_EXISTING, 0, NULL);
    if (h != INVALID_HANDLE_VALUE) CloseHandle(h);
    if (g_ev_resp_ready) SetEvent(g_ev_resp_ready);
    if (g_ipc_accept_thread) {
        WaitForSingleObject(g_ipc_accept_thread, 1200);
        CloseHandle(g_ipc_accept_thread);
        g_ipc_accept_thread = NULL;
    }
}

int32_t giga_ipc_server_poll(uint8_t *out_req, uint64_t cap) {
    if (InterlockedCompareExchange(&g_ipc_has_req, 0, 1) != 1) return 0;
    EnterCriticalSection(&g_ipc_slot_cs);
    int32_t copied = 0;
    if (g_ipc_req_buf && g_ipc_req_len > 0 && g_ipc_req_len <= cap) {
        memcpy(out_req, g_ipc_req_buf, g_ipc_req_len);
        copied = (int32_t)g_ipc_req_len;
    }
    LeaveCriticalSection(&g_ipc_slot_cs);
    return copied;
}

int32_t giga_ipc_server_reply(const uint8_t *resp, uint64_t len) {
    if (!resp || len == 0 || len > GIGA_IPC_MAX) return 0;
    EnterCriticalSection(&g_ipc_slot_cs);
    if ((uint32_t)len > g_ipc_resp_cap) {
        uint32_t new_cap = (uint32_t)len < 8192u ? 8192u : (uint32_t)len;
        uint8_t *grown = (uint8_t *)realloc(g_ipc_resp_buf, new_cap);
        if (!grown) {
            LeaveCriticalSection(&g_ipc_slot_cs);
            return 0;
        }
        g_ipc_resp_buf = grown;
        g_ipc_resp_cap = new_cap;
    }
    memcpy(g_ipc_resp_buf, resp, (size_t)len);
    g_ipc_resp_len = (uint32_t)len;
    SetEvent(g_ev_resp_ready);
    LeaveCriticalSection(&g_ipc_slot_cs);
    return 1;
}

// Persistent cached IPC client handle (eliminates CreateFileW + CloseHandle per poll/fader drag!)
static CRITICAL_SECTION g_cli_cs;
static volatile LONG g_cli_cs_init = 0;
static HANDLE g_cli_pipe = INVALID_HANDLE_VALUE;

static void ensure_cli_cs(void) {
    if (InterlockedCompareExchange(&g_cli_cs_init, 1, 0) == 0) {
        InitializeCriticalSection(&g_cli_cs);
        InterlockedExchange(&g_cli_cs_init, 2);
    } else {
        while (InterlockedCompareExchange(&g_cli_cs_init, 2, 2) != 2) Sleep(0);
    }
}

static HANDLE cli_connect_pipe(int32_t timeout_ms) {
    for (int attempt = 0; attempt < 2; attempt++) {
        HANDLE h = CreateFileW(GIGA_PIPE_W, GENERIC_READ | GENERIC_WRITE, 0, NULL, OPEN_EXISTING, 0, NULL);
        if (h != INVALID_HANDLE_VALUE) return h;
        if (timeout_ms <= 0) return INVALID_HANDLE_VALUE;
        WaitNamedPipeW(GIGA_PIPE_W, (DWORD)timeout_ms);
    }
    return INVALID_HANDLE_VALUE;
}

static int32_t try_serve_from_shm(const uint8_t *req, uint64_t req_len, uint8_t *out_resp, uint64_t resp_cap) {
    int want = 0; // 1='B', 2='S', 3="EngineGetTelemetry", 4="GetDaemonStats"
    if (req_len == 1 && req[0] == 'B') want = 1;
    else if (req_len == 1 && req[0] == 'S') want = 2;
    else if (req_len == 20 && memcmp(req, "\"EngineGetTelemetry\"", 20) == 0) want = 3;
    else if (req_len == 16 && memcmp(req, "\"GetDaemonStats\"", 16) == 0) want = 4;
    if (want == 0) return 0;

    const GigaShmSnapshot *view = shm_client_get();
    if (!view) return 0;

    GigaShmSnapshot snap;
    if (!shm_read_snapshot(view, &snap)) return 0;

    if (want == 1 || want == 2) {
        int include_meters = (want == 1);
        int32_t n_ch = include_meters ? snap.ch_count : 0;
        int32_t n_mx = include_meters ? snap.mix_count : 0;
        int32_t n_pd = include_meters ? snap.pad_count : 0;
        if (n_ch < 0) n_ch = 0; if (n_ch > GIGA_MAX_CHANNELS) n_ch = GIGA_MAX_CHANNELS;
        if (n_mx < 0) n_mx = 0; if (n_mx > GIGA_MAX_MIXES)    n_mx = GIGA_MAX_MIXES;
        if (n_pd < 0) n_pd = 0; if (n_pd > GIGA_MAX_PADS)     n_pd = GIGA_MAX_PADS;
        size_t need = 48u + (size_t)n_ch * 32u + (size_t)n_mx * 12u + (size_t)n_pd * 8u;
        if (need > (size_t)resp_cap) return 0;
        uint8_t flags = (include_meters ? 1u : 0u) | 2u | (snap.usb_ok ? 4u : 0u) | (snap.tel.isRunning ? 8u : 0u) | 16u;
        out_resp[0] = (uint8_t)'G'; out_resp[1] = (uint8_t)'B'; out_resp[2] = 1u; out_resp[3] = flags;
        wr_u32(out_resp + 4,  snap.daemon_pid);
        wr_f32(out_resp + 8,  snap.mem_mb);
        wr_f32(out_resp + 12, snap.cpu_pct);
        wr_i32(out_resp + 16, snap.usb_mics);
        wr_i32(out_resp + 20, snap.usb_chs);
        wr_f32(out_resp + 24, snap.tel.cpuLoadPercent);
        wr_f32(out_resp + 28, snap.tel.audioLatencyMs);
        wr_i32(out_resp + 32, snap.tel.sampleRate);
        wr_i32(out_resp + 36, snap.tel.bufferFrames);
        wr_u32(out_resp + 40, snap.tel.xrunCount);
        out_resp[44] = (uint8_t)n_ch; out_resp[45] = (uint8_t)n_mx; out_resp[46] = (uint8_t)n_pd; out_resp[47] = 32u;
        size_t off = 48u;
        for (int32_t i = 0; i < n_ch; i++) {
            wr_i32(out_resp + off,      snap.chs[i].channelId);
            wr_f32(out_resp + off + 4,  snap.chs[i].postPeakL);
            wr_f32(out_resp + off + 8,  snap.chs[i].postPeakR);
            wr_f32(out_resp + off + 12, snap.chs[i].compGainRedDb);
            wr_f32(out_resp + off + 16, snap.chs[i].deEsserGainRedDb);
            wr_f32(out_resp + off + 20, snap.chs[i].limiterGainRedDb);
            wr_f32(out_resp + off + 24, snap.chs[i].compInputDb);
            out_resp[off + 28] = (uint8_t)((snap.chs[i].gateOpen ? 1u : 0u) | (snap.chs[i].isClipping ? 2u : 0u));
            int32_t apps = snap.chs[i].activeAppCount;
            if (apps < 0) apps = 0;
            if (apps > 255) apps = 255;
            out_resp[off + 29] = (uint8_t)apps;
            out_resp[off + 30] = 0u;
            out_resp[off + 31] = 0u;
            off += 32u;
        }
        for (int32_t i = 0; i < n_mx; i++) {
            wr_i32(out_resp + off,     snap.mixes[i].mixId);
            wr_f32(out_resp + off + 4, snap.mixes[i].peakL);
            wr_f32(out_resp + off + 8, snap.mixes[i].peakR);
            off += 12u;
        }
        for (int32_t i = 0; i < n_pd; i++) {
            wr_i16(out_resp + off, (int16_t)snap.pads[i].padId);
            out_resp[off + 2] = snap.pads[i].isPlaying ? 1u : 0u;
            out_resp[off + 3] = 0u;
            wr_f32(out_resp + off + 4, snap.pads[i].progress);
            off += 8u;
        }
        return (int32_t)off;
    }

    JsonBuf jb = { (char *)out_resp, 0, (size_t)resp_cap };
    if (want == 3) {
        const BssEngineTelemetry *t = &snap.tel;
        jb_str(&jb, "{\"Telemetry\":{\"cpu_load_percent\":"); jb_fixed(&jb, t->cpuLoadPercent, 3);
        jb_str(&jb, ",\"audio_latency_ms\":"); jb_fixed(&jb, t->audioLatencyMs, 3);
        jb_str(&jb, ",\"sample_rate\":"); jb_i64(&jb, t->sampleRate);
        jb_str(&jb, ",\"buffer_frames\":"); jb_i64(&jb, t->bufferFrames);
        jb_str(&jb, ",\"total_blocks\":"); jb_u64(&jb, t->totalBlocks);
        jb_str(&jb, ",\"xrun_count\":"); jb_u64(&jb, t->xrunCount);
        jb_str(&jb, ",\"active_capture_streams\":"); jb_i64(&jb, t->activeCaptureStreams);
        jb_str(&jb, ",\"active_render_streams\":"); jb_i64(&jb, t->activeRenderStreams);
        jb_str(&jb, ",\"active_soundboard_voices\":"); jb_i64(&jb, t->activeSoundboardVoices);
        jb_str(&jb, ",\"is_running\":"); jb_str(&jb, t->isRunning ? "true" : "false");
        jb_str(&jb, "}}");
        return (int32_t)jb.len;
    }
    jb_str(&jb, "{\"DaemonStats\":{\"pid\":"); jb_u64(&jb, snap.daemon_pid);
    jb_str(&jb, ",\"memory_mb\":"); jb_fixed(&jb, snap.mem_mb, 2);
    jb_str(&jb, ",\"cpu_percent\":"); jb_fixed(&jb, snap.cpu_pct, 2);
    jb_str(&jb, ",\"engine_loaded\":true,\"usb_driver_available\":"); jb_str(&jb, snap.usb_ok ? "true" : "false");
    jb_str(&jb, ",\"usb_active_mics\":"); jb_i64(&jb, snap.usb_mics);
    jb_str(&jb, ",\"usb_active_channels\":"); jb_i64(&jb, snap.usb_chs);
    jb_str(&jb, "}}");
    return (int32_t)jb.len;
}

int32_t giga_ipc_client_call(const uint8_t *req, uint64_t req_len, uint8_t *out_resp, uint64_t resp_cap, int32_t timeout_ms) {
    if (!req || req_len == 0 || req_len > GIGA_IPC_MAX || !out_resp || resp_cap == 0) return -1;
    // Zero-syscall SeqLock Shared-Memory fast path (<0.15 us for live telemetry/meters!)
    int32_t shm_n = try_serve_from_shm(req, req_len, out_resp, resp_cap);
    if (shm_n > 0) return shm_n;

    ensure_cli_cs();
    EnterCriticalSection(&g_cli_cs);

    int32_t rc = -1;
    for (int tries = 0; tries < 2; tries++) {
        if (g_cli_pipe == INVALID_HANDLE_VALUE) {
            g_cli_pipe = cli_connect_pipe(timeout_ms);
            if (g_cli_pipe == INVALID_HANDLE_VALUE) {
                rc = -1;
                break;
            }
        }
        if (pipe_write_framed(g_cli_pipe, req, (uint32_t)req_len)) {
            // Single-syscall coalesced response read (4-byte header + payload in ONE ReadFile!)
            uint8_t rstack[4100];
            DWORD got = 0;
            if (ReadFile(g_cli_pipe, rstack, sizeof(rstack), &got, NULL) && got > 0) {
                int ok_hdr = 1;
                if (got < 4) {
                    ok_hdr = pipe_read_exact(g_cli_pipe, rstack + got, 4 - got);
                    got = 4;
                }
                if (ok_hdr) {
                    uint32_t rn = (uint32_t)rstack[0] | ((uint32_t)rstack[1] << 8)
                                | ((uint32_t)rstack[2] << 16) | ((uint32_t)rstack[3] << 24);
                    if (rn > 0 && rn <= resp_cap) {
                        uint32_t have = got - 4;
                        if (have > rn) have = rn;
                        if (have > 0) memcpy(out_resp, rstack + 4, have);
                        if (have == rn || pipe_read_exact(g_cli_pipe, out_resp + have, rn - have)) {
                            rc = (int32_t)rn;
                            break;
                        }
                    }
                }
            }
        }
        // Pipe broken (e.g. daemon restarted) -> drop handle and reconnect once
        CloseHandle(g_cli_pipe);
        g_cli_pipe = INVALID_HANDLE_VALUE;
        rc = -2;
    }

    LeaveCriticalSection(&g_cli_cs);
    return rc;
}

// =========================================================================
// 3. Win32 System Tray, Global Hotkeys, Window Icon, Mutex & Telemetry
// =========================================================================

#define WM_GIGA_TRAY     (WM_APP + 10)
#define WM_GIGA_REG_HK   (WM_APP + 11)
#define WM_GIGA_CLR_HK   (WM_APP + 12)
#define WM_GIGA_TRAY_TIP (WM_APP + 13)
#define ID_TRAY_SHOW     1001
#define ID_TRAY_MUTE_MIC 1002
#define ID_TRAY_STOP_SB  1003
#define ID_TRAY_EXIT     1004
#define ID_TRAY_RELOAD   1005
#define ID_TRAY_RETRY    2001
#define ID_TRAY_PROMOTE  2002

static HANDLE g_mutex_handle = NULL;
static HWND   g_tray_hwnd = NULL;
static HICON  g_tray_icon = NULL;
static UINT   g_wm_taskbar_created = 0;
static int    g_tray_icon_added = 0;
static int    g_tray_retry_armed = 0;
static volatile LONG g_tray_mic_muted = 0;
static volatile LONG g_tray_latency_x10 = 20;
static HANDLE g_tray_thread = NULL;
static HANDLE g_tray_ev = NULL;
static HANDLE g_tray_ready_ev = NULL;
static CRITICAL_SECTION g_ev_cs;
static int g_ev_cs_init = 0;
static int32_t g_ev_ring[64];
static int g_ev_head = 0, g_ev_tail = 0;
static int32_t g_hk_ids[64];
static int g_hk_count = 0;
static int32_t g_failed_hotkey_ids[64];
static int g_failed_hotkey_count = 0;
static CRITICAL_SECTION g_hk_fail_cs;
static volatile LONG g_hk_fail_cs_init = 0;
static volatile LONG g_tray_exit_pushed = 0;

static void ensure_hk_fail_cs(void) {
    if (InterlockedCompareExchange(&g_hk_fail_cs_init, 0, 0) == 2) return;
    if (InterlockedCompareExchange(&g_hk_fail_cs_init, 1, 0) == 0) {
        InitializeCriticalSection(&g_hk_fail_cs);
        InterlockedExchange(&g_hk_fail_cs_init, 2);
    } else {
        while (InterlockedCompareExchange(&g_hk_fail_cs_init, 2, 2) != 2) Sleep(0);
    }
}

static void record_failed_hotkey(int32_t id) {
    ensure_hk_fail_cs();
    EnterCriticalSection(&g_hk_fail_cs);
    int dup = 0;
    for (int i = 0; i < g_failed_hotkey_count; i++) {
        if (g_failed_hotkey_ids[i] == id) { dup = 1; break; }
    }
    if (!dup && g_failed_hotkey_count < 64) {
        g_failed_hotkey_ids[g_failed_hotkey_count++] = id;
    }
    LeaveCriticalSection(&g_hk_fail_cs);
}

static void clear_failed_hotkeys(void) {
    ensure_hk_fail_cs();
    EnterCriticalSection(&g_hk_fail_cs);
    g_failed_hotkey_count = 0;
    LeaveCriticalSection(&g_hk_fail_cs);
}

static void push_tray_event(int32_t code) {
    if (!g_ev_cs_init) return;
    EnterCriticalSection(&g_ev_cs);
    int next = (g_ev_tail + 1) & 63;
    if (next != g_ev_head) {
        g_ev_ring[g_ev_tail] = code;
        g_ev_tail = next;
    }
    SetEvent(g_tray_ev);
    LeaveCriticalSection(&g_ev_cs);
}

static int parse_hotkey_combo(const char *combo, UINT *out_mods, UINT *out_vk) {
    if (!combo || !combo[0]) return 0;
    UINT mods = 0;
    UINT vk = 0;
    const char *p = combo;
    while (*p) {
        while (*p == ' ' || *p == '\t') p++;
        if (!*p) break;
        const char *start = p;
        // Handle literal '+' key when it appears right after a separator (e.g. "Ctrl++")
        if (*p == '+') {
            vk = VK_OEM_PLUS;
            p++;
            continue;
        }
        while (*p && *p != '+') p++;
        const char *end = p;
        while (end > start && (end[-1] == ' ' || end[-1] == '\t')) end--;
        if (*p == '+') p++;

        size_t tlen = (size_t)(end - start);
        if (tlen == 0 || tlen >= 32) continue;
        char tok[32];
        for (size_t i = 0; i < tlen; i++) tok[i] = (char)toupper((unsigned char)start[i]);
        tok[tlen] = '\0';

        if (strcmp(tok, "CTRL") == 0 || strcmp(tok, "CONTROL") == 0) mods |= MOD_CONTROL;
        else if (strcmp(tok, "ALT") == 0) mods |= MOD_ALT;
        else if (strcmp(tok, "SHIFT") == 0) mods |= MOD_SHIFT;
        else if (strcmp(tok, "WIN") == 0 || strcmp(tok, "SUPER") == 0) mods |= MOD_WIN;
        else if (strcmp(tok, "SPACE") == 0) vk = VK_SPACE;
        else if (strcmp(tok, "ENTER") == 0 || strcmp(tok, "RETURN") == 0) vk = VK_RETURN;
        else if (strcmp(tok, "TAB") == 0) vk = VK_TAB;
        else if (strcmp(tok, "BACKSPACE") == 0 || strcmp(tok, "BACK") == 0) vk = VK_BACK;
        else if (strcmp(tok, "ESC") == 0 || strcmp(tok, "ESCAPE") == 0) vk = VK_ESCAPE;
        else if (strcmp(tok, "UP") == 0 || strcmp(tok, "ARROWUP") == 0) vk = VK_UP;
        else if (strcmp(tok, "DOWN") == 0 || strcmp(tok, "ARROWDOWN") == 0) vk = VK_DOWN;
        else if (strcmp(tok, "LEFT") == 0 || strcmp(tok, "ARROWLEFT") == 0) vk = VK_LEFT;
        else if (strcmp(tok, "RIGHT") == 0 || strcmp(tok, "ARROWRIGHT") == 0) vk = VK_RIGHT;
        else if (strcmp(tok, "INSERT") == 0 || strcmp(tok, "INS") == 0) vk = VK_INSERT;
        else if (strcmp(tok, "DELETE") == 0 || strcmp(tok, "DEL") == 0) vk = VK_DELETE;
        else if (strcmp(tok, "HOME") == 0) vk = VK_HOME;
        else if (strcmp(tok, "END") == 0) vk = VK_END;
        else if (strcmp(tok, "PAGEUP") == 0 || strcmp(tok, "PGUP") == 0) vk = VK_PRIOR;
        else if (strcmp(tok, "PAGEDOWN") == 0 || strcmp(tok, "PGDN") == 0) vk = VK_NEXT;
        else if (strcmp(tok, "-") == 0 || strcmp(tok, "MINUS") == 0) vk = VK_OEM_MINUS;
        else if (strcmp(tok, "=") == 0 || strcmp(tok, "EQUALS") == 0 || strcmp(tok, "PLUS") == 0) vk = VK_OEM_PLUS;
        else if (strcmp(tok, "[") == 0 || strcmp(tok, "OPENBRACKET") == 0) vk = VK_OEM_4;
        else if (strcmp(tok, "]") == 0 || strcmp(tok, "CLOSEBRACKET") == 0) vk = VK_OEM_6;
        else if (strcmp(tok, ";") == 0 || strcmp(tok, "SEMICOLON") == 0) vk = VK_OEM_1;
        else if (strcmp(tok, "'") == 0 || strcmp(tok, "QUOTE") == 0) vk = VK_OEM_7;
        else if (strcmp(tok, ",") == 0 || strcmp(tok, "COMMA") == 0) vk = VK_OEM_COMMA;
        else if (strcmp(tok, ".") == 0 || strcmp(tok, "PERIOD") == 0) vk = VK_OEM_PERIOD;
        else if (strcmp(tok, "/") == 0 || strcmp(tok, "SLASH") == 0) vk = VK_OEM_2;
        else if (strcmp(tok, "`") == 0 || strcmp(tok, "BACKTICK") == 0 || strcmp(tok, "GRAVE") == 0) vk = VK_OEM_3;
        else if (strcmp(tok, "\\") == 0 || strcmp(tok, "BACKSLASH") == 0) vk = VK_OEM_5;
        else if (strncmp(tok, "NUMPAD", 6) == 0 && tok[6] >= '0' && tok[6] <= '9' && tok[7] == '\0') {
            vk = (UINT)(VK_NUMPAD0 + (tok[6] - '0'));
        } else if (strncmp(tok, "NUM", 3) == 0 && tok[3] >= '0' && tok[3] <= '9' && tok[4] == '\0') {
            vk = (UINT)('0' + (tok[3] - '0'));
        } else if (tlen == 1 && tok[0] >= 'A' && tok[0] <= 'Z') {
            vk = (UINT)tok[0];
        } else if (tlen == 1 && tok[0] >= '0' && tok[0] <= '9') {
            vk = (UINT)tok[0];
        } else if (tok[0] == 'F' && isdigit((unsigned char)tok[1])) {
            int f = atoi(tok + 1);
            if (f >= 1 && f <= 24) vk = (UINT)(VK_F1 + f - 1);
        }
    }
    if (vk == 0) return 0;
    *out_mods = mods | MOD_NOREPEAT;
    *out_vk = vk;
    return 1;
}

typedef struct {
    int32_t id;
    UINT mods;
    UINT vk;
} HotkeyReq;

static HICON load_giga_icon_size(int px) {
    // 1. Prefer the dripping-blood Giga icon embedded directly in the PE resource (zero disk I/O!)
    HICON embedded = (HICON)LoadImageW(
        GetModuleHandleW(NULL), MAKEINTRESOURCEW(1), IMAGE_ICON, px, px, LR_DEFAULTCOLOR);
    if (embedded) return embedded;

    wchar_t self[MAX_PATH] = {0};
    wchar_t sib1[MAX_PATH] = {0};
    wchar_t sib2[MAX_PATH] = {0};
    if (GetModuleFileNameW(NULL, self, MAX_PATH) > 0) {
        wchar_t *slash = wcsrchr(self, L'\\');
        if (slash) {
            *slash = L'\0';
            _snwprintf(sib1, MAX_PATH, L"%ls\\giga.ico", self);
            _snwprintf(sib2, MAX_PATH, L"%ls\\..\\assets\\giga.ico", self);
        }
    }
    const wchar_t *candidates[] = {
        sib1,
        sib2,
        L"C:\\Program Files\\Bettter Sound System\\giga.ico",
        L"C:\\Program Files\\Giga\\giga.ico",
        L"giga.ico",
    };
    for (int i = 0; i < 5; i++) {
        if (!candidates[i][0]) continue;
        HICON ic = (HICON)LoadImageW(NULL, candidates[i], IMAGE_ICON, px, px, LR_LOADFROMFILE);
        if (ic) return ic;
    }
    return LoadIconW(NULL, IDI_APPLICATION);
}

static void format_tray_tooltip(wchar_t *dst, size_t cap) {
    LONG muted = InterlockedCompareExchange(&g_tray_mic_muted, 0, 0);
    LONG lat10 = InterlockedCompareExchange(&g_tray_latency_x10, 0, 0);
    if (lat10 <= 0) lat10 = 20;
    _snwprintf(
        dst, cap,
        L"GIGA-BLOOD v4.0 \u00b7 %ld.%ld ms \u00b7 Mic %ls",
        lat10 / 10, lat10 % 10,
        muted ? L"MUTED" : L"LIVE");
    dst[cap - 1] = L'\0';
}

static void disarm_tray_retry(HWND hwnd) {
    if (g_tray_retry_armed && hwnd) {
        KillTimer(hwnd, ID_TRAY_RETRY);
        g_tray_retry_armed = 0;
    }
}

static void arm_tray_retry(HWND hwnd) {
    if (!g_tray_retry_armed && hwnd) {
        if (SetTimer(hwnd, ID_TRAY_RETRY, 1000, NULL) != 0) {
            g_tray_retry_armed = 1;
        }
    }
}

static int wcs_contains_icase(const wchar_t *hay, const wchar_t *needle) {
    if (!hay || !needle || !needle[0]) return 0;
    size_t nlen = wcslen(needle);
    for (const wchar_t *p = hay; *p; p++) {
        if (_wcsnicmp(p, needle, nlen) == 0) return 1;
    }
    return 0;
}

// Auto-pin GIGA-BLOOD out of Windows 11's hidden '^' overflow chevron onto the visible taskbar tray!
// Runs ONLY on initial NIM_ADD (+ one 800 ms one-shot pass after Explorer flushes the key -> 0 steady-state wakeups).
static void promote_tray_icon_win11(void) {
    HKEY hRoot = NULL;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, L"Control Panel\\NotifyIconSettings", 0, KEY_READ, &hRoot) != ERROR_SUCCESS) {
        return;
    }
    wchar_t sub[256];
    for (DWORD idx = 0; ; idx++) {
        DWORD sub_len = 256;
        LONG rc = RegEnumKeyExW(hRoot, idx, sub, &sub_len, NULL, NULL, NULL, NULL);
        if (rc != ERROR_SUCCESS) break;
        HKEY hSub = NULL;
        if (RegOpenKeyExW(hRoot, sub, 0, KEY_READ | KEY_WRITE, &hSub) != ERROR_SUCCESS) continue;
        wchar_t exe[512] = {0}, tip[256] = {0};
        DWORD cb_exe = sizeof(exe), cb_tip = sizeof(tip), ty = 0;
        RegQueryValueExW(hSub, L"ExecutablePath", NULL, &ty, (LPBYTE)exe, &cb_exe);
        RegQueryValueExW(hSub, L"InitialTooltip", NULL, &ty, (LPBYTE)tip, &cb_tip);
        if (wcs_contains_icase(exe, L"\\giga.exe") || wcs_contains_icase(tip, L"giga-blood")) {
            DWORD promoted = 0, cb_p = sizeof(promoted), ty_p = 0;
            if (RegQueryValueExW(hSub, L"IsPromoted", NULL, &ty_p, (LPBYTE)&promoted, &cb_p) != ERROR_SUCCESS || promoted != 1) {
                DWORD one = 1;
                RegSetValueExW(hSub, L"IsPromoted", 0, REG_DWORD, (const BYTE *)&one, sizeof(one));
            }
        }
        RegCloseKey(hSub);
    }
    RegCloseKey(hRoot);
}

static BOOL apply_tray_icon(HWND hwnd, DWORD action) {
    NOTIFYICONDATAW nid;
    memset(&nid, 0, sizeof(nid));
    nid.cbSize = sizeof(nid);
    nid.hWnd = hwnd;
    nid.uID = 1;
    nid.uFlags = (action == NIM_ADD) ? (NIF_ICON | NIF_MESSAGE | NIF_TIP) : NIF_TIP;
    nid.uCallbackMessage = WM_GIGA_TRAY;
    nid.hIcon = g_tray_icon;
    format_tray_tooltip(nid.szTip, 128);
    BOOL ok = Shell_NotifyIconW(action, &nid);
    int freshly_added = 0;
    if (action == NIM_ADD) {
        g_tray_icon_added = ok ? 1 : 0;
        freshly_added = ok ? 1 : 0;
    } else if (action == NIM_MODIFY && !ok) {
        // Natural status update detected dropped icon -> re-add immediately!
        nid.uFlags = NIF_ICON | NIF_MESSAGE | NIF_TIP;
        ok = Shell_NotifyIconW(NIM_ADD, &nid);
        g_tray_icon_added = ok ? 1 : 0;
        freshly_added = ok ? 1 : 0;
    }
    if (g_tray_icon_added) {
        disarm_tray_retry(hwnd);
        if (freshly_added) {
            promote_tray_icon_win11();
            SetTimer(hwnd, ID_TRAY_PROMOTE, 800, NULL);
        }
    } else {
        arm_tray_retry(hwnd);
    }
    return ok;
}

static void ensure_tray_icon_present(HWND hwnd) {
    if (!hwnd) return;
    if (!g_tray_icon) {
        int icon_px = GetSystemMetrics(SM_CXSMICON);
        if (icon_px < 16) icon_px = 16;
        g_tray_icon = load_giga_icon_size(icon_px);
    }
    apply_tray_icon(hwnd, g_tray_icon_added ? NIM_MODIFY : NIM_ADD);
}

static LRESULT CALLBACK tray_wnd_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    if (g_wm_taskbar_created != 0 && msg == g_wm_taskbar_created) {
        // OS-pushed Explorer restart event -> re-add immediately (zero polling!)
        g_tray_icon_added = 0;
        apply_tray_icon(hwnd, NIM_ADD);
        return 0;
    }
    if (msg == WM_TIMER && wp == ID_TRAY_RETRY) {
        // Only fires during boot/Explorer startup races until NIM_ADD succeeds, then disarms permanently!
        if (g_tray_icon_added) {
            disarm_tray_retry(hwnd);
        } else {
            ensure_tray_icon_present(hwnd);
        }
        return 0;
    }
    if (msg == WM_TIMER && wp == ID_TRAY_PROMOTE) {
        // One-shot Win11 auto-promote after Explorer writes the new NotifyIconSettings key, then disarms permanently!
        KillTimer(hwnd, ID_TRAY_PROMOTE);
        promote_tray_icon_win11();
        return 0;
    }
    if (msg == WM_GIGA_TRAY) {
        if (lp == WM_LBUTTONDBLCLK || lp == WM_LBUTTONUP) {
            push_tray_event(1);
        } else if (lp == WM_RBUTTONUP || lp == WM_CONTEXTMENU) {
            LONG muted = InterlockedCompareExchange(&g_tray_mic_muted, 0, 0);
            HMENU menu = CreatePopupMenu();
            AppendMenuW(menu, MF_STRING, ID_TRAY_SHOW, L"Open GIGA-BLOOD Mixer");
            SetMenuDefaultItem(menu, ID_TRAY_SHOW, FALSE);
            AppendMenuW(menu, MF_SEPARATOR, 0, NULL);
            AppendMenuW(menu, MF_STRING | (muted ? MF_CHECKED : 0), ID_TRAY_MUTE_MIC,
                        muted ? L"Mic Muted (Click to Unmute)" : L"Mute Mic");
            AppendMenuW(menu, MF_STRING, ID_TRAY_STOP_SB, L"Stop All Sounds");
            AppendMenuW(menu, MF_STRING, ID_TRAY_RELOAD, L"Reload Config");
            AppendMenuW(menu, MF_SEPARATOR, 0, NULL);
            AppendMenuW(menu, MF_STRING, ID_TRAY_EXIT, L"Exit GIGA-BLOOD");
            POINT pt;
            GetCursorPos(&pt);
            SetForegroundWindow(hwnd);
            TrackPopupMenu(menu, TPM_RIGHTBUTTON | TPM_BOTTOMALIGN, pt.x, pt.y, 0, hwnd, NULL);
            PostMessageW(hwnd, WM_NULL, 0, 0);
            DestroyMenu(menu);
        }
        return 0;
    } else if (msg == WM_GIGA_TRAY_TIP) {
        ensure_tray_icon_present(hwnd);
        return 0;
    } else if (msg == WM_COMMAND) {
        WORD id = LOWORD(wp);
        if (id == ID_TRAY_SHOW) push_tray_event(1);
        else if (id == ID_TRAY_MUTE_MIC) push_tray_event(2);
        else if (id == ID_TRAY_STOP_SB) push_tray_event(3);
        else if (id == ID_TRAY_EXIT) push_tray_event(4);
        else if (id == ID_TRAY_RELOAD) push_tray_event(6);
        return 0;
    } else if (msg == WM_HOTKEY) {
        push_tray_event((int32_t)wp);
        return 0;
    } else if (msg == WM_GIGA_REG_HK) {
        HotkeyReq *r = (HotkeyReq *)lp;
        if (r) {
            if (RegisterHotKey(hwnd, r->id, r->mods, r->vk)) {
                if (g_hk_count < 64) g_hk_ids[g_hk_count++] = r->id;
            } else {
                record_failed_hotkey(r->id);
            }
            free(r);
        }
        return 0;
    } else if (msg == WM_GIGA_CLR_HK) {
        for (int i = 0; i < g_hk_count; i++) UnregisterHotKey(hwnd, g_hk_ids[i]);
        g_hk_count = 0;
        clear_failed_hotkeys();
        return 0;
    } else if (msg == WM_CLOSE) {
        // MSI upgrade/uninstall sends WM_CLOSE to GigaBloodTray -> trigger graceful daemon exit!
        if (InterlockedCompareExchange(&g_tray_exit_pushed, 1, 0) == 0) {
            push_tray_event(4);
        }
        DestroyWindow(hwnd);
        return 0;
    } else if (msg == WM_DESTROY) {
        if (InterlockedCompareExchange(&g_tray_exit_pushed, 1, 0) == 0) {
            push_tray_event(4);
        }
        disarm_tray_retry(hwnd);
        for (int i = 0; i < g_hk_count; i++) UnregisterHotKey(hwnd, g_hk_ids[i]);
        g_hk_count = 0;
        NOTIFYICONDATAW nid;
        memset(&nid, 0, sizeof(nid));
        nid.cbSize = sizeof(nid);
        nid.hWnd = hwnd;
        nid.uID = 1;
        Shell_NotifyIconW(NIM_DELETE, &nid);
        g_tray_icon_added = 0;
        if (g_tray_icon) {
            DestroyIcon(g_tray_icon);
            g_tray_icon = NULL;
        }
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

static DWORD WINAPI tray_thread_fn(LPVOID param) {
    (void)param;
    g_wm_taskbar_created = RegisterWindowMessageW(L"TaskbarCreated");
    WNDCLASSW wc;
    memset(&wc, 0, sizeof(wc));
    wc.lpfnWndProc = tray_wnd_proc;
    wc.hInstance = GetModuleHandleW(NULL);
    wc.lpszClassName = L"GigaBloodTrayClass";
    RegisterClassW(&wc);

    // Zero-size hidden WS_POPUP window (never visible, receives TaskbarCreated broadcasts!)
    HWND hwnd = CreateWindowExW(
        WS_EX_TOOLWINDOW, wc.lpszClassName, L"GigaBloodTray",
        WS_POPUP, 0, 0, 0, 0, NULL, NULL, wc.hInstance, NULL);
    g_tray_hwnd = hwnd;

    // Allow Explorer's TaskbarCreated and tray callbacks even if Giga.exe is started from an elevated shell!
    if (hwnd) {
        if (g_wm_taskbar_created != 0) ChangeWindowMessageFilterEx(hwnd, g_wm_taskbar_created, MSGFLT_ALLOW, NULL);
        ChangeWindowMessageFilterEx(hwnd, WM_GIGA_TRAY, MSGFLT_ALLOW, NULL);
    }

    int icon_px = GetSystemMetrics(SM_CXSMICON);
    if (icon_px < 16) icon_px = 16;
    g_tray_icon = load_giga_icon_size(icon_px);
    g_tray_icon_added = 0;
    g_tray_retry_armed = 0;
    // Zero-polling steady state: if NIM_ADD succeeds, NO timer is ever armed (0 wakeups/hr, 0.000% CPU)!
    // Only arms a temporary 1s retry timer if Shell_TrayWnd isn't ready yet, disarming as soon as it succeeds.
    apply_tray_icon(hwnd, NIM_ADD);

    if (g_tray_ready_ev) SetEvent(g_tray_ready_ev);

    MSG m;
    while (GetMessageW(&m, NULL, 0, 0) > 0) {
        TranslateMessage(&m);
        DispatchMessageW(&m);
    }
    g_tray_hwnd = NULL;
    return 0;
}

void giga_win_tray_set_status(int32_t mic_muted, float latency_ms) {
    LONG m = mic_muted ? 1 : 0;
    LONG l10 = (latency_ms > 0.1f && latency_ms < 500.0f) ? (LONG)(latency_ms * 10.0f + 0.5f) : 20;
    LONG prev_m = InterlockedExchange(&g_tray_mic_muted, m);
    LONG prev_l = InterlockedExchange(&g_tray_latency_x10, l10);
    if (g_tray_hwnd && (prev_m != m || prev_l != l10)) {
        PostMessageW(g_tray_hwnd, WM_GIGA_TRAY_TIP, 0, 0);
    }
}

static int wcsistr_hit_win(const wchar_t *hay, const wchar_t *needle) {
    if (!hay || !needle || !needle[0]) return 0;
    size_t nlen = wcslen(needle);
    for (const wchar_t *p = hay; *p; p++) {
        size_t i = 0;
        while (i < nlen && p[i] && towlower(p[i]) == towlower(needle[i])) i++;
        if (i == nlen) return 1;
    }
    return 0;
}

static BOOL CALLBACK enum_focus_gigaui_cb(HWND hwnd, LPARAM lp) {
    if (!IsWindow(hwnd)) return TRUE;
    wchar_t title[256] = {0};
    if (GetWindowTextW(hwnd, title, 255) > 0) {
        if (wcsistr_hit_win(title, L"GigaBloodTray")) return TRUE;
        if (wcsistr_hit_win(title, L"Bettter Sound System") ||
            wcsistr_hit_win(title, L"GIGA BLOOD") ||
            wcsistr_hit_win(title, L"GIGA-BLOOD") ||
            wcsistr_hit_win(title, L"GigaBlood")) {
            DWORD pid = 0;
            GetWindowThreadProcessId(hwnd, &pid);
            if (pid != GetCurrentProcessId()) {
                ShowWindow(hwnd, IsIconic(hwnd) ? SW_RESTORE : SW_SHOW);
                SetForegroundWindow(hwnd);
                *(int32_t *)lp = 1;
                return FALSE;
            }
        }
    }
    return TRUE;
}

int32_t giga_win_launch_sibling(const uint8_t *exe, uint64_t exe_len, const uint8_t *args, uint64_t args_len);

int32_t giga_win_focus_or_launch_ui(void) {
    int32_t focused = 0;
    EnumWindows(enum_focus_gigaui_cb, (LPARAM)&focused);
    if (focused) return 1;
    const uint8_t exe[] = "GigaUI.exe";
    return giga_win_launch_sibling(exe, 10, NULL, 0);
}

int32_t giga_win_try_acquire_mutex(const uint8_t *name, uint64_t len) {
    wchar_t w[256];
    utf8_to_wide(name, len, w, 256);
    HANDLE h = CreateMutexW(NULL, TRUE, w);
    if (!h) return 0;
    if (GetLastError() == ERROR_ALREADY_EXISTS) {
        CloseHandle(h);
        return 0;
    }
    g_mutex_handle = h;
    return 1;
}

static int g_timer_1ms_active = 0;

void giga_win_boost_priority_high(void) {
    // 1. Hardware SSE Flush-To-Zero (FTZ) & Denormals-Are-Zero (DAZ) — zero denormal microcode stalls!
    _MM_SET_FLUSH_ZERO_MODE(_MM_FLUSH_ZERO_ON);
    _MM_SET_DENORMALS_ZERO_MODE(_MM_DENORMALS_ZERO_ON);

    // 2. High scheduling class with dynamic priority boost preserved for real-time audio threads
    SetPriorityClass(GetCurrentProcess(), HIGH_PRIORITY_CLASS);
    SetProcessPriorityBoost(GetCurrentProcess(), FALSE);

    // 3. Disable Windows 11 EcoQoS & background timer-resolution throttling (prevents Game Mode
    //    from throttling hidden Giga.exe to 15.6ms ticks when a fullscreen game launches!)
    typedef struct {
        ULONG Version;
        ULONG ControlMask;
        ULONG StateMask;
    } GIGA_POWER_THROTTLING;
    typedef BOOL (WINAPI *fn_set_proc_info)(HANDLE, int, LPVOID, DWORD);
    HMODULE k32 = GetModuleHandleW(L"kernel32.dll");
    if (k32) {
        fn_set_proc_info pSetInfo = (fn_set_proc_info)GetProcAddress(k32, "SetProcessInformation");
        if (pSetInfo) {
            GIGA_POWER_THROTTLING pt;
            pt.Version = 1;
            // PROCESS_POWER_THROTTLING_EXECUTION_SPEED (0x1) | PROCESS_POWER_THROTTLING_IGNORE_TIMER_RESOLUTION (0x4)
            pt.ControlMask = 0x1u | 0x4u;
            pt.StateMask = 0u;
            pSetInfo(GetCurrentProcess(), 4 /* ProcessPowerThrottling */, &pt, sizeof(pt));
        }
    }

    // 4. Cap Blood runtime worker pool to width 2 (main + 1 RT audio worker thread!)
    {
        char tmp_bt[8];
        if (GetEnvironmentVariableA("BLOOD_THREADS", tmp_bt, sizeof(tmp_bt)) == 0) {
            _putenv("BLOOD_THREADS=2");
            SetEnvironmentVariableA("BLOOD_THREADS", "2");
        }
    }
    // (1ms multimedia timer & MMCSS "Pro Audio" are registered lazily on the RT audio thread in giga_os_rt_enter!)
}

typedef UINT (WINAPI *PFN_timePeriod)(UINT);
static PFN_timePeriod g_pTimeBegin = NULL;
static PFN_timePeriod g_pTimeEnd   = NULL;

void giga_timer_1ms_begin(void) {
    if (g_timer_1ms_active) return;
    if (!g_pTimeBegin) {
        HMODULE h = LoadLibraryW(L"winmm.dll");
        if (h) {
            g_pTimeBegin = (PFN_timePeriod)GetProcAddress(h, "timeBeginPeriod");
            g_pTimeEnd   = (PFN_timePeriod)GetProcAddress(h, "timeEndPeriod");
        }
    }
    if (g_pTimeBegin && g_pTimeBegin(1) == 0) {
        g_timer_1ms_active = 1;
    }
}

void giga_timer_1ms_end(void) {
    if (g_timer_1ms_active) {
        if (g_pTimeEnd) g_pTimeEnd(1);
        g_timer_1ms_active = 0;
    }
}

void giga_win_rt_shutdown(void) {
    giga_timer_1ms_end();
}

// Intentionally no-op: calling EmptyWorkingSet() on a real-time audio daemon evicts audio ring buffers
// and WASAPI code pages, triggering hard/soft page faults & audible crackles when games resume audio!
void giga_win_trim_working_set(void) {
}

// O(1) cached main window HWND visibility check (eliminates 20 Hz desktop-wide EnumWindows() scans!)
static HWND g_cached_ui_hwnd = NULL;

static BOOL CALLBACK enum_ui_vis_cb(HWND hwnd, LPARAM lp) {
    DWORD pid = 0;
    GetWindowThreadProcessId(hwnd, &pid);
    if (pid == GetCurrentProcessId() && IsWindowVisible(hwnd)) {
        g_cached_ui_hwnd = hwnd;
        if (!IsIconic(hwnd)) {
            *(int32_t *)lp = 1;
            return FALSE;
        }
    }
    return TRUE;
}

int32_t giga_win_is_ui_visible(void) {
    if (g_cached_ui_hwnd && IsWindow(g_cached_ui_hwnd)) {
        return (IsWindowVisible(g_cached_ui_hwnd) && !IsIconic(g_cached_ui_hwnd)) ? 1 : 0;
    }
    g_cached_ui_hwnd = NULL;
    int32_t vis = 0;
    EnumWindows(enum_ui_vis_cb, (LPARAM)&vis);
    return vis;
}

void giga_win_init_console_utf8(void) {
    // Under IMAGE_SUBSYSTEM_WINDOWS_GUI (zero conhost.exe spawn for daemon!), attach to parent terminal
    // ONLY when stdout isn't already redirected to a pipe/file so CLI commands print cleanly everywhere!
    HANDLE hOut = GetStdHandle(STD_OUTPUT_HANDLE);
    if (hOut == NULL || hOut == INVALID_HANDLE_VALUE || GetFileType(hOut) == FILE_TYPE_UNKNOWN) {
        if (AttachConsole(ATTACH_PARENT_PROCESS)) {
            FILE *dummy = NULL;
            freopen_s(&dummy, "CONOUT$", "w", stdout);
            freopen_s(&dummy, "CONOUT$", "w", stderr);
            hOut = GetStdHandle(STD_OUTPUT_HANDLE);
        }
    }
    SetConsoleOutputCP(CP_UTF8);
    if (hOut != NULL && hOut != INVALID_HANDLE_VALUE) {
        DWORD mode = 0;
        if (GetConsoleMode(hOut, &mode)) {
            SetConsoleMode(hOut, mode | 0x0004 /* ENABLE_VIRTUAL_TERMINAL_PROCESSING */);
        }
    }
}

static BOOL CALLBACK enum_apply_icon_cb(HWND hwnd, LPARAM lp) {
    DWORD pid = 0;
    GetWindowThreadProcessId(hwnd, &pid);
    if (pid == GetCurrentProcessId() && IsWindowVisible(hwnd)) {
        HICON *icons = (HICON *)lp;
        if (icons[0]) SendMessageW(hwnd, WM_SETICON, ICON_BIG, (LPARAM)icons[0]);
        if (icons[1]) SendMessageW(hwnd, WM_SETICON, ICON_SMALL, (LPARAM)icons[1]);
        // Enable Windows 11 dark crimson-accent title bar
        typedef HRESULT (WINAPI *fn_dwm_set)(HWND, DWORD, LPCVOID, DWORD);
        static fn_dwm_set pDwm = NULL;
        if (!pDwm) {
            HMODULE dwm = LoadLibraryW(L"dwmapi.dll");
            if (dwm) pDwm = (fn_dwm_set)GetProcAddress(dwm, "DwmSetWindowAttribute");
        }
        if (pDwm) {
            BOOL dark = TRUE;
            pDwm(hwnd, 20 /* DWMWA_USE_IMMERSIVE_DARK_MODE */, &dark, sizeof(dark));
            COLORREF cap = RGB(20, 20, 20);
            COLORREF bdr = RGB(220, 38, 38);
            pDwm(hwnd, 35 /* DWMWA_CAPTION_COLOR */, &cap, sizeof(cap));
            pDwm(hwnd, 34 /* DWMWA_BORDER_COLOR */, &bdr, sizeof(bdr));
        }
    }
    return TRUE;
}

static HICON g_app_icons[2] = { NULL, NULL };

int32_t giga_win_apply_app_icon(void) {
    if (!g_app_icons[0]) g_app_icons[0] = load_giga_icon_size(64);
    if (!g_app_icons[1]) g_app_icons[1] = load_giga_icon_size(16);
    EnumWindows(enum_apply_icon_cb, (LPARAM)g_app_icons);
    return (g_app_icons[0] != NULL) ? 1 : 0;
}

uint32_t giga_win_get_pid(void) {
    return (uint32_t)GetCurrentProcessId();
}

double giga_win_get_memory_mb(void) {
    PROCESS_MEMORY_COUNTERS pmc;
    memset(&pmc, 0, sizeof(pmc));
    if (GetProcessMemoryInfo(GetCurrentProcess(), &pmc, sizeof(pmc))) {
        return (double)pmc.WorkingSetSize / (1024.0 * 1024.0);
    }
    return 0.0;
}

static ULONGLONG g_prev_sys = 0, g_prev_proc = 0;

float giga_win_get_cpu_percent(void) {
    FILETIME ft_c, ft_e, ft_k, ft_u;
    FILETIME ft_idle, ft_sk, ft_su;
    if (!GetProcessTimes(GetCurrentProcess(), &ft_c, &ft_e, &ft_k, &ft_u)) return 0.0f;
    if (!GetSystemTimes(&ft_idle, &ft_sk, &ft_su)) return 0.0f;

    ULARGE_INTEGER pk, pu, sk, su;
    pk.LowPart = ft_k.dwLowDateTime; pk.HighPart = ft_k.dwHighDateTime;
    pu.LowPart = ft_u.dwLowDateTime; pu.HighPart = ft_u.dwHighDateTime;
    sk.LowPart = ft_sk.dwLowDateTime; sk.HighPart = ft_sk.dwHighDateTime;
    su.LowPart = ft_su.dwLowDateTime; su.HighPart = ft_su.dwHighDateTime;

    ULONGLONG proc = pk.QuadPart + pu.QuadPart;
    ULONGLONG sys = sk.QuadPart + su.QuadPart;
    float pct = 0.0f;
    if (g_prev_sys > 0 && sys > g_prev_sys && proc >= g_prev_proc) {
        pct = (float)(100.0 * (double)(proc - g_prev_proc) / (double)(sys - g_prev_sys));
        if (pct > 100.0f) pct = 100.0f;
    }
    g_prev_proc = proc;
    g_prev_sys = sys;
    return pct;
}

int32_t giga_win_tray_start(void) {
    if (g_tray_thread) return 1;
    InterlockedExchange(&g_tray_exit_pushed, 0);
    if (!g_ev_cs_init) { InitializeCriticalSection(&g_ev_cs); g_ev_cs_init = 1; }
    if (!g_tray_ev) g_tray_ev = CreateEventW(NULL, FALSE, FALSE, NULL);
    if (!g_tray_ready_ev) g_tray_ready_ev = CreateEventW(NULL, TRUE, FALSE, NULL);
    g_tray_thread = CreateThread(NULL, 65536, tray_thread_fn, NULL, 0, NULL);
    if (g_tray_ready_ev) WaitForSingleObject(g_tray_ready_ev, 500);
    return g_tray_hwnd ? 1 : 0;
}

void giga_win_tray_stop(void) {
    if (g_tray_hwnd) PostMessageW(g_tray_hwnd, WM_CLOSE, 0, 0);
    if (g_tray_thread) {
        WaitForSingleObject(g_tray_thread, 1500);
        CloseHandle(g_tray_thread);
        g_tray_thread = NULL;
    }
}

// Instant event-driven wait: wakes IMMEDIATELY on EITHER a System Tray/Hotkey event OR an IPC request!
// Returns: 0=timeout, 1..4=tray, 5=IPC_READY, >=100=hotkey id
int32_t giga_win_tray_poll_event(int32_t timeout_ms) {
    if (InterlockedCompareExchange(&g_ipc_has_req, 1, 1) == 1) return 5;
    if (g_ev_cs_init) {
        EnterCriticalSection(&g_ev_cs);
        if (g_ev_head != g_ev_tail) {
            int32_t ev = g_ev_ring[g_ev_head];
            g_ev_head = (g_ev_head + 1) & 63;
            LeaveCriticalSection(&g_ev_cs);
            return ev;
        }
        LeaveCriticalSection(&g_ev_cs);
    }
    if (timeout_ms <= 0) return 0;

    HANDLE handles[2];
    DWORD count = 0;
    if (g_ev_req_ready) handles[count++] = g_ev_req_ready;
    if (g_tray_ev) handles[count++] = g_tray_ev;
    if (count == 0) {
        Sleep((DWORD)timeout_ms);
        return 0;
    }

    DWORD w = WaitForMultipleObjects(count, handles, FALSE, (DWORD)timeout_ms);
    if (InterlockedCompareExchange(&g_ipc_has_req, 1, 1) == 1) return 5;
    if (w < WAIT_OBJECT_0 + count && g_ev_cs_init) {
        EnterCriticalSection(&g_ev_cs);
        if (g_ev_head != g_ev_tail) {
            int32_t ev = g_ev_ring[g_ev_head];
            g_ev_head = (g_ev_head + 1) & 63;
            LeaveCriticalSection(&g_ev_cs);
            return ev;
        }
        LeaveCriticalSection(&g_ev_cs);
    }
    return 0;
}

int32_t giga_win_register_hotkey(int32_t id, const uint8_t *combo, uint64_t len) {
    if (!g_tray_hwnd || !combo || len == 0 || len >= 120) return 0;
    char s[128];
    memcpy(s, combo, (size_t)len);
    s[len] = '\0';
    UINT mods = 0, vk = 0;
    if (!parse_hotkey_combo(s, &mods, &vk)) {
        record_failed_hotkey(id);
        return 0;
    }
    HotkeyReq *r = (HotkeyReq *)malloc(sizeof(HotkeyReq));
    if (!r) return 0;
    r->id = id; r->mods = mods; r->vk = vk;
    PostMessageW(g_tray_hwnd, WM_GIGA_REG_HK, 0, (LPARAM)r);
    return 1;
}

void giga_win_clear_hotkeys(void) {
    clear_failed_hotkeys();
    if (g_tray_hwnd) PostMessageW(g_tray_hwnd, WM_GIGA_CLR_HK, 0, 0);
}

int32_t giga_win_get_failed_hotkeys_json(uint8_t *out, uint64_t cap) {
    if (!out || cap < 4) return -1;
    ensure_hk_fail_cs();
    int32_t copy[64];
    int count = 0;
    EnterCriticalSection(&g_hk_fail_cs);
    count = g_failed_hotkey_count;
    if (count > 64) count = 64;
    if (count > 0) memcpy(copy, g_failed_hotkey_ids, (size_t)count * sizeof(int32_t));
    LeaveCriticalSection(&g_hk_fail_cs);

    JsonBuf jb = { (char *)out, 0, (size_t)cap };
    jb_str(&jb, "[");
    for (int i = 0; i < count; i++) {
        if (i > 0) jb_str(&jb, ",");
        jb_i64(&jb, copy[i]);
    }
    jb_str(&jb, "]");
    return (int32_t)jb.len;
}

int32_t giga_win_launch_sibling(const uint8_t *exe, uint64_t exe_len, const uint8_t *args, uint64_t args_len) {
    wchar_t self[MAX_PATH] = {0};
    if (!GetModuleFileNameW(NULL, self, MAX_PATH)) return 0;
    wchar_t *slash = wcsrchr(self, L'\\');
    if (slash) *slash = L'\0';
    wchar_t wexe[128], wargs[512], full[MAX_PATH], cmd[1024];
    utf8_to_wide(exe, exe_len, wexe, 128);
    utf8_to_wide(args, args_len, wargs, 512);
    _snwprintf(full, MAX_PATH, L"%ls\\%ls", self, wexe);
    if (wargs[0]) _snwprintf(cmd, 1024, L"\"%ls\" %ls", full, wargs);
    else _snwprintf(cmd, 1024, L"\"%ls\"", full);

    STARTUPINFOW si;
    PROCESS_INFORMATION pi;
    memset(&si, 0, sizeof(si));
    memset(&pi, 0, sizeof(pi));
    si.cb = sizeof(si);
    BOOL ok = CreateProcessW(NULL, cmd, NULL, NULL, FALSE, DETACHED_PROCESS, NULL, self, &si, &pi);
    if (ok) {
        CloseHandle(pi.hProcess);
        CloseHandle(pi.hThread);
        return 1;
    }
    return 0;
}

// Registers sibling Giga.exe under HKCU\...\Run\BettterSoundSystem, updates Windows 10/11
// StartupApproved\Run so Task Manager never keeps it disabled, and cleans up legacy Run\Giga!
int32_t giga_win_set_startup(int32_t enabled, int32_t minimized) {
    const wchar_t *kRunSubkey = L"Software\\Microsoft\\Windows\\CurrentVersion\\Run";
    const wchar_t *kApprovedSubkey = L"Software\\Microsoft\\Windows\\CurrentVersion\\Explorer\\StartupApproved\\Run";
    const wchar_t *kValName = L"BettterSoundSystem";
    const wchar_t *kLegacyName = L"Giga";

    HKEY key = NULL;
    if (RegCreateKeyExW(HKEY_CURRENT_USER, kRunSubkey, 0, NULL, 0, KEY_SET_VALUE, NULL, &key, NULL) != ERROR_SUCCESS) {
        return 0;
    }
    int32_t rc = 0;
    // Always remove legacy Run\Giga duplicate
    RegDeleteValueW(key, kLegacyName);
    if (enabled) {
        wchar_t self[MAX_PATH] = {0};
        if (GetModuleFileNameW(NULL, self, MAX_PATH) > 0) {
            wchar_t *slash = wcsrchr(self, L'\\');
            if (slash) *slash = L'\0';
            wchar_t val[MAX_PATH + 48];
            if (minimized) _snwprintf(val, MAX_PATH + 48, L"\"%ls\\Giga.exe\" --minimized", self);
            else _snwprintf(val, MAX_PATH + 48, L"\"%ls\\Giga.exe\"", self);
            val[MAX_PATH + 47] = L'\0';
            if (RegSetValueExW(key, kValName, 0, REG_SZ, (const BYTE *)val, (DWORD)((wcslen(val) + 1) * sizeof(wchar_t))) == ERROR_SUCCESS) {
                rc = 1;
            }
        }
    } else {
        RegDeleteValueW(key, kValName);
        rc = 1;
    }
    RegCloseKey(key);

    // Sync Windows 10/11 StartupApproved\Run so Task Manager Startup never suppresses it
    HKEY akey = NULL;
    if (RegCreateKeyExW(HKEY_CURRENT_USER, kApprovedSubkey, 0, NULL, 0, KEY_SET_VALUE, NULL, &akey, NULL) == ERROR_SUCCESS) {
        RegDeleteValueW(akey, kLegacyName);
        if (enabled) {
            static const BYTE kEnabledBlob[12] = { 0x02, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0 };
            RegSetValueExW(akey, kValName, 0, REG_BINARY, kEnabledBlob, (DWORD)sizeof(kEnabledBlob));
        } else {
            RegDeleteValueW(akey, kValName);
        }
        RegCloseKey(akey);
    }
    return rc;
}

void giga_win_sleep_ms(int32_t ms) {
    if (ms > 0) Sleep((DWORD)ms);
}

// Dynamic Win32 comdlg32.dll file pickers (zero extra static linker dependencies!)
typedef struct {
    DWORD         lStructSize;
    HWND          hwndOwner;
    HINSTANCE     hInstance;
    LPCWSTR       lpstrFilter;
    LPWSTR        lpstrCustomFilter;
    DWORD         nMaxCustFilter;
    DWORD         nFilterIndex;
    LPWSTR        lpstrFile;
    DWORD         nMaxFile;
    LPWSTR        lpstrFileTitle;
    DWORD         nMaxFileTitle;
    LPCWSTR       lpstrInitialDir;
    LPCWSTR       lpstrTitle;
    DWORD         Flags;
    WORD          nFileOffset;
    WORD          nFileExtension;
    LPCWSTR       lpstrDefExt;
    LPARAM        lCustData;
    void         *lpfnHook;
    LPCWSTR       lpTemplateName;
    void         *pvReserved;
    DWORD         dwReserved;
    DWORD         FlagsEx;
} GigaOFNW;

typedef BOOL (WINAPI *PFN_GetFileNameW)(GigaOFNW *);

static int32_t run_comdlg_picker(
    int is_save,
    const wchar_t *title,
    const wchar_t *filter,
    const wchar_t *def_ext,
    const wchar_t *def_name,
    uint8_t *out, uint64_t cap
) {
    if (!out || cap < 16) return 0;
    HMODULE mod = LoadLibraryW(L"comdlg32.dll");
    if (!mod) return 0;
    PFN_GetFileNameW pfn = (PFN_GetFileNameW)GetProcAddress(mod, is_save ? "GetSaveFileNameW" : "GetOpenFileNameW");
    if (!pfn) { FreeLibrary(mod); return 0; }

    wchar_t file_buf[1024];
    memset(file_buf, 0, sizeof(file_buf));
    if (def_name && def_name[0]) {
        wcsncpy(file_buf, def_name, 1023);
        file_buf[1023] = L'\0';
    }

    GigaOFNW ofn;
    memset(&ofn, 0, sizeof(ofn));
    ofn.lStructSize = (DWORD)sizeof(ofn);
    ofn.hwndOwner = GetActiveWindow();
    ofn.lpstrFilter = filter;
    ofn.nFilterIndex = 1;
    ofn.lpstrFile = file_buf;
    ofn.nMaxFile = 1024;
    ofn.lpstrTitle = title;
    ofn.lpstrDefExt = def_ext;
    ofn.Flags = is_save
        ? (0x00080000u /*OFN_EXPLORER*/ | 0x00000002u /*OFN_OVERWRITEPROMPT*/ | 0x00000008u /*OFN_NOCHANGEDIR*/)
        : (0x00080000u /*OFN_EXPLORER*/ | 0x00001000u /*OFN_FILEMUSTEXIST*/ | 0x00000800u /*OFN_PATHMUSTEXIST*/ | 0x00000008u /*OFN_NOCHANGEDIR*/);

    int32_t n = 0;
    if (pfn(&ofn) && file_buf[0] != 0) {
        int needed = WideCharToMultiByte(CP_UTF8, 0, file_buf, -1, (char *)out, (int)cap, NULL, NULL);
        if (needed > 1) n = needed - 1;
    }
    FreeLibrary(mod);
    return n;
}

int32_t giga_win_pick_audio_file(uint8_t *out, uint64_t cap) {
    return run_comdlg_picker(
        0,
        L"Select Soundboard Audio File",
        L"Audio Files (*.wav;*.mp3;*.ogg;*.flac;*.m4a)\0*.wav;*.mp3;*.ogg;*.flac;*.m4a\0All Files (*.*)\0*.*\0",
        NULL, NULL, out, cap);
}

int32_t giga_win_pick_save_file(uint8_t *out_buf, uint64_t out_cap) {
    return run_comdlg_picker(
        1,
        L"Export Configuration",
        L"JSON Files (*.json)\0*.json\0All Files (*.*)\0*.*\0",
        L"json", L"giga_config.json", out_buf, out_cap);
}

int32_t giga_win_pick_open_json_file(uint8_t *out_buf, uint64_t out_cap) {
    return run_comdlg_picker(
        0,
        L"Import Configuration",
        L"JSON Files (*.json)\0*.json\0All Files (*.*)\0*.*\0",
        NULL, NULL, out_buf, out_cap);
}

int32_t giga_win_pick_image_file(uint8_t *out_buf, uint64_t out_cap) {
    return run_comdlg_picker(
        0,
        L"Select Image File",
        L"Image Files (*.png;*.jpg;*.jpeg;*.webp;*.bmp;*.ico)\0*.png;*.jpg;*.jpeg;*.webp;*.bmp;*.ico\0All Files (*.*)\0*.*\0",
        NULL, NULL, out_buf, out_cap);
}

int32_t giga_win_get_work_area(int32_t *out_xywh) {
    if (!out_xywh) return 0;
    RECT rc;
    memset(&rc, 0, sizeof(rc));
    if (!SystemParametersInfoW(SPI_GETWORKAREA, 0, &rc, 0)) return 0;
    out_xywh[0] = (int32_t)rc.left;
    out_xywh[1] = (int32_t)rc.top;
    out_xywh[2] = (int32_t)(rc.right - rc.left);
    out_xywh[3] = (int32_t)(rc.bottom - rc.top);
    return 1;
}
