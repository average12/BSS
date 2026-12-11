#include "vst3_host.h"

#include <windows.h>
#include <ole2.h>
#include <filesystem>
#include <algorithm>
#include <cstring>
#include <cstdio>
#include <vector>

namespace fs = std::filesystem;

namespace bss {

// Minimal binary-compatible Steinberg VST3 ABI interfaces (Windows COM/x64 ABI).
// Avoids external multi-megabyte SDK downloads while keeping binary compatibility with standard VST3 plugins.
namespace vst3abi {

using int8 = int8_t;
using uint8 = uint8_t;
using int16 = int16_t;
using uint16 = uint16_t;
using int32 = int32_t;
using uint32 = uint32_t;
using int64 = int64_t;
using uint64 = uint64_t;
using TResult = int32;
using TBool = uint8;
using TUID = char[16];
using FIDString = const char*;

constexpr TResult kResultOk = 0;
constexpr TResult kResultTrue = 0;
constexpr TResult kResultFalse = 1;
constexpr TResult kNoInterface = static_cast<TResult>(0x80004002);
constexpr TResult kNotImplemented = static_cast<TResult>(0x80004001);

#define VST3_DECLARE_UID(name, l1, l2, l3, l4) \
    static constexpr uint8 name[16] = { \
        static_cast<uint8>((l1) & 0xFF), static_cast<uint8>(((l1) >> 8) & 0xFF), static_cast<uint8>(((l1) >> 16) & 0xFF), static_cast<uint8>(((l1) >> 24) & 0xFF), \
        static_cast<uint8>(((l2) >> 16) & 0xFF), static_cast<uint8>(((l2) >> 24) & 0xFF), static_cast<uint8>((l2) & 0xFF), static_cast<uint8>(((l2) >> 8) & 0xFF), \
        static_cast<uint8>(((l3) >> 24) & 0xFF), static_cast<uint8>(((l3) >> 16) & 0xFF), static_cast<uint8>(((l3) >> 8) & 0xFF), static_cast<uint8>((l3) & 0xFF), \
        static_cast<uint8>(((l4) >> 24) & 0xFF), static_cast<uint8>(((l4) >> 16) & 0xFF), static_cast<uint8>(((l4) >> 8) & 0xFF), static_cast<uint8>((l4) & 0xFF) \
    }

// Official Windows COM-order VST3 IIDs (Steinberg SMTG_OS_WINDOWS)
VST3_DECLARE_UID(kFUnknownIID,        0x00000000, 0x00000000, 0xC0000000, 0x00000046);
VST3_DECLARE_UID(kIPluginFactoryIID,  0x7A4D811C, 0x52114A1F, 0xAED9D2EE, 0x0B43BF9F);
VST3_DECLARE_UID(kIPluginFactory2IID, 0x0007B650, 0xF24B4C0B, 0xA464EDB9, 0xF00B2ABB);
VST3_DECLARE_UID(kIPluginBaseIID,     0x22888DDB, 0x156E45AE, 0x8358B348, 0x08190625);
VST3_DECLARE_UID(kIComponentIID,      0xE831FF31, 0xF2D54301, 0x928EBBEE, 0x25697802);
VST3_DECLARE_UID(kIAudioProcessorIID, 0x42043F99, 0xB7DA453C, 0xA569E79D, 0x9AAEC33D);
VST3_DECLARE_UID(kIEditControllerIID, 0xDCD7BBE3, 0x7742448D, 0xA874AACC, 0x979C759E);
VST3_DECLARE_UID(kIPlugViewIID,       0x5BC32507, 0xD06049EA, 0xA6151B52, 0x2B755B29);
VST3_DECLARE_UID(kIPlugFrameIID,      0x367FAF01, 0xAFA94693, 0x8D4DA2A0, 0xED0882A3);
VST3_DECLARE_UID(kIHostAppIID,        0x58E595CC, 0xDB2D4969, 0x8B6AAF8C, 0x36A664E5);

struct FUnknown {
    virtual TResult __stdcall queryInterface(const TUID _iid, void** obj) = 0;
    virtual uint32 __stdcall addRef() = 0;
    virtual uint32 __stdcall release() = 0;
};

struct PFactoryInfo {
    char vendor[64];
    char url[256];
    char email[128];
    int32 flags;
};

struct PClassInfo {
    TUID cid;
    int32 cardinality;
    char category[32];
    char name[64];
};

struct PClassInfo2 {
    TUID cid;
    int32 cardinality;
    char category[32];
    char name[64];
    uint32 classFlags;
    char subCategories[128];
    char vendor[64];
    char version[64];
    char sdkVersion[64];
};

struct IPluginFactory : public FUnknown {
    virtual TResult __stdcall getFactoryInfo(PFactoryInfo* info) = 0;
    virtual int32 __stdcall countClasses() = 0;
    virtual TResult __stdcall getClassInfo(int32 index, PClassInfo* info) = 0;
    virtual TResult __stdcall createInstance(FIDString cid, FIDString _iid, void** obj) = 0;
};

struct IPluginFactory2 : public IPluginFactory {
    virtual TResult __stdcall getClassInfo2(int32 index, PClassInfo2* info) = 0;
};

struct IPluginBase : public FUnknown {
    virtual TResult __stdcall initialize(FUnknown* context) = 0;
    virtual TResult __stdcall terminate() = 0;
};

struct BusInfo {
    int32 mediaType; // 0 = Audio, 1 = Event
    int32 direction; // 0 = Input, 1 = Output
    int32 channelCount;
    char16_t name[128];
    int32 busType;   // 0 = Main, 1 = Aux
    uint32 flags;
};

struct IComponent : public IPluginBase {
    virtual TResult __stdcall getControllerClassId(TUID classId) = 0;
    virtual TResult __stdcall setIoMode(int32 mode) = 0;
    virtual int32 __stdcall getBusCount(int32 type, int32 dir) = 0;
    virtual TResult __stdcall getBusInfo(int32 type, int32 dir, int32 index, BusInfo& bus) = 0;
    virtual TResult __stdcall getRoutingInfo(void* inInfo, void* outInfo) = 0;
    virtual TResult __stdcall activateBus(int32 type, int32 dir, int32 index, TBool state) = 0;
    virtual TResult __stdcall setActive(TBool state) = 0;
    virtual TResult __stdcall setState(void* state) = 0;
    virtual TResult __stdcall getState(void* state) = 0;
};

struct ProcessSetup {
    int32 processMode;       // 0 = Realtime
    int32 symbolicSampleSize;// 0 = 32-bit float
    int32 maxSamplesPerBlock;
    double sampleRate;
};

struct AudioBusBuffers {
    int32 numChannels;
    uint64 silenceFlags;
    union {
        float** channelBuffers32;
        double** channelBuffers64;
    };
};

struct ProcessData {
    int32 processMode;
    int32 symbolicSampleSize;
    int32 numSamples;
    int32 numInputs;
    int32 numOutputs;
    AudioBusBuffers* inputs;
    AudioBusBuffers* outputs;
    void* inputParameterChanges;
    void* outputParameterChanges;
    void* inputEvents;
    void* outputEvents;
    void* processContext;
};

struct IAudioProcessor : public FUnknown {
    virtual TResult __stdcall setBusArrangements(uint64* inputs, int32 numIns, uint64* outputs, int32 numOuts) = 0;
    virtual TResult __stdcall getBusArrangement(int32 dir, int32 index, uint64& arr) = 0;
    virtual TResult __stdcall canProcessSampleSize(int32 symbolicSampleSize) = 0;
    virtual uint32 __stdcall getLatencySamples() = 0;
    virtual TResult __stdcall setupProcessing(ProcessSetup& setup) = 0;
    virtual TResult __stdcall setProcessing(TBool state) = 0;
    virtual TResult __stdcall process(ProcessData& data) = 0;
    virtual uint32 __stdcall getTailSamples() = 0;
};

struct ViewRect {
    int32 left = 0;
    int32 top = 0;
    int32 right = 600;
    int32 bottom = 400;
};

struct IPlugView;
struct IPlugFrame : public FUnknown {
    virtual TResult __stdcall resizeView(IPlugView* view, ViewRect* newSize) = 0;
};

struct IPlugView : public FUnknown {
    virtual TResult __stdcall isPlatformTypeSupported(FIDString type) = 0;
    virtual TResult __stdcall attached(void* parent, FIDString type) = 0;
    virtual TResult __stdcall removed() = 0;
    virtual TResult __stdcall onWheel(float distance) = 0;
    virtual TResult __stdcall onKeyDown(char16_t key, int16 keyCode, int16 modifiers) = 0;
    virtual TResult __stdcall onKeyUp(char16_t key, int16 keyCode, int16 modifiers) = 0;
    virtual TResult __stdcall getSize(ViewRect* size) = 0;
    virtual TResult __stdcall onSize(ViewRect* newSize) = 0;
    virtual TResult __stdcall onFocus(TBool state) = 0;
    virtual TResult __stdcall setFrame(IPlugFrame* frame) = 0;
    virtual TResult __stdcall canResize() = 0;
    virtual TResult __stdcall checkSizeConstraint(ViewRect* rect) = 0;
};

struct IEditController : public IPluginBase {
    virtual TResult __stdcall setComponentState(void* state) = 0;
    virtual TResult __stdcall setState(void* state) = 0;
    virtual TResult __stdcall getState(void* state) = 0;
    virtual int32 __stdcall getParameterCount() = 0;
    virtual TResult __stdcall getParameterInfo(int32 paramIndex, void* info) = 0;
    virtual TResult __stdcall getParamStringByValue(uint32 id, double valueNormalized, char16_t* string) = 0;
    virtual TResult __stdcall getParamValueByString(uint32 id, char16_t* string, double& valueNormalized) = 0;
    virtual double __stdcall normalizedParamToPlain(uint32 id, double valueNormalized) = 0;
    virtual double __stdcall plainParamToNormalized(uint32 id, double plainValue) = 0;
    virtual double __stdcall getParamNormalized(uint32 id) = 0;
    virtual TResult __stdcall setParamNormalized(uint32 id, double value) = 0;
    virtual TResult __stdcall setComponentHandler(FUnknown* handler) = 0;
    virtual IPlugView* __stdcall createView(FIDString name) = 0;
};

struct IHostApplication : public FUnknown {
    virtual TResult __stdcall getName(char16_t name[128]) = 0;
    virtual TResult __stdcall createInstance(TUID cid, TUID _iid, void** obj) = 0;
};

class SimpleHostContext final : public IHostApplication {
public:
    TResult __stdcall queryInterface(const TUID _iid, void** obj) override {
        if (!obj) return kNoInterface;
        if (std::memcmp(_iid, kFUnknownIID, 16) == 0 || std::memcmp(_iid, kIHostAppIID, 16) == 0) {
            *obj = static_cast<IHostApplication*>(this);
            addRef();
            return kResultOk;
        }
        *obj = nullptr;
        return kNoInterface;
    }
    uint32 __stdcall addRef() override { return static_cast<uint32>(ref_.fetch_add(1) + 1); }
    uint32 __stdcall release() override {
        uint32 c = static_cast<uint32>(ref_.fetch_sub(1) - 1);
        if (c == 0) delete this;
        return c;
    }
    TResult __stdcall getName(char16_t name[128]) override {
        const char16_t* s = u"Bettter Sound System";
        size_t i = 0;
        while (s[i] && i < 127) { name[i] = s[i]; ++i; }
        name[i] = 0;
        return kResultOk;
    }
    TResult __stdcall createInstance(TUID, TUID, void** obj) override {
        if (obj) *obj = nullptr;
        return kNotImplemented;
    }
private:
    std::atomic<int32> ref_{1};
};

class SimplePlugFrame final : public IPlugFrame {
public:
    explicit SimplePlugFrame(HWND hwnd) : hwnd_(hwnd) {}
    TResult __stdcall queryInterface(const TUID _iid, void** obj) override {
        if (!obj) return kNoInterface;
        if (std::memcmp(_iid, kFUnknownIID, 16) == 0 || std::memcmp(_iid, kIPlugFrameIID, 16) == 0) {
            *obj = static_cast<IPlugFrame*>(this);
            addRef();
            return kResultOk;
        }
        *obj = nullptr;
        return kNoInterface;
    }
    uint32 __stdcall addRef() override { return static_cast<uint32>(ref_.fetch_add(1) + 1); }
    uint32 __stdcall release() override {
        uint32 c = static_cast<uint32>(ref_.fetch_sub(1) - 1);
        if (c == 0) delete this;
        return c;
    }
    TResult __stdcall resizeView(IPlugView* view, ViewRect* newSize) override {
        if (!hwnd_ || !newSize) return kResultFalse;
        RECT rc{0, 0, newSize->right - newSize->left, newSize->bottom - newSize->top};
        AdjustWindowRect(&rc, WS_OVERLAPPEDWINDOW, FALSE);
        SetWindowPos(hwnd_, nullptr, 0, 0, rc.right - rc.left, rc.bottom - rc.top, SWP_NOMOVE | SWP_NOZORDER);
        if (view) view->onSize(newSize);
        return kResultOk;
    }
private:
    HWND hwnd_ = nullptr;
    std::atomic<int32> ref_{1};
};

using GetPluginFactoryFn = IPluginFactory* (__stdcall*)();
using InitDllFn = bool (__stdcall*)();
using ExitDllFn = bool (__stdcall*)();

std::string uidToHex(const TUID uid) {
    char buf[33]{};
    for (int i = 0; i < 16; ++i) {
        std::snprintf(buf + i * 2, 3, "%02X", static_cast<unsigned char>(uid[i]));
    }
    return std::string(buf, 32);
}

bool hexToUid(const std::string& hex, TUID outUid) {
    if (hex.size() < 32) return false;
    for (int i = 0; i < 16; ++i) {
        unsigned int v = 0;
        if (std::sscanf(hex.c_str() + i * 2, "%2x", &v) != 1) return false;
        outUid[i] = static_cast<char>(v & 0xFF);
    }
    return true;
}

std::wstring resolveVst3BinaryPath(const fs::path& p) {
    if (fs::is_regular_file(p)) return p.wstring();
    if (fs::is_directory(p)) {
        fs::path winDir = p / L"Contents" / L"x86_64-win";
        if (fs::exists(winDir) && fs::is_directory(winDir)) {
            for (const auto& entry : fs::directory_iterator(winDir)) {
                if (entry.is_regular_file() && entry.path().extension() == L".vst3") {
                    return entry.path().wstring();
                }
            }
        }
    }
    return {};
}

// SEH-guarded calls into third-party plugin code
bool sehProcess(IAudioProcessor* proc, ProcessData& pd) {
    __try {
        return proc->process(pd) == kResultOk;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

IPluginFactory* sehGetFactory(GetPluginFactoryFn fn) {
    __try {
        return fn();
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return nullptr;
    }
}

} // namespace vst3abi

struct Vst3PluginInstance::Impl {
    HMODULE mod = nullptr;
    vst3abi::ExitDllFn exitDll = nullptr;
    vst3abi::SimpleHostContext* hostCtx = nullptr;
    vst3abi::IPluginFactory* factory = nullptr;
    vst3abi::IComponent* component = nullptr;
    vst3abi::IAudioProcessor* processor = nullptr;
    vst3abi::IEditController* controller = nullptr;
    bool separateController = false;

    std::vector<float> inL, inR, outL, outR;

    // Editor window state
    std::atomic<bool> editorOpen{false};
    std::atomic<HWND> editorHwnd{nullptr};
    std::thread editorThread;
};

Vst3PluginInstance::Vst3PluginInstance() : impl_(std::make_unique<Impl>()) {}

Vst3PluginInstance::~Vst3PluginInstance() {
    unload();
}

bool Vst3PluginInstance::load(const std::wstring& path, const std::string& classIdHex, double sampleRate, int32_t maxBlockSize) {
    unload();

    std::wstring binPath = vst3abi::resolveVst3BinaryPath(fs::path(path));
    if (binPath.empty()) return false;

    HMODULE mod = LoadLibraryExW(binPath.c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
    if (!mod) mod = LoadLibraryW(binPath.c_str());
    if (!mod) return false;

    auto initDll = reinterpret_cast<vst3abi::InitDllFn>(GetProcAddress(mod, "InitDll"));
    auto exitDll = reinterpret_cast<vst3abi::ExitDllFn>(GetProcAddress(mod, "ExitDll"));
    auto getFactory = reinterpret_cast<vst3abi::GetPluginFactoryFn>(GetProcAddress(mod, "GetPluginFactory"));

    if (!getFactory) {
        FreeLibrary(mod);
        return false;
    }
    if (initDll) initDll();

    auto* factory = vst3abi::sehGetFactory(getFactory);
    if (!factory) {
        if (exitDll) exitDll();
        FreeLibrary(mod);
        return false;
    }

    vst3abi::TUID cid{};
    bool hasCid = vst3abi::hexToUid(classIdHex, cid);
    if (!hasCid) {
        // Pick first Audio Module Class
        const int32_t cnt = factory->countClasses();
        for (int32_t i = 0; i < cnt; ++i) {
            vst3abi::PClassInfo ci{};
            if (factory->getClassInfo(i, &ci) == vst3abi::kResultOk) {
                if (std::strcmp(ci.category, "Audio Module Class") == 0) {
                    std::memcpy(cid, ci.cid, 16);
                    hasCid = true;
                    break;
                }
            }
        }
    }

    if (!hasCid) {
        factory->release();
        if (exitDll) exitDll();
        FreeLibrary(mod);
        return false;
    }

    vst3abi::IComponent* comp = nullptr;
    if (factory->createInstance(cid, reinterpret_cast<const char*>(vst3abi::kIComponentIID), reinterpret_cast<void**>(&comp)) != vst3abi::kResultOk || !comp) {
        factory->release();
        if (exitDll) exitDll();
        FreeLibrary(mod);
        return false;
    }

    auto* hostCtx = new vst3abi::SimpleHostContext();
    if (comp->initialize(hostCtx) != vst3abi::kResultOk) {
        comp->release();
        hostCtx->release();
        factory->release();
        if (exitDll) exitDll();
        FreeLibrary(mod);
        return false;
    }

    vst3abi::IAudioProcessor* proc = nullptr;
    if (comp->queryInterface(reinterpret_cast<const char*>(vst3abi::kIAudioProcessorIID), reinterpret_cast<void**>(&proc)) != vst3abi::kResultOk || !proc) {
        comp->terminate();
        comp->release();
        hostCtx->release();
        factory->release();
        if (exitDll) exitDll();
        FreeLibrary(mod);
        return false;
    }

    // Try unified edit controller first, else separate controller
    vst3abi::IEditController* ctrl = nullptr;
    bool sepCtrl = false;
    if (comp->queryInterface(reinterpret_cast<const char*>(vst3abi::kIEditControllerIID), reinterpret_cast<void**>(&ctrl)) != vst3abi::kResultOk || !ctrl) {
        vst3abi::TUID ctrlCid{};
        if (comp->getControllerClassId(ctrlCid) == vst3abi::kResultOk) {
            if (factory->createInstance(ctrlCid, reinterpret_cast<const char*>(vst3abi::kIEditControllerIID), reinterpret_cast<void**>(&ctrl)) == vst3abi::kResultOk && ctrl) {
                ctrl->initialize(hostCtx);
                sepCtrl = true;
            }
        }
    }

    // Configure stereo bus arrangement & processing
    uint64_t stereoArr = 3; // kStereo (L | R)
    proc->setBusArrangements(&stereoArr, 1, &stereoArr, 1);

    vst3abi::ProcessSetup setup{};
    setup.processMode = 0; // Realtime
    setup.symbolicSampleSize = 0; // 32-bit float
    setup.maxSamplesPerBlock = std::max(maxBlockSize, 2048);
    setup.sampleRate = sampleRate > 8000.0 ? sampleRate : 48000.0;

    proc->setupProcessing(setup);
    comp->activateBus(0, 0, 0, 1); // Audio Input 0
    comp->activateBus(0, 1, 0, 1); // Audio Output 0
    comp->setActive(1);
    proc->setProcessing(1);

    std::lock_guard<std::mutex> lk(audioMutex_);
    impl_->mod = mod;
    impl_->exitDll = exitDll;
    impl_->hostCtx = hostCtx;
    impl_->factory = factory;
    impl_->component = comp;
    impl_->processor = proc;
    impl_->controller = ctrl;
    impl_->separateController = sepCtrl;
    impl_->inL.assign(static_cast<size_t>(setup.maxSamplesPerBlock), 0.0f);
    impl_->inR.assign(static_cast<size_t>(setup.maxSamplesPerBlock), 0.0f);
    impl_->outL.assign(static_cast<size_t>(setup.maxSamplesPerBlock), 0.0f);
    impl_->outR.assign(static_cast<size_t>(setup.maxSamplesPerBlock), 0.0f);
    loaded_.store(true, std::memory_order_release);
    return true;
}

void Vst3PluginInstance::unload() {
    closeEditor();

    loaded_.store(false, std::memory_order_release);
    std::lock_guard<std::mutex> lk(audioMutex_);

    if (impl_->processor) {
        impl_->processor->setProcessing(0);
    }
    if (impl_->component) {
        impl_->component->setActive(0);
    }
    if (impl_->controller) {
        if (impl_->separateController) impl_->controller->terminate();
        impl_->controller->release();
        impl_->controller = nullptr;
    }
    if (impl_->processor) {
        impl_->processor->release();
        impl_->processor = nullptr;
    }
    if (impl_->component) {
        impl_->component->terminate();
        impl_->component->release();
        impl_->component = nullptr;
    }
    if (impl_->factory) {
        impl_->factory->release();
        impl_->factory = nullptr;
    }
    if (impl_->hostCtx) {
        impl_->hostCtx->release();
        impl_->hostCtx = nullptr;
    }
    if (impl_->exitDll) {
        impl_->exitDll();
        impl_->exitDll = nullptr;
    }
    if (impl_->mod) {
        FreeLibrary(impl_->mod);
        impl_->mod = nullptr;
    }
}

void Vst3PluginInstance::processInterleavedStereo(float* interleavedStereo, int32_t frames) {
    if (!loaded_.load(std::memory_order_acquire) || bypassed_.load(std::memory_order_acquire) || frames <= 0) {
        return;
    }
    std::unique_lock<std::mutex> lk(audioMutex_, std::try_to_lock);
    if (!lk.owns_lock() || !impl_->processor) return;

    if (static_cast<size_t>(frames) > impl_->inL.size()) {
        frames = static_cast<int32_t>(impl_->inL.size());
    }

    for (int32_t i = 0; i < frames; ++i) {
        impl_->inL[i] = interleavedStereo[i * 2];
        impl_->inR[i] = interleavedStereo[i * 2 + 1];
    }

    float* inPtrs[2] = { impl_->inL.data(), impl_->inR.data() };
    float* outPtrs[2] = { impl_->outL.data(), impl_->outR.data() };

    vst3abi::AudioBusBuffers inBus{};
    inBus.numChannels = 2;
    inBus.silenceFlags = 0;
    inBus.channelBuffers32 = inPtrs;

    vst3abi::AudioBusBuffers outBus{};
    outBus.numChannels = 2;
    outBus.silenceFlags = 0;
    outBus.channelBuffers32 = outPtrs;

    vst3abi::ProcessData pd{};
    pd.processMode = 0;
    pd.symbolicSampleSize = 0;
    pd.numSamples = frames;
    pd.numInputs = 1;
    pd.numOutputs = 1;
    pd.inputs = &inBus;
    pd.outputs = &outBus;

    if (vst3abi::sehProcess(impl_->processor, pd)) {
        for (int32_t i = 0; i < frames; ++i) {
            float l = impl_->outL[i];
            float r = impl_->outR[i];
            interleavedStereo[i * 2] = std::isfinite(l) ? l : 0.0f;
            interleavedStereo[i * 2 + 1] = std::isfinite(r) ? r : 0.0f;
        }
    }
}

bool Vst3PluginInstance::openEditor(const std::wstring& title) {
    if (!loaded_.load(std::memory_order_acquire) || !impl_->controller) return false;
    if (impl_->editorOpen.load()) {
        HWND hw = impl_->editorHwnd.load();
        if (hw) SetForegroundWindow(hw);
        return true;
    }

    closeEditor();
    impl_->editorOpen.store(true);
    std::wstring winTitle = title.empty() ? L"VST3 Plugin Editor" : title;

    impl_->editorThread = std::thread([this, winTitle]() {
        OleInitialize(nullptr);
        vst3abi::IPlugView* view = impl_->controller->createView("editor");
        if (!view) {
            impl_->editorOpen.store(false);
            OleUninitialize();
            return;
        }

        vst3abi::ViewRect vr{0, 0, 640, 420};
        view->getSize(&vr);
        int w = std::max<int>(200, vr.right - vr.left);
        int h = std::max<int>(120, vr.bottom - vr.top);

        WNDCLASSW wc{};
        wc.lpfnWndProc = DefWindowProcW;
        wc.hInstance = GetModuleHandleW(nullptr);
        wc.lpszClassName = L"BssVst3EditorHostClass";
        wc.hbrBackground = CreateSolidBrush(RGB(24, 24, 24));
        RegisterClassW(&wc);

        RECT rc{0, 0, w, h};
        AdjustWindowRect(&rc, WS_OVERLAPPEDWINDOW, FALSE);
        HWND hwnd = CreateWindowExW(
            0, wc.lpszClassName, winTitle.c_str(),
            WS_OVERLAPPEDWINDOW | WS_VISIBLE,
            CW_USEDEFAULT, CW_USEDEFAULT,
            rc.right - rc.left, rc.bottom - rc.top,
            nullptr, nullptr, wc.hInstance, nullptr);

        if (hwnd) {
            impl_->editorHwnd.store(hwnd);
            auto* frame = new vst3abi::SimplePlugFrame(hwnd);
            view->setFrame(frame);
            view->attached(hwnd, "HWND");

            MSG msg{};
            while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
                if (msg.hwnd == hwnd && msg.message == WM_CLOSE) {
                    DestroyWindow(hwnd);
                    break;
                }
                TranslateMessage(&msg);
                DispatchMessageW(&msg);
                if (!IsWindow(hwnd)) break;
            }

            view->removed();
            view->setFrame(nullptr);
            frame->release();
            impl_->editorHwnd.store(nullptr);
        }

        view->release();
        impl_->editorOpen.store(false);
        OleUninitialize();
    });

    return true;
}

void Vst3PluginInstance::closeEditor() {
    HWND hw = impl_->editorHwnd.load();
    if (hw && IsWindow(hw)) {
        PostMessageW(hw, WM_CLOSE, 0, 0);
    }
    if (impl_->editorThread.joinable()) {
        impl_->editorThread.join();
    }
    impl_->editorOpen.store(false);
}

std::vector<BssVstPluginInfo> scanVst3Plugins(const std::wstring& extraDirsSemicolonSep) {
    std::vector<BssVstPluginInfo> out;
    std::vector<fs::path> roots;
    roots.emplace_back(L"C:\\Program Files\\Common Files\\VST3");

    if (!extraDirsSemicolonSep.empty()) {
        size_t start = 0;
        while (start < extraDirsSemicolonSep.size()) {
            size_t sep = extraDirsSemicolonSep.find(L';', start);
            std::wstring part = (sep == std::wstring::npos)
                ? extraDirsSemicolonSep.substr(start)
                : extraDirsSemicolonSep.substr(start, sep - start);
            if (!part.empty()) roots.emplace_back(part);
            if (sep == std::wstring::npos) break;
            start = sep + 1;
        }
    }

    auto toWide = [](const char* s) -> std::wstring {
        if (!s || !s[0]) return {};
        int len = MultiByteToWideChar(CP_UTF8, 0, s, -1, nullptr, 0);
        if (len <= 1) return {};
        std::wstring ws(static_cast<size_t>(len - 1), L'\0');
        MultiByteToWideChar(CP_UTF8, 0, s, -1, ws.data(), len);
        return ws;
    };

    auto copyW = [](wchar_t* dst, size_t maxLen, const std::wstring& s) {
        size_t n = std::min(s.size(), maxLen - 1);
        std::memcpy(dst, s.c_str(), n * sizeof(wchar_t));
        dst[n] = L'\0';
    };

    std::vector<fs::path> candidates;
    for (const auto& r : roots) {
        std::error_code ec;
        if (!fs::exists(r, ec)) continue;
        for (const auto& entry : fs::recursive_directory_iterator(r, fs::directory_options::skip_permission_denied, ec)) {
            if (entry.path().extension() == L".vst3") {
                // Skip inner Contents/x86_64-win/*.vst3 if parent bundle was already matched
                if (entry.path().parent_path().filename() == L"x86_64-win") continue;
                candidates.push_back(entry.path());
            }
        }
    }

    for (const auto& cand : candidates) {
        std::wstring bin = vst3abi::resolveVst3BinaryPath(cand);
        if (bin.empty()) continue;

        HMODULE mod = LoadLibraryExW(bin.c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
        if (!mod) continue;

        auto initDll = reinterpret_cast<vst3abi::InitDllFn>(GetProcAddress(mod, "InitDll"));
        auto exitDll = reinterpret_cast<vst3abi::ExitDllFn>(GetProcAddress(mod, "ExitDll"));
        auto getFactory = reinterpret_cast<vst3abi::GetPluginFactoryFn>(GetProcAddress(mod, "GetPluginFactory"));

        if (getFactory) {
            if (initDll) initDll();
            if (auto* factory = vst3abi::sehGetFactory(getFactory)) {
                vst3abi::PFactoryInfo fi{};
                factory->getFactoryInfo(&fi);
                const std::wstring facVendor = toWide(fi.vendor);

                vst3abi::IPluginFactory2* fac2 = nullptr;
                factory->queryInterface(reinterpret_cast<const char*>(vst3abi::kIPluginFactory2IID), reinterpret_cast<void**>(&fac2));

                const int32_t cnt = factory->countClasses();
                for (int32_t i = 0; i < cnt; ++i) {
                    vst3abi::PClassInfo ci{};
                    if (factory->getClassInfo(i, &ci) != vst3abi::kResultOk) continue;
                    if (std::strcmp(ci.category, "Audio Module Class") != 0) continue;

                    BssVstPluginInfo info{};
                    copyW(info.path, BSS_MAX_STR, cand.wstring());
                    copyW(info.name, BSS_MAX_STR, toWide(ci.name));
                    copyW(info.vendor, BSS_MAX_STR, facVendor);

                    if (fac2) {
                        vst3abi::PClassInfo2 ci2{};
                        if (fac2->getClassInfo2(i, &ci2) == vst3abi::kResultOk && ci2.vendor[0]) {
                            copyW(info.vendor, BSS_MAX_STR, toWide(ci2.vendor));
                        }
                    }

                    std::string hex = vst3abi::uidToHex(ci.cid);
                    std::strncpy(info.classIdHex, hex.c_str(), sizeof(info.classIdHex) - 1);
                    out.push_back(info);
                }

                if (fac2) fac2->release();
                factory->release();
            }
            if (exitDll) exitDll();
        }
        FreeLibrary(mod);
    }

    return out;
}

} // namespace bss
