#pragma once

#include "csp_paletea/canvas_engine.h"
#include "csp_paletea/protocol.h"
#include <atomic>
#include <condition_variable>
#include <deque>
#include <functional>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

namespace cspdp {

struct LayerDirtyRect {
    uint32_t layerId = 0;
    uint16_t x = 0;
    uint16_t y = 0;
    uint16_t w = 0;
    uint16_t h = 0;
};

struct ClientCallbacks {
    std::function<void()>                    onCanvasDirty;
    std::function<void()>                    onRemoteCanvasDirty;
    std::function<void()>                    onLayersChanged;
    std::function<void()>                    onPeersChanged;
    std::function<void(const std::string&)>  onStatusChanged;
    std::function<void()>                    onDisconnectedUnexpectedly;
    std::function<void(const std::string&)>  onError;
    std::function<void(const std::string&, uint32_t, uint32_t)> onProjectFileProgress;
    std::function<void(const std::string&, const std::vector<uint8_t>&)> onProjectFileReceived;
};

class RoomClient {
public:
    RoomClient();
    ~RoomClient();

    RoomClient(const RoomClient&) = delete;
    RoomClient& operator=(const RoomClient&) = delete;

    void setCallbacks(ClientCallbacks cb);

    bool connectToRoom(const std::string& host, uint16_t port,
                       const std::string& nickname, const std::string& password = "",
                       std::string* outError = nullptr,
                       bool isReconnect = false,
                       const std::string& roomId = "",
                       uint64_t hostToken = 0);
    bool createRemoteRoom(const std::string& host, uint16_t port,
                          const std::string& nickname, const std::string& password,
                          uint16_t canvasWidth, uint16_t canvasHeight,
                          const std::string& roomName,
                          bool autoCreateHostLayer,
                          std::string* outError = nullptr);
    void cancelPendingConnect();
    // Optionally transfer the old canvas to the caller for off-thread disposal.
    void disconnect(CanvasEngine* retiredCanvas = nullptr);

    bool isConnected() const { return connected_.load(); }
    uint8_t localUserId() const { return localUserId_.load(); }
    uint8_t hostUserId() const { return hostUserId_.load(); }
    bool isHost() const {
        uint8_t u = localUserId_.load();
        return u != 0 && u == hostUserId_.load();
    }
    bool isRemoteServerRoom() const { return isRemoteServer_.load(); }
    bool wasClosedByHost() const { return closedByHost_.load(); }
    bool snapshotInProgress() const { return snapshotInProgress_.load(std::memory_order_acquire); }
    bool welcomeHasProjectMeta() const { return welcomeHasProjectMeta_.load(std::memory_order_acquire); }
    bool roomHasBaseProject() const { return roomHasBaseProject_.load(std::memory_order_acquire); }
    uint32_t roomBaseProjectCrc32() const { return roomBaseProjectCrc32_.load(std::memory_order_acquire); }
    std::string roomBaseProjectName() const;
    uint64_t hostToken() const { return hostToken_.load(); }
    uint32_t lastAppliedSeq() const { return lastSeq_.load(); }
    std::string roomName() const;
    std::string roomId() const;

    // Outgoing collaborative commands
    bool sendCreateLayer(const std::string& name, bool allowOthersEdit = true);
    bool sendCreateLayerFull(const LayerMeta& meta);
    bool sendUpdateLayer(const LayerMeta& meta);
    uint32_t sendUpdateLayerTracked(LayerMeta meta);
    bool sendDeleteLayer(uint32_t layerId);
    bool sendReorderLayers(const std::vector<uint32_t>& orderedLayerIds);
    uint32_t sendReorderLayersTracked(const std::vector<uint32_t>& orderedLayerIds);
    bool sendStrokeDabs(const StrokeDabsCmd& cmd);
    bool sendTilePatch(const TilePatchCmd& cmd);
    bool sendTilePatchWithBackpressure(const TilePatchCmd& cmd,
                                       const std::atomic<bool>& stopFlag,
                                       uint32_t maxWaitMs = 5000,
                                       bool lowPriority = false);
    bool sendUndo();
    bool sendRedo();
    bool sendCursorMove(uint32_t layerId, float x, float y, bool drawing);
    bool sendPing();
    int32_t pingMs() const;
    bool sendCloseRoom();
    bool sendCloseRoomAndWait(uint32_t timeoutMs = 1500);
    bool uploadBaseProjectFile(const std::string& fileName,
                               const std::vector<uint8_t>& bytes,
                               const std::atomic<bool>* cancelFlag = nullptr);

    // Testing helpers (deterministic backpressure, heartbeat timeout & legacy handshake simulation)
    void setMaxSendQueueBytesForTest(size_t maxBytes);
    void setClientCapsForTest(uint32_t caps) { clientCaps_ = caps; }
    void setHeartbeatTimeoutMsForTest(uint64_t ms) { heartbeatTimeoutMs_.store(ms, std::memory_order_release); }
    void setSendTimeoutMsForTest(uint32_t ms) { sendTimeoutMs_.store(ms, std::memory_order_release); }

    // Push an entire external RGBA layer buffer (e.g. from CSP Triglav FilterRun) as dirty tiles
    bool pushExternalLayerRGBA(uint32_t layerId, const uint8_t* rgba, uint16_t w, uint16_t h);

    // Thread-safe canvas & room state accessors
    void withCanvas(const std::function<void(const CanvasEngine&)>& fn) const;
    std::vector<LayerDirtyRect> consumeRemoteDirtyRects();
    std::vector<LayerMeta> getLayerList() const;
    std::vector<PeerInfo>  getPeerList() const;
    void getLastReorderInfo(uint64_t& outSeq, uint8_t& outSenderUid, uint32_t* outAckedOpId = nullptr) const;
    uint32_t lastAckedMetaOpId(uint32_t layerId) const;
    uint64_t canvasStateHash() const;
    uint16_t canvasWidth() const;
    uint16_t canvasHeight() const;

private:
    bool connectInternal(const std::string& host, uint16_t port, const HelloExt& helloExt, std::string* outError);
    void recvLoop();
    void sendLoop();
    void notifyTransportLost();
    void handleFrame(const Frame& frame);
    bool sendFrame(const Frame& frame);
    bool sendFrameSync(const Frame& frame);

    void promoteLowQueueForLayerLocked(uint32_t layerId);
    void dropLowQueueForLayerLocked(uint32_t layerId);

    ClientCallbacks        callbacks_;
    std::atomic<bool>      connected_{false};
    std::atomic<bool>      connectCancel_{false};
    std::atomic<uint64_t>  connGen_{0};
    std::atomic<bool>      isRemoteServer_{false};
    std::atomic<bool>      closedByHost_{false};
    std::atomic<bool>      snapshotInProgress_{false};
    std::atomic<bool>      welcomeHasProjectMeta_{false};
    std::atomic<bool>      roomHasBaseProject_{false};
    std::atomic<uint32_t>  roomBaseProjectCrc32_{0};
    std::mutex             closeConfirmMutex_;
    std::condition_variable closeConfirmCv_;
    std::atomic<uint8_t>   localUserId_{0};
    std::atomic<uint8_t>   hostUserId_{0};
    std::atomic<uint64_t>  hostToken_{0};
    std::atomic<uint32_t>  lastSeq_{0};
    std::atomic<int32_t>   pingMs_{-1};
    std::atomic<uint64_t>  lastPongTimeMs_{0};
    std::atomic<bool>      serverSupportsPong_{false};
    std::atomic<uint64_t>  lastServerRxMs_{0};
    std::atomic<uint64_t>  firstUnansweredPingMs_{0};
    std::atomic<uint64_t>  heartbeatTimeoutMs_{15000};
    std::atomic<uint32_t>  sendTimeoutMs_{15000};
    std::atomic<uint32_t>  nextClientOpId_{1};
    std::atomic<uintptr_t> sock_{~uintptr_t(0)};
    std::mutex             sendMutex_;
    std::mutex             sendQueueMutex_;
    std::condition_variable sendQueueCv_;
    std::condition_variable sendSpaceCv_;
    struct LowPriorityFrame {
        uint32_t             layerId = 0;
        std::vector<uint8_t> wire;
    };
    std::deque<std::vector<uint8_t>> highSendQueue_;
    size_t                           highSendQueuedBytes_ = 0;
    std::deque<LowPriorityFrame>     lowSendQueue_;
    size_t                           lowSendQueuedBytes_  = 0;
    size_t                           maxSendQueueBytes_   = 64 * 1024 * 1024;
    uint32_t               clientCaps_          = kCurrentClientCaps;
    std::vector<uint8_t>   latestCursorWire_;
    bool                   hasLatestCursorWire_ = false;
    std::thread            sendThread_;
    std::thread            recvThread_;

    struct RecentRemoteEdit {
        uint16_t x = 0;
        uint16_t y = 0;
        uint16_t w = 0;
        uint16_t h = 0;
        uint64_t tickMs = 0;
    };

    mutable std::mutex     stateMutex_;
    std::string            roomName_;
    std::string            roomId_;
    std::string            roomBaseProjectName_;
    CanvasEngine           canvas_;
    std::unordered_map<uint8_t, PeerInfo> peers_;
    std::unordered_map<uint32_t, std::vector<LayerDirtyRect>> pendingRemoteDirtyRects_;
    std::unordered_map<uint32_t, std::vector<RecentRemoteEdit>> recentRemoteEdits_;
    uint64_t               lastReorderSeq_       = 0;
    uint8_t                lastReorderSenderUid_ = 0;
    uint32_t               lastAckedReorderOpId_ = 0;
    std::unordered_map<uint32_t, uint32_t> lastAckedMetaOpIdByLayer_;

    // Incoming .clip base project file reassembly state
    std::string          rxProjectFileName_;
    uint32_t             rxProjectTotalBytes_ = 0;
    uint32_t             rxProjectCrc32_      = 0;
    uint32_t             rxProjectReceived_   = 0;
    std::vector<uint8_t> rxProjectBuf_;
};

} // namespace cspdp
