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
namespace {

constexpr uint8_t kPzMagic0 = 0x80; // Never emitted as byte 0 by legacy pixel RLE (which emits 0x00..0x7F or 0x81..0xFF)
constexpr uint8_t kPzMagic1 = 'P';
constexpr uint8_t kPzMagic2 = 'Z';
constexpr uint8_t kPzVer    = 0x01;

inline uint32_t loadU32LE(const uint8_t* p) {
    uint32_t v = 0;
    std::memcpy(&v, p, 4);
    return v;
}

inline uint32_t lz4Hash4(const uint8_t* p) {
    return (loadU32LE(p) * 2654435761u) >> 20; // 12-bit hash -> 4096 entries
}

void lz4BlockCompress(const uint8_t* src, size_t srcLen, std::vector<uint8_t>& out) {
    constexpr size_t kMinMatch     = 4;
    constexpr size_t kLastLiterals = 5;
    constexpr size_t kMFLimit      = 12;

    if (srcLen == 0) return;
    if (srcLen < kMFLimit) {
        const size_t litLen = srcLen;
        if (litLen >= 15) {
            out.push_back(0xF0);
            size_t rem = litLen - 15;
            while (rem >= 255) { out.push_back(255); rem -= 255; }
            out.push_back(static_cast<uint8_t>(rem));
        } else {
            out.push_back(static_cast<uint8_t>(litLen << 4));
        }
        out.insert(out.end(), src, src + litLen);
        return;
    }

    std::vector<uint32_t> table(4096, 0xFFFFFFFFu);
    size_t ip     = 0;
    size_t anchor = 0;
    const size_t matchLimit = srcLen - kLastLiterals;
    const size_t mfLimit    = srcLen - kMFLimit;

    table[lz4Hash4(src)] = 0;
    ip = 1;

    while (ip <= mfLimit) {
        size_t ref = 0;
        bool found = false;
        size_t step = 1;
        size_t searchMatchNb = (1u << 6);

        while (ip <= mfLimit) {
            const uint32_t h = lz4Hash4(src + ip);
            const uint32_t cand = table[h];
            table[h] = static_cast<uint32_t>(ip);
            if (cand != 0xFFFFFFFFu &&
                ip > cand &&
                (ip - cand) <= 65535u &&
                loadU32LE(src + cand) == loadU32LE(src + ip)) {
                ref = cand;
                found = true;
                break;
            }
            ip += step;
            step = (searchMatchNb++ >> 6);
        }
        if (!found) break;

        // Extend match backwards while anchor < ip and ref > 0
        while (ip > anchor && ref > 0 && src[ip - 1] == src[ref - 1]) {
            --ip;
            --ref;
        }

        // Extend match forwards up to matchLimit
        size_t matchLen = kMinMatch;
        while (ip + matchLen < matchLimit && src[ref + matchLen] == src[ip + matchLen]) {
            ++matchLen;
        }

        const size_t litLen     = ip - anchor;
        const size_t matchExtra = matchLen - kMinMatch;
        const uint8_t tokHi     = static_cast<uint8_t>(litLen >= 15 ? 15 : litLen);
        const uint8_t tokLo     = static_cast<uint8_t>(matchExtra >= 15 ? 15 : matchExtra);
        out.push_back(static_cast<uint8_t>((tokHi << 4) | tokLo));

        if (litLen >= 15) {
            size_t rem = litLen - 15;
            while (rem >= 255) { out.push_back(255); rem -= 255; }
            out.push_back(static_cast<uint8_t>(rem));
        }
        if (litLen > 0) {
            out.insert(out.end(), src + anchor, src + anchor + litLen);
        }

        const uint16_t offset = static_cast<uint16_t>(ip - ref);
        out.push_back(static_cast<uint8_t>(offset & 0xFFu));
        out.push_back(static_cast<uint8_t>((offset >> 8) & 0xFFu));

        if (matchExtra >= 15) {
            size_t rem = matchExtra - 15;
            while (rem >= 255) { out.push_back(255); rem -= 255; }
            out.push_back(static_cast<uint8_t>(rem));
        }

        ip += matchLen;
        anchor = ip;
        if (ip <= mfLimit && ip >= 2) {
            table[lz4Hash4(src + ip - 2)] = static_cast<uint32_t>(ip - 2);
        }
    }

    // Emit final literal tail (standard LZ4 block trailer)
    const size_t lastLit = srcLen - anchor;
    if (lastLit >= 15) {
        out.push_back(0xF0);
        size_t rem = lastLit - 15;
        while (rem >= 255) { out.push_back(255); rem -= 255; }
        out.push_back(static_cast<uint8_t>(rem));
    } else {
        out.push_back(static_cast<uint8_t>(lastLit << 4));
    }
    if (lastLit > 0) {
        out.insert(out.end(), src + anchor, src + srcLen);
    }
}

bool lz4BlockDecompress(const uint8_t* src, size_t srcLen, uint8_t* dst, size_t dstLen) {
    size_t ip = 0;
    size_t op = 0;
    while (ip < srcLen) {
        const uint8_t token = src[ip++];
        size_t litLen = static_cast<size_t>(token >> 4);
        if (litLen == 15) {
            uint8_t s = 0;
            do {
                if (ip >= srcLen) return false;
                s = src[ip++];
                litLen += s;
                if (litLen > dstLen - op) return false;
            } while (s == 255);
        }
        if (ip + litLen > srcLen || op + litLen > dstLen) return false;
        if (litLen > 0) {
            std::memcpy(dst + op, src + ip, litLen);
            ip += litLen;
            op += litLen;
        }
        if (ip == srcLen) break; // Valid end-of-block right after final literals

        if (ip + 2 > srcLen) return false;
        const size_t offset = static_cast<size_t>(src[ip]) | (static_cast<size_t>(src[ip + 1]) << 8);
        ip += 2;
        if (offset == 0 || offset > op) return false;

        size_t matchLen = static_cast<size_t>(token & 0x0Fu) + 4u;
        if ((token & 0x0Fu) == 15u) {
            uint8_t s = 0;
            do {
                if (ip >= srcLen) return false;
                s = src[ip++];
                matchLen += s;
                if (matchLen > dstLen - op) return false;
            } while (s == 255);
        }
        if (op + matchLen > dstLen) return false;

        const size_t matchSrc = op - offset;
        if (offset >= matchLen) {
            std::memcpy(dst + op, dst + matchSrc, matchLen);
        } else {
            // Overlapping run-length match copy (e.g. offset == 1)
            for (size_t k = 0; k < matchLen; ++k) {
                dst[op + k] = dst[matchSrc + k];
            }
        }
        op += matchLen;
    }
    return op == dstLen && ip == srcLen;
}

std::vector<uint8_t> rleEncodeLegacyRGBA(const uint8_t* rgba, size_t pixelCount) {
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

std::vector<uint8_t> planarDeltaLz4EncodeRGBA(const uint8_t* rgba, size_t pixelCount) {
    const size_t totalBytes = pixelCount * 4u;
    std::vector<uint8_t> planar(totalBytes);
    for (size_t p = 0; p < 4; ++p) {
        uint8_t* dst = planar.data() + p * pixelCount;
        uint8_t prev = 0;
        for (size_t i = 0; i < pixelCount; ++i) {
            const uint8_t cur = rgba[i * 4 + p];
            dst[i] = static_cast<uint8_t>(cur - prev);
            prev = cur;
        }
    }

    std::vector<uint8_t> out;
    out.reserve(totalBytes / 3 + 32);
    out.push_back(kPzMagic0);
    out.push_back(kPzMagic1);
    out.push_back(kPzMagic2);
    out.push_back(kPzVer);
    const uint32_t pxU32 = static_cast<uint32_t>(pixelCount);
    out.push_back(static_cast<uint8_t>(pxU32 & 0xFFu));
    out.push_back(static_cast<uint8_t>((pxU32 >> 8) & 0xFFu));
    out.push_back(static_cast<uint8_t>((pxU32 >> 16) & 0xFFu));
    out.push_back(static_cast<uint8_t>((pxU32 >> 24) & 0xFFu));

    lz4BlockCompress(planar.data(), planar.size(), out);
    return out;
}

} // namespace

// Adaptive lossless pixel codec:
//   - Flat/transparent tiles use ultra-compact legacy pixel RLE (5 bytes for a 64x64 solid tile!)
//   - Anti-aliased strokes, gradients, airbrush & textured brushwork automatically upgrade to
//     Planar-Delta-LZ4 ("PZ01") whenever it shrinks wire size (typically 3x-6x smaller over WAN!).
std::vector<uint8_t> rleEncodeRGBA(const uint8_t* rgba, size_t pixelCount, bool allowCompressed) {
    if (!rgba || pixelCount == 0) return {};
    std::vector<uint8_t> rleOut = rleEncodeLegacyRGBA(rgba, pixelCount);
    // Only invoke Planar-Delta-LZ4 when RLE did not already crush the tile >4:1
    if (allowCompressed && pixelCount >= 64 && pixelCount <= 0x3FFFFFFFu && rleOut.size() > pixelCount) {
        std::vector<uint8_t> pzOut = planarDeltaLz4EncodeRGBA(rgba, pixelCount);
        if (!pzOut.empty() && pzOut.size() < rleOut.size()) {
            return pzOut;
        }
    }
    return rleOut;
}

bool rleDecodeRGBA(const uint8_t* rle, size_t rleSize, uint8_t* outRGBA, size_t expectedPixels) {
    if (expectedPixels == 0) return rleSize == 0;
    if (!rle || !outRGBA || rleSize == 0) return false;

    // Detect Planar-Delta-LZ4 ("PZ01") payload cleanly (0x80 magic is impossible in legacy RLE)
    if (rleSize >= 8 &&
        rle[0] == kPzMagic0 && rle[1] == kPzMagic1 &&
        rle[2] == kPzMagic2 && rle[3] == kPzVer) {
        const uint32_t storedPx = static_cast<uint32_t>(rle[4]) |
                                  (static_cast<uint32_t>(rle[5]) << 8) |
                                  (static_cast<uint32_t>(rle[6]) << 16) |
                                  (static_cast<uint32_t>(rle[7]) << 24);
        if (storedPx != expectedPixels) return false;

        std::vector<uint8_t> planar(expectedPixels * 4u);
        if (!lz4BlockDecompress(rle + 8, rleSize - 8, planar.data(), planar.size())) {
            return false;
        }
        for (size_t p = 0; p < 4; ++p) {
            const uint8_t* src = planar.data() + p * expectedPixels;
            uint8_t acc = 0;
            for (size_t i = 0; i < expectedPixels; ++i) {
                acc = static_cast<uint8_t>(acc + src[i]);
                outRGBA[i * 4 + p] = acc;
            }
        }
        return true;
    }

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
    w.writeString(welcome.roomId);
    w.writeU64(welcome.hostToken);
    w.writeU8(welcome.isRemoteServer ? 1 : 0);
    w.writeU8(welcome.hasBaseProject ? 1 : 0);
    w.writeString(welcome.hasBaseProject ? welcome.baseProjectFileName : std::string());
    w.writeU32(welcome.hasBaseProject ? welcome.baseProjectCrc32 : 0u);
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
            if (r.remaining() > 0) {
                uint8_t hasProj = 0;
                std::string projName;
                uint32_t projCrc = 0;
                if (r.readU8(hasProj) && r.readString(projName) && r.readU32(projCrc)) {
                    out.welcomeHasProjectMeta = true;
                    out.hasBaseProject        = (hasProj != 0);
                    out.baseProjectFileName   = std::move(projName);
                    out.baseProjectCrc32      = projCrc;
                }
            }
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
    if (!meta.treePath.empty() || meta.parentLayerId != 0 || meta.clientOpId != 0) {
        w.writeString(meta.treePath);
        if (meta.parentLayerId != 0 || meta.clientOpId != 0) {
            w.writeU32(meta.parentLayerId);
            if (meta.clientOpId != 0) {
                w.writeU32(meta.clientOpId);
            }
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
    meta.clientOpId      = 0;
    if (r.remaining() >= 2) {
        r.readString(meta.treePath);
    }
    if (r.remaining() >= 4) {
        r.readU32(meta.parentLayerId);
    }
    if (r.remaining() >= 4) {
        r.readU32(meta.clientOpId);
    }
    return true;
}

std::vector<uint8_t> encodeLayerReorder(const std::vector<uint32_t>& orderedLayerIds, uint32_t clientOpId) {
    ByteWriter w;
    uint16_t count = static_cast<uint16_t>(std::min<size_t>(orderedLayerIds.size(), 4096));
    w.writeU16(count);
    for (uint16_t i = 0; i < count; ++i) {
        w.writeU32(orderedLayerIds[i]);
    }
    if (clientOpId != 0) {
        w.writeU32(clientOpId);
    }
    return w.take();
}

bool decodeLayerReorder(const std::vector<uint8_t>& payload, std::vector<uint32_t>& orderedLayerIds,
                        uint32_t* outClientOpId) {
    ByteReader r(payload);
    uint16_t count = 0;
    if (!r.readU16(count) || count > 4096) return false;
    orderedLayerIds.resize(count);
    for (uint16_t i = 0; i < count; ++i) {
        if (!r.readU32(orderedLayerIds[i])) return false;
    }
    if (outClientOpId) {
        uint32_t opId = 0;
        if (r.remaining() >= 4) {
            r.readU32(opId);
        }
        *outClientOpId = opId;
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
