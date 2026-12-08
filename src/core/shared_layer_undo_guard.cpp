#include "csp_paletea/shared_layer_undo_guard.h"

#include <algorithm>
#include <cstring>

namespace cspdp {

void SharedLayerUndoGuard::clear() {
    width_  = 0;
    height_ = 0;
    remoteOwnedBits_.clear();
    priorRemoteBits_.clear();
}

void SharedLayerUndoGuard::ensureDimensions(uint16_t cw, uint16_t ch) {
    if (width_ != cw || height_ != ch) {
        width_  = cw;
        height_ = ch;
        remoteOwnedBits_.clear();
        priorRemoteBits_.clear();
    }
}

void SharedLayerUndoGuard::ensureRemoteBits() {
    if (remoteOwnedBits_.empty() && width_ > 0 && height_ > 0) {
        const size_t totalPx = static_cast<size_t>(width_) * height_;
        remoteOwnedBits_.assign((totalPx + 7u) >> 3, 0);
    }
}

void SharedLayerUndoGuard::ensurePriorBits() {
    if (priorRemoteBits_.empty() && width_ > 0 && height_ > 0) {
        const size_t totalPx = static_cast<size_t>(width_) * height_;
        priorRemoteBits_.assign((totalPx + 7u) >> 3, 0);
    }
}

bool SharedLayerUndoGuard::isRemoteOwned(size_t pxIdx) const {
    const size_t byteIdx = pxIdx >> 3;
    if (byteIdx >= remoteOwnedBits_.size()) return false;
    return (remoteOwnedBits_[byteIdx] & static_cast<uint8_t>(1u << (pxIdx & 7u))) != 0;
}

void SharedLayerUndoGuard::setRemoteOwned(size_t pxIdx, bool v) {
    if (v) {
        ensureRemoteBits();
        const size_t byteIdx = pxIdx >> 3;
        if (byteIdx < remoteOwnedBits_.size()) {
            remoteOwnedBits_[byteIdx] |= static_cast<uint8_t>(1u << (pxIdx & 7u));
        }
    } else {
        const size_t byteIdx = pxIdx >> 3;
        if (byteIdx < remoteOwnedBits_.size()) {
            remoteOwnedBits_[byteIdx] &= static_cast<uint8_t>(~(1u << (pxIdx & 7u)));
        }
    }
}

bool SharedLayerUndoGuard::hasPriorRemote(size_t pxIdx) const {
    const size_t byteIdx = pxIdx >> 3;
    if (byteIdx >= priorRemoteBits_.size()) return false;
    return (priorRemoteBits_[byteIdx] & static_cast<uint8_t>(1u << (pxIdx & 7u))) != 0;
}

void SharedLayerUndoGuard::setPriorRemote(size_t pxIdx, bool v) {
    if (v) {
        ensurePriorBits();
        const size_t byteIdx = pxIdx >> 3;
        if (byteIdx < priorRemoteBits_.size()) {
            priorRemoteBits_[byteIdx] |= static_cast<uint8_t>(1u << (pxIdx & 7u));
        }
    } else {
        const size_t byteIdx = pxIdx >> 3;
        if (byteIdx < priorRemoteBits_.size()) {
            priorRemoteBits_[byteIdx] &= static_cast<uint8_t>(~(1u << (pxIdx & 7u)));
        }
    }
}

void SharedLayerUndoGuard::recordRemoteRect(uint16_t cw, uint16_t ch,
                                            uint16_t rx, uint16_t ry, uint16_t rw, uint16_t rh,
                                            const std::vector<uint8_t>& prevBaselineRGBA,
                                            const uint8_t* newRemoteRGBA) {
    if (!newRemoteRGBA || cw == 0 || ch == 0 || rw == 0 || rh == 0) return;
    if (static_cast<uint32_t>(rx) + rw > cw || static_cast<uint32_t>(ry) + rh > ch) return;
    ensureDimensions(cw, ch);

    const bool hasPrev = (prevBaselineRGBA.size() == static_cast<size_t>(cw) * ch * 4);
    for (uint16_t r = 0; r < rh; ++r) {
        const size_t rowPxBase = static_cast<size_t>(ry + r) * cw + rx;
        const uint32_t* newRow = reinterpret_cast<const uint32_t*>(newRemoteRGBA + static_cast<size_t>(r) * rw * 4);
        const uint32_t* oldRow = hasPrev
            ? reinterpret_cast<const uint32_t*>(prevBaselineRGBA.data() + rowPxBase * 4)
            : nullptr;
        for (uint16_t c = 0; c < rw; ++c) {
            const uint32_t newPx = newRow[c];
            const uint32_t oldPx = oldRow ? oldRow[c] : 0u;
            if (newPx == oldPx) continue;

            const size_t idx = rowPxBase + c;
            const bool newOpaque = ((newPx & 0xFF000000u) != 0u);
            if (newOpaque) {
                setRemoteOwned(idx, true);
            } else {
                // Remote cleared pixel to transparent (e.g. remote undo/erase)
                setRemoteOwned(idx, false);
                setPriorRemote(idx, false);
            }
        }
    }
}

void SharedLayerUndoGuard::diffAndProtectLocalRead(uint16_t cw, uint16_t ch,
                                                   int ux, int uy, int uw, int uh,
                                                   bool wasEmptyBaseline,
                                                   bool undoProtectActive,
                                                   std::vector<uint8_t>& rectRGBA,
                                                   std::vector<uint8_t>& lastSyncedRGBA,
                                                   std::vector<RectPatch>& outDirtyToSend,
                                                   std::vector<RectPatch>& outRestoreToCsp) {
    if (cw == 0 || ch == 0 || uw <= 0 || uh <= 0) return;
    if (ux < 0 || uy < 0 || ux + uw > cw || uy + uh > ch) return;
    if (rectRGBA.size() != static_cast<size_t>(uw) * uh * 4) return;
    ensureDimensions(cw, ch);

    const size_t expectedFull = static_cast<size_t>(cw) * ch * 4;
    if (lastSyncedRGBA.size() != expectedFull) {
        lastSyncedRGBA.assign(expectedFull, 0);
        wasEmptyBaseline = true;
    }

    const bool hasTracking = (!remoteOwnedBits_.empty() || !priorRemoteBits_.empty());

    for (int ty = uy; ty < uy + uh; ty += kTileSize) {
        const uint16_t th = static_cast<uint16_t>(std::min<int>(kTileSize, uy + uh - ty));
        for (int tx = ux; tx < ux + uw; tx += kTileSize) {
            const uint16_t tw = static_cast<uint16_t>(std::min<int>(kTileSize, ux + uw - tx));

            int sendMinC = tw, sendMinR = th, sendMaxC = -1, sendMaxR = -1;
            int restMinC = tw, restMinR = th, restMaxC = -1, restMaxR = -1;

            if (wasEmptyBaseline && !hasTracking) {
                // Ultra-fast path for fresh single-user layer: tight non-zero-alpha bbox
                for (uint16_t r = 0; r < th; ++r) {
                    const uint32_t* rectRow = reinterpret_cast<const uint32_t*>(
                        rectRGBA.data() + (static_cast<size_t>((ty - uy) + r) * uw + (tx - ux)) * 4);
                    for (uint16_t c = 0; c < tw; ++c) {
                        if ((rectRow[c] & 0xFF000000u) != 0u) {
                            if (c < sendMinC) sendMinC = c;
                            if (c > sendMaxC) sendMaxC = c;
                            if (r < sendMinR) sendMinR = r;
                            if (r > sendMaxR) sendMaxR = r;
                        }
                    }
                }
            } else {
                for (uint16_t r = 0; r < th; ++r) {
                    const size_t fullRowPx = static_cast<size_t>(ty + r) * cw + tx;
                    const size_t fullOff   = fullRowPx * 4;
                    const size_t rectOff   = (static_cast<size_t>((ty - uy) + r) * uw + (tx - ux)) * 4;

                    if (std::memcmp(rectRGBA.data() + rectOff,
                                    lastSyncedRGBA.data() + fullOff,
                                    static_cast<size_t>(tw) * 4) == 0) {
                        continue; // 0 ns skip on unchanged rows (huge win on 4000x4000!)
                    }

                    uint32_t* rectRow = reinterpret_cast<uint32_t*>(rectRGBA.data() + rectOff);
                    const uint32_t* prevRow = reinterpret_cast<const uint32_t*>(lastSyncedRGBA.data() + fullOff);

                    for (uint16_t c = 0; c < tw; ++c) {
                        const uint32_t curPx  = rectRow[c];
                        const uint32_t prevPx = prevRow[c];
                        if (curPx == prevPx) continue;

                        const size_t pxIdx = fullRowPx + c;
                        if (hasTracking && undoProtectActive && isRemoteOwned(pxIdx)) {
                            // Collateral wipe from CSP tile-level Ctrl+Z / Ctrl+Y:
                            // Restore remote teammate's pixel locally & DO NOT transmit the gap!
                            rectRow[c] = prevPx;
                            if (c < restMinC) restMinC = c;
                            if (c > restMaxC) restMaxC = c;
                            if (r < restMinR) restMinR = r;
                            if (r > restMaxR) restMaxR = r;
                        } else {
                            // Genuine local change (local draw/erase OR local stroke undone)
                            if (c < sendMinC) sendMinC = c;
                            if (c > sendMaxC) sendMaxC = c;
                            if (r < sendMinR) sendMinR = r;
                            if (r > sendMaxR) sendMaxR = r;

                            if (hasTracking) {
                                if (undoProtectActive) {
                                    // If undoing a local overpaint revealed a teammate's underlying stroke again,
                                    // re-arm remoteOwned so subsequent consecutive Ctrl+Z steps keep protecting it!
                                    if (hasPriorRemote(pxIdx) && ((curPx & 0xFF000000u) != 0u)) {
                                        setRemoteOwned(pxIdx, true);
                                    }
                                } else {
                                    // Deliberate non-Undo edit (Brush/Eraser/Fill/Delete):
                                    // clear remote ownership so user can freely edit/erase teammate pixels!
                                    if (isRemoteOwned(pxIdx)) {
                                        setPriorRemote(pxIdx, true);
                                        setRemoteOwned(pxIdx, false);
                                    }
                                }
                            }
                        }
                    }
                }
            }

            if (sendMaxC >= sendMinC && sendMaxR >= sendMinR) {
                const uint16_t sx = static_cast<uint16_t>(tx + sendMinC);
                const uint16_t sy = static_cast<uint16_t>(ty + sendMinR);
                const uint16_t sw = static_cast<uint16_t>(sendMaxC - sendMinC + 1);
                const uint16_t sh = static_cast<uint16_t>(sendMaxR - sendMinR + 1);
                RectPatch rp;
                rp.x = sx; rp.y = sy; rp.w = sw; rp.h = sh;
                rp.rgba.resize(static_cast<size_t>(sw) * sh * 4);
                rp.beforeRgba.resize(static_cast<size_t>(sw) * sh * 4);
                for (uint16_t r = 0; r < sh; ++r) {
                    const size_t fullOff = (static_cast<size_t>(sy + r) * cw + sx) * 4;
                    const size_t rectOff = (static_cast<size_t>((sy - uy) + r) * uw + (sx - ux)) * 4;
                    std::memcpy(rp.beforeRgba.data() + static_cast<size_t>(r) * sw * 4,
                                lastSyncedRGBA.data() + fullOff,
                                static_cast<size_t>(sw) * 4);
                    std::memcpy(rp.rgba.data() + static_cast<size_t>(r) * sw * 4,
                                rectRGBA.data() + rectOff,
                                static_cast<size_t>(sw) * 4);
                    std::memcpy(lastSyncedRGBA.data() + fullOff,
                                rectRGBA.data() + rectOff,
                                static_cast<size_t>(sw) * 4);
                }
                outDirtyToSend.push_back(std::move(rp));
            }

            if (restMaxC >= restMinC && restMaxR >= restMinR) {
                const uint16_t rx = static_cast<uint16_t>(tx + restMinC);
                const uint16_t ry = static_cast<uint16_t>(ty + restMinR);
                const uint16_t rw = static_cast<uint16_t>(restMaxC - restMinC + 1);
                const uint16_t rh = static_cast<uint16_t>(restMaxR - restMinR + 1);
                RectPatch rp;
                rp.x = rx; rp.y = ry; rp.w = rw; rp.h = rh;
                rp.rgba.resize(static_cast<size_t>(rw) * rh * 4);
                for (uint16_t r = 0; r < rh; ++r) {
                    const size_t rectOff = (static_cast<size_t>((ry - uy) + r) * uw + (rx - ux)) * 4;
                    std::memcpy(rp.rgba.data() + static_cast<size_t>(r) * rw * 4,
                                rectRGBA.data() + rectOff,
                                static_cast<size_t>(rw) * 4);
                }
                outRestoreToCsp.push_back(std::move(rp));
            }
        }
    }
}

void SharedLayerUndoGuard::recordRemoteRect(uint16_t cw, uint16_t ch,
                                            uint16_t rx, uint16_t ry, uint16_t rw, uint16_t rh,
                                            const SparseTileSurface& prevBaselineTiles,
                                            const uint8_t* newRemoteRGBA) {
    if (!newRemoteRGBA || cw == 0 || ch == 0 || rw == 0 || rh == 0) return;
    if (static_cast<uint32_t>(rx) + rw > cw || static_cast<uint32_t>(ry) + rh > ch) return;
    ensureDimensions(cw, ch);

    std::vector<uint8_t> prevRect;
    const bool hasPrev = !prevBaselineTiles.empty();
    if (hasPrev) {
        prevRect.resize(static_cast<size_t>(rw) * rh * 4u);
        prevBaselineTiles.readRectRGBA(rx, ry, rw, rh, prevRect.data());
    }

    for (uint16_t r = 0; r < rh; ++r) {
        const size_t rowPxBase = static_cast<size_t>(ry + r) * cw + rx;
        const uint32_t* newRow = reinterpret_cast<const uint32_t*>(newRemoteRGBA + static_cast<size_t>(r) * rw * 4u);
        const uint32_t* oldRow = hasPrev
            ? reinterpret_cast<const uint32_t*>(prevRect.data() + static_cast<size_t>(r) * rw * 4u)
            : nullptr;
        for (uint16_t c = 0; c < rw; ++c) {
            const uint32_t newPx = newRow[c];
            const uint32_t oldPx = oldRow ? oldRow[c] : 0u;
            if (newPx == oldPx) continue;

            const size_t idx = rowPxBase + c;
            const bool newOpaque = ((newPx & 0xFF000000u) != 0u);
            if (newOpaque) {
                setRemoteOwned(idx, true);
            } else {
                setRemoteOwned(idx, false);
                setPriorRemote(idx, false);
            }
        }
    }
}

void SharedLayerUndoGuard::diffAndProtectLocalRead(uint16_t cw, uint16_t ch,
                                                   int ux, int uy, int uw, int uh,
                                                   bool wasEmptyBaseline,
                                                   bool undoProtectActive,
                                                   std::vector<uint8_t>& rectRGBA,
                                                   SparseTileSurface& lastSyncedTiles,
                                                   std::vector<RectPatch>& outDirtyToSend,
                                                   std::vector<RectPatch>& outRestoreToCsp) {
    if (cw == 0 || ch == 0 || uw <= 0 || uh <= 0) return;
    if (ux < 0 || uy < 0 || ux + uw > cw || uy + uh > ch) return;
    if (rectRGBA.size() != static_cast<size_t>(uw) * uh * 4u) return;
    ensureDimensions(cw, ch);

    if (lastSyncedTiles.empty()) {
        wasEmptyBaseline = true;
    }

    const bool hasTracking = (!remoteOwnedBits_.empty() || !priorRemoteBits_.empty());
    std::vector<uint8_t> prevSubTile;

    for (int ty = uy; ty < uy + uh; ty += kTileSize) {
        const uint16_t th = static_cast<uint16_t>(std::min<int>(kTileSize, uy + uh - ty));
        for (int tx = ux; tx < ux + uw; tx += kTileSize) {
            const uint16_t tw = static_cast<uint16_t>(std::min<int>(kTileSize, ux + uw - tx));

            int sendMinC = tw, sendMinR = th, sendMaxC = -1, sendMaxR = -1;
            int restMinC = tw, restMinR = th, restMaxC = -1, restMaxR = -1;

            // Fast check if this exact 64x64 block aligns with a single sparse tile
            const bool alignedSingleTile = ((tx % kTileSize) == 0 && (ty % kTileSize) == 0);
            const uint8_t* directTile = alignedSingleTile
                ? lastSyncedTiles.findTile(static_cast<uint16_t>(tx / kTileSize),
                                           static_cast<uint16_t>(ty / kTileSize))
                : nullptr;

            if ((wasEmptyBaseline || (alignedSingleTile && !directTile)) && !hasTracking) {
                for (uint16_t r = 0; r < th; ++r) {
                    const uint8_t* rectRowBytes = rectRGBA.data() +
                        (static_cast<size_t>((ty - uy) + r) * uw + (tx - ux)) * 4u;
                    if (SparseTileSurface::isBufferAllZero(rectRowBytes, static_cast<size_t>(tw) * 4u)) {
                        continue;
                    }
                    const uint32_t* rectRow = reinterpret_cast<const uint32_t*>(rectRowBytes);
                    for (uint16_t c = 0; c < tw; ++c) {
                        if ((rectRow[c] & 0xFF000000u) != 0u) {
                            if (c < sendMinC) sendMinC = c;
                            if (c > sendMaxC) sendMaxC = c;
                            if (r < sendMinR) sendMinR = r;
                            if (r > sendMaxR) sendMaxR = r;
                        }
                    }
                }
            } else {
                const uint8_t* prevBase = nullptr;
                size_t prevStridePx = 0;
                if (alignedSingleTile && directTile) {
                    prevBase     = directTile;
                    prevStridePx = SparseTileSurface::kTileDim;
                } else if (!alignedSingleTile && !lastSyncedTiles.empty()) {
                    prevSubTile.resize(static_cast<size_t>(tw) * th * 4u);
                    lastSyncedTiles.readRectRGBA(tx, ty, tw, th, prevSubTile.data());
                    prevBase     = prevSubTile.data();
                    prevStridePx = tw;
                }

                for (uint16_t r = 0; r < th; ++r) {
                    const size_t fullRowPx = static_cast<size_t>(ty + r) * cw + tx;
                    const size_t rectOff   = (static_cast<size_t>((ty - uy) + r) * uw + (tx - ux)) * 4u;
                    const uint8_t* prevRowBytes = prevBase ? (prevBase + static_cast<size_t>(r) * prevStridePx * 4u) : nullptr;

                    if (prevRowBytes) {
                        if (std::memcmp(rectRGBA.data() + rectOff, prevRowBytes, static_cast<size_t>(tw) * 4u) == 0) {
                            continue;
                        }
                    } else if (SparseTileSurface::isBufferAllZero(rectRGBA.data() + rectOff, static_cast<size_t>(tw) * 4u)) {
                        continue;
                    }

                    uint32_t* rectRow = reinterpret_cast<uint32_t*>(rectRGBA.data() + rectOff);
                    const uint32_t* prevRow = reinterpret_cast<const uint32_t*>(prevRowBytes);

                    for (uint16_t c = 0; c < tw; ++c) {
                        const uint32_t curPx  = rectRow[c];
                        const uint32_t prevPx = prevRow ? prevRow[c] : 0u;
                        if (curPx == prevPx) continue;

                        const size_t pxIdx = fullRowPx + c;
                        if (hasTracking && undoProtectActive && isRemoteOwned(pxIdx)) {
                            rectRow[c] = prevPx;
                            if (c < restMinC) restMinC = c;
                            if (c > restMaxC) restMaxC = c;
                            if (r < restMinR) restMinR = r;
                            if (r > restMaxR) restMaxR = r;
                        } else {
                            if (c < sendMinC) sendMinC = c;
                            if (c > sendMaxC) sendMaxC = c;
                            if (r < sendMinR) sendMinR = r;
                            if (r > sendMaxR) sendMaxR = r;

                            if (hasTracking) {
                                if (undoProtectActive) {
                                    if (hasPriorRemote(pxIdx) && ((curPx & 0xFF000000u) != 0u)) {
                                        setRemoteOwned(pxIdx, true);
                                    }
                                } else {
                                    if (isRemoteOwned(pxIdx)) {
                                        setPriorRemote(pxIdx, true);
                                        setRemoteOwned(pxIdx, false);
                                    }
                                }
                            }
                        }
                    }
                }
            }

            if (sendMaxC >= sendMinC && sendMaxR >= sendMinR) {
                const uint16_t sx = static_cast<uint16_t>(tx + sendMinC);
                const uint16_t sy = static_cast<uint16_t>(ty + sendMinR);
                const uint16_t sw = static_cast<uint16_t>(sendMaxC - sendMinC + 1);
                const uint16_t sh = static_cast<uint16_t>(sendMaxR - sendMinR + 1);
                RectPatch rp;
                rp.x = sx; rp.y = sy; rp.w = sw; rp.h = sh;
                rp.rgba.resize(static_cast<size_t>(sw) * sh * 4u);
                rp.beforeRgba.resize(static_cast<size_t>(sw) * sh * 4u);
                lastSyncedTiles.readRectRGBA(sx, sy, sw, sh, rp.beforeRgba.data());
                for (uint16_t r = 0; r < sh; ++r) {
                    const size_t rectOff = (static_cast<size_t>((sy - uy) + r) * uw + (sx - ux)) * 4u;
                    std::memcpy(rp.rgba.data() + static_cast<size_t>(r) * sw * 4u,
                                rectRGBA.data() + rectOff,
                                static_cast<size_t>(sw) * 4u);
                }
                lastSyncedTiles.writeRectRGBA(sx, sy, sw, sh, rp.rgba.data());
                outDirtyToSend.push_back(std::move(rp));
            }

            if (restMaxC >= restMinC && restMaxR >= restMinR) {
                const uint16_t rx = static_cast<uint16_t>(tx + restMinC);
                const uint16_t ry = static_cast<uint16_t>(ty + restMinR);
                const uint16_t rw = static_cast<uint16_t>(restMaxC - restMinC + 1);
                const uint16_t rh = static_cast<uint16_t>(restMaxR - restMinR + 1);
                RectPatch rp;
                rp.x = rx; rp.y = ry; rp.w = rw; rp.h = rh;
                rp.rgba.resize(static_cast<size_t>(rw) * rh * 4u);
                for (uint16_t r = 0; r < rh; ++r) {
                    const size_t rectOff = (static_cast<size_t>((ry - uy) + r) * uw + (rx - ux)) * 4u;
                    std::memcpy(rp.rgba.data() + static_cast<size_t>(r) * rw * 4u,
                                rectRGBA.data() + rectOff,
                                static_cast<size_t>(rw) * 4u);
                }
                outRestoreToCsp.push_back(std::move(rp));
            }
        }
    }
}

} // namespace cspdp
