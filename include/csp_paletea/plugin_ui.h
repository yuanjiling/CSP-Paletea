#pragma once

#include "csp_paletea/csp_native_bridge.h"
#include "csp_paletea/file_sync_bridge.h"
#include "csp_paletea/layer_order_sync.h"
#include "csp_paletea/room_client.h"
#include "csp_paletea/room_server.h"
#include "csp_paletea/shared_layer_undo_guard.h"
#include <windows.h>
#include <atomic>
#include <condition_variable>
#include <deque>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace cspdp {

struct CspViewportTransform;

struct UILaunchOptions {
    std::wstring nickname       = L"画师A";
    std::wstring host           = L"127.0.0.1";
    uint16_t     port           = kDefaultPort;
    bool         autoCreateRoom = false;
    bool         autoJoinRoom   = false;
    bool         compactCspMode = true; // true = sleek CSP floating card; false = Peer-2 test client
    HWND         ownerHwnd      = nullptr;
};

class TeaDrawWindow {
public:
    TeaDrawWindow();
    ~TeaDrawWindow();

    bool create(HINSTANCE hInst, const UILaunchOptions& opts);
    void show();
    void showFromUserAction();
    void hideByUserAction();
    void forceCloseAsync();
    void close();
    HWND hwnd() const { return hwnd_; }

    RoomClient& client() { return client_; }
    uint32_t activeLayerId() const { return activeLayerId_; }
    uint32_t selectedBakeLayerId() const;
    uint32_t resolveRoomLayerIdForNativePtr(uintptr_t nativePtr);
    void notifySyncCompleted(bool pushed, bool pulled);

    static int runMessageLoop();

private:
    static LRESULT CALLBACK WndProcStatic(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp);
    LRESULT handleMessage(UINT msg, WPARAM wp, LPARAM lp);

    void createControls();
    void layoutControls(int clientW, int clientH);
    void updateControlVisibility();
    void refreshState();
    void refreshLayerList();
    void syncNativeCspLayers();
    void syncCspThemeColors(bool force = false);

    // Route B: Direct Native CSP Multi-Layer Sync (zero adjustment layer, true Alpha!)
    struct DirectLayerBinding {
        uint32_t    roomLayerId = 0;
        uintptr_t   nativePtr   = 0;
        uintptr_t   nativeCtrl  = 0;
        std::string nativeNameUtf8;
        std::vector<uint8_t> lastSyncedRGBA;
        SharedLayerUndoGuard undoGuard;
        int  prevExtL = 0, prevExtT = 0, prevExtR = 0, prevExtB = 0;
        bool isFolder         = false;
        uint32_t lastParentLayerId = 0;
        bool lastVisible      = true;
        bool lastLocked       = false;
        bool lastClippingMask = false;
        bool lastMaskVisible  = false;
        uint8_t lastOpacity   = 255;
        uint8_t lastBlendMode = 0;
        uint64_t writeSeq = 0;
        uint64_t localMetaPendingUntilTick = 0; // RTT guard: prevents stale room metadata from reverting local eyeball/opacity edits!
    };
    struct DirectReadPayload {
        uint32_t roomLayerId = 0;
        uint64_t writeSeq    = 0;
        uint16_t canvasW     = 0;
        uint16_t canvasH     = 0;
        int      ux = 0, uy = 0, uw = 0, uh = 0;
        int      exL = 0, exT = 0, exR = 0, exB = 0;
        bool     fromPoll          = true;
        bool     isPreviewUpload   = false;
        bool     isFastBbox        = false;
        bool     undoProtectActive = false;
        std::vector<uint8_t> rectRGBA;
    };
    struct DirectReadSliceJob {
        uint64_t  sessionGen         = 0;
        uintptr_t layerPtr           = 0;
        uintptr_t expectedDocRoot    = 0;
        bool      currentExtentEmpty = false;
        int       nextRowOff         = 0;
        int       stripHeight        = 256;
        std::unique_ptr<DirectReadPayload>  payload;
        std::shared_ptr<DirectReadSliceJob> nextJob; // Multi-layer / folder sweep chain!
    };
    void syncDirectNativeLayers();
    void applyRemoteDirtyRectsToDirectCsp();
    void retryFailedRemoteWritesDirect();
    void queueFailedRemoteWriteLocked(uint32_t layerId, uint16_t x, uint16_t y, uint16_t w, uint16_t h, int attempts);
    void pollActiveNativeLayerDirect(bool useFastStrokeBbox = false);
    void pumpDirectReadSlice(std::shared_ptr<DirectReadSliceJob> job, bool deferFirstSlice = false);
    void enqueueDirectReadPayload(std::unique_ptr<DirectReadPayload> payload);
    void directSendWorkerLoop();
    void handleDirectReadResult(DirectReadPayload* payload);
    void flushDeferredRemoteLayerDirect(uint32_t roomLayerId);
    void importExistingProjectLayersToRoom(uint16_t cw, uint16_t ch);
    void pumpNextInitialUpload();
    void uploadInitialNativeLayerPixels(uint32_t roomLayerId, uintptr_t nativePtr, uint16_t cw, uint16_t ch);
    void startPacedBasePreviewBuild(uint32_t previewRoomLayerId, uint16_t cw, uint16_t ch);
    void pumpNextBasePreviewSlice();

    // Host active CSP document & .clip base project helpers
    void refreshTargetDocList(bool forceSelectCurrent = false);
    void onToggleCollabMode();
    void updateCollabModeAutoDefault(int totalLayers);
    void refreshCollabModeButtonText();
    void onAttachClipFile();
    void onClearClipFile();
    void tryAutoLocateClipForSelectedDoc(bool force = false);
    void refreshAttachClipButtonText();
    struct ReceivedProjectPayload {
        std::string fileName;
        std::vector<uint8_t> bytes;
    };
    void handleProjectFileReceived(ReceivedProjectPayload* payload);
    bool tryMatchOpenLocalClip(uint16_t cw, uint16_t ch,
                               const std::vector<LayerMeta>& roomLayers,
                               const std::string& expectedClipFileName = "");
    bool autoOpenBlankCanvasInCsp(uint16_t cw, uint16_t ch);

    // Custom modern dark UI painting & DPI scaling
    int  S(int logicalPx) const;
    void resizeCompactWindowForState();
    void paintBackgroundAndCards(HDC hdc, int w, int h);
    void drawOwnerButton(const DRAWITEMSTRUCT* dis);
    void paintPeerCanvas(HDC hdc, const RECT& cr);

    // 100% hook-free click-through Peer Cursor & Nickname overlay over CSP's canvas
    static LRESULT CALLBACK CursorOverlayWndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp);
    void ensureCursorOverlayCreated();
    void releaseCursorOverlaySurface();
    bool isCspForegroundForOverlay() const;
    void requestViewportTransformRefresh();
    void updateCursorOverlay();
    void setCursorAnimTimer(bool active);
    void renderCursorOverlayLayered(const RECT& overlayRc, const CspViewportTransform* exactVp);
    bool getCspEstimatedCanvasScreenRect(RECT& outRect) const;
    void sendLocalCspCursorIfMoved();
    void onTogglePeerCursors();
    void onToggleCollapseMini();
    void onHidePanel();

    // Actions
    struct AsyncConnectResult;
    void onCreateRoom();
    void onJoinRoom();
    void onLeaveClicked();
    void onToggleCreateMode();
    int  promptRemoteHostLeaveChoice();
    void handleAsyncConnectResult(AsyncConnectResult* res);
    void cancelPendingAsyncConnect(bool waitForThread = false);
    void cancelBaseProjectUpload();
    void startManagedBaseProjectUpload(std::string fileName, std::vector<uint8_t> bytes);
    void onDisconnect();
    void handleUnexpectedDisconnect();
    void pumpAutoReconnect();
    void handleReconnectResult(bool ok, const std::string& errMsg);
    void cancelAutoReconnect();
    void onCopyAddress();
    void onTriggerSyncNow();
    void onToggleAutoPull();
    void onCycleDockMode();
    void applyCspDockPosition();
    void onPeerNewLayer();
    void onToggleSelectedLayerVisibility();

    // Peer-2 Simulator drawing helpers
    RECT getCanvasRect() const;
    bool screenToCanvas(int sx, int sy, float& cx, float& cy) const;
    void beginPeerStroke(float cx, float cy);
    void continuePeerStroke(float cx, float cy);
    void endPeerStroke();

    HINSTANCE hInst_ = nullptr;
    HWND      hwnd_  = nullptr;
    UINT      dpi_   = 96;

    // Typography hierarchy
    HFONT fontTitle_   = nullptr;
    HFONT fontSection_ = nullptr;
    HFONT fontBody_    = nullptr;
    HFONT fontSmall_   = nullptr;
    HBRUSH brushBg_    = nullptr;
    HBRUSH brushCard_  = nullptr;
    HBRUSH brushInput_ = nullptr;
    CspThemeColors theme_{};
    bool hiddenByTab_        = false;
    bool hiddenByUser_       = false;
    bool collapsedMini_      = false;
    bool nickErrorHighlight_ = false;

    bool compactMode_  = true;
    int  setupTab_     = 0; // 0 = Create Room tab, 1 = Join Room tab
    int  sizePreset_   = 0; // 0 = 2000x2000, 1 = 1920x1080, 2 = 2480x3508
    int  dockMode_     = 1; // 0 = Floating, 1 = Docked Right inside CSP, 2 = Docked Bottom inside CSP
    bool autoPullOn_   = false; // Default off so blank layers NEVER trigger CSP's "empty canvas" modal popup!
    bool pendingRemotePull_ = false;
    HWND cspOwnerHwnd_ = nullptr;

    // Setup-state controls (shown when NOT connected)
    HWND btnTabCreate_    = nullptr;
    HWND btnTabJoin_      = nullptr;
    HWND editNick_        = nullptr;
    HWND editHost_         = nullptr;
    HWND editPort_         = nullptr;
    HWND editPassword_     = nullptr;
    HWND btnCreateMode_    = nullptr;
    HWND editCreateServer_ = nullptr;
    HWND btnSizePreset_    = nullptr;
    HWND btnCollabMode_    = nullptr;
    HWND btnAttachClip_    = nullptr;
    HWND btnClearClip_     = nullptr;
    HWND btnPrimaryGo_     = nullptr;

    // Host create-mode (local direct vs remote multi-room server)
    bool createOnRemoteServer_     = false;
    bool closingRoomExplicitly_    = false;
    uint64_t closedRoomExplicitlyTick_ = 0;
    std::string activeRemoteRoomKey_;

    // Managed async connect & .clip upload threads (strictly scoped to room/window lifetime)
    bool                  connectingAsync_ = false;
    std::atomic<bool>     connectInFlight_{false};
    std::atomic<uint64_t> connectReqGen_{0};
    std::atomic<bool>     connectAbort_{false};
    std::thread           connectThread_;
    std::atomic<bool>     baseProjUploadCancel_{false};
    std::thread           baseProjUploadThread_;

    // Host active CSP document & .clip attachment state
    bool                               hasActiveDoc_          = false;
    NativeCspDocumentInfo              activeDocInfo_{};
    uintptr_t                          selectedTargetDocRoot_ = 0;
    bool                               collabExistingMode_    = false; // Optional .clip base-project mode (auto-shown when totalLayers >= 8)
    bool                               collabModeManual_      = false;
    int                                selectedDocLayerCount_ = 0;
    std::wstring                       attachedClipPath_;
    std::string                        attachedClipName_;
    size_t                             attachedClipBytes_       = 0;
    bool                               attachClipEnabled_       = false;
    bool                               attachClipManual_        = false;
    std::string                        lastAutoLocateTitle_;
    bool                               waitingForProjectOpen_   = false;
    bool                               waitingForBlankCanvas_   = false;
    bool                               autoOpenedBlankCanvas_   = false;
    bool                               matchedLocalClipProject_ = false;
    bool                               docBindingBlocked_       = false;
    std::atomic<bool>                  projectFileIncoming_{false};
    uintptr_t                          preAutoOpenDocRootPtr_   = 0;
    uint64_t                           joinConnectedTick_       = 0;
    uint64_t                           projectOpenStartTick_    = 0;

    // Connected-state controls (shown when IN a room)
    HWND btnCopyAddr_      = nullptr;
    HWND btnSyncNow_       = nullptr;
    HWND btnAutoPull_      = nullptr;
    HWND btnDockMode_      = nullptr;
    HWND btnLeave_         = nullptr;
    HWND btnToggleVis_     = nullptr;
    HWND btnToggleCursors_ = nullptr;
    HWND btnCollapseMini_  = nullptr;
    HWND btnHidePanel_     = nullptr;

    // Click-through peer cursor overlay window (over CSP's canvas, 0% input interference!)
    struct SmoothedPeerCursor {
        float    dispX         = 0.0f;
        float    dispY         = 0.0f;
        uint64_t lastFrameTick = 0;
        bool     initialized   = false;
    };
    HWND              cursorOverlayHwnd_       = nullptr;
    ULONG_PTR         gdiplusToken_            = 0;
    HDC               overlayMemDC_            = nullptr;
    HBITMAP           overlayDib_              = nullptr;
    HGDIOBJ           overlayOldBmp_           = nullptr;
    void*             overlayDibBits_          = nullptr;
    int               overlayDibW_             = 0;
    int               overlayDibH_             = 0;
    bool              showPeerCursors_         = true;
    bool              cursorAnimTimerActive_   = false;
    uint64_t          lastOverlayRaiseTick_    = 0;
    std::unordered_map<uint8_t, SmoothedPeerCursor> smoothedCursors_;
    int               lastLocalCursorSx_       = -9999;
    int               lastLocalCursorSy_       = -9999;
    bool              lastLocalCursorDrawing_  = false;
    uint64_t          lastCursorSendTick_      = 0;
    std::atomic<bool> viewportRefreshInFlight_{false};
    uint64_t          lastViewportRefreshTick_ = 0;

    // Collaborative layer list (shown in BOTH CSP panel when connected AND Peer-2 simulator)
    HWND listLayers_       = nullptr;
    HWND btnAddLayer_      = nullptr;

    RoomServer server_;
    RoomClient client_;

    uint32_t activeLayerId_ = 0;          // Currently selected layer in the layer list
    uint32_t publishLayerId_ = 0;         // Local user's own layer used by CSP LiveRender flush
    bool     selectNextCreatedLayer_    = false;
    std::atomic<bool> canvasDirtyQueued_{false};
    std::vector<LayerMeta> cachedLayers_;
    std::unordered_set<uintptr_t> knownNativeLayerPtrs_;
    std::unordered_map<uintptr_t, uint32_t> nativePtrToRoomId_;
    std::unordered_set<uint32_t>  syncedRoomLayerIds_;
    int                           pendingRemoteLayersToCreateInCsp_ = 0;
    bool                          initialNativeLayersSynced_ = false;

    // Route B: Direct Native CSP Raster Layer Sync state
    bool                                              directRasterMode_ = false;
    std::atomic<uint64_t>                             directSessionGen_{0};
    std::mutex                                        directSyncMutex_;
    std::unordered_map<uint32_t, DirectLayerBinding>  roomToDirect_;
    struct ReconnectSavedLayer {
        uint32_t  roomLayerId = 0;
        uintptr_t nativePtr   = 0;
        uintptr_t nativeCtrl  = 0;
        std::string nativeNameUtf8;
        bool      isFolder    = false;
        uint32_t  lastParentLayerId = 0;
        bool      wasOwnLayer = false;
        std::vector<uint8_t> lastSyncedRGBA;
        SharedLayerUndoGuard undoGuard;
        int prevExtL = 0, prevExtT = 0, prevExtR = 0, prevExtB = 0;
    };
    std::unordered_map<uint32_t, ReconnectSavedLayer> reconnectSavedLayers_;
    std::unordered_map<uintptr_t, uint32_t>           directPtrToRoom_;
    std::unordered_set<uint32_t>                      creatingNativeForRoom_;
    std::unordered_set<uint32_t>                      deferredRemoteWriteLayers_;
    std::unordered_set<uint32_t>                      locallyDeletedRoomLayers_;
    std::unordered_set<uint32_t>                      deferredUndoRestoreLayers_;
    std::unordered_set<uint32_t>                      skipNativeRoomLayers_; // e.g. __BASE_PREVIEW__ (never create native CSP copy!)
    std::unordered_set<uintptr_t>                     skippedInitialFolders_; // Pre-existing folders in huge projects not auto-imported
    std::unordered_set<uintptr_t>                     pendingInitialPushPtrs_;
    uintptr_t                                         boundDocRootPtr_ = 0;
    uintptr_t                                         autoPaperLayerPtr_ = 0;
    bool                                              pendingHostImportPending_ = false;
    uint16_t                                          pendingHostImportW_ = 0;
    uint16_t                                          pendingHostImportH_ = 0;
    LayerOrderSyncState                               layerOrderSync_;
    struct FailedRemoteWriteRect {
        uint32_t layerId = 0;
        uint16_t x = 0, y = 0, w = 0, h = 0;
        int      attempts = 0; // 0 = deferred (tab switch / active stroke), >=1 = write failure count
    };
    std::deque<FailedRemoteWriteRect>                 failedRemoteWriteRects_;
    struct PendingLocalNativeLayer {
        uintptr_t   ptr           = 0;
        uintptr_t   ptrRef        = 0;
        bool        isFolder      = false;
        uint32_t    parentLayerId = 0;
        std::string nameUtf8;
        std::string treePath;
    };
    std::deque<PendingLocalNativeLayer>               pendingUserNativeLayers_;
    std::unordered_set<uintptr_t>                     pendingUserNativePtrs_;
    std::atomic<bool>                                 directPollInFlight_{false};
    bool                                              initialDirectPushDone_    = false;
    bool                                              wasPenDownOnCanvas_       = false;
    bool                                              wasLButtonDownForDefer_   = false;
    bool                                              strokeFastBboxValid_      = false;
    float                                             strokeMinCx_              = 0.0f;
    float                                             strokeMinCy_              = 0.0f;
    float                                             strokeMaxCx_              = 0.0f;
    float                                             strokeMaxCy_              = 0.0f;
    bool                                              needFullSweepAfterStroke_ = false;
    uint64_t                                          fullSweepDueTick_         = 0;
    uint64_t                                          lastFullSweepTick_        = 0;

    // Dedicated off-UI / off-CSP background worker for tile diff, RLE & TCP TilePatch sends
    // (guarantees zero Win32 AttachThreadInput freeze and zero CSP main-thread TCP deadlock!)
    std::mutex                                        sendQueueMutex_;
    std::condition_variable                           sendQueueCv_;
    std::deque<std::unique_ptr<DirectReadPayload>>    sendQueue_;
    std::deque<std::pair<uint32_t, uintptr_t>>        initialUploadQueue_; // (roomLayerId, nativePtr) serialized 1-by-1
    std::atomic<bool>                                 initialUploadInFlight_{false};

    // Paced background base-preview compositor for huge .clip projects (e.g. 5000x3541 x 88 layers -> <350MB RAM!)
    struct PreviewSourceLayer {
        uintptr_t ptr = 0;
        uint8_t   opacity = 255;
        BlendMode blendMode = BlendMode::Normal;
        bool      clippingMask = false;
    };
    std::deque<PreviewSourceLayer>                    previewSourceQueue_;
    uint32_t                                          previewRoomLayerId_ = 0;
    uint16_t                                          previewW_ = 0;
    uint16_t                                          previewH_ = 0;
    std::vector<uint8_t>                              previewAccumRGBA_;
    std::vector<uint8_t>                              previewBaseAlpha_;
    std::atomic<bool>                                 previewBuildActive_{false};

    std::atomic<bool>                                 sendWorkerStop_{false};
    std::thread                                       sendWorkerThread_;

    // Peer-2 Simulator drawing state
    bool     isDrawing_   = false;
    float    lastX_       = 0.0f;
    float    lastY_       = 0.0f;
    uint32_t brushColor_  = 0xE53935FF;
    float    brushRadius_ = 6.0f;

    // Live UI status strings & seamless auto-reconnect state (for Tailscale / WAN drops)
    std::string roomAddressText_  = "127.0.0.1:27750";
    std::string roomNetBadgeText_ = "本机";
    std::string lastSyncText_     = "等待连接";
    std::string toastText_;

    std::string lastJoinHost_;
    uint16_t    lastJoinPort_      = kDefaultPort;
    std::string lastJoinRoomId_;
    uint64_t    lastJoinHostToken_ = 0;
    std::string lastJoinNick_;
    std::string lastJoinPass_;
    bool        canAutoReconnect_  = false;
    bool        reconnecting_      = false;
    bool        disconnectedAlert_ = false;
    int         reconnectAttempt_  = 0;
    uint64_t    nextReconnectTick_ = 0;
    std::atomic<bool> reconnectInFlight_{false};
    std::atomic<bool> reconnectStop_{false};
    std::thread       reconnectThread_;
};

} // namespace cspdp
