#pragma once

// Lightweight cross-platform (Windows & Linux) multi-room server for CSP-Paletea.
// Hosts multiple independent collaborative rooms over a single TCP port.

#include "csp_paletea/paletea_socket.h"
#include "csp_paletea/room_server.h"
#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

namespace cspdp {

struct MultiRoomServerConfig {
    uint16_t port               = kDefaultPort; // 0 = OS auto-pick port
    size_t   maxRooms           = 16;
    uint16_t maxCanvasSize      = 8192;
    int64_t  idleTimeoutSeconds = 3600;         // Reap completely empty rooms after 60 minutes
    bool     verboseLog         = false;
};

class MultiRoomServer {
public:
    MultiRoomServer();
    ~MultiRoomServer();

    MultiRoomServer(const MultiRoomServer&) = delete;
    MultiRoomServer& operator=(const MultiRoomServer&) = delete;

    bool start(const MultiRoomServerConfig& cfg, std::string* outError = nullptr);
    void stop();

    bool isRunning() const { return running_.load(); }
    uint16_t boundPort() const { return boundPort_.load(); }
    size_t activeRoomCount() const;
    bool hasRoom(const std::string& roomId) const;
    uint64_t roomAuthoritativeStateHash(const std::string& roomId) const;
    size_t roomPeerCount(const std::string& roomId) const;

private:
    void acceptLoop();
    void handleIncomingSocket(PaleteaSocket cs);
    void sweeperLoop();
    std::string generateRoomIdLocked() const;
    uint64_t generateHostToken() const;
    void sendErrorAndClose(PaleteaSocket s, const std::string& msg);

    MultiRoomServerConfig config_;
    std::atomic<bool>     running_{false};
    std::atomic<uint16_t> boundPort_{0};
    uintptr_t             listenSock_ = static_cast<uintptr_t>(kInvalidSocket);
    std::thread           acceptThread_;
    std::thread           sweeperThread_;

    mutable std::mutex    roomsMutex_;
    std::condition_variable sweeperCv_;
    std::unordered_map<std::string, std::shared_ptr<RoomServer>> rooms_;
    std::vector<std::shared_ptr<RoomServer>>                     reapQueue_;

    std::mutex              handshakeMutex_;
    std::condition_variable handshakeCv_;
    size_t                  activeHandshakes_ = 0;
};

} // namespace cspdp
