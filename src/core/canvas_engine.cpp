#include "csp_paletea/canvas_engine.h"
#include <algorithm>
#include <cmath>
#include <cstring>
#include <fstream>

namespace cspdp {

namespace {

inline uint8_t clampU8(int v) {
    return static_cast<uint8_t>(v < 0 ? 0 : (v > 255 ? 255 : v));
}

// Deterministic Porter-Duff Source-Over compositing on straight-alpha RGBA8
inline void blendPixelNormal(uint8_t* dst, uint8_t sr, uint8_t sg, uint8_t sb, uint8_t sa) {
    if (sa == 0) return;
    if (sa == 255 || dst[3] == 0) {
        dst[0] = sr;
        dst[1] = sg;
        dst[2] = sb;
        dst[3] = sa;
        return;
    }
    const uint32_t da = dst[3];
    const uint32_t invSa = 255 - sa;
    const uint32_t outA = sa + (da * invSa + 127) / 255;
    if (outA == 0) {
        dst[0] = dst[1] = dst[2] = dst[3] = 0;
        return;
    }
    const uint32_t daScaled = (da * invSa + 127) / 255;
    dst[0] = clampU8(static_cast<int>((sr * sa + dst[0] * daScaled + outA / 2) / outA));
    dst[1] = clampU8(static_cast<int>((sg * sa + dst[1] * daScaled + outA / 2) / outA));
    dst[2] = clampU8(static_cast<int>((sb * sa + dst[2] * daScaled + outA / 2) / outA));
    dst[3] = clampU8(static_cast<int>(outA));
}

inline void blendPixelErase(uint8_t* dst, uint8_t eraseAlpha) {
    if (eraseAlpha == 0 || dst[3] == 0) return;
    const uint32_t newA = (static_cast<uint32_t>(dst[3]) * (255 - eraseAlpha) + 127) / 255;
    dst[3] = static_cast<uint8_t>(newA);
    if (newA == 0) {
        dst[0] = dst[1] = dst[2] = 0;
    }
}

inline uint8_t blendChannel(uint8_t s, uint8_t d, BlendMode mode) {
    const float sf = s / 255.0f;
    const float df = d / 255.0f;
    float out = sf;
    switch (mode) {
    case BlendMode::Darken:      out = std::min(sf, df); break;
    case BlendMode::Multiply:    out = sf * df; break;
    case BlendMode::ColorBurn:   out = (sf <= 0.0001f) ? 0.0f : std::max(0.0f, 1.0f - (1.0f - df) / sf); break;
    case BlendMode::LinearBurn:  out = std::max(0.0f, sf + df - 1.0f); break;
    case BlendMode::Subtract:    out = std::max(0.0f, df - sf); break;
    case BlendMode::Lighten:     out = std::max(sf, df); break;
    case BlendMode::Add:
    case BlendMode::AddGlow:     out = std::min(1.0f, sf + df); break;
    case BlendMode::Screen:      out = 1.0f - (1.0f - sf) * (1.0f - df); break;
    case BlendMode::ColorDodge:
    case BlendMode::GlowDodge:   out = (sf >= 0.9999f) ? 1.0f : std::min(1.0f, df / (1.0f - sf)); break;
    case BlendMode::Overlay:     out = (df < 0.5f) ? (2.0f * sf * df) : (1.0f - 2.0f * (1.0f - sf) * (1.0f - df)); break;
    case BlendMode::SoftLight:   out = (1.0f - 2.0f * sf) * df * df + 2.0f * sf * df; break;
    case BlendMode::HardLight:   out = (sf < 0.5f) ? (2.0f * sf * df) : (1.0f - 2.0f * (1.0f - sf) * (1.0f - df)); break;
    case BlendMode::Difference:  out = std::fabs(df - sf); break;
    case BlendMode::VividLight:
        out = (sf < 0.5f)
            ? ((sf <= 0.0001f) ? 0.0f : std::max(0.0f, 1.0f - (1.0f - df) / (2.0f * sf)))
            : ((sf >= 0.9999f) ? 1.0f : std::min(1.0f, df / (2.0f * (1.0f - sf))));
        break;
    case BlendMode::LinearLight: out = std::clamp(df + 2.0f * sf - 1.0f, 0.0f, 1.0f); break;
    case BlendMode::PinLight:    out = (sf < 0.5f) ? std::min(df, 2.0f * sf) : std::max(df, 2.0f * sf - 1.0f); break;
    case BlendMode::HardMix:     out = (sf + df >= 1.0f) ? 1.0f : 0.0f; break;
    case BlendMode::Exclusion:   out = sf + df - 2.0f * sf * df; break;
    case BlendMode::Divide:      out = (sf <= 0.0001f) ? 1.0f : std::min(1.0f, df / sf); break;
    default:                     out = sf; break;
    }
    return clampU8(static_cast<int>(std::lround(out * 255.0f)));
}

inline void compositeLayerPixel(uint8_t* dst, const uint8_t* src, uint8_t layerOpacity, BlendMode mode) {
    if (src[3] == 0 || layerOpacity == 0) return;
    uint8_t sa = static_cast<uint8_t>((static_cast<uint32_t>(src[3]) * layerOpacity + 127) / 255);
    if (sa == 0) return;

    uint8_t sr = src[0];
    uint8_t sg = src[1];
    uint8_t sb = src[2];

    if (mode != BlendMode::Normal && dst[3] > 0) {
        if (mode == BlendMode::DarkerColor) {
            int sLum = sr * 299 + sg * 587 + sb * 114;
            int dLum = dst[0] * 299 + dst[1] * 587 + dst[2] * 114;
            if (dLum < sLum) { sr = dst[0]; sg = dst[1]; sb = dst[2]; }
        } else if (mode == BlendMode::LighterColor) {
            int sLum = sr * 299 + sg * 587 + sb * 114;
            int dLum = dst[0] * 299 + dst[1] * 587 + dst[2] * 114;
            if (dLum > sLum) { sr = dst[0]; sg = dst[1]; sb = dst[2]; }
        } else if (mode == BlendMode::Luminosity) {
            float sLum = (0.299f * sr + 0.587f * sg + 0.114f * sb);
            float dLum = (0.299f * dst[0] + 0.587f * dst[1] + 0.114f * dst[2]);
            float diff = sLum - dLum;
            sr = clampU8(static_cast<int>(std::lround(dst[0] + diff)));
            sg = clampU8(static_cast<int>(std::lround(dst[1] + diff)));
            sb = clampU8(static_cast<int>(std::lround(dst[2] + diff)));
        } else if (mode == BlendMode::Color || mode == BlendMode::Hue || mode == BlendMode::Saturation) {
            float sLum = (0.299f * sr + 0.587f * sg + 0.114f * sb);
            float dLum = (0.299f * dst[0] + 0.587f * dst[1] + 0.114f * dst[2]);
            float diff = dLum - sLum;
            sr = clampU8(static_cast<int>(std::lround(sr + diff)));
            sg = clampU8(static_cast<int>(std::lround(sg + diff)));
            sb = clampU8(static_cast<int>(std::lround(sb + diff)));
        } else {
            sr = blendChannel(sr, dst[0], mode);
            sg = blendChannel(sg, dst[1], mode);
            sb = blendChannel(sb, dst[2], mode);
        }
    }
    blendPixelNormal(dst, sr, sg, sb, sa);
}

// CRC32 & Adler32 for zero-dependency standard PNG encoding
uint32_t crc32Update(uint32_t crc, const uint8_t* data, size_t len) {
    static uint32_t table[256];
    static bool initialized = false;
    if (!initialized) {
        for (uint32_t i = 0; i < 256; ++i) {
            uint32_t c = i;
            for (int k = 0; k < 8; ++k) {
                c = (c & 1) ? (0xEDB88320u ^ (c >> 1)) : (c >> 1);
            }
            table[i] = c;
        }
        initialized = true;
    }
    crc = ~crc;
    for (size_t i = 0; i < len; ++i) {
        crc = table[(crc ^ data[i]) & 0xFF] ^ (crc >> 8);
    }
    return ~crc;
}

uint32_t adler32(const uint8_t* data, size_t len) {
    uint32_t a = 1, b = 0;
    for (size_t i = 0; i < len; ++i) {
        a = (a + data[i]) % 65521;
        b = (b + a) % 65521;
    }
    return (b << 16) | a;
}

void pushBE32(std::vector<uint8_t>& out, uint32_t v) {
    out.push_back(static_cast<uint8_t>((v >> 24) & 0xFF));
    out.push_back(static_cast<uint8_t>((v >> 16) & 0xFF));
    out.push_back(static_cast<uint8_t>((v >> 8) & 0xFF));
    out.push_back(static_cast<uint8_t>(v & 0xFF));
}

void writePngChunk(std::vector<uint8_t>& out, const char type[4], const uint8_t* data, size_t len) {
    pushBE32(out, static_cast<uint32_t>(len));
    size_t typePos = out.size();
    out.insert(out.end(), type, type + 4);
    if (len > 0) {
        out.insert(out.end(), data, data + len);
    }
    uint32_t crc = crc32Update(0, out.data() + typePos, 4 + len);
    pushBE32(out, crc);
}

} // namespace

CanvasEngine::CanvasEngine(uint16_t width, uint16_t height) {
    reset(width, height);
}

void CanvasEngine::reset(uint16_t width, uint16_t height) {
    width_ = width;
    height_ = height;
    layers_.clear();
    undoStacks_.clear();
    redoStacks_.clear();
}

bool CanvasEngine::createLayer(const LayerMeta& meta) {
    if (findLayer(meta.layerId) != nullptr) return false;
    Layer layer;
    layer.meta = meta;
    if (layer.meta.parentLayerId == layer.meta.layerId) {
        layer.meta.parentLayerId = 0;
    }
    // Sparse 64x64 tiles: 0 bytes allocated until actual non-transparent pixels arrive!
    layers_.push_back(std::move(layer));
    return true;
}

bool CanvasEngine::updateLayer(const LayerMeta& meta) {
    Layer* layer = findLayer(meta.layerId);
    if (!layer) return false;
    if (meta.ownerUserId != 0) {
        layer->meta.ownerUserId = meta.ownerUserId;
    }
    layer->meta.opacity         = meta.opacity;
    layer->meta.blendMode       = meta.blendMode;
    layer->meta.visible         = meta.visible;
    layer->meta.locked          = meta.locked;
    layer->meta.allowOthersEdit = meta.allowOthersEdit;
    layer->meta.clippingMask    = meta.clippingMask;
    layer->meta.maskVisible     = meta.maskVisible;
    // Update parentLayerId safely (reject self-parenting or cycles!)
    uint32_t newParent = meta.parentLayerId;
    if (newParent != 0) {
        const Layer* p = findLayer(newParent);
        if (!p || !p->meta.isFolder || newParent == layer->meta.layerId) {
            newParent = 0;
        } else {
            uint32_t walk = newParent;
            for (int depth = 0; depth < 32 && walk != 0; ++depth) {
                if (walk == layer->meta.layerId) { newParent = 0; break; }
                const Layer* anc = findLayer(walk);
                walk = anc ? anc->meta.parentLayerId : 0;
            }
        }
    }
    layer->meta.parentLayerId = newParent;
    if (!meta.name.empty()) {
        layer->meta.name = meta.name;
    }
    return true;
}

bool CanvasEngine::deleteLayer(uint32_t layerId) {
    auto it = std::find_if(layers_.begin(), layers_.end(),
                           [layerId](const Layer& l) { return l.meta.layerId == layerId; });
    if (it == layers_.end()) return false;
    const uint32_t deletedParent = it->meta.parentLayerId;
    layers_.erase(it);
    // Re-parent any remaining children of a deleted folder cleanly to its parent (or root)
    for (auto& l : layers_) {
        if (l.meta.parentLayerId == layerId) {
            l.meta.parentLayerId = deletedParent;
        }
    }
    return true;
}

bool CanvasEngine::reorderLayers(const std::vector<uint32_t>& orderedLayerIds) {
    if (orderedLayerIds.empty() || layers_.size() <= 1) return false;
    std::vector<Layer> reordered;
    reordered.reserve(layers_.size());
    std::vector<bool> taken(layers_.size(), false);
    for (uint32_t id : orderedLayerIds) {
        for (size_t i = 0; i < layers_.size(); ++i) {
            if (!taken[i] && layers_[i].meta.layerId == id) {
                reordered.push_back(std::move(layers_[i]));
                taken[i] = true;
                break;
            }
        }
    }
    // Preserve any layers not listed in orderedLayerIds in their original relative order
    for (size_t i = 0; i < layers_.size(); ++i) {
        if (!taken[i]) {
            reordered.push_back(std::move(layers_[i]));
        }
    }
    bool changed = false;
    for (size_t i = 0; i < reordered.size(); ++i) {
        if (i >= layers_.size() || reordered[i].meta.layerId != layers_[i].meta.layerId) {
            changed = true;
            break;
        }
    }
    layers_ = std::move(reordered);
    return changed;
}

Layer* CanvasEngine::findLayer(uint32_t layerId) {
    for (auto& l : layers_) {
        if (l.meta.layerId == layerId) return &l;
    }
    return nullptr;
}

const Layer* CanvasEngine::findLayer(uint32_t layerId) const {
    for (const auto& l : layers_) {
        if (l.meta.layerId == layerId) return &l;
    }
    return nullptr;
}

bool CanvasEngine::canEditLayer(uint32_t layerId, uint8_t userId) const {
    const Layer* layer = findLayer(layerId);
    if (!layer || layer->meta.isFolder) return false;
    if (layer->meta.locked) return false;
    if (userId == 0) return true; // server authoritative
    return layer->meta.ownerUserId == userId || layer->meta.allowOthersEdit;
}

bool CanvasEngine::applyStrokeDabs(const StrokeDabsCmd& cmd, uint8_t actorUserId,
                                   uint16_t* outX, uint16_t* outY,
                                   uint16_t* outW, uint16_t* outH) {
    if (!canEditLayer(cmd.layerId, actorUserId)) return false;
    Layer* layer = findLayer(cmd.layerId);
    if (!layer || layer->meta.isFolder || width_ == 0 || height_ == 0 || cmd.dabs.empty()) return false;

    const uint8_t sr = static_cast<uint8_t>((cmd.colorRGBA >> 24) & 0xFF);
    const uint8_t sg = static_cast<uint8_t>((cmd.colorRGBA >> 16) & 0xFF);
    const uint8_t sb = static_cast<uint8_t>((cmd.colorRGBA >> 8) & 0xFF);
    const uint8_t baseAlpha = static_cast<uint8_t>((static_cast<uint32_t>(cmd.colorRGBA & 0xFF) * cmd.opacity + 127) / 255);
    const float hardness = std::clamp(static_cast<float>(cmd.hardness) / 255.0f, 0.05f, 1.0f);

    int minX = width_, minY = height_, maxX = -1, maxY = -1;

    for (const Dab& dab : cmd.dabs) {
        const float r = std::max(0.5f, dab.radius);
        const float dabAlpha = std::clamp(dab.alpha, 0.0f, 1.0f);
        const int x0 = std::max(0, static_cast<int>(std::floor(dab.x - r)));
        const int y0 = std::max(0, static_cast<int>(std::floor(dab.y - r)));
        const int x1 = std::min(static_cast<int>(width_) - 1, static_cast<int>(std::ceil(dab.x + r)));
        const int y1 = std::min(static_cast<int>(height_) - 1, static_cast<int>(std::ceil(dab.y + r)));

        if (x0 > x1 || y0 > y1) continue;
        minX = std::min(minX, x0);
        minY = std::min(minY, y0);
        maxX = std::max(maxX, x1);
        maxY = std::max(maxY, y1);

        const float rSq = r * r;
        const float innerR = r * hardness;

        const int tx0 = x0 / SparseTileSurface::kTileDim;
        const int ty0 = y0 / SparseTileSurface::kTileDim;
        const int tx1 = x1 / SparseTileSurface::kTileDim;
        const int ty1 = y1 / SparseTileSurface::kTileDim;

        for (int ty = ty0; ty <= ty1; ++ty) {
            const int tileY0 = ty * SparseTileSurface::kTileDim;
            const int cy0 = std::max(y0, tileY0);
            const int cy1 = std::min(y1, tileY0 + SparseTileSurface::kTileDim - 1);
            for (int tx = tx0; tx <= tx1; ++tx) {
                const int tileX0 = tx * SparseTileSurface::kTileDim;
                const int cx0 = std::max(x0, tileX0);
                const int cx1 = std::min(x1, tileX0 + SparseTileSurface::kTileDim - 1);
                const uint16_t utx = static_cast<uint16_t>(tx);
                const uint16_t uty = static_cast<uint16_t>(ty);

                uint8_t* tile = layer->pixels.findTileMutable(utx, uty);
                if (cmd.toolMode == ToolMode::Eraser && !tile) {
                    continue; // Erasing empty tile is a 0-cost no-op
                }

                bool touched = false;
                for (int py = cy0; py <= cy1; ++py) {
                    const float dy = (static_cast<float>(py) + 0.5f) - dab.y;
                    const float dySq = dy * dy;
                    const int ly = py - tileY0;
                    for (int px = cx0; px <= cx1; ++px) {
                        const float dx = (static_cast<float>(px) + 0.5f) - dab.x;
                        const float distSq = dx * dx + dySq;
                        if (distSq > rSq) continue;

                        float falloff = 1.0f;
                        if (hardness < 0.99f) {
                            const float dist = std::sqrt(distSq);
                            if (dist > innerR) {
                                const float t = (dist - innerR) / std::max(0.001f, r - innerR);
                                falloff = std::clamp(1.0f - t, 0.0f, 1.0f);
                                falloff = falloff * falloff * (3.0f - 2.0f * falloff); // smoothstep
                            }
                        }
                        const uint8_t a = clampU8(static_cast<int>(std::lround(baseAlpha * dabAlpha * falloff)));
                        if (a == 0) continue;

                        if (!tile) {
                            tile = layer->pixels.getOrCreateTile(utx, uty);
                        }
                        const int lx = px - tileX0;
                        uint8_t* dst = tile + (static_cast<size_t>(ly) * SparseTileSurface::kTileDim + lx) * 4u;
                        if (cmd.toolMode == ToolMode::Eraser) {
                            blendPixelErase(dst, a);
                        } else {
                            blendPixelNormal(dst, sr, sg, sb, a);
                        }
                        touched = true;
                    }
                }
                if (touched && cmd.toolMode == ToolMode::Eraser) {
                    layer->pixels.pruneTileIfEmpty(utx, uty);
                }
            }
        }
    }

    if (outX && outY && outW && outH) {
        if (maxX >= minX && maxY >= minY) {
            *outX = static_cast<uint16_t>(minX);
            *outY = static_cast<uint16_t>(minY);
            *outW = static_cast<uint16_t>(maxX - minX + 1);
            *outH = static_cast<uint16_t>(maxY - minY + 1);
        } else {
            *outX = *outY = *outW = *outH = 0;
        }
    }
    return true;
}

bool CanvasEngine::applyTilePatch(const TilePatchCmd& cmd, uint8_t actorUserId, bool bypassPermission) {
    if (!bypassPermission && !canEditLayer(cmd.layerId, actorUserId)) return false;
    Layer* layer = findLayer(cmd.layerId);
    if (!layer || layer->meta.isFolder) return false;
    if (cmd.w == 0 || cmd.h == 0) return false;
    if (static_cast<uint32_t>(cmd.x) + cmd.w > width_ ||
        static_cast<uint32_t>(cmd.y) + cmd.h > height_) {
        return false;
    }

    const size_t pixelCount = static_cast<size_t>(cmd.w) * cmd.h;
    std::vector<uint8_t> decoded(pixelCount * 4);
    if (!rleDecodeRGBA(cmd.rleRGBA.data(), cmd.rleRGBA.size(), decoded.data(), pixelCount)) {
        return false;
    }

    layer->pixels.writeRectRGBA(cmd.x, cmd.y, cmd.w, cmd.h, decoded.data());
    return true;
}

std::vector<TilePatchCmd> CanvasEngine::computeDirtyTiles(uint32_t layerId, const uint8_t* externalRGBA) const {
    std::vector<TilePatchCmd> patches;
    const Layer* layer = findLayer(layerId);
    if (!layer || layer->meta.isFolder || !externalRGBA) return patches;

    for (uint16_t ty = 0; ty < height_; ty = static_cast<uint16_t>(ty + kTileSize)) {
        const uint16_t th = static_cast<uint16_t>(std::min<int>(kTileSize, height_ - ty));
        const uint16_t tileY = static_cast<uint16_t>(ty / kTileSize);
        for (uint16_t tx = 0; tx < width_; tx = static_cast<uint16_t>(tx + kTileSize)) {
            const uint16_t tw = static_cast<uint16_t>(std::min<int>(kTileSize, width_ - tx));
            const uint16_t tileX = static_cast<uint16_t>(tx / kTileSize);
            const uint8_t* prevTile = layer->pixels.findTile(tileX, tileY);

            int minC = tw, minR = th, maxC = -1, maxR = -1;
            for (uint16_t r = 0; r < th; ++r) {
                const size_t off = (static_cast<size_t>(ty + r) * width_ + tx) * 4;
                const uint8_t* newRowBytes = externalRGBA + off;
                if (!prevTile) {
                    if (SparseTileSurface::isBufferAllZero(newRowBytes, static_cast<size_t>(tw) * 4)) {
                        continue;
                    }
                    const uint32_t* newRow = reinterpret_cast<const uint32_t*>(newRowBytes);
                    for (uint16_t c = 0; c < tw; ++c) {
                        if (newRow[c] != 0u) {
                            if (c < minC) minC = c;
                            if (c > maxC) maxC = c;
                            if (r < minR) minR = r;
                            if (r > maxR) maxR = r;
                        }
                    }
                } else {
                    const uint8_t* oldRowBytes = prevTile + static_cast<size_t>(r) * SparseTileSurface::kTileDim * 4u;
                    if (std::memcmp(oldRowBytes, newRowBytes, static_cast<size_t>(tw) * 4) == 0) {
                        continue;
                    }
                    const uint32_t* oldRow = reinterpret_cast<const uint32_t*>(oldRowBytes);
                    const uint32_t* newRow = reinterpret_cast<const uint32_t*>(newRowBytes);
                    for (uint16_t c = 0; c < tw; ++c) {
                        if (oldRow[c] != newRow[c]) {
                            if (c < minC) minC = c;
                            if (c > maxC) maxC = c;
                            if (r < minR) minR = r;
                            if (r > maxR) maxR = r;
                        }
                    }
                }
            }
            if (maxC >= minC && maxR >= minR) {
                const uint16_t sx = static_cast<uint16_t>(tx + minC);
                const uint16_t sy = static_cast<uint16_t>(ty + minR);
                const uint16_t sw = static_cast<uint16_t>(maxC - minC + 1);
                const uint16_t sh = static_cast<uint16_t>(maxR - minR + 1);
                std::vector<uint8_t> tileBuf(static_cast<size_t>(sw) * sh * 4);
                for (uint16_t r = 0; r < sh; ++r) {
                    const size_t off = (static_cast<size_t>(sy + r) * width_ + sx) * 4;
                    std::memcpy(tileBuf.data() + static_cast<size_t>(r) * sw * 4, externalRGBA + off, static_cast<size_t>(sw) * 4);
                }
                TilePatchCmd cmd;
                cmd.layerId = layerId;
                cmd.x = sx;
                cmd.y = sy;
                cmd.w = sw;
                cmd.h = sh;
                cmd.rleRGBA = rleEncodeRGBA(tileBuf.data(), static_cast<size_t>(sw) * sh);
                patches.push_back(std::move(cmd));
            }
        }
    }
    return patches;
}

bool CanvasEngine::extractRegionRle(uint32_t layerId, uint16_t x, uint16_t y, uint16_t w, uint16_t h,
                                    std::vector<uint8_t>& outRle) const {
    const Layer* layer = findLayer(layerId);
    if (!layer || layer->meta.isFolder || w == 0 || h == 0) return false;
    if (static_cast<uint32_t>(x) + w > width_ || static_cast<uint32_t>(y) + h > height_) return false;
    std::vector<uint8_t> buf(static_cast<size_t>(w) * h * 4);
    layer->pixels.readRectRGBA(x, y, w, h, buf.data());
    outRle = rleEncodeRGBA(buf.data(), static_cast<size_t>(w) * h);
    return true;
}

bool CanvasEngine::setLayerPixelsRle(uint32_t layerId, const std::vector<uint8_t>& rle) {
    Layer* layer = findLayer(layerId);
    if (!layer || layer->meta.isFolder) return false;
    const size_t expected = static_cast<size_t>(width_) * height_;
    std::vector<uint8_t> decoded(expected * 4u);
    if (!rleDecodeRGBA(rle.data(), rle.size(), decoded.data(), expected)) {
        return false;
    }
    layer->pixels.writeFullRGBA(width_, height_, decoded.data());
    return true;
}

void CanvasEngine::recordUndo(uint8_t userId, uint32_t layerId, uint16_t x, uint16_t y, uint16_t w, uint16_t h,
                              std::vector<uint8_t> beforeRle, std::vector<uint8_t> afterRle) {
    if (w == 0 || h == 0) return;
    auto& stack = undoStacks_[userId];
    stack.push_back(UndoEntry{userId, layerId, x, y, w, h, std::move(beforeRle), std::move(afterRle)});
    if (stack.size() > kMaxUndoPerUser) {
        stack.erase(stack.begin());
    }
    redoStacks_[userId].clear();
}

bool CanvasEngine::popUndoForUser(uint8_t userId, TilePatchCmd& outPatch) {
    auto it = undoStacks_.find(userId);
    if (it == undoStacks_.end() || it->second.empty()) return false;
    UndoEntry entry = std::move(it->second.back());
    it->second.pop_back();
    if (!findLayer(entry.layerId)) return false;

    outPatch.layerId = entry.layerId;
    outPatch.x = entry.x;
    outPatch.y = entry.y;
    outPatch.w = entry.w;
    outPatch.h = entry.h;
    outPatch.rleRGBA = entry.beforeRle;

    if (!applyTilePatch(outPatch, 0, true)) return false;
    redoStacks_[userId].push_back(std::move(entry));
    return true;
}

bool CanvasEngine::popRedoForUser(uint8_t userId, TilePatchCmd& outPatch) {
    auto it = redoStacks_.find(userId);
    if (it == redoStacks_.end() || it->second.empty()) return false;
    UndoEntry entry = std::move(it->second.back());
    it->second.pop_back();
    if (!findLayer(entry.layerId)) return false;

    outPatch.layerId = entry.layerId;
    outPatch.x = entry.x;
    outPatch.y = entry.y;
    outPatch.w = entry.w;
    outPatch.h = entry.h;
    outPatch.rleRGBA = entry.afterRle;

    if (!applyTilePatch(outPatch, 0, true)) return false;
    undoStacks_[userId].push_back(std::move(entry));
    return true;
}

void CanvasEngine::compositeToRGBA(std::vector<uint8_t>& outRGBA, bool whiteBackground) const {
    const size_t pixelCount = static_cast<size_t>(width_) * height_;
    outRGBA.resize(pixelCount * 4);
    if (whiteBackground) {
        std::memset(outRGBA.data(), 255, outRGBA.size());
    } else {
        std::memset(outRGBA.data(), 0, outRGBA.size());
    }

    const Layer* clipBaseLayer = nullptr;
    for (const Layer& layer : layers_) {
        if (layer.meta.isFolder) continue;
        // Respect ancestor folder visibility & opacity
        bool effVisible = layer.meta.visible;
        uint32_t effOpacity = layer.meta.opacity;
        uint32_t ancId = layer.meta.parentLayerId;
        for (int depth = 0; depth < 32 && ancId != 0 && effVisible && effOpacity > 0; ++depth) {
            const Layer* anc = findLayer(ancId);
            if (!anc) break;
            if (!anc->meta.visible) { effVisible = false; break; }
            effOpacity = (effOpacity * anc->meta.opacity + 127u) / 255u;
            ancId = anc->meta.parentLayerId;
        }
        if (!layer.meta.clippingMask) {
            clipBaseLayer = &layer;
        }
        if (!effVisible || effOpacity == 0 || layer.pixels.empty()) continue;

        const bool useClip = (layer.meta.clippingMask && clipBaseLayer != nullptr);
        if (useClip && (!clipBaseLayer->meta.visible || clipBaseLayer->meta.opacity == 0 || clipBaseLayer->pixels.empty())) {
            continue; // Clipped to a hidden/blank base layer -> completely invisible!
        }

        const uint8_t layerOp = static_cast<uint8_t>(std::min<uint32_t>(255u, effOpacity));
        uint8_t* dst = outRGBA.data();
        const uint32_t baseOp = useClip ? clipBaseLayer->meta.opacity : 0u;

        for (const auto& kv : layer.pixels.tiles()) {
            if (kv.second.size() != SparseTileSurface::kTileBytes) continue;
            const uint16_t utx = SparseTileSurface::keyTileX(kv.first);
            const uint16_t uty = SparseTileSurface::keyTileY(kv.first);
            const int tx0 = static_cast<int>(utx) * SparseTileSurface::kTileDim;
            const int ty0 = static_cast<int>(uty) * SparseTileSurface::kTileDim;
            if (tx0 >= width_ || ty0 >= height_) continue;
            const int copyW = std::min<int>(SparseTileSurface::kTileDim, static_cast<int>(width_) - tx0);
            const int copyH = std::min<int>(SparseTileSurface::kTileDim, static_cast<int>(height_) - ty0);
            const uint8_t* srcTile = kv.second.data();

            if (!useClip) {
                for (int r = 0; r < copyH; ++r) {
                    const uint8_t* srcRow = srcTile + static_cast<size_t>(r) * SparseTileSurface::kTileDim * 4u;
                    uint8_t* dstRow = dst + (static_cast<size_t>(ty0 + r) * width_ + tx0) * 4u;
                    for (int c = 0; c < copyW; ++c) {
                        compositeLayerPixel(dstRow + static_cast<size_t>(c) * 4u,
                                            srcRow + static_cast<size_t>(c) * 4u,
                                            layerOp, layer.meta.blendMode);
                    }
                }
            } else {
                const uint8_t* baseTile = clipBaseLayer->pixels.findTile(utx, uty);
                if (!baseTile) continue;
                for (int r = 0; r < copyH; ++r) {
                    const uint8_t* srcRow  = srcTile  + static_cast<size_t>(r) * SparseTileSurface::kTileDim * 4u;
                    const uint8_t* baseRow = baseTile + static_cast<size_t>(r) * SparseTileSurface::kTileDim * 4u;
                    uint8_t* dstRow = dst + (static_cast<size_t>(ty0 + r) * width_ + tx0) * 4u;
                    for (int c = 0; c < copyW; ++c) {
                        const uint8_t* sp = srcRow + static_cast<size_t>(c) * 4u;
                        const uint8_t* bp = baseRow + static_cast<size_t>(c) * 4u;
                        const uint32_t baseA = (static_cast<uint32_t>(bp[3]) * baseOp + 127u) / 255u;
                        if (baseA == 0 || sp[3] == 0) continue;
                        uint8_t clippedPx[4] = {
                            sp[0], sp[1], sp[2],
                            static_cast<uint8_t>((static_cast<uint32_t>(sp[3]) * baseA + 127u) / 255u)
                        };
                        compositeLayerPixel(dstRow + static_cast<size_t>(c) * 4u, clippedPx, layerOp, layer.meta.blendMode);
                    }
                }
            }
        }
    }
}

void CanvasEngine::compositeToBGRA(std::vector<uint8_t>& outBGRA, bool whiteBackground) const {
    std::vector<uint8_t> rgba;
    compositeToRGBA(rgba, whiteBackground);
    outBGRA.resize(rgba.size());
    const size_t pixelCount = static_cast<size_t>(width_) * height_;
    for (size_t i = 0; i < pixelCount; ++i) {
        outBGRA[i * 4 + 0] = rgba[i * 4 + 2]; // B
        outBGRA[i * 4 + 1] = rgba[i * 4 + 1]; // G
        outBGRA[i * 4 + 2] = rgba[i * 4 + 0]; // R
        outBGRA[i * 4 + 3] = rgba[i * 4 + 3]; // A
    }
}

uint64_t CanvasEngine::computeStateHash() const {
    uint64_t h = 14695981039346656037ULL;
    auto mix = [&h](const void* p, size_t n) {
        const auto* b = static_cast<const uint8_t*>(p);
        for (size_t i = 0; i < n; ++i) {
            h ^= b[i];
            h *= 1099511628211ULL;
        }
    };
    mix(&width_, sizeof(width_));
    mix(&height_, sizeof(height_));
    for (const Layer& l : layers_) {
        mix(&l.meta.layerId, sizeof(l.meta.layerId));
        mix(&l.meta.ownerUserId, sizeof(l.meta.ownerUserId));
        mix(&l.meta.opacity, sizeof(l.meta.opacity));
        mix(&l.meta.visible, sizeof(l.meta.visible));
        mix(&l.meta.locked, sizeof(l.meta.locked));
        mix(&l.meta.allowOthersEdit, sizeof(l.meta.allowOthersEdit));
        mix(&l.meta.isFolder, sizeof(l.meta.isFolder));
        mix(&l.meta.parentLayerId, sizeof(l.meta.parentLayerId));
        std::vector<uint32_t> sortedKeys;
        sortedKeys.reserve(l.pixels.tileCount());
        for (const auto& kv : l.pixels.tiles()) {
            if (kv.second.size() == SparseTileSurface::kTileBytes &&
                !SparseTileSurface::isBufferAllZero(kv.second.data(), SparseTileSurface::kTileBytes)) {
                sortedKeys.push_back(kv.first);
            }
        }
        std::sort(sortedKeys.begin(), sortedKeys.end());
        const uint32_t nTiles = static_cast<uint32_t>(sortedKeys.size());
        mix(&nTiles, sizeof(nTiles));
        for (uint32_t k : sortedKeys) {
            mix(&k, sizeof(k));
            const auto& buf = l.pixels.tiles().at(k);
            mix(buf.data(), buf.size());
        }
    }
    return h;
}

size_t CanvasEngine::totalPixelMemoryBytes() const {
    size_t total = 0;
    for (const Layer& l : layers_) {
        total += l.pixels.memoryBytes();
    }
    return total;
}

bool CanvasEngine::writePngBytes(uint16_t w, uint16_t h, const uint8_t* rgba, std::vector<uint8_t>& outPng) {
    if (w == 0 || h == 0 || !rgba) return false;
    outPng.clear();

    // PNG signature
    static const uint8_t sig[8] = {137, 80, 78, 71, 13, 10, 26, 10};
    outPng.insert(outPng.end(), sig, sig + 8);

    // IHDR
    std::vector<uint8_t> ihdr;
    pushBE32(ihdr, w);
    pushBE32(ihdr, h);
    ihdr.push_back(8); // bit depth
    ihdr.push_back(6); // RGBA
    ihdr.push_back(0); // compression
    ihdr.push_back(0); // filter
    ihdr.push_back(0); // interlace
    writePngChunk(outPng, "IHDR", ihdr.data(), ihdr.size());

    // Raw filtered scanlines (filter type 0 per row)
    const size_t rowBytes = static_cast<size_t>(w) * 4;
    std::vector<uint8_t> raw;
    raw.reserve((rowBytes + 1) * h);
    for (uint16_t y = 0; y < h; ++y) {
        raw.push_back(0); // No filter
        const uint8_t* row = rgba + static_cast<size_t>(y) * rowBytes;
        raw.insert(raw.end(), row, row + rowBytes);
    }

    // Zlib stream using uncompressed stored DEFLATE blocks (max 65535 bytes per block)
    std::vector<uint8_t> zstream;
    zstream.push_back(0x78); // CMF: deflate, 32K window
    zstream.push_back(0x01); // FLG: no dict, check bits

    size_t pos = 0;
    while (pos < raw.size()) {
        const size_t chunk = std::min<size_t>(65535, raw.size() - pos);
        const bool isLast = (pos + chunk == raw.size());
        zstream.push_back(isLast ? 0x01 : 0x00);
        const uint16_t len = static_cast<uint16_t>(chunk);
        const uint16_t nlen = static_cast<uint16_t>(~len);
        zstream.push_back(static_cast<uint8_t>(len & 0xFF));
        zstream.push_back(static_cast<uint8_t>((len >> 8) & 0xFF));
        zstream.push_back(static_cast<uint8_t>(nlen & 0xFF));
        zstream.push_back(static_cast<uint8_t>((nlen >> 8) & 0xFF));
        zstream.insert(zstream.end(), raw.data() + pos, raw.data() + pos + chunk);
        pos += chunk;
    }
    pushBE32(zstream, adler32(raw.data(), raw.size()));
    writePngChunk(outPng, "IDAT", zstream.data(), zstream.size());
    writePngChunk(outPng, "IEND", nullptr, 0);
    return true;
}

bool CanvasEngine::writeBlankTransparentPngBytes(uint16_t w, uint16_t h, std::vector<uint8_t>& outPng) {
    if (w == 0 || h == 0) return false;
    outPng.clear();

    static const uint8_t sig[8] = {137, 80, 78, 71, 13, 10, 26, 10};
    outPng.insert(outPng.end(), sig, sig + 8);

    std::vector<uint8_t> ihdr;
    pushBE32(ihdr, w);
    pushBE32(ihdr, h);
    ihdr.push_back(8); // 8-bit
    ihdr.push_back(6); // RGBA (transparent raster layer in CSP!)
    ihdr.push_back(0);
    ihdr.push_back(0);
    ihdr.push_back(0);
    writePngChunk(outPng, "IHDR", ihdr.data(), ihdr.size());

    // RFC 1951 Fixed-Huffman DEFLATE of totalRaw zero bytes (filter=0 + transparent RGBA pixels)
    const uint64_t totalRaw = (static_cast<uint64_t>(w) * 4ULL + 1ULL) * static_cast<uint64_t>(h);
    std::vector<uint8_t> zstream;
    zstream.reserve(static_cast<size_t>((totalRaw / 258ULL) * 2ULL + 128ULL));
    zstream.push_back(0x78); // CMF: DEFLATE, 32K window
    zstream.push_back(0x01); // FLG: valid check bits

    uint32_t bitBuf = 0;
    int bitCount = 0;
    auto putBits = [&](uint32_t val, int nbits) {
        bitBuf |= (val << bitCount);
        bitCount += nbits;
        while (bitCount >= 8) {
            zstream.push_back(static_cast<uint8_t>(bitBuf & 0xFFu));
            bitBuf >>= 8;
            bitCount -= 8;
        }
    };

    // BFINAL=1, BTYPE=01 (Fixed Huffman) => 0b011
    putBits(0x03u, 3);
    // Emit first literal 0x00 (8-bit reversed fixed code 00110000 -> 0x0C) to seed distance=1 window
    putBits(0x0Cu, 8);
    uint64_t rem = totalRaw - 1ULL;
    // Repeat length=258 (code 285 -> 11000101 reversed = 0xA3, 8 bits) + distance=1 (code 0 -> 0x00, 5 bits)
    while (rem >= 258ULL) {
        putBits(0xA3u, 8);
        putBits(0x00u, 5);
        rem -= 258ULL;
    }
    // Emit remaining 0..257 literal 0x00 bytes
    while (rem > 0) {
        putBits(0x0Cu, 8);
        --rem;
    }
    // End-of-block symbol 256 (7 bits 0000000)
    putBits(0x00u, 7);
    if (bitCount > 0) {
        zstream.push_back(static_cast<uint8_t>(bitBuf & 0xFFu));
    }

    // Exact Adler-32 of totalRaw zero bytes: s1 = 1, s2 = totalRaw % 65521
    const uint32_t adler = (static_cast<uint32_t>(totalRaw % 65521ULL) << 16) | 1u;
    pushBE32(zstream, adler);

    writePngChunk(outPng, "IDAT", zstream.data(), zstream.size());
    writePngChunk(outPng, "IEND", nullptr, 0);
    return true;
}

bool CanvasEngine::writeBlankWhitePngBytes(uint16_t w, uint16_t h, std::vector<uint8_t>& outPng) {
    if (w == 0 || h == 0) return false;
    outPng.clear();

    static const uint8_t sig[8] = {137, 80, 78, 71, 13, 10, 26, 10};
    outPng.insert(outPng.end(), sig, sig + 8);

    std::vector<uint8_t> ihdr;
    pushBE32(ihdr, w);
    pushBE32(ihdr, h);
    ihdr.push_back(8); // 8-bit
    ihdr.push_back(6); // RGBA (opaque white background -> becomes locked Paper layer in CSP!)
    ihdr.push_back(0);
    ihdr.push_back(0);
    ihdr.push_back(0);
    writePngChunk(outPng, "IHDR", ihdr.data(), ihdr.size());

    const uint64_t rowBytes = static_cast<uint64_t>(w) * 4ULL;
    const uint64_t totalRaw = (rowBytes + 1ULL) * static_cast<uint64_t>(h);
    std::vector<uint8_t> zstream;
    zstream.reserve(static_cast<size_t>((totalRaw / 258ULL) * 2ULL + h * 8ULL + 128ULL));
    zstream.push_back(0x78); // CMF: DEFLATE, 32K window
    zstream.push_back(0x01); // FLG: valid check bits

    uint32_t bitBuf = 0;
    int bitCount = 0;
    auto putBits = [&](uint32_t val, int nbits) {
        bitBuf |= (val << bitCount);
        bitCount += nbits;
        while (bitCount >= 8) {
            zstream.push_back(static_cast<uint8_t>(bitBuf & 0xFFu));
            bitBuf >>= 8;
            bitCount -= 8;
        }
    };

    // BFINAL=1, BTYPE=01 (Fixed Huffman) => 0b011
    putBits(0x03u, 3);

    uint64_t s1 = 1ULL;
    uint64_t s2 = 0ULL;
    const uint64_t triK = (rowBytes * (rowBytes + 1ULL)) / 2ULL;

    for (uint16_t y = 0; y < h; ++y) {
        // Filter byte 0x00 (8-bit reversed fixed code 0x0C)
        putBits(0x0Cu, 8);
        s2 = (s2 + s1) % 65521ULL;

        // First pixel byte 0xFF (symbol 255 -> 9-bit code 111111111 = 0x1FF) to seed distance=1 window
        putBits(0x1FFu, 9);
        uint64_t rem = rowBytes - 1ULL;
        // Repeat length=258 (code 285 -> 0xA3, 8 bits) + distance=1 (code 0 -> 0x00, 5 bits)
        while (rem >= 258ULL) {
            putBits(0xA3u, 8);
            putBits(0x00u, 5);
            rem -= 258ULL;
        }
        while (rem > 0) {
            putBits(0x1FFu, 9);
            --rem;
        }

        // Exact O(1) Adler-32 update for rowBytes copies of 0xFF
        s2 = (s2 + (rowBytes * s1) % 65521ULL + ((255ULL % 65521ULL) * (triK % 65521ULL)) % 65521ULL) % 65521ULL;
        s1 = (s1 + (255ULL * rowBytes)) % 65521ULL;
    }

    // End-of-block symbol 256 (7 bits 0000000)
    putBits(0x00u, 7);
    if (bitCount > 0) {
        zstream.push_back(static_cast<uint8_t>(bitBuf & 0xFFu));
    }

    const uint32_t adler = (static_cast<uint32_t>(s2) << 16) | static_cast<uint32_t>(s1);
    pushBE32(zstream, adler);

    writePngChunk(outPng, "IDAT", zstream.data(), zstream.size());
    writePngChunk(outPng, "IEND", nullptr, 0);
    return true;
}

bool CanvasEngine::writePngFile(const std::string& path, uint16_t w, uint16_t h, const uint8_t* rgba) {
    std::vector<uint8_t> png;
    if (!writePngBytes(w, h, rgba, png)) return false;
    std::ofstream ofs(path, std::ios::binary | std::ios::trunc);
    if (!ofs) return false;
    ofs.write(reinterpret_cast<const char*>(png.data()), static_cast<std::streamsize>(png.size()));
    return ofs.good();
}

} // namespace cspdp
