#include "csp_paletea/file_sync_bridge.h"

#include <windows.h>
#include <filesystem>
#include <fstream>

namespace cspdp {

namespace fs = std::filesystem;

void FileSyncBridge::setSyncDirectory(const std::string& dir) {
    dir_ = dir;
    if (!dir_.empty()) {
        std::error_code ec;
        fs::create_directories(fs::u8path(dir_), ec);
    }
}

bool FileSyncBridge::writeFileAtomic(const std::string& targetPath, const std::vector<uint8_t>& bytes) {
    fs::path dst = fs::u8path(targetPath);
    fs::path tmp = dst;
    tmp += L".tmp";

    {
        std::ofstream ofs(tmp, std::ios::binary | std::ios::trunc);
        if (!ofs) return false;
        ofs.write(reinterpret_cast<const char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
        if (!ofs.good()) return false;
    }

    // Atomic replace on Windows
    if (!MoveFileExW(tmp.c_str(), dst.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        std::error_code ec;
        fs::remove(tmp, ec);
        return false;
    }
    return true;
}

bool FileSyncBridge::exportCanvasAtomic(const CanvasEngine& engine) const {
    if (dir_.empty()) return false;
    std::error_code ec;
    fs::path root = fs::u8path(dir_);
    fs::create_directories(root, ec);

    std::vector<uint8_t> compRGBA;
    engine.compositeToRGBA(compRGBA, true);
    std::vector<uint8_t> compPng;
    if (CanvasEngine::writePngBytes(engine.width(), engine.height(), compRGBA.data(), compPng)) {
        writeFileAtomic((root / "composite.png").u8string(), compPng);
    }

    std::vector<uint8_t> layerFullBuf;
    for (const Layer& layer : engine.layers()) {
        if (layer.meta.isFolder) continue;
        layer.pixels.readFullRGBA(engine.width(), engine.height(), layerFullBuf);
        std::vector<uint8_t> layerPng;
        if (CanvasEngine::writePngBytes(engine.width(), engine.height(), layerFullBuf.data(), layerPng)) {
            std::string fname = "layer_" + std::to_string(layer.meta.layerId) + ".png";
            writeFileAtomic((root / fname).u8string(), layerPng);
        }
    }
    return true;
}

} // namespace cspdp
