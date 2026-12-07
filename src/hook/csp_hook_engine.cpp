#include "csp_paletea/csp_hook_engine.h"

#include <algorithm>
#include <cctype>
#include <cstring>
#include <fstream>
#include <sstream>

namespace cspdp {

namespace {

bool iequals(const char* a, const char* b) {
    if (!a || !b) return false;
    while (*a && *b) {
        if (std::tolower(static_cast<unsigned char>(*a)) !=
            std::tolower(static_cast<unsigned char>(*b))) {
            return false;
        }
        ++a;
        ++b;
    }
    return *a == '\0' && *b == '\0';
}

bool writeProtectedMemory(void* dst, const void* src, size_t len) {
    DWORD oldProt = 0;
    if (!VirtualProtect(dst, len, PAGE_EXECUTE_READWRITE, &oldProt)) {
        return false;
    }
    std::memcpy(dst, src, len);
    DWORD dummy = 0;
    VirtualProtect(dst, len, oldProt, &dummy);
    FlushInstructionCache(GetCurrentProcess(), dst, len);
    return true;
}

std::string trim(const std::string& s) {
    size_t b = 0;
    while (b < s.size() && std::isspace(static_cast<unsigned char>(s[b]))) ++b;
    size_t e = s.size();
    while (e > b && std::isspace(static_cast<unsigned char>(s[e - 1]))) --e;
    return s.substr(b, e - b);
}

// Extracts a JSON string value `"key": "value"` inside a block
bool extractJsonString(const std::string& block, const std::string& key, std::string& out) {
    std::string needle = "\"" + key + "\"";
    size_t pos = block.find(needle);
    if (pos == std::string::npos) return false;
    pos = block.find(':', pos + needle.size());
    if (pos == std::string::npos) return false;
    pos = block.find('"', pos + 1);
    if (pos == std::string::npos) return false;
    size_t end = block.find('"', pos + 1);
    if (end == std::string::npos) return false;
    out = block.substr(pos + 1, end - pos - 1);
    return true;
}

// Finds the `{ ... }` object block associated with `"key": { ... }`
bool extractJsonObject(const std::string& json, const std::string& key, std::string& outBlock) {
    std::string needle = "\"" + key + "\"";
    size_t pos = json.find(needle);
    if (pos == std::string::npos) return false;
    pos = json.find('{', pos + needle.size());
    if (pos == std::string::npos) return false;
    int depth = 0;
    for (size_t i = pos; i < json.size(); ++i) {
        if (json[i] == '{') ++depth;
        else if (json[i] == '}') {
            --depth;
            if (depth == 0) {
                outBlock = json.substr(pos + 1, i - pos - 1);
                return true;
            }
        }
    }
    return false;
}

} // namespace

// ============================================================================
// IatHook
// ============================================================================

bool IatHook::install(HMODULE targetModule, const char* importDllName,
                      const char* funcName, void* detourFn) {
    uninstall();
    if (!targetModule || !importDllName || !funcName || !detourFn) return false;

    auto* base = reinterpret_cast<uint8_t*>(targetModule);
    auto* dos  = reinterpret_cast<IMAGE_DOS_HEADER*>(base);
    if (dos->e_magic != IMAGE_DOS_SIGNATURE) return false;

    auto* nt = reinterpret_cast<IMAGE_NT_HEADERS*>(base + dos->e_lfanew);
    if (nt->Signature != IMAGE_NT_SIGNATURE) return false;

    auto& impDir = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
    if (impDir.VirtualAddress == 0 || impDir.Size == 0) return false;

    auto* desc = reinterpret_cast<IMAGE_IMPORT_DESCRIPTOR*>(base + impDir.VirtualAddress);
    for (; desc->Name != 0; ++desc) {
        const char* dllName = reinterpret_cast<const char*>(base + desc->Name);
        if (!iequals(dllName, importDllName)) continue;

        auto* origThunk = reinterpret_cast<IMAGE_THUNK_DATA*>(
            base + (desc->OriginalFirstThunk ? desc->OriginalFirstThunk : desc->FirstThunk));
        auto* firstThunk = reinterpret_cast<IMAGE_THUNK_DATA*>(base + desc->FirstThunk);

        for (; origThunk->u1.AddressOfData != 0; ++origThunk, ++firstThunk) {
            if (IMAGE_SNAP_BY_ORDINAL(origThunk->u1.Ordinal)) continue;
            auto* impByName = reinterpret_cast<IMAGE_IMPORT_BY_NAME*>(base + origThunk->u1.AddressOfData);
            if (std::strcmp(reinterpret_cast<const char*>(impByName->Name), funcName) != 0) continue;

            void** slot = reinterpret_cast<void**>(&firstThunk->u1.Function);
            DWORD oldProt = 0;
            if (!VirtualProtect(slot, sizeof(void*), PAGE_READWRITE, &oldProt)) {
                return false;
            }
            originalFn_ = *slot;
            *slot = detourFn;
            DWORD dummy = 0;
            VirtualProtect(slot, sizeof(void*), oldProt, &dummy);

            iatSlot_   = slot;
            installed_ = true;
            return true;
        }
    }
    return false;
}

void IatHook::uninstall() {
    if (!installed_ || !iatSlot_) return;
    DWORD oldProt = 0;
    if (VirtualProtect(iatSlot_, sizeof(void*), PAGE_READWRITE, &oldProt)) {
        *iatSlot_ = originalFn_;
        DWORD dummy = 0;
        VirtualProtect(iatSlot_, sizeof(void*), oldProt, &dummy);
    }
    iatSlot_    = nullptr;
    originalFn_ = nullptr;
    installed_  = false;
}

// ============================================================================
// InlineHook (x64 14-byte FF 25 absolute indirect jump)
// ============================================================================

bool InlineHook::install(void* targetFn, void* detourFn) {
    uninstall();
    if (!targetFn || !detourFn) return false;

    targetFn_ = targetFn;
    detourFn_ = detourFn;
    std::memcpy(origBytes_, targetFn_, kPatchSize);

    // FF 25 00 00 00 00  -> jmp qword ptr [rip+0]
    // <8-byte absolute destination address>
    jumpBytes_[0] = 0xFF;
    jumpBytes_[1] = 0x25;
    jumpBytes_[2] = 0x00;
    jumpBytes_[3] = 0x00;
    jumpBytes_[4] = 0x00;
    jumpBytes_[5] = 0x00;
    uint64_t dstAddr = reinterpret_cast<uint64_t>(detourFn_);
    std::memcpy(jumpBytes_ + 6, &dstAddr, sizeof(dstAddr));

    if (!writeProtectedMemory(targetFn_, jumpBytes_, kPatchSize)) {
        targetFn_ = nullptr;
        detourFn_ = nullptr;
        return false;
    }
    installed_ = true;
    return true;
}

void InlineHook::uninstall() {
    if (!installed_ || !targetFn_) return;
    writeProtectedMemory(targetFn_, origBytes_, kPatchSize);
    installed_ = false;
    targetFn_  = nullptr;
    detourFn_  = nullptr;
}

void InlineHook::suspend() {
    if (!installed_ || !targetFn_) return;
    writeProtectedMemory(targetFn_, origBytes_, kPatchSize);
}

void InlineHook::resume() {
    if (!installed_ || !targetFn_) return;
    writeProtectedMemory(targetFn_, jumpBytes_, kPatchSize);
}

// ============================================================================
// PatternScanner
// ============================================================================

bool AobPattern::parse(const std::string& patternStr, AobPattern& out) {
    out.bytes.clear();
    out.mask.clear();
    std::istringstream iss(patternStr);
    std::string tok;
    while (iss >> tok) {
        if (tok == "?" || tok == "??") {
            out.bytes.push_back(0);
            out.mask.push_back(0);
        } else {
            char* endp = nullptr;
            unsigned long val = std::strtoul(tok.c_str(), &endp, 16);
            if (endp == tok.c_str() || val > 0xFF) return false;
            out.bytes.push_back(static_cast<uint8_t>(val));
            out.mask.push_back(1);
        }
    }
    return !out.bytes.empty();
}

uintptr_t PatternScanner::scanRegion(const uint8_t* start, size_t length, const AobPattern& pat) {
    if (!start || pat.bytes.empty() || length < pat.bytes.size()) return 0;
    const size_t patLen = pat.bytes.size();
    const size_t limit  = length - patLen;
    for (size_t i = 0; i <= limit; ++i) {
        bool match = true;
        for (size_t j = 0; j < patLen; ++j) {
            if (pat.mask[j] && start[i + j] != pat.bytes[j]) {
                match = false;
                break;
            }
        }
        if (match) {
            return reinterpret_cast<uintptr_t>(start + i);
        }
    }
    return 0;
}

uintptr_t PatternScanner::scanModuleText(HMODULE module, const std::string& patternStr) {
    if (!module) return 0;
    AobPattern pat;
    if (!AobPattern::parse(patternStr, pat)) return 0;

    auto* base = reinterpret_cast<const uint8_t*>(module);
    auto* dos  = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
    if (dos->e_magic != IMAGE_DOS_SIGNATURE) return 0;

    auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS*>(base + dos->e_lfanew);
    if (nt->Signature != IMAGE_NT_SIGNATURE) return 0;

    const IMAGE_SECTION_HEADER* sec = IMAGE_FIRST_SECTION(nt);
    for (WORD i = 0; i < nt->FileHeader.NumberOfSections; ++i, ++sec) {
        if ((sec->Characteristics & IMAGE_SCN_MEM_EXECUTE) != 0) {
            uintptr_t hit = scanRegion(base + sec->VirtualAddress, sec->Misc.VirtualSize, pat);
            if (hit != 0) return hit;
        }
    }
    return 0;
}

// ============================================================================
// AddrTable
// ============================================================================

bool AddrTable::loadFromFile(const std::string& jsonPath, const std::string& hostVersion) {
    std::ifstream ifs(jsonPath);
    if (!ifs) return false;
    std::ostringstream oss;
    oss << ifs.rdbuf();
    return loadFromJsonString(oss.str(), hostVersion);
}

bool AddrTable::loadFromJsonString(const std::string& jsonText, const std::string& hostVersion) {
    entries_.clear();

    auto parseSection = [&](const std::string& sectionKey) {
        std::string secBlock;
        if (!extractJsonObject(jsonText, sectionKey, secBlock)) return;

        // Parse each `"SymbolName": { "rva": "0x...", "aob": "..." }`
        size_t pos = 0;
        while (pos < secBlock.size()) {
            size_t q1 = secBlock.find('"', pos);
            if (q1 == std::string::npos) break;
            size_t q2 = secBlock.find('"', q1 + 1);
            if (q2 == std::string::npos) break;
            std::string symName = secBlock.substr(q1 + 1, q2 - q1 - 1);

            size_t braceOpen = secBlock.find('{', q2 + 1);
            if (braceOpen == std::string::npos) break;
            int depth = 0;
            size_t braceClose = braceOpen;
            for (size_t i = braceOpen; i < secBlock.size(); ++i) {
                if (secBlock[i] == '{') ++depth;
                else if (secBlock[i] == '}') {
                    --depth;
                    if (depth == 0) {
                        braceClose = i;
                        break;
                    }
                }
            }
            std::string symBody = secBlock.substr(braceOpen + 1, braceClose - braceOpen - 1);

            AddrEntry entry;
            entry.symbolName = symName;
            std::string rvaStr;
            if (extractJsonString(symBody, "rva", rvaStr)) {
                rvaStr = trim(rvaStr);
                if (!rvaStr.empty()) {
                    entry.rva = static_cast<uintptr_t>(std::strtoull(rvaStr.c_str(), nullptr, 0));
                }
            }
            extractJsonString(symBody, "aob", entry.aobPattern);
            entries_[symName] = std::move(entry);
            pos = braceClose + 1;
        }
    };

    // Load "default" first, then override with exact hostVersion if present
    parseSection("default");
    if (!hostVersion.empty()) {
        parseSection(hostVersion);
    }
    return !entries_.empty();
}

uintptr_t AddrTable::resolveSymbol(HMODULE module, const std::string& symbolName) const {
    auto it = entries_.find(symbolName);
    if (it == entries_.end() || !module) return 0;
    const AddrEntry& e = it->second;
    if (e.rva != 0) {
        return reinterpret_cast<uintptr_t>(module) + e.rva;
    }
    if (!e.aobPattern.empty()) {
        return PatternScanner::scanModuleText(module, e.aobPattern);
    }
    return 0;
}

bool AddrTable::hasSymbol(const std::string& symbolName) const {
    return entries_.find(symbolName) != entries_.end();
}

std::string AddrTable::queryModuleFileVersion(HMODULE module) {
    wchar_t path[MAX_PATH] = {};
    if (GetModuleFileNameW(module, path, MAX_PATH) == 0) return {};

    // Dynamically load version.dll so we don't require extra link flags
    HMODULE verDll = LoadLibraryW(L"version.dll");
    if (!verDll) return {};

    using GetFileVersionInfoSizeWFn = DWORD(WINAPI*)(LPCWSTR, LPDWORD);
    using GetFileVersionInfoWFn     = BOOL(WINAPI*)(LPCWSTR, DWORD, DWORD, LPVOID);
    using VerQueryValueWFn          = BOOL(WINAPI*)(LPCVOID, LPCWSTR, LPVOID*, PUINT);

    auto pGetSize = reinterpret_cast<GetFileVersionInfoSizeWFn>(GetProcAddress(verDll, "GetFileVersionInfoSizeW"));
    auto pGetInfo = reinterpret_cast<GetFileVersionInfoWFn>(GetProcAddress(verDll, "GetFileVersionInfoW"));
    auto pQuery   = reinterpret_cast<VerQueryValueWFn>(GetProcAddress(verDll, "VerQueryValueW"));

    std::string result;
    if (pGetSize && pGetInfo && pQuery) {
        DWORD handle = 0;
        DWORD sz = pGetSize(path, &handle);
        if (sz > 0) {
            std::vector<uint8_t> buf(sz);
            if (pGetInfo(path, 0, sz, buf.data())) {
                VS_FIXEDFILEINFO* ffi = nullptr;
                UINT ffiLen = 0;
                if (pQuery(buf.data(), L"\\", reinterpret_cast<LPVOID*>(&ffi), &ffiLen) && ffi) {
                    DWORD major = HIWORD(ffi->dwFileVersionMS);
                    DWORD minor = LOWORD(ffi->dwFileVersionMS);
                    DWORD build = HIWORD(ffi->dwFileVersionLS);
                    DWORD rev   = LOWORD(ffi->dwFileVersionLS);
                    result = std::to_string(major) + "." + std::to_string(minor) + "." +
                             std::to_string(build) + "." + std::to_string(rev);
                }
            }
        }
    }
    FreeLibrary(verDll);
    return result;
}

} // namespace cspdp
