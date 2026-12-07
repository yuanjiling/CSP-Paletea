#include "csp_paletea/protocol.h"
#include <cstring>
#include <algorithm>

namespace cspdp {

void ByteWriter::writeU8(uint8_t v) {
    buf_.push_back(v);
}

void ByteWriter::writeU16(uint16_t v) {
    buf_.push_back(static_cast<uint8_t>(v & 0xFF));
    buf_.push_back(static_cast<uint8_t>((v >> 8) & 0xFF));
}

void ByteWriter::writeU32(uint32_t v) {
    buf_.push_back(static_cast<uint8_t>(v & 0xFF));
    buf_.push_back(static_cast<uint8_t>((v >> 8) & 0xFF));
    buf_.push_back(static_cast<uint8_t>((v >> 16) & 0xFF));
    buf_.push_back(static_cast<uint8_t>((v >> 24) & 0xFF));
}

void ByteWriter::writeU64(uint64_t v) {
    writeU32(static_cast<uint32_t>(v & 0xFFFFFFFFULL));
    writeU32(static_cast<uint32_t>((v >> 32) & 0xFFFFFFFFULL));
}

void ByteWriter::writeF32(float v) {
    uint32_t bits = 0;
    std::memcpy(&bits, &v, sizeof(bits));
    writeU32(bits);
}

void ByteWriter::writeString(const std::string& s) {
    uint16_t len = static_cast<uint16_t>(std::min<size_t>(s.size(), 65535));
    writeU16(len);
    if (len > 0) {
        writeBytes(reinterpret_cast<const uint8_t*>(s.data()), len);
    }
}

void ByteWriter::writeBytes(const uint8_t* data, size_t len) {
    buf_.insert(buf_.end(), data, data + len);
}

bool ByteReader::readU8(uint8_t& out) {
    if (remaining() < 1) return false;
    out = data_[pos_++];
    return true;
}

bool ByteReader::readU16(uint16_t& out) {
    if (remaining() < 2) return false;
    out = static_cast<uint16_t>(data_[pos_]) |
          (static_cast<uint16_t>(data_[pos_ + 1]) << 8);
    pos_ += 2;
    return true;
}

bool ByteReader::readU32(uint32_t& out) {
    if (remaining() < 4) return false;
    out = static_cast<uint32_t>(data_[pos_]) |
          (static_cast<uint32_t>(data_[pos_ + 1]) << 8) |
          (static_cast<uint32_t>(data_[pos_ + 2]) << 16) |
          (static_cast<uint32_t>(data_[pos_ + 3]) << 24);
    pos_ += 4;
    return true;
}

bool ByteReader::readU64(uint64_t& out) {
    uint32_t lo = 0, hi = 0;
    if (!readU32(lo) || !readU32(hi)) return false;
    out = static_cast<uint64_t>(lo) | (static_cast<uint64_t>(hi) << 32);
    return true;
}

bool ByteReader::readF32(float& out) {
    uint32_t bits = 0;
    if (!readU32(bits)) return false;
    std::memcpy(&out, &bits, sizeof(out));
    return true;
}

bool ByteReader::readString(std::string& out) {
    uint16_t len = 0;
    if (!readU16(len) || remaining() < len) return false;
    out.assign(reinterpret_cast<const char*>(data_ + pos_), len);
    pos_ += len;
    return true;
}

bool ByteReader::readBytes(std::vector<uint8_t>& out, size_t len) {
    if (remaining() < len) return false;
    out.assign(data_ + pos_, data_ + pos_ + len);
    pos_ += len;
    return true;
}

// PackBits-style RLE over 32-bit RGBA pixels:
// Control byte c:
//   c < 128 : literal run of (c + 1) pixels
//   c >= 128: repeat run of (c - 127) copies of the next 1 pixel
std::vector<uint8_t> rleEncodeRGBA(const uint8_t* rgba, size_t pixelCount) {
    std::vector<uint8_t> out;
    out.reserve(pixelCount / 2 + 16);
    size_t i = 0;
    while (i < pixelCount) {
        uint32_t px = 0;
        std::memcpy(&px, rgba + i * 4, 4);
        size_t run = 1;
        while (i + run < pixelCount && run < 128) {
            uint32_t nextPx = 0;
            std::memcpy(&nextPx, rgba + (i + run) * 4, 4);
            if (nextPx != px) break;
            ++run;
        }
        if (run >= 2) {
            out.push_back(static_cast<uint8_t>(127 + run));
            out.insert(out.end(), rgba + i * 4, rgba + i * 4 + 4);
            i += run;
        } else {
            size_t litStart = i;
            size_t litLen = 1;
            ++i;
            while (i < pixelCount && litLen < 128) {
                if (i + 1 < pixelCount) {
                    uint32_t p0 = 0, p1 = 0;
                    std::memcpy(&p0, rgba + i * 4, 4);
                    std::memcpy(&p1, rgba + (i + 1) * 4, 4);
                    if (p0 == p1) break;
                }
                ++litLen;
                ++i;
            }
            out.push_back(static_cast<uint8_t>(litLen - 1));
            out.insert(out.end(), rgba + litStart * 4, rgba + (litStart + litLen) * 4);
        }
    }
    return out;
}

bool rleDecodeRGBA(const uint8_t* rle, size_t rleSize, uint8_t* outRGBA, size_t expectedPixels) {
    size_t inPos = 0;
    size_t outPx = 0;
    while (inPos < rleSize && outPx < expectedPixels) {
        uint8_t ctrl = rle[inPos++];
        if (ctrl >= 128) {
            size_t count = static_cast<size_t>(ctrl - 127);
            if (inPos + 4 > rleSize || outPx + count > expectedPixels) return false;
            const uint8_t* px = rle + inPos;
            inPos += 4;
            for (size_t k = 0; k < count; ++k) {
                std::memcpy(outRGBA + (outPx + k) * 4, px, 4);
            }
            outPx += count;
        } else {
            size_t count = static_cast<size_t>(ctrl) + 1;
            if (inPos + count * 4 > rleSize || outPx + count > expectedPixels) return false;
            std::memcpy(outRGBA + outPx * 4, rle + inPos, count * 4);
            inPos += count * 4;
            outPx += count;
        }
    }
    return outPx == expectedPixels && inPos == rleSize;
}

std::vector<uint8_t> encodeFrame(const Frame& frame) {
    ByteWriter w;
    w.writeU32(kProtocolMagic);
    w.writeU32(static_cast<uint32_t>(frame.payload.size()));
    w.writeU8(static_cast<uint8_t>(frame.header.type));
    w.writeU8(frame.header.userId);
    w.writeU32(frame.header.seq);
    if (!frame.payload.empty()) {
        w.writeBytes(frame.payload.data(), frame.payload.size());
    }
    return w.take();
}

bool decodeFrameHeader(const uint8_t* headerBytes, FrameHeader& out) {
    ByteReader r(headerBytes, kWireHeaderSize);
    uint32_t magic = 0;
    uint8_t typeRaw = 0;
    if (!r.readU32(magic) || magic != kProtocolMagic) return false;
    if (!r.readU32(out.payloadSize) || out.payloadSize > kMaxFramePayload) return false;
    if (!r.readU8(typeRaw)) return false;
    if (!r.readU8(out.userId)) return false;
    if (!r.readU32(out.seq)) return false;
    out.type = static_cast<MsgType>(typeRaw);
    return true;
}

std::vector<uint8_t> encodeHello(const std::string& nickname, const std::string& password, uint32_t clientCaps) {
    ByteWriter w;
    w.writeU16(kProtocolVersion);
    w.writeString(nickname);
    w.writeString(password);
    if (clientCaps != 0) {
        w.writeU32(clientCaps);
    }
    return w.take();
}

bool decodeHello(const std::vector<uint8_t>& payload, std::string& nickname, std::string& password, uint32_t* outClientCaps) {
    ByteReader r(payload);
    uint16_t ver = 0;
    if (!r.readU16(ver) || ver != kProtocolVersion) return false;
    if (!r.readString(nickname) || !r.readString(password)) return false;
    uint32_t caps = 0;
    if (r.remaining() >= 4) {
        r.readU32(caps);
    }
    if (outClientCaps) *outClientCaps = caps;
    return true;
}

std::vector<uint8_t> encodeHelloExt(const HelloExt& hello) {
    const bool needExt = hello.createRoom || !hello.roomId.empty() || hello.hostToken != 0 ||
                         ((hello.clientCaps & kClientCapMultiRoom) != 0);
    if (!needExt) {
        return encodeHello(hello.nickname, hello.password, hello.clientCaps);
    }
    ByteWriter w;
    w.writeU16(kProtocolVersion);
    w.writeString(hello.nickname);
    w.writeString(hello.password);
    w.writeU32(hello.clientCaps | kClientCapMultiRoom);
    w.writeU8(hello.createRoom ? 1 : 0);
    w.writeString(hello.roomId);
    w.writeU64(hello.hostToken);
    if (hello.createRoom) {
        w.writeU16(hello.createWidth);
        w.writeU16(hello.createHeight);
        w.writeU8(hello.autoCreateHostLayer ? 1 : 0);
        w.writeString(hello.createRoomName);
    }
    return w.take();
}

bool decodeHelloExt(const std::vector<uint8_t>& payload, HelloExt& out) {
    out = HelloExt{};
    ByteReader r(payload);
    uint16_t ver = 0;
    if (!r.readU16(ver) || ver != kProtocolVersion) return false;
    if (!r.readString(out.nickname) || !r.readString(out.password)) return false;
    out.clientCaps = 0;
    if (r.remaining() >= 4) {
        r.readU32(out.clientCaps);
    }
    if ((out.clientCaps & kClientCapMultiRoom) != 0 && r.remaining() > 0) {
        uint8_t action = 0;
        if (!r.readU8(action) || !r.readString(out.roomId) || !r.readU64(out.hostToken)) {
            return false;
        }
        out.createRoom = (action == 1);
        if (out.createRoom) {
            uint8_t autoHost = 1;
            if (!r.readU16(out.createWidth) || !r.readU16(out.createHeight) ||
                !r.readU8(autoHost) || !r.readString(out.createRoomName)) {
                return false;
            }
            out.autoCreateHostLayer = (autoHost != 0);
        }
    }
    return true;
}

std::vector<uint8_t> encodeWelcome(uint8_t userId, uint8_t hostUserId, uint16_t width, uint16_t height, const std::string& roomName) {
    ByteWriter w;
    w.writeU8(userId);
    w.writeU8(hostUserId);
    w.writeU16(width);
    w.writeU16(height);
    w.writeString(roomName);
    return w.take();
}

bool decodeWelcome(const std::vector<uint8_t>& payload, uint8_t& userId, uint8_t& hostUserId, uint16_t& width, uint16_t& height, std::string& roomName) {
    ByteReader r(payload);
    return r.readU8(userId) && r.readU8(hostUserId) && r.readU16(width) && r.readU16(height) && r.readString(roomName);
}

std::vector<uint8_t> encodeWelcomeExt(const WelcomeExt& welcome) {
    ByteWriter w;
    w.writeU8(welcome.userId);
    w.writeU8(welcome.hostUserId);
    w.writeU16(welcome.width);
    w.writeU16(welcome.height);
    w.writeString(welcome.roomName);
    if (!welcome.roomId.empty() || welcome.hostToken != 0 || welcome.isRemoteServer) {
        w.writeString(welcome.roomId);
        w.writeU64(welcome.hostToken);
        w.writeU8(welcome.isRemoteServer ? 1 : 0);
    }
    return w.take();
}

bool decodeWelcomeExt(const std::vector<uint8_t>& payload, WelcomeExt& out) {
    out = WelcomeExt{};
    ByteReader r(payload);
    if (!r.readU8(out.userId) || !r.readU8(out.hostUserId) ||
        !r.readU16(out.width) || !r.readU16(out.height) || !r.readString(out.roomName)) {
        return false;
    }
    if (r.remaining() > 0) {
        uint8_t remoteFlag = 0;
        if (r.readString(out.roomId) && r.readU64(out.hostToken) && r.readU8(remoteFlag)) {
            out.isRemoteServer = (remoteFlag != 0);
        }
    }
    return true;
}

std::vector<uint8_t> encodePeerJoined(const PeerInfo& peer) {
    ByteWriter w;
    w.writeU8(peer.userId);
    w.writeU32(peer.colorTag);
    w.writeString(peer.nickname);
    return w.take();
}

bool decodePeerJoined(const std::vector<uint8_t>& payload, PeerInfo& peer) {
    ByteReader r(payload);
    return r.readU8(peer.userId) && r.readU32(peer.colorTag) && r.readString(peer.nickname);
}

std::vector<uint8_t> encodeLayerMeta(const LayerMeta& meta) {
    ByteWriter w;
    w.writeU32(meta.layerId);
    w.writeU8(meta.ownerUserId);
    w.writeU8(meta.opacity);
    w.writeU8(static_cast<uint8_t>(meta.blendMode));
    uint8_t flags = (meta.visible ? 1 : 0) |
                    (meta.locked ? 2 : 0) |
                    (meta.allowOthersEdit ? 4 : 0) |
                    (meta.clippingMask ? 8 : 0) |
                    (meta.maskVisible ? 16 : 0) |
                    (meta.isFolder ? 32 : 0);
    w.writeU8(flags);
    w.writeString(meta.name);
    if (!meta.treePath.empty() || meta.parentLayerId != 0) {
        w.writeString(meta.treePath);
        if (meta.parentLayerId != 0) {
            w.writeU32(meta.parentLayerId);
        }
    }
    return w.take();
}

bool decodeLayerMeta(const std::vector<uint8_t>& payload, LayerMeta& meta) {
    ByteReader r(payload);
    uint8_t blendRaw = 0;
    uint8_t flags = 0;
    if (!r.readU32(meta.layerId) || !r.readU8(meta.ownerUserId) ||
        !r.readU8(meta.opacity) || !r.readU8(blendRaw) || !r.readU8(flags) ||
        !r.readString(meta.name)) {
        return false;
    }
    meta.blendMode       = static_cast<BlendMode>(blendRaw);
    meta.visible         = (flags & 1) != 0;
    meta.locked          = (flags & 2) != 0;
    meta.allowOthersEdit = (flags & 4) != 0;
    meta.clippingMask    = (flags & 8) != 0;
    meta.maskVisible     = (flags & 16) != 0;
    meta.isFolder        = (flags & 32) != 0;
    meta.treePath.clear();
    meta.parentLayerId   = 0;
    if (r.remaining() >= 2) {
        r.readString(meta.treePath);
    }
    if (r.remaining() >= 4) {
        r.readU32(meta.parentLayerId);
    }
    return true;
}

std::vector<uint8_t> encodeLayerReorder(const std::vector<uint32_t>& orderedLayerIds) {
    ByteWriter w;
    uint16_t count = static_cast<uint16_t>(std::min<size_t>(orderedLayerIds.size(), 4096));
    w.writeU16(count);
    for (uint16_t i = 0; i < count; ++i) {
        w.writeU32(orderedLayerIds[i]);
    }
    return w.take();
}

bool decodeLayerReorder(const std::vector<uint8_t>& payload, std::vector<uint32_t>& orderedLayerIds) {
    ByteReader r(payload);
    uint16_t count = 0;
    if (!r.readU16(count) || count > 4096) return false;
    orderedLayerIds.resize(count);
    for (uint16_t i = 0; i < count; ++i) {
        if (!r.readU32(orderedLayerIds[i])) return false;
    }
    return true;
}

std::vector<uint8_t> encodeStrokeDabs(const StrokeDabsCmd& cmd) {
    ByteWriter w;
    w.writeU32(cmd.layerId);
    w.writeU32(cmd.colorRGBA);
    w.writeU8(static_cast<uint8_t>(cmd.toolMode));
    w.writeU8(cmd.hardness);
    w.writeU8(cmd.opacity);
    uint8_t flags = (cmd.strokeStart ? 1 : 0) | (cmd.strokeEnd ? 2 : 0);
    w.writeU8(flags);
    uint16_t count = static_cast<uint16_t>(std::min<size_t>(cmd.dabs.size(), 65535));
    w.writeU16(count);
    for (uint16_t i = 0; i < count; ++i) {
        w.writeF32(cmd.dabs[i].x);
        w.writeF32(cmd.dabs[i].y);
        w.writeF32(cmd.dabs[i].radius);
        w.writeF32(cmd.dabs[i].alpha);
    }
    return w.take();
}

bool decodeStrokeDabs(const std::vector<uint8_t>& payload, StrokeDabsCmd& cmd) {
    ByteReader r(payload);
    uint8_t modeRaw = 0;
    uint8_t flags = 0;
    uint16_t count = 0;
    if (!r.readU32(cmd.layerId) || !r.readU32(cmd.colorRGBA) ||
        !r.readU8(modeRaw) || !r.readU8(cmd.hardness) ||
        !r.readU8(cmd.opacity) || !r.readU8(flags) || !r.readU16(count)) {
        return false;
    }
    cmd.toolMode    = static_cast<ToolMode>(modeRaw);
    cmd.strokeStart = (flags & 1) != 0;
    cmd.strokeEnd   = (flags & 2) != 0;
    cmd.dabs.resize(count);
    for (uint16_t i = 0; i < count; ++i) {
        if (!r.readF32(cmd.dabs[i].x) || !r.readF32(cmd.dabs[i].y) ||
            !r.readF32(cmd.dabs[i].radius) || !r.readF32(cmd.dabs[i].alpha)) {
            return false;
        }
    }
    return true;
}

std::vector<uint8_t> encodeTilePatch(const TilePatchCmd& cmd) {
    ByteWriter w;
    w.writeU32(cmd.layerId);
    w.writeU16(cmd.x);
    w.writeU16(cmd.y);
    w.writeU16(cmd.w);
    w.writeU16(cmd.h);
    w.writeU32(static_cast<uint32_t>(cmd.rleRGBA.size()));
    if (!cmd.rleRGBA.empty()) {
        w.writeBytes(cmd.rleRGBA.data(), cmd.rleRGBA.size());
    }
    return w.take();
}

bool decodeTilePatch(const std::vector<uint8_t>& payload, TilePatchCmd& cmd) {
    ByteReader r(payload);
    uint32_t rleLen = 0;
    if (!r.readU32(cmd.layerId) || !r.readU16(cmd.x) || !r.readU16(cmd.y) ||
        !r.readU16(cmd.w) || !r.readU16(cmd.h) || !r.readU32(rleLen)) {
        return false;
    }
    return r.readBytes(cmd.rleRGBA, rleLen);
}

std::vector<uint8_t> encodeCursorMove(uint32_t layerId, float x, float y, bool drawing) {
    ByteWriter w;
    w.writeU32(layerId);
    w.writeF32(x);
    w.writeF32(y);
    w.writeU8(drawing ? 1 : 0);
    return w.take();
}

bool decodeCursorMove(const std::vector<uint8_t>& payload, uint32_t& layerId, float& x, float& y, bool& drawing) {
    ByteReader r(payload);
    uint8_t d = 0;
    if (!r.readU32(layerId) || !r.readF32(x) || !r.readF32(y) || !r.readU8(d)) {
        return false;
    }
    drawing = (d != 0);
    return true;
}

uint32_t computeCrc32(const uint8_t* data, size_t len) {
    uint32_t crc = 0xFFFFFFFFu;
    for (size_t i = 0; i < len; ++i) {
        crc ^= data[i];
        for (int b = 0; b < 8; ++b) {
            crc = (crc & 1u) ? ((crc >> 1) ^ 0xEDB88320u) : (crc >> 1);
        }
    }
    return ~crc;
}

std::vector<uint8_t> encodeProjectFileBegin(const std::string& fileName, uint32_t totalBytes, uint32_t crc32) {
    ByteWriter w;
    w.writeString(fileName);
    w.writeU32(totalBytes);
    w.writeU32(crc32);
    return w.take();
}

bool decodeProjectFileBegin(const std::vector<uint8_t>& payload, std::string& fileName, uint32_t& totalBytes, uint32_t& crc32) {
    ByteReader r(payload);
    return r.readString(fileName) && r.readU32(totalBytes) && r.readU32(crc32);
}

std::vector<uint8_t> encodeProjectFileChunk(uint32_t offset, const uint8_t* data, size_t len) {
    ByteWriter w;
    w.writeU32(offset);
    w.writeU32(static_cast<uint32_t>(len));
    if (len > 0 && data) {
        w.writeBytes(data, len);
    }
    return w.take();
}

bool decodeProjectFileChunk(const std::vector<uint8_t>& payload, uint32_t& offset, std::vector<uint8_t>& chunk) {
    ByteReader r(payload);
    uint32_t len = 0;
    if (!r.readU32(offset) || !r.readU32(len) || len > r.remaining()) {
        return false;
    }
    return r.readBytes(chunk, len);
}

} // namespace cspdp
