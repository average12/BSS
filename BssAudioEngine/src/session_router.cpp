#include "session_router.h"

#include <windows.h>
#include <mmdeviceapi.h>
#include <audiopolicy.h>
#include <devicetopology.h>
#include <endpointvolume.h>
#include <functiondiscoverykeys_devpkey.h>
#include <propsys.h>
#include <psapi.h>
#include <roapi.h>
#include <winstring.h>
#include <inspectable.h>
#include <wrl/client.h>

#include <algorithm>
#include <cwctype>
#include <cstring>

using Microsoft::WRL::ComPtr;

namespace bss {

namespace {

// Windows 11 (21H2 / 22H2 / 23H2 / 24H2 / 26100+) internal WinRT AudioPolicyConfig interface
// IID: ab3d4648-e242-459f-b02f-541c70306324
struct __declspec(uuid("ab3d4648-e242-459f-b02f-541c70306324"))
IAudioPolicyConfigFactoryWin11 : public IInspectable {
    virtual HRESULT STDMETHODCALLTYPE _slot6() = 0;
    virtual HRESULT STDMETHODCALLTYPE _slot7() = 0;
    virtual HRESULT STDMETHODCALLTYPE _slot8() = 0;
    virtual HRESULT STDMETHODCALLTYPE _slot9() = 0;
    virtual HRESULT STDMETHODCALLTYPE _slot10() = 0;
    virtual HRESULT STDMETHODCALLTYPE _slot11() = 0;
    virtual HRESULT STDMETHODCALLTYPE _slot12() = 0;
    virtual HRESULT STDMETHODCALLTYPE _slot13() = 0;
    virtual HRESULT STDMETHODCALLTYPE _slot14() = 0;
    virtual HRESULT STDMETHODCALLTYPE _slot15() = 0;
    virtual HRESULT STDMETHODCALLTYPE _slot16() = 0;
    virtual HRESULT STDMETHODCALLTYPE _slot17() = 0;
    virtual HRESULT STDMETHODCALLTYPE _slot18() = 0;
    virtual HRESULT STDMETHODCALLTYPE _slot19() = 0;
    virtual HRESULT STDMETHODCALLTYPE _slot20() = 0;
    virtual HRESULT STDMETHODCALLTYPE _slot21() = 0;
    virtual HRESULT STDMETHODCALLTYPE _slot22() = 0;
    virtual HRESULT STDMETHODCALLTYPE _slot23() = 0;
    virtual HRESULT STDMETHODCALLTYPE _slot24() = 0;
    virtual HRESULT STDMETHODCALLTYPE SetPersistedDefaultAudioEndpoint(
        DWORD processId, EDataFlow flow, ERole role, HSTRING deviceId) = 0;
    virtual HRESULT STDMETHODCALLTYPE GetPersistedDefaultAudioEndpoint(
        DWORD processId, EDataFlow flow, ERole role, HSTRING* deviceId) = 0;
    virtual HRESULT STDMETHODCALLTYPE ClearAllPersistedApplicationDefaultEndpoints() = 0;
};

// Windows 10 (1803+) internal WinRT AudioPolicyConfig interface fallback
// IID: 2a59116d-6c4f-45e0-a74f-707e3fef9258
struct __declspec(uuid("2a59116d-6c4f-45e0-a74f-707e3fef9258"))
IAudioPolicyConfigFactoryWin10 : public IInspectable {
    virtual HRESULT STDMETHODCALLTYPE _slot6() = 0;
    virtual HRESULT STDMETHODCALLTYPE _slot7() = 0;
    virtual HRESULT STDMETHODCALLTYPE _slot8() = 0;
    virtual HRESULT STDMETHODCALLTYPE _slot9() = 0;
    virtual HRESULT STDMETHODCALLTYPE _slot10() = 0;
    virtual HRESULT STDMETHODCALLTYPE _slot11() = 0;
    virtual HRESULT STDMETHODCALLTYPE _slot12() = 0;
    virtual HRESULT STDMETHODCALLTYPE _slot13() = 0;
    virtual HRESULT STDMETHODCALLTYPE _slot14() = 0;
    virtual HRESULT STDMETHODCALLTYPE _slot15() = 0;
    virtual HRESULT STDMETHODCALLTYPE _slot16() = 0;
    virtual HRESULT STDMETHODCALLTYPE _slot17() = 0;
    virtual HRESULT STDMETHODCALLTYPE _slot18() = 0;
    virtual HRESULT STDMETHODCALLTYPE _slot19() = 0;
    virtual HRESULT STDMETHODCALLTYPE _slot20() = 0;
    virtual HRESULT STDMETHODCALLTYPE _slot21() = 0;
    virtual HRESULT STDMETHODCALLTYPE _slot22() = 0;
    virtual HRESULT STDMETHODCALLTYPE _slot23() = 0;
    virtual HRESULT STDMETHODCALLTYPE _slot24() = 0;
    virtual HRESULT STDMETHODCALLTYPE SetPersistedDefaultAudioEndpoint(
        DWORD processId, EDataFlow flow, ERole role, HSTRING deviceId) = 0;
    virtual HRESULT STDMETHODCALLTYPE GetPersistedDefaultAudioEndpoint(
        DWORD processId, EDataFlow flow, ERole role, HSTRING* deviceId) = 0;
    virtual HRESULT STDMETHODCALLTYPE ClearAllPersistedApplicationDefaultEndpoints() = 0;
};

// Audio endpoint device interface prefix used by AudioPolicyConfig
static const wchar_t* kDevInterfaceRenderPrefix = L"\\\\?\\SWD#MMDEVAPI#";
static const wchar_t* kDevInterfaceRenderSuffix = L"#{e6327cad-dcec-4949-ae8a-991e976a79d2}";

std::wstring toLowerW(const std::wstring& s) {
    std::wstring out = s;
    std::transform(out.begin(), out.end(), out.begin(), [](wchar_t c) { return static_cast<wchar_t>(std::towlower(c)); });
    return out;
}

void copyWStr(wchar_t* dst, size_t maxLen, const std::wstring& src) {
    if (!dst || maxLen == 0) return;
    size_t n = std::min(src.size(), maxLen - 1);
    if (n > 0 && n < src.size() && src[n - 1] >= 0xD800 && src[n - 1] <= 0xDBFF) {
        --n;
    }
    if (n > 0) std::memcpy(dst, src.c_str(), n * sizeof(wchar_t));
    dst[n] = L'\0';
}

bool isLikelyVirtualDevice(const std::wstring& name) {
    const std::wstring low = toLowerW(name);
    static const wchar_t* kHints[] = {
        L"bss virtual", L"virtual", L"vb-audio", L"cable", L"voicemeeter", L"elgato",
        L"sonic studio", L"steam streaming", L"loopbe", L"sonar", L"wave link",
        L"blackhole", L"vac", L"nvidia virtual"
    };
    for (const wchar_t* h : kHints) {
        if (low.find(h) != std::wstring::npos) return true;
    }
    return false;
}

// IPolicyConfig (Win7/10/11) for clean endpoint renaming & interface branding
struct __declspec(uuid("f8679f50-850a-41cf-9c72-430f290290c8"))
IPolicyConfigBss : public IUnknown {
    virtual HRESULT STDMETHODCALLTYPE GetMixFormat(PCWSTR, WAVEFORMATEX**) = 0;
    virtual HRESULT STDMETHODCALLTYPE GetDeviceFormat(PCWSTR, INT, WAVEFORMATEX**) = 0;
    virtual HRESULT STDMETHODCALLTYPE ResetDeviceFormat(PCWSTR) = 0;
    virtual HRESULT STDMETHODCALLTYPE SetDeviceFormat(PCWSTR, WAVEFORMATEX*, WAVEFORMATEX*) = 0;
    virtual HRESULT STDMETHODCALLTYPE GetProcessingPeriod(PCWSTR, INT, PINT64, PINT64) = 0;
    virtual HRESULT STDMETHODCALLTYPE SetProcessingPeriod(PCWSTR, PINT64) = 0;
    virtual HRESULT STDMETHODCALLTYPE GetShareMode(PCWSTR, void*) = 0;
    virtual HRESULT STDMETHODCALLTYPE SetShareMode(PCWSTR, void*) = 0;
    virtual HRESULT STDMETHODCALLTYPE GetPropertyValue(PCWSTR, BOOL, const PROPERTYKEY&, PROPVARIANT*) = 0;
    virtual HRESULT STDMETHODCALLTYPE SetPropertyValue(PCWSTR, BOOL, const PROPERTYKEY&, PROPVARIANT*) = 0;
    virtual HRESULT STDMETHODCALLTYPE SetDefaultEndpoint(PCWSTR, ERole) = 0;
    virtual HRESULT STDMETHODCALLTYPE SetEndpointVisibility(PCWSTR, INT) = 0;
};
static const CLSID CLSID_PolicyConfigBss = { 0x870af99c, 0x171d, 0x4f9e, { 0xaf, 0x0d, 0xe6, 0x3d, 0xf4, 0x0c, 0x2b, 0xc9 } };
static const PROPERTYKEY kPkeyParentBusId = { { 0xb3f8fa53, 0x0004, 0x438e, { 0x90, 0x03, 0x51, 0xa4, 0x6e, 0x13, 0x9b, 0xfc } }, 2 };
static const PROPERTYKEY kPkeyInterfaceBrand = { { 0xb3f8fa53, 0x0004, 0x438e, { 0x90, 0x03, 0x51, 0xa4, 0x6e, 0x13, 0x9b, 0xfc } }, 6 };

bool resolveProcessInfo(uint32_t pid, std::wstring& outNameRaw, std::wstring& outExePath) {
    if (pid == 0) {
        outNameRaw = L"System";
        outExePath.clear();
        return true;
    }
    HANDLE hProc = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!hProc) return false;
    wchar_t pathBuf[MAX_PATH * 2]{};
    DWORD len = static_cast<DWORD>(std::size(pathBuf));
    bool ok = QueryFullProcessImageNameW(hProc, 0, pathBuf, &len) != 0;
    CloseHandle(hProc);
    if (!ok || len == 0) return false;

    outExePath.assign(pathBuf, len);
    const size_t slash = outExePath.find_last_of(L"\\/");
    outNameRaw = (slash != std::wstring::npos) ? outExePath.substr(slash + 1) : outExePath;
    return true;
}

// SEH-guarded WinRT policy invocation
HRESULT invokeSetPersistedWin11(IAudioPolicyConfigFactoryWin11* fac, DWORD pid, HSTRING hDev) {
    __try {
        HRESULT hr1 = fac->SetPersistedDefaultAudioEndpoint(pid, eRender, eConsole, hDev);
        HRESULT hr2 = fac->SetPersistedDefaultAudioEndpoint(pid, eRender, eMultimedia, hDev);
        return SUCCEEDED(hr1) ? hr1 : hr2;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return E_UNEXPECTED;
    }
}

HRESULT invokeSetPersistedWin10(IAudioPolicyConfigFactoryWin10* fac, DWORD pid, HSTRING hDev) {
    __try {
        HRESULT hr1 = fac->SetPersistedDefaultAudioEndpoint(pid, eRender, eConsole, hDev);
        HRESULT hr2 = fac->SetPersistedDefaultAudioEndpoint(pid, eRender, eMultimedia, hDev);
        return SUCCEEDED(hr1) ? hr1 : hr2;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return E_UNEXPECTED;
    }
}

HRESULT invokeGetPersistedWin11(IAudioPolicyConfigFactoryWin11* fac, DWORD pid, HSTRING* hDev) {
    __try {
        return fac->GetPersistedDefaultAudioEndpoint(pid, eRender, eConsole, hDev);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return E_UNEXPECTED;
    }
}

class DeviceNotifyClient final : public IMMNotificationClient {
public:
    DeviceNotifyClient(std::atomic<uint64_t>& seq, std::function<void()> onChange)
        : seq_(seq), onChange_(std::move(onChange)) {}
    ULONG STDMETHODCALLTYPE AddRef() override { return static_cast<ULONG>(ref_.fetch_add(1) + 1); }
    ULONG STDMETHODCALLTYPE Release() override {
        ULONG c = static_cast<ULONG>(ref_.fetch_sub(1) - 1);
        if (c == 0) delete this;
        return c;
    }
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppv) override {
        if (!ppv) return E_POINTER;
        if (riid == __uuidof(IUnknown) || riid == __uuidof(IMMNotificationClient)) {
            *ppv = static_cast<IMMNotificationClient*>(this);
            AddRef();
            return S_OK;
        }
        *ppv = nullptr;
        return E_NOINTERFACE;
    }
    HRESULT STDMETHODCALLTYPE OnDeviceStateChanged(LPCWSTR, DWORD) override {
        seq_.fetch_add(1, std::memory_order_release);
        if (onChange_) onChange_();
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE OnDeviceAdded(LPCWSTR) override {
        seq_.fetch_add(1, std::memory_order_release);
        if (onChange_) onChange_();
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE OnDeviceRemoved(LPCWSTR) override {
        seq_.fetch_add(1, std::memory_order_release);
        if (onChange_) onChange_();
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE OnDefaultDeviceChanged(EDataFlow, ERole, LPCWSTR) override {
        seq_.fetch_add(1, std::memory_order_release);
        if (onChange_) onChange_();
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE OnPropertyValueChanged(LPCWSTR, const PROPERTYKEY) override { return S_OK; }
private:
    std::atomic<uint64_t>& seq_;
    std::function<void()> onChange_;
    std::atomic<LONG> ref_{1};
};

class SessionNotifyClient final : public IAudioSessionNotification {
public:
    explicit SessionNotifyClient(std::function<void()> onCreated) : onCreated_(std::move(onCreated)) {}
    ULONG STDMETHODCALLTYPE AddRef() override { return static_cast<ULONG>(ref_.fetch_add(1) + 1); }
    ULONG STDMETHODCALLTYPE Release() override {
        ULONG c = static_cast<ULONG>(ref_.fetch_sub(1) - 1);
        if (c == 0) delete this;
        return c;
    }
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppv) override {
        if (!ppv) return E_POINTER;
        if (riid == __uuidof(IUnknown) || riid == __uuidof(IAudioSessionNotification)) {
            *ppv = static_cast<IAudioSessionNotification*>(this);
            AddRef();
            return S_OK;
        }
        *ppv = nullptr;
        return E_NOINTERFACE;
    }
    HRESULT STDMETHODCALLTYPE OnSessionCreated(IAudioSessionControl*) override {
        if (onCreated_) onCreated_();
        return S_OK;
    }
private:
    std::function<void()> onCreated_;
    std::atomic<LONG> ref_{1};
};

} // namespace

SessionRouter::SessionRouter() = default;

SessionRouter::~SessionRouter() {
    stopDeviceWatcher();
    restoreAllRoutedProcesses();
}

void SessionRouter::setWakeCallback(std::function<void()> cb) {
    std::lock_guard<std::mutex> lk(wakeCbMutex_);
    wakeCallback_ = std::move(cb);
}

void SessionRouter::notifyWake() {
    std::function<void()> cb;
    {
        std::lock_guard<std::mutex> lk(wakeCbMutex_);
        cb = wakeCallback_;
    }
    if (cb) cb();
}

void SessionRouter::clearSessionManagerCacheLocked() {
    for (auto& item : cachedSessionMgrs_) {
        auto* mgr = static_cast<IAudioSessionManager2*>(item.mgr);
        auto* notif = static_cast<IAudioSessionNotification*>(item.notifier);
        if (mgr && notif) {
            mgr->UnregisterSessionNotification(notif);
        }
        if (notif) notif->Release();
        if (mgr) mgr->Release();
    }
    cachedSessionMgrs_.clear();
    sessionCacheSeq_ = 0;
}

void SessionRouter::startDeviceWatcher() {
    std::lock_guard<std::mutex> lk(watcherMutex_);
    if (watcherEnum_) return;
    IMMDeviceEnumerator* en = nullptr;
    if (SUCCEEDED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, IID_PPV_ARGS(&en))) && en) {
        auto* client = new DeviceNotifyClient(deviceChangeSeq_, [this]() { notifyWake(); });
        if (SUCCEEDED(en->RegisterEndpointNotificationCallback(client))) {
            watcherEnum_ = en;
            watcherClient_ = client;
        } else {
            client->Release();
            en->Release();
        }
    }
}

void SessionRouter::stopDeviceWatcher() {
    {
        std::lock_guard<std::mutex> slk(sessionCacheMutex_);
        clearSessionManagerCacheLocked();
        pidInfoCache_.clear();
    }
    std::lock_guard<std::mutex> lk(watcherMutex_);
    auto* en = static_cast<IMMDeviceEnumerator*>(watcherEnum_);
    auto* client = static_cast<IMMNotificationClient*>(watcherClient_);
    if (en && client) {
        en->UnregisterEndpointNotificationCallback(client);
    }
    if (client) client->Release();
    if (en) en->Release();
    watcherEnum_ = nullptr;
    watcherClient_ = nullptr;
}

void SessionRouter::clearVolumeCache() {
    std::lock_guard<std::mutex> lk(volCacheMutex_);
    volCache_.clear();
    volCacheSeq_ = deviceChangeSeq_.load(std::memory_order_acquire);
}

std::vector<BssAudioDeviceInfo> SessionRouter::enumerateDevices() {
    std::vector<BssAudioDeviceInfo> result;
    struct ComScope {
        bool ok = false;
        ComScope() { ok = SUCCEEDED(CoInitializeEx(nullptr, COINIT_MULTITHREADED)); }
        ~ComScope() { if (ok) CoUninitialize(); }
    } comScope;

    ComPtr<IMMDeviceEnumerator> enumerator;
    if (SUCCEEDED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, IID_PPV_ARGS(&enumerator)))) {
        for (int flowIdx = 0; flowIdx <= 1; ++flowIdx) {
            const EDataFlow flow = (flowIdx == 0) ? eRender : eCapture;

            std::wstring defaultId;
            ComPtr<IMMDevice> defDev;
            if (SUCCEEDED(enumerator->GetDefaultAudioEndpoint(flow, eConsole, &defDev)) && defDev) {
                LPWSTR idStr = nullptr;
                if (SUCCEEDED(defDev->GetId(&idStr)) && idStr) {
                    defaultId = idStr;
                    CoTaskMemFree(idStr);
                }
            }

            ComPtr<IMMDeviceCollection> col;
            if (FAILED(enumerator->EnumAudioEndpoints(flow, DEVICE_STATE_ACTIVE, &col)) || !col) continue;

            UINT count = 0;
            col->GetCount(&count);
            for (UINT i = 0; i < count; ++i) {
                ComPtr<IMMDevice> dev;
                if (FAILED(col->Item(i, &dev)) || !dev) continue;

                LPWSTR idStr = nullptr;
                if (FAILED(dev->GetId(&idStr)) || !idStr) continue;
                std::wstring idW(idStr);
                CoTaskMemFree(idStr);

                std::wstring friendlyName = idW;
                std::wstring parentBusId;
                int32_t devSampleRate = 48000;
                int32_t devChannels = 2;
                ComPtr<IPropertyStore> props;
                if (SUCCEEDED(dev->OpenPropertyStore(STGM_READ, &props)) && props) {
                    PROPVARIANT pv;
                    PropVariantInit(&pv);
                    if (SUCCEEDED(props->GetValue(PKEY_Device_FriendlyName, &pv))) {
                        if (pv.vt == VT_LPWSTR && pv.pwszVal) {
                            friendlyName = pv.pwszVal;
                        }
                        PropVariantClear(&pv);
                    }
                    PropVariantInit(&pv);
                    if (SUCCEEDED(props->GetValue(kPkeyParentBusId, &pv))) {
                        if (pv.vt == VT_LPWSTR && pv.pwszVal) {
                            parentBusId = pv.pwszVal;
                        }
                        PropVariantClear(&pv);
                    }
                    // Read format directly from property store (avoids activating IAudioClient & loading heavy vendor APOs!)
                    static const PROPERTYKEY kPkeyDeviceFormat = {
                        { 0xf19f064d, 0x082c, 0x4e27, { 0xbc, 0x73, 0x68, 0x82, 0xa1, 0xbb, 0x8e, 0x4c } }, 0
                    };
                    PropVariantInit(&pv);
                    if (SUCCEEDED(props->GetValue(kPkeyDeviceFormat, &pv))) {
                        if (pv.vt == VT_BLOB && pv.blob.cbSize >= sizeof(WAVEFORMATEX) && pv.blob.pBlobData) {
                            const auto* wf = reinterpret_cast<const WAVEFORMATEX*>(pv.blob.pBlobData);
                            if (wf->nSamplesPerSec > 0) devSampleRate = static_cast<int32_t>(wf->nSamplesPerSec);
                            if (wf->nChannels > 0) devChannels = static_cast<int32_t>(wf->nChannels);
                        }
                        PropVariantClear(&pv);
                    }
                }

                BssAudioDeviceInfo info{};
                copyWStr(info.id, BSS_MAX_ID_STR, idW);
                copyWStr(info.name, BSS_MAX_STR, friendlyName);
                copyWStr(info.parentId, BSS_MAX_ID_STR, parentBusId);
                const std::wstring parentUp = [&]() {
                    std::wstring u = parentBusId;
                    for (auto& ch : u) ch = static_cast<wchar_t>(std::towupper(ch));
                    return u;
                }();
                const bool isBssUsbDev = parentUp.find(L"VID_1209&PID_B5") != std::wstring::npos ||
                                         parentUp.find(L"VID_1209&PID_B6") != std::wstring::npos;

                info.isCapture = (flow == eCapture) ? 1 : 0;
                info.isDefault = (idW == defaultId) ? 1 : 0;
                info.isVirtual = (isBssUsbDev || isLikelyVirtualDevice(friendlyName)) ? 1 : 0;
                info.sampleRate = devSampleRate;
                info.channels = devChannels;

                result.push_back(info);
            }
        }
    }

    return result;
}

std::vector<DiscoveredSession> SessionRouter::enumerateSessions(const std::wstring& silentSinkId, bool needUiMetadata) {
    std::vector<DiscoveredSession> result;
    struct ComScope {
        bool ok = false;
        ComScope() { ok = SUCCEEDED(CoInitializeEx(nullptr, COINIT_MULTITHREADED)); }
        ~ComScope() { if (ok) CoUninitialize(); }
    } comScope;

    const DWORD selfPid = GetCurrentProcessId();
    std::lock_guard<std::mutex> cacheLk(sessionCacheMutex_);

    // Rebuild cached IAudioSessionManager2 list ONLY when Windows audio topology changes
    // (eliminates 70+ CoCreateInstance/EnumAudioEndpoints/Activate COM RPCs per second!).
    const uint64_t curSeq = deviceChangeSeq_.load(std::memory_order_acquire);
    if (sessionCacheSeq_ != curSeq || sessionCacheSilentSink_ != silentSinkId || cachedSessionMgrs_.empty()) {
        clearSessionManagerCacheLocked();
        sessionCacheSeq_ = curSeq;
        sessionCacheSilentSink_ = silentSinkId;

        ComPtr<IMMDeviceEnumerator> enumerator;
        if (SUCCEEDED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, IID_PPV_ARGS(&enumerator)))) {
            ComPtr<IMMDeviceCollection> col;
            if (SUCCEEDED(enumerator->EnumAudioEndpoints(eRender, DEVICE_STATE_ACTIVE, &col)) && col) {
                UINT devCount = 0;
                col->GetCount(&devCount);
                for (UINT d = 0; d < devCount; ++d) {
                    ComPtr<IMMDevice> dev;
                    if (FAILED(col->Item(d, &dev)) || !dev) continue;

                    LPWSTR idStr = nullptr;
                    if (FAILED(dev->GetId(&idStr)) || !idStr) continue;
                    std::wstring endpointId(idStr);
                    CoTaskMemFree(idStr);

                    // Scan ALL active render endpoints (including legacy virtual cables if Windows fell back to one!)
                    // Our own BettterSoundSystem.exe render streams are already excluded via `pid == selfPid` below,
                    // so apps stranded on a dead cable (e.g. "CABLE Input (Legacy)") are still discovered & routed!
                    IAudioSessionManager2* mgr = nullptr;
                    if (FAILED(dev->Activate(__uuidof(IAudioSessionManager2), CLSCTX_ALL, nullptr, reinterpret_cast<void**>(&mgr))) || !mgr) {
                        continue;
                    }
                    // Register push notification so brand-new app audio sessions wake discovery instantaneously (<5ms)!
                    auto* notif = new SessionNotifyClient([this]() { notifyWake(); });
                    if (FAILED(mgr->RegisterSessionNotification(notif))) {
                        notif->Release();
                        notif = nullptr;
                    }
                    cachedSessionMgrs_.push_back({std::move(endpointId), mgr, notif});
                }
            }
        }
    }

    std::unordered_set<uint32_t> seenPids;

    for (const auto& entry : cachedSessionMgrs_) {
        auto* mgr = static_cast<IAudioSessionManager2*>(entry.mgr);
        if (!mgr) continue;

        ComPtr<IAudioSessionEnumerator> sessEnum;
        if (FAILED(mgr->GetSessionEnumerator(&sessEnum)) || !sessEnum) continue;

        int sessCount = 0;
        sessEnum->GetCount(&sessCount);
        for (int s = 0; s < sessCount; ++s) {
            ComPtr<IAudioSessionControl> ctrl;
            if (FAILED(sessEnum->GetSession(s, &ctrl)) || !ctrl) continue;

            AudioSessionState state = AudioSessionStateExpired;
            ctrl->GetState(&state);
            if (state == AudioSessionStateExpired) continue;

            ComPtr<IAudioSessionControl2> ctrl2;
            if (FAILED(ctrl.As(&ctrl2)) || !ctrl2) continue;

            DWORD pid = 0;
            ctrl2->GetProcessId(&pid);
            if (pid == selfPid) continue; // Never list our own mixer process as an input app!

            if (ctrl2->IsSystemSoundsSession() == S_OK) {
                pid = 0;
            }

            DiscoveredSession ds{};
            ds.pid = pid;
            ds.endpointId = entry.endpointId;
            ds.active = (state == AudioSessionStateActive);

            if (pid == 0) {
                seenPids.insert(0);
                ds.processNameRaw = L"System Sounds";
                ds.processName = L"system sounds";
                ds.displayName = L"System Sounds";
            } else {
                seenPids.insert(pid);
                auto pit = pidInfoCache_.find(pid);
                if (pit == pidInfoCache_.end()) {
                    CachedPidInfo info;
                    if (!resolveProcessInfo(pid, info.rawName, info.exePath)) {
                        continue;
                    }
                    info.lowerName = toLowerW(info.rawName);
                    info.displayName = info.rawName;
                    const auto dot = info.displayName.rfind(L'.');
                    if (dot != std::wstring::npos && dot > 0) {
                        info.displayName = info.displayName.substr(0, dot);
                    }
                    pit = pidInfoCache_.emplace(pid, std::move(info)).first;
                }
                ds.processNameRaw = pit->second.rawName;
                ds.processName = pit->second.lowerName;
                ds.displayName = pit->second.displayName;
                ds.exePath = pit->second.exePath;
                // Never list ANY BettterSoundSystem.exe instance (including a closing previous PID during
                // restart/upgrade!) as an input app — otherwise Catch-All System volume can overwrite our
                // shared per-exe Windows Volume Mixer level!
                if (ds.processName == L"betttersoundsystem.exe") {
                    continue;
                }
            }

            if (needUiMetadata) {
                ComPtr<ISimpleAudioVolume> vol;
                if (SUCCEEDED(ctrl.As(&vol)) && vol) {
                    float v = 1.0f;
                    BOOL m = FALSE;
                    if (SUCCEEDED(vol->GetMasterVolume(&v))) ds.volume = v;
                    if (SUCCEEDED(vol->GetMute(&m))) ds.muted = (m != FALSE);
                }
            }

            // Only query IAudioMeterInformation RPC on actually active sessions
            if (ds.active) {
                ComPtr<IAudioMeterInformation> meter;
                if (SUCCEEDED(ctrl.As(&meter)) && meter) {
                    float peak = 0.0f;
                    if (SUCCEEDED(meter->GetPeakValue(&peak))) ds.peakLevel = peak;
                }
            }

            result.push_back(std::move(ds));
        }
    }

    // Prune exited PIDs immediately so Windows PID reuse never misidentifies a newly launched app!
    for (auto it = pidInfoCache_.begin(); it != pidInfoCache_.end();) {
        if (seenPids.count(it->first) == 0) {
            it = pidInfoCache_.erase(it);
        } else {
            ++it;
        }
    }
    {
        std::lock_guard<std::mutex> vlk(volCacheMutex_);
        if (volCacheSeq_ != curSeq) {
            volCache_.clear();
            volCacheSeq_ = curSeq;
        } else {
            for (auto it = volCache_.begin(); it != volCache_.end();) {
                if (seenPids.count(it->first.pid) == 0) {
                    it = volCache_.erase(it);
                } else {
                    ++it;
                }
            }
        }
    }

    return result;
}

void SessionRouter::applySessionVolume(uint32_t pid, const std::wstring& endpointId, float volume, bool muted) {
    if (pid == GetCurrentProcessId()) return;
    if (pid != 0) {
        std::wstring rawName, exePath;
        if (resolveProcessInfo(pid, rawName, exePath) && toLowerW(rawName) == L"betttersoundsystem.exe") {
            return;
        }
    }
    volume = std::clamp(volume, 0.0f, 1.0f);

    // Fast cache check: skip expensive COM IAudioSessionManager2 activation if already applied!
    const uint64_t curSeq = deviceChangeSeq_.load(std::memory_order_acquire);
    const VolCacheKey key{ pid, toLowerW(endpointId) };
    {
        std::lock_guard<std::mutex> lk(volCacheMutex_);
        if (volCacheSeq_ != curSeq) {
            volCache_.clear();
            volCacheSeq_ = curSeq;
        } else {
            auto it = volCache_.find(key);
            if (it != volCache_.end() && std::fabs(it->second.vol - volume) < 0.004f && it->second.muted == muted) {
                return;
            }
        }
    }

    struct ComScope {
        bool ok = false;
        ComScope() { ok = SUCCEEDED(CoInitializeEx(nullptr, COINIT_MULTITHREADED)); }
        ~ComScope() { if (ok) CoUninitialize(); }
    } comScope;

    bool appliedOk = false;
    ComPtr<IMMDeviceEnumerator> enumerator;
    if (SUCCEEDED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, IID_PPV_ARGS(&enumerator)))) {
        ComPtr<IMMDevice> dev;
        HRESULT hr = endpointId.empty()
            ? enumerator->GetDefaultAudioEndpoint(eRender, eConsole, &dev)
            : enumerator->GetDevice(endpointId.c_str(), &dev);

        if (SUCCEEDED(hr) && dev) {
            ComPtr<IAudioSessionManager2> mgr;
            if (SUCCEEDED(dev->Activate(__uuidof(IAudioSessionManager2), CLSCTX_ALL, nullptr, reinterpret_cast<void**>(mgr.GetAddressOf()))) && mgr) {
                ComPtr<IAudioSessionEnumerator> sessEnum;
                if (SUCCEEDED(mgr->GetSessionEnumerator(&sessEnum)) && sessEnum) {
                    int count = 0;
                    sessEnum->GetCount(&count);
                    for (int i = 0; i < count; ++i) {
                        ComPtr<IAudioSessionControl> ctrl;
                        if (FAILED(sessEnum->GetSession(i, &ctrl)) || !ctrl) continue;
                        ComPtr<IAudioSessionControl2> ctrl2;
                        if (FAILED(ctrl.As(&ctrl2)) || !ctrl2) continue;

                        DWORD spid = 0;
                        ctrl2->GetProcessId(&spid);
                        if (ctrl2->IsSystemSoundsSession() == S_OK) spid = 0;
                        if (spid != pid) continue;

                        LPWSTR sid = nullptr;
                        if (SUCCEEDED(ctrl2->GetSessionIdentifier(&sid)) && sid) {
                            const bool isBss = toLowerW(sid).find(L"betttersoundsystem.exe") != std::wstring::npos;
                            CoTaskMemFree(sid);
                            if (isBss) continue;
                        }

                        ComPtr<ISimpleAudioVolume> sav;
                        if (SUCCEEDED(ctrl.As(&sav)) && sav) {
                            float curVol = -1.0f;
                            BOOL curMute = FALSE;
                            sav->GetMasterVolume(&curVol);
                            sav->GetMute(&curMute);
                            HRESULT hrV = S_OK, hrM = S_OK;
                            if (std::fabs(curVol - volume) > 0.005f) {
                                hrV = sav->SetMasterVolume(volume, nullptr);
                            }
                            if ((curMute != FALSE) != muted) {
                                hrM = sav->SetMute(muted ? TRUE : FALSE, nullptr);
                            }
                            if (SUCCEEDED(hrV) && SUCCEEDED(hrM)) {
                                appliedOk = true;
                            }
                        }
                    }
                }
            }
        }
    }

    if (appliedOk) {
        std::lock_guard<std::mutex> lk(volCacheMutex_);
        if (volCacheSeq_ != curSeq) {
            volCache_.clear();
            volCacheSeq_ = curSeq;
        }
        if (volCache_.size() > 128) volCache_.clear();
        volCache_[key] = { volume, muted };
    }
}

bool SessionRouter::setPersistedEndpointInternal(uint32_t pid, const std::wstring& endpointId) {
    if (pid == 0) return false;
    HRESULT hrRo = RoInitialize(RO_INIT_MULTITHREADED);
    if (hrRo == RPC_E_CHANGED_MODE) {
        hrRo = RoInitialize(RO_INIT_SINGLETHREADED);
    }
    const bool roInit = SUCCEEDED(hrRo);

    HSTRING hClass = nullptr;
    const wchar_t* className = L"Windows.Media.Internal.AudioPolicyConfig";
    HRESULT hr = WindowsCreateString(className, static_cast<UINT32>(wcslen(className)), &hClass);
    if (FAILED(hr) || !hClass) {
        if (hClass) WindowsDeleteString(hClass);
        if (roInit) RoUninitialize();
        return false;
    }

    HSTRING hDev = nullptr;
    if (!endpointId.empty()) {
        std::wstring fullDevId = std::wstring(kDevInterfaceRenderPrefix) + endpointId + kDevInterfaceRenderSuffix;
        if (fullDevId.size() > static_cast<size_t>(UINT32_MAX)) {
            WindowsDeleteString(hClass);
            if (roInit) RoUninitialize();
            return false;
        }
        hr = WindowsCreateString(fullDevId.c_str(), static_cast<UINT32>(fullDevId.size()), &hDev);
        if (FAILED(hr) || !hDev) {
            if (hDev) WindowsDeleteString(hDev);
            WindowsDeleteString(hClass);
            if (roInit) RoUninitialize();
            return false;
        }
    }

    bool success = false;

    ComPtr<IAudioPolicyConfigFactoryWin11> fac11;
    if (SUCCEEDED(RoGetActivationFactory(hClass, __uuidof(IAudioPolicyConfigFactoryWin11), reinterpret_cast<void**>(fac11.GetAddressOf()))) && fac11) {
        hr = invokeSetPersistedWin11(fac11.Get(), pid, hDev);
        success = SUCCEEDED(hr);
    } else {
        ComPtr<IAudioPolicyConfigFactoryWin10> fac10;
        if (SUCCEEDED(RoGetActivationFactory(hClass, __uuidof(IAudioPolicyConfigFactoryWin10), reinterpret_cast<void**>(fac10.GetAddressOf()))) && fac10) {
            hr = invokeSetPersistedWin10(fac10.Get(), pid, hDev);
            success = SUCCEEDED(hr);
        }
    }

    if (hDev) WindowsDeleteString(hDev);
    if (hClass) WindowsDeleteString(hClass);
    if (roInit) RoUninitialize();
    return success;
}

bool SessionRouter::routeProcessToEndpoint(uint32_t pid, const std::wstring& endpointId) {
    const bool ok = setPersistedEndpointInternal(pid, endpointId);
    if (ok) {
        std::lock_guard<std::mutex> lk(routedMutex_);
        if (endpointId.empty()) {
            routedPids_.erase(pid);
        } else {
            routedPids_.insert(pid);
        }
    }
    return ok;
}

void SessionRouter::restoreAllRoutedProcesses() {
    std::unordered_set<uint32_t> copy;
    {
        std::lock_guard<std::mutex> lk(routedMutex_);
        copy.swap(routedPids_);
    }
    for (uint32_t pid : copy) {
        setPersistedEndpointInternal(pid, L"");
    }
}

bool SessionRouter::testPolicyConfigAvailable() {
    HRESULT hrRo = RoInitialize(RO_INIT_MULTITHREADED);
    if (hrRo == RPC_E_CHANGED_MODE) {
        hrRo = RoInitialize(RO_INIT_SINGLETHREADED);
    }
    const bool roInit = SUCCEEDED(hrRo);

    HSTRING hClass = nullptr;
    const wchar_t* className = L"Windows.Media.Internal.AudioPolicyConfig";
    HRESULT hr = WindowsCreateString(className, static_cast<UINT32>(wcslen(className)), &hClass);
    bool available = false;

    if (SUCCEEDED(hr) && hClass) {
        ComPtr<IAudioPolicyConfigFactoryWin11> fac11;
        if (SUCCEEDED(RoGetActivationFactory(hClass, __uuidof(IAudioPolicyConfigFactoryWin11), reinterpret_cast<void**>(fac11.GetAddressOf()))) && fac11) {
            // Activation factory QI for Win11 AudioPolicyConfig IID succeeded -> per-app routing supported!
            // (Avoid calling GetPersistedDefaultAudioEndpoint on selfPid here since a fresh process with no
            // audio session returns E_INVALIDARG on Win11!)
            available = true;
        } else {
            ComPtr<IAudioPolicyConfigFactoryWin10> fac10;
            if (SUCCEEDED(RoGetActivationFactory(hClass, __uuidof(IAudioPolicyConfigFactoryWin10), reinterpret_cast<void**>(fac10.GetAddressOf()))) && fac10) {
                available = true;
            }
        }
        WindowsDeleteString(hClass);
    }

    if (roInit) RoUninitialize();
    return available;
}

bool SessionRouter::renameAudioEndpoint(const std::wstring& deviceId, const std::wstring& newDesc, const std::wstring& newInterfaceName) {
    if (deviceId.empty()) return false;
    struct ComScope {
        bool ok = false;
        ComScope() { ok = SUCCEEDED(CoInitializeEx(nullptr, COINIT_MULTITHREADED)); }
        ~ComScope() { if (ok) CoUninitialize(); }
    } comScope;

    bool ok = false;
    ComPtr<IPolicyConfigBss> pc;
    if (SUCCEEDED(CoCreateInstance(CLSID_PolicyConfigBss, nullptr, CLSCTX_ALL, IID_PPV_ARGS(&pc))) && pc) {
        if (!newDesc.empty()) {
            PROPVARIANT pv;
            PropVariantInit(&pv);
            pv.vt = VT_LPWSTR;
            pv.pwszVal = const_cast<LPWSTR>(newDesc.c_str());
            if (SUCCEEDED(pc->SetPropertyValue(deviceId.c_str(), FALSE, PKEY_Device_DeviceDesc, &pv))) {
                ok = true;
            }
        }
        if (!newInterfaceName.empty()) {
            PROPVARIANT pv;
            PropVariantInit(&pv);
            pv.vt = VT_LPWSTR;
            pv.pwszVal = const_cast<LPWSTR>(newInterfaceName.c_str());
            if (SUCCEEDED(pc->SetPropertyValue(deviceId.c_str(), FALSE, kPkeyInterfaceBrand, &pv))) {
                ok = true;
            }
        }
    }

    return ok;
}

bool SessionRouter::ensureEndpointUnmutedFullVolume(const std::wstring& deviceId) {
    if (deviceId.empty()) return false;
    struct ComScope {
        bool ok = false;
        ComScope() { ok = SUCCEEDED(CoInitializeEx(nullptr, COINIT_MULTITHREADED)); }
        ~ComScope() { if (ok) CoUninitialize(); }
    } comScope;

    ComPtr<IMMDeviceEnumerator> en;
    if (FAILED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, IID_PPV_ARGS(&en))) || !en) {
        return false;
    }
    ComPtr<IMMDevice> dev;
    if (FAILED(en->GetDevice(deviceId.c_str(), &dev)) || !dev) {
        return false;
    }
    ComPtr<IAudioEndpointVolume> epVol;
    if (FAILED(dev->Activate(__uuidof(IAudioEndpointVolume), CLSCTX_ALL, nullptr, (void**)&epVol)) || !epVol) {
        return false;
    }

    BOOL muted = FALSE;
    if (FAILED(epVol->GetMute(&muted)) || muted) {
        epVol->SetMute(FALSE, nullptr);
    }
    float vol = 0.0f;
    if (FAILED(epVol->GetMasterVolumeLevelScalar(&vol)) || vol < 0.99f) {
        epVol->SetMasterVolumeLevelScalar(1.0f, nullptr);
    }
    return true;
}

namespace {

bool isKsBaseGuid(const GUID& g) {
    static constexpr uint8_t kD4[8] = { 0xB9, 0x17, 0x00, 0xA0, 0xC9, 0x22, 0x31, 0x96 };
    return g.Data2 == 0xF70F && g.Data3 == 0x11D0 && std::memcmp(g.Data4, kD4, 8) == 0;
}

bool isPcAudioStreamSubtype(const GUID& g) {
    // KSCATEGORY_AUDIO {6994AD04-93EF-11D0-A3CC-00A0C9223196}
    static constexpr GUID kKsCatAudio = { 0x6994AD04, 0x93EF, 0x11D0, { 0xA3, 0xCC, 0x00, 0xA0, 0xC9, 0x22, 0x31, 0x96 } };
    // KSNODETYPE_AUDIO_ENGINE {35CAF6E4-F3B3-4168-BB4B-55E77A461C7E}
    static constexpr GUID kKsAudioEngine = { 0x35CAF6E4, 0xF3B3, 0x4168, { 0xBB, 0x4B, 0x55, 0xE7, 0x7A, 0x46, 0x1C, 0x7E } };
    if (IsEqualGUID(g, kKsCatAudio) || IsEqualGUID(g, kKsAudioEngine)) return true;
    // KSNODETYPE_LEGACY_AUDIO_CONNECTOR (0xDFF21FE4)
    if (isKsBaseGuid(g) && g.Data1 == 0xDFF21FE4u) return true;
    return false;
}

bool isMicSidetoneSubtype(const GUID& g) {
    if (!isKsBaseGuid(g)) return false;
    // KSNODETYPE_MICROPHONE (0xDFF21BE1) .. KSNODETYPE_PROCESSING_MICROPHONE_ARRAY (0xDFF21BE6) & KSNODETYPE_HEADSET (0xDFF21DF2)
    return (g.Data1 >= 0xDFF21BE1u && g.Data1 <= 0xDFF21BE6u) || g.Data1 == 0xDFF21DF2u;
}

bool isMicSidetoneName(const std::wstring& lowerName) {
    return lowerName.find(L"microphone") != std::wstring::npos ||
           lowerName.find(L"sidetone") != std::wstring::npos ||
           lowerName.find(L"mic monitoring") != std::wstring::npos ||
           lowerName == L"mic" ||
           lowerName.find(L"mic ") == 0 ||
           lowerName.find(L" mic") != std::wstring::npos;
}

struct SidetoneControls {
    std::vector<ComPtr<IAudioMute>> mutes;
    std::vector<ComPtr<IAudioVolumeLevel>> volumes;
};

struct TopoFlags {
    bool reachesMic = false;
    bool reachesPc = false;
};

TopoFlags analyzeTopologyNode(
    IPart* part,
    std::unordered_map<UINT, TopoFlags>& memo,
    std::unordered_set<UINT>& activeStack,
    std::vector<std::pair<UINT, ComPtr<IPart>>>& allParts) {
    if (!part) return {};
    UINT lid = 0;
    if (FAILED(part->GetLocalId(&lid))) return {};
    auto mit = memo.find(lid);
    if (mit != memo.end()) return mit->second;
    if (!activeStack.insert(lid).second) return {};

    TopoFlags flags{};
    PartType ptype = Connector;
    part->GetPartType(&ptype);
    GUID subtype{};
    part->GetSubType(&subtype);

    std::wstring lowerName;
    LPWSTR rawName = nullptr;
    if (SUCCEEDED(part->GetName(&rawName)) && rawName) {
        lowerName = rawName;
        CoTaskMemFree(rawName);
        std::transform(lowerName.begin(), lowerName.end(), lowerName.begin(),
            [](wchar_t c) { return static_cast<wchar_t>(std::towlower(c)); });
    }

    if (ptype == Connector) {
        // Software_IO connectors are ALWAYS the PC WASAPI playback stream pin — NEVER a physical mic capsule,
        // even if the device's friendly name contains "Mic" or "Microphone"!
        ComPtr<IConnector> conn;
        ConnectorType ctype = Unknown_Connector;
        if (SUCCEEDED(part->QueryInterface(IID_PPV_ARGS(&conn))) && conn) {
            conn->GetType(&ctype);
        }
        if (ctype == Software_IO || isPcAudioStreamSubtype(subtype)) {
            flags.reachesPc = true;
        } else if (isMicSidetoneSubtype(subtype) || isMicSidetoneName(lowerName)) {
            flags.reachesMic = true;
        }
    }

    ComPtr<IPartsList> inc;
    bool hasIncoming = false;
    if (SUCCEEDED(part->EnumPartsIncoming(&inc)) && inc) {
        UINT cnt = 0;
        if (SUCCEEDED(inc->GetCount(&cnt)) && cnt > 0) {
            hasIncoming = true;
            for (UINT i = 0; i < cnt; ++i) {
                ComPtr<IPart> child;
                if (SUCCEEDED(inc->GetPart(i, &child)) && child) {
                    TopoFlags cf = analyzeTopologyNode(child.Get(), memo, activeStack, allParts);
                    flags.reachesMic = flags.reachesMic || cf.reachesMic;
                    flags.reachesPc = flags.reachesPc || cf.reachesPc;
                }
            }
        }
    }

    // Any leaf connector that isn't explicitly a mic/sidetone leaf is treated conservatively as PC stream
    // so we NEVER accidentally mute the main playback signal path!
    if (ptype == Connector && !hasIncoming && !flags.reachesMic) {
        flags.reachesPc = true;
    }

    activeStack.erase(lid);
    memo[lid] = flags;
    allParts.emplace_back(lid, ComPtr<IPart>(part));
    return flags;
}

bool collectHardwareSidetoneControls(const std::wstring& deviceId, SidetoneControls& out) {
    if (deviceId.empty()) return false;
    ComPtr<IMMDeviceEnumerator> en;
    if (FAILED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, IID_PPV_ARGS(&en))) || !en) {
        return false;
    }
    ComPtr<IMMDevice> dev;
    if (FAILED(en->GetDevice(deviceId.c_str(), &dev)) || !dev) {
        return false;
    }
    ComPtr<IDeviceTopology> topo;
    if (FAILED(dev->Activate(__uuidof(IDeviceTopology), CLSCTX_ALL, nullptr, (void**)&topo)) || !topo) {
        return false;
    }
    ComPtr<IConnector> conn;
    if (FAILED(topo->GetConnector(0, &conn)) || !conn) {
        return false;
    }
    ComPtr<IConnector> peer;
    if (FAILED(conn->GetConnectedTo(&peer)) || !peer) {
        return false;
    }
    ComPtr<IPart> rootPart;
    if (FAILED(peer.As(&rootPart)) || !rootPart) {
        return false;
    }

    std::unordered_map<UINT, TopoFlags> memo;
    std::unordered_set<UINT> activeStack;
    std::vector<std::pair<UINT, ComPtr<IPart>>> allParts;
    const TopoFlags rootFlags = analyzeTopologyNode(rootPart.Get(), memo, activeStack, allParts);

    // Require BOTH a PC playback stream branch AND a separate physical mic branch on this endpoint
    // before touching any control — guarantees master headphone playback can NEVER be muted!
    if (!rootFlags.reachesPc || !rootFlags.reachesMic) {
        return false;
    }

    // Strictly collect ONLY controls on pure hardware microphone sidetone branches
    // (reachesMic == true AND reachesPc == false) — NEVER touches master playback volume/mute!
    for (const auto& [lid, part] : allParts) {
        const auto it = memo.find(lid);
        if (it == memo.end() || !it->second.reachesMic || it->second.reachesPc) continue;

        ComPtr<IAudioMute> am;
        if (SUCCEEDED(part->Activate(CLSCTX_ALL, __uuidof(IAudioMute), (void**)&am)) && am) {
            out.mutes.push_back(std::move(am));
        }
        ComPtr<IAudioVolumeLevel> av;
        if (SUCCEEDED(part->Activate(CLSCTX_ALL, __uuidof(IAudioVolumeLevel), (void**)&av)) && av) {
            out.volumes.push_back(std::move(av));
        }
    }
    return !out.mutes.empty() || !out.volumes.empty();
}

} // namespace

int32_t SessionRouter::getHardwareSidetoneState(const std::wstring& deviceId) {
    if (deviceId.empty()) return -1;
    struct ComScope {
        bool ok = false;
        ComScope() { ok = SUCCEEDED(CoInitializeEx(nullptr, COINIT_MULTITHREADED)); }
        ~ComScope() { if (ok) CoUninitialize(); }
    } comScope;

    SidetoneControls ctrls;
    if (!collectHardwareSidetoneControls(deviceId, ctrls)) {
        return -1;
    }

    if (!ctrls.mutes.empty()) {
        for (const auto& am : ctrls.mutes) {
            BOOL isMuted = FALSE;
            if (SUCCEEDED(am->GetMute(&isMuted)) && !isMuted) {
                return 0; // Active / unmuted
            }
        }
        return 1; // Muted
    }

    if (!ctrls.volumes.empty()) {
        for (const auto& av : ctrls.volumes) {
            UINT chs = 0;
            if (SUCCEEDED(av->GetChannelCount(&chs))) {
                for (UINT c = 0; c < chs; ++c) {
                    float minDb = -96.0f, maxDb = 0.0f, step = 1.0f, curDb = 0.0f;
                    if (SUCCEEDED(av->GetLevelRange(c, &minDb, &maxDb, &step)) &&
                        SUCCEEDED(av->GetLevel(c, &curDb))) {
                        if (curDb > minDb + 1.0f) {
                            return 0; // Active
                        }
                    }
                }
            }
        }
        return 1; // Minimized / muted
    }
    return -1;
}

bool SessionRouter::setHardwareSidetoneMuted(const std::wstring& deviceId, bool muted) {
    if (deviceId.empty()) return false;
    struct ComScope {
        bool ok = false;
        ComScope() { ok = SUCCEEDED(CoInitializeEx(nullptr, COINIT_MULTITHREADED)); }
        ~ComScope() { if (ok) CoUninitialize(); }
    } comScope;

    SidetoneControls ctrls;
    if (!collectHardwareSidetoneControls(deviceId, ctrls)) {
        return false;
    }

    bool changed = false;
    if (!ctrls.mutes.empty()) {
        for (const auto& am : ctrls.mutes) {
            if (SUCCEEDED(am->SetMute(muted ? TRUE : FALSE, nullptr))) {
                changed = true;
            }
        }
        return changed;
    }

    // Fallback for USB mics that only expose a sidetone volume node (no mute node)
    for (const auto& av : ctrls.volumes) {
        UINT chs = 0;
        if (SUCCEEDED(av->GetChannelCount(&chs))) {
            for (UINT c = 0; c < chs; ++c) {
                float minDb = -96.0f, maxDb = 0.0f, step = 1.0f;
                if (SUCCEEDED(av->GetLevelRange(c, &minDb, &maxDb, &step))) {
                    const float targetDb = muted ? minDb : std::clamp(0.0f, minDb, maxDb);
                    if (SUCCEEDED(av->SetLevel(c, targetDb, nullptr))) {
                        changed = true;
                    }
                }
            }
        }
    }
    return changed;
}

std::wstring SessionRouter::getDefaultCaptureEndpointId() {
    struct ComScope {
        bool ok = false;
        ComScope() { ok = SUCCEEDED(CoInitializeEx(nullptr, COINIT_MULTITHREADED)); }
        ~ComScope() { if (ok) CoUninitialize(); }
    } comScope;
    std::wstring res;

    ComPtr<IMMDeviceEnumerator> en;
    if (SUCCEEDED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, IID_PPV_ARGS(&en))) && en) {
        ComPtr<IMMDevice> defDev;
        if (SUCCEEDED(en->GetDefaultAudioEndpoint(eCapture, eConsole, &defDev)) && defDev) {
            LPWSTR id = nullptr;
            if (SUCCEEDED(defDev->GetId(&id)) && id) {
                res = id;
                CoTaskMemFree(id);
            }
        }
    }
    return res;
}

bool SessionRouter::setDefaultCaptureEndpoint(const std::wstring& deviceId) {
    if (deviceId.empty()) return false;
    struct ComScope {
        bool ok = false;
        ComScope() { ok = SUCCEEDED(CoInitializeEx(nullptr, COINIT_MULTITHREADED)); }
        ~ComScope() { if (ok) CoUninitialize(); }
    } comScope;
    bool ok = false;

    ComPtr<IPolicyConfigBss> pc;
    if (SUCCEEDED(CoCreateInstance(CLSID_PolicyConfigBss, nullptr, CLSCTX_ALL, IID_PPV_ARGS(&pc))) && pc) {
        HRESULT hr1 = pc->SetDefaultEndpoint(deviceId.c_str(), eConsole);
        HRESULT hr2 = pc->SetDefaultEndpoint(deviceId.c_str(), eMultimedia);
        HRESULT hr3 = pc->SetDefaultEndpoint(deviceId.c_str(), eCommunications);
        ok = SUCCEEDED(hr1) || SUCCEEDED(hr2) || SUCCEEDED(hr3);
    }
    return ok;
}

std::wstring SessionRouter::getDefaultRenderEndpointId() {
    struct ComScope {
        bool ok = false;
        ComScope() { ok = SUCCEEDED(CoInitializeEx(nullptr, COINIT_MULTITHREADED)); }
        ~ComScope() { if (ok) CoUninitialize(); }
    } comScope;
    std::wstring res;

    ComPtr<IMMDeviceEnumerator> en;
    if (SUCCEEDED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, IID_PPV_ARGS(&en))) && en) {
        ComPtr<IMMDevice> defDev;
        if (SUCCEEDED(en->GetDefaultAudioEndpoint(eRender, eConsole, &defDev)) && defDev) {
            LPWSTR id = nullptr;
            if (SUCCEEDED(defDev->GetId(&id)) && id) {
                res = id;
                CoTaskMemFree(id);
            }
        }
    }
    return res;
}

bool SessionRouter::setDefaultRenderEndpoint(const std::wstring& deviceId) {
    if (deviceId.empty()) return false;
    struct ComScope {
        bool ok = false;
        ComScope() { ok = SUCCEEDED(CoInitializeEx(nullptr, COINIT_MULTITHREADED)); }
        ~ComScope() { if (ok) CoUninitialize(); }
    } comScope;
    bool ok = false;

    ComPtr<IPolicyConfigBss> pc;
    if (SUCCEEDED(CoCreateInstance(CLSID_PolicyConfigBss, nullptr, CLSCTX_ALL, IID_PPV_ARGS(&pc))) && pc) {
        HRESULT hr1 = pc->SetDefaultEndpoint(deviceId.c_str(), eConsole);
        HRESULT hr2 = pc->SetDefaultEndpoint(deviceId.c_str(), eMultimedia);
        HRESULT hr3 = pc->SetDefaultEndpoint(deviceId.c_str(), eCommunications);
        ok = SUCCEEDED(hr1) || SUCCEEDED(hr2) || SUCCEEDED(hr3);
    }
    return ok;
}

} // namespace bss
