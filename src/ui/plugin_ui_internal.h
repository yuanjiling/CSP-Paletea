#pragma once

// Shared internal UI constants & helper utilities for TeaDrawWindow translation units:
//   - plugin_ui.cpp             (Win32 panel layout, theme painting, WndProc, Peer-2 simulator)
//   - plugin_ui_cursor.cpp      (Hook-free click-through peer cursor overlay & viewport transform)
//   - plugin_ui_direct_sync.cpp (Native CSP multi-layer sparse sync, Z-order & folder reconciliation)
//   - plugin_ui_session.cpp     (Room create/join, async connect, auto-reconnect, .clip matching)

#include "csp_paletea/plugin_ui.h"
#include "csp_paletea/csp_direct_raster_bridge.h"
#include "csp_paletea/csp_live_render_layer.h"
#include "csp_paletea/csp_native_bridge.h"
#include "csp_paletea/csp_process_bridge.h"
#include "csp_paletea/net_utils.h"

#include <commctrl.h>
#include <commdlg.h>
#include <objidl.h>
#include <shellapi.h>
#include <shlobj.h>
#include <algorithm>
#include <cmath>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <string>

namespace cspdp {
namespace ui_internal {

constexpr UINT WM_APP_CANVAS_DIRTY          = WM_APP + 1;
constexpr UINT WM_APP_LAYERS_DIRTY          = WM_APP + 2;
constexpr UINT WM_APP_PEERS_DIRTY           = WM_APP + 3;
constexpr UINT WM_APP_STATUS_TEXT           = WM_APP + 4;
constexpr UINT WM_APP_ERROR_TEXT            = WM_APP + 5;
constexpr UINT WM_APP_DIRECT_READ_DONE      = WM_APP + 6;
constexpr UINT WM_APP_TAB_TOGGLE            = WM_APP + 7;
constexpr UINT WM_APP_PROJECT_PROGRESS      = WM_APP + 8;
constexpr UINT WM_APP_PROJECT_RECEIVED      = WM_APP + 9;
constexpr UINT WM_APP_SHOW_USER             = WM_APP + 10;
constexpr UINT WM_APP_HIDE_USER             = WM_APP + 11;
constexpr UINT WM_APP_FORCE_CLOSE           = WM_APP + 12;
constexpr UINT WM_APP_UNEXPECTED_DISCONNECT = WM_APP + 13;
constexpr UINT WM_APP_RECONNECT_RESULT      = WM_APP + 14;
constexpr UINT WM_APP_CONNECT_RESULT        = WM_APP + 15;
constexpr UINT WM_APP_CSP_COMMIT            = WM_APP + 16;

constexpr UINT_PTR kTimerRefreshId       = 2001;
constexpr UINT_PTR kTimerLiveFlushId     = 2002;
constexpr UINT_PTR kTimerCursorSendId    = 2003;
constexpr UINT_PTR kTimerCursorAnimId    = 2004;
constexpr UINT_PTR kTimerCommitSyncId    = 2005;
constexpr uint64_t kCursorDwellFullMs    = 1800ULL;
constexpr uint64_t kCursorDwellHideMs    = 2800ULL;
constexpr uint64_t kCursorSendIntervalMs = 30ULL;

enum ControlId : int {
    ID_TAB_CREATE = 1001,
    ID_TAB_JOIN,
    ID_EDIT_NICK,
    ID_EDIT_HOST,
    ID_EDIT_PORT,
    ID_EDIT_PASSWORD,
    ID_BTN_CREATE_MODE,
    ID_EDIT_CREATE_SERVER,
    ID_BTN_SIZE_PRESET,
    ID_BTN_COLLAB_MODE,
    ID_BTN_ATTACH_CLIP,
    ID_BTN_CLEAR_CLIP,
    ID_BTN_SAVE_DIR,
    ID_BTN_OPEN_SAVE_DIR,
    ID_BTN_PRIMARY_GO,
    ID_BTN_COPY_ADDR,
    ID_BTN_TOGGLE_CURSORS,
    ID_BTN_COLLAPSE_MINI,
    ID_BTN_HIDE_PANEL,
    ID_BTN_DOCK_MODE,
    ID_BTN_LEAVE,
    ID_LIST_LAYERS,
    ID_BTN_ADD_LAYER,
    ID_BTN_TOGGLE_VIS
};

inline std::wstring truncateCursorNickname(const std::wstring& name, size_t maxChars = 8) {
    if (name.empty() || maxChars == 0) return name;
    size_t count = 0;
    size_t i = 0;
    while (i < name.size()) {
        size_t step = 1;
        if (i + 1 < name.size() &&
            name[i] >= 0xD800 && name[i] <= 0xDBFF &&
            name[i + 1] >= 0xDC00 && name[i + 1] <= 0xDFFF) {
            step = 2; // Keep UTF-16 surrogate pair intact
        }
        if (count >= maxChars) {
            return name.substr(0, i) + L"\u2026";
        }
        i += step;
        ++count;
    }
    return name;
}

inline std::filesystem::path makeUniqueProjectFilePath(const std::filesystem::path& dir,
                                                       const std::wstring& origName,
                                                       const std::wstring& fallbackExt) {
    std::filesystem::path base(origName);
    std::wstring stem = base.stem().wstring();
    std::wstring ext  = base.extension().wstring();
    if (stem.empty()) stem = L"collab_project";
    if (ext.empty())  ext  = fallbackExt;

    std::time_t now = std::time(nullptr);
    std::tm tmBuf{};
    localtime_s(&tmBuf, &now);
    wchar_t stamp[32];
    swprintf_s(stamp, L"_%04d%02d%02d_%02d%02d%02d",
               tmBuf.tm_year + 1900, tmBuf.tm_mon + 1, tmBuf.tm_mday,
               tmBuf.tm_hour, tmBuf.tm_min, tmBuf.tm_sec);

    std::error_code ec;
    std::filesystem::path candidate = dir / (stem + stamp + ext);
    for (int idx = 1; std::filesystem::exists(candidate, ec) && idx < 1000; ++idx) {
        candidate = dir / (stem + stamp + L"_" + std::to_wstring(idx) + ext);
    }
    return candidate;
}

inline bool isPaperLayerName(const std::string& name) {
    return name == "纸张" || name == "用紙" || name == "Paper" || name == "Papier" || name == "Papel";
}

inline bool isExcluded3DLayerName(const std::string& name) {
    return name.find("3D") != std::string::npos || name.find("3d") != std::string::npos;
}

inline bool isDefaultCspLayerName(const std::string& name) {
    if (name.empty() || name == "CSP图层") return true;
    auto startsWithNum = [&](const char* prefix) {
        const size_t n = std::strlen(prefix);
        if (name.size() <= n || name.compare(0, n, prefix) != 0) return false;
        for (size_t i = n; i < name.size(); ++i) {
            if (name[i] < '0' || name[i] > '9') return false;
        }
        return true;
    };
    return startsWithNum("图层 ") || startsWithNum("Layer ") || startsWithNum("レイヤー ");
}

inline bool isDefaultCspFolderName(const std::string& name) {
    if (name.empty() || name == "文件夹" || name == "图层文件夹" || name == "Folder" || name == "フォルダー") {
        return true;
    }
    auto startsWithNum = [&](const char* prefix) {
        const size_t n = std::strlen(prefix);
        if (name.size() <= n || name.compare(0, n, prefix) != 0) return false;
        for (size_t i = n; i < name.size(); ++i) {
            if (name[i] < '0' || name[i] > '9') return false;
        }
        return true;
    };
    return startsWithNum("文件夹 ") || startsWithNum("图层文件夹 ") || startsWithNum("图层组 ") ||
           startsWithNum("Folder ") || startsWithNum("フォルダー ");
}

inline std::string wideToUtf8(const std::wstring& w) {
    if (w.empty()) return {};
    int len = WideCharToMultiByte(CP_UTF8, 0, w.c_str(), static_cast<int>(w.size()), nullptr, 0, nullptr, nullptr);
    std::string s(static_cast<size_t>(len), '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.c_str(), static_cast<int>(w.size()), s.data(), len, nullptr, nullptr);
    return s;
}

inline std::wstring utf8ToWide(const std::string& s) {
    if (s.empty()) return {};
    int len = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), static_cast<int>(s.size()), nullptr, 0);
    std::wstring w(static_cast<size_t>(len), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.c_str(), static_cast<int>(s.size()), w.data(), len);
    return w;
}

inline std::wstring getControlTextW(HWND h) {
    int len = GetWindowTextLengthW(h);
    std::wstring buf(static_cast<size_t>(len) + 1, L'\0');
    GetWindowTextW(h, buf.data(), len + 1);
    buf.resize(static_cast<size_t>(len));
    return buf;
}

inline void drawRoundedBox(HDC hdc, const RECT& rc, int radius, COLORREF fillCol, COLORREF borderCol) {
    HBRUSH br = CreateSolidBrush(fillCol);
    HPEN pen  = CreatePen(PS_SOLID, 1, borderCol);
    HGDIOBJ oB = SelectObject(hdc, br);
    HGDIOBJ oP = SelectObject(hdc, pen);
    RoundRect(hdc, rc.left, rc.top, rc.right, rc.bottom, radius, radius);
    SelectObject(hdc, oB);
    SelectObject(hdc, oP);
    DeleteObject(br);
    DeleteObject(pen);
}

inline void copyTextToClipboard(HWND owner, const std::wstring& text) {
    if (!OpenClipboard(owner)) return;
    EmptyClipboard();
    size_t bytes = (text.size() + 1) * sizeof(wchar_t);
    HGLOBAL mem = GlobalAlloc(GMEM_MOVEABLE, bytes);
    if (mem) {
        void* p = GlobalLock(mem);
        if (p) {
            std::memcpy(p, text.c_str(), bytes);
            GlobalUnlock(mem);
            SetClipboardData(CF_UNICODETEXT, mem);
        }
    }
    CloseClipboard();
}

inline std::string currentTimeHHMMSS() {
    std::time_t now = std::time(nullptr);
    std::tm tmBuf{};
    localtime_s(&tmBuf, &now);
    char buf[16];
    snprintf(buf, sizeof(buf), "%02d:%02d:%02d", tmBuf.tm_hour, tmBuf.tm_min, tmBuf.tm_sec);
    return buf;
}

// Single shared definition in plugin_ui.cpp so all 4 UI translation units share one log mutex
void writeUiLog(const std::string& msg);

inline void restoreNativeLayerSelection(CspNativeBridge& native, const NativeCspLayerInfo& previous,
                                        uint32_t roomLayerId) {
    if (previous.ptr == 0 || native.selectNativeLayer(previous)) return;
    NativeCspLayerInfo current{};
    native.getCurrentLayer(current);
    writeUiLog("remoteLayerCreate: could not restore active layer rid=" + std::to_string(roomLayerId) +
               " csp=" + native.cspVersion() +
               " previous=" + std::to_string(previous.ptr) +
               " current=" + std::to_string(current.ptr));
}

inline std::wstring getPaleteaConfigPathW() {
    wchar_t base[MAX_PATH] = {};
    if (FAILED(SHGetFolderPathW(nullptr, CSIDL_LOCAL_APPDATA, nullptr, 0, base)) || !base[0]) {
        GetTempPathW(MAX_PATH, base);
    }
    std::filesystem::path dir = std::filesystem::path(base) / L"CSPPaletea";
    std::error_code ec;
    std::filesystem::create_directories(dir, ec);
    return (dir / L"config.ini").wstring();
}

inline std::wstring loadConfigStrW(const wchar_t* section, const wchar_t* key, const wchar_t* defVal = L"") {
    wchar_t buf[1024] = {};
    std::wstring ini = getPaleteaConfigPathW();
    GetPrivateProfileStringW(section, key, defVal, buf, 1023, ini.c_str());
    return buf;
}

inline void saveConfigStrW(const wchar_t* section, const wchar_t* key, const std::wstring& val) {
    std::wstring ini = getPaleteaConfigPathW();
    WritePrivateProfileStringW(section, key, val.c_str(), ini.c_str());
}

inline std::wstring loadSavedCreateServerW() { return loadConfigStrW(L"Server", L"LastCreateServer", L""); }
inline void saveCreateServerW(const std::wstring& addr) { saveConfigStrW(L"Server", L"LastCreateServer", addr); }
inline std::wstring loadSavedNicknameW() { return loadConfigStrW(L"User", L"LastNickname", L""); }
inline void saveNicknameW(const std::wstring& nick) { if (!nick.empty()) saveConfigStrW(L"User", L"LastNickname", nick); }
inline std::wstring loadSavedJoinHostW() { return loadConfigStrW(L"User", L"LastJoinHost", L""); }
inline void saveJoinHostW(const std::wstring& host) { saveConfigStrW(L"User", L"LastJoinHost", host); }

inline uint16_t loadSavedPort(uint16_t fallbackPort) {
    std::wstring s = loadConfigStrW(L"User", L"LastPort", L"");
    int p = _wtoi(s.c_str());
    return (p > 0 && p <= 65535) ? static_cast<uint16_t>(p) : fallbackPort;
}
inline void savePort(uint16_t port) {
    if (port > 0) saveConfigStrW(L"User", L"LastPort", std::to_wstring(port));
}

inline bool loadSavedCreateOnRemoteServer() { return loadConfigStrW(L"Server", L"CreateOnRemoteServer", L"0") == L"1"; }
inline void saveCreateOnRemoteServer(bool remote) { saveConfigStrW(L"Server", L"CreateOnRemoteServer", remote ? L"1" : L"0"); }

inline std::filesystem::path getDefaultProjectSaveDirPath() {
    wchar_t docsPath[MAX_PATH] = {};
    if (FAILED(SHGetFolderPathW(nullptr, CSIDL_PERSONAL, nullptr, 0, docsPath)) || !docsPath[0]) {
        GetTempPathW(MAX_PATH, docsPath);
    }
    return std::filesystem::path(docsPath) / L"CSPPaletea_Projects";
}

inline std::wstring loadSavedProjectSaveDirW() {
    return loadConfigStrW(L"User", L"ProjectSaveDir", L"");
}

inline void saveProjectSaveDirW(const std::wstring& dir) {
    saveConfigStrW(L"User", L"ProjectSaveDir", dir);
}

inline std::filesystem::path resolveEffectiveProjectSaveDir(bool ensureExists = true) {
    std::wstring custom = loadSavedProjectSaveDirW();
    std::error_code ec;
    if (!custom.empty()) {
        std::filesystem::path p(custom);
        if (!ensureExists) {
            return p;
        }
        std::filesystem::create_directories(p, ec);
        if (!ec && std::filesystem::is_directory(p, ec)) {
            return p;
        }
    }
    std::filesystem::path defDir = getDefaultProjectSaveDirPath();
    if (ensureExists) {
        std::filesystem::create_directories(defDir, ec);
    }
    return defDir;
}

inline std::wstring formatProjectSaveDirLabelW() {
    std::wstring custom = loadSavedProjectSaveDirW();
    if (custom.empty()) {
        return L"选择文件保存目录";
    }
    return custom;
}

inline uint64_t loadSavedHostToken(const std::string& roomKey) {
    if (roomKey.empty()) return 0;
    wchar_t buf[64] = {};
    std::wstring ini = getPaleteaConfigPathW();
    std::wstring keyW = utf8ToWide(roomKey);
    GetPrivateProfileStringW(L"HostTokens", keyW.c_str(), L"", buf, 63, ini.c_str());
    if (!buf[0]) return 0;
    return _wcstoui64(buf, nullptr, 16);
}

inline void saveHostToken(const std::string& roomKey, uint64_t token) {
    if (roomKey.empty() || token == 0) return;
    wchar_t buf[32] = {};
    swprintf_s(buf, L"%016llx", static_cast<unsigned long long>(token));
    std::wstring ini = getPaleteaConfigPathW();
    std::wstring keyW = utf8ToWide(roomKey);
    WritePrivateProfileStringW(L"HostTokens", keyW.c_str(), buf, ini.c_str());
}

inline void eraseSavedHostToken(const std::string& roomKey) {
    if (roomKey.empty()) return;
    std::wstring ini = getPaleteaConfigPathW();
    std::wstring keyW = utf8ToWide(roomKey);
    WritePrivateProfileStringW(L"HostTokens", keyW.c_str(), nullptr, ini.c_str());
}

} // namespace ui_internal
} // namespace cspdp
