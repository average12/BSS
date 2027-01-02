// Pure C11 Windows OS Audio Device, Session, PolicyConfig, WinRT Per-App Routing,
// Hardware Sidetone Mute, Hotplug Notification, and Media Foundation Audio Decoder.
// Compiled directly into Giga.exe via Clang -std=c11 (ZERO C++, ZERO BssAudioEngine.dll!).

#define COBJMACROS
#define CINTERFACE
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif

#include "giga_os_internal.h"

#include <mmdeviceapi.h>
#include <audioclient.h>
#include <audiopolicy.h>
#include <devicetopology.h>
#include <endpointvolume.h>
#include <functiondiscoverykeys_devpkey.h>
#include <propsys.h>
#include <psapi.h>
#include <roapi.h>
#include <winstring.h>
#include <inspectable.h>
#include <mfapi.h>
#include <mfidl.h>
#include <mfreadwrite.h>
#include <shellapi.h>
#include <wctype.h>
#include <stdio.h>
#include <stdlib.h>

// =========================================================================
// Lazy-Loaded OLE32 COM Helpers (Zero ole32.dll / combase.dll at process boot!)
// =========================================================================
typedef HRESULT (WINAPI *PFN_CoInitializeEx)(LPVOID, DWORD);
typedef void    (WINAPI *PFN_CoUninitialize)(void);
typedef HRESULT (WINAPI *PFN_CoCreateInstance)(REFCLSID, LPUNKNOWN, DWORD, REFIID, LPVOID *);
typedef void    (WINAPI *PFN_CoTaskMemFree)(LPVOID);
typedef HRESULT (WINAPI *PFN_PropVariantClear)(PROPVARIANT *);

static PFN_CoInitializeEx   g_pCoInit = NULL;
static PFN_CoUninitialize   g_pCoUninit = NULL;
static PFN_CoCreateInstance g_pCoCreate = NULL;
static PFN_CoTaskMemFree    g_pCoFree = NULL;
static PFN_PropVariantClear g_pPvClear = NULL;
static volatile LONG        g_ole_init = 0;

static void ensure_ole32_procs(void) {
    if (InterlockedCompareExchange(&g_ole_init, 0, 0) == 2) return;
    if (InterlockedCompareExchange(&g_ole_init, 1, 0) == 0) {
        HMODULE h = LoadLibraryW(L"ole32.dll");
        if (h) {
            g_pCoInit   = (PFN_CoInitializeEx)GetProcAddress(h, "CoInitializeEx");
            g_pCoUninit = (PFN_CoUninitialize)GetProcAddress(h, "CoUninitialize");
            g_pCoCreate = (PFN_CoCreateInstance)GetProcAddress(h, "CoCreateInstance");
            g_pCoFree   = (PFN_CoTaskMemFree)GetProcAddress(h, "CoTaskMemFree");
            g_pPvClear  = (PFN_PropVariantClear)GetProcAddress(h, "PropVariantClear");
        }
        InterlockedExchange(&g_ole_init, 2);
    } else {
        while (InterlockedCompareExchange(&g_ole_init, 2, 2) != 2) Sleep(0);
    }
}

HRESULT giga_co_init(LPVOID pvReserved, DWORD dwCoInit) {
    ensure_ole32_procs();
    return g_pCoInit ? g_pCoInit(pvReserved, dwCoInit) : E_FAIL;
}
void giga_co_uninit(void) {
    if (g_pCoUninit) g_pCoUninit();
}
HRESULT giga_co_create(const void *rclsid, void *pUnkOuter, DWORD dwClsContext, const void *riid, void **ppv) {
    ensure_ole32_procs();
    return g_pCoCreate ? g_pCoCreate((REFCLSID)rclsid, (LPUNKNOWN)pUnkOuter, dwClsContext, (REFIID)riid, ppv) : E_FAIL;
}
void giga_co_free(LPVOID pv) {
    if (g_pCoFree) g_pCoFree(pv);
}
HRESULT giga_propvariant_clear(void *pvar) {
    ensure_ole32_procs();
    return g_pPvClear ? g_pPvClear((PROPVARIANT *)pvar) : S_OK;
}

#define CoInitializeEx(a, b)           giga_co_init((a), (b))
#define CoUninitialize()               giga_co_uninit()
#define CoCreateInstance(a,b,c,d,e)    giga_co_create((a), (b), (c), (d), (e))
#define CoTaskMemFree(a)               giga_co_free((a))
#define PropVariantClear(a)            giga_propvariant_clear((a))

// =========================================================================
// Explicit GUIDs & PROPERTYKEYs (Zero unresolved SDK symbol surprises!)
// =========================================================================
static const CLSID G_CLSID_MMDeviceEnumerator = {
    0xbcde0395, 0xe52f, 0x467c, { 0x8e, 0x3d, 0xc4, 0x57, 0x92, 0x91, 0x69, 0x2e }
};
static const IID G_IID_IMMDeviceEnumerator = {
    0xa95664d2, 0x9614, 0x4f35, { 0xa7, 0x46, 0xde, 0x8d, 0xb6, 0x36, 0x17, 0xe6 }
};
static const IID G_IID_IMMNotificationClient = {
    0x7991eec9, 0x7e89, 0x4d85, { 0x83, 0x90, 0x6c, 0x70, 0x3c, 0xec, 0x60, 0xc0 }
};
static const IID G_IID_IUnknown = {
    0x00000000, 0x0000, 0x0000, { 0xc0, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x46 }
};
static const IID G_IID_IAudioSessionManager2 = {
    0x77aa99a0, 0x1bd6, 0x484f, { 0x8b, 0xc7, 0x2c, 0x65, 0x4c, 0x9a, 0x9b, 0x6f }
};
static const IID G_IID_IAudioSessionControl2 = {
    0xbfb7ff88, 0x7239, 0x4fc9, { 0x8f, 0xa2, 0x07, 0xc9, 0x50, 0xbe, 0x9c, 0x6d }
};
static const IID G_IID_ISimpleAudioVolume = {
    0x87ce5498, 0x68d6, 0x44e5, { 0x92, 0x15, 0x6d, 0xa4, 0x7e, 0xf8, 0x83, 0xd8 }
};
static const IID G_IID_IAudioMeterInformation = {
    0xc02216f6, 0x8c67, 0x4b5b, { 0x9d, 0x00, 0xd0, 0x08, 0xe7, 0x3e, 0x00, 0x64 }
};
static const IID G_IID_IAudioEndpointVolume = {
    0x5cdf2c82, 0x841e, 0x4546, { 0x97, 0x22, 0x0c, 0xf7, 0x40, 0x78, 0x22, 0x9a }
};
static const IID G_IID_IDeviceTopology = {
    0x2a07407e, 0x6497, 0x4a18, { 0x97, 0x87, 0x32, 0xf7, 0x9b, 0xd0, 0xd9, 0x8f }
};
static const IID G_IID_IPart = {
    0xae2de0e4, 0x5bca, 0x4f2d, { 0xaa, 0x46, 0x5d, 0x13, 0xf8, 0xfd, 0xb3, 0xa9 }
};
static const IID G_IID_IAudioMute = {
    0xdf45aeea, 0xb74a, 0x4b6b, { 0xaf, 0xad, 0x23, 0x66, 0xb6, 0xaa, 0x01, 0x2e }
};
static const IID G_IID_IConnector = {
    0x9c2c4058, 0x23f5, 0x41de, { 0x87, 0x7a, 0xdf, 0x3a, 0xf2, 0x36, 0xa0, 0x9e }
};
static const IID G_IID_IAudioVolumeLevel = {
    0x7fb7b48f, 0x531d, 0x44a2, { 0xbc, 0xb3, 0x5a, 0xd5, 0xa1, 0x34, 0xb3, 0xdc }
};
static const CLSID G_CLSID_PolicyConfig = {
    0x870af99c, 0x171d, 0x4f9e, { 0xaf, 0x0d, 0xe6, 0x3d, 0xf4, 0x0c, 0x2b, 0xc9 }
};
static const IID G_IID_PolicyConfig = {
    0xf8679f50, 0x850a, 0x41cf, { 0x9c, 0x72, 0x43, 0x0f, 0x29, 0x02, 0x90, 0xc8 }
};
static const IID G_IID_AudioPolicyWin11 = {
    0xab3d4648, 0xe242, 0x459f, { 0xb0, 0x2f, 0x54, 0x1c, 0x70, 0x30, 0x63, 0x24 }
};
static const IID G_IID_AudioPolicyWin10 = {
    0x2a59116d, 0x6c4f, 0x45e0, { 0xa7, 0x4f, 0x70, 0x7e, 0x3f, 0xef, 0x92, 0x58 }
};

static const PROPERTYKEY G_PKEY_FriendlyName = {
    { 0xa45c254e, 0xdf1c, 0x4efd, { 0x80, 0x20, 0x67, 0xd1, 0x46, 0xa8, 0x50, 0xe0 } }, 14
};
static const PROPERTYKEY G_PKEY_DeviceDesc = {
    { 0xa45c254e, 0xdf1c, 0x4efd, { 0x80, 0x20, 0x67, 0xd1, 0x46, 0xa8, 0x50, 0xe0 } }, 2
};
static const PROPERTYKEY G_PKEY_AudioEngine_DeviceFormat = {
    { 0xf19f064d, 0x082c, 0x4e27, { 0xbc, 0x73, 0x68, 0x82, 0xa1, 0xbb, 0x8e, 0x4c } }, 0
};
static const PROPERTYKEY G_PKEY_ParentBusId = {
    { 0xb3f8fa53, 0x0004, 0x438e, { 0x90, 0x03, 0x51, 0xa4, 0x6e, 0x13, 0x9b, 0xfc } }, 2
};
static const PROPERTYKEY G_PKEY_InterfaceBrand = {
    { 0xb3f8fa53, 0x0004, 0x438e, { 0x90, 0x03, 0x51, 0xa4, 0x6e, 0x13, 0x9b, 0xfc } }, 6
};

// =========================================================================
// C11 COM Vtable Definitions for Undocumented IPolicyConfig & WinRT AudioPolicyConfig
// =========================================================================
typedef struct IPolicyConfigC IPolicyConfigC;
typedef struct IPolicyConfigCVtbl {
    HRESULT (STDMETHODCALLTYPE *QueryInterface)(IPolicyConfigC *This, REFIID riid, void **ppv);
    ULONG   (STDMETHODCALLTYPE *AddRef)(IPolicyConfigC *This);
    ULONG   (STDMETHODCALLTYPE *Release)(IPolicyConfigC *This);
    HRESULT (STDMETHODCALLTYPE *GetMixFormat)(IPolicyConfigC *This, PCWSTR id, WAVEFORMATEX **fmt);
    HRESULT (STDMETHODCALLTYPE *GetDeviceFormat)(IPolicyConfigC *This, PCWSTR id, INT def, WAVEFORMATEX **fmt);
    HRESULT (STDMETHODCALLTYPE *ResetDeviceFormat)(IPolicyConfigC *This, PCWSTR id);
    HRESULT (STDMETHODCALLTYPE *SetDeviceFormat)(IPolicyConfigC *This, PCWSTR id, WAVEFORMATEX *ep, WAVEFORMATEX *mix);
    HRESULT (STDMETHODCALLTYPE *GetProcessingPeriod)(IPolicyConfigC *This, PCWSTR id, INT def, PINT64 defP, PINT64 minP);
    HRESULT (STDMETHODCALLTYPE *SetProcessingPeriod)(IPolicyConfigC *This, PCWSTR id, PINT64 p);
    HRESULT (STDMETHODCALLTYPE *GetShareMode)(IPolicyConfigC *This, PCWSTR id, void *mode);
    HRESULT (STDMETHODCALLTYPE *SetShareMode)(IPolicyConfigC *This, PCWSTR id, void *mode);
    HRESULT (STDMETHODCALLTYPE *GetPropertyValue)(IPolicyConfigC *This, PCWSTR id, BOOL fx, const PROPERTYKEY *key, PROPVARIANT *pv);
    HRESULT (STDMETHODCALLTYPE *SetPropertyValue)(IPolicyConfigC *This, PCWSTR id, BOOL fx, const PROPERTYKEY *key, PROPVARIANT *pv);
    HRESULT (STDMETHODCALLTYPE *SetDefaultEndpoint)(IPolicyConfigC *This, PCWSTR id, ERole role);
    HRESULT (STDMETHODCALLTYPE *SetEndpointVisibility)(IPolicyConfigC *This, PCWSTR id, INT vis);
} IPolicyConfigCVtbl;
struct IPolicyConfigC { const IPolicyConfigCVtbl *lpVtbl; };

typedef struct IAudioPolicyConfigC IAudioPolicyConfigC;
typedef struct IAudioPolicyConfigCVtbl {
    HRESULT (STDMETHODCALLTYPE *QueryInterface)(IAudioPolicyConfigC *This, REFIID riid, void **ppv);
    ULONG   (STDMETHODCALLTYPE *AddRef)(IAudioPolicyConfigC *This);
    ULONG   (STDMETHODCALLTYPE *Release)(IAudioPolicyConfigC *This);
    // IInspectable (slots 3, 4, 5)
    HRESULT (STDMETHODCALLTYPE *GetIids)(IAudioPolicyConfigC *This, ULONG *n, IID **iids);
    HRESULT (STDMETHODCALLTYPE *GetRuntimeClassName)(IAudioPolicyConfigC *This, HSTRING *name);
    HRESULT (STDMETHODCALLTYPE *GetTrustLevel)(IAudioPolicyConfigC *This, int *level);
    // Slots 6..24 (19 slots)
    void *reserved[19];
    // Slot 25: SetPersistedDefaultAudioEndpoint
    HRESULT (STDMETHODCALLTYPE *SetPersistedDefaultAudioEndpoint)(
        IAudioPolicyConfigC *This, DWORD pid, EDataFlow flow, ERole role, HSTRING devId);
    // Slot 26: GetPersistedDefaultAudioEndpoint
    HRESULT (STDMETHODCALLTYPE *GetPersistedDefaultAudioEndpoint)(
        IAudioPolicyConfigC *This, DWORD pid, EDataFlow flow, ERole role, HSTRING *devId);
    // Slot 27: ClearAllPersistedApplicationDefaultEndpoints
    HRESULT (STDMETHODCALLTYPE *ClearAllPersistedApplicationDefaultEndpoints)(IAudioPolicyConfigC *This);
} IAudioPolicyConfigCVtbl;
struct IAudioPolicyConfigC { const IAudioPolicyConfigCVtbl *lpVtbl; };

// =========================================================================
// C11 IMMNotificationClient for Zero-Overhead Hotplug Detection
// =========================================================================
static volatile LONG64 g_dev_change_seq = 1;

typedef struct {
    const IMMNotificationClientVtbl *lpVtbl;
    volatile LONG ref_count;
} GigaNotifClient;

static HRESULT STDMETHODCALLTYPE notif_qi(IMMNotificationClient *This, REFIID riid, void **ppv) {
    if (!ppv) return E_POINTER;
    if (IsEqualIID(riid, &G_IID_IUnknown) || IsEqualIID(riid, &G_IID_IMMNotificationClient)) {
        *ppv = This;
        This->lpVtbl->AddRef(This);
        return S_OK;
    }
    *ppv = NULL;
    return E_NOINTERFACE;
}
static ULONG STDMETHODCALLTYPE notif_addref(IMMNotificationClient *This) {
    GigaNotifClient *c = (GigaNotifClient *)This;
    return (ULONG)InterlockedIncrement(&c->ref_count);
}
static ULONG STDMETHODCALLTYPE notif_release(IMMNotificationClient *This) {
    GigaNotifClient *c = (GigaNotifClient *)This;
    ULONG r = (ULONG)InterlockedDecrement(&c->ref_count);
    if (r == 0) free(c);
    return r;
}
static HRESULT STDMETHODCALLTYPE notif_state(IMMNotificationClient *t, LPCWSTR id, DWORD st) {
    (void)t; (void)id; (void)st;
    InterlockedIncrement64(&g_dev_change_seq);
    return S_OK;
}
static HRESULT STDMETHODCALLTYPE notif_added(IMMNotificationClient *t, LPCWSTR id) {
    (void)t; (void)id;
    InterlockedIncrement64(&g_dev_change_seq);
    return S_OK;
}
static HRESULT STDMETHODCALLTYPE notif_removed(IMMNotificationClient *t, LPCWSTR id) {
    (void)t; (void)id;
    InterlockedIncrement64(&g_dev_change_seq);
    return S_OK;
}
static HRESULT STDMETHODCALLTYPE notif_default(IMMNotificationClient *t, EDataFlow f, ERole r, LPCWSTR id) {
    (void)t; (void)f; (void)r; (void)id;
    InterlockedIncrement64(&g_dev_change_seq);
    return S_OK;
}
static HRESULT STDMETHODCALLTYPE notif_prop(IMMNotificationClient *t, LPCWSTR id, const PROPERTYKEY k) {
    (void)t; (void)id; (void)k;
    return S_OK;
}

static const IMMNotificationClientVtbl g_notif_vtbl = {
    notif_qi, notif_addref, notif_release,
    notif_state, notif_added, notif_removed, notif_default, notif_prop
};

static IMMDeviceEnumerator *g_notif_enum = NULL;
static GigaNotifClient     *g_notif_client = NULL;
static volatile LONG        g_dev_inited = 0;

// Track routed PIDs so we can cleanly restore on exit
#define GIGA_MAX_ROUTED_PIDS 256
static CRITICAL_SECTION g_route_cs;
static int              g_route_cs_init = 0;
static uint32_t         g_routed_pids[GIGA_MAX_ROUTED_PIDS];
static wchar_t          g_routed_eps[GIGA_MAX_ROUTED_PIDS][BSS_MAX_ID_STR];
static int              g_routed_count = 0;

static void ensure_route_cs(void) {
    if (!g_route_cs_init) {
        InitializeCriticalSection(&g_route_cs);
        g_route_cs_init = 1;
    }
}

void giga_os_dev_init(void) {
    if (InterlockedCompareExchange(&g_dev_inited, 1, 0) != 0) return;
    ensure_route_cs();
    CoInitializeEx(NULL, COINIT_MULTITHREADED);
    IMMDeviceEnumerator *en = NULL;
    if (SUCCEEDED(CoCreateInstance(&G_CLSID_MMDeviceEnumerator, NULL, CLSCTX_ALL, &G_IID_IMMDeviceEnumerator, (void **)&en)) && en) {
        GigaNotifClient *nc = (GigaNotifClient *)calloc(1, sizeof(GigaNotifClient));
        if (nc) {
            nc->lpVtbl = &g_notif_vtbl;
            nc->ref_count = 1;
            if (SUCCEEDED(IMMDeviceEnumerator_RegisterEndpointNotificationCallback(en, (IMMNotificationClient *)nc))) {
                g_notif_enum = en;
                g_notif_client = nc;
            } else {
                free(nc);
                IMMDeviceEnumerator_Release(en);
            }
        } else {
            IMMDeviceEnumerator_Release(en);
        }
    }
}

void giga_os_dev_shutdown(void) {
    if (InterlockedExchange(&g_dev_inited, 0) == 0) return;
    if (g_notif_enum && g_notif_client) {
        IMMDeviceEnumerator_UnregisterEndpointNotificationCallback(g_notif_enum, (IMMNotificationClient *)g_notif_client);
        g_notif_client->lpVtbl->Release((IMMNotificationClient *)g_notif_client);
        IMMDeviceEnumerator_Release(g_notif_enum);
        g_notif_client = NULL;
        g_notif_enum = NULL;
    }
}

uint64_t giga_os_device_change_seq(void) {
    return (uint64_t)InterlockedCompareExchange64(&g_dev_change_seq, 0, 0);
}

// =========================================================================
// Helpers: Case-Insensitive Substring & Safe Wide Copy
// =========================================================================
static void copy_wstr(wchar_t *dst, size_t cap, const wchar_t *src) {
    if (!dst || cap == 0) return;
    dst[0] = L'\0';
    if (!src) return;
    size_t n = wcslen(src);
    if (n >= cap) n = cap - 1;
    memcpy(dst, src, n * sizeof(wchar_t));
    dst[n] = L'\0';
}

static int wcsistr_hit(const wchar_t *hay, const wchar_t *needle) {
    if (!hay || !needle || !needle[0]) return 0;
    size_t nlen = wcslen(needle);
    for (const wchar_t *p = hay; *p; p++) {
        size_t i = 0;
        while (i < nlen && p[i] && towlower(p[i]) == towlower(needle[i])) i++;
        if (i == nlen) return 1;
    }
    return 0;
}

static int is_virtual_name(const wchar_t *name, const wchar_t *parent_id) {
    if (parent_id && (wcsistr_hit(parent_id, L"VID_1209&PID_B5") || wcsistr_hit(parent_id, L"VID_1209&PID_B6"))) {
        return 1;
    }
    static const wchar_t *kHints[] = {
        L"bss virtual", L"giga virtual", L"virtual", L"vb-audio", L"cable", L"voicemeeter",
        L"elgato", L"sonic studio", L"steam streaming", L"loopbe", L"sonar", L"wave link",
        L"blackhole", L"vac", L"nvidia virtual"
    };
    for (size_t i = 0; i < sizeof(kHints) / sizeof(kHints[0]); i++) {
        if (wcsistr_hit(name, kHints[i])) return 1;
    }
    return 0;
}

// =========================================================================
// Device Enumeration (Zero APO Activation!)
// =========================================================================
static void enum_flow_devices(
    IMMDeviceEnumerator *en, EDataFlow flow, int32_t is_cap,
    BssAudioDeviceInfo *out, int32_t max_count, int32_t *io_count
) {
    wchar_t def_id[BSS_MAX_ID_STR] = {0};
    IMMDevice *def_dev = NULL;
    if (SUCCEEDED(IMMDeviceEnumerator_GetDefaultAudioEndpoint(en, flow, eConsole, &def_dev)) && def_dev) {
        LPWSTR wid = NULL;
        if (SUCCEEDED(IMMDevice_GetId(def_dev, &wid)) && wid) {
            copy_wstr(def_id, BSS_MAX_ID_STR, wid);
            CoTaskMemFree(wid);
        }
        IMMDevice_Release(def_dev);
    }

    IMMDeviceCollection *coll = NULL;
    if (FAILED(IMMDeviceEnumerator_EnumAudioEndpoints(en, flow, DEVICE_STATE_ACTIVE, &coll)) || !coll) return;
    UINT cnt = 0;
    IMMDeviceCollection_GetCount(coll, &cnt);

    for (UINT i = 0; i < cnt && *io_count < max_count; i++) {
        IMMDevice *dev = NULL;
        if (FAILED(IMMDeviceCollection_Item(coll, i, &dev)) || !dev) continue;

        BssAudioDeviceInfo info;
        memset(&info, 0, sizeof(info));
        info.isCapture = is_cap;
        info.sampleRate = 48000;
        info.channels = 2;

        LPWSTR wid = NULL;
        if (SUCCEEDED(IMMDevice_GetId(dev, &wid)) && wid) {
            copy_wstr(info.id, BSS_MAX_ID_STR, wid);
            if (def_id[0] && _wcsicmp(wid, def_id) == 0) info.isDefault = 1;
            CoTaskMemFree(wid);
        }

        IPropertyStore *ps = NULL;
        if (SUCCEEDED(IMMDevice_OpenPropertyStore(dev, STGM_READ, &ps)) && ps) {
            PROPVARIANT pv;
            PropVariantInit(&pv);
            if (SUCCEEDED(IPropertyStore_GetValue(ps, &G_PKEY_FriendlyName, &pv))) {
                if (pv.vt == VT_LPWSTR && pv.pwszVal) copy_wstr(info.name, BSS_MAX_STR, pv.pwszVal);
                PropVariantClear(&pv);
            }
            PropVariantInit(&pv);
            if (SUCCEEDED(IPropertyStore_GetValue(ps, &G_PKEY_ParentBusId, &pv))) {
                if (pv.vt == VT_LPWSTR && pv.pwszVal) copy_wstr(info.parentId, BSS_MAX_ID_STR, pv.pwszVal);
                PropVariantClear(&pv);
            }
            PropVariantInit(&pv);
            if (SUCCEEDED(IPropertyStore_GetValue(ps, &G_PKEY_AudioEngine_DeviceFormat, &pv))) {
                if (pv.vt == VT_BLOB && pv.blob.cbSize >= sizeof(WAVEFORMATEX) && pv.blob.pBlobData) {
                    const WAVEFORMATEX *wf = (const WAVEFORMATEX *)pv.blob.pBlobData;
                    if (wf->nSamplesPerSec >= 8000 && wf->nSamplesPerSec <= 384000) {
                        info.sampleRate = (int32_t)wf->nSamplesPerSec;
                    }
                    if (wf->nChannels >= 1 && wf->nChannels <= 16) {
                        info.channels = (int32_t)wf->nChannels;
                    }
                }
                PropVariantClear(&pv);
            }
            IPropertyStore_Release(ps);
        }
        if (!info.name[0]) copy_wstr(info.name, BSS_MAX_STR, info.id);
        info.isVirtual = is_virtual_name(info.name, info.parentId);

        out[(*io_count)++] = info;
        IMMDevice_Release(dev);
    }
    IMMDeviceCollection_Release(coll);
}

int32_t giga_os_enum_devices(BssAudioDeviceInfo *out, int32_t max_count) {
    if (!out || max_count <= 0) return 0;
    HRESULT hr_com = CoInitializeEx(NULL, COINIT_MULTITHREADED);
    IMMDeviceEnumerator *en = NULL;
    int32_t count = 0;
    if (SUCCEEDED(CoCreateInstance(&G_CLSID_MMDeviceEnumerator, NULL, CLSCTX_ALL, &G_IID_IMMDeviceEnumerator, (void **)&en)) && en) {
        enum_flow_devices(en, eRender, 0, out, max_count, &count);
        enum_flow_devices(en, eCapture, 1, out, max_count, &count);
        IMMDeviceEnumerator_Release(en);
    }
    if (SUCCEEDED(hr_com)) CoUninitialize();
    return count;
}

// =========================================================================
// Audio Session Enumeration (All Active Render Endpoints)
// =========================================================================
static int resolve_pid_info(uint32_t pid, wchar_t *name_out, size_t name_cap, wchar_t *path_out, size_t path_cap) {
    if (pid == 0) {
        copy_wstr(name_out, name_cap, L"System");
        if (path_out && path_cap) path_out[0] = L'\0';
        return 1;
    }
    HANDLE hp = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!hp) return 0;
    wchar_t buf[MAX_PATH * 2];
    DWORD len = (DWORD)(sizeof(buf) / sizeof(buf[0]));
    BOOL ok = QueryFullProcessImageNameW(hp, 0, buf, &len);
    CloseHandle(hp);
    if (!ok || len == 0) return 0;
    copy_wstr(path_out, path_cap, buf);
    const wchar_t *sl = wcsrchr(buf, L'\\');
    copy_wstr(name_out, name_cap, sl ? (sl + 1) : buf);
    return 1;
}

int32_t giga_os_enum_sessions(BssAudioSessionInfo *out, int32_t max_count) {
    if (!out || max_count <= 0) return 0;
    DWORD self_pid = GetCurrentProcessId();
    HRESULT hr_com = CoInitializeEx(NULL, COINIT_MULTITHREADED);
    IMMDeviceEnumerator *en = NULL;
    int32_t count = 0;

    if (SUCCEEDED(CoCreateInstance(&G_CLSID_MMDeviceEnumerator, NULL, CLSCTX_ALL, &G_IID_IMMDeviceEnumerator, (void **)&en)) && en) {
        IMMDeviceCollection *coll = NULL;
        if (SUCCEEDED(IMMDeviceEnumerator_EnumAudioEndpoints(en, eRender, DEVICE_STATE_ACTIVE, &coll)) && coll) {
            UINT dcnt = 0;
            IMMDeviceCollection_GetCount(coll, &dcnt);
            for (UINT di = 0; di < dcnt && count < max_count; di++) {
                IMMDevice *dev = NULL;
                if (FAILED(IMMDeviceCollection_Item(coll, di, &dev)) || !dev) continue;

                wchar_t ep_id[BSS_MAX_ID_STR] = {0};
                LPWSTR wid = NULL;
                if (SUCCEEDED(IMMDevice_GetId(dev, &wid)) && wid) {
                    copy_wstr(ep_id, BSS_MAX_ID_STR, wid);
                    CoTaskMemFree(wid);
                }

                IAudioSessionManager2 *mgr = NULL;
                if (SUCCEEDED(IMMDevice_Activate(dev, &G_IID_IAudioSessionManager2, CLSCTX_ALL, NULL, (void **)&mgr)) && mgr) {
                    IAudioSessionEnumerator *se = NULL;
                    if (SUCCEEDED(IAudioSessionManager2_GetSessionEnumerator(mgr, &se)) && se) {
                        int scnt = 0;
                        IAudioSessionEnumerator_GetCount(se, &scnt);
                        for (int si = 0; si < scnt && count < max_count; si++) {
                            IAudioSessionControl *sc = NULL;
                            if (FAILED(IAudioSessionEnumerator_GetSession(se, si, &sc)) || !sc) continue;

                            AudioSessionState st = AudioSessionStateExpired;
                            IAudioSessionControl_GetState(sc, &st);
                            if (st == AudioSessionStateExpired) {
                                IAudioSessionControl_Release(sc);
                                continue;
                            }

                            IAudioSessionControl2 *sc2 = NULL;
                            if (SUCCEEDED(IAudioSessionControl_QueryInterface(sc, &G_IID_IAudioSessionControl2, (void **)&sc2)) && sc2) {
                                DWORD pid = 0;
                                IAudioSessionControl2_GetProcessId(sc2, &pid);
                                if (pid != 0 && pid != self_pid) {
                                    // Deduplicate by PID (keep active or highest peak)
                                    int existing = -1;
                                    for (int k = 0; k < count; k++) {
                                        if (out[k].processId == pid) { existing = k; break; }
                                    }

                                    BssAudioSessionInfo info;
                                    memset(&info, 0, sizeof(info));
                                    info.processId = pid;
                                    info.isActive = (st == AudioSessionStateActive) ? 1 : 0;
                                    info.sessionVolume = 1.0f;
                                    copy_wstr(info.endpointId, BSS_MAX_ID_STR, ep_id);

                                    if (!resolve_pid_info(pid, info.processName, BSS_MAX_STR, info.exePath, BSS_MAX_STR)) {
                                        _snwprintf(info.processName, BSS_MAX_STR, L"pid_%u", pid);
                                    }
                                    // Skip our own Giga.exe / GigaUI.exe
                                    if (_wcsicmp(info.processName, L"Giga.exe") == 0 || _wcsicmp(info.processName, L"GigaUI.exe") == 0) {
                                        IAudioSessionControl2_Release(sc2);
                                        IAudioSessionControl_Release(sc);
                                        continue;
                                    }

                                    LPWSTR disp = NULL;
                                    if (SUCCEEDED(IAudioSessionControl_GetDisplayName(sc, &disp)) && disp) {
                                        if (disp[0] && disp[0] != L'@') copy_wstr(info.displayName, BSS_MAX_STR, disp);
                                        CoTaskMemFree(disp);
                                    }
                                    if (!info.displayName[0]) copy_wstr(info.displayName, BSS_MAX_STR, info.processName);

                                    ISimpleAudioVolume *sv = NULL;
                                    if (SUCCEEDED(IAudioSessionControl_QueryInterface(sc, &G_IID_ISimpleAudioVolume, (void **)&sv)) && sv) {
                                        float v = 1.0f; BOOL m = FALSE;
                                        if (SUCCEEDED(ISimpleAudioVolume_GetMasterVolume(sv, &v))) info.sessionVolume = v;
                                        if (SUCCEEDED(ISimpleAudioVolume_GetMute(sv, &m))) info.isMuted = m ? 1 : 0;
                                        ISimpleAudioVolume_Release(sv);
                                    }
                                    IAudioMeterInformation *mi = NULL;
                                    if (SUCCEEDED(IAudioSessionControl_QueryInterface(sc, &G_IID_IAudioMeterInformation, (void **)&mi)) && mi) {
                                        float pk = 0.0f;
                                        if (SUCCEEDED(IAudioMeterInformation_GetPeakValue(mi, &pk))) info.peakLevel = pk;
                                        IAudioMeterInformation_Release(mi);
                                    }

                                    if (existing >= 0) {
                                        if (info.isActive && !out[existing].isActive) {
                                            out[existing] = info;
                                        } else if (info.peakLevel > out[existing].peakLevel) {
                                            out[existing].peakLevel = info.peakLevel;
                                        }
                                    } else {
                                        out[count++] = info;
                                    }
                                }
                                IAudioSessionControl2_Release(sc2);
                            }
                            IAudioSessionControl_Release(sc);
                        }
                        IAudioSessionEnumerator_Release(se);
                    }
                    IAudioSessionManager2_Release(mgr);
                }
                IMMDevice_Release(dev);
            }
            IMMDeviceCollection_Release(coll);
        }
        IMMDeviceEnumerator_Release(en);
    }

    if (SUCCEEDED(hr_com)) CoUninitialize();
    return count;
}

// =========================================================================
// WinRT AudioPolicyConfig Per-App Endpoint Routing (Lazy combase.dll load — zero startup DLL!)
// =========================================================================
typedef HRESULT (WINAPI *PFN_RoInitialize)(RO_INIT_TYPE);
typedef void    (WINAPI *PFN_RoUninitialize)(void);
typedef HRESULT (WINAPI *PFN_RoGetActivationFactory)(HSTRING, REFIID, void **);
typedef HRESULT (WINAPI *PFN_WindowsCreateString)(PCNZWCH, UINT32, HSTRING *);
typedef HRESULT (WINAPI *PFN_WindowsDeleteString)(HSTRING);

static PFN_RoInitialize           g_pRoInitialize = NULL;
static PFN_RoUninitialize         g_pRoUninitialize = NULL;
static PFN_RoGetActivationFactory g_pRoGetActivationFactory = NULL;
static PFN_WindowsCreateString    g_pWindowsCreateString = NULL;
static PFN_WindowsDeleteString    g_pWindowsDeleteString = NULL;
static volatile LONG              g_winrt_init = 0;

static int ensure_winrt_procs(void) {
    if (InterlockedCompareExchange(&g_winrt_init, 0, 0) == 2) return g_pRoInitialize != NULL;
    if (InterlockedCompareExchange(&g_winrt_init, 1, 0) == 0) {
        HMODULE h = LoadLibraryW(L"combase.dll");
        if (h) {
            g_pRoInitialize = (PFN_RoInitialize)GetProcAddress(h, "RoInitialize");
            g_pRoUninitialize = (PFN_RoUninitialize)GetProcAddress(h, "RoUninitialize");
            g_pRoGetActivationFactory = (PFN_RoGetActivationFactory)GetProcAddress(h, "RoGetActivationFactory");
            g_pWindowsCreateString = (PFN_WindowsCreateString)GetProcAddress(h, "WindowsCreateString");
            g_pWindowsDeleteString = (PFN_WindowsDeleteString)GetProcAddress(h, "WindowsDeleteString");
        }
        InterlockedExchange(&g_winrt_init, 2);
    } else {
        while (InterlockedCompareExchange(&g_winrt_init, 2, 2) != 2) Sleep(0);
    }
    return g_pRoInitialize && g_pRoUninitialize && g_pRoGetActivationFactory && g_pWindowsCreateString && g_pWindowsDeleteString;
}

static IAudioPolicyConfigC *open_audio_policy_factory(void) {
    if (!ensure_winrt_procs()) return NULL;
    const wchar_t *cls = L"Windows.Media.Internal.AudioPolicyConfig";
    HSTRING hcls = NULL;
    if (FAILED(g_pWindowsCreateString(cls, (UINT32)wcslen(cls), &hcls)) || !hcls) return NULL;
    IAudioPolicyConfigC *fac = NULL;
    HRESULT hr = g_pRoGetActivationFactory(hcls, &G_IID_AudioPolicyWin11, (void **)&fac);
    if (FAILED(hr) || !fac) {
        hr = g_pRoGetActivationFactory(hcls, &G_IID_AudioPolicyWin10, (void **)&fac);
    }
    g_pWindowsDeleteString(hcls);
    return SUCCEEDED(hr) ? fac : NULL;
}

static HRESULT giga_ro_init_with_fallback(void) {
    HRESULT hr = g_pRoInitialize(RO_INIT_MULTITHREADED);
    if (hr == RPC_E_CHANGED_MODE) {
        hr = g_pRoInitialize(RO_INIT_SINGLETHREADED);
    }
    return hr;
}

int32_t giga_os_route_process_to_endpoint(uint32_t pid, const wchar_t *ep_id) {
    if (pid == 0 || !ensure_winrt_procs()) return 0;
    ensure_route_cs();
    int has_ep = (ep_id && ep_id[0]) ? 1 : 0;

    // Short-circuit if (pid, ep_id) is already persisted — prevents repeated
    // SetPersistedDefaultAudioEndpoint calls every 600ms that trigger
    // AUDCLNT_E_DEVICE_INVALIDATED silences in Wwise/FMOD games.
    EnterCriticalSection(&g_route_cs);
    int already_matches = 0;
    int found_pid = 0;
    for (int i = 0; i < g_routed_count; i++) {
        if (g_routed_pids[i] == pid) {
            found_pid = 1;
            if (has_ep && _wcsicmp(g_routed_eps[i], ep_id) == 0) {
                already_matches = 1;
            }
            break;
        }
    }
    if (!has_ep && !found_pid) {
        already_matches = 1;
    }
    LeaveCriticalSection(&g_route_cs);
    if (already_matches) return 1;

    HRESULT hr_ro = giga_ro_init_with_fallback();
    IAudioPolicyConfigC *fac = open_audio_policy_factory();
    int32_t ok = 0;
    if (fac) {
        HSTRING hdev = NULL;
        if (has_ep) {
            wchar_t full[512];
            int nw = _snwprintf(full, 512, L"\\\\?\\SWD#MMDEVAPI#%ls#{e6327cad-dcec-4949-ae8a-991e976a79d2}", ep_id);
            if (nw <= 0 || nw >= 512) {
                fac->lpVtbl->Release(fac);
                if (SUCCEEDED(hr_ro)) g_pRoUninitialize();
                return 0;
            }
            full[511] = L'\0';
            HRESULT hr_str = g_pWindowsCreateString(full, (UINT32)nw, &hdev);
            if (FAILED(hr_str) || !hdev) {
                if (hdev) g_pWindowsDeleteString(hdev);
                fac->lpVtbl->Release(fac);
                if (SUCCEEDED(hr_ro)) g_pRoUninitialize();
                return 0;
            }
        }
        HRESULT hr1 = fac->lpVtbl->SetPersistedDefaultAudioEndpoint(fac, pid, eRender, eConsole, hdev);
        HRESULT hr2 = fac->lpVtbl->SetPersistedDefaultAudioEndpoint(fac, pid, eRender, eMultimedia, hdev);
        HRESULT hr3 = fac->lpVtbl->SetPersistedDefaultAudioEndpoint(fac, pid, eRender, eCommunications, hdev);
        if (hdev) g_pWindowsDeleteString(hdev);
        fac->lpVtbl->Release(fac);
        if (SUCCEEDED(hr1) || SUCCEEDED(hr2) || SUCCEEDED(hr3)) {
            ok = 1;
            EnterCriticalSection(&g_route_cs);
            if (has_ep) {
                int slot = -1;
                for (int i = 0; i < g_routed_count; i++) {
                    if (g_routed_pids[i] == pid) { slot = i; break; }
                }
                if (slot < 0 && g_routed_count < GIGA_MAX_ROUTED_PIDS) {
                    slot = g_routed_count++;
                    g_routed_pids[slot] = pid;
                }
                if (slot >= 0) {
                    wcsncpy(g_routed_eps[slot], ep_id, BSS_MAX_ID_STR - 1);
                    g_routed_eps[slot][BSS_MAX_ID_STR - 1] = L'\0';
                }
            } else {
                for (int i = 0; i < g_routed_count; i++) {
                    if (g_routed_pids[i] == pid) {
                        int last = g_routed_count - 1;
                        g_routed_pids[i] = g_routed_pids[last];
                        wcsncpy(g_routed_eps[i], g_routed_eps[last], BSS_MAX_ID_STR - 1);
                        g_routed_eps[i][BSS_MAX_ID_STR - 1] = L'\0';
                        g_routed_count--;
                        break;
                    }
                }
            }
            LeaveCriticalSection(&g_route_cs);
        }
    }
    if (SUCCEEDED(hr_ro)) g_pRoUninitialize();
    return ok;
}

int32_t giga_os_restore_all_routes(void) {
    if (!ensure_winrt_procs()) return 0;
    ensure_route_cs();
    uint32_t pids_copy[GIGA_MAX_ROUTED_PIDS];
    int count = 0;
    EnterCriticalSection(&g_route_cs);
    count = g_routed_count;
    if (count > GIGA_MAX_ROUTED_PIDS) count = GIGA_MAX_ROUTED_PIDS;
    if (count > 0) memcpy(pids_copy, g_routed_pids, (size_t)count * sizeof(uint32_t));
    g_routed_count = 0;
    LeaveCriticalSection(&g_route_cs);

    HRESULT hr_ro = giga_ro_init_with_fallback();
    IAudioPolicyConfigC *fac = open_audio_policy_factory();
    int32_t ok = 0;
    if (fac) {
        for (int i = 0; i < count; i++) {
            uint32_t pid = pids_copy[i];
            fac->lpVtbl->SetPersistedDefaultAudioEndpoint(fac, pid, eRender, eConsole, NULL);
            fac->lpVtbl->SetPersistedDefaultAudioEndpoint(fac, pid, eRender, eMultimedia, NULL);
            fac->lpVtbl->SetPersistedDefaultAudioEndpoint(fac, pid, eRender, eCommunications, NULL);
        }
        fac->lpVtbl->Release(fac);
        ok = 1;
    }
    if (SUCCEEDED(hr_ro)) g_pRoUninitialize();
    return ok;
}

int32_t giga_os_test_policy_config(void) {
    if (!ensure_winrt_procs()) return 0;
    HRESULT hr_ro = giga_ro_init_with_fallback();
    IAudioPolicyConfigC *fac = open_audio_policy_factory();
    int32_t ok = 0;
    if (fac) {
        fac->lpVtbl->Release(fac);
        ok = 1;
    }
    if (SUCCEEDED(hr_ro)) g_pRoUninitialize();
    return ok;
}

// =========================================================================
// Per-App Session Volume / Mute with Seq-Invalidated Cache (128 entries)
// =========================================================================
#define GIGA_VOL_CACHE_CAP 128
typedef struct {
    uint32_t pid;
    wchar_t  ep_lower[BSS_MAX_ID_STR];
    float    vol;
    int32_t  muted;
} GigaVolCacheEntry;

static CRITICAL_SECTION  g_vol_cs;
static volatile LONG     g_vol_cs_init = 0;
static GigaVolCacheEntry g_vol_cache[GIGA_VOL_CACHE_CAP];
static int               g_vol_cache_count = 0;
static uint64_t          g_vol_cache_seq = 0;

static void ensure_vol_cs(void) {
    if (InterlockedCompareExchange(&g_vol_cs_init, 0, 0) == 2) return;
    if (InterlockedCompareExchange(&g_vol_cs_init, 1, 0) == 0) {
        InitializeCriticalSection(&g_vol_cs);
        InterlockedExchange(&g_vol_cs_init, 2);
    } else {
        while (InterlockedCompareExchange(&g_vol_cs_init, 2, 2) != 2) Sleep(0);
    }
}

static void copy_wstr_lower(wchar_t *dst, size_t cap, const wchar_t *src) {
    if (!dst || cap == 0) return;
    dst[0] = L'\0';
    if (!src) return;
    size_t i = 0;
    while (src[i] && i + 1 < cap) {
        dst[i] = (wchar_t)towlower(src[i]);
        i++;
    }
    dst[i] = L'\0';
}

int32_t giga_os_apply_session_volume(uint32_t pid, const wchar_t *ep_id, float volume, int32_t muted) {
    if (pid == GetCurrentProcessId()) return 0;
    if (pid != 0) {
        wchar_t pname[BSS_MAX_STR] = {0};
        wchar_t ppath[BSS_MAX_STR] = {0};
        if (resolve_pid_info(pid, pname, BSS_MAX_STR, ppath, BSS_MAX_STR)) {
            if (_wcsicmp(pname, L"Giga.exe") == 0 ||
                _wcsicmp(pname, L"GigaUI.exe") == 0 ||
                _wcsicmp(pname, L"BettterSoundSystem.exe") == 0) {
                return 0;
            }
        }
    }

    float clamped_vol = giga_clamp_f32(volume, 0.0f, 1.0f);
    int32_t norm_muted = muted ? 1 : 0;
    wchar_t ep_lower[BSS_MAX_ID_STR];
    copy_wstr_lower(ep_lower, BSS_MAX_ID_STR, ep_id ? ep_id : L"");

    uint64_t cur_seq = giga_os_device_change_seq();
    ensure_vol_cs();
    EnterCriticalSection(&g_vol_cs);
    if (g_vol_cache_seq != cur_seq) {
        g_vol_cache_count = 0;
        g_vol_cache_seq = cur_seq;
    } else {
        for (int i = 0; i < g_vol_cache_count; i++) {
            if (g_vol_cache[i].pid == pid && wcscmp(g_vol_cache[i].ep_lower, ep_lower) == 0) {
                if (fabsf(g_vol_cache[i].vol - clamped_vol) < 0.004f && g_vol_cache[i].muted == norm_muted) {
                    LeaveCriticalSection(&g_vol_cs);
                    return 1;
                }
                break;
            }
        }
    }
    LeaveCriticalSection(&g_vol_cs);

    HRESULT hr_com = CoInitializeEx(NULL, COINIT_MULTITHREADED);
    int32_t applied_ok = 0;
    IMMDeviceEnumerator *en = NULL;
    if (SUCCEEDED(CoCreateInstance(&G_CLSID_MMDeviceEnumerator, NULL, CLSCTX_ALL, &G_IID_IMMDeviceEnumerator, (void **)&en)) && en) {
        IMMDevice *dev = NULL;
        HRESULT hr_dev = (!ep_id || !ep_id[0])
            ? IMMDeviceEnumerator_GetDefaultAudioEndpoint(en, eRender, eConsole, &dev)
            : IMMDeviceEnumerator_GetDevice(en, ep_id, &dev);
        if (SUCCEEDED(hr_dev) && dev) {
            IAudioSessionManager2 *mgr = NULL;
            if (SUCCEEDED(IMMDevice_Activate(dev, &G_IID_IAudioSessionManager2, CLSCTX_ALL, NULL, (void **)&mgr)) && mgr) {
                IAudioSessionEnumerator *se = NULL;
                if (SUCCEEDED(IAudioSessionManager2_GetSessionEnumerator(mgr, &se)) && se) {
                    int cnt = 0;
                    IAudioSessionEnumerator_GetCount(se, &cnt);
                    for (int i = 0; i < cnt; i++) {
                        IAudioSessionControl *sc = NULL;
                        if (FAILED(IAudioSessionEnumerator_GetSession(se, i, &sc)) || !sc) continue;
                        IAudioSessionControl2 *sc2 = NULL;
                        if (SUCCEEDED(IAudioSessionControl_QueryInterface(sc, &G_IID_IAudioSessionControl2, (void **)&sc2)) && sc2) {
                            DWORD spid = 0;
                            IAudioSessionControl2_GetProcessId(sc2, &spid);
                            if (IAudioSessionControl2_IsSystemSoundsSession(sc2) == S_OK) spid = 0;
                            if (spid == pid) {
                                int skip_self = 0;
                                LPWSTR sid = NULL;
                                if (SUCCEEDED(IAudioSessionControl2_GetSessionIdentifier(sc2, &sid)) && sid) {
                                    if (wcsistr_hit(sid, L"giga.exe") ||
                                        wcsistr_hit(sid, L"gigaui.exe") ||
                                        wcsistr_hit(sid, L"betttersoundsystem.exe")) {
                                        skip_self = 1;
                                    }
                                    CoTaskMemFree(sid);
                                }
                                if (!skip_self) {
                                    ISimpleAudioVolume *sav = NULL;
                                    if (SUCCEEDED(IAudioSessionControl_QueryInterface(sc, &G_IID_ISimpleAudioVolume, (void **)&sav)) && sav) {
                                        float cur_vol = -1.0f;
                                        BOOL cur_mute = FALSE;
                                        ISimpleAudioVolume_GetMasterVolume(sav, &cur_vol);
                                        ISimpleAudioVolume_GetMute(sav, &cur_mute);
                                        HRESULT hr_v = S_OK, hr_m = S_OK;
                                        if (fabsf(cur_vol - clamped_vol) > 0.005f) {
                                            hr_v = ISimpleAudioVolume_SetMasterVolume(sav, clamped_vol, NULL);
                                        }
                                        if ((cur_mute != FALSE) != (norm_muted != 0)) {
                                            hr_m = ISimpleAudioVolume_SetMute(sav, norm_muted ? TRUE : FALSE, NULL);
                                        }
                                        if (SUCCEEDED(hr_v) && SUCCEEDED(hr_m)) {
                                            applied_ok = 1;
                                        }
                                        ISimpleAudioVolume_Release(sav);
                                    }
                                }
                            }
                            IAudioSessionControl2_Release(sc2);
                        }
                        IAudioSessionControl_Release(sc);
                    }
                    IAudioSessionEnumerator_Release(se);
                }
                IAudioSessionManager2_Release(mgr);
            }
            IMMDevice_Release(dev);
        }
        IMMDeviceEnumerator_Release(en);
    }
    if (SUCCEEDED(hr_com)) CoUninitialize();

    if (applied_ok) {
        EnterCriticalSection(&g_vol_cs);
        if (g_vol_cache_seq != cur_seq) {
            g_vol_cache_count = 0;
            g_vol_cache_seq = cur_seq;
        }
        int found = -1;
        for (int i = 0; i < g_vol_cache_count; i++) {
            if (g_vol_cache[i].pid == pid && wcscmp(g_vol_cache[i].ep_lower, ep_lower) == 0) {
                found = i;
                break;
            }
        }
        if (found < 0) {
            if (g_vol_cache_count >= GIGA_VOL_CACHE_CAP) {
                g_vol_cache_count = 0;
            }
            found = g_vol_cache_count++;
            g_vol_cache[found].pid = pid;
            copy_wstr(g_vol_cache[found].ep_lower, BSS_MAX_ID_STR, ep_lower);
        }
        g_vol_cache[found].vol = clamped_vol;
        g_vol_cache[found].muted = norm_muted;
        LeaveCriticalSection(&g_vol_cs);
    }

    return applied_ok;
}

// =========================================================================
// IPolicyConfig: Endpoint Rename, Default Endpoint Get/Set, Unmute Full Volume
// =========================================================================
int32_t giga_os_rename_endpoint(const wchar_t *ep_id, const wchar_t *friendly_name, const wchar_t *brand) {
    if (!ep_id || !ep_id[0] || !friendly_name || !friendly_name[0]) return 0;
    HRESULT hr_com = CoInitializeEx(NULL, COINIT_MULTITHREADED);
    IPolicyConfigC *pc = NULL;
    int32_t ok = 0;
    if (SUCCEEDED(CoCreateInstance(&G_CLSID_PolicyConfig, NULL, CLSCTX_ALL, &G_IID_PolicyConfig, (void **)&pc)) && pc) {
        PROPVARIANT pv;
        PropVariantInit(&pv);
        pv.vt = VT_LPWSTR;
        pv.pwszVal = (LPWSTR)friendly_name;
        if (SUCCEEDED(pc->lpVtbl->SetPropertyValue(pc, ep_id, FALSE, &G_PKEY_DeviceDesc, &pv))) ok = 1;
        if (brand && brand[0]) {
            PROPVARIANT pb;
            PropVariantInit(&pb);
            pb.vt = VT_LPWSTR;
            pb.pwszVal = (LPWSTR)brand;
            pc->lpVtbl->SetPropertyValue(pc, ep_id, FALSE, &G_PKEY_InterfaceBrand, &pb);
        }
        pc->lpVtbl->Release(pc);
    }
    if (SUCCEEDED(hr_com)) CoUninitialize();
    return ok;
}

int32_t giga_os_ensure_endpoint_unmuted(const wchar_t *ep_id) {
    if (!ep_id || !ep_id[0]) return 0;
    HRESULT hr_com = CoInitializeEx(NULL, COINIT_MULTITHREADED);
    IMMDeviceEnumerator *en = NULL;
    int32_t ok = 0;
    if (SUCCEEDED(CoCreateInstance(&G_CLSID_MMDeviceEnumerator, NULL, CLSCTX_ALL, &G_IID_IMMDeviceEnumerator, (void **)&en)) && en) {
        IMMDevice *dev = NULL;
        if (SUCCEEDED(IMMDeviceEnumerator_GetDevice(en, ep_id, &dev)) && dev) {
            IAudioEndpointVolume *ev = NULL;
            if (SUCCEEDED(IMMDevice_Activate(dev, &G_IID_IAudioEndpointVolume, CLSCTX_ALL, NULL, (void **)&ev)) && ev) {
                IAudioEndpointVolume_SetMute(ev, FALSE, NULL);
                IAudioEndpointVolume_SetMasterVolumeLevelScalar(ev, 1.0f, NULL);
                IAudioEndpointVolume_Release(ev);
                ok = 1;
            }
            IMMDevice_Release(dev);
        }
        IMMDeviceEnumerator_Release(en);
    }
    if (SUCCEEDED(hr_com)) CoUninitialize();
    return ok;
}

int32_t giga_os_get_default_endpoint_id(int is_capture, wchar_t *out, int cap) {
    if (!out || cap <= 0) return 0;
    out[0] = L'\0';
    HRESULT hr_com = CoInitializeEx(NULL, COINIT_MULTITHREADED);
    IMMDeviceEnumerator *en = NULL;
    int32_t ok = 0;
    if (SUCCEEDED(CoCreateInstance(&G_CLSID_MMDeviceEnumerator, NULL, CLSCTX_ALL, &G_IID_IMMDeviceEnumerator, (void **)&en)) && en) {
        IMMDevice *dev = NULL;
        if (SUCCEEDED(IMMDeviceEnumerator_GetDefaultAudioEndpoint(en, is_capture ? eCapture : eRender, eConsole, &dev)) && dev) {
            LPWSTR wid = NULL;
            if (SUCCEEDED(IMMDevice_GetId(dev, &wid)) && wid) {
                copy_wstr(out, (size_t)cap, wid);
                CoTaskMemFree(wid);
                ok = 1;
            }
            IMMDevice_Release(dev);
        }
        IMMDeviceEnumerator_Release(en);
    }
    if (SUCCEEDED(hr_com)) CoUninitialize();
    return ok;
}

int32_t giga_os_set_default_endpoint(int is_capture, const wchar_t *ep_id) {
    (void)is_capture;
    if (!ep_id || !ep_id[0]) return 0;
    HRESULT hr_com = CoInitializeEx(NULL, COINIT_MULTITHREADED);
    IPolicyConfigC *pc = NULL;
    int32_t ok = 0;
    if (SUCCEEDED(CoCreateInstance(&G_CLSID_PolicyConfig, NULL, CLSCTX_ALL, &G_IID_PolicyConfig, (void **)&pc)) && pc) {
        HRESULT h1 = pc->lpVtbl->SetDefaultEndpoint(pc, ep_id, eConsole);
        HRESULT h2 = pc->lpVtbl->SetDefaultEndpoint(pc, ep_id, eMultimedia);
        HRESULT h3 = pc->lpVtbl->SetDefaultEndpoint(pc, ep_id, eCommunications);
        if (SUCCEEDED(h1) || SUCCEEDED(h2) || SUCCEEDED(h3)) ok = 1;
        pc->lpVtbl->Release(pc);
    }
    if (SUCCEEDED(hr_com)) CoUninitialize();
    return ok;
}

// =========================================================================
// Safe IDeviceTopology Hardware Sidetone Mute & Query
// Strictly isolates pure hardware mic sidetone branches (reachesMic && !reachesPc)
// so main headphone playback on USB mics can NEVER be accidentally muted!
// =========================================================================
static int is_ks_base_guid(const GUID *g) {
    static const uint8_t kD4[8] = { 0xB9, 0x17, 0x00, 0xA0, 0xC9, 0x22, 0x31, 0x96 };
    return g->Data2 == 0xF70F && g->Data3 == 0x11D0 && memcmp(g->Data4, kD4, 8) == 0;
}

static int is_pc_audio_stream_subtype(const GUID *g) {
    // KSCATEGORY_AUDIO {6994AD04-93EF-11D0-A3CC-00A0C9223196}
    static const GUID kKsCatAudio = { 0x6994AD04, 0x93EF, 0x11D0, { 0xA3, 0xCC, 0x00, 0xA0, 0xC9, 0x22, 0x31, 0x96 } };
    // KSNODETYPE_AUDIO_ENGINE {35CAF6E4-F3B3-4168-BB4B-55E77A461C7E}
    static const GUID kKsAudioEngine = { 0x35CAF6E4, 0xF3B3, 0x4168, { 0xBB, 0x4B, 0x55, 0xE7, 0x7A, 0x46, 0x1C, 0x7E } };
    if (IsEqualGUID(g, &kKsCatAudio) || IsEqualGUID(g, &kKsAudioEngine)) return 1;
    // KSNODETYPE_LEGACY_AUDIO_CONNECTOR (0xDFF21FE4)
    if (is_ks_base_guid(g) && g->Data1 == 0xDFF21FE4u) return 1;
    return 0;
}

static int is_mic_sidetone_subtype(const GUID *g) {
    if (!is_ks_base_guid(g)) return 0;
    // KSNODETYPE_MICROPHONE (0xDFF21BE1) .. KSNODETYPE_PROCESSING_MICROPHONE_ARRAY (0xDFF21BE6) & KSNODETYPE_HEADSET (0xDFF21DF2)
    return ((g->Data1 >= 0xDFF21BE1u && g->Data1 <= 0xDFF21BE6u) || g->Data1 == 0xDFF21DF2u) ? 1 : 0;
}

static int is_mic_sidetone_name(const wchar_t *name) {
    if (!name || !name[0]) return 0;
    wchar_t low[256];
    copy_wstr_lower(low, 256, name);
    if (wcsstr(low, L"microphone") != NULL) return 1;
    if (wcsstr(low, L"sidetone") != NULL) return 1;
    if (wcsstr(low, L"mic monitoring") != NULL) return 1;
    if (wcscmp(low, L"mic") == 0) return 1;
    if (wcsncmp(low, L"mic ", 4) == 0) return 1;
    if (wcsstr(low, L" mic") != NULL) return 1;
    return 0;
}

#define GIGA_TOPO_MAX_PARTS 256
#define GIGA_TOPO_MAX_CTRLS 64

typedef struct {
    int reaches_mic;
    int reaches_pc;
} TopoFlags;

typedef struct {
    UINT      lid;
    int       state; // 1 = visiting (cycle guard), 2 = done
    TopoFlags flags;
    IPart    *part;
} TopoNodeEntry;

typedef struct {
    TopoNodeEntry entries[GIGA_TOPO_MAX_PARTS];
    int           count;
} TopoWalk;

typedef struct {
    IAudioMute        *mutes[GIGA_TOPO_MAX_CTRLS];
    int                mute_count;
    IAudioVolumeLevel *vols[GIGA_TOPO_MAX_CTRLS];
    int                vol_count;
} SidetoneCtrls;

static void sidetone_ctrls_release(SidetoneCtrls *c) {
    if (!c) return;
    for (int i = 0; i < c->mute_count; i++) {
        if (c->mutes[i]) IAudioMute_Release(c->mutes[i]);
    }
    for (int i = 0; i < c->vol_count; i++) {
        if (c->vols[i]) IAudioVolumeLevel_Release(c->vols[i]);
    }
    c->mute_count = 0;
    c->vol_count = 0;
}

static TopoFlags analyze_topology_node(IPart *part, TopoWalk *w) {
    TopoFlags zero = { 0, 0 };
    if (!part || !w) return zero;

    UINT lid = 0;
    if (FAILED(IPart_GetLocalId(part, &lid))) return zero;

    for (int i = 0; i < w->count; i++) {
        if (w->entries[i].lid == lid) {
            return (w->entries[i].state == 2) ? w->entries[i].flags : zero;
        }
    }
    if (w->count >= GIGA_TOPO_MAX_PARTS) return zero;

    int idx = w->count++;
    w->entries[idx].lid = lid;
    w->entries[idx].state = 1;
    w->entries[idx].flags = zero;
    w->entries[idx].part = NULL;

    TopoFlags flags = { 0, 0 };
    PartType ptype = Connector;
    IPart_GetPartType(part, &ptype);
    GUID subtype;
    memset(&subtype, 0, sizeof(subtype));
    IPart_GetSubType(part, &subtype);

    wchar_t raw_name[256] = {0};
    LPWSTR nm = NULL;
    if (SUCCEEDED(IPart_GetName(part, &nm)) && nm) {
        copy_wstr(raw_name, 256, nm);
        CoTaskMemFree(nm);
    }

    if (ptype == Connector) {
        // Software_IO connectors are ALWAYS the PC WASAPI playback stream pin — NEVER a physical mic capsule,
        // even if the device's friendly name contains "Mic" or "Microphone"!
        IConnector *conn = NULL;
        ConnectorType ctype = Unknown_Connector;
        if (SUCCEEDED(IPart_QueryInterface(part, &G_IID_IConnector, (void **)&conn)) && conn) {
            IConnector_GetType(conn, &ctype);
            IConnector_Release(conn);
        }
        if (ctype == Software_IO || is_pc_audio_stream_subtype(&subtype)) {
            flags.reaches_pc = 1;
        } else if (is_mic_sidetone_subtype(&subtype) || is_mic_sidetone_name(raw_name)) {
            flags.reaches_mic = 1;
        }
    }

    IPartsList *inc = NULL;
    int has_incoming = 0;
    if (SUCCEEDED(IPart_EnumPartsIncoming(part, &inc)) && inc) {
        UINT cnt = 0;
        if (SUCCEEDED(IPartsList_GetCount(inc, &cnt)) && cnt > 0) {
            has_incoming = 1;
            for (UINT i = 0; i < cnt; i++) {
                IPart *child = NULL;
                if (SUCCEEDED(IPartsList_GetPart(inc, i, &child)) && child) {
                    TopoFlags cf = analyze_topology_node(child, w);
                    if (cf.reaches_mic) flags.reaches_mic = 1;
                    if (cf.reaches_pc) flags.reaches_pc = 1;
                    IPart_Release(child);
                }
            }
        }
        IPartsList_Release(inc);
    }

    // Any leaf connector that isn't explicitly a mic/sidetone leaf is treated conservatively as PC stream
    // so we NEVER accidentally mute the main playback signal path!
    if (ptype == Connector && !has_incoming && !flags.reaches_mic) {
        flags.reaches_pc = 1;
    }

    IPart_AddRef(part);
    w->entries[idx].flags = flags;
    w->entries[idx].part = part;
    w->entries[idx].state = 2;
    return flags;
}

static int collect_sidetone_controls(const wchar_t *ep_id, SidetoneCtrls *out) {
    memset(out, 0, sizeof(*out));
    if (!ep_id || !ep_id[0]) return 0;

    IMMDeviceEnumerator *en = NULL;
    if (FAILED(CoCreateInstance(&G_CLSID_MMDeviceEnumerator, NULL, CLSCTX_ALL, &G_IID_IMMDeviceEnumerator, (void **)&en)) || !en) {
        return 0;
    }
    IMMDevice *dev = NULL;
    IDeviceTopology *topo = NULL;
    IConnector *conn = NULL;
    IConnector *peer = NULL;
    IPart *root_part = NULL;

    if (SUCCEEDED(IMMDeviceEnumerator_GetDevice(en, ep_id, &dev)) && dev) {
        if (SUCCEEDED(IMMDevice_Activate(dev, &G_IID_IDeviceTopology, CLSCTX_ALL, NULL, (void **)&topo)) && topo) {
            if (SUCCEEDED(IDeviceTopology_GetConnector(topo, 0, &conn)) && conn) {
                if (SUCCEEDED(IConnector_GetConnectedTo(conn, &peer)) && peer) {
                    IConnector_QueryInterface(peer, &G_IID_IPart, (void **)&root_part);
                    IConnector_Release(peer);
                }
                IConnector_Release(conn);
            }
            IDeviceTopology_Release(topo);
        }
        IMMDevice_Release(dev);
    }
    IMMDeviceEnumerator_Release(en);

    if (!root_part) return 0;

    TopoWalk *w = (TopoWalk *)calloc(1, sizeof(TopoWalk));
    if (!w) {
        IPart_Release(root_part);
        return 0;
    }

    TopoFlags root_flags = analyze_topology_node(root_part, w);
    IPart_Release(root_part);

    // Require BOTH a PC playback stream branch AND a separate physical mic branch on this endpoint
    // before touching any control — guarantees master headphone playback can NEVER be muted!
    if (root_flags.reaches_pc && root_flags.reaches_mic) {
        for (int i = 0; i < w->count; i++) {
            if (w->entries[i].state != 2 || !w->entries[i].part) continue;
            if (!w->entries[i].flags.reaches_mic || w->entries[i].flags.reaches_pc) continue;

            if (out->mute_count < GIGA_TOPO_MAX_CTRLS) {
                IAudioMute *am = NULL;
                if (SUCCEEDED(IPart_Activate(w->entries[i].part, CLSCTX_ALL, &G_IID_IAudioMute, (void **)&am)) && am) {
                    out->mutes[out->mute_count++] = am;
                }
            }
            if (out->vol_count < GIGA_TOPO_MAX_CTRLS) {
                IAudioVolumeLevel *av = NULL;
                if (SUCCEEDED(IPart_Activate(w->entries[i].part, CLSCTX_ALL, &G_IID_IAudioVolumeLevel, (void **)&av)) && av) {
                    out->vols[out->vol_count++] = av;
                }
            }
        }
    }

    for (int i = 0; i < w->count; i++) {
        if (w->entries[i].part) IPart_Release(w->entries[i].part);
    }
    free(w);

    return (out->mute_count > 0 || out->vol_count > 0) ? 1 : 0;
}

int32_t giga_os_get_sidetone_state_w(const wchar_t *ep_id) {
    if (!ep_id || !ep_id[0]) return -1;
    HRESULT hr_com = CoInitializeEx(NULL, COINIT_MULTITHREADED);
    SidetoneCtrls ctrls;
    int32_t state = -1;
    if (collect_sidetone_controls(ep_id, &ctrls)) {
        if (ctrls.mute_count > 0) {
            state = 1; // assume muted unless any node is unmuted
            for (int i = 0; i < ctrls.mute_count; i++) {
                BOOL is_muted = FALSE;
                if (SUCCEEDED(IAudioMute_GetMute(ctrls.mutes[i], &is_muted)) && !is_muted) {
                    state = 0; // unmuted / audible
                    break;
                }
            }
        } else if (ctrls.vol_count > 0) {
            state = 1; // minimized / muted
            for (int i = 0; i < ctrls.vol_count && state == 1; i++) {
                UINT chs = 0;
                if (SUCCEEDED(IAudioVolumeLevel_GetChannelCount(ctrls.vols[i], &chs))) {
                    for (UINT c = 0; c < chs; c++) {
                        float min_db = -96.0f, max_db = 0.0f, step = 1.0f, cur_db = 0.0f;
                        if (SUCCEEDED(IAudioVolumeLevel_GetLevelRange(ctrls.vols[i], c, &min_db, &max_db, &step)) &&
                            SUCCEEDED(IAudioVolumeLevel_GetLevel(ctrls.vols[i], c, &cur_db))) {
                            if (cur_db > min_db + 1.0f) {
                                state = 0; // audible
                                break;
                            }
                        }
                    }
                }
            }
        }
        sidetone_ctrls_release(&ctrls);
    }
    if (SUCCEEDED(hr_com)) CoUninitialize();
    return state;
}

int32_t giga_os_set_sidetone_muted_w(const wchar_t *ep_id, int32_t muted) {
    if (!ep_id || !ep_id[0]) return 0;
    HRESULT hr_com = CoInitializeEx(NULL, COINIT_MULTITHREADED);
    SidetoneCtrls ctrls;
    int32_t changed = 0;
    if (collect_sidetone_controls(ep_id, &ctrls)) {
        if (ctrls.mute_count > 0) {
            for (int i = 0; i < ctrls.mute_count; i++) {
                if (SUCCEEDED(IAudioMute_SetMute(ctrls.mutes[i], muted ? TRUE : FALSE, NULL))) {
                    changed = 1;
                }
            }
        } else {
            // Fallback for USB mics that only expose a sidetone volume node (no mute node)
            for (int i = 0; i < ctrls.vol_count; i++) {
                UINT chs = 0;
                if (SUCCEEDED(IAudioVolumeLevel_GetChannelCount(ctrls.vols[i], &chs))) {
                    for (UINT c = 0; c < chs; c++) {
                        float min_db = -96.0f, max_db = 0.0f, step = 1.0f;
                        if (SUCCEEDED(IAudioVolumeLevel_GetLevelRange(ctrls.vols[i], c, &min_db, &max_db, &step))) {
                            float target_db = muted ? min_db : giga_clamp_f32(0.0f, min_db, max_db);
                            if (SUCCEEDED(IAudioVolumeLevel_SetLevel(ctrls.vols[i], c, target_db, NULL))) {
                                changed = 1;
                            }
                        }
                    }
                }
            }
        }
        sidetone_ctrls_release(&ctrls);
    }
    if (SUCCEEDED(hr_com)) CoUninitialize();
    return changed;
}

// =========================================================================
// Media Foundation Compressed Audio Decoder (Thread-safe Lazy MFPlat/MFReadWrite load)
// Returns number of interleaved stereo float32 samples written (frames * 2).
// =========================================================================
typedef HRESULT (STDAPICALLTYPE *PFN_MFStartup)(ULONG, DWORD);
typedef HRESULT (STDAPICALLTYPE *PFN_MFShutdown)(void);
typedef HRESULT (STDAPICALLTYPE *PFN_MFCreateMediaType)(IMFMediaType **);
typedef HRESULT (STDAPICALLTYPE *PFN_MFCreateSourceReaderFromURL)(LPCWSTR, IMFAttributes *, IMFSourceReader **);

static INIT_ONCE                       g_mf_once = INIT_ONCE_STATIC_INIT;
static PFN_MFStartup                   g_pMFStartup = NULL;
static PFN_MFShutdown                  g_pMFShutdown = NULL;
static PFN_MFCreateMediaType           g_pMFCreateMediaType = NULL;
static PFN_MFCreateSourceReaderFromURL g_pMFCreateSourceReaderFromURL = NULL;

static BOOL CALLBACK init_mf_procs_once(PINIT_ONCE once, PVOID param, PVOID *ctx) {
    (void)once; (void)param; (void)ctx;
    HMODULE h_mfplat = LoadLibraryW(L"MFPlat.dll");
    HMODULE h_mfrw   = LoadLibraryW(L"MFReadWrite.dll");
    if (h_mfplat) {
        g_pMFStartup         = (PFN_MFStartup)GetProcAddress(h_mfplat, "MFStartup");
        g_pMFShutdown        = (PFN_MFShutdown)GetProcAddress(h_mfplat, "MFShutdown");
        g_pMFCreateMediaType = (PFN_MFCreateMediaType)GetProcAddress(h_mfplat, "MFCreateMediaType");
    }
    if (h_mfrw) {
        g_pMFCreateSourceReaderFromURL = (PFN_MFCreateSourceReaderFromURL)GetProcAddress(h_mfrw, "MFCreateSourceReaderFromURL");
    }
    return TRUE;
}

static inline float mf_read_sample(const BYTE *p, int is_float, UINT32 bits) {
    if (is_float && bits == 32) {
        float v = 0.0f;
        memcpy(&v, p, sizeof(float));
        return giga_isfinite_f32(v) ? v : 0.0f;
    }
    if (bits == 16) {
        int16_t v = 0;
        memcpy(&v, p, sizeof(int16_t));
        return (float)v / 32768.0f;
    }
    if (bits == 24) {
        int32_t v = ((int32_t)p[0]) | (((int32_t)p[1]) << 8) | (((int32_t)(int8_t)p[2]) << 16);
        return (float)v / 8388608.0f;
    }
    if (bits == 32) {
        int32_t v = 0;
        memcpy(&v, p, sizeof(int32_t));
        return (float)v / 2147483648.0f;
    }
    return 0.0f;
}

int32_t giga_os_mf_decode_file(
    const uint8_t *path_utf8, uint64_t path_len,
    float *out_pcm, uint64_t max_floats, int32_t *out_sr
) {
    if (!path_utf8 || path_len == 0 || !out_pcm || max_floats < 4 || !out_sr) return 0;
    *out_sr = 48000;
    wchar_t wpath[1024];
    giga_utf8_to_wide(path_utf8, path_len, wpath, 1024);
    if (!wpath[0]) return 0;

    InitOnceExecuteOnce(&g_mf_once, init_mf_procs_once, NULL, NULL);
    if (!g_pMFStartup || !g_pMFShutdown || !g_pMFCreateMediaType || !g_pMFCreateSourceReaderFromURL) return 0;

    // Support up to 5 minutes stereo @ 48 kHz (300 * 48000 * 2 = 28,800,000 floats)
    const uint64_t kMax5MinFloats = 300ULL * 48000ULL * 2ULL;
    uint64_t cap_floats = (max_floats > kMax5MinFloats) ? kMax5MinFloats : max_floats;

    HRESULT hr_com = CoInitializeEx(NULL, COINIT_MULTITHREADED);
    HRESULT hr_mf = g_pMFStartup(MF_VERSION, MFSTARTUP_LITE);
    if (FAILED(hr_mf)) {
        if (SUCCEEDED(hr_com)) CoUninitialize();
        return 0;
    }

    IMFSourceReader *reader = NULL;
    uint64_t written = 0;

    if (SUCCEEDED(g_pMFCreateSourceReaderFromURL(wpath, NULL, &reader)) && reader) {
        HRESULT hr_fmt = E_FAIL;
        IMFMediaType *req = NULL;
        if (SUCCEEDED(g_pMFCreateMediaType(&req)) && req) {
            IMFMediaType_SetGUID(req, &MF_MT_MAJOR_TYPE, &MFMediaType_Audio);
            IMFMediaType_SetGUID(req, &MF_MT_SUBTYPE, &MFAudioFormat_Float);
            hr_fmt = IMFSourceReader_SetCurrentMediaType(reader, (DWORD)MF_SOURCE_READER_FIRST_AUDIO_STREAM, NULL, req);
            IMFMediaType_Release(req);
            req = NULL;
        }
        if (FAILED(hr_fmt)) {
            // Fallback to 16-bit PCM
            if (SUCCEEDED(g_pMFCreateMediaType(&req)) && req) {
                IMFMediaType_SetGUID(req, &MF_MT_MAJOR_TYPE, &MFMediaType_Audio);
                IMFMediaType_SetGUID(req, &MF_MT_SUBTYPE, &MFAudioFormat_PCM);
                hr_fmt = IMFSourceReader_SetCurrentMediaType(reader, (DWORD)MF_SOURCE_READER_FIRST_AUDIO_STREAM, NULL, req);
                IMFMediaType_Release(req);
                req = NULL;
            }
        }

        IMFMediaType *cur = NULL;
        UINT32 ch = 0, sr = 0, bits = 0;
        GUID subtype;
        memset(&subtype, 0, sizeof(subtype));
        int fmt_ok = 0;
        if (SUCCEEDED(hr_fmt) &&
            SUCCEEDED(IMFSourceReader_GetCurrentMediaType(reader, (DWORD)MF_SOURCE_READER_FIRST_AUDIO_STREAM, &cur)) && cur) {
            HRESULT h1 = IMFMediaType_GetUINT32(cur, &MF_MT_AUDIO_NUM_CHANNELS, &ch);
            HRESULT h2 = IMFMediaType_GetUINT32(cur, &MF_MT_AUDIO_SAMPLES_PER_SECOND, &sr);
            HRESULT h3 = IMFMediaType_GetUINT32(cur, &MF_MT_AUDIO_BITS_PER_SAMPLE, &bits);
            HRESULT h4 = IMFMediaType_GetGUID(cur, &MF_MT_SUBTYPE, &subtype);
            IMFMediaType_Release(cur);
            if (SUCCEEDED(h1) && SUCCEEDED(h2) && SUCCEEDED(h3) && SUCCEEDED(h4)) {
                int is_flt = IsEqualGUID(&subtype, &MFAudioFormat_Float) ? 1 : 0;
                int is_pcm = IsEqualGUID(&subtype, &MFAudioFormat_PCM) ? 1 : 0;
                if (sr >= 8000 && sr <= 384000 && ch >= 1 && ch <= 32 &&
                    ((is_flt && bits == 32) || (is_pcm && (bits == 16 || bits == 24 || bits == 32)))) {
                    fmt_ok = 1;
                }
            }
        }

        if (fmt_ok) {
            int is_float = IsEqualGUID(&subtype, &MFAudioFormat_Float) ? 1 : 0;
            uint32_t bps = bits / 8u;
            uint32_t frame_bytes = bps * ch;
            *out_sr = (int32_t)sr;

            while (written + 2 <= cap_floats) {
                DWORD flags = 0;
                IMFSample *samp = NULL;
                HRESULT hr = IMFSourceReader_ReadSample(reader, (DWORD)MF_SOURCE_READER_FIRST_AUDIO_STREAM, 0, NULL, &flags, NULL, &samp);
                if (FAILED(hr) || (flags & MF_SOURCE_READERF_ENDOFSTREAM)) {
                    if (samp) IMFSample_Release(samp);
                    break;
                }
                if (!samp) continue;
                IMFMediaBuffer *mb = NULL;
                if (SUCCEEDED(IMFSample_ConvertToContiguousBuffer(samp, &mb)) && mb) {
                    BYTE *ptr = NULL;
                    DWORD cb = 0;
                    if (SUCCEEDED(IMFMediaBuffer_Lock(mb, &ptr, NULL, &cb)) && ptr && cb >= frame_bytes && frame_bytes > 0) {
                        uint64_t frames = (uint64_t)cb / (uint64_t)frame_bytes;
                        for (uint64_t f = 0; f < frames && written + 2 <= cap_floats; f++) {
                            const BYTE *fp = ptr + f * frame_bytes;
                            float l = 0.0f, r = 0.0f;
                            if (ch == 1) {
                                l = r = mf_read_sample(fp, is_float, bits);
                            } else if (ch == 2) {
                                l = mf_read_sample(fp, is_float, bits);
                                r = mf_read_sample(fp + bps, is_float, bits);
                            } else if (ch == 4) {
                                // Quadraphonic (FL, FR, RL, RR) downmix
                                l = giga_clamp_f32((mf_read_sample(fp, is_float, bits) + mf_read_sample(fp + 2u * bps, is_float, bits) * 0.5f) * 0.7071f, -1.0f, 1.0f);
                                r = giga_clamp_f32((mf_read_sample(fp + bps, is_float, bits) + mf_read_sample(fp + 3u * bps, is_float, bits) * 0.5f) * 0.7071f, -1.0f, 1.0f);
                            } else {
                                // Clean 5.1 / 7.1 surround downmix with headroom scaling
                                l = mf_read_sample(fp, is_float, bits);
                                r = mf_read_sample(fp + bps, is_float, bits);
                                if (ch >= 3) {
                                    float c = mf_read_sample(fp + 2u * bps, is_float, bits) * 0.7071f;
                                    l += c;
                                    r += c;
                                }
                                if (ch >= 6) {
                                    l += mf_read_sample(fp + 4u * bps, is_float, bits) * 0.5f;
                                    r += mf_read_sample(fp + 5u * bps, is_float, bits) * 0.5f;
                                }
                                if (ch >= 8) {
                                    l += mf_read_sample(fp + 6u * bps, is_float, bits) * 0.5f;
                                    r += mf_read_sample(fp + 7u * bps, is_float, bits) * 0.5f;
                                }
                                l = giga_clamp_f32(l * 0.7071f, -1.0f, 1.0f);
                                r = giga_clamp_f32(r * 0.7071f, -1.0f, 1.0f);
                            }
                            out_pcm[written++] = l;
                            out_pcm[written++] = r;
                        }
                        IMFMediaBuffer_Unlock(mb);
                    }
                    IMFMediaBuffer_Release(mb);
                }
                IMFSample_Release(samp);
            }
        }
        IMFSourceReader_Release(reader);
    }

    g_pMFShutdown();
    if (SUCCEEDED(hr_com)) CoUninitialize();
    return (int32_t)written;
}

// =========================================================================
// Installed Apps Registry Scanner, Elevated Driver Installer & Config Folder
// =========================================================================
#define GIGA_MAX_INSTALLED_APPS 512

typedef struct {
    wchar_t name[256];
    wchar_t proc[128];
    wchar_t proc_lower[128];
    wchar_t exe[MAX_PATH];
} InstalledAppEntry;

static int read_reg_wstr(HKEY hkey, const wchar_t *val_name, wchar_t *out, size_t cap) {
    if (!out || cap == 0) return 0;
    out[0] = L'\0';
    DWORD typ = 0;
    DWORD cb = (DWORD)((cap - 1) * sizeof(wchar_t));
    if (RegQueryValueExW(hkey, val_name, NULL, &typ, (LPBYTE)out, &cb) != ERROR_SUCCESS) return 0;
    if (typ != REG_SZ && typ != REG_EXPAND_SZ) {
        out[0] = L'\0';
        return 0;
    }
    size_t n = cb / sizeof(wchar_t);
    if (n >= cap) n = cap - 1;
    out[n] = L'\0';
    if (typ == REG_EXPAND_SZ && wcschr(out, L'%') != NULL) {
        wchar_t exp[MAX_PATH * 2];
        DWORD en = ExpandEnvironmentStringsW(out, exp, MAX_PATH * 2);
        if (en > 0 && en < MAX_PATH * 2) {
            copy_wstr(out, cap, exp);
        }
    }
    return out[0] != L'\0';
}

static int ends_with_exe_ci(const wchar_t *s) {
    if (!s) return 0;
    size_t len = wcslen(s);
    if (len < 4) return 0;
    return _wcsicmp(s + len - 4, L".exe") == 0;
}

static int extract_exe_from_display_icon(const wchar_t *raw, wchar_t *out, size_t cap) {
    if (!raw || !raw[0] || !out || cap == 0) return 0;
    wchar_t tmp[MAX_PATH * 2];
    copy_wstr(tmp, MAX_PATH * 2, raw);
    // Strip trailing ,index (e.g. "C:\App\app.exe,0")
    wchar_t *comma = wcschr(tmp, L',');
    if (comma) *comma = L'\0';
    // Trim leading whitespace and quotes
    wchar_t *s = tmp;
    while (*s == L' ' || *s == L'\t' || *s == L'"') s++;
    size_t len = wcslen(s);
    while (len > 0 && (s[len - 1] == L' ' || s[len - 1] == L'\t' || s[len - 1] == L'"')) {
        s[--len] = L'\0';
    }
    if (!ends_with_exe_ci(s) || wcsistr_hit(s, L"unins")) return 0;
    copy_wstr(out, cap, s);
    return 1;
}

static int find_exe_in_install_location(const wchar_t *loc, wchar_t *out, size_t cap) {
    if (!loc || !loc[0] || !out || cap == 0) return 0;
    wchar_t dir[MAX_PATH];
    copy_wstr(dir, MAX_PATH, loc);
    // Trim whitespace / quotes / trailing slash
    wchar_t *s = dir;
    while (*s == L' ' || *s == L'\t' || *s == L'"') s++;
    size_t len = wcslen(s);
    while (len > 0 && (s[len - 1] == L' ' || s[len - 1] == L'\t' || s[len - 1] == L'"' || s[len - 1] == L'\\' || s[len - 1] == L'/')) {
        s[--len] = L'\0';
    }
    if (len == 0) return 0;
    wchar_t pattern[MAX_PATH + 16];
    _snwprintf(pattern, MAX_PATH + 16, L"%ls\\*.exe", s);
    pattern[MAX_PATH + 15] = L'\0';

    WIN32_FIND_DATAW fd;
    HANDLE hf = FindFirstFileW(pattern, &fd);
    if (hf == INVALID_HANDLE_VALUE) return 0;
    int found = 0;
    do {
        if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) &&
            ends_with_exe_ci(fd.cFileName) &&
            !wcsistr_hit(fd.cFileName, L"unins") &&
            !wcsistr_hit(fd.cFileName, L"setup") &&
            !wcsistr_hit(fd.cFileName, L"crash") &&
            !wcsistr_hit(fd.cFileName, L"update")) {
            _snwprintf(out, cap, L"%ls\\%ls", s, fd.cFileName);
            out[cap - 1] = L'\0';
            found = 1;
            break;
        }
    } while (FindNextFileW(hf, &fd));
    FindClose(hf);
    return found;
}

static int cmp_installed_app(const void *a, const void *b) {
    const InstalledAppEntry *ea = (const InstalledAppEntry *)a;
    const InstalledAppEntry *eb = (const InstalledAppEntry *)b;
    return _wcsicmp(ea->name, eb->name);
}

static void dev_json_append(char *buf, size_t *len, size_t cap, const char *s, size_t n) {
    if (*len + n >= cap) return;
    memcpy(buf + *len, s, n);
    *len += n;
    buf[*len] = '\0';
}

static void dev_json_escape_wide(char *buf, size_t *len, size_t cap, const wchar_t *ws) {
    char tmp[1024];
    tmp[0] = '\0';
    if (ws && ws[0]) {
        int n = WideCharToMultiByte(CP_UTF8, 0, ws, -1, tmp, (int)sizeof(tmp) - 1, NULL, NULL);
        if (n <= 0) tmp[0] = '\0';
    }
    dev_json_append(buf, len, cap, "\"", 1);
    const unsigned char *p = (const unsigned char *)tmp;
    while (*p) {
        unsigned char c = *p++;
        if (c == '"') dev_json_append(buf, len, cap, "\\\"", 2);
        else if (c == '\\') dev_json_append(buf, len, cap, "\\\\", 2);
        else if (c == '\n') dev_json_append(buf, len, cap, "\\n", 2);
        else if (c == '\r') dev_json_append(buf, len, cap, "\\r", 2);
        else if (c == '\t') dev_json_append(buf, len, cap, "\\t", 2);
        else if (c < 0x20) {
            char esc[8];
            int k = snprintf(esc, sizeof(esc), "\\u%04x", (unsigned)c);
            if (k > 0) dev_json_append(buf, len, cap, esc, (size_t)k);
        } else {
            char ch = (char)c;
            dev_json_append(buf, len, cap, &ch, 1);
        }
    }
    dev_json_append(buf, len, cap, "\"", 1);
}

int32_t giga_os_scan_installed_apps_json(uint8_t *out_buf, uint64_t out_cap) {
    if (!out_buf || out_cap < 4) return -1;

    InstalledAppEntry *apps = (InstalledAppEntry *)calloc(GIGA_MAX_INSTALLED_APPS, sizeof(InstalledAppEntry));
    if (!apps) return -1;
    int app_count = 0;

    static const struct {
        HKEY root;
        const wchar_t *path;
    } kRoots[3] = {
        { HKEY_LOCAL_MACHINE, L"SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\Uninstall" },
        { HKEY_LOCAL_MACHINE, L"SOFTWARE\\WOW6432Node\\Microsoft\\Windows\\CurrentVersion\\Uninstall" },
        { HKEY_CURRENT_USER,  L"SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\Uninstall" },
    };

    for (int ri = 0; ri < 3 && app_count < GIGA_MAX_INSTALLED_APPS; ri++) {
        HKEY hkey = NULL;
        if (RegOpenKeyExW(kRoots[ri].root, kRoots[ri].path, 0, KEY_READ, &hkey) != ERROR_SUCCESS) {
            continue;
        }
        DWORD idx = 0;
        wchar_t subname[256];
        for (;;) {
            DWORD sublen = 256;
            if (RegEnumKeyExW(hkey, idx++, subname, &sublen, NULL, NULL, NULL, NULL) != ERROR_SUCCESS) {
                break;
            }
            if (app_count >= GIGA_MAX_INSTALLED_APPS) break;

            HKEY sub = NULL;
            if (RegOpenKeyExW(hkey, subname, 0, KEY_READ, &sub) != ERROR_SUCCESS) continue;

            wchar_t disp[256] = {0};
            wchar_t icon[MAX_PATH * 2] = {0};
            wchar_t loc[MAX_PATH] = {0};
            int has_disp = read_reg_wstr(sub, L"DisplayName", disp, 256);
            int has_icon = has_disp ? read_reg_wstr(sub, L"DisplayIcon", icon, MAX_PATH * 2) : 0;
            int has_loc  = (has_disp && !has_icon) ? read_reg_wstr(sub, L"InstallLocation", loc, MAX_PATH) : 0;
            if (has_disp && has_icon) {
                // Also grab InstallLocation as fallback if DisplayIcon isn't a valid .exe
                read_reg_wstr(sub, L"InstallLocation", loc, MAX_PATH);
                has_loc = (loc[0] != L'\0');
            }
            RegCloseKey(sub);

            if (!has_disp) continue;

            wchar_t exe[MAX_PATH] = {0};
            int got_exe = 0;
            if (has_icon) got_exe = extract_exe_from_display_icon(icon, exe, MAX_PATH);
            if (!got_exe && has_loc) got_exe = find_exe_in_install_location(loc, exe, MAX_PATH);
            if (!got_exe) continue;

            const wchar_t *sl1 = wcsrchr(exe, L'\\');
            const wchar_t *sl2 = wcsrchr(exe, L'/');
            const wchar_t *sl = (sl1 && sl2) ? (sl1 > sl2 ? sl1 : sl2) : (sl1 ? sl1 : sl2);
            const wchar_t *fname = sl ? (sl + 1) : exe;
            if (!fname[0]) continue;

            wchar_t plower[128];
            copy_wstr_lower(plower, 128, fname);
            int dup = 0;
            for (int k = 0; k < app_count; k++) {
                if (wcscmp(apps[k].proc_lower, plower) == 0) { dup = 1; break; }
            }
            if (dup) continue;

            copy_wstr(apps[app_count].name, 256, disp);
            copy_wstr(apps[app_count].proc, 128, fname);
            copy_wstr(apps[app_count].proc_lower, 128, plower);
            copy_wstr(apps[app_count].exe, MAX_PATH, exe);
            app_count++;
        }
        RegCloseKey(hkey);
    }

    if (app_count > 1) {
        qsort(apps, (size_t)app_count, sizeof(InstalledAppEntry), cmp_installed_app);
    }

    char *dst = (char *)out_buf;
    size_t len = 0;
    size_t cap = (size_t)out_cap;
    dst[0] = '\0';
    dev_json_append(dst, &len, cap, "[", 1);
    for (int i = 0; i < app_count; i++) {
        // Reserve room for closing ']' and NUL
        size_t before = len;
        if (i > 0) dev_json_append(dst, &len, cap, ",", 1);
        dev_json_append(dst, &len, cap, "{\"Name\":", 8);
        dev_json_escape_wide(dst, &len, cap, apps[i].name);
        dev_json_append(dst, &len, cap, ",\"ProcessName\":", 15);
        dev_json_escape_wide(dst, &len, cap, apps[i].proc);
        dev_json_append(dst, &len, cap, ",\"ExePath\":", 11);
        dev_json_escape_wide(dst, &len, cap, apps[i].exe);
        dev_json_append(dst, &len, cap, "}", 1);
        if (len + 2 >= cap) {
            len = before;
            dst[len] = '\0';
            break;
        }
    }
    dev_json_append(dst, &len, cap, "]", 1);
    free(apps);
    return (int32_t)len;
}

int32_t giga_os_install_usb_driver_elevated(void) {
    wchar_t exe_dir[MAX_PATH] = {0};
    if (GetModuleFileNameW(NULL, exe_dir, MAX_PATH) == 0) return 0;
    wchar_t *slash = wcsrchr(exe_dir, L'\\');
    if (slash) *slash = L'\0';

    wchar_t candidates[4][MAX_PATH * 2];
    _snwprintf(candidates[0], MAX_PATH * 2, L"%ls\\driver\\install_usb_mic_driver.cmd", exe_dir);
    _snwprintf(candidates[1], MAX_PATH * 2, L"%ls\\..\\installer\\install_usb_mic_driver.cmd", exe_dir);
    _snwprintf(candidates[2], MAX_PATH * 2, L"%ls\\install_usb_mic_driver.cmd", exe_dir);
    _snwprintf(candidates[3], MAX_PATH * 2, L"%ls\\..\\..\\..\\installer\\stage\\driver\\install_usb_mic_driver.cmd", exe_dir);

    const wchar_t *script_path = NULL;
    for (int i = 0; i < 4; i++) {
        candidates[i][MAX_PATH * 2 - 1] = L'\0';
        DWORD attr = GetFileAttributesW(candidates[i]);
        if (attr != INVALID_FILE_ATTRIBUTES && !(attr & FILE_ATTRIBUTE_DIRECTORY)) {
            script_path = candidates[i];
            break;
        }
    }
    if (!script_path) return 0;

    wchar_t work_dir[MAX_PATH * 2];
    copy_wstr(work_dir, MAX_PATH * 2, script_path);
    wchar_t *ws = wcsrchr(work_dir, L'\\');
    if (ws) *ws = L'\0';

    wchar_t params[MAX_PATH * 2 + 32];
    _snwprintf(params, MAX_PATH * 2 + 32, L"/d /c call \"%ls\"", script_path);
    params[MAX_PATH * 2 + 31] = L'\0';

    SHELLEXECUTEINFOW sei;
    memset(&sei, 0, sizeof(sei));
    sei.cbSize = sizeof(sei);
    sei.fMask = SEE_MASK_NOCLOSEPROCESS;
    sei.lpVerb = L"runas";
    sei.lpFile = L"cmd.exe";
    sei.lpParameters = params;
    sei.lpDirectory = work_dir;
    sei.nShow = SW_HIDE;

    if (!ShellExecuteExW(&sei)) return 0;
    int32_t ok = 0;
    if (sei.hProcess) {
        DWORD w = WaitForSingleObject(sei.hProcess, 90000);
        DWORD exit_code = 1;
        if (w == WAIT_OBJECT_0 && GetExitCodeProcess(sei.hProcess, &exit_code) && exit_code == 0) {
            ok = 1;
        }
        CloseHandle(sei.hProcess);
    }
    return ok;
}

int32_t giga_os_open_config_folder(void) {
    wchar_t appdata[MAX_PATH] = {0};
    DWORD n = GetEnvironmentVariableW(L"APPDATA", appdata, MAX_PATH);
    wchar_t dir[MAX_PATH + 64];
    if (n > 0 && n < MAX_PATH) {
        _snwprintf(dir, MAX_PATH + 64, L"%ls\\BettterSoundSystem", appdata);
    } else {
        copy_wstr(dir, MAX_PATH + 64, L".\\BettterSoundSystem");
    }
    dir[MAX_PATH + 63] = L'\0';
    CreateDirectoryW(dir, NULL);
    HINSTANCE res = ShellExecuteW(NULL, L"open", dir, NULL, NULL, SW_SHOWNORMAL);
    return ((INT_PTR)res > 32) ? 1 : 0;
}
