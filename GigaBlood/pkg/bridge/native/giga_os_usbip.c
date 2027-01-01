// Pure C11 USB/IP v1.1.1 + UAC1 Virtual Audio Server (usbip-win2 loopback 127.0.0.1:32450).
// Creates native Windows virtual USB Microphones (1-1..1-15, VID 0x1209 PID 0xB501..0xB50F)
// and virtual USB Playback Channel Sinks (1-16..1-30, VID 0x1209 PID 0xB601..0xB60F)
// served by a SINGLE shared MMCSS Pro Audio high-res min-heap ISO pacer (0.0% idle CPU!).
// Compiled directly into Giga.exe via Clang -std=c11 (ZERO C++, ZERO BssAudioEngine.dll!).

#define WIN32_LEAN_AND_MEAN
#include "giga_os_internal.h"

#include <malloc.h>
#include <wctype.h>
#include <stdio.h>
#include <stdlib.h>

// Lazy-loaded ws2_32.dll entrypoints (zero ws2_32.dll static import at process boot!)
typedef int    (WSAAPI *PFN_WSAStartup)(WORD, LPWSADATA);
typedef int    (WSAAPI *PFN_WSACleanup)(void);
typedef SOCKET (WSAAPI *PFN_socket)(int, int, int);
typedef int    (WSAAPI *PFN_setsockopt)(SOCKET, int, int, const char *, int);
typedef int    (WSAAPI *PFN_bind)(SOCKET, const struct sockaddr *, int);
typedef int    (WSAAPI *PFN_listen)(SOCKET, int);
typedef SOCKET (WSAAPI *PFN_accept)(SOCKET, struct sockaddr *, int *);
typedef int    (WSAAPI *PFN_recv)(SOCKET, char *, int, int);
typedef int    (WSAAPI *PFN_send)(SOCKET, const char *, int, int);
typedef int    (WSAAPI *PFN_closesocket)(SOCKET);
typedef int    (WSAAPI *PFN_shutdown)(SOCKET, int);

static PFN_WSAStartup  g_ws_WSAStartup  = NULL;
static PFN_WSACleanup  g_ws_WSACleanup  = NULL;
static PFN_socket      g_ws_socket      = NULL;
static PFN_setsockopt  g_ws_setsockopt  = NULL;
static PFN_bind        g_ws_bind        = NULL;
static PFN_listen      g_ws_listen      = NULL;
static PFN_accept      g_ws_accept      = NULL;
static PFN_recv        g_ws_recv        = NULL;
static PFN_send        g_ws_send        = NULL;
static PFN_closesocket g_ws_closesocket = NULL;
static PFN_shutdown    g_ws_shutdown    = NULL;
static volatile LONG   g_ws_init        = 0;

static int ensure_ws2_procs(void) {
    if (InterlockedCompareExchange(&g_ws_init, 0, 0) == 2) return g_ws_socket != NULL;
    if (InterlockedCompareExchange(&g_ws_init, 1, 0) == 0) {
        HMODULE h = LoadLibraryW(L"ws2_32.dll");
        if (h) {
            g_ws_WSAStartup  = (PFN_WSAStartup)GetProcAddress(h, "WSAStartup");
            g_ws_WSACleanup  = (PFN_WSACleanup)GetProcAddress(h, "WSACleanup");
            g_ws_socket      = (PFN_socket)GetProcAddress(h, "socket");
            g_ws_setsockopt  = (PFN_setsockopt)GetProcAddress(h, "setsockopt");
            g_ws_bind        = (PFN_bind)GetProcAddress(h, "bind");
            g_ws_listen      = (PFN_listen)GetProcAddress(h, "listen");
            g_ws_accept      = (PFN_accept)GetProcAddress(h, "accept");
            g_ws_recv        = (PFN_recv)GetProcAddress(h, "recv");
            g_ws_send        = (PFN_send)GetProcAddress(h, "send");
            g_ws_closesocket = (PFN_closesocket)GetProcAddress(h, "closesocket");
            g_ws_shutdown    = (PFN_shutdown)GetProcAddress(h, "shutdown");
        }
        InterlockedExchange(&g_ws_init, 2);
    } else {
        while (InterlockedCompareExchange(&g_ws_init, 2, 2) != 2) Sleep(0);
    }
    return g_ws_WSAStartup && g_ws_socket && g_ws_bind && g_ws_listen && g_ws_accept && g_ws_recv && g_ws_send && g_ws_closesocket;
}

#define WSAStartup  g_ws_WSAStartup
#define WSACleanup  g_ws_WSACleanup
#define socket      g_ws_socket
#define setsockopt  g_ws_setsockopt
#define bind        g_ws_bind
#define listen      g_ws_listen
#define accept      g_ws_accept
#define recv        g_ws_recv
#define send        g_ws_send
#define closesocket g_ws_closesocket
#define shutdown    g_ws_shutdown
#define htons(x)    be16((uint16_t)(x))
#define htonl(x)    be32((uint32_t)(x))
#define AvSetMmThreadCharacteristicsW(t, i) giga_avrt_enter((t), (i))
#define AvRevertMmThreadCharacteristics(h)  giga_avrt_leave((h))

#define USBIP_PORT 32450
#define USBIP_MAX_SLOTS 30
#define USBIP_MAX_CTRL 65536u
#define USBIP_MAX_ISO_BUF 65536u
#define USBIP_MAX_ISO_PKTS 128u
#define USBIP_MAX_ISO_PKT_LEN 1024u
#define USBIP_PACER_CAP 256

static inline uint16_t be16(uint16_t v) { return (uint16_t)((v >> 8) | (v << 8)); }
static inline uint32_t be32(uint32_t v) {
    return ((v & 0x000000FFu) << 24) | ((v & 0x0000FF00u) << 8) |
           ((v & 0x00FF0000u) >> 8)  | ((v & 0xFF000000u) >> 24);
}

static int sock_recv_all(SOCKET s, void *buf, size_t n) {
    uint8_t *p = (uint8_t *)buf;
    while (n > 0) {
        int chunk = (n > 65536u) ? 65536 : (int)n;
        int r = recv(s, (char *)p, chunk, 0);
        if (r <= 0) return 0;
        p += r;
        n -= (size_t)r;
    }
    return 1;
}

static int sock_send_all(SOCKET s, const void *buf, size_t n) {
    const uint8_t *p = (const uint8_t *)buf;
    while (n > 0) {
        int chunk = (n > 65536u) ? 65536 : (int)n;
        int r = send(s, (const char *)p, chunk, 0);
        if (r <= 0) return 0;
        p += r;
        n -= (size_t)r;
    }
    return 1;
}

static size_t make_usb_str_desc(const wchar_t *s, uint8_t *out, size_t cap) {
    size_t chars = s ? wcslen(s) : 0;
    if (chars > 60) chars = 60;
    size_t sz = 2 + chars * 2;
    if (sz > cap) return 0;
    out[0] = (uint8_t)sz;
    out[1] = 0x03;
    for (size_t i = 0; i < chars; i++) {
        uint16_t c = (uint16_t)s[i];
        out[2 + i * 2] = (uint8_t)(c & 0xFF);
        out[2 + i * 2 + 1] = (uint8_t)(c >> 8);
    }
    return sz;
}

typedef struct {
    uint32_t offset;
    uint32_t length;
    uint32_t actual;
    int32_t  status;
} UsbIsoPkt;

typedef struct {
    SOCKET           sock;
    CRITICAL_SECTION send_cs;
    volatile LONG    alive;
    volatile LONG    ref_count;
} UsbConn;

static UsbConn *usb_conn_create(SOCKET s) {
    UsbConn *c = (UsbConn *)calloc(1, sizeof(UsbConn));
    if (!c) return NULL;
    c->sock = s;
    InitializeCriticalSection(&c->send_cs);
    c->alive = 1;
    c->ref_count = 1;
    return c;
}
static void usb_conn_addref(UsbConn *c) { if (c) InterlockedIncrement(&c->ref_count); }
static void usb_conn_release(UsbConn *c) {
    if (!c) return;
    if (InterlockedDecrement(&c->ref_count) == 0) {
        DeleteCriticalSection(&c->send_cs);
        free(c);
    }
}

typedef struct {
    int              in_use;
    int32_t          id;             // mix_id when !is_sink, ch_id when is_sink
    int32_t          slot_num;       // 1..15 mics, 16..30 playback sinks
    int              is_sink;
    char             bus_id[16];
    uint16_t         vid;
    uint16_t         pid;
    CRITICAL_SECTION meta_cs;
    wchar_t          display_name[128];
    wchar_t          endpoint_id[BSS_MAX_ID_STR];

    uint8_t          dev_desc[18];
    uint8_t          cfg_desc[128];
    size_t           cfg_desc_len;
    uint8_t          str0[4];
    uint8_t          str1[128]; size_t str1_len;
    uint8_t          str2[128]; size_t str2_len;
    uint8_t          str3[128]; size_t str3_len;

    GigaRing        *ring;
    GigaResampler    rs_mic;
    GigaResampler    rs_sink;
    int              sink_primed;
    int              sink_fade_in;
    int              mic_fade_in;

    volatile LONG    config_val;
    volatile LONG    alt1;
    volatile LONG    usb_mute;
    volatile LONG    usb_vol;
    volatile LONG    active;
    volatile LONG    attached;
    volatile LONG    attach_in_flight;
    volatile LONG64  last_iso_out_ms;
    SOCKET           client_sock;
} UsbSlot;

typedef struct {
    UsbConn  *conn;
    UsbSlot  *slot;
    uint32_t  seq;
    uint32_t  start_frame;
    uint32_t  num_pkts;
    uint32_t  total_bytes;
    int       is_out;
    int64_t   complete_tick;
    UsbIsoPkt pkts[32];
} PacerUrb;

static CRITICAL_SECTION g_usb_cs;
static CRITICAL_SECTION g_attach_cs;
static CRITICAL_SECTION g_pacer_cs;
static int              g_usb_cs_init = 0;
static UsbSlot          g_slots[USBIP_MAX_SLOTS];
static PacerUrb         g_pacer_heap[USBIP_PACER_CAP];
static int              g_pacer_len = 0;
static HANDLE           g_pacer_wake = NULL;
static HANDLE           g_pacer_thread = NULL;
static HANDLE           g_accept_thread = NULL;
static SOCKET           g_listen_sock = INVALID_SOCKET;
static volatile LONG    g_usb_running = 0;
static volatile LONG    g_usb_stop = 0;
static int32_t          g_usb_engine_sr = 48000;
static wchar_t          g_usbip_exe[MAX_PATH] = {0};
static wchar_t          g_saved_def_mic[BSS_MAX_ID_STR] = {0};
static wchar_t          g_saved_def_ren[BSS_MAX_ID_STR] = {0};

static void ensure_usb_cs(void) {
    if (!g_usb_cs_init) {
        InitializeCriticalSection(&g_usb_cs);
        InitializeCriticalSection(&g_attach_cs);
        InitializeCriticalSection(&g_pacer_cs);
        g_usb_cs_init = 1;
    }
}

static int file_exists_w(const wchar_t *p) {
    DWORD a = GetFileAttributesW(p);
    return (a != INVALID_FILE_ATTRIBUTES && !(a & FILE_ATTRIBUTE_DIRECTORY));
}

static int locate_usbip_exe(wchar_t *out, size_t cap) {
    // 1. Sibling of Giga.exe first (works regardless of working directory!)
    wchar_t self[MAX_PATH] = {0};
    if (GetModuleFileNameW(NULL, self, MAX_PATH) > 0) {
        wchar_t *slash = wcsrchr(self, L'\\');
        if (slash) {
            *slash = L'\0';
            wchar_t sib[MAX_PATH];
            _snwprintf(sib, MAX_PATH, L"%ls\\usbip.exe", self);
            sib[MAX_PATH - 1] = L'\0';
            if (file_exists_w(sib)) {
                wcsncpy(out, sib, cap - 1);
                out[cap - 1] = L'\0';
                return 1;
            }
        }
    }
    const wchar_t *cands[] = {
        L"C:\\Program Files\\Giga\\usbip.exe",
        L"C:\\Program Files\\Bettter Sound System\\usbip.exe",
        L"C:\\Program Files\\usbip-win2\\usbip.exe",
        L"C:\\Program Files (x86)\\usbip-win2\\usbip.exe",
        L"C:\\Program Files\\usbip\\usbip.exe",
    };
    for (size_t i = 0; i < sizeof(cands) / sizeof(cands[0]); i++) {
        if (file_exists_w(cands[i])) {
            wcsncpy(out, cands[i], cap - 1);
            out[cap - 1] = L'\0';
            return 1;
        }
    }
    DWORD n = SearchPathW(NULL, L"usbip.exe", NULL, (DWORD)cap, out, NULL);
    return n > 0 && n < cap;
}

static int service_exists_usbip(void) {
    SC_HANDLE scm = OpenSCManagerW(NULL, NULL, SC_MANAGER_CONNECT);
    if (!scm) return 0;
    SC_HANDLE svc = OpenServiceW(scm, L"usbip2_ude", SERVICE_QUERY_STATUS);
    int ok = (svc != NULL);
    if (svc) CloseServiceHandle(svc);
    CloseServiceHandle(scm);
    return ok;
}

int32_t giga_os_usb_driver_available(void) {
    wchar_t exe[MAX_PATH] = {0};
    if (!locate_usbip_exe(exe, MAX_PATH)) return 0;
    return service_exists_usbip() ? 1 : 0;
}

static uint32_t run_hidden_cmd(const wchar_t *cmd, DWORD timeout_ms) {
    wchar_t buf[1024];
    wcsncpy(buf, cmd, 1023);
    buf[1023] = L'\0';
    STARTUPINFOW si;
    PROCESS_INFORMATION pi;
    memset(&si, 0, sizeof(si));
    memset(&pi, 0, sizeof(pi));
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESHOWWINDOW;
    si.wShowWindow = SW_HIDE;
    if (!CreateProcessW(NULL, buf, NULL, NULL, FALSE, CREATE_NO_WINDOW, NULL, NULL, &si, &pi)) return 1u;
    WaitForSingleObject(pi.hProcess, timeout_ms);
    DWORD ec = 1;
    GetExitCodeProcess(pi.hProcess, &ec);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    return (uint32_t)ec;
}

static void build_slot_descriptors(UsbSlot *sl) {
    const uint8_t dev[18] = {
        18, 0x01, 0x10, 0x01, 0x00, 0x00, 0x00, 64,
        (uint8_t)(sl->vid & 0xFF), (uint8_t)(sl->vid >> 8),
        (uint8_t)(sl->pid & 0xFF), (uint8_t)(sl->pid >> 8),
        0x00, 0x01, 1, 2, 3, 1
    };
    memcpy(sl->dev_desc, dev, 18);

    if (!sl->is_sink) {
        static const uint8_t mic_cfg[] = {
            9, 0x02, 0, 0, 2, 1, 0, 0x80, 50,
            9, 0x04, 0, 0, 0, 0x01, 0x01, 0x00, 0,
            9, 0x24, 0x01, 0x00, 0x01, 40, 0, 1, 1,
            12, 0x24, 0x02, 1, 0x01, 0x02, 0, 2, 0x03, 0x00, 0, 0,
            10, 0x24, 0x06, 2, 1, 1, 0x03, 0x00, 0x00, 0,
            9, 0x24, 0x03, 3, 0x01, 0x01, 0, 2, 0,
            9, 0x04, 1, 0, 0, 0x01, 0x02, 0x00, 0,
            9, 0x04, 1, 1, 1, 0x01, 0x02, 0x00, 0,
            7, 0x24, 0x01, 3, 1, 0x01, 0x00,
            11, 0x24, 0x02, 1, 2, 2, 16, 1, 0x80, 0xBB, 0x00,
            9, 0x05, 0x81, 0x0D, 0xC0, 0x00, 1, 0, 0,
            7, 0x25, 0x01, 0, 0, 0, 0
        };
        sl->cfg_desc_len = sizeof(mic_cfg);
        memcpy(sl->cfg_desc, mic_cfg, sl->cfg_desc_len);
    } else {
        static const uint8_t sink_cfg[] = {
            9, 0x02, 0, 0, 2, 1, 0, 0x80, 50,
            9, 0x04, 0, 0, 0, 0x01, 0x01, 0x00, 0,
            9, 0x24, 0x01, 0x00, 0x01, 40, 0, 1, 1,
            12, 0x24, 0x02, 1, 0x01, 0x01, 0, 2, 0x03, 0x00, 0, 0,
            10, 0x24, 0x06, 2, 1, 1, 0x03, 0x00, 0x00, 0,
            9, 0x24, 0x03, 3, 0x01, 0x03, 0, 2, 0,
            9, 0x04, 1, 0, 0, 0x01, 0x02, 0x00, 0,
            9, 0x04, 1, 1, 1, 0x01, 0x02, 0x00, 0,
            7, 0x24, 0x01, 1, 1, 0x01, 0x00,
            11, 0x24, 0x02, 1, 2, 2, 16, 1, 0x80, 0xBB, 0x00,
            9, 0x05, 0x01, 0x09, 0xC0, 0x00, 1, 0, 0,
            7, 0x25, 0x01, 0, 0, 0, 0
        };
        sl->cfg_desc_len = sizeof(sink_cfg);
        memcpy(sl->cfg_desc, sink_cfg, sl->cfg_desc_len);
    }
    sl->cfg_desc[2] = (uint8_t)(sl->cfg_desc_len & 0xFF);
    sl->cfg_desc[3] = (uint8_t)(sl->cfg_desc_len >> 8);
    sl->str0[0] = 4; sl->str0[1] = 0x03; sl->str0[2] = 0x09; sl->str0[3] = 0x04;
    sl->str1_len = make_usb_str_desc(L"GIGA BLOOD", sl->str1, sizeof(sl->str1));
    sl->str2_len = make_usb_str_desc(sl->is_sink ? L"Blood-Output" : L"Blood-Input", sl->str2, sizeof(sl->str2));
    wchar_t ser[32];
    _snwprintf(ser, 32, sl->is_sink ? L"BLOOD-OUT-%04d" : L"BLOOD-IN-%04d", sl->id);
    ser[31] = L'\0';
    sl->str3_len = make_usb_str_desc(ser, sl->str3, sizeof(sl->str3));
}

static int send_ret_submit(
    UsbConn *conn, uint32_t seq, int32_t status, uint32_t actual_len,
    int is_iso, uint32_t start_frame,
    const uint8_t *payload, size_t payload_len,
    const UsbIsoPkt *pkts, size_t pkt_cnt,
    uint8_t *frame_buf, size_t frame_cap
) {
    size_t need = 48u + payload_len + pkt_cnt * 16u;
    if (need > frame_cap) return 0;
    memset(frame_buf, 0, 48u);
    uint32_t b;
    b = be32(0x00000003u); memcpy(frame_buf + 0, &b, 4);
    b = be32(seq);         memcpy(frame_buf + 4, &b, 4);
    b = be32((uint32_t)status); memcpy(frame_buf + 20, &b, 4);
    b = be32(actual_len);  memcpy(frame_buf + 24, &b, 4);
    b = be32(is_iso ? start_frame : 0u); memcpy(frame_buf + 28, &b, 4);
    b = be32(is_iso ? (uint32_t)pkt_cnt : 0xFFFFFFFFu); memcpy(frame_buf + 32, &b, 4);
    if (payload && payload_len > 0) memcpy(frame_buf + 48u, payload, payload_len);
    size_t off = 48u + payload_len;
    for (size_t i = 0; i < pkt_cnt; i++) {
        b = be32(pkts[i].offset);           memcpy(frame_buf + off, &b, 4);
        b = be32(pkts[i].length);           memcpy(frame_buf + off + 4, &b, 4);
        b = be32(pkts[i].actual);           memcpy(frame_buf + off + 8, &b, 4);
        b = be32((uint32_t)pkts[i].status); memcpy(frame_buf + off + 12, &b, 4);
        off += 16u;
    }
    EnterCriticalSection(&conn->send_cs);
    int ok = 0;
    if (InterlockedCompareExchange(&conn->alive, 0, 0) != 0) {
        ok = sock_send_all(conn->sock, frame_buf, need);
        if (!ok) {
            InterlockedExchange(&conn->alive, 0);
            shutdown(conn->sock, SD_BOTH);
        }
    }
    LeaveCriticalSection(&conn->send_cs);
    return ok;
}

// =========================================================================
// Single Shared MMCSS High-Res Min-Heap ISO Pacer (0.0% Idle CPU!)
// =========================================================================
static void pacer_heap_push_locked(const PacerUrb *u) {
    if (g_pacer_len >= USBIP_PACER_CAP) {
        usb_conn_release(u->conn);
        return;
    }
    int i = g_pacer_len++;
    g_pacer_heap[i] = *u;
    while (i > 0) {
        int p = (i - 1) / 2;
        if (g_pacer_heap[p].complete_tick <= g_pacer_heap[i].complete_tick) break;
        PacerUrb tmp = g_pacer_heap[p]; g_pacer_heap[p] = g_pacer_heap[i]; g_pacer_heap[i] = tmp;
        i = p;
    }
}

static PacerUrb pacer_heap_pop_locked(void) {
    PacerUrb top = g_pacer_heap[0];
    g_pacer_len--;
    if (g_pacer_len > 0) {
        g_pacer_heap[0] = g_pacer_heap[g_pacer_len];
        int i = 0;
        for (;;) {
            int l = 2 * i + 1, r = 2 * i + 2, best = i;
            if (l < g_pacer_len && g_pacer_heap[l].complete_tick < g_pacer_heap[best].complete_tick) best = l;
            if (r < g_pacer_len && g_pacer_heap[r].complete_tick < g_pacer_heap[best].complete_tick) best = r;
            if (best == i) break;
            PacerUrb tmp = g_pacer_heap[i]; g_pacer_heap[i] = g_pacer_heap[best]; g_pacer_heap[best] = tmp;
            i = best;
        }
    }
    return top;
}

static void slot_read_pcm16(UsbSlot *sl, uint8_t *out, uint32_t bytes, float *fbuf) {
    memset(out, 0, bytes);
    uint64_t frames = bytes / 4u;
    if (!sl->ring || frames == 0 || frames > 2048u) return;
    if (InterlockedCompareExchange(&sl->usb_mute, 0, 0) != 0) {
        giga_ring_discard(sl->ring, frames);
        return;
    }
    uint64_t got = giga_ring_read(sl->ring, fbuf, frames);
    if (got == 0) { sl->mic_fade_in = 1; return; }
    if (sl->mic_fade_in) {
        uint64_t fade = (got < 48u) ? got : 48u;
        for (uint64_t i = 0; i < fade; i++) {
            float g = (float)i / (float)fade;
            fbuf[i * 2u] *= g; fbuf[i * 2u + 1u] *= g;
        }
        sl->mic_fade_in = 0;
    }
    int16_t *dst = (int16_t *)out;
    for (uint64_t i = 0; i < got * 2u; i++) {
        float s = fbuf[i];
        if (s > 1.0f) s = 1.0f; else if (s < -1.0f) s = -1.0f;
        dst[i] = (int16_t)lrintf(s * 32767.0f);
    }
}

static DWORD WINAPI pacer_thread_fn(LPVOID param) {
    (void)param;
    DWORD tidx = 0;
    HANDLE mmcss = AvSetMmThreadCharacteristicsW(L"Pro Audio", &tidx);
    HANDLE timer = CreateWaitableTimerExW(NULL, NULL, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
    if (!timer) timer = CreateWaitableTimerW(NULL, FALSE, NULL);
    LARGE_INTEGER qpf;
    QueryPerformanceFrequency(&qpf);
    int64_t tol = qpf.QuadPart / 20000;
    if (tol < 1) tol = 1;

    uint8_t pcm_buf[8192];
    float   f_buf[4096];
    uint8_t frame_buf[16384];
    HANDLE hs[2] = { g_pacer_wake, timer };

    while (InterlockedCompareExchange(&g_usb_stop, 0, 0) == 0) {
        PacerUrb due;
        int has_due = 0;
        int64_t wait_100ns = -1;

        EnterCriticalSection(&g_pacer_cs);
        LARGE_INTEGER now;
        QueryPerformanceCounter(&now);
        while (g_pacer_len > 0) {
            if (!g_pacer_heap[0].conn || InterlockedCompareExchange(&g_pacer_heap[0].conn->alive, 0, 0) == 0) {
                PacerUrb dead = pacer_heap_pop_locked();
                usb_conn_release(dead.conn);
                continue;
            }
            int64_t rem = g_pacer_heap[0].complete_tick - now.QuadPart;
            if (rem <= tol) {
                due = pacer_heap_pop_locked();
                has_due = 1;
                break;
            }
            wait_100ns = (int64_t)((double)rem * 1e7 / (double)qpf.QuadPart);
            break;
        }
        LeaveCriticalSection(&g_pacer_cs);

        if (has_due) {
            if (InterlockedCompareExchange(&due.conn->alive, 0, 0) != 0 && due.total_bytes <= sizeof(pcm_buf)) {
                uint32_t rem = due.total_bytes;
                for (uint32_t i = 0; i < due.num_pkts && i < 32u; i++) {
                    due.pkts[i].status = 0;
                    due.pkts[i].actual = (due.pkts[i].length < rem) ? due.pkts[i].length : rem;
                    rem -= due.pkts[i].actual;
                }
                if (due.is_out) {
                    send_ret_submit(due.conn, due.seq, 0, due.total_bytes, 1, due.start_frame,
                                    NULL, 0, due.pkts, due.num_pkts, frame_buf, sizeof(frame_buf));
                } else {
                    slot_read_pcm16(due.slot, pcm_buf, due.total_bytes, f_buf);
                    send_ret_submit(due.conn, due.seq, 0, due.total_bytes, 1, due.start_frame,
                                    pcm_buf, due.total_bytes, due.pkts, due.num_pkts, frame_buf, sizeof(frame_buf));
                }
            }
            usb_conn_release(due.conn);
            continue;
        }

        if (wait_100ns < 0) {
            WaitForSingleObject(g_pacer_wake, 250);
        } else if (timer && wait_100ns > 500) {
            LARGE_INTEGER d;
            d.QuadPart = -(wait_100ns > 1500000 ? 1500000 : wait_100ns);
            SetWaitableTimer(timer, &d, 0, NULL, NULL, FALSE);
            WaitForMultipleObjects(2, hs, FALSE, 150);
        } else {
            SwitchToThread();
        }
    }

    EnterCriticalSection(&g_pacer_cs);
    while (g_pacer_len > 0) {
        PacerUrb u = pacer_heap_pop_locked();
        usb_conn_release(u.conn);
    }
    LeaveCriticalSection(&g_pacer_cs);

    if (timer) CloseHandle(timer);
    if (mmcss) AvRevertMmThreadCharacteristics(mmcss);
    return 0;
}

// =========================================================================
// USB/IP v1.1.1 TCP Client Handler
// =========================================================================
static int send_dev_summary(SOCKET s, const UsbSlot *sl) {
    uint8_t buf[312];
    memset(buf, 0, sizeof(buf));
    snprintf((char *)buf, 256, "/sys/devices/platform/bss-usb-audio/%s", sl->bus_id);
    snprintf((char *)buf + 256, 32, "%s", sl->bus_id);
    uint32_t b32; uint16_t b16;
    b32 = be32(1u);                  memcpy(buf + 288, &b32, 4);
    b32 = be32((uint32_t)sl->slot_num); memcpy(buf + 292, &b32, 4);
    b32 = be32(2u);                  memcpy(buf + 296, &b32, 4); // USB_SPEED_FULL
    b16 = be16(sl->vid);             memcpy(buf + 300, &b16, 2);
    b16 = be16(sl->pid);             memcpy(buf + 302, &b16, 2);
    b16 = be16(0x0100u);             memcpy(buf + 304, &b16, 2);
    buf[309] = 1; buf[310] = 1; buf[311] = 2;
    return sock_send_all(s, buf, sizeof(buf));
}

static DWORD WINAPI usb_client_thread_fn(LPVOID param) {
    SOCKET s = (SOCKET)(uintptr_t)param;
    DWORD tidx = 0;
    HANDLE mmcss = AvSetMmThreadCharacteristicsW(L"Pro Audio", &tidx);

    BOOL one = TRUE;
    setsockopt(s, IPPROTO_TCP, TCP_NODELAY, (const char *)&one, sizeof(one));
    int sbuf = 65536;
    setsockopt(s, SOL_SOCKET, SO_RCVBUF, (const char *)&sbuf, sizeof(sbuf));
    setsockopt(s, SOL_SOCKET, SO_SNDBUF, (const char *)&sbuf, sizeof(sbuf));
    DWORD hto = 5000;
    setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, (const char *)&hto, sizeof(hto));
    setsockopt(s, SOL_SOCKET, SO_SNDTIMEO, (const char *)&hto, sizeof(hto));

    uint8_t op_hdr[8];
    if (!sock_recv_all(s, op_hdr, 8)) goto done;
    uint16_t code_be = 0;
    memcpy(&code_be, op_hdr + 2, 2);
    uint16_t code = be16(code_be);

    if (code == 0x8005u) { // OP_REQ_DEVLIST
        UsbSlot *list[USBIP_MAX_SLOTS];
        int cnt = 0;
        EnterCriticalSection(&g_usb_cs);
        for (int i = 0; i < USBIP_MAX_SLOTS; i++) {
            if (g_slots[i].in_use && InterlockedCompareExchange(&g_slots[i].active, 0, 0) != 0) {
                list[cnt++] = &g_slots[i];
            }
        }
        uint8_t rep[12] = { 0x01, 0x11, 0x00, 0x05, 0, 0, 0, 0, 0, 0, 0, 0 };
        uint32_t cbe = be32((uint32_t)cnt);
        memcpy(rep + 8, &cbe, 4);
        sock_send_all(s, rep, 12);
        for (int i = 0; i < cnt; i++) {
            send_dev_summary(s, list[i]);
            uint8_t ifaces[8] = { 0x01, 0x01, 0, 0, 0x01, 0x02, 0, 0 };
            sock_send_all(s, ifaces, 8);
        }
        LeaveCriticalSection(&g_usb_cs);
        goto done;
    }
    if (code != 0x8003u) goto done; // OP_REQ_IMPORT

    char bus_raw[33];
    memset(bus_raw, 0, sizeof(bus_raw));
    if (!sock_recv_all(s, bus_raw, 32)) goto done;

    UsbSlot *slot = NULL;
    EnterCriticalSection(&g_usb_cs);
    for (int i = 0; i < USBIP_MAX_SLOTS; i++) {
        if (g_slots[i].in_use && strcmp(g_slots[i].bus_id, bus_raw) == 0) {
            slot = &g_slots[i];
            break;
        }
    }
    LeaveCriticalSection(&g_usb_cs);

    if (!slot || InterlockedCompareExchange(&slot->active, 0, 0) == 0 ||
        InterlockedExchange(&slot->attached, 1) != 0) {
        uint8_t rep[8] = { 0x01, 0x11, 0x00, 0x03, 0, 0, 0, 1 };
        sock_send_all(s, rep, 8);
        goto done;
    }

    uint8_t ok_rep[8] = { 0x01, 0x11, 0x00, 0x03, 0, 0, 0, 0 };
    if (!sock_send_all(s, ok_rep, 8) || !send_dev_summary(s, slot)) {
        InterlockedExchange(&slot->attached, 0);
        goto done;
    }

    DWORD zero_to = 0;
    setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, (const char *)&zero_to, sizeof(zero_to));
    setsockopt(s, SOL_SOCKET, SO_SNDTIMEO, (const char *)&zero_to, sizeof(zero_to));
    slot->client_sock = s;

    UsbConn *conn = usb_conn_create(s);
    if (!conn) { InterlockedExchange(&slot->attached, 0); goto done; }

    LARGE_INTEGER qpf;
    QueryPerformanceFrequency(&qpf);
    int64_t next_iso_tick = 0;
    int iso_init = 0;

    uint8_t *out_pay = (uint8_t *)malloc(USBIP_MAX_ISO_BUF);
    uint8_t *ctrl_frame = (uint8_t *)malloc(4096);
    float   *out_flt = (float *)malloc(4096 * sizeof(float));
    if (!out_pay || !ctrl_frame || !out_flt) {
        free(out_pay); free(ctrl_frame); free(out_flt);
        usb_conn_release(conn);
        InterlockedExchange(&slot->attached, 0);
        goto done;
    }

    while (InterlockedCompareExchange(&g_usb_stop, 0, 0) == 0 &&
           InterlockedCompareExchange(&slot->active, 0, 0) != 0 &&
           InterlockedCompareExchange(&conn->alive, 0, 0) != 0) {
        uint32_t basic[5];
        if (!sock_recv_all(s, basic, 20)) break;
        uint32_t cmd = be32(basic[0]);
        uint32_t seq = be32(basic[1]);
        uint32_t dir = be32(basic[3]);
        uint32_t ep  = be32(basic[4]);

        if (cmd == 0x00000002u) { // CMD_UNLINK
            uint8_t rest[28];
            if (!sock_recv_all(s, rest, 28)) break;
            uint32_t u_be = 0; memcpy(&u_be, rest, 4);
            uint32_t u_seq = be32(u_be);
            int found = 0;
            EnterCriticalSection(&g_pacer_cs);
            for (int i = 0; i < g_pacer_len; i++) {
                if (g_pacer_heap[i].conn == conn && g_pacer_heap[i].seq == u_seq) {
                    usb_conn_release(g_pacer_heap[i].conn);
                    g_pacer_heap[i] = g_pacer_heap[--g_pacer_len];
                    // Simple re-heapify
                    for (int k = g_pacer_len / 2 - 1; k >= 0; k--) {
                        int j = k;
                        for (;;) {
                            int l = 2 * j + 1, r = 2 * j + 2, b = j;
                            if (l < g_pacer_len && g_pacer_heap[l].complete_tick < g_pacer_heap[b].complete_tick) b = l;
                            if (r < g_pacer_len && g_pacer_heap[r].complete_tick < g_pacer_heap[b].complete_tick) b = r;
                            if (b == j) break;
                            PacerUrb t = g_pacer_heap[j]; g_pacer_heap[j] = g_pacer_heap[b]; g_pacer_heap[b] = t;
                            j = b;
                        }
                    }
                    found = 1;
                    break;
                }
            }
            LeaveCriticalSection(&g_pacer_cs);

            uint8_t ret[48];
            memset(ret, 0, sizeof(ret));
            uint32_t c_be = be32(0x00000004u), s_be = be32(seq), st_be = be32((uint32_t)(found ? -104 : 0));
            memcpy(ret, &c_be, 4); memcpy(ret + 4, &s_be, 4); memcpy(ret + 20, &st_be, 4);
            EnterCriticalSection(&conn->send_cs);
            int ok = sock_send_all(s, ret, 48);
            LeaveCriticalSection(&conn->send_cs);
            if (!ok) break;
            continue;
        }
        if (cmd != 0x00000001u) break; // CMD_SUBMIT

        uint8_t sub[28];
        if (!sock_recv_all(s, sub, 28)) break;
        uint32_t t32;
        memcpy(&t32, sub + 4, 4);  uint32_t buf_len = be32(t32);
        memcpy(&t32, sub + 8, 4);  uint32_t start_frame = be32(t32);
        memcpy(&t32, sub + 12, 4); uint32_t num_pkts = be32(t32);
        const uint8_t *setup = sub + 20;

        int is_iso = (num_pkts != 0xFFFFFFFFu && num_pkts > 0);
        if (buf_len > USBIP_MAX_ISO_BUF || (is_iso && num_pkts > 32u)) break;

        if (dir == 0 && buf_len > 0) {
            if (!sock_recv_all(s, out_pay, buf_len)) break;
        }
        UsbIsoPkt rx_pkts[32];
        uint64_t total_iso_bytes = 0;
        if (is_iso) {
            for (uint32_t i = 0; i < num_pkts; i++) {
                uint32_t raw[4];
                if (!sock_recv_all(s, raw, 16)) { is_iso = -1; break; }
                rx_pkts[i].offset = be32(raw[0]);
                rx_pkts[i].length = be32(raw[1]);
                rx_pkts[i].actual = be32(raw[2]);
                rx_pkts[i].status = (int32_t)be32(raw[3]);
                total_iso_bytes += rx_pkts[i].length;
            }
            if (is_iso < 0 || total_iso_bytes > USBIP_MAX_ISO_BUF) break;
        }

        if (ep == 0) {
            int32_t status = 0;
            uint8_t in_pay[256];
            size_t in_len = 0;
            uint8_t bm = setup[0], br = setup[1];
            uint16_t wv = (uint16_t)(setup[2] | (setup[3] << 8));
            uint16_t wi = (uint16_t)(setup[4] | (setup[5] << 8));
            uint16_t wl = (uint16_t)(setup[6] | (setup[7] << 8));

            if ((bm & 0x60) == 0x00) {
                switch (br) {
                    case 0x06: {
                        uint8_t dt = (uint8_t)(wv >> 8), di = (uint8_t)(wv & 0xFF);
                        const uint8_t *src = NULL; size_t slen = 0;
                        if (dt == 1 && di == 0) { src = slot->dev_desc; slen = 18; }
                        else if (dt == 2 && di == 0) { src = slot->cfg_desc; slen = slot->cfg_desc_len; }
                        else if (dt == 3 && di == 0) { src = slot->str0; slen = 4; }
                        else if (dt == 3 && di == 1) { src = slot->str1; slen = slot->str1_len; }
                        else if (dt == 3 && di == 2) { src = slot->str2; slen = slot->str2_len; }
                        else if (dt == 3 && di == 3) { src = slot->str3; slen = slot->str3_len; }
                        if (!src) status = -32;
                        else {
                            in_len = (slen < wl) ? slen : wl;
                            if (in_len > sizeof(in_pay)) in_len = sizeof(in_pay);
                            memcpy(in_pay, src, in_len);
                        }
                        break;
                    }
                    case 0x09:
                        InterlockedExchange(&slot->config_val, (LONG)(wv & 0xFF));
                        InterlockedExchange(&slot->alt1, 0);
                        iso_init = 0;
                        break;
                    case 0x08:
                        in_pay[0] = (uint8_t)InterlockedCompareExchange(&slot->config_val, 0, 0);
                        in_len = 1;
                        break;
                    case 0x0B:
                        if ((wi & 0xFF) == 1) {
                            LONG new_alt = (LONG)(wv & 0xFF);
                            LONG old_alt = InterlockedExchange(&slot->alt1, new_alt);
                            if (new_alt != 0 && slot->is_sink) {
                                InterlockedExchange64(&slot->last_iso_out_ms, (LONG64)GetTickCount64());
                                if (old_alt == 0) giga_os_notify_usb_sink_changed();
                            }
                            iso_init = 0;
                        }
                        break;
                    case 0x0A:
                        in_pay[0] = ((wi & 0xFF) == 1) ? (uint8_t)InterlockedCompareExchange(&slot->alt1, 0, 0) : 0;
                        in_len = 1;
                        break;
                    case 0x00:
                    case 0x0C:
                        in_pay[0] = 0; in_pay[1] = 0; in_len = 2;
                        break;
                    default: break;
                }
            } else {
                uint8_t recip = bm & 0x1F;
                uint8_t cs = (uint8_t)(wv >> 8);
                if (recip == 0x02 && cs == 0x01) {
                    if (br == 0x01) status = 0;
                    else if (br == 0x81 || br == 0x82 || br == 0x83) { in_pay[0] = 0x80; in_pay[1] = 0xBB; in_pay[2] = 0x00; in_len = 3; }
                    else if (br == 0x84) { in_pay[0] = 0x01; in_pay[1] = 0x00; in_pay[2] = 0x00; in_len = 3; }
                    else status = -32;
                } else if (recip == 0x01 && (wi >> 8) == 2) {
                    if (cs == 0x01) {
                        if (br == 0x01 && buf_len >= 1) InterlockedExchange(&slot->usb_mute, out_pay[0] ? 1 : 0);
                        else if (br == 0x81) { in_pay[0] = InterlockedCompareExchange(&slot->usb_mute, 0, 0) ? 1 : 0; in_len = 1; }
                        else status = -32;
                    } else if (cs == 0x02) {
                        if (br == 0x01 && buf_len >= 2) {
                            int16_t v = (int16_t)(out_pay[0] | (out_pay[1] << 8));
                            InterlockedExchange(&slot->usb_vol, (LONG)v);
                        } else if (br == 0x81) {
                            int16_t v = (int16_t)InterlockedCompareExchange(&slot->usb_vol, 0, 0);
                            in_pay[0] = (uint8_t)(v & 0xFF); in_pay[1] = (uint8_t)((v >> 8) & 0xFF); in_len = 2;
                        } else if (br == 0x82) {
                            int16_t v = -12288;
                            in_pay[0] = (uint8_t)(v & 0xFF); in_pay[1] = (uint8_t)((v >> 8) & 0xFF); in_len = 2;
                        } else if (br == 0x83) { in_pay[0] = 0; in_pay[1] = 0; in_len = 2; }
                        else if (br == 0x84) { in_pay[0] = 0; in_pay[1] = 1; in_len = 2; }
                        else status = -32;
                    } else status = -32;
                } else {
                    status = -32;
                }
            }
            if (in_len > wl) in_len = wl;
            uint32_t actual = (dir == 0 && status == 0) ? buf_len : (uint32_t)in_len;
            if (dir == 0) in_len = 0;
            if (!send_ret_submit(conn, seq, status, actual, 0, 0, in_pay, in_len, NULL, 0, ctrl_frame, 4096)) break;
        } else if (ep == 1 && is_iso && ((dir == 1 && !slot->is_sink) || (dir == 0 && slot->is_sink))) {
            LONG prev_alt = InterlockedExchange(&slot->alt1, 1);
            if (dir == 0 && slot->is_sink) {
                InterlockedExchange64(&slot->last_iso_out_ms, (LONG64)GetTickCount64());
                if (prev_alt == 0) giga_os_notify_usb_sink_changed();
                // Ingest 48 kHz 16-bit stereo PCM straight into lock-free ring!
                const float inv = 1.0f / 32768.0f;
                for (uint32_t p = 0; p < num_pkts; p++) {
                    if (rx_pkts[p].length >= 4 && (uint64_t)rx_pkts[p].offset + rx_pkts[p].length <= buf_len) {
                        uint64_t frames = rx_pkts[p].length / 4u;
                        if (frames > 2048u) frames = 2048u;
                        const int16_t *in16 = (const int16_t *)(out_pay + rx_pkts[p].offset);
                        for (uint64_t k = 0; k < frames * 2u; k++) out_flt[k] = (float)in16[k] * inv;
                        if (slot->ring) giga_ring_write(slot->ring, out_flt, frames);
                    }
                }
            }
            LARGE_INTEGER now;
            QueryPerformanceCounter(&now);
            int64_t dur = (int64_t)((double)num_pkts * 0.001 * (double)qpf.QuadPart);
            if (!iso_init || (now.QuadPart - next_iso_tick) > (qpf.QuadPart / 8) || (next_iso_tick - now.QuadPart) > (qpf.QuadPart / 4)) {
                next_iso_tick = now.QuadPart + dur;
                iso_init = 1;
            } else {
                next_iso_tick += dur;
            }

            PacerUrb urb;
            memset(&urb, 0, sizeof(urb));
            urb.conn = conn;
            usb_conn_addref(conn);
            urb.slot = slot;
            urb.seq = seq;
            urb.start_frame = start_frame;
            urb.num_pkts = num_pkts;
            urb.total_bytes = (total_iso_bytes > 0) ? (uint32_t)total_iso_bytes : buf_len;
            urb.is_out = (dir == 0);
            urb.complete_tick = next_iso_tick;
            memcpy(urb.pkts, rx_pkts, num_pkts * sizeof(UsbIsoPkt));

            EnterCriticalSection(&g_pacer_cs);
            int wake = (g_pacer_len == 0) || (urb.complete_tick < g_pacer_heap[0].complete_tick);
            pacer_heap_push_locked(&urb);
            LeaveCriticalSection(&g_pacer_cs);
            if (wake && g_pacer_wake) SetEvent(g_pacer_wake);
        } else {
            if (!send_ret_submit(conn, seq, -32, 0, is_iso, start_frame, NULL, 0, rx_pkts, is_iso ? num_pkts : 0, ctrl_frame, 4096)) break;
        }
    }

    InterlockedExchange(&conn->alive, 0);
    shutdown(s, SD_BOTH);
    EnterCriticalSection(&conn->send_cs);
    LeaveCriticalSection(&conn->send_cs);
    usb_conn_release(conn);
    free(out_pay); free(ctrl_frame); free(out_flt);
    InterlockedExchange(&slot->attached, 0);
    if (slot->client_sock == s) slot->client_sock = INVALID_SOCKET;

done:
    closesocket(s);
    if (mmcss) AvRevertMmThreadCharacteristics(mmcss);
    return 0;
}

static DWORD WINAPI usb_accept_thread_fn(LPVOID param) {
    (void)param;
    while (InterlockedCompareExchange(&g_usb_stop, 0, 0) == 0) {
        SOCKET ls = g_listen_sock;
        if (ls == INVALID_SOCKET) break;
        SOCKET c = accept(ls, NULL, NULL);
        if (c == INVALID_SOCKET) break;
        HANDLE th = CreateThread(NULL, 65536, usb_client_thread_fn, (LPVOID)(uintptr_t)c, 0, NULL);
        if (th) CloseHandle(th);
        else closesocket(c);
    }
    return 0;
}

// =========================================================================
// Endpoint Resolution, Branding & usbip.exe Attach Worker
// =========================================================================
static int match_vid_pid(const wchar_t *parent, uint16_t vid, uint16_t pid) {
    wchar_t needle[32];
    _snwprintf(needle, 32, L"VID_%04X&PID_%04X", vid, pid);
    needle[31] = L'\0';
    size_t nlen = wcslen(needle);
    for (const wchar_t *p = parent; *p; p++) {
        size_t i = 0;
        while (i < nlen && p[i] && towupper(p[i]) == towupper(needle[i])) i++;
        if (i == nlen) return 1;
    }
    return 0;
}

static void resolve_slot_endpoint(UsbSlot *sl, int max_attempts) {
    BssAudioDeviceInfo devs[64];
    int want_cap = sl->is_sink ? 0 : 1;
    for (int att = 0; att < max_attempts && InterlockedCompareExchange(&sl->active, 0, 0) != 0 &&
                      InterlockedCompareExchange(&g_usb_stop, 0, 0) == 0; att++) {
        int32_t n = giga_os_enum_devices(devs, 64);
        for (int32_t i = 0; i < n; i++) {
            if (devs[i].isCapture != want_cap) continue;
            if (match_vid_pid(devs[i].parentId, sl->vid, sl->pid)) {
                wchar_t name[128];
                EnterCriticalSection(&sl->meta_cs);
                wcsncpy(sl->endpoint_id, devs[i].id, BSS_MAX_ID_STR - 1);
                sl->endpoint_id[BSS_MAX_ID_STR - 1] = L'\0';
                wcsncpy(name, sl->display_name, 127);
                name[127] = L'\0';
                LeaveCriticalSection(&sl->meta_cs);

                if (sl->is_sink) {
                    InterlockedExchange(&sl->usb_mute, 0);
                    InterlockedExchange(&sl->usb_vol, 0);
                    giga_os_ensure_endpoint_unmuted(devs[i].id);
                    giga_os_notify_usb_sink_changed();
                }
                if (name[0]) {
                    giga_os_rename_endpoint(devs[i].id, name, sl->is_sink ? L"Blood-Output" : L"Blood-Input");
                }
                return;
            }
        }
        if (max_attempts > 1) Sleep(150);
    }
}

void giga_os_usb_refresh_unresolved(void) {
    if (InterlockedCompareExchange(&g_usb_running, 0, 0) == 0) return;
    for (int i = 0; i < USBIP_MAX_SLOTS; i++) {
        if (!g_slots[i].in_use || InterlockedCompareExchange(&g_slots[i].active, 0, 0) == 0) continue;
        EnterCriticalSection(&g_slots[i].meta_cs);
        int empty = (g_slots[i].endpoint_id[0] == L'\0');
        LeaveCriticalSection(&g_slots[i].meta_cs);
        if (empty) resolve_slot_endpoint(&g_slots[i], 1);
    }
}

static DWORD WINAPI attach_worker_fn(LPVOID param) {
    UsbSlot *sl = (UsbSlot *)param;
    if (!sl || !g_usbip_exe[0]) goto out;

    EnterCriticalSection(&g_attach_cs);
    if (InterlockedCompareExchange(&sl->active, 0, 0) == 0 ||
        InterlockedCompareExchange(&sl->attached, 0, 0) != 0 ||
        InterlockedCompareExchange(&g_usb_stop, 0, 0) != 0) {
        LeaveCriticalSection(&g_attach_cs);
        goto out;
    }

    // Snapshot physical default endpoints BEFORE attaching so Windows PnP cannot hijack them!
    if (!g_saved_def_mic[0] || !g_saved_def_ren[0]) {
        BssAudioDeviceInfo devs[64];
        int32_t n = giga_os_enum_devices(devs, 64);
        for (int32_t i = 0; i < n; i++) {
            if (!g_saved_def_mic[0] && devs[i].isCapture && devs[i].isDefault && !devs[i].isVirtual) {
                wcsncpy(g_saved_def_mic, devs[i].id, BSS_MAX_ID_STR - 1);
            }
            if (!g_saved_def_ren[0] && !devs[i].isCapture && devs[i].isDefault && !devs[i].isVirtual) {
                wcsncpy(g_saved_def_ren, devs[i].id, BSS_MAX_ID_STR - 1);
            }
        }
    }

    wchar_t bid_w[32];
    MultiByteToWideChar(CP_UTF8, 0, sl->bus_id, -1, bid_w, 32);
    wchar_t cmd[512];
    _snwprintf(cmd, 512, L"\"%ls\" -t %d attach --once -r 127.0.0.1 -b %ls", g_usbip_exe, USBIP_PORT, bid_w);
    cmd[511] = L'\0';
    uint32_t ec = run_hidden_cmd(cmd, 6000);
    if (ec == 0) {
        for (int w = 0; w < 60 && InterlockedCompareExchange(&sl->attached, 0, 0) == 0 &&
                        InterlockedCompareExchange(&sl->active, 0, 0) != 0 &&
                        InterlockedCompareExchange(&g_usb_stop, 0, 0) == 0; w++) {
            Sleep(50);
        }
    }
    LeaveCriticalSection(&g_attach_cs);

    resolve_slot_endpoint(sl, 100);

    // Restore physical default if Windows PnP hijacked it
    if (InterlockedCompareExchange(&g_usb_stop, 0, 0) == 0) {
        wchar_t my_ep[BSS_MAX_ID_STR] = {0}, cur_def[BSS_MAX_ID_STR] = {0};
        EnterCriticalSection(&sl->meta_cs);
        wcsncpy(my_ep, sl->endpoint_id, BSS_MAX_ID_STR - 1);
        LeaveCriticalSection(&sl->meta_cs);
        if (!sl->is_sink && g_saved_def_mic[0] && my_ep[0]) {
            if (giga_os_get_default_endpoint_id(1, cur_def, BSS_MAX_ID_STR) && _wcsicmp(cur_def, my_ep) == 0) {
                giga_os_set_default_endpoint(1, g_saved_def_mic);
            }
        } else if (sl->is_sink && g_saved_def_ren[0] && my_ep[0]) {
            if (giga_os_get_default_endpoint_id(0, cur_def, BSS_MAX_ID_STR) && _wcsicmp(cur_def, my_ep) == 0) {
                giga_os_set_default_endpoint(0, g_saved_def_ren);
            }
        }
    }

out:
    if (sl) InterlockedExchange(&sl->attach_in_flight, 0);
    return 0;
}

static void detach_all_stale_ports(void) {
    if (!g_usbip_exe[0]) return;
    wchar_t cmd[512];
    _snwprintf(cmd, 512, L"\"%ls\" detach -a", g_usbip_exe);
    cmd[511] = L'\0';
    run_hidden_cmd(cmd, 4000);
}

// =========================================================================
// Public USB/IP Virtual Audio API
// =========================================================================
int32_t giga_os_usb_start(int32_t sample_rate) {
    ensure_usb_cs();
    if (InterlockedCompareExchange(&g_usb_running, 1, 0) != 0) return 1;
    g_usb_engine_sr = (sample_rate >= 8000 && sample_rate <= 384000) ? sample_rate : 48000;
    InterlockedExchange(&g_usb_stop, 0);

    if (!locate_usbip_exe(g_usbip_exe, MAX_PATH) || !service_exists_usbip()) {
        InterlockedExchange(&g_usb_running, 0);
        return 0;
    }

    // Detach any stale virtual ports left behind by a prior unexpected kill
    detach_all_stale_ports();
    Sleep(200);

    if (!ensure_ws2_procs()) { InterlockedExchange(&g_usb_running, 0); return 0; }
    WSADATA wsa;
    WSAStartup(MAKEWORD(2, 2), &wsa);

    SOCKET ls = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (ls == INVALID_SOCKET) { InterlockedExchange(&g_usb_running, 0); return 0; }
    BOOL reuse = TRUE;
    setsockopt(ls, SOL_SOCKET, SO_REUSEADDR, (const char *)&reuse, sizeof(reuse));

    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = htons(USBIP_PORT);
    if (bind(ls, (struct sockaddr *)&addr, sizeof(addr)) != 0 || listen(ls, 16) != 0) {
        closesocket(ls);
        InterlockedExchange(&g_usb_running, 0);
        return 0;
    }

    g_listen_sock = ls;
    if (!g_pacer_wake) g_pacer_wake = CreateEventW(NULL, FALSE, FALSE, NULL);
    g_pacer_thread = CreateThread(NULL, 65536, pacer_thread_fn, NULL, 0, NULL);
    g_accept_thread = CreateThread(NULL, 65536, usb_accept_thread_fn, NULL, 0, NULL);
    return 1;
}

void giga_os_usb_stop(void) {
    if (InterlockedExchange(&g_usb_running, 0) == 0) return;
    InterlockedExchange(&g_usb_stop, 1);

    if (g_listen_sock != INVALID_SOCKET) {
        closesocket(g_listen_sock);
        g_listen_sock = INVALID_SOCKET;
    }
    EnterCriticalSection(&g_usb_cs);
    for (int i = 0; i < USBIP_MAX_SLOTS; i++) {
        if (g_slots[i].in_use) {
            InterlockedExchange(&g_slots[i].active, 0);
            if (g_slots[i].client_sock != INVALID_SOCKET) {
                shutdown(g_slots[i].client_sock, SD_BOTH);
            }
        }
    }
    LeaveCriticalSection(&g_usb_cs);

    if (g_pacer_wake) SetEvent(g_pacer_wake);
    if (g_accept_thread) { WaitForSingleObject(g_accept_thread, 1500); CloseHandle(g_accept_thread); g_accept_thread = NULL; }
    if (g_pacer_thread)  { WaitForSingleObject(g_pacer_thread, 1500);  CloseHandle(g_pacer_thread);  g_pacer_thread = NULL; }
    if (g_pacer_wake) { CloseHandle(g_pacer_wake); g_pacer_wake = NULL; }

    detach_all_stale_ports();

    EnterCriticalSection(&g_usb_cs);
    for (int i = 0; i < USBIP_MAX_SLOTS; i++) {
        if (g_slots[i].in_use) {
            DeleteCriticalSection(&g_slots[i].meta_cs);
            if (g_slots[i].ring) { _aligned_free(g_slots[i].ring); g_slots[i].ring = NULL; }
            g_slots[i].in_use = 0;
        }
    }
    LeaveCriticalSection(&g_usb_cs);
    WSACleanup();
}

static int32_t enable_slot_common(int is_sink, int32_t id, const wchar_t *name) {
    ensure_usb_cs();
    if (InterlockedCompareExchange(&g_usb_running, 0, 0) == 0) {
        if (!giga_os_usb_start(g_usb_engine_sr)) return -1;
    }

    int start_idx = is_sink ? 15 : 0;
    int end_idx   = is_sink ? 30 : 15;
    UsbSlot *slot = NULL;
    int need_attach = 0;

    EnterCriticalSection(&g_usb_cs);
    for (int i = start_idx; i < end_idx; i++) {
        if (g_slots[i].in_use && g_slots[i].id == id) {
            slot = &g_slots[i];
            EnterCriticalSection(&slot->meta_cs);
            if (name && name[0]) {
                wcsncpy(slot->display_name, name, 127);
                slot->display_name[127] = L'\0';
            }
            LeaveCriticalSection(&slot->meta_cs);
            if (InterlockedCompareExchange(&slot->attached, 0, 0) == 0 &&
                InterlockedExchange(&slot->attach_in_flight, 1) == 0) {
                need_attach = 1;
            }
            break;
        }
    }
    if (!slot) {
        for (int i = start_idx; i < end_idx; i++) {
            if (!g_slots[i].in_use) {
                slot = &g_slots[i];
                memset(slot, 0, sizeof(*slot));
                slot->ring = (GigaRing *)_aligned_malloc(sizeof(GigaRing), 64);
                if (!slot->ring) { slot = NULL; break; }
                memset(slot->ring, 0, sizeof(GigaRing));
                slot->in_use = 1;
                slot->id = id;
                slot->is_sink = is_sink;
                slot->slot_num = i + 1;
                snprintf(slot->bus_id, sizeof(slot->bus_id), "1-%d", slot->slot_num);
                slot->vid = 0x1209;
                slot->pid = is_sink ? (uint16_t)(0xB601 + (i - 15)) : (uint16_t)(0xB501 + i);
                InitializeCriticalSection(&slot->meta_cs);
                if (name && name[0]) {
                    wcsncpy(slot->display_name, name, 127);
                    slot->display_name[127] = L'\0';
                }
                slot->client_sock = INVALID_SOCKET;
                slot->active = 1;
                slot->sink_fade_in = 1;
                slot->mic_fade_in = 1;
                giga_ring_reset(slot->ring);
                giga_rs_reset(&slot->rs_mic, (double)g_usb_engine_sr, 48000.0);
                giga_rs_reset(&slot->rs_sink, 48000.0, (double)g_usb_engine_sr);
                build_slot_descriptors(slot);
                slot->attach_in_flight = 1;
                need_attach = 1;
                break;
            }
        }
    }
    LeaveCriticalSection(&g_usb_cs);

    if (!slot) return -1;
    if (need_attach) {
        HANDLE th = CreateThread(NULL, 65536, attach_worker_fn, slot, 0, NULL);
        if (th) CloseHandle(th);
        else InterlockedExchange(&slot->attach_in_flight, 0);
    }
    return 0;
}

static int32_t disable_slot_common(int is_sink, int32_t id) {
    if (!g_usb_cs_init) return 0;
    int start_idx = is_sink ? 15 : 0;
    int end_idx   = is_sink ? 30 : 15;
    EnterCriticalSection(&g_usb_cs);
    for (int i = start_idx; i < end_idx; i++) {
        if (g_slots[i].in_use && g_slots[i].id == id) {
            InterlockedExchange(&g_slots[i].active, 0);
            if (g_slots[i].client_sock != INVALID_SOCKET) {
                shutdown(g_slots[i].client_sock, SD_BOTH);
            }
            g_slots[i].in_use = 0;
            DeleteCriticalSection(&g_slots[i].meta_cs);
            if (g_slots[i].ring) { _aligned_free(g_slots[i].ring); g_slots[i].ring = NULL; }
            break;
        }
    }
    LeaveCriticalSection(&g_usb_cs);
    return 0;
}

int32_t giga_os_usb_mic_enable_w(int32_t mix_id, const wchar_t *name) { return enable_slot_common(0, mix_id, name); }
int32_t giga_os_usb_mic_disable(int32_t mix_id)                       { return disable_slot_common(0, mix_id); }
int32_t giga_os_usb_ch_enable_w(int32_t ch_id, const wchar_t *name)   { return enable_slot_common(1, ch_id, name); }
int32_t giga_os_usb_ch_disable(int32_t ch_id)                         { return disable_slot_common(1, ch_id); }

int32_t giga_os_usb_mic_active_count(void) {
    if (!g_usb_cs_init) return 0;
    int32_t c = 0;
    for (int i = 0; i < 15; i++) if (g_slots[i].in_use && InterlockedCompareExchange(&g_slots[i].active, 0, 0) != 0) c++;
    return c;
}

int32_t giga_os_usb_ch_active_count(void) {
    if (!g_usb_cs_init) return 0;
    int32_t c = 0;
    for (int i = 15; i < 30; i++) if (g_slots[i].in_use && InterlockedCompareExchange(&g_slots[i].active, 0, 0) != 0) c++;
    return c;
}

void giga_os_usb_mic_push(int32_t mix_id, const float *stereo, uint64_t frames) {
    if (!stereo || frames == 0 || InterlockedCompareExchange(&g_usb_running, 0, 0) == 0) return;
    for (int i = 0; i < 15; i++) {
        UsbSlot *sl = &g_slots[i];
        if (!sl->in_use || !sl->ring || sl->id != mix_id) continue;
        if (InterlockedCompareExchange(&sl->attached, 0, 0) == 0) return;
        if (InterlockedCompareExchange(&sl->alt1, 0, 0) == 0) return; // Zero-cost skip when no app captures!
        if (giga_rs_is_bypass(&sl->rs_mic)) {
            if (giga_ring_avail_write(sl->ring) >= frames) giga_ring_write(sl->ring, stereo, frames);
        } else {
            float tmp[2048 * 2];
            uint64_t n = giga_rs_process(&sl->rs_mic, stereo, frames, tmp, 2048u);
            if (n > 0 && giga_ring_avail_write(sl->ring) >= n) giga_ring_write(sl->ring, tmp, n);
        }
        return;
    }
}

int32_t giga_os_usb_ch_pull(int32_t ch_id, float *out_stereo, uint64_t frames) {
    if (!out_stereo || frames == 0 || InterlockedCompareExchange(&g_usb_running, 0, 0) == 0) return 0;
    for (int i = 15; i < 30; i++) {
        UsbSlot *sl = &g_slots[i];
        if (!sl->in_use || !sl->ring || sl->id != ch_id) continue;
        uint64_t avail = giga_ring_avail_read(sl->ring);
        if (avail == 0) { sl->sink_primed = 0; sl->sink_fade_in = 1; return 0; }
        uint64_t target = 576u; // 12 ms USB ISO jitter cushion (1 full 10ms URB + 2ms margin)
        if (!sl->sink_primed) {
            if (avail < target) return 0;
            sl->sink_primed = 1;
            sl->sink_fade_in = 1;
        }
        if (avail > 2880u) {
            giga_ring_discard(sl->ring, avail - target);
        }
        uint64_t got = giga_ring_read(sl->ring, out_stereo, frames);
        if (got == 0) { sl->sink_primed = 0; sl->sink_fade_in = 1; return 0; }
        if (sl->sink_fade_in) {
            uint64_t fade = (got < 48u) ? got : 48u;
            for (uint64_t k = 0; k < fade; k++) {
                float g = (float)k / (float)fade;
                out_stereo[k * 2u] *= g; out_stereo[k * 2u + 1u] *= g;
            }
            sl->sink_fade_in = 0;
        }
        if (got < frames) {
            // Smooth micro-fadeout on partial read without muting for a full 12ms re-prime cycle
            uint64_t fo = (got < 24u) ? got : 24u;
            for (uint64_t k = 0; k < fo; k++) {
                float g = (float)(fo - k) / (float)fo;
                uint64_t idx = (got - fo + k) * 2u;
                out_stereo[idx] *= g; out_stereo[idx + 1u] *= g;
            }
            memset(out_stereo + got * 2u, 0, (frames - got) * 2u * sizeof(float));
            sl->sink_fade_in = 1;
        }
        return 1;
    }
    return 0;
}

int32_t giga_os_usb_ch_get_endpoint_id(int32_t ch_id, wchar_t *out, int cap) {
    if (!out || cap <= 0 || !g_usb_cs_init) return 0;
    out[0] = L'\0';
    for (int i = 15; i < 30; i++) {
        UsbSlot *sl = &g_slots[i];
        if (!sl->in_use || sl->id != ch_id) continue;
        EnterCriticalSection(&sl->meta_cs);
        if (sl->endpoint_id[0]) {
            wcsncpy(out, sl->endpoint_id, (size_t)(cap - 1));
            out[cap - 1] = L'\0';
        }
        LeaveCriticalSection(&sl->meta_cs);
        return out[0] != L'\0' ? 1 : 0;
    }
    return 0;
}

int32_t giga_os_usb_ch_is_streaming(int32_t ch_id) {
    if (InterlockedCompareExchange(&g_usb_running, 0, 0) == 0) return 0;
    for (int i = 15; i < 30; i++) {
        UsbSlot *sl = &g_slots[i];
        if (!sl->in_use || sl->id != ch_id) continue;
        if (InterlockedCompareExchange(&sl->attached, 0, 0) == 0) return 0;
        if (InterlockedCompareExchange(&sl->alt1, 0, 0) != 0) return 1;
        uint64_t last_ms = (uint64_t)InterlockedCompareExchange64(&sl->last_iso_out_ms, 0, 0);
        uint64_t now_ms = GetTickCount64();
        return (last_ms > 0 && now_ms >= last_ms && (now_ms - last_ms) <= 1500u) ? 1 : 0;
    }
    return 0;
}
