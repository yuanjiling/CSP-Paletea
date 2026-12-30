#include "csp_paletea/csp_direct_raster_bridge.h"
#include "csp_paletea/csp_hook_engine.h"
#include "csp_paletea/csp_native_bridge.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <sstream>

namespace cspdp {

namespace {

void writeDirectLog(const std::string& msg) {
    wchar_t tmpDir[MAX_PATH] = {};
    if (GetTempPathW(MAX_PATH, tmpDir) == 0) return;
    std::ofstream ofs(std::filesystem::path(tmpDir) / "CSPPaletea.log", std::ios::app);
    if (ofs) ofs << "[DirectRaster] " << msg << "\n";
}

bool safeReadPair(uintptr_t addr, uintptr_t& outFirst, uintptr_t& outSecond) {
    __try {
        outFirst  = *reinterpret_cast<const uintptr_t*>(addr);
        outSecond = *reinterpret_cast<const uintptr_t*>(addr + 8);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

bool safeCheckPointerAtOffsetRange(uintptr_t baseObj, int maxOff, uintptr_t needle) {
    if (baseObj <= 0x10000000ULL || needle <= 0x10000000ULL) return false;
    __try {
        for (int off = 0; off <= maxOff; off += 8) {
            if (!CspNativeBridge::isPtrValid(baseObj + off, 8)) break;
            if (*reinterpret_cast<const uintptr_t*>(baseObj + off) == needle) return true;
        }
        return false;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

bool safeValidateDocWithGetLayer(CspDirectRasterBridge::GetLayerFn getLayerFn, void* docObj) {
    if (!getLayerFn || !docObj) return false;
    __try {
        CspDirectRasterBridge::SharedInfo tmp{};
        getLayerFn(docObj, &tmp);
        const bool ok = (tmp.object != nullptr && tmp.control != nullptr &&
                         CspNativeBridge::isPtrValid(reinterpret_cast<uintptr_t>(tmp.object), 0x80) &&
                         CspNativeBridge::isPtrValid(reinterpret_cast<uintptr_t>(tmp.control), 16));
        if (tmp.control) {
            uintptr_t ctrlAddr = reinterpret_cast<uintptr_t>(tmp.control);
            if (CspNativeBridge::isPtrValid(ctrlAddr, 16)) {
                auto* ctrl = static_cast<uint8_t*>(tmp.control);
                if (InterlockedDecrement(reinterpret_cast<LONG*>(ctrl + 8)) == 0) {
                    using ReleaseFn = void (*)(void*);
                    const auto* vt = *reinterpret_cast<ReleaseFn**>(ctrl);
                    if (vt && CspNativeBridge::isPtrValid(reinterpret_cast<uintptr_t>(vt), 24)) {
                        vt[1](ctrl);
                        if (InterlockedDecrement(reinterpret_cast<LONG*>(ctrl + 12)) == 0) {
                            vt[2](ctrl);
                        }
                    }
                }
            }
        }
        return ok;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

enum class ExtentReadStatus {
    Ok,
    Empty,
    Fault
};

ExtentReadStatus safeReadExtentRect(const TriglavPlugInOffscreenService& svc, TriglavPlugInOffscreenObject wrap, TriglavPlugInRect& outRc) {
    __try {
        TriglavPlugInInt res = svc.getExtentRectProc(&outRc, wrap);
        if (res == kTriglavPlugInCallResultSuccess) {
            if (outRc.right <= outRc.left || outRc.bottom <= outRc.top) {
                outRc = {0, 0, 0, 0};
                return ExtentReadStatus::Empty;
            }
            return ExtentReadStatus::Ok;
        }
        // In CSP's Triglav SDK, getExtentRectProc returns kTriglavPlugInCallResultFailed (-1)
        // when a valid offscreen has zero allocated/non-transparent blocks (e.g. after Ctrl+Z to blank).
        outRc = {0, 0, 0, 0};
        return ExtentReadStatus::Empty;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return ExtentReadStatus::Fault;
    }
}

bool safeGetRgbIndices(const TriglavPlugInOffscreenService& svc, TriglavPlugInOffscreenObject wrap,
                       TriglavPlugInInt& rIdx, TriglavPlugInInt& gIdx, TriglavPlugInInt& bIdx) {
    rIdx = 2; gIdx = 1; bIdx = 0;
    if (!svc.getRGBChannelIndexProc) return false;
    __try {
        TriglavPlugInInt r = 2, g = 1, b = 0;
        if (svc.getRGBChannelIndexProc(&r, &g, &b, wrap) == kTriglavPlugInCallResultSuccess &&
            r >= 0 && r <= 3 && g >= 0 && g <= 3 && b >= 0 && b <= 3 &&
            r != g && r != b && g != b) {
            rIdx = r; gIdx = g; bIdx = b;
            return true;
        }
        return false;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

std::atomic<int>      g_suppressUndoHits{0};
std::atomic<bool>     g_suppressUndoActive{false};
std::atomic<bool>     g_commitObserverActive{false};
std::atomic<uint64_t> g_cspCommitCount{0};
std::mutex            g_submitUndoHookMutex;
InlineHook            g_submitUndoObserverHook;
void*                 g_submitUndoTarget = nullptr;
std::mutex            g_commitCbMutex;
std::function<void()> g_commitObserverCb;

void safeReleaseUndoCommand(CspDirectRasterBridge::SharedInfo* command) {
    if (!command) return;
    __try {
        if (command->control) {
            uintptr_t ctrlAddr = reinterpret_cast<uintptr_t>(command->control);
            if (CspNativeBridge::isPtrValid(ctrlAddr, 16)) {
                auto* ctrl = static_cast<uint8_t*>(command->control);
                if (InterlockedDecrement(reinterpret_cast<LONG*>(ctrl + 8)) == 0) {
                    using ReleaseFn = void (*)(void*);
                    const auto* vt = *reinterpret_cast<ReleaseFn**>(ctrl);
                    if (vt && CspNativeBridge::isPtrValid(reinterpret_cast<uintptr_t>(vt), 24)) {
                        vt[1](ctrl);
                        if (InterlockedDecrement(reinterpret_cast<LONG*>(ctrl + 12)) == 0) {
                            vt[2](ctrl);
                        }
                    }
                }
            }
        }
        command->object  = nullptr;
        command->control = nullptr;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
}

int DetourSubmitUndoSuppress(void* /*controller*/, CspDirectRasterBridge::SharedInfo* command) {
    g_suppressUndoHits.fetch_add(1, std::memory_order_relaxed);
    safeReleaseUndoCommand(command);
    return 1;
}

int DetourSubmitUndoUnified(void* controller, CspDirectRasterBridge::SharedInfo* command) {
    if (g_suppressUndoActive.load(std::memory_order_acquire)) {
        g_suppressUndoHits.fetch_add(1, std::memory_order_relaxed);
        safeReleaseUndoCommand(command);
        return 1;
    }

    int rc = 1;
    using SubmitUndoFn = int(*)(void*, CspDirectRasterBridge::SharedInfo*);
    {
        std::lock_guard<std::mutex> lk(g_submitUndoHookMutex);
        auto orig = reinterpret_cast<SubmitUndoFn>(g_submitUndoTarget);
        if (orig) {
            const bool wasInstalled = g_submitUndoObserverHook.isInstalled();
            if (wasInstalled) g_submitUndoObserverHook.suspend();
            rc = orig(controller, command);
            if (wasInstalled && g_commitObserverActive.load(std::memory_order_acquire)) {
                g_submitUndoObserverHook.resume();
            }
        }
    }

    // CSP has now committed the edit into its offscreen/layer state -> notify UI thread in 0ms!
    g_cspCommitCount.fetch_add(1, std::memory_order_release);
    std::function<void()> cbCopy;
    {
        std::lock_guard<std::mutex> lk(g_commitCbMutex);
        cbCopy = g_commitObserverCb;
    }
    if (cbCopy) cbCopy();
    return rc;
}

bool isInHostImage(uintptr_t addr) {
    static const std::pair<uintptr_t, uintptr_t> kHostRange = []() -> std::pair<uintptr_t, uintptr_t> {
        HMODULE mod = GetModuleHandleW(nullptr);
        if (!mod) return {0, 0};
        const auto base = reinterpret_cast<uintptr_t>(mod);
        const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
        if (dos->e_magic != IMAGE_DOS_SIGNATURE || dos->e_lfanew <= 0) return {0, 0};
        const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(base + dos->e_lfanew);
        if (nt->Signature != IMAGE_NT_SIGNATURE) return {0, 0};
        return {base, base + static_cast<uintptr_t>(nt->OptionalHeader.SizeOfImage)};
    }();
    return kHostRange.second > kHostRange.first && addr >= kHostRange.first && addr < kHostRange.second;
}

bool isPlausibleOffscreenSharedPtr(uintptr_t obj, uintptr_t ctrl, bool requireHostVtable) {
    if (obj <= 0x10000000ULL || ctrl <= 0x10000000ULL || (obj & 7ULL) || (ctrl & 7ULL)) return false;
    if (!requireHostVtable) return true;
    if (!CspNativeBridge::isPtrValid(obj, 0x70) || !CspNativeBridge::isPtrValid(ctrl, 16)) return false;
    __try {
        const uintptr_t ctrlVt = *reinterpret_cast<const uintptr_t*>(ctrl);
        const int32_t strong   = *reinterpret_cast<const int32_t*>(ctrl + 8);
        const int32_t weak     = *reinterpret_cast<const int32_t*>(ctrl + 12);
        return strong >= 1 && strong <= 1000000 &&
               weak >= 1 && weak <= 1000000 &&
               isInHostImage(ctrlVt);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

bool safeCheckWrapperDims(const TriglavPlugInOffscreenService& svc, TriglavPlugInOffscreenObject wrap, int expectedW, int expectedH) {
    __try {
        TriglavPlugInInt w = 0, h = 0;
        if (svc.getWidthProc(&w, wrap) != kTriglavPlugInCallResultSuccess) return false;
        if (svc.getHeightProc(&h, wrap) != kTriglavPlugInCallResultSuccess) return false;
        return (w == expectedW && h == expectedH);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

bool safeProbeVtableViaCreatePlane(const TriglavPlugInOffscreenService& svc, uintptr_t& outVt) {
    outVt = 0;
    if (!svc.createPlaneProc || !svc.releaseProc) return false;
    __try {
        TriglavPlugInOffscreenObject tmp = nullptr;
        TriglavPlugInInt rc = svc.createPlaneProc(&tmp, 1, 1, 4);
        if (rc == kTriglavPlugInCallResultSuccess && tmp) {
            outVt = *reinterpret_cast<const uintptr_t*>(tmp);
            svc.releaseProc(tmp);
            return outVt != 0;
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
    return false;
}

} // namespace

CspDirectRasterBridge& CspDirectRasterBridge::instance() {
    static CspDirectRasterBridge inst;
    return inst;
}

void CspDirectRasterBridge::Retain(const SharedInfo& ref) {
    if (ref.control) {
        InterlockedIncrement(reinterpret_cast<LONG*>(static_cast<uint8_t*>(ref.control) + 8));
    }
}

void CspDirectRasterBridge::Release(const SharedInfo& ref) {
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

void CspDirectRasterBridge::initServices(const TriglavPlugInOffscreenService* offSvc,
                                         const TriglavPlugInBitmapService*    bmpSvc) {
    if (!offSvc || !bmpSvc) return;
    if (!offSvc->getBitmapProc || !offSvc->setBitmapProc ||
        !offSvc->getWidthProc || !offSvc->getHeightProc ||
        !bmpSvc->createProc || !bmpSvc->releaseProc ||
        !bmpSvc->getAddressProc || !bmpSvc->getRowBytesProc) {
        return;
    }

    std::lock_guard<std::mutex> lock(svcMutex_);
    offSvc_ = *offSvc;
    bmpSvc_ = *bmpSvc;
    servicesReady_.store(true);

    if (wrapperVtable_.load() == 0) {
        uintptr_t vt = 0;
        if (safeProbeVtableViaCreatePlane(offSvc_, vt)) {
            wrapperVtable_.store(vt);
            const uintptr_t exeBase = reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr));
            std::ostringstream oss;
            oss << "Learned TriglavOffscreenWrapper vtable dynamically via createPlaneProc! RVA=0x"
                << std::hex << (vt > exeBase ? (vt - exeBase) : vt);
            writeDirectLog(oss.str());
        } else {
            writeDirectLog("Services captured, createPlaneProc did not return vtable yet.");
        }
    }
}

void CspDirectRasterBridge::initCspPointers(const void* controllerRoot,
                                            GetLayerFn getLayer,
                                            NotifyChangeFn notifyChange) {
    controllerRoot_ = controllerRoot;
    getLayer_       = getLayer;
    notifyChange_   = notifyChange;
    cspPtrsReady_.store(controllerRoot != nullptr && getLayer != nullptr && notifyChange != nullptr);
}

void CspDirectRasterBridge::initLayerNaming(MenuResizeLabelFn resizeLabel,
                                            uint32_t layerNameOffset,
                                            const void* layerNameVtable) {
    menuResizeLabel_ = resizeLabel;
    layerNameOffset_ = layerNameOffset;
    layerNameVtable_ = layerNameVtable;
    if (menuResizeLabel_ && layerNameOffset_ && layerNameVtable_) {
        std::ostringstream oss;
        oss << "Native CSP Layer Renaming READY! offset=+0x" << std::hex << layerNameOffset_;
        writeDirectLog(oss.str());
    }
}

void CspDirectRasterBridge::initUndoSuppressor(void* submitUndoAddr) {
    submitUndoAddr_ = submitUndoAddr;
    if (submitUndoAddr_) {
        writeDirectLog("Teammate-Layer CSP Undo Suppressor & Event Commit Observer READY!");
    }
}

bool CspDirectRasterBridge::startCommitObserver(std::function<void()> onCommit) {
    if (!submitUndoAddr_) return false;
    {
        std::lock_guard<std::mutex> cbLk(g_commitCbMutex);
        g_commitObserverCb = std::move(onCommit);
    }
    std::lock_guard<std::mutex> lk(g_submitUndoHookMutex);
    if (g_commitObserverActive.load(std::memory_order_acquire) && g_submitUndoObserverHook.isInstalled()) {
        return true;
    }
    g_submitUndoTarget = submitUndoAddr_;
    g_suppressUndoActive.store(false, std::memory_order_release);
    if (!g_submitUndoObserverHook.install(submitUndoAddr_, reinterpret_cast<void*>(&DetourSubmitUndoUnified))) {
        g_submitUndoTarget = nullptr;
        std::lock_guard<std::mutex> cbLk(g_commitCbMutex);
        g_commitObserverCb = nullptr;
        return false;
    }
    g_commitObserverActive.store(true, std::memory_order_release);
    writeDirectLog("Event-driven SubmitUndo Commit Observer ACTIVE (0ms post-commit sync)!");
    return true;
}

void CspDirectRasterBridge::stopCommitObserver() {
    g_commitObserverActive.store(false, std::memory_order_release);
    g_suppressUndoActive.store(false, std::memory_order_release);
    {
        std::lock_guard<std::mutex> cbLk(g_commitCbMutex);
        g_commitObserverCb = nullptr;
    }
    std::lock_guard<std::mutex> lk(g_submitUndoHookMutex);
    if (g_submitUndoObserverHook.isInstalled()) {
        g_submitUndoObserverHook.uninstall();
    }
    g_submitUndoTarget = nullptr;
}

bool CspDirectRasterBridge::isCommitObserverActive() const {
    return g_commitObserverActive.load(std::memory_order_acquire);
}

uint64_t CspDirectRasterBridge::commitCount() const {
    return g_cspCommitCount.load(std::memory_order_acquire);
}

void CspDirectRasterBridge::runWithoutCspUndoOnMainThread(const std::function<void()>& fn, int* outIntercepted) {
    if (outIntercepted) *outIntercepted = 0;
    if (!fn) return;
    if (!submitUndoAddr_) {
        fn();
        return;
    }

    g_suppressUndoHits.store(0, std::memory_order_relaxed);
    // Fast path: when our persistent SubmitUndo observer is already active, suppress with a 1ns atomic flag
    // (ZERO VirtualProtect / FlushInstructionCache churn during teammate layer operations!)
    if (g_commitObserverActive.load(std::memory_order_acquire)) {
        const bool prevSup = g_suppressUndoActive.exchange(true, std::memory_order_acq_rel);
        struct FlagRestore {
            bool prev;
            ~FlagRestore() { g_suppressUndoActive.store(prev, std::memory_order_release); }
        } restoreFlag{prevSup};

        fn();

        const int hits = g_suppressUndoHits.load(std::memory_order_relaxed);
        if (outIntercepted) *outIntercepted = hits;
        return;
    }

    InlineHook hook;
    const bool installed = hook.install(submitUndoAddr_, reinterpret_cast<void*>(&DetourSubmitUndoSuppress));
    struct ScopeRestore {
        InlineHook& h;
        bool active;
        ~ScopeRestore() { if (active) h.uninstall(); }
    } restore{hook, installed};

    fn();

    const int hits = g_suppressUndoHits.load(std::memory_order_relaxed);
    if (outIntercepted) *outIntercepted = hits;
    static std::atomic<int> logCount{0};
    if (installed && logCount.fetch_add(1) < 5) {
        writeDirectLog("SuppressUndo during teammate layer creation: intercepted=" + std::to_string(hits));
    }
}

void CspDirectRasterBridge::buildWrapper(TriglavOffscreenWrapper& wrap,
                                         uintptr_t offPtr, uintptr_t offCtrl, bool writable) const {
    std::memset(&wrap, 0, sizeof(wrap));
    wrap.q[0] = wrapperVtable_.load(std::memory_order_relaxed);
    wrap.q[1] = 1ULL; // refcount = 1
    wrap.q[2] = offPtr;
    wrap.q[3] = offCtrl;
    // Note: createPlaneProc wrappers carry plane-only flags (q[7]=0x600000001, q[8]=1), which MUST NOT
    // be copied onto raster layer offscreens; layer offscreens use q[7]=0x100000001 (read) / 0x200000001 (write)
    // and q[8]=0 across CSP 5.x and UDM 3.x!
    wrap.q[7] = writable ? 0x0000000200000001ULL : 0x0000000100000001ULL;
}

bool CspDirectRasterBridge::resolveActiveDocController(void*& outObj, void*& outCtrl) {
    outObj = nullptr;
    outCtrl = nullptr;
    if (!controllerRoot_ || !CspNativeBridge::isPtrValid(reinterpret_cast<uintptr_t>(controllerRoot_), 8)) {
        return false;
    }
    uintptr_t app = 0, dummy = 0;
    if (!safeReadPair(reinterpret_cast<uintptr_t>(controllerRoot_), app, dummy) || app <= 0x10000000ULL) {
        return false;
    }

    auto readAt = [&](int off, bool verifyWithGetLayer) -> bool {
        if (!CspNativeBridge::isPtrValid(app + off, 16)) return false;
        uintptr_t obj = 0, ctrl = 0;
        if (!safeReadPair(app + off, obj, ctrl)) return false;
        if (obj <= 0x10000000ULL || ctrl <= 0x10000000ULL || (obj & 7ULL) || (ctrl & 7ULL)) return false;
        if (!CspNativeBridge::isPtrValid(obj, 0x108) || !CspNativeBridge::isPtrValid(ctrl, 16)) return false;
        if (verifyWithGetLayer && getLayer_) {
            if (!safeValidateDocWithGetLayer(getLayer_, reinterpret_cast<void*>(obj))) {
                return false;
            }
        }
        outObj  = reinterpret_cast<void*>(obj);
        outCtrl = reinterpret_cast<void*>(ctrl);
        return true;
    };

    const int cachedOff = learnedDocCtrlOffset_.load(std::memory_order_acquire);
    if (cachedOff >= 0) {
        return readAt(cachedOff, false);
    }

    // Fast path: standard +0x1D0 offset across CSP 3.x / 4.x / 5.x (verified via getLayer_)
    if (readAt(0x1D0, true)) {
        learnedDocCtrlOffset_.store(0x1D0, std::memory_order_release);
        return true;
    }

    // Dynamic fallback scan if a host build (e.g. older UDM/CSP) shifted the active document slot
    if (getLayer_) {
        for (int off = 0x100; off <= 0x300; off += 8) {
            if (off == 0x1D0) continue;
            if (readAt(off, true)) {
                learnedDocCtrlOffset_.store(off, std::memory_order_release);
                std::ostringstream oss;
                oss << "Learned active doc controller offset dynamically via GetLayer: +0x" << std::hex << off;
                writeDirectLog(oss.str());
                return true;
            }
        }
    }

    // Final non-validated fallback to +0x1D0
    return readAt(0x1D0, false);
}

bool CspDirectRasterBridge::resolveLayerOffscreen(uintptr_t layerObj, uint16_t canvasW, uint16_t canvasH,
                                                  uintptr_t& outOffPtr, uintptr_t& outOffCtrl,
                                                  bool assumeAliveOnMainThread) {
    if (!isReady() || layerObj <= 0x10000000ULL || canvasW == 0 || canvasH == 0) return false;
    if (!assumeAliveOnMainThread && !CspNativeBridge::instance().isNativeLayerAlive(layerObj, 0)) return false;

    const bool requireHostCtrl = isInHostImage(wrapperVtable_.load(std::memory_order_relaxed));

    // Keep the candidate's control block out of the wrapper until the surface is validated.
    auto probeCandidate = [&](int candOff, uintptr_t& pOut, uintptr_t& cOut) -> bool {
        uintptr_t p = 0, c = 0;
        if (!safeReadPair(layerObj + candOff, p, c)) return false;
        if (!isPlausibleOffscreenSharedPtr(p, c, requireHostCtrl)) return false;
        TriglavOffscreenWrapper probeWrap{};
        buildWrapper(probeWrap, p, 0 /* pure read-only probe */, false);
        auto wrapObj = reinterpret_cast<TriglavPlugInOffscreenObject>(&probeWrap);
        if (!safeCheckWrapperDims(offSvc_, wrapObj, canvasW, canvasH)) return false;
        TriglavPlugInInt r = 2, g = 1, b = 0;
        if (!safeGetRgbIndices(offSvc_, wrapObj, r, g, b)) return false;
        pOut = p;
        cOut = c;
        return true;
    };

    int off = layerOffscreenOffset_.load(std::memory_order_relaxed);
    if (off >= 0) {
        return probeCandidate(off, outOffPtr, outOffCtrl);
    }

    // Prefer the observed primary raster slot before scanning other layouts.
    auto tryLearnAt = [&](int candOff) -> bool {
        uintptr_t p = 0, c = 0;
        if (!probeCandidate(candOff, p, c)) return false;
        layerOffscreenOffset_.store(candOff, std::memory_order_relaxed);
        outOffPtr  = p;
        outOffCtrl = c;
        std::ostringstream oss;
        oss << "Learned native RasterLayer->Offscreen offset: +0x" << std::hex << candOff;
        writeDirectLog(oss.str());
        return true;
    };

    if (tryLearnAt(0x88)) return true;
    // UDM 4.0.5 crash reports include an unverified +0xA8 match. Avoid learning
    // a document-wide offset from a secondary surface on this version.
    if (CspNativeBridge::instance().isUdm405()) return false;
    for (int candOff = 0x10; candOff < 0x180; candOff += 8) {
        if (candOff == 0x88) continue;
        if (tryLearnAt(candOff)) return true;
    }
    return false;
}

bool CspDirectRasterBridge::resolveLayerMaskOffscreen(uintptr_t layerObj, uint16_t canvasW, uint16_t canvasH,
                                                      uintptr_t mainOffPtr, uintptr_t& outMaskPtr, uintptr_t& outMaskCtrl) {
    if (!isReady() || layerObj <= 0x10000000ULL || canvasW == 0 || canvasH == 0) return false;
    const int mainOff = layerOffscreenOffset_.load(std::memory_order_relaxed);
    const int cachedMaskOff = layerMaskOffset_.load(std::memory_order_relaxed);
    const bool requireHostCtrl = isInHostImage(wrapperVtable_.load(std::memory_order_relaxed));

    auto checkCand = [&](int off) -> bool {
        if (off == mainOff) return false;
        uintptr_t p = 0, c = 0;
        if (!safeReadPair(layerObj + off, p, c)) return false;
        if (p == mainOffPtr || !isPlausibleOffscreenSharedPtr(p, c, requireHostCtrl)) return false;
        TriglavOffscreenWrapper probeWrap{};
        buildWrapper(probeWrap, p, 0 /* pure read-only probe */, false);
        auto wrapObj = reinterpret_cast<TriglavPlugInOffscreenObject>(&probeWrap);
        if (!safeCheckWrapperDims(offSvc_, wrapObj, canvasW, canvasH)) return false;
        outMaskPtr  = p;
        outMaskCtrl = c;
        return true;
    };

    if (cachedMaskOff >= 0) {
        return checkCand(cachedMaskOff);
    }

    // Check known Layer Mask offset (+0x98 across CSP & UDM) first before fallback scanning
    auto tryLearnMaskAt = [&](int candOff) -> bool {
        if (!checkCand(candOff)) return false;
        layerMaskOffset_.store(candOff, std::memory_order_relaxed);
        std::ostringstream oss;
        oss << "Learned native LayerMask->Offscreen offset: +0x" << std::hex << candOff;
        writeDirectLog(oss.str());
        return true;
    };

    if (tryLearnMaskAt(0x98)) return true;
    if (tryLearnMaskAt(0xA8)) return true;
    for (int candOff = 0x10; candOff < 0x180; candOff += 8) {
        if (candOff == 0x98 || candOff == 0xA8) continue;
        if (tryLearnMaskAt(candOff)) return true;
    }
    return false;
}

bool CspDirectRasterBridge::isWritableRasterLayer(uintptr_t layerObj, uint16_t canvasW, uint16_t canvasH) {
    if (!isReady() || layerObj <= 0x10000000ULL) return false;
    // Exclude adjustment layers (+0x10 bit 0) and folders (+0x1BC on <=5.0, +0x1C4 on 5.2.1+ bit 0)
    const uint32_t folderOff = CspNativeBridge::instance().layerLayoutOffsets().folderFlagsOffset;
    __try {
        if ((*reinterpret_cast<const uint8_t*>(layerObj + 0x10) & 0x01) != 0) return false;
        if ((*reinterpret_cast<const uint8_t*>(layerObj + folderOff) & 0x01) != 0) return false;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
    uintptr_t offPtr = 0, offCtrl = 0;
    return resolveLayerOffscreen(layerObj, canvasW, canvasH, offPtr, offCtrl);
}

bool CspDirectRasterBridge::getNativeLayerExtentRect(uintptr_t layerObj, uint16_t canvasW, uint16_t canvasH,
                                                     int& outLeft, int& outTop, int& outRight, int& outBottom) {
    outLeft = outTop = outRight = outBottom = 0;
    if (!offSvc_.getExtentRectProc) return false;
    uintptr_t offPtr = 0, offCtrl = 0;
    if (!resolveLayerOffscreen(layerObj, canvasW, canvasH, offPtr, offCtrl)) return false;

    TriglavOffscreenWrapper wrap{};
    buildWrapper(wrap, offPtr, offCtrl, false);
    auto wrapObj = reinterpret_cast<TriglavPlugInOffscreenObject>(&wrap);
    TriglavPlugInRect rc{0, 0, 0, 0};
    ExtentReadStatus st = safeReadExtentRect(offSvc_, wrapObj, rc);
    if (st == ExtentReadStatus::Fault) return false;
    if (st == ExtentReadStatus::Empty) {
        outLeft = outTop = outRight = outBottom = 0;
        return true;
    }
    outLeft   = rc.left;
    outTop    = rc.top;
    outRight  = rc.right;
    outBottom = rc.bottom;
    return true;
}

enum class ChunkReadStatus {
    Ok,
    ApiFailed,
    Fault
};

ChunkReadStatus safeReadRectChunk(const TriglavPlugInOffscreenService& offSvc,
                                  const TriglavPlugInBitmapService& bmpSvc,
                                  TriglavPlugInOffscreenObject wrapObj,
                                  TriglavPlugInInt rIdx, TriglavPlugInInt gIdx, TriglavPlugInInt bIdx,
                                  int srcX, int srcY, int chunkW, int chunkH,
                                  int dstOffX, int dstOffY, int fullW, uint8_t* outRGBA) {
    TriglavPlugInBitmapObject bmp = nullptr;
    __try {
        if (bmpSvc.createProc(&bmp, chunkW, chunkH, 4, kTriglavPlugInBitmapScanlineHorizontalLeftTop) != kTriglavPlugInCallResultSuccess || !bmp) {
            return ChunkReadStatus::ApiFailed;
        }
        TriglavPlugInPoint zero{0, 0};
        TriglavPlugInPoint srcPos{srcX, srcY};
        ChunkReadStatus st = ChunkReadStatus::ApiFailed;
        if (offSvc.getBitmapProc(bmp, &zero, wrapObj, &srcPos, chunkW, chunkH, kTriglavPlugInOffscreenCopyModeNormal) == kTriglavPlugInCallResultSuccess) {
            TriglavPlugInPtr rawPtr = nullptr;
            TriglavPlugInInt rowBytes = 0;
            bmpSvc.getAddressProc(&rawPtr, bmp, &zero);
            bmpSvc.getRowBytesProc(&rowBytes, bmp);
            if (rawPtr && rowBytes >= chunkW * 4) {
                const auto* base = static_cast<const uint8_t*>(rawPtr);
                for (int row = 0; row < chunkH; ++row) {
                    const uint8_t* sRow = base + static_cast<size_t>(row) * rowBytes;
                    uint8_t* dRow = outRGBA + (static_cast<size_t>(dstOffY + row) * fullW + dstOffX) * 4;
                    for (int col = 0; col < chunkW; ++col) {
                        dRow[col * 4 + 0] = sRow[col * 4 + rIdx];
                        dRow[col * 4 + 1] = sRow[col * 4 + gIdx];
                        dRow[col * 4 + 2] = sRow[col * 4 + bIdx];
                        dRow[col * 4 + 3] = sRow[col * 4 + 3];
                    }
                }
                st = ChunkReadStatus::Ok;
            }
        }
        bmpSvc.releaseProc(bmp);
        return st;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return ChunkReadStatus::Fault;
    }
}

bool safeWriteRectChunk(const TriglavPlugInOffscreenService& offSvc,
                        const TriglavPlugInBitmapService& bmpSvc,
                        TriglavPlugInOffscreenObject wrapObj,
                        TriglavPlugInInt rIdx, TriglavPlugInInt gIdx, TriglavPlugInInt bIdx,
                        int dstX, int dstY, int chunkW, int chunkH,
                        int srcOffX, int srcOffY, int fullW, const uint8_t* rgba) {
    TriglavPlugInBitmapObject bmp = nullptr;
    __try {
        if (bmpSvc.createProc(&bmp, chunkW, chunkH, 4, kTriglavPlugInBitmapScanlineHorizontalLeftTop) != kTriglavPlugInCallResultSuccess || !bmp) {
            return false;
        }
        TriglavPlugInPoint zero{0, 0};
        TriglavPlugInPoint dstPos{dstX, dstY};
        TriglavPlugInPtr rawPtr = nullptr;
        TriglavPlugInInt rowBytes = 0;
        bmpSvc.getAddressProc(&rawPtr, bmp, &zero);
        bmpSvc.getRowBytesProc(&rowBytes, bmp);
        bool ok = false;
        if (rawPtr && rowBytes >= chunkW * 4) {
            auto* base = static_cast<uint8_t*>(rawPtr);
            for (int row = 0; row < chunkH; ++row) {
                const uint8_t* sRow = rgba + (static_cast<size_t>(srcOffY + row) * fullW + srcOffX) * 4;
                uint8_t* dRow = base + static_cast<size_t>(row) * rowBytes;
                for (int col = 0; col < chunkW; ++col) {
                    dRow[col * 4 + rIdx] = sRow[col * 4 + 0];
                    dRow[col * 4 + gIdx] = sRow[col * 4 + 1];
                    dRow[col * 4 + bIdx] = sRow[col * 4 + 2];
                    dRow[col * 4 + 3]    = sRow[col * 4 + 3];
                }
            }
            ok = (offSvc.setBitmapProc(wrapObj, &dstPos, bmp, &zero, chunkW, chunkH, kTriglavPlugInOffscreenCopyModeNormal) == kTriglavPlugInCallResultSuccess);
        }
        bmpSvc.releaseProc(bmp);
        return ok;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

bool safeApplyMaskChunk(const TriglavPlugInOffscreenService& offSvc,
                        const TriglavPlugInBitmapService& bmpSvc,
                        TriglavPlugInOffscreenObject maskWrapObj,
                        int srcX, int srcY, int chunkW, int chunkH,
                        int dstOffX, int dstOffY, int fullW, uint8_t* outRGBA) {
    TriglavPlugInBitmapObject bmp = nullptr;
    __try {
        if (bmpSvc.createProc(&bmp, chunkW, chunkH, 1, kTriglavPlugInBitmapScanlineHorizontalLeftTop) != kTriglavPlugInCallResultSuccess || !bmp) {
            return false;
        }
        TriglavPlugInPoint zero{0, 0};
        TriglavPlugInPoint srcPos{srcX, srcY};
        bool ok = false;
        if (offSvc.getBitmapProc(bmp, &zero, maskWrapObj, &srcPos, chunkW, chunkH, kTriglavPlugInOffscreenCopyModeNormal) == kTriglavPlugInCallResultSuccess) {
            TriglavPlugInPtr rawPtr = nullptr;
            TriglavPlugInInt rowBytes = 0;
            bmpSvc.getAddressProc(&rawPtr, bmp, &zero);
            bmpSvc.getRowBytesProc(&rowBytes, bmp);
            if (rawPtr && rowBytes >= chunkW) {
                const auto* base = static_cast<const uint8_t*>(rawPtr);
                for (int row = 0; row < chunkH; ++row) {
                    const uint8_t* mRow = base + static_cast<size_t>(row) * rowBytes;
                    uint8_t* dRow = outRGBA + (static_cast<size_t>(dstOffY + row) * fullW + dstOffX) * 4;
                    for (int col = 0; col < chunkW; ++col) {
                        const uint32_t ma = mRow[col];
                        if (ma == 255u) continue;
                        if (ma == 0u) {
                            dRow[col * 4 + 3] = 0;
                        } else {
                            dRow[col * 4 + 3] = static_cast<uint8_t>((static_cast<uint32_t>(dRow[col * 4 + 3]) * ma + 127u) / 255u);
                        }
                    }
                }
                ok = true;
            }
        }
        bmpSvc.releaseProc(bmp);
        return ok;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

bool CspDirectRasterBridge::readNativeLayerRectRGBA(uintptr_t layerObj, uint16_t canvasW, uint16_t canvasH,
                                                    int x, int y, int w, int h, std::vector<uint8_t>& outRGBA,
                                                    bool allowEmptyZeroFallback) {
    if (w <= 0 || h <= 0 || x < 0 || y < 0 || x + w > canvasW || y + h > canvasH) return false;
    uintptr_t offPtr = 0, offCtrl = 0;
    if (!resolveLayerOffscreen(layerObj, canvasW, canvasH, offPtr, offCtrl)) return false;

    TriglavOffscreenWrapper wrap{};
    buildWrapper(wrap, offPtr, offCtrl, false);
    auto wrapObj = reinterpret_cast<TriglavPlugInOffscreenObject>(&wrap);

    TriglavPlugInInt rIdx = 2, gIdx = 1, bIdx = 0;
    if (!safeGetRgbIndices(offSvc_, wrapObj, rIdx, gIdx, bIdx)) return false;

    outRGBA.assign(static_cast<size_t>(w) * h * 4, 0);

    // Read in <= 512x512 (1 MB) TriglavBitmap chunks — NEVER allocate a single 141 MB TriglavBitmap on 5000x7072!
    constexpr int kChunk = 512;
    for (int cy = 0; cy < h; cy += kChunk) {
        const int ch = std::min(kChunk, h - cy);
        for (int cx = 0; cx < w; cx += kChunk) {
            const int cw = std::min(kChunk, w - cx);
            ChunkReadStatus st = safeReadRectChunk(offSvc_, bmpSvc_, wrapObj, rIdx, gIdx, bIdx,
                                                   x + cx, y + cy, cw, ch, cx, cy, w, outRGBA.data());
            if (st == ChunkReadStatus::Fault) {
                return false;
            }
            if (st == ChunkReadStatus::ApiFailed) {
                if (!allowEmptyZeroFallback) {
                    return false;
                }
                // Valid cw x ch offscreen with empty extent: leave this chunk zeroed (transparent).
            }
        }
    }

    // If this layer has an active Layer Mask (+0x170 bit 1), modulate alpha by the Layer Mask's 1-channel offscreen!
    if (getNativeLayerMaskVisible(layerObj)) {
        uintptr_t maskPtr = 0, maskCtrl = 0;
        if (resolveLayerMaskOffscreen(layerObj, canvasW, canvasH, offPtr, maskPtr, maskCtrl)) {
            TriglavOffscreenWrapper mWrap{};
            buildWrapper(mWrap, maskPtr, maskCtrl, false);
            auto mWrapObj = reinterpret_cast<TriglavPlugInOffscreenObject>(&mWrap);
            for (int cy = 0; cy < h; cy += kChunk) {
                const int ch = std::min(kChunk, h - cy);
                for (int cx = 0; cx < w; cx += kChunk) {
                    const int cw = std::min(kChunk, w - cx);
                    safeApplyMaskChunk(offSvc_, bmpSvc_, mWrapObj,
                                       x + cx, y + cy, cw, ch, cx, cy, w, outRGBA.data());
                }
            }
        }
    }
    return true;
}

bool CspDirectRasterBridge::writeNativeLayerRectRGBA(uintptr_t layerObj, uintptr_t layerCtrl,
                                                     uint16_t canvasW, uint16_t canvasH,
                                                     int x, int y, int w, int h, const uint8_t* rgba,
                                                     bool notify,
                                                     bool assumeAliveOnMainThread) {
    if (!rgba || w <= 0 || h <= 0 || x < 0 || y < 0 || x + w > canvasW || y + h > canvasH) return false;
    uintptr_t offPtr = 0, offCtrl = 0;
    if (!resolveLayerOffscreen(layerObj, canvasW, canvasH, offPtr, offCtrl, assumeAliveOnMainThread)) return false;

    TriglavOffscreenWrapper wrap{};
    buildWrapper(wrap, offPtr, offCtrl, true);
    auto wrapObj = reinterpret_cast<TriglavPlugInOffscreenObject>(&wrap);

    TriglavPlugInInt rIdx = 2, gIdx = 1, bIdx = 0;
    if (!safeGetRgbIndices(offSvc_, wrapObj, rIdx, gIdx, bIdx)) return false;

    bool ok = true;
    constexpr int kChunk = 512;
    for (int cy = 0; cy < h && ok; cy += kChunk) {
        const int ch = std::min(kChunk, h - cy);
        for (int cx = 0; cx < w && ok; cx += kChunk) {
            const int cw = std::min(kChunk, w - cx);
            ok = safeWriteRectChunk(offSvc_, bmpSvc_, wrapObj, rIdx, gIdx, bIdx,
                                    x + cx, y + cy, cw, ch, cx, cy, w, rgba);
        }
    }

    if (ok && notify && layerCtrl != 0) {
        notifyLayerChangedOnMainThread(layerObj, layerCtrl, assumeAliveOnMainThread);
    }
    return ok;
}

bool CspDirectRasterBridge::notifyLayerChangedOnMainThread(uintptr_t layerObj, uintptr_t layerCtrl,
                                                           bool assumeAliveOnMainThread) {
    if (!cspPtrsReady_.load() || layerObj <= 0x10000000ULL || layerCtrl <= 0x10000000ULL) return false;
    if (!assumeAliveOnMainThread && !CspNativeBridge::instance().isNativeLayerAlive(layerObj, layerCtrl)) return false;
    void* ctrlObj = nullptr;
    void* ctrlRef = nullptr;
    if (!resolveActiveDocController(ctrlObj, ctrlRef)) return false;

    __try {
        SharedInfo ownerArg{static_cast<uint8_t*>(ctrlObj), ctrlRef};
        SharedInfo layerArg{reinterpret_cast<uint8_t*>(layerObj), reinterpret_cast<void*>(layerCtrl)};
        Retain(ownerArg);
        Retain(layerArg);
        notifyChange_(&ownerArg, &layerArg);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

bool CspDirectRasterBridge::setNativeLayerVisibleOnMainThread(uintptr_t layerObj, uintptr_t layerCtrl, bool visible) {
    if (!layerObj || !layerCtrl) return false;
    if (!CspNativeBridge::instance().isNativeLayerAlive(layerObj, layerCtrl)) return false;
    __try {
        auto* flags = reinterpret_cast<uint8_t*>(layerObj + 0x170);
        if (visible) *flags |= 0x01;
        else         *flags &= 0xFE;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
    return notifyLayerChangedOnMainThread(layerObj, layerCtrl);
}

bool CspDirectRasterBridge::getNativeLayerVisible(uintptr_t layerObj) const {
    if (layerObj <= 0x10000000ULL) return true;
    __try {
        return (*reinterpret_cast<const uint8_t*>(layerObj + 0x170) & 0x01) != 0;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return true;
    }
}

uint8_t CspDirectRasterBridge::getNativeLayerOpacity(uintptr_t layerObj) const {
    if (layerObj <= 0x10000000ULL) return 255;
    __try {
        uint16_t raw = *reinterpret_cast<const uint16_t*>(layerObj + 0x1A0) & 0x1FFu;
        return (raw >= 256) ? 255 : static_cast<uint8_t>(raw);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return 255;
    }
}

bool CspDirectRasterBridge::setNativeLayerOpacityOnMainThread(uintptr_t layerObj, uintptr_t layerCtrl, uint8_t opacity) {
    if (!layerObj || !layerCtrl) return false;
    if (!CspNativeBridge::instance().isNativeLayerAlive(layerObj, layerCtrl)) return false;
    __try {
        uint16_t val16 = (opacity >= 255) ? 256u : static_cast<uint16_t>(opacity);
        auto* p = reinterpret_cast<uint16_t*>(layerObj + 0x1A0);
        *p = static_cast<uint16_t>((*p & 0xFE00u) | (val16 & 0x1FFu));
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
    return notifyLayerChangedOnMainThread(layerObj, layerCtrl);
}

uint8_t CspDirectRasterBridge::getNativeLayerBlendMode(uintptr_t layerObj) const {
    if (layerObj <= 0x10000000ULL) return 0;
    __try {
        uint32_t raw = *reinterpret_cast<const uint32_t*>(layerObj + 0x1A4);
        return (raw <= 255u) ? static_cast<uint8_t>(raw) : 0;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return 0;
    }
}

bool CspDirectRasterBridge::setNativeLayerBlendModeOnMainThread(uintptr_t layerObj, uintptr_t layerCtrl, uint8_t blendMode) {
    if (!layerObj || !layerCtrl) return false;
    if (!CspNativeBridge::instance().isNativeLayerAlive(layerObj, layerCtrl)) return false;
    __try {
        *reinterpret_cast<uint32_t*>(layerObj + 0x1A4) = static_cast<uint32_t>(blendMode);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
    return notifyLayerChangedOnMainThread(layerObj, layerCtrl);
}

bool CspDirectRasterBridge::getNativeLayerClippingMask(uintptr_t layerObj) const {
    if (layerObj <= 0x10000000ULL) return false;
    __try {
        return (*reinterpret_cast<const uint8_t*>(layerObj + 0x178) & 0x01) != 0;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

bool CspDirectRasterBridge::setNativeLayerClippingMaskOnMainThread(uintptr_t layerObj, uintptr_t layerCtrl, bool enabled) {
    if (!layerObj || !layerCtrl) return false;
    if (!CspNativeBridge::instance().isNativeLayerAlive(layerObj, layerCtrl)) return false;
    __try {
        auto* flags = reinterpret_cast<uint8_t*>(layerObj + 0x178);
        if (enabled) *flags |= 0x01;
        else         *flags &= 0xFE;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
    return notifyLayerChangedOnMainThread(layerObj, layerCtrl);
}

bool CspDirectRasterBridge::getNativeLayerLocked(uintptr_t layerObj) const {
    if (layerObj <= 0x10000000ULL) return false;
    __try {
        return (*reinterpret_cast<const uint8_t*>(layerObj + 0x174) & 0x01) != 0;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

bool CspDirectRasterBridge::setNativeLayerLockedOnMainThread(uintptr_t layerObj, uintptr_t layerCtrl, bool locked) {
    if (!layerObj || !layerCtrl) return false;
    if (!CspNativeBridge::instance().isNativeLayerAlive(layerObj, layerCtrl)) return false;
    __try {
        auto* flags = reinterpret_cast<uint8_t*>(layerObj + 0x174);
        if (locked) *flags |= 0x01;
        else        *flags &= 0xFE;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
    return notifyLayerChangedOnMainThread(layerObj, layerCtrl);
}

bool CspDirectRasterBridge::getNativeLayerMaskVisible(uintptr_t layerObj) const {
    if (layerObj <= 0x10000000ULL) return false;
    __try {
        return (*reinterpret_cast<const uint8_t*>(layerObj + 0x170) & 0x02) != 0;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

bool CspDirectRasterBridge::setNativeLayerMaskVisibleOnMainThread(uintptr_t layerObj, uintptr_t layerCtrl, bool visible) {
    if (!layerObj || !layerCtrl) return false;
    if (!CspNativeBridge::instance().isNativeLayerAlive(layerObj, layerCtrl)) return false;
    __try {
        auto* flags = reinterpret_cast<uint8_t*>(layerObj + 0x170);
        if (visible) *flags |= 0x02;
        else         *flags &= 0xFD;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
    return notifyLayerChangedOnMainThread(layerObj, layerCtrl);
}

namespace {

bool safeWriteNativeLayerName(uintptr_t layerObj, uint32_t nameOffset, const void* expectedVtable,
                              CspDirectRasterBridge::MenuResizeLabelFn resizeFn,
                              const wchar_t* text, int len) {
    if (layerObj <= 0x10000000ULL || !nameOffset || !expectedVtable || !resizeFn || !text || len <= 0) {
        return false;
    }
    __try {
        auto* field = reinterpret_cast<uint8_t*>(layerObj) + nameOffset;
        const void* vt = nullptr;
        std::memcpy(&vt, field, sizeof(vt));
        if (vt != expectedVtable) return false;
        wchar_t* buf = resizeFn(field, len);
        if (!buf) return false;
        std::memcpy(buf, text, static_cast<size_t>(len) * sizeof(wchar_t));
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

bool safeReadMetaSlice(uintptr_t layerObj, uint32_t outWords[20]) {
    __try {
        std::memcpy(outWords, reinterpret_cast<const void*>(layerObj + 0x170), 20 * sizeof(uint32_t));
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

} // namespace

bool CspDirectRasterBridge::setNativeLayerNameOnMainThread(uintptr_t layerObj, uintptr_t layerCtrl,
                                                           const std::wstring& newName) {
    if (newName.empty() || !menuResizeLabel_ || !layerNameOffset_ || !layerNameVtable_) return false;
    if (!CspNativeBridge::instance().isNativeLayerAlive(layerObj, layerCtrl)) return false;
    if (!safeWriteNativeLayerName(layerObj, layerNameOffset_, layerNameVtable_, menuResizeLabel_,
                                  newName.c_str(), static_cast<int>(newName.size()))) {
        return false;
    }
    return notifyLayerChangedOnMainThread(layerObj, layerCtrl);
}

// ============================================================================
// Hook-free CSP Viewport Transform Bridge (Zero CSPMOD conflict!)
// ============================================================================

bool CspViewportTransform::fitFromThreeSamples(double step,
                                               double c0x, double c0y,
                                               double c1x, double c1y,
                                               double c2x, double c2y) {
    if (step <= 0.0 || !std::isfinite(c0x) || !std::isfinite(c0y) ||
        !std::isfinite(c1x) || !std::isfinite(c1y) ||
        !std::isfinite(c2x) || !std::isfinite(c2y)) {
        valid = false;
        return false;
    }
    const double a = (c1x - c0x) / step;
    const double b = (c2x - c0x) / step;
    const double c = (c1y - c0y) / step;
    const double d = (c2y - c0y) / step;
    const double det = a * d - b * c;
    if (!std::isfinite(det) || std::abs(det) < 1e-10) {
        valid = false;
        return false;
    }
    m00 = a;   m01 = b;   tx = c0x;
    m10 = c;   m11 = d;   ty = c0y;
    inv00 =  d / det;   inv01 = -b / det;
    inv10 = -c / det;   inv11 =  a / det;
    valid = true;
    return true;
}

bool CspViewportTransform::screenToCanvas(double screenX, double screenY,
                                          double& outCanvasX, double& outCanvasY) const {
    if (!valid) return false;
    const double vx = screenX - static_cast<double>(viewScreenRect.left);
    const double vy = screenY - static_cast<double>(viewScreenRect.top);
    const double cx = m00 * vx + m01 * vy + tx;
    const double cy = m10 * vx + m11 * vy + ty;
    if (!std::isfinite(cx) || !std::isfinite(cy)) return false;
    outCanvasX = cx;
    outCanvasY = cy;
    return true;
}

bool CspViewportTransform::canvasToViewportLocal(double canvasX, double canvasY,
                                                 double& outVx, double& outVy) const {
    if (!valid) return false;
    const double dx = canvasX - tx;
    const double dy = canvasY - ty;
    const double vx = inv00 * dx + inv01 * dy;
    const double vy = inv10 * dx + inv11 * dy;
    if (!std::isfinite(vx) || !std::isfinite(vy)) return false;
    outVx = vx;
    outVy = vy;
    return true;
}

bool CspViewportTransform::canvasToScreen(double canvasX, double canvasY,
                                          double& outScreenX, double& outScreenY) const {
    double vx = 0.0, vy = 0.0;
    if (!canvasToViewportLocal(canvasX, canvasY, vx, vy)) return false;
    outScreenX = static_cast<double>(viewScreenRect.left) + vx;
    outScreenY = static_cast<double>(viewScreenRect.top)  + vy;
    return true;
}

namespace {

bool isPlausibleSharedInfo(uintptr_t obj, uintptr_t ctrl) {
    if (obj <= 0x10000000ULL || ctrl <= 0x10000000ULL || (obj & 7ULL) || (ctrl & 7ULL)) return false;
    if (!CspNativeBridge::isPtrValid(obj, 16) || !CspNativeBridge::isPtrValid(ctrl, 16)) return false;
    __try {
        int32_t strong = *reinterpret_cast<const int32_t*>(ctrl + 8);
        int32_t weak   = *reinterpret_cast<const int32_t*>(ctrl + 12);
        uintptr_t vt   = *reinterpret_cast<const uintptr_t*>(ctrl);
        return strong >= 1 && strong <= 1000000 && weak >= 1 && weak <= 1000000 && vt > 0x10000000ULL;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

bool safeCallGetViewFromDoc(CspDirectRasterBridge::GetViewFromDocFn fn,
                            uintptr_t obj, uintptr_t ctrl,
                            CspDirectRasterBridge::SharedInfo& outView) {
    outView = {};
    if (!fn || !isPlausibleSharedInfo(obj, ctrl)) return false;
    __try {
        CspDirectRasterBridge::SharedInfo arg{
            reinterpret_cast<uint8_t*>(obj), reinterpret_cast<void*>(ctrl)
        };
        InterlockedIncrement(reinterpret_cast<LONG*>(static_cast<uint8_t*>(arg.control) + 8));
        fn(&outView, &arg);
        return outView.object != nullptr && outView.control != nullptr &&
               CspNativeBridge::isPtrValid(reinterpret_cast<uintptr_t>(outView.object), 0xC0);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        outView = {};
        return false;
    }
}

bool safeCallGetViewRect(CspDirectRasterBridge::GetViewRectFn fn, void* viewObj, RECT& outRc) {
    outRc = {};
    if (!fn || !viewObj) return false;
    __try {
        fn(viewObj, &outRc);
        const int w = outRc.right - outRc.left;
        const int h = outRc.bottom - outRc.top;
        return w >= 64 && h >= 64 && w <= 16384 && h <= 16384;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        outRc = {};
        return false;
    }
}

bool safeCallWinToCanvas(CspDirectRasterBridge::WindowPosToCanvasPosFn fn,
                         const CspDirectRasterBridge::SharedInfo& view,
                         double vx, double vy, double& outCx, double& outCy) {
    if (!fn || !view.object || !view.control) return false;
    __try {
        CspDirectRasterBridge::SharedInfo arg = view;
        InterlockedIncrement(reinterpret_cast<LONG*>(static_cast<uint8_t*>(arg.control) + 8));
        double inPt[2]  = { vx, vy };
        double outPt[2] = { 0.0, 0.0 };
        fn(outPt, &arg, inPt);
        if (!std::isfinite(outPt[0]) || !std::isfinite(outPt[1])) return false;
        outCx = outPt[0];
        outCy = outPt[1];
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

bool safeExtractHwndFromWindowImpl(uintptr_t winImpl, HWND& outHwnd) {
    outHwnd = nullptr;
    if (winImpl <= 0x10000000ULL || !CspNativeBridge::isPtrValid(winImpl + 0x20, 8)) return false;
    __try {
        uintptr_t platWin = *reinterpret_cast<const uintptr_t*>(winImpl + 0x20);
        if (platWin <= 0x10000000ULL || !CspNativeBridge::isPtrValid(platWin + 0xD0, 8)) return false;
        HWND h = *reinterpret_cast<HWND const*>(platWin + 0xD0);
        if (!h || !IsWindow(h) || !IsWindowVisible(h)) return false;
        DWORD pid = 0;
        GetWindowThreadProcessId(h, &pid);
        if (pid != GetCurrentProcessId()) return false;
        outHwnd = h;
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        outHwnd = nullptr;
        return false;
    }
}

bool safeReadOwnerWindowHwnd(uintptr_t viewNode, HWND& outHwnd) {
    outHwnd = nullptr;
    if (viewNode <= 0x10000000ULL || !CspNativeBridge::isPtrValid(viewNode, 0x28)) return false;
    __try {
        // Verified from PWView::GetNativeWindow (0x141965660), PWWindow::ClientToScreen (0x141AEC440),
        // and PWWindowImpl::ClientToScreen (0x1419AA930):
        //   viewNode + 0x18 / +0x20 = weak_ptr<PWWindow>
        //   pwWin    + 0x240/+0x248 = weak_ptr<PWWindowImpl>
        //   winImpl  + 0x20         = platformWindow*
        //   platWin  + 0xD0         = Win32 HWND
        uintptr_t pwWin    = *reinterpret_cast<const uintptr_t*>(viewNode + 0x18);
        uintptr_t weakCtrl = *reinterpret_cast<const uintptr_t*>(viewNode + 0x20);
        if (pwWin <= 0x10000000ULL || weakCtrl <= 0x10000000ULL) return false;
        if (!CspNativeBridge::isPtrValid(weakCtrl, 16) || *reinterpret_cast<const int32_t*>(weakCtrl + 8) <= 0) {
            return false;
        }
        // Path A: pwWin -> +0x240/+0x248 (PWWindowImpl weak_ptr) -> +0x20 -> +0xD0 (HWND)
        if (CspNativeBridge::isPtrValid(pwWin + 0x240, 16)) {
            uintptr_t winImpl  = *reinterpret_cast<const uintptr_t*>(pwWin + 0x240);
            uintptr_t implCtrl = *reinterpret_cast<const uintptr_t*>(pwWin + 0x248);
            if (winImpl > 0x10000000ULL && implCtrl > 0x10000000ULL &&
                CspNativeBridge::isPtrValid(implCtrl, 16) &&
                *reinterpret_cast<const int32_t*>(implCtrl + 8) > 0 &&
                safeExtractHwndFromWindowImpl(winImpl, outHwnd)) {
                return true;
            }
        }
        // Path B: direct PWWindowImpl -> +0x20 -> +0xD0 (HWND)
        return safeExtractHwndFromWindowImpl(pwWin, outHwnd);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        outHwnd = nullptr;
        return false;
    }
}

bool safeWalkViewToOwnerHwnd(uintptr_t viewObj, HWND& outHwnd, int& outOffX, int& outOffY, int& outHops) {
    outHwnd = nullptr;
    outOffX = 0;
    outOffY = 0;
    outHops = 0;
    if (viewObj <= 0x10000000ULL) return false;
    __try {
        uintptr_t cur = viewObj;
        int sumX = 0, sumY = 0;
        for (int depth = 0; depth < 24; ++depth) {
            if (!CspNativeBridge::isPtrValid(cur, 0xC0)) break;

            // Check if this PWView directly owns a Win32 PWWindow (+0x18/+0x20)
            HWND h = nullptr;
            if (safeReadOwnerWindowHwnd(cur, h)) {
                outHwnd = h;
                outOffX = sumX;
                outOffY = sumY;
                outHops = depth;
                return true;
            }

            // Otherwise accumulate this PWView's frameRect.left/top (+0xB0) inside its parent PWView (+0x28/+0x30)
            RECT r{};
            std::memcpy(&r, reinterpret_cast<const void*>(cur + 0xB0), sizeof(RECT));
            if (r.right < r.left || r.bottom < r.top ||
                std::abs(r.left) > 32768 || std::abs(r.top) > 32768) {
                break;
            }
            sumX += r.left;
            sumY += r.top;

            uintptr_t parentObj  = *reinterpret_cast<const uintptr_t*>(cur + 0x28);
            uintptr_t parentCtrl = *reinterpret_cast<const uintptr_t*>(cur + 0x30);
            if (parentObj <= 0x10000000ULL || parentCtrl <= 0x10000000ULL || parentObj == cur) {
                break;
            }
            if (!CspNativeBridge::isPtrValid(parentCtrl, 16) ||
                *reinterpret_cast<const int32_t*>(parentCtrl + 8) <= 0) {
                break;
            }
            cur = parentObj;
        }
        return false;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        outHwnd = nullptr;
        return false;
    }
}

struct ChildSizeSearchCtx {
    int   targetW = 0;
    int   targetH = 0;
    POINT cursorPt{};
    bool  hasCursor = false;
    HWND  bestHwnd = nullptr;
    int   bestScore = -1;
};

BOOL CALLBACK enumChildByViewSizeProc(HWND h, LPARAM lp) {
    auto* ctx = reinterpret_cast<ChildSizeSearchCtx*>(lp);
    if (!ctx || !IsWindowVisible(h)) return TRUE;
    RECT cli{};
    if (!GetClientRect(h, &cli)) return TRUE;
    const int cw = cli.right - cli.left;
    const int ch = cli.bottom - cli.top;
    const int dw = std::abs(cw - ctx->targetW);
    const int dh = std::abs(ch - ctx->targetH);
    if (dw <= 4 && dh <= 4) {
        int score = 100 - (dw + dh) * 10;
        if (ctx->hasCursor) {
            RECT wr{};
            if (GetWindowRect(h, &wr) && PtInRect(&wr, ctx->cursorPt)) {
                score += 50;
            }
        }
        if (score > ctx->bestScore) {
            ctx->bestScore = score;
            ctx->bestHwnd  = h;
        }
    }
    return TRUE;
}

HWND findChildHwndMatchingSize(HWND rootParent, int viewW, int viewH) {
    ChildSizeSearchCtx ctx{};
    ctx.targetW = viewW;
    ctx.targetH = viewH;
    ctx.hasCursor = (GetCursorPos(&ctx.cursorPt) != FALSE);
    if (rootParent && IsWindow(rootParent)) {
        EnumChildWindows(rootParent, enumChildByViewSizeProc, reinterpret_cast<LPARAM>(&ctx));
    }
    if (ctx.bestHwnd) return ctx.bestHwnd;

    // Also check floating document top-level windows owned by this CSP process
    struct TopSearchCtx {
        DWORD pid;
        ChildSizeSearchCtx* childCtx;
    } topCtx{ GetCurrentProcessId(), &ctx };
    EnumWindows([](HWND top, LPARAM lp) -> BOOL {
        auto* tc = reinterpret_cast<TopSearchCtx*>(lp);
        if (!IsWindowVisible(top) || IsIconic(top)) return TRUE;
        DWORD pid = 0;
        GetWindowThreadProcessId(top, &pid);
        if (pid != tc->pid) return TRUE;
        enumChildByViewSizeProc(top, reinterpret_cast<LPARAM>(tc->childCtx));
        EnumChildWindows(top, enumChildByViewSizeProc, reinterpret_cast<LPARAM>(tc->childCtx));
        return TRUE;
    }, reinterpret_cast<LPARAM>(&topCtx));
    return ctx.bestHwnd;
}

bool resolveViewScreenRect(uintptr_t viewObj, int viewW, int viewH, HWND cspMainHwnd,
                           RECT& outScreenRect, const char*& outMethodTag) {
    outScreenRect = {};
    outMethodTag  = "none";

    // Path 1: Walk PWView parent chain (+0x28/+0x30) accumulating frameRect.left/top (+0xB0)
    //         until reaching the owning PWWindow (+0x18/+0x20) -> platformWin (+0x20) -> Win32 HWND (+0xD0)!
    HWND ownerHwnd = nullptr;
    int offX = 0, offY = 0, hops = 0;
    if (safeWalkViewToOwnerHwnd(viewObj, ownerHwnd, offX, offY, hops)) {
        RECT cli{};
        POINT winTl{ 0, 0 };
        if (GetClientRect(ownerHwnd, &cli) && ClientToScreen(ownerHwnd, &winTl)) {
            const int cw = cli.right - cli.left;
            const int ch = cli.bottom - cli.top;
            if (hops == 0 && std::abs(cw - viewW) <= 4 && std::abs(ch - viewH) <= 4) {
                outScreenRect = { winTl.x, winTl.y, winTl.x + viewW, winTl.y + viewH };
                outMethodTag  = "direct_hwnd";
                return true;
            }
            if (offX >= -32 && offY >= -32 && offX + viewW <= cw + 32 && offY + viewH <= ch + 32) {
                outScreenRect = {
                    winTl.x + offX, winTl.y + offY,
                    winTl.x + offX + viewW, winTl.y + offY + viewH
                };
                outMethodTag = "pwview_walk";
                return true;
            }
        }
    }

    // Path 2: Pure Win32 EnumChildWindows exact size match (version-independent fallback)
    if (HWND child = findChildHwndMatchingSize(cspMainHwnd, viewW, viewH)) {
        POINT tl{ 0, 0 };
        if (ClientToScreen(child, &tl)) {
            outScreenRect = { tl.x, tl.y, tl.x + viewW, tl.y + viewH };
            outMethodTag  = "enum_hwnd";
            return true;
        }
    }

    return false;
}

bool safeCallGetControllerForItem(CspDirectRasterBridge::GetControllerForItemFn fn,
                                  uintptr_t app, uintptr_t itemObj, uintptr_t itemCtrl,
                                  CspDirectRasterBridge::SharedInfo& outUrCtrl) {
    outUrCtrl = {};
    if (!fn || app <= 0x10000000ULL || !isPlausibleSharedInfo(itemObj, itemCtrl)) return false;
    __try {
        CspDirectRasterBridge::SharedInfo itemArg{
            reinterpret_cast<uint8_t*>(itemObj), reinterpret_cast<void*>(itemCtrl)
        };
        InterlockedIncrement(reinterpret_cast<LONG*>(static_cast<uint8_t*>(itemArg.control) + 8));
        fn(reinterpret_cast<void*>(app), &outUrCtrl, &itemArg);
        return outUrCtrl.object != nullptr && outUrCtrl.control != nullptr &&
               CspNativeBridge::isPtrValid(reinterpret_cast<uintptr_t>(outUrCtrl.object), 0x60);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        outUrCtrl = {};
        return false;
    }
}

bool tryExtractCanvasViewFromController(CspDirectRasterBridge::GetViewFromDocFn getViewFn,
                                        uintptr_t urCtrlObj,
                                        CspDirectRasterBridge::SharedInfo& outView,
                                        int& outScrollOff) {
    outView = {};
    outScrollOff = -1;
    if (urCtrlObj <= 0x10000000ULL || !CspNativeBridge::isPtrValid(urCtrlObj, 0x50)) return false;

    // Fast path: PWViewController::scrollView_ is at +0x38/+0x40 (verified from 0x1419D5CE0!)
    uintptr_t svObj = 0, svCtrl = 0;
    if (safeReadPair(urCtrlObj + 0x38, svObj, svCtrl) &&
        safeCallGetViewFromDoc(getViewFn, svObj, svCtrl, outView)) {
        outScrollOff = 0x38;
        return true;
    }

    // Fallback scan inside URCanvasController (+0x00..+0x280, step 8)
    for (int off = 0x00; off <= 0x280; off += 8) {
        if (off == 0x38) continue;
        if (!CspNativeBridge::isPtrValid(urCtrlObj + off, 16)) break;
        if (safeReadPair(urCtrlObj + off, svObj, svCtrl) &&
            safeCallGetViewFromDoc(getViewFn, svObj, svCtrl, outView)) {
            outScrollOff = off;
            return true;
        }
    }
    return false;
}

} // namespace

void CspDirectRasterBridge::initViewportBridge(GetViewFromDocFn getViewFromDoc,
                                               GetViewRectFn getViewRect,
                                               WindowPosToCanvasPosFn winToCanvas,
                                               GetControllerForItemFn getControllerForItem,
                                               uint32_t activeItemOffset) {
    getViewFromDoc_       = getViewFromDoc;
    getViewRect_          = getViewRect;
    winToCanvas_          = winToCanvas;
    getControllerForItem_ = getControllerForItem;
    activeItemOffset_     = (activeItemOffset != 0) ? activeItemOffset : 0x318u;
    const bool ok = (getViewFromDoc_ != nullptr && getViewRect_ != nullptr && winToCanvas_ != nullptr);
    viewportPtrsReady_.store(ok, std::memory_order_release);
    if (ok) {
        writeDirectLog("Hook-free Viewport Transform Bridge READY (GetViewFromDoc + GetViewRect + WindowPosToCanvasPos)!");
    }
}

bool CspDirectRasterBridge::refreshViewportTransformOnMainThread(HWND cspMainHwnd) {
    if (!isViewportBridgeReady() || !controllerRoot_ ||
        !CspNativeBridge::isPtrValid(reinterpret_cast<uintptr_t>(controllerRoot_), 8)) {
        return false;
    }

    uintptr_t app = 0, dummy = 0;
    if (!safeReadPair(reinterpret_cast<uintptr_t>(controllerRoot_), app, dummy) || app <= 0x10000000ULL) {
        return false;
    }

    int diagCtrlsFound = 0;
    int diagViewsFound = 0;
    int diagRectsOk    = 0;
    int diagScreensOk  = 0;
    int diagLastViewW  = 0;
    int diagLastViewH  = 0;

    auto evaluateCanvasView = [&](SharedInfo& view, CspViewportTransform& outTr, const char*& outTag) -> bool {
        ++diagViewsFound;
        RECT localRc{};
        bool ok = false;
        if (safeCallGetViewRect(getViewRect_, view.object, localRc)) {
            ++diagRectsOk;
            const int viewW = localRc.right - localRc.left;
            const int viewH = localRc.bottom - localRc.top;
            diagLastViewW = viewW;
            diagLastViewH = viewH;
            RECT screenRc{};
            if (resolveViewScreenRect(reinterpret_cast<uintptr_t>(view.object), viewW, viewH,
                                      cspMainHwnd, screenRc, outTag)) {
                ++diagScreensOk;
                const double step = std::min(100.0, std::max(10.0, static_cast<double>(std::min(viewW, viewH)) * 0.25));
                double c0x = 0, c0y = 0, c1x = 0, c1y = 0, c2x = 0, c2y = 0;
                if (safeCallWinToCanvas(winToCanvas_, view, 0.0, 0.0, c0x, c0y) &&
                    safeCallWinToCanvas(winToCanvas_, view, step, 0.0, c1x, c1y) &&
                    safeCallWinToCanvas(winToCanvas_, view, 0.0, step, c2x, c2y)) {
                    CspViewportTransform tr{};
                    tr.viewScreenRect = screenRc;
                    tr.viewW          = viewW;
                    tr.viewH          = viewH;
                    tr.updatedTick    = GetTickCount64();
                    if (tr.fitFromThreeSamples(step, c0x, c0y, c1x, c1y, c2x, c2y)) {
                        outTr = tr;
                        ok = true;
                    }
                }
            }
        }
        return ok;
    };

    CspViewportTransform result{};
    const char* methodTag = "none";
    const char* pathTag   = "none";
    int usedScrollOff     = -1;

    // *controllerRoot_ points to the PWKeyboardDispatcher subobject inside PWShelfT<PWCanvasModel>
    // (at PWShelfT + 0x148 on CSP 5.0, since activeCanvasItem is at PWShelfT + 0x318 and app + 0x1D0!).
    void* activeDocObj = nullptr;
    void* activeDocCtrl = nullptr;
    const bool hasActiveDoc = resolveActiveDocController(activeDocObj, activeDocCtrl);
    const uintptr_t activeItemObj  = reinterpret_cast<uintptr_t>(activeDocObj);
    const uintptr_t activeItemCtrl = reinterpret_cast<uintptr_t>(activeDocCtrl);

    const uint32_t docOff = (learnedDocCtrlOffset_.load(std::memory_order_acquire) >= 0)
        ? static_cast<uint32_t>(learnedDocCtrlOffset_.load(std::memory_order_acquire))
        : 0x1D0u;
    const uintptr_t shelfDelta = (activeItemOffset_ >= docOff)
        ? static_cast<uintptr_t>(activeItemOffset_ - docOff)
        : 0x148ULL;
    const uintptr_t shelf = (app > shelfDelta + 0x10000000ULL) ? (app - shelfDelta) : 0ULL;

    // Primary path: PWShelfT<PWCanvasModel>::GetControllerForItem(shelf, &urCtrl, &activeCanvasItem)
    //   -> URCanvasController (+0x38) -> PWScrollView -> GetViewFromScrollView -> PWCanvasView!
    if (getControllerForItem_ && hasActiveDoc && shelf != 0 &&
        CspNativeBridge::isPtrValid(shelf, activeItemOffset_ + 16)) {
        SharedInfo urCtrl{};
        if (safeCallGetControllerForItem(getControllerForItem_, shelf, activeItemObj, activeItemCtrl, urCtrl)) {
            ++diagCtrlsFound;
            SharedInfo view{};
            if (tryExtractCanvasViewFromController(getViewFromDoc_,
                                                   reinterpret_cast<uintptr_t>(urCtrl.object),
                                                   view, usedScrollOff)) {
                if (evaluateCanvasView(view, result, methodTag)) {
                    pathTag = "shelf_active_ctrl";
                }
                Release(view);
            }
            Release(urCtrl);
        }
    }

    auto tryWalkControllerListAt = [&](uintptr_t listHeadAddr, const char* tagName) -> bool {
        if (listHeadAddr <= 0x10000000ULL || !CspNativeBridge::isPtrValid(listHeadAddr, 16)) return false;
        uintptr_t sentinel = 0, listSize = 0;
        if (!safeReadPair(listHeadAddr, sentinel, listSize)) return false;
        if (listSize == 0 || listSize > 64 || sentinel <= 0x10000000ULL || (sentinel & 7ULL) != 0) return false;
        if (!CspNativeBridge::isPtrValid(sentinel, 16)) return false;

        uintptr_t firstNode = 0, lastNode = 0;
        if (!safeReadPair(sentinel, firstNode, lastNode)) return false;
        if (firstNode <= 0x10000000ULL || firstNode == sentinel || (firstNode & 7ULL) != 0) return false;
        if (!CspNativeBridge::isPtrValid(firstNode, 32)) return false;
        uintptr_t firstNext = 0, firstPrev = 0;
        if (!safeReadPair(firstNode, firstNext, firstPrev) || firstPrev != sentinel) return false;

        // Collect all plausible controller objects from this MSVC std::list<shared_ptr<URCanvasController>>
        std::vector<uintptr_t> ctrlObjs;
        ctrlObjs.reserve(static_cast<size_t>(std::min<uint64_t>(listSize, 32)));
        uintptr_t node = firstNode;
        const int maxHops = static_cast<int>(std::min<uint64_t>(listSize, 32));
        for (int hops = 0; hops < maxHops && node > 0x10000000ULL && node != sentinel; ++hops) {
            if (!CspNativeBridge::isPtrValid(node, 32)) break;
            uintptr_t urObj = 0, urCtrl = 0;
            if (safeReadPair(node + 0x10, urObj, urCtrl) && isPlausibleSharedInfo(urObj, urCtrl)) {
                ctrlObjs.push_back(urObj);
            }
            uintptr_t nextNode = 0, dummyPrev = 0;
            if (!safeReadPair(node, nextNode, dummyPrev)) break;
            node = nextNode;
        }
        if (ctrlObjs.empty()) return false;

        // If multiple tabs are open, prioritize the controller referencing the active document!
        if (ctrlObjs.size() > 1 && activeItemObj != 0) {
            for (size_t i = 0; i < ctrlObjs.size(); ++i) {
                if (safeCheckPointerAtOffsetRange(ctrlObjs[i], 0x240, activeItemObj)) {
                    if (i != 0) std::swap(ctrlObjs[0], ctrlObjs[i]);
                    break;
                }
            }
        }

        for (uintptr_t urObj : ctrlObjs) {
            ++diagCtrlsFound;
            SharedInfo view{};
            if (tryExtractCanvasViewFromController(getViewFromDoc_, urObj, view, usedScrollOff)) {
                const bool ok = evaluateCanvasView(view, result, methodTag);
                Release(view);
                if (ok) {
                    pathTag = tagName;
                    return true;
                }
            }
        }
        return false;
    };

    // Fallback 1: Cached dynamically learned controller-list offset inside app (O(1) on UDM 3.x / shifted builds!)
    int usedListOff = -1;
    const int cachedListOff = learnedCtrlListOffset_.load(std::memory_order_acquire);
    if (!result.valid && cachedListOff >= 0) {
        if (tryWalkControllerListAt(app + static_cast<uintptr_t>(cachedListOff), "app_list_cached")) {
            usedListOff = cachedListOff;
        }
    }

    // Fallback 2: Classic CSP 5.0 PWShelfT controller list at shelf + 0x7F8
    if (!result.valid && diagCtrlsFound == 0 && shelf != 0) {
        if (tryWalkControllerListAt(shelf + 0x7F8, "shelf_list_walk")) {
            if (shelf + 0x7F8 >= app && (shelf + 0x7F8 - app) <= 0x1000ULL) {
                usedListOff = static_cast<int>(shelf + 0x7F8 - app);
                learnedCtrlListOffset_.store(usedListOff, std::memory_order_release);
            }
        }
    }

    // Fallback 3: Version-independent scan of PWShelfT/app (+0x08..+0x1000) for std::list<shared_ptr<URCanvasController>>
    // Handles UDM 3.0.7.0 and other builds where GetCtrl AOB is 0x0 and PWShelfT layout differs from CSP 5.0!
    if (!result.valid) {
        for (int off = 0x08; off <= 0x1000; off += 8) {
            if (off == cachedListOff) continue;
            if (!CspNativeBridge::isPtrValid(app + static_cast<uintptr_t>(off), 16)) break;
            if (tryWalkControllerListAt(app + static_cast<uintptr_t>(off), "app_list_scan")) {
                usedListOff = off;
                learnedCtrlListOffset_.store(off, std::memory_order_release);
                break;
            }
        }
    }

    if (!result.valid) {
        static std::atomic<bool> failLogged{false};
        if (!failLogged.exchange(true, std::memory_order_acq_rel)) {
            std::ostringstream oss;
            oss << "ViewportTransform probe did not resolve yet: ctrls=" << diagCtrlsFound
                << " views=" << diagViewsFound
                << " rects=" << diagRectsOk
                << " screens=" << diagScreensOk
                << " lastView=" << diagLastViewW << "x" << diagLastViewH;
            writeDirectLog(oss.str());
        }
        return false;
    }

    {
        std::lock_guard<std::mutex> lock(viewportMutex_);
        latestViewport_ = result;
    }

    if (!viewportFirstLogged_.exchange(true, std::memory_order_acq_rel)) {
        const double pxPerWin = std::hypot(result.m00, result.m10);
        const double zoomPct  = (pxPerWin > 1e-6) ? (100.0 / pxPerWin) : 0.0;
        std::ostringstream oss;
        oss << "ViewportTransform LIVE! path=" << pathTag;
        if (usedListOff >= 0) {
            oss << " listOff=+0x" << std::hex << usedListOff << std::dec;
        }
        oss << " scrollOff=+0x" << std::hex << usedScrollOff << std::dec
            << " method=" << methodTag
            << " view=" << result.viewW << "x" << result.viewH
            << " screen=(" << result.viewScreenRect.left << "," << result.viewScreenRect.top
            << "," << result.viewScreenRect.right << "," << result.viewScreenRect.bottom << ")"
            << " zoom=" << static_cast<int>(std::lround(zoomPct)) << "%"
            << " originCanvas=(" << static_cast<int>(std::lround(result.tx))
            << "," << static_cast<int>(std::lround(result.ty)) << ")";
        writeDirectLog(oss.str());
    }
    return true;
}

bool CspDirectRasterBridge::getLatestViewportTransform(CspViewportTransform& out) const {
    std::lock_guard<std::mutex> lock(viewportMutex_);
    if (!latestViewport_.valid) return false;
    out = latestViewport_;
    return true;
}

} // namespace cspdp
