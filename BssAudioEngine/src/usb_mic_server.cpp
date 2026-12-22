#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>

#include "usb_mic_server.h"
#include "resampler.h"

#include <avrt.h>
#include <immintrin.h>
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <cwctype>
#include <deque>
#include <condition_variable>

namespace bss {

namespace {

inline uint16_t be16(uint16_t v) { return _byteswap_ushort(v); }
inline uint32_t be32(uint32_t v) { return _byteswap_ulong(v); }

constexpr uint32_t kMaxControlBuf = 65536;
constexpr uint32_t kMaxIsoPkts = 256;
constexpr uint32_t kMaxIsoBuf = 65536;
constexpr uint32_t kMaxIsoPktLen = 1024;

bool recvAll(SOCKET s, void* buf, size_t n) {
    uint8_t* p = static_cast<uint8_t*>(buf);
    while (n > 0) {
        int r = recv(s, reinterpret_cast<char*>(p), static_cast<int>(std::min<size_t>(n, 65536)), 0);
        if (r <= 0) return false;
        p += r;
        n -= static_cast<size_t>(r);
    }
    return true;
}

bool sendAll(SOCKET s, const void* buf, size_t n) {
    const uint8_t* p = static_cast<const uint8_t*>(buf);
    while (n > 0) {
        int r = send(s, reinterpret_cast<const char*>(p), static_cast<int>(std::min<size_t>(n, 65536)), 0);
        if (r <= 0) return false;
        p += r;
        n -= static_cast<size_t>(r);
    }
    return true;
}

std::vector<uint8_t> makeUsbStringDesc(const std::wstring& s) {
    const size_t chars = std::min<size_t>(s.size(), 126);
    std::vector<uint8_t> d(2 + chars * 2);
    d[0] = static_cast<uint8_t>(d.size());
    d[1] = 0x03; // STRING
    for (size_t i = 0; i < chars; ++i) {
        const uint16_t ch = static_cast<uint16_t>(s[i]);
        d[2 + i * 2] = static_cast<uint8_t>(ch & 0xFF);
        d[2 + i * 2 + 1] = static_cast<uint8_t>(ch >> 8);
    }
    return d;
}

std::wstring toUpperW(const std::wstring& s) {
    std::wstring out = s;
    for (auto& c : out) c = static_cast<wchar_t>(std::towupper(c));
    return out;
}

struct IsoPkt {
    uint32_t offset = 0;
    uint32_t length = 0;
    uint32_t actual = 0;
    int32_t status = 0;
};

// Zero-alloc inline packet buffer (Windows usbaudio.sys submits 8-10 ISO packets per 10ms URB;
// inline 32-slot storage eliminates ~900 heap allocs/sec across all virtual USB devices!)
struct InlineIsoPkts {
    static constexpr uint32_t kInlineCap = 32;
    IsoPkt inlineBuf[kInlineCap]{};
    std::vector<IsoPkt> overflow;
    uint32_t count = 0;

    void resize(uint32_t n) {
        count = n;
        if (n > kInlineCap) {
            overflow.resize(n);
        } else if (!overflow.empty()) {
            overflow.clear();
        }
    }
    IsoPkt* data() { return (count <= kInlineCap) ? inlineBuf : overflow.data(); }
    const IsoPkt* data() const { return (count <= kInlineCap) ? inlineBuf : overflow.data(); }
    uint32_t size() const { return count; }
};

struct IsoClientConn {
    SOCKET sock = INVALID_SOCKET;
    std::mutex sendMutex;
    std::atomic<bool> alive{true};
    // Raw pointer is kept alive by the shared_ptr<MicSlot> held in handleClientSocket / ScheduledIsoUrb
    void* slotRaw = nullptr;
};

bool sendRetSubmitToConn(IsoClientConn& conn, uint32_t seq, int32_t status, uint32_t actualLen,
                         bool isIso, uint32_t startFrame,
                         const uint8_t* payload, size_t payloadLen,
                         const IsoPkt* pkts, size_t pktCount,
                         std::vector<uint8_t>& frameOut) {
    if (payloadLen > kMaxControlBuf || pktCount > kMaxIsoPkts) return false;
    if ((payloadLen > 0 && !payload) || (pktCount > 0 && !pkts)) return false;
    frameOut.resize(48 + payloadLen + pktCount * 16);
    std::memset(frameOut.data(), 0, 48);
    auto w32 = [&](size_t off, uint32_t v) { uint32_t b = be32(v); std::memcpy(frameOut.data() + off, &b, 4); };
    w32(0, 0x00000003); // RET_SUBMIT
    w32(4, seq);
    w32(20, static_cast<uint32_t>(status));
    w32(24, actualLen);
    w32(28, isIso ? startFrame : 0);
    w32(32, isIso ? static_cast<uint32_t>(pktCount) : 0xFFFFFFFFu);
    w32(36, 0);
    if (payload && payloadLen > 0) std::memcpy(frameOut.data() + 48, payload, payloadLen);
    size_t off = 48 + payloadLen;
    for (size_t i = 0; i < pktCount; ++i) {
        w32(off, pkts[i].offset);
        w32(off + 4, pkts[i].length);
        w32(off + 8, pkts[i].actual);
        w32(off + 12, static_cast<uint32_t>(pkts[i].status));
        off += 16;
    }
    std::lock_guard<std::mutex> slk(conn.sendMutex);
    if (!conn.alive.load(std::memory_order_acquire)) return false;
    if (!sendAll(conn.sock, frameOut.data(), frameOut.size())) {
        conn.alive.store(false, std::memory_order_release);
        shutdown(conn.sock, SD_BOTH);
        return false;
    }
    return true;
}

} // namespace

struct UsbMicServer::PacerState {
    struct ScheduledUrb {
        std::shared_ptr<IsoClientConn> conn;
        std::shared_ptr<UsbMicServer::MicSlot> slot;
        uint32_t seq = 0;
        uint32_t startFrame = 0;
        uint32_t numPkts = 0;
        uint32_t totalBytes = 0;
        bool isOut = false;
        int64_t completeTick = 0;
        InlineIsoPkts pkts;
    };
    struct MinHeapCmp {
        bool operator()(const ScheduledUrb& a, const ScheduledUrb& b) const {
            return a.completeTick > b.completeTick; // earliest deadline at front()
        }
    };

    std::mutex mutex;
    std::vector<ScheduledUrb> heap;
    HANDLE wakeEvent = nullptr;

    PacerState() {
        heap.reserve(64);
        wakeEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    }
    ~PacerState() {
        if (wakeEvent) CloseHandle(wakeEvent);
    }
};

struct UsbMicServer::MicSlot {
    int32_t mixId = 0;      // mixId when !isPlaybackSink, channelId when isPlaybackSink
    int32_t slotNum = 1;    // 1..15 for mics (bus 1-1..1-15), 16..30 for playback sinks (bus 1-16..1-30)
    bool isPlaybackSink = false;
    std::string busId;
    uint16_t vid = 0x1209;
    uint16_t pid = 0xB501;

    mutable std::mutex metaMutex;
    std::wstring mixName;
    std::wstring endpointId;
    std::vector<uint8_t> devDesc;
    std::vector<uint8_t> cfgDesc;
    std::vector<uint8_t> str0{4, 0x03, 0x09, 0x04};
    std::vector<uint8_t> str1; // Manufacturer: "BSS Virtual Audio"
    std::vector<uint8_t> str2; // Product: mixName / channelName
    std::vector<uint8_t> str3; // Serial: "BSS-MIC-XXXX" or "BSS-CH-XXXX"

    // Lock-free 48kHz stereo ring buffer (~340ms capacity)
    StereoRingBuffer ring{16384};
    bool sinkPrimed = false;
    bool sinkNeedsFadeIn = true;
    bool sinkDriftActive = false;
    bool micNeedsFadeIn = true;
    std::atomic<bool> sinkResetPending{false};

    // Continuous Hermite resamplers for non-48kHz engine rates & +-0.25% ASRC clock-drift tracking
    StereoResampler sinkResampler;
    std::vector<float> sinkResampQueue;
    std::vector<float> sinkResampTmp;
    std::vector<float> sinkRawTmp;
    int32_t sinkResampRate = 48000;

    StereoResampler micResampler;
    std::vector<float> micResampTmp;
    int32_t micResampRate = 48000;

    // USB streaming state
    std::atomic<uint8_t> configuration{0};
    std::atomic<uint8_t> altSetting1{0};
    std::atomic<bool> usbMute{false};
    std::atomic<int16_t> usbVolume{0};
    std::atomic<bool> active{true};
    std::atomic<bool> attached{false};
    std::atomic<bool> attachInFlight{false};
    std::atomic<bool> micResetPending{false};
    std::atomic<uint64_t> lastIsoOutTickMs{0};
    std::atomic<uintptr_t> clientSock{~uintptr_t(0)};

    void buildDescriptorsLocked() {
        devDesc = {
            18, 0x01,
            0x10, 0x01, // USB 1.1 Full-Speed
            0x00, 0x00, 0x00,
            64,
            static_cast<uint8_t>(vid & 0xFF), static_cast<uint8_t>(vid >> 8),
            static_cast<uint8_t>(pid & 0xFF), static_cast<uint8_t>(pid >> 8),
            0x00, 0x01,
            1, 2, 3,
            1
        };

        if (!isPlaybackSink) {
            // Capture-Only UAC1 USB Microphone (48kHz 16-bit Stereo, ISO IN EP 0x81, 192 bytes/ms)
            cfgDesc = {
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
        } else {
            // Playback-Only UAC1 USB Speaker/Output Sink (48kHz 16-bit Stereo, ISO OUT EP 0x01, 192 bytes/ms)
            // Shows up natively in Windows / Discord / Games Output Device pickers as "<ChannelName> (BSS Virtual Audio)"!
            cfgDesc = {
                9, 0x02, 0, 0, 2, 1, 0, 0x80, 50,
                9, 0x04, 0, 0, 0, 0x01, 0x01, 0x00, 0,
                9, 0x24, 0x01, 0x00, 0x01, 40, 0, 1, 1,
                12, 0x24, 0x02, 1, 0x01, 0x01, 0, 2, 0x03, 0x00, 0, 0, // IT1: USB Streaming (0x0101), 2ch Stereo
                10, 0x24, 0x06, 2, 1, 1, 0x03, 0x00, 0x00, 0,           // FU2: Mute + Master Vol
                9, 0x24, 0x03, 3, 0x01, 0x03, 0, 2, 0,                  // OT3: Speaker (0x0301)
                9, 0x04, 1, 0, 0, 0x01, 0x02, 0x00, 0,                  // IF1 Alt0: Zero-bandwidth
                9, 0x04, 1, 1, 1, 0x01, 0x02, 0x00, 0,                  // IF1 Alt1: Active ISO OUT
                7, 0x24, 0x01, 1, 1, 0x01, 0x00,                        // AS General: bTerminalLink = IT1, PCM
                11, 0x24, 0x02, 1, 2, 2, 16, 1, 0x80, 0xBB, 0x00,       // Format Type I: 2ch 16-bit 48kHz
                9, 0x05, 0x01, 0x09, 0xC0, 0x00, 1, 0, 0,               // EP 0x01 OUT, Iso Adaptive, 192B/ms
                7, 0x25, 0x01, 0, 0, 0, 0
            };
        }
        const uint16_t tot = static_cast<uint16_t>(cfgDesc.size());
        cfgDesc[2] = static_cast<uint8_t>(tot & 0xFF);
        cfgDesc[3] = static_cast<uint8_t>(tot >> 8);

        // Windows usbaudio.sys uses USB iProduct (str2) as PKEY_DeviceInterface_FriendlyName —
        // the parenthesized brand suffix in "<DeviceDesc> (<InterfaceFriendlyName>)".
        // Setting iProduct = "BSS Virtual Audio" guarantees every virtual output & mic displays
        // cleanly as "<Channel/Mix Name> (BSS Virtual Audio)" even without Administrator rights!
        str1 = makeUsbStringDesc(L"BSS Virtual Audio");
        str2 = makeUsbStringDesc(L"BSS Virtual Audio");
        wchar_t ser[32]{};
        std::swprintf(ser, 32, isPlaybackSink ? L"BSS-CH-%04d" : L"BSS-MIC-%04d", mixId);
        str3 = makeUsbStringDesc(ser);
    }

    void writePcm16(const std::vector<uint8_t>& payload, const IsoPkt* pkts, size_t pktCount, std::vector<float>& scratch) {
        // Always ingest BSS Virtual Playback Sink PCM at full unity (0 dB) gain!
        // Windows usbaudio.sys can send stale/low Feature Unit 2 volume or mute on fresh installs;
        // BSS's own mixer faders & mute buttons are the sole volume authority for virtual channel buses.
        constexpr float kInv32768 = 1.0f / 32768.0f;

        auto pushBytes = [&](const uint8_t* ptr, size_t len) {
            const size_t frames = len / 4;
            if (frames == 0) return;
            lastIsoOutTickMs.store(GetTickCount64(), std::memory_order_relaxed);
            if (scratch.size() < frames * 2) scratch.resize(frames * 2);
            const int16_t* in = reinterpret_cast<const int16_t*>(ptr);
            const size_t total = frames * 2;
            const __m256 vScale = _mm256_set1_ps(kInv32768);
            size_t i = 0;
            for (; i + 8 <= total; i += 8) {
                __m128i s16 = _mm_loadu_si128(reinterpret_cast<const __m128i*>(in + i));
                __m256i s32 = _mm256_cvtepi16_epi32(s16);
                __m256 f32 = _mm256_mul_ps(_mm256_cvtepi32_ps(s32), vScale);
                _mm256_storeu_ps(scratch.data() + i, f32);
            }
            for (; i < total; ++i) {
                scratch[i] = static_cast<float>(in[i]) * kInv32768;
            }
            // Producer thread NEVER calls ring.discard() (which mutates consumer readPos_!).
            // Consumer (pullChannelSinkAudio) tracks drift smoothly via +-0.25% ASRC.
            ring.write(scratch.data(), frames);
        };

        if (pkts && pktCount > 0) {
            for (size_t i = 0; i < pktCount; ++i) {
                const auto& p = pkts[i];
                if (p.length >= 4 && static_cast<size_t>(p.offset) + p.length <= payload.size()) {
                    pushBytes(payload.data() + p.offset, p.length);
                }
            }
        } else if (payload.size() >= 4) {
            pushBytes(payload.data(), payload.size());
        }
    }

    void readPcm16(uint8_t* dst, size_t bytes, std::vector<float>& scratch) {
        if (micResetPending.exchange(false, std::memory_order_acquire)) {
            ring.clear();
            micNeedsFadeIn = true;
        }
        if (usbMute.load(std::memory_order_relaxed)) {
            std::memset(dst, 0, bytes);
            return;
        }
        const size_t frames = bytes / 4;
        const size_t remBytes = bytes % 4;
        if (remBytes > 0) {
            std::memset(dst + frames * 4, 0, remBytes);
        }
        if (frames == 0) return;

        // Keep virtual mic latency tight (~20-50ms) with smooth crossfade if extreme drift occurs
        const size_t avail = ring.availableRead();
        if (avail == 0) {
            micNeedsFadeIn = true;
            std::memset(dst, 0, bytes);
            return;
        }
        float fadeTail[64 * 2]{};
        size_t crossfadeLen = 0;
        if (avail > 3200) {
            const size_t excess = avail - 1200;
            crossfadeLen = std::min<size_t>(64, excess);
            if (crossfadeLen > 0) {
                ring.read(fadeTail, crossfadeLen);
                if (excess > crossfadeLen) ring.discard(excess - crossfadeLen);
            }
        }

        if (scratch.size() < frames * 2) scratch.resize(frames * 2);
        const size_t got = ring.read(scratch.data(), frames);
        if (crossfadeLen > 0 && got > 0) {
            const size_t n = std::min(crossfadeLen, got);
            for (size_t i = 0; i < n; ++i) {
                const float alpha = static_cast<float>(i) / static_cast<float>(n);
                scratch[i * 2]     = fadeTail[i * 2]     * (1.0f - alpha) + scratch[i * 2]     * alpha;
                scratch[i * 2 + 1] = fadeTail[i * 2 + 1] * (1.0f - alpha) + scratch[i * 2 + 1] * alpha;
            }
        }
        if (micNeedsFadeIn && got > 0) {
            const size_t fade = std::min<size_t>(got, 48);
            for (size_t i = 0; i < fade; ++i) {
                const float g = static_cast<float>(i) / static_cast<float>(fade);
                scratch[i * 2] *= g;
                scratch[i * 2 + 1] *= g;
            }
            micNeedsFadeIn = false;
        }
        if (got < frames && got > 0) {
            const size_t fade = std::min<size_t>(got, 48);
            for (size_t i = 0; i < fade; ++i) {
                const size_t idx = got - fade + i;
                const float g = 1.0f - static_cast<float>(i) / static_cast<float>(fade);
                scratch[idx * 2] *= g;
                scratch[idx * 2 + 1] *= g;
            }
            micNeedsFadeIn = true;
        }
        int16_t* out = reinterpret_cast<int16_t*>(dst);
        const size_t total = got * 2;
        const __m256 vMin = _mm256_set1_ps(-1.0f);
        const __m256 vMax = _mm256_set1_ps(1.0f);
        const __m256 vScale = _mm256_set1_ps(32767.0f);
        const __m256i expMask = _mm256_set1_epi32(0x7F800000);
        size_t i = 0;
        for (; i + 8 <= total; i += 8) {
            __m256i vi = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(scratch.data() + i));
            __m256i nonFin = _mm256_cmpeq_epi32(_mm256_and_si256(vi, expMask), expMask);
            __m256 f = _mm256_castsi256_ps(_mm256_andnot_si256(nonFin, vi));
            f = _mm256_mul_ps(_mm256_max_ps(vMin, _mm256_min_ps(vMax, f)), vScale);
            __m256i s32 = _mm256_cvtps_epi32(f);
            __m128i lo = _mm256_castsi256_si128(s32);
            __m128i hi = _mm256_extracti128_si256(s32, 1);
            __m128i s16 = _mm_packs_epi32(lo, hi);
            _mm_storeu_si128(reinterpret_cast<__m128i*>(out + i), s16);
        }
        for (; i < total; ++i) {
            const float raw = scratch[i];
            uint32_t bits;
            std::memcpy(&bits, &raw, sizeof(bits));
            const float v = ((bits & 0x7F800000u) != 0x7F800000u) ? std::clamp(raw, -1.0f, 1.0f) : 0.0f;
            out[i] = static_cast<int16_t>(std::lrintf(v * 32767.0f));
        }
        if (got < frames) {
            std::memset(out + got * 2, 0, (frames - got) * 4);
        }
    }
};

UsbMicServer::UsbMicServer(SessionRouter& router) : router_(router) {
    usbipExe_ = findUsbipExe();
}

UsbMicServer::~UsbMicServer() {
    stop();
}

std::wstring UsbMicServer::findUsbipExe() {
    // 1. Prefer app-bundled usbip.exe (<exe_dir>\usbip\usbip.exe) installed by BettterSoundSystem-Setup.msi
    wchar_t modPath[MAX_PATH]{};
    DWORD n = GetModuleFileNameW(nullptr, modPath, MAX_PATH);
    if (n > 0 && n < MAX_PATH) {
        std::wstring dir(modPath, n);
        size_t sep = dir.find_last_of(L"\\/");
        if (sep != std::wstring::npos) {
            const std::wstring base = dir.substr(0, sep + 1);
            const std::wstring localCandidates[2] = {
                base + L"usbip.exe",
                base + L"usbip\\usbip.exe"
            };
            for (const auto& bundled : localCandidates) {
                DWORD attr = GetFileAttributesW(bundled.c_str());
                if (attr != INVALID_FILE_ATTRIBUTES && !(attr & FILE_ATTRIBUTE_DIRECTORY)) {
                    return bundled;
                }
            }
        }
    }

    // 2. Fall back to system-wide USBip installation
    static const wchar_t* kPaths[] = {
        L"C:\\Program Files\\USBip\\usbip.exe",
        L"C:\\Program Files (x86)\\USBip\\usbip.exe"
    };
    for (const wchar_t* p : kPaths) {
        DWORD attr = GetFileAttributesW(p);
        if (attr != INVALID_FILE_ATTRIBUTES && !(attr & FILE_ATTRIBUTE_DIRECTORY)) {
            return p;
        }
    }
    return {};
}

bool UsbMicServer::isDriverInstalled() {
    const std::wstring exe = findUsbipExe();
    if (exe.empty()) return false;
    uint32_t ec = 1;
    const std::string out = runHiddenProcess(L"\"" + exe + L"\" port", 2500, &ec);
    if (ec != 0) return false;
    // Guard against builds that print VHCI open errors while returning 0
    if (out.find("error") != std::string::npos || out.find("failed") != std::string::npos) {
        return false;
    }
    return true;
}

std::string UsbMicServer::runHiddenProcess(const std::wstring& cmdLine, uint32_t timeoutMs, uint32_t* outExitCode) {
    if (outExitCode) *outExitCode = 1;
    SECURITY_ATTRIBUTES sa{sizeof(sa), nullptr, TRUE};
    HANDLE hRead = nullptr, hWrite = nullptr;
    if (!CreatePipe(&hRead, &hWrite, &sa, 0)) return {};
    SetHandleInformation(hRead, HANDLE_FLAG_INHERIT, 0);

    STARTUPINFOW si{};
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESTDHANDLES | STARTF_USESHOWWINDOW;
    si.wShowWindow = SW_HIDE;
    si.hStdOutput = hWrite;
    si.hStdError = hWrite;

    PROCESS_INFORMATION pi{};
    std::wstring mutableCmd = cmdLine;
    BOOL ok = CreateProcessW(nullptr, mutableCmd.data(), nullptr, nullptr, TRUE,
                             CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi);
    CloseHandle(hWrite);

    std::string out;
    if (ok) {
        char buf[1024];
        DWORD readBytes = 0;
        const DWORD startTick = GetTickCount();
        while (true) {
            DWORD avail = 0;
            if (PeekNamedPipe(hRead, nullptr, 0, nullptr, &avail, nullptr) && avail > 0) {
                if (ReadFile(hRead, buf, sizeof(buf), &readBytes, nullptr) && readBytes > 0) {
                    out.append(buf, readBytes);
                }
            } else {
                if (WaitForSingleObject(pi.hProcess, 15) == WAIT_OBJECT_0) {
                    while (ReadFile(hRead, buf, sizeof(buf), &readBytes, nullptr) && readBytes > 0) {
                        out.append(buf, readBytes);
                    }
                    break;
                }
                if (GetTickCount() - startTick > timeoutMs) {
                    TerminateProcess(pi.hProcess, 1);
                    break;
                }
            }
        }
        if (outExitCode) {
            DWORD ec = 1;
            if (GetExitCodeProcess(pi.hProcess, &ec)) *outExitCode = static_cast<uint32_t>(ec);
        }
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
    }
    CloseHandle(hRead);
    return out;
}

void UsbMicServer::detachStaleBssPorts(const std::wstring& usbipExe) {
    if (usbipExe.empty()) return;
    const std::string listing = runHiddenProcess(L"\"" + usbipExe + L"\" port", 2500);
    int currentPort = -1;
    bool detachedAny = false;
    size_t pos = 0;
    while (pos < listing.size()) {
        size_t nl = listing.find('\n', pos);
        std::string line = (nl == std::string::npos) ? listing.substr(pos) : listing.substr(pos, nl - pos);
        pos = (nl == std::string::npos) ? listing.size() : nl + 1;

        if (line.rfind("Port ", 0) == 0) {
            currentPort = std::atoi(line.c_str() + 5);
        } else if (currentPort >= 0 && line.find("127.0.0.1:32450/") != std::string::npos) {
            runHiddenProcess(L"\"" + usbipExe + L"\" detach -p " + std::to_wstring(currentPort), 2500);
            detachedAny = true;
            currentPort = -1;
        }
    }
    if (detachedAny) {
        Sleep(300);
    }
}

int UsbMicServer::findAttachedPortForBusId(const std::wstring& usbipExe, const std::string& busId) {
    if (usbipExe.empty()) return -1;
    const std::string listing = runHiddenProcess(L"\"" + usbipExe + L"\" port", 2500);
    const std::string needle = "127.0.0.1:32450/" + busId;
    int currentPort = -1;
    size_t pos = 0;
    while (pos < listing.size()) {
        size_t nl = listing.find('\n', pos);
        std::string line = (nl == std::string::npos) ? listing.substr(pos) : listing.substr(pos, nl - pos);
        pos = (nl == std::string::npos) ? listing.size() : nl + 1;

        if (line.rfind("Port ", 0) == 0) {
            currentPort = std::atoi(line.c_str() + 5);
        } else if (currentPort >= 0) {
            size_t hit = line.find(needle);
            if (hit != std::string::npos) {
                const size_t after = hit + needle.size();
                // Require exact busId boundary so "1-1" NEVER matches "1-16" or "1-10"!
                if (after >= line.size() || !std::isdigit(static_cast<unsigned char>(line[after]))) {
                    return currentPort;
                }
            }
        }
    }
    return -1;
}

void UsbMicServer::reapCompletedThreadsLocked(
    std::vector<std::pair<std::thread, std::shared_ptr<std::atomic<bool>>>>& list) {
    for (auto it = list.begin(); it != list.end();) {
        if (it->second && it->second->load(std::memory_order_acquire)) {
            if (it->first.joinable()) it->first.join();
            it = list.erase(it);
        } else {
            ++it;
        }
    }
}

void UsbMicServer::spawnTrackedWorker(std::function<void()> fn) {
    std::lock_guard<std::mutex> lk(workerThreadsMutex_);
    reapCompletedThreadsLocked(workerThreads_);
    if (stopRequested_.load(std::memory_order_acquire)) return;
    auto done = std::make_shared<std::atomic<bool>>(false);
    std::thread t([f = std::move(fn), done]() {
        f();
        done->store(true, std::memory_order_release);
    });
    workerThreads_.emplace_back(std::move(t), std::move(done));
}

bool UsbMicServer::start() {
    if (running_.load(std::memory_order_acquire)) return true;
    usbipExe_ = findUsbipExe();
    if (usbipExe_.empty()) return false;

    WSADATA wsa{};
    if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0) return false;

    SOCKET ls = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (ls == INVALID_SOCKET) {
        WSACleanup();
        return false;
    }

    BOOL reuse = TRUE;
    setsockopt(ls, SOL_SOCKET, SO_REUSEADDR, reinterpret_cast<const char*>(&reuse), sizeof(reuse));
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(port_);
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);

    if (bind(ls, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0 || listen(ls, 32) != 0) {
        closesocket(ls);
        WSACleanup();
        return false;
    }

    listenSock_.store(static_cast<uintptr_t>(ls), std::memory_order_release);
    stopRequested_.store(false, std::memory_order_release);
    running_.store(true, std::memory_order_release);

    // Detach any orphaned BSS ports BEFORE accepting new connections so Windows PnP never sees duplicate VID/PID!
    const std::wstring exeCopy = usbipExe_;
    detachStaleBssPorts(exeCopy);
    pacer_ = std::make_unique<PacerState>();
    sharedPacerThread_ = std::thread(&UsbMicServer::sharedPacerThreadMain, this);
    acceptThread_ = std::thread(&UsbMicServer::acceptThreadMain, this);
    return true;
}

void UsbMicServer::stop() {
    if (!running_.load(std::memory_order_acquire)) return;
    stopRequested_.store(true, std::memory_order_release);

    // Detach all active BSS USB/IP ports cleanly so zero ghost mics linger in Windows
    detachStaleBssPorts(usbipExe_);

    // Close listening socket & all client sockets so blocking recv/accept exits immediately
    uintptr_t lsVal = listenSock_.exchange(~uintptr_t(0), std::memory_order_acq_rel);
    if (lsVal != ~uintptr_t(0)) {
        closesocket(static_cast<SOCKET>(lsVal));
    }

    {
        std::lock_guard<std::mutex> lk(slotsMutex_);
        for (auto& [_, slot] : slotsByMix_) {
            slot->active.store(false, std::memory_order_release);
        }
        for (auto& [_, slot] : slotsByChannel_) {
            slot->active.store(false, std::memory_order_release);
        }
    }
    {
        std::lock_guard<std::mutex> slk(activeSocketsMutex_);
        for (uintptr_t cs : activeClientSockets_) {
            shutdown(static_cast<SOCKET>(cs), SD_BOTH);
        }
    }

    if (acceptThread_.joinable()) acceptThread_.join();

    {
        std::vector<std::pair<std::thread, std::shared_ptr<std::atomic<bool>>>> toJoin;
        {
            std::lock_guard<std::mutex> lk(workerThreadsMutex_);
            toJoin.swap(workerThreads_);
        }
        for (auto& [t, _] : toJoin) {
            if (t.joinable()) t.join();
        }
    }

    {
        std::vector<std::pair<std::thread, std::shared_ptr<std::atomic<bool>>>> toJoin;
        {
            std::lock_guard<std::mutex> lk(clientThreadsMutex_);
            toJoin.swap(clientThreads_);
        }
        for (auto& [t, _] : toJoin) {
            if (t.joinable()) t.join();
        }
    }

    if (pacer_ && pacer_->wakeEvent) {
        SetEvent(pacer_->wakeEvent);
    }
    if (sharedPacerThread_.joinable()) {
        sharedPacerThread_.join();
    }
    pacer_.reset();

    {
        std::lock_guard<std::mutex> lk(slotsMutex_);
        slotsByMix_.clear();
        slotsByChannel_.clear();
        slotsByBusId_.clear();
    }

    running_.store(false, std::memory_order_release);
    WSACleanup();
}

bool UsbMicServer::enableForMix(int32_t mixId, const std::wstring& mixName) {
    if (stopRequested_.load(std::memory_order_acquire)) return false;
    if (!running_.load(std::memory_order_acquire)) {
        if (!start()) return false;
    }

    std::shared_ptr<MicSlot> slot;
    bool needAttach = false;
    {
        std::lock_guard<std::mutex> lk(slotsMutex_);
        if (stopRequested_.load(std::memory_order_acquire)) return false;
        auto it = slotsByMix_.find(mixId);
        if (it != slotsByMix_.end()) {
            slot = it->second;
            std::lock_guard<std::mutex> mlk(slot->metaMutex);
            if (slot->mixName != mixName) {
                slot->mixName = mixName;
                slot->buildDescriptorsLocked();
            }
            if (!slot->attached.load(std::memory_order_acquire) && !slot->attachInFlight.exchange(true, std::memory_order_acq_rel)) {
                needAttach = true;
            }
        } else {
            // Pick deterministic slot 1..15 for capture mics (bus 1-1..1-15, PID 0xB501..0xB50F)
            int32_t chosen = 1;
            bool foundFree = false;
            for (int32_t cand = 1; cand <= 15; ++cand) {
                std::string bid = "1-" + std::to_string(cand);
                if (slotsByBusId_.find(bid) == slotsByBusId_.end()) {
                    chosen = cand;
                    foundFree = true;
                    break;
                }
            }
            if (!foundFree) return false;
            slot = std::make_shared<MicSlot>();
            slot->mixId = mixId;
            slot->slotNum = chosen;
            slot->isPlaybackSink = false;
            slot->busId = "1-" + std::to_string(chosen);
            slot->pid = static_cast<uint16_t>(0xB500 + chosen);
            slot->mixName = mixName;
            slot->buildDescriptorsLocked();
            slot->attachInFlight.store(true, std::memory_order_release);

            slotsByMix_[mixId] = slot;
            slotsByBusId_[slot->busId] = slot;
            needAttach = true;
        }
    }

    if (needAttach) {
        spawnTrackedWorker([this, slot]() { attachWorker(slot); });
    } else if (slot) {
        // Already attached: live-rename endpoint
        renameForMix(mixId, mixName);
    }
    return true;
}

bool UsbMicServer::disableForMix(int32_t mixId) {
    std::shared_ptr<MicSlot> slot;
    {
        std::lock_guard<std::mutex> lk(slotsMutex_);
        auto it = slotsByMix_.find(mixId);
        if (it == slotsByMix_.end()) return false;
        slot = it->second;
        auto busIt = slotsByBusId_.find(slot->busId);
        if (busIt != slotsByBusId_.end() && busIt->second == slot) {
            slotsByBusId_.erase(busIt);
        }
        slotsByMix_.erase(it);
    }

    if (slot) {
        slot->active.store(false, std::memory_order_release);
        const std::wstring exe = usbipExe_;
        const std::string bid = slot->busId;
        spawnTrackedWorker([exe, bid, slot]() {
            int p = findAttachedPortForBusId(exe, bid);
            if (p >= 0) {
                runHiddenProcess(L"\"" + exe + L"\" detach -p " + std::to_wstring(p), 2500);
            }
            uintptr_t cs = slot->clientSock.load(std::memory_order_acquire);
            if (cs != ~uintptr_t(0)) {
                shutdown(static_cast<SOCKET>(cs), SD_BOTH);
            }
        });
    }
    return true;
}

bool UsbMicServer::renameForMix(int32_t mixId, const std::wstring& newName) {
    std::shared_ptr<MicSlot> slot;
    std::wstring epId;
    {
        std::lock_guard<std::mutex> lk(slotsMutex_);
        auto it = slotsByMix_.find(mixId);
        if (it == slotsByMix_.end()) return false;
        slot = it->second;
    }
    if (!slot) return false;
    {
        std::lock_guard<std::mutex> mlk(slot->metaMutex);
        slot->mixName = newName;
        slot->buildDescriptorsLocked();
        epId = slot->endpointId;
    }
    if (!epId.empty()) {
        router_.renameAudioEndpoint(epId, newName, L"BSS Virtual Audio");
    }
    return true;
}

bool UsbMicServer::enableChannelSink(int32_t channelId, const std::wstring& channelName) {
    if (stopRequested_.load(std::memory_order_acquire)) return false;
    if (!running_.load(std::memory_order_acquire)) {
        if (!start()) return false;
    }

    std::shared_ptr<MicSlot> slot;
    bool needAttach = false;
    {
        std::lock_guard<std::mutex> lk(slotsMutex_);
        if (stopRequested_.load(std::memory_order_acquire)) return false;
        auto it = slotsByChannel_.find(channelId);
        if (it != slotsByChannel_.end()) {
            slot = it->second;
            std::lock_guard<std::mutex> mlk(slot->metaMutex);
            if (slot->mixName != channelName) {
                slot->mixName = channelName;
                slot->buildDescriptorsLocked();
            }
            if (!slot->attached.load(std::memory_order_acquire) && !slot->attachInFlight.exchange(true, std::memory_order_acq_rel)) {
                needAttach = true;
            }
        } else {
            // Pick deterministic slot 16..30 for channel playback sinks (bus 1-16..1-30, PID 0xB601..0xB60F)
            int32_t chosen = 16;
            bool foundFree = false;
            for (int32_t cand = 16; cand <= 30; ++cand) {
                std::string bid = "1-" + std::to_string(cand);
                if (slotsByBusId_.find(bid) == slotsByBusId_.end()) {
                    chosen = cand;
                    foundFree = true;
                    break;
                }
            }
            if (!foundFree) return false;
            slot = std::make_shared<MicSlot>();
            slot->mixId = channelId;
            slot->slotNum = chosen;
            slot->isPlaybackSink = true;
            slot->busId = "1-" + std::to_string(chosen);
            slot->pid = static_cast<uint16_t>(0xB600 + (chosen - 15));
            slot->mixName = channelName;
            slot->buildDescriptorsLocked();
            slot->attachInFlight.store(true, std::memory_order_release);

            slotsByChannel_[channelId] = slot;
            slotsByBusId_[slot->busId] = slot;
            needAttach = true;
        }
    }

    if (needAttach) {
        spawnTrackedWorker([this, slot]() { attachWorker(slot); });
    } else if (slot) {
        renameChannelSink(channelId, channelName);
    }
    return true;
}

bool UsbMicServer::disableChannelSink(int32_t channelId) {
    std::shared_ptr<MicSlot> slot;
    {
        std::lock_guard<std::mutex> lk(slotsMutex_);
        auto it = slotsByChannel_.find(channelId);
        if (it == slotsByChannel_.end()) return false;
        slot = it->second;
        auto busIt = slotsByBusId_.find(slot->busId);
        if (busIt != slotsByBusId_.end() && busIt->second == slot) {
            slotsByBusId_.erase(busIt);
        }
        slotsByChannel_.erase(it);
    }

    if (slot) {
        slot->active.store(false, std::memory_order_release);
        const std::wstring exe = usbipExe_;
        const std::string bid = slot->busId;
        spawnTrackedWorker([exe, bid, slot]() {
            int p = findAttachedPortForBusId(exe, bid);
            if (p >= 0) {
                runHiddenProcess(L"\"" + exe + L"\" detach -p " + std::to_wstring(p), 2500);
            }
            uintptr_t cs = slot->clientSock.load(std::memory_order_acquire);
            if (cs != ~uintptr_t(0)) {
                shutdown(static_cast<SOCKET>(cs), SD_BOTH);
            }
        });
    }
    return true;
}

bool UsbMicServer::renameChannelSink(int32_t channelId, const std::wstring& newName) {
    std::shared_ptr<MicSlot> slot;
    std::wstring epId;
    {
        std::lock_guard<std::mutex> lk(slotsMutex_);
        auto it = slotsByChannel_.find(channelId);
        if (it == slotsByChannel_.end()) return false;
        slot = it->second;
    }
    if (!slot) return false;
    {
        std::lock_guard<std::mutex> mlk(slot->metaMutex);
        slot->mixName = newName;
        slot->buildDescriptorsLocked();
        epId = slot->endpointId;
    }
    if (!epId.empty()) {
        router_.renameAudioEndpoint(epId, newName, L"BSS Virtual Audio");
    }
    return true;
}

bool UsbMicServer::pullChannelSinkAudio(int32_t channelId, float* dstInterleavedStereo, size_t frames, int32_t engineSampleRate) {
    if (!running_.load(std::memory_order_relaxed) || !dstInterleavedStereo || frames == 0) return false;

    std::shared_ptr<MicSlot> slot;
    {
        std::unique_lock<std::mutex> lk(slotsMutex_, std::try_to_lock);
        if (!lk.owns_lock()) return false;
        auto it = slotsByChannel_.find(channelId);
        if (it == slotsByChannel_.end()) return false;
        slot = it->second;
    }
    if (!slot || !slot->attached.load(std::memory_order_relaxed)) return false;

    if (slot->sinkResetPending.exchange(false, std::memory_order_acquire)) {
        slot->ring.clear();
        slot->sinkPrimed = false;
        slot->sinkNeedsFadeIn = true;
        slot->sinkDriftActive = false;
        slot->sinkResampQueue.clear();
        slot->sinkResampler.reset(48000.0, static_cast<double>(std::max(engineSampleRate, 8000)));
        slot->sinkResampRate = engineSampleRate;
    }

    if (slot->sinkResampRate != engineSampleRate) {
        slot->sinkResampler.reset(48000.0, static_cast<double>(std::max(engineSampleRate, 8000)));
        slot->sinkResampQueue.clear();
        slot->sinkResampRate = engineSampleRate;
    }

    size_t avail = slot->ring.availableRead();
    const bool altActive = slot->altSetting1.load(std::memory_order_relaxed) != 0;
    const size_t queuedNow = slot->sinkResampQueue.size() / 2;
    if (avail == 0 && queuedNow == 0 && !altActive) {
        slot->sinkPrimed = false;
        slot->sinkNeedsFadeIn = true;
        slot->sinkDriftActive = false;
        return false;
    }

    // 25ms jitter pre-buffer cushion (~1200 frames @ 48kHz) when starting or recovering from underrun:
    // Windows usbaudio.sys delivers ISO OUT URBs in 10ms bursts; priming to 1200 frames ensures that
    // after reading the first 480-frame block, 720 frames remain (> kLowDrift = 672) so Block 2 never
    // false-triggers ASRC or underruns under heavy game CPU/GPU load!
    constexpr size_t kTargetFill = 1200; // 25ms @ 48kHz
    constexpr size_t kLowDrift = 672;    // 14ms @ 48kHz
    constexpr size_t kHighDrift = 2160;  // 45ms @ 48kHz
    const size_t minPrimeFrames = (engineSampleRate == 48000)
        ? std::max<size_t>(frames * 2 + 240, kTargetFill)
        : std::max<size_t>(static_cast<size_t>(std::ceil(frames * (48000.0 / std::max(engineSampleRate, 8000)))) * 2 + 240, kTargetFill);
    if (!slot->sinkPrimed) {
        if (altActive && avail < minPrimeFrames) {
            std::memset(dstInterleavedStereo, 0, frames * 2 * sizeof(float));
            return false;
        }
        if (avail == 0 && queuedNow == 0) {
            std::memset(dstInterleavedStereo, 0, frames * 2 * sizeof(float));
            return false;
        }
        slot->sinkPrimed = true;
        slot->sinkNeedsFadeIn = true;
        slot->sinkDriftActive = false;
        slot->sinkResampQueue.clear();
        slot->sinkResampler.reset(48000.0, static_cast<double>(std::max(engineSampleRate, 8000)));
    }

    if (avail == 0 && queuedNow == 0) {
        slot->sinkPrimed = false;
        slot->sinkNeedsFadeIn = true;
        slot->sinkDriftActive = false;
        slot->sinkResampQueue.clear();
        slot->sinkResampler.reset(48000.0, static_cast<double>(std::max(engineSampleRate, 8000)));
        std::memset(dstInterleavedStereo, 0, frames * 2 * sizeof(float));
        return false;
    }

    // Extreme safety trim (>140ms = 6720 frames, e.g. game loading-screen freeze) with smooth 64-sample overlap crossfade!
    float fadeTail[64 * 2]{};
    size_t crossfadeLen = 0;
    if (avail > 6720) {
        const size_t excess = avail - 1440; // target 30ms
        if (engineSampleRate == 48000) {
            crossfadeLen = std::min<size_t>(64, excess);
            if (crossfadeLen > 0) {
                slot->ring.read(fadeTail, crossfadeLen);
                if (excess > crossfadeLen) slot->ring.discard(excess - crossfadeLen);
            }
        } else {
            slot->ring.discard(excess);
            slot->sinkNeedsFadeIn = true;
        }
        slot->sinkResampQueue.clear();
        slot->sinkResampler.reset(48000.0, static_cast<double>(std::max(engineSampleRate, 8000)));
        slot->sinkDriftActive = false;
        avail = slot->ring.availableRead();
    }

    // Hysteresis ASRC clock-drift tracking (+-0.25% = +-4 cents, completely inaudible!):
    // Smoothly keeps USB ISO OUT ring fill near 25ms (1200 frames) with ZERO dropped samples or mid-game clicks,
    // while staying in 0.00% CPU zero-copy bypass whenever fill is in [14ms, 45ms] and engineSampleRate == 48000!
    // Exit sinkDriftActive cleanly once avail returns inside target deadband (never gate on sinkResampQueue.empty()!).
    const double baseRatio = 48000.0 / static_cast<double>(std::max(engineSampleRate, 8000));
    const bool ratesMatch = (engineSampleRate == 48000);

    if (!slot->sinkDriftActive && (avail > kHighDrift || (altActive && avail < kLowDrift))) {
        slot->sinkDriftActive = true;
    } else if (slot->sinkDriftActive && ratesMatch && avail >= (kTargetFill - 192) && avail <= (kTargetFill + 192)) {
        slot->sinkDriftActive = false;
        const size_t fl = slot->sinkResampler.flushToBypass(slot->sinkResampTmp);
        if (fl > 0) {
            slot->sinkResampQueue.insert(slot->sinkResampQueue.end(),
                                         slot->sinkResampTmp.begin(),
                                         slot->sinkResampTmp.begin() + fl * 2);
        }
    }

    if (slot->sinkDriftActive || !ratesMatch) {
        const double err = static_cast<double>(static_cast<int64_t>(avail) - static_cast<int64_t>(kTargetFill));
        const double nudge = std::clamp(err / (48000.0 * 4.0), -0.0025, 0.0025);
        slot->sinkResampler.setRatio(baseRatio * (1.0 + nudge));
    }

    size_t outValidFrames = 0;
    if (slot->sinkResampler.isBypass() && slot->sinkResampQueue.empty()) {
        const size_t got = slot->ring.read(dstInterleavedStereo, frames);
        if (got < frames) {
            std::memset(dstInterleavedStereo + got * 2, 0, (frames - got) * 2 * sizeof(float));
            slot->sinkPrimed = false;
        }
        if (got > 0) {
            slot->sinkResampler.seedHistory(dstInterleavedStereo, got);
        }
        outValidFrames = got;
    } else {
        // Click-free continuous 4-point Hermite resampling (for 44.1k/96k engine rates OR +-0.25% ASRC drift glide!)
        size_t qFrames = slot->sinkResampQueue.size() / 2;
        if (qFrames < frames) {
            const size_t needOut = frames - qFrames;
            const size_t needIn = slot->sinkResampler.isBypass()
                ? std::min<size_t>(slot->ring.availableRead(), needOut)
                : std::min<size_t>(
                      slot->ring.availableRead(),
                      static_cast<size_t>(std::ceil(static_cast<double>(needOut) * slot->sinkResampler.ratio())) + 6);
            if (needIn > 0) {
                slot->sinkRawTmp.resize(needIn * 2);
                const size_t gotIn = slot->ring.read(slot->sinkRawTmp.data(), needIn);
                if (gotIn > 0) {
                    if (slot->sinkResampler.isBypass()) {
                        slot->sinkResampQueue.insert(slot->sinkResampQueue.end(),
                                                     slot->sinkRawTmp.begin(),
                                                     slot->sinkRawTmp.begin() + gotIn * 2);
                        slot->sinkResampler.seedHistory(slot->sinkRawTmp.data(), gotIn);
                    } else {
                        const size_t rf = slot->sinkResampler.process(slot->sinkRawTmp.data(), gotIn, slot->sinkResampTmp);
                        if (rf > 0) {
                            slot->sinkResampQueue.insert(slot->sinkResampQueue.end(),
                                                         slot->sinkResampTmp.begin(),
                                                         slot->sinkResampTmp.begin() + rf * 2);
                        }
                    }
                    qFrames = slot->sinkResampQueue.size() / 2;
                }
            }
        }
        const size_t take = std::min<size_t>(frames, qFrames);
        if (take > 0) {
            std::memcpy(dstInterleavedStereo, slot->sinkResampQueue.data(), take * 2 * sizeof(float));
            slot->sinkResampQueue.erase(slot->sinkResampQueue.begin(), slot->sinkResampQueue.begin() + take * 2);
        }
        if (take < frames) {
            std::memset(dstInterleavedStereo + take * 2, 0, (frames - take) * 2 * sizeof(float));
            slot->sinkPrimed = false;
        }
        outValidFrames = take;
    }

    if (crossfadeLen > 0 && outValidFrames > 0) {
        const size_t n = std::min(crossfadeLen, outValidFrames);
        for (size_t i = 0; i < n; ++i) {
            const float alpha = static_cast<float>(i) / static_cast<float>(n);
            dstInterleavedStereo[i * 2]     = fadeTail[i * 2]     * (1.0f - alpha) + dstInterleavedStereo[i * 2]     * alpha;
            dstInterleavedStereo[i * 2 + 1] = fadeTail[i * 2 + 1] * (1.0f - alpha) + dstInterleavedStereo[i * 2 + 1] * alpha;
        }
    }

    // Smooth 1ms (48-sample) anti-click fade-in on stream start/recovery and fade-out on tail/underrun
    if (slot->sinkNeedsFadeIn && outValidFrames > 0) {
        const size_t fade = std::min<size_t>(outValidFrames, 48);
        for (size_t i = 0; i < fade; ++i) {
            const float g = static_cast<float>(i) / static_cast<float>(fade);
            dstInterleavedStereo[i * 2] *= g;
            dstInterleavedStereo[i * 2 + 1] *= g;
        }
        slot->sinkNeedsFadeIn = false;
    }
    if (!slot->sinkPrimed && outValidFrames > 0) {
        const size_t fade = std::min<size_t>(outValidFrames, 48);
        for (size_t i = 0; i < fade; ++i) {
            const size_t idx = outValidFrames - fade + i;
            const float g = 1.0f - static_cast<float>(i) / static_cast<float>(fade);
            dstInterleavedStereo[idx * 2] *= g;
            dstInterleavedStereo[idx * 2 + 1] *= g;
        }
        slot->sinkNeedsFadeIn = true;
    }
    return outValidFrames > 0;
}

bool UsbMicServer::isChannelSinkStreaming(int32_t channelId, uint64_t holdMs, bool fallbackIfContended) const {
    if (!running_.load(std::memory_order_relaxed)) return false;
    std::shared_ptr<MicSlot> slot;
    {
        std::unique_lock<std::mutex> lk(slotsMutex_, std::try_to_lock);
        if (!lk.owns_lock()) return fallbackIfContended;
        auto it = slotsByChannel_.find(channelId);
        if (it == slotsByChannel_.end()) return false;
        slot = it->second;
    }
    if (!slot || !slot->attached.load(std::memory_order_relaxed)) return false;
    if (slot->altSetting1.load(std::memory_order_relaxed) != 0) return true;
    const uint64_t lastMs = slot->lastIsoOutTickMs.load(std::memory_order_relaxed);
    if (lastMs == 0) return false;
    const uint64_t nowMs = GetTickCount64();
    return nowMs >= lastMs && (nowMs - lastMs) <= holdMs;
}

void UsbMicServer::setOnSinkStateChanged(std::function<void()> cb) {
    std::lock_guard<std::mutex> lk(cbMutex_);
    onSinkStateChanged_ = std::move(cb);
}

void UsbMicServer::notifySinkStateChanged() {
    std::function<void()> cb;
    {
        std::lock_guard<std::mutex> lk(cbMutex_);
        cb = onSinkStateChanged_;
    }
    if (cb) cb();
}

void UsbMicServer::pushMixAudio(int32_t mixId, const float* interleavedStereo, size_t frames, int32_t engineSampleRate) {
    if (!running_.load(std::memory_order_relaxed) || !interleavedStereo || frames == 0) return;

    std::shared_ptr<MicSlot> slot;
    {
        std::unique_lock<std::mutex> lk(slotsMutex_, std::try_to_lock);
        if (!lk.owns_lock()) return;
        auto it = slotsByMix_.find(mixId);
        if (it == slotsByMix_.end()) return;
        slot = it->second;
    }
    if (!slot || !slot->attached.load(std::memory_order_relaxed)) return;

    // Zero-cost skip when no app (Discord/OBS) is currently capturing this virtual mic (Alt Setting 0)!
    // (readPcm16 outputs clean silence if ring is empty, and SET_INTERFACE Alt=0 already clears ring.)
    if (slot->altSetting1.load(std::memory_order_relaxed) == 0) {
        return;
    }

    if (engineSampleRate == 48000) {
        if (slot->ring.availableWrite() >= frames) {
            slot->ring.write(interleavedStereo, frames);
        }
    } else {
        if (slot->micResampRate != engineSampleRate) {
            slot->micResampler.reset(static_cast<double>(std::max(engineSampleRate, 8000)), 48000.0);
            slot->micResampRate = engineSampleRate;
        }
        const size_t outFrames = slot->micResampler.process(interleavedStereo, frames, slot->micResampTmp);
        if (outFrames > 0 && slot->ring.availableWrite() >= outFrames) {
            slot->ring.write(slot->micResampTmp.data(), outFrames);
        }
    }
}

std::wstring UsbMicServer::getEndpointId(int32_t mixId) const {
    std::lock_guard<std::mutex> lk(slotsMutex_);
    auto it = slotsByMix_.find(mixId);
    if (it == slotsByMix_.end() || !it->second) return {};
    std::lock_guard<std::mutex> mlk(it->second->metaMutex);
    return it->second->endpointId;
}

std::wstring UsbMicServer::getChannelSinkEndpointId(int32_t channelId) const {
    std::lock_guard<std::mutex> lk(slotsMutex_);
    auto it = slotsByChannel_.find(channelId);
    if (it == slotsByChannel_.end() || !it->second) return {};
    std::lock_guard<std::mutex> mlk(it->second->metaMutex);
    return it->second->endpointId;
}

bool UsbMicServer::hasSlotForMix(int32_t mixId) const {
    std::lock_guard<std::mutex> lk(slotsMutex_);
    return slotsByMix_.find(mixId) != slotsByMix_.end();
}

bool UsbMicServer::hasChannelSink(int32_t channelId) const {
    std::lock_guard<std::mutex> lk(slotsMutex_);
    return slotsByChannel_.find(channelId) != slotsByChannel_.end();
}

int32_t UsbMicServer::activeCount() const {
    std::lock_guard<std::mutex> lk(slotsMutex_);
    return static_cast<int32_t>(slotsByMix_.size());
}

int32_t UsbMicServer::activeChannelSinkCount() const {
    std::lock_guard<std::mutex> lk(slotsMutex_);
    return static_cast<int32_t>(slotsByChannel_.size());
}

void UsbMicServer::attachWorker(std::shared_ptr<MicSlot> slot) {
    struct InFlightReset {
        std::shared_ptr<MicSlot> s;
        ~InFlightReset() {
            if (s) s->attachInFlight.store(false, std::memory_order_release);
        }
    } guard{slot};

    if (!slot || !slot->active.load(std::memory_order_acquire) || stopRequested_.load(std::memory_order_acquire)) return;
    if (usbipExe_.empty()) return;

    // Serialize usbip.exe attach calls so startup devices never race on usbip2_ude.sys!
    {
        std::lock_guard<std::mutex> alk(attachMutex_);
        if (!slot->active.load(std::memory_order_acquire) || slot->attached.load(std::memory_order_acquire) || stopRequested_.load(std::memory_order_acquire)) return;

        // Snapshot the user's real physical default capture & render devices BEFORE plugging in any BSS USB device!
        if (savedPhysicalDefaultMic_.empty() || savedPhysicalDefaultRender_.empty()) {
            const auto devs = router_.enumerateDevices();
            if (savedPhysicalDefaultMic_.empty()) {
                for (const auto& d : devs) {
                    if (d.isCapture == 1 && d.isDefault == 1 && d.isVirtual == 0) {
                        savedPhysicalDefaultMic_ = d.id;
                        break;
                    }
                }
                if (savedPhysicalDefaultMic_.empty()) {
                    for (const auto& d : devs) {
                        if (d.isCapture == 1 && d.isVirtual == 0) {
                            savedPhysicalDefaultMic_ = d.id;
                            break;
                        }
                    }
                }
            }
            if (savedPhysicalDefaultRender_.empty()) {
                for (const auto& d : devs) {
                    if (d.isCapture == 0 && d.isDefault == 1 && d.isVirtual == 0) {
                        savedPhysicalDefaultRender_ = d.id;
                        break;
                    }
                }
                if (savedPhysicalDefaultRender_.empty()) {
                    // Preserve current default ONLY if it isn't a dead/legacy virtual cable!
                    const std::wstring curDefR = router_.getDefaultRenderEndpointId();
                    bool curIsDeadCable = false;
                    for (const auto& d : devs) {
                        if (d.isCapture == 0 && curDefR == d.id) {
                            std::wstring nm = toUpperW(d.name);
                            if (nm.find(L"CABLE INPUT") != std::wstring::npos ||
                                nm.find(L"VB-AUDIO") != std::wstring::npos ||
                                nm.find(L"VIRTUAL AUDIO CABLE") != std::wstring::npos ||
                                nm.find(L"BSS VIRTUAL") != std::wstring::npos) {
                                curIsDeadCable = true;
                            }
                            break;
                        }
                    }
                    if (!curDefR.empty() && !curIsDeadCable) {
                        savedPhysicalDefaultRender_ = curDefR;
                    } else {
                        for (const auto& d : devs) {
                            if (d.isCapture == 0 && d.isVirtual == 0) {
                                savedPhysicalDefaultRender_ = d.id;
                                break;
                            }
                        }
                    }
                }
            }
        }

        std::wstring bidW(slot->busId.begin(), slot->busId.end());
        std::wstring cmd = L"\"" + usbipExe_ + L"\" -t " + std::to_wstring(port_) + L" attach --once -r 127.0.0.1 -b " + bidW;
        uint32_t attachEc = 1;
        std::string attachOut = runHiddenProcess(cmd, 6000, &attachEc);

        // If usbip.exe returned 0, the kernel VHCI port is ALREADY allocated — wait up to 3s for its TCP
        // handshake without blindly re-running attach (which would create duplicate VID/PID USB devices!).
        if (attachEc == 0) {
            for (int w = 0; w < 60 && !slot->attached.load(std::memory_order_acquire) && slot->active.load(std::memory_order_acquire) && !stopRequested_.load(std::memory_order_acquire); ++w) {
                Sleep(50);
            }
        } else {
            // Only retry attach if usbip.exe actually returned a non-zero error code (e.g. during driver boot)
            for (int retry = 0; retry < 2 && attachEc != 0 && !slot->attached.load(std::memory_order_acquire) && slot->active.load(std::memory_order_acquire) && !stopRequested_.load(std::memory_order_acquire); ++retry) {
                Sleep(500);
                if (!slot->attached.load(std::memory_order_acquire)) {
                    attachOut = runHiddenProcess(cmd, 6000, &attachEc);
                    if (attachEc == 0) {
                        for (int w = 0; w < 60 && !slot->attached.load(std::memory_order_acquire) && slot->active.load(std::memory_order_acquire) && !stopRequested_.load(std::memory_order_acquire); ++w) {
                            Sleep(50);
                        }
                    }
                }
            }
        }

        if (!slot->attached.load(std::memory_order_acquire) && attachEc != 0) {
            // Write diagnostic only on failure so troubleshooting fresh PCs is instant
            wchar_t appData[MAX_PATH]{};
            if (GetEnvironmentVariableW(L"APPDATA", appData, MAX_PATH) > 0) {
                std::wstring logPath = std::wstring(appData) + L"\\BettterSoundSystem\\usb_mic.log";
                FILE* fp = _wfopen(logPath.c_str(), L"a");
                if (fp) {
                    std::fprintf(fp, "attach bus=%s ec=%u out=%s\n", slot->busId.c_str(), attachEc, attachOut.c_str());
                    std::fclose(fp);
                }
            }
        }
    }

    resolveAndBrandEndpoint(slot);

    // Prevent Windows PnP from hijacking the user's default mic or default playback speakers!
    if (!stopRequested_.load(std::memory_order_acquire)) {
        std::wstring myEp, savedMic, savedRender;
        {
            std::lock_guard<std::mutex> mlk(slot->metaMutex);
            myEp = slot->endpointId;
        }
        {
            std::lock_guard<std::mutex> alk(attachMutex_);
            savedMic = savedPhysicalDefaultMic_;
            savedRender = savedPhysicalDefaultRender_;
        }
        if (!slot->isPlaybackSink && !savedMic.empty()) {
            const std::wstring curDef = router_.getDefaultCaptureEndpointId();
            if (!myEp.empty() && curDef == myEp && curDef != savedMic) {
                router_.setDefaultCaptureEndpoint(savedMic);
            }
        } else if (slot->isPlaybackSink && !savedRender.empty()) {
            const std::wstring curDef = router_.getDefaultRenderEndpointId();
            if (!myEp.empty() && curDef == myEp && curDef != savedRender) {
                router_.setDefaultRenderEndpoint(savedRender);
            }
        }
    }
}

void UsbMicServer::refreshUnresolvedEndpoints() {
    if (!running_.load(std::memory_order_acquire) || stopRequested_.load(std::memory_order_acquire)) return;
    std::vector<std::shared_ptr<MicSlot>> unresolved;
    {
        std::lock_guard<std::mutex> lk(slotsMutex_);
        auto collect = [&](const auto& map) {
            for (const auto& [_, slot] : map) {
                if (!slot || !slot->active.load(std::memory_order_acquire)) continue;
                std::lock_guard<std::mutex> mlk(slot->metaMutex);
                if (slot->endpointId.empty()) {
                    unresolved.push_back(slot);
                }
            }
        };
        collect(slotsByMix_);
        collect(slotsByChannel_);
    }
    if (unresolved.empty()) return;

    const auto devs = router_.enumerateDevices();
    for (auto& slot : unresolved) {
        wchar_t pidNeedle[32]{};
        std::swprintf(pidNeedle, 32, L"VID_%04X&PID_%04X", slot->vid, slot->pid);
        const std::wstring needleUp = toUpperW(pidNeedle);
        const int32_t wantCapture = slot->isPlaybackSink ? 0 : 1;
        for (const auto& d : devs) {
            if (d.isCapture != wantCapture) continue;
            if (toUpperW(d.parentId).find(needleUp) != std::wstring::npos) {
                std::wstring desiredName;
                {
                    std::lock_guard<std::mutex> mlk(slot->metaMutex);
                    slot->endpointId = d.id;
                    desiredName = slot->mixName;
                }
                if (slot->isPlaybackSink) {
                    slot->usbMute.store(false, std::memory_order_relaxed);
                    slot->usbVolume.store(0, std::memory_order_relaxed);
                    router_.ensureEndpointUnmutedFullVolume(d.id);
                    notifySinkStateChanged();
                }
                if (!desiredName.empty()) {
                    router_.renameAudioEndpoint(d.id, desiredName, L"BSS Virtual Audio");
                }
                break;
            }
        }
    }
}

void UsbMicServer::resolveAndBrandEndpoint(std::shared_ptr<MicSlot> slot) {
    if (!slot) return;
    wchar_t pidNeedle[32]{};
    std::swprintf(pidNeedle, 32, L"VID_%04X&PID_%04X", slot->vid, slot->pid);
    const std::wstring needleUp = toUpperW(pidNeedle);
    const int32_t wantCapture = slot->isPlaybackSink ? 0 : 1;

    // First-ever Windows PnP enumeration of 9 simultaneous usbaudio.sys devices can take up to 15-20s;
    // exits immediately once found!
    for (int attempt = 0; attempt < 140 && slot->active.load(std::memory_order_acquire) && !stopRequested_.load(std::memory_order_acquire); ++attempt) {
        auto devs = router_.enumerateDevices();
        for (const auto& d : devs) {
            if (d.isCapture != wantCapture) continue;
            if (toUpperW(d.parentId).find(needleUp) != std::wstring::npos) {
                std::wstring desiredName;
                {
                    std::lock_guard<std::mutex> mlk(slot->metaMutex);
                    slot->endpointId = d.id;
                    desiredName = slot->mixName;
                }
                // Wake AudioEngine discovery immediately so running apps (Edge, Discord, games)
                // auto-route to this channel sink in <10ms instead of waiting for fallback poll!
                if (slot->isPlaybackSink) {
                    slot->usbMute.store(false, std::memory_order_relaxed);
                    slot->usbVolume.store(0, std::memory_order_relaxed);
                    router_.ensureEndpointUnmutedFullVolume(d.id);
                    notifySinkStateChanged();
                }
                if (!desiredName.empty()) {
                    router_.renameAudioEndpoint(d.id, desiredName, L"BSS Virtual Audio");
                    // Windows usbaudio.sys PnP occasionally writes the raw USB product string into
                    // PKEY_DeviceInterface_FriendlyName ~200-400ms after first endpoint appearance;
                    // re-stamp once after PnP settles (on this background attachWorker thread!).
                    Sleep(450);
                    if (slot->active.load(std::memory_order_acquire) && !stopRequested_.load(std::memory_order_acquire)) {
                        router_.renameAudioEndpoint(d.id, desiredName, L"BSS Virtual Audio");
                        if (slot->isPlaybackSink) {
                            router_.ensureEndpointUnmutedFullVolume(d.id);
                        }
                    }
                }
                return;
            }
        }
        Sleep(150);
    }
}

void UsbMicServer::acceptThreadMain() {
    while (!stopRequested_.load(std::memory_order_acquire)) {
        uintptr_t lsVal = listenSock_.load(std::memory_order_acquire);
        if (lsVal == ~uintptr_t(0)) break;
        SOCKET c = accept(static_cast<SOCKET>(lsVal), nullptr, nullptr);
        if (c == INVALID_SOCKET) break;

        {
            std::lock_guard<std::mutex> slk(activeSocketsMutex_);
            if (stopRequested_.load(std::memory_order_acquire)) {
                closesocket(c);
                break;
            }
            activeClientSockets_.insert(static_cast<uintptr_t>(c));
        }

        std::lock_guard<std::mutex> lk(clientThreadsMutex_);
        reapCompletedThreadsLocked(clientThreads_);
        auto done = std::make_shared<std::atomic<bool>>(false);
        std::thread t([this, sock = static_cast<uintptr_t>(c), done]() {
            handleClientSocket(sock);
            done->store(true, std::memory_order_release);
        });
        clientThreads_.emplace_back(std::move(t), std::move(done));
    }
}

void UsbMicServer::sharedPacerThreadMain() {
    // ONE shared MMCSS Pro Audio high-res min-heap ISO pacer serving ALL virtual USB mics & playback sinks
    // (eliminates N-1 TimeCritical OS threads, N-1 kernel WaitableTimers, and ~900 heap allocs/sec!)
    DWORD taskIdx = 0;
    HANDLE mmcss = AvSetMmThreadCharacteristicsW(L"Pro Audio", &taskIdx);
    HANDLE timer = CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
    if (!timer) timer = CreateWaitableTimerW(nullptr, FALSE, nullptr);

    LARGE_INTEGER qpf{};
    QueryPerformanceFrequency(&qpf);
    const int64_t earlyToleranceTicks = std::max<int64_t>(1, qpf.QuadPart / 20000); // 50 us coalescing tolerance

    std::vector<uint8_t> pcmBuf;
    std::vector<float> fScratch;
    std::vector<uint8_t> frameOut;
    pcmBuf.reserve(4096);
    fScratch.reserve(2048);
    frameOut.reserve(4608);

    HANDLE waitHandles[2] = { pacer_->wakeEvent, timer };

    while (!stopRequested_.load(std::memory_order_acquire)) {
        PacerState::ScheduledUrb dueUrb;
        bool hasDue = false;
        int64_t wait100ns = -1;

        {
            std::lock_guard<std::mutex> lk(pacer_->mutex);
            LARGE_INTEGER now{};
            QueryPerformanceCounter(&now);

            while (!pacer_->heap.empty()) {
                const auto& top = pacer_->heap.front();
                if (!top.conn || !top.conn->alive.load(std::memory_order_acquire)) {
                    std::pop_heap(pacer_->heap.begin(), pacer_->heap.end(), PacerState::MinHeapCmp{});
                    pacer_->heap.pop_back();
                    continue;
                }
                const int64_t remTicks = top.completeTick - now.QuadPart;
                if (remTicks <= earlyToleranceTicks) {
                    std::pop_heap(pacer_->heap.begin(), pacer_->heap.end(), PacerState::MinHeapCmp{});
                    dueUrb = std::move(pacer_->heap.back());
                    pacer_->heap.pop_back();
                    hasDue = true;
                    break;
                }
                wait100ns = static_cast<int64_t>((static_cast<double>(remTicks) / static_cast<double>(qpf.QuadPart)) * 1e7);
                break;
            }
        }

        if (hasDue) {
            if (!dueUrb.conn->alive.load(std::memory_order_acquire)) continue;
            IsoPkt* pktPtr = dueUrb.pkts.data();
            const uint32_t pktCnt = dueUrb.pkts.size();
            if (dueUrb.totalBytes > kMaxIsoBuf || pktCnt > kMaxIsoPkts) {
                std::lock_guard<std::mutex> slk(dueUrb.conn->sendMutex);
                if (dueUrb.conn->alive.exchange(false, std::memory_order_acq_rel)) {
                    shutdown(dueUrb.conn->sock, SD_BOTH);
                }
                continue;
            }
            uint32_t rem = dueUrb.totalBytes;
            for (uint32_t i = 0; i < pktCnt; ++i) {
                pktPtr[i].status = 0;
                pktPtr[i].actual = std::min(pktPtr[i].length, rem);
                rem -= pktPtr[i].actual;
            }
            if (dueUrb.isOut) {
                if (!sendRetSubmitToConn(*dueUrb.conn, dueUrb.seq, 0, dueUrb.totalBytes, true, dueUrb.startFrame,
                                         nullptr, 0, pktPtr, pktCnt, frameOut)) {
                    dueUrb.conn->alive.store(false, std::memory_order_release);
                }
            } else {
                pcmBuf.resize(dueUrb.totalBytes);
                dueUrb.slot->readPcm16(pcmBuf.data(), dueUrb.totalBytes, fScratch);
                if (!sendRetSubmitToConn(*dueUrb.conn, dueUrb.seq, 0, dueUrb.totalBytes, true, dueUrb.startFrame,
                                         pcmBuf.data(), pcmBuf.size(), pktPtr, pktCnt, frameOut)) {
                    dueUrb.conn->alive.store(false, std::memory_order_release);
                }
            }
            continue;
        }

        if (wait100ns < 0) {
            // Heap is empty: sleep completely until a new URB or shutdown wakes us (0.000% CPU!)
            WaitForSingleObject(pacer_->wakeEvent, 250);
        } else if (timer && wait100ns > 500) {
            LARGE_INTEGER due{};
            due.QuadPart = -std::min<int64_t>(wait100ns, 1500000); // cap 150ms
            SetWaitableTimer(timer, &due, 0, nullptr, nullptr, FALSE);
            WaitForMultipleObjects(2, waitHandles, FALSE, 150);
        } else {
            // Sub-50us remaining: yield briefly
            SwitchToThread();
        }
    }

    if (timer) CloseHandle(timer);
    if (mmcss) AvRevertMmThreadCharacteristics(mmcss);
}

void UsbMicServer::handleClientSocket(uintptr_t sockVal) {
    struct ActiveSocketGuard {
        UsbMicServer* self;
        uintptr_t sockVal;
        ~ActiveSocketGuard() {
            {
                std::lock_guard<std::mutex> slk(self->activeSocketsMutex_);
                self->activeClientSockets_.erase(sockVal);
            }
            closesocket(static_cast<SOCKET>(sockVal));
        }
    } socketGuard{this, sockVal};

    // Elevate USB/IP ISO audio ingestion thread to MMCSS Pro Audio so 100% CPU/GPU games NEVER starve game audio!
    DWORD rxTaskIdx = 0;
    HANDLE rxMmcss = AvSetMmThreadCharacteristicsW(L"Pro Audio", &rxTaskIdx);
    struct MmcssGuard {
        HANDLE h;
        ~MmcssGuard() { if (h) AvRevertMmThreadCharacteristics(h); }
    } mmcssGuard{rxMmcss};

    SOCKET s = static_cast<SOCKET>(sockVal);
    BOOL one = TRUE;
    setsockopt(s, IPPROTO_TCP, TCP_NODELAY, reinterpret_cast<const char*>(&one), sizeof(one));
    int sockBuf = 65536;
    setsockopt(s, SOL_SOCKET, SO_RCVBUF, reinterpret_cast<const char*>(&sockBuf), sizeof(sockBuf));
    setsockopt(s, SOL_SOCKET, SO_SNDBUF, reinterpret_cast<const char*>(&sockBuf), sizeof(sockBuf));
    DWORD handshakeTimeoutMs = 5000;
    setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&handshakeTimeoutMs), sizeof(handshakeTimeoutMs));
    setsockopt(s, SOL_SOCKET, SO_SNDTIMEO, reinterpret_cast<const char*>(&handshakeTimeoutMs), sizeof(handshakeTimeoutMs));

    auto writeSummary = [&](const MicSlot& slot) -> bool {
        uint8_t buf[312]{};
        std::snprintf(reinterpret_cast<char*>(buf), 256, "/sys/devices/platform/bss-usb-audio/%s", slot.busId.c_str());
        std::snprintf(reinterpret_cast<char*>(buf + 256), 32, "%s", slot.busId.c_str());
        auto put32 = [&](size_t off, uint32_t v) { uint32_t b = be32(v); std::memcpy(buf + off, &b, 4); };
        auto put16 = [&](size_t off, uint16_t v) { uint16_t b = be16(v); std::memcpy(buf + off, &b, 2); };
        put32(288, 1);
        put32(292, static_cast<uint32_t>(slot.slotNum));
        put32(296, 2); // USB_SPEED_FULL
        put16(300, slot.vid);
        put16(302, slot.pid);
        put16(304, 0x0100);
        buf[306] = 0; buf[307] = 0; buf[308] = 0;
        buf[309] = 1; // bConfigurationValue
        buf[310] = 1; // bNumConfigurations
        buf[311] = 2; // bNumInterfaces
        return sendAll(s, buf, sizeof(buf));
    };

    uint8_t opHdr[8]{};
    if (!recvAll(s, opHdr, 8)) return;
    const uint16_t code = be16(*reinterpret_cast<uint16_t*>(opHdr + 2));

    if (code == 0x8005) { // OP_REQ_DEVLIST
        std::vector<std::shared_ptr<MicSlot>> list;
        {
            std::lock_guard<std::mutex> lk(slotsMutex_);
            for (const auto& [_, sl] : slotsByMix_) list.push_back(sl);
            for (const auto& [_, sl] : slotsByChannel_) list.push_back(sl);
        }
        uint8_t rep[12]{0x01, 0x11, 0x00, 0x05, 0, 0, 0, 0};
        uint32_t cnt = be32(static_cast<uint32_t>(list.size()));
        std::memcpy(rep + 8, &cnt, 4);
        sendAll(s, rep, 12);
        for (const auto& sl : list) {
            writeSummary(*sl);
            uint8_t ifaces[8] = { 0x01, 0x01, 0x00, 0x00,  0x01, 0x02, 0x00, 0x00 };
            sendAll(s, ifaces, 8);
        }
        return;
    }

    if (code != 0x8003) return; // OP_REQ_IMPORT

    char busRaw[33]{};
    if (!recvAll(s, busRaw, 32)) return;
    std::string busId(busRaw);

    std::shared_ptr<MicSlot> slot;
    {
        std::lock_guard<std::mutex> lk(slotsMutex_);
        auto it = slotsByBusId_.find(busId);
        if (it != slotsByBusId_.end()) slot = it->second;
    }

    if (!slot || !slot->active.load(std::memory_order_acquire) || slot->attached.exchange(true, std::memory_order_acq_rel)) {
        uint8_t rep[8]{0x01, 0x11, 0x00, 0x03, 0, 0, 0, 1};
        sendAll(s, rep, 8);
        return;
    }

    uint8_t rep[8]{0x01, 0x11, 0x00, 0x03, 0, 0, 0, 0};
    if (!sendAll(s, rep, 8) || !writeSummary(*slot)) {
        slot->attached.store(false, std::memory_order_release);
        return;
    }

    DWORD noTimeoutMs = 0;
    setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&noTimeoutMs), sizeof(noTimeoutMs));
    setsockopt(s, SOL_SOCKET, SO_SNDTIMEO, reinterpret_cast<const char*>(&noTimeoutMs), sizeof(noTimeoutMs));

    slot->clientSock.store(sockVal, std::memory_order_release);

    auto conn = std::make_shared<IsoClientConn>();
    conn->sock = s;
    conn->slotRaw = slot.get();

    LARGE_INTEGER qpf{};
    QueryPerformanceFrequency(&qpf);

    int64_t nextIsoTick = 0;
    bool isoClockInit = false;
    std::vector<uint8_t> outPayload;
    std::vector<uint8_t> inPayload;
    std::vector<uint8_t> ctrlFrameOut;
    std::vector<float> outFloatScratch;
    InlineIsoPkts rxPkts;

    while (!stopRequested_.load(std::memory_order_acquire) && slot->active.load(std::memory_order_acquire) && conn->alive.load(std::memory_order_acquire)) {
        uint32_t basic[5]{};
        if (!recvAll(s, basic, 20)) break;
        const uint32_t cmd = be32(basic[0]);
        const uint32_t seq = be32(basic[1]);
        const uint32_t dir = be32(basic[3]);
        const uint32_t ep = be32(basic[4]);

        if (cmd == 0x00000002) { // CMD_UNLINK
            uint8_t rest[28]{};
            if (!recvAll(s, rest, 28)) break;
            const uint32_t unlinkSeq = be32(*reinterpret_cast<uint32_t*>(rest));
            bool found = false;
            if (pacer_) {
                std::lock_guard<std::mutex> lk(pacer_->mutex);
                for (auto it = pacer_->heap.begin(); it != pacer_->heap.end(); ++it) {
                    if (it->conn.get() == conn.get() && it->seq == unlinkSeq) {
                        pacer_->heap.erase(it);
                        std::make_heap(pacer_->heap.begin(), pacer_->heap.end(), PacerState::MinHeapCmp{});
                        found = true;
                        break;
                    }
                }
            }
            uint8_t ret[48]{};
            uint32_t c = be32(0x00000004), sq = be32(seq);
            int32_t st = found ? -104 : 0; // -ECONNRESET if cancelled from queue
            uint32_t stBe = be32(static_cast<uint32_t>(st));
            std::memcpy(ret, &c, 4);
            std::memcpy(ret + 4, &sq, 4);
            std::memcpy(ret + 20, &stBe, 4);
            std::lock_guard<std::mutex> slk(conn->sendMutex);
            if (!conn->alive.load(std::memory_order_acquire)) break;
            if (!sendAll(s, ret, 48)) {
                conn->alive.store(false, std::memory_order_release);
                shutdown(s, SD_BOTH);
                break;
            }
            continue;
        }
        if (cmd != 0x00000001) break; // CMD_SUBMIT

        uint8_t subBody[28]{};
        if (!recvAll(s, subBody, 28)) break;
        const uint32_t bufLen = be32(*reinterpret_cast<uint32_t*>(subBody + 4));
        const uint32_t startFrame = be32(*reinterpret_cast<uint32_t*>(subBody + 8));
        const uint32_t numPkts = be32(*reinterpret_cast<uint32_t*>(subBody + 12));
        const uint8_t* setup = subBody + 20;

        const bool isIso = (numPkts != 0xFFFFFFFFu && numPkts > 0);
        if (bufLen > (isIso ? kMaxIsoBuf : kMaxControlBuf)) break;
        if (isIso && numPkts > kMaxIsoPkts) break;

        if (dir == 0 && bufLen > 0) {
            outPayload.resize(bufLen);
            if (!recvAll(s, outPayload.data(), bufLen)) break;
        } else {
            outPayload.clear();
        }

        uint64_t totalBytes64 = 0;
        if (isIso) {
            rxPkts.resize(numPkts);
            IsoPkt* pData = rxPkts.data();
            bool pktOk = true;
            for (uint32_t i = 0; i < numPkts; ++i) {
                uint32_t raw[4]{};
                if (!recvAll(s, raw, 16)) { pktOk = false; break; }
                const uint32_t pktLen = be32(raw[1]);
                if (pktLen > kMaxIsoPktLen) { pktOk = false; break; }
                totalBytes64 += pktLen;
                if (totalBytes64 > kMaxIsoBuf) { pktOk = false; break; }
                pData[i] = { be32(raw[0]), pktLen, be32(raw[2]), static_cast<int32_t>(be32(raw[3])) };
            }
            if (!pktOk) break;
        } else {
            rxPkts.count = 0;
        }

        if (ep == 0) {
            int32_t status = 0;
            inPayload.clear();
            const uint8_t bmReq = setup[0], bReq = setup[1];
            const uint16_t wVal = static_cast<uint16_t>(setup[2] | (setup[3] << 8));
            const uint16_t wIdx = static_cast<uint16_t>(setup[4] | (setup[5] << 8));
            const uint16_t wLen = static_cast<uint16_t>(setup[6] | (setup[7] << 8));
            const bool stdReq = (bmReq & 0x60) == 0x00;

            if (stdReq) {
                switch (bReq) {
                    case 0x06: { // GET_DESCRIPTOR
                        const uint8_t dt = static_cast<uint8_t>(wVal >> 8);
                        const uint8_t di = static_cast<uint8_t>(wVal & 0xFF);
                        std::lock_guard<std::mutex> mlk(slot->metaMutex);
                        const std::vector<uint8_t>* src = nullptr;
                        if (dt == 1 && di == 0) src = &slot->devDesc;
                        else if (dt == 2 && di == 0) src = &slot->cfgDesc;
                        else if (dt == 3) {
                            if (di == 0) src = &slot->str0;
                            else if (di == 1) src = &slot->str1;
                            else if (di == 2) src = &slot->str2;
                            else if (di == 3) src = &slot->str3;
                        }
                        if (!src) status = -32;
                        else {
                            const size_t n = std::min<size_t>(src->size(), wLen);
                            inPayload.assign(src->begin(), src->begin() + n);
                        }
                        break;
                    }
                    case 0x09: // SET_CONFIGURATION
                        slot->configuration.store(static_cast<uint8_t>(wVal), std::memory_order_relaxed);
                        slot->altSetting1.store(0, std::memory_order_relaxed);
                        if (slot->isPlaybackSink) slot->sinkResetPending.store(true, std::memory_order_release);
                        else slot->micResetPending.store(true, std::memory_order_release);
                        isoClockInit = false;
                        break;
                    case 0x08: inPayload = { slot->configuration.load(std::memory_order_relaxed) }; break;
                    case 0x0B: // SET_INTERFACE
                        if ((wIdx & 0xFF) == 1) {
                            const uint8_t newAlt = static_cast<uint8_t>(wVal & 0xFF);
                            const uint8_t oldAlt = slot->altSetting1.exchange(newAlt, std::memory_order_relaxed);
                            if (newAlt == 0) {
                                if (slot->isPlaybackSink) slot->sinkResetPending.store(true, std::memory_order_release);
                                else slot->micResetPending.store(true, std::memory_order_release);
                            } else if (slot->isPlaybackSink) {
                                if (slot->ring.availableRead() == 0) {
                                    slot->sinkResetPending.store(false, std::memory_order_release);
                                }
                                slot->lastIsoOutTickMs.store(GetTickCount64(), std::memory_order_relaxed);
                                if (oldAlt == 0) notifySinkStateChanged();
                            } else {
                                if (slot->ring.availableRead() == 0) {
                                    slot->micResetPending.store(false, std::memory_order_release);
                                }
                            }
                            isoClockInit = false;
                        }
                        break;
                    case 0x0A: inPayload = { ((wIdx & 0xFF) == 1) ? slot->altSetting1.load(std::memory_order_relaxed) : uint8_t(0) }; break;
                    case 0x00: inPayload = { 0, 0 }; break;
                    case 0x0C: inPayload = { 0, 0 }; break;
                    default: break;
                }
            } else {
                const uint8_t recip = bmReq & 0x1F;
                const uint8_t cs = static_cast<uint8_t>(wVal >> 8);
                if (recip == 0x02 && cs == 0x01) { // EP sampling freq control
                    if (bReq == 0x01) status = 0;
                    else if (bReq == 0x81 || bReq == 0x82 || bReq == 0x83) inPayload = { 0x80, 0xBB, 0x00 };
                    else if (bReq == 0x84) inPayload = { 0x01, 0x00, 0x00 };
                    else status = -32;
                } else if (recip == 0x01 && (wIdx >> 8) == 2) { // Feature Unit 2
                    if (cs == 0x01) { // Mute
                        if (bReq == 0x01 && !outPayload.empty()) slot->usbMute.store(outPayload[0] != 0, std::memory_order_relaxed);
                        else if (bReq == 0x81) inPayload = { uint8_t(slot->usbMute.load(std::memory_order_relaxed) ? 1 : 0) };
                        else status = -32;
                    } else if (cs == 0x02) { // Volume
                        if (bReq == 0x01 && outPayload.size() >= 2) {
                            slot->usbVolume.store(static_cast<int16_t>(outPayload[0] | (outPayload[1] << 8)), std::memory_order_relaxed);
                        } else if (bReq == 0x81) {
                            int16_t v = slot->usbVolume.load(std::memory_order_relaxed);
                            inPayload = { uint8_t(v & 0xFF), uint8_t((v >> 8) & 0xFF) };
                        } else if (bReq == 0x82) { int16_t v = -12288; inPayload = { uint8_t(v & 0xFF), uint8_t((v >> 8) & 0xFF) }; }
                        else if (bReq == 0x83) { inPayload = { 0x00, 0x00 }; }
                        else if (bReq == 0x84) { inPayload = { 0x00, 0x01 }; }
                        else status = -32;
                    } else status = -32;
                } else {
                    status = -32;
                }
            }
            if (inPayload.size() > wLen) inPayload.resize(wLen);
            const uint32_t actualLen = (dir == 0 && status == 0)
                ? static_cast<uint32_t>(outPayload.size())
                : static_cast<uint32_t>(inPayload.size());
            if (dir == 0) inPayload.clear();

            if (!sendRetSubmitToConn(*conn, seq, status, actualLen, false, 0,
                                     inPayload.data(), inPayload.size(), nullptr, 0, ctrlFrameOut)) break;
        } else if (ep == 1 && isIso && ((dir == 1 && !slot->isPlaybackSink) || (dir == 0 && slot->isPlaybackSink))) {
            // If usbaudio.sys is actively submitting ISO URBs, streaming alt-setting 1 is guaranteed active
            const uint8_t prevAlt = slot->altSetting1.exchange(1, std::memory_order_relaxed);
            if (dir == 0 && slot->isPlaybackSink) {
                slot->lastIsoOutTickMs.store(GetTickCount64(), std::memory_order_relaxed);
                if (prevAlt == 0) notifySinkStateChanged();
            }
            const IsoPkt* pData = rxPkts.data();
            const uint32_t totalBytes = (totalBytes64 > 0) ? static_cast<uint32_t>(totalBytes64) : bufLen;

            if (dir == 0) {
                // Playback-Only Sink (ISO OUT): ingest incoming 48kHz 16-bit Stereo PCM immediately into ring buffer!
                slot->writePcm16(outPayload, pData, numPkts, outFloatScratch);
            }

            LARGE_INTEGER now{};
            QueryPerformanceCounter(&now);
            const int64_t durTicks = static_cast<int64_t>((static_cast<double>(numPkts) * 0.001) * static_cast<double>(qpf.QuadPart));
            if (!isoClockInit ||
                (now.QuadPart - nextIsoTick) > (qpf.QuadPart / 8) ||
                (nextIsoTick - now.QuadPart) > (qpf.QuadPart / 4)) {
                nextIsoTick = now.QuadPart + durTicks;
                isoClockInit = true;
            } else {
                nextIsoTick += durTicks;
            }

            if (pacer_) {
                PacerState::ScheduledUrb urb;
                urb.conn = conn;
                urb.slot = slot;
                urb.seq = seq;
                urb.startFrame = startFrame;
                urb.numPkts = numPkts;
                urb.totalBytes = totalBytes;
                urb.isOut = (dir == 0);
                urb.completeTick = nextIsoTick;
                urb.pkts = rxPkts;

                bool needWake = false;
                {
                    std::lock_guard<std::mutex> lk(pacer_->mutex);
                    needWake = pacer_->heap.empty() || (urb.completeTick < pacer_->heap.front().completeTick);
                    pacer_->heap.push_back(std::move(urb));
                    std::push_heap(pacer_->heap.begin(), pacer_->heap.end(), PacerState::MinHeapCmp{});
                }
                if (needWake && pacer_->wakeEvent) {
                    SetEvent(pacer_->wakeEvent);
                }
            }
        } else {
            if (!sendRetSubmitToConn(*conn, seq, -32, 0, isIso, startFrame,
                                     nullptr, 0, rxPkts.data(), rxPkts.size(), ctrlFrameOut)) break;
        }
    }

    // Safe race-free disconnect: mark dead -> unblock any in-flight send -> wait for sendMutex -> close socket!
    conn->alive.store(false, std::memory_order_release);
    shutdown(s, SD_BOTH);
    if (pacer_) {
        std::lock_guard<std::mutex> lk(pacer_->mutex);
        auto it = std::remove_if(pacer_->heap.begin(), pacer_->heap.end(),
            [&](const PacerState::ScheduledUrb& u) { return u.conn.get() == conn.get(); });
        if (it != pacer_->heap.end()) {
            pacer_->heap.erase(it, pacer_->heap.end());
            std::make_heap(pacer_->heap.begin(), pacer_->heap.end(), PacerState::MinHeapCmp{});
        }
    }
    {
        // Drain any in-flight sharedPacerThread sendAll on this socket before closesocket(s)
        std::lock_guard<std::mutex> slk(conn->sendMutex);
    }

    slot->attached.store(false, std::memory_order_release);
    uintptr_t expected = sockVal;
    slot->clientSock.compare_exchange_strong(expected, ~uintptr_t(0), std::memory_order_acq_rel);
}

} // namespace bss
