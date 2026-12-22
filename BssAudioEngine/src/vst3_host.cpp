#include "vst3_host.h"

#include <windows.h>
#include <ole2.h>
#include <shlobj.h>
#include <filesystem>
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <cstdio>
#include <mutex>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace fs = std::filesystem;

namespace bss {

// Complete, binary-compatible Steinberg VST3 ABI interfaces (Windows COM/x64 ABI).
// Supports IComponentHandler, IParameterChanges, IBStream, IConnectionPoint, IMessage,
// IAttributeList, ProcessContext, multi-bus/mono/sidechain plugins, and dark resizable editors.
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
using ParamID = uint32;
using ParamValue = double;

constexpr TResult kResultOk = 0;
constexpr TResult kResultTrue = 0;
constexpr TResult kResultFalse = 1;
constexpr TResult kNoInterface = static_cast<TResult>(0x80004002);
constexpr TResult kNotImplemented = static_cast<TResult>(0x80004001);
constexpr TResult kInvalidArgument = static_cast<TResult>(0x80070057);

#define VST3_DECLARE_UID(name, l1, l2, l3, l4) \
    static constexpr uint8 name[16] = { \
        static_cast<uint8>((l1) & 0xFF), static_cast<uint8>(((l1) >> 8) & 0xFF), static_cast<uint8>(((l1) >> 16) & 0xFF), static_cast<uint8>(((l1) >> 24) & 0xFF), \
        static_cast<uint8>(((l2) >> 16) & 0xFF), static_cast<uint8>(((l2) >> 24) & 0xFF), static_cast<uint8>((l2) & 0xFF), static_cast<uint8>(((l2) >> 8) & 0xFF), \
        static_cast<uint8>(((l3) >> 24) & 0xFF), static_cast<uint8>(((l3) >> 16) & 0xFF), static_cast<uint8>(((l3) >> 8) & 0xFF), static_cast<uint8>((l3) & 0xFF), \
        static_cast<uint8>(((l4) >> 24) & 0xFF), static_cast<uint8>(((l4) >> 16) & 0xFF), static_cast<uint8>(((l4) >> 8) & 0xFF), static_cast<uint8>((l4) & 0xFF) \
    }

// Official Windows COM-order VST3 IIDs (Steinberg SMTG_OS_WINDOWS)
VST3_DECLARE_UID(kFUnknownIID,         0x00000000, 0x00000000, 0xC0000000, 0x00000046);
VST3_DECLARE_UID(kIPluginFactoryIID,   0x7A4D811C, 0x52114A1F, 0xAED9D2EE, 0x0B43BF9F);
VST3_DECLARE_UID(kIPluginFactory2IID,  0x0007B650, 0xF24B4C0B, 0xA464EDB9, 0xF00B2ABB);
VST3_DECLARE_UID(kIPluginBaseIID,      0x22888DDB, 0x156E45AE, 0x8358B348, 0x08190625);
VST3_DECLARE_UID(kIBStreamIID,         0xC3BF6EA2, 0x30994752, 0x9B6BF990, 0x1EE33E9B);
VST3_DECLARE_UID(kIComponentIID,       0xE831FF31, 0xF2D54301, 0x928EBBEE, 0x25697802);
VST3_DECLARE_UID(kIAudioProcessorIID,  0x42043F99, 0xB7DA453C, 0xA569E79D, 0x9AAEC33D);
VST3_DECLARE_UID(kIEditControllerIID,  0xDCD7BBE3, 0x7742448D, 0xA874AACC, 0x979C759E);
VST3_DECLARE_UID(kIComponentHandlerIID,0x93A0BEA3, 0x0BD045DB, 0x8E890B0C, 0xC1E46AC6);
VST3_DECLARE_UID(kIConnectionPointIID, 0x70A4156F, 0x6E6E4026, 0x989148BF, 0xAA60D8D1);
VST3_DECLARE_UID(kIParameterChangesIID,0xA4779663, 0x0BB64A56, 0xB44384A8, 0x466FEB9D);
VST3_DECLARE_UID(kIParamValueQueueIID, 0x01263A18, 0xED074F6F, 0x98C9D356, 0x4686F9BA);
VST3_DECLARE_UID(kIMessageIID,         0x936F033B, 0xC6C047DB, 0xBB0882F8, 0x13C1E613);
VST3_DECLARE_UID(kIAttributeListIID,   0x1E5F0AEB, 0xCC7F4533, 0xA2544011, 0x38AD5EE4);
VST3_DECLARE_UID(kIPlugViewIID,        0x5BC32507, 0xD06049EA, 0xA6151B52, 0x2B755B29);
VST3_DECLARE_UID(kIPlugFrameIID,       0x367FAF01, 0xAFA94693, 0x8D4DA2A0, 0xED0882A3);
VST3_DECLARE_UID(kIHostAppIID,         0x58E595CC, 0xDB2D4969, 0x8B6AAF8C, 0x36A664E5);

inline bool isFiniteFloatBits(float v) {
    uint32_t bits;
    std::memcpy(&bits, &v, sizeof(bits));
    return (bits & 0x7F800000u) != 0x7F800000u;
}

inline bool isFiniteDoubleBits(double v) {
    uint64_t bits;
    std::memcpy(&bits, &v, sizeof(bits));
    return (bits & 0x7FF0000000000000ULL) != 0x7FF0000000000000ULL;
}

inline double clampFiniteDouble(double v, double lo, double hi, double fallback) {
    if (!isFiniteDoubleBits(v)) return fallback;
    return std::clamp(v, lo, hi);
}

inline bool uidEqual(const TUID a, const uint8 b[16]) {
    return std::memcmp(a, b, 16) == 0;
}

struct FUnknown {
    virtual TResult __stdcall queryInterface(const TUID _iid, void** obj) = 0;
    virtual uint32 __stdcall addRef() = 0;
    virtual uint32 __stdcall release() = 0;
};

struct IBStream : public FUnknown {
    enum IStreamSeekMode { kIBSeekSet = 0, kIBSeekCur = 1, kIBSeekEnd = 2 };
    virtual TResult __stdcall read(void* buffer, int32 numBytes, int32* numBytesRead = nullptr) = 0;
    virtual TResult __stdcall write(void* buffer, int32 numBytes, int32* numBytesWritten = nullptr) = 0;
    virtual TResult __stdcall seek(int64 pos, int32 mode, int64* result = nullptr) = 0;
    virtual TResult __stdcall tell(int64* pos) = 0;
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
    virtual TResult __stdcall setState(IBStream* state) = 0;
    virtual TResult __stdcall getState(IBStream* state) = 0;
};

struct IParamValueQueue : public FUnknown {
    virtual ParamID __stdcall getParameterId() = 0;
    virtual int32 __stdcall getPointCount() = 0;
    virtual TResult __stdcall getPoint(int32 index, int32& sampleOffset, ParamValue& value) = 0;
    virtual TResult __stdcall addPoint(int32 sampleOffset, ParamValue value, int32& index) = 0;
};

struct IParameterChanges : public FUnknown {
    virtual int32 __stdcall getParameterCount() = 0;
    virtual IParamValueQueue* __stdcall getParameterData(int32 index) = 0;
    virtual IParamValueQueue* __stdcall addParameterData(const ParamID& id, int32& index) = 0;
};

#pragma pack(push, 8)
struct FrameRate {
    uint32 framesPerSecond = 30;
    uint32 flags = 0;
};

struct Chord {
    uint8 keyNote = 0;
    uint8 rootNote = 0;
    int16 chordMask = 0;
};

struct ProcessContext {
    enum StatesAndFlags : uint32 {
        kPlaying               = 1u << 1,
        kSystemTimeValid       = 1u << 8,
        kProjectTimeMusicValid = 1u << 9,
        kTempoValid            = 1u << 10,
        kBarPositionValid      = 1u << 11,
        kTimeSigValid          = 1u << 13,
        kContTimeValid         = 1u << 17,
    };

    uint32 state = kPlaying | kSystemTimeValid | kContTimeValid | kProjectTimeMusicValid | kTempoValid | kBarPositionValid | kTimeSigValid;
    double sampleRate = 48000.0;
    int64 projectTimeSamples = 0;
    int64 systemTime = 0;
    int64 continousTimeSamples = 0;
    double projectTimeMusic = 0.0;
    double barPositionMusic = 0.0;
    double cycleStartMusic = 0.0;
    double cycleEndMusic = 0.0;
    double tempo = 120.0;
    int32 timeSigNumerator = 4;
    int32 timeSigDenominator = 4;
    Chord chord{};
    int32 smpteOffsetSubframes = 0;
    FrameRate frameRate{};
    int32 samplesToNextClock = 0;
};
#pragma pack(pop)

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
    IParameterChanges* inputParameterChanges;
    IParameterChanges* outputParameterChanges;
    void* inputEvents;
    void* outputEvents;
    ProcessContext* processContext;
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

struct IComponentHandler : public FUnknown {
    virtual TResult __stdcall beginEdit(ParamID id) = 0;
    virtual TResult __stdcall performEdit(ParamID id, ParamValue valueNormalized) = 0;
    virtual TResult __stdcall endEdit(ParamID id) = 0;
    virtual TResult __stdcall restartComponent(int32 flags) = 0;
};

struct IEditController : public IPluginBase {
    virtual TResult __stdcall setComponentState(IBStream* state) = 0;
    virtual TResult __stdcall setState(IBStream* state) = 0;
    virtual TResult __stdcall getState(IBStream* state) = 0;
    virtual int32 __stdcall getParameterCount() = 0;
    virtual TResult __stdcall getParameterInfo(int32 paramIndex, void* info) = 0;
    virtual TResult __stdcall getParamStringByValue(ParamID id, ParamValue valueNormalized, char16_t* string) = 0;
    virtual TResult __stdcall getParamValueByString(ParamID id, char16_t* string, ParamValue& valueNormalized) = 0;
    virtual ParamValue __stdcall normalizedParamToPlain(ParamID id, ParamValue valueNormalized) = 0;
    virtual ParamValue __stdcall plainParamToNormalized(ParamID id, ParamValue plainValue) = 0;
    virtual ParamValue __stdcall getParamNormalized(ParamID id) = 0;
    virtual TResult __stdcall setParamNormalized(ParamID id, ParamValue value) = 0;
    virtual TResult __stdcall setComponentHandler(IComponentHandler* handler) = 0;
    virtual IPlugView* __stdcall createView(FIDString name) = 0;
};

struct IAttributeList : public FUnknown {
    virtual TResult __stdcall setInt(FIDString id, int64 value) = 0;
    virtual TResult __stdcall getInt(FIDString id, int64& value) = 0;
    virtual TResult __stdcall setFloat(FIDString id, double value) = 0;
    virtual TResult __stdcall getFloat(FIDString id, double& value) = 0;
    virtual TResult __stdcall setString(FIDString id, const char16_t* string) = 0;
    virtual TResult __stdcall getString(FIDString id, char16_t* string, uint32 sizeInBytes) = 0;
    virtual TResult __stdcall setBinary(FIDString id, const void* data, uint32 sizeInBytes) = 0;
    virtual TResult __stdcall getBinary(FIDString id, const void*& data, uint32& sizeInBytes) = 0;
};

struct IMessage : public FUnknown {
    virtual FIDString __stdcall getMessageID() = 0;
    virtual void __stdcall setMessageID(FIDString id) = 0;
    virtual IAttributeList* __stdcall getAttributes() = 0;
};

struct IConnectionPoint : public FUnknown {
    virtual TResult __stdcall connect(IConnectionPoint* other) = 0;
    virtual TResult __stdcall disconnect(IConnectionPoint* other) = 0;
    virtual TResult __stdcall notify(IMessage* message) = 0;
};

struct IHostApplication : public FUnknown {
    virtual TResult __stdcall getName(char16_t name[128]) = 0;
    virtual TResult __stdcall createInstance(TUID cid, TUID _iid, void** obj) = 0;
};

// --- Concrete Host Implementations ---

class MemoryBStream final : public IBStream {
public:
    MemoryBStream() = default;
    explicit MemoryBStream(std::vector<uint8_t> initial) : data_(std::move(initial)) {}

    TResult __stdcall queryInterface(const TUID _iid, void** obj) override {
        if (!obj) return kNoInterface;
        if (uidEqual(_iid, kFUnknownIID) || uidEqual(_iid, kIBStreamIID)) {
            *obj = static_cast<IBStream*>(this);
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

    TResult __stdcall read(void* buffer, int32 numBytes, int32* numBytesRead) override {
        if (numBytesRead) *numBytesRead = 0;
        if (!buffer || numBytes < 0) return kInvalidArgument;
        if (pos_ >= data_.size()) return kResultOk;
        const size_t avail = data_.size() - pos_;
        const size_t n = std::min<size_t>(static_cast<size_t>(numBytes), avail);
        if (n > 0) {
            std::memcpy(buffer, data_.data() + pos_, n);
            pos_ += n;
        }
        if (numBytesRead) *numBytesRead = static_cast<int32>(n);
        return kResultOk;
    }

    TResult __stdcall write(void* buffer, int32 numBytes, int32* numBytesWritten) override {
        if (numBytesWritten) *numBytesWritten = 0;
        if (!buffer || numBytes < 0) return kInvalidArgument;
        const size_t n = static_cast<size_t>(numBytes);
        if (pos_ + n > data_.size()) {
            // Cap state chunk at 16 MB for safety
            if (pos_ + n > 16u * 1024u * 1024u) return kResultFalse;
            data_.resize(pos_ + n);
        }
        if (n > 0) {
            std::memcpy(data_.data() + pos_, buffer, n);
            pos_ += n;
        }
        if (numBytesWritten) *numBytesWritten = numBytes;
        return kResultOk;
    }

    TResult __stdcall seek(int64 pos, int32 mode, int64* result) override {
        int64 target = 0;
        if (mode == kIBSeekSet) target = pos;
        else if (mode == kIBSeekCur) target = static_cast<int64>(pos_) + pos;
        else if (mode == kIBSeekEnd) target = static_cast<int64>(data_.size()) + pos;
        else return kInvalidArgument;

        if (target < 0) target = 0;
        if (target > static_cast<int64>(data_.size())) target = static_cast<int64>(data_.size());
        pos_ = static_cast<size_t>(target);
        if (result) *result = static_cast<int64>(pos_);
        return kResultOk;
    }

    TResult __stdcall tell(int64* pos) override {
        if (!pos) return kInvalidArgument;
        *pos = static_cast<int64>(pos_);
        return kResultOk;
    }

    void rewind() { pos_ = 0; }
    const std::vector<uint8_t>& bytes() const { return data_; }

private:
    std::vector<uint8_t> data_;
    size_t pos_ = 0;
    std::atomic<int32> ref_{1};
};

class SimpleAttributeList final : public IAttributeList {
public:
    TResult __stdcall queryInterface(const TUID _iid, void** obj) override {
        if (!obj) return kNoInterface;
        if (uidEqual(_iid, kFUnknownIID) || uidEqual(_iid, kIAttributeListIID)) {
            *obj = static_cast<IAttributeList*>(this);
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

    TResult __stdcall setInt(FIDString id, int64 value) override {
        if (!id) return kInvalidArgument;
        std::lock_guard<std::mutex> lk(mu_);
        ints_[id] = value;
        return kResultOk;
    }
    TResult __stdcall getInt(FIDString id, int64& value) override {
        if (!id) return kInvalidArgument;
        std::lock_guard<std::mutex> lk(mu_);
        auto it = ints_.find(id);
        if (it == ints_.end()) return kResultFalse;
        value = it->second;
        return kResultOk;
    }
    TResult __stdcall setFloat(FIDString id, double value) override {
        if (!id) return kInvalidArgument;
        std::lock_guard<std::mutex> lk(mu_);
        floats_[id] = value;
        return kResultOk;
    }
    TResult __stdcall getFloat(FIDString id, double& value) override {
        if (!id) return kInvalidArgument;
        std::lock_guard<std::mutex> lk(mu_);
        auto it = floats_.find(id);
        if (it == floats_.end()) return kResultFalse;
        value = it->second;
        return kResultOk;
    }
    TResult __stdcall setString(FIDString id, const char16_t* str) override {
        if (!id || !str) return kInvalidArgument;
        std::lock_guard<std::mutex> lk(mu_);
        strings_[id] = str;
        return kResultOk;
    }
    TResult __stdcall getString(FIDString id, char16_t* str, uint32 sizeInBytes) override {
        if (!id || !str || sizeInBytes < sizeof(char16_t)) return kInvalidArgument;
        std::lock_guard<std::mutex> lk(mu_);
        auto it = strings_.find(id);
        if (it == strings_.end()) return kResultFalse;
        const size_t maxChars = (sizeInBytes / sizeof(char16_t)) - 1;
        const size_t n = std::min(it->second.size(), maxChars);
        if (n > 0) std::memcpy(str, it->second.data(), n * sizeof(char16_t));
        str[n] = 0;
        return kResultOk;
    }
    TResult __stdcall setBinary(FIDString id, const void* data, uint32 sizeInBytes) override {
        if (!id || (!data && sizeInBytes > 0)) return kInvalidArgument;
        std::lock_guard<std::mutex> lk(mu_);
        auto& vec = bins_[id];
        vec.resize(sizeInBytes);
        if (sizeInBytes > 0) std::memcpy(vec.data(), data, sizeInBytes);
        return kResultOk;
    }
    TResult __stdcall getBinary(FIDString id, const void*& data, uint32& sizeInBytes) override {
        if (!id) return kInvalidArgument;
        std::lock_guard<std::mutex> lk(mu_);
        auto it = bins_.find(id);
        if (it == bins_.end()) return kResultFalse;
        data = it->second.data();
        sizeInBytes = static_cast<uint32>(it->second.size());
        return kResultOk;
    }

private:
    std::mutex mu_;
    std::unordered_map<std::string, int64> ints_;
    std::unordered_map<std::string, double> floats_;
    std::unordered_map<std::string, std::u16string> strings_;
    std::unordered_map<std::string, std::vector<uint8_t>> bins_;
    std::atomic<int32> ref_{1};
};

class SimpleMessage final : public IMessage {
public:
    SimpleMessage() : attrs_(new SimpleAttributeList()) {}
    ~SimpleMessage() {
        if (attrs_) attrs_->release();
    }

    TResult __stdcall queryInterface(const TUID _iid, void** obj) override {
        if (!obj) return kNoInterface;
        if (uidEqual(_iid, kFUnknownIID) || uidEqual(_iid, kIMessageIID)) {
            *obj = static_cast<IMessage*>(this);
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
    FIDString __stdcall getMessageID() override { return id_.c_str(); }
    void __stdcall setMessageID(FIDString id) override { id_ = id ? id : ""; }
    IAttributeList* __stdcall getAttributes() override { return attrs_; }

private:
    std::string id_;
    SimpleAttributeList* attrs_ = nullptr;
    std::atomic<int32> ref_{1};
};

class SimpleHostContext final : public IHostApplication {
public:
    TResult __stdcall queryInterface(const TUID _iid, void** obj) override {
        if (!obj) return kNoInterface;
        if (uidEqual(_iid, kFUnknownIID) || uidEqual(_iid, kIHostAppIID)) {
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
    TResult __stdcall createInstance(TUID cid, TUID _iid, void** obj) override {
        if (!obj) return kInvalidArgument;
        *obj = nullptr;
        if (uidEqual(cid, kIMessageIID) && (uidEqual(_iid, kIMessageIID) || uidEqual(_iid, kFUnknownIID))) {
            *obj = new SimpleMessage();
            return kResultOk;
        }
        if (uidEqual(cid, kIAttributeListIID) && (uidEqual(_iid, kIAttributeListIID) || uidEqual(_iid, kFUnknownIID))) {
            *obj = new SimpleAttributeList();
            return kResultOk;
        }
        return kNotImplemented;
    }
private:
    std::atomic<int32> ref_{1};
};

// Reusable zero-allocation per-block parameter change queue for real-time audio thread
class SimpleParamValueQueue final : public IParamValueQueue {
public:
    TResult __stdcall queryInterface(const TUID _iid, void** obj) override {
        if (!obj) return kNoInterface;
        if (uidEqual(_iid, kFUnknownIID) || uidEqual(_iid, kIParamValueQueueIID)) {
            *obj = static_cast<IParamValueQueue*>(this);
            return kResultOk;
        }
        *obj = nullptr;
        return kNoInterface;
    }
    uint32 __stdcall addRef() override { return 1; }
    uint32 __stdcall release() override { return 1; }

    void reset(ParamID id) {
        id_ = id;
        count_ = 0;
    }
    ParamID __stdcall getParameterId() override { return id_; }
    int32 __stdcall getPointCount() override { return count_; }
    TResult __stdcall getPoint(int32 index, int32& sampleOffset, ParamValue& value) override {
        if (index < 0 || index >= count_) return kInvalidArgument;
        sampleOffset = points_[index].offset;
        value = points_[index].value;
        return kResultOk;
    }
    TResult __stdcall addPoint(int32 sampleOffset, ParamValue value, int32& index) override {
        if (count_ >= kMaxPoints) {
            // Overwrite last point if saturated
            index = kMaxPoints - 1;
            points_[index] = {sampleOffset, value};
            return kResultOk;
        }
        index = count_++;
        points_[index] = {sampleOffset, value};
        return kResultOk;
    }

private:
    static constexpr int32 kMaxPoints = 8;
    struct Point { int32 offset = 0; ParamValue value = 0.0; };
    ParamID id_ = 0;
    int32 count_ = 0;
    Point points_[kMaxPoints]{};
};

class SimpleParameterChanges final : public IParameterChanges {
public:
    TResult __stdcall queryInterface(const TUID _iid, void** obj) override {
        if (!obj) return kNoInterface;
        if (uidEqual(_iid, kFUnknownIID) || uidEqual(_iid, kIParameterChangesIID)) {
            *obj = static_cast<IParameterChanges*>(this);
            return kResultOk;
        }
        *obj = nullptr;
        return kNoInterface;
    }
    uint32 __stdcall addRef() override { return 1; }
    uint32 __stdcall release() override { return 1; }

    void clear() { count_ = 0; }

    int32 __stdcall getParameterCount() override { return count_; }
    IParamValueQueue* __stdcall getParameterData(int32 index) override {
        if (index < 0 || index >= count_) return nullptr;
        return &queues_[index];
    }
    IParamValueQueue* __stdcall addParameterData(const ParamID& id, int32& index) override {
        for (int32 i = 0; i < count_; ++i) {
            if (queues_[i].getParameterId() == id) {
                index = i;
                return &queues_[i];
            }
        }
        if (count_ >= kMaxQueues) {
            index = -1;
            return nullptr;
        }
        index = count_++;
        queues_[index].reset(id);
        return &queues_[index];
    }

private:
    static constexpr int32 kMaxQueues = 128;
    int32 count_ = 0;
    SimpleParamValueQueue queues_[kMaxQueues]{};
};

// Host IComponentHandler: captures GUI knob edits (performEdit) and forwards them into the audio thread!
class HostComponentHandler final : public IComponentHandler {
public:
    TResult __stdcall queryInterface(const TUID _iid, void** obj) override {
        if (!obj) return kNoInterface;
        if (uidEqual(_iid, kFUnknownIID) || uidEqual(_iid, kIComponentHandlerIID)) {
            *obj = static_cast<IComponentHandler*>(this);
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

    TResult __stdcall beginEdit(ParamID) override { return kResultOk; }
    TResult __stdcall performEdit(ParamID id, ParamValue valueNormalized) override {
        queueParam(id, valueNormalized);
        return kResultOk;
    }
    TResult __stdcall endEdit(ParamID) override { return kResultOk; }
    TResult __stdcall restartComponent(int32) override { return kResultOk; }

    void queueParam(ParamID id, ParamValue valueNormalized) {
        std::lock_guard<std::mutex> lk(mu_);
        pending_[id] = clampFiniteDouble(valueNormalized, 0.0, 1.0, 0.0);
        hasPending_.store(true, std::memory_order_release);
    }

    // Audio thread non-blocking drain into pre-allocated SimpleParameterChanges
    void drainInto(SimpleParameterChanges& dst) {
        dst.clear();
        if (!hasPending_.load(std::memory_order_acquire)) return;
        std::unique_lock<std::mutex> lk(mu_, std::try_to_lock);
        if (!lk.owns_lock()) return;
        for (const auto& [pid, val] : pending_) {
            int32 qIdx = 0;
            if (auto* q = dst.addParameterData(pid, qIdx)) {
                int32 ptIdx = 0;
                q->addPoint(0, val, ptIdx);
            }
        }
        pending_.clear();
        hasPending_.store(false, std::memory_order_release);
    }

private:
    std::mutex mu_;
    std::unordered_map<ParamID, ParamValue> pending_;
    std::atomic<bool> hasPending_{false};
    std::atomic<int32> ref_{1};
};

void sehOnViewSize(IPlugView* view, ViewRect* vr);
bool sehCheckSizeConstraint(IPlugView* view, ViewRect* vr);

struct EditorWindowState {
    IPlugView* view = nullptr;
    DWORD style = WS_OVERLAPPEDWINDOW;
    bool resizable = true;
    bool resizingFromPlugin = false;
    bool attached = false;
};

static LRESULT CALLBACK vst3EditorWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    auto* st = reinterpret_cast<EditorWindowState*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    if (msg == WM_NCCREATE) {
        auto* cs = reinterpret_cast<CREATESTRUCTW*>(lParam);
        if (cs && cs->lpCreateParams) {
            SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(cs->lpCreateParams));
        }
        return DefWindowProcW(hwnd, msg, wParam, lParam);
    }
    if (msg == WM_SIZE && st && st->attached && st->view && !st->resizingFromPlugin && wParam != SIZE_MINIMIZED) {
        int cw = LOWORD(lParam);
        int ch = HIWORD(lParam);
        if (cw > 0 && ch > 0) {
            ViewRect vr{0, 0, cw, ch};
            sehOnViewSize(st->view, &vr);
        }
        return 0;
    }
    if (msg == WM_SIZING && st && st->attached && st->view && st->resizable && lParam) {
        RECT* rc = reinterpret_cast<RECT*>(lParam);
        RECT adj{0, 0, 0, 0};
        AdjustWindowRect(&adj, st->style, FALSE);
        const int borderW = adj.right - adj.left;
        const int borderH = adj.bottom - adj.top;
        ViewRect vr{0, 0, std::max<int>(100, (rc->right - rc->left) - borderW),
                          std::max<int>(80, (rc->bottom - rc->top) - borderH)};
        if (sehCheckSizeConstraint(st->view, &vr)) {
            rc->right = rc->left + (vr.right - vr.left) + borderW;
            rc->bottom = rc->top + (vr.bottom - vr.top) + borderH;
        }
        return TRUE;
    }
    if (msg == WM_CLOSE) {
        // Quit the message loop BEFORE destroying HWND so IPlugView::removed() runs with a valid HWND (VST3 spec!)
        PostQuitMessage(0);
        return 0;
    }
    if (msg == WM_DESTROY) {
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

class SimplePlugFrame final : public IPlugFrame {
public:
    SimplePlugFrame(HWND hwnd, EditorWindowState* state) : hwnd_(hwnd), state_(state) {}
    TResult __stdcall queryInterface(const TUID _iid, void** obj) override {
        if (!obj) return kNoInterface;
        if (uidEqual(_iid, kFUnknownIID) || uidEqual(_iid, kIPlugFrameIID)) {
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
    void detach() {
        std::lock_guard<std::mutex> lk(mu_);
        hwnd_ = nullptr;
        state_ = nullptr;
    }
    TResult __stdcall resizeView(IPlugView* view, ViewRect* newSize) override {
        std::lock_guard<std::mutex> lk(mu_);
        if (!hwnd_ || !newSize || !IsWindow(hwnd_)) return kResultFalse;
        const int w = std::max<int>(120, newSize->right - newSize->left);
        const int h = std::max<int>(80, newSize->bottom - newSize->top);
        DWORD style = state_ ? state_->style : WS_OVERLAPPEDWINDOW;
        RECT rc{0, 0, w, h};
        AdjustWindowRect(&rc, style, FALSE);
        if (state_) state_->resizingFromPlugin = true;
        SetWindowPos(hwnd_, nullptr, 0, 0, rc.right - rc.left, rc.bottom - rc.top, SWP_NOMOVE | SWP_NOZORDER);
        if (view && (!state_ || state_->attached)) sehOnViewSize(view, newSize);
        if (state_) state_->resizingFromPlugin = false;
        return kResultOk;
    }
private:
    std::mutex mu_;
    HWND hwnd_ = nullptr;
    EditorWindowState* state_ = nullptr;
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
    std::error_code ec;
    if (fs::is_regular_file(p, ec)) return p.wstring();
    if (fs::is_directory(p, ec)) {
        fs::path winDir = p / L"Contents" / L"x86_64-win";
        if (fs::exists(winDir, ec) && fs::is_directory(winDir, ec)) {
            for (const auto& entry : fs::directory_iterator(winDir, ec)) {
                if (entry.is_regular_file(ec) && entry.path().extension() == L".vst3") {
                    return entry.path().wstring();
                }
            }
        }
    }
    return {};
}

// Base64 helpers (no external dependencies)
std::string base64Encode(const uint8_t* data, size_t len) {
    static constexpr char kTbl[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string out;
    out.reserve(((len + 2) / 3) * 4);
    for (size_t i = 0; i < len; i += 3) {
        uint32_t v = static_cast<uint32_t>(data[i]) << 16;
        if (i + 1 < len) v |= static_cast<uint32_t>(data[i + 1]) << 8;
        if (i + 2 < len) v |= static_cast<uint32_t>(data[i + 2]);
        out.push_back(kTbl[(v >> 18) & 0x3F]);
        out.push_back(kTbl[(v >> 12) & 0x3F]);
        out.push_back(i + 1 < len ? kTbl[(v >> 6) & 0x3F] : '=');
        out.push_back(i + 2 < len ? kTbl[v & 0x3F] : '=');
    }
    return out;
}

std::vector<uint8_t> base64Decode(const std::string& b64) {
    static const auto kDec = []() {
        std::array<int8_t, 256> t;
        t.fill(-1);
        const char* chars = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
        for (int i = 0; i < 64; ++i) t[static_cast<unsigned char>(chars[i])] = static_cast<int8_t>(i);
        return t;
    }();
    std::vector<uint8_t> out;
    out.reserve((b64.size() * 3) / 4);
    uint32_t val = 0;
    int valb = -8;
    for (unsigned char c : b64) {
        if (c == '=') break;
        int8_t d = kDec[c];
        if (d < 0) continue;
        val = (val << 6) | static_cast<uint32_t>(d);
        valb += 6;
        if (valb >= 0) {
            out.push_back(static_cast<uint8_t>((val >> valb) & 0xFF));
            valb -= 8;
        }
    }
    return out;
}

// SEH-guarded calls into third-party plugin code (standalone functions with no C++ unwind objects for MSVC C2712)
bool sehInitDll(InitDllFn fn) {
    __try { return fn ? fn() : true; } __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}
void sehExitDll(ExitDllFn fn) {
    __try { if (fn) fn(); } __except (EXCEPTION_EXECUTE_HANDLER) {}
}

// Per-HMODULE InitDll/ExitDll refcount so loading/unloading 2+ instances of the same VST3 DLL
// never calls ExitDll() while another instance is still active in the audio thread!
std::mutex g_vst3ModuleMutex;
std::unordered_map<HMODULE, int> g_vst3ModuleRefs;

void vst3AcquireModuleInit(HMODULE mod, InitDllFn initDll) {
    if (!mod) return;
    bool callInit = false;
    {
        std::lock_guard<std::mutex> lk(g_vst3ModuleMutex);
        int& ref = g_vst3ModuleRefs[mod];
        if (ref == 0) callInit = true;
        ++ref;
    }
    if (callInit && initDll) {
        sehInitDll(initDll);
    }
}

void vst3ReleaseModuleExit(HMODULE mod, ExitDllFn exitDll) {
    if (!mod) return;
    bool callExit = false;
    {
        std::lock_guard<std::mutex> lk(g_vst3ModuleMutex);
        auto it = g_vst3ModuleRefs.find(mod);
        if (it != g_vst3ModuleRefs.end()) {
            if (--(it->second) <= 0) {
                g_vst3ModuleRefs.erase(it);
                callExit = true;
            }
        }
    }
    if (callExit && exitDll) {
        sehExitDll(exitDll);
    }
}
IPluginFactory* sehGetFactory(GetPluginFactoryFn fn) {
    __try { return fn ? fn() : nullptr; } __except (EXCEPTION_EXECUTE_HANDLER) { return nullptr; }
}
void sehGetFactoryInfo(IPluginFactory* f, PFactoryInfo* fi) {
    __try { if (f && fi) f->getFactoryInfo(fi); } __except (EXCEPTION_EXECUTE_HANDLER) {}
}
IPluginFactory2* sehQueryFactory2(IPluginFactory* f) {
    IPluginFactory2* fac2 = nullptr;
    __try {
        if (f) f->queryInterface(reinterpret_cast<const char*>(kIPluginFactory2IID), reinterpret_cast<void**>(&fac2));
    } __except (EXCEPTION_EXECUTE_HANDLER) { fac2 = nullptr; }
    return fac2;
}
int32_t sehCountClasses(IPluginFactory* f) {
    __try { return f ? f->countClasses() : 0; } __except (EXCEPTION_EXECUTE_HANDLER) { return 0; }
}
bool sehGetClassInfo(IPluginFactory* f, int32_t i, PClassInfo* ci) {
    __try { return f && ci && f->getClassInfo(i, ci) == kResultOk; } __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}
bool sehGetClassInfo2(IPluginFactory2* f, int32_t i, PClassInfo2* ci2) {
    __try { return f && ci2 && f->getClassInfo2(i, ci2) == kResultOk; } __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}
bool sehProcess(IAudioProcessor* proc, ProcessData& pd) {
    __try { return proc && proc->process(pd) == kResultOk; } __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}
uint32_t sehGetLatency(IAudioProcessor* proc) {
    __try { return proc ? proc->getLatencySamples() : 0; } __except (EXCEPTION_EXECUTE_HANDLER) { return 0; }
}
int32_t sehGetParamCount(IEditController* ctrl) {
    __try { return ctrl ? ctrl->getParameterCount() : 0; } __except (EXCEPTION_EXECUTE_HANDLER) { return 0; }
}
void sehSetParamNorm(IEditController* ctrl, uint32_t id, double val) {
    __try { if (ctrl) ctrl->setParamNormalized(id, val); } __except (EXCEPTION_EXECUTE_HANDLER) {}
}
void sehSetProcessing(IAudioProcessor* proc, TBool st) {
    __try { if (proc) proc->setProcessing(st); } __except (EXCEPTION_EXECUTE_HANDLER) {}
}
void sehSetActive(IComponent* comp, TBool st) {
    __try { if (comp) comp->setActive(st); } __except (EXCEPTION_EXECUTE_HANDLER) {}
}
void sehDisconnect(IConnectionPoint* a, IConnectionPoint* b) {
    __try {
        if (a && b) { a->disconnect(b); b->disconnect(a); }
    } __except (EXCEPTION_EXECUTE_HANDLER) {}
}
void sehClearHandler(IEditController* ctrl) {
    __try { if (ctrl) ctrl->setComponentHandler(nullptr); } __except (EXCEPTION_EXECUTE_HANDLER) {}
}
void sehTerminateBase(IPluginBase* b) {
    __try { if (b) b->terminate(); } __except (EXCEPTION_EXECUTE_HANDLER) {}
}
bool sehGetCompState(IComponent* comp, IBStream* s) {
    __try { return comp && comp->getState(s) == kResultOk; } __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}
bool sehSetCompState(IComponent* comp, IBStream* s) {
    __try { return comp && comp->setState(s) == kResultOk; } __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}
bool sehGetCtrlState(IEditController* ctrl, IBStream* s) {
    __try { return ctrl && ctrl->getState(s) == kResultOk; } __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}
bool sehSetCtrlCompState(IEditController* ctrl, IBStream* s) {
    __try { return ctrl && ctrl->setComponentState(s) == kResultOk; } __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}
bool sehSetCtrlState(IEditController* ctrl, IBStream* s) {
    __try { return ctrl && ctrl->setState(s) == kResultOk; } __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}
IPlugView* sehCreateView(IEditController* ctrl) {
    __try { return ctrl ? ctrl->createView("editor") : nullptr; } __except (EXCEPTION_EXECUTE_HANDLER) { return nullptr; }
}
void sehGetViewSize(IPlugView* view, ViewRect* vr) {
    __try { if (view && vr) view->getSize(vr); } __except (EXCEPTION_EXECUTE_HANDLER) {}
}
bool sehCanResize(IPlugView* view) {
    __try { return view && view->canResize() == kResultTrue; } __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}
void sehOnViewSize(IPlugView* view, ViewRect* vr) {
    __try { if (view && vr) view->onSize(vr); } __except (EXCEPTION_EXECUTE_HANDLER) {}
}
bool sehCheckSizeConstraint(IPlugView* view, ViewRect* vr) {
    __try { return view && vr && view->checkSizeConstraint(vr) == kResultOk; } __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}
bool sehAttachView(IPlugView* view, HWND hwnd) {
    __try { return view && view->attached(hwnd, "HWND") == kResultOk; } __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}
void sehRemoveView(IPlugView* view) {
    __try { if (view) view->removed(); } __except (EXCEPTION_EXECUTE_HANDLER) {}
}

void applyDarkTitlebar(HWND hwnd) {
    if (!hwnd) return;
    HMODULE dwm = LoadLibraryW(L"dwmapi.dll");
    if (!dwm) return;
    using DwmSetAttrFn = HRESULT (WINAPI*)(HWND, DWORD, LPCVOID, DWORD);
    auto fn = reinterpret_cast<DwmSetAttrFn>(GetProcAddress(dwm, "DwmSetWindowAttribute"));
    if (fn) {
        BOOL dark = TRUE;
        fn(hwnd, 20 /* DWMWA_USE_IMMERSIVE_DARK_MODE */, &dark, sizeof(dark));
    }
    FreeLibrary(dwm);
}

static void ensureEditorClassRegistered() {
    static std::once_flag once;
    std::call_once(once, []() {
        WNDCLASSW wc{};
        wc.lpfnWndProc = vst3EditorWndProc;
        wc.hInstance = GetModuleHandleW(nullptr);
        wc.lpszClassName = L"BssVst3EditorHostClass";
        wc.hbrBackground = CreateSolidBrush(RGB(24, 24, 24));
        wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
        RegisterClassW(&wc);
    });
}

} // namespace vst3abi

struct Vst3PluginInstance::Impl {
    HMODULE mod = nullptr;
    vst3abi::ExitDllFn exitDll = nullptr;
    vst3abi::SimpleHostContext* hostCtx = nullptr;
    vst3abi::HostComponentHandler* compHandler = nullptr;
    vst3abi::IPluginFactory* factory = nullptr;
    vst3abi::IComponent* component = nullptr;
    vst3abi::IAudioProcessor* processor = nullptr;
    vst3abi::IEditController* controller = nullptr;
    vst3abi::IConnectionPoint* compConn = nullptr;
    vst3abi::IConnectionPoint* ctrlConn = nullptr;
    bool separateController = false;

    double sampleRate = 48000.0;
    int32_t maxBlockSize = 2048;
    int64_t totalSamplesProcessed = 0;

    // Multi-bus & mono/stereo/sidechain channel layout
    static constexpr int32_t kMaxBuses = 8;
    static constexpr int32_t kMaxChPerBus = 64;

    struct BusBuffers {
        int32_t numChannels = 0;
        std::vector<std::vector<float>> channels;
        std::vector<float*> ptrs;
    };

    std::vector<BusBuffers> inBusData;
    std::vector<BusBuffers> outBusData;
    std::vector<vst3abi::AudioBusBuffers> inBusDesc;
    std::vector<vst3abi::AudioBusBuffers> outBusDesc;

    vst3abi::SimpleParameterChanges inParamChanges;
    vst3abi::SimpleParameterChanges outParamChanges;
    vst3abi::ProcessContext processCtx{};

    // Editor window state (serialized by editorMutex_ + editorStateMutex_ for zero deadlock/UAF!)
    std::mutex editorMutex_;
    std::mutex editorStateMutex_;
    std::atomic<bool> editorOpen{false};
    std::atomic<bool> editorCloseRequested{false};
    HWND editorHwnd = nullptr;
    std::thread editorThread;
};

Vst3PluginInstance::Vst3PluginInstance() : impl_(std::make_unique<Impl>()) {}

Vst3PluginInstance::~Vst3PluginInstance() {
    unload();
}

bool Vst3PluginInstance::isEditorOpen() const {
    return impl_ && impl_->editorOpen.load(std::memory_order_acquire);
}

int32_t Vst3PluginInstance::inputChannelCount() const {
    std::lock_guard<std::mutex> lk(audioMutex_);
    if (!loaded_.load(std::memory_order_acquire) || !impl_ || impl_->inBusData.empty()) return 0;
    return impl_->inBusData[0].numChannels;
}

int32_t Vst3PluginInstance::outputChannelCount() const {
    std::lock_guard<std::mutex> lk(audioMutex_);
    if (!loaded_.load(std::memory_order_acquire) || !impl_ || impl_->outBusData.empty()) return 0;
    return impl_->outBusData[0].numChannels;
}

uint32_t Vst3PluginInstance::latencySamples() const {
    std::lock_guard<std::mutex> lk(audioMutex_);
    if (!loaded_.load(std::memory_order_acquire) || !impl_ || !impl_->processor) return 0;
    return vst3abi::sehGetLatency(impl_->processor);
}

int32_t Vst3PluginInstance::getParameterCount() const {
    std::lock_guard<std::mutex> lk(audioMutex_);
    if (!loaded_.load(std::memory_order_acquire) || !impl_ || !impl_->controller) return 0;
    return vst3abi::sehGetParamCount(impl_->controller);
}

bool Vst3PluginInstance::setParameterNormalized(uint32_t paramId, double valueNormalized) {
    std::lock_guard<std::mutex> lk(audioMutex_);
    if (!loaded_.load(std::memory_order_acquire) || !impl_ || !impl_->compHandler) return false;
    const double clamped = vst3abi::clampFiniteDouble(valueNormalized, 0.0, 1.0, 0.0);
    if (impl_->controller) {
        vst3abi::sehSetParamNorm(impl_->controller, paramId, clamped);
    }
    impl_->compHandler->queueParam(paramId, clamped);
    return true;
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
    vst3abi::vst3AcquireModuleInit(mod, initDll);

    auto* factory = vst3abi::sehGetFactory(getFactory);
    if (!factory) {
        vst3abi::vst3ReleaseModuleExit(mod, exitDll);
        FreeLibrary(mod);
        return false;
    }

    vst3abi::TUID cid{};
    bool hasCid = vst3abi::hexToUid(classIdHex, cid);
    if (!hasCid) {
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
        vst3abi::vst3ReleaseModuleExit(mod, exitDll);
        FreeLibrary(mod);
        return false;
    }

    vst3abi::IComponent* comp = nullptr;
    if (factory->createInstance(cid, reinterpret_cast<const char*>(vst3abi::kIComponentIID), reinterpret_cast<void**>(&comp)) != vst3abi::kResultOk || !comp) {
        factory->release();
        vst3abi::vst3ReleaseModuleExit(mod, exitDll);
        FreeLibrary(mod);
        return false;
    }

    auto* hostCtx = new vst3abi::SimpleHostContext();
    if (comp->initialize(hostCtx) != vst3abi::kResultOk) {
        comp->release();
        hostCtx->release();
        factory->release();
        vst3abi::vst3ReleaseModuleExit(mod, exitDll);
        FreeLibrary(mod);
        return false;
    }

    vst3abi::IAudioProcessor* proc = nullptr;
    if (comp->queryInterface(reinterpret_cast<const char*>(vst3abi::kIAudioProcessorIID), reinterpret_cast<void**>(&proc)) != vst3abi::kResultOk || !proc) {
        comp->terminate();
        comp->release();
        hostCtx->release();
        factory->release();
        vst3abi::vst3ReleaseModuleExit(mod, exitDll);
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
                if (ctrl->initialize(hostCtx) == vst3abi::kResultOk) {
                    sepCtrl = true;
                } else {
                    ctrl->release();
                    ctrl = nullptr;
                }
            }
        }
    }

    // Wire IComponentHandler so GUI knob/slider edits flow into IAudioProcessor::process()!
    auto* compHandler = new vst3abi::HostComponentHandler();
    if (ctrl) {
        ctrl->setComponentHandler(compHandler);
    }

    // Wire IConnectionPoint between processor & separate controller (enables live meters/presets/sync!)
    vst3abi::IConnectionPoint* compConn = nullptr;
    vst3abi::IConnectionPoint* ctrlConn = nullptr;
    if (sepCtrl && ctrl) {
        comp->queryInterface(reinterpret_cast<const char*>(vst3abi::kIConnectionPointIID), reinterpret_cast<void**>(&compConn));
        ctrl->queryInterface(reinterpret_cast<const char*>(vst3abi::kIConnectionPointIID), reinterpret_cast<void**>(&ctrlConn));
        if (compConn && ctrlConn) {
            compConn->connect(ctrlConn);
            ctrlConn->connect(compConn);
        }
        // Sync initial processor state -> controller
        auto* initStream = new vst3abi::MemoryBStream();
        if (vst3abi::sehGetCompState(comp, initStream) && !initStream->bytes().empty()) {
            initStream->rewind();
            vst3abi::sehSetCtrlCompState(ctrl, initStream);
        }
        initStream->release();
    }

    // Query actual audio bus counts (supports sidechain aux inputs & mono-only voice plugins!)
    const int32_t numInBuses = std::clamp(comp->getBusCount(0, 0), 0, Impl::kMaxBuses);
    const int32_t numOutBuses = std::clamp(comp->getBusCount(0, 1), 0, Impl::kMaxBuses);

    constexpr uint64_t kStereo = 3; // kSpeakerL | kSpeakerR
    constexpr uint64_t kMono = 1;   // kSpeakerM / kSpeakerL

    std::vector<uint64_t> inArrs(static_cast<size_t>(numInBuses), kStereo);
    std::vector<uint64_t> outArrs(static_cast<size_t>(numOutBuses), kStereo);
    for (int32_t b = 1; b < numInBuses; ++b) {
        uint64_t arr = kStereo;
        if (proc->getBusArrangement(0, b, arr) == vst3abi::kResultOk) inArrs[b] = arr;
    }
    for (int32_t b = 1; b < numOutBuses; ++b) {
        uint64_t arr = kStereo;
        if (proc->getBusArrangement(1, b, arr) == vst3abi::kResultOk) outArrs[b] = arr;
    }

    // Try stereo main bus first; gracefully fall back to mono-in/mono-out or mono-in/stereo-out if needed
    if (numInBuses > 0 || numOutBuses > 0) {
        vst3abi::TResult arrRes = proc->setBusArrangements(
            numInBuses > 0 ? inArrs.data() : nullptr, numInBuses,
            numOutBuses > 0 ? outArrs.data() : nullptr, numOutBuses);
        if (arrRes != vst3abi::kResultOk) {
            if (numInBuses > 0) inArrs[0] = kMono;
            if (numOutBuses > 0) outArrs[0] = kMono;
            arrRes = proc->setBusArrangements(
                numInBuses > 0 ? inArrs.data() : nullptr, numInBuses,
                numOutBuses > 0 ? outArrs.data() : nullptr, numOutBuses);
            if (arrRes != vst3abi::kResultOk && numOutBuses > 0) {
                outArrs[0] = kStereo;
                proc->setBusArrangements(
                    numInBuses > 0 ? inArrs.data() : nullptr, numInBuses,
                    outArrs.data(), numOutBuses);
            }
        }
    }

    const int32_t blockCap = std::max(maxBlockSize, 2048);
    const double sr = sampleRate > 8000.0 ? sampleRate : 48000.0;

    vst3abi::ProcessSetup setup{};
    setup.processMode = 0;        // Realtime
    setup.symbolicSampleSize = 0; // 32-bit float
    setup.maxSamplesPerBlock = blockCap;
    setup.sampleRate = sr;

    proc->setupProcessing(setup);

    // Activate main audio bus 0, deactivate aux buses 1..N-1
    for (int32_t b = 0; b < numInBuses; ++b) {
        comp->activateBus(0, 0, b, b == 0 ? 1 : 0);
    }
    for (int32_t b = 0; b < numOutBuses; ++b) {
        comp->activateBus(0, 1, b, b == 0 ? 1 : 0);
    }
    // Deactivate any MIDI/Event buses cleanly
    const int32_t numEvIn = comp->getBusCount(1, 0);
    for (int32_t b = 0; b < numEvIn; ++b) comp->activateBus(1, 0, b, 0);
    const int32_t numEvOut = comp->getBusCount(1, 1);
    for (int32_t b = 0; b < numEvOut; ++b) comp->activateBus(1, 1, b, 0);

    // Build exact AudioBusBuffers from negotiated BusInfo (fail cleanly if channelCount exceeds safe cap)
    auto buildBuses = [&](int32_t dir, int32_t busCount, std::vector<Impl::BusBuffers>& busData, std::vector<vst3abi::AudioBusBuffers>& busDesc) -> bool {
        busData.clear();
        busDesc.clear();
        busData.resize(static_cast<size_t>(busCount));
        busDesc.resize(static_cast<size_t>(busCount));
        for (int32_t b = 0; b < busCount; ++b) {
            vst3abi::BusInfo bi{};
            int32_t chs = 2;
            if (comp->getBusInfo(0, dir, b, bi) == vst3abi::kResultOk) {
                if (bi.channelCount < 0 || bi.channelCount > Impl::kMaxChPerBus) {
                    return false;
                }
                chs = bi.channelCount;
            }
            auto& bd = busData[b];
            bd.numChannels = chs;
            bd.channels.resize(static_cast<size_t>(chs));
            bd.ptrs.resize(static_cast<size_t>(chs), nullptr);
            for (int32_t c = 0; c < chs; ++c) {
                bd.channels[c].assign(static_cast<size_t>(blockCap), 0.0f);
                bd.ptrs[c] = bd.channels[c].data();
            }
            busDesc[b].numChannels = chs;
            busDesc[b].silenceFlags = (b == 0) ? 0ULL : ~0ULL;
            busDesc[b].channelBuffers32 = chs > 0 ? bd.ptrs.data() : nullptr;
        }
        return true;
    };

    std::vector<Impl::BusBuffers> inBusData, outBusData;
    std::vector<vst3abi::AudioBusBuffers> inBusDesc, outBusDesc;
    if (!buildBuses(0, numInBuses, inBusData, inBusDesc) ||
        !buildBuses(1, numOutBuses, outBusData, outBusDesc)) {
        if (compConn && ctrlConn) vst3abi::sehDisconnect(compConn, ctrlConn);
        if (ctrlConn) ctrlConn->release();
        if (compConn) compConn->release();
        if (ctrl) {
            vst3abi::sehClearHandler(ctrl);
            if (sepCtrl) vst3abi::sehTerminateBase(ctrl);
            ctrl->release();
        }
        proc->release();
        vst3abi::sehTerminateBase(comp);
        comp->release();
        compHandler->release();
        hostCtx->release();
        factory->release();
        vst3abi::vst3ReleaseModuleExit(mod, exitDll);
        FreeLibrary(mod);
        return false;
    }

    comp->setActive(1);
    proc->setProcessing(1);

    std::lock_guard<std::mutex> lk(audioMutex_);
    impl_->mod = mod;
    impl_->exitDll = exitDll;
    impl_->hostCtx = hostCtx;
    impl_->compHandler = compHandler;
    impl_->factory = factory;
    impl_->component = comp;
    impl_->processor = proc;
    impl_->controller = ctrl;
    impl_->compConn = compConn;
    impl_->ctrlConn = ctrlConn;
    impl_->separateController = sepCtrl;
    impl_->sampleRate = sr;
    impl_->maxBlockSize = blockCap;
    impl_->totalSamplesProcessed = 0;
    impl_->inBusData = std::move(inBusData);
    impl_->outBusData = std::move(outBusData);
    impl_->inBusDesc = std::move(inBusDesc);
    impl_->outBusDesc = std::move(outBusDesc);

    loaded_.store(true, std::memory_order_release);
    return true;
}

void Vst3PluginInstance::unload() {
    // Mark unloaded BEFORE closing editor so concurrent openEditor() cannot start a new thread!
    loaded_.store(false, std::memory_order_release);
    closeEditor();

    std::lock_guard<std::mutex> edLk(impl_->editorMutex_);
    std::lock_guard<std::mutex> lk(audioMutex_);

    if (impl_->processor) {
        vst3abi::sehSetProcessing(impl_->processor, 0);
    }
    if (impl_->component) {
        vst3abi::sehSetActive(impl_->component, 0);
    }
    if (impl_->compConn && impl_->ctrlConn) {
        vst3abi::sehDisconnect(impl_->compConn, impl_->ctrlConn);
    }
    if (impl_->ctrlConn) {
        impl_->ctrlConn->release();
        impl_->ctrlConn = nullptr;
    }
    if (impl_->compConn) {
        impl_->compConn->release();
        impl_->compConn = nullptr;
    }
    if (impl_->controller) {
        vst3abi::sehClearHandler(impl_->controller);
        if (impl_->separateController) {
            vst3abi::sehTerminateBase(impl_->controller);
        }
        impl_->controller->release();
        impl_->controller = nullptr;
    }
    if (impl_->processor) {
        impl_->processor->release();
        impl_->processor = nullptr;
    }
    if (impl_->component) {
        vst3abi::sehTerminateBase(impl_->component);
        impl_->component->release();
        impl_->component = nullptr;
    }
    if (impl_->compHandler) {
        impl_->compHandler->release();
        impl_->compHandler = nullptr;
    }
    if (impl_->factory) {
        impl_->factory->release();
        impl_->factory = nullptr;
    }
    if (impl_->hostCtx) {
        impl_->hostCtx->release();
        impl_->hostCtx = nullptr;
    }
    if (impl_->mod) {
        vst3abi::vst3ReleaseModuleExit(impl_->mod, impl_->exitDll);
        impl_->exitDll = nullptr;
        FreeLibrary(impl_->mod);
        impl_->mod = nullptr;
    } else {
        impl_->exitDll = nullptr;
    }
    impl_->inBusData.clear();
    impl_->outBusData.clear();
    impl_->inBusDesc.clear();
    impl_->outBusDesc.clear();
}

std::string Vst3PluginInstance::getStateBase64() {
    if (!loaded_.load(std::memory_order_acquire)) return {};
    std::lock_guard<std::mutex> lk(audioMutex_);
    if (!impl_->component) return {};

    auto* compStream = new vst3abi::MemoryBStream();
    vst3abi::sehGetCompState(impl_->component, compStream);
    const auto& compBytes = compStream->bytes();

    auto* ctrlStream = new vst3abi::MemoryBStream();
    if (impl_->controller) {
        vst3abi::sehGetCtrlState(impl_->controller, ctrlStream);
    }
    const auto& ctrlBytes = ctrlStream->bytes();

    if (compBytes.empty() && ctrlBytes.empty()) {
        compStream->release();
        ctrlStream->release();
        return {};
    }

    // Header: 'BSV3' + uint32 compLen + uint32 ctrlLen + compBytes + ctrlBytes
    const uint32_t compLen = static_cast<uint32_t>(compBytes.size());
    const uint32_t ctrlLen = static_cast<uint32_t>(ctrlBytes.size());
    std::vector<uint8_t> chunk(12 + compLen + ctrlLen);
    chunk[0] = 'B'; chunk[1] = 'S'; chunk[2] = 'V'; chunk[3] = '3';
    std::memcpy(chunk.data() + 4, &compLen, 4);
    std::memcpy(chunk.data() + 8, &ctrlLen, 4);
    if (compLen > 0) std::memcpy(chunk.data() + 12, compBytes.data(), compLen);
    if (ctrlLen > 0) std::memcpy(chunk.data() + 12 + compLen, ctrlBytes.data(), ctrlLen);

    compStream->release();
    ctrlStream->release();
    return vst3abi::base64Encode(chunk.data(), chunk.size());
}

bool Vst3PluginInstance::setStateBase64(const std::string& b64) {
    if (!loaded_.load(std::memory_order_acquire) || b64.empty()) return false;
    auto chunk = vst3abi::base64Decode(b64);
    if (chunk.size() < 12 || chunk[0] != 'B' || chunk[1] != 'S' || chunk[2] != 'V' || chunk[3] != '3') {
        return false;
    }
    uint32_t compLen = 0, ctrlLen = 0;
    std::memcpy(&compLen, chunk.data() + 4, 4);
    std::memcpy(&ctrlLen, chunk.data() + 8, 4);
    if (static_cast<size_t>(12) + compLen + ctrlLen > chunk.size()) return false;

    std::lock_guard<std::mutex> lk(audioMutex_);
    if (!impl_->component) return false;

    bool ok = false;
    if (compLen > 0) {
        std::vector<uint8_t> compBytes(chunk.begin() + 12, chunk.begin() + 12 + compLen);
        auto* compStream = new vst3abi::MemoryBStream(compBytes);
        ok = vst3abi::sehSetCompState(impl_->component, compStream);
        if (impl_->controller) {
            compStream->rewind();
            vst3abi::sehSetCtrlCompState(impl_->controller, compStream);
        }
        compStream->release();
    }
    if (ctrlLen > 0 && impl_->controller) {
        std::vector<uint8_t> ctrlBytes(chunk.begin() + 12 + compLen, chunk.begin() + 12 + compLen + ctrlLen);
        auto* ctrlStream = new vst3abi::MemoryBStream(ctrlBytes);
        if (vst3abi::sehSetCtrlState(impl_->controller, ctrlStream)) {
            ok = true;
        }
        ctrlStream->release();
    }
    return ok;
}

void Vst3PluginInstance::processInterleavedStereo(float* interleavedStereo, int32_t frames) {
    if (!loaded_.load(std::memory_order_acquire) || bypassed_.load(std::memory_order_acquire) || frames <= 0 || !interleavedStereo) {
        return;
    }
    std::unique_lock<std::mutex> lk(audioMutex_, std::try_to_lock);
    if (!lk.owns_lock() || !impl_->processor || impl_->inBusData.empty() || impl_->outBusData.empty()) {
        return;
    }

    int32_t remaining = frames;
    float* chunkPtr = interleavedStereo;
    bool firstChunk = true;

    while (remaining > 0) {
        const int32_t chunk = std::min(remaining, impl_->maxBlockSize);

        // 1. De-interleave & sanitize input into main input bus 0 (mono or stereo+)
        auto& mainIn = impl_->inBusData[0];
        if (mainIn.numChannels == 1) {
            float* in0 = mainIn.channels[0].data();
            for (int32_t i = 0; i < chunk; ++i) {
                float l = chunkPtr[i * 2];
                float r = chunkPtr[i * 2 + 1];
                float m = 0.5f * ((vst3abi::isFiniteFloatBits(l) ? l : 0.0f) +
                                  (vst3abi::isFiniteFloatBits(r) ? r : 0.0f));
                in0[i] = m;
            }
        } else if (mainIn.numChannels >= 2) {
            float* inL = mainIn.channels[0].data();
            float* inR = mainIn.channels[1].data();
            for (int32_t i = 0; i < chunk; ++i) {
                float l = chunkPtr[i * 2];
                float r = chunkPtr[i * 2 + 1];
                inL[i] = vst3abi::isFiniteFloatBits(l) ? l : 0.0f;
                inR[i] = vst3abi::isFiniteFloatBits(r) ? r : 0.0f;
            }
            for (int32_t c = 2; c < mainIn.numChannels; ++c) {
                std::memset(mainIn.channels[c].data(), 0, static_cast<size_t>(chunk) * sizeof(float));
            }
        }
        impl_->inBusDesc[0].silenceFlags = 0;

        // 2. Use true in-place main bus buffers when channel counts match (matches Cubase/Wave Link/JUCE
        //    and fixes in-place VST3 plugins like Voicemod Lil' Mod Voice FX that leave separate out buffers untouched!).
        //    When channel counts differ, pre-copy mainIn -> mainOut and zero extra output channels.
        auto& mainOut = impl_->outBusData[0];
        const bool useInPlace = (mainIn.numChannels == mainOut.numChannels && mainIn.numChannels > 0);
        if (useInPlace) {
            impl_->outBusDesc[0].channelBuffers32 = impl_->inBusDesc[0].channelBuffers32;
        } else {
            impl_->outBusDesc[0].channelBuffers32 = mainOut.numChannels > 0 ? mainOut.ptrs.data() : nullptr;
            for (int32_t c = 0; c < mainOut.numChannels; ++c) {
                if (c < mainIn.numChannels) {
                    std::memcpy(mainOut.channels[c].data(), mainIn.channels[c].data(), static_cast<size_t>(chunk) * sizeof(float));
                } else {
                    std::memset(mainOut.channels[c].data(), 0, static_cast<size_t>(chunk) * sizeof(float));
                }
            }
        }
        impl_->outBusDesc[0].silenceFlags = 0;

        // 3. Drain any pending GUI knob changes into IParameterChanges on the first chunk only
        if (firstChunk && impl_->compHandler) {
            impl_->compHandler->drainInto(impl_->inParamChanges);
        } else {
            impl_->inParamChanges.clear();
        }
        impl_->outParamChanges.clear();
        firstChunk = false;

        // 4. Populate ProcessContext with live sample clock & musical timeline
        auto& ctx = impl_->processCtx;
        ctx.sampleRate = impl_->sampleRate;
        ctx.projectTimeSamples = impl_->totalSamplesProcessed;
        ctx.continousTimeSamples = impl_->totalSamplesProcessed;
        ctx.systemTime = static_cast<int64_t>((static_cast<double>(impl_->totalSamplesProcessed) / impl_->sampleRate) * 1e9);
        const double beats = (static_cast<double>(impl_->totalSamplesProcessed) / impl_->sampleRate) * (ctx.tempo / 60.0);
        ctx.projectTimeMusic = beats;
        ctx.barPositionMusic = std::floor(beats / 4.0) * 4.0;

        vst3abi::ProcessData pd{};
        pd.processMode = 0;        // Realtime
        pd.symbolicSampleSize = 0; // 32-bit float
        pd.numSamples = chunk;
        pd.numInputs = static_cast<int32_t>(impl_->inBusDesc.size());
        pd.numOutputs = static_cast<int32_t>(impl_->outBusDesc.size());
        pd.inputs = impl_->inBusDesc.data();
        pd.outputs = impl_->outBusDesc.data();
        pd.inputParameterChanges = &impl_->inParamChanges;
        pd.outputParameterChanges = &impl_->outParamChanges;
        pd.processContext = &ctx;

        if (vst3abi::sehProcess(impl_->processor, pd)) {
            const uint64_t sFlags = impl_->outBusDesc[0].silenceFlags;
            auto& srcOut = useInPlace ? mainIn : mainOut;
            if (srcOut.numChannels == 1) {
                const bool ch0Silent = (sFlags & 1ULL) != 0;
                const float* out0 = srcOut.channels[0].data();
                for (int32_t i = 0; i < chunk; ++i) {
                    float m = ch0Silent ? 0.0f : out0[i];
                    m = vst3abi::isFiniteFloatBits(m) ? std::clamp(m, -4.0f, 4.0f) : 0.0f;
                    chunkPtr[i * 2] = m;
                    chunkPtr[i * 2 + 1] = m;
                }
            } else if (srcOut.numChannels >= 2) {
                const bool lSilent = (sFlags & 1ULL) != 0;
                const bool rSilent = (sFlags & 2ULL) != 0;
                const float* outL = srcOut.channels[0].data();
                const float* outR = srcOut.channels[1].data();
                for (int32_t i = 0; i < chunk; ++i) {
                    float l = lSilent ? 0.0f : outL[i];
                    float r = rSilent ? 0.0f : outR[i];
                    chunkPtr[i * 2] = vst3abi::isFiniteFloatBits(l) ? std::clamp(l, -4.0f, 4.0f) : 0.0f;
                    chunkPtr[i * 2 + 1] = vst3abi::isFiniteFloatBits(r) ? std::clamp(r, -4.0f, 4.0f) : 0.0f;
                }
            }
        }

        impl_->totalSamplesProcessed += chunk;
        chunkPtr += chunk * 2;
        remaining -= chunk;
    }
}

bool Vst3PluginInstance::openEditor(const std::wstring& title) {
    std::lock_guard<std::mutex> edLk(impl_->editorMutex_);
    if (!loaded_.load(std::memory_order_acquire) || !impl_->controller) return false;
    if (impl_->editorOpen.load(std::memory_order_acquire)) {
        HWND hw = nullptr;
        {
            std::lock_guard<std::mutex> slk(impl_->editorStateMutex_);
            hw = impl_->editorHwnd;
        }
        if (hw && IsWindow(hw)) {
            ShowWindow(hw, SW_RESTORE);
            SetForegroundWindow(hw);
            return true;
        }
    }

    // Join any finished previous editor thread cleanly
    if (impl_->editorThread.joinable()) {
        impl_->editorCloseRequested.store(true, std::memory_order_release);
        HWND hw = nullptr;
        {
            std::lock_guard<std::mutex> slk(impl_->editorStateMutex_);
            hw = impl_->editorHwnd;
        }
        if (hw && IsWindow(hw)) PostMessageW(hw, WM_CLOSE, 0, 0);
        impl_->editorThread.join();
    }

    impl_->editorCloseRequested.store(false, std::memory_order_release);
    impl_->editorOpen.store(true, std::memory_order_release);
    std::wstring winTitle = title.empty() ? L"VST3 Plugin Editor" : title;

    impl_->editorThread = std::thread([this, winTitle]() {
        OleInitialize(nullptr);
        vst3abi::ensureEditorClassRegistered();

        vst3abi::IPlugView* view = (!impl_->editorCloseRequested.load(std::memory_order_acquire) && impl_->controller)
            ? vst3abi::sehCreateView(impl_->controller)
            : nullptr;
        if (!view) {
            impl_->editorOpen.store(false, std::memory_order_release);
            OleUninitialize();
            return;
        }

        if (view->isPlatformTypeSupported("HWND") != vst3abi::kResultOk) {
            view->release();
            impl_->editorOpen.store(false, std::memory_order_release);
            OleUninitialize();
            return;
        }

        vst3abi::ViewRect vr{0, 0, 640, 420};
        vst3abi::sehGetViewSize(view, &vr);
        int w = std::max<int>(200, vr.right - vr.left);
        int h = std::max<int>(120, vr.bottom - vr.top);

        bool canResize = vst3abi::sehCanResize(view);

        DWORD style = WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX;
        if (canResize) style |= WS_THICKFRAME | WS_MAXIMIZEBOX;

        vst3abi::EditorWindowState winState{};
        winState.view = view;
        winState.style = style;
        winState.resizable = canResize;

        RECT rc{0, 0, w, h};
        AdjustWindowRect(&rc, style, FALSE);
        HWND hwnd = CreateWindowExW(
            0, L"BssVst3EditorHostClass", winTitle.c_str(),
            style | WS_VISIBLE,
            CW_USEDEFAULT, CW_USEDEFAULT,
            rc.right - rc.left, rc.bottom - rc.top,
            nullptr, nullptr, GetModuleHandleW(nullptr), &winState);

        if (hwnd) {
            vst3abi::applyDarkTitlebar(hwnd);
            bool abortBeforeLoop = false;
            {
                std::lock_guard<std::mutex> slk(impl_->editorStateMutex_);
                impl_->editorHwnd = hwnd;
                abortBeforeLoop = impl_->editorCloseRequested.load(std::memory_order_acquire);
            }

            if (!abortBeforeLoop) {
                auto* frame = new vst3abi::SimplePlugFrame(hwnd, &winState);
                view->setFrame(frame);

                if (vst3abi::sehAttachView(view, hwnd)) {
                    winState.attached = true;
                    MSG msg{};
                    while (!impl_->editorCloseRequested.load(std::memory_order_acquire) &&
                           GetMessageW(&msg, nullptr, 0, 0) > 0) {
                        TranslateMessage(&msg);
                        DispatchMessageW(&msg);
                        if (!IsWindow(hwnd)) break;
                    }
                    // VST3 ABI contract: detach plug-in view BEFORE destroying parent HWND!
                    winState.attached = false;
                    vst3abi::sehRemoveView(view);
                }

                view->setFrame(nullptr);
                frame->detach();
                frame->release();
            }

            {
                std::lock_guard<std::mutex> slk(impl_->editorStateMutex_);
                impl_->editorHwnd = nullptr;
            }
            if (IsWindow(hwnd)) {
                SetWindowLongPtrW(hwnd, GWLP_USERDATA, 0);
                DestroyWindow(hwnd);
            }
        }

        view->release();
        impl_->editorOpen.store(false, std::memory_order_release);
        OleUninitialize();
    });

    return true;
}

void Vst3PluginInstance::closeEditor() {
    std::lock_guard<std::mutex> edLk(impl_->editorMutex_);
    impl_->editorCloseRequested.store(true, std::memory_order_release);
    {
        std::lock_guard<std::mutex> slk(impl_->editorStateMutex_);
        if (impl_->editorHwnd && IsWindow(impl_->editorHwnd)) {
            PostMessageW(impl_->editorHwnd, WM_CLOSE, 0, 0);
        }
    }
    if (impl_->editorThread.joinable()) {
        impl_->editorThread.join();
    }
    impl_->editorOpen.store(false, std::memory_order_release);
}

std::vector<BssVstPluginInfo> scanVst3Plugins(const std::wstring& extraDirsSemicolonSep) {
    std::vector<BssVstPluginInfo> out;
    std::vector<fs::path> roots;
    roots.emplace_back(L"C:\\Program Files\\Common Files\\VST3");

    // Also scan standard user-level VST3 folder (%LOCALAPPDATA%\Programs\Common\VST3)
    wchar_t* localAppData = nullptr;
    if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_LocalAppData, 0, nullptr, &localAppData)) && localAppData) {
        roots.emplace_back(fs::path(localAppData) / L"Programs" / L"Common" / L"VST3");
        CoTaskMemFree(localAppData);
    }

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
                if (entry.path().parent_path().filename() == L"x86_64-win") continue;
                candidates.push_back(entry.path());
            }
        }
    }

    std::unordered_set<std::string> seenCids;

    for (const auto& cand : candidates) {
        std::wstring bin = vst3abi::resolveVst3BinaryPath(cand);
        if (bin.empty()) continue;

        HMODULE mod = LoadLibraryExW(bin.c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
        if (!mod) continue;

        auto initDll = reinterpret_cast<vst3abi::InitDllFn>(GetProcAddress(mod, "InitDll"));
        auto exitDll = reinterpret_cast<vst3abi::ExitDllFn>(GetProcAddress(mod, "ExitDll"));
        auto getFactory = reinterpret_cast<vst3abi::GetPluginFactoryFn>(GetProcAddress(mod, "GetPluginFactory"));

        if (getFactory) {
            vst3abi::vst3AcquireModuleInit(mod, initDll);
            if (auto* factory = vst3abi::sehGetFactory(getFactory)) {
                vst3abi::PFactoryInfo fi{};
                vst3abi::sehGetFactoryInfo(factory, &fi);
                const std::wstring facVendor = toWide(fi.vendor);

                vst3abi::IPluginFactory2* fac2 = vst3abi::sehQueryFactory2(factory);
                const int32_t cnt = vst3abi::sehCountClasses(factory);

                for (int32_t i = 0; i < cnt; ++i) {
                    vst3abi::PClassInfo ci{};
                    if (!vst3abi::sehGetClassInfo(factory, i, &ci)) continue;
                    if (std::strcmp(ci.category, "Audio Module Class") != 0) continue;

                    std::string hex = vst3abi::uidToHex(ci.cid);
                    if (!seenCids.insert(hex).second) continue; // Deduplicate identical CIDs

                    BssVstPluginInfo info{};
                    copyW(info.path, BSS_MAX_STR, cand.wstring());
                    copyW(info.name, BSS_MAX_STR, toWide(ci.name));
                    copyW(info.vendor, BSS_MAX_STR, facVendor);

                    if (fac2) {
                        vst3abi::PClassInfo2 ci2{};
                        if (vst3abi::sehGetClassInfo2(fac2, i, &ci2) && ci2.vendor[0]) {
                            copyW(info.vendor, BSS_MAX_STR, toWide(ci2.vendor));
                        }
                    }

                    std::strncpy(info.classIdHex, hex.c_str(), sizeof(info.classIdHex) - 1);
                    out.push_back(info);
                }

                if (fac2) fac2->release();
                factory->release();
            }
            vst3abi::vst3ReleaseModuleExit(mod, exitDll);
        }
        FreeLibrary(mod);
    }

    std::sort(out.begin(), out.end(), [](const BssVstPluginInfo& a, const BssVstPluginInfo& b) {
        return _wcsicmp(a.name, b.name) < 0;
    });

    return out;
}

} // namespace bss
