#pragma once

#include "csp_paletea/protocol.h"
#include "csp_paletea/sparse_tile_surface.h"
#include <cstdint>
#include <vector>

namespace cspdp {

// Lightweight 2-bit-per-pixel ownership tracker for collaborative same-layer editing.
//
// Why this exists:
//   Clip Studio Paint stores native Ctrl+Z / Ctrl+Y snapshots at internal tile granularity
//   (typically 128x128 or 256x256). When Teammate B draws on the SAME layer over/near Artist A's
//   stroke and Artist A later presses Ctrl+Z (or Ctrl+Y), CSP restores the entire internal tile
//   to its pre-stroke snapshot, collaterally wiping Teammate B's pixels inside that tile.
//
// How this works (0 bytes on single-user layers; ~2-4 MiB on 4000x4000 shared layers):
//   - Lazy-allocated ONLY when a remote peer actually writes pixels into this layer.
//   - Marks pixels modified by ANY remote peer (supports 2, 3, or N peers on the same layer!).
//   - Supports unlimited consecutive Ctrl+Z / Ctrl+Y presses using a single 1-bit remote mask
//     plus a lazy 1-bit prior-remote mask (re-arms protection if a local overpaint is undone).
//   - Never interferes with deliberate non-Undo edits (Eraser, Brush overpaint, Selection+Delete).
class SharedLayerUndoGuard {
public:
    struct RectPatch {
        uint16_t x = 0;
        uint16_t y = 0;
        uint16_t w = 0;
        uint16_t h = 0;
        std::vector<uint8_t> rgba;
        std::vector<uint8_t> beforeRgba; // Previous baseline pixels for rollback if network send fails
    };

    void clear();
    bool hasAnyRemotePixels() const { return !remoteOwnedBits_.empty(); }
    size_t memoryBytes() const { return remoteOwnedBits_.size() + priorRemoteBits_.size(); }

    // Records pixels written by a remote peer on (rx, ry, rw, rh).
    // prevBaselineRGBA may be empty (treated as all transparent).
    void recordRemoteRect(uint16_t cw, uint16_t ch,
                          uint16_t rx, uint16_t ry, uint16_t rw, uint16_t rh,
                          const std::vector<uint8_t>& prevBaselineRGBA,
                          const uint8_t* newRemoteRGBA);

    // Sparse-tile overload (0 bytes for transparent tiles on 4000x4000+ canvases!)
    void recordRemoteRect(uint16_t cw, uint16_t ch,
                          uint16_t rx, uint16_t ry, uint16_t rw, uint16_t rh,
                          const SparseTileSurface& prevBaselineTiles,
                          const uint8_t* newRemoteRGBA);

    // Diffs a local CSP read rect (ux, uy, uw, uh) against lastSyncedRGBA, producing:
    //   - outDirtyToSend: tight sub-rects of genuine local changes to transmit to peers
    //   - outRestoreToCsp: tight sub-rects of remote-owned pixels collaterally wiped by CSP
    //     Ctrl+Z / Ctrl+Y that must be written back into local CSP!
    // Also mutates rectRGBA (restoring protected remote pixels) and updates lastSyncedRGBA.
    void diffAndProtectLocalRead(uint16_t cw, uint16_t ch,
                                 int ux, int uy, int uw, int uh,
                                 bool wasEmptyBaseline,
                                 bool undoProtectActive,
                                 std::vector<uint8_t>& rectRGBA,
                                 std::vector<uint8_t>& lastSyncedRGBA,
                                 std::vector<RectPatch>& outDirtyToSend,
                                 std::vector<RectPatch>& outRestoreToCsp);

    // Sparse-tile overload (diff directly against sparse 64x64 tiles with ZERO full-canvas allocation!)
    void diffAndProtectLocalRead(uint16_t cw, uint16_t ch,
                                 int ux, int uy, int uw, int uh,
                                 bool wasEmptyBaseline,
                                 bool undoProtectActive,
                                 std::vector<uint8_t>& rectRGBA,
                                 SparseTileSurface& lastSyncedTiles,
                                 std::vector<RectPatch>& outDirtyToSend,
                                 std::vector<RectPatch>& outRestoreToCsp);

private:
    void ensureDimensions(uint16_t cw, uint16_t ch);
    void ensureRemoteBits();
    void ensurePriorBits();

    bool isRemoteOwned(size_t pxIdx) const;
    void setRemoteOwned(size_t pxIdx, bool v);
    bool hasPriorRemote(size_t pxIdx) const;
    void setPriorRemote(size_t pxIdx, bool v);

    uint16_t width_  = 0;
    uint16_t height_ = 0;
    std::vector<uint8_t> remoteOwnedBits_; // 1 bit/pixel: currently owned by a remote teammate
    std::vector<uint8_t> priorRemoteBits_; // 1 bit/pixel: remote stroke existed before local overpaint
};

} // namespace cspdp
