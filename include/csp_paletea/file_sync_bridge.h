#pragma once

#include "csp_paletea/canvas_engine.h"
#include <string>

namespace cspdp {

// Atomic PNG sync bridge for Clip Studio Paint File Object Layers ("文件对象图层").
// Exports `composite.png` and per-layer `layer_<id>.png` atomically (write temp + rename)
// so CSP can live-reload collaborators' layers without file-lock corruption.
class FileSyncBridge {
public:
    void setSyncDirectory(const std::string& dir);
    const std::string& syncDirectory() const { return dir_; }
    bool isEnabled() const { return !dir_.empty(); }

    // Exports composite.png and each individual layer PNG atomically
    bool exportCanvasAtomic(const CanvasEngine& engine) const;

private:
    static bool writeFileAtomic(const std::string& targetPath, const std::vector<uint8_t>& bytes);
    std::string dir_;
};

} // namespace cspdp
