#pragma once

#include "csp_paletea/protocol.h"
#include <algorithm>
#include <cstdint>
#include <vector>

namespace cspdp {

inline int initialStripHeight(int width) {
    const int rows = (2 * 1024 * 1024) / width;
    return std::clamp((rows / kTileSize) * kTileSize, kTileSize, 512);
}

// Keep a contiguous image for diff/undo. Only touch rows already read from the host.
template<class Reader>
bool appendRasterStrip(int width, int height, int stripHeight, int& nextRow,
                       std::vector<uint8_t>& rgba, Reader read) {
    const int rows = std::min(stripHeight, height - nextRow);
    if (rows <= 0 || width <= 0) return false;
    const size_t stride = static_cast<size_t>(width) * 4;
    if (nextRow == 0) rgba.reserve(stride * height);
    std::vector<uint8_t> strip;
    if (!read(nextRow, rows, strip) || strip.size() != stride * rows) return false;
    rgba.insert(rgba.end(), strip.begin(), strip.end());
    nextRow += rows;
    return true;
}

} // namespace cspdp
