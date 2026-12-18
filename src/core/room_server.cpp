#include "csp_paletea/room_server.h"

#include <algorithm>
#include <cstring>
#include <deque>
#include <unordered_set>

namespace cspdp {

namespace {

uint32_t pickPeerColor(uint8_t userId) {
    static const uint32_t kPalette[] = {
        0xFFEF5350, // Red
        0xFF42A5F5, // Blue
        0xFF66BB6A, // Green
        0xFFFFA726, // Orange
        0xFFAB47BC, // Purple
        0xFF26C6DA, // Cyan
        0xFFEC407A, // Pink
        0xFFD4E157  // Lime
    };
    return kPalette[(userId - 1) % (sizeof(kPalette) / sizeof(kPalette[0]))];
}

uint32_t parseDisplayNumberForPrefix(const std::string& name, const char* prefix) {
    const size_t n = std::strlen(prefix);
    if (name.size() <= n || name.compare(0, n, prefix) != 0) return 0;
    size_t i = n;
    uint32_t val = 0;
    bool hasDigit = false;
    while (i < name.size() && name[i] >= '0' && name[i] <= '9') {
        hasDigit = true;
        if (val > 1000000u) return 0;
        val = val * 10u + static_cast<uint32_t>(name[i] - '0');
        ++i;
    }
    if (!hasDigit || val == 0) return 0;
    if (i < name.size() && name[i] != ' ' && name[i] != '(') return 0;
    return val;
}

} // namespace

struct RoomServer::ClientConn {
    std::atomic<uintptr_t> sock{static_cast<uintptr_t>(kInvalidSocket)};
    uint8_t           userId     = 0;
    bool              handshaked = false;
    std::atomic<bool> closed{false};
    bool              closeAfterDrain = false;

    PaleteaSocket loadSock() const { return static_cast<PaleteaSocket>(sock.load(std::memory_order_acquire)); }
    void closeSockOnce() {
        PaleteaSocket s = static_cast<PaleteaSocket>(sock.exchange(static_cast<uintptr_t>(kInvalidSocket), std::memory_order_acq_rel));
        if (s != kInvalidSocket) {
            shutdownPaleteaSocket(s);
            closePaleteaSocket(s);
        }
    }

    std::mutex              queueMutex;
    std::condition_variable queueCv;
    std::deque<std::shared_ptr<const std::vector<uint8_t>>> highQueue;
    size_t                  highQueuedBytes = 0;
    // While snapshotPending==true (during off-lock RLE snapshot encoding), live broadcasts
    // buffer here in exact room order and are spliced strictly AFTER SnapshotEnd!
    bool                    snapshotPending = false;
    std::deque<std::shared_ptr<const std::vector<uint8_t>>> postSnapshotBuffer;
    size_t                  postSnapshotBufferedBytes = 0;
    std::unordered_map<uint8_t, std::shared_ptr<const std::vector<uint8_t>>> latestCursors;
    // Dedicated drop-oldest Pong slot: never blocked by snapshots/tiles and never triggers the 64 MiB cap!
    std::shared_ptr<const std::vector<uint8_t>> latestPong;

    // Zero-copy streaming of optional .clip base project file (low priority; never blocks live strokes!)
    std::shared_ptr<const std::vector<uint8_t>> bulkProjectBytes;
    size_t                  bulkProjectOffset = 0;

    std::thread             sendWorker;
};

namespace {
constexpr size_t kMaxHighQueuedBytesPerClient = 64 * 1024 * 1024; // 64 MiB steady-state backpressure cap
constexpr int    kSnapshotTileSize            = 256;              // <= 256 KiB raw per snapshot chunk (never hits 32 MiB!)
constexpr size_t kProjectChunkSize            = 256 * 1024;
} // namespace

RoomServer::RoomServer() {
    ensureSocketSubsystemInit();
}

RoomServer::~RoomServer() {
    stop();
}

void RoomServer::initRoomState(const RoomConfig& cfg) {
    std::lock_guard<std::mutex> lock(stateMutex_);
    canvas_.reset(cfg.canvasWidth, cfg.canvasHeight);
    nextSeq_        = 1;
    nextLayerId_    = 1;
    nextUserId_     = 1;
    hostUserId_     = 0;
    lastHostUserId_ = 0;
    lastNonEmptyTime_ = std::chrono::steady_clock::now();
    closedByHost_.store(false);
    incomingProjActive_ = false;
    incomingProjUserId_ = 0;
    incomingProjName_.clear();
    incomingProjTotal_ = 0;
    incomingProjCrc_   = 0;
    incomingProjGot_   = 0;
    incomingProjBytes_.clear();
    clients_.clear();
    peers_.clear();
    layerOwnerNickname_.clear();
    pendingUndo_.clear();
    if (!cfg.baseProjectBytes.empty() && !cfg.baseProjectFileName.empty()) {
        sharedBaseProjectBytes_ = std::make_shared<const std::vector<uint8_t>>(cfg.baseProjectBytes);
    } else {
        sharedBaseProjectBytes_.reset();
    }
}

bool RoomServer::start(const RoomConfig& cfg, std::string* outError) {
    stop();
    config_         = cfg;
    roomId_.clear();
    hostToken_      = 0;
    isRemoteServer_ = false;
    onClosedByHost_ = nullptr;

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
        if (outError) *outError = "Failed to bind room port (port may already be in use)";
        return false;
    }

    if (listen(s, SOMAXCONN) != 0) {
        closePaleteaSocket(s);
        if (outError) *outError = "Failed to listen on room socket";
        return false;
    }

    sockaddr_in boundAddr{};
    socklen_t boundLen = sizeof(boundAddr);
    if (getsockname(s, reinterpret_cast<sockaddr*>(&boundAddr), &boundLen) == 0) {
        boundPort_.store(ntohs(boundAddr.sin_port));
    } else {
        boundPort_.store(cfg.port);
    }

    initRoomState(cfg);

    listenSock_ = static_cast<uintptr_t>(s);
    running_.store(true);
    acceptThread_ = std::thread(&RoomServer::acceptLoop, this);
    return true;
}

bool RoomServer::startHeadless(const RoomConfig& cfg,
                               const std::string& roomId,
                               uint64_t hostToken,
                               std::function<void(const std::string&)> onClosedByHost) {
    stop();
    config_         = cfg;
    roomId_         = roomId;
    hostToken_      = hostToken;
    isRemoteServer_ = true;
    onClosedByHost_ = std::move(onClosedByHost);
    initRoomState(cfg);
    listenSock_ = static_cast<uintptr_t>(kInvalidSocket);
    running_.store(true);
    return true;
}

bool RoomServer::adoptSocketWithHello(PaleteaSocket sock, const Frame& helloFrame) {
    if (!running_.load() || closedByHost_.load() || sock == kInvalidSocket) {
        closePaleteaSocket(sock);
        return false;
    }
    setSocketNoDelay(sock);
    setSocketKeepAlive(sock);
    setSocketSendTimeoutMs(sock, 15000);
    setSocketRecvTimeoutMs(sock, 0);

    auto conn = std::make_shared<ClientConn>();
    conn->sock.store(static_cast<uintptr_t>(sock), std::memory_order_release);
    auto initHello = std::make_shared<Frame>(helloFrame);
    {
        std::lock_guard<std::mutex> lk(connsMutex_);
        if (!running_.load() || closedByHost_.load()) {
            conn->closeSockOnce();
            return false;
        }
        activeConns_.push_back(conn);
        ++activeClientLoops_;
    }
    std::thread(&RoomServer::clientLoop, this, conn, std::move(initHello)).detach();
    return true;
}

void RoomServer::stop(CanvasEngine* retiredCanvas) {
    bool wasRunning = running_.exchange(false);
    // Join acceptThread_ BEFORE closing listenSock_ so accept() never touches a closed handle!
    if (acceptThread_.joinable()) {
        acceptThread_.join();
    }
    PaleteaSocket ls = static_cast<PaleteaSocket>(listenSock_);
    if (ls != kInvalidSocket) {
        listenSock_ = static_cast<uintptr_t>(kInvalidSocket);
        closePaleteaSocket(ls);
    }

    std::vector<std::shared_ptr<ClientConn>> conns;
    {
        std::lock_guard<std::mutex> lock(stateMutex_);
        clients_.clear();
        peers_.clear();
        layerOwnerNickname_.clear();
        pendingUndo_.clear();
        sharedBaseProjectBytes_.reset();
    }
    {
        std::lock_guard<std::mutex> lk(connsMutex_);
        conns = activeConns_;
    }
    for (auto& c : conns) {
        c->closed.store(true, std::memory_order_release);
        c->queueCv.notify_all();
        // Only shutdown here to wake blocked recv/send; clientLoop owns closesocket AFTER sendWorker joins
        // so no thread can ever call Winsock on a closed handle (prevents Windows STATUS_INVALID_HANDLE!).
        PaleteaSocket cs = c->loadSock();
        if (cs != kInvalidSocket) {
            shutdownPaleteaSocket(cs);
        }
    }
    {
        std::unique_lock<std::mutex> lk(connsMutex_);
        connsCv_.wait(lk, [this]() { return activeClientLoops_ == 0; });
        activeConns_.clear();
    }
    for (auto& c : conns) {
        c->closeSockOnce();
    }
    if (retiredCanvas) {
        std::lock_guard<std::mutex> lock(stateMutex_);
        std::swap(*retiredCanvas, canvas_);
    }
    if (wasRunning) {
        boundPort_.store(0);
    }
}

uint64_t RoomServer::authoritativeStateHash() const {
    std::lock_guard<std::mutex> lock(stateMutex_);
    return canvas_.computeStateHash();
}

size_t RoomServer::connectedPeerCount() const {
    std::lock_guard<std::mutex> lock(stateMutex_);
    return peers_.size();
}

int64_t RoomServer::idleSeconds() const {
    std::lock_guard<std::mutex> lock(stateMutex_);
    if (!peers_.empty()) return 0;
    auto now = std::chrono::steady_clock::now();
    return std::chrono::duration_cast<std::chrono::seconds>(now - lastNonEmptyTime_).count();
}

void RoomServer::setNextUserIdForTest(uint8_t nextId) {
    std::lock_guard<std::mutex> lock(stateMutex_);
    nextUserId_ = (nextId == 0 || nextId == 255) ? 1 : nextId;
}

uint8_t RoomServer::allocateUserIdLocked() {
    auto advance = [](uint8_t v) -> uint8_t {
        uint8_t n = static_cast<uint8_t>(v + 1);
        return (n == 0 || n == 255) ? 1 : n;
    };
    uint8_t start = (nextUserId_ == 0 || nextUserId_ == 255) ? 1 : nextUserId_;

    // Pass 1: avoid any active peer ID as well as reserved offline host ID (lastHostUserId_)
    uint8_t cand = start;
    for (int i = 0; i < 254; ++i) {
        const bool inUse = (clients_.find(cand) != clients_.end()) ||
                           (peers_.find(cand) != peers_.end()) ||
                           (cand == hostUserId_) ||
                           (cand == lastHostUserId_);
        if (!inUse) {
            nextUserId_ = advance(cand);
            return cand;
        }
        cand = advance(cand);
    }

    // Pass 2: allow reusing offline lastHostUserId_ only if 253+ peers are genuinely online at once
    cand = start;
    for (int i = 0; i < 254; ++i) {
        const bool inUse = (clients_.find(cand) != clients_.end()) ||
                           (peers_.find(cand) != peers_.end());
        if (!inUse) {
            nextUserId_ = advance(cand);
            return cand;
        }
        cand = advance(cand);
    }
    return 0; // All 254 slots simultaneously online
}

bool RoomServer::enqueueHigh(const std::shared_ptr<ClientConn>& conn,
                             std::shared_ptr<const std::vector<uint8_t>> wireBytes,
                             bool allowSnapshotOverflow,
                             bool isSnapshotBuildFrame) {
    if (!conn || !wireBytes || conn->closed.load(std::memory_order_acquire)) return false;
    bool overflowed = false;
    bool shouldNotify = false;
    {
        std::lock_guard<std::mutex> lk(conn->queueMutex);
        if (conn->closed.load(std::memory_order_acquire)) return false;
        const size_t totalQueued = conn->highQueuedBytes + conn->postSnapshotBufferedBytes;
        if (!allowSnapshotOverflow &&
            totalQueued + wireBytes->size() > kMaxHighQueuedBytesPerClient) {
            overflowed = true;
            conn->closed.store(true, std::memory_order_release);
        } else if (conn->snapshotPending && !isSnapshotBuildFrame) {
            conn->postSnapshotBufferedBytes += wireBytes->size();
            conn->postSnapshotBuffer.push_back(std::move(wireBytes));
        } else {
            conn->highQueuedBytes += wireBytes->size();
            conn->highQueue.push_back(std::move(wireBytes));
            shouldNotify = true;
        }
    }
    if (shouldNotify || overflowed) {
        conn->queueCv.notify_one();
    }
    if (overflowed) {
        PaleteaSocket s = conn->loadSock();
        if (s != kInvalidSocket) shutdownPaleteaSocket(s);
        return false;
    }
    return true;
}

void RoomServer::enqueueCursor(const std::shared_ptr<ClientConn>& conn,
                               uint8_t senderUserId,
                               std::shared_ptr<const std::vector<uint8_t>> wireBytes) {
    if (!conn || !wireBytes || conn->closed.load(std::memory_order_acquire)) return;
    {
        std::lock_guard<std::mutex> lk(conn->queueMutex);
        if (conn->closed.load(std::memory_order_acquire)) return;
        conn->latestCursors[senderUserId] = std::move(wireBytes);
    }
    conn->queueCv.notify_one();
}

bool RoomServer::sendFrameToConn(const std::shared_ptr<ClientConn>& conn, const Frame& frame,
                                 bool allowSnapshotOverflow) {
    if (!conn || conn->closed.load(std::memory_order_acquire)) return false;
    auto wire = std::make_shared<const std::vector<uint8_t>>(encodeFrame(frame));
    if (frame.header.type == MsgType::CursorMove) {
        enqueueCursor(conn, frame.header.userId, std::move(wire));
        return true;
    }
    return enqueueHigh(conn, std::move(wire), allowSnapshotOverflow, allowSnapshotOverflow);
}

void RoomServer::broadcastFrameLocked(const Frame& frame, uint8_t excludeUserId) {
    auto wire = std::make_shared<const std::vector<uint8_t>>(encodeFrame(frame));
    const bool isCursor = (frame.header.type == MsgType::CursorMove);
    for (auto& kv : clients_) {
        if (kv.first == excludeUserId) continue;
        if (!kv.second->handshaked) continue;
        if (isCursor) {
            enqueueCursor(kv.second, frame.header.userId, wire);
        } else {
            enqueueHigh(kv.second, wire, false);
        }
    }
}

void RoomServer::acceptLoop() {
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

        setSocketNoDelay(cs);
        setSocketKeepAlive(cs);
        setSocketSendTimeoutMs(cs, 15000);

        auto conn = std::make_shared<ClientConn>();
        conn->sock.store(static_cast<uintptr_t>(cs), std::memory_order_release);
        {
            std::lock_guard<std::mutex> lk(connsMutex_);
            activeConns_.push_back(conn);
            ++activeClientLoops_;
        }
        std::thread(&RoomServer::clientLoop, this, conn, nullptr).detach();
    }
}

void RoomServer::clientSendLoop(std::shared_ptr<ClientConn> conn) {
    while (true) {
        std::shared_ptr<const std::vector<uint8_t>> pkt;
        bool shouldCloseNow = false;
        {
            std::unique_lock<std::mutex> lk(conn->queueMutex);
            conn->queueCv.wait(lk, [&]() {
                return conn->closed.load(std::memory_order_acquire) ||
                       conn->latestPong != nullptr ||
                       !conn->highQueue.empty() ||
                       !conn->latestCursors.empty() ||
                       (conn->bulkProjectBytes && conn->bulkProjectOffset < conn->bulkProjectBytes->size()) ||
                       conn->closeAfterDrain;
            });
            if (conn->closed.load(std::memory_order_acquire)) break;

            if (conn->latestPong) {
                pkt = std::move(conn->latestPong);
            } else if (!conn->highQueue.empty()) {
                pkt = std::move(conn->highQueue.front());
                conn->highQueue.pop_front();
                conn->highQueuedBytes -= pkt->size();
            } else if (!conn->latestCursors.empty()) {
                auto it = conn->latestCursors.begin();
                pkt = std::move(it->second);
                conn->latestCursors.erase(it);
            } else if (conn->bulkProjectBytes && conn->bulkProjectOffset < conn->bulkProjectBytes->size()) {
                const size_t total = conn->bulkProjectBytes->size();
                const size_t off   = conn->bulkProjectOffset;
                const size_t chunkLen = std::min(kProjectChunkSize, total - off);
                conn->bulkProjectOffset += chunkLen;
                auto bytesRef = conn->bulkProjectBytes;
                lk.unlock();

                Frame pc;
                pc.header.type = MsgType::ProjectFileChunk;
                pc.header.seq  = 0;
                pc.payload     = encodeProjectFileChunk(static_cast<uint32_t>(off),
                                                        bytesRef->data() + off, chunkLen);
                std::vector<uint8_t> wire = encodeFrame(pc);
                PaleteaSocket s = conn->loadSock();
                if (s == kInvalidSocket || !sendAllPaleteaSocket(s, wire.data(), wire.size())) {
                    conn->closed.store(true, std::memory_order_release);
                    if (s != kInvalidSocket) shutdownPaleteaSocket(s);
                    break;
                }
                continue;
            } else if (conn->closeAfterDrain) {
                shouldCloseNow = true;
            }
        }
        if (shouldCloseNow) {
            conn->closed.store(true, std::memory_order_release);
            PaleteaSocket s = conn->loadSock();
            if (s != kInvalidSocket) shutdownPaleteaSocket(s);
            break;
        }
        if (pkt && !pkt->empty()) {
            PaleteaSocket s = conn->loadSock();
            if (s == kInvalidSocket || !sendAllPaleteaSocket(s, pkt->data(), pkt->size())) {
                conn->closed.store(true, std::memory_order_release);
                if (s != kInvalidSocket) shutdownPaleteaSocket(s);
                break;
            }
        }
    }
}

void RoomServer::clientLoop(std::shared_ptr<ClientConn> conn, std::shared_ptr<Frame> initialHello) {
    conn->sendWorker = std::thread(&RoomServer::clientSendLoop, this, conn);

    if (initialHello && running_.load() && !conn->closed.load(std::memory_order_acquire)) {
        handleClientFrame(conn, *initialHello);
    }

    auto shouldStop = [&]() {
        return !running_.load(std::memory_order_acquire) || conn->closed.load(std::memory_order_acquire);
    };
    uint8_t headerBuf[kWireHeaderSize];
    while (!shouldStop()) {
        PaleteaSocket s = conn->loadSock();
        if (s == kInvalidSocket) break;
        if (!recvAllPaleteaSocketWhile(s, headerBuf, kWireHeaderSize, shouldStop)) {
            break;
        }
        Frame frame;
        if (!decodeFrameHeader(headerBuf, frame.header)) {
            break;
        }
        if (frame.header.payloadSize > 0) {
            frame.payload.resize(frame.header.payloadSize);
            if (!recvAllPaleteaSocketWhile(s, frame.payload.data(), frame.header.payloadSize, shouldStop)) {
                break;
            }
        }
        if (frame.header.type == MsgType::Ping) {
            if (conn->userId != 0 && frame.payload.size() == sizeof(uint64_t)) {
                Frame pong;
                pong.header.type   = MsgType::Pong;
                pong.header.userId = conn->userId;
                pong.header.seq    = 0;
                pong.payload       = frame.payload;
                auto wire = std::make_shared<const std::vector<uint8_t>>(encodeFrame(pong));
                {
                    std::lock_guard<std::mutex> lk(conn->queueMutex);
                    if (!conn->closed.load(std::memory_order_acquire)) {
                        conn->latestPong = std::move(wire);
                    }
                }
                conn->queueCv.notify_one();
            }
            continue;
        }
        handleClientFrame(conn, frame);
    }

    conn->closed.store(true, std::memory_order_release);
    conn->queueCv.notify_all();
    {
        PaleteaSocket s = conn->loadSock();
        if (s != kInvalidSocket) shutdownPaleteaSocket(s);
    }
    // Remove from active room membership BEFORE joining sendWorker (which may wait on a stalled TCP send)
    // so an immediate reconnect sees the old session as offline and cleanly reclaims its layers!
    if (conn->userId != 0) {
        removeClient(conn->userId);
    }
    if (conn->sendWorker.joinable()) {
        conn->sendWorker.join();
    }
    conn->closeSockOnce();

    {
        std::lock_guard<std::mutex> lk(connsMutex_);
        activeConns_.erase(std::remove(activeConns_.begin(), activeConns_.end(), conn), activeConns_.end());
        if (activeClientLoops_ > 0) --activeClientLoops_;
    }
    connsCv_.notify_all();
}

uint32_t RoomServer::nextAvailableDisplayNumberLocked(bool isFolder) const {
    std::unordered_set<uint32_t> used;
    for (const Layer& l : canvas_.layers()) {
        if (l.meta.isFolder != isFolder) continue;
        uint32_t num = 0;
        if (isFolder) {
            num = parseDisplayNumberForPrefix(l.meta.name, "文件夹 ");
            if (num == 0) num = parseDisplayNumberForPrefix(l.meta.name, "图层组 ");
            if (num == 0) num = parseDisplayNumberForPrefix(l.meta.name, "Folder ");
        } else {
            num = parseDisplayNumberForPrefix(l.meta.name, "图层 ");
            if (num == 0) num = parseDisplayNumberForPrefix(l.meta.name, "Layer ");
        }
        if (num > 0) used.insert(num);
    }
    uint32_t candidate = 1;
    while (used.count(candidate) > 0) ++candidate;
    return candidate;
}

void RoomServer::removeClient(uint8_t userId) {
    std::lock_guard<std::mutex> lock(stateMutex_);
    auto it = clients_.find(userId);
    if (it == clients_.end()) return;
    clients_.erase(it);
    peers_.erase(userId);
    pendingUndo_.erase(userId);
    if (isRemoteServer_ && hostUserId_ == userId) {
        lastHostUserId_ = userId;
        hostUserId_ = 0; // Host temporarily left; can reclaim anytime with hostToken_!
    }
    if (peers_.empty()) {
        lastNonEmptyTime_ = std::chrono::steady_clock::now();
    }

    Frame left;
    left.header.type = MsgType::PeerLeft;
    left.header.userId = userId;
    left.header.seq = nextSeq_++;
    broadcastFrameLocked(left);
}

void RoomServer::handleClientFrame(const std::shared_ptr<ClientConn>& conn, const Frame& frame) {
    std::unique_lock<std::mutex> lock(stateMutex_);

    if (!conn->handshaked) {
        if (frame.header.type != MsgType::Hello) return;
        HelloExt hello;
        if (!decodeHelloExt(frame.payload, hello)) return;

        const bool isInitialRemoteCreate = (isRemoteServer_ && hello.createRoom && hostUserId_ == 0 && lastHostUserId_ == 0);
        const bool isReturningHost       = (isRemoteServer_ && hostToken_ != 0 && hello.hostToken == hostToken_);

        if (!isInitialRemoteCreate && !isReturningHost &&
            !config_.password.empty() && hello.password != config_.password) {
            Frame err;
            err.header.type = MsgType::ErrorNotice;
            ByteWriter w;
            w.writeString("房间密码错误");
            err.payload = w.take();
            sendFrameToConn(conn, err);
            {
                std::lock_guard<std::mutex> lk(conn->queueMutex);
                conn->closeAfterDrain = true;
            }
            conn->queueCv.notify_one();
            return;
        }

        const bool supportsChunkedSnapshot = ((hello.clientCaps & kClientCapChunkedSnapshot) != 0);
        const bool isReconnectJoin         = ((hello.clientCaps & kClientCapReconnect) != 0);

        std::string nickname = hello.nickname;
        if (nickname.empty()) nickname = "画师";
        uint8_t uid = allocateUserIdLocked();
        if (uid == 0) {
            Frame err;
            err.header.type = MsgType::ErrorNotice;
            ByteWriter w;
            w.writeString("房间人数已满");
            err.payload = w.take();
            sendFrameToConn(conn, err);
            {
                std::lock_guard<std::mutex> lk(conn->queueMutex);
                conn->closeAfterDrain = true;
            }
            conn->queueCv.notify_one();
            return;
        }

        if (isRemoteServer_) {
            if (isInitialRemoteCreate || isReturningHost) {
                hostUserId_ = uid;
            }
        } else {
            if (hostUserId_ == 0) hostUserId_ = uid;
        }

        conn->userId = uid;
        lastNonEmptyTime_ = std::chrono::steady_clock::now();

        PeerInfo peer;
        peer.userId = uid;
        peer.colorTag = pickPeerColor(uid);
        peer.nickname = nickname;
        peers_[uid] = peer;

        // Reclaim offline personal layer(s) when:
        //   (a) auto-reconnecting after a brief network drop, OR
        //   (b) host returning to a persistent remote-server room with hostToken, OR
        //   (c) any peer returning to a persistent remote-server room with the same offline nickname
        bool reclaimedExistingLayer = false;
        std::vector<LayerMeta> reclaimedUpdates;
        if (isReturningHost && lastHostUserId_ != 0 && clients_.find(lastHostUserId_) == clients_.end()) {
            for (const Layer& existing : canvas_.layers()) {
                if (existing.meta.ownerUserId == lastHostUserId_) {
                    LayerMeta updated = existing.meta;
                    updated.ownerUserId = uid;
                    if (canvas_.updateLayer(updated)) {
                        layerOwnerNickname_[updated.layerId] = nickname;
                        reclaimedUpdates.push_back(std::move(updated));
                        reclaimedExistingLayer = true;
                    }
                }
            }
            if (reclaimedExistingLayer) {
                lastHostUserId_ = uid;
            }
        }
        if (!reclaimedExistingLayer && (isReconnectJoin || isRemoteServer_)) {
            const std::string suffix = " (" + nickname + ")";
            for (const Layer& existing : canvas_.layers()) {
                if (existing.meta.ownerUserId == 0 || existing.meta.ownerUserId == uid) continue;
                if (lastHostUserId_ != 0 && existing.meta.ownerUserId == lastHostUserId_) continue;
                if (clients_.find(existing.meta.ownerUserId) != clients_.end()) continue; // still online
                auto nickIt = layerOwnerNickname_.find(existing.meta.layerId);
                const bool matchedRecordedOwner = (nickIt != layerOwnerNickname_.end() && nickIt->second == nickname);
                const bool matchedNameSuffix =
                    (existing.meta.name.size() >= suffix.size() &&
                     existing.meta.name.compare(existing.meta.name.size() - suffix.size(), suffix.size(), suffix) == 0);
                if (matchedRecordedOwner || matchedNameSuffix) {
                    LayerMeta updated = existing.meta;
                    updated.ownerUserId = uid;
                    if (canvas_.updateLayer(updated)) {
                        layerOwnerNickname_[updated.layerId] = nickname;
                        reclaimedUpdates.push_back(std::move(updated));
                        reclaimedExistingLayer = true;
                    }
                }
            }
        }

        // Capture exact room state snapshot under stateMutex_ (fast memcpy only; ZERO RLE under lock!)
        const uint16_t snapW = canvas_.width();
        const uint16_t snapH = canvas_.height();
        std::vector<Layer> snapshotLayers = canvas_.layers();
        const uint32_t welcomeSeq   = nextSeq_++;
        const uint32_t snapBeginSeq = nextSeq_++;
        const uint32_t snapEndSeq   = nextSeq_++;
        const bool sendBaseProject  = (!isReconnectJoin && !isInitialRemoteCreate &&
                                       (isRemoteServer_ || uid != hostUserId_) &&
                                       sharedBaseProjectBytes_ &&
                                       !sharedBaseProjectBytes_->empty() && !config_.baseProjectFileName.empty());
        const uint32_t projBeginSeq = sendBaseProject ? (nextSeq_++) : 0;
        const std::string projFileName = sendBaseProject ? config_.baseProjectFileName : std::string();
        auto projBytesRef = sendBaseProject ? sharedBaseProjectBytes_ : std::shared_ptr<const std::vector<uint8_t>>();

        // Pause live broadcasts into conn->postSnapshotBuffer until off-lock snapshot encoding finishes!
        {
            std::lock_guard<std::mutex> lk(conn->queueMutex);
            conn->snapshotPending = true;
        }

        // 1. Enqueue Welcome & PeerJoined immediately so RoomClient::connectToRoom never blocks waiting for RLE!
        {
            WelcomeExt wext;
            wext.userId         = uid;
            wext.hostUserId     = hostUserId_;
            wext.width          = snapW;
            wext.height         = snapH;
            wext.roomName       = config_.roomName;
            wext.roomId         = roomId_;
            wext.hostToken      = (isRemoteServer_ && uid == hostUserId_) ? hostToken_ : 0;
            wext.isRemoteServer = isRemoteServer_;
            wext.welcomeHasProjectMeta = true;
            if (!config_.baseProjectFileName.empty() && !config_.baseProjectBytes.empty()) {
                wext.hasBaseProject      = true;
                wext.baseProjectFileName = config_.baseProjectFileName;
                wext.baseProjectCrc32    = computeCrc32(config_.baseProjectBytes.data(), config_.baseProjectBytes.size());
            } else if (incomingProjActive_ && !incomingProjName_.empty()) {
                wext.hasBaseProject      = true;
                wext.baseProjectFileName = incomingProjName_;
                wext.baseProjectCrc32    = incomingProjCrc_;
            }

            Frame welcome;
            welcome.header.type = MsgType::Welcome;
            welcome.header.userId = uid;
            welcome.header.seq = welcomeSeq;
            welcome.payload = encodeWelcomeExt(wext);
            sendFrameToConn(conn, welcome, true);

            for (const auto& kv : peers_) {
                Frame pj;
                pj.header.type = MsgType::PeerJoined;
                pj.header.userId = kv.first;
                pj.header.seq = welcomeSeq;
                pj.payload = encodePeerJoined(kv.second);
                sendFrameToConn(conn, pj, true);
            }
        }

        // 2. Register newcomer in clients_ NOW so broadcasts for seq > snapEndSeq buffer into postSnapshotBuffer!
        conn->handshaked = true;
        clients_[uid] = conn;

        // 3. Broadcast PeerJoined (and any reclaimed layer ownership updates) to existing peers
        {
            Frame pj;
            pj.header.type = MsgType::PeerJoined;
            pj.header.userId = uid;
            pj.header.seq = nextSeq_++;
            pj.payload = encodePeerJoined(peer);
            broadcastFrameLocked(pj, uid);

            for (const auto& upd : reclaimedUpdates) {
                Frame lu;
                lu.header.type = MsgType::LayerUpdate;
                lu.header.userId = uid;
                lu.header.seq = nextSeq_++;
                lu.payload = encodeLayerMeta(upd);
                broadcastFrameLocked(lu, uid);
            }
        }

        // 4. Auto-create a personal collaborative layer for this peer (skip if reconnecting peer reclaimed theirs!)
        const bool shouldAutoCreate = config_.autoCreatePeerLayer &&
                                      !reclaimedExistingLayer &&
                                      (uid != hostUserId_ || config_.autoCreateHostLayer);
        if (shouldAutoCreate) {
            LayerMeta lm;
            lm.layerId = nextLayerId_++;
            lm.ownerUserId = uid;
            lm.opacity = 255;
            lm.blendMode = BlendMode::Normal;
            lm.visible = true;
            lm.locked = false;
            lm.allowOthersEdit = true; // Others can also draw on this layer!
            lm.name = "图层 " + std::to_string(nextAvailableDisplayNumberLocked(false)) + " (" + nickname + ")";
            canvas_.createLayer(lm);
            layerOwnerNickname_[lm.layerId] = nickname;

            Frame lc;
            lc.header.type = MsgType::LayerCreate;
            lc.header.userId = uid;
            lc.header.seq = nextSeq_++;
            lc.payload = encodeLayerMeta(lm);
            broadcastFrameLocked(lc);
        }

        // Release stateMutex_ BEFORE running RLE compression so active peers have 0ms stall!
        lock.unlock();

        // 5. Encode & enqueue canvas snapshot completely OUTSIDE stateMutex_!
        bool legacyTooLarge = false;
        {
            Frame sb;
            sb.header.type = MsgType::SnapshotBegin;
            sb.header.seq  = snapBeginSeq;
            ByteWriter w;
            w.writeU16(snapW);
            w.writeU16(snapH);
            w.writeU32(static_cast<uint32_t>(snapshotLayers.size()));
            sb.payload = w.take();
            sendFrameToConn(conn, sb, true);

            if (supportsChunkedSnapshot) {
                std::vector<uint8_t> chunkBuf;
                for (const Layer& layer : snapshotLayers) {
                    if (conn->closed.load(std::memory_order_acquire)) break;
                    Frame sl;
                    sl.header.type = MsgType::SnapshotLayer;
                    sl.header.seq  = snapBeginSeq;
                    std::vector<uint8_t> metaBytes = encodeLayerMeta(layer.meta);
                    ByteWriter lw;
                    lw.writeU32(static_cast<uint32_t>(metaBytes.size()));
                    lw.writeBytes(metaBytes.data(), metaBytes.size());
                    lw.writeU32(0u); // Pixels follow via SnapshotTile chunks
                    sl.payload = lw.take();
                    sendFrameToConn(conn, sl, true);

                    if (layer.meta.isFolder || layer.pixels.empty()) continue;
                    // Group allocated 64x64 sparse tiles into 256x256 snapshot blocks (O(painted tiles), 0ms on blank layers!)
                    std::unordered_map<uint32_t, bool> nonEmptyBlocks;
                    for (const auto& kv : layer.pixels.tiles()) {
                        const uint16_t gx = static_cast<uint16_t>(SparseTileSurface::keyTileX(kv.first) * SparseTileSurface::kTileDim);
                        const uint16_t gy = static_cast<uint16_t>(SparseTileSurface::keyTileY(kv.first) * SparseTileSurface::kTileDim);
                        if (gx >= snapW || gy >= snapH) continue;
                        const uint16_t bx = static_cast<uint16_t>(gx / kSnapshotTileSize);
                        const uint16_t by = static_cast<uint16_t>(gy / kSnapshotTileSize);
                        nonEmptyBlocks[(static_cast<uint32_t>(by) << 16) | bx] = true;
                    }
                    std::vector<uint32_t> sortedBlocks;
                    sortedBlocks.reserve(nonEmptyBlocks.size());
                    for (const auto& kv : nonEmptyBlocks) sortedBlocks.push_back(kv.first);
                    std::sort(sortedBlocks.begin(), sortedBlocks.end());

                    for (uint32_t bKey : sortedBlocks) {
                        if (conn->closed.load(std::memory_order_acquire)) break;
                        const uint16_t tx = static_cast<uint16_t>((bKey & 0xFFFFu) * kSnapshotTileSize);
                        const uint16_t ty = static_cast<uint16_t>(((bKey >> 16) & 0xFFFFu) * kSnapshotTileSize);
                        if (tx >= snapW || ty >= snapH) continue;
                        const uint16_t tw = static_cast<uint16_t>(std::min<int>(kSnapshotTileSize, snapW - tx));
                        const uint16_t th = static_cast<uint16_t>(std::min<int>(kSnapshotTileSize, snapH - ty));

                        chunkBuf.resize(static_cast<size_t>(tw) * th * 4);
                        layer.pixels.readRectRGBA(tx, ty, tw, th, chunkBuf.data());
                        if (SparseTileSurface::isBufferAllZero(chunkBuf.data(), chunkBuf.size())) continue;

                        TilePatchCmd tc;
                        tc.layerId = layer.meta.layerId;
                        tc.x = tx; tc.y = ty; tc.w = tw; tc.h = th;
                        tc.rleRGBA = rleEncodeRGBA(chunkBuf.data(), static_cast<size_t>(tw) * th);

                        Frame st;
                        st.header.type = MsgType::SnapshotTile;
                        st.header.seq  = snapBeginSeq;
                        st.payload     = encodeTilePatch(tc);
                        sendFrameToConn(conn, st, true);
                    }
                }
            } else {
                // Backward compatibility for legacy clients (no kClientCapChunkedSnapshot):
                // Encode inline SnapshotLayer when it fits under kMaxFramePayload; if a huge dense layer
                // exceeds the 32 MiB legacy frame cap, send an explicit upgrade notice instead of silently dropping pixels!
                std::vector<uint8_t> legacyFullBuf;
                for (const Layer& layer : snapshotLayers) {
                    if (conn->closed.load(std::memory_order_acquire)) break;
                    std::vector<uint8_t> metaBytes = encodeLayerMeta(layer.meta);
                    std::vector<uint8_t> rle;
                    if (!layer.meta.isFolder) {
                        layer.pixels.readFullRGBA(snapW, snapH, legacyFullBuf);
                        // Legacy caps=0 clients only decode classic pixel RLE (not PZ01)
                        rle = rleEncodeRGBA(legacyFullBuf.data(), static_cast<size_t>(snapW) * snapH, false);
                    }
                    const size_t totalPayload = 8u + metaBytes.size() + rle.size();
                    if (totalPayload > kMaxFramePayload) {
                        legacyTooLarge = true;
                        break;
                    }
                    Frame sl;
                    sl.header.type = MsgType::SnapshotLayer;
                    sl.header.seq  = snapBeginSeq;
                    ByteWriter lw;
                    lw.writeU32(static_cast<uint32_t>(metaBytes.size()));
                    lw.writeBytes(metaBytes.data(), metaBytes.size());
                    lw.writeU32(static_cast<uint32_t>(rle.size()));
                    lw.writeBytes(rle.data(), rle.size());
                    sl.payload = lw.take();
                    sendFrameToConn(conn, sl, true);
                }
            }

            if (legacyTooLarge) {
                Frame err;
                err.header.type = MsgType::ErrorNotice;
                err.header.seq  = snapEndSeq;
                ByteWriter ew;
                ew.writeString("当前画布过大，请更新插件版本后再加入房间");
                err.payload = ew.take();
                sendFrameToConn(conn, err, true);
                {
                    std::lock_guard<std::mutex> lk(conn->queueMutex);
                    conn->postSnapshotBuffer.clear();
                    conn->postSnapshotBufferedBytes = 0;
                    conn->snapshotPending = false;
                    conn->closeAfterDrain = true;
                }
                conn->queueCv.notify_one();
                return;
            }

            Frame se;
            se.header.type = MsgType::SnapshotEnd;
            se.header.seq  = snapEndSeq;
            sendFrameToConn(conn, se, true);
        }

        // 6. Enqueue ProjectFileBegin + splice all buffered live broadcasts strictly AFTER SnapshotEnd!
        if (sendBaseProject && projBytesRef) {
            const uint32_t totalBytes = static_cast<uint32_t>(projBytesRef->size());
            const uint32_t crc32      = computeCrc32(projBytesRef->data(), totalBytes);
            Frame pb;
            pb.header.type = MsgType::ProjectFileBegin;
            pb.header.seq  = projBeginSeq;
            pb.payload     = encodeProjectFileBegin(projFileName, totalBytes, crc32);
            sendFrameToConn(conn, pb, true);
        }
        {
            std::lock_guard<std::mutex> lk(conn->queueMutex);
            while (!conn->postSnapshotBuffer.empty()) {
                auto& pkt = conn->postSnapshotBuffer.front();
                conn->highQueuedBytes += pkt->size();
                conn->highQueue.push_back(std::move(pkt));
                conn->postSnapshotBuffer.pop_front();
            }
            conn->postSnapshotBufferedBytes = 0;
            conn->snapshotPending = false;
            if (sendBaseProject && projBytesRef) {
                conn->bulkProjectBytes  = projBytesRef;
                conn->bulkProjectOffset = 0;
            }
        }
        conn->queueCv.notify_one();
        return;
    }

    const uint8_t uid = conn->userId;

    switch (frame.header.type) {
    case MsgType::LayerCreate: {
        LayerMeta meta;
        if (!decodeLayerMeta(frame.payload, meta)) break;
        meta.layerId = nextLayerId_++;
        meta.ownerUserId = uid;
        if (meta.parentLayerId != 0) {
            const Layer* parent = canvas_.findLayer(meta.parentLayerId);
            if (!parent || !parent->meta.isFolder) {
                meta.parentLayerId = 0;
            }
        } else if (!meta.treePath.empty()) {
            // Host bulk-imports an existing project tree in pre-order (parent folders arrive before children)
            // before server IDs are assigned, so child layers initially arrive with parentLayerId=0 and their
            // exact treePath (e.g. "0:FolderA/1:SubFolder/0:Layer1"). Resolve the deepest matching folder!
            uint32_t bestParentId = 0;
            size_t   bestPathLen  = 0;
            for (const auto& existing : canvas_.layers()) {
                if (!existing.meta.isFolder || existing.meta.ownerUserId != uid || existing.meta.treePath.empty()) continue;
                const std::string& fp = existing.meta.treePath;
                if (meta.treePath.size() > fp.size() + 1 &&
                    meta.treePath[fp.size()] == '/' &&
                    meta.treePath.compare(0, fp.size(), fp) == 0 &&
                    fp.size() >= bestPathLen) {
                    bestPathLen  = fp.size();
                    bestParentId = existing.meta.layerId;
                }
            }
            if (bestParentId != 0) {
                meta.parentLayerId = bestParentId;
            }
        }
        if (meta.name.empty()) {
            std::string creatorNick = "画师" + std::to_string(uid);
            auto pit = peers_.find(uid);
            if (pit != peers_.end() && !pit->second.nickname.empty()) {
                creatorNick = pit->second.nickname;
            }
            const char* prefix = meta.isFolder ? "文件夹 " : "图层 ";
            meta.name = std::string(prefix) +
                        std::to_string(nextAvailableDisplayNumberLocked(meta.isFolder)) +
                        " (" + creatorNick + ")";
        }
        if (canvas_.createLayer(meta)) {
            auto pit = peers_.find(uid);
            if (pit != peers_.end() && !pit->second.nickname.empty()) {
                layerOwnerNickname_[meta.layerId] = pit->second.nickname;
            }
            Frame out;
            out.header.type = MsgType::LayerCreate;
            out.header.userId = uid;
            out.header.seq = nextSeq_++;
            out.payload = encodeLayerMeta(meta);
            broadcastFrameLocked(out);
        }
        break;
    }
    case MsgType::LayerUpdate: {
        LayerMeta meta;
        if (!decodeLayerMeta(frame.payload, meta)) break;
        const Layer* existing = canvas_.findLayer(meta.layerId);
        if (!existing) break;
        // Owner or host can always update layer metadata; collaborators can toggle visibility
        if (existing->meta.ownerUserId == uid || uid == hostUserId_ || existing->meta.allowOthersEdit) {
            meta.ownerUserId = existing->meta.ownerUserId;
            if (meta.treePath.empty() && !existing->meta.treePath.empty()) {
                meta.treePath = existing->meta.treePath;
            }
            if (canvas_.updateLayer(meta)) {
                Frame out;
                out.header.type = MsgType::LayerUpdate;
                out.header.userId = uid;
                out.header.seq = nextSeq_++;
                out.payload = encodeLayerMeta(meta);
                broadcastFrameLocked(out);
            }
        }
        break;
    }
    case MsgType::LayerDelete: {
        ByteReader r(frame.payload);
        uint32_t layerId = 0;
        if (!r.readU32(layerId)) break;
        const Layer* existing = canvas_.findLayer(layerId);
        if (!existing) break;
        if (!existing->meta.isFolder) {
            size_t rasterCount = 0;
            for (const Layer& l : canvas_.layers()) {
                if (!l.meta.isFolder) ++rasterCount;
            }
            if (rasterCount <= 1) break; // keep at least 1 raster layer
        }
        if (existing->meta.ownerUserId == uid || uid == hostUserId_) {
            if (canvas_.deleteLayer(layerId)) {
                layerOwnerNickname_.erase(layerId);
                Frame out;
                out.header.type = MsgType::LayerDelete;
                out.header.userId = uid;
                out.header.seq = nextSeq_++;
                out.payload = frame.payload;
                broadcastFrameLocked(out);
            }
        }
        break;
    }
    case MsgType::LayerReorder: {
        std::vector<uint32_t> order;
        if (!decodeLayerReorder(frame.payload, order)) break;
        if (canvas_.reorderLayers(order)) {
            Frame out;
            out.header.type = MsgType::LayerReorder;
            out.header.userId = uid;
            out.header.seq = nextSeq_++;
            out.payload = frame.payload;
            broadcastFrameLocked(out);
        }
        break;
    }
    case MsgType::StrokeDabs: {
        StrokeDabsCmd cmd;
        if (!decodeStrokeDabs(frame.payload, cmd)) break;
        if (!canvas_.canEditLayer(cmd.layerId, uid)) break;

        if (cmd.strokeStart || pendingUndo_.find(uid) == pendingUndo_.end() ||
            pendingUndo_[uid].layerId != cmd.layerId) {
            PendingStrokeUndo pu;
            pu.layerId = cmd.layerId;
            if (const Layer* l = canvas_.findLayer(cmd.layerId)) {
                pu.beforeLayer = l->pixels;
                pu.hasBefore   = true;
            }
            pendingUndo_[uid] = std::move(pu);
        }

        uint16_t dx = 0, dy = 0, dw = 0, dh = 0;
        if (canvas_.applyStrokeDabs(cmd, uid, &dx, &dy, &dw, &dh)) {
            auto it = pendingUndo_.find(uid);
            if (it != pendingUndo_.end() && it->second.layerId == cmd.layerId) {
                if (dw > 0 && dh > 0) {
                    it->second.minX = std::min(it->second.minX, static_cast<int>(dx));
                    it->second.minY = std::min(it->second.minY, static_cast<int>(dy));
                    it->second.maxX = std::max(it->second.maxX, static_cast<int>(dx + dw - 1));
                    it->second.maxY = std::max(it->second.maxY, static_cast<int>(dy + dh - 1));
                }
                if (cmd.strokeEnd) {
                    if (it->second.maxX >= it->second.minX && it->second.maxY >= it->second.minY &&
                        it->second.hasBefore) {
                        uint16_t rx = static_cast<uint16_t>(it->second.minX);
                        uint16_t ry = static_cast<uint16_t>(it->second.minY);
                        uint16_t rw = static_cast<uint16_t>(it->second.maxX - it->second.minX + 1);
                        uint16_t rh = static_cast<uint16_t>(it->second.maxY - it->second.minY + 1);

                        std::vector<uint8_t> beforeRect(static_cast<size_t>(rw) * rh * 4);
                        it->second.beforeLayer.readRectRGBA(rx, ry, rw, rh, beforeRect.data());
                        std::vector<uint8_t> beforeRle = rleEncodeRGBA(beforeRect.data(), static_cast<size_t>(rw) * rh);
                        std::vector<uint8_t> afterRle;
                        canvas_.extractRegionRle(cmd.layerId, rx, ry, rw, rh, afterRle);
                        canvas_.recordUndo(uid, cmd.layerId, rx, ry, rw, rh,
                                           std::move(beforeRle), std::move(afterRle));
                    }
                    pendingUndo_.erase(it);
                }
            }

            Frame out;
            out.header.type = MsgType::StrokeDabs;
            out.header.userId = uid;
            out.header.seq = nextSeq_++;
            out.payload = frame.payload;
            broadcastFrameLocked(out);
        }
        break;
    }
    case MsgType::TilePatch: {
        TilePatchCmd cmd;
        if (!decodeTilePatch(frame.payload, cmd)) break;
        if (!canvas_.canEditLayer(cmd.layerId, uid)) break;
        std::vector<uint8_t> beforeRle;
        canvas_.extractRegionRle(cmd.layerId, cmd.x, cmd.y, cmd.w, cmd.h, beforeRle);
        if (canvas_.applyTilePatch(cmd, uid)) {
            canvas_.recordUndo(uid, cmd.layerId, cmd.x, cmd.y, cmd.w, cmd.h,
                               std::move(beforeRle), cmd.rleRGBA);
            Frame out;
            out.header.type = MsgType::TilePatch;
            out.header.userId = uid;
            out.header.seq = nextSeq_++;
            out.payload = frame.payload;
            broadcastFrameLocked(out);
        }
        break;
    }
    case MsgType::UndoRequest: {
        TilePatchCmd patch;
        if (canvas_.popUndoForUser(uid, patch)) {
            Frame out;
            out.header.type = MsgType::TilePatch;
            out.header.userId = 0; // authoritative server patch
            out.header.seq = nextSeq_++;
            out.payload = encodeTilePatch(patch);
            broadcastFrameLocked(out);
        }
        break;
    }
    case MsgType::RedoRequest: {
        TilePatchCmd patch;
        if (canvas_.popRedoForUser(uid, patch)) {
            Frame out;
            out.header.type = MsgType::TilePatch;
            out.header.userId = 0;
            out.header.seq = nextSeq_++;
            out.payload = encodeTilePatch(patch);
            broadcastFrameLocked(out);
        }
        break;
    }
    case MsgType::CloseRoom: {
        // Strictly host-only: verify sender is the authenticated room host
        if (uid != hostUserId_ || hostUserId_ == 0) {
            Frame err;
            err.header.type = MsgType::ErrorNotice;
            err.header.seq  = nextSeq_++;
            ByteWriter ew;
            ew.writeString("仅房主可关闭房间");
            err.payload = ew.take();
            sendFrameToConn(conn, err);
            break;
        }
        closedByHost_.store(true);
        Frame notice;
        notice.header.type = MsgType::ErrorNotice;
        notice.header.seq  = nextSeq_++;
        ByteWriter nw;
        nw.writeString("房主已关闭房间");
        notice.payload = nw.take();
        auto wire = std::make_shared<const std::vector<uint8_t>>(encodeFrame(notice));
        std::vector<std::shared_ptr<ClientConn>> allClients;
        for (auto& kv : clients_) {
            allClients.push_back(kv.second);
        }
        auto closeCb = onClosedByHost_;
        std::string rid = roomId_;
        lock.unlock();

        for (auto& c : allClients) {
            enqueueHigh(c, wire, true);
            {
                std::lock_guard<std::mutex> qlk(c->queueMutex);
                c->closeAfterDrain = true;
            }
            c->queueCv.notify_all();
        }
        if (closeCb) {
            closeCb(rid);
        }
        break;
    }
    case MsgType::ProjectFileBegin: {
        // Allow authenticated host to upload optional .clip base project to a remote server room
        if (!isRemoteServer_ || uid != hostUserId_ || sharedBaseProjectBytes_) break;
        std::string fname;
        uint32_t totalBytes = 0, crc = 0;
        if (!decodeProjectFileBegin(frame.payload, fname, totalBytes, crc)) break;
        if (fname.empty() || totalBytes == 0 || totalBytes > 256u * 1024u * 1024u) break;
        incomingProjActive_ = true;
        incomingProjUserId_ = uid;
        incomingProjName_   = fname;
        incomingProjTotal_  = totalBytes;
        incomingProjCrc_    = crc;
        incomingProjGot_    = 0;
        incomingProjBytes_.assign(totalBytes, 0);
        break;
    }
    case MsgType::ProjectFileChunk: {
        if (!incomingProjActive_ || uid != incomingProjUserId_) break;
        uint32_t off = 0;
        std::vector<uint8_t> chunk;
        if (!decodeProjectFileChunk(frame.payload, off, chunk)) break;
        if (off + chunk.size() <= incomingProjBytes_.size() && !chunk.empty()) {
            std::memcpy(incomingProjBytes_.data() + off, chunk.data(), chunk.size());
            incomingProjGot_ += static_cast<uint32_t>(chunk.size());
        }
        if (incomingProjGot_ >= incomingProjTotal_) {
            uint32_t actualCrc = computeCrc32(incomingProjBytes_.data(), incomingProjBytes_.size());
            if (actualCrc == incomingProjCrc_) {
                config_.baseProjectFileName = incomingProjName_;
                sharedBaseProjectBytes_     = std::make_shared<const std::vector<uint8_t>>(std::move(incomingProjBytes_));

                // Also deliver the completed .clip base project to any non-host peer who joined while upload was in flight!
                const uint32_t totalBytes = static_cast<uint32_t>(sharedBaseProjectBytes_->size());
                Frame pb;
                pb.header.type = MsgType::ProjectFileBegin;
                pb.header.seq  = nextSeq_++;
                pb.payload     = encodeProjectFileBegin(config_.baseProjectFileName, totalBytes, actualCrc);
                auto pbWire    = std::make_shared<const std::vector<uint8_t>>(encodeFrame(pb));
                for (auto& kv : clients_) {
                    if (kv.first == uid || !kv.second->handshaked) continue;
                    enqueueHigh(kv.second, pbWire, true);
                    {
                        std::lock_guard<std::mutex> qlk(kv.second->queueMutex);
                        if (!kv.second->bulkProjectBytes) {
                            kv.second->bulkProjectBytes  = sharedBaseProjectBytes_;
                            kv.second->bulkProjectOffset = 0;
                        }
                    }
                    kv.second->queueCv.notify_one();
                }
            }
            incomingProjActive_ = false;
            incomingProjUserId_ = 0;
            incomingProjName_.clear();
            incomingProjBytes_.clear();
        }
        break;
    }
    case MsgType::CursorMove: {
        Frame out;
        out.header.type = MsgType::CursorMove;
        out.header.userId = uid;
        out.header.seq = 0; // ephemeral
        out.payload = frame.payload;
        broadcastFrameLocked(out, uid);
        break;
    }
    default:
        break;
    }
}

} // namespace cspdp
