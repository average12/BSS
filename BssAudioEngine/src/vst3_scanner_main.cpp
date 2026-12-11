#include "vst3_host.h"
#include <windows.h>
#include <cstdio>
#include <string>

// Standalone crash-isolated out-of-process VST3 scanner.
// Usage: BssVstScanner.exe [extraDirsSemicolonSep]
// Outputs one UTF-8 TSV line per plugin: Name\tVendor\tPath\tClassIdHex
static std::string wideToUtf8(const wchar_t* ws) {
    if (!ws || !ws[0]) return {};
    int len = WideCharToMultiByte(CP_UTF8, 0, ws, -1, nullptr, 0, nullptr, nullptr);
    if (len <= 1) return {};
    std::string out(static_cast<size_t>(len - 1), '\0');
    WideCharToMultiByte(CP_UTF8, 0, ws, -1, out.data(), len, nullptr, nullptr);
    return out;
}

int wmain(int argc, wchar_t** argv) {
    // Suppress Windows crash dialogs if a broken third-party .vst3 crashes during probe
    SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX | SEM_NOOPENFILEERRORBOX);

    std::wstring extra = (argc > 1 && argv[1]) ? std::wstring(argv[1]) : std::wstring();
    auto plugins = bss::scanVst3Plugins(extra);
    for (const auto& p : plugins) {
        std::string name = wideToUtf8(p.name);
        std::string vendor = wideToUtf8(p.vendor);
        std::string path = wideToUtf8(p.path);
        std::printf("%s\t%s\t%s\t%s\n", name.c_str(), vendor.c_str(), path.c_str(), p.classIdHex);
    }
    return 0;
}
