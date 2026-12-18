#pragma once

// Direct Native Clip Studio Paint In-Process Memory Bridge.
// Reads CSP's live project canvas dimensions, main window handle, and native
// LayerObject tree directly from CLIPStudioPaint.exe memory using the verified
// CSPAddrTable.json (CspAddressRVA) format from MMmmmoko's CSPMOD architecture.

#include <windows.h>
#include <cstdint>
#include <functional>
#include <string>
#include <vector>

namespace cspdp {

struct CspThemeColors {
    bool     valid        = false;
    bool     isDark       = true;
    COLORREF bg           = RGB(30, 31, 35);
    COLORREF card         = RGB(40, 42, 48);
    COLORREF cardBorder   = RGB(58, 61, 70);
    COLORREF inputBg      = RGB(26, 27, 31);
    COLORREF secondaryBtn = RGB(54, 57, 66);
    COLORREF primaryBtn   = RGB(66, 133, 244);
    COLORREF primaryDown  = RGB(51, 111, 214);
    COLORREF textPrimary  = RGB(240, 242, 247);
    COLORREF textMuted    = RGB(152, 158, 172);
    COLORREF dangerBg     = RGB(74, 44, 48);
    COLORREF dangerBorder = RGB(110, 56, 62);
    COLORREF dangerText   = RGB(255, 138, 138);
    COLORREF greenText    = RGB(52, 211, 153);
    COLORREF greenPillBg  = RGB(24, 62, 50);
    COLORREF greenPillBd  = RGB(42, 118, 92);
};

struct NativeLayerLayoutOffsets {
    uint32_t folderFlagsOffset   = 0x1BC; // +0x1BC on CSP <=5.0, +0x1C4 on CSP 5.2.1+
    uint32_t parentPtrOffset     = 0x1C0; // +0x1C0 on CSP <=5.0, +0x1C8 on CSP 5.2.1+
    uint32_t parentCtrlOffset    = 0x1C8; // +0x1C8 on CSP <=5.0, +0x1D0 on CSP 5.2.1+
    uint32_t childrenBeginOffset = 0x1E0; // +0x1E0 on CSP <=5.0, +0x1E8 on CSP 5.2.1+
    uint32_t childrenEndOffset   = 0x1E8; // +0x1E8 on CSP <=5.0, +0x1F0 on CSP 5.2.1+

    uint32_t minLayerStructSize() const {
        return childrenEndOffset + static_cast<uint32_t>(sizeof(uintptr_t));
    }
};

struct NativeCspLayerInfo {
    uintptr_t    ptr              = 0;
    uintptr_t    ptrRef           = 0;
    uintptr_t    parentPtr        = 0;     // 0 = root level; non-zero = enclosing Layer Folder ptr
    std::string  nameUtf8;
    std::string  treePath; // Deterministic tree path e.g. "0:Folder/1:LineArt"
    int          depth            = 0;
    bool         visible          = true;  // Layer's own +0x170 bit 0
    bool         effectiveVisible = true;  // Own visibility AND all ancestor Layer Folders visible!
    bool         locked           = false;
    bool         isGroup          = false;
    bool         isGroupOpen      = true;  // Layer Folder expanded state (+0x1BC bit 4 == 0)
    bool         selected         = false;
    uint16_t     opacity          = 256;   // 0..256 in CSP (256 = 100%)
    uint8_t      effectiveOpacity = 255;   // Own opacity * ancestor Layer Folders' opacity (0..255)
};

struct NativeCspDocumentInfo {
    uintptr_t    docRootPtr   = 0;
    HWND         hwnd         = nullptr;
    uint32_t     width        = 0;
    uint32_t     height       = 0;
    int          totalLayers  = 0;
    std::string  titleUtf8;
    std::wstring filePathW; // Direct disk path if CSP stores it in the active document object
    bool         isCurrent    = false;
    bool         isFloating   = false;
};

class CspNativeBridge {
public:
    static CspNativeBridge& instance();

    // Loads RVAs from CSPAddrTable.json (located next to CLIPStudioPaint.exe or DLL)
    bool initialize(HINSTANCE pluginModule);
    bool isReady() const { return initialized_; }
    bool isUdm405() const { return udm405_; }
    std::string cspVersion() const { return cspVersion_; }

    // Safe memory readability check (via VirtualQuery, never crashes CSP)
    static bool isPtrValid(uintptr_t addr, size_t bytes = sizeof(uintptr_t));

    // Reads currently open CSP project canvas width & height from RAM
    bool getCurrentCanvasSize(uint32_t& outW, uint32_t& outH) const;

    // Reads CSP's native main window HWND from RAM
    HWND getNativeMainWindow() const;

    // Reads CSP's live UI theme color table (Dark/Light mode & interface brightness)
    bool readThemeColors(CspThemeColors& out) const;

    // Reads currently selected native CSP layer, top-level layers, and full recursive layer tree (including folders!)
    uintptr_t getCurrentDocumentRootPtr() const;
    bool queryActiveDocumentInfo(NativeCspDocumentInfo& out) const;
    std::vector<NativeCspDocumentInfo> enumerateOpenCanvasWindows(HWND excludeHwnd = nullptr) const;
    bool getCurrentLayer(NativeCspLayerInfo& outLayer) const;
    std::vector<NativeCspLayerInfo> listRootLayers() const;
    std::vector<NativeCspLayerInfo> listAllLayersRecursive() const;
    bool isNativeLayerAlive(uintptr_t layerPtr, uintptr_t layerCtrl = 0) const;

    // Calls CSP's native CreateLayer / CreateFolder / DeleteLayer / MoveUp / MoveDown directly on the active project
    bool createNativeLayer() const;
    bool canCreateNativeFolder() const;
    bool createNativeFolder() const;
    bool setNativeFolderOpen(uintptr_t folderPtr, bool open) const;
    bool hasDirectDeleteLayerFunc() const { return addrLayerBase_ != 0 && addrDeleteLayerFunc_ != 0; }
    bool deleteNativeLayerDirect() const;
    bool deleteNativeLayerViaCommand() const;
    bool deleteNativeLayer() const;
    bool moveNativeLayerUp() const;
    bool moveNativeLayerDown() const;

    // Selects a native CSP layer in CSP's Layer Palette
    bool canSelectNativeLayer() const;
    bool selectNativeLayer(const NativeCspLayerInfo& layer, bool select = true) const;

    // Parses MMmmmoko's `CSPAddrTable.json` (`"CspAddressRVA": { "Name": 12345 }`)
    bool loadCspAddrTableJson(const std::string& jsonText, uintptr_t moduleBase);

    // Document title extraction helpers (also unit-tested directly)
    static std::string cleanWindowTitle(const std::wstring& raw);
    static bool extractDocNameFromMemory(uintptr_t structPtr, size_t maxOff, int maxDepth,
                                         std::wstring& outFilePathW, std::string& outTitleUtf8);

    // Multi-version dynamic fallback (eliminates any requirement for CSPAddrTable.json / CSPMOD.dll!)
    void setDynamicFallbacks(uintptr_t controllerRootAddr,
                             std::function<bool()> createLayerViaCommand,
                             std::function<bool()> deleteLayerViaCommand = nullptr,
                             std::function<bool()> moveUpViaCommand = nullptr,
                             std::function<bool()> moveDownViaCommand = nullptr,
                             std::function<bool()> selectUpViaCommand = nullptr,
                             std::function<bool()> selectDownViaCommand = nullptr,
                             std::function<bool()> createFolderViaCommand = nullptr,
                             uintptr_t selectLayerFuncAddr = 0,
                             uintptr_t deleteLayerFuncAddr = 0);

    // Dynamically learned LayerObject field offsets (auto-adapts to CSP 5.0 vs 5.2.1+ struct layout!)
    void setLayerLayoutOffsets(const NativeLayerLayoutOffsets& offsets) { layoutOffsets_ = offsets; }
    const NativeLayerLayoutOffsets& layerLayoutOffsets() const { return layoutOffsets_; }

    void setLayerBaseForTest(uintptr_t addr) { addrLayerBase_ = addr; }

private:
    CspNativeBridge() = default;

    bool readLayerAt(uintptr_t layerObjPtr, uintptr_t layerRefPtr, NativeCspLayerInfo& out) const;

    bool        initialized_ = false;
    bool        udm405_ = false;
    std::string cspVersion_;
    uintptr_t   moduleBase_  = 0;
    NativeLayerLayoutOffsets layoutOffsets_{};

    // Resolved live addresses in CLIPStudioPaint.exe
    uintptr_t addrCanvasSizeBase_     = 0; // CSPInfo_CanvasSize
    uintptr_t addrNativeWindowBase_   = 0; // CSPInfo_NativeWindowHandle
    uintptr_t addrColorTableBase_     = 0; // CSPInfo_UIColorTable
    uintptr_t addrLayerBase_          = 0; // LayerObject_Base
    uintptr_t addrCreateLayerFunc_    = 0; // LayerObject_CreateLayer_Func
    uintptr_t addrSelectLayerFunc_    = 0; // LayerObject_SelectThisLayer_Func
    uintptr_t addrDeleteLayerFunc_    = 0; // Direct DeleteLayer_Func (1-arg param1[2] ABI)
    uintptr_t addrMoveUpFunc_         = 0; // LayerObject_MoveUp_Func
    uintptr_t addrMoveDownFunc_       = 0; // LayerObject_MoveDown_Func
    uintptr_t addrGetMenuParam2Func_  = 0; // LayerObject_GetMenuFuncParam2_Func
    uintptr_t addrRelMenuParam2Func_  = 0; // LayerObject_ReleaseMenuFuncParam2_Func

    std::function<bool()> createLayerCommandFallback_;
    std::function<bool()> createFolderCommandFallback_;
    std::function<bool()> deleteLayerCommandFallback_;
    std::function<bool()> moveUpCommandFallback_;
    std::function<bool()> moveDownCommandFallback_;
    std::function<bool()> selectUpCommandFallback_;
    std::function<bool()> selectDownCommandFallback_;
};

} // namespace cspdp
