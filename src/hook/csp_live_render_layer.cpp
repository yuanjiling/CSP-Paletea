#include "csp_paletea/csp_direct_raster_bridge.h"
#include "csp_paletea/csp_live_render_layer.h"
#include "csp_paletea/csp_native_bridge.h"
#include "csp_paletea/csp_process_bridge.h"

#include "CustomAdjustmentLayer.h"
#include "NativeCode.h"
#include "json/json.h"

#include <intrin.h>
#include <algorithm>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <sstream>

namespace cspdp {

namespace {

constexpr int kFilterLayerProperty = 700;

struct RowLayout {
    int destinationStride;
    int unused;
    int sourceStride;
    int alphaStride;
    int width;
};

using ManageCallable = void (*)(void*, void*, int);
template <typename Invoke>
struct alignas(8) CallableTable {
    ManageCallable manage = nullptr;
    Invoke         invoke;
};

struct Callable {
    uintptr_t table = 0;
    uint32_t  data[8]{};
};
static_assert(sizeof(Callable) == 40);

struct LiveRowContext {
    void*   source = nullptr;
    int     x      = 0;
    int     y      = 0;
    int     rowIdx = 0;
    bool    first  = true;
    bool    isFullRes = false; // Only capture localObservedRGBA_ on true 1:1 full-res passes!
    float   scaleX    = 1.0f;  // Mipmap -> full-res scale (e.g. 2.0 at 50% zoom, 8.0 in Navigator)
    float   scaleY    = 1.0f;
    std::shared_ptr<const void> remoteFrameHolder;
    const uint8_t* remoteRGBA = nullptr;
    uint16_t       remoteW    = 0;
    uint16_t       remoteH    = 0;
};

// Cross-verified byte offset of (int32 mipW, int32 mipH) inside srcOff = *(source + 0x08).
// We ONLY lock g_srcOffDimOffset when BOTH a Navigator pass (e.g. 250x250) AND a Full-Res pass
// (e.g. 2000x2000) agree on the EXACT same offset inside [0..0xC0), making false matches impossible!
std::atomic<int>       g_srcOffDimOffset{-1};
std::atomic<uintptr_t> g_fullResSrcOff{0};
std::atomic<uint64_t>  g_navCandMask{0};   // bit i = srcOff[i],srcOff[i+1] matched Navigator (rw,rh)
std::atomic<uint64_t>  g_fullCandMask{0};  // bit i = srcOff[i],srcOff[i+1] matched FullRes (cw,ch)
std::atomic<bool>      g_loggedNavDump{false};
std::atomic<bool>      g_loggedFullDump{false};
std::atomic<bool>      g_loggedDimLearn{false};

void writeLiveLog(const std::string& msg);

// Zero-syscall SEH reader for CSP's internal mipmap offscreen dimensions.
void safeReadSrcOffDims(const void* source, const void* region,
                        int canvasW, int canvasH,
                        int& outMipW, int& outMipH, bool& outIsFullRes,
                        uintptr_t& outSrcOff,
                        bool& outWantNavDump, bool& outWantFullDump,
                        int32_t outDumpWords[40],
                        int& outLearnedOff) {
    outMipW         = canvasW;
    outMipH         = canvasH;
    outIsFullRes    = true;
    outSrcOff       = 0;
    outWantNavDump  = false;
    outWantFullDump = false;
    outLearnedOff   = -1;
    if (!source || !region || canvasW <= 0 || canvasH <= 0) return;

    __try {
        const auto* r32 = static_cast<const int32_t*>(region);
        const int r0 = r32[0], r1 = r32[1], r2 = r32[2], r3 = r32[3];
        const int rw = r2 - r0;
        const int rh = r3 - r1;

        uintptr_t srcOff = *reinterpret_cast<const uintptr_t*>(static_cast<const uint8_t*>(source) + 8);
        outSrcOff = srcOff;
        if (srcOff <= 0x10000000ULL) return;

        // 1. Identify obvious Navigator thumbnail (single tile at (0,0) smaller than 256x256)
        const bool isNavPass = (r0 == 0 && r1 == 0 && rw > 0 && rh > 0 &&
                                rw < 256 && rh < 256 &&
                                (canvasW >= 512 || canvasH >= 512));

        // 2. Identify guaranteed 1:1 full-resolution canvas pass (any tile extending past half-canvas!)
        const bool isGuaranteedFull = (!isNavPass && (r2 > canvasW / 2 || r3 > canvasH / 2));
        if (isGuaranteedFull) {
            g_fullResSrcOff.store(srcOff, std::memory_order_relaxed);
        }

        // 3. Cross-verified offset learning within the real srcOff header [0..0xC0) (48 int32s)
        int dimOff = g_srcOffDimOffset.load(std::memory_order_relaxed);
        if (dimOff < 0) {
            const auto* p32 = reinterpret_cast<const int32_t*>(srcOff);
            if (isNavPass && g_navCandMask.load(std::memory_order_relaxed) == 0) {
                uint64_t mask = 0;
                for (int idx = 0; idx < 46; ++idx) {
                    if (p32[idx] == rw && p32[idx + 1] == rh) {
                        mask |= (1ULL << idx);
                    }
                }
                g_navCandMask.store(mask | (1ULL << 63), std::memory_order_relaxed);
                if (!g_loggedNavDump.exchange(true)) {
                    outWantNavDump = true;
                    std::memcpy(outDumpWords, p32, 40 * sizeof(int32_t));
                }
            } else if (isGuaranteedFull && g_fullCandMask.load(std::memory_order_relaxed) == 0) {
                uint64_t mask = 0;
                for (int idx = 0; idx < 46; ++idx) {
                    if (p32[idx] == canvasW && p32[idx + 1] == canvasH) {
                        mask |= (1ULL << idx);
                    }
                }
                g_fullCandMask.store(mask | (1ULL << 63), std::memory_order_relaxed);
                if (!g_loggedFullDump.exchange(true)) {
                    outWantFullDump = true;
                    std::memcpy(outDumpWords, p32, 40 * sizeof(int32_t));
                }
            }

            const uint64_t navM  = g_navCandMask.load(std::memory_order_relaxed) & ~(1ULL << 63);
            const uint64_t fullM = g_fullCandMask.load(std::memory_order_relaxed) & ~(1ULL << 63);
            const uint64_t both  = navM & fullM;
            if (both != 0) {
                for (int idx = 0; idx < 46; ++idx) {
                    if (both & (1ULL << idx)) {
                        dimOff = idx * 4;
                        g_srcOffDimOffset.store(dimOff, std::memory_order_relaxed);
                        outLearnedOff = dimOff;
                        break;
                    }
                }
            }
        }

        // 4. Determine exact (mipW, mipH, isFullRes)
        if (dimOff >= 0) {
            const int w = *reinterpret_cast<const int32_t*>(srcOff + dimOff);
            const int h = *reinterpret_cast<const int32_t*>(srcOff + dimOff + 4);
            if (w > 0 && h > 0 && w <= 32768 && h <= 32768) {
                outMipW = w;
                outMipH = h;
                outIsFullRes = (w == canvasW && h == canvasH);
                return;
            }
        }

        // Safe fallback (zero false scaling!):
        if (isNavPass) {
            outMipW      = rw;
            outMipH      = rh;
            outIsFullRes = false;
            return;
        }
        const uintptr_t knownFull = g_fullResSrcOff.load(std::memory_order_relaxed);
        if (knownFull != 0 && srcOff != knownFull) {
            // Different offscreen object than full-res (e.g. 50%/25% mipmap) -> NEVER capture into localObservedRGBA_!
            outIsFullRes = false;
            outMipW      = canvasW;
            outMipH      = canvasH;
            return;
        }
        outMipW      = canvasW;
        outMipH      = canvasH;
        outIsFullRes = true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        outMipW      = canvasW;
        outMipH      = canvasH;
        outIsFullRes = true;
    }
}

void writeLiveLog(const std::string& msg) {
    wchar_t tmpDir[MAX_PATH] = {};
    if (GetTempPathW(MAX_PATH, tmpDir) == 0) return;
    std::ofstream ofs(std::filesystem::path(tmpDir) / "CSPPaletea.log", std::ios::app);
    if (ofs) ofs << "[LiveRender] " << msg << "\n";
}

bool readController(const void* controllerRoot, void*& outObj, void*& outCtrl) {
    if (!controllerRoot || !CspNativeBridge::isPtrValid(reinterpret_cast<uintptr_t>(controllerRoot), 8)) {
        return false;
    }
    uintptr_t app = *reinterpret_cast<const uintptr_t*>(controllerRoot);
    if (!app || !CspNativeBridge::isPtrValid(app + 0x1D0, 16)) return false;
    outObj  = *reinterpret_cast<void* const*>(app + 0x1D0);
    outCtrl = *reinterpret_cast<void* const*>(app + 0x1D8);
    if (!outObj || !outCtrl) return false;
    return CspNativeBridge::isPtrValid(reinterpret_cast<uintptr_t>(outObj), 0x108) &&
           CspNativeBridge::isPtrValid(reinterpret_cast<uintptr_t>(outCtrl), 16);
}

} // namespace

CspLiveRenderLayer& CspLiveRenderLayer::instance() {
    static CspLiveRenderLayer inst;
    return inst;
}

void CspLiveRenderLayer::Retain(const SharedInfo& ref) {
    if (ref.control) {
        InterlockedIncrement(reinterpret_cast<LONG*>(static_cast<uint8_t*>(ref.control) + 8));
    }
}

void CspLiveRenderLayer::Release(const SharedInfo& ref) {
    if (!ref.control) return;
    auto* ctrl = static_cast<uint8_t*>(ref.control);
    if (InterlockedDecrement(reinterpret_cast<LONG*>(ctrl + 8)) != 0) return;
    using ReleaseFn = void (*)(void*);
    const auto* vt = *reinterpret_cast<ReleaseFn**>(ctrl);
    vt[1](ctrl);
    if (InterlockedDecrement(reinterpret_cast<LONG*>(ctrl + 12)) == 0) {
        vt[2](ctrl);
    }
}

namespace {

bool buildCleanPeImageFromDisk(std::vector<uint8_t>& outImage, uint32_t expectedImageSize) {
    wchar_t exePath[MAX_PATH] = {};
    if (GetModuleFileNameW(nullptr, exePath, MAX_PATH) == 0) return false;
    std::ifstream ifs(exePath, std::ios::binary | std::ios::ate);
    if (!ifs) return false;
    auto fileSize = ifs.tellg();
    if (fileSize <= 0 || fileSize > 512LL * 1024LL * 1024LL) return false;
    std::vector<uint8_t> raw(static_cast<size_t>(fileSize));
    ifs.seekg(0, std::ios::beg);
    ifs.read(reinterpret_cast<char*>(raw.data()), fileSize);
    if (!ifs) return false;

    if (raw.size() < sizeof(IMAGE_DOS_HEADER)) return false;
    const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(raw.data());
    if (dos->e_magic != IMAGE_DOS_SIGNATURE || dos->e_lfanew <= 0 ||
        static_cast<size_t>(dos->e_lfanew) + sizeof(IMAGE_NT_HEADERS64) > raw.size()) return false;
    const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(raw.data() + dos->e_lfanew);
    if (nt->Signature != IMAGE_NT_SIGNATURE) return false;

    const uint32_t imgSz = std::max<uint32_t>(expectedImageSize, static_cast<uint32_t>(nt->OptionalHeader.SizeOfImage));
    outImage.assign(imgSz, 0);
    const uint32_t hdrSz = std::min<uint32_t>(nt->OptionalHeader.SizeOfHeaders, static_cast<uint32_t>(raw.size()));
    std::memcpy(outImage.data(), raw.data(), std::min(hdrSz, imgSz));

    const IMAGE_SECTION_HEADER* sec = IMAGE_FIRST_SECTION(nt);
    for (WORD i = 0; i < nt->FileHeader.NumberOfSections; ++i, ++sec) {
        if (sec->SizeOfRawData == 0 || sec->PointerToRawData == 0) continue;
        if (static_cast<uint64_t>(sec->PointerToRawData) + sec->SizeOfRawData > raw.size()) continue;
        if (sec->VirtualAddress >= imgSz) continue;
        const uint32_t copyLen = std::min<uint32_t>(sec->SizeOfRawData, imgSz - sec->VirtualAddress);
        std::memcpy(outImage.data() + sec->VirtualAddress, raw.data() + sec->PointerToRawData, copyLen);
    }
    return true;
}

} // namespace

bool CspLiveRenderLayer::initializeInCurrentProcess() {
    if (supported_.load()) return true;

    HMODULE hostMod = GetModuleHandleW(nullptr);
    if (!hostMod) return false;

    auto* base = reinterpret_cast<const uint8_t*>(hostMod);
    auto* dos  = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
    if (dos->e_magic != IMAGE_DOS_SIGNATURE) return false;
    auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(base + dos->e_lfanew);
    if (nt->Signature != IMAGE_NT_SIGNATURE) return false;

    const uint32_t imageSize = nt->OptionalHeader.SizeOfImage;
    uint32_t textRva = 0, textSize = 0;
    const IMAGE_SECTION_HEADER* sec = IMAGE_FIRST_SECTION(nt);
    for (WORD i = 0; i < nt->FileHeader.NumberOfSections; ++i, ++sec) {
        if (std::strncmp(reinterpret_cast<const char*>(sec->Name), ".text", 5) == 0) {
            textRva  = sec->VirtualAddress;
            textSize = sec->Misc.VirtualSize;
            break;
        }
    }
    const auto& excDir = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_EXCEPTION];
    if (!textRva || !excDir.VirtualAddress) return false;

    // Scan live memory first; if another mod (e.g. CSPMOD 3.0.1 on CSP 5.1.5+) already hooked functions in RAM,
    // fall back seamlessly to scanning the clean unpatched PE image on disk so all RVAs resolve 100%!
    const uint8_t* scanBase = base;
    uint32_t scanSize = imageSize;
    std::vector<uint8_t> cleanDiskImage;

    Json::Value entries;
    std::ostringstream log;
    bool located = CustomAdjustmentLayer::Locate(scanBase, scanSize, textRva, textSize,
                                                 excDir.VirtualAddress, excDir.Size, entries, log);
    if (!located) {
        writeLiveLog("Live RAM Locate() did not match (" + log.str() + ") — trying clean on-disk PE scan (CSPMOD compat)...");
        if (buildCleanPeImageFromDisk(cleanDiskImage, imageSize)) {
            entries = Json::Value();
            std::ostringstream diskLog;
            located = CustomAdjustmentLayer::Locate(cleanDiskImage.data(),
                                                    static_cast<uint32_t>(cleanDiskImage.size()),
                                                    textRva, textSize,
                                                    excDir.VirtualAddress, excDir.Size, entries, diskLog);
            if (located) {
                scanBase = cleanDiskImage.data();
                scanSize = static_cast<uint32_t>(cleanDiskImage.size());
                writeLiveLog("Clean on-disk PE Locate() SUCCEEDED (zero conflict with CSPMOD 3.x)!");
            } else {
                writeLiveLog("On-disk PE Locate() also failed: " + diskLog.str());
                return false;
            }
        } else {
            writeLiveLog("buildCleanPeImageFromDisk() failed!");
            return false;
        }
    }

    auto addr = [&](const char* key) -> uintptr_t {
        return reinterpret_cast<uintptr_t>(base) + static_cast<uintptr_t>(entries[key].asUInt64());
    };

    commandToken_     = reinterpret_cast<const void*>(addr("CustomAdjustment_CommandToken"));
    lookupCommand_    = reinterpret_cast<LookupFn>(addr("CustomAdjustment_CommandLookup"));
    dispatchCommand_  = reinterpret_cast<DispatchFn>(addr("CustomAdjustment_CommandDispatch"));
    setRender_        = reinterpret_cast<SetRenderFn>(addr("CustomAdjustment_SetRender"));
    renderRows_       = reinterpret_cast<RenderRowsFn>(addr("CustomAdjustment_RenderRows"));
    getFormat_        = reinterpret_cast<GetFormatFn>(addr("CustomAdjustment_GetFormat"));
    getLayer_         = reinterpret_cast<GetLayerFn>(addr("CustomAdjustment_GetLayer"));
    getLayerProperty_ = reinterpret_cast<GetLayerPropFn>(addr("CustomAdjustment_GetLayerProperty"));
    notifyChange_     = reinterpret_cast<NotifyChangeFn>(addr("CustomAdjustment_NotifyChange"));
    controllerRoot_   = reinterpret_cast<const void*>(addr("CustomAdjustment_ControllerRoot"));

    CspDirectRasterBridge::instance().initCspPointers(
        controllerRoot_,
        reinterpret_cast<CspDirectRasterBridge::GetLayerFn>(getLayer_),
        reinterpret_cast<CspDirectRasterBridge::NotifyChangeFn>(notifyChange_));
    if (entries["CustomAdjustment_SubmitUndo"].asUInt64() != 0) {
        CspDirectRasterBridge::instance().initUndoSuppressor(
            reinterpret_cast<void*>(addr("CustomAdjustment_SubmitUndo")));
    }

    // Dynamically locate CSP's built-in command tokens ("layerrasternew", "layerfoldernew", "layerdelete", "layerorderup/down", "layerselectup/down")
    // so native layer & folder create/delete/reorder/select work across ANY CSP 2.x/3.x/4.x/5.x version!
    const void* rasterNewToken     = nullptr;
    const void* folderNewToken     = nullptr;
    const void* layerDeleteToken   = nullptr;
    const void* layerMoveUpToken   = nullptr;
    const void* layerMoveDnToken   = nullptr;
    const void* layerSelectUpToken = nullptr;
    const void* layerSelectDnToken = nullptr;
    uintptr_t   dynamicSelectLayerFunc = 0;
    std::vector<std::string> seenFolderCmdNames;
    {
        const auto* funcs = reinterpret_cast<const NativeCode::FunctionRange*>(scanBase + excDir.VirtualAddress);
        const NativeCode::Code code(scanBase, scanSize, textRva, textSize, funcs,
                                    excDir.Size / sizeof(NativeCode::FunctionRange));
        auto matchesStr = [&](uint32_t at, const char* s) {
            const size_t n = std::strlen(s);
            return at && n < scanSize - at && scanBase[at + n] == 0 && std::memcmp(scanBase + at, s, n) == 0;
        };
        for (uint32_t at : code.Find("4C 8D 05 ?? ?? ?? ?? 48 8D 15 ?? ?? ?? ?? 48 8D 0D ?? ?? ?? ?? E9 ?? ?? ?? ??")) {
            uint32_t strRva = code.Relative(at, 3, 7);
            uint32_t tokRva = code.Relative(at + 14, 3, 7);
            if (!strRva || !tokRva) continue;
            const void* tokPtr = reinterpret_cast<const void*>(reinterpret_cast<uintptr_t>(base) + tokRva);
            if (!rasterNewToken && (matchesStr(strRva, "layerrasternew") || matchesStr(strRva, "newrasterlayer"))) {
                rasterNewToken = tokPtr;
                writeLiveLog("Located dynamic layerrasternew command token (zero CSPAddrTable dependency)!");
            } else if (!folderNewToken && (matchesStr(strRva, "layerfoldernew") ||
                                           matchesStr(strRva, "newlayerfolder") ||
                                           matchesStr(strRva, "layernewfolder") ||
                                           matchesStr(strRva, "layerfoldercreate") ||
                                           matchesStr(strRva, "layerfoldermake"))) {
                folderNewToken = tokPtr;
                writeLiveLog("Located dynamic layerfoldernew command token!");
            } else if (!layerDeleteToken && (matchesStr(strRva, "layerdelete") || matchesStr(strRva, "deletelayer"))) {
                layerDeleteToken = tokPtr;
                writeLiveLog("Located dynamic layerdelete command token!");
            } else if (!layerMoveUpToken && (matchesStr(strRva, "layerorderup") || matchesStr(strRva, "layermoveup"))) {
                layerMoveUpToken = tokPtr;
                writeLiveLog("Located dynamic layerorderup command token!");
            } else if (!layerMoveDnToken && (matchesStr(strRva, "layerorderdown") || matchesStr(strRva, "layermovedown"))) {
                layerMoveDnToken = tokPtr;
                writeLiveLog("Located dynamic layerorderdown command token!");
            } else if (!layerSelectUpToken && (matchesStr(strRva, "layerselectupperlayer") ||
                                               matchesStr(strRva, "layerselectupper") ||
                                               matchesStr(strRva, "layerselectup") ||
                                               matchesStr(strRva, "selectupperlayer") ||
                                               matchesStr(strRva, "layerup"))) {
                layerSelectUpToken = tokPtr;
                writeLiveLog("Located dynamic layer-select-up command token!");
            } else if (!layerSelectDnToken && (matchesStr(strRva, "layerselectlowerlayer") ||
                                               matchesStr(strRva, "layerselectlower") ||
                                               matchesStr(strRva, "layerselectdown") ||
                                               matchesStr(strRva, "selectlowerlayer") ||
                                               matchesStr(strRva, "layerdown"))) {
                layerSelectDnToken = tokPtr;
                writeLiveLog("Located dynamic layer-select-down command token!");
            }
            if (!folderNewToken && seenFolderCmdNames.size() < 12 && strRva < scanSize) {
                const char* sPtr = reinterpret_cast<const char*>(scanBase + strRva);
                size_t maxLen = std::min<size_t>(64, scanSize - strRva);
                size_t slen = 0;
                while (slen < maxLen && sPtr[slen] >= 0x20 && sPtr[slen] < 0x7F) ++slen;
                if (slen >= 6 && slen < maxLen && sPtr[slen] == 0) {
                    std::string cmdStr(sPtr, slen);
                    if (cmdStr.find("folder") != std::string::npos || cmdStr.find("Folder") != std::string::npos) {
                        seenFolderCmdNames.push_back(std::move(cmdStr));
                    }
                }
            }
        }
        if (!folderNewToken && !seenFolderCmdNames.empty()) {
            std::string joined;
            for (size_t i = 0; i < seenFolderCmdNames.size(); ++i) {
                if (i > 0) joined += ", ";
                joined += seenFolderCmdNames[i];
            }
            writeLiveLog("Dynamic layerfoldernew not matched directly; folder-related tokens seen: " + joined);
        }

        // Also locate hook-free CSP Viewport Transform functions (GetViewFromDoc, GetViewRect, WindowPosToCanvasPos)
        // from the Navigator rect-update function (scans clean PE on disk if CSPMOD patched live RAM -> 0 conflict!).
        const auto vpSites = code.Find(
            "66 0F 73 D8 08 66 48 0F 7E C1 48 85 C9 74 07 8B C3 F0 0F C1 41 08 "
            "4C 8D 85 ?? ?? ?? ?? 48 8D 55 ?? 48 8D 4D ?? "
            "E8 ?? ?? ?? ?? "
            "0F 10 00 F2 0F 11 87 A0 02 00 00 66 0F 15 C0 F2 0F 11 87 A8 02 00 00");
        if (vpSites.size() == 1) {
            const uint32_t site = vpSites.front();
            const uint32_t winToCanvasRva = code.Call(site + 37);
            const auto navFn = code.Containing(site);
            uint32_t getViewFromDocRva = 0;
            uint32_t getViewRectRva    = 0;
            if (navFn.begin && navFn.begin < site) {
                const auto pairs = code.Find(
                    "E8 ?? ?? ?? ?? 90 48 8D 95 ?? ?? ?? ?? 48 8B 4C 24 ?? E8 ?? ?? ?? ?? 33 D2",
                    navFn.begin, site);
                if (pairs.size() == 1) {
                    getViewFromDocRva = code.Call(pairs.front());
                    getViewRectRva    = code.Call(pairs.front() + 18);
                }
            }
            if (winToCanvasRva && getViewFromDocRva && getViewRectRva) {
                // Also locate PWShelfT<PWCanvasModel>::GetControllerForItem + activeCanvasItem offset
                uint32_t getCtrlForItemRva = 0;
                uint32_t activeItemOff     = 0x318;
                const auto ctrlSites = code.Find(
                    "48 8B 83 ?? ?? 00 00 45 33 ED 48 85 C0 0F 84 ?? ?? ?? ?? "
                    "48 89 45 ?? 48 8B 8B ?? ?? 00 00 48 89 4D ?? "
                    "48 85 C9 74 07 8B C6 F0 0F C1 41 08 "
                    "4C 8D 45 ?? 48 8D 54 24 ?? 48 8B CB E8 ?? ?? ?? ?? 90");
                if (ctrlSites.size() == 1) {
                    const uint32_t ch = ctrlSites.front();
                    std::memcpy(&activeItemOff, scanBase + ch + 3, sizeof(activeItemOff));
                    getCtrlForItemRva = code.Call(ch + 58);
                }

                CspDirectRasterBridge::instance().initViewportBridge(
                    reinterpret_cast<CspDirectRasterBridge::GetViewFromDocFn>(
                        reinterpret_cast<uintptr_t>(base) + getViewFromDocRva),
                    reinterpret_cast<CspDirectRasterBridge::GetViewRectFn>(
                        reinterpret_cast<uintptr_t>(base) + getViewRectRva),
                    reinterpret_cast<CspDirectRasterBridge::WindowPosToCanvasPosFn>(
                        reinterpret_cast<uintptr_t>(base) + winToCanvasRva),
                    getCtrlForItemRva
                        ? reinterpret_cast<CspDirectRasterBridge::GetControllerForItemFn>(
                              reinterpret_cast<uintptr_t>(base) + getCtrlForItemRva)
                        : nullptr,
                    activeItemOff);
                std::ostringstream vpOss;
                vpOss << "Located hook-free Viewport Bridge RVAs: GetView=0x" << std::hex << getViewFromDocRva
                      << " GetViewRect=0x" << getViewRectRva
                      << " WinToCanvas=0x" << winToCanvasRva
                      << " GetCtrl=0x" << getCtrlForItemRva
                      << " itemOff=+0x" << activeItemOff;
                writeLiveLog(vpOss.str());
            } else {
                writeLiveLog("Viewport Bridge partial match (WinToCanvas/GetView/GetViewRect missing)");
            }
        } else {
            writeLiveLog("Viewport Bridge AOB not matched on this CSP build (falling back to estimated viewport)");
        }

        // Dynamically locate CSP's O(1) native LayerObject_SelectThisLayer_Func across CSP 2.x/3.x/4.x/5.x
        // (eliminates any dependency on CSPAddrTable.json for instant, flicker-free, collapsed-folder-safe layer selection!)
        auto selSites = code.Find(
            "48 89 5C 24 18 55 56 57 41 54 41 55 41 56 41 57 "
            "48 8D AC 24 E0 FE FF FF 48 81 EC 20 02 00 00 "
            "48 8B 05 ?? ?? ?? ?? "
            "48 33 C4 48 89 85 10 01 00 00 "
            "44 89 4C 24 28 41 8B D8 4C 8B F2 4C 8B F9 "
            "48 89 4C 24 60 48 89 54 24 68 "
            "48 8B 01 48 89 44 24 30 48 8B 49 08 48 89 4C 24 38");
        if (selSites.size() != 1) {
            // Relaxed frame-offset variant (still requires unique single match for 100% safety!)
            selSites = code.Find(
                "48 89 5C 24 ?? 55 56 57 41 54 41 55 41 56 41 57 "
                "48 8D AC 24 ?? ?? FF FF 48 81 EC ?? ?? 00 00 "
                "48 8B 05 ?? ?? ?? ?? "
                "48 33 C4 48 89 85 ?? ?? 00 00 "
                "44 89 4C 24 ?? 41 8B D8 4C 8B F2 4C 8B F9 "
                "48 89 4C 24 ?? 48 89 54 24 ?? "
                "48 8B 01 48 89 44 24 ?? 48 8B 49 08 48 89 4C 24 ??");
        }
        if (selSites.size() == 1) {
            const uint32_t selRva = selSites.front();
            dynamicSelectLayerFunc = reinterpret_cast<uintptr_t>(base) + selRva;
            std::ostringstream selOss;
            selOss << "Located dynamic SelectThisLayer_Func via AOB! RVA=0x" << std::hex << selRva;
            writeLiveLog(selOss.str());
        } else {
            writeLiveLog("SelectThisLayer_Func AOB matches=" + std::to_string(selSites.size()) +
                         " (will use CSPAddrTable or command-walk fallback)");
        }
    }

    auto lookupFn   = lookupCommand_;
    auto dispatchFn = dispatchCommand_;
    auto makeCmdFn  = [lookupFn, dispatchFn](const void* tok) -> std::function<bool()> {
        if (!tok || !lookupFn || !dispatchFn) return nullptr;
        return [tok, lookupFn, dispatchFn]() -> bool {
            uint32_t cmd = lookupFn(tok);
            if (!cmd) return false;
            dispatchFn(cmd);
            return true;
        };
    };
    CspNativeBridge::instance().setDynamicFallbacks(
        reinterpret_cast<uintptr_t>(controllerRoot_),
        makeCmdFn(rasterNewToken),
        makeCmdFn(layerDeleteToken),
        makeCmdFn(layerMoveUpToken),
        makeCmdFn(layerMoveDnToken),
        makeCmdFn(layerSelectUpToken),
        makeCmdFn(layerSelectDnToken),
        makeCmdFn(folderNewToken),
        dynamicSelectLayerFunc);

    // Also locate CSP's native LayerName field & string resize allocator (multi-version safe!)
    // Pass `entries` directly because LocateNativeMenu cross-checks CustomAdjustment_CommandToken!
    std::ostringstream menuLog;
    if (CustomAdjustmentLayer::LocateNativeMenu(scanBase, scanSize, textRva, textSize,
                                                excDir.VirtualAddress, excDir.Size, entries, menuLog)) {
        const uint64_t resizeRva = entries["CustomAdjustment_MenuResizeLabel"].asUInt64();
        const uint64_t siteRva   = entries["CustomAdjustment_LayerNameSite"].asUInt64();
        const uint64_t vtRva     = entries["CustomAdjustment_LayerNameVtable"].asUInt64();
        if (resizeRva && siteRva && vtRva) {
            int32_t disp = 0;
            std::memcpy(&disp, scanBase + siteRva + 3, sizeof(disp));
            if (disp > 0 && (disp % sizeof(void*)) == 0) {
                CspDirectRasterBridge::instance().initLayerNaming(
                    reinterpret_cast<CspDirectRasterBridge::MenuResizeLabelFn>(
                        reinterpret_cast<uintptr_t>(base) + resizeRva),
                    static_cast<uint32_t>(disp),
                    reinterpret_cast<const void*>(reinterpret_cast<uintptr_t>(base) + vtRva));
            }
        }
    } else {
        writeLiveLog("LocateNativeMenu skipped: " + menuLog.str());
    }

    supported_.store(true);
    writeLiveLog("Hook-free RenderRows + NotifyChange Live Sync Layer READY (zero CSPMOD conflict)!");
    return true;
}

void CspLiveRenderLayer::shutdown() {
    resetSession();
    supported_.store(false);
}

void CspLiveRenderLayer::resetSession() {
    hasLayer_.store(false);
    g_fullResSrcOff.store(0, std::memory_order_relaxed);
    g_navCandMask.store(0, std::memory_order_relaxed);
    g_fullCandMask.store(0, std::memory_order_relaxed);
    {
        std::lock_guard<std::mutex> lock(sessionMutex_);
        Release(activeLayer_);
        Release(activeController_);
        activeLayer_ = {};
        activeController_ = {};
    }
    std::atomic_store(&remoteFrame_, std::shared_ptr<const RemoteFrame>{});
    {
        std::lock_guard<std::mutex> lock(localBufMutex_);
        localObservedRGBA_.clear();
        localLastPushedRGBA_.clear();
        dirtyTileFlags_.clear();
        localW_ = localH_ = tilesX_ = tilesY_ = 0;
        localHasDirtyPixels_.store(false);
    }
}

bool CspLiveRenderLayer::createCollabLayerOnMainThread(uint16_t canvasW, uint16_t canvasH) {
    if (!supported_.load() || !lookupCommand_ || !dispatchCommand_) return false;

    {
        std::lock_guard<std::mutex> lock(localBufMutex_);
        localW_ = canvasW;
        localH_ = canvasH;
        tilesX_ = static_cast<uint16_t>((canvasW + kTileSize - 1) / kTileSize);
        tilesY_ = static_cast<uint16_t>((canvasH + kTileSize - 1) / kTileSize);
        const size_t bytes = static_cast<size_t>(canvasW) * canvasH * 4;
        localObservedRGBA_.assign(bytes, 0);
        localLastPushedRGBA_.assign(bytes, 0);
        dirtyTileFlags_.assign(static_cast<size_t>(tilesX_) * tilesY_, 0);
        localHasDirtyPixels_.store(false);
    }

    if (hasLayer_.load()) {
        // Already have a live collab layer in this CSP document!
        return true;
    }

    uint32_t cmd = lookupCommand_(commandToken_);
    if (!cmd) {
        writeLiveLog("createCollabLayerOnMainThread: lookupCommand returned 0");
        return false;
    }

    // Remember user's current drawing layer so we re-select it right after creating the collab layer!
    NativeCspLayerInfo prevDrawingLayer;
    bool hadPrevLayer = CspNativeBridge::instance().isReady() &&
                        CspNativeBridge::instance().getCurrentLayer(prevDrawingLayer);

    // 1. Create a native adjustment layer via CSP's own command dispatcher
    dispatchCommand_(cmd);

    // 2. Immediately fetch the newly created active layer & its filter property (700),
    //    and replace its render callback directly with our CollabRender (zero Factory hook!)
    void* ctrlObj = nullptr;
    void* ctrlRef = nullptr;
    if (!readController(controllerRoot_, ctrlObj, ctrlRef)) {
        writeLiveLog("createCollabLayerOnMainThread: readController failed");
        return false;
    }

    SharedInfo ctrl{static_cast<uint8_t*>(ctrlObj), ctrlRef};
    Retain(ctrl);
    SharedInfo layer{};
    getLayer_(ctrl.object, &layer);
    if (!layer.object || !layer.control) {
        Release(ctrl);
        writeLiveLog("createCollabLayerOnMainThread: getLayer returned null");
        return false;
    }

    SharedInfo info{};
    getLayerProperty_(layer.object, kFilterLayerProperty, &info);
    if (!info.object || !info.control) {
        Release(layer);
        Release(ctrl);
        writeLiveLog("createCollabLayerOnMainThread: getLayerProperty(700) returned null");
        return false;
    }

    static const CallableTable<decltype(&CollabRender)> renderer{nullptr, CollabRender};
    Callable ren{reinterpret_cast<uintptr_t>(&renderer) | 1u};
    setRender_(info.object, &ren);
    Release(info);

    {
        std::lock_guard<std::mutex> lock(sessionMutex_);
        Release(activeLayer_);
        Release(activeController_);
        activeController_ = ctrl;
        activeLayer_      = layer;
        hasLayer_.store(true);
    }

    // 3. Trigger immediate NotifyChange so the layer switches from Invert -> Live Collab immediately!
    triggerNotifyChangeOnMainThread();

    // 4. Re-select the user's drawing layer underneath so they can keep painting immediately!
    if (hadPrevLayer) {
        CspNativeBridge::instance().selectNativeLayer(prevDrawingLayer, true);
    }

    // 5. Schedule delayed NotifyChange pulses after CSP finishes its initial tile pass
    //    so the user NEVER sees an inverted canvas or has to toggle the eye icon manually!
    std::thread([]() {
        for (int delayMs : {150, 300}) {
            Sleep(delayMs);
            if (!CspLiveRenderLayer::instance().hasActiveCollabLayer()) break;
            CspProcessBridge::instance().runOnCspMainThread([]() {
                CspLiveRenderLayer::instance().triggerNotifyChangeOnMainThread();
            });
        }
    }).detach();

    writeLiveLog("Created & bound 60fps Live Collab Render Layer (hook-free)!");
    return true;
}

void CspLiveRenderLayer::updateRemoteFrame(uint16_t w, uint16_t h, std::vector<uint8_t> remoteRGBA) {
    auto frame = std::make_shared<RemoteFrame>();
    frame->width  = w;
    frame->height = h;
    frame->rgba   = std::move(remoteRGBA);
    std::atomic_store(&remoteFrame_, std::shared_ptr<const RemoteFrame>(std::move(frame)));

    if (hasLayer_.load()) {
        CspProcessBridge::instance().runOnCspMainThread([]() {
            CspLiveRenderLayer::instance().triggerNotifyChangeOnMainThread();
        });
    }
}

void CspLiveRenderLayer::triggerNotifyChangeOnMainThread() {
    SharedInfo ownerArg{};
    SharedInfo layerArg{};
    {
        std::lock_guard<std::mutex> lock(sessionMutex_);
        if (!activeController_.object || !activeLayer_.object) return;
        ownerArg = activeController_;
        layerArg = activeLayer_;
        Retain(ownerArg);
        Retain(layerArg);
    }
    notifyChange_(&ownerArg, &layerArg);
}

std::vector<TilePatchCmd> CspLiveRenderLayer::flushDirtyLocalTiles(uint32_t targetLayerId) {
    std::vector<TilePatchCmd> patches;
    if (!localHasDirtyPixels_.exchange(false, std::memory_order_acq_rel)) return patches;

    std::lock_guard<std::mutex> lock(localBufMutex_);
    if (localW_ == 0 || localH_ == 0 ||
        localObservedRGBA_.size() != localLastPushedRGBA_.size() ||
        dirtyTileFlags_.size() != static_cast<size_t>(tilesX_) * tilesY_) {
        return patches;
    }

    // O(tiles) scan (~1KB instead of 16MB!) — only inspect tiles actually touched by RenderRow!
    for (uint16_t gy = 0; gy < tilesY_; ++gy) {
        const uint16_t ty = static_cast<uint16_t>(gy * kTileSize);
        const uint16_t th = static_cast<uint16_t>(std::min<int>(kTileSize, localH_ - ty));
        for (uint16_t gx = 0; gx < tilesX_; ++gx) {
            uint8_t& flag = dirtyTileFlags_[static_cast<size_t>(gy) * tilesX_ + gx];
            if (!flag) continue;
            flag = 0;

            const uint16_t tx = static_cast<uint16_t>(gx * kTileSize);
            const uint16_t tw = static_cast<uint16_t>(std::min<int>(kTileSize, localW_ - tx));
            bool dirty = false;
            for (uint16_t r = 0; r < th && !dirty; ++r) {
                const size_t off = (static_cast<size_t>(ty + r) * localW_ + tx) * 4;
                if (std::memcmp(localObservedRGBA_.data() + off,
                                localLastPushedRGBA_.data() + off,
                                static_cast<size_t>(tw) * 4) != 0) {
                    dirty = true;
                }
            }
            if (dirty) {
                std::vector<uint8_t> tileBuf(static_cast<size_t>(tw) * th * 4);
                for (uint16_t r = 0; r < th; ++r) {
                    const size_t off = (static_cast<size_t>(ty + r) * localW_ + tx) * 4;
                    std::memcpy(tileBuf.data() + static_cast<size_t>(r) * tw * 4,
                                localObservedRGBA_.data() + off,
                                static_cast<size_t>(tw) * 4);
                    std::memcpy(localLastPushedRGBA_.data() + off,
                                localObservedRGBA_.data() + off,
                                static_cast<size_t>(tw) * 4);
                }
                TilePatchCmd cmd;
                cmd.layerId = targetLayerId;
                cmd.x = tx; cmd.y = ty; cmd.w = tw; cmd.h = th;
                cmd.rleRGBA = rleEncodeRGBA(tileBuf.data(), static_cast<size_t>(tw) * th);
                patches.push_back(std::move(cmd));
            }
        }
    }
    return patches;
}

int CspLiveRenderLayer::CollabRender(const void*, uint8_t*, void* destination, const void* region, void* source) {
    auto& self = CspLiveRenderLayer::instance();
    const int fmt = self.getFormat_(destination);
    if (fmt != 1 && fmt != 2) return 0;

    // Detect exact mipmap resolution (mipW, mipH) with zero-syscall SEH!
    int mipW = static_cast<int>(self.localW_);
    int mipH = static_cast<int>(self.localH_);
    bool isFullRes = true;
    uintptr_t srcOffPtr = 0;
    bool wantNavDump = false, wantFullDump = false;
    int32_t dumpWords[40]{};
    int learnedOff = -1;
    safeReadSrcOffDims(source, region, static_cast<int>(self.localW_), static_cast<int>(self.localH_),
                       mipW, mipH, isFullRes, srcOffPtr, wantNavDump, wantFullDump, dumpWords, learnedOff);
    if (learnedOff >= 0 && !g_loggedDimLearn.exchange(true)) {
        writeLiveLog("Cross-verified srcOff mipmap dim offset: +" + std::to_string(learnedOff));
    }

    static const CallableTable<decltype(&CollabRenderRow)> rowTable{nullptr, CollabRenderRow};
    auto rf = std::atomic_load(&self.remoteFrame_);

    LiveRowContext ctx{};
    ctx.source    = source;
    ctx.isFullRes = isFullRes;
    ctx.scaleX    = (mipW > 0 && self.localW_ > 0) ? (static_cast<float>(self.localW_) / static_cast<float>(mipW)) : 1.0f;
    ctx.scaleY    = (mipH > 0 && self.localH_ > 0) ? (static_cast<float>(self.localH_) / static_cast<float>(mipH)) : 1.0f;
    if (rf && !rf->rgba.empty()) {
        ctx.remoteFrameHolder = rf;
        ctx.remoteRGBA        = rf->rgba.data();
        ctx.remoteW           = rf->width;
        ctx.remoteH           = rf->height;
    }

    auto* ctxPtr = &ctx;
    Callable row{reinterpret_cast<uintptr_t>(&rowTable) | 1u};
    std::memcpy(row.data, &ctxPtr, sizeof(ctxPtr));
    return self.renderRows_(destination, region, source, &row);
}

void CspLiveRenderLayer::CollabRenderRow(const void* closure, const void* layoutPtr, uint8_t* destination,
                                         const void* /*destAux*/, const uint8_t* source, const uint8_t* alpha) {
    auto& ctx = **static_cast<LiveRowContext* const*>(closure);
    const auto& layout = *static_cast<const RowLayout*>(layoutPtr);
    if (!destination || !source || layout.width <= 0) return;

    // Extract exact (x, y) origin of this tile in current mipmap coordinates
    int origin[2]{0, 0};
    std::memcpy(origin, static_cast<const uint8_t*>(ctx.source) + 0x40, sizeof(origin));
    if (ctx.first || ctx.x != origin[0] || ctx.y != origin[1]) {
        ctx.x      = origin[0];
        ctx.y      = origin[1];
        ctx.rowIdx = 0;
        ctx.first  = false;
    }
    const int y  = ctx.y + ctx.rowIdx++;
    const int x0 = ctx.x;

    auto& self = CspLiveRenderLayer::instance();
    const int maxW = static_cast<int>(self.localW_);
    const int maxH = static_cast<int>(self.localH_);
    const bool doCapture = (ctx.isFullRes && y >= 0 && y < maxH && maxW > 0 &&
                            !self.localObservedRGBA_.empty() && !self.dirtyTileFlags_.empty());

    uint8_t* obsRow     = doCapture ? (self.localObservedRGBA_.data() + static_cast<size_t>(y) * maxW * 4) : nullptr;
    uint8_t* tileFlagRow = doCapture ? (self.dirtyTileFlags_.data() + static_cast<size_t>(y >> 6) * self.tilesX_) : nullptr;
    bool rowDirty = false;

    const int ry = ctx.isFullRes ? y : static_cast<int>(static_cast<float>(y) * ctx.scaleY);
    const bool hasRemote = (ctx.remoteRGBA != nullptr && ry >= 0 && ry < static_cast<int>(ctx.remoteH));
    const uint8_t* remoteRow = hasRemote ? (ctx.remoteRGBA + static_cast<size_t>(ry) * ctx.remoteW * 4) : nullptr;

    const ptrdiff_t sStride = layout.sourceStride;
    const ptrdiff_t dStride = layout.destinationStride;
    const ptrdiff_t aStride = layout.alphaStride;

    for (int i = 0; i < layout.width; ++i) {
        const uint8_t* sp = source + static_cast<ptrdiff_t>(i) * sStride;
        uint8_t*       dp = destination + static_cast<ptrdiff_t>(i) * dStride;
        uint8_t b = sp[0], g = sp[1], r = sp[2];

        // 1. Capture YOUR real CSP pixels (1:1 full-res only) & flag only the touched 64x64 tile!
        if (doCapture) {
            const int px = x0 + i;
            if (static_cast<unsigned>(px) < static_cast<unsigned>(maxW)) {
                uint8_t cr = r, cg = g, cb = b;
                uint8_t ca = alpha ? alpha[static_cast<ptrdiff_t>(i) * aStride] : 255;
                // Smooth white-paper keying (>=252 removes white paper + near-white anti-alias fringes)
                if (cr >= 252 && cg >= 252 && cb >= 252) {
                    cr = 0; cg = 0; cb = 0; ca = 0;
                }
                uint8_t* op = obsRow + static_cast<size_t>(px) * 4;
                if (op[0] != cr || op[1] != cg || op[2] != cb || op[3] != ca) {
                    op[0] = cr;
                    op[1] = cg;
                    op[2] = cb;
                    op[3] = ca;
                    tileFlagRow[px >> 6] = 1;
                    rowDirty = true;
                }
            }
        }

        // 2. Composite TEAMMATES' live pixels mapped by (scaleX, scaleY) for exact zoom/rotation alignment
        if (remoteRow) {
            const int rx = ctx.isFullRes ? (x0 + i) : static_cast<int>(static_cast<float>(x0 + i) * ctx.scaleX);
            if (static_cast<unsigned>(rx) < static_cast<unsigned>(ctx.remoteW)) {
                const uint8_t* rp = remoteRow + static_cast<size_t>(rx) * 4;
                const uint8_t ra = rp[3];
                if (ra == 255) {
                    r = rp[0]; g = rp[1]; b = rp[2];
                } else if (ra > 0) {
                    const uint32_t inv = 255 - ra;
                    r = static_cast<uint8_t>((rp[0] * ra + r * inv + 127) / 255);
                    g = static_cast<uint8_t>((rp[1] * ra + g * inv + 127) / 255);
                    b = static_cast<uint8_t>((rp[2] * ra + b * inv + 127) / 255);
                }
            }
        }

        dp[0] = b;
        dp[1] = g;
        dp[2] = r;
    }

    if (rowDirty) {
        self.localHasDirtyPixels_.store(true, std::memory_order_release);
    }
}

} // namespace cspdp
