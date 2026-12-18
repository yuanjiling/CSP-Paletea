#include "csp_paletea/csp_native_bridge.h"
#include "csp_paletea/csp_hook_engine.h"

#include <algorithm>
#include <cctype>
#include <cwctype>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <unordered_set>

namespace cspdp {

namespace {

std::string wideToUtf8Local(const wchar_t* ws) {
    if (!ws || !ws[0]) return {};
    int wlen = static_cast<int>(wcslen(ws));
    int len = WideCharToMultiByte(CP_UTF8, 0, ws, wlen, nullptr, 0, nullptr, nullptr);
    if (len <= 0) return {};
    std::string out(static_cast<size_t>(len), '\0');
    WideCharToMultiByte(CP_UTF8, 0, ws, wlen, out.data(), len, nullptr, nullptr);
    return out;
}

bool extractJsonNumberRva(const std::string& json, const std::string& key, uint64_t& outVal) {
    std::string needle = "\"" + key + "\"";
    size_t pos = json.find(needle);
    if (pos == std::string::npos) return false;
    pos = json.find(':', pos + needle.size());
    if (pos == std::string::npos) return false;
    ++pos;
    while (pos < json.size() && std::isspace(static_cast<unsigned char>(json[pos]))) ++pos;
    if (pos >= json.size()) return false;
    char* endp = nullptr;
    unsigned long long val = std::strtoull(json.c_str() + pos, &endp, 0);
    if (endp == json.c_str() + pos) return false;
    outVal = static_cast<uint64_t>(val);
    return true;
}

bool extractJsonStringVal(const std::string& json, const std::string& key, std::string& outVal) {
    std::string needle = "\"" + key + "\"";
    size_t searchFrom = 0;
    while (searchFrom < json.size()) {
        size_t pos = json.find(needle, searchFrom);
        if (pos == std::string::npos) return false;
        searchFrom = pos + needle.size();
        size_t colon = json.find(':', searchFrom);
        if (colon == std::string::npos) return false;
        size_t valPos = colon + 1;
        while (valPos < json.size() && std::isspace(static_cast<unsigned char>(json[valPos]))) {
            ++valPos;
        }
        // Only match when the value is actually a quoted string (skips numeric RVAs like "CspVersion" : 95548944!)
        if (valPos < json.size() && json[valPos] == '"') {
            size_t end = json.find('"', valPos + 1);
            if (end != std::string::npos) {
                outVal = json.substr(valPos + 1, end - valPos - 1);
                return true;
            }
        }
    }
    return false;
}

} // namespace

CspNativeBridge& CspNativeBridge::instance() {
    static CspNativeBridge inst;
    return inst;
}

bool CspNativeBridge::isPtrValid(uintptr_t addr, size_t bytes) {
    if (addr < 0x10000) return false;
    MEMORY_BASIC_INFORMATION mbi{};
    if (VirtualQuery(reinterpret_cast<LPCVOID>(addr), &mbi, sizeof(mbi)) == 0) {
        return false;
    }
    if (mbi.State != MEM_COMMIT) return false;
    DWORD prot = mbi.Protect & 0xFF;
    bool readable = (prot == PAGE_READONLY || prot == PAGE_READWRITE ||
                     prot == PAGE_WRITECOPY || prot == PAGE_EXECUTE_READ ||
                     prot == PAGE_EXECUTE_READWRITE || prot == PAGE_EXECUTE_WRITECOPY);
    if (!readable || (mbi.Protect & (PAGE_GUARD | PAGE_NOACCESS)) != 0) {
        return false;
    }
    uintptr_t regionEnd = reinterpret_cast<uintptr_t>(mbi.BaseAddress) + mbi.RegionSize;
    return (addr + bytes) <= regionEnd;
}

bool CspNativeBridge::initialize(HINSTANCE pluginModule) {
    HMODULE hostMod = GetModuleHandleW(nullptr);
    if (!hostMod) return false;
    moduleBase_ = reinterpret_cast<uintptr_t>(hostMod);

    const std::string hostVersion = AddrTable::queryModuleFileVersion(hostMod);

    // Search for CSPAddrTable.json in:
    //   1) Next to CLIPStudioPaint.exe / UDMPaintPRO.exe / UDMPaintEX.exe (where CSPMOD installs it when writable)
    //   2) %APPDATA%\CSPMOD\AddressTable\CSPAddrTable-<exe>-<ver>.json (CSPMOD fallback for read-only Program Files installs!)
    //   3) Next to CSPPaleteaPlugin.dll
    std::vector<std::filesystem::path> candidates;
    std::wstring exeFilename;
    wchar_t exePath[MAX_PATH] = {};
    if (GetModuleFileNameW(nullptr, exePath, MAX_PATH) > 0) {
        std::filesystem::path exeP(exePath);
        exeFilename = exeP.filename().wstring();
        udm405_ = (hostVersion == "4.0.5.0" || hostVersion == "4.0.5") &&
                  (_wcsicmp(exeFilename.c_str(), L"UDMPaintEX.exe") == 0 ||
                   _wcsicmp(exeFilename.c_str(), L"UDMPaintPRO.exe") == 0);
        candidates.push_back(exeP.parent_path() / L"CSPAddrTable.json");
    }

    wchar_t appData[MAX_PATH] = {};
    DWORD appDataLen = GetEnvironmentVariableW(L"APPDATA", appData, MAX_PATH);
    if (appDataLen > 0 && appDataLen < MAX_PATH) {
        const std::filesystem::path prefDir = std::filesystem::path(appData) / L"CSPMOD" / L"AddressTable";
        if (!exeFilename.empty() && !hostVersion.empty()) {
            // CSPMOD drops a trailing ".0" 4th component (e.g. "4.0.5.0" -> "4.0.5")
            std::string shortVer = hostVersion;
            if (std::count(shortVer.begin(), shortVer.end(), '.') == 3 &&
                shortVer.size() > 2 && shortVer.compare(shortVer.size() - 2, 2, ".0") == 0) {
                shortVer.resize(shortVer.size() - 2);
            }
            std::wstring shortVerW(shortVer.begin(), shortVer.end());
            std::wstring fullVerW(hostVersion.begin(), hostVersion.end());
            candidates.push_back(prefDir / (L"CSPAddrTable-" + exeFilename + L"-" + shortVerW + L".json"));
            if (fullVerW != shortVerW) {
                candidates.push_back(prefDir / (L"CSPAddrTable-" + exeFilename + L"-" + fullVerW + L".json"));
            }
        }
        candidates.push_back(prefDir / L"CSPAddrTable.json");
    }

    if (pluginModule) {
        wchar_t dllPath[MAX_PATH] = {};
        if (GetModuleFileNameW(pluginModule, dllPath, MAX_PATH) > 0) {
            candidates.push_back(std::filesystem::path(dllPath).parent_path() / L"CSPAddrTable.json");
        }
    }

    for (const auto& p : candidates) {
        std::ifstream ifs(p);
        if (!ifs) continue;
        std::ostringstream oss;
        oss << ifs.rdbuf();
        const std::string jsonStr = oss.str();

        // Safety guard: never load RVAs from a CSPAddrTable.json built for a different CSP version!
        // When versions differ (e.g. friend runs CSP 3.x/4.x), fall through cleanly to our universal AOB scanner.
        std::string tableVer;
        if (extractJsonStringVal(jsonStr, "CspVersion", tableVer) &&
            !tableVer.empty() && !hostVersion.empty()) {
            bool match = (hostVersion == tableVer) ||
                         (hostVersion.rfind(tableVer + ".", 0) == 0) ||
                         (tableVer.rfind(hostVersion + ".", 0) == 0);
            if (!match) {
                continue;
            }
        }

        if (loadCspAddrTableJson(jsonStr, moduleBase_)) {
            initialized_ = true;
            return true;
        }
    }
    return false;
}

bool CspNativeBridge::loadCspAddrTableJson(const std::string& jsonText, uintptr_t moduleBase) {
    moduleBase_ = moduleBase;
    extractJsonStringVal(jsonText, "CspVersion", cspVersion_);

    auto resolve = [&](const char* key, uintptr_t& dst) {
        uint64_t rva = 0;
        if (extractJsonNumberRva(jsonText, key, rva) && rva > 0) {
            dst = moduleBase + static_cast<uintptr_t>(rva);
        }
    };

    resolve("CSPInfo_CanvasSize",                addrCanvasSizeBase_);
    resolve("CSPInfo_NativeWindowHandle",        addrNativeWindowBase_);
    resolve("CSPInfo_UIColorTable",              addrColorTableBase_);
    resolve("LayerObject_Base",                  addrLayerBase_);
    resolve("LayerObject_CreateLayer_Func",      addrCreateLayerFunc_);
    resolve("LayerObject_SelectThisLayer_Func",  addrSelectLayerFunc_);
    resolve("LayerObject_MoveUp_Func",           addrMoveUpFunc_);
    resolve("LayerObject_MoveDown_Func",         addrMoveDownFunc_);
    resolve("LayerObject_GetMenuFuncParam2_Func",addrGetMenuParam2Func_);
    resolve("LayerObject_ReleaseMenuFuncParam2_Func", addrRelMenuParam2Func_);

    return (addrCanvasSizeBase_ != 0 || addrLayerBase_ != 0);
}

void CspNativeBridge::setDynamicFallbacks(uintptr_t controllerRootAddr,
                                          std::function<bool()> createLayerViaCommand,
                                          std::function<bool()> deleteLayerViaCommand,
                                          std::function<bool()> moveUpViaCommand,
                                          std::function<bool()> moveDownViaCommand,
                                          std::function<bool()> selectUpViaCommand,
                                          std::function<bool()> selectDownViaCommand,
                                          std::function<bool()> createFolderViaCommand,
                                          uintptr_t selectLayerFuncAddr,
                                          uintptr_t deleteLayerFuncAddr) {
    if (controllerRootAddr != 0) {
        if (addrCanvasSizeBase_ == 0) addrCanvasSizeBase_ = controllerRootAddr;
        if (addrLayerBase_ == 0)      addrLayerBase_      = controllerRootAddr;
        initialized_ = true;
    }
    if (selectLayerFuncAddr != 0 && addrSelectLayerFunc_ == 0) {
        addrSelectLayerFunc_ = selectLayerFuncAddr;
    }
    if (deleteLayerFuncAddr != 0 && addrDeleteLayerFunc_ == 0) {
        addrDeleteLayerFunc_ = deleteLayerFuncAddr;
    }
    if (createLayerViaCommand)  createLayerCommandFallback_  = std::move(createLayerViaCommand);
    if (createFolderViaCommand) createFolderCommandFallback_ = std::move(createFolderViaCommand);
    if (deleteLayerViaCommand)  deleteLayerCommandFallback_  = std::move(deleteLayerViaCommand);
    if (moveUpViaCommand)       moveUpCommandFallback_       = std::move(moveUpViaCommand);
    if (moveDownViaCommand)     moveDownCommandFallback_     = std::move(moveDownViaCommand);
    if (selectUpViaCommand)     selectUpCommandFallback_     = std::move(selectUpViaCommand);
    if (selectDownViaCommand)   selectDownCommandFallback_   = std::move(selectDownViaCommand);
}

bool CspNativeBridge::getCurrentCanvasSize(uint32_t& outW, uint32_t& outH) const {
    if (!addrCanvasSizeBase_ || !isPtrValid(addrCanvasSizeBase_)) return false;
    uintptr_t p = *reinterpret_cast<const uintptr_t*>(addrCanvasSizeBase_);
    if (!isPtrValid(p + 0x290)) return false;
    p = *reinterpret_cast<const uintptr_t*>(p + 0x290);
    if (!isPtrValid(p + 0x20)) return false;
    p = *reinterpret_cast<const uintptr_t*>(p + 0x20);
    if (!isPtrValid(p + 0x38)) return false;
    p = *reinterpret_cast<const uintptr_t*>(p + 0x38);
    if (!isPtrValid(p + 0x2B8, 8)) return false;

    uint32_t w = *reinterpret_cast<const uint32_t*>(p + 0x2B8);
    uint32_t h = *reinterpret_cast<const uint32_t*>(p + 0x2BC);
    if (w == 0 || h == 0 || w > 32768 || h > 32768) return false;
    outW = w;
    outH = h;
    return true;
}

HWND CspNativeBridge::getNativeMainWindow() const {
    if (!addrNativeWindowBase_ || !isPtrValid(addrNativeWindowBase_)) return nullptr;
    HWND hwnd = reinterpret_cast<HWND>(*reinterpret_cast<const uintptr_t*>(addrNativeWindowBase_));
    return IsWindow(hwnd) ? hwnd : nullptr;
}

namespace {

bool readBgr24(uintptr_t tableBase, uintptr_t offset, COLORREF& outCol) {
    if (!CspNativeBridge::isPtrValid(tableBase + offset, 3)) return false;
    const auto* p = reinterpret_cast<const uint8_t*>(tableBase + offset);
    outCol = RGB(p[2], p[1], p[0]); // CSP stores BGR bytes
    return true;
}

bool readRgb96(uintptr_t tableBase, uintptr_t offset, COLORREF& outCol) {
    if (!CspNativeBridge::isPtrValid(tableBase + offset, 12)) return false;
    const auto* p = reinterpret_cast<const uint8_t*>(tableBase + offset);
    outCol = RGB(p[3], p[7], p[11]); // 3 x uint32 channels; MSB is 8-bit color
    return true;
}

COLORREF adjustBrightness(COLORREF c, int delta) {
    auto clamp = [](int v) -> BYTE { return static_cast<BYTE>(v < 0 ? 0 : (v > 255 ? 255 : v)); };
    return RGB(clamp(GetRValue(c) + delta), clamp(GetGValue(c) + delta), clamp(GetBValue(c) + delta));
}

} // namespace

bool CspNativeBridge::readThemeColors(CspThemeColors& out) const {
    if (!addrColorTableBase_ || !isPtrValid(addrColorTableBase_)) return false;
    uintptr_t p = *reinterpret_cast<const uintptr_t*>(addrColorTableBase_);
    if (!isPtrValid(p + 8)) return false;
    uintptr_t table = *reinterpret_cast<const uintptr_t*>(p + 8);
    if (!isPtrValid(table, 0x290)) return false;

    COLORREF cBg = 0, cCard = 0, cCtrl = 0, cText = 0, cSep = 0, cBlue = 0;
    if (!readBgr24(table, 0x24, cBg) ||
        !readBgr24(table, 0x48, cCard) ||
        !readBgr24(table, 0xF0, cCtrl) ||
        !readBgr24(table, 0x120, cText) ||
        !readBgr24(table, 0x264, cSep)) {
        return false;
    }

    const int textLum = (static_cast<int>(GetRValue(cText)) + GetGValue(cText) + GetBValue(cText)) / 3;
    const bool isDark = (textLum > 136);

    out.valid        = true;
    out.isDark       = isDark;
    out.bg           = cBg;
    out.card         = cCard;
    out.cardBorder   = cSep;
    out.secondaryBtn = cCtrl;
    out.textPrimary  = cText;
    out.inputBg      = isDark ? adjustBrightness(cCard, -16) : adjustBrightness(cCard, 18);
    out.textMuted    = isDark ? adjustBrightness(cText, -72) : adjustBrightness(cText, 78);

    if (readRgb96(table, 0x21C, cBlue) && (GetRValue(cBlue) + GetGValue(cBlue) + GetBValue(cBlue)) > 40) {
        out.primaryBtn  = cBlue;
        out.primaryDown = adjustBrightness(cBlue, -24);
    } else {
        out.primaryBtn  = RGB(66, 133, 244);
        out.primaryDown = RGB(51, 111, 214);
    }

    if (isDark) {
        out.dangerBg     = RGB(74, 44, 48);
        out.dangerBorder = RGB(110, 56, 62);
        out.dangerText   = RGB(255, 138, 138);
        out.greenText    = RGB(52, 211, 153);
        out.greenPillBg  = RGB(24, 62, 50);
        out.greenPillBd  = RGB(42, 118, 92);
    } else {
        out.dangerBg     = RGB(253, 232, 232);
        out.dangerBorder = RGB(230, 160, 160);
        out.dangerText   = RGB(185, 28, 28);
        out.greenText    = RGB(5, 122, 85);
        out.greenPillBg  = RGB(222, 247, 236);
        out.greenPillBd  = RGB(132, 225, 188);
    }
    return true;
}

bool CspNativeBridge::readLayerAt(uintptr_t ptr, uintptr_t ptrRef, NativeCspLayerInfo& out) const {
    if (!isPtrValid(ptr, layoutOffsets_.minLayerStructSize())) return false;
    out.ptr      = ptr;
    out.ptrRef   = ptrRef;
    out.selected = ((*reinterpret_cast<const uint8_t*>(ptr + 0x16C)) & 0x1) != 0;
    out.visible  = ((*reinterpret_cast<const uint8_t*>(ptr + 0x170)) & 0x1) != 0;
    out.locked      = ((*reinterpret_cast<const uint8_t*>(ptr + 0x174)) & 0x1) != 0;
    const uint8_t grpFlags = *reinterpret_cast<const uint8_t*>(ptr + layoutOffsets_.folderFlagsOffset);
    out.isGroup     = (grpFlags & 0x1) != 0;
    out.isGroupOpen = out.isGroup && ((grpFlags & 0x10) == 0);
    out.opacity     = *reinterpret_cast<const uint16_t*>(ptr + 0x1A0) & 0x1FFu;
    out.effectiveVisible = out.visible;
    out.effectiveOpacity = (out.opacity >= 256) ? 255 : static_cast<uint8_t>(out.opacity);

    uintptr_t namePtr = *reinterpret_cast<const uintptr_t*>(ptr + 0x138);
    if (isPtrValid(namePtr, 4)) {
        out.nameUtf8 = wideToUtf8Local(reinterpret_cast<const wchar_t*>(namePtr));
    }
    if (out.nameUtf8.empty()) {
        out.nameUtf8 = "CSP图层";
    }
    return true;
}

bool CspNativeBridge::getCurrentLayer(NativeCspLayerInfo& outLayer) const {
    if (!addrLayerBase_ || !isPtrValid(addrLayerBase_)) return false;
    const uintptr_t app = *reinterpret_cast<const uintptr_t*>(addrLayerBase_);
    if (!app) return false;

    // Primary path (matches CSP's own GetLayer ABI across CSP 2.x / 3.x / 4.x / 5.0 / 5.2.1+):
    //   app -> +0x1D0 (active document) -> +0x100 -> +0xA0 -> +0x88 -> +0x18/+0x20 (current layer shared_ptr)
    if (isPtrValid(app + 0x1D0)) {
        uintptr_t p = *reinterpret_cast<const uintptr_t*>(app + 0x1D0);
        if (p && isPtrValid(p + 0x100)) {
            p = *reinterpret_cast<const uintptr_t*>(p + 0x100);
            if (p && isPtrValid(p + 0xA0)) {
                p = *reinterpret_cast<const uintptr_t*>(p + 0xA0);
                if (p && isPtrValid(p + 0x88)) {
                    p = *reinterpret_cast<const uintptr_t*>(p + 0x88);
                    if (p && isPtrValid(p + 0x18, 2 * sizeof(uintptr_t))) {
                        uintptr_t objPtr = *reinterpret_cast<const uintptr_t*>(p + 0x18);
                        uintptr_t refPtr = *reinterpret_cast<const uintptr_t*>(p + 0x20);
                        if (objPtr && readLayerAt(objPtr, refPtr, outLayer)) {
                            return true;
                        }
                    }
                }
            }
        }
    }

    // Legacy fallback chain
    uintptr_t p = app;
    if (!isPtrValid(p + 0x290)) return false;
    p = *reinterpret_cast<const uintptr_t*>(p + 0x290);
    if (!isPtrValid(p + 0x20)) return false;
    p = *reinterpret_cast<const uintptr_t*>(p + 0x20);
    if (!isPtrValid(p + 0x38)) return false;
    p = *reinterpret_cast<const uintptr_t*>(p + 0x38);
    if (!isPtrValid(p + 0x240)) return false;
    p = *reinterpret_cast<const uintptr_t*>(p + 0x240);
    if (!isPtrValid(p + 0x378, 2 * sizeof(uintptr_t))) return false;

    uintptr_t objPtr = *reinterpret_cast<const uintptr_t*>(p + 0x378);
    uintptr_t refPtr = *reinterpret_cast<const uintptr_t*>(p + 0x380);
    return readLayerAt(objPtr, refPtr, outLayer);
}

uintptr_t CspNativeBridge::getCurrentDocumentRootPtr() const {
    if (!addrLayerBase_ || !isPtrValid(addrLayerBase_)) return 0;

    // Primary path: walk up parent weak_ptr from the active layer to the hidden document root LayerObject.
    // Works across CSP 2.x-5.2.1+ regardless of document-controller internal field shifts!
    NativeCspLayerInfo cur{};
    if (getCurrentLayer(cur) && cur.ptr) {
        uintptr_t node = cur.ptr;
        std::unordered_set<uintptr_t> visited;
        for (int depth = 0; depth < 32 && node; ++depth) {
            if (!visited.insert(node).second) break;
            if (!isPtrValid(node, layoutOffsets_.minLayerStructSize())) break;
            uintptr_t parPtr  = *reinterpret_cast<const uintptr_t*>(node + layoutOffsets_.parentPtrOffset);
            uintptr_t parCtrl = *reinterpret_cast<const uintptr_t*>(node + layoutOffsets_.parentCtrlOffset);
            bool hasLiveParent = false;
            if (parPtr && parCtrl && isPtrValid(parCtrl + 8, 4) && isPtrValid(parPtr, layoutOffsets_.minLayerStructSize())) {
                uint32_t strongCount = *reinterpret_cast<const uint32_t*>(parCtrl + 8);
                if (strongCount > 0 && strongCount < 10000000u) {
                    hasLiveParent = true;
                }
            }
            if (!hasLiveParent) {
                if (node != cur.ptr) {
                    uintptr_t beg = *reinterpret_cast<const uintptr_t*>(node + layoutOffsets_.childrenBeginOffset);
                    uintptr_t end = *reinterpret_cast<const uintptr_t*>(node + layoutOffsets_.childrenEndOffset);
                    if (end > beg && isPtrValid(beg) && ((end - beg) >> 4) <= 1024) {
                        return node;
                    }
                }
                break;
            }
            node = parPtr;
        }
    }

    // Legacy fallback chain
    uintptr_t p = *reinterpret_cast<const uintptr_t*>(addrLayerBase_);
    if (!isPtrValid(p + 0x290)) return 0;
    p = *reinterpret_cast<const uintptr_t*>(p + 0x290);
    if (!isPtrValid(p + 0x20)) return 0;
    p = *reinterpret_cast<const uintptr_t*>(p + 0x20);
    if (!isPtrValid(p + 0x38)) return 0;
    p = *reinterpret_cast<const uintptr_t*>(p + 0x38);
    if (!isPtrValid(p + 0x270)) return 0;
    p = *reinterpret_cast<const uintptr_t*>(p + 0x270);
    if (!isPtrValid(p)) return 0;
    p = *reinterpret_cast<const uintptr_t*>(p);
    if (!isPtrValid(p + 0x20)) return 0;
    uintptr_t rootPtr = *reinterpret_cast<const uintptr_t*>(p + 0x20);
    return isPtrValid(rootPtr, layoutOffsets_.minLayerStructSize()) ? rootPtr : 0;
}

std::vector<NativeCspLayerInfo> CspNativeBridge::listRootLayers() const {
    std::vector<NativeCspLayerInfo> out;
    uintptr_t rootPtr = getCurrentDocumentRootPtr();
    if (!rootPtr) return out;

    uintptr_t begin = *reinterpret_cast<const uintptr_t*>(rootPtr + layoutOffsets_.childrenBeginOffset);
    uintptr_t end   = *reinterpret_cast<const uintptr_t*>(rootPtr + layoutOffsets_.childrenEndOffset);
    if (end <= begin || !isPtrValid(begin)) return out;

    size_t count = static_cast<size_t>((end - begin) >> 4);
    if (count > 512) count = 512; // sanity bound

    for (size_t i = 0; i < count; ++i) {
        uintptr_t slot = begin + i * (2 * sizeof(uintptr_t));
        if (!isPtrValid(slot, 2 * sizeof(uintptr_t))) break;
        uintptr_t lPtr = *reinterpret_cast<const uintptr_t*>(slot);
        uintptr_t rPtr = *reinterpret_cast<const uintptr_t*>(slot + sizeof(uintptr_t));
        NativeCspLayerInfo info;
        if (readLayerAt(lPtr, rPtr, info)) {
            out.push_back(std::move(info));
        }
    }
    return out;
}

std::vector<NativeCspLayerInfo> CspNativeBridge::listAllLayersRecursive() const {
    std::vector<NativeCspLayerInfo> out;
    auto roots = listRootLayers();
    if (roots.empty()) return out;

    auto collectChildren = [&](auto& selfRef, NativeCspLayerInfo node, const std::string& parentPath,
                               uintptr_t parentPtr, size_t siblingIdx, int depth, bool parentVis, uint32_t parentOp) -> void {
        if (depth > 16 || out.size() >= 1024) return;
        std::string seg = std::to_string(siblingIdx) + ":" + node.nameUtf8;
        node.treePath  = parentPath.empty() ? seg : (parentPath + "/" + seg);
        node.parentPtr = parentPtr;
        node.depth     = depth;
        const bool effVis = parentVis && node.visible;
        const uint32_t ownOp = (node.opacity >= 256) ? 255u : static_cast<uint32_t>(node.opacity);
        const uint32_t effOp = (parentOp * ownOp + 127u) / 255u;
        node.effectiveVisible = effVis;
        node.effectiveOpacity = static_cast<uint8_t>(effOp > 255u ? 255u : effOp);
        const std::string myPath = node.treePath;
        const bool isGrp = node.isGroup;
        const uintptr_t nodePtr = node.ptr;
        out.push_back(std::move(node));
        if (!isGrp || !isPtrValid(nodePtr, layoutOffsets_.minLayerStructSize())) return;

        uintptr_t begin = *reinterpret_cast<const uintptr_t*>(nodePtr + layoutOffsets_.childrenBeginOffset);
        uintptr_t end   = *reinterpret_cast<const uintptr_t*>(nodePtr + layoutOffsets_.childrenEndOffset);
        if (end <= begin || !isPtrValid(begin)) return;

        size_t count = static_cast<size_t>((end - begin) >> 4);
        if (count > 512) count = 512;
        for (size_t i = 0; i < count; ++i) {
            uintptr_t slot = begin + i * (2 * sizeof(uintptr_t));
            if (!isPtrValid(slot, 2 * sizeof(uintptr_t))) break;
            uintptr_t lPtr = *reinterpret_cast<const uintptr_t*>(slot);
            uintptr_t rPtr = *reinterpret_cast<const uintptr_t*>(slot + sizeof(uintptr_t));
            NativeCspLayerInfo child;
            if (readLayerAt(lPtr, rPtr, child)) {
                selfRef(selfRef, std::move(child), myPath, nodePtr, i, depth + 1, effVis, effOp);
            }
        }
    };

    for (size_t i = 0; i < roots.size(); ++i) {
        collectChildren(collectChildren, std::move(roots[i]), "", 0, i, 0, true, 255u);
    }
    return out;
}

bool CspNativeBridge::isNativeLayerAlive(uintptr_t layerPtr, uintptr_t layerCtrl) const {
    if (layerPtr <= 0x10000000ULL) return false;
    if (!initialized_) return true; // Non-CSP test environment

    const size_t minSize = layoutOffsets_.minLayerStructSize();

    // O(1) fast path: check the active layer pointer pair directly (zero tree walk, zero allocations)
    if (addrLayerBase_ && isPtrValid(addrLayerBase_)) {
        uintptr_t p = *reinterpret_cast<const uintptr_t*>(addrLayerBase_);
        if (isPtrValid(p + 0x290)) {
            p = *reinterpret_cast<const uintptr_t*>(p + 0x290);
            if (isPtrValid(p + 0x20)) {
                p = *reinterpret_cast<const uintptr_t*>(p + 0x20);
                if (isPtrValid(p + 0x38)) {
                    p = *reinterpret_cast<const uintptr_t*>(p + 0x38);
                    if (isPtrValid(p + 0x240)) {
                        p = *reinterpret_cast<const uintptr_t*>(p + 0x240);
                        if (isPtrValid(p + 0x378, 2 * sizeof(uintptr_t))) {
                            const uintptr_t curObj = *reinterpret_cast<const uintptr_t*>(p + 0x378);
                            const uintptr_t curRef = *reinterpret_cast<const uintptr_t*>(p + 0x380);
                            if (curObj == layerPtr && (layerCtrl == 0 || curRef == layerCtrl)) {
                                return isPtrValid(layerPtr, minSize);
                            }
                        }
                    }
                }
            }
        }
    }

    // Zero-allocation pure pointer DFS over the active document's live layer tree
    const uintptr_t rootPtr = getCurrentDocumentRootPtr();
    if (!rootPtr) return false;

    size_t visitedCount = 0;
    auto walkChildren = [&](auto& selfRef, uintptr_t containerPtr, int depth) -> bool {
        if (depth > 16 || visitedCount >= 1024 || !isPtrValid(containerPtr, minSize)) return false;
        const uintptr_t begin = *reinterpret_cast<const uintptr_t*>(containerPtr + layoutOffsets_.childrenBeginOffset);
        const uintptr_t end   = *reinterpret_cast<const uintptr_t*>(containerPtr + layoutOffsets_.childrenEndOffset);
        if (end <= begin || !isPtrValid(begin)) return false;

        size_t count = static_cast<size_t>((end - begin) >> 4);
        if (count > 512) count = 512;
        for (size_t i = 0; i < count && visitedCount < 1024; ++i) {
            const uintptr_t slot = begin + i * (2 * sizeof(uintptr_t));
            if (!isPtrValid(slot, 2 * sizeof(uintptr_t))) break;
            const uintptr_t lPtr = *reinterpret_cast<const uintptr_t*>(slot);
            const uintptr_t rPtr = *reinterpret_cast<const uintptr_t*>(slot + sizeof(uintptr_t));
            if (lPtr <= 0x10000000ULL) continue;
            ++visitedCount;
            if (lPtr == layerPtr && (layerCtrl == 0 || rPtr == layerCtrl)) {
                return isPtrValid(lPtr, minSize);
            }
            if (isPtrValid(lPtr, minSize)) {
                const uint8_t grpFlags = *reinterpret_cast<const uint8_t*>(lPtr + layoutOffsets_.folderFlagsOffset);
                if ((grpFlags & 0x01) != 0 && selfRef(selfRef, lPtr, depth + 1)) {
                    return true;
                }
            }
        }
        return false;
    };

    return walkChildren(walkChildren, rootPtr, 0);
}

namespace {

std::string cleanCspWindowTitleUtf8(const std::wstring& raw) {
    if (raw.empty()) return {};
    std::wstring s = raw;
    // Strip trailing host app suffix (" - CLIP STUDIO PAINT...", " - 优动漫 PAINT...", " - UDM PAINT...")
    static const wchar_t* kHostSuffixes[] = {
        L" - CLIP STUDIO PAINT",
        L" - Clip Studio Paint",
        L" - 优动漫 PAINT",
        L" - 优动漫PAINT",
        L" - 優動漫 PAINT",
        L" - 優動漫PAINT",
        L" - UDM PAINT",
        L" - UDMPAINT",
    };
    for (const wchar_t* suf : kHostSuffixes) {
        size_t pos = s.find(suf);
        if (pos != std::wstring::npos) {
            s = s.substr(0, pos);
            break;
        }
    }

    auto trimRight = [](std::wstring& str) {
        while (!str.empty() && (str.back() == L' ' || str.back() == L'\t' || str.back() == L'-' || str.back() == L'*')) {
            str.pop_back();
        }
    };
    trimRight(s);

    // Strip CSP zoom/color-profile suffix like " : 100% (RGB)" or " : 50%"
    size_t colonPos = s.rfind(L" : ");
    if (colonPos != std::wstring::npos && s.find(L'%', colonPos) != std::wstring::npos) {
        s = s.substr(0, colonPos);
        trimRight(s);
    }

    // Strip trailing parenthesized zoom indicator like " (100%)" or " (50%, RGB)" while keeping e.g. "角色(定稿).clip"
    while (!s.empty() && s.back() == L')') {
        size_t lp = s.rfind(L'(');
        if (lp == std::wstring::npos) break;
        std::wstring inside = s.substr(lp);
        if (inside.find(L'%') != std::wstring::npos) {
            s = s.substr(0, lp);
            trimRight(s);
        } else {
            break;
        }
    }

    // Filter bare host-app window titles when no canvas is open (covers CSP & 优动漫 PAINT PRO/EX/DEBUT)
    std::wstring compactUpper;
    compactUpper.reserve(s.size());
    for (wchar_t ch : s) {
        if (ch == L' ' || ch == L'\t') continue;
        if (ch >= L'a' && ch <= L'z') ch = static_cast<wchar_t>(ch - L'a' + L'A');
        compactUpper.push_back(ch);
    }
    if (compactUpper == L"CLIPSTUDIOPAINT"      || compactUpper == L"CLIPSTUDIOPAINTEX"    ||
        compactUpper == L"CLIPSTUDIOPAINTPRO"   || compactUpper == L"CLIPSTUDIOPAINTDEBUT" ||
        compactUpper == L"CLIPSTUDIO"           ||
        compactUpper == L"优动漫PAINT"           || compactUpper == L"优动漫PAINTEX"         ||
        compactUpper == L"优动漫PAINTPRO"        || compactUpper == L"优动漫PAINTDEBUT"      ||
        compactUpper == L"优动漫"                ||
        compactUpper == L"優動漫PAINT"           || compactUpper == L"優動漫PAINTEX"         ||
        compactUpper == L"優動漫PAINTPRO"        || compactUpper == L"優動漫PAINTDEBUT"      ||
        compactUpper == L"優動漫"                ||
        compactUpper == L"UDMPAINT"             || compactUpper == L"UDMPAINTEX"           ||
        compactUpper == L"UDMPAINTPRO"          || compactUpper == L"UDMPAINTDEBUT") {
        return {};
    }
    return wideToUtf8Local(s.c_str());
}

int classifyCanvasFileExtTier(const std::wstring& s) {
    // Returns: 2 = primary project (.clip/.lip/.psd/.psb/.cmc), 1 = image (.png/.jpg/.jpeg/.tif/.tiff/.bmp/.webp), 0 = none
    if (s.size() < 5) return 0;
    std::wstring low = s;
    for (auto& c : low) c = static_cast<wchar_t>(towlower(c));
    auto endsWith = [&](const wchar_t* ext) {
        size_t n = wcslen(ext);
        return low.size() >= n && low.compare(low.size() - n, n, ext) == 0;
    };
    if (endsWith(L".clip") || endsWith(L".lip") || endsWith(L".psd") ||
        endsWith(L".psb")  || endsWith(L".cmc")) {
        return 2;
    }
    if (endsWith(L".png") || endsWith(L".jpg") || endsWith(L".jpeg") ||
        endsWith(L".tif") || endsWith(L".tiff") || endsWith(L".bmp") || endsWith(L".webp")) {
        return 1;
    }
    return 0;
}

bool isInternalCelsysPath(const std::wstring& s) {
    std::wstring low = s;
    for (auto& c : low) c = static_cast<wchar_t>(towlower(c));
    return low.find(L"\\celsys\\") != std::wstring::npos ||
           low.find(L"\\cel_sys\\") != std::wstring::npos ||
           low.find(L"\\appdata\\roaming\\celsys") != std::wstring::npos ||
           low.find(L"\\appdata\\local\\celsys") != std::wstring::npos ||
           low.find(L"\\appdata\\local\\temp\\") != std::wstring::npos ||
           low.find(L"\\temp\\") != std::wstring::npos ||
           low.find(L"\\program files") != std::wstring::npos ||
           low.find(L"\\programdata\\") != std::wstring::npos ||
           low.find(L"\\windows\\") != std::wstring::npos;
}

bool looksLikeCspDefaultDocTitle(const std::wstring& s) {
    if (s.size() < 2 || s.size() > 64) return false;
    if (s.find(L'\\') != std::wstring::npos || s.find(L'/') != std::wstring::npos) return false;
    auto starts = [&](const wchar_t* p) {
        size_t n = wcslen(p);
        return s.size() > n && s.compare(0, n, p) == 0;
    };
    return starts(L"插画") || starts(L"插畫") || starts(L"Illustration") ||
           starts(L"イラスト") || starts(L"漫画") || starts(L"Comic") ||
           starts(L"动画") || starts(L"Animation") || starts(L"Untitled") || starts(L"無題");
}

struct EnumFloatCanvasCtx {
    DWORD pid = 0;
    HWND mainHwnd = nullptr;
    HWND excludeHwnd = nullptr;
    std::vector<NativeCspDocumentInfo> results;
};

BOOL CALLBACK EnumFloatingCanvasProc(HWND hwnd, LPARAM lp) {
    auto* ctx = reinterpret_cast<EnumFloatCanvasCtx*>(lp);
    if (!hwnd || hwnd == ctx->mainHwnd || hwnd == ctx->excludeHwnd) return TRUE;
    if (!IsWindowVisible(hwnd)) return TRUE;
    DWORD wpid = 0;
    GetWindowThreadProcessId(hwnd, &wpid);
    if (wpid != ctx->pid) return TRUE;

    LONG_PTR exStyle = GetWindowLongPtrW(hwnd, GWL_EXSTYLE);
    if ((exStyle & WS_EX_TOOLWINDOW) != 0) return TRUE;

    RECT rc{};
    if (!GetWindowRect(hwnd, &rc) || (rc.right - rc.left) < 220 || (rc.bottom - rc.top) < 160) {
        return TRUE;
    }

    wchar_t buf[256] = {};
    if (GetWindowTextW(hwnd, buf, 255) <= 0) return TRUE;
    std::wstring titleW(buf);
    if (titleW.find(L"CSP茶绘") != std::wstring::npos ||
        titleW.find(L"茶绘协作") != std::wstring::npos) {
        return TRUE;
    }

    std::string clean = cleanCspWindowTitleUtf8(titleW);
    if (clean.empty()) return TRUE;

    NativeCspDocumentInfo info;
    info.hwnd       = hwnd;
    info.titleUtf8  = clean;
    info.isFloating = true;
    ctx->results.push_back(std::move(info));
    return TRUE;
}

struct ChildCanvasTitleCtx {
    std::string bestTitle;
    int         bestScore = 0;
};

BOOL CALLBACK EnumChildCanvasTitleProc(HWND hwnd, LPARAM lp) {
    auto* ctx = reinterpret_cast<ChildCanvasTitleCtx*>(lp);
    if (!ctx) return FALSE;
    // CRITICAL: return TRUE (NOT FALSE!) for hidden child windows so enumeration continues to visible canvas children!
    if (!IsWindowVisible(hwnd)) return TRUE;
    wchar_t buf[256] = {};
    if (GetWindowTextW(hwnd, buf, 255) <= 0) return TRUE;
    std::wstring tw(buf);
    if (tw.find(L"CSP茶绘") != std::wstring::npos ||
        tw.find(L"茶绘协作") != std::wstring::npos) {
        return TRUE;
    }
    std::string clean = cleanCspWindowTitleUtf8(tw);
    if (clean.empty()) return TRUE;

    int score = 0;
    std::wstring cleanW;
    int wlen = MultiByteToWideChar(CP_UTF8, 0, clean.c_str(), static_cast<int>(clean.size()), nullptr, 0);
    if (wlen > 0) {
        cleanW.resize(static_cast<size_t>(wlen));
        MultiByteToWideChar(CP_UTF8, 0, clean.c_str(), static_cast<int>(clean.size()), cleanW.data(), wlen);
    }
    int extTier = classifyCanvasFileExtTier(cleanW);
    if (extTier == 2) score = 100;
    else if (extTier == 1) score = 85;
    else if (tw.find(L"% (") != std::wstring::npos || tw.find(L" : ") != std::wstring::npos) score = 70;
    else if (looksLikeCspDefaultDocTitle(cleanW)) score = 50;

    if (score > ctx->bestScore) {
        ctx->bestScore = score;
        ctx->bestTitle = clean;
        if (score >= 100) return FALSE; // Found primary project title
    }
    return TRUE;
}

bool safeReadUptr(uintptr_t addr, uintptr_t& outVal) {
    __try {
        outVal = *reinterpret_cast<const uintptr_t*>(addr);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

size_t safeCopyWideChars(uintptr_t ptr, wchar_t* dst, size_t maxChars) {
    if (!ptr || ptr < 0x10000 || !dst || maxChars == 0) return 0;
    size_t len = 0;
    __try {
        const auto* p = reinterpret_cast<const wchar_t*>(ptr);
        for (; len < maxChars; ++len) {
            wchar_t ch = p[len];
            if (ch == 0) return len;
            if (ch < 0x20 || ch == 0x7F) return 0;
            dst[len] = ch;
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return 0;
    }
    return 0;
}

size_t safeCopyUtf8Chars(uintptr_t ptr, char* dst, size_t maxBytes) {
    if (!ptr || ptr < 0x10000 || !dst || maxBytes == 0) return 0;
    size_t len = 0;
    __try {
        const auto* p = reinterpret_cast<const unsigned char*>(ptr);
        for (; len < maxBytes; ++len) {
            unsigned char ch = p[len];
            if (ch == 0) return len;
            if (ch < 0x20 || ch == 0x7F) return 0;
            dst[len] = static_cast<char>(ch);
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return 0;
    }
    return 0;
}

bool safeReadWideString(uintptr_t ptr, std::wstring& outW, size_t maxChars = 260) {
    if (!CspNativeBridge::isPtrValid(ptr, 4)) return false;
    wchar_t buf[264]{};
    size_t limit = (maxChars < 260) ? maxChars : 260;
    size_t len = safeCopyWideChars(ptr, buf, limit);
    if (len < 2) return false;
    outW.assign(buf, len);
    return true;
}

bool safeReadUtf8AsWide(uintptr_t ptr, std::wstring& outW, size_t maxBytes = 260) {
    if (!CspNativeBridge::isPtrValid(ptr, 4)) return false;
    char buf[264]{};
    size_t limit = (maxBytes < 260) ? maxBytes : 260;
    size_t len = safeCopyUtf8Chars(ptr, buf, limit);
    if (len < 4) return false;
    int wlen = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, buf, static_cast<int>(len), nullptr, 0);
    if (wlen < 2 || wlen > 260) return false;
    outW.resize(static_cast<size_t>(wlen));
    MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, buf, static_cast<int>(len), outW.data(), wlen);
    return true;
}

struct DocNameScanState {
    std::wstring bestFullPath;
    int          bestFullPathTier = 0;
    std::wstring bestFileName;
    int          bestFileNameTier = 0;
    std::wstring bestFallbackTitle;
    std::unordered_set<uintptr_t> visited;

    void considerString(const std::wstring& ws) {
        if (ws.size() < 2 || ws.size() > 260) return;
        const int extTier = classifyCanvasFileExtTier(ws);
        if (extTier > 0) {
            const bool isFullDrivePath = (ws.size() >= 6 &&
                ((ws[0] >= L'A' && ws[0] <= L'Z') || (ws[0] >= L'a' && ws[0] <= L'z')) &&
                ws[1] == L':' && (ws[2] == L'\\' || ws[2] == L'/'));
            const bool isUncPath = (ws.size() >= 6 && ws[0] == L'\\' && ws[1] == L'\\');
            if ((isFullDrivePath || isUncPath) && !isInternalCelsysPath(ws)) {
                if (extTier > bestFullPathTier) {
                    bestFullPath     = ws;
                    bestFullPathTier = extTier;
                }
                return;
            }
            if (ws.find(L'\\') == std::wstring::npos && ws.find(L'/') == std::wstring::npos &&
                ws.find(L':') == std::wstring::npos && ws.size() <= 128) {
                if (extTier > bestFileNameTier) {
                    bestFileName     = ws;
                    bestFileNameTier = extTier;
                }
                return;
            }
        }
        if (bestFallbackTitle.empty() && looksLikeCspDefaultDocTitle(ws)) {
            bestFallbackTitle = ws;
        }
    }

    void scanStruct(uintptr_t structPtr, size_t maxOff, int depth, size_t childMaxOff) {
        if (!structPtr || structPtr < 0x10000 || visited.size() >= 512) return;
        if (!visited.insert(structPtr).second) return;

        // Per-page readability cache so crossing a heap region boundary never aborts scanning early
        uintptr_t cachedPage = 0;
        bool      cachedPageOk = false;
        auto isReadable8 = [&](uintptr_t addr) -> bool {
            uintptr_t page = addr & ~static_cast<uintptr_t>(0xFFF);
            if (page != cachedPage) {
                cachedPage   = page;
                cachedPageOk = CspNativeBridge::isPtrValid(addr, 8);
            }
            if (!cachedPageOk) return false;
            if (((addr + 7) & ~static_cast<uintptr_t>(0xFFF)) != page) {
                return CspNativeBridge::isPtrValid(addr, 8);
            }
            return true;
        };

        for (size_t off = 0; off + 8 <= maxOff; off += 8) {
            if (bestFullPathTier >= 2) return;
            uintptr_t addr = structPtr + off;
            if (!isReadable8(addr)) break;

            uintptr_t val = 0;
            if (!safeReadUptr(addr, val)) continue;

            // 1. Check inline UTF-16 string (e.g. MSVC std::wstring SSO or inline wchar_t[] buffer)
            wchar_t ch0 = static_cast<wchar_t>(val & 0xFFFFu);
            wchar_t ch1 = static_cast<wchar_t>((val >> 16) & 0xFFFFu);
            if (ch0 >= 0x20 && ch0 != 0x7F && ch1 >= 0x20 && ch1 != 0x7F) {
                std::wstring inlineWs;
                size_t remainChars = (maxOff - off) / 2;
                if (remainChars > 128) remainChars = 128;
                if (remainChars >= 4 && safeReadWideString(addr, inlineWs, remainChars)) {
                    considerString(inlineWs);
                    if (bestFullPathTier >= 2) return;
                }
            }

            if (val < 0x10000) continue;

            // 2. Check heap pointer -> UTF-16 string or UTF-8 string
            std::wstring ws;
            if (safeReadWideString(val, ws)) {
                considerString(ws);
                if (bestFullPathTier >= 2) return;
            } else if (safeReadUtf8AsWide(val, ws)) {
                considerString(ws);
                if (bestFullPathTier >= 2) return;
            } else if (depth > 0 && visited.size() < 512 && CspNativeBridge::isPtrValid(val, 16)) {
                // 3. Recurse into CELSYS sub-objects (e.g. DocumentInfo/PWFilePath whose name field sits > +0x100!)
                scanStruct(val, childMaxOff, depth - 1, 0x200);
                if (bestFullPathTier >= 2) return;
            }
        }
    }
};

} // namespace

std::string CspNativeBridge::cleanWindowTitle(const std::wstring& raw) {
    return cleanCspWindowTitleUtf8(raw);
}

bool CspNativeBridge::extractDocNameFromMemory(uintptr_t structPtr, size_t maxOff, int maxDepth,
                                               std::wstring& outFilePathW, std::string& outTitleUtf8) {
    outFilePathW.clear();
    outTitleUtf8.clear();
    if (!structPtr) return false;
    DocNameScanState scan;
    scan.scanStruct(structPtr, maxOff, maxDepth, 0x300);
    if (!scan.bestFullPath.empty()) {
        outFilePathW = scan.bestFullPath;
        outTitleUtf8 = wideToUtf8Local(std::filesystem::path(scan.bestFullPath).filename().wstring().c_str());
        return !outTitleUtf8.empty();
    }
    if (!scan.bestFileName.empty()) {
        outTitleUtf8 = wideToUtf8Local(scan.bestFileName.c_str());
        return !outTitleUtf8.empty();
    }
    if (!scan.bestFallbackTitle.empty()) {
        outTitleUtf8 = wideToUtf8Local(scan.bestFallbackTitle.c_str());
        return !outTitleUtf8.empty();
    }
    return false;
}

bool CspNativeBridge::queryActiveDocumentInfo(NativeCspDocumentInfo& out) const {
    out = NativeCspDocumentInfo{};
    uint32_t cw = 0, ch = 0;
    if (!getCurrentCanvasSize(cw, ch)) return false;

    out.docRootPtr = getCurrentDocumentRootPtr();
    if (out.docRootPtr == 0) return false;

    auto allLayers  = listAllLayersRecursive();
    out.totalLayers = static_cast<int>(allLayers.size());
    if (out.totalLayers <= 0) return false; // Closed/dying document object with 0 layers

    out.hwnd      = getNativeMainWindow();
    out.width     = cw;
    out.height    = ch;
    out.isCurrent = true;

    // 1. Read the real document path / title straight from CSP's active Document object chain in RAM
    const uintptr_t baseAddr = addrCanvasSizeBase_ ? addrCanvasSizeBase_ : addrLayerBase_;
    if (baseAddr && isPtrValid(baseAddr)) {
        uintptr_t app = *reinterpret_cast<const uintptr_t*>(baseAddr);
        uintptr_t p0 = (app && isPtrValid(app + 0x290)) ? *reinterpret_cast<const uintptr_t*>(app + 0x290) : 0;
        uintptr_t p1 = (p0  && isPtrValid(p0  + 0x20))  ? *reinterpret_cast<const uintptr_t*>(p0  + 0x20)  : 0;
        uintptr_t p2 = (p1  && isPtrValid(p1  + 0x38))  ? *reinterpret_cast<const uintptr_t*>(p1  + 0x38)  : 0;

        DocNameScanState scan;
        if (p2) scan.scanStruct(p2, 0x800, 2, 0x300);
        if (scan.bestFullPathTier < 2 && p1) scan.scanStruct(p1, 0x400, 2, 0x280);
        if (scan.bestFullPathTier < 2 && p0) scan.scanStruct(p0, 0x300, 1, 0x200);

        if (!scan.bestFullPath.empty()) {
            out.filePathW = scan.bestFullPath;
            out.titleUtf8 = wideToUtf8Local(std::filesystem::path(scan.bestFullPath).filename().wstring().c_str());
        } else if (!scan.bestFileName.empty()) {
            out.titleUtf8 = wideToUtf8Local(scan.bestFileName.c_str());
        } else if (!scan.bestFallbackTitle.empty()) {
            out.titleUtf8 = wideToUtf8Local(scan.bestFallbackTitle.c_str());
        }
    }

    // 2. Fallback: foreground floating canvas window title or CSP main/child window caption
    HWND fg = GetForegroundWindow();
    DWORD myPid = GetCurrentProcessId();
    if (fg) {
        DWORD fgPid = 0;
        GetWindowThreadProcessId(fg, &fgPid);
        if (fgPid == myPid) {
            wchar_t buf[256] = {};
            if (GetWindowTextW(fg, buf, 255) > 0) {
                std::wstring tw(buf);
                if (tw.find(L"CSP茶绘") == std::wstring::npos &&
                    tw.find(L"茶绘协作") == std::wstring::npos) {
                    std::string clean = cleanCspWindowTitleUtf8(tw);
                    if (!clean.empty()) {
                        if (out.titleUtf8.empty()) out.titleUtf8 = clean;
                        if (fg != out.hwnd) {
                            out.hwnd = fg;
                            out.isFloating = true;
                        }
                    }
                }
            }
        }
    }
    if (out.titleUtf8.empty() && out.hwnd && IsWindow(out.hwnd)) {
        wchar_t buf[256] = {};
        if (GetWindowTextW(out.hwnd, buf, 255) > 0) {
            out.titleUtf8 = cleanCspWindowTitleUtf8(buf);
        }
        if (out.titleUtf8.empty()) {
            ChildCanvasTitleCtx childCtx{};
            EnumChildWindows(out.hwnd, &EnumChildCanvasTitleProc, reinterpret_cast<LPARAM>(&childCtx));
            if (!childCtx.bestTitle.empty()) {
                out.titleUtf8 = childCtx.bestTitle;
            }
        }
    }
    return true;
}

std::vector<NativeCspDocumentInfo> CspNativeBridge::enumerateOpenCanvasWindows(HWND excludeHwnd) const {
    std::vector<NativeCspDocumentInfo> list;
    NativeCspDocumentInfo active{};
    bool hasActive = queryActiveDocumentInfo(active);

    EnumFloatCanvasCtx ctx{};
    ctx.pid         = GetCurrentProcessId();
    ctx.mainHwnd    = getNativeMainWindow();
    ctx.excludeHwnd = excludeHwnd;
    EnumWindows(&EnumFloatingCanvasProc, reinterpret_cast<LPARAM>(&ctx));

    // If active canvas title wasn't found while the user clicked our panel (so GetForegroundWindow()
    // wasn't the floating canvas) and there is a single floating canvas window, bind its real title & HWND!
    if (hasActive && active.titleUtf8.empty() && ctx.results.size() == 1) {
        active.titleUtf8  = ctx.results[0].titleUtf8;
        active.hwnd       = ctx.results[0].hwnd;
        active.isFloating = true;
    }

    if (hasActive) {
        list.push_back(active);
    }

    for (auto& f : ctx.results) {
        bool dup = false;
        for (const auto& existing : list) {
            if (existing.hwnd == f.hwnd || (!existing.titleUtf8.empty() && existing.titleUtf8 == f.titleUtf8)) {
                dup = true;
                break;
            }
        }
        if (!dup) list.push_back(std::move(f));
    }
    return list;
}

bool CspNativeBridge::createNativeLayer() const {
    if (!addrLayerBase_ || !addrCreateLayerFunc_) {
        if (createLayerCommandFallback_) {
            return createLayerCommandFallback_();
        }
        return false;
    }
    if (!isPtrValid(addrLayerBase_)) return false;
    uintptr_t base = *reinterpret_cast<const uintptr_t*>(addrLayerBase_);
    if (!isPtrValid(base + 0x1D8)) return false;

    // Matches MMmmmoko LayerObject::CreateLayer() exact 1-arg ABI (NO param2!).
    // Previously calling addrGetMenuParam2Func_ on a 64-byte stack buffer overflowed 3,136 bytes!
    using CreateFn = void*(*)(void*);

    uintptr_t param1[2]{};
    uintptr_t refPtr = *reinterpret_cast<const uintptr_t*>(base + 0x1D8);
    if (!isPtrValid(refPtr + 8, 4)) return false;
    InterlockedIncrement(reinterpret_cast<LONG*>(refPtr + 8));

    param1[0] = *reinterpret_cast<const uintptr_t*>(base + 0x1D0);
    if (!isPtrValid(param1[0] + 0x30)) return false;
    param1[1] = *reinterpret_cast<const uintptr_t*>(param1[0] + 0x30);

    reinterpret_cast<CreateFn>(addrCreateLayerFunc_)(param1);
    return true;
}

namespace {

bool safeInvokeMoveOrderFunc(uintptr_t layerBaseAddr, uintptr_t moveFuncAddr,
                             uintptr_t getParam2Addr, uintptr_t relParam2Addr) {
    if (!layerBaseAddr || !moveFuncAddr || !getParam2Addr || !relParam2Addr) return false;
    if (!CspNativeBridge::isPtrValid(layerBaseAddr)) return false;
    uintptr_t base = *reinterpret_cast<const uintptr_t*>(layerBaseAddr);
    if (!CspNativeBridge::isPtrValid(base + 0x1D8)) return false;
    uintptr_t refPtr = *reinterpret_cast<const uintptr_t*>(base + 0x1D8);
    if (!CspNativeBridge::isPtrValid(refPtr + 8, 4)) return false;
    uintptr_t p0 = *reinterpret_cast<const uintptr_t*>(base + 0x1D0);
    if (!CspNativeBridge::isPtrValid(p0 + 0x30)) return false;

    __try {
        using Param2Fn = void*(*)(void*);
        using MoveFn   = void*(*)(void*, void*);
        uintptr_t param2[400]{};
        reinterpret_cast<Param2Fn>(getParam2Addr)(param2);

        InterlockedIncrement(reinterpret_cast<LONG*>(refPtr + 8));
        uintptr_t param1[2]{ p0, *reinterpret_cast<const uintptr_t*>(p0 + 0x30) };
        reinterpret_cast<MoveFn>(moveFuncAddr)(param1, param2);
        reinterpret_cast<Param2Fn>(relParam2Addr)(param2);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

bool safeSetFolderOpenFlag(uintptr_t folderPtr, uint32_t folderFlagsOffset, bool open) {
    if (!CspNativeBridge::isPtrValid(folderPtr + folderFlagsOffset, 1)) return false;
    __try {
        auto* pFlag = reinterpret_cast<uint8_t*>(folderPtr + folderFlagsOffset);
        if (((*pFlag) & 0x01) == 0) return false; // Not a Layer Folder
        if (open) {
            *pFlag &= static_cast<uint8_t>(~0x10u);
        } else {
            *pFlag |= 0x10u;
        }
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

bool safeInvokeSelectLayerFunc(uintptr_t layerBaseAddr, uintptr_t selectFuncAddr,
                               uintptr_t targetPtr, uintptr_t targetRefPtr, bool select) {
    if (!layerBaseAddr || !selectFuncAddr || !targetPtr || !targetRefPtr) return false;
    if (!CspNativeBridge::isPtrValid(layerBaseAddr)) return false;

    uintptr_t base = *reinterpret_cast<const uintptr_t*>(layerBaseAddr);
    if (!CspNativeBridge::isPtrValid(base + 0x1D8)) return false;

    uintptr_t refPtr = *reinterpret_cast<const uintptr_t*>(base + 0x1D8);
    if (!CspNativeBridge::isPtrValid(refPtr + 8, 4) || !CspNativeBridge::isPtrValid(targetRefPtr + 8, 4)) return false;
    uintptr_t p0 = *reinterpret_cast<const uintptr_t*>(base + 0x1D0);
    if (!CspNativeBridge::isPtrValid(p0 + 0x30)) return false;

    __try {
        uintptr_t param1[2]{ p0, *reinterpret_cast<const uintptr_t*>(p0 + 0x30) };
        InterlockedIncrement(reinterpret_cast<LONG*>(refPtr + 8));
        InterlockedIncrement(reinterpret_cast<LONG*>(targetRefPtr + 8));

        struct NativeLayerRef { uintptr_t ptr; uintptr_t ref; };
        NativeLayerRef target{targetPtr, targetRefPtr};

        using SelectFn = void*(*)(void*, void*, void*, void*);
        reinterpret_cast<SelectFn>(selectFuncAddr)(
            param1, &target, reinterpret_cast<void*>(static_cast<uintptr_t>(select ? 1 : 0)), nullptr);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

bool safeInvokeDeleteLayerFunc(uintptr_t layerBaseAddr, uintptr_t deleteFuncAddr) {
    if (!layerBaseAddr || !deleteFuncAddr) return false;
    if (!CspNativeBridge::isPtrValid(layerBaseAddr)) return false;

    uintptr_t base = *reinterpret_cast<const uintptr_t*>(layerBaseAddr);
    if (!CspNativeBridge::isPtrValid(base + 0x1D8)) return false;

    uintptr_t refPtr = *reinterpret_cast<const uintptr_t*>(base + 0x1D8);
    if (!CspNativeBridge::isPtrValid(refPtr + 8, 4)) return false;
    uintptr_t p0 = *reinterpret_cast<const uintptr_t*>(base + 0x1D0);
    if (!CspNativeBridge::isPtrValid(p0 + 0x30)) return false;

    __try {
        uintptr_t param1[2]{ p0, *reinterpret_cast<const uintptr_t*>(p0 + 0x30) };
        InterlockedIncrement(reinterpret_cast<LONG*>(refPtr + 8));

        using DeleteFn = void(*)(void*);
        reinterpret_cast<DeleteFn>(deleteFuncAddr)(param1);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

} // namespace

bool CspNativeBridge::canCreateNativeFolder() const {
    return static_cast<bool>(createFolderCommandFallback_);
}

bool CspNativeBridge::createNativeFolder() const {
    if (createFolderCommandFallback_) {
        return createFolderCommandFallback_();
    }
    return false;
}

bool CspNativeBridge::setNativeFolderOpen(uintptr_t folderPtr, bool open) const {
    return safeSetFolderOpenFlag(folderPtr, layoutOffsets_.folderFlagsOffset, open);
}

bool CspNativeBridge::deleteNativeLayerDirect() const {
    if (addrLayerBase_ && addrDeleteLayerFunc_) {
        return safeInvokeDeleteLayerFunc(addrLayerBase_, addrDeleteLayerFunc_);
    }
    return false;
}

bool CspNativeBridge::deleteNativeLayerViaCommand() const {
    if (deleteLayerCommandFallback_) {
        return deleteLayerCommandFallback_();
    }
    return false;
}

bool CspNativeBridge::deleteNativeLayer() const {
    if (deleteNativeLayerDirect()) {
        return true;
    }
    return deleteNativeLayerViaCommand();
}

bool CspNativeBridge::moveNativeLayerUp() const {
    if (addrLayerBase_ && addrMoveUpFunc_ && addrGetMenuParam2Func_ && addrRelMenuParam2Func_) {
        return safeInvokeMoveOrderFunc(addrLayerBase_, addrMoveUpFunc_, addrGetMenuParam2Func_, addrRelMenuParam2Func_);
    }
    if (moveUpCommandFallback_) {
        return moveUpCommandFallback_();
    }
    return false;
}

bool CspNativeBridge::moveNativeLayerDown() const {
    if (addrLayerBase_ && addrMoveDownFunc_ && addrGetMenuParam2Func_ && addrRelMenuParam2Func_) {
        return safeInvokeMoveOrderFunc(addrLayerBase_, addrMoveDownFunc_, addrGetMenuParam2Func_, addrRelMenuParam2Func_);
    }
    if (moveDownCommandFallback_) {
        return moveDownCommandFallback_();
    }
    return false;
}

bool CspNativeBridge::canSelectNativeLayer() const {
    if (addrLayerBase_ && addrSelectLayerFunc_) return true;
    return static_cast<bool>(selectUpCommandFallback_) && static_cast<bool>(selectDownCommandFallback_);
}

bool CspNativeBridge::selectNativeLayer(const NativeCspLayerInfo& layer, bool select) const {
    if (!layer.ptr) return false;
    if (select) {
        NativeCspLayerInfo cur{};
        if (getCurrentLayer(cur) && cur.ptr == layer.ptr) {
            return true;
        }
    }
    if (addrLayerBase_ && addrSelectLayerFunc_ && layer.ptrRef) {
        if (safeInvokeSelectLayerFunc(addrLayerBase_, addrSelectLayerFunc_, layer.ptr, layer.ptrRef, select)) {
            if (!select) return true;
            NativeCspLayerInfo current{};
            if (getCurrentLayer(current) && current.ptr == layer.ptr) return true;
        }
    }

    // Use CSP's Select Upper/Lower Layer commands when the direct call cannot activate the layer.
    // Temporarily opens any collapsed ancestor folders of target so command-walk can reach inside them,
    // and restores original folder collapse states (plus original selection on failure)!
    if (select && selectUpCommandFallback_ && selectDownCommandFallback_) {
        auto all = listAllLayersRecursive();
        NativeCspLayerInfo cur{};
        if (!getCurrentLayer(cur) || all.empty()) return false;
        const uintptr_t origPtr = cur.ptr;
        int curIdx = -1, tgtIdx = -1;
        for (int i = 0; i < static_cast<int>(all.size()); ++i) {
            if (all[i].ptr == cur.ptr) curIdx = i;
            if (all[i].ptr == layer.ptr) tgtIdx = i;
        }
        if (tgtIdx < 0) return false;
        if (curIdx == tgtIdx) return true;

        // Collect & temporarily expand any collapsed ancestor folders of `layer` (and `origPtr` for safe rollback)
        std::vector<uintptr_t> tempOpenedFolders;
        auto expandCollapsedAncestors = [&](uintptr_t startPtr) {
            uintptr_t walkPtr = startPtr;
            for (int depth = 0; depth < 24 && walkPtr != 0; ++depth) {
                uintptr_t nextParent = 0;
                for (const auto& node : all) {
                    if (node.ptr == walkPtr) {
                        nextParent = node.parentPtr;
                        if (node.ptr != startPtr && node.isGroup && !node.isGroupOpen) {
                            if (std::find(tempOpenedFolders.begin(), tempOpenedFolders.end(), node.ptr) == tempOpenedFolders.end()) {
                                if (setNativeFolderOpen(node.ptr, true)) {
                                    tempOpenedFolders.push_back(node.ptr);
                                }
                            }
                        }
                        break;
                    }
                }
                walkPtr = nextParent;
            }
        };
        expandCollapsedAncestors(layer.ptr);
        expandCollapsedAncestors(origPtr);

        struct RestoreFoldersGuard {
            const CspNativeBridge* bridge;
            std::vector<uintptr_t>& folders;
            ~RestoreFoldersGuard() {
                for (auto it = folders.rbegin(); it != folders.rend(); ++it) {
                    bridge->setNativeFolderOpen(*it, false);
                }
            }
        } folderGuard{this, tempOpenedFolders};

        const bool goUp = (curIdx < 0) ? true : (curIdx < tgtIdx);
        const int maxSteps = static_cast<int>(all.size()) + 4;
        auto tryWalkTo = [&](uintptr_t targetPtr, bool up) -> bool {
            NativeCspLayerInfo current{};
            if (!getCurrentLayer(current)) return false;
            if (current.ptr == targetPtr) return true;
            uintptr_t lastPtr = current.ptr;
            for (int step = 0; step < maxSteps; ++step) {
                bool ok = up ? selectUpCommandFallback_() : selectDownCommandFallback_();
                if (!ok) return false;
                NativeCspLayerInfo now{};
                if (!getCurrentLayer(now) || now.ptr == 0) return false;
                if (now.ptr == targetPtr) return true;
                if (now.ptr == lastPtr) return false;
                lastPtr = now.ptr;
            }
            return false;
        };
        if (tryWalkTo(layer.ptr, goUp)) return true;
        if (tryWalkTo(layer.ptr, !goUp)) return true;

        // Failed to reach target: roll back to original active layer instead of leaving user on bottom Paper!
        if (origPtr != 0) {
            if (!tryWalkTo(origPtr, goUp)) {
                tryWalkTo(origPtr, !goUp);
            }
        }
    }
    return false;
}

} // namespace cspdp
