#pragma once

// Zero-Spinner, 60fps Native CSP Canvas Synchronization Layer.
// Powered by MMmmmoko's multi-version CustomAdjustmentLayer::Locate() +
// CSP's internal RenderRows & NotifyChange pipeline:
//   - Automatically locates RenderRows / NotifyChange / Factory on CSP 2.x/3.x/4.x/5.x
//   - Captures YOUR 100% real CSP brush/eraser/liquify/filter pixels directly from RenderRow
//     and pushes dirty 64x64 tiles to teammates with ZERO F12 and ZERO loading spinner!
//   - Composites TEAMMATES' live pixels directly into CSP's native canvas at 1:1 coordinates
//     (automatically following CSP zoom, pan, and rotation!) via NotifyChange!

#include "csp_paletea/canvas_engine.h"
#include <windows.h>
#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

namespace cspdp {

class CspLiveRenderLayer {
public:
    static CspLiveRenderLayer& instance();

    // Scans current host PE (.text + .pdata) to locate CSP's live render pipeline.
    // Returns true if supported on this CSP version; false = gracefully fall back to F12.
    bool initializeInCurrentProcess();
    void shutdown();

    bool isSupported() const { return supported_.load(); }
    bool hasActiveCollabLayer() const { return hasLayer_.load(); }

    // Creates the live collaborative render layer inside CSP (MUST be called on CSP main thread!)
    bool createCollabLayerOnMainThread(uint16_t canvasW, uint16_t canvasH);

    // Updates the remote teammates' composited RGBA buffer and triggers zero-spinner CSP redraw!
    void updateRemoteFrame(uint16_t w, uint16_t h, std::vector<uint8_t> remoteRGBA);

    // Flushes any dirty local CSP tiles captured by RenderRow since the last call
    std::vector<TilePatchCmd> flushDirtyLocalTiles(uint32_t targetLayerId);

    // Clears active collab layer state (when disconnecting from room)
    void resetSession();

private:
    CspLiveRenderLayer() = default;
    ~CspLiveRenderLayer() { shutdown(); }

    struct SharedInfo {
        uint8_t* object  = nullptr;
        void*    control = nullptr;
    };

    struct RemoteFrame {
        uint16_t width  = 0;
        uint16_t height = 0;
        std::vector<uint8_t> rgba; // Straight RGBA8 of remote teammates' layers
    };

    static void Retain(const SharedInfo& ref);
    static void Release(const SharedInfo& ref);

    static int  CollabRender(const void*, uint8_t* info, void* destination, const void* region, void* source);
    static void CollabRenderRow(const void* closure, const void* layoutPtr, uint8_t* destination,
                                const void* destAux, const uint8_t* source, const uint8_t* alpha);

    void triggerNotifyChangeOnMainThread();

    std::atomic<bool> supported_{false};
    std::atomic<bool> hasLayer_{false};

    using LookupFn          = uint32_t(*)(const void*);
    using DispatchFn        = int(*)(uint32_t);
    using SetRenderFn       = void(*)(void*, const void*);
    using RenderRowsFn      = int(*)(void*, const void*, void*, void*);
    using GetFormatFn       = int(*)(const void*);
    using GetLayerFn        = SharedInfo*(*)(void*, SharedInfo*);
    using GetLayerPropFn    = void(*)(void*, int, SharedInfo*);
    using NotifyChangeFn    = void(*)(SharedInfo*, SharedInfo*);

    const void*    commandToken_     = nullptr;
    LookupFn       lookupCommand_    = nullptr;
    DispatchFn     dispatchCommand_  = nullptr;
    SetRenderFn    setRender_        = nullptr;
    RenderRowsFn   renderRows_       = nullptr;
    GetFormatFn    getFormat_        = nullptr;
    GetLayerFn     getLayer_         = nullptr;
    GetLayerPropFn getLayerProperty_ = nullptr;
    NotifyChangeFn notifyChange_     = nullptr;
    const void*    controllerRoot_   = nullptr;

    // Active CSP collaborative layer handles (for NotifyChange)
    std::mutex sessionMutex_;
    SharedInfo activeController_{};
    SharedInfo activeLayer_{};

    // Lock-free remote teammates' pixel frame (read by CSP render threads in RenderRow!)
    std::shared_ptr<const RemoteFrame> remoteFrame_;

    // Local observed CSP pixels (captured in RenderRow, flushed as 64x64 dirty tiles!)
    std::mutex           localBufMutex_;
    uint16_t             localW_ = 0;
    uint16_t             localH_ = 0;
    uint16_t             tilesX_ = 0;
    uint16_t             tilesY_ = 0;
    std::vector<uint8_t> localObservedRGBA_;
    std::vector<uint8_t> localLastPushedRGBA_;
    std::vector<uint8_t> dirtyTileFlags_; // 1 byte per 64x64 tile -> O(1KB) flush scan!
    std::atomic<bool>    localHasDirtyPixels_{false};
};

} // namespace cspdp
