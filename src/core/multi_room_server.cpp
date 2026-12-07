#include "csp_paletea/multi_room_server.h"

#include <algorithm>
#include <chrono>
#include <iostream>
#include <random>

namespace cspdp {

MultiRoomServer::MultiRoomServer() {
    ensureSocketSubsystemInit();
}

MultiRoomServer::~MultiRoomServer() {
    stop();
}

bool MultiRoomServer::start(const MultiRoomServerConfig& cfg, std::string* outError) {
    stop();
    config_ = cfg;
    if (config_.maxRooms == 0) config_.maxRooms = 16;
    if (config_.maxCanvasSize < 256) config_.maxCanvasSize = 256;
    if (config_.maxCanvasSize > 8192) config_.maxCanvasSize = 8192;

    PaleteaSocket s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (s == kInvalidSocket) {
        if (outError) *outError = "Failed to create server TCP socket";
        return false;
    }

    setSocketReuseAddr(s);

    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_ANY);
    addr.sin_port = htons(cfg.port);

    if (bind(s, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0) {
        closePaleteaSocket(s);
        if (outError) *outError = "Failed to bind server port (port may already be in use)";
        return false;
    }

    if (listen(s, SOMAXCONN) != 0) {
        closePaleteaSocket(s);
        if (outError) *outError = "Failed to listen on server socket";
        return false;
    }

    sockaddr_in boundAddr{};
    socklen_t boundLen = sizeof(boundAddr);
    if (getsockname(s, reinterpret_cast<sockaddr*>(&boundAddr), &boundLen) == 0) {
        boundPort_.store(ntohs(boundAddr.sin_port));
    } else {
        boundPort_.store(cfg.port);
    }

    listenSock_ = static_cast<uintptr_t>(s);
    running_.store(true);
    acceptThread_  = std::thread(&MultiRoomServer::acceptLoop, this);
    sweeperThread_ = std::thread(&MultiRoomServer::sweeperLoop, this);
    return true;
}

void MultiRoomServer::stop() {
    bool wasRunning = running_.exchange(false);
    if (acceptThread_.joinable()) {
        acceptThread_.join();
    }
    PaleteaSocket ls = static_cast<PaleteaSocket>(listenSock_);
    if (ls != kInvalidSocket) {
        listenSock_ = static_cast<uintptr_t>(kInvalidSocket);
        closePaleteaSocket(ls);
    }

    // Wait for any brief handshake threads to finish before tearing down rooms
    {
        std::unique_lock<std::mutex> lk(handshakeMutex_);
        handshakeCv_.wait(lk, [this]() { return activeHandshakes_ == 0; });
    }

    sweeperCv_.notify_all();
    if (sweeperThread_.joinable()) {
        sweeperThread_.join();
    }

    std::vector<std::shared_ptr<RoomServer>> toStop;
    {
        std::lock_guard<std::mutex> lk(roomsMutex_);
        for (auto& kv : rooms_) toStop.push_back(std::move(kv.second));
        rooms_.clear();
        for (auto& r : reapQueue_) toStop.push_back(std::move(r));
        reapQueue_.clear();
    }
    for (auto& r : toStop) {
        if (r) r->stop();
    }
    if (wasRunning) {
        boundPort_.store(0);
    }
}

size_t MultiRoomServer::activeRoomCount() const {
    std::lock_guard<std::mutex> lk(roomsMutex_);
    return rooms_.size();
}

bool MultiRoomServer::hasRoom(const std::string& roomId) const {
    std::lock_guard<std::mutex> lk(roomsMutex_);
    return rooms_.find(roomId) != rooms_.end();
}

uint64_t MultiRoomServer::roomAuthoritativeStateHash(const std::string& roomId) const {
    std::shared_ptr<RoomServer> room;
    {
        std::lock_guard<std::mutex> lk(roomsMutex_);
        auto it = rooms_.find(roomId);
        if (it != rooms_.end()) room = it->second;
    }
    return room ? room->authoritativeStateHash() : 0;
}

size_t MultiRoomServer::roomPeerCount(const std::string& roomId) const {
    std::shared_ptr<RoomServer> room;
    {
        std::lock_guard<std::mutex> lk(roomsMutex_);
        auto it = rooms_.find(roomId);
        if (it != rooms_.end()) room = it->second;
    }
    return room ? room->connectedPeerCount() : 0;
}

std::string MultiRoomServer::generateRoomIdLocked() const {
    std::random_device rd;
    std::mt19937 rng(rd());
    std::uniform_int_distribution<int> dist4(1000, 9999);
    for (int attempt = 0; attempt < 64; ++attempt) {
        std::string cand = std::to_string(dist4(rng));
        if (rooms_.find(cand) == rooms_.end()) return cand;
    }
    std::uniform_int_distribution<int> dist6(100000, 999999);
    for (int attempt = 0; attempt < 64; ++attempt) {
        std::string cand = std::to_string(dist6(rng));
        if (rooms_.find(cand) == rooms_.end()) return cand;
    }
    return std::to_string(std::chrono::steady_clock::now().time_since_epoch().count() % 1000000ULL);
}

uint64_t MultiRoomServer::generateHostToken() const {
    std::random_device rd;
    std::mt19937_64 rng((static_cast<uint64_t>(rd()) << 32) ^ static_cast<uint64_t>(rd()) ^
                        static_cast<uint64_t>(std::chrono::steady_clock::now().time_since_epoch().count()));
    uint64_t tok = rng();
    return tok == 0 ? 1ULL : tok;
}

void MultiRoomServer::sendErrorAndClose(PaleteaSocket s, const std::string& msg) {
    if (s == kInvalidSocket) return;
    Frame err;
    err.header.type = MsgType::ErrorNotice;
    ByteWriter w;
    w.writeString(msg);
    err.payload = w.take();
    auto wire = encodeFrame(err);
    sendAllPaleteaSocket(s, wire.data(), wire.size());
    shutdownPaleteaSocket(s);
    closePaleteaSocket(s);
}

void MultiRoomServer::acceptLoop() {
    while (running_.load()) {
        PaleteaSocket ls = static_cast<PaleteaSocket>(listenSock_);
        if (ls == kInvalidSocket) break;
        int sel = waitSocketReadableMs(ls, 50);
        if (sel <= 0) continue;
        sockaddr_in clientAddr{};
        socklen_t addrLen = sizeof(clientAddr);
        PaleteaSocket cs = accept(ls, reinterpret_cast<sockaddr*>(&clientAddr), &addrLen);
        if (cs == kInvalidSocket) {
            if (!running_.load()) break;
            continue;
        }
        {
            std::lock_guard<std::mutex> lk(handshakeMutex_);
            ++activeHandshakes_;
        }
        std::thread([this, cs]() {
            handleIncomingSocket(cs);
            {
                std::lock_guard<std::mutex> lk(handshakeMutex_);
                if (activeHandshakes_ > 0) --activeHandshakes_;
            }
            handshakeCv_.notify_all();
        }).detach();
    }
}

void MultiRoomServer::handleIncomingSocket(PaleteaSocket cs) {
    if (!running_.load()) {
        closePaleteaSocket(cs);
        return;
    }
    setSocketNoDelay(cs);
    setSocketKeepAlive(cs);
    setSocketSendTimeoutMs(cs, 5000);
    setSocketRecvTimeoutMs(cs, 10000); // 10s cap for initial Hello frame

    uint8_t headerBuf[kWireHeaderSize];
    if (!recvAllPaleteaSocket(cs, headerBuf, kWireHeaderSize)) {
        closePaleteaSocket(cs);
        return;
    }
    Frame helloFrame;
    if (!decodeFrameHeader(headerBuf, helloFrame.header) || helloFrame.header.type != MsgType::Hello ||
        helloFrame.header.payloadSize > 64 * 1024) {
        closePaleteaSocket(cs);
        return;
    }
    if (helloFrame.header.payloadSize > 0) {
        helloFrame.payload.resize(helloFrame.header.payloadSize);
        if (!recvAllPaleteaSocket(cs, helloFrame.payload.data(), helloFrame.header.payloadSize)) {
            closePaleteaSocket(cs);
            return;
        }
    }

    HelloExt hello;
    if (!decodeHelloExt(helloFrame.payload, hello)) {
        sendErrorAndClose(cs, "协议版本不兼容");
        return;
    }

    if (hello.createRoom) {
        std::shared_ptr<RoomServer> room;
        std::string assignedId;
        {
            std::lock_guard<std::mutex> lk(roomsMutex_);
            if (rooms_.size() >= config_.maxRooms) {
                sendErrorAndClose(cs, "服务器房间数已满");
                return;
            }
            assignedId = generateRoomIdLocked();
            uint64_t tok = generateHostToken();

            RoomConfig rcfg;
            rcfg.roomName = hello.createRoomName.empty() ? ("房间 " + assignedId) : hello.createRoomName;
            rcfg.password = hello.password;
            rcfg.canvasWidth  = std::clamp<uint16_t>(hello.createWidth ? hello.createWidth : 2000, 16, config_.maxCanvasSize);
            rcfg.canvasHeight = std::clamp<uint16_t>(hello.createHeight ? hello.createHeight : 2000, 16, config_.maxCanvasSize);
            rcfg.autoCreatePeerLayer = true;
            rcfg.autoCreateHostLayer = hello.autoCreateHostLayer;

            room = std::make_shared<RoomServer>();
            room->startHeadless(rcfg, assignedId, tok, [this](const std::string& closedId) {
                {
                    std::lock_guard<std::mutex> rlk(roomsMutex_);
                    auto it = rooms_.find(closedId);
                    if (it != rooms_.end()) {
                        reapQueue_.push_back(std::move(it->second));
                        rooms_.erase(it);
                    }
                }
                sweeperCv_.notify_one();
            });
            rooms_[assignedId] = room;
        }
        if (config_.verboseLog) {
            std::cout << "[CSPPaleteaServer] Created room #" << assignedId
                      << " (" << room->config().canvasWidth << "x" << room->config().canvasHeight
                      << ") by " << hello.nickname << "\n";
        }
        room->adoptSocketWithHello(cs, helloFrame);
        return;
    }

    // Joining an existing room by roomId
    if (hello.roomId.empty()) {
        sendErrorAndClose(cs, "请填写房间号（格式：服务器:端口/房间号）");
        return;
    }
    std::shared_ptr<RoomServer> target;
    {
        std::lock_guard<std::mutex> lk(roomsMutex_);
        auto it = rooms_.find(hello.roomId);
        if (it != rooms_.end() && !it->second->isClosedByHost()) {
            target = it->second;
        }
    }
    if (!target) {
        sendErrorAndClose(cs, "房间不存在或已关闭");
        return;
    }
    target->adoptSocketWithHello(cs, helloFrame);
}

void MultiRoomServer::sweeperLoop() {
    while (running_.load()) {
        std::vector<std::shared_ptr<RoomServer>> toStop;
        {
            std::unique_lock<std::mutex> lk(roomsMutex_);
            sweeperCv_.wait_for(lk, std::chrono::seconds(5), [this]() {
                return !running_.load() || !reapQueue_.empty();
            });
            if (!running_.load()) break;

            if (!reapQueue_.empty()) {
                toStop.swap(reapQueue_);
            }
            if (config_.idleTimeoutSeconds > 0) {
                for (auto it = rooms_.begin(); it != rooms_.end(); ) {
                    if (it->second->isClosedByHost() ||
                        (it->second->connectedPeerCount() == 0 &&
                         it->second->idleSeconds() >= config_.idleTimeoutSeconds)) {
                        if (config_.verboseLog) {
                            std::cout << "[CSPPaleteaServer] Reaping room #" << it->first << "\n";
                        }
                        toStop.push_back(std::move(it->second));
                        it = rooms_.erase(it);
                    } else {
                        ++it;
                    }
                }
            }
        }
        if (!toStop.empty()) {
            // Brief grace period so CloseRoom ErrorNotice flushes cleanly before stop() closes sockets
            std::this_thread::sleep_for(std::chrono::milliseconds(120));
            for (auto& r : toStop) {
                if (r) r->stop();
            }
        }
    }
}

} // namespace cspdp
