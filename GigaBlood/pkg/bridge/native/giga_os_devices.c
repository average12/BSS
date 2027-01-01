// Pure C11 Windows OS Audio Device, Session, PolicyConfig, WinRT Per-App Routing,
// Hardware Sidetone Mute, Hotplug Notification, and Media Foundation Audio Decoder.
// Compiled directly into Giga.exe via Clang -std=c11 (ZERO C++, ZERO BssAudioEngine.dll!).

#define COBJMACROS
#define CINTERFACE
#define WIN32_LEAN_AND_MEAN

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
    { 0x026e516e, 0xb814, 0x414b, { 0x83, 0xcd, 0x85, 0x6d, 0x6f, 0xef, 0x48, 0x22 } }, 2
};
static const PROPERTYKEY G_PKEY_InterfaceDescLegacy = {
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
    InterlockedIncrement64(&g_dev_change_seq);
    return S_OK;
}

static const IMMNotificationClientVtbl g_notif_vtbl = {
    notif_qi, notif_addref, notif_release,
    notif_state, notif_added, notif_removed, notif_default, notif_prop
};

static IMMDeviceEnumerator *g_notif_enum = NULL;
static GigaNotifClient     *g_notif_client = NULL;
static volatile LONG        g_dev_inited = 0;

// Track routed (PID, endpoint) pairs so we route each PID ONCE (prevents AUDCLNT_E_DEVICE_INVALIDATED
// in Wwise/FMOD games) and cleanly restore all 3 roles (eConsole/eMultimedia/eCommunications) on exit!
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
        L"blood-output", L"blood-input", L"giga blood", L"bss virtual", L"giga virtual",
        L"virtual", L"vb-audio", L"cable", L"voicemeeter",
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

int32_t giga_os_route_process_to_endpoint(uint32_t pid, const wchar_t *ep_id) {
    if (pid == 0 || !ensure_winrt_procs()) return 0;
    ensure_route_cs();

    // Short-circuit immediately if (pid, ep_id) is already routed!
    // Calling SetPersistedDefaultAudioEndpoint every 600ms triggers AUDCLNT_E_DEVICE_INVALIDATED in Wwise/FMOD games.
    if (ep_id && ep_id[0]) {
        EnterCriticalSection(&g_route_cs);
        for (int i = 0; i < g_routed_count; i++) {
            if (g_routed_pids[i] == pid && _wcsicmp(g_routed_eps[i], ep_id) == 0) {
                LeaveCriticalSection(&g_route_cs);
                return 1;
            }
        }
        LeaveCriticalSection(&g_route_cs);
    }

    HRESULT hr_ro = g_pRoInitialize(RO_INIT_MULTITHREADED);
    IAudioPolicyConfigC *fac = open_audio_policy_factory();
    int32_t ok = 0;
    if (fac) {
        HSTRING hdev = NULL;
        if (ep_id && ep_id[0]) {
            wchar_t full[512];
            _snwprintf(full, 512, L"\\\\?\\SWD#MMDEVAPI#%ls#{e6327cad-dcec-4949-ae8a-991e976a79d2}", ep_id);
            full[511] = L'\0';
            g_pWindowsCreateString(full, (UINT32)wcslen(full), &hdev);
        }
        HRESULT hr1 = fac->lpVtbl->SetPersistedDefaultAudioEndpoint(fac, pid, eRender, eConsole, hdev);
        HRESULT hr2 = fac->lpVtbl->SetPersistedDefaultAudioEndpoint(fac, pid, eRender, eMultimedia, hdev);
        HRESULT hr3 = fac->lpVtbl->SetPersistedDefaultAudioEndpoint(fac, pid, eRender, eCommunications, hdev);
        if (hdev) g_pWindowsDeleteString(hdev);
        fac->lpVtbl->Release(fac);
        if (SUCCEEDED(hr1) || SUCCEEDED(hr2) || SUCCEEDED(hr3)) {
            ok = 1;
            EnterCriticalSection(&g_route_cs);
            int slot = -1;
            for (int i = 0; i < g_routed_count; i++) {
                if (g_routed_pids[i] == pid) { slot = i; break; }
            }
            if (ep_id && ep_id[0]) {
                if (slot < 0 && g_routed_count < GIGA_MAX_ROUTED_PIDS) {
                    slot = g_routed_count++;
                    g_routed_pids[slot] = pid;
                }
                if (slot >= 0) {
                    wcsncpy(g_routed_eps[slot], ep_id, BSS_MAX_ID_STR - 1);
                    g_routed_eps[slot][BSS_MAX_ID_STR - 1] = L'\0';
                }
            } else if (slot >= 0) {
                g_routed_pids[slot] = g_routed_pids[g_routed_count - 1];
                memcpy(g_routed_eps[slot], g_routed_eps[g_routed_count - 1], sizeof(g_routed_eps[slot]));
                g_routed_count--;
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
    HRESULT hr_ro = g_pRoInitialize(RO_INIT_MULTITHREADED);
    IAudioPolicyConfigC *fac = open_audio_policy_factory();
    int32_t ok = 0;
    if (fac) {
        EnterCriticalSection(&g_route_cs);
        for (int i = 0; i < g_routed_count; i++) {
            uint32_t pid = g_routed_pids[i];
            fac->lpVtbl->SetPersistedDefaultAudioEndpoint(fac, pid, eRender, eConsole, NULL);
            fac->lpVtbl->SetPersistedDefaultAudioEndpoint(fac, pid, eRender, eMultimedia, NULL);
            fac->lpVtbl->SetPersistedDefaultAudioEndpoint(fac, pid, eRender, eCommunications, NULL);
        }
        g_routed_count = 0;
        LeaveCriticalSection(&g_route_cs);
        fac->lpVtbl->Release(fac);
        ok = 1;
    }
    if (SUCCEEDED(hr_ro)) g_pRoUninitialize();
    return ok;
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
            pc->lpVtbl->SetPropertyValue(pc, ep_id, FALSE, &G_PKEY_InterfaceDescLegacy, &pb);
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
// IDeviceTopology Hardware Sidetone Mute
// =========================================================================
static void mute_sidetone_part_walk(IPart *part, int depth, int32_t muted, int32_t *touched) {
    if (!part || depth > 8) return;
    LPWSTR nm = NULL;
    int is_side = 0;
    if (SUCCEEDED(IPart_GetName(part, &nm)) && nm) {
        if (wcsistr_hit(nm, L"sidetone") || wcsistr_hit(nm, L"microphone") || wcsistr_hit(nm, L"mic")) {
            is_side = 1;
        }
        CoTaskMemFree(nm);
    }
    if (is_side) {
        IAudioMute *am = NULL;
        if (SUCCEEDED(IPart_Activate(part, CLSCTX_ALL, &G_IID_IAudioMute, (void **)&am)) && am) {
            if (SUCCEEDED(IAudioMute_SetMute(am, muted ? TRUE : FALSE, NULL))) (*touched)++;
            IAudioMute_Release(am);
        }
    }
    IPartsList *inc = NULL;
    if (SUCCEEDED(IPart_EnumPartsIncoming(part, &inc)) && inc) {
        UINT n = 0;
        IPartsList_GetCount(inc, &n);
        for (UINT i = 0; i < n; i++) {
            IPart *child = NULL;
            if (SUCCEEDED(IPartsList_GetPart(inc, i, &child)) && child) {
                mute_sidetone_part_walk(child, depth + 1, muted, touched);
                IPart_Release(child);
            }
        }
        IPartsList_Release(inc);
    }
}

int32_t giga_os_set_sidetone_muted_w(const wchar_t *ep_id, int32_t muted) {
    if (!ep_id || !ep_id[0]) return 0;
    HRESULT hr_com = CoInitializeEx(NULL, COINIT_MULTITHREADED);
    IMMDeviceEnumerator *en = NULL;
    int32_t touched = 0;
    if (SUCCEEDED(CoCreateInstance(&G_CLSID_MMDeviceEnumerator, NULL, CLSCTX_ALL, &G_IID_IMMDeviceEnumerator, (void **)&en)) && en) {
        IMMDevice *dev = NULL;
        if (SUCCEEDED(IMMDeviceEnumerator_GetDevice(en, ep_id, &dev)) && dev) {
            IDeviceTopology *topo = NULL;
            if (SUCCEEDED(IMMDevice_Activate(dev, &G_IID_IDeviceTopology, CLSCTX_ALL, NULL, (void **)&topo)) && topo) {
                IConnector *conn = NULL;
                if (SUCCEEDED(IDeviceTopology_GetConnector(topo, 0, &conn)) && conn) {
                    IConnector *peer = NULL;
                    if (SUCCEEDED(IConnector_GetConnectedTo(conn, &peer)) && peer) {
                        IPart *part = NULL;
                        if (SUCCEEDED(IConnector_QueryInterface(peer, &G_IID_IPart, (void **)&part)) && part) {
                            mute_sidetone_part_walk(part, 0, muted, &touched);
                            IPart_Release(part);
                        }
                        IConnector_Release(peer);
                    }
                    IConnector_Release(conn);
                }
                IDeviceTopology_Release(topo);
            }
            IMMDevice_Release(dev);
        }
        IMMDeviceEnumerator_Release(en);
    }
    if (SUCCEEDED(hr_com)) CoUninitialize();
    return touched > 0 ? 1 : 0;
}

// =========================================================================
// Media Foundation Compressed Audio Decoder (Lazy MFPlat/MFReadWrite load — zero startup DLL!)
// Returns number of interleaved stereo float32 samples written (frames * 2).
// =========================================================================
typedef HRESULT (STDAPICALLTYPE *PFN_MFStartup)(ULONG, DWORD);
typedef HRESULT (STDAPICALLTYPE *PFN_MFShutdown)(void);
typedef HRESULT (STDAPICALLTYPE *PFN_MFCreateMediaType)(IMFMediaType **);
typedef HRESULT (STDAPICALLTYPE *PFN_MFCreateSourceReaderFromURL)(LPCWSTR, IMFAttributes *, IMFSourceReader **);

int32_t giga_os_mf_decode_file(
    const uint8_t *path_utf8, uint64_t path_len,
    float *out_pcm, uint64_t max_floats, int32_t *out_sr
) {
    if (!path_utf8 || path_len == 0 || !out_pcm || max_floats < 4 || !out_sr) return 0;
    *out_sr = 48000;
    wchar_t wpath[1024];
    giga_utf8_to_wide(path_utf8, path_len, wpath, 1024);
    if (!wpath[0]) return 0;

    static HMODULE h_mfplat = NULL;
    static HMODULE h_mfrw = NULL;
    static PFN_MFStartup pMFStartup = NULL;
    static PFN_MFShutdown pMFShutdown = NULL;
    static PFN_MFCreateMediaType pMFCreateMediaType = NULL;
    static PFN_MFCreateSourceReaderFromURL pMFCreateSourceReaderFromURL = NULL;
    if (!pMFStartup) {
        h_mfplat = LoadLibraryW(L"MFPlat.dll");
        h_mfrw = LoadLibraryW(L"MFReadWrite.dll");
        if (h_mfplat) {
            pMFStartup = (PFN_MFStartup)GetProcAddress(h_mfplat, "MFStartup");
            pMFShutdown = (PFN_MFShutdown)GetProcAddress(h_mfplat, "MFShutdown");
            pMFCreateMediaType = (PFN_MFCreateMediaType)GetProcAddress(h_mfplat, "MFCreateMediaType");
        }
        if (h_mfrw) {
            pMFCreateSourceReaderFromURL = (PFN_MFCreateSourceReaderFromURL)GetProcAddress(h_mfrw, "MFCreateSourceReaderFromURL");
        }
    }
    if (!pMFStartup || !pMFShutdown || !pMFCreateMediaType || !pMFCreateSourceReaderFromURL) return 0;

    HRESULT hr_com = CoInitializeEx(NULL, COINIT_MULTITHREADED);
    HRESULT hr_mf = pMFStartup(MF_VERSION, MFSTARTUP_LITE);
    if (FAILED(hr_mf)) {
        if (SUCCEEDED(hr_com)) CoUninitialize();
        return 0;
    }

    IMFSourceReader *reader = NULL;
    uint64_t written = 0;

    if (SUCCEEDED(pMFCreateSourceReaderFromURL(wpath, NULL, &reader)) && reader) {
        IMFMediaType *req = NULL;
        if (SUCCEEDED(pMFCreateMediaType(&req)) && req) {
            IMFMediaType_SetGUID(req, &MF_MT_MAJOR_TYPE, &MFMediaType_Audio);
            IMFMediaType_SetGUID(req, &MF_MT_SUBTYPE, &MFAudioFormat_Float);
            IMFSourceReader_SetCurrentMediaType(reader, (DWORD)MF_SOURCE_READER_FIRST_AUDIO_STREAM, NULL, req);
            IMFMediaType_Release(req);
        }

        IMFMediaType *cur = NULL;
        UINT32 ch = 2, sr = 48000;
        if (SUCCEEDED(IMFSourceReader_GetCurrentMediaType(reader, (DWORD)MF_SOURCE_READER_FIRST_AUDIO_STREAM, &cur)) && cur) {
            IMFMediaType_GetUINT32(cur, &MF_MT_AUDIO_NUM_CHANNELS, &ch);
            IMFMediaType_GetUINT32(cur, &MF_MT_AUDIO_SAMPLES_PER_SECOND, &sr);
            IMFMediaType_Release(cur);
        }
        if (ch < 1) ch = 1;
        if (sr < 8000 || sr > 384000) sr = 48000;
        *out_sr = (int32_t)sr;

        while (written + 2 <= max_floats) {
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
                if (SUCCEEDED(IMFMediaBuffer_Lock(mb, &ptr, NULL, &cb)) && ptr && cb >= 4) {
                    const float *fp = (const float *)ptr;
                    uint64_t frames = (uint64_t)cb / (sizeof(float) * (uint64_t)ch);
                    for (uint64_t f = 0; f < frames && written + 2 <= max_floats; f++) {
                        float l = fp[f * ch];
                        float r = (ch == 1) ? l : fp[f * ch + 1];
                        out_pcm[written++] = l;
                        out_pcm[written++] = r;
                    }
                    IMFMediaBuffer_Unlock(mb);
                }
                IMFMediaBuffer_Release(mb);
            }
            IMFSample_Release(samp);
        }
        IMFSourceReader_Release(reader);
    }

    pMFShutdown();
    if (SUCCEEDED(hr_com)) CoUninitialize();
    return (int32_t)written;
}
