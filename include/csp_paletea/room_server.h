#pragma once

#include "csp_paletea/canvas_engine.h"
#include "csp_paletea/paletea_socket.h"
#include "csp_paletea/protocol.h"
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

namespace cspdp {

struct RoomConfig {
    std::string roomName     = "茶绘房间";
    std::string password     = "";
    uint16_t    port         = kDefaultPort; // 0 = OS auto-pick port
    uint16_t    canvasWidth  = 1024;
    uint16_t    canvasHeight = 768;
    bool        autoCreatePeerLayer = true;
    bool        autoCreateHostLayer = true; // Set false when Host imports an existing multi-layer .clip project!
    std::string          baseProjectFileName; // Optional .clip filename to distribute to joining CSP peers
    std::vector<uint8_t> baseProjectBytes;    // Optional raw .clip bytes
};

class RoomServer {
public:
    RoomServer();
    ~RoomServer();

    RoomServer(const RoomServer&) = delete;
    RoomServer& operator=(const RoomServer&) = delete;

    // Creates and starts the embedded local/LAN room host (listens on cfg.port)
    bool start(const RoomConfig& cfg, std::string* outError = nullptr);

    // Starts a headless room instance managed by MultiRoomServer (no own listen socket)
    bool startHeadless(const RoomConfig& cfg,
                       const std::string& roomId,
                       uint64_t hostToken,
                       std::function<void(const std::string&)> onClosedByHost = nullptr);

    // Hands an already-accepted socket and its initial Hello frame into a headless room
    bool adoptSocketWithHello(PaleteaSocket sock, const Frame& helloFrame);

    // Optionally transfer the old canvas after all client loops have stopped.
    void stop(CanvasEngine* retiredCanvas = nullptr);

    bool isRunning() const { return running_.load(); }
    bool isClosedByHost() const { return closedByHost_.load(); }
    uint16_t boundPort() const { return boundPort_.load(); }
    const RoomConfig& config() const { return config_; }
    const std::string& roomId() const { return roomId_; }
    uint64_t hostToken() const { return hostToken_; }

    // Thread-safe snapshot of server authoritative canvas hash, peer count, & idle time
    uint64_t authoritativeStateHash() const;
    size_t connectedPeerCount() const;
    int64_t idleSeconds() const;
    void setNextUserIdForTest(uint8_t nextId);

private:
    struct ClientConn;

    void initRoomState(const RoomConfig& cfg);
    uint8_t allocateUserIdLocked();
    uint32_t nextAvailableDisplayNumberLocked(bool isFolder) const;
    void acceptLoop();
    void clientLoop(std::shared_ptr<ClientConn> conn, std::shared_ptr<Frame> initialHello);
    void clientSendLoop(std::shared_ptr<ClientConn> conn);
    void handleClientFrame(const std::shared_ptr<ClientConn>& conn, const Frame& frame);
    void removeClient(uint8_t userId);
    void broadcastFrameLocked(const Frame& frame, uint8_t excludeUserId = 0);
    bool enqueueHigh(const std::shared_ptr<ClientConn>& conn,
                     std::shared_ptr<const std::vector<uint8_t>> wireBytes,
                     bool allowSnapshotOverflow = false,
                     bool isSnapshotBuildFrame = false);
    void enqueueCursor(const std::shared_ptr<ClientConn>& conn,
                       uint8_t senderUserId,
                       std::shared_ptr<const std::vector<uint8_t>> wireBytes);
    bool sendFrameToConn(const std::shared_ptr<ClientConn>& conn, const Frame& frame,
                         bool allowSnapshotOverflow = false);

    RoomConfig             config_;
    std::string            roomId_;
    uint64_t               hostToken_      = 0;
    bool                   isRemoteServer_ = false;
    std::function<void(const std::string&)> onClosedByHost_;
    std::atomic<bool>      closedByHost_{false};
    std::shared_ptr<const std::vector<uint8_t>> sharedBaseProjectBytes_;
    std::atomic<bool>      running_{false};
    std::atomic<uint16_t>  boundPort_{0};
    uintptr_t              listenSock_ = static_cast<uintptr_t>(kInvalidSocket);
    std::thread            acceptThread_;

    mutable std::mutex     stateMutex_;
    std::mutex             connsMutex_;
    std::condition_variable connsCv_;
    std::vector<std::shared_ptr<ClientConn>> activeConns_;
    size_t                 activeClientLoops_ = 0;
    CanvasEngine           canvas_;
    uint32_t               nextSeq_        = 1;
    uint32_t               nextLayerId_    = 1;
    uint8_t                nextUserId_     = 1;
    uint8_t                hostUserId_     = 0;
    uint8_t                lastHostUserId_ = 0;
    std::chrono::steady_clock::time_point lastNonEmptyTime_ = std::chrono::steady_clock::now();

    // Optional host -> server .clip base project upload assembly (for remote server rooms)
    bool                 incomingProjActive_ = false;
    uint8_t              incomingProjUserId_ = 0;
    std::string          incomingProjName_;
    uint32_t             incomingProjTotal_  = 0;
    uint32_t             incomingProjCrc_    = 0;
    uint32_t             incomingProjGot_    = 0;
    std::vector<uint8_t> incomingProjBytes_;

    std::unordered_map<uint8_t, std::shared_ptr<ClientConn>> clients_;
    std::unordered_map<uint8_t, PeerInfo>                    peers_;
    std::unordered_map<uint32_t, std::string>                layerOwnerNickname_;

    // Pending undo capture per userId during an active stroke (dirty-rect scoped so
    // two users drawing on the same layer don't clobber each other's strokes on Undo)
    struct PendingStrokeUndo {
        uint32_t layerId = 0;
        SparseTileSurface beforeLayer;
        bool hasBefore = false;
        int minX = 0x7FFFFFFF;
        int minY = 0x7FFFFFFF;
        int maxX = -1;
        int maxY = -1;
    };
    std::unordered_map<uint8_t, PendingStrokeUndo> pendingUndo_;
};

} // namespace cspdp
