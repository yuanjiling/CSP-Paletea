#pragma once

#include "csp_paletea/protocol.h"
#include "csp_paletea/sparse_tile_surface.h"
#include <cstdint>
#include <string>
#include <unordered_map>
#include <vector>

namespace cspdp {

struct Layer {
    LayerMeta         meta;
    SparseTileSurface pixels; // Sparse 64x64 straight-alpha RGBA8 tiles (0 bytes when blank!)
};

struct UndoEntry {
    uint8_t      userId  = 0;
    uint32_t     layerId = 0;
    uint16_t     x       = 0;
    uint16_t     y       = 0;
    uint16_t     w       = 0;
    uint16_t     h       = 0;
    std::vector<uint8_t> beforeRle;
    std::vector<uint8_t> afterRle;
};

class CanvasEngine {
public:
    CanvasEngine(uint16_t width = 1024, uint16_t height = 768);

    void reset(uint16_t width, uint16_t height);

    uint16_t width() const { return width_; }
    uint16_t height() const { return height_; }

    // Layer management
    bool createLayer(const LayerMeta& meta);
    bool updateLayer(const LayerMeta& meta);
    bool deleteLayer(uint32_t layerId);
    bool reorderLayers(const std::vector<uint32_t>& orderedLayerIds);
    Layer* findLayer(uint32_t layerId);
    const Layer* findLayer(uint32_t layerId) const;
    const std::vector<Layer>& layers() const { return layers_; }

    // Checks whether `userId` is allowed to paint on `layerId`.
    // Allows mutual editing when `allowOthersEdit` is true and layer is not locked!
    bool canEditLayer(uint32_t layerId, uint8_t userId) const;

    // Deterministic dab rasterization (straight-alpha RGBA)
    // Optionally returns a dirty bounding rect [outX, outY, outW, outH].
    bool applyStrokeDabs(const StrokeDabsCmd& cmd, uint8_t actorUserId,
                         uint16_t* outX = nullptr, uint16_t* outY = nullptr,
                         uint16_t* outW = nullptr, uint16_t* outH = nullptr);

    // Tile-level patch (used for CSP FilterRun sync, Undo/Redo, and snapshots)
    bool applyTilePatch(const TilePatchCmd& cmd, uint8_t actorUserId, bool bypassPermission = false);

    // Computes dirty 64x64 tile patches comparing `externalRGBA` against `layerId`
    std::vector<TilePatchCmd> computeDirtyTiles(uint32_t layerId, const uint8_t* externalRGBA) const;

    // Extracts a rectangular region as RLE-encoded RGBA
    bool extractRegionRle(uint32_t layerId, uint16_t x, uint16_t y, uint16_t w, uint16_t h,
                          std::vector<uint8_t>& outRle) const;

    // Replaces an entire layer's pixels from RLE (used during Snapshot sync)
    bool setLayerPixelsRle(uint32_t layerId, const std::vector<uint8_t>& rle);

    // Per-user undo/redo (server-authoritative, emits TilePatchCmd to broadcast)
    void recordUndo(uint8_t userId, uint32_t layerId, uint16_t x, uint16_t y, uint16_t w, uint16_t h,
                    std::vector<uint8_t> beforeRle, std::vector<uint8_t> afterRle);
    bool popUndoForUser(uint8_t userId, TilePatchCmd& outPatch);
    bool popRedoForUser(uint8_t userId, TilePatchCmd& outPatch);

    // Composites all visible layers onto a white background into BGRA32 (top-down, Win32 DIB ready)
    void compositeToBGRA(std::vector<uint8_t>& outBGRA, bool whiteBackground = true) const;

    // Composites all visible layers into straight RGBA32
    void compositeToRGBA(std::vector<uint8_t>& outRGBA, bool whiteBackground = true) const;

    // Computes deterministic 64-bit FNV-1a checksum of all layers + metadata (for convergence tests)
    uint64_t computeStateHash() const;

    // Total sparse pixel RAM currently allocated across all layers (bytes)
    size_t totalPixelMemoryBytes() const;

    // Writes an RGBA buffer to a standard PNG file (zero external dependencies)
    static bool writePngFile(const std::string& path, uint16_t w, uint16_t h, const uint8_t* rgba);
    static bool writePngBytes(uint16_t w, uint16_t h, const uint8_t* rgba, std::vector<uint8_t>& outPng);
    // Ultra-fast RFC 1951 compressed blank RGBA PNG generators (0 RGBA RAM, ~100KB for 2000x2000!)
    static bool writeBlankTransparentPngBytes(uint16_t w, uint16_t h, std::vector<uint8_t>& outPng);
    static bool writeBlankWhitePngBytes(uint16_t w, uint16_t h, std::vector<uint8_t>& outPng);

private:
    uint16_t width_  = 1024;
    uint16_t height_ = 768;
    std::vector<Layer> layers_;

    std::unordered_map<uint8_t, std::vector<UndoEntry>> undoStacks_;
    std::unordered_map<uint8_t, std::vector<UndoEntry>> redoStacks_;
    static constexpr size_t kMaxUndoPerUser = 40;
};

} // namespace cspdp
