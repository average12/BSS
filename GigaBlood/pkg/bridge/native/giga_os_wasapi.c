// Pure C11 Windows WASAPI Hardware I/O (IAudioClient3 + RAW + dataEvent_ Render,
// Physical Mic / Endpoint Loopback / Process Loopback Capture, App Discovery, and MMCSS RT Pacer).
// Compiled directly into Giga.exe via Clang -std=c11 (ZERO C++, ZERO BssAudioEngine.dll!).

#define COBJMACROS
#define CINTERFACE
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif

#include "giga_os_internal.h"

#include <mmdeviceapi.h>
#include <audioclient.h>
#include <audioclientactivationparams.h>
#include <audiopolicy.h>
#include <avrt.h>
#include <ksmedia.h>
#include <malloc.h>
#include <xmmintrin.h>
#include <pmmintrin.h>
#include <wctype.h>
#include <tlhelp32.h>
#include <stdio.h>
#include <stdlib.h>

// Route COM calls through lazy-loaded ole32.dll helpers (zero ole32.dll at process boot!)
#define CoInitializeEx(a, b)           giga_co_init((a), (b))
#define CoUninitialize()               giga_co_uninit()
#define CoCreateInstance(a,b,c,d,e)    giga_co_create((a), (b), (c), (d), (e))
#define CoTaskMemFree(a)               giga_co_free((a))

// =========================================================================
// Explicit GUIDs for C11 COM (Zero missing SDK GUID symbols!)
// =========================================================================
static const CLSID W_CLSID_MMDeviceEnumerator = {
    0xbcde0395, 0xe52f, 0x467c, { 0x8e, 0x3d, 0xc4, 0x57, 0x92, 0x91, 0x69, 0x2e }
};
static const IID W_IID_IMMDeviceEnumerator = {
    0xa95664d2, 0x9614, 0x4f35, { 0xa7, 0x46, 0xde, 0x8d, 0xb6, 0x36, 0x17, 0xe6 }
};
static const IID W_IID_IAudioClient = {
    0x1cb9ad4c, 0xdbfa, 0x4c32, { 0xb1, 0x78, 0xc2, 0xf5, 0x68, 0xa7, 0x03, 0xb2 }
};
static const IID W_IID_IAudioClient3 = {
    0x7ed4ee07, 0x8e67, 0x4cd4, { 0x8c, 0x1a, 0x2b, 0x7a, 0x59, 0x87, 0xad, 0x42 }
};
static const IID W_IID_IAudioRenderClient = {
    0xf294acfc, 0x3146, 0x4483, { 0xa7, 0xbf, 0xad, 0xdc, 0xa7, 0xc2, 0x60, 0xe2 }
};
static const IID W_IID_IAudioCaptureClient = {
    0xc8adbd64, 0xe71e, 0x48a0, { 0xa4, 0xde, 0x18, 0x5c, 0x39, 0x5c, 0xd3, 0x17 }
};
static const IID W_IID_ISimpleAudioVolume = {
    0x87ce5498, 0x68d6, 0x44e5, { 0x92, 0x15, 0x6d, 0xa4, 0x7e, 0xf8, 0x83, 0xd8 }
};
static const IID W_IID_IUnknown = {
    0x00000000, 0x0000, 0x0000, { 0xc0, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x46 }
};
static const IID W_IID_IAgileObject = {
    0x94ea2b94, 0xe9cc, 0x49e0, { 0xc0, 0xff, 0xee, 0x64, 0xca, 0x8f, 0x5b, 0x90 }
};
static const IID W_IID_IActivateAudioInterfaceCompletionHandler = {
    0x41d949ab, 0x9862, 0x444a, { 0x80, 0xf6, 0xc2, 0x61, 0x33, 0x4d, 0xa5, 0xeb }
};
static const GUID W_KSDATAFORMAT_SUBTYPE_IEEE_FLOAT = {
    0x00000003, 0x0000, 0x0010, { 0x80, 0x00, 0x00, 0xaa, 0x00, 0x38, 0x9b, 0x71 }
};

static int is_wf_float(const WAVEFORMATEX *wf) {
    if (!wf) return 0;
    if (wf->wFormatTag == WAVE_FORMAT_IEEE_FLOAT) return 1;
    if (wf->wFormatTag == WAVE_FORMAT_EXTENSIBLE && wf->cbSize >= 22) {
        const WAVEFORMATEXTENSIBLE *ext = (const WAVEFORMATEXTENSIBLE *)wf;
        return memcmp(&ext->SubFormat, &W_KSDATAFORMAT_SUBTYPE_IEEE_FLOAT, sizeof(GUID)) == 0;
    }
    return 0;
}

static inline int is_fatal_wasapi_hr(HRESULT code) {
    return code == AUDCLNT_E_DEVICE_INVALIDATED ||
           code == AUDCLNT_E_SERVICE_NOT_RUNNING ||
           code == AUDCLNT_E_RESOURCES_INVALIDATED ||
           code == AUDCLNT_E_ENDPOINT_CREATE_FAILED;
}

static inline void resamp_q_append(float *q, uint64_t *q_frames, uint64_t cap, const float *src, uint64_t n) {
    if (!q || !q_frames || !src || n == 0) return;
    uint64_t space = (cap > *q_frames) ? (cap - *q_frames) : 0u;
    if (n > space) n = space;
    if (n > 0) {
        memcpy(q + (*q_frames) * 2u, src, (size_t)n * 2u * sizeof(float));
        *q_frames += n;
    }
}

static inline void resamp_q_consume(float *q, uint64_t *q_frames, uint64_t n) {
    if (!q || !q_frames || n == 0 || *q_frames == 0) return;
    if (n >= *q_frames) {
        *q_frames = 0;
    } else {
        uint64_t rem = *q_frames - n;
        memmove(q, q + n * 2u, (size_t)rem * 2u * sizeof(float));
        *q_frames = rem;
    }
}

// =========================================================================
// 0. Lazy-Loaded AVRT & MMDevAPI Entrypoints (Zero static avrt/mmdevapi DLL at boot!)
// =========================================================================
typedef HANDLE (WINAPI *PFN_AvSetMmThreadCharacteristicsW)(LPCWSTR, LPDWORD);
typedef BOOL   (WINAPI *PFN_AvSetMmThreadPriority)(HANDLE, AVRT_PRIORITY);
typedef BOOL   (WINAPI *PFN_AvRevertMmThreadCharacteristics)(HANDLE);
typedef HRESULT (WINAPI *PFN_ActivateAudioInterfaceAsync)(
    LPCWSTR, REFIID, PROPVARIANT *, IActivateAudioInterfaceCompletionHandler *,
    IActivateAudioInterfaceAsyncOperation **);

static PFN_AvSetMmThreadCharacteristicsW   g_pAvSet = NULL;
static PFN_AvSetMmThreadPriority           g_pAvPrio = NULL;
static PFN_AvRevertMmThreadCharacteristics g_pAvRev = NULL;
static volatile LONG                       g_avrt_init = 0;

static void ensure_avrt_procs(void) {
    if (InterlockedCompareExchange(&g_avrt_init, 0, 0) == 2) return;
    if (InterlockedCompareExchange(&g_avrt_init, 1, 0) == 0) {
        HMODULE h = LoadLibraryW(L"avrt.dll");
        if (h) {
            g_pAvSet  = (PFN_AvSetMmThreadCharacteristicsW)GetProcAddress(h, "AvSetMmThreadCharacteristicsW");
            g_pAvPrio = (PFN_AvSetMmThreadPriority)GetProcAddress(h, "AvSetMmThreadPriority");
            g_pAvRev  = (PFN_AvRevertMmThreadCharacteristics)GetProcAddress(h, "AvRevertMmThreadCharacteristics");
        }
        InterlockedExchange(&g_avrt_init, 2);
    } else {
        while (InterlockedCompareExchange(&g_avrt_init, 2, 2) != 2) Sleep(0);
    }
}

HANDLE giga_avrt_enter(const wchar_t *task_name, DWORD *task_idx) {
    ensure_avrt_procs();
    return g_pAvSet ? g_pAvSet(task_name, task_idx) : NULL;
}
void giga_avrt_set_critical(HANDLE h) {
    if (h && g_pAvPrio) g_pAvPrio(h, AVRT_PRIORITY_CRITICAL);
}
void giga_avrt_leave(HANDLE h) {
    if (h && g_pAvRev) g_pAvRev(h);
}

static HRESULT lazy_activate_audio_interface_async(
    LPCWSTR dev_path, REFIID riid, PROPVARIANT *params,
    IActivateAudioInterfaceCompletionHandler *handler,
    IActivateAudioInterfaceAsyncOperation **op
) {
    static PFN_ActivateAudioInterfaceAsync pfn = NULL;
    static volatile LONG init = 0;
    if (InterlockedCompareExchange(&init, 0, 0) != 2) {
        if (InterlockedCompareExchange(&init, 1, 0) == 0) {
            HMODULE h = LoadLibraryW(L"mmdevapi.dll");
            if (h) pfn = (PFN_ActivateAudioInterfaceAsync)GetProcAddress(h, "ActivateAudioInterfaceAsync");
            InterlockedExchange(&init, 2);
        } else {
            while (InterlockedCompareExchange(&init, 2, 2) != 2) Sleep(0);
        }
    }
    return pfn ? pfn(dev_path, riid, params, handler, op) : E_NOTIMPL;
}

// =========================================================================
// 1. Real-Time MMCSS Pro Audio Pacer for the Pure-Blood Mixer Thread
// =========================================================================
static LARGE_INTEGER g_qpf;
static int64_t       g_rt_period_ticks = 0;
static int64_t       g_rt_next_tick = 0;
static HANDLE        g_rt_timer = NULL;
static HANDLE        g_rt_mmcss = NULL;
static volatile LONG g_rt_xruns = 0;

static void ensure_qpf(void) {
    if (g_qpf.QuadPart == 0) QueryPerformanceFrequency(&g_qpf);
}

uint64_t giga_os_qpc_now_us(void) {
    ensure_qpf();
    LARGE_INTEGER now;
    QueryPerformanceCounter(&now);
    return (uint64_t)((double)now.QuadPart * 1e6 / (double)g_qpf.QuadPart);
}

void giga_os_rt_enter(int32_t sample_rate, int32_t buffer_frames) {
    _MM_SET_FLUSH_ZERO_MODE(_MM_FLUSH_ZERO_ON);
    _MM_SET_DENORMALS_ZERO_MODE(_MM_DENORMALS_ZERO_ON);
    ensure_qpf();
    if (sample_rate < 8000) sample_rate = 48000;
    if (buffer_frames < 32) buffer_frames = 96;
    g_rt_period_ticks = (int64_t)((double)g_qpf.QuadPart * (double)buffer_frames / (double)sample_rate);
    if (g_rt_period_ticks < 1) g_rt_period_ticks = 1;
    LARGE_INTEGER now;
    QueryPerformanceCounter(&now);
    g_rt_next_tick = now.QuadPart + g_rt_period_ticks;
    InterlockedExchange(&g_rt_xruns, 0);

    DWORD task_idx = 0;
    giga_timer_1ms_begin();
    g_rt_mmcss = giga_avrt_enter(L"Pro Audio", &task_idx);
    if (g_rt_mmcss) giga_avrt_set_critical(g_rt_mmcss);

    g_rt_timer = CreateWaitableTimerExW(NULL, NULL, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
    if (!g_rt_timer) g_rt_timer = CreateWaitableTimerW(NULL, FALSE, NULL);
}

void giga_os_rt_leave(void) {
    if (g_rt_timer) { CloseHandle(g_rt_timer); g_rt_timer = NULL; }
    if (g_rt_mmcss) { giga_avrt_leave(g_rt_mmcss); g_rt_mmcss = NULL; }
    giga_timer_1ms_end();
}

uint32_t giga_os_rt_wait_tick(int32_t is_active) {
    ensure_qpf();
    LARGE_INTEGER now;
    QueryPerformanceCounter(&now);

    int64_t rem = g_rt_next_tick - now.QuadPart;
    if (rem < -(g_rt_period_ticks * 2)) {
        // Missed more than 2 periods -> count XRun and re-anchor cleanly
        InterlockedIncrement(&g_rt_xruns);
        g_rt_next_tick = now.QuadPart + g_rt_period_ticks;
        return (uint32_t)InterlockedCompareExchange(&g_rt_xruns, 0, 0);
    }

    int64_t spin_guard = is_active ? (g_qpf.QuadPart / 3000) : 0; // ~333 us hybrid spin when active, 0 when idle
    if (rem > spin_guard && g_rt_timer) {
        int64_t sleep_ticks = rem - spin_guard;
        int64_t sleep_100ns = (int64_t)((double)sleep_ticks * 1e7 / (double)g_qpf.QuadPart);
        if (sleep_100ns > 500) {
            LARGE_INTEGER due;
            due.QuadPart = -sleep_100ns;
            SetWaitableTimer(g_rt_timer, &due, 0, NULL, NULL, FALSE);
            WaitForSingleObject(g_rt_timer, 50);
        }
    }

    if (is_active) {
        for (;;) {
            QueryPerformanceCounter(&now);
            if (now.QuadPart >= g_rt_next_tick) break;
            _mm_pause();
        }
    }

    g_rt_next_tick += g_rt_period_ticks;
    return (uint32_t)InterlockedCompareExchange(&g_rt_xruns, 0, 0);
}

// =========================================================================
// 2. WASAPI Render Pool (IAudioClient3 + RAW + dataEvent_ Ultra-Low Latency)
// =========================================================================
#define GIGA_MAX_RENDERS   16
#define GIGA_MAX_MIX_OUTS  8
#define GIGA_RENDER_Q_CAP  8192u

typedef struct {
    int            in_use;
    int            ref_count;
    wchar_t        device_id[BSS_MAX_ID_STR];
    int32_t        engine_sr;
    GigaRing       ring;
    float          resamp_q[GIGA_RENDER_Q_CAP * 2u];
    uint64_t       resamp_q_frames;
    float          in_tmp[4096 * 2];
    float          rs_chunk[GIGA_RENDER_Q_CAP * 2u];
    float          out_tmp[4096 * 2];
    HANDLE         data_event;
    HANDLE         thread;
    volatile LONG  waiting_for_data;
    volatile LONG  stop_req;
    volatile LONG  running;
    volatile LONG  failed;
} GigaRenderSlot;

typedef struct {
    int     in_use;
    int32_t mix_id;
    int     render_idxs[GIGA_MAX_MIX_OUTS];
    int     render_count;
} GigaMixRenderMap;

static CRITICAL_SECTION g_render_cs;
static int              g_render_cs_init = 0;
static GigaRenderSlot  *g_renders[GIGA_MAX_RENDERS];
static GigaMixRenderMap g_mix_maps[GIGA_MAX_MIXES];
static volatile LONG    g_mon_mix_id = 1;
static volatile LONG    g_mon_render_idx = -1;
static volatile LONG    g_render_xruns = 0;
static int32_t          g_engine_sr = 48000;

uint32_t giga_os_render_xrun_count(void) {
    return (uint32_t)InterlockedCompareExchange(&g_render_xruns, 0, 0);
}

int32_t giga_os_render_get_monitor_ok(void) {
    if (!g_render_cs_init) return 0;
    EnterCriticalSection(&g_render_cs);
    int mon_idx = (int)InterlockedCompareExchange(&g_mon_render_idx, 0, 0);
    int32_t ok = 0;
    if (mon_idx >= 0 && mon_idx < GIGA_MAX_RENDERS && g_renders[mon_idx] && g_renders[mon_idx]->in_use) {
        if (InterlockedCompareExchange(&g_renders[mon_idx]->running, 0, 0) != 0 &&
            InterlockedCompareExchange(&g_renders[mon_idx]->failed, 0, 0) == 0) {
            ok = 1;
        }
    }
    LeaveCriticalSection(&g_render_cs);
    return ok;
}

static void write_dev_fmt(const float *in_s, size_t frames, uint8_t *raw, uint16_t ch, uint16_t bps_bits, int is_flt) {
    if (is_flt && bps_bits == 32 && ch == 2) {
        float *dst = (float *)raw;
        size_t n = frames * 2;
        for (size_t i = 0; i < n; i++) dst[i] = giga_clamp_f32(in_s[i], -1.0f, 1.0f);
        return;
    }
    uint32_t bps = bps_bits / 8u;
    uint32_t stride = bps * ch;
    memset(raw, 0, frames * stride);
    for (size_t f = 0; f < frames; f++) {
        uint8_t *fp = raw + f * stride;
        float l = giga_clamp_f32(in_s[f * 2], -1.0f, 1.0f);
        float r = giga_clamp_f32(in_s[f * 2 + 1], -1.0f, 1.0f);
        float vals[2] = { (ch == 1) ? 0.5f * (l + r) : l, r };
        int nch = (ch == 1) ? 1 : 2;
        for (int c = 0; c < nch; c++) {
            uint8_t *p = fp + (size_t)c * bps;
            float s = vals[c];
            if (is_flt && bps_bits == 32) {
                memcpy(p, &s, 4);
            } else if (bps_bits == 16) {
                int16_t v = (int16_t)lrintf(s * 32767.0f);
                memcpy(p, &v, 2);
            } else if (bps_bits == 24) {
                int32_t v = (int32_t)lrintf(s * 8388607.0f);
                p[0] = (uint8_t)(v & 0xFF);
                p[1] = (uint8_t)((v >> 8) & 0xFF);
                p[2] = (uint8_t)((v >> 16) & 0xFF);
            } else if (bps_bits == 32) {
                int32_t v = (int32_t)((double)s * 2147483647.0);
                memcpy(p, &v, 4);
            }
        }
    }
}

static DWORD WINAPI render_thread_fn(LPVOID param) {
    GigaRenderSlot *slot = (GigaRenderSlot *)param;
    _MM_SET_FLUSH_ZERO_MODE(_MM_FLUSH_ZERO_ON);
    _MM_SET_DENORMALS_ZERO_MODE(_MM_DENORMALS_ZERO_ON);

    HRESULT hr_com = CoInitializeEx(NULL, COINIT_MULTITHREADED);
    DWORD tidx = 0;
    HANDLE mmcss = giga_avrt_enter(L"Pro Audio", &tidx);
    if (mmcss) giga_avrt_set_critical(mmcss);

    IMMDeviceEnumerator *en = NULL;
    IMMDevice *dev = NULL;
    IAudioClient3 *ac3 = NULL;
    IAudioClient *ac = NULL;
    IAudioRenderClient *rc = NULL;
    WAVEFORMATEX *mix_fmt = NULL;
    WAVEFORMATEX fallback_fmt;
    memset(&fallback_fmt, 0, sizeof(fallback_fmt));
    int free_mix_fmt = 0;
    HANDLE ready_ev = CreateEventW(NULL, FALSE, FALSE, NULL);

    HRESULT hr = CoCreateInstance(&W_CLSID_MMDeviceEnumerator, NULL, CLSCTX_ALL, &W_IID_IMMDeviceEnumerator, (void **)&en);
    if (SUCCEEDED(hr) && en) {
        if (slot->device_id[0]) {
            hr = IMMDeviceEnumerator_GetDevice(en, slot->device_id, &dev);
        } else {
            hr = IMMDeviceEnumerator_GetDefaultAudioEndpoint(en, eRender, eConsole, &dev);
        }
    }
    if (SUCCEEDED(hr) && dev) {
        if (SUCCEEDED(IMMDevice_Activate(dev, &W_IID_IAudioClient3, CLSCTX_ALL, NULL, (void **)&ac3)) && ac3) {
            ac = (IAudioClient *)ac3;
            IAudioClient_AddRef(ac);
        } else {
            hr = IMMDevice_Activate(dev, &W_IID_IAudioClient, CLSCTX_ALL, NULL, (void **)&ac);
        }
    }
    if (SUCCEEDED(hr) && ac) {
        hr = IAudioClient_GetMixFormat(ac, &mix_fmt);
        if (SUCCEEDED(hr) && mix_fmt) free_mix_fmt = 1;
    }

    int use_event = 1;
    int used_ac3 = 0;
    UINT32 chosen_period = 0;
    UINT32 buf_frames = 0;
    int eng_sr = slot->engine_sr > 0 ? slot->engine_sr : 48000;

    if (SUCCEEDED(hr) && ac && mix_fmt && ready_ev) {
        if (ac3) {
            AudioClientProperties props;
            memset(&props, 0, sizeof(props));
            props.cbSize = sizeof(props);
            props.bIsOffload = FALSE;
            props.eCategory = AudioCategory_Media;
            props.Options = AUDCLNT_STREAMOPTIONS_RAW;
            if (FAILED(IAudioClient3_SetClientProperties(ac3, &props))) {
                props.Options = AUDCLNT_STREAMOPTIONS_NONE;
                IAudioClient3_SetClientProperties(ac3, &props);
            }
            UINT32 def_p = 0, fund_p = 0, min_p = 0, max_p = 0;
            if (SUCCEEDED(IAudioClient3_GetSharedModeEnginePeriod(ac3, mix_fmt, &def_p, &fund_p, &min_p, &max_p)) && min_p > 0) {
                hr = IAudioClient3_InitializeSharedAudioStream(ac3, AUDCLNT_STREAMFLAGS_EVENTCALLBACK, min_p, mix_fmt, NULL);
                if (SUCCEEDED(hr)) {
                    used_ac3 = 1;
                    chosen_period = min_p;
                } else {
                    IAudioClient3_Release(ac3); ac3 = NULL;
                    IAudioClient_Release(ac); ac = NULL;
                    IMMDevice_Activate(dev, &W_IID_IAudioClient, CLSCTX_ALL, NULL, (void **)&ac);
                }
            }
        }
        if (!used_ac3 && ac) {
            REFERENCE_TIME def_p = 0, min_p = 0;
            REFERENCE_TIME dur = 300000; // 30 ms
            if (SUCCEEDED(IAudioClient_GetDevicePeriod(ac, &def_p, &min_p)) && def_p > 0) {
                if (def_p * 3 > dur) dur = def_p * 3;
                chosen_period = (UINT32)((def_p * (REFERENCE_TIME)mix_fmt->nSamplesPerSec + 5000000) / 10000000);
            }
            hr = IAudioClient_Initialize(ac, AUDCLNT_SHAREMODE_SHARED, AUDCLNT_STREAMFLAGS_EVENTCALLBACK, dur, 0, mix_fmt, NULL);
        }
        if (FAILED(hr) && dev) {
            // Fallback 1: polling mode without EVENTCALLBACK
            if (ac3) { IAudioClient3_Release(ac3); ac3 = NULL; }
            if (ac)  { IAudioClient_Release(ac); ac = NULL; }
            use_event = 0;
            if (SUCCEEDED(IMMDevice_Activate(dev, &W_IID_IAudioClient, CLSCTX_ALL, NULL, (void **)&ac)) && ac) {
                hr = IAudioClient_Initialize(ac, AUDCLNT_SHAREMODE_SHARED, 0, 0, 0, mix_fmt, NULL);
            }
        }
        if (FAILED(hr) && dev) {
            // Fallback 2: Windows WASAPI auto-convert standard 32-bit float stereo (surround / Spatial / exotic DACs)
            if (ac3) { IAudioClient3_Release(ac3); ac3 = NULL; }
            if (ac)  { IAudioClient_Release(ac); ac = NULL; }
            use_event = 0;
            if (SUCCEEDED(IMMDevice_Activate(dev, &W_IID_IAudioClient, CLSCTX_ALL, NULL, (void **)&ac)) && ac) {
                if (free_mix_fmt && mix_fmt) { CoTaskMemFree(mix_fmt); mix_fmt = NULL; free_mix_fmt = 0; }
                fallback_fmt.wFormatTag = WAVE_FORMAT_IEEE_FLOAT;
                fallback_fmt.nChannels = 2;
                fallback_fmt.nSamplesPerSec = (DWORD)eng_sr;
                fallback_fmt.wBitsPerSample = 32;
                fallback_fmt.nBlockAlign = 8;
                fallback_fmt.nAvgBytesPerSec = fallback_fmt.nSamplesPerSec * 8u;
                fallback_fmt.cbSize = 0;
                mix_fmt = &fallback_fmt;
                hr = IAudioClient_Initialize(
                    ac, AUDCLNT_SHAREMODE_SHARED,
                    AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM | AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY,
                    0, 0, mix_fmt, NULL);
            }
        }
        if (SUCCEEDED(hr) && use_event) {
            hr = IAudioClient_SetEventHandle(ac, ready_ev);
        }
        if (SUCCEEDED(hr)) hr = IAudioClient_GetBufferSize(ac, &buf_frames);
        if (SUCCEEDED(hr)) hr = IAudioClient_GetService(ac, &W_IID_IAudioRenderClient, (void **)&rc);
        if (SUCCEEDED(hr) && rc) {
            // Self-heal own render session volume (1.0, unmuted)
            ISimpleAudioVolume *sv = NULL;
            if (SUCCEEDED(IAudioClient_GetService(ac, &W_IID_ISimpleAudioVolume, (void **)&sv)) && sv) {
                ISimpleAudioVolume_SetMute(sv, FALSE, NULL);
                ISimpleAudioVolume_SetMasterVolume(sv, 1.0f, NULL);
                ISimpleAudioVolume_Release(sv);
            }
            BYTE *init_buf = NULL;
            if (SUCCEEDED(IAudioRenderClient_GetBuffer(rc, buf_frames, &init_buf)) && init_buf) {
                IAudioRenderClient_ReleaseBuffer(rc, buf_frames, AUDCLNT_BUFFERFLAGS_SILENT);
            }
            hr = IAudioClient_Start(ac);
        }
    }

    if (FAILED(hr) || !rc || !mix_fmt || buf_frames == 0) {
        InterlockedExchange(&slot->failed, 1);
    } else {
        InterlockedExchange(&slot->running, 1);
        uint32_t dev_sr = (uint32_t)(mix_fmt->nSamplesPerSec > 8000 ? mix_fmt->nSamplesPerSec : 48000);
        uint16_t dev_ch = mix_fmt->nChannels;
        uint16_t dev_bps = mix_fmt->wBitsPerSample;
        int dev_flt = is_wf_float(mix_fmt);
        double base_ratio = (double)eng_sr / (double)dev_sr;
        int rates_match = (fabs((double)eng_sr - (double)dev_sr) < 0.5);

        if (chosen_period == 0) {
            UINT32 d10 = dev_sr / 100u;
            chosen_period = (d10 > 96u) ? d10 : 96u;
        }
        uint32_t actual_period_ms = (uint32_t)ceil((double)chosen_period * 1000.0 / (double)dev_sr);
        if (actual_period_ms < 2u) actual_period_ms = 2u;
        int fast_period = (actual_period_ms <= 4u);

        // Period-aware buffers: ultra-low-latency for wired WaveRT (<=4ms) AND crackle-free for 10ms+ / BT headsets!
        uint64_t min_prime        = (uint64_t)eng_sr * (fast_period ? 4u  : 16u) / 1000u;
        uint64_t target_fill      = (uint64_t)eng_sr * (fast_period ? 8u  : 24u) / 1000u;
        uint64_t low_thresh       = (uint64_t)eng_sr * (fast_period ? 3u  : 10u) / 1000u;
        uint64_t high_thresh      = (uint64_t)eng_sr * (fast_period ? 18u : 44u) / 1000u;
        uint64_t extreme_trim     = (uint64_t)eng_sr * (fast_period ? 50u : 90u) / 1000u;

        UINT32 silent_chunk = (chosen_period < buf_frames) ? chosen_period : buf_frames;
        if (silent_chunk < 1u) silent_chunk = 1u;

        UINT32 pad_headroom = (UINT32)((uint64_t)dev_sr * (fast_period ? 3u : 6u) / 1000u);
        UINT32 max_desired_pad = chosen_period + pad_headroom;
        if (max_desired_pad > buf_frames) max_desired_pad = buf_frames;
        if (max_desired_pad < chosen_period) max_desired_pad = (chosen_period < buf_frames ? chosen_period : buf_frames);

        DWORD wait_timeout_ms = actual_period_ms;
        if (wait_timeout_ms < 2u) wait_timeout_ms = 2u;
        if (wait_timeout_ms > 6u) wait_timeout_ms = 6u;

        GigaResampler rs;
        giga_rs_reset(&rs, (double)eng_sr, (double)dev_sr);
        slot->resamp_q_frames = 0;

        int was_silent = 1;
        int drift_active = 0;
        int consecutive_errors = 0;
        HANDLE wait_hs[2] = { ready_ev, slot->data_event };
        DWORD wait_cnt = slot->data_event ? 2u : 1u;

        while (InterlockedCompareExchange(&slot->stop_req, 0, 0) == 0) {
            if (use_event) {
                InterlockedExchange(&slot->waiting_for_data, 1);
                WaitForMultipleObjects(wait_cnt, wait_hs, FALSE, wait_timeout_ms);
                InterlockedExchange(&slot->waiting_for_data, 0);
            } else {
                Sleep(1);
            }
            if (InterlockedCompareExchange(&slot->stop_req, 0, 0) != 0) break;

            UINT32 pad = 0;
            HRESULT hr_p = IAudioClient_GetCurrentPadding(ac, &pad);
            if (FAILED(hr_p)) {
                if (is_fatal_wasapi_hr(hr_p) || ++consecutive_errors > 5) {
                    InterlockedExchange(&slot->failed, 1);
                    break;
                }
                continue;
            }
            if (pad >= buf_frames) continue;
            if (!was_silent && pad >= max_desired_pad) continue;

            UINT32 avail_out = (!was_silent && pad < max_desired_pad)
                ? ((buf_frames - pad < max_desired_pad - pad) ? (buf_frames - pad) : (max_desired_pad - pad))
                : (buf_frames - pad);
            if (avail_out == 0) continue;
            if (avail_out > 4096u) avail_out = 4096u;

            uint64_t ring_avail = giga_ring_avail_read(&slot->ring);

            // Prime cushion on start/recovery so the first callback never underruns
            if (was_silent && slot->resamp_q_frames == 0 && ring_avail < min_prime) {
                if (pad > silent_chunk) continue;
                UINT32 to_sil = (avail_out < silent_chunk) ? avail_out : silent_chunk;
                BYTE *dst = NULL;
                HRESULT hr_b = IAudioRenderClient_GetBuffer(rc, to_sil, &dst);
                if (FAILED(hr_b)) {
                    if (is_fatal_wasapi_hr(hr_b) || ++consecutive_errors > 5) {
                        InterlockedExchange(&slot->failed, 1);
                        break;
                    }
                    continue;
                }
                HRESULT hr_r = IAudioRenderClient_ReleaseBuffer(rc, to_sil, AUDCLNT_BUFFERFLAGS_SILENT);
                if (FAILED(hr_r)) {
                    if (is_fatal_wasapi_hr(hr_r) || ++consecutive_errors > 5) {
                        InterlockedExchange(&slot->failed, 1);
                        break;
                    }
                    continue;
                }
                consecutive_errors = 0;
                continue;
            }

            // Extreme stall safety trim
            if (ring_avail > extreme_trim) {
                giga_ring_discard(&slot->ring, ring_avail - target_fill);
                slot->resamp_q_frames = 0;
                giga_rs_reset(&rs, (double)eng_sr, (double)dev_sr);
                drift_active = 0;
                was_silent = 1;
                ring_avail = giga_ring_avail_read(&slot->ring);
            }

            // Anti-static hysteresis ASRC clock-drift tracking (clean flush_to_bypass on exit!)
            if (!was_silent) {
                uint64_t db_lo = (target_fill > 192u) ? (target_fill - 192u) : 0u;
                uint64_t db_hi = target_fill + 192u;
                if (!drift_active && (ring_avail > high_thresh || ring_avail < low_thresh)) {
                    drift_active = 1;
                } else if (drift_active && rates_match && ring_avail >= db_lo && ring_avail <= db_hi) {
                    drift_active = 0;
                    uint64_t fl = giga_rs_flush_to_bypass(&rs, slot->rs_chunk, 16u);
                    if (fl > 0) {
                        resamp_q_append(slot->resamp_q, &slot->resamp_q_frames, GIGA_RENDER_Q_CAP, slot->rs_chunk, fl);
                    }
                }
                if (drift_active || !rates_match) {
                    double err = (double)((int64_t)ring_avail - (int64_t)target_fill);
                    double nudge = err / ((double)eng_sr * 4.0);
                    if (nudge < -0.0025) nudge = -0.0025;
                    if (nudge > 0.0025) nudge = 0.0025;
                    giga_rs_set_ratio(&rs, base_ratio * (1.0 + nudge));
                }
            } else {
                if (drift_active) {
                    drift_active = 0;
                    giga_rs_reset(&rs, (double)eng_sr, (double)dev_sr);
                } else {
                    giga_rs_set_ratio(&rs, base_ratio);
                }
            }

            // Fast zero-copy bypass path when rates match, not drifting, and resamp_q is drained
            if (giga_rs_is_bypass(&rs) && slot->resamp_q_frames == 0) {
                if (ring_avail == 0) {
                    if (pad > 0) continue; // DAC still has queued audio; wait instead of injecting zeros!
                    UINT32 to_sil = (avail_out < silent_chunk) ? avail_out : silent_chunk;
                    BYTE *dst = NULL;
                    HRESULT hr_b = IAudioRenderClient_GetBuffer(rc, to_sil, &dst);
                    if (FAILED(hr_b)) {
                        if (is_fatal_wasapi_hr(hr_b) || ++consecutive_errors > 5) {
                            InterlockedExchange(&slot->failed, 1);
                            break;
                        }
                        continue;
                    }
                    if (!was_silent) {
                        InterlockedIncrement(&g_render_xruns);
                        was_silent = 1;
                    }
                    HRESULT hr_r = IAudioRenderClient_ReleaseBuffer(rc, to_sil, AUDCLNT_BUFFERFLAGS_SILENT);
                    if (FAILED(hr_r)) {
                        if (is_fatal_wasapi_hr(hr_r) || ++consecutive_errors > 5) {
                            InterlockedExchange(&slot->failed, 1);
                            break;
                        }
                        continue;
                    }
                    consecutive_errors = 0;
                    continue;
                }

                UINT32 write_frames = (ring_avail < (uint64_t)avail_out) ? (UINT32)ring_avail : avail_out;
                BYTE *dst = NULL;
                HRESULT hr_b = IAudioRenderClient_GetBuffer(rc, write_frames, &dst);
                if (FAILED(hr_b) || !dst) {
                    if (is_fatal_wasapi_hr(hr_b) || ++consecutive_errors > 5) {
                        InterlockedExchange(&slot->failed, 1);
                        break;
                    }
                    continue;
                }
                uint64_t copy_frames = giga_ring_read(&slot->ring, slot->out_tmp, write_frames);
                if (copy_frames < write_frames) {
                    memset(slot->out_tmp + copy_frames * 2u, 0, (size_t)(write_frames - copy_frames) * 2u * sizeof(float));
                }
                if (was_silent && copy_frames > 0) {
                    uint64_t fade = (copy_frames < 48u) ? copy_frames : 48u;
                    for (uint64_t i = 0; i < fade; i++) {
                        float g = (float)i / (float)fade;
                        slot->out_tmp[i * 2u] *= g;
                        slot->out_tmp[i * 2u + 1u] *= g;
                    }
                    was_silent = 0;
                }
                if (copy_frames > 0) {
                    giga_rs_seed(&rs, slot->out_tmp, copy_frames);
                }
                write_dev_fmt(slot->out_tmp, write_frames, dst, dev_ch, dev_bps, dev_flt);
                HRESULT hr_r = IAudioRenderClient_ReleaseBuffer(rc, write_frames, 0);
                if (FAILED(hr_r)) {
                    if (is_fatal_wasapi_hr(hr_r) || ++consecutive_errors > 5) {
                        InterlockedExchange(&slot->failed, 1);
                        break;
                    }
                    continue;
                }
                consecutive_errors = 0;
                continue;
            }

            // Continuous resampled / queued path: preserves EVERY resampled frame in slot->resamp_q (ZERO dropped frames!)
            if (slot->resamp_q_frames < (uint64_t)avail_out && ring_avail > 0) {
                uint64_t need_out = (uint64_t)avail_out - slot->resamp_q_frames;
                uint64_t q_space = (GIGA_RENDER_Q_CAP > slot->resamp_q_frames) ? (GIGA_RENDER_Q_CAP - slot->resamp_q_frames) : 0u;
                if (q_space > 0) {
                    uint64_t need_in = giga_rs_is_bypass(&rs)
                        ? need_out
                        : ((uint64_t)ceil((double)need_out * rs.ratio) + 4u);
                    if (need_in > 4096u) need_in = 4096u;
                    if (need_in > ring_avail) need_in = ring_avail;
                    if (giga_rs_is_bypass(&rs) && need_in > q_space) need_in = q_space;
                    uint64_t got_in = giga_ring_read(&slot->ring, slot->in_tmp, need_in);
                    if (got_in > 0) {
                        if (giga_rs_is_bypass(&rs)) {
                            resamp_q_append(slot->resamp_q, &slot->resamp_q_frames, GIGA_RENDER_Q_CAP, slot->in_tmp, got_in);
                            giga_rs_seed(&rs, slot->in_tmp, got_in);
                        } else {
                            uint64_t rf = giga_rs_process(&rs, slot->in_tmp, got_in, slot->rs_chunk, q_space);
                            if (rf > 0) {
                                resamp_q_append(slot->resamp_q, &slot->resamp_q_frames, GIGA_RENDER_Q_CAP, slot->rs_chunk, rf);
                            }
                        }
                    }
                }
            }

            if (slot->resamp_q_frames == 0) {
                if (pad > 0) continue;
                UINT32 to_sil = (avail_out < silent_chunk) ? avail_out : silent_chunk;
                BYTE *dst = NULL;
                HRESULT hr_b = IAudioRenderClient_GetBuffer(rc, to_sil, &dst);
                if (FAILED(hr_b)) {
                    if (is_fatal_wasapi_hr(hr_b) || ++consecutive_errors > 5) {
                        InterlockedExchange(&slot->failed, 1);
                        break;
                    }
                    continue;
                }
                if (!was_silent) {
                    InterlockedIncrement(&g_render_xruns);
                    was_silent = 1;
                }
                HRESULT hr_r = IAudioRenderClient_ReleaseBuffer(rc, to_sil, AUDCLNT_BUFFERFLAGS_SILENT);
                if (FAILED(hr_r)) {
                    if (is_fatal_wasapi_hr(hr_r) || ++consecutive_errors > 5) {
                        InterlockedExchange(&slot->failed, 1);
                        break;
                    }
                    continue;
                }
                consecutive_errors = 0;
                continue;
            }

            UINT32 write_frames = (slot->resamp_q_frames < (uint64_t)avail_out) ? (UINT32)slot->resamp_q_frames : avail_out;
            BYTE *dst = NULL;
            HRESULT hr_b = IAudioRenderClient_GetBuffer(rc, write_frames, &dst);
            if (FAILED(hr_b) || !dst) {
                if (is_fatal_wasapi_hr(hr_b) || ++consecutive_errors > 5) {
                    InterlockedExchange(&slot->failed, 1);
                    break;
                }
                continue;
            }

            memcpy(slot->out_tmp, slot->resamp_q, (size_t)write_frames * 2u * sizeof(float));
            resamp_q_consume(slot->resamp_q, &slot->resamp_q_frames, write_frames);

            if (was_silent) {
                uint64_t fade = (write_frames < 48u) ? write_frames : 48u;
                for (uint64_t i = 0; i < fade; i++) {
                    float g = (float)i / (float)fade;
                    slot->out_tmp[i * 2u] *= g;
                    slot->out_tmp[i * 2u + 1u] *= g;
                }
                was_silent = 0;
            }

            write_dev_fmt(slot->out_tmp, write_frames, dst, dev_ch, dev_bps, dev_flt);
            HRESULT hr_r = IAudioRenderClient_ReleaseBuffer(rc, write_frames, 0);
            if (FAILED(hr_r)) {
                if (is_fatal_wasapi_hr(hr_r) || ++consecutive_errors > 5) {
                    InterlockedExchange(&slot->failed, 1);
                    break;
                }
                continue;
            }
            consecutive_errors = 0;
        }
        IAudioClient_Stop(ac);
        InterlockedExchange(&slot->running, 0);
    }

    if (rc) IAudioRenderClient_Release(rc);
    if (ac) IAudioClient_Release(ac);
    if (ac3) IAudioClient3_Release(ac3);
    if (dev) IMMDevice_Release(dev);
    if (en) IMMDeviceEnumerator_Release(en);
    if (free_mix_fmt && mix_fmt) CoTaskMemFree(mix_fmt);
    if (ready_ev) CloseHandle(ready_ev);
    if (mmcss) giga_avrt_leave(mmcss);
    if (SUCCEEDED(hr_com)) CoUninitialize();
    return 0;
}

static GigaRenderSlot *alloc_and_start_render_slot(const wchar_t *dev_id, int ref_count) {
    GigaRenderSlot *s = (GigaRenderSlot *)_aligned_malloc(sizeof(GigaRenderSlot), 64);
    if (!s) return NULL;
    memset(s, 0, sizeof(GigaRenderSlot));
    s->in_use = 1;
    s->ref_count = ref_count;
    s->engine_sr = g_engine_sr;
    wcsncpy(s->device_id, dev_id, BSS_MAX_ID_STR - 1);
    s->device_id[BSS_MAX_ID_STR - 1] = L'\0';
    giga_ring_reset(&s->ring);
    s->data_event = CreateEventW(NULL, FALSE, FALSE, NULL);
    s->thread = CreateThread(NULL, 0, render_thread_fn, s, 0, NULL);
    return s;
}

static void destroy_render_slot_unlocked(GigaRenderSlot *s) {
    if (!s) return;
    InterlockedExchange(&s->stop_req, 1);
    if (s->data_event) SetEvent(s->data_event);
    if (s->thread) {
        WaitForSingleObject(s->thread, 1500);
        CloseHandle(s->thread);
        s->thread = NULL;
    }
    if (s->data_event) {
        CloseHandle(s->data_event);
        s->data_event = NULL;
    }
    _aligned_free(s);
}

static int acquire_render_slot_locked(const wchar_t *dev_id) {
    if (!dev_id || !dev_id[0]) return -1;
    // Reuse existing active slot for the same device_id
    for (int i = 0; i < GIGA_MAX_RENDERS; i++) {
        if (g_renders[i] && g_renders[i]->in_use && _wcsicmp(g_renders[i]->device_id, dev_id) == 0) {
            if (InterlockedCompareExchange(&g_renders[i]->failed, 0, 0) == 0) {
                g_renders[i]->ref_count++;
                return i;
            }
        }
    }
    // Allocate a new slot
    for (int i = 0; i < GIGA_MAX_RENDERS; i++) {
        if (!g_renders[i] || !g_renders[i]->in_use) {
            GigaRenderSlot *s = alloc_and_start_render_slot(dev_id, 1);
            if (!s) return -1;
            g_renders[i] = s;
            return i;
        }
    }
    return -1;
}

static void release_render_slot_locked(int idx) {
    if (idx < 0 || idx >= GIGA_MAX_RENDERS || !g_renders[idx] || !g_renders[idx]->in_use) return;
    GigaRenderSlot *s = g_renders[idx];
    s->ref_count--;
    if (s->ref_count > 0) return;
    s->in_use = 0;
    g_renders[idx] = NULL;
    LeaveCriticalSection(&g_render_cs);
    destroy_render_slot_unlocked(s);
    EnterCriticalSection(&g_render_cs);
}

int32_t giga_os_render_sync_mix(int32_t mix_id, const uint8_t *outs, uint64_t outs_len) {
    if (!g_render_cs_init) return -1;
    wchar_t wouts[2048];
    giga_utf8_to_wide(outs, outs_len, wouts, 2048);

    EnterCriticalSection(&g_render_cs);
    int mi = -1;
    for (int i = 0; i < GIGA_MAX_MIXES; i++) {
        if (g_mix_maps[i].in_use && g_mix_maps[i].mix_id == mix_id) { mi = i; break; }
    }
    if (mi < 0) {
        for (int i = 0; i < GIGA_MAX_MIXES; i++) {
            if (!g_mix_maps[i].in_use) {
                mi = i;
                g_mix_maps[i].in_use = 1;
                g_mix_maps[i].mix_id = mix_id;
                g_mix_maps[i].render_count = 0;
                break;
            }
        }
    }
    if (mi < 0) { LeaveCriticalSection(&g_render_cs); return -1; }

    // Acquire new list first so unchanged endpoints stay open seamlessly (zero glitch!)
    int new_idxs[GIGA_MAX_MIX_OUTS];
    int new_cnt = 0;
    wchar_t *ctx = NULL;
    wchar_t *tok = wcstok_s(wouts, L";", &ctx);
    while (tok && new_cnt < GIGA_MAX_MIX_OUTS) {
        while (*tok == L' ') tok++;
        if (tok[0]) {
            int idx = acquire_render_slot_locked(tok);
            if (idx >= 0) new_idxs[new_cnt++] = idx;
        }
        tok = wcstok_s(NULL, L";", &ctx);
    }

    int old_idxs[GIGA_MAX_MIX_OUTS];
    int old_cnt = g_mix_maps[mi].render_count;
    for (int i = 0; i < old_cnt; i++) old_idxs[i] = g_mix_maps[mi].render_idxs[i];

    g_mix_maps[mi].render_count = new_cnt;
    for (int i = 0; i < new_cnt; i++) g_mix_maps[mi].render_idxs[i] = new_idxs[i];

    for (int i = 0; i < old_cnt; i++) release_render_slot_locked(old_idxs[i]);
    LeaveCriticalSection(&g_render_cs);
    return 0;
}

int32_t giga_os_render_remove_mix(int32_t mix_id) {
    if (!g_render_cs_init) return -1;
    EnterCriticalSection(&g_render_cs);
    for (int i = 0; i < GIGA_MAX_MIXES; i++) {
        if (g_mix_maps[i].in_use && g_mix_maps[i].mix_id == mix_id) {
            int old_idxs[GIGA_MAX_MIX_OUTS];
            int old_cnt = g_mix_maps[i].render_count;
            for (int k = 0; k < old_cnt; k++) old_idxs[k] = g_mix_maps[i].render_idxs[k];
            g_mix_maps[i].in_use = 0;
            g_mix_maps[i].render_count = 0;
            for (int k = 0; k < old_cnt; k++) release_render_slot_locked(old_idxs[k]);
            break;
        }
    }
    LeaveCriticalSection(&g_render_cs);
    return 0;
}

int32_t giga_os_render_sync_monitor(int32_t mix_id, const uint8_t *dev_id, uint64_t dev_len) {
    if (!g_render_cs_init) return -1;
    wchar_t wd[BSS_MAX_ID_STR];
    giga_utf8_to_wide(dev_id, dev_len, wd, BSS_MAX_ID_STR);

    EnterCriticalSection(&g_render_cs);
    int new_idx = wd[0] ? acquire_render_slot_locked(wd) : -1;
    int old_idx = (int)InterlockedExchange(&g_mon_render_idx, (LONG)new_idx);
    InterlockedExchange(&g_mon_mix_id, (LONG)mix_id);
    if (old_idx >= 0) release_render_slot_locked(old_idx);
    LeaveCriticalSection(&g_render_cs);
    return 0;
}

static void push_to_render_idx(int idx, const float *stereo, uint64_t frames) {
    if (idx < 0 || idx >= GIGA_MAX_RENDERS) return;
    GigaRenderSlot *s = g_renders[idx];
    if (!s || !s->in_use) return;
    if (giga_ring_avail_write(&s->ring) >= frames) {
        giga_ring_write(&s->ring, stereo, frames);
        if (s->data_event && InterlockedCompareExchange(&s->waiting_for_data, 0, 0) != 0) {
            SetEvent(s->data_event);
        }
    }
}

void giga_os_render_push_mix(int32_t mix_id, const float *stereo, uint64_t frames) {
    if (!stereo || frames == 0 || !g_render_cs_init) return;
    if (!TryEnterCriticalSection(&g_render_cs)) return;
    int mon_idx = (int)InterlockedCompareExchange(&g_mon_render_idx, 0, 0);
    int32_t mon_mix = (int32_t)InterlockedCompareExchange(&g_mon_mix_id, 0, 0);
    for (int i = 0; i < GIGA_MAX_MIXES; i++) {
        if (g_mix_maps[i].in_use && g_mix_maps[i].mix_id == mix_id) {
            for (int k = 0; k < g_mix_maps[i].render_count; k++) {
                int ridx = g_mix_maps[i].render_idxs[k];
                if (ridx == mon_idx && mix_id == mon_mix) continue; // monitor path owns this DAC
                push_to_render_idx(ridx, stereo, frames);
            }
            break;
        }
    }
    LeaveCriticalSection(&g_render_cs);
}

void giga_os_render_push_monitor(const float *stereo, uint64_t frames) {
    if (!stereo || frames == 0 || !g_render_cs_init) return;
    if (!TryEnterCriticalSection(&g_render_cs)) return;
    int mon_idx = (int)InterlockedCompareExchange(&g_mon_render_idx, 0, 0);
    if (mon_idx >= 0) push_to_render_idx(mon_idx, stereo, frames);
    LeaveCriticalSection(&g_render_cs);
}

int32_t giga_os_render_active_count(void) {
    if (!g_render_cs_init) return 0;
    int32_t cnt = 0;
    if (!TryEnterCriticalSection(&g_render_cs)) return 0;
    for (int i = 0; i < GIGA_MAX_RENDERS; i++) {
        if (g_renders[i] && g_renders[i]->in_use && InterlockedCompareExchange(&g_renders[i]->running, 0, 0) != 0) {
            cnt++;
        }
    }
    LeaveCriticalSection(&g_render_cs);
    return cnt;
}

// =========================================================================
// 3. WASAPI Capture Pool (Physical Mic + Endpoint Loopback + Process Loopback)
// =========================================================================
#define CAP_KIND_MIC         0
#define CAP_KIND_LOOPBACK    1
#define CAP_KIND_PROCESS     2
#define GIGA_MAX_CAP_PER_CH  32
#define GIGA_MAX_PROC_NAMES  120
#define GIGA_CAP_DRIFT_Q_CAP 4096u

// Source type enum matching config & bss_engine_api.h:
#define GIGA_SRC_APPS            0
#define GIGA_SRC_PHYSICAL_CAP    1
#define GIGA_SRC_RENDER_LOOPBACK 2
#define GIGA_SRC_SOUNDBOARD      3
#define GIGA_SRC_SYSTEM_OTHER    4

// C11 COM Process Loopback Completion Handler (IActivateAudioInterfaceCompletionHandler + IAgileObject)
typedef struct {
    const IActivateAudioInterfaceCompletionHandlerVtbl *lpVtbl;
    const IAgileObjectVtbl *lpVtblAgile;
    volatile LONG ref_count;
    HANDLE        done_ev;
    volatile LONG hr_res;
    IAudioClient *client;
} GigaProcLoopbackHandler;

static HRESULT STDMETHODCALLTYPE plh_qi(IActivateAudioInterfaceCompletionHandler *This, REFIID riid, void **ppv) {
    GigaProcLoopbackHandler *h = (GigaProcLoopbackHandler *)This;
    if (!ppv) return E_POINTER;
    if (IsEqualIID(riid, &W_IID_IUnknown) || IsEqualIID(riid, &W_IID_IActivateAudioInterfaceCompletionHandler)) {
        *ppv = This;
        InterlockedIncrement(&h->ref_count);
        return S_OK;
    }
    if (IsEqualIID(riid, &W_IID_IAgileObject)) {
        *ppv = &h->lpVtblAgile;
        InterlockedIncrement(&h->ref_count);
        return S_OK;
    }
    *ppv = NULL;
    return E_NOINTERFACE;
}
static ULONG STDMETHODCALLTYPE plh_addref(IActivateAudioInterfaceCompletionHandler *This) {
    GigaProcLoopbackHandler *h = (GigaProcLoopbackHandler *)This;
    return (ULONG)InterlockedIncrement(&h->ref_count);
}
static ULONG STDMETHODCALLTYPE plh_release(IActivateAudioInterfaceCompletionHandler *This) {
    GigaProcLoopbackHandler *h = (GigaProcLoopbackHandler *)This;
    ULONG r = (ULONG)InterlockedDecrement(&h->ref_count);
    if (r == 0) {
        if (h->client) IAudioClient_Release(h->client);
        if (h->done_ev) CloseHandle(h->done_ev);
        free(h);
    }
    return r;
}
static HRESULT STDMETHODCALLTYPE plh_completed(IActivateAudioInterfaceCompletionHandler *This, IActivateAudioInterfaceAsyncOperation *op) {
    GigaProcLoopbackHandler *h = (GigaProcLoopbackHandler *)This;
    HRESULT hr_act = E_FAIL;
    IUnknown *unk = NULL;
    HRESULT res = E_FAIL;
    if (op && SUCCEEDED(IActivateAudioInterfaceAsyncOperation_GetActivateResult(op, &hr_act, &unk)) && SUCCEEDED(hr_act) && unk) {
        res = IUnknown_QueryInterface(unk, &W_IID_IAudioClient, (void **)&h->client);
        IUnknown_Release(unk);
    } else if (FAILED(hr_act)) {
        res = hr_act;
    }
    InterlockedExchange(&h->hr_res, (LONG)res);
    if (h->done_ev) SetEvent(h->done_ev);
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE plh_agile_qi(IAgileObject *This, REFIID riid, void **ppv) {
    GigaProcLoopbackHandler *h = (GigaProcLoopbackHandler *)((char *)This - offsetof(GigaProcLoopbackHandler, lpVtblAgile));
    return plh_qi((IActivateAudioInterfaceCompletionHandler *)h, riid, ppv);
}
static ULONG STDMETHODCALLTYPE plh_agile_addref(IAgileObject *This) {
    GigaProcLoopbackHandler *h = (GigaProcLoopbackHandler *)((char *)This - offsetof(GigaProcLoopbackHandler, lpVtblAgile));
    return plh_addref((IActivateAudioInterfaceCompletionHandler *)h);
}
static ULONG STDMETHODCALLTYPE plh_agile_release(IAgileObject *This) {
    GigaProcLoopbackHandler *h = (GigaProcLoopbackHandler *)((char *)This - offsetof(GigaProcLoopbackHandler, lpVtblAgile));
    return plh_release((IActivateAudioInterfaceCompletionHandler *)h);
}

static const IActivateAudioInterfaceCompletionHandlerVtbl g_plh_vtbl = {
    plh_qi, plh_addref, plh_release, plh_completed
};
static const IAgileObjectVtbl g_plh_agile_vtbl = {
    plh_agile_qi, plh_agile_addref, plh_agile_release
};

static HRESULT activate_process_loopback_client(uint32_t target_pid, volatile LONG *stop_req, IAudioClient **out_ac) {
    *out_ac = NULL;
    AUDIOCLIENT_ACTIVATION_PARAMS ap;
    memset(&ap, 0, sizeof(ap));
    ap.ActivationType = AUDIOCLIENT_ACTIVATION_TYPE_PROCESS_LOOPBACK;
    ap.ProcessLoopbackParams.ProcessLoopbackMode = PROCESS_LOOPBACK_MODE_INCLUDE_TARGET_PROCESS_TREE;
    ap.ProcessLoopbackParams.TargetProcessId = target_pid;

    PROPVARIANT pv;
    memset(&pv, 0, sizeof(pv));
    pv.vt = VT_BLOB;
    pv.blob.cbSize = sizeof(ap);
    pv.blob.pBlobData = (BYTE *)&ap;

    GigaProcLoopbackHandler *handler = (GigaProcLoopbackHandler *)calloc(1, sizeof(GigaProcLoopbackHandler));
    if (!handler) return E_OUTOFMEMORY;
    handler->lpVtbl = &g_plh_vtbl;
    handler->lpVtblAgile = &g_plh_agile_vtbl;
    handler->ref_count = 1;
    handler->done_ev = CreateEventW(NULL, TRUE, FALSE, NULL);
    handler->hr_res = (LONG)E_FAIL;

    IActivateAudioInterfaceAsyncOperation *op = NULL;
    HRESULT hr = lazy_activate_audio_interface_async(
        VIRTUAL_AUDIO_DEVICE_PROCESS_LOOPBACK,
        &W_IID_IAudioClient, &pv,
        (IActivateAudioInterfaceCompletionHandler *)handler, &op);
    if (SUCCEEDED(hr) && handler->done_ev) {
        int waited_ok = 0;
        for (int w = 0; w < 120 && InterlockedCompareExchange(stop_req, 0, 0) == 0; w++) {
            if (WaitForSingleObject(handler->done_ev, 25) == WAIT_OBJECT_0) {
                waited_ok = 1;
                break;
            }
        }
        if (waited_ok) {
            hr = (HRESULT)InterlockedCompareExchange(&handler->hr_res, 0, 0);
            if (SUCCEEDED(hr) && handler->client) {
                *out_ac = handler->client;
                IAudioClient_AddRef(*out_ac);
            }
        } else {
            hr = E_FAIL;
        }
    }
    if (op) IActivateAudioInterfaceAsyncOperation_Release(op);
    plh_release((IActivateAudioInterfaceCompletionHandler *)handler);
    return hr;
}

typedef struct {
    int            kind;
    wchar_t        device_id[BSS_MAX_ID_STR];
    uint32_t       target_pid;
    int32_t        engine_sr;
    GigaRing       ring;
    HANDLE         thread;
    volatile LONG  stop_req;
    volatile LONG  running;
    volatile LONG  failed;
    volatile LONG  capture_period_ms;
    int            primed;
    int            needs_fade_in;
    int            drift_active;
    GigaResampler  drift_rs;
    float          drift_q[GIGA_CAP_DRIFT_Q_CAP * 2u];
    uint64_t       drift_q_frames;
    float          drift_raw_tmp[2048 * 2];
    float          drift_out_tmp[GIGA_CAP_DRIFT_Q_CAP * 2u];
    float          cap_raw_s[4096 * 2];
    float          cap_rs_s[4096 * 2];
} GigaCapStream;

static inline float read_one_sample(const uint8_t *p, uint16_t bps_bits, int is_flt) {
    if (is_flt && bps_bits == 32) {
        float v = 0.0f;
        memcpy(&v, p, 4);
        return giga_isfinite_f32(v) ? v : 0.0f;
    }
    if (bps_bits == 16) {
        int16_t v = 0;
        memcpy(&v, p, 2);
        return (float)v / 32768.0f;
    }
    if (bps_bits == 24) {
        int32_t v = ((int32_t)p[0]) | ((int32_t)p[1] << 8) | ((int32_t)(int8_t)p[2] << 16);
        return (float)v / 8388608.0f;
    }
    if (bps_bits == 32) {
        int32_t v = 0;
        memcpy(&v, p, 4);
        return (float)((double)v / 2147483648.0);
    }
    return 0.0f;
}

static void read_dev_fmt(const uint8_t *raw, uint32_t frames, uint16_t ch, uint16_t bps_bits, int is_flt, float *out_stereo) {
    if (frames == 0 || ch == 0) return;
    if (is_flt && bps_bits == 32 && ch == 2) {
        const float *src = (const float *)raw;
        for (uint32_t i = 0; i < frames * 2u; i++) {
            float v = src[i];
            out_stereo[i] = giga_isfinite_f32(v) ? v : 0.0f;
        }
        return;
    }
    uint32_t bps = bps_bits / 8u;
    uint32_t stride = bps * ch;
    for (uint32_t f = 0; f < frames; f++) {
        const uint8_t *fp = raw + (size_t)f * stride;
        if (ch == 1) {
            float s = read_one_sample(fp, bps_bits, is_flt);
            out_stereo[f * 2u] = s;
            out_stereo[f * 2u + 1u] = s;
        } else if (ch == 2) {
            out_stereo[f * 2u]      = read_one_sample(fp, bps_bits, is_flt);
            out_stereo[f * 2u + 1u] = read_one_sample(fp + bps, bps_bits, is_flt);
        } else if (ch == 4) {
            // Quadraphonic (FL, FR, RL, RR) downmix
            float l = read_one_sample(fp, bps_bits, is_flt) + read_one_sample(fp + 2u * bps, bps_bits, is_flt) * 0.5f;
            float r = read_one_sample(fp + bps, bps_bits, is_flt) + read_one_sample(fp + 3u * bps, bps_bits, is_flt) * 0.5f;
            out_stereo[f * 2u]      = giga_clamp_f32(l * 0.7071f, -1.0f, 1.0f);
            out_stereo[f * 2u + 1u] = giga_clamp_f32(r * 0.7071f, -1.0f, 1.0f);
        } else {
            // Surround (5.1 / 7.1) downmix cleanly to stereo
            float l = read_one_sample(fp, bps_bits, is_flt);
            float r = read_one_sample(fp + bps, bps_bits, is_flt);
            if (ch >= 3) {
                float c = read_one_sample(fp + 2u * bps, bps_bits, is_flt) * 0.7071f;
                l += c;
                r += c;
            }
            if (ch >= 6) {
                l += read_one_sample(fp + 4u * bps, bps_bits, is_flt) * 0.5f;
                r += read_one_sample(fp + 5u * bps, bps_bits, is_flt) * 0.5f;
            }
            if (ch >= 8) {
                l += read_one_sample(fp + 6u * bps, bps_bits, is_flt) * 0.5f;
                r += read_one_sample(fp + 7u * bps, bps_bits, is_flt) * 0.5f;
            }
            out_stereo[f * 2u]      = giga_clamp_f32(l * 0.7071f, -1.0f, 1.0f);
            out_stereo[f * 2u + 1u] = giga_clamp_f32(r * 0.7071f, -1.0f, 1.0f);
        }
    }
}

static DWORD WINAPI cap_thread_fn(LPVOID param) {
    GigaCapStream *st = (GigaCapStream *)param;
    _MM_SET_FLUSH_ZERO_MODE(_MM_FLUSH_ZERO_ON);
    _MM_SET_DENORMALS_ZERO_MODE(_MM_DENORMALS_ZERO_ON);

    HRESULT hr_com = CoInitializeEx(NULL, COINIT_MULTITHREADED);
    DWORD tidx = 0;
    HANDLE mmcss = giga_avrt_enter(L"Pro Audio", &tidx);
    if (mmcss) giga_avrt_set_critical(mmcss);

    IMMDeviceEnumerator *en = NULL;
    IMMDevice *dev = NULL;
    IAudioClient3 *ac3 = NULL;
    IAudioClient *ac = NULL;
    IAudioCaptureClient *cc = NULL;
    WAVEFORMATEX *mix_fmt = NULL;
    WAVEFORMATEX custom_fmt;
    memset(&custom_fmt, 0, sizeof(custom_fmt));
    int free_fmt = 0;
    DWORD stream_flags = AUDCLNT_STREAMFLAGS_EVENTCALLBACK;
    HANDLE ready_ev = CreateEventW(NULL, FALSE, FALSE, NULL);
    HRESULT hr = E_FAIL;
    int eng_sr = st->engine_sr > 0 ? st->engine_sr : 48000;

    if (st->kind == CAP_KIND_PROCESS) {
        hr = activate_process_loopback_client(st->target_pid, &st->stop_req, &ac);
        if (SUCCEEDED(hr) && ac) {
            custom_fmt.wFormatTag = WAVE_FORMAT_IEEE_FLOAT;
            custom_fmt.nChannels = 2;
            custom_fmt.nSamplesPerSec = (DWORD)eng_sr;
            custom_fmt.wBitsPerSample = 32;
            custom_fmt.nBlockAlign = 8;
            custom_fmt.nAvgBytesPerSec = custom_fmt.nSamplesPerSec * 8u;
            custom_fmt.cbSize = 0;
            mix_fmt = &custom_fmt;
            stream_flags = AUDCLNT_STREAMFLAGS_LOOPBACK
                         | AUDCLNT_STREAMFLAGS_EVENTCALLBACK
                         | AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM
                         | AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY;
        }
    } else {
        hr = CoCreateInstance(&W_CLSID_MMDeviceEnumerator, NULL, CLSCTX_ALL, &W_IID_IMMDeviceEnumerator, (void **)&en);
        if (SUCCEEDED(hr) && en) {
            if (st->device_id[0]) {
                hr = IMMDeviceEnumerator_GetDevice(en, st->device_id, &dev);
            } else {
                hr = IMMDeviceEnumerator_GetDefaultAudioEndpoint(
                    en, (st->kind == CAP_KIND_MIC) ? eCapture : eRender, eConsole, &dev);
            }
        }
        if (SUCCEEDED(hr) && dev) {
            if (st->kind == CAP_KIND_MIC && SUCCEEDED(IMMDevice_Activate(dev, &W_IID_IAudioClient3, CLSCTX_ALL, NULL, (void **)&ac3)) && ac3) {
                ac = (IAudioClient *)ac3;
                IAudioClient_AddRef(ac);
            } else {
                hr = IMMDevice_Activate(dev, &W_IID_IAudioClient, CLSCTX_ALL, NULL, (void **)&ac);
            }
        }
        if (SUCCEEDED(hr) && ac) {
            hr = IAudioClient_GetMixFormat(ac, &mix_fmt);
            if (SUCCEEDED(hr) && mix_fmt) free_fmt = 1;
            if (st->kind == CAP_KIND_LOOPBACK) {
                stream_flags |= AUDCLNT_STREAMFLAGS_LOOPBACK;
            }
        }
    }

    if (SUCCEEDED(hr) && ac && mix_fmt && ready_ev) {
        int used_ac3 = 0;
        uint32_t cap_per_ms = 10u;

        if (st->kind == CAP_KIND_MIC && ac3) {
            AudioClientProperties props;
            memset(&props, 0, sizeof(props));
            props.cbSize = sizeof(props);
            props.bIsOffload = FALSE;
            props.eCategory = AudioCategory_Communications;
            props.Options = AUDCLNT_STREAMOPTIONS_RAW;
            if (FAILED(IAudioClient3_SetClientProperties(ac3, &props))) {
                props.Options = AUDCLNT_STREAMOPTIONS_NONE;
                IAudioClient3_SetClientProperties(ac3, &props);
            }
            UINT32 def_p = 0, fund_p = 0, min_p = 0, max_p = 0;
            if (SUCCEEDED(IAudioClient3_GetSharedModeEnginePeriod(ac3, mix_fmt, &def_p, &fund_p, &min_p, &max_p)) && min_p > 0) {
                hr = IAudioClient3_InitializeSharedAudioStream(ac3, stream_flags, min_p, mix_fmt, NULL);
                if (SUCCEEDED(hr)) {
                    used_ac3 = 1;
                    DWORD sr_safe = (mix_fmt->nSamplesPerSec > 8000u) ? mix_fmt->nSamplesPerSec : 8000u;
                    cap_per_ms = (uint32_t)ceil((double)min_p * 1000.0 / (double)sr_safe);
                    if (cap_per_ms < 2u) cap_per_ms = 2u;
                } else {
                    IAudioClient3_Release(ac3); ac3 = NULL;
                    IAudioClient_Release(ac); ac = NULL;
                    IMMDevice_Activate(dev, &W_IID_IAudioClient, CLSCTX_ALL, NULL, (void **)&ac);
                }
            }
        }

        if (!used_ac3 && ac) {
            REFERENCE_TIME def_p = 0, min_p = 0;
            REFERENCE_TIME buf_dur = (st->kind == CAP_KIND_PROCESS) ? 0 : 200000;
            if (st->kind != CAP_KIND_PROCESS && SUCCEEDED(IAudioClient_GetDevicePeriod(ac, &def_p, &min_p)) && def_p > 0) {
                if (def_p * 2 > buf_dur) buf_dur = def_p * 2;
                uint32_t dp_ms = (uint32_t)((def_p + 5000) / 10000);
                cap_per_ms = (dp_ms >= 2u) ? dp_ms : 2u;
            }
            hr = IAudioClient_Initialize(ac, AUDCLNT_SHAREMODE_SHARED, stream_flags, buf_dur, 0, mix_fmt, NULL);
        }
        InterlockedExchange(&st->capture_period_ms, (LONG)cap_per_ms);

        // Fallback 0: Retry ProcessLoopback without EVENTCALLBACK if event-driven init fails
        if (FAILED(hr) && st->kind == CAP_KIND_PROCESS && InterlockedCompareExchange(&st->stop_req, 0, 0) == 0) {
            if (ac) { IAudioClient_Release(ac); ac = NULL; }
            HRESULT hr_re = activate_process_loopback_client(st->target_pid, &st->stop_req, &ac);
            if (SUCCEEDED(hr_re) && ac) {
                stream_flags &= ~(DWORD)AUDCLNT_STREAMFLAGS_EVENTCALLBACK;
                hr = IAudioClient_Initialize(ac, AUDCLNT_SHAREMODE_SHARED, stream_flags, 0, 0, mix_fmt, NULL);
            }
        }

        // Fallback 1: Re-activate clean IAudioClient without EVENTCALLBACK (polling mode)
        if (FAILED(hr) && st->kind != CAP_KIND_PROCESS && dev) {
            if (ac3) { IAudioClient3_Release(ac3); ac3 = NULL; }
            if (ac)  { IAudioClient_Release(ac); ac = NULL; }
            if (SUCCEEDED(IMMDevice_Activate(dev, &W_IID_IAudioClient, CLSCTX_ALL, NULL, (void **)&ac)) && ac) {
                stream_flags &= ~(DWORD)AUDCLNT_STREAMFLAGS_EVENTCALLBACK;
                hr = IAudioClient_Initialize(ac, AUDCLNT_SHAREMODE_SHARED, stream_flags, 0, 0, mix_fmt, NULL);
            }
        }

        // Fallback 2: Let Windows WASAPI auto-convert exotic formats (24-bit packed / 16kHz BT / arrays) to float stereo
        if (FAILED(hr) && st->kind != CAP_KIND_PROCESS && dev) {
            if (ac3) { IAudioClient3_Release(ac3); ac3 = NULL; }
            if (ac)  { IAudioClient_Release(ac); ac = NULL; }
            if (SUCCEEDED(IMMDevice_Activate(dev, &W_IID_IAudioClient, CLSCTX_ALL, NULL, (void **)&ac)) && ac) {
                if (free_fmt && mix_fmt) { CoTaskMemFree(mix_fmt); mix_fmt = NULL; free_fmt = 0; }
                custom_fmt.wFormatTag = WAVE_FORMAT_IEEE_FLOAT;
                custom_fmt.nChannels = 2;
                custom_fmt.nSamplesPerSec = (DWORD)eng_sr;
                custom_fmt.wBitsPerSample = 32;
                custom_fmt.nBlockAlign = 8;
                custom_fmt.nAvgBytesPerSec = custom_fmt.nSamplesPerSec * 8u;
                custom_fmt.cbSize = 0;
                mix_fmt = &custom_fmt;
                stream_flags = ((st->kind == CAP_KIND_LOOPBACK) ? AUDCLNT_STREAMFLAGS_LOOPBACK : 0u)
                             | AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM
                             | AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY;
                hr = IAudioClient_Initialize(ac, AUDCLNT_SHAREMODE_SHARED, stream_flags, 0, 0, mix_fmt, NULL);
            }
        }

        if (SUCCEEDED(hr) && (stream_flags & AUDCLNT_STREAMFLAGS_EVENTCALLBACK)) {
            hr = IAudioClient_SetEventHandle(ac, ready_ev);
        }
        if (SUCCEEDED(hr)) hr = IAudioClient_GetService(ac, &W_IID_IAudioCaptureClient, (void **)&cc);
        if (SUCCEEDED(hr) && cc) hr = IAudioClient_Start(ac);
    }

    if (FAILED(hr) || !cc || !mix_fmt) {
        InterlockedExchange(&st->failed, 1);
    } else {
        InterlockedExchange(&st->running, 1);
        int dev_sr = (int)mix_fmt->nSamplesPerSec;
        uint16_t dev_ch = mix_fmt->nChannels;
        uint16_t dev_bps = mix_fmt->wBitsPerSample;
        int dev_flt = is_wf_float(mix_fmt);
        int use_event = (stream_flags & AUDCLNT_STREAMFLAGS_EVENTCALLBACK) != 0;
        int consecutive_errors = 0;

        GigaResampler rs;
        giga_rs_reset(&rs, (double)dev_sr, (double)eng_sr);

        while (InterlockedCompareExchange(&st->stop_req, 0, 0) == 0) {
            if (use_event && ready_ev) WaitForSingleObject(ready_ev, 4);
            else Sleep(1);
            if (InterlockedCompareExchange(&st->stop_req, 0, 0) != 0) break;

            UINT32 pkt = 0;
            HRESULT hr_n = IAudioCaptureClient_GetNextPacketSize(cc, &pkt);
            if (FAILED(hr_n)) {
                if (is_fatal_wasapi_hr(hr_n) || ++consecutive_errors > 5) {
                    InterlockedExchange(&st->failed, 1);
                    break;
                }
                continue;
            }
            consecutive_errors = 0;

            while (SUCCEEDED(hr_n) && pkt > 0) {
                BYTE *data = NULL;
                UINT32 nf = 0;
                DWORD flags = 0;
                HRESULT hb = IAudioCaptureClient_GetBuffer(cc, &data, &nf, &flags, NULL, NULL);
                if (FAILED(hb)) {
                    if (is_fatal_wasapi_hr(hb) || ++consecutive_errors > 5) {
                        InterlockedExchange(&st->failed, 1);
                    }
                    break;
                }

                if (nf > 0) {
                    uint32_t stride = (uint32_t)(dev_bps / 8u) * (uint32_t)dev_ch;
                    uint32_t done = 0;
                    while (done < nf) {
                        uint32_t chunk = nf - done;
                        if (chunk > 4096u) chunk = 4096u;
                        if ((flags & AUDCLNT_BUFFERFLAGS_SILENT) || !data) {
                            memset(st->cap_raw_s, 0, (size_t)chunk * 2u * sizeof(float));
                        } else {
                            read_dev_fmt(data + (size_t)done * stride, chunk, dev_ch, dev_bps, dev_flt, st->cap_raw_s);
                        }
                        if (giga_rs_is_bypass(&rs)) {
                            giga_ring_write(&st->ring, st->cap_raw_s, chunk);
                        } else {
                            uint64_t out_n = giga_rs_process(&rs, st->cap_raw_s, chunk, st->cap_rs_s, 4096u);
                            if (out_n > 0) giga_ring_write(&st->ring, st->cap_rs_s, out_n);
                        }
                        done += chunk;
                    }
                }

                HRESULT hr_rel = IAudioCaptureClient_ReleaseBuffer(cc, nf);
                if (FAILED(hr_rel)) {
                    if (is_fatal_wasapi_hr(hr_rel) || ++consecutive_errors > 5) {
                        InterlockedExchange(&st->failed, 1);
                    }
                    break;
                }
                hr_n = IAudioCaptureClient_GetNextPacketSize(cc, &pkt);
                if (FAILED(hr_n) && is_fatal_wasapi_hr(hr_n)) {
                    InterlockedExchange(&st->failed, 1);
                    break;
                }
            }
            if (InterlockedCompareExchange(&st->failed, 0, 0) != 0) break;
        }
        IAudioClient_Stop(ac);
        InterlockedExchange(&st->running, 0);
    }

    if (cc) IAudioCaptureClient_Release(cc);
    if (ac) IAudioClient_Release(ac);
    if (ac3) IAudioClient3_Release(ac3);
    if (dev) IMMDevice_Release(dev);
    if (en) IMMDeviceEnumerator_Release(en);
    if (free_fmt && mix_fmt) CoTaskMemFree(mix_fmt);
    if (ready_ev) CloseHandle(ready_ev);
    if (mmcss) giga_avrt_leave(mmcss);
    if (SUCCEEDED(hr_com)) CoUninitialize();
    return 0;
}

static GigaCapStream *start_cap_stream(int kind, const wchar_t *dev_id, uint32_t pid) {
    GigaCapStream *s = (GigaCapStream *)_aligned_malloc(sizeof(GigaCapStream), 64);
    if (!s) return NULL;
    memset(s, 0, sizeof(GigaCapStream));
    s->kind = kind;
    s->target_pid = pid;
    s->engine_sr = g_engine_sr;
    s->capture_period_ms = 10;
    s->needs_fade_in = 1;
    if (dev_id && dev_id[0]) {
        wcsncpy(s->device_id, dev_id, BSS_MAX_ID_STR - 1);
        s->device_id[BSS_MAX_ID_STR - 1] = L'\0';
    }
    giga_ring_reset(&s->ring);
    giga_rs_reset(&s->drift_rs, (double)g_engine_sr, (double)g_engine_sr);
    s->thread = CreateThread(NULL, 0, cap_thread_fn, s, 0, NULL);
    return s;
}

static void stop_cap_stream(GigaCapStream *s) {
    if (!s) return;
    InterlockedExchange(&s->stop_req, 1);
    if (s->thread) {
        WaitForSingleObject(s->thread, 1500);
        CloseHandle(s->thread);
    }
    _aligned_free(s);
}

typedef struct {
    int            in_use;
    int32_t        ch_id;
    int32_t        source_type;
    wchar_t        device_id[BSS_MAX_ID_STR];
    wchar_t        proc_names[GIGA_MAX_PROC_NAMES][64];
    int            proc_count;
    GigaCapStream *caps[GIGA_MAX_CAP_PER_CH];
    int            cap_count;
    volatile LONG  active_app_count;
    float          direct_vol;
    int32_t        direct_muted;
    int            direct_vol_set;
} GigaChanBinding;

static CRITICAL_SECTION g_cap_cs;
static int              g_cap_cs_init = 0;
static GigaChanBinding  g_chans[GIGA_MAX_CHANNELS];
static wchar_t          g_silent_sink[BSS_MAX_ID_STR] = {0};
static HANDLE           g_disc_thread = NULL;
static HANDLE           g_disc_wake = NULL;
static volatile LONG    g_disc_stop = 0;

// Exact per-PID USB sink exclusion set (protects pull_channel from 0ms double-audio!)
#define GIGA_MAX_EXCL_PIDS 128
static uint32_t g_usb_excl_pids[GIGA_MAX_EXCL_PIDS];
static int      g_usb_excl_cnt = 0;

static int is_pid_usb_excluded_locked(uint32_t pid) {
    if (pid == 0) return 0;
    for (int i = 0; i < g_usb_excl_cnt; i++) {
        if (g_usb_excl_pids[i] == pid) return 1;
    }
    return 0;
}

static void stop_channel_caps_locked(GigaChanBinding *b) {
    GigaCapStream *to_stop[GIGA_MAX_CAP_PER_CH];
    int n = b->cap_count;
    for (int i = 0; i < n; i++) { to_stop[i] = b->caps[i]; b->caps[i] = NULL; }
    b->cap_count = 0;
    LeaveCriticalSection(&g_cap_cs);
    for (int i = 0; i < n; i++) stop_cap_stream(to_stop[i]);
    EnterCriticalSection(&g_cap_cs);
}

static int proc_name_matches(const wchar_t *exe, const wchar_t *pat) {
    if (!exe || !pat || !pat[0]) return 0;
    if (_wcsicmp(exe, pat) == 0) return 1;
    wchar_t with_ext[80];
    _snwprintf(with_ext, 80, L"%ls.exe", pat);
    with_ext[79] = L'\0';
    return _wcsicmp(exe, with_ext) == 0;
}

// Discovery-thread-local process tree snapshot for descendant audio routing
// (e.g. BloodMusic.exe -> msedgewebview2.exe audio worker inherits parent's Apps channel).
typedef struct {
    uint32_t pid;
    uint32_t ppid;
    wchar_t  name[64];
} GigaProcNode;

static GigaProcNode g_disc_procs[512];
static int          g_disc_proc_cnt = 0;

static void refresh_disc_proc_tree(void) {
    g_disc_proc_cnt = 0;
    HANDLE hSnap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (hSnap == INVALID_HANDLE_VALUE) return;
    PROCESSENTRY32W pe;
    pe.dwSize = sizeof(pe);
    if (Process32FirstW(hSnap, &pe)) {
        do {
            if (pe.th32ProcessID != 0 && g_disc_proc_cnt < 512) {
                g_disc_procs[g_disc_proc_cnt].pid = pe.th32ProcessID;
                g_disc_procs[g_disc_proc_cnt].ppid = pe.th32ParentProcessID;
                wcsncpy(g_disc_procs[g_disc_proc_cnt].name, pe.szExeFile, 63);
                g_disc_procs[g_disc_proc_cnt].name[63] = L'\0';
                g_disc_proc_cnt++;
            }
        } while (Process32NextW(hSnap, &pe));
    }
    CloseHandle(hSnap);
}

static int proc_ancestor_matches(uint32_t pid, const wchar_t *pat) {
    if (pid == 0 || !pat || !pat[0] || g_disc_proc_cnt <= 0) return 0;
    uint32_t cur = pid;
    for (int depth = 0; depth < 6 && cur != 0; depth++) {
        uint32_t ppid = 0;
        for (int i = 0; i < g_disc_proc_cnt; i++) {
            if (g_disc_procs[i].pid == cur) {
                ppid = g_disc_procs[i].ppid;
                break;
            }
        }
        if (ppid == 0 || ppid == cur) break;
        for (int i = 0; i < g_disc_proc_cnt; i++) {
            if (g_disc_procs[i].pid == ppid) {
                if (proc_name_matches(g_disc_procs[i].name, pat)) return 1;
                break;
            }
        }
        cur = ppid;
    }
    return 0;
}

// Discovery-thread-local auto-route tracking & backoff tables
#define GIGA_MAX_AUTO_ROUTES 128
typedef struct {
    int      in_use;
    uint32_t pid;
    wchar_t  target_ep[BSS_MAX_ID_STR];
} AutoRouteEntry;

typedef struct {
    int      in_use;
    uint32_t pid;
    uint64_t last_tick_ms;
    wchar_t  last_attempted_ep[BSS_MAX_ID_STR];
} RouteBackoffEntry;

static AutoRouteEntry    g_auto_routed[GIGA_MAX_AUTO_ROUTES];
static RouteBackoffEntry g_route_backoff[GIGA_MAX_AUTO_ROUTES];

static AutoRouteEntry *auto_routed_find(uint32_t pid) {
    for (int i = 0; i < GIGA_MAX_AUTO_ROUTES; i++) {
        if (g_auto_routed[i].in_use && g_auto_routed[i].pid == pid) return &g_auto_routed[i];
    }
    return NULL;
}

static void auto_routed_set(uint32_t pid, const wchar_t *ep) {
    AutoRouteEntry *e = auto_routed_find(pid);
    if (!e) {
        for (int i = 0; i < GIGA_MAX_AUTO_ROUTES; i++) {
            if (!g_auto_routed[i].in_use) { e = &g_auto_routed[i]; break; }
        }
    }
    if (!e) return;
    e->in_use = 1;
    e->pid = pid;
    wcsncpy(e->target_ep, ep ? ep : L"", BSS_MAX_ID_STR - 1);
    e->target_ep[BSS_MAX_ID_STR - 1] = L'\0';
}

static void auto_routed_remove(uint32_t pid) {
    for (int i = 0; i < GIGA_MAX_AUTO_ROUTES; i++) {
        if (g_auto_routed[i].in_use && g_auto_routed[i].pid == pid) {
            g_auto_routed[i].in_use = 0;
        }
    }
}

static RouteBackoffEntry *route_backoff_find(uint32_t pid) {
    for (int i = 0; i < GIGA_MAX_AUTO_ROUTES; i++) {
        if (g_route_backoff[i].in_use && g_route_backoff[i].pid == pid) return &g_route_backoff[i];
    }
    return NULL;
}

static void route_backoff_record(uint32_t pid, uint64_t now_ms, const wchar_t *target_ep) {
    RouteBackoffEntry *e = route_backoff_find(pid);
    if (!e) {
        for (int i = 0; i < GIGA_MAX_AUTO_ROUTES; i++) {
            if (!g_route_backoff[i].in_use) { e = &g_route_backoff[i]; break; }
        }
    }
    if (!e) return;
    e->in_use = 1;
    e->pid = pid;
    e->last_tick_ms = now_ms;
    wcsncpy(e->last_attempted_ep, target_ep ? target_ep : L"", BSS_MAX_ID_STR - 1);
    e->last_attempted_ep[BSS_MAX_ID_STR - 1] = L'\0';
}

static void route_backoff_remove(uint32_t pid) {
    for (int i = 0; i < GIGA_MAX_AUTO_ROUTES; i++) {
        if (g_route_backoff[i].in_use && g_route_backoff[i].pid == pid) {
            g_route_backoff[i].in_use = 0;
        }
    }
}

typedef struct {
    uint32_t pid;
    wchar_t  target_ep[BSS_MAX_ID_STR];
    int      track_auto;
} DiscRouteCmd;

typedef struct {
    uint32_t pid;
    wchar_t  ep_id[BSS_MAX_ID_STR];
    float    vol;
    int32_t  muted;
} DiscVolCmd;

typedef struct {
    uint64_t next_ms;
    uint64_t delay_ms;
} RetryBackoff;

static RetryBackoff g_cap_retry[GIGA_MAX_CHANNELS];
static uint64_t     g_render_retry_next_ms = 0;
static uint64_t     g_render_retry_delay_ms = 1000;
static uint64_t     g_last_dev_seq = 0;
static int          g_policy_config_ok = -1;

static void run_discovery_pass(void) {
    uint64_t cur_seq = giga_os_device_change_seq();
    if (cur_seq != g_last_dev_seq) {
        g_last_dev_seq = cur_seq;
        memset(g_cap_retry, 0, sizeof(g_cap_retry));
        g_render_retry_next_ms = 0;
        g_render_retry_delay_ms = 1000;
    }
    giga_os_usb_refresh_unresolved();

    if (g_policy_config_ok < 0) {
        g_policy_config_ok = giga_os_test_policy_config() ? 1 : 0;
    }

    uint64_t loop_now_ms = GetTickCount64();

    // 1. Enumerate live Windows audio sessions (outside locks!)
    static BssAudioSessionInfo sessions[128];
    int32_t sess_cnt = giga_os_enum_sessions(sessions, 128);

    // 2. Snapshot monitor endpoint & check failed render slots for exponential-backoff retry
    wchar_t mon_ep[BSS_MAX_ID_STR] = {0};
    GigaRenderSlot *stale_renders[GIGA_MAX_RENDERS];
    int stale_ren_cnt = 0;

    if (g_render_cs_init) {
        EnterCriticalSection(&g_render_cs);
        int mon_idx = (int)InterlockedCompareExchange(&g_mon_render_idx, 0, 0);
        if (mon_idx >= 0 && mon_idx < GIGA_MAX_RENDERS && g_renders[mon_idx] && g_renders[mon_idx]->in_use) {
            wcsncpy(mon_ep, g_renders[mon_idx]->device_id, BSS_MAX_ID_STR - 1);
            mon_ep[BSS_MAX_ID_STR - 1] = L'\0';
        }

        int any_ren_failed = 0;
        for (int i = 0; i < GIGA_MAX_RENDERS; i++) {
            if (g_renders[i] && g_renders[i]->in_use &&
                InterlockedCompareExchange(&g_renders[i]->failed, 0, 0) != 0) {
                any_ren_failed = 1;
                break;
            }
        }
        if (any_ren_failed) {
            if (loop_now_ms >= g_render_retry_next_ms) {
                for (int i = 0; i < GIGA_MAX_RENDERS; i++) {
                    GigaRenderSlot *old = g_renders[i];
                    if (old && old->in_use && InterlockedCompareExchange(&old->failed, 0, 0) != 0) {
                        GigaRenderSlot *fresh = alloc_and_start_render_slot(old->device_id, old->ref_count);
                        if (fresh) {
                            g_renders[i] = fresh;
                            old->in_use = 0;
                            if (stale_ren_cnt < GIGA_MAX_RENDERS) stale_renders[stale_ren_cnt++] = old;
                        }
                    }
                }
                g_render_retry_next_ms = loop_now_ms + g_render_retry_delay_ms;
                g_render_retry_delay_ms *= 2u;
                if (g_render_retry_delay_ms > 5000u) g_render_retry_delay_ms = 5000u;
            }
        } else {
            g_render_retry_next_ms = 0;
            g_render_retry_delay_ms = 1000;
        }
        LeaveCriticalSection(&g_render_cs);
    }

    // 3. Refresh process tree snapshot outside locks, then collect commands & stale captures under g_cap_cs
    refresh_disc_proc_tree();
    static DiscRouteCmd route_cmds[128];
    int route_cmd_cnt = 0;
    static DiscVolCmd vol_cmds[128];
    int vol_cmd_cnt = 0;
    GigaCapStream *stale_caps[GIGA_MAX_CHANNELS * GIGA_MAX_CAP_PER_CH];
    int stale_cap_cnt = 0;

    EnterCriticalSection(&g_cap_cs);

    // 3a. Gather resolved USB playback channel sink endpoints
    wchar_t ch_usb_ep[GIGA_MAX_CHANNELS][BSS_MAX_ID_STR];
    int ch_has_usb[GIGA_MAX_CHANNELS];
    for (int ci = 0; ci < GIGA_MAX_CHANNELS; ci++) {
        ch_usb_ep[ci][0] = L'\0';
        ch_has_usb[ci] = 0;
        if (g_chans[ci].in_use) {
            if (giga_os_usb_ch_get_endpoint_id(g_chans[ci].ch_id, ch_usb_ep[ci], BSS_MAX_ID_STR) && ch_usb_ep[ci][0]) {
                ch_has_usb[ci] = 1;
            }
        }
    }

    // 3b. Map Apps-channel claimed process names -> target USB sink endpoint
    typedef struct { wchar_t proc[64]; wchar_t target_ep[BSS_MAX_ID_STR]; } ClaimedProc;
    static ClaimedProc claimed[256];
    int claimed_cnt = 0;
    for (int ci = 0; ci < GIGA_MAX_CHANNELS; ci++) {
        GigaChanBinding *b = &g_chans[ci];
        if (!b->in_use || b->source_type != GIGA_SRC_APPS) continue;
        for (int pi = 0; pi < b->proc_count; pi++) {
            if (!b->proc_names[pi][0] || claimed_cnt >= 256) continue;
            wcsncpy(claimed[claimed_cnt].proc, b->proc_names[pi], 63);
            claimed[claimed_cnt].proc[63] = L'\0';
            if (ch_has_usb[ci]) {
                wcsncpy(claimed[claimed_cnt].target_ep, ch_usb_ep[ci], BSS_MAX_ID_STR - 1);
                claimed[claimed_cnt].target_ep[BSS_MAX_ID_STR - 1] = L'\0';
            } else {
                claimed[claimed_cnt].target_ep[0] = L'\0';
            }
            claimed_cnt++;
        }
    }

    // 3c. Auto-route matched Apps PIDs (including descendant helper/WebView2 audio workers)
    // to their USB sink (with 1800ms backoff + commit-on-success + restore unassigned!)
    if (g_policy_config_ok) {
        uint32_t desired_pids[128];
        int desired_cnt = 0;

        for (int si = 0; si < sess_cnt; si++) {
            const BssAudioSessionInfo *s = &sessions[si];
            if (s->processId == 0 || !s->processName[0]) continue;
            const wchar_t *target_ep = NULL;
            int direct_claimed = 0;
            // Direct process-name match takes precedence over ancestor inheritance
            for (int c = 0; c < claimed_cnt; c++) {
                if (proc_name_matches(s->processName, claimed[c].proc)) {
                    direct_claimed = 1;
                    if (claimed[c].target_ep[0]) target_ep = claimed[c].target_ep;
                    break;
                }
            }
            if (!direct_claimed) {
                for (int c = 0; c < claimed_cnt; c++) {
                    if (claimed[c].target_ep[0] && proc_ancestor_matches(s->processId, claimed[c].proc)) {
                        target_ep = claimed[c].target_ep;
                        break;
                    }
                }
            }
            if (!target_ep) continue;
            if (desired_cnt < 128) desired_pids[desired_cnt++] = s->processId;

            int on_another_bss_sink = 0;
            if (s->endpointId[0]) {
                for (int ci = 0; ci < GIGA_MAX_CHANNELS; ci++) {
                    if (ch_has_usb[ci] && _wcsicmp(s->endpointId, ch_usb_ep[ci]) == 0) {
                        on_another_bss_sink = 1;
                        break;
                    }
                }
            }

            AutoRouteEntry *rt = auto_routed_find(s->processId);
            int target_changed = (!rt || _wcsicmp(rt->target_ep, target_ep) != 0);
            int playing_wrong_ep = (s->isActive && s->endpointId[0] && !on_another_bss_sink &&
                                    _wcsicmp(s->endpointId, target_ep) != 0);

            if ((target_changed && !on_another_bss_sink) || playing_wrong_ep) {
                RouteBackoffEntry *bo = route_backoff_find(s->processId);
                int att_changed = (!bo || _wcsicmp(bo->last_attempted_ep, target_ep) != 0);
                if (att_changed || (loop_now_ms - bo->last_tick_ms) >= 1800u) {
                    if (route_cmd_cnt < 128) {
                        route_cmds[route_cmd_cnt].pid = s->processId;
                        wcsncpy(route_cmds[route_cmd_cnt].target_ep, target_ep, BSS_MAX_ID_STR - 1);
                        route_cmds[route_cmd_cnt].target_ep[BSS_MAX_ID_STR - 1] = L'\0';
                        route_cmds[route_cmd_cnt].track_auto = 1;
                        route_cmd_cnt++;
                    }
                    route_backoff_record(s->processId, loop_now_ms, target_ep);
                }
            }
        }

        // Restore unassigned PIDs back to Windows default (L"") & prune exited PIDs
        for (int i = 0; i < GIGA_MAX_AUTO_ROUTES; i++) {
            if (!g_auto_routed[i].in_use) continue;
            uint32_t pid = g_auto_routed[i].pid;
            int in_sessions = 0;
            for (int si = 0; si < sess_cnt; si++) {
                if (sessions[si].processId == pid) { in_sessions = 1; break; }
            }
            if (!in_sessions) {
                g_auto_routed[i].in_use = 0;
                route_backoff_remove(pid);
                continue;
            }
            int is_desired = 0;
            for (int d = 0; d < desired_cnt; d++) {
                if (desired_pids[d] == pid) { is_desired = 1; break; }
            }
            if (!is_desired) {
                RouteBackoffEntry *bo = route_backoff_find(pid);
                int att_changed = (!bo || bo->last_attempted_ep[0] != L'\0');
                if (att_changed || (loop_now_ms - bo->last_tick_ms) >= 1800u) {
                    if (route_cmd_cnt < 128) {
                        route_cmds[route_cmd_cnt].pid = pid;
                        route_cmds[route_cmd_cnt].target_ep[0] = L'\0';
                        route_cmds[route_cmd_cnt].track_auto = 1;
                        route_cmd_cnt++;
                    }
                    route_backoff_record(pid, loop_now_ms, L"");
                }
            }
        }
    }

    // 3d. Build exact per-PID usb_sink_routed_pids & auto-unmute active sessions on BSS Virtual Sinks!
    g_usb_excl_cnt = 0;
    int usb_sink_app_counts[GIGA_MAX_CHANNELS];
    memset(usb_sink_app_counts, 0, sizeof(usb_sink_app_counts));

    for (int si = 0; si < sess_cnt; si++) {
        const BssAudioSessionInfo *s = &sessions[si];
        if (!s->endpointId[0]) continue;
        int owner_ci = -1;
        for (int ci = 0; ci < GIGA_MAX_CHANNELS; ci++) {
            if (ch_has_usb[ci] && _wcsicmp(s->endpointId, ch_usb_ep[ci]) == 0) {
                owner_ci = ci;
                break;
            }
        }
        if (owner_ci < 0) continue;

        GigaChanBinding *owner = &g_chans[owner_ci];
        int owner_claims = 0;
        if (owner->source_type == GIGA_SRC_APPS) {
            for (int pi = 0; pi < owner->proc_count; pi++) {
                if (proc_name_matches(s->processName, owner->proc_names[pi]) ||
                    proc_ancestor_matches(s->processId, owner->proc_names[pi])) {
                    owner_claims = 1;
                    break;
                }
            }
        }
        int sink_live = s->isActive || (owner_claims && giga_os_usb_ch_is_streaming(owner->ch_id));
        if (sink_live) {
            usb_sink_app_counts[owner_ci]++;
            if (s->processId != 0 && !is_pid_usb_excluded_locked(s->processId) && g_usb_excl_cnt < GIGA_MAX_EXCL_PIDS) {
                g_usb_excl_pids[g_usb_excl_cnt++] = s->processId;
            }
            if (s->isActive && vol_cmd_cnt < 128) {
                vol_cmds[vol_cmd_cnt].pid = s->processId;
                wcsncpy(vol_cmds[vol_cmd_cnt].ep_id, s->endpointId, BSS_MAX_ID_STR - 1);
                vol_cmds[vol_cmd_cnt].ep_id[BSS_MAX_ID_STR - 1] = L'\0';
                vol_cmds[vol_cmd_cnt].vol = 1.0f;
                vol_cmds[vol_cmd_cnt].muted = 0;
                vol_cmd_cnt++;
            }
        }
    }

    // Hard positive-feedback circuit-breaker: NEVER allow loopback capture on an empty/default
    // output endpoint OR on any active render/monitor endpoint currently driven by Giga!
    int render_ids_cnt = 0;
    wchar_t active_render_ids[GIGA_MAX_RENDERS][BSS_MAX_ID_STR];
    if (g_render_cs_init) {
        EnterCriticalSection(&g_render_cs);
        for (int ri = 0; ri < GIGA_MAX_RENDERS; ri++) {
            GigaRenderSlot *r = g_renders[ri];
            if (r && r->in_use && r->device_id[0] && render_ids_cnt < GIGA_MAX_RENDERS) {
                wcsncpy(active_render_ids[render_ids_cnt], r->device_id, BSS_MAX_ID_STR - 1);
                active_render_ids[render_ids_cnt][BSS_MAX_ID_STR - 1] = L'\0';
                render_ids_cnt++;
            }
        }
        LeaveCriticalSection(&g_render_cs);
    }

    // 3e. Update capture streams per channel (all 5 source types!)
    for (int ci = 0; ci < GIGA_MAX_CHANNELS; ci++) {
        GigaChanBinding *b = &g_chans[ci];
        if (!b->in_use) continue;

        if (b->source_type == GIGA_SRC_PHYSICAL_CAP || b->source_type == GIGA_SRC_RENDER_LOOPBACK) {
            int want_kind = (b->source_type == GIGA_SRC_PHYSICAL_CAP) ? CAP_KIND_MIC : CAP_KIND_LOOPBACK;
            if (want_kind == CAP_KIND_LOOPBACK) {
                int is_feedback = (!b->device_id[0]) ? 1 : 0;
                for (int ri = 0; !is_feedback && ri < render_ids_cnt; ri++) {
                    if (_wcsicmp(active_render_ids[ri], b->device_id) == 0) is_feedback = 1;
                }
                if (is_feedback) {
                    for (int k = 0; k < b->cap_count; k++) {
                        if (b->caps[k] && stale_cap_cnt < (GIGA_MAX_CHANNELS * GIGA_MAX_CAP_PER_CH)) {
                            stale_caps[stale_cap_cnt++] = b->caps[k];
                        }
                        b->caps[k] = NULL;
                    }
                    b->cap_count = 0;
                    InterlockedExchange(&b->active_app_count, 0);
                    continue;
                }
            }
            int dev_changed = (b->cap_count > 0 && b->caps[0] &&
                               (b->caps[0]->kind != want_kind || _wcsicmp(b->caps[0]->device_id, b->device_id) != 0));
            int is_failed = (b->cap_count == 0 || !b->caps[0] ||
                             InterlockedCompareExchange(&b->caps[0]->failed, 0, 0) != 0);

            if (dev_changed || (is_failed && loop_now_ms >= g_cap_retry[ci].next_ms)) {
                for (int k = 0; k < b->cap_count; k++) {
                    if (b->caps[k] && stale_cap_cnt < (GIGA_MAX_CHANNELS * GIGA_MAX_CAP_PER_CH)) {
                        stale_caps[stale_cap_cnt++] = b->caps[k];
                    }
                    b->caps[k] = NULL;
                }
                b->cap_count = 0;

                GigaCapStream *s = start_cap_stream(want_kind, b->device_id, 0);
                if (s) {
                    b->caps[0] = s;
                    b->cap_count = 1;
                }
                if (dev_changed) {
                    g_cap_retry[ci].next_ms = 0;
                    g_cap_retry[ci].delay_ms = 0;
                } else {
                    uint64_t next_d = (g_cap_retry[ci].delay_ms == 0) ? 1000u : (g_cap_retry[ci].delay_ms * 2u);
                    if (next_d > 5000u) next_d = 5000u;
                    g_cap_retry[ci].delay_ms = next_d;
                    g_cap_retry[ci].next_ms = loop_now_ms + next_d;
                }
            } else if (!is_failed) {
                g_cap_retry[ci].next_ms = 0;
                g_cap_retry[ci].delay_ms = 0;
            }
            InterlockedExchange(&b->active_app_count, b->cap_count > 0 ? 1 : 0);
        } else if (b->source_type == GIGA_SRC_SOUNDBOARD) {
            // Soundboard pulls ONLY its optional USB sink (NO endpoint loopback!)
            for (int k = 0; k < b->cap_count; k++) {
                if (b->caps[k] && stale_cap_cnt < (GIGA_MAX_CHANNELS * GIGA_MAX_CAP_PER_CH)) {
                    stale_caps[stale_cap_cnt++] = b->caps[k];
                }
                b->caps[k] = NULL;
            }
            b->cap_count = 0;
            InterlockedExchange(&b->active_app_count, giga_os_usb_ch_is_streaming(b->ch_id) ? 1 : 0);
        } else if (b->source_type == GIGA_SRC_APPS || b->source_type == GIGA_SRC_SYSTEM_OTHER) {
            // Per-PID matching: skip ONLY sessions on a BSS USB sink or exact PIDs in g_usb_excl_pids!
            typedef struct { uint32_t pid; int active; wchar_t ep[BSS_MAX_ID_STR]; } MatchedPid;
            MatchedPid matched[32];
            int mcnt = 0;

            for (int si = 0; si < sess_cnt && mcnt < 32; si++) {
                const BssAudioSessionInfo *s = &sessions[si];
                if (s->processId == 0) continue;

                int on_usb_sink = 0;
                if (s->endpointId[0]) {
                    for (int oci = 0; oci < GIGA_MAX_CHANNELS; oci++) {
                        if (ch_has_usb[oci] && _wcsicmp(s->endpointId, ch_usb_ep[oci]) == 0) {
                            on_usb_sink = 1;
                            break;
                        }
                    }
                }
                if (on_usb_sink || is_pid_usb_excluded_locked(s->processId)) continue;

                int hit = 0;
                if (b->source_type == GIGA_SRC_APPS) {
                    int direct_other = 0;
                    for (int pi = 0; pi < b->proc_count; pi++) {
                        if (proc_name_matches(s->processName, b->proc_names[pi])) {
                            hit = 1;
                            break;
                        }
                    }
                    if (!hit) {
                        for (int c = 0; c < claimed_cnt; c++) {
                            if (proc_name_matches(s->processName, claimed[c].proc)) {
                                direct_other = 1;
                                break;
                            }
                        }
                        if (!direct_other) {
                            for (int pi = 0; pi < b->proc_count; pi++) {
                                if (proc_ancestor_matches(s->processId, b->proc_names[pi])) {
                                    hit = 1;
                                    break;
                                }
                            }
                        }
                    }
                } else {
                    // SystemOther: any unclaimed app process (including descendant trees)
                    int is_claimed = 0;
                    for (int c = 0; c < claimed_cnt; c++) {
                        if (proc_name_matches(s->processName, claimed[c].proc) ||
                            proc_ancestor_matches(s->processId, claimed[c].proc)) {
                            is_claimed = 1;
                            break;
                        }
                    }
                    if (!is_claimed) hit = 1;
                }
                if (!hit) continue;

                matched[mcnt].pid = s->processId;
                matched[mcnt].active = s->isActive;
                wcsncpy(matched[mcnt].ep, s->endpointId, BSS_MAX_ID_STR - 1);
                matched[mcnt].ep[BSS_MAX_ID_STR - 1] = L'\0';
                mcnt++;
            }

            InterlockedExchange(&b->active_app_count, mcnt + usb_sink_app_counts[ci]);

            // If Silent Virtual Sink is configured, route matched PIDs to it
            if (g_silent_sink[0]) {
                for (int m = 0; m < mcnt; m++) {
                    if (_wcsicmp(matched[m].ep, g_silent_sink) != 0 && route_cmd_cnt < 128) {
                        route_cmds[route_cmd_cnt].pid = matched[m].pid;
                        wcsncpy(route_cmds[route_cmd_cnt].target_ep, g_silent_sink, BSS_MAX_ID_STR - 1);
                        route_cmds[route_cmd_cnt].target_ep[BSS_MAX_ID_STR - 1] = L'\0';
                        route_cmds[route_cmd_cnt].track_auto = 0;
                        route_cmd_cnt++;
                    }
                }
            } else if (b->direct_vol_set && mon_ep[0]) {
                // Direct Mode session volume control when rendering directly to primary monitor endpoint
                for (int m = 0; m < mcnt; m++) {
                    if (matched[m].ep[0] && _wcsicmp(matched[m].ep, mon_ep) == 0 && vol_cmd_cnt < 128) {
                        vol_cmds[vol_cmd_cnt].pid = matched[m].pid;
                        wcsncpy(vol_cmds[vol_cmd_cnt].ep_id, matched[m].ep, BSS_MAX_ID_STR - 1);
                        vol_cmds[vol_cmd_cnt].ep_id[BSS_MAX_ID_STR - 1] = L'\0';
                        vol_cmds[vol_cmd_cnt].vol = b->direct_vol;
                        vol_cmds[vol_cmd_cnt].muted = b->direct_muted;
                        vol_cmd_cnt++;
                    }
                }
            }

            // Determine which matched PIDs need Process Loopback (avoid double-audio echo in Direct Mode on mon_ep!)
            int need_pl[32];
            for (int m = 0; m < mcnt; m++) {
                if (g_silent_sink[0]) {
                    need_pl[m] = 1;
                } else if (mon_ep[0] && matched[m].ep[0] && _wcsicmp(matched[m].ep, mon_ep) == 0) {
                    // Direct Mode on monitor endpoint: volume controlled via ISimpleAudioVolume; skip loopback echo!
                    need_pl[m] = 0;
                } else {
                    need_pl[m] = 1;
                }
            }

            // Prune exited, failed, excluded, or unneeded Process Loopback streams
            for (int k = b->cap_count - 1; k >= 0; k--) {
                GigaCapStream *cs = b->caps[k];
                int keep = 0;
                if (cs && cs->kind == CAP_KIND_PROCESS &&
                    InterlockedCompareExchange(&cs->failed, 0, 0) == 0 &&
                    !is_pid_usb_excluded_locked(cs->target_pid)) {
                    for (int m = 0; m < mcnt; m++) {
                        if (matched[m].pid == cs->target_pid && need_pl[m]) {
                            keep = 1;
                            break;
                        }
                    }
                }
                if (!keep) {
                    b->caps[k] = b->caps[b->cap_count - 1];
                    b->caps[b->cap_count - 1] = NULL;
                    b->cap_count--;
                    if (cs && stale_cap_cnt < (GIGA_MAX_CHANNELS * GIGA_MAX_CAP_PER_CH)) {
                        stale_caps[stale_cap_cnt++] = cs;
                    }
                }
            }

            // Spawn Process Loopback streams (active PIDs first, then remaining matched PIDs, up to 6/channel)
            int max_pl = 6;
            if (max_pl > GIGA_MAX_CAP_PER_CH) max_pl = GIGA_MAX_CAP_PER_CH;
            for (int pass = 0; pass < 2; pass++) {
                for (int m = 0; m < mcnt && b->cap_count < max_pl; m++) {
                    if (!need_pl[m]) continue;
                    if (pass == 0 && !matched[m].active) continue;
                    if (pass == 1 && matched[m].active) continue;
                    int exists = 0;
                    for (int k = 0; k < b->cap_count; k++) {
                        if (b->caps[k] && b->caps[k]->target_pid == matched[m].pid) {
                            exists = 1;
                            break;
                        }
                    }
                    if (!exists) {
                        GigaCapStream *ns = start_cap_stream(CAP_KIND_PROCESS, NULL, matched[m].pid);
                        if (ns) b->caps[b->cap_count++] = ns;
                    }
                }
            }
        }
    }

    LeaveCriticalSection(&g_cap_cs);

    // 4. Stop stale capture & render streams strictly OUTSIDE locks!
    for (int i = 0; i < stale_cap_cnt; i++) {
        stop_cap_stream(stale_caps[i]);
    }
    for (int i = 0; i < stale_ren_cnt; i++) {
        destroy_render_slot_unlocked(stale_renders[i]);
    }

    // 5. Execute WinRT per-app routing & session volume commands strictly OUTSIDE locks!
    for (int i = 0; i < route_cmd_cnt; i++) {
        int32_t ok = giga_os_route_process_to_endpoint(route_cmds[i].pid, route_cmds[i].target_ep);
        if (ok && route_cmds[i].track_auto) {
            if (route_cmds[i].target_ep[0] == L'\0') {
                auto_routed_remove(route_cmds[i].pid);
                route_backoff_remove(route_cmds[i].pid);
            } else {
                auto_routed_set(route_cmds[i].pid, route_cmds[i].target_ep);
            }
        }
    }
    for (int i = 0; i < vol_cmd_cnt; i++) {
        giga_os_apply_session_volume(vol_cmds[i].pid, vol_cmds[i].ep_id, vol_cmds[i].vol, vol_cmds[i].muted);
    }
}

static DWORD WINAPI discovery_thread_fn(LPVOID param) {
    (void)param;
    HRESULT hr_com = CoInitializeEx(NULL, COINIT_MULTITHREADED);
    while (InterlockedCompareExchange(&g_disc_stop, 0, 0) == 0) {
        uint64_t t0 = GetTickCount64();
        run_discovery_pass();
        uint64_t elapsed = GetTickCount64() - t0;
        if (elapsed < 150u && InterlockedCompareExchange(&g_disc_stop, 0, 0) == 0) {
            Sleep((DWORD)(150u - elapsed));
        }
        if (InterlockedCompareExchange(&g_disc_stop, 0, 0) != 0) break;
        if (g_disc_wake) WaitForSingleObject(g_disc_wake, 1200);
        else Sleep(1200);
    }
    if (SUCCEEDED(hr_com)) CoUninitialize();
    return 0;
}

void giga_os_notify_usb_sink_changed(void) {
    if (g_disc_wake) SetEvent(g_disc_wake);
}

int32_t giga_os_set_silent_sink_w(const wchar_t *dev_id) {
    if (!g_cap_cs_init) return 0;
    int restore = 0;
    EnterCriticalSection(&g_cap_cs);
    if (dev_id && dev_id[0]) {
        wcsncpy(g_silent_sink, dev_id, BSS_MAX_ID_STR - 1);
        g_silent_sink[BSS_MAX_ID_STR - 1] = L'\0';
    } else {
        if (g_silent_sink[0] != L'\0') restore = 1;
        g_silent_sink[0] = L'\0';
    }
    LeaveCriticalSection(&g_cap_cs);
    if (restore) giga_os_restore_all_routes();
    if (g_disc_wake) SetEvent(g_disc_wake);
    return 0;
}

void giga_os_cap_set_direct_vol(int32_t ch_id, float eff_vol, int32_t eff_muted) {
    if (!g_cap_cs_init) return;
    float v = giga_clamp_f32(eff_vol, 0.0f, 1.0f);
    int32_t m = eff_muted ? 1 : 0;
    int changed = 0;
    EnterCriticalSection(&g_cap_cs);
    for (int i = 0; i < GIGA_MAX_CHANNELS; i++) {
        if (g_chans[i].in_use && g_chans[i].ch_id == ch_id) {
            if (!g_chans[i].direct_vol_set || fabsf(g_chans[i].direct_vol - v) > 1e-4f || g_chans[i].direct_muted != m) {
                g_chans[i].direct_vol = v;
                g_chans[i].direct_muted = m;
                g_chans[i].direct_vol_set = 1;
                changed = 1;
            }
            break;
        }
    }
    LeaveCriticalSection(&g_cap_cs);
    if (changed && g_disc_wake) SetEvent(g_disc_wake);
}

int32_t giga_os_cap_upsert_channel(
    int32_t ch_id, int32_t source_type,
    const uint8_t *dev_id, uint64_t dev_len,
    const uint8_t *procs, uint64_t procs_len
) {
    if (!g_cap_cs_init) return -1;
    wchar_t wd[BSS_MAX_ID_STR], wp[8192];
    giga_utf8_to_wide(dev_id, dev_len, wd, BSS_MAX_ID_STR);
    giga_utf8_to_wide(procs, procs_len, wp, 8192);

    EnterCriticalSection(&g_cap_cs);
    int idx = -1;
    for (int i = 0; i < GIGA_MAX_CHANNELS; i++) {
        if (g_chans[i].in_use && g_chans[i].ch_id == ch_id) { idx = i; break; }
    }
    if (idx < 0) {
        for (int i = 0; i < GIGA_MAX_CHANNELS; i++) {
            if (!g_chans[i].in_use) {
                idx = i;
                memset(&g_chans[i], 0, sizeof(g_chans[i]));
                g_chans[i].in_use = 1;
                g_chans[i].ch_id = ch_id;
                g_chans[i].direct_vol = 1.0f;
                break;
            }
        }
    }
    if (idx < 0) { LeaveCriticalSection(&g_cap_cs); return -1; }

    GigaChanBinding *b = &g_chans[idx];
    if (b->source_type != source_type) {
        stop_channel_caps_locked(b);
    }
    b->source_type = source_type;
    wcsncpy(b->device_id, wd, BSS_MAX_ID_STR - 1);
    b->device_id[BSS_MAX_ID_STR - 1] = L'\0';
    b->proc_count = 0;
    wchar_t *ctx = NULL;
    wchar_t *tok = wcstok_s(wp, L";", &ctx);
    while (tok && b->proc_count < GIGA_MAX_PROC_NAMES) {
        while (*tok == L' ') tok++;
        if (tok[0]) {
            wcsncpy(b->proc_names[b->proc_count], tok, 63);
            b->proc_names[b->proc_count][63] = L'\0';
            b->proc_count++;
        }
        tok = wcstok_s(NULL, L";", &ctx);
    }
    LeaveCriticalSection(&g_cap_cs);
    if (g_disc_wake) SetEvent(g_disc_wake);
    return 0;
}

int32_t giga_os_cap_remove_channel(int32_t ch_id) {
    if (!g_cap_cs_init) return -1;
    EnterCriticalSection(&g_cap_cs);
    for (int i = 0; i < GIGA_MAX_CHANNELS; i++) {
        if (g_chans[i].in_use && g_chans[i].ch_id == ch_id) {
            stop_channel_caps_locked(&g_chans[i]);
            g_chans[i].in_use = 0;
            break;
        }
    }
    LeaveCriticalSection(&g_cap_cs);
    if (g_disc_wake) SetEvent(g_disc_wake);
    return 0;
}

static uint64_t pull_one_cap(GigaCapStream *s, float *dst, uint64_t frames) {
    if (!s || !dst || frames == 0) return 0;
    uint64_t avail = giga_ring_avail_read(&s->ring);
    uint64_t sr = (uint64_t)(s->engine_sr > 8000 ? s->engine_sr : 48000);

    if (avail == 0 && s->drift_q_frames == 0) {
        s->primed = 0;
        s->needs_fade_in = 1;
        s->drift_active = 0;
        giga_rs_reset(&s->drift_rs, (double)sr, (double)sr);
        return 0;
    }

    uint32_t cpm = (uint32_t)InterlockedCompareExchange(&s->capture_period_ms, 0, 0);
    int fast_period = (cpm > 0 && cpm <= 4u);
    uint64_t target_fill = sr * (fast_period ? 6u : 10u) / 1000u;
    if (target_fill < frames * 2u + 48u) target_fill = frames * 2u + 48u;
    uint64_t low_thresh  = sr * (fast_period ? 3u : 5u) / 1000u;
    uint64_t high_thresh = sr * (fast_period ? 14u : 22u) / 1000u;
    uint64_t max_keep    = sr * (fast_period ? 35u : 45u) / 1000u;

    if (!s->primed) {
        if (avail < target_fill) return 0;
        s->primed = 1;
        s->needs_fade_in = 1;
        s->drift_active = 0;
        s->drift_q_frames = 0;
        giga_rs_reset(&s->drift_rs, (double)sr, (double)sr);
    }

    // Extreme stall trim with 64-sample overlap crossfade
    float fade_tail[64 * 2];
    uint64_t crossfade_len = 0;
    if (avail > max_keep + frames) {
        uint64_t excess = avail - target_fill;
        crossfade_len = (excess < 64u) ? excess : 64u;
        if (crossfade_len > 0) {
            giga_ring_read(&s->ring, fade_tail, crossfade_len);
            if (excess > crossfade_len) giga_ring_discard(&s->ring, excess - crossfade_len);
        }
        s->drift_q_frames = 0;
        giga_rs_reset(&s->drift_rs, (double)sr, (double)sr);
        s->drift_active = 0;
        avail = giga_ring_avail_read(&s->ring);
    }

    // +-0.25% hysteresis ASRC clock-drift tracking with clean flush_to_bypass
    uint64_t db_lo = (target_fill > 192u) ? (target_fill - 192u) : 0u;
    uint64_t db_hi = target_fill + 192u;
    if (!s->drift_active && (avail > high_thresh || avail < low_thresh)) {
        s->drift_active = 1;
    } else if (s->drift_active && avail >= db_lo && avail <= db_hi) {
        s->drift_active = 0;
        uint64_t fl = giga_rs_flush_to_bypass(&s->drift_rs, s->drift_out_tmp, 16u);
        if (fl > 0) {
            resamp_q_append(s->drift_q, &s->drift_q_frames, GIGA_CAP_DRIFT_Q_CAP, s->drift_out_tmp, fl);
        }
    }
    if (s->drift_active) {
        double err = (double)((int64_t)avail - (int64_t)target_fill);
        double nudge = err / ((double)sr * 4.0);
        if (nudge < -0.0025) nudge = -0.0025;
        if (nudge > 0.0025) nudge = 0.0025;
        giga_rs_set_ratio(&s->drift_rs, 1.0 + nudge);
    }

    uint64_t got = 0;
    if (giga_rs_is_bypass(&s->drift_rs) && s->drift_q_frames == 0) {
        got = giga_ring_read(&s->ring, dst, frames);
        if (got > 0) giga_rs_seed(&s->drift_rs, dst, got);
    } else {
        if (s->drift_q_frames < frames) {
            uint64_t need_out = frames - s->drift_q_frames;
            uint64_t q_space = (GIGA_CAP_DRIFT_Q_CAP > s->drift_q_frames) ? (GIGA_CAP_DRIFT_Q_CAP - s->drift_q_frames) : 0u;
            uint64_t cur_avail = giga_ring_avail_read(&s->ring);
            uint64_t need_in = giga_rs_is_bypass(&s->drift_rs)
                ? need_out
                : ((uint64_t)ceil((double)need_out * s->drift_rs.ratio) + 6u);
            if (need_in > 2048u) need_in = 2048u;
            if (need_in > cur_avail) need_in = cur_avail;
            if (giga_rs_is_bypass(&s->drift_rs) && need_in > q_space) need_in = q_space;
            if (need_in > 0 && q_space > 0) {
                uint64_t got_in = giga_ring_read(&s->ring, s->drift_raw_tmp, need_in);
                if (got_in > 0) {
                    if (giga_rs_is_bypass(&s->drift_rs)) {
                        resamp_q_append(s->drift_q, &s->drift_q_frames, GIGA_CAP_DRIFT_Q_CAP, s->drift_raw_tmp, got_in);
                        giga_rs_seed(&s->drift_rs, s->drift_raw_tmp, got_in);
                    } else {
                        uint64_t rf = giga_rs_process(&s->drift_rs, s->drift_raw_tmp, got_in, s->drift_out_tmp, q_space);
                        if (rf > 0) {
                            resamp_q_append(s->drift_q, &s->drift_q_frames, GIGA_CAP_DRIFT_Q_CAP, s->drift_out_tmp, rf);
                        }
                    }
                }
            }
        }
        got = (frames < s->drift_q_frames) ? frames : s->drift_q_frames;
        if (got > 0) {
            memcpy(dst, s->drift_q, (size_t)got * 2u * sizeof(float));
            resamp_q_consume(s->drift_q, &s->drift_q_frames, got);
        }
    }

    if (got == 0) {
        s->primed = 0;
        s->needs_fade_in = 1;
        s->drift_active = 0;
        s->drift_q_frames = 0;
        giga_rs_reset(&s->drift_rs, (double)sr, (double)sr);
        return 0;
    }

    if (crossfade_len > 0) {
        uint64_t n = (crossfade_len < got) ? crossfade_len : got;
        for (uint64_t i = 0; i < n; i++) {
            float alpha = (float)i / (float)n;
            dst[i * 2u]      = fade_tail[i * 2u]      * (1.0f - alpha) + dst[i * 2u]      * alpha;
            dst[i * 2u + 1u] = fade_tail[i * 2u + 1u] * (1.0f - alpha) + dst[i * 2u + 1u] * alpha;
        }
    }

    if (s->needs_fade_in) {
        uint64_t fade = (got < 48u) ? got : 48u;
        for (uint64_t i = 0; i < fade; i++) {
            float g = (float)i / (float)fade;
            dst[i * 2u] *= g;
            dst[i * 2u + 1u] *= g;
        }
        s->needs_fade_in = 0;
    }

    if (got < frames) {
        // Smooth 48-sample fade-out on partial underrun + zero remainder (zero hard step click!)
        uint64_t fade = (got < 48u) ? got : 48u;
        for (uint64_t i = 0; i < fade; i++) {
            uint64_t idx = got - fade + i;
            float g = 1.0f - (float)i / (float)fade;
            dst[idx * 2u] *= g;
            dst[idx * 2u + 1u] *= g;
        }
        memset(dst + got * 2u, 0, (size_t)(frames - got) * 2u * sizeof(float));
        s->primed = 0;
        s->needs_fade_in = 1;
        s->drift_active = 0;
        s->drift_q_frames = 0;
        giga_rs_reset(&s->drift_rs, (double)sr, (double)sr);
    }
    return got;
}

int32_t giga_os_cap_pull_channel(int32_t ch_id, float *out_stereo, uint64_t frames) {
    if (!out_stereo || frames == 0) return 0;
    if (frames > 2048u) frames = 2048u;
    memset(out_stereo, 0, (size_t)frames * 2u * sizeof(float));

    // 1. Pull from Virtual USB Playback Channel Sink first (lock-free!)
    int32_t got_any = giga_os_usb_ch_pull(ch_id, out_stereo, frames);

    // 2. Pull & sum from any active WASAPI capture streams on this channel
    if (g_cap_cs_init && TryEnterCriticalSection(&g_cap_cs)) {
        float tmp[2048 * 2];
        for (int i = 0; i < GIGA_MAX_CHANNELS; i++) {
            if (g_chans[i].in_use && g_chans[i].ch_id == ch_id) {
                for (int k = 0; k < g_chans[i].cap_count; k++) {
                    GigaCapStream *cs = g_chans[i].caps[k];
                    if (!cs) continue;
                    if (pull_one_cap(cs, tmp, frames) > 0) {
                        // 0ms real-time echo guard: suppress ProcessLoopback strictly for PIDs on any BSS USB sink!
                        if (cs->kind == CAP_KIND_PROCESS && is_pid_usb_excluded_locked(cs->target_pid)) {
                            continue;
                        }
                        for (uint64_t s = 0; s < frames * 2u; s++) out_stereo[s] += tmp[s];
                        got_any = 1;
                    }
                }
                break;
            }
        }
        LeaveCriticalSection(&g_cap_cs);
    }
    return got_any;
}

int32_t giga_os_cap_active_count(void) {
    int32_t cnt = giga_os_usb_ch_active_count();
    if (g_cap_cs_init && TryEnterCriticalSection(&g_cap_cs)) {
        for (int i = 0; i < GIGA_MAX_CHANNELS; i++) {
            if (!g_chans[i].in_use) continue;
            for (int k = 0; k < g_chans[i].cap_count; k++) {
                if (g_chans[i].caps[k] && InterlockedCompareExchange(&g_chans[i].caps[k]->running, 0, 0) != 0) cnt++;
            }
        }
        LeaveCriticalSection(&g_cap_cs);
    }
    return cnt;
}

int32_t giga_os_cap_app_count(int32_t ch_id) {
    if (!g_cap_cs_init || !TryEnterCriticalSection(&g_cap_cs)) return 0;
    int32_t cnt = 0;
    for (int i = 0; i < GIGA_MAX_CHANNELS; i++) {
        if (g_chans[i].in_use && g_chans[i].ch_id == ch_id) {
            cnt = (int32_t)InterlockedCompareExchange(&g_chans[i].active_app_count, 0, 0);
            break;
        }
    }
    LeaveCriticalSection(&g_cap_cs);
    return cnt;
}

// =========================================================================
// 4. Lifecycle Init / Shutdown
// =========================================================================
int32_t giga_os_audio_init(int32_t sample_rate, int32_t buffer_frames) {
    (void)buffer_frames;
    g_engine_sr = (sample_rate >= 8000 && sample_rate <= 384000) ? sample_rate : 48000;
    InterlockedExchange(&g_render_xruns, 0);
    memset(g_auto_routed, 0, sizeof(g_auto_routed));
    memset(g_route_backoff, 0, sizeof(g_route_backoff));
    memset(g_cap_retry, 0, sizeof(g_cap_retry));
    g_render_retry_next_ms = 0;
    g_render_retry_delay_ms = 1000;
    g_last_dev_seq = 0;
    g_policy_config_ok = -1;
    g_usb_excl_cnt = 0;

    if (!g_render_cs_init) { InitializeCriticalSection(&g_render_cs); g_render_cs_init = 1; }
    if (!g_cap_cs_init)    { InitializeCriticalSection(&g_cap_cs);    g_cap_cs_init = 1; }
    giga_os_dev_init();

    InterlockedExchange(&g_disc_stop, 0);
    if (!g_disc_wake) g_disc_wake = CreateEventW(NULL, FALSE, FALSE, NULL);
    if (!g_disc_thread) g_disc_thread = CreateThread(NULL, 0, discovery_thread_fn, NULL, 0, NULL);
    return 0;
}

void giga_os_audio_shutdown(void) {
    InterlockedExchange(&g_disc_stop, 1);
    if (g_disc_wake) SetEvent(g_disc_wake);
    if (g_disc_thread) { WaitForSingleObject(g_disc_thread, 2000); CloseHandle(g_disc_thread); g_disc_thread = NULL; }
    if (g_disc_wake) { CloseHandle(g_disc_wake); g_disc_wake = NULL; }

    if (g_cap_cs_init) {
        EnterCriticalSection(&g_cap_cs);
        for (int i = 0; i < GIGA_MAX_CHANNELS; i++) {
            if (g_chans[i].in_use) {
                stop_channel_caps_locked(&g_chans[i]);
                g_chans[i].in_use = 0;
            }
        }
        g_usb_excl_cnt = 0;
        LeaveCriticalSection(&g_cap_cs);
    }

    if (g_render_cs_init) {
        EnterCriticalSection(&g_render_cs);
        int mon = (int)InterlockedExchange(&g_mon_render_idx, -1);
        if (mon >= 0) release_render_slot_locked(mon);
        for (int i = 0; i < GIGA_MAX_MIXES; i++) {
            if (g_mix_maps[i].in_use) {
                int old_idxs[GIGA_MAX_MIX_OUTS];
                int n = g_mix_maps[i].render_count;
                for (int k = 0; k < n; k++) old_idxs[k] = g_mix_maps[i].render_idxs[k];
                g_mix_maps[i].in_use = 0;
                g_mix_maps[i].render_count = 0;
                for (int k = 0; k < n; k++) release_render_slot_locked(old_idxs[k]);
            }
        }
        LeaveCriticalSection(&g_render_cs);
    }

    giga_os_usb_stop();
    giga_os_dev_shutdown();
}
