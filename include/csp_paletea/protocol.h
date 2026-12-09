#pragma once

// Binary network protocol for CSP Paletea collaborative drawing.
// Ordered message-based command stream (server relays & orders
// atomic drawing/layer commands; clients apply commands deterministically).

#include <cstdint>
#include <string>
#include <vector>

namespace cspdp {

constexpr uint32_t kProtocolMagic   = 0x43534450; // "CSDP"
constexpr uint16_t kProtocolVersion = 1;
constexpr uint16_t kDefaultPort     = 27750;
constexpr uint32_t kMaxFramePayload = 32 * 1024 * 1024; // 32 MB max (for snapshots)
constexpr int      kTileSize        = 64;

// Optional backward-compatible capability bits appended to Hello payload.
// Legacy clients omit these 4 trailing bytes (decoded as 0).
constexpr uint32_t kClientCapChunkedSnapshot = 1u << 0; // Supports SnapshotLayer(rle=0) + SnapshotTile(43)
constexpr uint32_t kClientCapReconnect       = 1u << 1; // Reconnecting peer: reclaim existing layer instead of duplicating
constexpr uint32_t kClientCapMultiRoom       = 1u << 2; // Trailing multi-room fields appended to Hello payload
constexpr uint32_t kCurrentClientCaps        = kClientCapChunkedSnapshot;

enum class MsgType : uint8_t {
    // Handshake & Session
    Hello         = 1,   // C -> S: nickname, roomPassword
    Welcome       = 2,   // S -> C: assigned userId, roomName, width, height, hostUserId
    PeerJoined    = 3,   // S -> All: userId, colorTag, nickname
    PeerLeft      = 4,   // S -> All: userId

    // Layer Tree Commands (atomic layer operations)
    LayerCreate   = 10,  // C <-> S: layerId, ownerUserId, opacity, blendMode, visible, locked, allowOthersEdit, name
    LayerUpdate   = 11,  // C <-> S: layerId, opacity, blendMode, visible, locked, allowOthersEdit, name
    LayerDelete   = 12,  // C <-> S: layerId
    LayerReorder  = 13,  // C <-> S: count(u16), layerIds[count] (bottom-to-top Z-order)

    // Drawing Commands (deterministic dabs + tile diffs for CSP brush sync)
    StrokeDabs    = 20,  // C <-> S: layerId, colorRGBA, toolMode (0=brush,1=eraser), hardness, opacity, dabs[]
    TilePatch     = 21,  // C <-> S: layerId, x, y, w, h, rleRGBA[]

    // Per-User Undo/Redo
    UndoRequest   = 30,  // C -> S: (no extra payload, uses sender userId)
    RedoRequest   = 31,  // C -> S: (no extra payload, uses sender userId)

    // Snapshot Sync for late joiners
    SnapshotBegin = 40,  // S -> C: width, height, layerCount
    SnapshotLayer = 41,  // S -> C: LayerMeta + rleRGBA[] (rleLen==0 means pixels follow via SnapshotTile)
    SnapshotEnd   = 42,  // S -> C: currentSeq
    SnapshotTile  = 43,  // S -> C: TilePatchCmd chunk for large/sparse layer snapshots
    CloseRoom     = 44,  // C -> S: Host-only room close request (verified via hostToken / hostUserId)

    // Existing .clip Base Project File Distribution (Host <-> Server -> Joining CSP Peers)
    ProjectFileBegin = 45, // S -> C: fileName, totalBytes(u32), crc32(u32)
    ProjectFileChunk = 46, // S -> C: offset(u32), chunkBytes[]

    // Ephemeral Presence & Latency Heartbeat
    CursorMove    = 50,  // C <-> S: layerId, x, y, drawing
    Ping          = 51,  // C -> S: uint64_t clientTimestampUs
    Pong          = 52,  // S -> C: uint64_t echoed clientTimestampUs

    // Chat / System Notice
    SystemNotice  = 60,  // S -> C: utf8 message
    ErrorNotice   = 61,  // S -> C: utf8 error
};

// Matches CSP's native LayerBlendMode enum values (+0x1A4) so ALL 28 CSP blend modes
// sync 1:1 losslessly between CSP peers AND render accurately in Peer-2 & PNG exports!
enum class BlendMode : uint8_t {
    Normal       = 0,
    Darken       = 1,
    Multiply     = 2,
    ColorBurn    = 3,
    LinearBurn   = 4,
    Subtract     = 5,
    Lighten      = 6,
    Add          = 7,
    Screen       = 8,
    ColorDodge   = 9,
    GlowDodge    = 10,
    AddGlow      = 11,
    Overlay      = 12,
    SoftLight    = 13,
    HardLight    = 14,
    Difference   = 15,
    VividLight   = 16,
    LinearLight  = 17,
    PinLight     = 18,
    HardMix      = 19,
    Exclusion    = 20,
    DarkerColor  = 21,
    LighterColor = 22,
    Divide       = 23,
    Hue          = 24,
    Saturation   = 25,
    Color        = 26,
    Luminosity   = 27
};

enum class ToolMode : uint8_t {
    Brush  = 0,
    Eraser = 1
};

struct FrameHeader {
    uint32_t payloadSize = 0;
    MsgType  type        = MsgType::SystemNotice;
    uint8_t  userId      = 0;
    uint32_t seq         = 0;
};

struct Frame {
    FrameHeader          header;
    std::vector<uint8_t> payload;
};

struct PeerInfo {
    uint8_t     userId   = 0;
    uint32_t    colorTag = 0xFF4FC3F7; // ARGB cursor color
    std::string nickname;
    uint32_t    cursorLayerId  = 0;
    float       cursorX        = -1000.0f;
    float       cursorY        = -1000.0f;
    bool        isDrawing              = false;
    uint64_t    lastCursorTick         = 0;
    uint64_t    lastExplicitCursorTick = 0; // Set on CursorMove so TilePatch bursts don't cause 64px tile-grid jitter
};

struct LayerMeta {
    uint32_t    layerId         = 0;
    uint8_t     ownerUserId     = 0;
    uint8_t     opacity         = 255;
    BlendMode   blendMode       = BlendMode::Normal;
    bool        visible         = true;
    bool        locked          = false;
    bool        allowOthersEdit = true;  // Enables mutual editing on each other's layers!
    bool        clippingMask    = false; // CSP Clipping Mask ("剪贴到下一图层", +0x178 bit 0)
    bool        maskVisible     = false; // CSP Layer Mask enabled/visible (+0x170 bit 1)
    bool        isFolder        = false; // CSP Layer Folder ("图层组", +0x1BC bit 0)
    uint32_t    parentLayerId   = 0;     // 0 = root level; non-zero = room layerId of parent Layer Folder
    std::string name;
    std::string treePath;                // Optional deterministic CSP folder/layer path (e.g. "0:Folder/1:LineArt")
    uint32_t    clientOpId      = 0;     // Optional per-client monotonic op ID echoed back for deterministic ack (not hashed)
};

struct Dab {
    float x      = 0.0f;
    float y      = 0.0f;
    float radius = 4.0f;
    float alpha  = 1.0f; // 0.0 .. 1.0 (e.g. pen pressure)
};

struct StrokeDabsCmd {
    uint32_t         layerId   = 0;
    uint32_t         colorRGBA = 0x000000FF; // R<<24 | G<<16 | B<<8 | A
    ToolMode         toolMode  = ToolMode::Brush;
    uint8_t          hardness  = 220; // 0..255
    uint8_t          opacity   = 255; // 0..255
    bool             strokeStart = false;
    bool             strokeEnd   = false;
    std::vector<Dab> dabs;
};

struct TilePatchCmd {
    uint32_t             layerId = 0;
    uint16_t             x       = 0;
    uint16_t             y       = 0;
    uint16_t             w       = 0;
    uint16_t             h       = 0;
    std::vector<uint8_t> rleRGBA;
};

// Binary reader/writer helpers (little-endian, bounds-checked)
class ByteWriter {
public:
    void writeU8(uint8_t v);
    void writeU16(uint16_t v);
    void writeU32(uint32_t v);
    void writeU64(uint64_t v);
    void writeF32(float v);
    void writeString(const std::string& s);
    void writeBytes(const uint8_t* data, size_t len);

    const std::vector<uint8_t>& buffer() const { return buf_; }
    std::vector<uint8_t> take() { return std::move(buf_); }

private:
    std::vector<uint8_t> buf_;
};

class ByteReader {
public:
    ByteReader(const uint8_t* data, size_t size) : data_(data), size_(size) {}
    explicit ByteReader(const std::vector<uint8_t>& buf) : data_(buf.data()), size_(buf.size()) {}

    bool readU8(uint8_t& out);
    bool readU16(uint16_t& out);
    bool readU32(uint32_t& out);
    bool readU64(uint64_t& out);
    bool readF32(float& out);
    bool readString(std::string& out);
    bool readBytes(std::vector<uint8_t>& out, size_t len);
    size_t remaining() const { return size_ - pos_; }

private:
    const uint8_t* data_ = nullptr;
    size_t         size_ = 0;
    size_t         pos_  = 0;
};

// Adaptive lossless compression for RGBA32 pixel blocks (legacy pixel RLE + Planar-Delta-LZ4 "PZ01")
std::vector<uint8_t> rleEncodeRGBA(const uint8_t* rgba, size_t pixelCount, bool allowCompressed = true);
bool rleDecodeRGBA(const uint8_t* rle, size_t rleSize, uint8_t* outRGBA, size_t expectedPixels);

// Frame serialization (wire format: [4B magic][4B payloadSize][1B type][1B userId][4B seq][payload])
constexpr size_t kWireHeaderSize = 14;
std::vector<uint8_t> encodeFrame(const Frame& frame);
bool decodeFrameHeader(const uint8_t* headerBytes, FrameHeader& out);

struct HelloExt {
    std::string nickname;
    std::string password;
    uint32_t    clientCaps          = kCurrentClientCaps;
    bool        createRoom          = false;
    std::string roomId;
    uint64_t    hostToken           = 0;
    uint16_t    createWidth         = 2000;
    uint16_t    createHeight        = 2000;
    bool        autoCreateHostLayer = true;
    std::string createRoomName;
};

struct WelcomeExt {
    uint8_t     userId                = 0;
    uint8_t     hostUserId            = 0;
    uint16_t    width                 = 0;
    uint16_t    height                = 0;
    std::string roomName;
    std::string roomId;
    uint64_t    hostToken             = 0;
    bool        isRemoteServer        = false;
    // Trailing base-project declaration (backward-compatible: old servers omit, new servers always emit)
    bool        welcomeHasProjectMeta = false;
    bool        hasBaseProject        = false;
    std::string baseProjectFileName;
    uint32_t    baseProjectCrc32      = 0;
};

// Payload encode/decode helpers
std::vector<uint8_t> encodeHello(const std::string& nickname, const std::string& password,
                                 uint32_t clientCaps = kCurrentClientCaps);
bool decodeHello(const std::vector<uint8_t>& payload, std::string& nickname, std::string& password,
                 uint32_t* outClientCaps = nullptr);
std::vector<uint8_t> encodeHelloExt(const HelloExt& hello);
bool decodeHelloExt(const std::vector<uint8_t>& payload, HelloExt& out);

std::vector<uint8_t> encodeWelcome(uint8_t userId, uint8_t hostUserId, uint16_t width, uint16_t height, const std::string& roomName);
bool decodeWelcome(const std::vector<uint8_t>& payload, uint8_t& userId, uint8_t& hostUserId, uint16_t& width, uint16_t& height, std::string& roomName);
std::vector<uint8_t> encodeWelcomeExt(const WelcomeExt& welcome);
bool decodeWelcomeExt(const std::vector<uint8_t>& payload, WelcomeExt& out);

std::vector<uint8_t> encodePeerJoined(const PeerInfo& peer);
bool decodePeerJoined(const std::vector<uint8_t>& payload, PeerInfo& peer);

std::vector<uint8_t> encodeLayerMeta(const LayerMeta& meta);
bool decodeLayerMeta(const std::vector<uint8_t>& payload, LayerMeta& meta);

std::vector<uint8_t> encodeLayerReorder(const std::vector<uint32_t>& orderedLayerIds, uint32_t clientOpId = 0);
bool decodeLayerReorder(const std::vector<uint8_t>& payload, std::vector<uint32_t>& orderedLayerIds,
                        uint32_t* outClientOpId = nullptr);

std::vector<uint8_t> encodeStrokeDabs(const StrokeDabsCmd& cmd);
bool decodeStrokeDabs(const std::vector<uint8_t>& payload, StrokeDabsCmd& cmd);

std::vector<uint8_t> encodeTilePatch(const TilePatchCmd& cmd);
bool decodeTilePatch(const std::vector<uint8_t>& payload, TilePatchCmd& cmd);

std::vector<uint8_t> encodeCursorMove(uint32_t layerId, float x, float y, bool drawing);
bool decodeCursorMove(const std::vector<uint8_t>& payload, uint32_t& layerId, float& x, float& y, bool& drawing);

// .clip Base Project File Transfer helpers + CRC32 verification
uint32_t computeCrc32(const uint8_t* data, size_t len);
std::vector<uint8_t> encodeProjectFileBegin(const std::string& fileName, uint32_t totalBytes, uint32_t crc32);
bool decodeProjectFileBegin(const std::vector<uint8_t>& payload, std::string& fileName, uint32_t& totalBytes, uint32_t& crc32);
std::vector<uint8_t> encodeProjectFileChunk(uint32_t offset, const uint8_t* data, size_t len);
bool decodeProjectFileChunk(const std::vector<uint8_t>& payload, uint32_t& offset, std::vector<uint8_t>& chunk);

} // namespace cspdp
