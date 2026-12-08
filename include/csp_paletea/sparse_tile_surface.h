#pragma once

// Sparse 64x64 tile RGBA8 pixel surface for CSP-Paletea.
// Empty/transparent tiles allocate ZERO bytes and are automatically reclaimed when erased.
// Matches CSP's own sparse tile memory model so even 4000x4000 x 20+ layers use tens of MB instead of GBs.

#include "csp_paletea/protocol.h"
#include <algorithm>
#include <cstdint>
#include <cstring>
#include <unordered_map>
#include <vector>

namespace cspdp {

class SparseTileSurface {
public:
    static constexpr int    kTileDim   = kTileSize; // 64
    static constexpr size_t kTilePx    = static_cast<size_t>(kTileDim) * kTileDim;
    static constexpr size_t kTileBytes = kTilePx * 4u;

    static constexpr uint32_t makeKey(uint16_t tx, uint16_t ty) {
        return (static_cast<uint32_t>(ty) << 16) | static_cast<uint32_t>(tx);
    }
    static constexpr uint16_t keyTileX(uint32_t k) {
        return static_cast<uint16_t>(k & 0xFFFFu);
    }
    static constexpr uint16_t keyTileY(uint32_t k) {
        return static_cast<uint16_t>((k >> 16) & 0xFFFFu);
    }

    void clear() { tiles_.clear(); }
    bool empty() const { return tiles_.empty(); }
    size_t tileCount() const { return tiles_.size(); }
    size_t memoryBytes() const { return tiles_.size() * kTileBytes; }

    const std::unordered_map<uint32_t, std::vector<uint8_t>>& tiles() const { return tiles_; }
    std::unordered_map<uint32_t, std::vector<uint8_t>>& tiles() { return tiles_; }

    const uint8_t* findTile(uint16_t tx, uint16_t ty) const {
        auto it = tiles_.find(makeKey(tx, ty));
        return (it != tiles_.end() && it->second.size() == kTileBytes) ? it->second.data() : nullptr;
    }

    uint8_t* findTileMutable(uint16_t tx, uint16_t ty) {
        auto it = tiles_.find(makeKey(tx, ty));
        return (it != tiles_.end() && it->second.size() == kTileBytes) ? it->second.data() : nullptr;
    }

    uint8_t* getOrCreateTile(uint16_t tx, uint16_t ty) {
        auto& buf = tiles_[makeKey(tx, ty)];
        if (buf.size() != kTileBytes) {
            buf.assign(kTileBytes, 0);
        }
        return buf.data();
    }

    static bool isBufferAllZero(const uint8_t* data, size_t byteLen) {
        if (!data || byteLen == 0) return true;
        const size_t n64 = byteLen / 8u;
        const uint64_t* p64 = reinterpret_cast<const uint64_t*>(data);
        for (size_t i = 0; i < n64; ++i) {
            if (p64[i] != 0ULL) return false;
        }
        for (size_t i = n64 * 8u; i < byteLen; ++i) {
            if (data[i] != 0u) return false;
        }
        return true;
    }

    void pruneTileIfEmpty(uint16_t tx, uint16_t ty) {
        auto it = tiles_.find(makeKey(tx, ty));
        if (it == tiles_.end()) return;
        if (it->second.size() != kTileBytes || isBufferAllZero(it->second.data(), kTileBytes)) {
            tiles_.erase(it);
        }
    }

    bool readPixelRGBA(uint16_t x, uint16_t y, uint8_t outPx[4]) const {
        const uint16_t tx = static_cast<uint16_t>(x / kTileDim);
        const uint16_t ty = static_cast<uint16_t>(y / kTileDim);
        const uint8_t* tile = findTile(tx, ty);
        if (!tile) {
            outPx[0] = outPx[1] = outPx[2] = outPx[3] = 0;
            return false;
        }
        const int lx = x % kTileDim;
        const int ly = y % kTileDim;
        const size_t off = (static_cast<size_t>(ly) * kTileDim + lx) * 4u;
        std::memcpy(outPx, tile + off, 4u);
        return (outPx[0] | outPx[1] | outPx[2] | outPx[3]) != 0;
    }

    void readRectRGBA(int rx, int ry, int rw, int rh, uint8_t* outRGBA) const {
        if (!outRGBA || rw <= 0 || rh <= 0) return;
        if (tiles_.empty()) {
            std::memset(outRGBA, 0, static_cast<size_t>(rw) * rh * 4u);
            return;
        }
        const int x1 = rx + rw;
        const int y1 = ry + rh;
        const int tx0 = rx / kTileDim;
        const int ty0 = ry / kTileDim;
        const int tx1 = (x1 - 1) / kTileDim;
        const int ty1 = (y1 - 1) / kTileDim;

        for (int ty = ty0; ty <= ty1; ++ty) {
            const int tileY0 = ty * kTileDim;
            const int cy0 = std::max(ry, tileY0);
            const int cy1 = std::min(y1, tileY0 + kTileDim);
            const int copyH = cy1 - cy0;
            for (int tx = tx0; tx <= tx1; ++tx) {
                const int tileX0 = tx * kTileDim;
                const int cx0 = std::max(rx, tileX0);
                const int cx1 = std::min(x1, tileX0 + kTileDim);
                const int copyW = cx1 - cx0;
                const size_t rowBytes = static_cast<size_t>(copyW) * 4u;

                const uint8_t* tile = findTile(static_cast<uint16_t>(tx), static_cast<uint16_t>(ty));
                if (!tile) {
                    for (int r = 0; r < copyH; ++r) {
                        uint8_t* dst = outRGBA + (static_cast<size_t>((cy0 - ry) + r) * rw + (cx0 - rx)) * 4u;
                        std::memset(dst, 0, rowBytes);
                    }
                } else {
                    const int lx0 = cx0 - tileX0;
                    const int ly0 = cy0 - tileY0;
                    for (int r = 0; r < copyH; ++r) {
                        const uint8_t* src = tile + (static_cast<size_t>(ly0 + r) * kTileDim + lx0) * 4u;
                        uint8_t* dst = outRGBA + (static_cast<size_t>((cy0 - ry) + r) * rw + (cx0 - rx)) * 4u;
                        std::memcpy(dst, src, rowBytes);
                    }
                }
            }
        }
    }

    void writeRectRGBA(int rx, int ry, int rw, int rh, const uint8_t* inRGBA) {
        if (!inRGBA || rw <= 0 || rh <= 0) return;
        const int x1 = rx + rw;
        const int y1 = ry + rh;
        const int tx0 = rx / kTileDim;
        const int ty0 = ry / kTileDim;
        const int tx1 = (x1 - 1) / kTileDim;
        const int ty1 = (y1 - 1) / kTileDim;

        for (int ty = ty0; ty <= ty1; ++ty) {
            const int tileY0 = ty * kTileDim;
            const int cy0 = std::max(ry, tileY0);
            const int cy1 = std::min(y1, tileY0 + kTileDim);
            const int copyH = cy1 - cy0;
            for (int tx = tx0; tx <= tx1; ++tx) {
                const int tileX0 = tx * kTileDim;
                const int cx0 = std::max(rx, tileX0);
                const int cx1 = std::min(x1, tileX0 + kTileDim);
                const int copyW = cx1 - cx0;
                const size_t rowBytes = static_cast<size_t>(copyW) * 4u;

                const uint16_t utx = static_cast<uint16_t>(tx);
                const uint16_t uty = static_cast<uint16_t>(ty);
                uint8_t* tile = findTileMutable(utx, uty);

                // If tile does not exist yet, check if incoming sub-rect is all zero -> avoid allocation!
                if (!tile) {
                    bool anyNonZero = false;
                    for (int r = 0; r < copyH && !anyNonZero; ++r) {
                        const uint8_t* src = inRGBA + (static_cast<size_t>((cy0 - ry) + r) * rw + (cx0 - rx)) * 4u;
                        if (!isBufferAllZero(src, rowBytes)) {
                            anyNonZero = true;
                        }
                    }
                    if (!anyNonZero) continue;
                    tile = getOrCreateTile(utx, uty);
                }

                const int lx0 = cx0 - tileX0;
                const int ly0 = cy0 - tileY0;
                for (int r = 0; r < copyH; ++r) {
                    const uint8_t* src = inRGBA + (static_cast<size_t>((cy0 - ry) + r) * rw + (cx0 - rx)) * 4u;
                    uint8_t* dst = tile + (static_cast<size_t>(ly0 + r) * kTileDim + lx0) * 4u;
                    std::memcpy(dst, src, rowBytes);
                }
                pruneTileIfEmpty(utx, uty);
            }
        }
    }

    void readFullRGBA(uint16_t cw, uint16_t ch, std::vector<uint8_t>& outRGBA) const {
        outRGBA.assign(static_cast<size_t>(cw) * ch * 4u, 0);
        if (tiles_.empty() || cw == 0 || ch == 0) return;
        for (const auto& kv : tiles_) {
            if (kv.second.size() != kTileBytes) continue;
            const int tx0 = static_cast<int>(keyTileX(kv.first)) * kTileDim;
            const int ty0 = static_cast<int>(keyTileY(kv.first)) * kTileDim;
            if (tx0 >= cw || ty0 >= ch) continue;
            const int copyW = std::min<int>(kTileDim, static_cast<int>(cw) - tx0);
            const int copyH = std::min<int>(kTileDim, static_cast<int>(ch) - ty0);
            const size_t rowBytes = static_cast<size_t>(copyW) * 4u;
            const uint8_t* srcTile = kv.second.data();
            for (int r = 0; r < copyH; ++r) {
                uint8_t* dst = outRGBA.data() + (static_cast<size_t>(ty0 + r) * cw + tx0) * 4u;
                std::memcpy(dst, srcTile + static_cast<size_t>(r) * kTileDim * 4u, rowBytes);
            }
        }
    }

    void writeFullRGBA(uint16_t cw, uint16_t ch, const uint8_t* inRGBA) {
        tiles_.clear();
        if (!inRGBA || cw == 0 || ch == 0) return;
        writeRectRGBA(0, 0, cw, ch, inRGBA);
    }

    bool hasAnyNonZeroAlpha() const {
        for (const auto& kv : tiles_) {
            if (kv.second.size() != kTileBytes) continue;
            const uint32_t* p32 = reinterpret_cast<const uint32_t*>(kv.second.data());
            for (size_t i = 0; i < kTilePx; ++i) {
                if ((p32[i] & 0xFF000000u) != 0u) return true;
            }
        }
        return false;
    }

    bool computeTightBounds(uint16_t cw, uint16_t ch, int& outL, int& outT, int& outR, int& outB) const {
        int minX = cw, minY = ch, maxX = -1, maxY = -1;
        for (const auto& kv : tiles_) {
            if (kv.second.size() != kTileBytes) continue;
            const int tx0 = static_cast<int>(keyTileX(kv.first)) * kTileDim;
            const int ty0 = static_cast<int>(keyTileY(kv.first)) * kTileDim;
            if (tx0 >= cw || ty0 >= ch) continue;
            const int copyW = std::min<int>(kTileDim, static_cast<int>(cw) - tx0);
            const int copyH = std::min<int>(kTileDim, static_cast<int>(ch) - ty0);
            const uint32_t* p32 = reinterpret_cast<const uint32_t*>(kv.second.data());
            for (int r = 0; r < copyH; ++r) {
                const uint32_t* row = p32 + static_cast<size_t>(r) * kTileDim;
                for (int c = 0; c < copyW; ++c) {
                    if ((row[c] & 0xFF000000u) != 0u) {
                        const int gx = tx0 + c;
                        const int gy = ty0 + r;
                        if (gx < minX) minX = gx;
                        if (gx > maxX) maxX = gx;
                        if (gy < minY) minY = gy;
                        if (gy > maxY) maxY = gy;
                    }
                }
            }
        }
        if (maxX < minX || maxY < minY) {
            outL = outT = outR = outB = 0;
            return false;
        }
        outL = minX;
        outT = minY;
        outR = maxX + 1;
        outB = maxY + 1;
        return true;
    }

private:
    std::unordered_map<uint32_t, std::vector<uint8_t>> tiles_;
};

} // namespace cspdp
