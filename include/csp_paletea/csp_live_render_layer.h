#pragma once

// Multi-version CSP 2.x/3.x/4.x/5.x Runtime Bootstrap for CSP-Paletea.
// Locates CSP's native command tokens, ControllerRoot, GetLayer, NotifyChange,
// SubmitUndo, LayerName allocator, hook-free Viewport Transform functions, and
// O(1) SelectThisLayer_Func via PE AOB scan (with clean on-disk fallback for CSPMOD compat).

#include "csp_paletea/csp_native_bridge.h"

#include <windows.h>
#include <atomic>
#include <cstdint>
#include <string>

namespace cspdp {

struct CspBootstrapResult {
    // Core 6 RVAs required for direct raster sync, undo suppression, and command dispatch
    uint32_t controllerRootRva   = 0;
    uint32_t commandLookupRva    = 0;
    uint32_t commandDispatchRva  = 0;
    uint32_t getLayerRva         = 0;
    uint32_t submitUndoRva       = 0;
    uint32_t notifyChangeRva     = 0;

    // Dynamic command tokens
    uint32_t rasterNewTokenRva     = 0;
    uint32_t folderNewTokenRva     = 0;
    uint32_t layerDeleteTokenRva   = 0;
    uint32_t layerMoveUpTokenRva   = 0;
    uint32_t layerMoveDnTokenRva   = 0;
    uint32_t layerSelectUpTokenRva = 0;
    uint32_t layerSelectDnTokenRva = 0;

    // Native layer naming
    uint32_t menuResizeLabelRva  = 0;
    uint32_t layerNameOffset     = 0;
    uint32_t layerNameVtableRva  = 0;

    // Dynamic LayerObject struct layout offsets (auto-adapts to CSP <=5.0 vs 5.2.1+)
    NativeLayerLayoutOffsets layerLayout{};
    bool layerLayoutLearned = false;

    // Hook-free Viewport Transform Bridge
    uint32_t getViewFromDocRva   = 0;
    uint32_t getViewRectRva      = 0;
    uint32_t winToCanvasRva      = 0;
    uint32_t getCtrlForItemRva   = 0;
    uint32_t activeItemOffset    = 0x318;

    // O(1) native SelectThisLayer_Func & direct DeleteLayer_Func (bypasses UI focus/command router)
    uint32_t selectLayerFuncRva  = 0;
    uint32_t deleteLayerFuncRva  = 0;

    bool hasCore() const {
        return controllerRootRva && commandLookupRva && commandDispatchRva &&
               getLayerRva && notifyChangeRva;
    }
};

class CspLiveRenderLayer {
public:
    static CspLiveRenderLayer& instance();

    // Pure PE image scanner (used both in-process and by offline verification tools)
    static bool scanPeImage(const uint8_t* scanBase, uint32_t scanSize,
                            uint32_t textRva, uint32_t textSize,
                            uint32_t unwindRva, uint32_t unwindSize,
                            CspBootstrapResult& out, std::string& outLog);

    // Scans current host PE (.text + .pdata) to bootstrap CspDirectRasterBridge & CspNativeBridge.
    bool initializeInCurrentProcess();
    void shutdown();

    bool isSupported() const { return supported_.load(std::memory_order_acquire); }

private:
    CspLiveRenderLayer() = default;
    ~CspLiveRenderLayer() { shutdown(); }

    std::atomic<bool> supported_{false};
};

} // namespace cspdp
