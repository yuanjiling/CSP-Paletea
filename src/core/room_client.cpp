#include "csp_paletea/room_client.h"

#include <winsock2.h>
#include <ws2tcpip.h>
#include <mstcpip.h>
#include <algorithm>
#include <chrono>

namespace cspdp {

namespace {

struct ClientWsaGuard {
    ClientWsaGuard() {
        WSADATA wsa{};
        WSAStartup(MAKEWORD(2, 2), &wsa);
    }
    ~ClientWsaGuard() {
        WSACleanup();
    }
};

void ensureClientWsa() {
    static ClientWsaGuard guard;
    (void)guard;
}

uint64_t steadyNowMs() {
    return static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now().time_since_epoch()).count());
}

bool sendAll(SOCKET s, const uint8_t* data, size_t len) {
    size_t sent = 0;
    while (sent < len) {
        int n = send(s, reinterpret_cast<const char*>(data + sent),
                     static_cast<int>(std::min<size_t>(len - sent, 65536)), 0);
        if (n <= 0) return false;
        sent += static_cast<size_t>(n);
    }
    return true;
}

bool recvAll(SOCKET s, uint8_t* data, size_t len) {
    size_t got = 0;
    while (got < len) {
        int n = recv(s, reinterpret_cast<char*>(data + got),
                     static_cast<int>(std::min<size_t>(len - got, 65536)), 0);
        if (n <= 0) return false;
        got += static_cast<size_t>(n);
    }
    return true;
}

} // namespace

RoomClient::RoomClient() {
    ensureClientWsa();
}

RoomClient::~RoomClient() {
    disconnect();
}

void RoomClient::setCallbacks(ClientCallbacks cb) {
    std::lock_guard<std::mutex> lock(stateMutex_);
    callbacks_ = std::move(cb);
}

bool RoomClient::connectToRoom(const std::string& host, uint16_t port,
                               const std::string& nickname, const std::string& password,
                               std::string* outError,
                               bool isReconnect,
                               const std::string& roomId,
                               uint64_t hostToken) {
    HelloExt h;
    h.nickname   = nickname;
    h.password   = password;
    h.clientCaps = isReconnect ? (clientCaps_ | kClientCapReconnect) : clientCaps_;
    h.createRoom = false;
    h.roomId     = roomId;
    h.hostToken  = hostToken;
    return connectInternal(host, port, h, outError);
}

bool RoomClient::createRemoteRoom(const std::string& host, uint16_t port,
                                  const std::string& nickname, const std::string& password,
                                  uint16_t canvasWidth, uint16_t canvasHeight,
                                  const std::string& roomName,
                                  bool autoCreateHostLayer,
                                  std::string* outError) {
    HelloExt h;
    h.nickname            = nickname;
    h.password            = password;
    h.clientCaps          = clientCaps_ | kClientCapMultiRoom;
    h.createRoom          = true;
    h.createWidth         = canvasWidth;
    h.createHeight        = canvasHeight;
    h.autoCreateHostLayer = autoCreateHostLayer;
    h.createRoomName      = roomName;
    return connectInternal(host, port, h, outError);
}

bool RoomClient::connectInternal(const std::string& host, uint16_t port,
                                 const HelloExt& helloExt, std::string* outError) {
    disconnect();
    connectCancel_.store(false, std::memory_order_release);

    addrinfo hints{};
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_STREAM;
    hints.ai_protocol = IPPROTO_TCP;

    addrinfo* res = nullptr;
    std::string portStr = std::to_string(port);
    if (getaddrinfo(host.c_str(), portStr.c_str(), &hints, &res) != 0 || !res) {
        if (outError) *outError = "无法解析房间地址: " + host;
        return false;
    }
    if (connectCancel_.load(std::memory_order_acquire)) {
        freeaddrinfo(res);
        if (outError) *outError = "已取消连接";
        return false;
    }

    SOCKET s = socket(res->ai_family, res->ai_socktype, res->ai_protocol);
    if (s == INVALID_SOCKET) {
        freeaddrinfo(res);
        if (outError) *outError = "创建客户端 Socket 失败";
        return false;
    }

    // Non-blocking connect with 5-second total timeout polled in 100ms cancellable slices!
    u_long nonBlock = 1;
    ioctlsocket(s, FIONBIO, &nonBlock);
    int rc = connect(s, res->ai_addr, static_cast<int>(res->ai_addrlen));
    if (rc == SOCKET_ERROR) {
        int werr = WSAGetLastError();
        if (werr != WSAEWOULDBLOCK && werr != WSAEINPROGRESS) {
            closesocket(s);
            freeaddrinfo(res);
            if (outError) *outError = "连接服务器失败 (" + host + ":" + portStr + ")";
            return false;
        }
        bool connReady = false;
        bool connFailed = false;
        for (int slice = 0; slice < 50; ++slice) {
            if (connectCancel_.load(std::memory_order_acquire)) {
                closesocket(s);
                freeaddrinfo(res);
                if (outError) *outError = "已取消连接";
                return false;
            }
            fd_set writeSet, errSet;
            FD_ZERO(&writeSet);
            FD_ZERO(&errSet);
            FD_SET(s, &writeSet);
            FD_SET(s, &errSet);
            timeval tv{};
            tv.tv_sec  = 0;
            tv.tv_usec = 100 * 1000; // 100ms slice
            int sel = select(0, nullptr, &writeSet, &errSet, &tv);
            if (sel < 0) { connFailed = true; break; }
            if (sel == 0) continue;
            int soErr = 0;
            int soLen = sizeof(soErr);
            if (FD_ISSET(s, &errSet) || !FD_ISSET(s, &writeSet) ||
                getsockopt(s, SOL_SOCKET, SO_ERROR, reinterpret_cast<char*>(&soErr), &soLen) != 0 || soErr != 0) {
                connFailed = true;
            } else {
                connReady = true;
            }
            break;
        }
        if (connFailed || !connReady) {
            closesocket(s);
            freeaddrinfo(res);
            if (outError) *outError = "连接失败 (" + host + ":" + portStr + ")\n请确认房间/服务器已开启且端口可访问";
            return false;
        }
    }
    u_long blocking = 0;
    ioctlsocket(s, FIONBIO, &blocking);
    freeaddrinfo(res);

    int nodelay = 1;
    setsockopt(s, IPPROTO_TCP, TCP_NODELAY, reinterpret_cast<const char*>(&nodelay), sizeof(nodelay));
    int keepalive = 1;
    setsockopt(s, SOL_SOCKET, SO_KEEPALIVE, reinterpret_cast<const char*>(&keepalive), sizeof(keepalive));
    {
        tcp_keepalive ka{};
        ka.onoff             = 1;
        ka.keepalivetime     = 10000; // Probe after 10s idle (instead of Windows' 2-hour default)
        ka.keepaliveinterval = 2000;  // Retry every 2s
        DWORD bytesReturned = 0;
        WSAIoctl(s, SIO_KEEPALIVE_VALS, &ka, sizeof(ka), nullptr, 0, &bytesReturned, nullptr, nullptr);
    }
    DWORD sndTimeoutMs = static_cast<DWORD>(sendTimeoutMs_.load(std::memory_order_acquire));
    setsockopt(s, SOL_SOCKET, SO_SNDTIMEO, reinterpret_cast<const char*>(&sndTimeoutMs), sizeof(sndTimeoutMs));

    {
        std::lock_guard<std::mutex> lock(stateMutex_);
        peers_.clear();
        roomName_.clear();
        roomId_.clear();
        pendingRemoteDirtyRects_.clear();
        recentRemoteEdits_.clear();
        lastReorderSeq_ = 0;
        lastReorderSenderUid_ = 0;
    }
    {
        std::lock_guard<std::mutex> lk(sendQueueMutex_);
        highSendQueue_.clear();
        highSendQueuedBytes_ = 0;
        lowSendQueue_.clear();
        lowSendQueuedBytes_ = 0;
        latestCursorWire_.clear();
        hasLatestCursorWire_ = false;
    }

    connGen_.fetch_add(1, std::memory_order_acq_rel);
    sock_.store(static_cast<uintptr_t>(s), std::memory_order_release);
    connected_.store(true);
    isRemoteServer_.store(false);
    closedByHost_.store(false);
    snapshotInProgress_.store(false, std::memory_order_release);
    welcomeHasProjectMeta_.store(false, std::memory_order_release);
    pingMs_.store(-1, std::memory_order_release);
    lastPongTimeMs_.store(0, std::memory_order_release);
    serverSupportsPong_.store(false, std::memory_order_release);
    lastServerRxMs_.store(steadyNowMs(), std::memory_order_release);
    firstUnansweredPingMs_.store(0, std::memory_order_release);
    roomHasBaseProject_.store(false, std::memory_order_release);
    roomBaseProjectCrc32_.store(0, std::memory_order_release);
    {
        std::lock_guard<std::mutex> lock(stateMutex_);
        roomBaseProjectName_.clear();
        lastAckedReorderOpId_ = 0;
        lastAckedMetaOpIdByLayer_.clear();
    }
    localUserId_.store(0);
    hostUserId_.store(0);
    hostToken_.store(0);
    lastSeq_.store(0);

    // Send Hello handshake synchronously before async sendLoop starts
    Frame hello;
    hello.header.type = MsgType::Hello;
    hello.payload = encodeHelloExt(helloExt);
    if (!sendFrameSync(hello)) {
        disconnect();
        if (outError) *outError = "发送握手消息失败";
        return false;
    }

    // Wait for first handshake response in 100ms cancellable slices (up to 4s total)
    bool hsReadable = false;
    for (int slice = 0; slice < 40; ++slice) {
        if (connectCancel_.load(std::memory_order_acquire)) {
            disconnect();
            if (outError) *outError = "已取消连接";
            return false;
        }
        fd_set readSet;
        FD_ZERO(&readSet);
        FD_SET(s, &readSet);
        timeval tv{};
        tv.tv_sec  = 0;
        tv.tv_usec = 100 * 1000;
        int sel = select(0, &readSet, nullptr, nullptr, &tv);
        if (sel < 0) break;
        if (sel > 0 && FD_ISSET(s, &readSet)) {
            hsReadable = true;
            break;
        }
    }
    if (!hsReadable) {
        disconnect();
        if (outError) *outError = "连接超时";
        return false;
    }

    // Synchronously verify the very first handshake response (Welcome vs ErrorNotice, e.g. wrong password)
    DWORD hsTimeout = 4000;
    setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&hsTimeout), sizeof(hsTimeout));
    uint8_t hsHeaderBuf[kWireHeaderSize];
    Frame firstFrame;
    bool hsOk = recvAll(s, hsHeaderBuf, kWireHeaderSize) &&
                decodeFrameHeader(hsHeaderBuf, firstFrame.header);
    if (hsOk && firstFrame.header.payloadSize > 0) {
        firstFrame.payload.resize(firstFrame.header.payloadSize);
        hsOk = recvAll(s, firstFrame.payload.data(), firstFrame.header.payloadSize);
    }
    DWORD noTimeout = 0;
    setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&noTimeout), sizeof(noTimeout));

    if (!hsOk) {
        disconnect();
        if (outError) *outError = "连接超时";
        return false;
    }
    if (firstFrame.header.type == MsgType::ErrorNotice) {
        ByteReader r(firstFrame.payload);
        std::string srvErr;
        if (!r.readString(srvErr) || srvErr.empty()) srvErr = "房间拒绝连接";
        disconnect();
        if (outError) *outError = srvErr;
        return false;
    }

    handleFrame(firstFrame);
    sendThread_ = std::thread(&RoomClient::sendLoop, this);
    recvThread_ = std::thread(&RoomClient::recvLoop, this);
    return true;
}

void RoomClient::cancelPendingConnect() {
    connectCancel_.store(true, std::memory_order_release);
}

void RoomClient::disconnect(CanvasEngine* retiredCanvas) {
    connectCancel_.store(true, std::memory_order_release);
    connGen_.fetch_add(1, std::memory_order_acq_rel);
    bool wasConnected = connected_.exchange(false);
    snapshotInProgress_.store(false, std::memory_order_release);
    welcomeHasProjectMeta_.store(false, std::memory_order_release);
    pingMs_.store(-1, std::memory_order_release);
    lastPongTimeMs_.store(0, std::memory_order_release);
    serverSupportsPong_.store(false, std::memory_order_release);
    lastServerRxMs_.store(0, std::memory_order_release);
    firstUnansweredPingMs_.store(0, std::memory_order_release);
    roomHasBaseProject_.store(false, std::memory_order_release);
    roomBaseProjectCrc32_.store(0, std::memory_order_release);
    closeConfirmCv_.notify_all();
    sendQueueCv_.notify_all();
    sendSpaceCv_.notify_all();
    SOCKET s = static_cast<SOCKET>(sock_.exchange(static_cast<uintptr_t>(INVALID_SOCKET), std::memory_order_acq_rel));
    if (s != INVALID_SOCKET) {
        // Wake blocked send/recv first; defer closesocket until AFTER both threads exit (zero STATUS_INVALID_HANDLE!)
        shutdown(s, SD_BOTH);
    }
    if (sendThread_.joinable() && sendThread_.get_id() != std::this_thread::get_id()) {
        sendThread_.join();
    }
    if (recvThread_.joinable() && recvThread_.get_id() != std::this_thread::get_id()) {
        recvThread_.join();
    }
    if (s != INVALID_SOCKET) {
        closesocket(s);
    }
    {
        std::lock_guard<std::mutex> lk(sendQueueMutex_);
        highSendQueue_.clear();
        highSendQueuedBytes_ = 0;
        lowSendQueue_.clear();
        lowSendQueuedBytes_ = 0;
        latestCursorWire_.clear();
        hasLatestCursorWire_ = false;
    }
    {
        std::lock_guard<std::mutex> lock(stateMutex_);
        if (retiredCanvas) std::swap(*retiredCanvas, canvas_);
        lastAckedReorderOpId_ = 0;
        lastAckedMetaOpIdByLayer_.clear();
    }
    localUserId_.store(0);
    hostUserId_.store(0);
    hostToken_.store(0);
    isRemoteServer_.store(false);
    if (wasConnected && callbacks_.onStatusChanged) {
        callbacks_.onStatusChanged("已断开连接");
    }
}

std::string RoomClient::roomName() const {
    std::lock_guard<std::mutex> lock(stateMutex_);
    return roomName_;
}

std::string RoomClient::roomBaseProjectName() const {
    std::lock_guard<std::mutex> lock(stateMutex_);
    return roomBaseProjectName_;
}

std::string RoomClient::roomId() const {
    std::lock_guard<std::mutex> lock(stateMutex_);
    return roomId_;
}

bool RoomClient::sendFrameSync(const Frame& frame) {
    if (!connected_.load()) return false;
    std::vector<uint8_t> wire = encodeFrame(frame);
    std::lock_guard<std::mutex> lock(sendMutex_);
    SOCKET s = static_cast<SOCKET>(sock_.load(std::memory_order_acquire));
    if (s == INVALID_SOCKET) return false;
    return sendAll(s, wire.data(), wire.size());
}

void RoomClient::setMaxSendQueueBytesForTest(size_t maxBytes) {
    std::lock_guard<std::mutex> lk(sendQueueMutex_);
    maxSendQueueBytes_ = std::max<size_t>(maxBytes, 1024);
}

void RoomClient::promoteLowQueueForLayerLocked(uint32_t layerId) {
    if (layerId == 0 || lowSendQueue_.empty()) return;
    std::deque<LowPriorityFrame> kept;
    for (auto& item : lowSendQueue_) {
        if (item.layerId == layerId) {
            const size_t sz = item.wire.size();
            lowSendQueuedBytes_  = (lowSendQueuedBytes_ >= sz) ? (lowSendQueuedBytes_ - sz) : 0;
            highSendQueuedBytes_ += sz;
            highSendQueue_.push_back(std::move(item.wire));
        } else {
            kept.push_back(std::move(item));
        }
    }
    lowSendQueue_ = std::move(kept);
}

void RoomClient::dropLowQueueForLayerLocked(uint32_t layerId) {
    if (layerId == 0 || lowSendQueue_.empty()) return;
    std::deque<LowPriorityFrame> kept;
    for (auto& item : lowSendQueue_) {
        if (item.layerId == layerId) {
            const size_t sz = item.wire.size();
            lowSendQueuedBytes_ = (lowSendQueuedBytes_ >= sz) ? (lowSendQueuedBytes_ - sz) : 0;
        } else {
            kept.push_back(std::move(item));
        }
    }
    lowSendQueue_ = std::move(kept);
}

bool RoomClient::sendFrame(const Frame& frame) {
    if (!connected_.load(std::memory_order_acquire)) return false;
    std::vector<uint8_t> wire = encodeFrame(frame);
    bool freedLowSpace = false;
    {
        std::lock_guard<std::mutex> lk(sendQueueMutex_);
        if (!connected_.load(std::memory_order_acquire)) return false;
        if (frame.header.type == MsgType::CursorMove) {
            latestCursorWire_ = std::move(wire);
            hasLatestCursorWire_ = true;
        } else {
            if (highSendQueuedBytes_ + wire.size() > maxSendQueueBytes_) {
                return false;
            }
            const size_t prevLowBytes = lowSendQueuedBytes_;
            if (frame.header.type == MsgType::LayerDelete && frame.payload.size() >= 4) {
                ByteReader r(frame.payload);
                uint32_t lid = 0;
                if (r.readU32(lid)) dropLowQueueForLayerLocked(lid);
            } else if ((frame.header.type == MsgType::TilePatch || frame.header.type == MsgType::StrokeDabs) &&
                       frame.payload.size() >= 4) {
                ByteReader r(frame.payload);
                uint32_t lid = 0;
                if (r.readU32(lid)) promoteLowQueueForLayerLocked(lid);
            }
            freedLowSpace = (lowSendQueuedBytes_ < prevLowBytes);
            highSendQueuedBytes_ += wire.size();
            highSendQueue_.push_back(std::move(wire));
        }
    }
    if (freedLowSpace) sendSpaceCv_.notify_all();
    sendQueueCv_.notify_one();
    return true;
}

bool RoomClient::sendTilePatchWithBackpressure(const TilePatchCmd& cmd,
                                               const std::atomic<bool>& stopFlag,
                                               uint32_t maxWaitMs,
                                               bool lowPriority) {
    if (!connected_.load(std::memory_order_acquire) || stopFlag.load(std::memory_order_acquire)) {
        return false;
    }
    Frame f;
    f.header.type = MsgType::TilePatch;
    f.payload = encodeTilePatch(cmd);
    std::vector<uint8_t> wire = encodeFrame(f);

    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(maxWaitMs);
    bool freedLowSpace = false;
    {
        std::unique_lock<std::mutex> lk(sendQueueMutex_);
        if (lowPriority) {
            // Keep background initial-layer uploads tightly bounded (<= 1 MB ahead of the socket)
            // so live strokes and peer cursors jump straight onto the wire without TCP bufferbloat!
            const size_t lowCap = std::min<size_t>(maxSendQueueBytes_, 1024ULL * 1024ULL);
            while (connected_.load(std::memory_order_acquire) &&
                   !stopFlag.load(std::memory_order_acquire) &&
                   lowSendQueuedBytes_ + wire.size() > lowCap &&
                   !lowSendQueue_.empty()) {
                if (std::chrono::steady_clock::now() >= deadline) {
                    return false;
                }
                sendSpaceCv_.wait_for(lk, std::chrono::milliseconds(50));
            }
            if (!connected_.load(std::memory_order_acquire) || stopFlag.load(std::memory_order_acquire)) {
                return false;
            }
            if (lowSendQueuedBytes_ + wire.size() > lowCap && !lowSendQueue_.empty()) {
                return false;
            }
            lowSendQueuedBytes_ += wire.size();
            lowSendQueue_.push_back(LowPriorityFrame{cmd.layerId, std::move(wire)});
        } else {
            while (connected_.load(std::memory_order_acquire) &&
                   !stopFlag.load(std::memory_order_acquire) &&
                   highSendQueuedBytes_ + wire.size() > maxSendQueueBytes_ &&
                   !highSendQueue_.empty()) {
                if (std::chrono::steady_clock::now() >= deadline) {
                    return false;
                }
                sendSpaceCv_.wait_for(lk, std::chrono::milliseconds(100));
            }
            if (!connected_.load(std::memory_order_acquire) || stopFlag.load(std::memory_order_acquire)) {
                return false;
            }
            if (highSendQueuedBytes_ + wire.size() > maxSendQueueBytes_ && !highSendQueue_.empty()) {
                return false;
            }
            const size_t prevLowBytes = lowSendQueuedBytes_;
            promoteLowQueueForLayerLocked(cmd.layerId);
            freedLowSpace = (lowSendQueuedBytes_ < prevLowBytes);
            highSendQueuedBytes_ += wire.size();
            highSendQueue_.push_back(std::move(wire));
        }
    }
    if (freedLowSpace) sendSpaceCv_.notify_all();
    sendQueueCv_.notify_one();
    return true;
}

void RoomClient::sendLoop() {
    while (true) {
        std::vector<uint8_t> wire;
        bool freedSpace = false;
        {
            std::unique_lock<std::mutex> lk(sendQueueMutex_);
            sendQueueCv_.wait(lk, [this]() {
                return !connected_.load(std::memory_order_acquire) ||
                       !highSendQueue_.empty() ||
                       hasLatestCursorWire_ ||
                       !lowSendQueue_.empty();
            });
            if (!connected_.load(std::memory_order_acquire)) break;
            // Strict 3-lane drain priority:
            //   1) highSendQueue_ (live strokes, undos, layer ops)
            //   2) latestCursorWire_ (live peer cursor - never starved during background uploads!)
            //   3) lowSendQueue_ (background initial layer uploads - yields after every single frame!)
            if (!highSendQueue_.empty()) {
                wire = std::move(highSendQueue_.front());
                highSendQueue_.pop_front();
                highSendQueuedBytes_ = (highSendQueuedBytes_ >= wire.size()) ? (highSendQueuedBytes_ - wire.size()) : 0;
                freedSpace = true;
            } else if (hasLatestCursorWire_) {
                wire = std::move(latestCursorWire_);
                hasLatestCursorWire_ = false;
            } else if (!lowSendQueue_.empty()) {
                wire = std::move(lowSendQueue_.front().wire);
                lowSendQueue_.pop_front();
                lowSendQueuedBytes_ = (lowSendQueuedBytes_ >= wire.size()) ? (lowSendQueuedBytes_ - wire.size()) : 0;
                freedSpace = true;
            }
        }
        if (freedSpace) {
            sendSpaceCv_.notify_all();
        }
        if (!wire.empty()) {
            std::lock_guard<std::mutex> lock(sendMutex_);
            SOCKET s = static_cast<SOCKET>(sock_.load(std::memory_order_acquire));
            if (s == INVALID_SOCKET || !sendAll(s, wire.data(), wire.size())) {
                if (s != INVALID_SOCKET) shutdown(s, SD_BOTH);
                notifyTransportLost();
                break;
            }
        }
    }
    sendSpaceCv_.notify_all();
}

void RoomClient::notifyTransportLost() {
    const bool wasConn = connected_.exchange(false, std::memory_order_acq_rel);
    sendQueueCv_.notify_all();
    sendSpaceCv_.notify_all();
    closeConfirmCv_.notify_all();
    if (wasConn) {
        ClientCallbacks cb;
        {
            std::lock_guard<std::mutex> lock(stateMutex_);
            cb = callbacks_;
        }
        if (cb.onStatusChanged) cb.onStatusChanged("已断开连接");
        if (!closedByHost_.load(std::memory_order_acquire) && cb.onDisconnectedUnexpectedly) {
            cb.onDisconnectedUnexpectedly();
        }
    }
}

bool RoomClient::sendCreateLayer(const std::string& name, bool allowOthersEdit) {
    LayerMeta m;
    m.name = name;
    m.opacity = 255;
    m.blendMode = BlendMode::Normal;
    m.visible = true;
    m.locked = false;
    m.allowOthersEdit = allowOthersEdit;
    return sendCreateLayerFull(m);
}

bool RoomClient::sendCreateLayerFull(const LayerMeta& meta) {
    Frame f;
    f.header.type = MsgType::LayerCreate;
    f.payload = encodeLayerMeta(meta);
    return sendFrame(f);
}

bool RoomClient::sendUpdateLayer(const LayerMeta& meta) {
    Frame f;
    f.header.type = MsgType::LayerUpdate;
    f.payload = encodeLayerMeta(meta);
    return sendFrame(f);
}

uint32_t RoomClient::sendUpdateLayerTracked(LayerMeta meta) {
    uint32_t opId = nextClientOpId_.fetch_add(1, std::memory_order_acq_rel);
    if (opId == 0) opId = nextClientOpId_.fetch_add(1, std::memory_order_acq_rel);
    meta.clientOpId = opId;
    return sendUpdateLayer(meta) ? opId : 0u;
}

bool RoomClient::sendDeleteLayer(uint32_t layerId) {
    ByteWriter w;
    w.writeU32(layerId);
    Frame f;
    f.header.type = MsgType::LayerDelete;
    f.payload = w.take();
    return sendFrame(f);
}

bool RoomClient::sendReorderLayers(const std::vector<uint32_t>& orderedLayerIds) {
    Frame f;
    f.header.type = MsgType::LayerReorder;
    f.payload = encodeLayerReorder(orderedLayerIds, 0);
    return sendFrame(f);
}

uint32_t RoomClient::sendReorderLayersTracked(const std::vector<uint32_t>& orderedLayerIds) {
    uint32_t opId = nextClientOpId_.fetch_add(1, std::memory_order_acq_rel);
    if (opId == 0) opId = nextClientOpId_.fetch_add(1, std::memory_order_acq_rel);
    Frame f;
    f.header.type = MsgType::LayerReorder;
    f.payload = encodeLayerReorder(orderedLayerIds, opId);
    return sendFrame(f) ? opId : 0u;
}

bool RoomClient::sendStrokeDabs(const StrokeDabsCmd& cmd) {
    Frame f;
    f.header.type = MsgType::StrokeDabs;
    f.payload = encodeStrokeDabs(cmd);
    return sendFrame(f);
}

bool RoomClient::sendTilePatch(const TilePatchCmd& cmd) {
    Frame f;
    f.header.type = MsgType::TilePatch;
    f.payload = encodeTilePatch(cmd);
    return sendFrame(f);
}

bool RoomClient::sendUndo() {
    Frame f;
    f.header.type = MsgType::UndoRequest;
    return sendFrame(f);
}

bool RoomClient::sendRedo() {
    Frame f;
    f.header.type = MsgType::RedoRequest;
    return sendFrame(f);
}

bool RoomClient::sendCursorMove(uint32_t layerId, float x, float y, bool drawing) {
    Frame f;
    f.header.type = MsgType::CursorMove;
    f.payload = encodeCursorMove(layerId, x, y, drawing);
    return sendFrame(f);
}

bool RoomClient::sendPing() {
    if (!connected_.load(std::memory_order_acquire)) return false;
    const uint64_t nowUs = static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::microseconds>(
            std::chrono::steady_clock::now().time_since_epoch()).count());
    ByteWriter bw;
    bw.writeU64(nowUs);
    Frame f;
    f.header.type = MsgType::Ping;
    f.payload = bw.take();
    if (!sendFrame(f)) return false;
    uint64_t expectedZero = 0;
    firstUnansweredPingMs_.compare_exchange_strong(expectedZero, nowUs / 1000ULL, std::memory_order_acq_rel);
    return true;
}

int32_t RoomClient::pingMs() const {
    const int32_t val = pingMs_.load(std::memory_order_acquire);
    if (val < 0) return -1;
    const uint64_t lastMs = lastPongTimeMs_.load(std::memory_order_acquire);
    if (lastMs == 0) return -1;
    const uint64_t nowMs = static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now().time_since_epoch()).count());
    // Expire stale RTT readings if no Pong arrived in the last 10 seconds
    if (nowMs >= lastMs && (nowMs - lastMs) > 10000ULL) {
        return -1;
    }
    return val;
}

bool RoomClient::sendCloseRoom() {
    if (!connected_.load(std::memory_order_acquire)) return false;
    Frame f;
    f.header.type = MsgType::CloseRoom;
    return sendFrameSync(f);
}

bool RoomClient::sendCloseRoomAndWait(uint32_t timeoutMs) {
    if (!sendCloseRoom()) return false;
    std::unique_lock<std::mutex> lk(closeConfirmMutex_);
    closeConfirmCv_.wait_for(lk, std::chrono::milliseconds(timeoutMs), [this]() {
        return closedByHost_.load(std::memory_order_acquire) ||
               !connected_.load(std::memory_order_acquire);
    });
    return closedByHost_.load(std::memory_order_acquire);
}

bool RoomClient::uploadBaseProjectFile(const std::string& fileName,
                                       const std::vector<uint8_t>& bytes,
                                       const std::atomic<bool>* cancelFlag) {
    if (!connected_.load(std::memory_order_acquire) || fileName.empty() || bytes.empty()) return false;
    if (bytes.size() > 256ULL * 1024ULL * 1024ULL) return false;
    if (cancelFlag && cancelFlag->load(std::memory_order_acquire)) return false;

    const uint64_t expectedGen = connGen_.load(std::memory_order_acquire);
    const uint32_t totalBytes  = static_cast<uint32_t>(bytes.size());
    const uint32_t crc32       = computeCrc32(bytes.data(), bytes.size());

    Frame beginF;
    beginF.header.type = MsgType::ProjectFileBegin;
    beginF.payload = encodeProjectFileBegin(fileName, totalBytes, crc32);
    if (connGen_.load(std::memory_order_acquire) != expectedGen || !sendFrameSync(beginF)) return false;

    constexpr size_t kChunk = 256 * 1024;
    for (size_t off = 0; off < bytes.size(); off += kChunk) {
        if (!connected_.load(std::memory_order_acquire)) return false;
        if (connGen_.load(std::memory_order_acquire) != expectedGen) return false;
        if (cancelFlag && cancelFlag->load(std::memory_order_acquire)) return false;
        const size_t len = std::min(kChunk, bytes.size() - off);
        Frame chunkF;
        chunkF.header.type = MsgType::ProjectFileChunk;
        chunkF.payload = encodeProjectFileChunk(static_cast<uint32_t>(off), bytes.data() + off, len);
        if (!sendFrameSync(chunkF)) return false;
    }
    return true;
}

bool RoomClient::pushExternalLayerRGBA(uint32_t layerId, const uint8_t* rgba, uint16_t w, uint16_t h) {
    std::vector<TilePatchCmd> patches;
    {
        std::lock_guard<std::mutex> lock(stateMutex_);
        if (w != canvas_.width() || h != canvas_.height()) return false;
        patches = canvas_.computeDirtyTiles(layerId, rgba);
    }
    for (const auto& p : patches) {
        if (!sendTilePatch(p)) return false;
    }
    return true;
}

void RoomClient::withCanvas(const std::function<void(const CanvasEngine&)>& fn) const {
    std::lock_guard<std::mutex> lock(stateMutex_);
    fn(canvas_);
}

std::vector<LayerDirtyRect> RoomClient::consumeRemoteDirtyRects() {
    std::lock_guard<std::mutex> lock(stateMutex_);
    std::vector<LayerDirtyRect> out;
    for (const auto& kv : pendingRemoteDirtyRects_) {
        for (const auto& dr : kv.second) {
            if (dr.w > 0 && dr.h > 0) {
                out.push_back(dr);
            }
        }
    }
    pendingRemoteDirtyRects_.clear();
    return out;
}

std::vector<LayerMeta> RoomClient::getLayerList() const {
    std::lock_guard<std::mutex> lock(stateMutex_);
    std::vector<LayerMeta> out;
    out.reserve(canvas_.layers().size());
    for (const auto& l : canvas_.layers()) {
        out.push_back(l.meta);
    }
    return out;
}

std::vector<PeerInfo> RoomClient::getPeerList() const {
    std::lock_guard<std::mutex> lock(stateMutex_);
    std::vector<PeerInfo> out;
    out.reserve(peers_.size());
    for (const auto& kv : peers_) {
        out.push_back(kv.second);
    }
    std::sort(out.begin(), out.end(), [](const PeerInfo& a, const PeerInfo& b) {
        return a.userId < b.userId;
    });
    return out;
}

void RoomClient::getLastReorderInfo(uint64_t& outSeq, uint8_t& outSenderUid, uint32_t* outAckedOpId) const {
    std::lock_guard<std::mutex> lock(stateMutex_);
    outSeq       = lastReorderSeq_;
    outSenderUid = lastReorderSenderUid_;
    if (outAckedOpId) *outAckedOpId = lastAckedReorderOpId_;
}

uint32_t RoomClient::lastAckedMetaOpId(uint32_t layerId) const {
    std::lock_guard<std::mutex> lock(stateMutex_);
    auto it = lastAckedMetaOpIdByLayer_.find(layerId);
    return (it != lastAckedMetaOpIdByLayer_.end()) ? it->second : 0u;
}

uint64_t RoomClient::canvasStateHash() const {
    std::lock_guard<std::mutex> lock(stateMutex_);
    return canvas_.computeStateHash();
}

uint16_t RoomClient::canvasWidth() const {
    std::lock_guard<std::mutex> lock(stateMutex_);
    return canvas_.width();
}

uint16_t RoomClient::canvasHeight() const {
    std::lock_guard<std::mutex> lock(stateMutex_);
    return canvas_.height();
}

void RoomClient::recvLoop() {
    auto recvCancellable = [this](SOCKET s, uint8_t* buf, size_t len) -> bool {
        size_t got = 0;
        while (got < len) {
            if (!connected_.load(std::memory_order_acquire)) return false;
            fd_set readSet;
            FD_ZERO(&readSet);
            FD_SET(s, &readSet);
            timeval tv{};
            tv.tv_sec  = 0;
            tv.tv_usec = 50 * 1000;
            int sel = select(0, &readSet, nullptr, nullptr, &tv);
            if (sel < 0) return false;
            if (sel == 0) {
                // Dead half-open link detection: if server is known to support Pong, no snapshot is loading,
                // and both our unanswered Ping and last received server packet exceed heartbeatTimeoutMs_,
                // tear down the zombie socket so seamless auto-reconnect triggers immediately!
                if (serverSupportsPong_.load(std::memory_order_acquire) &&
                    !snapshotInProgress_.load(std::memory_order_acquire)) {
                    const uint64_t pendingPing = firstUnansweredPingMs_.load(std::memory_order_acquire);
                    const uint64_t hbTimeout   = heartbeatTimeoutMs_.load(std::memory_order_acquire);
                    if (pendingPing != 0 && hbTimeout > 0) {
                        const uint64_t nowMs  = steadyNowMs();
                        const uint64_t lastRx = lastServerRxMs_.load(std::memory_order_acquire);
                        if (nowMs >= pendingPing && (nowMs - pendingPing) >= hbTimeout &&
                            (lastRx == 0 || (nowMs >= lastRx && (nowMs - lastRx) >= hbTimeout))) {
                            shutdown(s, SD_BOTH);
                            return false;
                        }
                    }
                }
                continue;
            }
            int n = recv(s, reinterpret_cast<char*>(buf + got),
                         static_cast<int>(std::min<size_t>(len - got, 65536)), 0);
            if (n <= 0) return false;
            lastServerRxMs_.store(steadyNowMs(), std::memory_order_release);
            firstUnansweredPingMs_.store(0, std::memory_order_release);
            got += static_cast<size_t>(n);
        }
        return true;
    };

    uint8_t headerBuf[kWireHeaderSize];
    while (connected_.load(std::memory_order_acquire)) {
        SOCKET s = static_cast<SOCKET>(sock_.load(std::memory_order_acquire));
        if (s == INVALID_SOCKET) break;
        if (!recvCancellable(s, headerBuf, kWireHeaderSize)) {
            break;
        }
        Frame frame;
        if (!decodeFrameHeader(headerBuf, frame.header)) {
            break;
        }
        if (frame.header.payloadSize > 0) {
            frame.payload.resize(frame.header.payloadSize);
            if (!recvCancellable(s, frame.payload.data(), frame.header.payloadSize)) {
                break;
            }
        }
        handleFrame(frame);
    }

    notifyTransportLost();
}

void RoomClient::handleFrame(const Frame& frame) {
    bool dirtyCanvas       = false;
    bool remoteDirtyCanvas = false;
    bool dirtyLayers       = false;
    bool dirtyPeers        = false;
    std::string statusMsg;
    std::string errorMsg;
    std::string projProgName;
    uint32_t projProgGot = 0, projProgTotal = 0;
    std::string projDoneName;
    std::vector<uint8_t> projDoneBytes;

    {
        std::lock_guard<std::mutex> lock(stateMutex_);
        const uint8_t myUid = localUserId_.load();
        auto markRemoteDirty = [&](uint32_t lid, uint16_t rx, uint16_t ry, uint16_t rw, uint16_t rh) {
            if (rw == 0 || rh == 0) return;
            auto& rects = pendingRemoteDirtyRects_[lid];
            const int rx1 = static_cast<int>(rx) + rw;
            const int ry1 = static_cast<int>(ry) + rh;
            const uint64_t newArea = static_cast<uint64_t>(rw) * rh;
            constexpr int kMergeSlack = 32;
            constexpr size_t kMaxRectsPerLayer = 128;

            // Only coalesce overlapping/nearby rects when the union stays tight; keep distant edits separate!
            for (auto& d : rects) {
                const int dx1 = static_cast<int>(d.x) + d.w;
                const int dy1 = static_cast<int>(d.y) + d.h;
                const bool nearX = (static_cast<int>(rx) <= dx1 + kMergeSlack) &&
                                   (static_cast<int>(d.x) <= rx1 + kMergeSlack);
                const bool nearY = (static_cast<int>(ry) <= dy1 + kMergeSlack) &&
                                   (static_cast<int>(d.y) <= ry1 + kMergeSlack);
                if (!nearX || !nearY) continue;

                const uint16_t nx0 = std::min(d.x, rx);
                const uint16_t ny0 = std::min(d.y, ry);
                const uint16_t nx1 = static_cast<uint16_t>(std::max(dx1, rx1));
                const uint16_t ny1 = static_cast<uint16_t>(std::max(dy1, ry1));
                const uint16_t nw  = static_cast<uint16_t>(nx1 - nx0);
                const uint16_t nh  = static_cast<uint16_t>(ny1 - ny0);
                const uint64_t mergedArea = static_cast<uint64_t>(nw) * nh;
                const uint64_t existingArea = static_cast<uint64_t>(d.w) * d.h;
                const bool alreadyInside = (nx0 == d.x && ny0 == d.y && nw == d.w && nh == d.h);
                const bool compactUnion  = (nw <= 256 && nh <= 256) ||
                                           (mergedArea * 100ULL <= (existingArea + newArea) * 135ULL);
                if (alreadyInside || compactUnion) {
                    d.x = nx0; d.y = ny0; d.w = nw; d.h = nh;
                    return;
                }
            }

            if (rects.size() >= kMaxRectsPerLayer) {
                // Extreme full-canvas flood fallback: collapse to single bounding box so queue stays bounded.
                uint16_t bx0 = rx, by0 = ry;
                int bx1 = rx1, by1 = ry1;
                for (const auto& d : rects) {
                    bx0 = std::min(bx0, d.x);
                    by0 = std::min(by0, d.y);
                    bx1 = std::max(bx1, static_cast<int>(d.x) + d.w);
                    by1 = std::max(by1, static_cast<int>(d.y) + d.h);
                }
                rects.clear();
                rects.push_back(LayerDirtyRect{
                    lid, bx0, by0,
                    static_cast<uint16_t>(bx1 - bx0),
                    static_cast<uint16_t>(by1 - by0)
                });
            } else {
                rects.push_back(LayerDirtyRect{lid, rx, ry, rw, rh});
            }
        };
        auto recordRecentRemoteEdit = [&](uint32_t lid, uint16_t rx, uint16_t ry, uint16_t rw, uint16_t rh) {
            if (rw == 0 || rh == 0) return;
            constexpr uint64_t kConflictWindowMs = 2000ULL;
            constexpr size_t   kMaxRecentPerLayer = 64;
            const uint64_t nowTick = GetTickCount64();
            auto& list = recentRemoteEdits_[lid];
            list.erase(std::remove_if(list.begin(), list.end(), [&](const RecentRemoteEdit& e) {
                return nowTick > e.tickMs && (nowTick - e.tickMs) > kConflictWindowMs;
            }), list.end());
            if (list.size() >= kMaxRecentPerLayer) {
                list.erase(list.begin());
            }
            list.push_back(RecentRemoteEdit{rx, ry, rw, rh, nowTick});
        };
        auto overlapsRecentRemoteEdit = [&](uint32_t lid, uint16_t rx, uint16_t ry, uint16_t rw, uint16_t rh) -> bool {
            if (rw == 0 || rh == 0) return false;
            auto it = recentRemoteEdits_.find(lid);
            if (it == recentRemoteEdits_.end() || it->second.empty()) return false;
            constexpr uint64_t kConflictWindowMs = 2000ULL;
            const uint64_t nowTick = GetTickCount64();
            auto& list = it->second;
            list.erase(std::remove_if(list.begin(), list.end(), [&](const RecentRemoteEdit& e) {
                return nowTick > e.tickMs && (nowTick - e.tickMs) > kConflictWindowMs;
            }), list.end());
            const int rx1 = static_cast<int>(rx) + rw;
            const int ry1 = static_cast<int>(ry) + rh;
            for (const auto& e : list) {
                const int ex1 = static_cast<int>(e.x) + e.w;
                const int ey1 = static_cast<int>(e.y) + e.h;
                if (static_cast<int>(rx) < ex1 && static_cast<int>(e.x) < rx1 &&
                    static_cast<int>(ry) < ey1 && static_cast<int>(e.y) < ry1) {
                    return true;
                }
            }
            return false;
        };
        if (frame.header.seq > 0) {
            lastSeq_.store(frame.header.seq);
        }

        switch (frame.header.type) {
        case MsgType::Welcome: {
            WelcomeExt wext;
            if (decodeWelcomeExt(frame.payload, wext)) {
                localUserId_.store(wext.userId);
                hostUserId_.store(wext.hostUserId);
                hostToken_.store(wext.hostToken);
                isRemoteServer_.store(wext.isRemoteServer);
                welcomeHasProjectMeta_.store(wext.welcomeHasProjectMeta, std::memory_order_release);
                roomHasBaseProject_.store(wext.hasBaseProject, std::memory_order_release);
                roomBaseProjectCrc32_.store(wext.baseProjectCrc32, std::memory_order_release);
                roomName_            = wext.roomName;
                roomId_              = wext.roomId;
                roomBaseProjectName_ = wext.baseProjectFileName;
                canvas_.reset(wext.width, wext.height);
                dirtyCanvas = true;
                dirtyLayers = true;
                statusMsg = "已加入房间";
            }
            break;
        }
        case MsgType::PeerJoined: {
            PeerInfo peer;
            if (decodePeerJoined(frame.payload, peer)) {
                peers_[peer.userId] = peer;
                dirtyPeers = true;
            }
            break;
        }
        case MsgType::PeerLeft: {
            peers_.erase(frame.header.userId);
            dirtyPeers = true;
            dirtyCanvas = true;
            remoteDirtyCanvas = true;
            break;
        }
        case MsgType::SnapshotBegin: {
            ByteReader r(frame.payload);
            uint16_t w = 0, h = 0;
            uint32_t count = 0;
            if (r.readU16(w) && r.readU16(h) && r.readU32(count)) {
                snapshotInProgress_.store(true, std::memory_order_release);
                canvas_.reset(w, h);
                recentRemoteEdits_.clear();
            }
            break;
        }
        case MsgType::SnapshotLayer: {
            ByteReader r(frame.payload);
            uint32_t metaLen = 0, rleLen = 0;
            std::vector<uint8_t> metaBytes, rleBytes;
            if (r.readU32(metaLen) && r.readBytes(metaBytes, metaLen) &&
                r.readU32(rleLen) && r.readBytes(rleBytes, rleLen)) {
                LayerMeta meta;
                if (decodeLayerMeta(metaBytes, meta)) {
                    canvas_.createLayer(meta);
                    dirtyLayers = true;
                    dirtyCanvas = true;
                    if (!rleBytes.empty()) {
                        canvas_.setLayerPixelsRle(meta.layerId, rleBytes);
                        if (meta.ownerUserId != myUid) {
                            remoteDirtyCanvas = true;
                            markRemoteDirty(meta.layerId, 0, 0, canvas_.width(), canvas_.height());
                        }
                    } else if (meta.ownerUserId != myUid) {
                        remoteDirtyCanvas = true;
                    }
                }
            }
            break;
        }
        case MsgType::SnapshotTile: {
            TilePatchCmd cmd;
            if (decodeTilePatch(frame.payload, cmd)) {
                if (canvas_.applyTilePatch(cmd, 0, true)) {
                    dirtyCanvas = true;
                    const Layer* l = canvas_.findLayer(cmd.layerId);
                    if (l && l->meta.ownerUserId != myUid) {
                        remoteDirtyCanvas = true;
                        markRemoteDirty(cmd.layerId, cmd.x, cmd.y, cmd.w, cmd.h);
                    }
                }
            }
            break;
        }
        case MsgType::SnapshotEnd: {
            snapshotInProgress_.store(false, std::memory_order_release);
            dirtyLayers = true;
            dirtyCanvas = true;
            remoteDirtyCanvas = true;
            break;
        }
        case MsgType::LayerCreate: {
            LayerMeta meta;
            if (decodeLayerMeta(frame.payload, meta)) {
                if (canvas_.createLayer(meta)) {
                    dirtyLayers = true;
                    dirtyCanvas = true;
                    if (meta.ownerUserId != myUid) remoteDirtyCanvas = true;
                }
            }
            break;
        }
        case MsgType::LayerUpdate: {
            LayerMeta meta;
            if (decodeLayerMeta(frame.payload, meta)) {
                if (frame.header.userId == myUid && meta.clientOpId != 0) {
                    auto& curAck = lastAckedMetaOpIdByLayer_[meta.layerId];
                    if (meta.clientOpId > curAck) curAck = meta.clientOpId;
                }
                if (canvas_.updateLayer(meta)) {
                    dirtyLayers = true;
                    dirtyCanvas = true;
                    remoteDirtyCanvas = true;
                }
            }
            break;
        }
        case MsgType::LayerDelete: {
            ByteReader r(frame.payload);
            uint32_t layerId = 0;
            if (r.readU32(layerId) && canvas_.deleteLayer(layerId)) {
                recentRemoteEdits_.erase(layerId);
                lastAckedMetaOpIdByLayer_.erase(layerId);
                dirtyLayers = true;
                dirtyCanvas = true;
                remoteDirtyCanvas = true;
            }
            break;
        }
        case MsgType::LayerReorder: {
            std::vector<uint32_t> order;
            uint32_t reorderOpId = 0;
            if (decodeLayerReorder(frame.payload, order, &reorderOpId)) {
                const bool changed = canvas_.reorderLayers(order);
                ++lastReorderSeq_;
                lastReorderSenderUid_ = frame.header.userId;
                if (frame.header.userId == myUid && reorderOpId != 0 && reorderOpId > lastAckedReorderOpId_) {
                    lastAckedReorderOpId_ = reorderOpId;
                }
                if (changed) {
                    dirtyLayers = true;
                    dirtyCanvas = true;
                    if (frame.header.userId != myUid) remoteDirtyCanvas = true;
                }
            }
            break;
        }
        case MsgType::StrokeDabs: {
            StrokeDabsCmd cmd;
            if (decodeStrokeDabs(frame.payload, cmd)) {
                uint16_t dx = 0, dy = 0, dw = 0, dh = 0;
                if (canvas_.applyStrokeDabs(cmd, frame.header.userId, &dx, &dy, &dw, &dh)) {
                    dirtyCanvas = true;
                    if (frame.header.userId != myUid) {
                        remoteDirtyCanvas = true;
                        markRemoteDirty(cmd.layerId, dx, dy, dw, dh);
                        recordRecentRemoteEdit(cmd.layerId, dx, dy, dw, dh);
                        auto pit = peers_.find(frame.header.userId);
                        if (pit != peers_.end() && !cmd.dabs.empty()) {
                            pit->second.cursorLayerId  = cmd.layerId;
                            pit->second.cursorX        = cmd.dabs.back().x;
                            pit->second.cursorY        = cmd.dabs.back().y;
                            pit->second.isDrawing      = !cmd.strokeEnd;
                            pit->second.lastCursorTick = GetTickCount64();
                            dirtyPeers = true;
                        }
                    } else if (overlapsRecentRemoteEdit(cmd.layerId, dx, dy, dw, dh)) {
                        // Same-layer simultaneous overlap: reconcile local CSP to authoritative server pixels!
                        remoteDirtyCanvas = true;
                        markRemoteDirty(cmd.layerId, dx, dy, dw, dh);
                    }
                }
            }
            break;
        }
        case MsgType::TilePatch: {
            TilePatchCmd cmd;
            if (decodeTilePatch(frame.payload, cmd)) {
                bool bypass = (frame.header.userId == 0); // server undo/redo patch
                if (canvas_.applyTilePatch(cmd, frame.header.userId, bypass)) {
                    dirtyCanvas = true;
                    if (frame.header.userId != myUid) {
                        remoteDirtyCanvas = true;
                        markRemoteDirty(cmd.layerId, cmd.x, cmd.y, cmd.w, cmd.h);
                        recordRecentRemoteEdit(cmd.layerId, cmd.x, cmd.y, cmd.w, cmd.h);
                        auto pit = peers_.find(frame.header.userId);
                        if (pit != peers_.end()) {
                            const uint64_t nowTick = GetTickCount64();
                            // If we received an exact sub-pixel CursorMove recently, keep that smooth pen-tip
                            // coordinate instead of jumping to 64x64 tile centers during multi-tile bursts!
                            if (pit->second.lastExplicitCursorTick == 0 ||
                                (nowTick > pit->second.lastExplicitCursorTick &&
                                 (nowTick - pit->second.lastExplicitCursorTick) > 1000ULL)) {
                                pit->second.cursorLayerId  = cmd.layerId;
                                pit->second.cursorX        = static_cast<float>(cmd.x) + static_cast<float>(cmd.w) * 0.5f;
                                pit->second.cursorY        = static_cast<float>(cmd.y) + static_cast<float>(cmd.h) * 0.5f;
                            }
                            pit->second.isDrawing      = true;
                            pit->second.lastCursorTick = nowTick;
                            dirtyPeers = true;
                        }
                    } else if (overlapsRecentRemoteEdit(cmd.layerId, cmd.x, cmd.y, cmd.w, cmd.h)) {
                        // Same-layer simultaneous overlap: reconcile local CSP to authoritative server pixels!
                        remoteDirtyCanvas = true;
                        markRemoteDirty(cmd.layerId, cmd.x, cmd.y, cmd.w, cmd.h);
                    }
                }
            }
            break;
        }
        case MsgType::Pong: {
            ByteReader br(frame.payload);
            uint64_t sentUs = 0;
            if (br.readU64(sentUs)) {
                const uint64_t nowUs = static_cast<uint64_t>(
                    std::chrono::duration_cast<std::chrono::microseconds>(
                        std::chrono::steady_clock::now().time_since_epoch()).count());
                if (nowUs >= sentUs) {
                    const uint64_t diffUs = nowUs - sentUs;
                    int32_t sampleMs = static_cast<int32_t>((diffUs + 500ULL) / 1000ULL);
                    if (sampleMs < 1) sampleMs = 1;
                    if (sampleMs > 9999) sampleMs = 9999;
                    const int32_t prev = pingMs_.load(std::memory_order_acquire);
                    const int32_t smoothed = (prev < 0) ? sampleMs : ((prev * 2 + sampleMs + 1) / 3);
                    serverSupportsPong_.store(true, std::memory_order_release);
                    firstUnansweredPingMs_.store(0, std::memory_order_release);
                    lastPongTimeMs_.store(nowUs / 1000ULL, std::memory_order_release);
                    pingMs_.store(smoothed, std::memory_order_release);
                }
            }
            break;
        }
        case MsgType::CursorMove: {
            uint32_t lid = 0;
            float x = 0, y = 0;
            bool drawing = false;
            if (decodeCursorMove(frame.payload, lid, x, y, drawing)) {
                auto it = peers_.find(frame.header.userId);
                if (it != peers_.end()) {
                    const uint64_t nowTick = GetTickCount64();
                    const bool firstSample = (it->second.lastCursorTick == 0);
                    const bool moved = (std::abs(x - it->second.cursorX) >= 0.5f ||
                                        std::abs(y - it->second.cursorY) >= 0.5f);
                    const bool stateChanged = (drawing != it->second.isDrawing);
                    it->second.cursorLayerId = lid;
                    it->second.cursorX       = x;
                    it->second.cursorY       = y;
                    it->second.isDrawing     = drawing;
                    // Ignore duplicate identical stationary packets so a faded-out cursor never zombie-reappears!
                    if (firstSample || moved || stateChanged || drawing) {
                        it->second.lastCursorTick         = nowTick;
                        it->second.lastExplicitCursorTick = nowTick;
                        dirtyCanvas = true;
                        dirtyPeers  = true;
                    }
                }
            }
            break;
        }
        case MsgType::ProjectFileBegin: {
            std::string fname;
            uint32_t total = 0, crc = 0;
            if (decodeProjectFileBegin(frame.payload, fname, total, crc) &&
                !fname.empty() && total > 0 && total <= 256u * 1024u * 1024u) {
                rxProjectFileName_   = fname;
                rxProjectTotalBytes_ = total;
                rxProjectCrc32_      = crc;
                rxProjectReceived_   = 0;
                rxProjectBuf_.assign(total, 0);
                projProgName  = fname;
                projProgGot   = 0;
                projProgTotal = total;
            }
            break;
        }
        case MsgType::ProjectFileChunk: {
            uint32_t offset = 0;
            std::vector<uint8_t> chunk;
            if (decodeProjectFileChunk(frame.payload, offset, chunk) &&
                !rxProjectBuf_.empty() &&
                static_cast<uint64_t>(offset) + chunk.size() <= rxProjectBuf_.size()) {
                if (!chunk.empty()) {
                    std::memcpy(rxProjectBuf_.data() + offset, chunk.data(), chunk.size());
                    rxProjectReceived_ += static_cast<uint32_t>(chunk.size());
                }
                projProgName  = rxProjectFileName_;
                projProgGot   = std::min(rxProjectReceived_, rxProjectTotalBytes_);
                projProgTotal = rxProjectTotalBytes_;
                if (rxProjectReceived_ >= rxProjectTotalBytes_) {
                    uint32_t actualCrc = computeCrc32(rxProjectBuf_.data(), rxProjectBuf_.size());
                    if (actualCrc == rxProjectCrc32_) {
                        projDoneName  = rxProjectFileName_;
                        projDoneBytes = std::move(rxProjectBuf_);
                    } else {
                        errorMsg = "底稿校验失败: " + rxProjectFileName_;
                        rxProjectBuf_.clear();
                    }
                    rxProjectTotalBytes_ = 0;
                    rxProjectReceived_   = 0;
                }
            }
            break;
        }
        case MsgType::ErrorNotice: {
            ByteReader r(frame.payload);
            r.readString(errorMsg);
            if (errorMsg.find("房主已关闭房间") != std::string::npos) {
                closedByHost_.store(true, std::memory_order_release);
                closeConfirmCv_.notify_all();
            }
            break;
        }
        default:
            break;
        }
    }

    ClientCallbacks cb;
    {
        std::lock_guard<std::mutex> lock(stateMutex_);
        cb = callbacks_;
    }
    if (dirtyLayers && cb.onLayersChanged) cb.onLayersChanged();
    if (dirtyPeers && cb.onPeersChanged) cb.onPeersChanged();
    if (dirtyCanvas && cb.onCanvasDirty) cb.onCanvasDirty();
    if (remoteDirtyCanvas && cb.onRemoteCanvasDirty) cb.onRemoteCanvasDirty();
    if (!statusMsg.empty() && cb.onStatusChanged) cb.onStatusChanged(statusMsg);
    if (!errorMsg.empty() && cb.onError) cb.onError(errorMsg);
    if (!projProgName.empty() && cb.onProjectFileProgress) cb.onProjectFileProgress(projProgName, projProgGot, projProgTotal);
    if (!projDoneName.empty() && !projDoneBytes.empty() && cb.onProjectFileReceived) {
        cb.onProjectFileReceived(projDoneName, projDoneBytes);
    }
}

} // namespace cspdp
