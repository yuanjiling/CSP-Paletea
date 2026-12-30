#pragma once

// Route B: Direct Native CSP Raster Layer Read/Write Bridge (Zero Adjustment Layer, Zero F12!).
// Dynamically bridges CSP's internal LayerObject offscreen buffer directly into CSP's official
// TriglavPlugInOffscreenService (getBitmapProc / setBitmapProc / getExtentRectProc) + NotifyChange!
//
// Multi-version safe:
//   - Wrapper vtable is learned dynamically via official offscreenService->createPlaneProc()
//   - Layer -> Offscreen offset (+0x88 on CSP 5.0.0) is learned dynamically by probing getWidth/getHeight
//   - NotifyChange / GetLayer / ControllerRoot come from CustomAdjustmentLayer::Locate()

#ifndef _WINDOWS
#define _WINDOWS
#endif
#include "TriglavPlugInSDK/TriglavPlugInSDK.h"

#include <windows.h>
#include <atomic>
#include <cstdint>
#include <functional>
#include <mutex>
#include <string>
#include <vector>

namespace cspdp {

// Exact real-time 2D affine viewport transform between Windows screen coordinates
// and CSP canvas pixel coordinates (accurately tracks zoom, pan, rotation, flip & rulers!).
struct CspViewportTransform {
    bool   valid = false;
    RECT   viewScreenRect{};  // Exact screen rect of CSP's canvas viewport widget
    int    viewW = 0;
    int    viewH = 0;

    // Viewport-local (vx = sx - viewScreenRect.left, vy = sy - viewScreenRect.top) -> Canvas (cx, cy)
    double m00 = 1.0, m01 = 0.0, tx = 0.0;
    double m10 = 0.0, m11 = 1.0, ty = 0.0;

    // Exact inverse: Canvas (cx, cy) -> Viewport-local (vx, vy)
    double inv00 = 1.0, inv01 = 0.0;
    double inv10 = 0.0, inv11 = 1.0;

    uint64_t updatedTick = 0;

    bool fitFromThreeSamples(double step,
                             double c0x, double c0y,
                             double c1x, double c1y,
                             double c2x, double c2y);

    bool screenToCanvas(double screenX, double screenY, double& outCanvasX, double& outCanvasY) const;
    bool canvasToViewportLocal(double canvasX, double canvasY, double& outVx, double& outVy) const;
    bool canvasToScreen(double canvasX, double canvasY, double& outScreenX, double& outScreenY) const;
};

class CspDirectRasterBridge {
public:
    static CspDirectRasterBridge& instance();

    struct SharedInfo {
        uint8_t* object  = nullptr;
        void*    control = nullptr;
    };

    using GetLayerFn             = SharedInfo*(*)(void*, SharedInfo*);
    using NotifyChangeFn         = void(*)(SharedInfo*, SharedInfo*);
    using MenuResizeLabelFn      = wchar_t*(*)(void*, int);
    using GetViewFromDocFn       = SharedInfo*(*)(SharedInfo*, SharedInfo*);
    using GetViewRectFn          = void(*)(void*, RECT*);
    using WindowPosToCanvasPosFn = double*(*)(double*, SharedInfo*, double*);
    using GetControllerForItemFn = SharedInfo*(*)(void*, SharedInfo*, SharedInfo*);

    // Called from TriglavPluginCall (ModuleInitialize / FilterInitialize / FilterRun)
    void initServices(const TriglavPlugInOffscreenService* offSvc,
                      const TriglavPlugInBitmapService*    bmpSvc);

    // Called from CspLiveRenderLayer::initializeInCurrentProcess()
    void initCspPointers(const void* controllerRoot,
                         GetLayerFn getLayer,
                         NotifyChangeFn notifyChange);

    // Called from CspLiveRenderLayer::initializeInCurrentProcess() via LocateNativeMenu()
    void initLayerNaming(MenuResizeLabelFn resizeLabel,
                         uint32_t layerNameOffset,
                         const void* layerNameVtable);

    // Called from CspLiveRenderLayer::initializeInCurrentProcess() with CustomAdjustment_SubmitUndo
    // Temporarily (~1ms on CSP main thread) suppresses SubmitUndo when creating a teammate's native CSP layer
    // so teammates' layer creations NEVER pollute the local user's Ctrl+Z Undo or Ctrl+Y Redo stack!
    void initUndoSuppressor(void* submitUndoAddr);
    void runWithoutCspUndoOnMainThread(const std::function<void()>& fn, int* outIntercepted = nullptr);

    // Event-driven CSP commit observer (read-only hook on SubmitUndo while connected to a room):
    // Fires immediately AFTER CSP commits a stroke, liquify, fill, transform, or layer op (0ms wait!).
    // Gracefully returns false if SubmitUndo wasn't located on this CSP build (timer fallback takes over).
    bool startCommitObserver(std::function<void()> onCommit);
    void stopCommitObserver();
    bool isCommitObserverActive() const;
    uint64_t commitCount() const;

    bool isReady() const {
        return servicesReady_.load() && cspPtrsReady_.load() && wrapperVtable_.load() != 0;
    }

    // Testing helper: allows unit tests to verify empty-layer extent & read fallback with mock Triglav services
    bool isServicesReadyForTest() const { return servicesReady_.load() && wrapperVtable_.load() != 0; }
    void setLayerOffscreenOffsetForTest(int offset) { layerOffscreenOffset_.store(offset, std::memory_order_relaxed); }
    void setWrapperVtableForTest(uintptr_t vt) { wrapperVtable_.store(vt, std::memory_order_relaxed); }
    void resetLearnedOffsetsForTest() {
        layerOffscreenOffset_.store(-1, std::memory_order_relaxed);
        layerMaskOffset_.store(-1, std::memory_order_relaxed);
        learnedDocCtrlOffset_.store(-1, std::memory_order_relaxed);
        learnedCtrlListOffset_.store(-1, std::memory_order_relaxed);
        viewportFirstLogged_.store(false, std::memory_order_relaxed);
    }
    void setCspPtrsReadyForTest(bool ready) { cspPtrsReady_.store(ready, std::memory_order_relaxed); }

    // Returns true if layerObj is a genuine writable native CSP raster layer of (canvasW x canvasH)
    // (automatically excludes Paper layers, Adjustment layers, Folders, Vector layers, etc.)
    bool isWritableRasterLayer(uintptr_t layerObj, uint16_t canvasW, uint16_t canvasH);

    // Reads the tight non-empty bounding box of a native CSP raster layer (must run on CSP main thread).
    // Returns true with (0,0,0,0) when the layer is a valid raster offscreen that is currently completely empty.
    bool getNativeLayerExtentRect(uintptr_t layerObj, uint16_t canvasW, uint16_t canvasH,
                                  int& outLeft, int& outTop, int& outRight, int& outBottom);

    // Reads RGBA8 pixels (straight alpha, true transparent channel!) directly from a native CSP raster layer.
    // When allowEmptyZeroFallback is true and the layer is a valid offscreen whose bitmap read reports empty/no-blocks
    // (without SEH fault), returns zero-filled transparent RGBA so native undo-to-empty clears reliably.
    bool readNativeLayerRectRGBA(uintptr_t layerObj, uint16_t canvasW, uint16_t canvasH,
                                 int x, int y, int w, int h, std::vector<uint8_t>& outRGBA,
                                 bool allowEmptyZeroFallback = false);

    // Writes RGBA8 pixels directly into a native CSP raster layer and optionally triggers live CSP redraw via NotifyChange!
    bool writeNativeLayerRectRGBA(uintptr_t layerObj, uintptr_t layerCtrl,
                                  uint16_t canvasW, uint16_t canvasH,
                                  int x, int y, int w, int h, const uint8_t* rgba,
                                  bool notify = true,
                                  bool assumeAliveOnMainThread = false);

    // Notify CSP that a specific native raster layer was modified
    bool notifyLayerChangedOnMainThread(uintptr_t layerObj, uintptr_t layerCtrl,
                                        bool assumeAliveOnMainThread = false);

    // Toggle a native CSP layer's visibility flag (+0x170 bit 0) and trigger NotifyChange
    bool setNativeLayerVisibleOnMainThread(uintptr_t layerObj, uintptr_t layerCtrl, bool visible);
    bool getNativeLayerVisible(uintptr_t layerObj) const;

    // Read / write a native CSP layer's opacity (+0x1A0: 0..256 in CSP <-> 0..255 in room)
    uint8_t getNativeLayerOpacity(uintptr_t layerObj) const;
    bool setNativeLayerOpacityOnMainThread(uintptr_t layerObj, uintptr_t layerCtrl, uint8_t opacity);

    // Read / write a native CSP layer's blend mode (+0x1A4: 0=Normal, 2=Multiply, 8=Screen, etc.)
    uint8_t getNativeLayerBlendMode(uintptr_t layerObj) const;
    bool setNativeLayerBlendModeOnMainThread(uintptr_t layerObj, uintptr_t layerCtrl, uint8_t blendMode);

    // Read / write Clipping Mask (+0x178 bit 0), Layer Lock (+0x174 bit 0), and Layer Mask Visibility (+0x170 bit 1)
    bool getNativeLayerClippingMask(uintptr_t layerObj) const;
    bool setNativeLayerClippingMaskOnMainThread(uintptr_t layerObj, uintptr_t layerCtrl, bool enabled);
    bool getNativeLayerLocked(uintptr_t layerObj) const;
    bool setNativeLayerLockedOnMainThread(uintptr_t layerObj, uintptr_t layerCtrl, bool locked);
    bool getNativeLayerMaskVisible(uintptr_t layerObj) const;
    bool setNativeLayerMaskVisibleOnMainThread(uintptr_t layerObj, uintptr_t layerCtrl, bool visible);

    // Called from CspLiveRenderLayer::initializeInCurrentProcess() with hook-free viewport AOB addresses
    void initViewportBridge(GetViewFromDocFn getViewFromDoc,
                            GetViewRectFn getViewRect,
                            WindowPosToCanvasPosFn winToCanvas,
                            GetControllerForItemFn getControllerForItem = nullptr,
                            uint32_t activeItemOffset = 0x318);

    bool isViewportBridgeReady() const {
        return viewportPtrsReady_.load(std::memory_order_acquire) && cspPtrsReady_.load(std::memory_order_acquire);
    }

    // Must be called on CSP's main UI thread (e.g. via CspProcessBridge::runOnCspMainThread).
    // Queries active CanvasView's exact viewport screen rect and 2D affine transform (zoom/pan/rotation/flip).
    bool refreshViewportTransformOnMainThread(HWND cspMainHwnd);

    // Thread-safe fast read of the latest cached CSP viewport transform for cursor sender & overlay.
    bool getLatestViewportTransform(CspViewportTransform& out) const;

    // Rename a native CSP raster layer directly inside CSP's native Layer Palette!
    bool setNativeLayerNameOnMainThread(uintptr_t layerObj, uintptr_t layerCtrl, const std::wstring& newName);

private:
    CspDirectRasterBridge() = default;

    struct alignas(8) TriglavOffscreenWrapper {
        // Real CSP/UDM TriglavOffscreenWrapper is 0x98 bytes (19 qwords, with internal shared_ptrs at +0x70..+0x8F).
        // Zero-pad generously to 192 bytes so CSP never reads uninitialized stack past +0x60.
        uint64_t q[24]{};
    };

    bool resolveLayerOffscreen(uintptr_t layerObj, uint16_t canvasW, uint16_t canvasH,
                               uintptr_t& outOffPtr, uintptr_t& outOffCtrl,
                               bool assumeAliveOnMainThread = false);
    bool resolveLayerMaskOffscreen(uintptr_t layerObj, uint16_t canvasW, uint16_t canvasH,
                                   uintptr_t mainOffPtr, uintptr_t& outMaskPtr, uintptr_t& outMaskCtrl);
    void buildWrapper(TriglavOffscreenWrapper& wrap, uintptr_t offPtr, uintptr_t offCtrl, bool writable) const;
    bool resolveActiveDocController(void*& outObj, void*& outCtrl);

    static void Retain(const SharedInfo& ref);
    static void Release(const SharedInfo& ref);

    std::mutex svcMutex_;
    TriglavPlugInOffscreenService offSvc_{};
    TriglavPlugInBitmapService    bmpSvc_{};
    std::atomic<bool>             servicesReady_{false};
    std::atomic<uintptr_t>        wrapperVtable_{0};
    std::atomic<int>              layerOffscreenOffset_{-1};
    std::atomic<int>              layerMaskOffset_{-1};
    std::atomic<int>              learnedDocCtrlOffset_{-1};
    std::atomic<int>              learnedCtrlListOffset_{-1};

    const void*                   controllerRoot_  = nullptr;
    GetLayerFn                    getLayer_        = nullptr;
    NotifyChangeFn                notifyChange_    = nullptr;
    std::atomic<bool>             cspPtrsReady_{false};

    MenuResizeLabelFn             menuResizeLabel_ = nullptr;
    uint32_t                      layerNameOffset_ = 0;
    const void*                   layerNameVtable_ = nullptr;
    void*                         submitUndoAddr_  = nullptr;

    GetViewFromDocFn              getViewFromDoc_       = nullptr;
    GetViewRectFn                 getViewRect_          = nullptr;
    WindowPosToCanvasPosFn        winToCanvas_          = nullptr;
    GetControllerForItemFn        getControllerForItem_ = nullptr;
    uint32_t                      activeItemOffset_     = 0x318;
    std::atomic<bool>             viewportPtrsReady_{false};
    std::atomic<int>              learnedViewSourceSlot_{-1};
    std::atomic<bool>             viewportFirstLogged_{false};
    mutable std::mutex            viewportMutex_;
    CspViewportTransform          latestViewport_{};
};

} // namespace cspdp
