#pragma once

// In-Process Hook Engine for Clip Studio Paint (x64 Windows).
// Inspired by MMmmmoko/ClipStudioPaint-Smooth-Color-Adjustment (CSPMOD.dll + CSPAddrTable.json):
//   - PE Import Address Table (IAT) Hook for Win32 / Wintab / Windows Ink APIs (100% version-agnostic)
//   - x64 Inline Detour Hook (14-byte FF 25 absolute jump) for internal Triglav functions
//   - Masked AOB Pattern Scanner across PE .text sections
//   - Version-adaptive AddrTable JSON loader (`CSPPaleteaAddrTable.json`)

#include <windows.h>
#include <cstdint>
#include <string>
#include <unordered_map>
#include <vector>

namespace cspdp {

// 1. PE Import Address Table (IAT) Hook
class IatHook {
public:
    IatHook() = default;
    ~IatHook() { uninstall(); }

    IatHook(const IatHook&) = delete;
    IatHook& operator=(const IatHook&) = delete;

    bool install(HMODULE targetModule, const char* importDllName,
                 const char* funcName, void* detourFn);
    void uninstall();

    bool  isInstalled() const { return installed_; }
    void* original() const { return originalFn_; }

private:
    void** iatSlot_    = nullptr;
    void*  originalFn_ = nullptr;
    bool   installed_  = false;
};

// 2. x64 Inline Hook (14-byte absolute indirect jump: FF 25 00 00 00 00 <8B addr>)
class InlineHook {
public:
    InlineHook() = default;
    ~InlineHook() { uninstall(); }

    InlineHook(const InlineHook&) = delete;
    InlineHook& operator=(const InlineHook&) = delete;

    bool install(void* targetFn, void* detourFn);
    void uninstall();

    // Temporarily restores original bytes so the detour can invoke the original function safely
    void suspend();
    void resume();

    bool  isInstalled() const { return installed_; }
    void* target() const { return targetFn_; }

private:
    static constexpr size_t kPatchSize = 14;
    void*   targetFn_  = nullptr;
    void*   detourFn_  = nullptr;
    uint8_t origBytes_[kPatchSize]{};
    uint8_t jumpBytes_[kPatchSize]{};
    bool    installed_ = false;
};

// 3. Masked AOB Pattern Scanner (e.g. "48 89 5C 24 ?? 57 48 83 EC 20")
struct AobPattern {
    std::vector<uint8_t> bytes;
    std::vector<uint8_t> mask; // 1 = exact match, 0 = wildcard ("??")

    static bool parse(const std::string& patternStr, AobPattern& out);
};

class PatternScanner {
public:
    static uintptr_t scanRegion(const uint8_t* start, size_t length, const AobPattern& pat);
    static uintptr_t scanModuleText(HMODULE module, const std::string& patternStr);
};

// 4. Version-Adaptive Address Table (`CSPPaleteaAddrTable.json`)
struct AddrEntry {
    std::string symbolName;
    uintptr_t   rva = 0;         // Optional exact RVA for a specific CSP version
    std::string aobPattern;      // Optional fallback AOB pattern for cross-version resilience
};

class AddrTable {
public:
    // Loads entries matching `hostVersion` (e.g. "5.0.0") or "default" fallback section
    bool loadFromFile(const std::string& jsonPath, const std::string& hostVersion);
    bool loadFromJsonString(const std::string& jsonText, const std::string& hostVersion);

    // Resolves a symbol in `module`: tries RVA first (if non-zero), then AOB scan
    uintptr_t resolveSymbol(HMODULE module, const std::string& symbolName) const;
    bool hasSymbol(const std::string& symbolName) const;

    // Queries PE FileVersion string (e.g. "5.0.0.0") of a loaded module
    static std::string queryModuleFileVersion(HMODULE module);

private:
    std::unordered_map<std::string, AddrEntry> entries_;
};

} // namespace cspdp
