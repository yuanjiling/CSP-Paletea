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
#include <ctime>
#include <filesystem>
#include <fstream>

namespace Gdiplus {
using std::min;
using std::max;
}
#include <gdiplus.h>

namespace cspdp {

namespace {

constexpr UINT WM_APP_CANVAS_DIRTY     = WM_APP + 1;
constexpr UINT WM_APP_LAYERS_DIRTY     = WM_APP + 2;
constexpr UINT WM_APP_PEERS_DIRTY      = WM_APP + 3;
constexpr UINT WM_APP_STATUS_TEXT      = WM_APP + 4;
constexpr UINT WM_APP_ERROR_TEXT       = WM_APP + 5;
constexpr UINT WM_APP_DIRECT_READ_DONE  = WM_APP + 6;
constexpr UINT WM_APP_TAB_TOGGLE        = WM_APP + 7;
constexpr UINT WM_APP_PROJECT_PROGRESS  = WM_APP + 8;
constexpr UINT WM_APP_PROJECT_RECEIVED  = WM_APP + 9;
constexpr UINT WM_APP_SHOW_USER             = WM_APP + 10;
constexpr UINT WM_APP_HIDE_USER             = WM_APP + 11;
constexpr UINT WM_APP_FORCE_CLOSE           = WM_APP + 12;
constexpr UINT WM_APP_UNEXPECTED_DISCONNECT = WM_APP + 13;
constexpr UINT WM_APP_RECONNECT_RESULT      = WM_APP + 14;
constexpr UINT WM_APP_CONNECT_RESULT        = WM_APP + 15;
constexpr UINT_PTR kTimerRefreshId    = 2001;
constexpr UINT_PTR kTimerLiveFlushId  = 2002;
constexpr UINT_PTR kTimerCursorSendId = 2003;
constexpr UINT_PTR kTimerCursorAnimId = 2004;
constexpr uint64_t kCursorDwellFullMs    = 1800ULL;
constexpr uint64_t kCursorDwellHideMs    = 2800ULL;
constexpr uint64_t kCursorSendIntervalMs = 30ULL; // ~33Hz max send rate while moving; 0 bytes/s when idle

void stepCursorExponentialSmooth(float& dispX, float& dispY, float targetX, float targetY, float dtSec) {
    const float dx = targetX - dispX;
    const float dy = targetY - dispY;
    const float dist = std::hypot(dx, dy);
    // Snap immediately on huge canvas teleports or sub-pixel convergence
    if (dist > 800.0f || dist < 0.05f || dtSec <= 0.0f) {
        dispX = targetX;
        dispY = targetY;
        return;
    }
    const float clampedDt = std::min(dtSec, 0.1f);
    const float alpha = 1.0f - std::exp(-28.0f * clampedDt);
    dispX += dx * alpha;
    dispY += dy * alpha;
}

std::wstring truncateCursorNickname(const std::wstring& name, size_t maxChars = 8) {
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

float computeCursorDwellAlpha(uint64_t ageMs) {
    if (ageMs <= kCursorDwellFullMs) return 1.0f;
    if (ageMs >= kCursorDwellHideMs) return 0.0f;
    const float t = 1.0f - static_cast<float>(ageMs - kCursorDwellFullMs) /
                           static_cast<float>(kCursorDwellHideMs - kCursorDwellFullMs);
    return t * t * (3.0f - 2.0f * t);
}

float smoothstepRange(float val, float edge0, float edge1) {
    if (edge1 <= edge0) return (val >= edge1) ? 1.0f : 0.0f;
    const float t = std::clamp((val - edge0) / (edge1 - edge0), 0.0f, 1.0f);
    return t * t * (3.0f - 2.0f * t);
}

BYTE clampByte(int v) {
    return static_cast<BYTE>(v < 0 ? 0 : (v > 255 ? 255 : v));
}

BYTE blendChannel(BYTE a, BYTE b, float t) {
    return clampByte(static_cast<int>(std::lround(static_cast<float>(a) * (1.0f - t) + static_cast<float>(b) * t)));
}

void addRoundedRectPath(Gdiplus::GraphicsPath& path, float x, float y, float w, float h, float r) {
    const float rad = std::min(r, std::min(w, h) * 0.5f);
    const float d = rad * 2.0f;
    if (rad <= 0.1f) {
        path.AddRectangle(Gdiplus::RectF(x, y, w, h));
        return;
    }
    path.AddArc(x, y, d, d, 180.0f, 90.0f);
    path.AddArc(x + w - d, y, d, d, 270.0f, 90.0f);
    path.AddArc(x + w - d, y + h - d, d, d, 0.0f, 90.0f);
    path.AddArc(x, y + h - d, d, d, 90.0f, 90.0f);
    path.CloseFigure();
}

std::filesystem::path makeUniqueProjectFilePath(const std::filesystem::path& dir,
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

bool isPaperLayerName(const std::string& name) {
    return name == "纸张" || name == "用紙" || name == "Paper" || name == "Papier" || name == "Papel";
}

bool isExcluded3DLayerName(const std::string& name) {
    // Explicitly skip default CSP 3D layers ("3D图层", "3Dレイヤー", "3D Layer", "3D素体", etc.)
    return name.find("3D") != std::string::npos || name.find("3d") != std::string::npos;
}

bool isDefaultCspLayerName(const std::string& name) {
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

bool isDefaultCspFolderName(const std::string& name) {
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
    ID_BTN_PRIMARY_GO,
    ID_BTN_COPY_ADDR,
    ID_BTN_TOGGLE_CURSORS,
    ID_BTN_COLLAPSE_MINI,
    ID_BTN_HIDE_PANEL,
    ID_BTN_SYNC_NOW,
    ID_BTN_AUTO_PULL,
    ID_BTN_DOCK_MODE,
    ID_BTN_LEAVE,
    ID_LIST_LAYERS,
    ID_BTN_ADD_LAYER,
    ID_BTN_TOGGLE_VIS
};

std::string wideToUtf8(const std::wstring& w) {
    if (w.empty()) return {};
    int len = WideCharToMultiByte(CP_UTF8, 0, w.c_str(), static_cast<int>(w.size()), nullptr, 0, nullptr, nullptr);
    std::string s(static_cast<size_t>(len), '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.c_str(), static_cast<int>(w.size()), s.data(), len, nullptr, nullptr);
    return s;
}

std::wstring utf8ToWide(const std::string& s) {
    if (s.empty()) return {};
    int len = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), static_cast<int>(s.size()), nullptr, 0);
    std::wstring w(static_cast<size_t>(len), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.c_str(), static_cast<int>(s.size()), w.data(), len);
    return w;
}

std::wstring getControlTextW(HWND h) {
    int len = GetWindowTextLengthW(h);
    std::wstring buf(static_cast<size_t>(len) + 1, L'\0');
    GetWindowTextW(h, buf.data(), len + 1);
    buf.resize(static_cast<size_t>(len));
    return buf;
}

void drawRoundedBox(HDC hdc, const RECT& rc, int radius, COLORREF fillCol, COLORREF borderCol) {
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

void copyTextToClipboard(HWND owner, const std::wstring& text) {
    if (!OpenClipboard(owner)) return;
    EmptyClipboard();
    size_t bytes = (text.size() + 1) * sizeof(wchar_t);
    HGLOBAL mem = GlobalAlloc(GMEM_MOVEABLE, bytes);
    if (mem) {
        void* p = GlobalLock(mem);
        if (p) {
            memcpy(p, text.c_str(), bytes);
            GlobalUnlock(mem);
            SetClipboardData(CF_UNICODETEXT, mem);
        }
    }
    CloseClipboard();
}

std::string currentTimeHHMMSS() {
    std::time_t now = std::time(nullptr);
    std::tm tmBuf{};
    localtime_s(&tmBuf, &now);
    char buf[16];
    snprintf(buf, sizeof(buf), "%02d:%02d:%02d", tmBuf.tm_hour, tmBuf.tm_min, tmBuf.tm_sec);
    return buf;
}

void writeUiLog(const std::string& msg) {
    static std::mutex logMtx;
    std::lock_guard<std::mutex> lk(logMtx);
    wchar_t tmpDir[MAX_PATH] = {};
    if (GetTempPathW(MAX_PATH, tmpDir) == 0) return;
    std::filesystem::path logPath = std::filesystem::path(tmpDir) / "CSPPaletea.log";
    std::ofstream ofs(logPath, std::ios::app);
    if (ofs) {
        ofs << "[UI " << currentTimeHHMMSS() << "] " << msg << "\n";
        ofs.flush();
    }
}

void restoreNativeLayerSelection(CspNativeBridge& native, const NativeCspLayerInfo& previous,
                                 uint32_t roomLayerId) {
    if (previous.ptr == 0 || native.selectNativeLayer(previous)) return;

    NativeCspLayerInfo current{};
    native.getCurrentLayer(current);
    writeUiLog("remoteLayerCreate: could not restore active layer rid=" + std::to_string(roomLayerId) +
               " csp=" + native.cspVersion() +
               " previous=" + std::to_string(previous.ptr) +
               " current=" + std::to_string(current.ptr));
}

std::wstring getPaleteaConfigPathW() {
    wchar_t base[MAX_PATH] = {};
    if (FAILED(SHGetFolderPathW(nullptr, CSIDL_LOCAL_APPDATA, nullptr, 0, base)) || !base[0]) {
        GetTempPathW(MAX_PATH, base);
    }
    std::filesystem::path dir = std::filesystem::path(base) / L"CSPPaletea";
    std::error_code ec;
    std::filesystem::create_directories(dir, ec);
    return (dir / L"config.ini").wstring();
}

std::wstring loadConfigStrW(const wchar_t* section, const wchar_t* key, const wchar_t* defVal = L"") {
    wchar_t buf[256] = {};
    std::wstring ini = getPaleteaConfigPathW();
    GetPrivateProfileStringW(section, key, defVal, buf, 255, ini.c_str());
    return buf;
}

void saveConfigStrW(const wchar_t* section, const wchar_t* key, const std::wstring& val) {
    std::wstring ini = getPaleteaConfigPathW();
    WritePrivateProfileStringW(section, key, val.c_str(), ini.c_str());
}

std::wstring loadSavedCreateServerW() {
    return loadConfigStrW(L"Server", L"LastCreateServer", L"");
}

void saveCreateServerW(const std::wstring& addr) {
    saveConfigStrW(L"Server", L"LastCreateServer", addr);
}

std::wstring loadSavedNicknameW() {
    return loadConfigStrW(L"User", L"LastNickname", L"");
}

void saveNicknameW(const std::wstring& nick) {
    if (!nick.empty()) saveConfigStrW(L"User", L"LastNickname", nick);
}

std::wstring loadSavedJoinHostW() {
    return loadConfigStrW(L"User", L"LastJoinHost", L"");
}

void saveJoinHostW(const std::wstring& host) {
    saveConfigStrW(L"User", L"LastJoinHost", host);
}

uint16_t loadSavedPort(uint16_t fallbackPort) {
    std::wstring s = loadConfigStrW(L"User", L"LastPort", L"");
    int p = _wtoi(s.c_str());
    return (p > 0 && p <= 65535) ? static_cast<uint16_t>(p) : fallbackPort;
}

void savePort(uint16_t port) {
    if (port > 0) saveConfigStrW(L"User", L"LastPort", std::to_wstring(port));
}

bool loadSavedCreateOnRemoteServer() {
    return loadConfigStrW(L"Server", L"CreateOnRemoteServer", L"0") == L"1";
}

void saveCreateOnRemoteServer(bool remote) {
    saveConfigStrW(L"Server", L"CreateOnRemoteServer", remote ? L"1" : L"0");
}

uint64_t loadSavedHostToken(const std::string& roomKey) {
    if (roomKey.empty()) return 0;
    wchar_t buf[64] = {};
    std::wstring ini = getPaleteaConfigPathW();
    std::wstring keyW = utf8ToWide(roomKey);
    GetPrivateProfileStringW(L"HostTokens", keyW.c_str(), L"", buf, 63, ini.c_str());
    if (!buf[0]) return 0;
    return _wcstoui64(buf, nullptr, 16);
}

void saveHostToken(const std::string& roomKey, uint64_t token) {
    if (roomKey.empty() || token == 0) return;
    wchar_t buf[32] = {};
    swprintf_s(buf, L"%016llx", static_cast<unsigned long long>(token));
    std::wstring ini = getPaleteaConfigPathW();
    std::wstring keyW = utf8ToWide(roomKey);
    WritePrivateProfileStringW(L"HostTokens", keyW.c_str(), buf, ini.c_str());
}

void eraseSavedHostToken(const std::string& roomKey) {
    if (roomKey.empty()) return;
    std::wstring ini = getPaleteaConfigPathW();
    std::wstring keyW = utf8ToWide(roomKey);
    WritePrivateProfileStringW(L"HostTokens", keyW.c_str(), nullptr, ini.c_str());
}

} // namespace

TeaDrawWindow::TeaDrawWindow() = default;

TeaDrawWindow::~TeaDrawWindow() {
    close();
}

bool TeaDrawWindow::create(HINSTANCE hInst, const UILaunchOptions& opts) {
    hInst_        = hInst ? hInst : GetModuleHandleW(nullptr);
    compactMode_  = opts.compactCspMode;
    setupTab_     = opts.autoJoinRoom ? 1 : 0;
    cspOwnerHwnd_ = opts.ownerHwnd;

    theme_ = CspThemeColors{};
    if (compactMode_) {
        CspThemeColors liveTheme;
        if (CspNativeBridge::instance().readThemeColors(liveTheme)) {
            theme_ = liveTheme;
        }
    }
    brushBg_    = CreateSolidBrush(theme_.bg);
    brushCard_  = CreateSolidBrush(theme_.card);
    brushInput_ = CreateSolidBrush(theme_.inputBg);

    static bool classRegistered = false;
    const wchar_t* kClassName = L"CSPPaleteaModernCardClass";
    if (!classRegistered) {
        WNDCLASSEXW wc{};
        wc.cbSize        = sizeof(wc);
        wc.style         = CS_HREDRAW | CS_VREDRAW;
        wc.lpfnWndProc   = &TeaDrawWindow::WndProcStatic;
        wc.hInstance     = hInst_;
        wc.hCursor       = LoadCursorW(nullptr, IDC_ARROW);
        wc.hbrBackground = nullptr; // Custom double-buffered paint
        wc.lpszClassName = kClassName;
        if (RegisterClassExW(&wc)) classRegistered = true;
    }

    // 100% frameless CSP-native floating palette in compact mode (zero chunky Windows WS_CAPTION bar!)
    DWORD exStyle = compactMode_ ? (WS_EX_TOPMOST | WS_EX_TOOLWINDOW) : 0;
    DWORD style   = compactMode_
        ? (WS_POPUP | WS_CLIPCHILDREN)
        : (WS_OVERLAPPEDWINDOW | WS_CLIPCHILDREN);

    int winW = compactMode_ ? 292 : 1020;
    int winH = compactMode_ ? 332 : 700;
    const wchar_t* title = compactMode_
        ? L"CSP茶绘"
        : L"CSP茶绘客户端";

    hwnd_ = CreateWindowExW(
        exStyle, kClassName, title, style,
        compactMode_ ? 28 : CW_USEDEFAULT,
        compactMode_ ? 72 : CW_USEDEFAULT,
        winW, winH,
        opts.ownerHwnd, nullptr, hInst_, this);

    if (!hwnd_) return false;

    if (compactMode_) {
        std::wstring savedNick = !opts.nickname.empty() ? opts.nickname : loadSavedNicknameW();
        std::wstring savedHost = loadSavedJoinHostW();
        uint16_t     savedPort = loadSavedPort(opts.port);
        createOnRemoteServer_  = loadSavedCreateOnRemoteServer();

        SetWindowTextW(editNick_, savedNick.c_str());
        // Migrate legacy savedHost (which previously stripped :port into savedPort) to full single-box address
        std::wstring joinBoxText = savedHost;
        if (!savedHost.empty()) {
            std::string hTmp, ridTmp;
            uint16_t pTmp = 0;
            parseRoomAddress(wideToUtf8(savedHost), hTmp, pTmp, ridTmp);
            if (!hTmp.empty() && pTmp == 0 && savedPort > 0) {
                std::string full = hTmp + ":" + std::to_string(savedPort) +
                                   (ridTmp.empty() ? "" : ("/" + ridTmp));
                joinBoxText = utf8ToWide(full);
            }
        }
        SetWindowTextW(editHost_, joinBoxText.c_str());
        SetWindowTextW(editPort_, std::to_wstring(savedPort).c_str());
        updateControlVisibility();
    } else {
        SetWindowTextW(editNick_, opts.nickname.c_str());
        SetWindowTextW(editHost_, opts.host.c_str());
        SetWindowTextW(editPort_, std::to_wstring(opts.port).c_str());
    }

    ClientCallbacks cb;
    HWND targetHwnd = hwnd_;
    auto* queuedFlag = &canvasDirtyQueued_;
    if (compactMode_) {
        // CSP host: ONLY trigger remote frame rebuild + NotifyChange when a REMOTE teammate draws
        // (NEVER on our own echoed TilePatch -> eliminates the #1 cause of CSP lag!)
        cb.onRemoteCanvasDirty = [targetHwnd, queuedFlag]() {
            if (!queuedFlag->exchange(true, std::memory_order_acq_rel)) {
                if (IsWindow(targetHwnd)) PostMessageW(targetHwnd, WM_APP_CANVAS_DIRTY, 0, 0);
            }
        };
    } else {
        // Peer-2 Simulator: repaint on both local and remote changes (coalesced)
        cb.onCanvasDirty = [targetHwnd, queuedFlag]() {
            if (!queuedFlag->exchange(true, std::memory_order_acq_rel)) {
                if (IsWindow(targetHwnd)) PostMessageW(targetHwnd, WM_APP_CANVAS_DIRTY, 0, 0);
            }
        };
    }
    cb.onLayersChanged = [targetHwnd]() {
        if (IsWindow(targetHwnd)) PostMessageW(targetHwnd, WM_APP_LAYERS_DIRTY, 0, 0);
    };
    cb.onPeersChanged = [targetHwnd]() {
        if (IsWindow(targetHwnd)) PostMessageW(targetHwnd, WM_APP_PEERS_DIRTY, 0, 0);
    };
    cb.onStatusChanged = [targetHwnd](const std::string& msg) {
        if (IsWindow(targetHwnd)) {
            auto* copy = new std::string(msg);
            PostMessageW(targetHwnd, WM_APP_STATUS_TEXT, 0, reinterpret_cast<LPARAM>(copy));
        }
    };
    cb.onDisconnectedUnexpectedly = [targetHwnd]() {
        if (IsWindow(targetHwnd)) {
            PostMessageW(targetHwnd, WM_APP_UNEXPECTED_DISCONNECT, 0, 0);
        }
    };
    cb.onError = [targetHwnd](const std::string& msg) {
        if (IsWindow(targetHwnd)) {
            auto* copy = new std::string(msg);
            PostMessageW(targetHwnd, WM_APP_ERROR_TEXT, 0, reinterpret_cast<LPARAM>(copy));
        }
    };
    if (compactMode_) {
        cb.onProjectFileProgress = [this, targetHwnd](const std::string& /*fname*/, uint32_t got, uint32_t total) {
            projectFileIncoming_.store(true, std::memory_order_release);
            if (!IsWindow(targetHwnd) || total == 0) return;
            uint32_t pct = static_cast<uint32_t>((static_cast<uint64_t>(got) * 100ULL) / total);
            auto* copy = new std::string("接收底稿 " + std::to_string(pct) + "%");
            PostMessageW(targetHwnd, WM_APP_PROJECT_PROGRESS, 0, reinterpret_cast<LPARAM>(copy));
        };
        cb.onProjectFileReceived = [this, targetHwnd](const std::string& fname, const std::vector<uint8_t>& bytes) {
            projectFileIncoming_.store(true, std::memory_order_release);
            if (!IsWindow(targetHwnd)) return;
            auto* p = new ReceivedProjectPayload{fname, bytes};
            PostMessageW(targetHwnd, WM_APP_PROJECT_RECEIVED, 0, reinterpret_cast<LPARAM>(p));
        };
    }
    client_.setCallbacks(std::move(cb));

    SetTimer(hwnd_, kTimerRefreshId, 800, nullptr);
    if (compactMode_) {
        sendWorkerStop_.store(false);
        sendWorkerThread_ = std::thread(&TeaDrawWindow::directSendWorkerLoop, this);
        ensureCursorOverlayCreated();
        SetTimer(hwnd_, kTimerLiveFlushId, 100, nullptr);  // 10Hz native layer dirty-tile flush
        SetTimer(hwnd_, kTimerCursorSendId, 33, nullptr);  // 30Hz lightweight cursor send (0 bytes when idle)
        CspProcessBridge::instance().setTabToggleCallback([targetHwnd]() {
            if (IsWindow(targetHwnd)) PostMessageW(targetHwnd, WM_APP_TAB_TOGGLE, 0, 0);
        });
        refreshTargetDocList(true);
    }
    updateControlVisibility();
    if (compactMode_) applyCspDockPosition();

    if (opts.autoCreateRoom) {
        onCreateRoom();
    } else if (opts.autoJoinRoom) {
        onJoinRoom();
    }
    return true;
}

void TeaDrawWindow::show() {
    if (hwnd_) {
        hiddenByUser_ = false;
        hiddenByTab_  = false;
        ShowWindow(hwnd_, SW_SHOW);
        UpdateWindow(hwnd_);
    }
}

void TeaDrawWindow::showFromUserAction() {
    if (hwnd_ && IsWindow(hwnd_)) {
        PostMessageW(hwnd_, WM_APP_SHOW_USER, 0, 0);
    }
}

void TeaDrawWindow::hideByUserAction() {
    if (hwnd_ && IsWindow(hwnd_)) {
        PostMessageW(hwnd_, WM_APP_HIDE_USER, 0, 0);
    }
}

void TeaDrawWindow::forceCloseAsync() {
    if (hwnd_ && IsWindow(hwnd_)) {
        PostMessageW(hwnd_, WM_APP_FORCE_CLOSE, 0, 0);
    }
}

void TeaDrawWindow::close() {
    cancelAutoReconnect();
    if (compactMode_) {
        CspProcessBridge::instance().setTabToggleCallback(nullptr);
    }
    sendWorkerStop_.store(true);
    sendQueueCv_.notify_all();
    if (sendWorkerThread_.joinable()) {
        sendWorkerThread_.join();
    }
    client_.disconnect();
    server_.stop();
    releaseCursorOverlaySurface();
    if (cursorOverlayHwnd_ && IsWindow(cursorOverlayHwnd_)) {
        DestroyWindow(cursorOverlayHwnd_);
    }
    cursorOverlayHwnd_ = nullptr;
    if (gdiplusToken_) {
        Gdiplus::GdiplusShutdown(gdiplusToken_);
        gdiplusToken_ = 0;
    }
    if (hwnd_ && IsWindow(hwnd_)) {
        KillTimer(hwnd_, kTimerRefreshId);
        KillTimer(hwnd_, kTimerLiveFlushId);
        KillTimer(hwnd_, kTimerCursorSendId);
        setCursorAnimTimer(false);
        DestroyWindow(hwnd_);
    }
    smoothedCursors_.clear();
    hwnd_ = nullptr;
    auto delObj = [](HGDIOBJ& obj) { if (obj) { DeleteObject(obj); obj = nullptr; } };
    HGDIOBJ f1 = fontTitle_, f2 = fontSection_, f3 = fontBody_, f4 = fontSmall_;
    HGDIOBJ b1 = brushBg_, b2 = brushCard_, b3 = brushInput_;
    delObj(f1); delObj(f2); delObj(f3); delObj(f4);
    delObj(b1); delObj(b2); delObj(b3);
    fontTitle_ = fontSection_ = fontBody_ = fontSmall_ = nullptr;
    brushBg_ = brushCard_ = brushInput_ = nullptr;
}

int TeaDrawWindow::runMessageLoop() {
    MSG msg{};
    while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
    return static_cast<int>(msg.wParam);
}

LRESULT CALLBACK TeaDrawWindow::WndProcStatic(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    TeaDrawWindow* self = nullptr;
    if (msg == WM_NCCREATE) {
        auto* cs = reinterpret_cast<CREATESTRUCTW*>(lp);
        self = static_cast<TeaDrawWindow*>(cs->lpCreateParams);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
        self->hwnd_ = hwnd;
    } else {
        self = reinterpret_cast<TeaDrawWindow*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    }
    if (self) {
        return self->handleMessage(msg, wp, lp);
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

int TeaDrawWindow::S(int logicalPx) const {
    return MulDiv(logicalPx, static_cast<int>(dpi_), 96);
}

void TeaDrawWindow::resizeCompactWindowForState() {
    if (!compactMode_ || !hwnd_ || !IsWindow(hwnd_)) return;
    bool conn = client_.isConnected() || reconnecting_;
    int winW = S(292);
    int winH = S(332);
    if (conn) {
        if (collapsedMini_) {
            winW = S(214);
            winH = S(32);
        } else {
            winW = S(278);
            winH = S(164);
        }
    } else {
        winW = S(292);
        if (setupTab_ == 0) {
            winH = collabExistingMode_ ? S(300) : S(268);
        } else {
            winH = S(276);
        }
    }

    RECT curRc{};
    GetWindowRect(hwnd_, &curRc);
    if ((curRc.right - curRc.left) != winW || (curRc.bottom - curRc.top) != winH) {
        SetWindowPos(hwnd_, nullptr, 0, 0, winW, winH,
                     SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE);
    }
    applyCspDockPosition();
}

void TeaDrawWindow::createControls() {
    // Query per-monitor DPI so typography & studio geometry stay crisp at 100%/125%/150%/200% scaling!
    dpi_ = 96;
    if (HMODULE u32 = GetModuleHandleW(L"user32.dll")) {
        using GetDpiForWindowFn = UINT (WINAPI*)(HWND);
        auto fn = reinterpret_cast<GetDpiForWindowFn>(GetProcAddress(u32, "GetDpiForWindow"));
        if (fn && hwnd_) {
            UINT d = fn(hwnd_);
            if (d >= 96 && d <= 384) dpi_ = d;
        }
    }
    if (dpi_ == 96) {
        HDC screenDc = GetDC(hwnd_);
        if (screenDc) {
            int logY = GetDeviceCaps(screenDc, LOGPIXELSY);
            if (logY >= 96 && logY <= 384) dpi_ = static_cast<UINT>(logY);
            ReleaseDC(hwnd_, screenDc);
        }
    }

    // Refined Pro Studio typography scale (matches Clip Studio Paint / Figma / Photoshop panels)
    auto makeFont = [this](int ptTimes10, int weight) -> HFONT {
        int pxHeight = -MulDiv(ptTimes10, static_cast<int>(dpi_), 720);
        return CreateFontW(pxHeight, 0, 0, 0, weight, FALSE, FALSE, FALSE,
                           DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
                           CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_SWISS, L"Microsoft YaHei UI");
    };
    fontTitle_   = makeFont(110, FW_SEMIBOLD); // ~14.5px @ 100%, ~22px @ 150%
    fontSection_ = makeFont(98,  FW_SEMIBOLD); // ~13.0px @ 100%, ~19.5px @ 150%
    fontBody_    = makeFont(92,  FW_NORMAL);   // ~12.2px @ 100%, ~18.4px @ 150%
    fontSmall_   = makeFont(82,  FW_NORMAL);   // ~11.0px @ 100%, ~16.4px @ 150%

    static WNDPROC sOrigButtonProc = nullptr;
    static auto noFlickerBtnProc = [](HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) -> LRESULT {
        if (msg == WM_ERASEBKGND) return 1;
        return sOrigButtonProc ? CallWindowProcW(sOrigButtonProc, hwnd, msg, wp, lp)
                               : DefWindowProcW(hwnd, msg, wp, lp);
    };
    auto makeBtn = [this](const wchar_t* text, int id) -> HWND {
        HWND h = CreateWindowExW(0, L"BUTTON", text, WS_CHILD | WS_VISIBLE | WS_CLIPSIBLINGS | BS_OWNERDRAW,
                                 0, 0, 10, 10, hwnd_, reinterpret_cast<HMENU>(static_cast<INT_PTR>(id)), hInst_, nullptr);
        SendMessageW(h, WM_SETFONT, reinterpret_cast<WPARAM>(fontBody_), TRUE);
        WNDPROC prev = reinterpret_cast<WNDPROC>(SetWindowLongPtrW(
            h, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(+noFlickerBtnProc)));
        if (prev && prev != +noFlickerBtnProc && !sOrigButtonProc) {
            sOrigButtonProc = prev;
        }
        return h;
    };
    auto makeEdit = [this](const wchar_t* text, DWORD extraStyle, int id) -> HWND {
        HWND h = CreateWindowExW(0, L"EDIT", text, WS_CHILD | WS_VISIBLE | WS_BORDER | ES_AUTOHSCROLL | extraStyle,
                                 0, 0, 10, 10, hwnd_, reinterpret_cast<HMENU>(static_cast<INT_PTR>(id)), hInst_, nullptr);
        SendMessageW(h, WM_SETFONT, reinterpret_cast<WPARAM>(fontBody_), TRUE);
        return h;
    };

    // Setup controls
    btnTabCreate_   = makeBtn(L"创建房间", ID_TAB_CREATE);
    btnTabJoin_     = makeBtn(L"加入房间", ID_TAB_JOIN);
    editNick_       = makeEdit(L"", 0, ID_EDIT_NICK);
    SendMessageW(editNick_, EM_SETCUEBANNER, TRUE, reinterpret_cast<LPARAM>(L"昵称"));
    editHost_         = makeEdit(L"127.0.0.1:27750", 0, ID_EDIT_HOST);
    SendMessageW(editHost_, EM_SETCUEBANNER, TRUE, reinterpret_cast<LPARAM>(L"粘贴房主复制的地址 (IP/域名:端口/房间号)"));
    editPort_         = makeEdit(L"27750", ES_NUMBER, ID_EDIT_PORT);
    SendMessageW(editPort_, EM_SETCUEBANNER, TRUE, reinterpret_cast<LPARAM>(L"本地端口"));
    editPassword_     = makeEdit(L"", ES_PASSWORD, ID_EDIT_PASSWORD);
    SendMessageW(editPassword_, EM_SETCUEBANNER, TRUE, reinterpret_cast<LPARAM>(L"密码(选填)"));
    btnCreateMode_    = makeBtn(L"本机", ID_BTN_CREATE_MODE);
    editCreateServer_ = makeEdit(loadSavedCreateServerW().c_str(), 0, ID_EDIT_CREATE_SERVER);
    SendMessageW(editCreateServer_, EM_SETCUEBANNER, TRUE, reinterpret_cast<LPARAM>(L"服务器地址 (IP/域名:端口)"));
    btnSizePreset_    = makeBtn(L"画布: 2000 × 2000", ID_BTN_SIZE_PRESET);
    btnCollabMode_  = makeBtn(L"附带 .clip 底稿（大工程可选）", ID_BTN_COLLAB_MODE);
    btnAttachClip_  = makeBtn(L"选择 .clip 文件", ID_BTN_ATTACH_CLIP);
    btnClearClip_   = makeBtn(L"换文件", ID_BTN_CLEAR_CLIP);
    btnPrimaryGo_   = makeBtn(L"创建房间", ID_BTN_PRIMARY_GO);

    // Connected & frameless titlebar controls
    btnCopyAddr_      = makeBtn(L"复制", ID_BTN_COPY_ADDR);
    btnToggleCursors_ = makeBtn(L"用户光标: 开", ID_BTN_TOGGLE_CURSORS);
    btnCollapseMini_  = makeBtn(L"—", ID_BTN_COLLAPSE_MINI);
    btnHidePanel_     = makeBtn(L"×", ID_BTN_HIDE_PANEL);
    btnSyncNow_       = makeBtn(L"强制同步", ID_BTN_SYNC_NOW);
    btnAutoPull_      = makeBtn(L"自动拉取: 关", ID_BTN_AUTO_PULL);
    btnDockMode_      = makeBtn(L"右侧", ID_BTN_DOCK_MODE);
    btnLeave_         = makeBtn(L"离开房间", ID_BTN_LEAVE);
    btnToggleVis_     = makeBtn(L"显示/隐藏", ID_BTN_TOGGLE_VIS);

    // Collaborative layer list (used by standalone Peer-2 Simulator; hidden in native CSP mode)
    listLayers_  = CreateWindowExW(0, L"LISTBOX", L"",
                                   WS_CHILD | WS_VISIBLE | WS_BORDER | WS_VSCROLL | LBS_NOTIFY | LBS_NOINTEGRALHEIGHT,
                                   0, 0, 10, 10, hwnd_, reinterpret_cast<HMENU>(static_cast<INT_PTR>(ID_LIST_LAYERS)), hInst_, nullptr);
    SendMessageW(listLayers_, WM_SETFONT, reinterpret_cast<WPARAM>(fontBody_), TRUE);
    btnAddLayer_ = makeBtn(L"+ 新建层", ID_BTN_ADD_LAYER);
}

void TeaDrawWindow::updateControlVisibility() {
    bool conn = client_.isConnected() || reconnecting_;
    const bool freezeRedraw = (hwnd_ && IsWindowVisible(hwnd_));
    if (freezeRedraw) {
        SendMessageW(hwnd_, WM_SETREDRAW, FALSE, 0);
    }

    if (compactMode_) {
        const bool showCreate       = (!conn && setupTab_ == 0);
        const bool showJoin         = (!conn && setupTab_ == 1);
        const bool showCreateLocal  = (showCreate && !createOnRemoteServer_);
        const bool showCreateServer = (showCreate && createOnRemoteServer_);
        const bool showClip         = (showCreate && collabExistingMode_);
        const bool hasClipFile      = (!attachedClipPath_.empty() && !attachedClipName_.empty());
        const bool showBody         = (conn && !collapsedMini_);

        ShowWindow(btnTabCreate_,     conn ? SW_HIDE : SW_SHOW);
        ShowWindow(btnTabJoin_,       conn ? SW_HIDE : SW_SHOW);
        ShowWindow(editNick_,         conn ? SW_HIDE : SW_SHOW);
        ShowWindow(editHost_,         showJoin ? SW_SHOW : SW_HIDE);
        ShowWindow(editPort_,         showCreateLocal ? SW_SHOW : SW_HIDE);
        ShowWindow(editPassword_,     conn ? SW_HIDE : SW_SHOW);
        ShowWindow(btnCreateMode_,    showCreate ? SW_SHOW : SW_HIDE);
        ShowWindow(editCreateServer_, showCreateServer ? SW_SHOW : SW_HIDE);
        ShowWindow(btnSizePreset_,    SW_HIDE);
        ShowWindow(btnCollabMode_,    showCreate ? SW_SHOW : SW_HIDE);
        ShowWindow(btnAttachClip_,    showClip ? SW_SHOW : SW_HIDE);
        ShowWindow(btnClearClip_,     (showClip && hasClipFile) ? SW_SHOW : SW_HIDE);
        ShowWindow(btnPrimaryGo_,     conn ? SW_HIDE : SW_SHOW);
        SetWindowTextW(btnCreateMode_, createOnRemoteServer_ ? L"服务器" : L"本机");

        ShowWindow(btnCopyAddr_,      showBody ? SW_SHOW : SW_HIDE);
        ShowWindow(btnToggleCursors_, showBody ? SW_SHOW : SW_HIDE);
        ShowWindow(btnLeave_,         showBody ? SW_SHOW : SW_HIDE);
        SetWindowTextW(btnLeave_,     reconnecting_ ? L"取消重连" : L"离开房间");
        ShowWindow(btnCollapseMini_,  conn ? SW_SHOW : SW_HIDE);
        ShowWindow(btnDockMode_,      (conn && collapsedMini_) ? SW_HIDE : SW_SHOW);
        ShowWindow(btnHidePanel_,     SW_SHOW);

        SetWindowTextW(btnCollapseMini_, collapsedMini_ ? L"展开" : L"—");

        // Legacy controls retired in native CSP mode (CSP handles layers, visibility & export natively!)
        ShowWindow(btnSyncNow_,       SW_HIDE);
        ShowWindow(btnAutoPull_,      SW_HIDE);
        ShowWindow(listLayers_,       SW_HIDE);
        ShowWindow(btnToggleVis_,     SW_HIDE);
        ShowWindow(btnAddLayer_,      SW_HIDE);

        SetWindowTextW(btnPrimaryGo_, connectingAsync_ ? L"取消连接"
                                      : (setupTab_ == 0 ? L"创建房间" : L"加入房间"));
        resizeCompactWindowForState();
    } else {
        // Peer-2 Simulator always shows compact top controls + canvas + layers
        ShowWindow(btnTabCreate_,     SW_HIDE);
        ShowWindow(btnTabJoin_,       SW_HIDE);
        ShowWindow(btnSizePreset_,    SW_HIDE);
        ShowWindow(btnCreateMode_,    SW_HIDE);
        ShowWindow(editCreateServer_, SW_HIDE);
        ShowWindow(btnCollabMode_,    SW_HIDE);
        ShowWindow(btnAttachClip_,    SW_HIDE);
        ShowWindow(btnClearClip_,     SW_HIDE);
        ShowWindow(btnCopyAddr_,      SW_HIDE);
        ShowWindow(btnToggleCursors_, SW_HIDE);
        ShowWindow(btnCollapseMini_,  SW_HIDE);
        ShowWindow(btnHidePanel_,     SW_HIDE);
        ShowWindow(btnSyncNow_,       SW_HIDE);
        ShowWindow(btnAutoPull_,      SW_HIDE);
        ShowWindow(btnDockMode_,      SW_HIDE);

        ShowWindow(editNick_,         SW_SHOW);
        ShowWindow(editHost_,         SW_SHOW);
        ShowWindow(editPort_,         SW_SHOW);
        ShowWindow(editPassword_,     SW_SHOW);
        ShowWindow(btnPrimaryGo_,     conn ? SW_HIDE : SW_SHOW);
        ShowWindow(btnLeave_,         conn ? SW_SHOW : SW_HIDE);
        ShowWindow(listLayers_,       SW_SHOW);
        ShowWindow(btnToggleVis_,     SW_SHOW);
        ShowWindow(btnAddLayer_,      SW_SHOW);
        SetWindowTextW(btnPrimaryGo_, connectingAsync_ ? L"取消连接" : L"加入房间");
    }

    RECT rc{};
    GetClientRect(hwnd_, &rc);
    layoutControls(rc.right, rc.bottom);
    if (freezeRedraw) {
        SendMessageW(hwnd_, WM_SETREDRAW, TRUE, 0);
        RedrawWindow(hwnd_, nullptr, nullptr, RDW_INVALIDATE | RDW_ALLCHILDREN | RDW_UPDATENOW | RDW_FRAME);
    } else {
        InvalidateRect(hwnd_, nullptr, FALSE);
    }
}

void TeaDrawWindow::layoutControls(int w, int h) {
    if (compactMode_) {
        const bool conn = client_.isConnected() || reconnecting_;
        const int pad  = S(8);
        const int inX  = S(14);
        const int inW  = std::max(S(160), w - S(28));
        const int gap  = S(6);

        // Frameless slim studio header controls (top-right: [停靠] [—/展开] [×])
        const int closeW = S(22);
        const int hdrH   = S(20);
        const int hdrY   = S(6);
        MoveWindow(btnHidePanel_, w - pad - closeW, hdrY, closeW, hdrH, TRUE);

        if (conn) {
            int colW = collapsedMini_ ? S(36) : S(22);
            MoveWindow(btnCollapseMini_, w - pad - closeW - S(4) - colW, hdrY, colW, hdrH, TRUE);
            if (!collapsedMini_) {
                int dockW = S(42);
                MoveWindow(btnDockMode_, w - pad - closeW - S(4) - colW - S(4) - dockW, hdrY, dockW, hdrH, TRUE);
            }
        } else {
            int dockW = S(42);
            MoveWindow(btnDockMode_, w - pad - closeW - S(4) - dockW, hdrY, dockW, hdrH, TRUE);
        }

        // Recessed segmented tabs (inside y=S(38)..S(64) track)
        int segPad  = S(2);
        int segHalf = (inW - segPad * 2 - S(4)) / 2;
        MoveWindow(btnTabCreate_, inX + segPad, S(40), segHalf, S(22), TRUE);
        MoveWindow(btnTabJoin_,   inX + segPad + segHalf + S(4), S(40), inW - segPad * 2 - segHalf - S(4), S(22), TRUE);

        if (setupTab_ == 0) {
            int passW = S(86);
            int nickW = std::max(S(80), inW - passW - gap);
            MoveWindow(editNick_,     inX, S(86), nickW, S(24), TRUE);
            MoveWindow(editPassword_, inX + nickW + gap, S(86), passW, S(24), TRUE);

            int modeW = S(58);
            int addrW = std::max(S(90), inW - modeW - gap);
            MoveWindow(btnCreateMode_,    inX, S(132), modeW, S(24), TRUE);
            MoveWindow(editPort_,         inX + modeW + gap, S(132), addrW, S(24), TRUE);
            MoveWindow(editCreateServer_, inX + modeW + gap, S(132), addrW, S(24), TRUE);

            MoveWindow(btnCollabMode_, inX, S(189), inW, S(22), TRUE);

            if (collabExistingMode_) {
                const bool hasClipFile = (!attachedClipPath_.empty() && !attachedClipName_.empty());
                if (hasClipFile) {
                    int clrW = S(44);
                    MoveWindow(btnAttachClip_, inX, S(213), inW - clrW - gap, S(26), TRUE);
                    MoveWindow(btnClearClip_,  inX + inW - clrW, S(213), clrW, S(26), TRUE);
                } else {
                    MoveWindow(btnAttachClip_, inX, S(213), inW, S(26), TRUE);
                }
                MoveWindow(btnPrimaryGo_,  inX, S(247), inW, S(32), TRUE);
            } else {
                MoveWindow(btnPrimaryGo_,  inX, S(216), inW, S(32), TRUE);
            }
        } else {
            MoveWindow(editNick_,     inX, S(88), inW, S(24), TRUE);
            MoveWindow(editHost_,     inX, S(136), inW, S(24), TRUE);
            MoveWindow(editPassword_, inX, S(184), inW, S(24), TRUE);
            MoveWindow(btnPrimaryGo_, inX, S(218), inW, S(32), TRUE);
        }

        // Ultra-compact Connected Body (hidden when collapsedMini_ == true!)
        int copyW = S(44);
        MoveWindow(btnCopyAddr_,      inX + inW - copyW - S(6), S(45), copyW, S(24), TRUE);
        int botHalf = (inW - S(6)) / 2;
        MoveWindow(btnToggleCursors_, inX, S(128), botHalf, S(26), TRUE);
        MoveWindow(btnLeave_,         inX + botHalf + S(6), S(128), inW - botHalf - S(6), S(26), TRUE);
    } else {
        // Peer-2 Simulator top bar + right layer sidebar
        MoveWindow(editNick_,     S(12),  S(10), S(90),  S(26), TRUE);
        MoveWindow(editHost_,     S(108), S(10), S(142), S(26), TRUE);
        MoveWindow(editPort_,     S(256), S(10), S(60),  S(26), TRUE);
        MoveWindow(editPassword_, S(322), S(10), S(86),  S(26), TRUE);
        MoveWindow(btnPrimaryGo_, S(414), S(9),  S(86),  S(28), TRUE);
        MoveWindow(btnLeave_,     S(414), S(9),  S(86),  S(28), TRUE);

        int sideW = S(212);
        int rx = std::max(S(300), w - sideW - S(12));
        MoveWindow(listLayers_,   rx, S(78), sideW, std::max(S(120), h - S(162)), TRUE);
        MoveWindow(btnToggleVis_, rx, h - S(74), (sideW - S(8)) / 2, S(30), TRUE);
        MoveWindow(btnAddLayer_,  rx + (sideW + S(8)) / 2, h - S(74), (sideW - S(8)) / 2, S(30), TRUE);
    }
}

void TeaDrawWindow::drawOwnerButton(const DRAWITEMSTRUCT* dis) {
    if (!dis) return;
    HDC screenDC = dis->hDC;
    RECT rc = dis->rcItem;
    const int bw = rc.right - rc.left;
    const int bh = rc.bottom - rc.top;
    if (bw <= 0 || bh <= 0) return;

    bool pressed = (dis->itemState & ODS_SELECTED) != 0;
    int id = static_cast<int>(dis->CtlID);

    COLORREF bg   = theme_.secondaryBtn;
    COLORREF bd   = theme_.cardBorder;
    COLORREF text = theme_.textPrimary;
    HFONT useFont = fontBody_;
    int radius    = S(4);

    if (id == ID_BTN_PRIMARY_GO || id == ID_BTN_SYNC_NOW) {
        bg      = pressed ? theme_.primaryDown : theme_.primaryBtn;
        bd      = bg;
        text    = RGB(255, 255, 255);
        useFont = fontSection_;
    } else if (id == ID_BTN_LEAVE) {
        bg   = pressed ? theme_.dangerBorder : theme_.dangerBg;
        bd   = theme_.dangerBorder;
        text = theme_.dangerText;
    } else if (id == ID_TAB_CREATE || id == ID_TAB_JOIN) {
        bool active = (id == ID_TAB_CREATE && setupTab_ == 0) || (id == ID_TAB_JOIN && setupTab_ == 1);
        bg      = active ? theme_.primaryBtn : theme_.inputBg;
        bd      = active ? theme_.primaryBtn : theme_.inputBg;
        text    = active ? RGB(255, 255, 255) : theme_.textMuted;
        useFont = active ? fontSection_ : fontBody_;
        radius  = S(3);
    } else if (id == ID_BTN_DOCK_MODE || id == ID_BTN_COLLAPSE_MINI || id == ID_BTN_HIDE_PANEL) {
        useFont = fontSmall_;
        bg      = pressed ? theme_.cardBorder : theme_.bg;
        bd      = pressed ? theme_.cardBorder : theme_.bg;
        text    = theme_.textMuted;
        radius  = S(3);
    } else if (id == ID_BTN_COLLAB_MODE) {
        useFont = fontSmall_;
        bg      = pressed ? theme_.secondaryBtn : theme_.card;
        bd      = pressed ? theme_.cardBorder : theme_.card;
        text    = collabExistingMode_ ? theme_.textPrimary : theme_.textMuted;
        radius  = S(3);
    } else if (id == ID_BTN_CREATE_MODE) {
        useFont = fontSmall_;
        if (createOnRemoteServer_) {
            bg   = pressed ? theme_.primaryDown : theme_.primaryBtn;
            bd   = bg;
            text = RGB(255, 255, 255);
        } else if (pressed) {
            bg = theme_.cardBorder;
        }
    } else if (id == ID_BTN_CLEAR_CLIP || id == ID_BTN_COPY_ADDR) {
        useFont = fontSmall_;
        if (pressed) bg = theme_.cardBorder;
    } else if (pressed) {
        bg = theme_.cardBorder;
    }

    // Double-buffer every owner-drawn button so clicks/focus/tab switches hit the screen in 1 atomic BitBlt (zero white flash!)
    HDC memDC = CreateCompatibleDC(screenDC);
    HBITMAP memBmp = CreateCompatibleBitmap(screenDC, bw, bh);
    HGDIOBJ oldBmp = SelectObject(memDC, memBmp);
    RECT localRc{0, 0, bw, bh};

    // Match exact parent surface behind rounded corners (zero dark/light corner halos!)
    COLORREF outerCol = theme_.bg;
    if (compactMode_) {
        if (id == ID_BTN_DOCK_MODE || id == ID_BTN_COLLAPSE_MINI || id == ID_BTN_HIDE_PANEL) outerCol = theme_.bg;
        else if (id == ID_TAB_CREATE || id == ID_TAB_JOIN || id == ID_BTN_COPY_ADDR) outerCol = theme_.inputBg;
        else outerCol = theme_.card;
    }
    HBRUSH parentBr = CreateSolidBrush(outerCol);
    FillRect(memDC, &localRc, parentBr);
    DeleteObject(parentBr);

    drawRoundedBox(memDC, localRc, radius, bg, bd);

    wchar_t caption[128] = {};
    GetWindowTextW(dis->hwndItem, caption, 128);
    SetBkMode(memDC, TRANSPARENT);
    SetTextColor(memDC, text);
    HGDIOBJ oldF = SelectObject(memDC, useFont);
    if (id == ID_BTN_COLLAB_MODE) {
        int midY = bh / 2;
        int tx   = S(3);
        POINT tri[3];
        if (collabExistingMode_) {
            tri[0] = {tx,        midY - S(2)};
            tri[1] = {tx + S(7), midY - S(2)};
            tri[2] = {tx + S(3), midY + S(3)};
        } else {
            tri[0] = {tx + S(1), midY - S(4)};
            tri[1] = {tx + S(6), midY};
            tri[2] = {tx + S(1), midY + S(4)};
        }
        HBRUSH tBr = CreateSolidBrush(text);
        HPEN   tPn = CreatePen(PS_SOLID, 1, text);
        HGDIOBJ ob = SelectObject(memDC, tBr);
        HGDIOBJ op = SelectObject(memDC, tPn);
        Polygon(memDC, tri, 3);
        SelectObject(memDC, ob);
        SelectObject(memDC, op);
        DeleteObject(tBr);
        DeleteObject(tPn);

        RECT textRc = localRc;
        textRc.left += S(15);
        DrawTextW(memDC, caption, -1, &textRc, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS);
    } else {
        DrawTextW(memDC, caption, -1, &localRc, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
    }
    SelectObject(memDC, oldF);

    BitBlt(screenDC, rc.left, rc.top, bw, bh, memDC, 0, 0, SRCCOPY);
    SelectObject(memDC, oldBmp);
    DeleteObject(memBmp);
    DeleteDC(memDC);
}

void TeaDrawWindow::paintBackgroundAndCards(HDC hdc, int w, int h) {
    HDC memDC = CreateCompatibleDC(hdc);
    HBITMAP memBmp = CreateCompatibleBitmap(hdc, w, h);
    HGDIOBJ oldBmp = SelectObject(memDC, memBmp);

    RECT full{0, 0, w, h};
    FillRect(memDC, &full, brushBg_);
    SetBkMode(memDC, TRANSPARENT);

    if (compactMode_) {
        const bool isLiveConn = client_.isConnected();
        const bool conn = isLiveConn || reconnecting_;

        // Crisp 1px CSP-native outer frame around our frameless floating palette
        HPEN framePen = CreatePen(PS_SOLID, 1, theme_.cardBorder);
        HGDIOBJ oFP = SelectObject(memDC, framePen);
        HGDIOBJ oFB = SelectObject(memDC, GetStockObject(NULL_BRUSH));
        Rectangle(memDC, 0, 0, w, h);
        SelectObject(memDC, oFB);
        SelectObject(memDC, oFP);
        DeleteObject(framePen);

        HGDIOBJ oldF = SelectObject(memDC, fontSection_);

        // === Frameless Top Drag Header (30px tall) ===
        if (conn && collapsedMini_) {
            // Ultra-Mini Single-Line Floating Pill (214 x 32): ● 在线 · N人  /  ● 重连中 (k/12)
            COLORREF dotCol = reconnecting_ ? RGB(251, 146, 60) : theme_.greenText;
            HBRUSH dotBr = CreateSolidBrush(dotCol);
            HGDIOBJ oB = SelectObject(memDC, dotBr);
            HGDIOBJ oP = SelectObject(memDC, GetStockObject(NULL_PEN));
            Ellipse(memDC, S(10), S(12), S(18), S(20));
            SelectObject(memDC, oB);
            SelectObject(memDC, oP);
            DeleteObject(dotBr);

            SelectObject(memDC, fontBody_);
            SetTextColor(memDC, reconnecting_ ? RGB(251, 146, 60) : theme_.textPrimary);
            std::wstring miniLabel = reconnecting_
                ? (L"重连中 " + std::to_wstring(std::max(1, reconnectAttempt_)) + L"/12")
                : (L"在线 · " + std::to_wstring(client_.getPeerList().size()) + L"人");
            RECT mRc{S(24), S(2), w - S(72), h - S(2)};
            DrawTextW(memDC, miniLabel.c_str(), -1, &mRc, DT_LEFT | DT_VCENTER | DT_SINGLELINE);
        } else {
            // Normal compact header: subtle status dot + CSP茶绘 + online/reconnect status
            COLORREF dotCol = reconnecting_
                ? RGB(251, 146, 60)
                : (isLiveConn ? theme_.greenText : (disconnectedAlert_ ? RGB(248, 113, 113) : theme_.textMuted));
            HBRUSH dotBr = CreateSolidBrush(dotCol);
            HGDIOBJ oB = SelectObject(memDC, dotBr);
            HGDIOBJ oP = SelectObject(memDC, GetStockObject(NULL_PEN));
            Ellipse(memDC, S(10), S(12), S(17), S(19));
            SelectObject(memDC, oB);
            SelectObject(memDC, oP);
            DeleteObject(dotBr);

            SelectObject(memDC, fontSection_);
            SetTextColor(memDC, reconnecting_ ? RGB(251, 146, 60) : theme_.textPrimary);
            std::wstring hdrTxt = reconnecting_
                ? (L"重连中 (" + std::to_wstring(std::max(1, reconnectAttempt_)) + L"/12)")
                : (isLiveConn
                    ? (L"在线 · " + std::to_wstring(client_.getPeerList().size()) + L"人")
                    : (disconnectedAlert_ ? L"已断开" : L"CSP茶绘"));
            RECT hdrRc{S(22), S(4), w - S(96), S(28)};
            DrawTextW(memDC, hdrTxt.c_str(), -1, &hdrRc, DT_LEFT | DT_VCENTER | DT_SINGLELINE);

            // Inner CSP surface card
            RECT cardRc{S(6), S(30), w - S(6), h - S(6)};
            drawRoundedBox(memDC, cardRc, S(5), theme_.card, theme_.cardBorder);

            const int inX = S(14);
            const int inW = w - S(28);
            if (!conn) {
                // Recessed segmented tab track
                RECT segRc{inX, S(38), inX + inW, S(64)};
                drawRoundedBox(memDC, segRc, S(4), theme_.inputBg, theme_.cardBorder);

                SelectObject(memDC, fontSmall_);
                SetTextColor(memDC, theme_.textMuted);
                auto drawLabel = [&](int x, int y, const wchar_t* s) {
                    TextOutW(memDC, x, y, s, static_cast<int>(std::wcslen(s)));
                };
                if (setupTab_ == 0) {
                    drawLabel(inX, S(70),  L"昵称 · 密码");
                    drawLabel(inX, S(116), L"开房方式");

                    // Recessed CSP-native dark status chip showing live focused canvas
                    RECT docRc{inX, S(163), inX + inW, S(185)};
                    drawRoundedBox(memDC, docRc, S(4), theme_.inputBg, theme_.cardBorder);
                    {
                        int dotD = S(6);
                        int dotY = docRc.top + (docRc.bottom - docRc.top - dotD) / 2;
                        HBRUSH dBr = CreateSolidBrush(hasActiveDoc_ ? theme_.greenText : theme_.textMuted);
                        HGDIOBJ ob = SelectObject(memDC, dBr);
                        HGDIOBJ op = SelectObject(memDC, GetStockObject(NULL_PEN));
                        Ellipse(memDC, docRc.left + S(8), dotY, docRc.left + S(8) + dotD, dotY + dotD);
                        SelectObject(memDC, ob);
                        SelectObject(memDC, op);
                        DeleteObject(dBr);

                        std::wstring docText;
                        if (hasActiveDoc_) {
                            std::string line = activeDocInfo_.titleUtf8.empty()
                                ? "当前画布"
                                : activeDocInfo_.titleUtf8;
                            if (activeDocInfo_.width > 0 && activeDocInfo_.height > 0) {
                                line += " · " + std::to_string(activeDocInfo_.width) + "×" + std::to_string(activeDocInfo_.height);
                            }
                            if (activeDocInfo_.totalLayers > 0) {
                                line += " · " + std::to_string(activeDocInfo_.totalLayers) + "层";
                            }
                            docText = utf8ToWide(line);
                        } else {
                            docText = L"未打开画布（自动新建 2000×2000）";
                        }

                        SelectObject(memDC, fontSmall_);
                        SetTextColor(memDC, hasActiveDoc_ ? theme_.textPrimary : theme_.textMuted);
                        RECT docTxtRc{docRc.left + S(19), docRc.top, docRc.right - S(8), docRc.bottom};
                        DrawTextW(memDC, docText.c_str(), -1, &docTxtRc, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS);
                    }

                    RECT noteRc{inX, collabExistingMode_ ? S(281) : S(250), inX + inW, h - S(6)};
                    std::wstring hint = toastText_.empty()
                        ? L"Ctrl+Shift+D 显示/隐藏"
                        : utf8ToWide(toastText_);
                    SetTextColor(memDC, nickErrorHighlight_ ? RGB(248, 113, 113)
                                      : (toastText_.empty() ? theme_.textMuted : theme_.greenText));
                    DrawTextW(memDC, hint.c_str(), -1, &noteRc, DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS);
                } else {
                    drawLabel(inX, S(71),  L"昵称");
                    drawLabel(inX, S(119), L"房间地址 (直接粘贴房主地址)");
                    drawLabel(inX, S(167), L"房间密码 (选填)");
                    if (!toastText_.empty()) {
                        RECT noteRc{inX, S(252), inX + inW, h - S(6)};
                        SetTextColor(memDC, (nickErrorHighlight_ || disconnectedAlert_) ? RGB(248, 113, 113) : theme_.greenText);
                        std::wstring hint = utf8ToWide(toastText_);
                        DrawTextW(memDC, hint.c_str(), -1, &noteRc, DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS);
                    }
                }
                // Highlight required Nickname box with crisp crimson border when empty on submit
                if (nickErrorHighlight_ && editNick_ && IsWindowVisible(editNick_)) {
                    RECT er{};
                    GetWindowRect(editNick_, &er);
                    MapWindowPoints(HWND_DESKTOP, hwnd_, reinterpret_cast<LPPOINT>(&er), 2);
                    InflateRect(&er, 2, 2);
                    HPEN errPen = CreatePen(PS_SOLID, 2, RGB(239, 68, 68));
                    HGDIOBJ oEP = SelectObject(memDC, errPen);
                    HGDIOBJ oEB = SelectObject(memDC, GetStockObject(NULL_BRUSH));
                    Rectangle(memDC, er.left, er.top, er.right, er.bottom);
                    SelectObject(memDC, oEB);
                    SelectObject(memDC, oEP);
                    DeleteObject(errPen);
                }
            } else {
                // Recessed Address Chip
                RECT addrRc{inX, S(38), inX + inW, S(76)};
                drawRoundedBox(memDC, addrRc, S(4), theme_.inputBg, theme_.cardBorder);

                SelectObject(memDC, fontSection_);
                SetTextColor(memDC, theme_.textPrimary);
                std::wstring roomLine = utf8ToWide(roomAddressText_);
                TextOutW(memDC, inX + S(8), S(42), roomLine.c_str(), static_cast<int>(roomLine.size()));

                SelectObject(memDC, fontSmall_);
                SetTextColor(memDC, theme_.greenText);
                std::wstring dimLine = L"[" + utf8ToWide(roomNetBadgeText_) + L"] " +
                                       std::to_wstring(client_.canvasWidth()) + L"×" +
                                       std::to_wstring(client_.canvasHeight()) + L" · " +
                                       std::to_wstring(client_.getLayerList().size()) + L"层";
                TextOutW(memDC, inX + S(8), S(59), dimLine.c_str(), static_cast<int>(dimLine.size()));

                // Online Peers Strip
                auto peers = client_.getPeerList();
                int px = inX;
                int py = S(84);
                for (const auto& p : peers) {
                    if (px > inX + inW - S(64)) break;
                    COLORREF col = RGB((p.colorTag >> 16) & 0xFF, (p.colorTag >> 8) & 0xFF, p.colorTag & 0xFF);
                    HBRUSH pBr = CreateSolidBrush(col);
                    HGDIOBJ ob = SelectObject(memDC, pBr);
                    HGDIOBJ op = SelectObject(memDC, GetStockObject(NULL_PEN));
                    Ellipse(memDC, px, py + S(4), px + S(7), py + S(11));
                    SelectObject(memDC, ob);
                    SelectObject(memDC, op);
                    DeleteObject(pBr);

                    std::wstring nm = utf8ToWide(p.nickname);
                    if (p.userId == client_.hostUserId()) nm += L"(房主)";
                    SelectObject(memDC, fontBody_);
                    SetTextColor(memDC, theme_.textPrimary);
                    TextOutW(memDC, px + S(11), py, nm.c_str(), static_cast<int>(nm.size()));
                    SIZE sz{};
                    GetTextExtentPoint32W(memDC, nm.c_str(), static_cast<int>(nm.size()), &sz);
                    px += sz.cx + S(18);
                }

                // Quiet single-line status / hide hint (or bright amber reconnect alert!)
                SelectObject(memDC, fontSmall_);
                SetTextColor(memDC, reconnecting_
                    ? RGB(251, 146, 60)
                    : (toastText_.empty() ? theme_.textMuted : theme_.greenText));
                std::wstring sub = utf8ToWide(toastText_.empty() ? "Ctrl+Shift+D 切换面板" : toastText_);
                RECT subRc{inX, S(104), inX + inW, S(122)};
                DrawTextW(memDC, sub.c_str(), -1, &subRc, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS);
            }
        }
        SelectObject(memDC, oldF);
    } else {
        // Peer-2 Simulator header & sidebar labels
        HGDIOBJ oldF = SelectObject(memDC, fontSection_);
        SetTextColor(memDC, theme_.textPrimary);
        int rx = std::max(S(300), w - S(224));
        TextOutW(memDC, rx, S(52), L"图层", static_cast<int>(std::wcslen(L"图层")));

        SelectObject(memDC, fontSmall_);
        SetTextColor(memDC, client_.isConnected() ? theme_.greenText : theme_.textMuted);
        std::wstring st = client_.isConnected()
            ? (L"已连接 · " + std::to_wstring(client_.canvasWidth()) + L"×" + std::to_wstring(client_.canvasHeight()))
            : L"未连接";
        TextOutW(memDC, S(512), S(15), st.c_str(), static_cast<int>(st.size()));
        SelectObject(memDC, oldF);

        paintPeerCanvas(memDC, getCanvasRect());
    }

    BitBlt(hdc, 0, 0, w, h, memDC, 0, 0, SRCCOPY);
    SelectObject(memDC, oldBmp);
    DeleteObject(memBmp);
    DeleteDC(memDC);
}

uint32_t TeaDrawWindow::selectedBakeLayerId() const {
    if (activeLayerId_ != 0) return activeLayerId_;
    return publishLayerId_;
}

uint32_t TeaDrawWindow::resolveRoomLayerIdForNativePtr(uintptr_t nativePtr) {
    if (nativePtr != 0) {
        auto it = nativePtrToRoomId_.find(nativePtr);
        if (it != nativePtrToRoomId_.end() && it->second != 0) {
            return it->second;
        }
        auto nativeLayers = CspNativeBridge::instance().listRootLayers();
        auto roomLayers   = client_.getLayerList();
        for (size_t i = 0; i < nativeLayers.size(); ++i) {
            if (nativeLayers[i].ptr == nativePtr && i < roomLayers.size()) {
                nativePtrToRoomId_[nativePtr] = roomLayers[i].layerId;
                return roomLayers[i].layerId;
            }
        }
    }
    return activeLayerId_;
}

void TeaDrawWindow::notifySyncCompleted(bool pushed, bool pulled) {
    std::string t = currentTimeHHMMSS();
    if (pushed && pulled)      lastSyncText_ = "双向已同步 · " + t;
    else if (pushed)           lastSyncText_ = "已推送本端修改 · " + t;
    else if (pulled)           lastSyncText_ = "已拉取远端修改 · " + t;
    else                       lastSyncText_ = "已是最新状态 · " + t;
    toastText_.clear();
    if (hwnd_ && IsWindow(hwnd_)) {
        InvalidateRect(hwnd_, nullptr, FALSE);
    }
}

RECT TeaDrawWindow::getCanvasRect() const {
    if (!compactMode_) {
        RECT rc{};
        GetClientRect(hwnd_, &rc);
        int availW = std::max(S(120), static_cast<int>(rc.right) - S(254));
        int availH = std::max(S(120), static_cast<int>(rc.bottom) - S(64));
        float imgW = static_cast<float>(std::max<uint16_t>(1, client_.canvasWidth()));
        float imgH = static_cast<float>(std::max<uint16_t>(1, client_.canvasHeight()));
        float scale = std::min(static_cast<float>(availW) / imgW, static_cast<float>(availH) / imgH);
        int drawW = std::max(64, static_cast<int>(std::lround(imgW * scale)));
        int drawH = std::max(64, static_cast<int>(std::lround(imgH * scale)));
        int left  = S(12) + (availW - drawW) / 2;
        int top   = S(50) + (availH - drawH) / 2;
        return RECT{left, top, left + drawW, top + drawH};
    }
    return RECT{0, 0, 100, 100};
}

bool TeaDrawWindow::screenToCanvas(int sx, int sy, float& cx, float& cy) const {
    RECT cr = getCanvasRect();
    if (sx < cr.left || sx >= cr.right || sy < cr.top || sy >= cr.bottom) return false;
    uint16_t cw = std::max<uint16_t>(1, client_.canvasWidth());
    uint16_t ch = std::max<uint16_t>(1, client_.canvasHeight());
    cx = (static_cast<float>(sx - cr.left) / static_cast<float>(cr.right - cr.left)) * static_cast<float>(cw);
    cy = (static_cast<float>(sy - cr.top)  / static_cast<float>(cr.bottom - cr.top)) * static_cast<float>(ch);
    return true;
}

void TeaDrawWindow::paintPeerCanvas(HDC hdc, const RECT& cr) {
    int cw = cr.right - cr.left, ch = cr.bottom - cr.top;
    if (cw <= 0 || ch <= 0) return;

    RECT borderRc{cr.left - 1, cr.top - 1, cr.right + 1, cr.bottom + 1};
    drawRoundedBox(hdc, borderRc, 4, RGB(255, 255, 255), theme_.cardBorder);

    uint16_t imgW = 0, imgH = 0;
    std::vector<uint8_t> bgra;
    client_.withCanvas([&](const CanvasEngine& e) {
        imgW = e.width();
        imgH = e.height();
        e.compositeToBGRA(bgra, true);
    });

    if (imgW > 0 && imgH > 0 && !bgra.empty()) {
        BITMAPINFO bmi{};
        bmi.bmiHeader.biSize        = sizeof(BITMAPINFOHEADER);
        bmi.bmiHeader.biWidth       = imgW;
        bmi.bmiHeader.biHeight      = -static_cast<LONG>(imgH);
        bmi.bmiHeader.biPlanes      = 1;
        bmi.bmiHeader.biBitCount    = 32;
        bmi.bmiHeader.biCompression = BI_RGB;
        SetStretchBltMode(hdc, HALFTONE);
        StretchDIBits(hdc, cr.left, cr.top, cw, ch, 0, 0, imgW, imgH,
                      bgra.data(), &bmi, DIB_RGB_COLORS, SRCCOPY);

        // Draw real-time remote peer cursors & nickname pills over the Peer-2 preview canvas
        if (showPeerCursors_) {
            const uint8_t myUid = client_.localUserId();
            const uint64_t nowTick = GetTickCount64();
            auto peers = client_.getPeerList();
            SetBkMode(hdc, TRANSPARENT);
            HFONT oldF = static_cast<HFONT>(SelectObject(hdc, fontSmall_));
            for (const auto& p : peers) {
                if (p.userId == myUid || p.lastCursorTick == 0) continue;
                if (nowTick > p.lastCursorTick && (nowTick - p.lastCursorTick) > 8000ULL) continue;
                float nx = std::clamp(p.cursorX / static_cast<float>(imgW), 0.0f, 1.0f);
                float ny = std::clamp(p.cursorY / static_cast<float>(imgH), 0.0f, 1.0f);
                int px = cr.left + static_cast<int>(std::lround(nx * cw));
                int py = cr.top  + static_cast<int>(std::lround(ny * ch));

                COLORREF peerCol = RGB((p.colorTag >> 16) & 0xFF,
                                       (p.colorTag >> 8)  & 0xFF,
                                       (p.colorTag)       & 0xFF);
                if (peerCol == RGB(255, 0, 255)) peerCol = RGB(254, 0, 254);

                // Crisp refined CSP-style cursor ring + nickname tag over Peer-2 preview canvas
                const uint64_t ageMs = (nowTick > p.lastCursorTick) ? (nowTick - p.lastCursorTick) : 0ULL;
                if (ageMs >= kCursorDwellHideMs) continue;
                HPEN outerPen = CreatePen(PS_SOLID, 2, peerCol);
                HPEN whitePen = CreatePen(PS_SOLID, 1, RGB(255, 255, 255));
                HBRUSH nullBr = static_cast<HBRUSH>(GetStockObject(NULL_BRUSH));
                HGDIOBJ oldBr = SelectObject(hdc, nullBr);
                HGDIOBJ oldPn = SelectObject(hdc, outerPen);
                int r = p.isDrawing ? 6 : 5;
                Ellipse(hdc, px - r, py - r, px + r, py + r);
                SelectObject(hdc, whitePen);
                Ellipse(hdc, px - (r + 1), py - (r + 1), px + (r + 1), py + (r + 1));
                SelectObject(hdc, oldPn);
                SelectObject(hdc, oldBr);
                DeleteObject(outerPen);
                DeleteObject(whitePen);

                std::wstring tag = truncateCursorNickname(
                    utf8ToWide(p.nickname.empty() ? ("画师" + std::to_string(p.userId)) : p.nickname), 8);
                SIZE tsz{};
                GetTextExtentPoint32W(hdc, tag.c_str(), static_cast<int>(tag.size()), &tsz);
                int dotD  = S(5);
                int pillW = S(6) + dotD + S(5) + tsz.cx + S(7);
                int pillH = std::max(S(19), static_cast<int>(tsz.cy) + S(5));
                int pillX = px + S(9);
                if (pillX + pillW > cr.right - 2) pillX = px - S(9) - pillW;
                pillX = std::clamp(pillX, static_cast<int>(cr.left) + 2, std::max<int>(cr.left + 2, cr.right - pillW - 2));
                int pillY = py + S(9);
                if (pillY + pillH > cr.bottom - 2) pillY = py - S(9) - pillH;
                pillY = std::clamp(pillY, static_cast<int>(cr.top) + 2, std::max<int>(cr.top + 2, cr.bottom - pillH - 2));
                RECT pillRc{pillX, pillY, pillX + pillW, pillY + pillH};
                drawRoundedBox(hdc, pillRc, S(5), theme_.card, theme_.cardBorder);
                HBRUSH dotBr = CreateSolidBrush(peerCol);
                HPEN dotPn = CreatePen(PS_SOLID, 1, peerCol);
                HGDIOBJ prevB = SelectObject(hdc, dotBr);
                HGDIOBJ prevP = SelectObject(hdc, dotPn);
                int dotY = pillY + (pillH - dotD) / 2;
                Ellipse(hdc, pillX + S(6), dotY, pillX + S(6) + dotD, dotY + dotD);
                SelectObject(hdc, prevB);
                SelectObject(hdc, prevP);
                DeleteObject(dotBr);
                DeleteObject(dotPn);
                RECT textRc{pillX + S(6) + dotD + S(5), pillY, pillX + pillW - S(5), pillY + pillH};
                SetTextColor(hdc, theme_.textPrimary);
                DrawTextW(hdc, tag.c_str(), -1, &textRc, DT_LEFT | DT_VCENTER | DT_SINGLELINE);
            }
            SelectObject(hdc, oldF);
        }
    }
}

LRESULT CALLBACK TeaDrawWindow::CursorOverlayWndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    if (msg == WM_NCHITTEST) return HTTRANSPARENT;
    if (msg == WM_ERASEBKGND) return 1;
    return DefWindowProcW(hwnd, msg, wp, lp);
}

void TeaDrawWindow::releaseCursorOverlaySurface() {
    if (overlayMemDC_) {
        if (overlayOldBmp_) {
            SelectObject(overlayMemDC_, overlayOldBmp_);
            overlayOldBmp_ = nullptr;
        }
        DeleteDC(overlayMemDC_);
        overlayMemDC_ = nullptr;
    }
    if (overlayDib_) {
        DeleteObject(overlayDib_);
        overlayDib_ = nullptr;
    }
    overlayDibBits_ = nullptr;
    overlayDibW_ = 0;
    overlayDibH_ = 0;
}

void TeaDrawWindow::ensureCursorOverlayCreated() {
    if (!compactMode_ || cursorOverlayHwnd_) return;
    if (!gdiplusToken_) {
        Gdiplus::GdiplusStartupInput gdiIn{};
        Gdiplus::GdiplusStartup(&gdiplusToken_, &gdiIn, nullptr);
    }
    static const wchar_t* kOverlayClass = L"CSPPaleteaCursorOverlayClass";
    WNDCLASSEXW wc{};
    wc.cbSize        = sizeof(wc);
    wc.lpfnWndProc   = CursorOverlayWndProc;
    wc.hInstance     = hInst_;
    wc.lpszClassName = kOverlayClass;
    RegisterClassExW(&wc);

    // Pure UpdateLayeredWindow per-pixel alpha overlay (DO NOT call SetLayeredWindowAttributes!)
    cursorOverlayHwnd_ = CreateWindowExW(
        WS_EX_LAYERED | WS_EX_TRANSPARENT | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE | WS_EX_TOPMOST,
        kOverlayClass, L"",
        WS_POPUP,
        0, 0, 100, 100,
        nullptr, nullptr, hInst_, this);
    if (cursorOverlayHwnd_) {
        ShowWindow(cursorOverlayHwnd_, SW_HIDE);
    }
}

bool TeaDrawWindow::isCspForegroundForOverlay() const {
    HWND cspWnd = cspOwnerHwnd_;
    if (!cspWnd || !IsWindow(cspWnd)) cspWnd = CspNativeBridge::instance().getNativeMainWindow();
    if (!cspWnd || !IsWindow(cspWnd)) cspWnd = CspProcessBridge::instance().cspMainWindow();
    if (!cspWnd || !IsWindow(cspWnd) || IsIconic(cspWnd) || !IsWindowVisible(cspWnd)) return false;

    HWND fg = GetForegroundWindow();
    if (fg) {
        DWORD fgPid = 0, cspPid = 0;
        GetWindowThreadProcessId(fg, &fgPid);
        GetWindowThreadProcessId(cspWnd, &cspPid);
        if (fgPid != cspPid) return false;
    }

    // Do not show or broadcast cursors while the user is viewing an unrelated CSP document tab
    if (boundDocRootPtr_ != 0) {
        const uintptr_t curDoc = CspNativeBridge::instance().getCurrentDocumentRootPtr();
        if (curDoc != 0 && curDoc != boundDocRootPtr_) return false;
    }
    return true;
}

void TeaDrawWindow::requestViewportTransformRefresh() {
    if (!compactMode_ || !client_.isConnected()) return;
    if (!CspDirectRasterBridge::instance().isViewportBridgeReady()) return;
    // Plan A: Zero CSP main-thread contention while actively holding pen/mouse down drawing a stroke!
    // (Allow refresh during Space+Drag or Middle-Button panning so peer cursor stays locked to canvas.)
    const bool lbtnDown = ((GetAsyncKeyState(VK_LBUTTON) & 0x8000) != 0);
    if (lbtnDown) {
        const bool panning = ((GetAsyncKeyState(VK_SPACE) & 0x8000) != 0) ||
                             ((GetAsyncKeyState(VK_MBUTTON) & 0x8000) != 0);
        if (!panning) {
            CspViewportTransform cachedVp{};
            if (CspDirectRasterBridge::instance().getLatestViewportTransform(cachedVp) && cachedVp.valid) {
                return;
            }
        }
    }
    const uint64_t nowTick = GetTickCount64();
    if (nowTick - lastViewportRefreshTick_ < 50ULL) return;
    if (viewportRefreshInFlight_.exchange(true, std::memory_order_acq_rel)) return;
    lastViewportRefreshTick_ = nowTick;

    HWND cspWnd = cspOwnerHwnd_;
    if (!cspWnd || !IsWindow(cspWnd)) cspWnd = CspNativeBridge::instance().getNativeMainWindow();
    if (!cspWnd || !IsWindow(cspWnd)) cspWnd = CspProcessBridge::instance().cspMainWindow();

    const bool posted = CspProcessBridge::instance().runOnCspMainThread([this, cspWnd]() {
        CspDirectRasterBridge::instance().refreshViewportTransformOnMainThread(cspWnd);
        viewportRefreshInFlight_.store(false, std::memory_order_release);
    });
    if (!posted) {
        viewportRefreshInFlight_.store(false, std::memory_order_release);
    }
}

bool TeaDrawWindow::getCspEstimatedCanvasScreenRect(RECT& outRect) const {
    if (!isCspForegroundForOverlay()) return false;
    HWND cspWnd = cspOwnerHwnd_;
    if (!cspWnd || !IsWindow(cspWnd)) cspWnd = CspNativeBridge::instance().getNativeMainWindow();
    if (!cspWnd || !IsWindow(cspWnd)) cspWnd = CspProcessBridge::instance().cspMainWindow();
    if (!cspWnd || !IsWindow(cspWnd)) return false;

    RECT cli{};
    if (!GetClientRect(cspWnd, &cli)) return false;
    POINT tl{cli.left, cli.top};
    POINT br{cli.right, cli.bottom};
    ClientToScreen(cspWnd, &tl);
    ClientToScreen(cspWnd, &br);

    // Estimate CSP central viewport inset (excludes top menus/tabs, left toolbars, right panels, bottom status bar)
    int vpL = tl.x + 96;
    int vpT = tl.y + 104;
    int vpR = br.x - 320;
    int vpB = br.y - 36;
    if (vpR - vpL < 200 || vpB - vpT < 160) {
        vpL = tl.x + 24; vpT = tl.y + 64;
        vpR = br.x - 24; vpB = br.y - 24;
    }
    if (vpR <= vpL || vpB <= vpT) return false;

    const float cw = static_cast<float>(std::max<uint16_t>(1, client_.canvasWidth()));
    const float ch = static_cast<float>(std::max<uint16_t>(1, client_.canvasHeight()));
    const float availW = static_cast<float>(vpR - vpL);
    const float availH = static_cast<float>(vpB - vpT);
    const float scale = std::min(availW / cw, availH / ch);
    const int drawW = std::max(100, static_cast<int>(std::lround(cw * scale)));
    const int drawH = std::max(100, static_cast<int>(std::lround(ch * scale)));

    outRect.left   = vpL + (static_cast<int>(availW) - drawW) / 2;
    outRect.top    = vpT + (static_cast<int>(availH) - drawH) / 2;
    outRect.right  = outRect.left + drawW;
    outRect.bottom = outRect.top  + drawH;
    return true;
}

void TeaDrawWindow::setCursorAnimTimer(bool active) {
    if (!hwnd_ || !IsWindow(hwnd_)) {
        cursorAnimTimerActive_ = false;
        return;
    }
    if (active) {
        if (!cursorAnimTimerActive_) {
            SetTimer(hwnd_, kTimerCursorAnimId, 33, nullptr); // 30fps smooth cursor animation (low DWM overhead)
            cursorAnimTimerActive_ = true;
        }
    } else if (cursorAnimTimerActive_) {
        KillTimer(hwnd_, kTimerCursorAnimId);
        cursorAnimTimerActive_ = false;
    }
}

void TeaDrawWindow::renderCursorOverlayLayered(const RECT& overlayRc, const CspViewportTransform* exactVp) {
    const int vpW = overlayRc.right - overlayRc.left;
    const int vpH = overlayRc.bottom - overlayRc.top;
    if (vpW <= 0 || vpH <= 0 || !cursorOverlayHwnd_ || !IsWindow(cursorOverlayHwnd_)) return;

    if (!client_.isConnected() || !showPeerCursors_ || !gdiplusToken_) {
        if (IsWindowVisible(cursorOverlayHwnd_)) ShowWindow(cursorOverlayHwnd_, SW_HIDE);
        return;
    }

    const float dpi = static_cast<float>(dpi_) / 96.0f;
    const uint16_t imgW = std::max<uint16_t>(1, client_.canvasWidth());
    const uint16_t imgH = std::max<uint16_t>(1, client_.canvasHeight());
    const uint8_t myUid = client_.localUserId();
    const uint64_t nowTick = GetTickCount64();
    auto peers = client_.getPeerList();

    POINT localPt{};
    const bool hasLocalPt = (GetCursorPos(&localPt) != FALSE);

    Gdiplus::FontFamily fontFam(L"Microsoft YaHei UI");
    const bool famOk = (fontFam.GetLastStatus() == Gdiplus::Ok);
    Gdiplus::FontFamily fallbackFam(L"Segoe UI");
    const Gdiplus::FontFamily& useFam = famOk ? fontFam : fallbackFam;
    Gdiplus::Font tagFont(&useFam, 11.2f * dpi, Gdiplus::FontStyleRegular, Gdiplus::UnitPixel);
    Gdiplus::StringFormat fmt(Gdiplus::StringFormat::GenericTypographic());
    fmt.SetFormatFlags(fmt.GetFormatFlags() | Gdiplus::StringFormatFlagsNoWrap | Gdiplus::StringFormatFlagsMeasureTrailingSpaces);

    struct PreparedPeerCursor {
        float fx = 0.0f, fy = 0.0f;
        float r  = 0.0f;
        float tx = 0.0f, ty = 0.0f, tagW = 0.0f, tagH = 0.0f;
        float textH = 0.0f;
        float ringAlpha = 0.0f, tagAlpha = 0.0f;
        BYTE  pr = 0, pg = 0, pb = 0;
        bool  isDrawing = false;
        std::wstring tag;
    };

    std::vector<PreparedPeerCursor> drawList;
    drawList.reserve(peers.size());
    std::unordered_set<uint8_t> aliveSmoothIds;

    const float dotD   = 5.2f * dpi;
    const float padL   = 6.0f * dpi;
    const float gap    = 4.8f * dpi;
    const float padR   = 7.0f * dpi;
    const float corner = 4.5f * dpi;
    const float off    = 9.5f * dpi;
    const float aaPad  = std::ceil(4.0f * dpi);

    float unionMinX = static_cast<float>(vpW);
    float unionMinY = static_cast<float>(vpH);
    float unionMaxX = 0.0f;
    float unionMaxY = 0.0f;

    HDC screenDC = GetDC(nullptr);
    if (!screenDC) return;

    // Pass 1: Smooth peer positions in canvas space, measure tags, and compute tight union bounding box
    {
        Gdiplus::Graphics measureG(screenDC);
        measureG.SetTextRenderingHint(Gdiplus::TextRenderingHintAntiAliasGridFit);

        for (const auto& p : peers) {
            if (p.userId == myUid || p.lastCursorTick == 0) continue;
            const uint64_t ageMs = (nowTick > p.lastCursorTick) ? (nowTick - p.lastCursorTick) : 0ULL;
            const float dwellAlpha = computeCursorDwellAlpha(ageMs);
            if (dwellAlpha <= 0.01f) continue;

            aliveSmoothIds.insert(p.userId);
            auto& sm = smoothedCursors_[p.userId];
            if (!sm.initialized) {
                sm.dispX = p.cursorX;
                sm.dispY = p.cursorY;
                sm.lastFrameTick = nowTick;
                sm.initialized = true;
            } else {
                const float dtSec = (nowTick > sm.lastFrameTick)
                    ? static_cast<float>(nowTick - sm.lastFrameTick) * 0.001f
                    : 0.016f;
                stepCursorExponentialSmooth(sm.dispX, sm.dispY, p.cursorX, p.cursorY, dtSec);
                sm.lastFrameTick = nowTick;
            }

            float fx = 0.0f, fy = 0.0f;
            if (exactVp && exactVp->valid) {
                double vx = 0.0, vy = 0.0;
                if (!exactVp->canvasToViewportLocal(static_cast<double>(sm.dispX),
                                                    static_cast<double>(sm.dispY), vx, vy)) {
                    continue;
                }
                if (vx < -16.0 || vy < -16.0 ||
                    vx > static_cast<double>(vpW) + 16.0 || vy > static_cast<double>(vpH) + 16.0) {
                    continue;
                }
                fx = static_cast<float>(vx);
                fy = static_cast<float>(vy);
            } else {
                float nx = std::clamp(sm.dispX / static_cast<float>(imgW), 0.0f, 1.0f);
                float ny = std::clamp(sm.dispY / static_cast<float>(imgH), 0.0f, 1.0f);
                fx = nx * static_cast<float>(vpW);
                fy = ny * static_cast<float>(vpH);
            }

            // Proximity auto-dodge: smoothly ghost out teammate's label when your own pen approaches!
            float tagProx  = 1.0f;
            float ringProx = 1.0f;
            if (hasLocalPt) {
                const float screenPx = static_cast<float>(overlayRc.left) + fx;
                const float screenPy = static_cast<float>(overlayRc.top)  + fy;
                const float dist = std::hypot(static_cast<float>(localPt.x) - screenPx,
                                              static_cast<float>(localPt.y) - screenPy);
                tagProx  = 0.18f + 0.82f * smoothstepRange(dist, 30.0f * dpi, 92.0f * dpi);
                ringProx = 0.45f + 0.55f * smoothstepRange(dist, 24.0f * dpi, 76.0f * dpi);
            }

            PreparedPeerCursor item{};
            item.fx        = fx;
            item.fy        = fy;
            item.r         = (p.isDrawing ? 5.6f : 4.8f) * dpi;
            item.ringAlpha = std::clamp(dwellAlpha * ringProx * 0.94f, 0.0f, 1.0f);
            item.tagAlpha  = std::clamp(dwellAlpha * tagProx * (p.isDrawing ? 0.72f : 0.90f), 0.0f, 1.0f);
            item.pr        = static_cast<BYTE>((p.colorTag >> 16) & 0xFF);
            item.pg        = static_cast<BYTE>((p.colorTag >> 8)  & 0xFF);
            item.pb        = static_cast<BYTE>((p.colorTag)       & 0xFF);
            item.isDrawing = p.isDrawing;

            std::wstring rawName = utf8ToWide(p.nickname.empty() ? ("画师" + std::to_string(p.userId)) : p.nickname);
            item.tag = truncateCursorNickname(rawName, 8);

            Gdiplus::RectF textBox{};
            measureG.MeasureString(item.tag.c_str(), static_cast<INT>(item.tag.size()),
                                   &tagFont, Gdiplus::PointF(0.0f, 0.0f), &fmt, &textBox);
            item.textH = textBox.Height;
            item.tagH  = std::max(18.5f * dpi, textBox.Height + 5.0f * dpi);
            item.tagW  = padL + dotD + gap + textBox.Width + padR;

            // Smart edge-flipping so tag never clips or jumps onto the pen tip
            float tx = fx + off;
            if (tx + item.tagW > static_cast<float>(vpW) - 4.0f) tx = fx - off - item.tagW;
            tx = std::clamp(tx, 4.0f, std::max(4.0f, static_cast<float>(vpW) - item.tagW - 4.0f));

            float ty = fy + off;
            if (ty + item.tagH > static_cast<float>(vpH) - 4.0f) ty = fy - off - item.tagH;
            ty = std::clamp(ty, 4.0f, std::max(4.0f, static_cast<float>(vpH) - item.tagH - 4.0f));

            item.tx = tx;
            item.ty = ty;

            const float pMinX = std::min(fx - item.r - aaPad, tx - aaPad);
            const float pMinY = std::min(fy - item.r - aaPad, ty - aaPad);
            const float pMaxX = std::max(fx + item.r + aaPad, tx + item.tagW + aaPad);
            const float pMaxY = std::max(fy + item.r + aaPad, ty + item.tagH + 2.0f * dpi + aaPad);
            unionMinX = std::min(unionMinX, pMinX);
            unionMinY = std::min(unionMinY, pMinY);
            unionMaxX = std::max(unionMaxX, pMaxX);
            unionMaxY = std::max(unionMaxY, pMaxY);

            drawList.push_back(std::move(item));
        }
    }

    // Prune faded-out or disconnected peers so future reappearances snap cleanly without flying across canvas
    for (auto it = smoothedCursors_.begin(); it != smoothedCursors_.end(); ) {
        if (aliveSmoothIds.find(it->first) == aliveSmoothIds.end()) it = smoothedCursors_.erase(it);
        else ++it;
    }

    if (drawList.empty()) {
        ReleaseDC(nullptr, screenDC);
        if (IsWindowVisible(cursorOverlayHwnd_)) ShowWindow(cursorOverlayHwnd_, SW_HIDE);
        return;
    }

    // Clamp tight union rect strictly inside CSP's canvas viewport (zero bleed over toolbars/rulers!)
    const int localL = std::max(0, static_cast<int>(std::floor(unionMinX)));
    const int localT = std::max(0, static_cast<int>(std::floor(unionMinY)));
    const int localR = std::min(vpW, static_cast<int>(std::ceil(unionMaxX)));
    const int localB = std::min(vpH, static_cast<int>(std::ceil(unionMaxY)));
    const int tightW = localR - localL;
    const int tightH = localB - localT;
    if (tightW <= 0 || tightH <= 0) {
        ReleaseDC(nullptr, screenDC);
        if (IsWindowVisible(cursorOverlayHwnd_)) ShowWindow(cursorOverlayHwnd_, SW_HIDE);
        return;
    }

    // Grow reusable 32-bit top-down Premultiplied BGRA DIB capacity in 128px blocks (typically stays 256x128!)
    auto roundCap = [](int need, int minCap) {
        const int v = std::max(need, minCap);
        return ((v + 127) / 128) * 128;
    };
    const int needCapW = std::max(overlayDibW_, roundCap(tightW, 256));
    const int needCapH = std::max(overlayDibH_, roundCap(tightH, 128));
    if (!overlayMemDC_ || !overlayDib_ || !overlayDibBits_ ||
        overlayDibW_ < tightW || overlayDibH_ < tightH) {
        releaseCursorOverlaySurface();
        overlayMemDC_ = CreateCompatibleDC(screenDC);
        BITMAPINFO bmi{};
        bmi.bmiHeader.biSize        = sizeof(BITMAPINFOHEADER);
        bmi.bmiHeader.biWidth       = needCapW;
        bmi.bmiHeader.biHeight      = -needCapH; // top-down
        bmi.bmiHeader.biPlanes      = 1;
        bmi.bmiHeader.biBitCount    = 32;
        bmi.bmiHeader.biCompression = BI_RGB;
        overlayDib_ = CreateDIBSection(screenDC, &bmi, DIB_RGB_COLORS, &overlayDibBits_, nullptr, 0);
        if (!overlayMemDC_ || !overlayDib_ || !overlayDibBits_) {
            releaseCursorOverlaySurface();
            ReleaseDC(nullptr, screenDC);
            return;
        }
        overlayOldBmp_ = SelectObject(overlayMemDC_, overlayDib_);
        overlayDibW_ = needCapW;
        overlayDibH_ = needCapH;
    }

    // Clear ONLY the exact tightW x tightH top-left pixels (~25KB for 1 peer instead of 7.6MB!)
    const size_t rowStrideBytes = static_cast<size_t>(overlayDibW_) * 4ULL;
    const size_t clearRowBytes  = static_cast<size_t>(tightW) * 4ULL;
    BYTE* baseBits = static_cast<BYTE*>(overlayDibBits_);
    for (int row = 0; row < tightH; ++row) {
        std::memset(baseBits + static_cast<size_t>(row) * rowStrideBytes, 0, clearRowBytes);
    }

    // Pass 2: Anti-aliased GDI+ render into the tight sub-rect (stride = overlayDibW_ * 4 matches Win32 DIB!)
    {
        Gdiplus::Bitmap surface(tightW, tightH, overlayDibW_ * 4, PixelFormat32bppPARGB, baseBits);
        Gdiplus::Graphics g(&surface);
        g.SetSmoothingMode(Gdiplus::SmoothingModeAntiAlias);
        g.SetPixelOffsetMode(Gdiplus::PixelOffsetModeHighQuality);
        g.SetTextRenderingHint(Gdiplus::TextRenderingHintAntiAliasGridFit);

        // CSP-native studio palette synced directly to CSP's live dark/light theme
        const COLORREF baseCard = theme_.card;
        const BYTE bgR = clampByte(static_cast<int>(GetRValue(baseCard)) + (theme_.isDark ? -12 : 8));
        const BYTE bgG = clampByte(static_cast<int>(GetGValue(baseCard)) + (theme_.isDark ? -12 : 8));
        const BYTE bgB = clampByte(static_cast<int>(GetBValue(baseCard)) + (theme_.isDark ? -12 : 8));
        const BYTE txtR = GetRValue(theme_.textPrimary);
        const BYTE txtG = GetGValue(theme_.textPrimary);
        const BYTE txtB = GetBValue(theme_.textPrimary);
        const BYTE bdBaseR = GetRValue(theme_.cardBorder);
        const BYTE bdBaseG = GetGValue(theme_.cardBorder);
        const BYTE bdBaseB = GetBValue(theme_.cardBorder);

        for (const auto& item : drawList) {
            const float fx = item.fx - static_cast<float>(localL);
            const float fy = item.fy - static_cast<float>(localT);
            const float tx = item.tx - static_cast<float>(localL);
            const float ty = item.ty - static_cast<float>(localT);

            // 1. Delicate anti-aliased cursor ring (legible on both white paper & black lineart)
            {
                Gdiplus::Pen darkRimPen(Gdiplus::Color(clampByte(static_cast<int>(64.0f * item.ringAlpha)), 0, 0, 0), 2.8f * dpi);
                Gdiplus::Pen whiteHaloPen(Gdiplus::Color(clampByte(static_cast<int>(224.0f * item.ringAlpha)), 255, 255, 255), 2.1f * dpi);
                Gdiplus::Pen peerRingPen(Gdiplus::Color(clampByte(static_cast<int>(245.0f * item.ringAlpha)), item.pr, item.pg, item.pb), 1.55f * dpi);
                g.DrawEllipse(&darkRimPen,   fx - item.r, fy - item.r, item.r * 2.0f, item.r * 2.0f);
                g.DrawEllipse(&whiteHaloPen, fx - item.r, fy - item.r, item.r * 2.0f, item.r * 2.0f);
                g.DrawEllipse(&peerRingPen,  fx - item.r, fy - item.r, item.r * 2.0f, item.r * 2.0f);

                if (item.isDrawing) {
                    const float dotR = 1.6f * dpi;
                    Gdiplus::SolidBrush tipBr(Gdiplus::Color(clampByte(static_cast<int>(240.0f * item.ringAlpha)), item.pr, item.pg, item.pb));
                    g.FillEllipse(&tipBr, fx - dotR, fy - dotR, dotR * 2.0f, dotR * 2.0f);
                }
            }

            // 2. Soft 1.2px float shadow
            {
                Gdiplus::GraphicsPath shadowPath;
                addRoundedRectPath(shadowPath, tx, ty + 1.2f * dpi, item.tagW, item.tagH, corner);
                const BYTE shA = clampByte(static_cast<int>((theme_.isDark ? 72.0f : 38.0f) * item.tagAlpha));
                Gdiplus::SolidBrush shBr(Gdiplus::Color(shA, 0, 0, 0));
                g.FillPath(&shBr, &shadowPath);
            }

            // 3. Frosted CSP-theme capsule fill + subtly tinted 1px studio hairline border
            {
                Gdiplus::GraphicsPath tagPath;
                addRoundedRectPath(tagPath, tx, ty, item.tagW, item.tagH, corner);
                const BYTE fillA = clampByte(static_cast<int>((theme_.isDark ? 210.0f : 224.0f) * item.tagAlpha));
                Gdiplus::SolidBrush fillBr(Gdiplus::Color(fillA, bgR, bgG, bgB));
                g.FillPath(&fillBr, &tagPath);

                const BYTE bdR = blendChannel(bdBaseR, item.pr, 0.32f);
                const BYTE bdG = blendChannel(bdBaseG, item.pg, 0.32f);
                const BYTE bdB = blendChannel(bdBaseB, item.pb, 0.32f);
                const BYTE bdA = clampByte(static_cast<int>(225.0f * item.tagAlpha));
                Gdiplus::Pen bdPen(Gdiplus::Color(bdA, bdR, bdG, bdB), 1.0f);
                g.DrawPath(&bdPen, &tagPath);
            }

            // 4. Clean vector peer-color accent dot on left (soft glow halo while actively drawing)
            {
                const float dotCx = tx + padL + dotD * 0.5f;
                const float dotCy = ty + item.tagH * 0.5f;
                if (item.isDrawing) {
                    const float glowR = dotD * 0.5f + 1.8f * dpi;
                    Gdiplus::SolidBrush glowBr(Gdiplus::Color(clampByte(static_cast<int>(78.0f * item.tagAlpha)), item.pr, item.pg, item.pb));
                    g.FillEllipse(&glowBr, dotCx - glowR, dotCy - glowR, glowR * 2.0f, glowR * 2.0f);
                }
                Gdiplus::SolidBrush dotBr(Gdiplus::Color(clampByte(static_cast<int>(248.0f * item.tagAlpha)), item.pr, item.pg, item.pb));
                g.FillEllipse(&dotBr, dotCx - dotD * 0.5f, dotCy - dotD * 0.5f, dotD, dotD);
            }

            // 5. Crisp anti-aliased CSP theme text
            {
                const float textX = tx + padL + dotD + gap;
                const float textY = ty + (item.tagH - item.textH) * 0.5f - 0.5f;
                Gdiplus::SolidBrush txtBr(Gdiplus::Color(clampByte(static_cast<int>(248.0f * item.tagAlpha)), txtR, txtG, txtB));
                g.DrawString(item.tag.c_str(), static_cast<INT>(item.tag.size()), &tagFont, Gdiplus::PointF(textX, textY), &fmt, &txtBr);
            }
        }
    }

    POINT dstPt{ overlayRc.left + localL, overlayRc.top + localT };
    SIZE  wndSz{ tightW, tightH };
    POINT srcPt{ 0, 0 };
    BLENDFUNCTION bf{};
    bf.BlendOp             = AC_SRC_OVER;
    bf.BlendFlags          = 0;
    bf.SourceConstantAlpha = 255;
    bf.AlphaFormat         = AC_SRC_ALPHA;
    UpdateLayeredWindow(cursorOverlayHwnd_, screenDC, &dstPt, &wndSz, overlayMemDC_, &srcPt, 0, &bf, ULW_ALPHA);
    ReleaseDC(nullptr, screenDC);

    const bool wasVisible = (IsWindowVisible(cursorOverlayHwnd_) != FALSE);
    if (!wasVisible) {
        ShowWindow(cursorOverlayHwnd_, SW_SHOWNOACTIVATE);
    }
    if (!wasVisible || ((nowTick - lastOverlayRaiseTick_) >= 500ULL &&
                        (GetAsyncKeyState(VK_LBUTTON) & 0x8000) == 0)) {
        lastOverlayRaiseTick_ = nowTick;
        SetWindowPos(cursorOverlayHwnd_, HWND_TOPMOST, 0, 0, 0, 0,
                     SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_NOREDRAW);
    }
}

void TeaDrawWindow::updateCursorOverlay() {
    if (!compactMode_ || !cursorOverlayHwnd_ || !IsWindow(cursorOverlayHwnd_)) return;
    if (!client_.isConnected() || !showPeerCursors_ || hiddenByTab_) {
        setCursorAnimTimer(false);
        if (IsWindowVisible(cursorOverlayHwnd_)) ShowWindow(cursorOverlayHwnd_, SW_HIDE);
        return;
    }

    // Check if any remote peer is active or smoothly fading out (< 2.8s since last cursor update)
    bool hasActiveRemote = false;
    const uint8_t myUid = client_.localUserId();
    const uint64_t nowTick = GetTickCount64();
    for (const auto& p : client_.getPeerList()) {
        if (p.userId != myUid && p.lastCursorTick > 0 &&
            (nowTick <= p.lastCursorTick || (nowTick - p.lastCursorTick) < kCursorDwellHideMs)) {
            hasActiveRemote = true;
            break;
        }
    }

    RECT overlayRc{};
    bool hasOverlayRect = false;
    CspViewportTransform vp{};
    bool hasExactVp = false;
    if (hasActiveRemote && isCspForegroundForOverlay()) {
        if (CspDirectRasterBridge::instance().getLatestViewportTransform(vp) &&
            vp.valid &&
            (nowTick <= vp.updatedTick || (nowTick - vp.updatedTick) <= 2500ULL) &&
            vp.viewScreenRect.right > vp.viewScreenRect.left &&
            vp.viewScreenRect.bottom > vp.viewScreenRect.top) {
            overlayRc = vp.viewScreenRect;
            hasOverlayRect = true;
            hasExactVp = true;
        } else if (getCspEstimatedCanvasScreenRect(overlayRc)) {
            hasOverlayRect = true;
        }
    }

    if (!hasActiveRemote || !hasOverlayRect) {
        setCursorAnimTimer(false);
        if (!hasActiveRemote) smoothedCursors_.clear();
        if (IsWindowVisible(cursorOverlayHwnd_)) ShowWindow(cursorOverlayHwnd_, SW_HIDE);
        return;
    }

    setCursorAnimTimer(true);
    renderCursorOverlayLayered(overlayRc, hasExactVp ? &vp : nullptr);
}

void TeaDrawWindow::sendLocalCspCursorIfMoved() {
    if (!compactMode_ || !client_.isConnected()) return;

    const uint64_t nowTick = GetTickCount64();
    const SHORT lbtnRaw    = GetAsyncKeyState(VK_LBUTTON);
    const bool drawing     = ((lbtnRaw & 0x8000) != 0);
    const bool clickedSinceLast = ((lbtnRaw & 0x0001) != 0);
    if ((drawing || clickedSinceLast) && isCspForegroundForOverlay()) {
        HWND fg = GetForegroundWindow();
        if (fg != hwnd_ && (!hwnd_ || !IsChild(hwnd_, fg))) {
            CspProcessBridge::instance().recordDirectCanvasEdit();
            if (!drawing && clickedSinceLast && directRasterMode_ && !wasPenDownOnCanvas_) {
                // Quick tap (<33ms) or Transform/Liquify dialog click inside CSP:
                // clear undo-protection immediately and trigger a prompt full sweep!
                needFullSweepAfterStroke_ = true;
                fullSweepDueTick_         = nowTick + 120ULL;
            }
        }
    }

    // Direction A: Instant pen-up edge trigger (0~33ms response, zero contention while drawing!)
    if (!drawing && wasPenDownOnCanvas_) {
        wasPenDownOnCanvas_ = false;
        wasLButtonDownForDefer_ = false;
        CspProcessBridge::instance().recordDirectCanvasEdit();
        if (directRasterMode_) {
            needFullSweepAfterStroke_ = true;
            fullSweepDueTick_         = nowTick + 180ULL;
            pollActiveNativeLayerDirect(true);
            retryFailedRemoteWritesDirect();
        }
    } else if (!drawing && wasLButtonDownForDefer_) {
        wasLButtonDownForDefer_ = false;
        if (directRasterMode_) {
            retryFailedRemoteWritesDirect();
        }
    }
    if (drawing) {
        wasLButtonDownForDefer_ = true;
    }

    if (!isCspForegroundForOverlay()) return;
    if (nowTick - lastCursorSendTick_ < kCursorSendIntervalMs) return;

    POINT pt{};
    if (!GetCursorPos(&pt)) return;
    const bool moved   = (std::abs(pt.x - lastLocalCursorSx_) >= 2 || std::abs(pt.y - lastLocalCursorSy_) >= 2);
    const bool stateChanged = (drawing != lastLocalCursorDrawing_);
    // Never send stationary heartbeat packets so remote smooth fade-out stays cleanly hidden while idle!
    if (!moved && !stateChanged && !drawing) {
        return;
    }
    requestViewportTransformRefresh();

    const float cw = static_cast<float>(std::max<uint16_t>(1, client_.canvasWidth()));
    const float ch = static_cast<float>(std::max<uint16_t>(1, client_.canvasHeight()));
    float cx = 0.0f, cy = 0.0f;

    CspViewportTransform vp{};
    const bool hasExactVp =
        CspDirectRasterBridge::instance().getLatestViewportTransform(vp) &&
        vp.valid &&
        (nowTick <= vp.updatedTick || (nowTick - vp.updatedTick) <= 2500ULL);
    if (hasExactVp) {
        if (!PtInRect(&vp.viewScreenRect, pt)) return;
        double dcx = 0.0, dcy = 0.0;
        if (!vp.screenToCanvas(static_cast<double>(pt.x), static_cast<double>(pt.y), dcx, dcy)) return;
        if (dcx < -64.0 || dcy < -64.0 || dcx > static_cast<double>(cw) + 64.0 || dcy > static_cast<double>(ch) + 64.0) {
            return;
        }
        cx = std::clamp(static_cast<float>(dcx), 0.0f, cw);
        cy = std::clamp(static_cast<float>(dcy), 0.0f, ch);
    } else {
        RECT canvasRc{};
        if (!getCspEstimatedCanvasScreenRect(canvasRc)) return;
        if (!PtInRect(&canvasRc, pt)) return;
        const int rw = std::max<int>(1, canvasRc.right - canvasRc.left);
        const int rh = std::max<int>(1, canvasRc.bottom - canvasRc.top);
        cx = (static_cast<float>(pt.x - canvasRc.left) / static_cast<float>(rw)) * cw;
        cy = (static_cast<float>(pt.y - canvasRc.top) / static_cast<float>(rh)) * ch;
    }

    if (drawing) {
        if (hasExactVp) {
            if (!wasPenDownOnCanvas_ || !strokeFastBboxValid_) {
                strokeMinCx_ = strokeMaxCx_ = cx;
                strokeMinCy_ = strokeMaxCy_ = cy;
                strokeFastBboxValid_ = true;
            } else {
                strokeMinCx_ = std::min(strokeMinCx_, cx);
                strokeMinCy_ = std::min(strokeMinCy_, cy);
                strokeMaxCx_ = std::max(strokeMaxCx_, cx);
                strokeMaxCy_ = std::max(strokeMaxCy_, cy);
            }
        } else {
            strokeFastBboxValid_ = false;
        }
        wasPenDownOnCanvas_ = true;
    }

    lastLocalCursorSx_      = pt.x;
    lastLocalCursorSy_      = pt.y;
    lastLocalCursorDrawing_ = drawing;
    lastCursorSendTick_     = nowTick;
    client_.sendCursorMove(activeLayerId_, cx, cy, drawing);
}

void TeaDrawWindow::onTogglePeerCursors() {
    showPeerCursors_ = !showPeerCursors_;
    if (btnToggleCursors_) {
        SetWindowTextW(btnToggleCursors_, showPeerCursors_ ? L"用户光标: 开" : L"用户光标: 关");
    }
    updateCursorOverlay();
    toastText_.clear();
    InvalidateRect(hwnd_, nullptr, FALSE);
}

void TeaDrawWindow::onToggleCollapseMini() {
    collapsedMini_ = !collapsedMini_;
    updateControlVisibility();
}

void TeaDrawWindow::onHidePanel() {
    if (!hwnd_ || !IsWindow(hwnd_)) return;
    if (compactMode_ && (client_.isConnected() || reconnecting_)) {
        // Hide panel ONLY — keep room, auto-reconnect, layer sync & peer cursors 100% alive in background!
        hiddenByUser_ = true;
        ShowWindow(hwnd_, SW_HIDE);
    } else {
        DestroyWindow(hwnd_);
    }
}

void TeaDrawWindow::syncNativeCspLayers() {
    // In 60fps Live Render Layer mode, CSP composites all of the user's native layers
    // underneath our top collab layer automatically. Polling listRootLayers() + creating
    // empty native layers on every join would pollute the room & hurt CSP frame pacing.
    if (CspLiveRenderLayer::instance().hasActiveCollabLayer()) return;

    auto& native = CspNativeBridge::instance();
    if (!compactMode_ || !native.isReady() || !client_.isConnected()) return;

    auto nativeLayers = native.listRootLayers();
    auto roomLayers   = client_.getLayerList();

    if (!initialNativeLayersSynced_) {
        initialNativeLayersSynced_ = true;
        for (size_t i = 0; i < nativeLayers.size(); ++i) {
            knownNativeLayerPtrs_.insert(nativeLayers[i].ptr);
            if (i < roomLayers.size()) {
                nativePtrToRoomId_[nativeLayers[i].ptr] = roomLayers[i].layerId;
            }
        }
        for (const auto& rl : roomLayers) {
            syncedRoomLayerIds_.insert(rl.layerId);
        }
        return;
    }

    // 1. New native layer created in CSP -> broadcast to room!
    for (const auto& nl : nativeLayers) {
        if (knownNativeLayerPtrs_.find(nl.ptr) == knownNativeLayerPtrs_.end()) {
            knownNativeLayerPtrs_.insert(nl.ptr);
            if (pendingRemoteLayersToCreateInCsp_ > 0) {
                --pendingRemoteLayersToCreateInCsp_;
            } else {
                client_.sendCreateLayer(nl.nameUtf8, true);
            }
        }
    }

    // 2. New layer created by remote teammate -> create real native layer in CSP Layer Palette!
    uint8_t myUid = client_.localUserId();
    for (const auto& rl : roomLayers) {
        if (syncedRoomLayerIds_.find(rl.layerId) == syncedRoomLayerIds_.end()) {
            syncedRoomLayerIds_.insert(rl.layerId);
            if (rl.ownerUserId != myUid) {
                ++pendingRemoteLayersToCreateInCsp_;
                CspProcessBridge::instance().runOnCspMainThread([roomLayerId = rl.layerId]() {
                    auto& native = CspNativeBridge::instance();
                    auto& direct = CspDirectRasterBridge::instance();
                    auto doCreate = [&]() {
                        NativeCspLayerInfo previous{};
                        native.getCurrentLayer(previous);
                        native.createNativeLayer();
                        restoreNativeLayerSelection(native, previous, roomLayerId);
                    };
                    if (direct.isReady()) {
                        direct.runWithoutCspUndoOnMainThread(doCreate);
                    } else {
                        doCreate();
                    }
                });
            }
        }
    }
}

void TeaDrawWindow::refreshLayerList() {
    cachedLayers_ = client_.getLayerList();
    const uint8_t myUid = client_.localUserId();

    bool activeExists  = false;
    bool publishExists = false;
    uint32_t firstOwnLayerId    = 0;
    uint32_t firstRasterLayerId = 0;
    uint32_t newestOwnLayerId   = 0;
    for (const auto& m : cachedLayers_) {
        if (m.layerId == activeLayerId_) activeExists = true;
        if (!m.isFolder && firstRasterLayerId == 0) firstRasterLayerId = m.layerId;
        if (!m.isFolder && m.layerId == publishLayerId_) publishExists = true;
        if (!m.isFolder && myUid != 0 && m.ownerUserId == myUid) {
            if (firstOwnLayerId == 0) firstOwnLayerId = m.layerId;
            if (m.layerId > newestOwnLayerId) newestOwnLayerId = m.layerId;
        }
    }

    // Keep publishLayerId_ strictly bound to one of our OWN raster layers so CSP's live tile flush
    // NEVER accidentally overwrites a teammate's layer or targets a folder!
    if (!publishExists || publishLayerId_ == 0) {
        publishLayerId_ = (firstOwnLayerId != 0) ? firstOwnLayerId : firstRasterLayerId;
    }

    // Auto-select our newly created layer right after clicking "+ 新建层"
    if (selectNextCreatedLayer_ && newestOwnLayerId != 0 && newestOwnLayerId != activeLayerId_) {
        activeLayerId_ = newestOwnLayerId;
        publishLayerId_ = newestOwnLayerId;
        selectNextCreatedLayer_ = false;
    } else if (!activeExists || activeLayerId_ == 0) {
        if (firstOwnLayerId != 0) {
            activeLayerId_ = firstOwnLayerId;
        } else if (firstRasterLayerId != 0) {
            activeLayerId_ = firstRasterLayerId;
        } else if (!cachedLayers_.empty()) {
            activeLayerId_ = cachedLayers_.front().layerId;
        } else {
            activeLayerId_ = 0;
        }
    }

    if (listLayers_) {
        SendMessageW(listLayers_, LB_RESETCONTENT, 0, 0);
        int selIdx = -1;
        for (int i = static_cast<int>(cachedLayers_.size()) - 1; i >= 0; --i) {
            const auto& m = cachedLayers_[i];
            std::wstring visTag = m.visible ? L"[显] " : L"[隐] ";
            std::wstring grpTag = m.isFolder ? L"[组] " : (m.parentLayerId != 0 ? L"  └ " : L"");
            std::wstring label = visTag + grpTag + utf8ToWide(m.name);
            int idx = static_cast<int>(SendMessageW(listLayers_, LB_ADDSTRING, 0, reinterpret_cast<LPARAM>(label.c_str())));
            if (idx >= 0) {
                SendMessageW(listLayers_, LB_SETITEMDATA, idx, static_cast<LPARAM>(m.layerId));
                if (m.layerId == activeLayerId_) selIdx = idx;
            }
        }
        if (selIdx >= 0) SendMessageW(listLayers_, LB_SETCURSEL, selIdx, 0);
    }
    if (directRasterMode_) {
        syncDirectNativeLayers();
    } else {
        syncNativeCspLayers();
    }
    InvalidateRect(hwnd_, nullptr, FALSE);
}

void TeaDrawWindow::flushDeferredRemoteLayerDirect(uint32_t roomLayerId) {
    if (!directRasterMode_ || !client_.isConnected()) return;
    const uint16_t cw = client_.canvasWidth();
    const uint16_t ch = client_.canvasHeight();
    if (cw == 0 || ch == 0) return;

    uintptr_t nPtr = 0, nCtrl = 0;
    std::vector<uint8_t> layerCopy;
    client_.withCanvas([&](const CanvasEngine& engine) {
        if (const Layer* l = engine.findLayer(roomLayerId)) {
            layerCopy = l->rgba;
        }
    });
    if (layerCopy.size() != static_cast<size_t>(cw) * ch * 4) return;

    // Find tight non-transparent bbox so empty layers cost 0ms!
    int minX = cw, minY = ch, maxX = -1, maxY = -1;
    const uint32_t* p32 = reinterpret_cast<const uint32_t*>(layerCopy.data());
    for (int y = 0; y < ch; ++y) {
        for (int x = 0; x < cw; ++x) {
            if ((p32[static_cast<size_t>(y) * cw + x] >> 24) != 0) {
                if (x < minX) minX = x;
                if (y < minY) minY = y;
                if (x > maxX) maxX = x;
                if (y > maxY) maxY = y;
            }
        }
    }
    if (maxX < minX || maxY < minY) return;

    const int rx = minX, ry = minY, rw = maxX - minX + 1, rh = maxY - minY + 1;
    std::vector<uint8_t> rectBuf(static_cast<size_t>(rw) * rh * 4);
    for (int r = 0; r < rh; ++r) {
        std::memcpy(rectBuf.data() + static_cast<size_t>(r) * rw * 4,
                    layerCopy.data() + (static_cast<size_t>(ry + r) * cw + rx) * 4,
                    static_cast<size_t>(rw) * 4);
    }

    const uint64_t sessionGen = directSessionGen_.load(std::memory_order_acquire);
    {
        std::lock_guard<std::mutex> lk(directSyncMutex_);
        auto it = roomToDirect_.find(roomLayerId);
        if (it == roomToDirect_.end()) return;
        nPtr  = it->second.nativePtr;
        nCtrl = it->second.nativeCtrl;
    }

    auto bufPtr = std::make_shared<std::vector<uint8_t>>(std::move(rectBuf));
    CspProcessBridge::instance().runOnCspMainThread([this, sessionGen, roomLayerId, nPtr, nCtrl, cw, ch, rx, ry, rw, rh, bufPtr]() {
        if (sessionGen != directSessionGen_.load(std::memory_order_acquire) ||
            !directRasterMode_ || !client_.isConnected()) {
            return;
        }
        auto& native = CspNativeBridge::instance();
        uintptr_t expectedDoc = 0;
        {
            std::lock_guard<std::mutex> lk(directSyncMutex_);
            expectedDoc = boundDocRootPtr_;
            auto it = roomToDirect_.find(roomLayerId);
            if (it == roomToDirect_.end() || it->second.nativePtr != nPtr || it->second.nativeCtrl != nCtrl) {
                return;
            }
        }
        if (expectedDoc != 0 && native.getCurrentDocumentRootPtr() != expectedDoc) {
            std::lock_guard<std::mutex> lk(directSyncMutex_);
            queueFailedRemoteWriteLocked(roomLayerId, static_cast<uint16_t>(rx), static_cast<uint16_t>(ry),
                                         static_cast<uint16_t>(rw), static_cast<uint16_t>(rh), 0);
            return;
        }
        if ((GetAsyncKeyState(VK_LBUTTON) & 0x8000) != 0) {
            NativeCspLayerInfo cur{};
            if (native.getCurrentLayer(cur) && cur.ptr == nPtr) {
                std::lock_guard<std::mutex> lk(directSyncMutex_);
                queueFailedRemoteWriteLocked(roomLayerId, static_cast<uint16_t>(rx), static_cast<uint16_t>(ry),
                                             static_cast<uint16_t>(rw), static_cast<uint16_t>(rh), 0);
                return;
            }
        }

        bool ok = CspDirectRasterBridge::instance().writeNativeLayerRectRGBA(
            nPtr, nCtrl, cw, ch, rx, ry, rw, rh, bufPtr->data(), true);
        if (ok) {
            std::lock_guard<std::mutex> lk(directSyncMutex_);
            if (sessionGen != directSessionGen_.load(std::memory_order_acquire)) return;
            auto it = roomToDirect_.find(roomLayerId);
            if (it == roomToDirect_.end() || it->second.nativePtr != nPtr) return;
            auto& b = it->second;
            b.undoGuard.recordRemoteRect(cw, ch, static_cast<uint16_t>(rx), static_cast<uint16_t>(ry),
                                         static_cast<uint16_t>(rw), static_cast<uint16_t>(rh),
                                         b.lastSyncedRGBA, bufPtr->data());
            if (b.lastSyncedRGBA.size() != static_cast<size_t>(cw) * ch * 4) {
                b.lastSyncedRGBA.assign(static_cast<size_t>(cw) * ch * 4, 0);
            }
            for (int r = 0; r < rh; ++r) {
                std::memcpy(b.lastSyncedRGBA.data() + (static_cast<size_t>(ry + r) * cw + rx) * 4,
                            bufPtr->data() + static_cast<size_t>(r) * rw * 4,
                            static_cast<size_t>(rw) * 4);
            }
            if (b.prevExtR <= b.prevExtL) {
                b.prevExtL = rx; b.prevExtT = ry;
                b.prevExtR = rx + rw; b.prevExtB = ry + rh;
            } else {
                b.prevExtL = std::min<int>(b.prevExtL, rx);
                b.prevExtT = std::min<int>(b.prevExtT, ry);
                b.prevExtR = std::max<int>(b.prevExtR, rx + rw);
                b.prevExtB = std::max<int>(b.prevExtB, ry + rh);
            }
            ++b.writeSeq;
        } else {
            std::lock_guard<std::mutex> lk(directSyncMutex_);
            queueFailedRemoteWriteLocked(roomLayerId, static_cast<uint16_t>(rx), static_cast<uint16_t>(ry),
                                         static_cast<uint16_t>(rw), static_cast<uint16_t>(rh), 1);
        }
    });
}

void TeaDrawWindow::importExistingProjectLayersToRoom(uint16_t cw, uint16_t ch) {
    const uint64_t sessionGen = directSessionGen_.load(std::memory_order_acquire);
    uintptr_t expectedDoc = 0;
    {
        std::lock_guard<std::mutex> lk(directSyncMutex_);
        expectedDoc = boundDocRootPtr_;
    }
    HWND uiHwnd = hwnd_;
    CspProcessBridge::instance().runOnCspMainThread([this, cw, ch, sessionGen, expectedDoc, uiHwnd]() {
        if (directSessionGen_.load(std::memory_order_acquire) != sessionGen) return;
        auto& native = CspNativeBridge::instance();
        auto& direct = CspDirectRasterBridge::instance();
        // Verify active CSP tab still matches the document selected when Create Room was clicked
        // (prevents importing another same-sized tab if user switched tabs while connecting!)
        if (expectedDoc != 0 && native.getCurrentDocumentRootPtr() != expectedDoc) {
            {
                std::lock_guard<std::mutex> lk(directSyncMutex_);
                if (boundDocRootPtr_ == expectedDoc) {
                    pendingHostImportPending_ = true;
                    pendingHostImportW_       = cw;
                    pendingHostImportH_       = ch;
                }
            }
            if (uiHwnd && IsWindow(uiHwnd)) {
                auto* msg = new std::string("请切回建房时的画布以同步图层");
                PostMessageW(uiHwnd, WM_APP_STATUS_TEXT, 0, reinterpret_cast<LPARAM>(msg));
            }
            return;
        }
        auto allLayers = native.listAllLayersRecursive();

        std::vector<NativeCspLayerInfo> writable;
        for (const auto& l : allLayers) {
            if (!l.isGroup && !isPaperLayerName(l.nameUtf8) && !isExcluded3DLayerName(l.nameUtf8) &&
                direct.isWritableRasterLayer(l.ptr, cw, ch)) {
                writable.push_back(l);
            }
        }

        // If the existing project has no writable raster layers yet (e.g. Paper/Vector/3D only), create one cleanly
        if (writable.empty()) {
            if (native.createNativeLayer()) {
                NativeCspLayerInfo cur{};
                if (native.getCurrentLayer(cur) && !isPaperLayerName(cur.nameUtf8) &&
                    !isExcluded3DLayerName(cur.nameUtf8) &&
                    direct.isWritableRasterLayer(cur.ptr, cw, ch)) {
                    writable.push_back(cur);
                }
            }
        }
        if (writable.empty()) return;

        // Memory budget guard: allow up to 24 layers & 1 GB uncompressed RGBA for full native layer sync
        // (covers typical multi-person tea-party .clip projects like 4000x4000 x 10-16 layers or 2000x2000 x 24 layers!),
        // while truly massive commercial projects (e.g. 5000x7072 x 25+ layers) safely fall back to paced __BASE_PREVIEW__.
        const uint64_t layerBytes = static_cast<uint64_t>(cw) * ch * 4ULL;
        const bool isLargeProject = (writable.size() > 24 || (writable.size() * layerBytes) > 1024ULL * 1024ULL * 1024ULL);
        writeUiLog("importExisting: total=" + std::to_string(allLayers.size()) +
                   " writable=" + std::to_string(writable.size()) +
                   " largeMode=" + std::to_string(isLargeProject ? 1 : 0));

        if (!isLargeProject) {
            // Import existing folders + writable raster layers in exact bottom-to-top tree order
            std::vector<NativeCspLayerInfo> importItems;
            for (const auto& l : allLayers) {
                if (isPaperLayerName(l.nameUtf8) || isExcluded3DLayerName(l.nameUtf8)) continue;
                if (l.isGroup) {
                    importItems.push_back(l);
                } else if (direct.isWritableRasterLayer(l.ptr, cw, ch)) {
                    importItems.push_back(l);
                }
            }
            const bool singleBlankDefault = (importItems.size() == 1 && !importItems[0].isGroup &&
                                             isDefaultCspLayerName(importItems[0].nameUtf8));
            for (const auto& l : importItems) {
                LayerMeta m;
                m.isFolder        = l.isGroup;
                m.name            = singleBlankDefault ? ""
                                  : (l.isGroup && isDefaultCspFolderName(l.nameUtf8) ? "" : l.nameUtf8);
                m.visible         = l.visible;
                m.opacity         = (l.opacity >= 256) ? 255 : static_cast<uint8_t>(l.opacity);
                m.blendMode       = static_cast<BlendMode>(direct.getNativeLayerBlendMode(l.ptr));
                m.locked          = direct.getNativeLayerLocked(l.ptr);
                m.clippingMask    = direct.getNativeLayerClippingMask(l.ptr);
                m.maskVisible     = direct.getNativeLayerMaskVisible(l.ptr);
                m.allowOthersEdit = true;
                m.treePath        = l.treePath;
                {
                    std::lock_guard<std::mutex> lk(directSyncMutex_);
                    pendingUserNativePtrs_.insert(l.ptr);
                    pendingUserNativeLayers_.push_back(PendingLocalNativeLayer{
                        l.ptr, l.ptrRef, l.isGroup, 0, l.nameUtf8, l.treePath});
                    if (!l.isGroup) {
                        pendingInitialPushPtrs_.insert(l.ptr);
                    }
                }
                client_.sendCreateLayerFull(m);
            }
            return;
        }

        // Large Project Mode: pick active writable layer (or topmost visible writable layer)
        NativeCspLayerInfo cur{};
        native.getCurrentLayer(cur);
        size_t activeIdx = writable.size() - 1;
        bool foundCur = false;
        for (size_t i = 0; i < writable.size(); ++i) {
            if (writable[i].ptr == cur.ptr) {
                activeIdx = i;
                foundCur = true;
                break;
            }
        }
        if (!foundCur) {
            for (int i = static_cast<int>(writable.size()) - 1; i >= 0; --i) {
                if (writable[i].effectiveVisible) {
                    activeIdx = static_cast<size_t>(i);
                    break;
                }
            }
        }

        // Queue all OTHER visible writable raster layers for a safe 512x512-chunked flattened preview
        // (respects hidden layers, hidden Layer Folders, Clipping Masks & Layer Masks; excludes 3D & Paper!)
        {
            std::lock_guard<std::mutex> lk(sendQueueMutex_);
            previewSourceQueue_.clear();
            bool baseVisible = true;
            for (size_t i = 0; i < writable.size(); ++i) {
                const bool isClip = direct.getNativeLayerClippingMask(writable[i].ptr);
                if (!isClip) {
                    baseVisible = (writable[i].effectiveVisible && writable[i].effectiveOpacity > 0);
                }
                if (i == activeIdx) continue;
                if (!writable[i].effectiveVisible || writable[i].effectiveOpacity == 0) continue;
                if (isClip && !baseVisible) continue; // Clipped to a hidden base layer!
                PreviewSourceLayer src;
                src.ptr          = writable[i].ptr;
                src.opacity      = writable[i].effectiveOpacity;
                src.blendMode    = static_cast<BlendMode>(direct.getNativeLayerBlendMode(writable[i].ptr));
                src.clippingMask = isClip;
                previewSourceQueue_.push_back(src);
            }
        }

        bool hasPreviewLayers = false;
        {
            std::lock_guard<std::mutex> lk(sendQueueMutex_);
            hasPreviewLayers = !previewSourceQueue_.empty();
        }
        if (hasPreviewLayers) {
            LayerMeta pm;
            pm.name            = "底稿参考";
            pm.visible         = true;
            pm.opacity         = 255;
            pm.blendMode       = BlendMode::Normal;
            pm.locked          = false; // Must be false so Host can upload preview tiles (allowOthersEdit=false protects it!)
            pm.allowOthersEdit = false;
            pm.treePath        = "__BASE_PREVIEW__";
            client_.sendCreateLayerFull(pm);
        }

        const auto& al = writable[activeIdx];
        LayerMeta am;
        am.name            = al.nameUtf8;
        am.visible         = al.effectiveVisible;
        am.opacity         = al.effectiveOpacity;
        am.blendMode       = static_cast<BlendMode>(direct.getNativeLayerBlendMode(al.ptr));
        am.locked          = direct.getNativeLayerLocked(al.ptr);
        am.clippingMask    = direct.getNativeLayerClippingMask(al.ptr);
        am.maskVisible     = direct.getNativeLayerMaskVisible(al.ptr);
        am.allowOthersEdit = true;
        am.treePath        = al.treePath;
        {
            std::lock_guard<std::mutex> lk(directSyncMutex_);
            // Large project mode: record pre-existing folders so we don't auto-flood 30+ legacy folders
            // into the room; any NEW folder the user creates during collab still syncs cleanly!
            for (const auto& l : allLayers) {
                if (l.isGroup) skippedInitialFolders_.insert(l.ptr);
            }
            pendingUserNativePtrs_.insert(al.ptr);
            pendingUserNativeLayers_.push_back(PendingLocalNativeLayer{
                al.ptr, al.ptrRef, false, 0, al.nameUtf8, al.treePath});
            pendingInitialPushPtrs_.insert(al.ptr);
        }
        client_.sendCreateLayerFull(am);
    });
}

void TeaDrawWindow::startPacedBasePreviewBuild(uint32_t previewRoomLayerId, uint16_t cw, uint16_t ch) {
    if (previewBuildActive_.exchange(true, std::memory_order_acq_rel)) return;
    {
        std::lock_guard<std::mutex> lk(sendQueueMutex_);
        previewRoomLayerId_ = previewRoomLayerId;
        previewW_           = cw;
        previewH_           = ch;
        previewAccumRGBA_.assign(static_cast<size_t>(cw) * ch * 4, 0);
        previewBaseAlpha_.assign(static_cast<size_t>(cw) * ch, 0);
    }
    writeUiLog("startPacedBasePreviewBuild layerId=" + std::to_string(previewRoomLayerId));
    pumpNextBasePreviewSlice();
}

void TeaDrawWindow::pumpNextBasePreviewSlice() {
    if (!directRasterMode_ || !client_.isConnected() || !previewBuildActive_.load()) {
        previewBuildActive_.store(false, std::memory_order_release);
        return;
    }

    PreviewSourceLayer nextSrc{};
    uint32_t rid = 0;
    uint16_t cw = 0, ch = 0;
    bool finished = false;
    {
        std::lock_guard<std::mutex> lk(sendQueueMutex_);
        rid = previewRoomLayerId_;
        cw  = previewW_;
        ch  = previewH_;
        if (previewSourceQueue_.empty()) {
            finished = true;
        } else {
            nextSrc = previewSourceQueue_.front();
            previewSourceQueue_.pop_front();
        }
    }

    if (finished) {
        auto payload = std::make_unique<DirectReadPayload>();
        payload->roomLayerId     = rid;
        payload->canvasW         = cw;
        payload->canvasH         = ch;
        payload->ux              = 0;
        payload->uy              = 0;
        payload->uw              = cw;
        payload->uh              = ch;
        payload->fromPoll        = false;
        payload->isPreviewUpload = true;
        {
            std::lock_guard<std::mutex> lk(sendQueueMutex_);
            payload->rectRGBA = std::move(previewAccumRGBA_);
            previewBaseAlpha_.clear();
        }
        previewBuildActive_.store(false, std::memory_order_release);
        writeUiLog("basePreview composite ready, uploading non-empty tiles on background thread!");
        if (payload->rectRGBA.size() == static_cast<size_t>(cw) * ch * 4) {
            enqueueDirectReadPayload(std::move(payload));
        }
        return;
    }

    const uint64_t previewSessionGen = directSessionGen_.load(std::memory_order_acquire);
    // Read ONLY 1 visible layer's tight bbox per CSP main-thread slice (~5-15ms), yielding back to CSP between layers!
    CspProcessBridge::instance().runOnCspMainThread([this, previewSessionGen, nextSrc, cw, ch]() {
        if (previewSessionGen != directSessionGen_.load(std::memory_order_acquire) ||
            !directRasterMode_ || !client_.isConnected() || !previewBuildActive_.load()) {
            previewBuildActive_.store(false, std::memory_order_release);
            return;
        }
        auto& direct = CspDirectRasterBridge::instance();
        int exL = 0, exT = 0, exR = 0, exB = 0;
        std::vector<uint8_t> rectRGBA;
        bool hasData = false;
        if (direct.getNativeLayerExtentRect(nextSrc.ptr, cw, ch, exL, exT, exR, exB)) {
            exL = std::clamp(exL, 0, static_cast<int>(cw));
            exT = std::clamp(exT, 0, static_cast<int>(ch));
            exR = std::clamp(exR, 0, static_cast<int>(cw));
            exB = std::clamp(exB, 0, static_cast<int>(ch));
            if (exR > exL && exB > exT) {
                hasData = direct.readNativeLayerRectRGBA(nextSrc.ptr, cw, ch, exL, exT, exR - exL, exB - exT, rectRGBA);
            }
        }

        {
            std::lock_guard<std::mutex> lk(sendQueueMutex_);
            if (!nextSrc.clippingMask) {
                // Start a fresh clipping-base alpha mask for any clipped layers directly above this layer
                if (previewBaseAlpha_.size() == static_cast<size_t>(cw) * ch) {
                    std::fill(previewBaseAlpha_.begin(), previewBaseAlpha_.end(), static_cast<uint8_t>(0));
                }
            }
            if (hasData && previewAccumRGBA_.size() == static_cast<size_t>(cw) * ch * 4) {
                const int rw = exR - exL;
                const int rh = exB - exT;
                const uint32_t op = nextSrc.opacity;
                const bool useClip = (nextSrc.clippingMask && previewBaseAlpha_.size() == static_cast<size_t>(cw) * ch);
                const bool saveBase = (!nextSrc.clippingMask && previewBaseAlpha_.size() == static_cast<size_t>(cw) * ch);
                for (int r = 0; r < rh; ++r) {
                    const uint8_t* sRow = rectRGBA.data() + static_cast<size_t>(r) * rw * 4;
                    const size_t rowPx = static_cast<size_t>(exT + r) * cw + exL;
                    uint8_t* dRow = previewAccumRGBA_.data() + rowPx * 4;
                    for (int c = 0; c < rw; ++c) {
                        const uint8_t* sp = sRow + static_cast<size_t>(c) * 4;
                        uint32_t sa = (static_cast<uint32_t>(sp[3]) * op + 127u) / 255u;
                        if (saveBase) {
                            previewBaseAlpha_[rowPx + c] = static_cast<uint8_t>(sa);
                        } else if (useClip) {
                            sa = (sa * previewBaseAlpha_[rowPx + c] + 127u) / 255u;
                        }
                        if (sa == 0) continue;
                        uint8_t* dp = dRow + static_cast<size_t>(c) * 4;
                        if (sa == 255 || dp[3] == 0) {
                            dp[0] = sp[0]; dp[1] = sp[1]; dp[2] = sp[2]; dp[3] = static_cast<uint8_t>(sa);
                        } else {
                            const uint32_t da = dp[3];
                            const uint32_t daScaled = (da * (255u - sa) + 127u) / 255u;
                            const uint32_t outA = sa + daScaled;
                            if (outA > 0) {
                                dp[0] = static_cast<uint8_t>((sp[0] * sa + dp[0] * daScaled + outA / 2) / outA);
                                dp[1] = static_cast<uint8_t>((sp[1] * sa + dp[1] * daScaled + outA / 2) / outA);
                                dp[2] = static_cast<uint8_t>((sp[2] * sa + dp[2] * daScaled + outA / 2) / outA);
                                dp[3] = static_cast<uint8_t>(std::min<uint32_t>(255u, outA));
                            }
                        }
                    }
                }
            }
        }
        // Schedule the next visible layer on the next message-loop turn (yields cleanly to CSP UI & stylus!)
        pumpNextBasePreviewSlice();
    });
}

void TeaDrawWindow::pumpNextInitialUpload() {
    if (!directRasterMode_ || !client_.isConnected()) {
        initialUploadInFlight_.store(false, std::memory_order_release);
        return;
    }
    if (initialUploadInFlight_.exchange(true, std::memory_order_acq_rel)) return;

    uint32_t nextRid = 0;
    uintptr_t nextPtr = 0;
    size_t remainingAfter = 0;
    {
        std::lock_guard<std::mutex> lk(sendQueueMutex_);
        if (initialUploadQueue_.empty()) {
            initialUploadInFlight_.store(false, std::memory_order_release);
            if (hwnd_ && IsWindow(hwnd_)) {
                auto* msg = new std::string("已同步");
                PostMessageW(hwnd_, WM_APP_STATUS_TEXT, 0, reinterpret_cast<LPARAM>(msg));
            }
            return;
        }
        nextRid = initialUploadQueue_.front().first;
        nextPtr = initialUploadQueue_.front().second;
        initialUploadQueue_.pop_front();
        remainingAfter = initialUploadQueue_.size();
    }
    if (hwnd_ && IsWindow(hwnd_)) {
        auto* msg = new std::string(remainingAfter > 0
            ? ("正在同步底稿图层 (剩余 " + std::to_string(remainingAfter + 1) + " 层)...")
            : "正在同步底稿图层...");
        PostMessageW(hwnd_, WM_APP_STATUS_TEXT, 0, reinterpret_cast<LPARAM>(msg));
    }
    uploadInitialNativeLayerPixels(nextRid, nextPtr, client_.canvasWidth(), client_.canvasHeight());
}

void TeaDrawWindow::uploadInitialNativeLayerPixels(uint32_t roomLayerId, uintptr_t nativePtr, uint16_t cw, uint16_t ch) {
    CspProcessBridge::instance().runOnCspMainThread([this, roomLayerId, nativePtr, cw, ch]() {
        auto& direct = CspDirectRasterBridge::instance();
        int exL = 0, exT = 0, exR = 0, exB = 0;
        if (!direct.getNativeLayerExtentRect(nativePtr, cw, ch, exL, exT, exR, exB)) {
            initialUploadInFlight_.store(false, std::memory_order_release);
            pumpNextInitialUpload();
            return;
        }
        exL = std::clamp(exL, 0, static_cast<int>(cw));
        exT = std::clamp(exT, 0, static_cast<int>(ch));
        exR = std::clamp(exR, 0, static_cast<int>(cw));
        exB = std::clamp(exB, 0, static_cast<int>(ch));
        if (exR <= exL || exB <= exT) {
            // Empty layer -> 0ms, 0 bytes sent; move straight to next layer!
            initialUploadInFlight_.store(false, std::memory_order_release);
            pumpNextInitialUpload();
            return;
        }

        const int uL = (exL / kTileSize) * kTileSize;
        const int uT = (exT / kTileSize) * kTileSize;
        const int uR = std::min<int>(cw, ((exR + kTileSize - 1) / kTileSize) * kTileSize);
        const int uB = std::min<int>(ch, ((exB + kTileSize - 1) / kTileSize) * kTileSize);

        uint64_t seqSnap = 0;
        {
            std::lock_guard<std::mutex> lk(directSyncMutex_);
            auto it = roomToDirect_.find(roomLayerId);
            if (it == roomToDirect_.end()) {
                initialUploadInFlight_.store(false, std::memory_order_release);
                pumpNextInitialUpload();
                return;
            }
            seqSnap = it->second.writeSeq;
        }

        auto payload = std::make_unique<DirectReadPayload>();
        payload->roomLayerId = roomLayerId;
        payload->writeSeq    = seqSnap;
        payload->canvasW     = cw;
        payload->canvasH     = ch;
        payload->ux = uL; payload->uy = uT;
        payload->uw = uR - uL; payload->uh = uB - uT;
        payload->exL = exL; payload->exT = exT;
        payload->exR = exR; payload->exB = exB;
        payload->fromPoll    = false;

        writeUiLog("uploadInitial start: rid=" + std::to_string(roomLayerId) +
                   " ext=(" + std::to_string(exL) + "," + std::to_string(exT) + "," +
                   std::to_string(exR) + "," + std::to_string(exB) + ") rect=" +
                   std::to_string(payload->uw) + "x" + std::to_string(payload->uh));
        if (!direct.readNativeLayerRectRGBA(nativePtr, cw, ch, payload->ux, payload->uy,
                                            payload->uw, payload->uh, payload->rectRGBA)) {
            writeUiLog("uploadInitial readNativeLayerRectRGBA failed!");
            initialUploadInFlight_.store(false, std::memory_order_release);
            pumpNextInitialUpload();
            return;
        }
        writeUiLog("uploadInitial readOk: rid=" + std::to_string(roomLayerId));

        // Hand off diff + RLE + TCP sending to dedicated background thread (NEVER blocks CSP or UI thread!)
        enqueueDirectReadPayload(std::move(payload));
    });
}

void TeaDrawWindow::enqueueDirectReadPayload(std::unique_ptr<DirectReadPayload> payload) {
    if (!payload) return;
    {
        std::lock_guard<std::mutex> lk(sendQueueMutex_);
        sendQueue_.push_back(std::move(payload));
    }
    sendQueueCv_.notify_one();
}

void TeaDrawWindow::directSendWorkerLoop() {
    while (!sendWorkerStop_.load()) {
        std::unique_ptr<DirectReadPayload> item;
        {
            std::unique_lock<std::mutex> lk(sendQueueMutex_);
            sendQueueCv_.wait(lk, [this]() {
                return sendWorkerStop_.load() || !sendQueue_.empty();
            });
            if (sendWorkerStop_.load()) break;
            item = std::move(sendQueue_.front());
            sendQueue_.pop_front();
        }
        if (item) {
            const bool wasInitial = (!item->fromPoll && !item->isPreviewUpload);
            handleDirectReadResult(item.release());
            if (wasInitial) {
                initialUploadInFlight_.store(false, std::memory_order_release);
                pumpNextInitialUpload();
            }
        }
    }
}

void TeaDrawWindow::syncDirectNativeLayers() {
    if (!directRasterMode_ || !client_.isConnected()) return;
    // Never prune/bind/mutate native CSP layers while a multi-packet snapshot is half-received over WAN!
    if (client_.snapshotInProgress()) return;
    const uint16_t cw = client_.canvasWidth();
    const uint16_t ch = client_.canvasHeight();
    if (cw == 0 || ch == 0) return;

    const uint8_t myUid = client_.localUserId();
    auto roomLayers = client_.getLayerList();

    // Plan B: When a CSP peer joins a room WITHOUT an attached .clip project file,
    // wait a short 900ms grace window for ProjectFileBegin, then automatically generate & open
    // a brand-new clean transparent W x H canvas tab directly inside the running CSP!
    // This guarantees exact resolution match, protects any personal WIP tab, and allows Ctrl+S -> .clip!
    if (myUid != 0 && myUid != client_.hostUserId() &&
        !projectFileIncoming_.load(std::memory_order_acquire) &&
        !waitingForProjectOpen_ && !autoOpenedBlankCanvas_) {
        bool alreadyHasBound = false;
        {
            std::lock_guard<std::mutex> lk(directSyncMutex_);
            alreadyHasBound = !roomToDirect_.empty();
        }
        if (!alreadyHasBound) {
            // Check local .clip match IMMEDIATELY (0ms wait if the friend already opened the same .clip from QQ!)
            if (tryMatchOpenLocalClip(cw, ch, roomLayers)) {
                // Matched 1:1 to open .clip!
            } else {
                if (joinConnectedTick_ != 0 && (GetTickCount64() - joinConnectedTick_) < 900ULL) {
                    return;
                }
                // Re-check once more after grace window (in case roomLayers finished arriving right after Welcome)
                if (!tryMatchOpenLocalClip(cw, ch, roomLayers)) {
                    if (autoOpenBlankCanvasInCsp(cw, ch)) {
                        return;
                    }
                    autoOpenedBlankCanvas_ = true;
                }
            }
        }
    }

    // P1 #2 safety guard: if auto-opening a new canvas/project timed out on an unrelated or mismatched document,
    // NEVER touch the user's unrelated personal artwork! Wait cleanly until they open/switch to a matching W x H canvas.
    if (docBindingBlocked_) {
        uint32_t curW = 0, curH = 0;
        uintptr_t curRoot = CspNativeBridge::instance().getCurrentDocumentRootPtr();
        if (curRoot != 0 && curRoot != preAutoOpenDocRootPtr_ &&
            CspNativeBridge::instance().getCurrentCanvasSize(curW, curH) &&
            curW == cw && curH == ch) {
            docBindingBlocked_ = false;
            {
                std::lock_guard<std::mutex> lk(directSyncMutex_);
                boundDocRootPtr_ = curRoot;
            }
            toastText_ = "画布已匹配";
            InvalidateRect(hwnd_, nullptr, FALSE);
        } else {
            return;
        }
    }

    // If a joining CSP peer just received a .clip project file OR auto-opened a fresh blank W x H canvas,
    // wait for CSP to switch to the new tab before creating/binding all room layers!
    if (waitingForProjectOpen_) {
        uint32_t curW = 0, curH = 0;
        uintptr_t curRoot = CspNativeBridge::instance().getCurrentDocumentRootPtr();
        bool docReady = false;
        if (waitingForBlankCanvas_) {
            if (CspNativeBridge::instance().getCurrentCanvasSize(curW, curH) &&
                curW == cw && curH == ch &&
                curRoot != 0 && curRoot != preAutoOpenDocRootPtr_) {
                docReady = true;
            }
        } else if (CspNativeBridge::instance().getCurrentCanvasSize(curW, curH) &&
                   curW == cw && curH == ch &&
                   curRoot != 0 && curRoot != preAutoOpenDocRootPtr_) {
            auto allNow = CspNativeBridge::instance().listAllLayersRecursive();
            for (const auto& rl : roomLayers) {
                if (rl.treePath.empty() || rl.treePath == "__BASE_PREVIEW__") continue;
                for (const auto& nl : allNow) {
                    if (nl.treePath == rl.treePath) {
                        docReady = true;
                        break;
                    }
                }
                if (docReady) break;
            }
            if (!docReady && allNow.size() >= 2) {
                // CSP already switched to a brand-new multi-layer document with exact W x H!
                docReady = true;
            }
        }
        const uint64_t timeoutMs = waitingForBlankCanvas_ ? 10000ULL : 15000ULL;
        if (!docReady && (GetTickCount64() - projectOpenStartTick_) < timeoutMs) {
            return;
        }
        const bool wasBlank = waitingForBlankCanvas_;
        waitingForProjectOpen_ = false;
        waitingForBlankCanvas_ = false;
        if (!docReady) {
            // Timed out without CSP switching to the new canvas! Refuse to bind onto an unrelated/mismatched doc!
            const bool sizeMatches = (CspNativeBridge::instance().getCurrentCanvasSize(curW, curH) &&
                                      curW == cw && curH == ch);
            const bool isSameOldDoc = (preAutoOpenDocRootPtr_ != 0 && curRoot == preAutoOpenDocRootPtr_);
            if (curRoot == 0 || !sizeMatches || isSameOldDoc) {
                docBindingBlocked_ = true;
                lastSyncText_ = "等待 " + std::to_string(cw) + "×" + std::to_string(ch) + " 画布";
                toastText_    = "请手动新建 " + std::to_string(cw) + "×" + std::to_string(ch) + " 画布";
                InvalidateRect(hwnd_, nullptr, FALSE);
                return;
            }
        }
        if (curRoot != 0) {
            std::lock_guard<std::mutex> lk(directSyncMutex_);
            boundDocRootPtr_ = curRoot;
        }
        if (wasBlank) {
            // Turn the auto-opened opaque white PNG layer into a locked native "纸张" (Paper) layer
            // strictly BEFORE room layers are created on top of it (FIFO on CSP main thread)!
            CspProcessBridge::instance().runOnCspMainThread([this]() {
                auto& native = CspNativeBridge::instance();
                auto& direct = CspDirectRasterBridge::instance();
                auto layers = native.listAllLayersRecursive();
                for (const auto& l : layers) {
                    if (!l.isGroup && l.ptr != 0 && l.ptrRef != 0) {
                        {
                            std::lock_guard<std::mutex> lk(directSyncMutex_);
                            autoPaperLayerPtr_ = l.ptr;
                        }
                        direct.runWithoutCspUndoOnMainThread([&]() {
                            direct.setNativeLayerNameOnMainThread(l.ptr, l.ptrRef, L"纸张");
                            direct.setNativeLayerLockedOnMainThread(l.ptr, l.ptrRef, true);
                        });
                        break;
                    }
                }
            });
            toastText_ = "画布已就绪";
        } else {
            if (docReady) matchedLocalClipProject_ = true;
            toastText_ = docReady ? "工程已打开" : "打开超时，已切换普通同步";
        }
    }

    // Strict Document Guard: if we already bound a collaboration document and user switched to another CSP tab
    // (e.g. a personal reference drawing), pause creating/modifying native layers until they switch back!
    {
        uintptr_t boundSnap = 0;
        {
            std::lock_guard<std::mutex> lk(directSyncMutex_);
            boundSnap = boundDocRootPtr_;
        }
        if (boundSnap != 0) {
            uintptr_t activeDocNow = CspNativeBridge::instance().getCurrentDocumentRootPtr();
            if (activeDocNow != boundSnap) {
                return;
            }
            bool resumeImport = false;
            uint16_t impW = 0, impH = 0;
            {
                std::lock_guard<std::mutex> lk(directSyncMutex_);
                if (pendingHostImportPending_) {
                    pendingHostImportPending_ = false;
                    impW = pendingHostImportW_;
                    impH = pendingHostImportH_;
                    resumeImport = (impW > 0 && impH > 0);
                }
            }
            if (resumeImport) {
                importExistingProjectLayersToRoom(impW, impH);
                return;
            }
        }
    }
    auto peers = client_.getPeerList();
    auto findPeerNick = [&](uint8_t uid) -> std::string {
        for (const auto& p : peers) {
            if (p.userId == uid && !p.nickname.empty()) return p.nickname;
        }
        return "画师" + std::to_string(uid);
    };

    // Prune any room layers that were already deleted from the room (by us or by another peer).
    // P1 #3: If a REMOTE peer deleted a layer (i.e. NOT in locallyDeletedRoomLayers_), delete/clear it in our CSP too!
    // Safety guard: NEVER prune when roomLayers is empty (e.g. transient disconnect/snapshot reset)!
    std::vector<std::pair<uintptr_t, uintptr_t>> remoteDeletedNativeLayers;
    uintptr_t boundDocSnapForSync = 0;
    const uint64_t syncSessionGen = directSessionGen_.load(std::memory_order_acquire);
    {
        std::unordered_set<uint32_t> activeRoomIds;
        for (const auto& rl : roomLayers) activeRoomIds.insert(rl.layerId);
        std::lock_guard<std::mutex> lk(directSyncMutex_);
        boundDocSnapForSync = boundDocRootPtr_;
        if (!activeRoomIds.empty()) {
            for (auto it = roomToDirect_.begin(); it != roomToDirect_.end(); ) {
                if (activeRoomIds.find(it->first) == activeRoomIds.end()) {
                    if (locallyDeletedRoomLayers_.count(it->first) == 0 && it->second.nativePtr != 0) {
                        remoteDeletedNativeLayers.push_back({it->second.nativePtr, it->second.nativeCtrl});
                    }
                    directPtrToRoom_.erase(it->second.nativePtr);
                    it = roomToDirect_.erase(it);
                } else {
                    ++it;
                }
            }
            for (auto it = locallyDeletedRoomLayers_.begin(); it != locallyDeletedRoomLayers_.end(); ) {
                if (activeRoomIds.find(*it) == activeRoomIds.end()) it = locallyDeletedRoomLayers_.erase(it);
                else ++it;
            }
            for (auto it = deferredUndoRestoreLayers_.begin(); it != deferredUndoRestoreLayers_.end(); ) {
                if (activeRoomIds.find(*it) == activeRoomIds.end()) it = deferredUndoRestoreLayers_.erase(it);
                else ++it;
            }
        }
    }

    if (!remoteDeletedNativeLayers.empty()) {
        CspProcessBridge::instance().runOnCspMainThread([this, syncSessionGen, remoteDeletedNativeLayers, boundDocSnapForSync, cw, ch]() {
            if (syncSessionGen != directSessionGen_.load(std::memory_order_acquire) ||
                !directRasterMode_ || !client_.isConnected()) {
                return;
            }
            auto& native = CspNativeBridge::instance();
            auto& direct = CspDirectRasterBridge::instance();
            if (boundDocSnapForSync != 0 && native.getCurrentDocumentRootPtr() != boundDocSnapForSync) {
                return;
            }
            NativeCspLayerInfo prevLayer{};
            bool hadPrev = native.getCurrentLayer(prevLayer);
            std::unordered_set<uintptr_t> deletedPtrs;
            for (const auto& pr : remoteDeletedNativeLayers) deletedPtrs.insert(pr.first);

            direct.runWithoutCspUndoOnMainThread([&]() {
                for (const auto& pr : remoteDeletedNativeLayers) {
                    NativeCspLayerInfo target{};
                    target.ptr    = pr.first;
                    target.ptrRef = pr.second;
                    bool removed  = false;
                    if (native.selectNativeLayer(target, true) && native.deleteNativeLayer()) {
                        // Verify layer actually disappeared from CSP's layer tree
                        removed = true;
                        for (const auto& alive : native.listAllLayersRecursive()) {
                            if (alive.ptr == pr.first) { removed = false; break; }
                        }
                    }
                    if (!removed) {
                        // Safe fallback if CSP build lacks delete command token: hide + clear pixels so canvas matches!
                        direct.setNativeLayerVisibleOnMainThread(pr.first, pr.second, false);
                        int exL = 0, exT = 0, exR = 0, exB = 0;
                        if (direct.getNativeLayerExtentRect(pr.first, cw, ch, exL, exT, exR, exB)) {
                            exL = std::clamp(exL, 0, static_cast<int>(cw));
                            exT = std::clamp(exT, 0, static_cast<int>(ch));
                            exR = std::clamp(exR, 0, static_cast<int>(cw));
                            exB = std::clamp(exB, 0, static_cast<int>(ch));
                            if (exR > exL && exB > exT) {
                                std::vector<uint8_t> zeros(static_cast<size_t>(exR - exL) * (exB - exT) * 4, 0);
                                direct.writeNativeLayerRectRGBA(pr.first, pr.second, cw, ch,
                                                                exL, exT, exR - exL, exB - exT, zeros.data());
                            }
                        }
                    }
                }
                if (hadPrev && deletedPtrs.count(prevLayer.ptr) == 0) {
                    native.selectNativeLayer(prevLayer, true);
                }
            });
        });
    }

    // P1 #3: Apply remote LayerReorder (Z-order) and Layer Folder re-parenting back into native CSP Layer Palette!
    {
        std::vector<uint32_t> roomBoundOrder;
        std::unordered_map<uint32_t, std::pair<uintptr_t, uintptr_t>> ridToNative;
        std::unordered_map<uint32_t, uint32_t> ridToWantParentRid;
        uint64_t roomReorderSeq = 0;
        uint8_t  roomReorderSenderUid = 0;
        client_.getLastReorderInfo(roomReorderSeq, roomReorderSenderUid);
        const uint64_t nowTick = GetTickCount64();
        const bool userHoldingMouse = ((GetAsyncKeyState(VK_LBUTTON) & 0x8000) != 0);
        const uint64_t sessionGenSnap = directSessionGen_.load(std::memory_order_acquire);
        bool shouldApplyOrder = false;
        {
            std::lock_guard<std::mutex> lk(directSyncMutex_);
            for (const auto& rl : roomLayers) {
                auto it = roomToDirect_.find(rl.layerId);
                if (it != roomToDirect_.end()) {
                    roomBoundOrder.push_back(rl.layerId);
                    ridToNative[rl.layerId] = {it->second.nativePtr, it->second.nativeCtrl};
                    ridToWantParentRid[rl.layerId] = rl.parentLayerId;
                }
            }
            shouldApplyOrder = layerOrderSync_.shouldApplyRoomOrder(
                roomBoundOrder, roomReorderSeq, roomReorderSenderUid, myUid, nowTick, userHoldingMouse);
        }
        if (shouldApplyOrder) {
            CspProcessBridge::instance().runOnCspMainThread([this, sessionGenSnap, roomBoundOrder, ridToNative,
                                                             ridToWantParentRid, boundDocSnapForSync]() {
                std::vector<uint32_t> finalObservedOrder;
                std::unordered_map<uint32_t, uint32_t> finalActualParentRid;
                struct FinishGuard {
                    TeaDrawWindow* self;
                    uint64_t gen;
                    std::vector<uint32_t>& observed;
                    std::unordered_map<uint32_t, uint32_t>& actualParents;
                    ~FinishGuard() {
                        if (gen == self->directSessionGen_.load(std::memory_order_acquire)) {
                            std::lock_guard<std::mutex> lk(self->directSyncMutex_);
                            for (const auto& kv : actualParents) {
                                auto it = self->roomToDirect_.find(kv.first);
                                if (it != self->roomToDirect_.end()) {
                                    it->second.lastParentLayerId = kv.second;
                                }
                            }
                            self->layerOrderSync_.finishRemoteApply(observed);
                        }
                    }
                } finishGuard{this, sessionGenSnap, finalObservedOrder, finalActualParentRid};

                if (sessionGenSnap != directSessionGen_.load(std::memory_order_acquire) ||
                    !directRasterMode_ || !client_.isConnected()) {
                    return;
                }

                auto& native = CspNativeBridge::instance();
                auto& direct = CspDirectRasterBridge::instance();
                if (boundDocSnapForSync != 0 && native.getCurrentDocumentRootPtr() != boundDocSnapForSync) {
                    return;
                }

                std::unordered_map<uintptr_t, uint32_t> ptrToRid;
                ptrToRid.reserve(ridToNative.size());
                for (const auto& kv : ridToNative) ptrToRid[kv.second.first] = kv.first;

                auto readCspBoundOrder = [&]() {
                    std::vector<uint32_t> ord;
                    for (const auto& l : native.listAllLayersRecursive()) {
                        auto it = ptrToRid.find(l.ptr);
                        if (it != ptrToRid.end()) ord.push_back(it->second);
                    }
                    return ord;
                };

                auto readActualParents = [&]() {
                    std::unordered_map<uint32_t, uint32_t> pm;
                    auto all = native.listAllLayersRecursive();
                    std::unordered_set<uintptr_t> folderPtrs;
                    for (const auto& l : all) {
                        if (l.isGroup) folderPtrs.insert(l.ptr);
                    }
                    for (const auto& l : all) {
                        auto it = ptrToRid.find(l.ptr);
                        if (it == ptrToRid.end()) continue;
                        uint32_t pRid = 0;
                        if (l.parentPtr != 0 && folderPtrs.count(l.parentPtr) > 0) {
                            auto pIt = ptrToRid.find(l.parentPtr);
                            if (pIt != ptrToRid.end()) pRid = pIt->second;
                        }
                        pm[it->second] = pRid;
                    }
                    return pm;
                };

                auto readFullTreeNode = [&](uintptr_t targetPtr, int& outIdx, int& outDepth, uintptr_t& outParentPtr) {
                    auto all = native.listAllLayersRecursive();
                    for (int i = 0; i < static_cast<int>(all.size()); ++i) {
                        if (all[i].ptr == targetPtr) {
                            outIdx = i;
                            outDepth = all[i].depth;
                            outParentPtr = all[i].parentPtr;
                            return true;
                        }
                    }
                    outIdx = -1; outDepth = -1; outParentPtr = 0;
                    return false;
                };

                auto beforeOrd = readCspBoundOrder();
                finalObservedOrder = beforeOrd;
                finalActualParentRid = readActualParents();

                bool anyParentMismatch = false;
                for (const auto& kv : ridToWantParentRid) {
                    uint32_t wantParentRid = kv.second;
                    if (wantParentRid != 0 && ridToNative.find(wantParentRid) == ridToNative.end()) {
                        wantParentRid = 0;
                    }
                    auto aIt = finalActualParentRid.find(kv.first);
                    if (aIt != finalActualParentRid.end() && aIt->second != wantParentRid) {
                        anyParentMismatch = true;
                        break;
                    }
                }

                if (!anyParentMismatch && (beforeOrd.size() != roomBoundOrder.size() || beforeOrd == roomBoundOrder)) {
                    return;
                }

                NativeCspLayerInfo prevLayer{};
                bool hadPrev = native.getCurrentLayer(prevLayer);
                direct.runWithoutCspUndoOnMainThread([&]() {
                    // Snapshot original open/closed state of every Layer Folder so we restore it cleanly!
                    auto initAll = native.listAllLayersRecursive();
                    std::vector<std::pair<uintptr_t, bool>> savedFolderOpen;
                    for (const auto& l : initAll) {
                        if (l.isGroup) savedFolderOpen.push_back({l.ptr, l.isGroupOpen});
                    }

                    // Temporarily open ONLY the folders in `openSet`, closing all other folders so
                    // MoveUp/MoveDown deterministically jumps over sibling folders and enters target folders!
                    auto configureFolderOpenStates = [&](uintptr_t selPtr, uintptr_t targetFolderPtr) {
                        auto curAll = native.listAllLayersRecursive();
                        std::unordered_map<uintptr_t, uintptr_t> parentOf;
                        for (const auto& l : curAll) parentOf[l.ptr] = l.parentPtr;
                        std::unordered_set<uintptr_t> openSet;
                        auto markAncestors = [&](uintptr_t startPtr) {
                            uintptr_t cur = startPtr;
                            for (int d = 0; d < 24 && cur != 0; ++d) {
                                openSet.insert(cur);
                                auto it = parentOf.find(cur);
                                cur = (it != parentOf.end()) ? it->second : 0;
                            }
                        };
                        if (targetFolderPtr != 0) markAncestors(targetFolderPtr);
                        auto sIt = parentOf.find(selPtr);
                        if (sIt != parentOf.end() && sIt->second != 0) markAncestors(sIt->second);
                        for (const auto& l : curAll) {
                            if (l.isGroup) {
                                native.setNativeFolderOpen(l.ptr, openSet.count(l.ptr) > 0);
                            }
                        }
                    };

                    int budget = 96;

                    // Phase 1: Re-parent layers/folders into or out of their target synced Layer Folder!
                    if (anyParentMismatch) {
                        for (uint32_t rid : roomBoundOrder) {
                            if (budget <= 0) break;
                            auto nIt = ridToNative.find(rid);
                            auto wIt = ridToWantParentRid.find(rid);
                            if (nIt == ridToNative.end() || wIt == ridToWantParentRid.end()) continue;
                            uintptr_t wantParentPtr = 0;
                            if (wIt->second != 0) {
                                auto pIt = ridToNative.find(wIt->second);
                                if (pIt != ridToNative.end()) wantParentPtr = pIt->second.first;
                            }
                            int sIdx = -1, sDepth = -1;
                            uintptr_t curParentPtr = 0;
                            if (!readFullTreeNode(nIt->second.first, sIdx, sDepth, curParentPtr)) continue;
                            if (curParentPtr == wantParentPtr) continue;

                            configureFolderOpenStates(nIt->second.first, wantParentPtr);

                            NativeCspLayerInfo sel{};
                            sel.ptr    = nIt->second.first;
                            sel.ptrRef = nIt->second.second;
                            if (!native.selectNativeLayer(sel, true)) continue;

                            for (int step = 0; step < 32 && budget > 0; ++step) {
                                int curIdx = -1, curDepth = -1;
                                uintptr_t curP = 0;
                                if (!readFullTreeNode(sel.ptr, curIdx, curDepth, curP)) break;
                                if (curP == wantParentPtr) break;

                                bool goUp = true;
                                if (wantParentPtr != 0) {
                                    int fIdx = -1, fDepth = -1;
                                    uintptr_t fP = 0;
                                    if (!readFullTreeNode(wantParentPtr, fIdx, fDepth, fP)) break;
                                    goUp = (curIdx < fIdx);
                                }
                                bool moved = goUp ? native.moveNativeLayerUp() : native.moveNativeLayerDown();
                                --budget;
                                if (!moved) break;

                                int nextIdx = -1, nextDepth = -1;
                                uintptr_t nextP = 0;
                                if (!readFullTreeNode(sel.ptr, nextIdx, nextDepth, nextP)) break;
                                if (nextIdx == curIdx && nextDepth == curDepth && nextP == curP) break;
                            }
                        }
                    }

                    // Phase 2: Align Z-order bottom-to-top while keeping sibling folders closed so
                    // layers jump cleanly over sibling folders without falling inside them!
                    for (size_t targetIdx = 0; targetIdx < roomBoundOrder.size() && budget > 0; ++targetIdx) {
                        uint32_t wantRid = roomBoundOrder[targetIdx];
                        auto nIt = ridToNative.find(wantRid);
                        if (nIt == ridToNative.end()) continue;
                        uintptr_t wantParentPtr = 0;
                        auto wIt = ridToWantParentRid.find(wantRid);
                        if (wIt != ridToWantParentRid.end() && wIt->second != 0) {
                            auto pIt = ridToNative.find(wIt->second);
                            if (pIt != ridToNative.end()) wantParentPtr = pIt->second.first;
                        }

                        while (budget > 0) {
                            auto curOrd = readCspBoundOrder();
                            auto posIt = std::find(curOrd.begin(), curOrd.end(), wantRid);
                            if (posIt == curOrd.end()) break;
                            size_t curIdx = static_cast<size_t>(posIt - curOrd.begin());
                            if (curIdx == targetIdx) break;

                            configureFolderOpenStates(nIt->second.first, wantParentPtr);

                            NativeCspLayerInfo sel{};
                            sel.ptr    = nIt->second.first;
                            sel.ptrRef = nIt->second.second;
                            if (!native.selectNativeLayer(sel, true)) break;

                            int idxBefore = -1, depBefore = -1;
                            uintptr_t parBefore = 0;
                            readFullTreeNode(sel.ptr, idxBefore, depBefore, parBefore);

                            bool moved = (curIdx < targetIdx)
                                ? native.moveNativeLayerUp()
                                : native.moveNativeLayerDown();
                            --budget;
                            if (!moved) break;

                            int idxAfter = -1, depAfter = -1;
                            uintptr_t parAfter = 0;
                            readFullTreeNode(sel.ptr, idxAfter, depAfter, parAfter);
                            if (idxAfter == idxBefore && depAfter == depBefore && parAfter == parBefore) break;
                        }
                    }

                    // Restore previously selected layer FIRST (while folders are still accessible),
                    // then restore original folder open/closed states!
                    if (hadPrev) {
                        native.selectNativeLayer(prevLayer, true);
                    }
                    for (const auto& fo : savedFolderOpen) {
                        native.setNativeFolderOpen(fo.first, fo.second);
                    }
                });

                finalObservedOrder   = readCspBoundOrder();
                finalActualParentRid = readActualParents();
                auto fmtIds = [](const std::vector<uint32_t>& ids) {
                    std::string s = "[";
                    for (size_t i = 0; i < ids.size(); ++i) {
                        if (i > 0) s += ",";
                        s += std::to_string(ids[i]);
                    }
                    s += "]";
                    return s;
                };
                writeUiLog("remoteReorder: target=" + fmtIds(roomBoundOrder) +
                           " before=" + fmtIds(beforeOrd) +
                           " after=" + fmtIds(finalObservedOrder) +
                           " reparent=" + std::to_string(anyParentMismatch ? 1 : 0) +
                           " canSelect=" + std::to_string(native.canSelectNativeLayer() ? 1 : 0));
            });
        }
    }

    const uint64_t sinceUndoMs = CspProcessBridge::instance().msSinceLastUndoKey();

    for (const auto& rl : roomLayers) {
        bool alreadyBound    = false;
        bool needVisUpdate   = false;
        bool needOpUpdate    = false;
        bool needBlendUpdate = false;
        bool needClipUpdate  = false;
        bool needLockUpdate  = false;
        bool needMaskVisUpd  = false;
        bool needNameUpdate  = false;
        bool isMetaFolder    = rl.isFolder;
        uintptr_t metaPtr = 0, metaCtrl = 0;
        const uint8_t rlBlend = static_cast<uint8_t>(rl.blendMode);
        const uint64_t metaNowTick = GetTickCount64();
        {
            std::lock_guard<std::mutex> lk(directSyncMutex_);
            // On the Host (owner of __BASE_PREVIEW__, or returning Host with hostUserId), NEVER create a native CSP
            // duplicate since Host already has the full multi-layer project!
            // On a joining CSP peer (without .clip), DO create it as a real bottom reference raster layer.
            const bool isRoomHost = (myUid != 0 && myUid == client_.hostUserId());
            if ((rl.treePath == "__BASE_PREVIEW__" &&
                 (rl.ownerUserId == myUid ||
                  isRoomHost ||
                  projectFileIncoming_.load(std::memory_order_acquire) ||
                  matchedLocalClipProject_)) ||
                skipNativeRoomLayers_.count(rl.layerId) > 0) {
                bool firstSeen = skipNativeRoomLayers_.insert(rl.layerId).second;
                if (firstSeen && (rl.ownerUserId == myUid || isRoomHost)) {
                    // Only build/upload preview if importExisting queued preview sources (NEVER overwrite on Host rejoin!)
                    bool hasPreviewSources = false;
                    {
                        std::lock_guard<std::mutex> plk(sendQueueMutex_);
                        hasPreviewSources = !previewSourceQueue_.empty();
                    }
                    if (hasPreviewSources) {
                        alreadyBound = true;
                        metaPtr = 1; // sentinel: trigger startPacedBasePreviewBuild
                    } else {
                        continue;
                    }
                } else {
                    continue;
                }
            }
            // Never resurrect a layer the user intentionally deleted in CSP!
            if (!alreadyBound && locallyDeletedRoomLayers_.count(rl.layerId) > 0) {
                continue;
            }
            // If a teammate's layer was popped by Ctrl+Z, wait until 1.8s after user finishes pressing Ctrl+Z
            // so pre-room strokes can be undone freely without hitting a recreated-layer wall!
            if (!alreadyBound && deferredUndoRestoreLayers_.count(rl.layerId) > 0) {
                if (sinceUndoMs < 1800ULL) {
                    continue;
                }
                deferredUndoRestoreLayers_.erase(rl.layerId);
                deferredRemoteWriteLayers_.insert(rl.layerId);
            }
            auto it = alreadyBound ? roomToDirect_.end() : roomToDirect_.find(rl.layerId);
            if (it != roomToDirect_.end()) {
                alreadyBound = true;
                metaPtr  = it->second.nativePtr;
                metaCtrl = it->second.nativeCtrl;
                isMetaFolder = it->second.isFolder;

                // RTT self-revert guard: if we just pushed a local visibility/opacity/metadata edit,
                // do NOT overwrite CSP back to the stale pre-echo room state while the server echo is in flight!
                bool skipStaleMeta = false;
                if (it->second.localMetaPendingUntilTick != 0) {
                    const bool echoMatched =
                        (it->second.lastVisible == rl.visible) &&
                        (it->second.lastOpacity == rl.opacity) &&
                        (it->second.lastBlendMode == rlBlend) &&
                        (it->second.lastClippingMask == rl.clippingMask) &&
                        (it->second.lastLocked == rl.locked) &&
                        (it->second.lastMaskVisible == rl.maskVisible) &&
                        (rl.name.empty() || it->second.nativeNameUtf8 == rl.name) &&
                        (it->second.lastParentLayerId == rl.parentLayerId);
                    if (echoMatched || metaNowTick >= it->second.localMetaPendingUntilTick) {
                        it->second.localMetaPendingUntilTick = 0;
                    } else {
                        skipStaleMeta = true;
                    }
                }

                if (!skipStaleMeta) {
                    if (it->second.lastVisible != rl.visible) {
                        it->second.lastVisible = rl.visible;
                        needVisUpdate = true;
                    }
                    if (it->second.lastOpacity != rl.opacity) {
                        it->second.lastOpacity = rl.opacity;
                        needOpUpdate = true;
                    }
                    if (it->second.lastBlendMode != rlBlend) {
                        it->second.lastBlendMode = rlBlend;
                        needBlendUpdate = true;
                    }
                    if (it->second.lastClippingMask != rl.clippingMask) {
                        it->second.lastClippingMask = rl.clippingMask;
                        needClipUpdate = true;
                    }
                    if (it->second.lastLocked != rl.locked) {
                        it->second.lastLocked = rl.locked;
                        needLockUpdate = true;
                    }
                    if (it->second.lastMaskVisible != rl.maskVisible) {
                        it->second.lastMaskVisible = rl.maskVisible;
                        needMaskVisUpd = true;
                    }
                    // Only sync name if a teammate explicitly renamed the layer in the room
                    if (!rl.name.empty() && it->second.nativeNameUtf8 != rl.name) {
                        it->second.nativeNameUtf8 = rl.name;
                        needNameUpdate = true;
                    }
                    if (it->second.lastParentLayerId != rl.parentLayerId) {
                        layerOrderSync_.markRemoteLayerBound();
                    }
                }
            } else if (creatingNativeForRoom_.count(rl.layerId) > 0) {
                alreadyBound = true;
            }
        }

        if (needVisUpdate || needOpUpdate || needBlendUpdate || needClipUpdate ||
            needLockUpdate || needMaskVisUpd || needNameUpdate) {
            bool targetVis   = rl.visible;
            uint8_t targetOp = rl.opacity;
            uint8_t targetBm = rlBlend;
            bool targetClip  = rl.clippingMask;
            bool targetLock  = rl.locked;
            bool targetMaskV = rl.maskVisible;
            std::string targetName = rl.name;
            uint32_t metaRid = rl.layerId;
            if (needVisUpdate) {
                writeUiLog("remoteMeta: rid=" + std::to_string(metaRid) +
                           " vis=" + std::to_string(targetVis ? 1 : 0) +
                           " folder=" + std::to_string(isMetaFolder ? 1 : 0));
            }
            CspProcessBridge::instance().runOnCspMainThread([this, syncSessionGen, boundDocSnapForSync,
                                                             metaPtr, metaCtrl, isMetaFolder, needVisUpdate, targetVis,
                                                             needOpUpdate, targetOp, needBlendUpdate, targetBm,
                                                             needClipUpdate, targetClip, needLockUpdate, targetLock,
                                                             needMaskVisUpd, targetMaskV, needNameUpdate, targetName]() {
                if (syncSessionGen != directSessionGen_.load(std::memory_order_acquire) ||
                    !directRasterMode_ || !client_.isConnected()) {
                    return;
                }
                auto& direct = CspDirectRasterBridge::instance();
                auto& native = CspNativeBridge::instance();
                if (boundDocSnapForSync != 0 && native.getCurrentDocumentRootPtr() != boundDocSnapForSync) {
                    return;
                }
                if (needVisUpdate) {
                    direct.setNativeLayerVisibleOnMainThread(metaPtr, metaCtrl, targetVis);
                }
                if (needOpUpdate) {
                    direct.setNativeLayerOpacityOnMainThread(metaPtr, metaCtrl, targetOp);
                }
                if (needBlendUpdate) {
                    direct.setNativeLayerBlendModeOnMainThread(metaPtr, metaCtrl, targetBm);
                }
                if (needClipUpdate) {
                    direct.setNativeLayerClippingMaskOnMainThread(metaPtr, metaCtrl, targetClip);
                }
                if (needLockUpdate) {
                    direct.setNativeLayerLockedOnMainThread(metaPtr, metaCtrl, targetLock);
                }
                if (needMaskVisUpd) {
                    direct.setNativeLayerMaskVisibleOnMainThread(metaPtr, metaCtrl, targetMaskV);
                }
                if (needNameUpdate && !targetName.empty()) {
                    direct.setNativeLayerNameOnMainThread(metaPtr, metaCtrl, utf8ToWide(targetName));
                }
                // If a Layer Folder's visibility/opacity/blend changed, also notify its child raster layers
                // so CSP immediately recomposites the canvas, and refresh CSP's Layer Palette UI!
                if (isMetaFolder && (needVisUpdate || needOpUpdate || needBlendUpdate)) {
                    auto allL = native.listAllLayersRecursive();
                    std::unordered_set<uintptr_t> affectedFolders;
                    affectedFolders.insert(metaPtr);
                    for (const auto& l : allL) {
                        if (affectedFolders.count(l.parentPtr) > 0) {
                            if (l.isGroup) {
                                affectedFolders.insert(l.ptr);
                            } else if (l.ptr != 0 && l.ptrRef != 0) {
                                direct.notifyLayerChangedOnMainThread(l.ptr, l.ptrRef);
                            }
                        }
                    }
                }
                if (HWND mainHwnd = native.getNativeMainWindow(); mainHwnd && IsWindow(mainHwnd)) {
                    RedrawWindow(mainHwnd, nullptr, nullptr, RDW_INVALIDATE | RDW_ALLCHILDREN);
                }
            });
        }
        if (alreadyBound) {
            if (metaPtr == 1 && rl.treePath == "__BASE_PREVIEW__") {
                startPacedBasePreviewBuild(rl.layerId, cw, ch);
            }
            continue;
        }

        // Check if this room layer corresponds to a native CSP layer the user just created locally!
        if (rl.ownerUserId == myUid) {
            uintptr_t uPtr = 0, uCtrl = 0;
            std::string uTargetName = rl.name;
            bool needNativeRename = false;
            bool needInitialUpload = false;
            bool matchedUserLocal = false;
            {
                std::lock_guard<std::mutex> lk(directSyncMutex_);
                if (!pendingUserNativeLayers_.empty()) {
                    // Prefer exact (isFolder + treePath) match so folders and raster layers NEVER cross-match!
                    auto matchIt = pendingUserNativeLayers_.end();
                    if (!rl.treePath.empty()) {
                        for (auto it = pendingUserNativeLayers_.begin(); it != pendingUserNativeLayers_.end(); ++it) {
                            if (it->isFolder == rl.isFolder && it->treePath == rl.treePath) {
                                matchIt = it;
                                break;
                            }
                        }
                    }
                    if (matchIt == pendingUserNativeLayers_.end()) {
                        for (auto it = pendingUserNativeLayers_.begin(); it != pendingUserNativeLayers_.end(); ++it) {
                            if (it->isFolder == rl.isFolder) {
                                matchIt = it;
                                break;
                            }
                        }
                    }
                    if (matchIt != pendingUserNativeLayers_.end()) {
                        PendingLocalNativeLayer entry = *matchIt;
                        pendingUserNativeLayers_.erase(matchIt);
                        pendingUserNativePtrs_.erase(entry.ptr);
                        uPtr  = entry.ptr;
                        uCtrl = entry.ptrRef;
                        needNativeRename  = (!uTargetName.empty() && entry.nameUtf8 != uTargetName);
                        needInitialUpload = (!rl.isFolder && pendingInitialPushPtrs_.erase(uPtr) > 0);

                        DirectLayerBinding b;
                        b.roomLayerId       = rl.layerId;
                        b.nativePtr         = uPtr;
                        b.nativeCtrl        = uCtrl;
                        b.nativeNameUtf8    = uTargetName;
                        b.isFolder          = rl.isFolder;
                        b.lastParentLayerId = rl.parentLayerId;
                        // Lazy-allocated on first non-empty read/write (saves 70MB/layer on 5000x3541 projects!)
                        b.lastVisible       = rl.visible;
                        b.lastLocked        = rl.locked;
                        b.lastClippingMask  = rl.clippingMask;
                        b.lastMaskVisible   = rl.maskVisible;
                        b.lastOpacity       = rl.opacity;
                        b.lastBlendMode     = rlBlend;
                        roomToDirect_[rl.layerId] = std::move(b);
                        directPtrToRoom_[uPtr]    = rl.layerId;
                        if (!rl.isFolder) initialDirectPushDone_ = false;
                        matchedUserLocal          = true;
                    }
                }
            }
            if (matchedUserLocal) {
                const uint64_t localBindSessionGen = directSessionGen_.load(std::memory_order_acquire);
                // Only rename when CSP gave it a generic default name ("图层 N"); never touch custom names!
                CspProcessBridge::instance().runOnCspMainThread([this, localBindSessionGen, uPtr, uCtrl, uTargetName,
                                                                 needNativeRename, boundDocSnapForSync]() {
                    if (localBindSessionGen != directSessionGen_.load(std::memory_order_acquire) ||
                        !directRasterMode_ || !client_.isConnected()) {
                        return;
                    }
                    if (needNativeRename) {
                        CspDirectRasterBridge::instance().setNativeLayerNameOnMainThread(uPtr, uCtrl, utf8ToWide(uTargetName));
                    }
                    // Preserve the creator's exact native CSP position (e.g., if created between existing layers)
                    // rather than yanking it to the top of the stack!
                    auto& native = CspNativeBridge::instance();
                    if (boundDocSnapForSync != 0 && native.getCurrentDocumentRootPtr() != boundDocSnapForSync) {
                        return;
                    }
                    auto allNow = native.listAllLayersRecursive();
                    auto curRoomLayers = client_.getLayerList();
                    std::vector<uint32_t> cspBoundOrder;
                    std::vector<uint32_t> roomBoundOrder;
                    std::vector<uint32_t> orderToSend;
                    {
                        std::lock_guard<std::mutex> lk(directSyncMutex_);
                        for (const auto& nl : allNow) {
                            auto dIt = directPtrToRoom_.find(nl.ptr);
                            if (dIt != directPtrToRoom_.end()) {
                                cspBoundOrder.push_back(dIt->second);
                            }
                        }
                        std::unordered_set<uint32_t> boundSet(cspBoundOrder.begin(), cspBoundOrder.end());
                        for (const auto& rLayer : curRoomLayers) {
                            if (boundSet.count(rLayer.layerId) > 0) {
                                roomBoundOrder.push_back(rLayer.layerId);
                            }
                        }
                        if (layerOrderSync_.recordLocalNewLayerPosition(cspBoundOrder, roomBoundOrder, GetTickCount64())) {
                            for (const auto& rLayer : curRoomLayers) {
                                if (rLayer.treePath == "__BASE_PREVIEW__") orderToSend.push_back(rLayer.layerId);
                            }
                            for (uint32_t id : cspBoundOrder) orderToSend.push_back(id);
                        }
                    }
                    if (!orderToSend.empty()) {
                        client_.sendReorderLayers(orderToSend);
                    }
                });
                if (needInitialUpload) {
                    {
                        std::lock_guard<std::mutex> lk(sendQueueMutex_);
                        initialUploadQueue_.push_back({rl.layerId, uPtr});
                    }
                    pumpNextInitialUpload();
                }
                continue;
            }
        }

        // 0. Auto-Reconnect 1:1 Native Layer Re-binder: if we just auto-reconnected to the same room,
        //    reclaim our existing native CSP layer pointer verbatim with ZERO duplicate layers created!
        ReconnectSavedLayer savedMatch{};
        bool hasSavedReconnect = false;
        {
            std::lock_guard<std::mutex> lk(directSyncMutex_);
            auto rIt = reconnectSavedLayers_.find(rl.layerId);
            if (rIt != reconnectSavedLayers_.end()) {
                savedMatch = std::move(rIt->second);
                reconnectSavedLayers_.erase(rIt);
                creatingNativeForRoom_.insert(rl.layerId);
                hasSavedReconnect = true;
            }
        }
        if (hasSavedReconnect) {
            const uint32_t targetRid = rl.layerId;
            const bool isOwnLayerNow = (rl.ownerUserId == myUid) || savedMatch.wasOwnLayer;
            const bool initVis       = rl.visible;
            const bool initClip      = rl.clippingMask;
            const bool initLock      = rl.locked;
            const bool initMaskVis   = rl.maskVisible;
            const uint8_t initOp     = rl.opacity;
            const uint8_t initBm     = rlBlend;
            const std::string roomName = rl.name;
            const uint64_t sessionGen = directSessionGen_.load(std::memory_order_acquire);
            auto savedShared = std::make_shared<ReconnectSavedLayer>(std::move(savedMatch));
            HWND uiHwnd = hwnd_;

            CspProcessBridge::instance().runOnCspMainThread([this, sessionGen, targetRid, isOwnLayerNow, initVis, initClip,
                                                             initLock, initMaskVis, initOp, initBm, roomName,
                                                             savedShared, uiHwnd]() {
                if (sessionGen != directSessionGen_.load(std::memory_order_acquire) ||
                    !directRasterMode_ || !client_.isConnected()) {
                    std::lock_guard<std::mutex> lk(directSyncMutex_);
                    creatingNativeForRoom_.erase(targetRid);
                    return;
                }
                auto& native = CspNativeBridge::instance();
                auto allLayers = native.listAllLayersRecursive();
                NativeCspLayerInfo aliveInfo{};
                bool stillAlive = false;
                for (const auto& l : allLayers) {
                    if (l.ptr == savedShared->nativePtr && l.ptr != 0) {
                        aliveInfo = l;
                        stillAlive = true;
                        break;
                    }
                }
                bool needDeferredFlush = false;
                {
                    std::lock_guard<std::mutex> lk(directSyncMutex_);
                    creatingNativeForRoom_.erase(targetRid);
                    if (stillAlive && directPtrToRoom_.find(aliveInfo.ptr) == directPtrToRoom_.end()) {
                        DirectLayerBinding b;
                        b.roomLayerId      = targetRid;
                        b.nativePtr        = aliveInfo.ptr;
                        b.nativeCtrl       = aliveInfo.ptrRef;
                        b.nativeNameUtf8    = !roomName.empty() ? roomName : savedShared->nativeNameUtf8;
                        b.isFolder          = savedShared->isFolder;
                        b.lastParentLayerId = savedShared->lastParentLayerId;
                        b.lastVisible       = initVis;
                        b.lastLocked        = initLock;
                        b.lastClippingMask  = initClip;
                        b.lastMaskVisible   = initMaskVis;
                        b.lastOpacity       = initOp;
                        b.lastBlendMode     = initBm;
                        b.undoGuard         = std::move(savedShared->undoGuard);
                        if (b.isFolder) {
                            // Folders have no raster pixels
                        } else if (isOwnLayerNow) {
                            // Keep pre-disconnect baseline so any strokes drawn offline auto-upload!
                            b.lastSyncedRGBA = std::move(savedShared->lastSyncedRGBA);
                            b.prevExtL = savedShared->prevExtL;
                            b.prevExtT = savedShared->prevExtT;
                            b.prevExtR = savedShared->prevExtR;
                            b.prevExtB = savedShared->prevExtB;
                            initialDirectPushDone_ = false;
                        } else {
                            // Teammate layer: pull latest room pixels drawn while we were offline!
                            needDeferredFlush = true;
                        }
                        roomToDirect_[targetRid]        = std::move(b);
                        directPtrToRoom_[aliveInfo.ptr] = targetRid;
                        deferredRemoteWriteLayers_.erase(targetRid);
                    }
                }
                if (needDeferredFlush) {
                    flushDeferredRemoteLayerDirect(targetRid);
                }
                if (IsWindow(uiHwnd)) {
                    PostMessageW(uiHwnd, WM_APP_LAYERS_DIRTY, 0, 0);
                }
            });
            continue;
        }

        // Folder-first creation: if this layer/subfolder belongs to a parent Layer Folder that hasn't bound yet,
        // wait one tick so the parent folder is created first and this child lands directly inside it!
        uintptr_t targetParentNativePtr  = 0;
        uintptr_t targetParentNativeCtrl = 0;
        if (rl.parentLayerId != 0) {
            bool parentExistsInRoom = false;
            for (const auto& cand : roomLayers) {
                if (cand.layerId == rl.parentLayerId && cand.isFolder) {
                    parentExistsInRoom = true;
                    break;
                }
            }
            if (parentExistsInRoom) {
                std::lock_guard<std::mutex> lk(directSyncMutex_);
                auto pIt = roomToDirect_.find(rl.parentLayerId);
                if (pIt != roomToDirect_.end()) {
                    targetParentNativePtr  = pIt->second.nativePtr;
                    targetParentNativeCtrl = pIt->second.nativeCtrl;
                } else if (skipNativeRoomLayers_.count(rl.parentLayerId) == 0 &&
                           locallyDeletedRoomLayers_.count(rl.parentLayerId) == 0) {
                    // Wait for parent folder to finish binding on next tick!
                    continue;
                }
            }
        }

        // Defer creating another peer's native layer while the user is actively holding LBUTTON drawing a stroke
        // (checked both here to avoid wasted main-thread posts and again inside the main-thread lambda!)
        const bool isOwnLayer = (rl.ownerUserId == myUid);
        if (!isOwnLayer && (GetAsyncKeyState(VK_LBUTTON) & 0x8000) != 0) {
            continue;
        }

        // Otherwise, bind first own layer to current native raster layer, OR create a new native CSP layer/folder!
        bool bindExistingFirstOwn = false;
        {
            std::lock_guard<std::mutex> lk(directSyncMutex_);
            creatingNativeForRoom_.insert(rl.layerId);
            bindExistingFirstOwn = (!rl.isFolder && isOwnLayer && roomToDirect_.empty());
        }

        uint32_t targetRid       = rl.layerId;
        bool isFolderLayer       = rl.isFolder;
        uint32_t targetParentRid = rl.parentLayerId;
        bool initVis             = rl.visible;
        bool initClip            = rl.clippingMask;
        bool initLock            = rl.locked;
        bool initMaskVis         = rl.maskVisible;
        uint8_t initOp           = rl.opacity;
        uint8_t initBm           = rlBlend;
        std::string creatorNick  = findPeerNick(rl.ownerUserId);
        std::string roomName     = rl.name;
        std::string targetPath   = rl.treePath;
        HWND uiHwnd              = hwnd_;
        const uint64_t sessionGen = directSessionGen_.load(std::memory_order_acquire);

        const bool posted = CspProcessBridge::instance().runOnCspMainThread([this, targetRid, isOwnLayer, isFolderLayer, targetParentRid,
                                                         targetParentNativePtr, targetParentNativeCtrl,
                                                         initVis, initClip, initLock,
                                                         initMaskVis, initOp, initBm, creatorNick, roomName,
                                                         targetPath, bindExistingFirstOwn,
                                                         cw, ch, uiHwnd, sessionGen, boundDocSnapForSync]() {
            if (sessionGen != directSessionGen_.load(std::memory_order_acquire)) return;
            auto& native = CspNativeBridge::instance();
            auto& direct = CspDirectRasterBridge::instance();

            if ((boundDocSnapForSync != 0 && native.getCurrentDocumentRootPtr() != boundDocSnapForSync) ||
                (!isOwnLayer && (GetAsyncKeyState(VK_LBUTTON) & 0x8000) != 0)) {
                std::lock_guard<std::mutex> lk(directSyncMutex_);
                creatingNativeForRoom_.erase(targetRid);
                return;
            }

            NativeCspLayerInfo boundInfo{};
            bool gotBound = false;
            bool boundByTreePath = false;
            bool skipUncreatableFolder = false;

            // 1. Existing .clip project 1:1 Tree-Path Matcher (binds existing raster layers & folders
            //    verbatim with ZERO duplicates when both CSP artists open the same .clip base project!)
            if (!targetPath.empty()) {
                auto allLayers = native.listAllLayersRecursive();
                std::lock_guard<std::mutex> lk(directSyncMutex_);
                for (const auto& l : allLayers) {
                    if (l.isGroup == isFolderLayer && !isPaperLayerName(l.nameUtf8) && l.treePath == targetPath &&
                        directPtrToRoom_.find(l.ptr) == directPtrToRoom_.end() &&
                        (isFolderLayer || direct.isWritableRasterLayer(l.ptr, cw, ch))) {
                        boundInfo       = l;
                        gotBound        = true;
                        boundByTreePath = true;
                        break;
                    }
                }
            }

            // 1b. Exact custom name match for returning Host/peer when treePath sibling index shifted
            if (!gotBound && isOwnLayer && !roomName.empty() &&
                !(isFolderLayer ? isDefaultCspFolderName(roomName) : isDefaultCspLayerName(roomName))) {
                auto allLayers = native.listAllLayersRecursive();
                std::lock_guard<std::mutex> lk(directSyncMutex_);
                for (const auto& l : allLayers) {
                    if (l.isGroup == isFolderLayer && !isPaperLayerName(l.nameUtf8) && l.nameUtf8 == roomName &&
                        directPtrToRoom_.find(l.ptr) == directPtrToRoom_.end() &&
                        (isFolderLayer || direct.isWritableRasterLayer(l.ptr, cw, ch))) {
                        boundInfo       = l;
                        gotBound        = true;
                        boundByTreePath = true;
                        break;
                    }
                }
            }

            if (!gotBound && bindExistingFirstOwn) {
                uintptr_t skipPaperPtr = 0;
                {
                    std::lock_guard<std::mutex> lk(directSyncMutex_);
                    skipPaperPtr = autoPaperLayerPtr_;
                }
                // Canvas-protection guard: ONLY bind an existing CSP layer via bindExistingFirstOwn if that
                // CSP layer is EMPTY (or room layer has zero pixels) — NEVER hijack & overwrite an unrelated
                // non-empty artwork layer in a user's existing .clip project!
                auto isLayerBlankOrRoomEmpty = [&](uintptr_t layerPtr) -> bool {
                    int exL = 0, exT = 0, exR = 0, exB = 0;
                    if (direct.getNativeLayerExtentRect(layerPtr, cw, ch, exL, exT, exR, exB) &&
                        (exR <= exL || exB <= exT)) {
                        return true; // Native CSP layer is blank -> safe to bind
                    }
                    bool roomHasPixels = false;
                    client_.withCanvas([&](const CanvasEngine& eng) {
                        if (const Layer* rlObj = eng.findLayer(targetRid)) {
                            const uint32_t* p32 = reinterpret_cast<const uint32_t*>(rlObj->rgba.data());
                            const size_t nPx = rlObj->rgba.size() / 4;
                            for (size_t i = 0; i < nPx; ++i) {
                                if ((p32[i] >> 24) != 0) { roomHasPixels = true; break; }
                            }
                        }
                    });
                    return !roomHasPixels;
                };
                NativeCspLayerInfo cur{};
                if (native.getCurrentLayer(cur) && cur.ptr != skipPaperPtr &&
                    !cur.isGroup &&
                    !isPaperLayerName(cur.nameUtf8) &&
                    direct.isWritableRasterLayer(cur.ptr, cw, ch) &&
                    isLayerBlankOrRoomEmpty(cur.ptr)) {
                    boundInfo = cur;
                    gotBound  = true;
                } else {
                    auto allLayers = native.listAllLayersRecursive();
                    for (int i = static_cast<int>(allLayers.size()) - 1; i >= 0; --i) {
                        if (allLayers[i].ptr != skipPaperPtr &&
                            !allLayers[i].isGroup &&
                            !isPaperLayerName(allLayers[i].nameUtf8) &&
                            direct.isWritableRasterLayer(allLayers[i].ptr, cw, ch) &&
                            isLayerBlankOrRoomEmpty(allLayers[i].ptr)) {
                            boundInfo = allLayers[i];
                            gotBound  = true;
                            break;
                        }
                    }
                }
            }

            if (!gotBound) {
                if (isFolderLayer && !native.canCreateNativeFolder()) {
                    skipUncreatableFolder = true;
                    writeUiLog("syncDirect: skipping remote folder rid=" + std::to_string(targetRid) +
                               " (native createFolder command not located on this CSP build)");
                } else {
                    NativeCspLayerInfo prevLayer{};
                    bool hadPrev = native.getCurrentLayer(prevLayer);
                    auto before  = native.listAllLayersRecursive();
                    std::unordered_set<uintptr_t> beforeSet;
                    bool prevInFolder = false;
                    NativeCspLayerInfo rootAnchor{};
                    bool hasRootAnchor = false;
                    for (const auto& l : before) {
                        beforeSet.insert(l.ptr);
                        if (hadPrev && l.ptr == prevLayer.ptr) {
                            prevInFolder = (l.isGroup || l.depth > 0);
                        }
                        // Track topmost root-level non-folder layer so root-level remote layers/folders
                        // are created cleanly at root level instead of getting trapped inside a local folder!
                        if (l.depth == 0 && !l.isGroup && l.ptr != 0 && l.ptrRef != 0) {
                            rootAnchor = l;
                            hasRootAnchor = true;
                        }
                    }

                    auto doCreate = [&]() {
                        bool restoredFolderOpen = false;
                        bool prevTargetFolderOpen = true;
                        if (targetParentNativePtr != 0 && targetParentNativeCtrl != 0) {
                            for (const auto& l : before) {
                                if (l.ptr == targetParentNativePtr && l.isGroup) {
                                    prevTargetFolderOpen = l.isGroupOpen;
                                    restoredFolderOpen = true;
                                    break;
                                }
                            }
                            native.setNativeFolderOpen(targetParentNativePtr, true);
                            NativeCspLayerInfo pSel{};
                            pSel.ptr    = targetParentNativePtr;
                            pSel.ptrRef = targetParentNativeCtrl;
                            native.selectNativeLayer(pSel, true);
                        } else if (!isOwnLayer && prevInFolder && hasRootAnchor) {
                            native.selectNativeLayer(rootAnchor, true);
                        }

                        const bool createdOk = isFolderLayer
                            ? native.createNativeFolder()
                            : native.createNativeLayer();
                        if (createdOk) {
                            NativeCspLayerInfo curAfter{};
                            if (native.getCurrentLayer(curAfter) && curAfter.ptr != 0 &&
                                curAfter.isGroup == isFolderLayer &&
                                beforeSet.find(curAfter.ptr) == beforeSet.end()) {
                                boundInfo = curAfter;
                                gotBound  = true;
                            } else {
                                auto after = native.listAllLayersRecursive();
                                for (const auto& l : after) {
                                    if (l.isGroup == isFolderLayer && beforeSet.find(l.ptr) == beforeSet.end()) {
                                        boundInfo = l;
                                        gotBound  = true;
                                        break;
                                    }
                                }
                            }
                            // Safety fallback: if a root-level remote layer/folder still landed inside a local folder
                            // (e.g., all root items were folders), step it out to root level (depth == 0)!
                            if (!isOwnLayer && targetParentNativePtr == 0 && gotBound && boundInfo.ptr != 0) {
                                auto findPos = [&](uintptr_t ptr) -> std::pair<int, int> {
                                    auto all = native.listAllLayersRecursive();
                                    for (int i = 0; i < static_cast<int>(all.size()); ++i) {
                                        if (all[i].ptr == ptr) return {i, all[i].depth};
                                    }
                                    return {-1, 0};
                                };
                                auto pos = findPos(boundInfo.ptr);
                                for (int step = 0; step < 16 && pos.second > 0; ++step) {
                                    if (!native.moveNativeLayerUp()) break;
                                    auto nextPos = findPos(boundInfo.ptr);
                                    if (nextPos == pos) break;
                                    pos = nextPos;
                                }
                            }
                        }
                        if (restoredFolderOpen && !prevTargetFolderOpen) {
                            native.setNativeFolderOpen(targetParentNativePtr, false);
                        }
                        if (!isOwnLayer) {
                            restoreNativeLayerSelection(native, prevLayer, targetRid);
                        }
                    };

                    if (!isOwnLayer) {
                        // Temporarily suppress CSP SubmitUndo (~1ms) so teammate layer creation NEVER pollutes Ctrl+Z!
                        direct.runWithoutCspUndoOnMainThread(doCreate);
                    } else {
                        doCreate();
                    }
                }
            }

            // Protect existing .clip project layers: if Host's first existing layer ALREADY has a custom
            // name (e.g. "人物线稿"), preserve it verbatim and sync it to the room instead of overwriting!
            bool preserveExistingCustomName = false;
            if (gotBound && boundInfo.ptr != 0 && boundInfo.ptrRef != 0) {
                if (boundByTreePath) {
                    // Already matched 1:1 to existing .clip layer — keep its exact name!
                    if (!roomName.empty()) boundInfo.nameUtf8 = roomName;
                } else if (bindExistingFirstOwn && !isDefaultCspLayerName(boundInfo.nameUtf8)) {
                    preserveExistingCustomName = true;
                } else {
                    std::string targetName = !roomName.empty()
                        ? roomName
                        : ((isFolderLayer ? "文件夹 " : "图层 ") + std::to_string(targetRid) + " (" + creatorNick + ")");
                    if (direct.setNativeLayerNameOnMainThread(boundInfo.ptr, boundInfo.ptrRef, utf8ToWide(targetName))) {
                        boundInfo.nameUtf8 = targetName;
                    }
                }
                if (!initVis) direct.setNativeLayerVisibleOnMainThread(boundInfo.ptr, boundInfo.ptrRef, false);
                if (initOp != 255) direct.setNativeLayerOpacityOnMainThread(boundInfo.ptr, boundInfo.ptrRef, initOp);
                if (initBm != 0) direct.setNativeLayerBlendModeOnMainThread(boundInfo.ptr, boundInfo.ptrRef, initBm);
                if (initClip) direct.setNativeLayerClippingMaskOnMainThread(boundInfo.ptr, boundInfo.ptrRef, true);
                if (initLock) direct.setNativeLayerLockedOnMainThread(boundInfo.ptr, boundInfo.ptrRef, true);
                if (initMaskVis) direct.setNativeLayerMaskVisibleOnMainThread(boundInfo.ptr, boundInfo.ptrRef, true);
            }
            if (preserveExistingCustomName) {
                for (const auto& m : client_.getLayerList()) {
                    if (m.layerId == targetRid && m.name != boundInfo.nameUtf8) {
                        LayerMeta upd = m;
                        upd.name = boundInfo.nameUtf8;
                        client_.sendUpdateLayer(upd);
                        break;
                    }
                }
            }

            // Determine actual bound parent room ID in CSP after creation
            uint32_t actualParentRid = 0;
            if (gotBound && boundInfo.ptr != 0) {
                auto allAfter = native.listAllLayersRecursive();
                uintptr_t actParentPtr = 0;
                for (const auto& l : allAfter) {
                    if (l.ptr == boundInfo.ptr) {
                        actParentPtr = l.parentPtr;
                        break;
                    }
                }
                if (actParentPtr != 0) {
                    std::lock_guard<std::mutex> lk(directSyncMutex_);
                    auto pIt = directPtrToRoom_.find(actParentPtr);
                    if (pIt != directPtrToRoom_.end()) {
                        auto rIt = roomToDirect_.find(pIt->second);
                        if (rIt != roomToDirect_.end() && rIt->second.isFolder) {
                            actualParentRid = pIt->second;
                        }
                    }
                }
            }

            bool needDeferredFlush = false;
            uintptr_t docRootNow = native.getCurrentDocumentRootPtr();
            {
                std::lock_guard<std::mutex> lk(directSyncMutex_);
                creatingNativeForRoom_.erase(targetRid);
                if (skipUncreatableFolder) {
                    skipNativeRoomLayers_.insert(targetRid);
                } else if (gotBound && boundInfo.ptr != 0) {
                    if (boundDocRootPtr_ == 0 && docRootNow != 0) {
                        boundDocRootPtr_ = docRootNow;
                    }
                    DirectLayerBinding b;
                    b.roomLayerId       = targetRid;
                    b.nativePtr         = boundInfo.ptr;
                    b.nativeCtrl        = boundInfo.ptrRef;
                    b.nativeNameUtf8    = boundInfo.nameUtf8;
                    b.isFolder          = isFolderLayer;
                    b.lastParentLayerId = actualParentRid;
                    b.lastVisible       = initVis;
                    b.lastLocked        = initLock;
                    b.lastClippingMask  = initClip;
                    b.lastMaskVisible   = initMaskVis;
                    b.lastOpacity       = initOp;
                    b.lastBlendMode     = initBm;
                    roomToDirect_[targetRid]         = std::move(b);
                    directPtrToRoom_[boundInfo.ptr]  = targetRid;
                    if (!isFolderLayer && (deferredRemoteWriteLayers_.erase(targetRid) > 0 || !isOwnLayer)) {
                        needDeferredFlush = true;
                    }
                    if (!isOwnLayer || actualParentRid != targetParentRid) {
                        layerOrderSync_.markRemoteLayerBound();
                    }
                    if (isOwnLayer && !isFolderLayer) {
                        initialDirectPushDone_ = false;
                    }
                }
            }

            if (needDeferredFlush) {
                flushDeferredRemoteLayerDirect(targetRid);
            }
            if (IsWindow(uiHwnd)) {
                PostMessageW(uiHwnd, WM_APP_LAYERS_DIRTY, 0, 0);
            }
        });
        if (!posted) {
            std::lock_guard<std::mutex> lk(directSyncMutex_);
            creatingNativeForRoom_.erase(targetRid);
        }
    }
}

void TeaDrawWindow::queueFailedRemoteWriteLocked(uint32_t layerId, uint16_t x, uint16_t y, uint16_t w, uint16_t h, int attempts) {
    if (w == 0 || h == 0) return;
    // Coalesce identical or nearby retry rects on the same layer so deferred queues stay compact
    const int rx1 = static_cast<int>(x) + w;
    const int ry1 = static_cast<int>(y) + h;
    for (auto& existing : failedRemoteWriteRects_) {
        if (existing.layerId != layerId) continue;
        const int ex1 = static_cast<int>(existing.x) + existing.w;
        const int ey1 = static_cast<int>(existing.y) + existing.h;
        if (static_cast<int>(x) <= ex1 + 32 && static_cast<int>(existing.x) <= rx1 + 32 &&
            static_cast<int>(y) <= ey1 + 32 && static_cast<int>(existing.y) <= ry1 + 32) {
            const uint16_t nx0 = std::min(existing.x, x);
            const uint16_t ny0 = std::min(existing.y, y);
            const uint16_t nx1 = static_cast<uint16_t>(std::max(ex1, rx1));
            const uint16_t ny1 = static_cast<uint16_t>(std::max(ey1, ry1));
            const uint16_t nw  = static_cast<uint16_t>(nx1 - nx0);
            const uint16_t nh  = static_cast<uint16_t>(ny1 - ny0);
            if ((nw <= 256 && nh <= 256) || (nx0 == existing.x && ny0 == existing.y && nw == existing.w && nh == existing.h)) {
                existing.x = nx0; existing.y = ny0; existing.w = nw; existing.h = nh;
                existing.attempts = std::max(existing.attempts, attempts);
                return;
            }
        }
    }
    if (failedRemoteWriteRects_.size() < 128) {
        failedRemoteWriteRects_.push_back(FailedRemoteWriteRect{layerId, x, y, w, h, attempts});
    } else {
        // Queue full: merge into existing entry for same layer if present so no dirty region is lost
        for (auto& existing : failedRemoteWriteRects_) {
            if (existing.layerId == layerId) {
                const uint16_t nx0 = std::min(existing.x, x);
                const uint16_t ny0 = std::min(existing.y, y);
                const uint16_t nx1 = static_cast<uint16_t>(std::max(static_cast<int>(existing.x) + existing.w, rx1));
                const uint16_t ny1 = static_cast<uint16_t>(std::max(static_cast<int>(existing.y) + existing.h, ry1));
                existing.x = nx0; existing.y = ny0;
                existing.w = static_cast<uint16_t>(nx1 - nx0);
                existing.h = static_cast<uint16_t>(ny1 - ny0);
                existing.attempts = std::max(existing.attempts, attempts);
                return;
            }
        }
    }
}

void TeaDrawWindow::applyRemoteDirtyRectsToDirectCsp() {
    if (!directRasterMode_ || !client_.isConnected()) return;
    const uint16_t cw = client_.canvasWidth();
    const uint16_t ch = client_.canvasHeight();
    if (cw == 0 || ch == 0) return;

    auto rects = client_.consumeRemoteDirtyRects();
    if (rects.empty()) return;

    // Plan A: While the local user is actively holding pen/mouse down drawing in CSP, defer ALL remote
    // pixel writes & NotifyChange recomposites with ZERO CSP main-thread posts (coalesced & flushed in 0ms on pen-up!).
    if ((GetAsyncKeyState(VK_LBUTTON) & 0x8000) != 0) {
        std::lock_guard<std::mutex> lk(directSyncMutex_);
        for (const auto& dr : rects) {
            if (dr.w == 0 || dr.h == 0) continue;
            if (dr.x + dr.w > cw || dr.y + dr.h > ch) continue;
            if (roomToDirect_.find(dr.layerId) == roomToDirect_.end()) {
                deferredRemoteWriteLayers_.insert(dr.layerId);
            } else {
                queueFailedRemoteWriteLocked(dr.layerId, dr.x, dr.y, dr.w, dr.h, 0);
            }
        }
        return;
    }

    // Show clear non-intrusive status when streaming initial multi-layer artwork so users know it's loading!
    if (rects.size() >= 16 && lastSyncText_ != "正在加载底稿图层...") {
        lastSyncText_ = "正在加载底稿图层...";
        if (hwnd_ && IsWindow(hwnd_)) InvalidateRect(hwnd_, nullptr, FALSE);
    }

    // Group discrete dirty rects by layerId so each layer batch triggers NotifyChange only ONCE!
    std::unordered_map<uint32_t, std::vector<LayerDirtyRect>> byLayer;
    for (const auto& dr : rects) {
        if (dr.w == 0 || dr.h == 0) continue;
        if (dr.x + dr.w > cw || dr.y + dr.h > ch) continue;
        byLayer[dr.layerId].push_back(dr);
    }

    const uint64_t sessionGen = directSessionGen_.load(std::memory_order_acquire);
    HWND uiHwnd = hwnd_;

    struct BatchItem {
        uint16_t x = 0, y = 0, w = 0, h = 0;
        std::vector<uint8_t> rgba;
    };

    for (auto& kv : byLayer) {
        const uint32_t rid = kv.first;
        const auto& layerRects = kv.second;

        uintptr_t nPtr = 0, nCtrl = 0;
        {
            std::lock_guard<std::mutex> lk(directSyncMutex_);
            auto it = roomToDirect_.find(rid);
            if (it == roomToDirect_.end()) {
                deferredRemoteWriteLayers_.insert(rid);
                continue;
            }
            nPtr  = it->second.nativePtr;
            nCtrl = it->second.nativeCtrl;
        }

        // Batch up to 64 dirty rects per CSP main-thread task so large fills/undos appear cleanly in 1-2 frames
        // instead of crawling block-by-block!
        constexpr size_t kMaxRectsPerBatch = 64;
        for (size_t start = 0; start < layerRects.size(); start += kMaxRectsPerBatch) {
            const size_t end = std::min(start + kMaxRectsPerBatch, layerRects.size());
            auto batch = std::make_shared<std::vector<BatchItem>>();
            batch->reserve(end - start);

            client_.withCanvas([&](const CanvasEngine& engine) {
                const Layer* l = engine.findLayer(rid);
                if (!l || l->rgba.size() != static_cast<size_t>(cw) * ch * 4) return;
                for (size_t i = start; i < end; ++i) {
                    const auto& dr = layerRects[i];
                    BatchItem bi;
                    bi.x = dr.x; bi.y = dr.y; bi.w = dr.w; bi.h = dr.h;
                    bi.rgba.resize(static_cast<size_t>(dr.w) * dr.h * 4);
                    for (uint16_t r = 0; r < dr.h; ++r) {
                        std::memcpy(bi.rgba.data() + static_cast<size_t>(r) * dr.w * 4,
                                    l->rgba.data() + (static_cast<size_t>(dr.y + r) * cw + dr.x) * 4,
                                    static_cast<size_t>(dr.w) * 4);
                    }
                    batch->push_back(std::move(bi));
                }
            });
            if (batch->empty()) continue;

            CspProcessBridge::instance().runOnCspMainThread([this, sessionGen, rid, nPtr, nCtrl, cw, ch, batch, uiHwnd]() {
                if (sessionGen != directSessionGen_.load(std::memory_order_acquire) ||
                    !directRasterMode_ || !client_.isConnected()) {
                    return;
                }
                auto& native = CspNativeBridge::instance();
                auto& direct = CspDirectRasterBridge::instance();

                uintptr_t expectedDoc = 0;
                {
                    std::lock_guard<std::mutex> lk(directSyncMutex_);
                    expectedDoc = boundDocRootPtr_;
                    auto it = roomToDirect_.find(rid);
                    if (it == roomToDirect_.end() || it->second.nativePtr != nPtr || it->second.nativeCtrl != nCtrl) {
                        return;
                    }
                }

                // Document guard: if user switched to another CSP tab, defer without corrupting baseline!
                if (expectedDoc != 0 && native.getCurrentDocumentRootPtr() != expectedDoc) {
                    std::lock_guard<std::mutex> lk(directSyncMutex_);
                    for (const auto& bi : *batch) {
                        queueFailedRemoteWriteLocked(rid, bi.x, bi.y, bi.w, bi.h, 0);
                    }
                    return;
                }

                // Plan A active-stroke guard: if local user touched pen/mouse down before this task ran,
                // defer ALL remote writes until pen-up so CSP's brush thread has zero recomposite contention!
                if ((GetAsyncKeyState(VK_LBUTTON) & 0x8000) != 0) {
                    std::lock_guard<std::mutex> lk(directSyncMutex_);
                    for (const auto& bi : *batch) {
                        queueFailedRemoteWriteLocked(rid, bi.x, bi.y, bi.w, bi.h, 0);
                    }
                    return;
                }

                std::vector<size_t> succeededIdx;
                succeededIdx.reserve(batch->size());
                bool anyFailed = false;
                for (size_t i = 0; i < batch->size(); ++i) {
                    const auto& bi = (*batch)[i];
                    // Fast no-op skip: if local CSP baseline already matches these exact pixels
                    // (e.g. non-conflicting follow-up echo inside the overlap window), skip redundant CSP write!
                    bool alreadyMatches = false;
                    {
                        std::lock_guard<std::mutex> lk(directSyncMutex_);
                        auto it = roomToDirect_.find(rid);
                        if (it != roomToDirect_.end() && it->second.nativePtr == nPtr &&
                            it->second.lastSyncedRGBA.size() == static_cast<size_t>(cw) * ch * 4) {
                            alreadyMatches = true;
                            for (uint16_t r = 0; r < bi.h; ++r) {
                                if (std::memcmp(it->second.lastSyncedRGBA.data() + (static_cast<size_t>(bi.y + r) * cw + bi.x) * 4,
                                                bi.rgba.data() + static_cast<size_t>(r) * bi.w * 4,
                                                static_cast<size_t>(bi.w) * 4) != 0) {
                                    alreadyMatches = false;
                                    break;
                                }
                            }
                        }
                    }
                    if (alreadyMatches) continue;

                    if (direct.writeNativeLayerRectRGBA(nPtr, nCtrl, cw, ch, bi.x, bi.y, bi.w, bi.h, bi.rgba.data(), false)) {
                        succeededIdx.push_back(i);
                    } else {
                        anyFailed = true;
                        writeUiLog("writeNativeLayerRectRGBA failed for layerId=" + std::to_string(rid) +
                                   " rect=(" + std::to_string(bi.x) + "," + std::to_string(bi.y) + "," +
                                   std::to_string(bi.w) + "x" + std::to_string(bi.h) + "), queueing retry!");
                        std::lock_guard<std::mutex> lk(directSyncMutex_);
                        queueFailedRemoteWriteLocked(rid, bi.x, bi.y, bi.w, bi.h, 1);
                    }
                }

                // Single NotifyChange for the entire batch on this layer!
                if (!succeededIdx.empty() && nCtrl != 0) {
                    direct.notifyLayerChangedOnMainThread(nPtr, nCtrl);

                    // Commit lastSyncedRGBA baseline ONLY AFTER CSP write succeeded!
                    std::lock_guard<std::mutex> lk(directSyncMutex_);
                    if (sessionGen == directSessionGen_.load(std::memory_order_acquire)) {
                        auto it = roomToDirect_.find(rid);
                        if (it != roomToDirect_.end() && it->second.nativePtr == nPtr) {
                            auto& b = it->second;
                            if (b.lastSyncedRGBA.size() != static_cast<size_t>(cw) * ch * 4) {
                                b.lastSyncedRGBA.assign(static_cast<size_t>(cw) * ch * 4, 0);
                            }
                            for (size_t idx : succeededIdx) {
                                const auto& bi = (*batch)[idx];
                                b.undoGuard.recordRemoteRect(cw, ch, bi.x, bi.y, bi.w, bi.h,
                                                             b.lastSyncedRGBA, bi.rgba.data());
                                for (uint16_t r = 0; r < bi.h; ++r) {
                                    std::memcpy(b.lastSyncedRGBA.data() + (static_cast<size_t>(bi.y + r) * cw + bi.x) * 4,
                                                bi.rgba.data() + static_cast<size_t>(r) * bi.w * 4,
                                                static_cast<size_t>(bi.w) * 4);
                                }
                                if (b.prevExtR <= b.prevExtL) {
                                    b.prevExtL = bi.x; b.prevExtT = bi.y;
                                    b.prevExtR = bi.x + bi.w; b.prevExtB = bi.y + bi.h;
                                } else {
                                    b.prevExtL = std::min<int>(b.prevExtL, bi.x);
                                    b.prevExtT = std::min<int>(b.prevExtT, bi.y);
                                    b.prevExtR = std::max<int>(b.prevExtR, bi.x + bi.w);
                                    b.prevExtB = std::max<int>(b.prevExtB, bi.y + bi.h);
                                }
                            }
                            ++b.writeSeq;
                        }
                    }
                }

                if (anyFailed && uiHwnd && IsWindow(uiHwnd)) {
                    auto* s = new std::string("同步重试中...");
                    PostMessageW(uiHwnd, WM_APP_PROJECT_PROGRESS, 0, reinterpret_cast<LPARAM>(s));
                }
            });
        }
    }
}

void TeaDrawWindow::retryFailedRemoteWritesDirect() {
    if (!directRasterMode_ || !client_.isConnected()) return;
    // Plan A: Never flush deferred remote writes while user is actively holding pen/mouse down!
    if ((GetAsyncKeyState(VK_LBUTTON) & 0x8000) != 0) return;
    const uint16_t cw = client_.canvasWidth();
    const uint16_t ch = client_.canvasHeight();
    if (cw == 0 || ch == 0) return;

    {
        uintptr_t boundSnap = 0;
        {
            std::lock_guard<std::mutex> lk(directSyncMutex_);
            boundSnap = boundDocRootPtr_;
        }
        if (boundSnap != 0 && CspNativeBridge::instance().getCurrentDocumentRootPtr() != boundSnap) {
            return; // Keep deferred rects untouched with 0 CSP wakeups while user is on another tab!
        }
    }

    std::vector<FailedRemoteWriteRect> batchItems;
    {
        std::lock_guard<std::mutex> lk(directSyncMutex_);
        while (!failedRemoteWriteRects_.empty() && batchItems.size() < 64) {
            batchItems.push_back(failedRemoteWriteRects_.front());
            failedRemoteWriteRects_.pop_front();
        }
    }
    if (batchItems.empty()) return;

    std::unordered_map<uint32_t, std::vector<FailedRemoteWriteRect>> byLayer;
    for (const auto& item : batchItems) {
        if (item.attempts > 5) continue; // Drop permanently stale rect after 5 actual write failures
        if (item.w == 0 || item.h == 0 || item.x + item.w > cw || item.y + item.h > ch) continue;
        byLayer[item.layerId].push_back(item);
    }

    const uint64_t sessionGen = directSessionGen_.load(std::memory_order_acquire);
    HWND uiHwnd = hwnd_;

    struct RetryBufItem {
        FailedRemoteWriteRect meta;
        std::vector<uint8_t>  rgba;
    };

    for (auto& kv : byLayer) {
        const uint32_t rid = kv.first;
        uintptr_t nPtr = 0, nCtrl = 0;
        {
            std::lock_guard<std::mutex> lk(directSyncMutex_);
            auto it = roomToDirect_.find(rid);
            if (it == roomToDirect_.end()) continue;
            nPtr  = it->second.nativePtr;
            nCtrl = it->second.nativeCtrl;
        }

        auto batch = std::make_shared<std::vector<RetryBufItem>>();
        batch->reserve(kv.second.size());
        client_.withCanvas([&](const CanvasEngine& engine) {
            const Layer* l = engine.findLayer(rid);
            if (!l || l->rgba.size() != static_cast<size_t>(cw) * ch * 4) return;
            for (const auto& item : kv.second) {
                RetryBufItem rbi;
                rbi.meta = item;
                rbi.rgba.resize(static_cast<size_t>(item.w) * item.h * 4);
                for (uint16_t r = 0; r < item.h; ++r) {
                    std::memcpy(rbi.rgba.data() + static_cast<size_t>(r) * item.w * 4,
                                l->rgba.data() + (static_cast<size_t>(item.y + r) * cw + item.x) * 4,
                                static_cast<size_t>(item.w) * 4);
                }
                batch->push_back(std::move(rbi));
            }
        });
        if (batch->empty()) continue;

        CspProcessBridge::instance().runOnCspMainThread([this, sessionGen, rid, nPtr, nCtrl, cw, ch, batch, uiHwnd]() {
            if (sessionGen != directSessionGen_.load(std::memory_order_acquire) ||
                !directRasterMode_ || !client_.isConnected()) {
                return;
            }
            auto& native = CspNativeBridge::instance();
            auto& direct = CspDirectRasterBridge::instance();

            uintptr_t expectedDoc = 0;
            {
                std::lock_guard<std::mutex> lk(directSyncMutex_);
                expectedDoc = boundDocRootPtr_;
                auto it = roomToDirect_.find(rid);
                if (it == roomToDirect_.end() || it->second.nativePtr != nPtr || it->second.nativeCtrl != nCtrl) {
                    return;
                }
            }
            if (expectedDoc != 0 && native.getCurrentDocumentRootPtr() != expectedDoc) {
                std::lock_guard<std::mutex> lk(directSyncMutex_);
                for (const auto& rbi : *batch) {
                    queueFailedRemoteWriteLocked(rid, rbi.meta.x, rbi.meta.y, rbi.meta.w, rbi.meta.h, rbi.meta.attempts);
                }
                return;
            }
            if ((GetAsyncKeyState(VK_LBUTTON) & 0x8000) != 0) {
                std::lock_guard<std::mutex> lk(directSyncMutex_);
                for (const auto& rbi : *batch) {
                    queueFailedRemoteWriteLocked(rid, rbi.meta.x, rbi.meta.y, rbi.meta.w, rbi.meta.h, rbi.meta.attempts);
                }
                return;
            }

            std::vector<size_t> succeededIdx;
            succeededIdx.reserve(batch->size());
            bool clearedFailureToast = false;
            for (size_t i = 0; i < batch->size(); ++i) {
                const auto& rbi = (*batch)[i];
                bool ok = direct.writeNativeLayerRectRGBA(
                    nPtr, nCtrl, cw, ch, rbi.meta.x, rbi.meta.y, rbi.meta.w, rbi.meta.h, rbi.rgba.data(), false);
                if (ok) {
                    succeededIdx.push_back(i);
                    if (rbi.meta.attempts > 0) clearedFailureToast = true;
                } else if (rbi.meta.attempts < 5) {
                    std::lock_guard<std::mutex> lk(directSyncMutex_);
                    queueFailedRemoteWriteLocked(rid, rbi.meta.x, rbi.meta.y, rbi.meta.w, rbi.meta.h, rbi.meta.attempts + 1);
                }
            }

            if (!succeededIdx.empty() && nCtrl != 0) {
                direct.notifyLayerChangedOnMainThread(nPtr, nCtrl);

                std::lock_guard<std::mutex> lk(directSyncMutex_);
                if (sessionGen == directSessionGen_.load(std::memory_order_acquire)) {
                    auto it = roomToDirect_.find(rid);
                    if (it != roomToDirect_.end() && it->second.nativePtr == nPtr) {
                        auto& b = it->second;
                        if (b.lastSyncedRGBA.size() != static_cast<size_t>(cw) * ch * 4) {
                            b.lastSyncedRGBA.assign(static_cast<size_t>(cw) * ch * 4, 0);
                        }
                        for (size_t idx : succeededIdx) {
                            const auto& rbi = (*batch)[idx];
                            b.undoGuard.recordRemoteRect(cw, ch, rbi.meta.x, rbi.meta.y, rbi.meta.w, rbi.meta.h,
                                                         b.lastSyncedRGBA, rbi.rgba.data());
                            for (uint16_t r = 0; r < rbi.meta.h; ++r) {
                                std::memcpy(b.lastSyncedRGBA.data() + (static_cast<size_t>(rbi.meta.y + r) * cw + rbi.meta.x) * 4,
                                            rbi.rgba.data() + static_cast<size_t>(r) * rbi.meta.w * 4,
                                            static_cast<size_t>(rbi.meta.w) * 4);
                            }
                            if (b.prevExtR <= b.prevExtL) {
                                b.prevExtL = rbi.meta.x; b.prevExtT = rbi.meta.y;
                                b.prevExtR = rbi.meta.x + rbi.meta.w; b.prevExtB = rbi.meta.y + rbi.meta.h;
                            } else {
                                b.prevExtL = std::min<int>(b.prevExtL, rbi.meta.x);
                                b.prevExtT = std::min<int>(b.prevExtT, rbi.meta.y);
                                b.prevExtR = std::max<int>(b.prevExtR, rbi.meta.x + rbi.meta.w);
                                b.prevExtB = std::max<int>(b.prevExtB, rbi.meta.y + rbi.meta.h);
                            }
                        }
                        ++b.writeSeq;
                    }
                }
            }
            if (clearedFailureToast && uiHwnd && IsWindow(uiHwnd)) {
                auto* s = new std::string("");
                PostMessageW(uiHwnd, WM_APP_PROJECT_PROGRESS, 0, reinterpret_cast<LPARAM>(s));
            }
        });
    }
}

void TeaDrawWindow::pollActiveNativeLayerDirect(bool useFastStrokeBbox) {
    if (!directRasterMode_ || !client_.isConnected()) return;
    if ((GetAsyncKeyState(VK_CONTROL) & 0x8000) != 0) {
        const bool zDown     = (GetAsyncKeyState('Z') & 0x8000) != 0;
        const bool yDown     = (GetAsyncKeyState('Y') & 0x8000) != 0;
        const bool shiftDown = (GetAsyncKeyState(VK_SHIFT) & 0x8000) != 0;
        if (zDown && !shiftDown) {
            CspProcessBridge::instance().recordUndoKeyPressed();
        } else if (yDown || (zDown && shiftDown)) {
            CspProcessBridge::instance().recordRedoKeyPressed();
        }
    }
    // Never contend with CSP's active brush stroke lock while stylus/mouse button is held down!
    if ((GetAsyncKeyState(VK_LBUTTON) & 0x8000) != 0) return;
    if (directPollInFlight_.exchange(true, std::memory_order_acq_rel)) return;

    const uint64_t nowTick = GetTickCount64();
    const bool useFast = (useFastStrokeBbox && strokeFastBboxValid_ && initialDirectPushDone_);
    int fastL = 0, fastT = 0, fastR = 0, fastB = 0;
    if (useFast) {
        constexpr float kFastStrokePadPx = 192.0f; // Covers brushes up to 384px diameter on the instant fast path
        fastL = static_cast<int>(std::floor(strokeMinCx_ - kFastStrokePadPx));
        fastT = static_cast<int>(std::floor(strokeMinCy_ - kFastStrokePadPx));
        fastR = static_cast<int>(std::ceil(strokeMaxCx_  + kFastStrokePadPx));
        fastB = static_cast<int>(std::ceil(strokeMaxCy_  + kFastStrokePadPx));
        strokeFastBboxValid_ = false;
    } else {
        // 0.00% idle CPU: skip full sweep when idle > 1000ms (unless post-stroke sweep or recent Undo/Redo/Command!)
        const bool recentAction = (CspProcessBridge::instance().msSinceLastEditAction() < 2000ULL);
        if (!needFullSweepAfterStroke_ && !recentAction) {
            LASTINPUTINFO lii{};
            lii.cbSize = sizeof(lii);
            if (initialDirectPushDone_ && GetLastInputInfo(&lii)) {
                DWORD idleMs = GetTickCount() - lii.dwTime;
                if (idleMs > 1000) {
                    directPollInFlight_.store(false, std::memory_order_release);
                    return;
                }
            }
        }
    }

    const uint16_t cw = client_.canvasWidth();
    const uint16_t ch = client_.canvasHeight();
    if (cw == 0 || ch == 0) {
        directPollInFlight_.store(false, std::memory_order_release);
        return;
    }

    const bool hadPendingSweep = needFullSweepAfterStroke_;
    if (!useFast) {
        lastFullSweepTick_        = nowTick;
        needFullSweepAfterStroke_ = false;
    }

    const uint64_t sessionGen = directSessionGen_.load(std::memory_order_acquire);
    const bool posted = CspProcessBridge::instance().runOnCspMainThread([this, sessionGen, cw, ch, useFast, fastL, fastT, fastR, fastB]() {
        if (sessionGen != directSessionGen_.load(std::memory_order_acquire) ||
            !directRasterMode_ || !client_.isConnected()) {
            directPollInFlight_.store(false, std::memory_order_release);
            return;
        }
        auto& native = CspNativeBridge::instance();
        auto& direct = CspDirectRasterBridge::instance();

        NativeCspLayerInfo cur{};
        if (!native.getCurrentLayer(cur) || cur.ptr == 0) {
            directPollInFlight_.store(false, std::memory_order_release);
            return;
        }

        // Fast pen-up path: skip full layer-tree metadata walk so stroke pixels read in ~1-3ms!
        // Guaranteed full sweep (180ms after pen-up / 300ms during active edits) handles layer tree metadata,
        // deletions, reorders, symmetry rulers, paint bucket, huge brushes, and late stabilization tails.
        const uintptr_t curDocRoot = native.getCurrentDocumentRootPtr();
        std::vector<NativeCspLayerInfo> allAlive;
        std::unordered_map<uintptr_t, const NativeCspLayerInfo*> aliveByPtr;
        if (!useFast) {
            allAlive = native.listAllLayersRecursive();
            aliveByPtr.reserve(allAlive.size());
            for (const auto& l : allAlive) aliveByPtr[l.ptr] = &l;
            const uint8_t myUid = client_.localUserId();
            auto roomLayers = client_.getLayerList();
            std::unordered_map<uint32_t, uint8_t> ownerByRid;
            for (const auto& rl : roomLayers) ownerByRid[rl.layerId] = rl.ownerUserId;

            const bool recentCtrlZ = (CspProcessBridge::instance().msSinceLastUndoKey() < 2500ULL);
            std::vector<uint32_t> layersToDeleteInRoom;
            std::vector<std::pair<uint32_t, std::vector<uint8_t>>> layersToClearPixels;
            std::vector<LayerMeta> metaUpdates;

            {
                std::lock_guard<std::mutex> lk(directSyncMutex_);
                if (boundDocRootPtr_ == 0 && !roomToDirect_.empty() && curDocRoot != 0) {
                    boundDocRootPtr_ = curDocRoot;
                }
                const bool sameDocument = (boundDocRootPtr_ != 0 && curDocRoot == boundDocRootPtr_);
                if (sameDocument) {
                    for (auto it = roomToDirect_.begin(); it != roomToDirect_.end(); ) {
                        auto aIt = aliveByPtr.find(it->second.nativePtr);
                        if (aIt == aliveByPtr.end()) {
                            const uint32_t rid = it->first;
                            auto oIt = ownerByRid.find(rid);
                            const bool isTeammate = (oIt != ownerByRid.end() && oIt->second != myUid);
                            directPtrToRoom_.erase(it->second.nativePtr);

                            if (isTeammate && recentCtrlZ) {
                                // Teammate layer popped by Ctrl+Z: defer restore until user finishes undoing!
                                deferredUndoRestoreLayers_.insert(rid);
                                deferredRemoteWriteLayers_.insert(rid);
                            } else {
                                // Genuine layer deletion (or user undid their own newly created layer)
                                locallyDeletedRoomLayers_.insert(rid);
                                layersToDeleteInRoom.push_back(rid);
                                if (roomLayers.size() <= 1 &&
                                    it->second.lastSyncedRGBA.size() == static_cast<size_t>(cw) * ch * 4) {
                                    layersToClearPixels.push_back({rid, std::move(it->second.lastSyncedRGBA)});
                                }
                            }
                            it = roomToDirect_.erase(it);
                        } else {
                            // Sync visibility, opacity, blend mode, Clipping Mask (+0x178), Lock (+0x174),
                            // Mask visibility (+0x170 bit 1), parent Layer Folder, and manual renames!
                            // When a layer sits inside a SYNCED bound folder, sync its own visibility/opacity
                            // (since the parent folder itself is synced); otherwise use effective visibility/opacity.
                            const NativeCspLayerInfo& nl = *aIt->second;
                            uint32_t curParentRid = 0;
                            if (nl.parentPtr != 0) {
                                auto pIt = directPtrToRoom_.find(nl.parentPtr);
                                if (pIt != directPtrToRoom_.end()) {
                                    auto prIt = roomToDirect_.find(pIt->second);
                                    if (prIt != roomToDirect_.end() && prIt->second.isFolder) {
                                        curParentRid = pIt->second;
                                    }
                                }
                            }
                            const bool parentIsSynced = (curParentRid != 0);
                            const bool curVis = (nl.isGroup || parentIsSynced) ? nl.visible : nl.effectiveVisible;
                            const uint8_t ownOp = (nl.opacity >= 256) ? 255 : static_cast<uint8_t>(nl.opacity);
                            const uint8_t curOp = (nl.isGroup || parentIsSynced) ? ownOp : nl.effectiveOpacity;
                            const uint8_t curBm   = direct.getNativeLayerBlendMode(nl.ptr);
                            const bool curClip    = direct.getNativeLayerClippingMask(nl.ptr);
                            const bool curLock    = direct.getNativeLayerLocked(nl.ptr);
                            const bool curMaskVis = direct.getNativeLayerMaskVisible(nl.ptr);
                            const std::string& nm = nl.nameUtf8;
                            const bool allowReparentCheck = (layerOrderSync_.remoteApplyInFlight == 0) &&
                                                            ((GetAsyncKeyState(VK_LBUTTON) & 0x8000) == 0);
                            const bool parentChanged = allowReparentCheck && (it->second.lastParentLayerId != curParentRid);
                            if (it->second.lastVisible != curVis ||
                                it->second.lastOpacity != curOp ||
                                it->second.lastBlendMode != curBm ||
                                it->second.lastClippingMask != curClip ||
                                it->second.lastLocked != curLock ||
                                it->second.lastMaskVisible != curMaskVis ||
                                parentChanged ||
                                (!nm.empty() && it->second.nativeNameUtf8 != nm)) {
                                const bool visChanged = (it->second.lastVisible != curVis);
                                it->second.lastVisible      = curVis;
                                it->second.lastOpacity      = curOp;
                                it->second.lastBlendMode    = curBm;
                                it->second.lastClippingMask = curClip;
                                it->second.lastLocked       = curLock;
                                it->second.lastMaskVisible  = curMaskVis;
                                it->second.localMetaPendingUntilTick = GetTickCount64() + 1800ULL;
                                if (parentChanged) it->second.lastParentLayerId = curParentRid;
                                if (!nm.empty()) it->second.nativeNameUtf8 = nm;
                                if (visChanged) {
                                    writeUiLog("localMeta: rid=" + std::to_string(it->first) +
                                               " vis=" + std::to_string(curVis ? 1 : 0) +
                                               " folder=" + std::to_string(nl.isGroup ? 1 : 0));
                                }
                                for (const auto& m : roomLayers) {
                                    if (m.layerId == it->first) {
                                        LayerMeta upd = m;
                                        upd.visible       = curVis;
                                        upd.opacity       = curOp;
                                        upd.blendMode     = static_cast<BlendMode>(curBm);
                                        upd.clippingMask  = curClip;
                                        upd.locked        = curLock;
                                        upd.maskVisible   = curMaskVis;
                                        upd.parentLayerId = it->second.lastParentLayerId;
                                        if (!nm.empty()) upd.name = nm;
                                        metaUpdates.push_back(std::move(upd));
                                        break;
                                    }
                                }
                            }
                            ++it;
                        }
                    }
                }
            }

            // Detect genuine local CSP layer drag/reorder (Z-order change) among bound collaborative layers!
            std::vector<uint32_t> newOrderToSend;
            std::vector<uint32_t> cspBoundOrder;
            {
                const bool userHoldingMouse = ((GetAsyncKeyState(VK_LBUTTON) & 0x8000) != 0);
                const uint64_t nowTick = GetTickCount64();
                std::lock_guard<std::mutex> lk(directSyncMutex_);
                if (boundDocRootPtr_ != 0 && curDocRoot == boundDocRootPtr_ && directPtrToRoom_.size() >= 2) {
                    for (const auto& nl : allAlive) {
                        auto dIt = directPtrToRoom_.find(nl.ptr);
                        if (dIt != directPtrToRoom_.end()) {
                            cspBoundOrder.push_back(dIt->second);
                        }
                    }
                    std::unordered_set<uint32_t> boundSet(cspBoundOrder.begin(), cspBoundOrder.end());
                    std::vector<uint32_t> roomBoundOrder;
                    for (const auto& rl : roomLayers) {
                        if (boundSet.count(rl.layerId) > 0) roomBoundOrder.push_back(rl.layerId);
                    }
                    if (roomBoundOrder.size() == cspBoundOrder.size() &&
                        layerOrderSync_.detectLocalReorder(cspBoundOrder, roomBoundOrder, nowTick, userHoldingMouse)) {
                        // Keep __BASE_PREVIEW__ (if any) pinned at bottom, followed by exact CSP layer order!
                        for (const auto& rl : roomLayers) {
                            if (rl.treePath == "__BASE_PREVIEW__") newOrderToSend.push_back(rl.layerId);
                        }
                        for (uint32_t id : cspBoundOrder) newOrderToSend.push_back(id);
                    }
                }
            }

            for (const auto& upd : metaUpdates) {
                client_.sendUpdateLayer(upd);
            }
            if (!newOrderToSend.empty()) {
                std::string ordStr = "[";
                for (size_t i = 0; i < cspBoundOrder.size(); ++i) {
                    if (i > 0) ordStr += ",";
                    ordStr += std::to_string(cspBoundOrder[i]);
                }
                ordStr += "]";
                writeUiLog("localReorder: sending=" + ordStr);
                client_.sendReorderLayers(newOrderToSend);
            }

            // If user deleted the very last layer in the room, clear all its non-zero 64x64 tiles so peers stay clean
            for (const auto& item : layersToClearPixels) {
                const uint32_t rid = item.first;
                const auto& rgba = item.second;
                for (int ty = 0; ty < ch; ty += kTileSize) {
                    const uint16_t th = static_cast<uint16_t>(std::min<int>(kTileSize, ch - ty));
                    for (int tx = 0; tx < cw; tx += kTileSize) {
                        const uint16_t tw = static_cast<uint16_t>(std::min<int>(kTileSize, cw - tx));
                        bool hasPixels = false;
                        for (uint16_t r = 0; r < th && !hasPixels; ++r) {
                            const size_t off = (static_cast<size_t>(ty + r) * cw + tx) * 4;
                            for (uint16_t c = 0; c < tw; ++c) {
                                if (rgba[off + static_cast<size_t>(c) * 4 + 3] != 0) {
                                    hasPixels = true;
                                    break;
                                }
                            }
                        }
                        if (hasPixels) {
                            TilePatchCmd cmd;
                            cmd.layerId = rid;
                            cmd.x = static_cast<uint16_t>(tx);
                            cmd.y = static_cast<uint16_t>(ty);
                            cmd.w = tw;
                            cmd.h = th;
                            std::vector<uint8_t> zeroTile(static_cast<size_t>(tw) * th * 4, 0);
                            cmd.rleRGBA = rleEncodeRGBA(zeroTile.data(), static_cast<size_t>(tw) * th);
                            client_.sendTilePatch(cmd);
                        }
                    }
                }
            }
            for (uint32_t rid : layersToDeleteInRoom) {
                client_.sendDeleteLayer(rid);
            }

            // Detect newly created local Layer Folders ("图层组") in the bound document and sync them to the room!
            std::vector<LayerMeta> newFoldersToCreate;
            {
                std::lock_guard<std::mutex> lk(directSyncMutex_);
                const bool inBoundDocF = (boundDocRootPtr_ != 0 && curDocRoot == boundDocRootPtr_);
                if (inBoundDocF && creatingNativeForRoom_.empty()) {
                    for (const auto& nl : allAlive) {
                        if (!nl.isGroup || nl.ptr == 0 || nl.ptrRef == 0) continue;
                        if (directPtrToRoom_.find(nl.ptr) != directPtrToRoom_.end()) continue;
                        if (pendingUserNativePtrs_.find(nl.ptr) != pendingUserNativePtrs_.end()) continue;
                        if (skippedInitialFolders_.count(nl.ptr) > 0 && nl.ptr != cur.ptr) continue;
                        skippedInitialFolders_.erase(nl.ptr);

                        uint32_t parentRid = 0;
                        if (nl.parentPtr != 0) {
                            auto pIt = directPtrToRoom_.find(nl.parentPtr);
                            if (pIt != directPtrToRoom_.end()) {
                                auto prIt = roomToDirect_.find(pIt->second);
                                if (prIt != roomToDirect_.end() && prIt->second.isFolder) {
                                    parentRid = pIt->second;
                                }
                            }
                        }

                        LayerMeta fm;
                        fm.isFolder        = true;
                        fm.parentLayerId   = parentRid;
                        fm.name            = isDefaultCspFolderName(nl.nameUtf8) ? "" : nl.nameUtf8;
                        fm.visible         = nl.visible;
                        fm.opacity         = (nl.opacity >= 256) ? 255 : static_cast<uint8_t>(nl.opacity);
                        fm.blendMode       = static_cast<BlendMode>(direct.getNativeLayerBlendMode(nl.ptr));
                        fm.clippingMask    = direct.getNativeLayerClippingMask(nl.ptr);
                        fm.locked          = direct.getNativeLayerLocked(nl.ptr);
                        fm.maskVisible     = direct.getNativeLayerMaskVisible(nl.ptr);
                        fm.allowOthersEdit = true;
                        fm.treePath        = nl.treePath;

                        pendingUserNativePtrs_.insert(nl.ptr);
                        pendingUserNativeLayers_.push_back(PendingLocalNativeLayer{
                            nl.ptr, nl.ptrRef, true, parentRid, nl.nameUtf8, nl.treePath});
                        newFoldersToCreate.push_back(std::move(fm));
                    }
                }
            }
            for (const auto& fm : newFoldersToCreate) {
                client_.sendCreateLayerFull(fm);
            }
        }

        uint32_t roomLid = 0;
        uint64_t seqSnap = 0;
        int prevL = 0, prevT = 0, prevR = 0, prevB = 0;
        bool needRegisterLocalNative = false;
        {
            std::lock_guard<std::mutex> lk(directSyncMutex_);
            // Strict Document Guard: ONLY auto-register newly created/selected raster layers
            // when the user is actively inside the bound collaboration document (NEVER pull in layers from another CSP tab!)
            const bool inBoundDoc = (boundDocRootPtr_ != 0 && curDocRoot == boundDocRootPtr_);
            auto it = directPtrToRoom_.find(cur.ptr);
            if (it != directPtrToRoom_.end()) {
                roomLid = it->second;
                auto bIt = roomToDirect_.find(roomLid);
                if (bIt != roomToDirect_.end()) {
                    seqSnap = bIt->second.writeSeq;
                    prevL = bIt->second.prevExtL;
                    prevT = bIt->second.prevExtT;
                    prevR = bIt->second.prevExtR;
                    prevB = bIt->second.prevExtB;
                }
            } else if (!useFast && inBoundDoc &&
                       creatingNativeForRoom_.empty() &&
                       pendingUserNativePtrs_.find(cur.ptr) == pendingUserNativePtrs_.end()) {
                needRegisterLocalNative = true;
            }
        }

        // Did the user click CSP's own native "New Raster Layer" button or switch to another existing raster layer?
        // Preserve custom names from existing .clip projects; pass "" for default blank layers so RoomServer numbers them!
        uintptr_t skipPaperLocal = 0;
        {
            std::lock_guard<std::mutex> lk(directSyncMutex_);
            skipPaperLocal = autoPaperLayerPtr_;
        }
        if (needRegisterLocalNative && cur.ptr != skipPaperLocal &&
            !cur.isGroup &&
            !isPaperLayerName(cur.nameUtf8) &&
            !isExcluded3DLayerName(cur.nameUtf8) &&
            direct.isWritableRasterLayer(cur.ptr, cw, ch)) {
            LayerMeta m;
            m.name            = isDefaultCspLayerName(cur.nameUtf8) ? "" : cur.nameUtf8;
            auto aIt          = aliveByPtr.find(cur.ptr);
            uint32_t parentRid = 0;
            if (aIt != aliveByPtr.end() && aIt->second->parentPtr != 0) {
                std::lock_guard<std::mutex> lk(directSyncMutex_);
                auto pIt = directPtrToRoom_.find(aIt->second->parentPtr);
                if (pIt != directPtrToRoom_.end()) {
                    auto prIt = roomToDirect_.find(pIt->second);
                    if (prIt != roomToDirect_.end() && prIt->second.isFolder) {
                        parentRid = pIt->second;
                    }
                }
            }
            m.parentLayerId   = parentRid;
            const uint8_t ownOp = (cur.opacity >= 256) ? 255 : static_cast<uint8_t>(cur.opacity);
            m.visible         = (parentRid != 0) ? cur.visible
                              : ((aIt != aliveByPtr.end()) ? aIt->second->effectiveVisible : direct.getNativeLayerVisible(cur.ptr));
            m.opacity         = (parentRid != 0) ? ownOp
                              : ((aIt != aliveByPtr.end()) ? aIt->second->effectiveOpacity : direct.getNativeLayerOpacity(cur.ptr));
            m.blendMode       = static_cast<BlendMode>(direct.getNativeLayerBlendMode(cur.ptr));
            m.clippingMask    = direct.getNativeLayerClippingMask(cur.ptr);
            m.locked          = direct.getNativeLayerLocked(cur.ptr);
            m.maskVisible     = direct.getNativeLayerMaskVisible(cur.ptr);
            m.allowOthersEdit = true;
            if (aIt != aliveByPtr.end()) m.treePath = aIt->second->treePath;
            {
                std::lock_guard<std::mutex> lk(directSyncMutex_);
                pendingUserNativePtrs_.insert(cur.ptr);
                pendingUserNativeLayers_.push_back(PendingLocalNativeLayer{
                    cur.ptr, cur.ptrRef, false, parentRid, cur.nameUtf8, m.treePath});
                pendingInitialPushPtrs_.insert(cur.ptr);
            }
            client_.sendCreateLayerFull(m);
            directPollInFlight_.store(false, std::memory_order_release);
            return;
        }

        if (roomLid == 0 && useFast) {
            directPollInFlight_.store(false, std::memory_order_release);
            return;
        }

        // Collect ALL raster layers that could have been modified simultaneously:
        //  1) Primary active raster layer (`cur`)
        //  2) On full sweep (!useFast): EVERY other multi-selected bound raster layer (`nl.selected == true`,
        //     e.g. Shift/Ctrl multi-select Liquify / Transform / Move across user's layer + peer's layer!)
        //  3) On full sweep (!useFast): EVERY bound raster descendant of a selected Layer Folder (`cur.isGroup`
        //     or `nl.isGroup && nl.selected`, e.g. Liquify / Transform applied to an entire Layer Folder!)
        struct PollTarget {
            uint32_t  roomLid = 0;
            uintptr_t ptr     = 0;
            uint64_t  seqSnap = 0;
            int       prevL = 0, prevT = 0, prevR = 0, prevB = 0;
        };
        std::vector<PollTarget> targets;
        std::unordered_set<uint32_t> targetRidSet;
        if (roomLid != 0 && !cur.isGroup) {
            targets.push_back(PollTarget{roomLid, cur.ptr, seqSnap, prevL, prevT, prevR, prevB});
            targetRidSet.insert(roomLid);
        }

        if (!useFast) {
            std::unordered_set<uintptr_t> selectedFolderPtrs;
            if (cur.isGroup && cur.ptr != 0) {
                selectedFolderPtrs.insert(cur.ptr);
            }
            for (const auto& nl : allAlive) {
                if (nl.isGroup && (nl.selected || selectedFolderPtrs.count(nl.parentPtr) > 0)) {
                    selectedFolderPtrs.insert(nl.ptr);
                }
            }
            std::lock_guard<std::mutex> lk(directSyncMutex_);
            for (const auto& nl : allAlive) {
                if (targets.size() >= 24) break;
                if (nl.isGroup || nl.ptr == 0) continue;
                const bool inSelectedFolder = (nl.parentPtr != 0 && selectedFolderPtrs.count(nl.parentPtr) > 0);
                if (!nl.selected && !inSelectedFolder) continue;
                auto dIt = directPtrToRoom_.find(nl.ptr);
                if (dIt == directPtrToRoom_.end()) continue;
                const uint32_t rid = dIt->second;
                if (targetRidSet.count(rid) > 0) continue;
                auto bIt = roomToDirect_.find(rid);
                if (bIt == roomToDirect_.end() || bIt->second.isFolder) continue;
                targetRidSet.insert(rid);
                targets.push_back(PollTarget{
                    rid, nl.ptr, bIt->second.writeSeq,
                    bIt->second.prevExtL, bIt->second.prevExtT,
                    bIt->second.prevExtR, bIt->second.prevExtB
                });
            }
        }

        if (targets.empty()) {
            if (!useFast) initialDirectPushDone_ = true;
            directPollInFlight_.store(false, std::memory_order_release);
            return;
        }

        const bool undoProtNow = (!useFast && CspProcessBridge::instance().isUndoRedoProtectionActive(2500ULL));

        // Build read jobs for every target layer whose union extent (current ∪ previous) is non-empty!
        std::vector<std::shared_ptr<DirectReadSliceJob>> jobs;
        jobs.reserve(targets.size());
        for (const auto& tgt : targets) {
            int exL = 0, exT = 0, exR = 0, exB = 0;
            if (!direct.getNativeLayerExtentRect(tgt.ptr, cw, ch, exL, exT, exR, exB)) {
                continue;
            }
            int uL = cw, uT = ch, uR = 0, uB = 0;
            if (exR > exL && exB > exT) {
                uL = std::min(uL, exL); uT = std::min(uT, exT);
                uR = std::max(uR, exR); uB = std::max(uB, exB);
            }
            if (tgt.prevR > tgt.prevL && tgt.prevB > tgt.prevT) {
                uL = std::min(uL, tgt.prevL); uT = std::min(uT, tgt.prevT);
                uR = std::max(uR, tgt.prevR); uB = std::max(uB, tgt.prevB);
            }
            uL = std::clamp(uL, 0, static_cast<int>(cw));
            uT = std::clamp(uT, 0, static_cast<int>(ch));
            uR = std::clamp(uR, 0, static_cast<int>(cw));
            uB = std::clamp(uB, 0, static_cast<int>(ch));

            if (useFast) {
                uL = std::max(uL, std::clamp(fastL, 0, static_cast<int>(cw)));
                uT = std::max(uT, std::clamp(fastT, 0, static_cast<int>(ch)));
                uR = std::min(uR, std::clamp(fastR, 0, static_cast<int>(cw)));
                uB = std::min(uB, std::clamp(fastB, 0, static_cast<int>(ch)));
            }
            if (uR <= uL || uB <= uT) continue;

            uL = (uL / kTileSize) * kTileSize;
            uT = (uT / kTileSize) * kTileSize;
            uR = std::min<int>(cw, ((uR + kTileSize - 1) / kTileSize) * kTileSize);
            uB = std::min<int>(ch, ((uB + kTileSize - 1) / kTileSize) * kTileSize);

            auto payload = std::make_unique<DirectReadPayload>();
            payload->roomLayerId       = tgt.roomLid;
            payload->writeSeq          = tgt.seqSnap;
            payload->canvasW           = cw;
            payload->canvasH           = ch;
            payload->ux = uL; payload->uy = uT;
            payload->uw = uR - uL; payload->uh = uB - uT;
            payload->exL = exL; payload->exT = exT;
            payload->exR = exR; payload->exB = exB;
            payload->fromPoll          = false; // Only the very last job in the sweep releases directPollInFlight_!
            payload->isFastBbox        = useFast;
            payload->undoProtectActive = undoProtNow;

            auto job = std::make_shared<DirectReadSliceJob>();
            job->sessionGen         = sessionGen;
            job->layerPtr           = tgt.ptr;
            job->expectedDocRoot    = curDocRoot;
            job->currentExtentEmpty = (exR <= exL || exB <= exT);
            job->nextRowOff         = 0;
            int rawStripH = static_cast<int>((1024ULL * 1024ULL) / std::max<int>(1, payload->uw));
            rawStripH = std::clamp((rawStripH / kTileSize) * kTileSize, kTileSize, 512);
            job->stripHeight = rawStripH;
            job->payload     = std::move(payload);
            jobs.push_back(std::move(job));
        }

        if (jobs.empty()) {
            if (!useFast) initialDirectPushDone_ = true;
            directPollInFlight_.store(false, std::memory_order_release);
            return;
        }
        jobs.back()->payload->fromPoll = true;

        // Fast 1-shot immediate path for single normal stroke (<= 1 MP, 0 extra allocations)
        if (jobs.size() == 1) {
            auto& p = *jobs[0]->payload;
            const uint64_t readPixels = static_cast<uint64_t>(p.uw) * p.uh;
            if (readPixels <= 1024ULL * 1024ULL) {
                if (!direct.readNativeLayerRectRGBA(jobs[0]->layerPtr, cw, ch, p.ux, p.uy, p.uw, p.uh,
                                                    p.rectRGBA, jobs[0]->currentExtentEmpty)) {
                    directPollInFlight_.store(false, std::memory_order_release);
                    return;
                }
                enqueueDirectReadPayload(std::move(jobs[0]->payload));
                return;
            }
        }

        // Chain multi-layer / huge-rect slice jobs so every affected layer syncs seamlessly without stalling CSP!
        for (size_t i = 0; i < jobs.size(); ++i) {
            jobs[i]->payload->rectRGBA.assign(static_cast<size_t>(jobs[i]->payload->uw) * jobs[i]->payload->uh * 4, 0);
            if (i + 1 < jobs.size()) {
                jobs[i]->nextJob = jobs[i + 1];
            }
        }
        pumpDirectReadSlice(std::move(jobs.front()), false);
    });
    if (!posted) {
        if (!useFast && hadPendingSweep) needFullSweepAfterStroke_ = true;
        directPollInFlight_.store(false, std::memory_order_release);
    }
}

void TeaDrawWindow::pumpDirectReadSlice(std::shared_ptr<DirectReadSliceJob> job, bool deferFirstSlice) {
    if (!job || !job->payload) {
        directPollInFlight_.store(false, std::memory_order_release);
        return;
    }

    auto runSlice = [this, job]() {
        if (job->sessionGen != directSessionGen_.load(std::memory_order_acquire) ||
            !directRasterMode_ || !client_.isConnected()) {
            directPollInFlight_.store(false, std::memory_order_release);
            return;
        }
        // Immediately yield if the user started drawing a new stroke mid-sweep!
        if ((GetAsyncKeyState(VK_LBUTTON) & 0x8000) != 0) {
            needFullSweepAfterStroke_ = true;
            fullSweepDueTick_ = GetTickCount64() + 180ULL;
            directPollInFlight_.store(false, std::memory_order_release);
            return;
        }

        auto& native = CspNativeBridge::instance();
        auto& direct = CspDirectRasterBridge::instance();
        if (job->expectedDocRoot != 0 && native.getCurrentDocumentRootPtr() != job->expectedDocRoot) {
            directPollInFlight_.store(false, std::memory_order_release);
            return;
        }
        auto advanceOrFinish = [&]() {
            if (job->nextJob) {
                pumpDirectReadSlice(std::move(job->nextJob), true);
            } else {
                directPollInFlight_.store(false, std::memory_order_release);
            }
        };
        {
            std::lock_guard<std::mutex> lk(directSyncMutex_);
            auto it = roomToDirect_.find(job->payload->roomLayerId);
            if (it == roomToDirect_.end() || it->second.nativePtr != job->layerPtr ||
                it->second.writeSeq != job->payload->writeSeq) {
                advanceOrFinish();
                return;
            }
        }

        auto& p = *job->payload;
        const int remH = p.uh - job->nextRowOff;
        if (remH <= 0) {
            auto next = std::move(job->nextJob);
            enqueueDirectReadPayload(std::move(job->payload));
            if (next) pumpDirectReadSlice(std::move(next), true);
            return;
        }
        const int sliceH = std::min(job->stripHeight, remH);
        std::vector<uint8_t> stripBuf;
        if (!direct.readNativeLayerRectRGBA(job->layerPtr, p.canvasW, p.canvasH,
                                            p.ux, p.uy + job->nextRowOff, p.uw, sliceH,
                                            stripBuf, job->currentExtentEmpty)) {
            advanceOrFinish();
            return;
        }
        std::memcpy(p.rectRGBA.data() + static_cast<size_t>(job->nextRowOff) * p.uw * 4,
                    stripBuf.data(),
                    static_cast<size_t>(p.uw) * sliceH * 4);
        job->nextRowOff += sliceH;

        if (job->nextRowOff >= p.uh) {
            auto next = std::move(job->nextJob);
            enqueueDirectReadPayload(std::move(job->payload));
            if (next) pumpDirectReadSlice(std::move(next), true);
            return;
        }
        // Yield back to CSP's message loop and continue on the next turn!
        pumpDirectReadSlice(job, false);
    };

    if (job->nextRowOff == 0 && !deferFirstSlice) {
        // First strip runs immediately on the current CSP main-thread turn
        runSlice();
    } else if (!CspProcessBridge::instance().runOnCspMainThread(std::move(runSlice))) {
        needFullSweepAfterStroke_ = true;
        directPollInFlight_.store(false, std::memory_order_release);
    }
}

void TeaDrawWindow::handleDirectReadResult(DirectReadPayload* payload) {
    std::unique_ptr<DirectReadPayload> guard(payload);
    const bool releasePoll = (payload && payload->fromPoll);
    if (!payload || !directRasterMode_ || !client_.isConnected()) {
        if (releasePoll) directPollInFlight_.store(false, std::memory_order_release);
        return;
    }

    struct RawTile {
        uint16_t x, y, w, h;
        std::vector<uint8_t> rgba;
    };
    if (payload->isPreviewUpload) {
        // One-shot flattened preview upload (no lastSyncedRGBA allocated -> saves 70MB RAM!)
        const uint16_t cw = payload->canvasW;
        const uint16_t ch = payload->canvasH;
        std::vector<RawTile> rawTiles;
        for (int ty = 0; ty < ch; ty += kTileSize) {
            const uint16_t th = static_cast<uint16_t>(std::min<int>(kTileSize, ch - ty));
            for (int tx = 0; tx < cw; tx += kTileSize) {
                const uint16_t tw = static_cast<uint16_t>(std::min<int>(kTileSize, cw - tx));
                bool hasAlpha = false;
                for (uint16_t r = 0; r < th && !hasAlpha; ++r) {
                    const size_t off = (static_cast<size_t>(ty + r) * cw + tx) * 4;
                    for (uint16_t c = 0; c < tw; ++c) {
                        if (payload->rectRGBA[off + static_cast<size_t>(c) * 4 + 3] != 0) {
                            hasAlpha = true;
                            break;
                        }
                    }
                }
                if (!hasAlpha) continue;
                RawTile rt{static_cast<uint16_t>(tx), static_cast<uint16_t>(ty), tw, th,
                           std::vector<uint8_t>(static_cast<size_t>(tw) * th * 4)};
                for (uint16_t r = 0; r < th; ++r) {
                    const size_t off = (static_cast<size_t>(ty + r) * cw + tx) * 4;
                    std::memcpy(rt.rgba.data() + static_cast<size_t>(r) * tw * 4,
                                payload->rectRGBA.data() + off,
                                static_cast<size_t>(tw) * 4);
                }
                rawTiles.push_back(std::move(rt));
            }
        }
        writeUiLog("basePreview sending " + std::to_string(rawTiles.size()) + " non-empty tiles");
        for (const auto& rt : rawTiles) {
            if (!client_.isConnected() || sendWorkerStop_.load()) break;
            TilePatchCmd cmd;
            cmd.layerId = payload->roomLayerId;
            cmd.x = rt.x; cmd.y = rt.y; cmd.w = rt.w; cmd.h = rt.h;
            cmd.rleRGBA = rleEncodeRGBA(rt.rgba.data(), static_cast<size_t>(rt.w) * rt.h);
            if (!client_.sendTilePatchWithBackpressure(cmd, sendWorkerStop_, 5000)) {
                break;
            }
        }
        return;
    }

    std::vector<SharedLayerUndoGuard::RectPatch> rawTiles;
    std::vector<SharedLayerUndoGuard::RectPatch> restoreRects;
    uintptr_t restorePtr = 0, restoreCtrl = 0;
    const uint64_t sessionGen = directSessionGen_.load(std::memory_order_acquire);
    const uint16_t cw = payload->canvasW;
    const uint16_t ch = payload->canvasH;
    {
        std::lock_guard<std::mutex> lk(directSyncMutex_);
        auto it = roomToDirect_.find(payload->roomLayerId);
        if (it == roomToDirect_.end() || it->second.writeSeq != payload->writeSeq) {
            // A remote write landed on this exact layer mid-read; skip this tick to avoid stale echo!
            if (releasePoll) directPollInFlight_.store(false, std::memory_order_release);
            return;
        }
        auto& b = it->second;
        const bool wasEmpty = b.lastSyncedRGBA.empty();
        b.undoGuard.diffAndProtectLocalRead(
            cw, ch,
            payload->ux, payload->uy, payload->uw, payload->uh,
            wasEmpty, payload->undoProtectActive,
            payload->rectRGBA, b.lastSyncedRGBA,
            rawTiles, restoreRects);

        if (payload->isFastBbox) {
            // Only expand prevExt on partial fast reads so the guaranteed full sweep NEVER misses outside erasures!
            if (payload->exR > payload->exL && payload->exB > payload->exT) {
                if (b.prevExtR <= b.prevExtL) {
                    b.prevExtL = payload->exL; b.prevExtT = payload->exT;
                    b.prevExtR = payload->exR; b.prevExtB = payload->exB;
                } else {
                    b.prevExtL = std::min(b.prevExtL, payload->exL);
                    b.prevExtT = std::min(b.prevExtT, payload->exT);
                    b.prevExtR = std::max(b.prevExtR, payload->exR);
                    b.prevExtB = std::max(b.prevExtB, payload->exB);
                }
            }
        } else {
            b.prevExtL = payload->exL;
            b.prevExtT = payload->exT;
            b.prevExtR = payload->exR;
            b.prevExtB = payload->exB;
        }

        if (!restoreRects.empty()) {
            restorePtr  = b.nativePtr;
            restoreCtrl = b.nativeCtrl;
            ++b.writeSeq; // Prevent concurrent polls from echoing the in-flight undo restoration!
            for (const auto& rr : restoreRects) {
                if (b.prevExtR <= b.prevExtL) {
                    b.prevExtL = rr.x; b.prevExtT = rr.y;
                    b.prevExtR = rr.x + rr.w; b.prevExtB = rr.y + rr.h;
                } else {
                    b.prevExtL = std::min<int>(b.prevExtL, rr.x);
                    b.prevExtT = std::min<int>(b.prevExtT, rr.y);
                    b.prevExtR = std::max<int>(b.prevExtR, rr.x + rr.w);
                    b.prevExtB = std::max<int>(b.prevExtB, rr.y + rr.h);
                }
            }
        }
    }

    if (!restoreRects.empty() && restorePtr != 0 && client_.isConnected()) {
        auto sharedRestore = std::make_shared<std::vector<SharedLayerUndoGuard::RectPatch>>(std::move(restoreRects));
        const uint32_t rid = payload->roomLayerId;
        CspProcessBridge::instance().runOnCspMainThread([this, sessionGen, rid, restorePtr, restoreCtrl, cw, ch, sharedRestore]() {
            if (sessionGen != directSessionGen_.load(std::memory_order_acquire) ||
                !directRasterMode_ || !client_.isConnected()) {
                return;
            }
            auto& native = CspNativeBridge::instance();
            auto& direct = CspDirectRasterBridge::instance();
            uintptr_t expectedDoc = 0;
            {
                std::lock_guard<std::mutex> lk(directSyncMutex_);
                expectedDoc = boundDocRootPtr_;
                auto it = roomToDirect_.find(rid);
                if (it == roomToDirect_.end() || it->second.nativePtr != restorePtr || it->second.nativeCtrl != restoreCtrl) {
                    return;
                }
            }
            if (expectedDoc != 0 && native.getCurrentDocumentRootPtr() != expectedDoc) {
                std::lock_guard<std::mutex> lk(directSyncMutex_);
                for (const auto& rr : *sharedRestore) {
                    queueFailedRemoteWriteLocked(rid, rr.x, rr.y, rr.w, rr.h, 0);
                }
                return;
            }
            bool anyOk = false;
            for (const auto& rr : *sharedRestore) {
                if (direct.writeNativeLayerRectRGBA(restorePtr, restoreCtrl, cw, ch,
                                                    rr.x, rr.y, rr.w, rr.h, rr.rgba.data(), false)) {
                    anyOk = true;
                } else {
                    std::lock_guard<std::mutex> lk(directSyncMutex_);
                    queueFailedRemoteWriteLocked(rid, rr.x, rr.y, rr.w, rr.h, 1);
                }
            }
            if (anyOk && restoreCtrl != 0) {
                direct.notifyLayerChangedOnMainThread(restorePtr, restoreCtrl);
            }
        });
    }

    if (releasePoll) {
        if (!payload->isFastBbox) initialDirectPushDone_ = true;
        directPollInFlight_.store(false, std::memory_order_release);
    }

    // RLE compress & send over TCP completely OUTSIDE directSyncMutex_, on our background worker thread!
    // Uses bounded backpressure pacing + baseline rollback on send failure so weak networks NEVER silently drop strokes!
    if (!rawTiles.empty() && client_.isConnected()) {
        static std::atomic<bool> loggedFirstPush{false};
        if (!loggedFirstPush.exchange(true)) {
            writeUiLog("firstTilePush ok: layerId=" + std::to_string(payload->roomLayerId) +
                       " tiles=" + std::to_string(rawTiles.size()));
        }
        // For large fills/gradients/undos (>= 24 dirty 64x64 tiles), coalesce dirty 64x64 tiles into
        // up to 512x512 macro-tiles directly from payload->rectRGBA (up to 64x fewer TCP packets & CSP repaints!).
        struct MacroTile {
            uint16_t x = 0, y = 0, w = 0, h = 0;
            std::vector<size_t> coveredRawIdx;
        };
        std::vector<MacroTile> macroTiles;
        const bool useMacro = (rawTiles.size() >= 24 &&
                               payload->uw > 0 && payload->uh > 0 &&
                               payload->rectRGBA.size() == static_cast<size_t>(payload->uw) * payload->uh * 4);
        if (useMacro) {
            constexpr int kMacroSize = 512;
            std::unordered_map<uint64_t, std::vector<size_t>> buckets;
            for (size_t i = 0; i < rawTiles.size(); ++i) {
                const auto& rt = rawTiles[i];
                if (rt.x < payload->ux || rt.y < payload->uy ||
                    rt.x + rt.w > payload->ux + payload->uw ||
                    rt.y + rt.h > payload->uy + payload->uh) {
                    continue;
                }
                const uint64_t key = (static_cast<uint64_t>(rt.y / kMacroSize) << 32) |
                                     static_cast<uint32_t>(rt.x / kMacroSize);
                buckets[key].push_back(i);
            }
            macroTiles.reserve(buckets.size());
            for (auto& bkv : buckets) {
                int minX = cw, minY = ch, maxX = 0, maxY = 0;
                for (size_t idx : bkv.second) {
                    const auto& rt = rawTiles[idx];
                    minX = std::min<int>(minX, rt.x);
                    minY = std::min<int>(minY, rt.y);
                    maxX = std::max<int>(maxX, rt.x + rt.w);
                    maxY = std::max<int>(maxY, rt.y + rt.h);
                }
                if (maxX > minX && maxY > minY) {
                    MacroTile mt;
                    mt.x = static_cast<uint16_t>(minX);
                    mt.y = static_cast<uint16_t>(minY);
                    mt.w = static_cast<uint16_t>(maxX - minX);
                    mt.h = static_cast<uint16_t>(maxY - minY);
                    mt.coveredRawIdx = std::move(bkv.second);
                    macroTiles.push_back(std::move(mt));
                }
            }
        }

        const bool abortOnNewUndo = (!payload->undoProtectActive && rawTiles.size() >= 64);
        std::vector<size_t> unsentRawIdx;
        if (useMacro && !macroTiles.empty()) {
            std::vector<uint8_t> macroBuf;
            bool aborted = false;
            for (size_t mi = 0; mi < macroTiles.size(); ++mi) {
                const auto& mt = macroTiles[mi];
                if (!aborted && (!client_.isConnected() || sendWorkerStop_.load() ||
                                 (abortOnNewUndo && CspProcessBridge::instance().msSinceLastUndoKey() < 500ULL))) {
                    aborted = true;
                }
                if (aborted) {
                    unsentRawIdx.insert(unsentRawIdx.end(), mt.coveredRawIdx.begin(), mt.coveredRawIdx.end());
                    continue;
                }
                macroBuf.resize(static_cast<size_t>(mt.w) * mt.h * 4);
                for (uint16_t r = 0; r < mt.h; ++r) {
                    const size_t srcOff = (static_cast<size_t>((mt.y - payload->uy) + r) * payload->uw +
                                           static_cast<size_t>(mt.x - payload->ux)) * 4;
                    std::memcpy(macroBuf.data() + static_cast<size_t>(r) * mt.w * 4,
                                payload->rectRGBA.data() + srcOff,
                                static_cast<size_t>(mt.w) * 4);
                }
                TilePatchCmd cmd;
                cmd.layerId = payload->roomLayerId;
                cmd.x = mt.x; cmd.y = mt.y; cmd.w = mt.w; cmd.h = mt.h;
                cmd.rleRGBA = rleEncodeRGBA(macroBuf.data(), static_cast<size_t>(mt.w) * mt.h);
                if (!client_.sendTilePatchWithBackpressure(cmd, sendWorkerStop_, 5000)) {
                    aborted = true;
                    unsentRawIdx.insert(unsentRawIdx.end(), mt.coveredRawIdx.begin(), mt.coveredRawIdx.end());
                    writeUiLog("sendTilePatch(macro) backpressure/failure at " + std::to_string(mi) +
                               "/" + std::to_string(macroTiles.size()) + " -> rolling back unsent baseline!");
                }
            }
        } else {
            size_t failedFromIdx = rawTiles.size();
            for (size_t i = 0; i < rawTiles.size(); ++i) {
                if (!client_.isConnected() || sendWorkerStop_.load() ||
                    (abortOnNewUndo && CspProcessBridge::instance().msSinceLastUndoKey() < 500ULL)) {
                    failedFromIdx = i;
                    break;
                }
                const auto& rt = rawTiles[i];
                TilePatchCmd cmd;
                cmd.layerId = payload->roomLayerId;
                cmd.x = rt.x;
                cmd.y = rt.y;
                cmd.w = rt.w;
                cmd.h = rt.h;
                cmd.rleRGBA = rleEncodeRGBA(rt.rgba.data(), static_cast<size_t>(rt.w) * rt.h);
                if (!client_.sendTilePatchWithBackpressure(cmd, sendWorkerStop_, 5000)) {
                    failedFromIdx = i;
                    writeUiLog("sendTilePatch backpressure/failure at tile " + std::to_string(i) +
                               "/" + std::to_string(rawTiles.size()) + " -> rolling back unsent baseline for retry!");
                    break;
                }
            }
            for (size_t i = failedFromIdx; i < rawTiles.size(); ++i) {
                unsentRawIdx.push_back(i);
            }
        }
        if (!unsentRawIdx.empty() && client_.isConnected() && !sendWorkerStop_.load()) {
            // Roll back unsent tiles in lastSyncedRGBA & expand prevExt so the next sweep re-diffs & sends them!
            std::lock_guard<std::mutex> lk(directSyncMutex_);
            if (sessionGen == directSessionGen_.load(std::memory_order_acquire)) {
                auto it = roomToDirect_.find(payload->roomLayerId);
                if (it != roomToDirect_.end() &&
                    it->second.lastSyncedRGBA.size() == static_cast<size_t>(cw) * ch * 4) {
                    auto& b = it->second;
                    for (size_t i : unsentRawIdx) {
                        const auto& rt = rawTiles[i];
                        if (rt.beforeRgba.size() != static_cast<size_t>(rt.w) * rt.h * 4) continue;
                        for (uint16_t r = 0; r < rt.h; ++r) {
                            std::memcpy(b.lastSyncedRGBA.data() + (static_cast<size_t>(rt.y + r) * cw + rt.x) * 4,
                                        rt.beforeRgba.data() + static_cast<size_t>(r) * rt.w * 4,
                                        static_cast<size_t>(rt.w) * 4);
                        }
                        if (b.prevExtR <= b.prevExtL) {
                            b.prevExtL = rt.x; b.prevExtT = rt.y;
                            b.prevExtR = rt.x + rt.w; b.prevExtB = rt.y + rt.h;
                        } else {
                            b.prevExtL = std::min<int>(b.prevExtL, rt.x);
                            b.prevExtT = std::min<int>(b.prevExtT, rt.y);
                            b.prevExtR = std::max<int>(b.prevExtR, rt.x + rt.w);
                            b.prevExtB = std::max<int>(b.prevExtB, rt.y + rt.h);
                        }
                    }
                    needFullSweepAfterStroke_ = true;
                    fullSweepDueTick_ = GetTickCount64() + 180ULL;
                }
            }
        }
    }
}

void TeaDrawWindow::applyCspDockPosition() {
    if (!compactMode_ || dockMode_ == 0 || !hwnd_) return;
    HWND cspWnd = cspOwnerHwnd_;
    if (!cspWnd || !IsWindow(cspWnd)) cspWnd = CspNativeBridge::instance().getNativeMainWindow();
    if (!cspWnd || !IsWindow(cspWnd)) cspWnd = CspProcessBridge::instance().cspMainWindow();
    if (!cspWnd || !IsWindow(cspWnd) || IsIconic(cspWnd)) return;

    RECT cspRc{}, myRc{};
    if (!GetWindowRect(cspWnd, &cspRc) || !GetWindowRect(hwnd_, &myRc)) return;
    int myW = myRc.right - myRc.left;
    int myH = myRc.bottom - myRc.top;

    int x = cspRc.right - myW - 18;
    int y = cspRc.top + 88;
    if (dockMode_ == 2) { // Docked Bottom-Right inside CSP
        x = cspRc.right - myW - 18;
        y = cspRc.bottom - myH - 36;
    }
    if (x != myRc.left || y != myRc.top) {
        SetWindowPos(hwnd_, HWND_TOPMOST, x, y, myW, myH, SWP_NOACTIVATE);
    }
}

void TeaDrawWindow::onToggleAutoPull() {
    autoPullOn_ = !autoPullOn_;
    SetWindowTextW(btnAutoPull_, autoPullOn_ ? L"自动拉取笔迹: 开" : L"自动拉取笔迹: 关");
}

void TeaDrawWindow::onCycleDockMode() {
    dockMode_ = (dockMode_ + 1) % 3;
    const wchar_t* labels[3] = { L"悬浮", L"右侧", L"右下" };
    SetWindowTextW(btnDockMode_, labels[dockMode_]);
    applyCspDockPosition();
}

void TeaDrawWindow::syncCspThemeColors(bool force) {
    if (!compactMode_) return;
    CspThemeColors next{};
    if (!CspNativeBridge::instance().readThemeColors(next)) return;
    if (!force &&
        next.bg == theme_.bg &&
        next.card == theme_.card &&
        next.cardBorder == theme_.cardBorder &&
        next.textPrimary == theme_.textPrimary &&
        next.primaryBtn == theme_.primaryBtn) {
        return;
    }
    theme_ = next;
    if (brushBg_)    DeleteObject(brushBg_);
    if (brushCard_)  DeleteObject(brushCard_);
    if (brushInput_) DeleteObject(brushInput_);
    brushBg_    = CreateSolidBrush(theme_.bg);
    brushCard_  = CreateSolidBrush(theme_.card);
    brushInput_ = CreateSolidBrush(theme_.inputBg);
    if (hwnd_ && IsWindow(hwnd_)) {
        RedrawWindow(hwnd_, nullptr, nullptr, RDW_INVALIDATE | RDW_ALLCHILDREN | RDW_UPDATENOW);
    }
}

void TeaDrawWindow::refreshTargetDocList(bool forceSelectCurrent) {
    if (!compactMode_ || !CspNativeBridge::instance().isReady()) return;

    NativeCspDocumentInfo live{};
    bool hasLive = CspNativeBridge::instance().queryActiveDocumentInfo(live);
    if (hasLive && live.titleUtf8.empty()) {
        // Also check single floating canvas window if user focused our panel
        auto list = CspNativeBridge::instance().enumerateOpenCanvasWindows(hwnd_);
        if (!list.empty() && list[0].docRootPtr == live.docRootPtr) {
            live = list[0];
        }
    }

    const bool changed = (hasLive != hasActiveDoc_) ||
                         (hasLive && (live.docRootPtr  != activeDocInfo_.docRootPtr ||
                                      live.width       != activeDocInfo_.width ||
                                      live.height      != activeDocInfo_.height ||
                                      live.totalLayers != activeDocInfo_.totalLayers ||
                                      live.titleUtf8   != activeDocInfo_.titleUtf8 ||
                                      live.filePathW   != activeDocInfo_.filePathW));
    if (!changed && !forceSelectCurrent) return;

    const uintptr_t prevRoot = selectedTargetDocRoot_;
    hasActiveDoc_ = hasLive;
    if (hasLive) {
        activeDocInfo_         = live;
        selectedTargetDocRoot_ = live.docRootPtr;
        selectedDocLayerCount_ = live.totalLayers;
        if (selectedTargetDocRoot_ != prevRoot) {
            collabModeManual_ = false;
            attachClipManual_ = false;
        }
    } else {
        activeDocInfo_         = NativeCspDocumentInfo{};
        selectedTargetDocRoot_ = 0;
        selectedDocLayerCount_ = 0;
        collabModeManual_      = false;
        attachClipManual_      = false;
    }

    updateCollabModeAutoDefault(selectedDocLayerCount_);
    tryAutoLocateClipForSelectedDoc(forceSelectCurrent || selectedTargetDocRoot_ != prevRoot);
    InvalidateRect(hwnd_, nullptr, FALSE);
}

void TeaDrawWindow::refreshAttachClipButtonText() {
    if (!btnAttachClip_) return;
    if (attachedClipPath_.empty() || attachedClipName_.empty()) {
        SetWindowTextW(btnAttachClip_, L"选择 .clip 文件");
        return;
    }
    char sizeStr[32];
    if (attachedClipBytes_ >= 1024ULL * 1024ULL) {
        snprintf(sizeStr, sizeof(sizeStr), "%.1fMB", static_cast<double>(attachedClipBytes_) / (1024.0 * 1024.0));
    } else {
        snprintf(sizeStr, sizeof(sizeStr), "%.0fKB", static_cast<double>(attachedClipBytes_) / 1024.0);
    }
    std::string btnTxt = (attachClipEnabled_ ? "已附带 · " : "未附带 · ") +
                         attachedClipName_ + " (" + sizeStr + ")";
    SetWindowTextW(btnAttachClip_, utf8ToWide(btnTxt).c_str());
}

void TeaDrawWindow::tryAutoLocateClipForSelectedDoc(bool force) {
    if (!compactMode_ || attachClipManual_) return;
    std::string curTitle;
    std::wstring directPath;
    if (hasActiveDoc_) {
        curTitle   = activeDocInfo_.titleUtf8;
        directPath = activeDocInfo_.filePathW;
    }
    if (!force && curTitle == lastAutoLocateTitle_ && directPath.empty()) return;
    lastAutoLocateTitle_ = curTitle;

    std::wstring foundPath;
    size_t foundBytes = 0;
    bool located = false;
    if (!directPath.empty()) {
        std::error_code ec;
        std::filesystem::path dp(directPath);
        std::wstring ext = dp.extension().wstring();
        for (auto& ch : ext) ch = static_cast<wchar_t>(towlower(ch));
        if (ext == L".clip" && std::filesystem::is_regular_file(dp, ec)) {
            auto sz = std::filesystem::file_size(dp, ec);
            if (!ec && sz > 0 && sz <= 256ULL * 1024ULL * 1024ULL) {
                foundPath  = directPath;
                foundBytes = static_cast<size_t>(sz);
                located    = true;
            }
        }
    }
    if (!located && !curTitle.empty()) {
        located = autoLocateClipFileByTitle(curTitle, foundPath, foundBytes);
    }

    if (located) {
        attachedClipPath_  = foundPath;
        attachedClipName_  = wideToUtf8(std::filesystem::path(foundPath).filename().wstring());
        attachedClipBytes_ = foundBytes;
        attachClipEnabled_ = false;
    } else {
        attachedClipPath_.clear();
        attachedClipName_.clear();
        attachedClipBytes_ = 0;
        attachClipEnabled_ = false;
    }
    refreshAttachClipButtonText();
    if (collabExistingMode_) {
        updateControlVisibility();
    }
}

void TeaDrawWindow::refreshCollabModeButtonText() {
    if (!btnCollabMode_) return;
    SetWindowTextW(btnCollabMode_, L"附带 .clip 底稿（大工程可选）");
    InvalidateRect(btnCollabMode_, nullptr, FALSE);
}

void TeaDrawWindow::updateCollabModeAutoDefault(int totalLayers) {
    if (collabModeManual_) return;
    // Small/normal canvases (<= 7 layers, e.g. blank or 3-6 layer drawings) sync existing layers directly
    // without needing .clip distribution; only large projects (>= 8 layers) auto-reveal the .clip row.
    const bool wantClipMode = (totalLayers >= 8);
    if (collabExistingMode_ != wantClipMode) {
        collabExistingMode_ = wantClipMode;
        if (!collabExistingMode_) {
            attachClipEnabled_ = false;
            refreshAttachClipButtonText();
        }
        refreshCollabModeButtonText();
        updateControlVisibility();
    } else {
        refreshCollabModeButtonText();
    }
}

void TeaDrawWindow::onToggleCollabMode() {
    collabModeManual_   = true;
    collabExistingMode_ = !collabExistingMode_;
    if (!collabExistingMode_) {
        attachClipEnabled_ = false;
        refreshAttachClipButtonText();
    }
    refreshCollabModeButtonText();
    toastText_.clear();
    updateControlVisibility();
}

void TeaDrawWindow::onAttachClipFile() {
    // If we already auto-located the current canvas's .clip file, clicking simply toggles ON/OFF in 1 click!
    if (!attachedClipPath_.empty()) {
        attachClipEnabled_ = !attachClipEnabled_;
        refreshAttachClipButtonText();
        toastText_.clear();
        InvalidateRect(hwnd_, nullptr, FALSE);
        return;
    }
    onClearClipFile();
}

void TeaDrawWindow::onClearClipFile() {
    wchar_t fileBuf[MAX_PATH] = {};
    OPENFILENAMEW ofn{};
    ofn.lStructSize = sizeof(ofn);
    ofn.hwndOwner   = hwnd_;
    ofn.lpstrFilter = L"CLIP STUDIO PAINT (*.clip)\0*.clip\0所有文件 (*.*)\0*.*\0";
    ofn.lpstrFile   = fileBuf;
    ofn.nMaxFile    = MAX_PATH;
    ofn.lpstrTitle  = L"选择 .clip 文件";
    ofn.Flags       = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST | OFN_NOCHANGEDIR;
    if (!GetOpenFileNameW(&ofn)) return;

    std::error_code ec;
    auto sz = std::filesystem::file_size(fileBuf, ec);
    if (ec || sz == 0 || sz > 256ULL * 1024ULL * 1024ULL) {
        MessageBoxW(hwnd_, L"所选 .clip 文件为空或超过 256 MB 限制。", L"选择失败", MB_ICONWARNING);
        return;
    }

    attachedClipPath_  = fileBuf;
    attachedClipName_  = wideToUtf8(std::filesystem::path(fileBuf).filename().wstring());
    attachedClipBytes_ = static_cast<size_t>(sz);
    attachClipEnabled_ = true;
    attachClipManual_  = true;
    refreshAttachClipButtonText();
    toastText_.clear();
    updateControlVisibility();
}

bool TeaDrawWindow::tryMatchOpenLocalClip(uint16_t cw, uint16_t ch,
                                          const std::vector<LayerMeta>& roomLayers,
                                          const std::string& expectedClipFileName) {
    if (cw == 0 || ch == 0) return false;
    uint32_t curW = 0, curH = 0;
    auto& native = CspNativeBridge::instance();
    uintptr_t curRoot = native.getCurrentDocumentRootPtr();
    if (curRoot == 0 || !native.getCurrentCanvasSize(curW, curH) || curW != cw || curH != ch) {
        return false;
    }

    auto normalizeTitle = [](std::string s) -> std::string {
        auto trimSpace = [](std::string& v) {
            while (!v.empty() && (v.front() == ' ' || v.front() == '\t')) v.erase(v.begin());
            while (!v.empty() && (v.back() == ' ' || v.back() == '\t' || v.back() == '*')) v.pop_back();
        };
        trimSpace(s);
        // Strip path prefix if any
        size_t sl = s.find_last_of("/\\");
        if (sl != std::string::npos) s = s.substr(sl + 1);
        // Lowercase ASCII for extension/title compare
        std::string low = s;
        for (char& c : low) {
            if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
        }
        auto stripSuffix = [&](const char* suf) {
            const size_t slen = std::strlen(suf);
            if (low.size() > slen && low.compare(low.size() - slen, slen, suf) == 0) {
                s.resize(s.size() - slen);
                low.resize(low.size() - slen);
            }
        };
        stripSuffix(".clip");
        stripSuffix(".lip");
        stripSuffix(".psd");
        stripSuffix(".png");
        trimSpace(low);
        return low;
    };

    auto isGenericDocTitle = [](const std::string& lowTitle) -> bool {
        if (lowTitle.empty()) return true;
        if (lowTitle.rfind("collab_", 0) == 0) return true;
        if (lowTitle.rfind("画布", 0) == 0 || lowTitle.rfind("插画", 0) == 0 ||
            lowTitle.rfind("未命名", 0) == 0 || lowTitle.rfind("canvas", 0) == 0 ||
            lowTitle.rfind("illustration", 0) == 0 || lowTitle.rfind("untitled", 0) == 0) {
            return true;
        }
        return false;
    };

    auto localAll = native.listAllLayersRecursive();
    int localRasterCount = 0;
    for (const auto& nl : localAll) {
        if (!nl.isGroup && !isPaperLayerName(nl.nameUtf8)) {
            ++localRasterCount;
        }
    }

    bool hasBasePreview = false;
    int matchedPaths    = 0;
    int matchedCustom   = 0;
    for (const auto& rl : roomLayers) {
        if (rl.treePath == "__BASE_PREVIEW__") {
            hasBasePreview = true;
            continue;
        }
        if (rl.treePath.empty()) continue;
        for (const auto& nl : localAll) {
            if (!nl.isGroup && nl.treePath == rl.treePath) {
                ++matchedPaths;
                if (!isDefaultCspLayerName(nl.nameUtf8) || rl.treePath.find('/') != std::string::npos) {
                    ++matchedCustom;
                }
                break;
            }
        }
    }

    bool titleMatched = false;
    NativeCspDocumentInfo liveDoc{};
    if (native.queryActiveDocumentInfo(liveDoc) && liveDoc.docRootPtr == curRoot) {
        const std::string localTitle = normalizeTitle(liveDoc.titleUtf8);
        if (!isGenericDocTitle(localTitle)) {
            if (!expectedClipFileName.empty()) {
                const std::string expTitle = normalizeTitle(expectedClipFileName);
                if (!isGenericDocTitle(expTitle) && localTitle == expTitle) {
                    titleMatched = true;
                }
            }
            if (!titleMatched) {
                std::string rn = client_.roomName();
                size_t sep = rn.find(" · ");
                if (sep != std::string::npos) {
                    const std::string roomTitle = normalizeTitle(rn.substr(0, sep));
                    if (!isGenericDocTitle(roomTitle) && localTitle == roomTitle) {
                        titleMatched = true;
                    }
                }
            }
        }
    }

    const bool strongMatch =
        (matchedCustom >= 1) ||
        (matchedPaths >= 2) ||
        (hasBasePreview && matchedPaths >= 1 && localRasterCount >= 4) ||
        (titleMatched && (matchedPaths >= 1 || localRasterCount >= 2));

    if (!strongMatch) return false;

    matchedLocalClipProject_ = true;
    autoOpenedBlankCanvas_   = true;
    waitingForProjectOpen_   = false;
    waitingForBlankCanvas_   = false;
    {
        std::lock_guard<std::mutex> lk(directSyncMutex_);
        boundDocRootPtr_ = curRoot;
    }
    writeUiLog("autoMatchLocalClip: matchedPaths=" + std::to_string(matchedPaths) +
               " custom=" + std::to_string(matchedCustom) +
               " localRasters=" + std::to_string(localRasterCount) +
               " titleMatch=" + std::to_string(titleMatched ? 1 : 0) +
               " -> 1:1 local bind!");
    lastSyncText_ = "已匹配本地工程";
    toastText_    = "已匹配本地工程";
    if (hwnd_ && IsWindow(hwnd_)) InvalidateRect(hwnd_, nullptr, FALSE);
    return true;
}

void TeaDrawWindow::handleProjectFileReceived(ReceivedProjectPayload* payload) {
    std::unique_ptr<ReceivedProjectPayload> guard(payload);
    if (!payload || payload->fileName.empty() || payload->bytes.empty()) return;

    // If the friend ALREADY opened the identical .clip locally (e.g. received via QQ earlier),
    // bind 1:1 directly to the open tab instead of saving a duplicate copy and opening a second tab!
    if (matchedLocalClipProject_ ||
        tryMatchOpenLocalClip(client_.canvasWidth(), client_.canvasHeight(),
                              client_.getLayerList(), payload->fileName)) {
        writeUiLog("handleProjectFileReceived: already matched open local .clip (" + payload->fileName + "), skipping duplicate reopen!");
        return;
    }

    wchar_t docsPath[MAX_PATH] = {};
    if (FAILED(SHGetFolderPathW(nullptr, CSIDL_PERSONAL, nullptr, 0, docsPath))) {
        GetTempPathW(MAX_PATH, docsPath);
    }
    std::filesystem::path projDir = std::filesystem::path(docsPath) / L"CSPPaletea_Projects";
    std::error_code ec;
    std::filesystem::create_directories(projDir, ec);

    // Strip any path separators and ALWAYS generate a unique timestamped filename so we NEVER overwrite
    // a friend's previously saved .clip work from an earlier session!
    std::wstring safeName = std::filesystem::path(utf8ToWide(payload->fileName)).filename().wstring();
    if (safeName.empty()) safeName = L"collab_project.clip";
    std::filesystem::path dstPath = makeUniqueProjectFilePath(projDir, safeName, L".clip");

    std::ofstream ofs(dstPath, std::ios::binary | std::ios::trunc);
    if (!ofs) {
        toastText_ = "保存底稿失败";
        InvalidateRect(hwnd_, nullptr, FALSE);
        return;
    }
    ofs.write(reinterpret_cast<const char*>(payload->bytes.data()),
              static_cast<std::streamsize>(payload->bytes.size()));
    ofs.close();

    // Pause layer creation until CSP finishes opening the received .clip project so layers bind 1:1!
    waitingForProjectOpen_ = true;
    waitingForBlankCanvas_ = false;
    autoOpenedBlankCanvas_ = true;
    projectOpenStartTick_  = GetTickCount64();
    lastSyncText_ = "正在打开底稿: " + payload->fileName;
    toastText_    = "正在打开底稿...";
    InvalidateRect(hwnd_, nullptr, FALSE);

    wchar_t cspExePath[MAX_PATH] = {};
    if (GetModuleFileNameW(nullptr, cspExePath, MAX_PATH) > 0) {
        std::wstring arg = L"\"" + dstPath.wstring() + L"\"";
        ShellExecuteW(nullptr, L"open", cspExePath, arg.c_str(), nullptr, SW_SHOWNORMAL);
    } else {
        ShellExecuteW(nullptr, L"open", dstPath.wstring().c_str(), nullptr, nullptr, SW_SHOWNORMAL);
    }
}

bool TeaDrawWindow::autoOpenBlankCanvasInCsp(uint16_t cw, uint16_t ch) {
    if (!compactMode_ || cw == 0 || ch == 0) return false;

    // Generate an opaque white PNG so the joining peer gets a crisp white "纸张" background (not checkerboard)!
    std::vector<uint8_t> pngBytes;
    if (!CanvasEngine::writeBlankWhitePngBytes(cw, ch, pngBytes) || pngBytes.empty()) {
        return false;
    }

    wchar_t docsPath[MAX_PATH] = {};
    if (FAILED(SHGetFolderPathW(nullptr, CSIDL_PERSONAL, nullptr, 0, docsPath))) {
        GetTempPathW(MAX_PATH, docsPath);
    }
    std::filesystem::path projDir = std::filesystem::path(docsPath) / L"CSPPaletea_Projects";
    std::error_code ec;
    std::filesystem::create_directories(projDir, ec);

    wchar_t baseName[64];
    swprintf_s(baseName, L"Collab_%ux%u.png", static_cast<unsigned>(cw), static_cast<unsigned>(ch));
    std::filesystem::path dstPath = makeUniqueProjectFilePath(projDir, baseName, L".png");

    std::ofstream ofs(dstPath, std::ios::binary | std::ios::trunc);
    if (!ofs) return false;
    ofs.write(reinterpret_cast<const char*>(pngBytes.data()), static_cast<std::streamsize>(pngBytes.size()));
    ofs.close();

    wchar_t cspExePath[MAX_PATH] = {};
    if (GetModuleFileNameW(nullptr, cspExePath, MAX_PATH) == 0) {
        return false;
    }

    preAutoOpenDocRootPtr_ = CspNativeBridge::instance().getCurrentDocumentRootPtr();
    autoOpenedBlankCanvas_ = true;
    waitingForBlankCanvas_ = true;
    waitingForProjectOpen_ = true;
    projectOpenStartTick_  = GetTickCount64();

    lastSyncText_ = "正在新建 " + std::to_string(cw) + "×" + std::to_string(ch) + " 画布...";
    toastText_    = "正在新建画布...";
    InvalidateRect(hwnd_, nullptr, FALSE);

    std::wstring arg = L"\"" + dstPath.wstring() + L"\"";
    HINSTANCE res = ShellExecuteW(nullptr, L"open", cspExePath, arg.c_str(), nullptr, SW_SHOWNORMAL);
    writeUiLog("autoOpenBlankCanvasInCsp: " + std::to_string(cw) + "x" + std::to_string(ch) +
               " bytes=" + std::to_string(pngBytes.size()) +
               " res=" + std::to_string(reinterpret_cast<intptr_t>(res)));
    return reinterpret_cast<intptr_t>(res) > 32;
}

void TeaDrawWindow::refreshState() {
    if (reconnecting_) {
        pumpAutoReconnect();
    }
    if (compactMode_) {
        syncCspThemeColors(false);
        applyCspDockPosition();
        if (directRasterMode_ && client_.isConnected()) {
            syncDirectNativeLayers();
            retryFailedRemoteWritesDirect();
        }
    }
    // Live-refresh the Host's target CSP canvas/window selector while not in a room
    if (!client_.isConnected() && !reconnecting_ && compactMode_ && setupTab_ == 0) {
        refreshTargetDocList(false);
    }
    InvalidateRect(hwnd_, nullptr, FALSE);
}

struct TeaDrawWindow::AsyncConnectResult {
    uint64_t    reqGen            = 0;
    bool        isRemoteCreate    = false;
    bool        ok                = false;
    bool        cancelled         = false;
    std::string errMsg;
    std::string host;
    uint16_t    port              = kDefaultPort;
    std::string roomId;
    uint64_t    savedHostTok      = 0;
    std::string nick;
    std::string password;
    RoomConfig  cfg;
    bool        useDirectRouteB   = false;
    bool        hostHasOpenCanvas = false;
    bool        hasLiveDoc        = false;
    NativeCspDocumentInfo liveDoc{};
};

void TeaDrawWindow::cancelPendingAsyncConnect(bool waitForThread) {
    connectReqGen_.fetch_add(1, std::memory_order_acq_rel);
    connectAbort_.store(true, std::memory_order_release);
    client_.cancelPendingConnect();
    connectingAsync_ = false;
    if (waitForThread && connectThread_.joinable() && connectThread_.get_id() != std::this_thread::get_id()) {
        connectThread_.join();
        connectInFlight_.store(false, std::memory_order_release);
        connectAbort_.store(false, std::memory_order_release);
    }
}

void TeaDrawWindow::cancelBaseProjectUpload() {
    baseProjUploadCancel_.store(true, std::memory_order_release);
    if (baseProjUploadThread_.joinable() && baseProjUploadThread_.get_id() != std::this_thread::get_id()) {
        baseProjUploadThread_.join();
    }
    baseProjUploadCancel_.store(false, std::memory_order_release);
}

void TeaDrawWindow::startManagedBaseProjectUpload(std::string fileName, std::vector<uint8_t> bytes) {
    cancelBaseProjectUpload();
    if (fileName.empty() || bytes.empty()) return;
    baseProjUploadCancel_.store(false, std::memory_order_release);
    toastText_ = "正在上传底稿，完成后自动同步...";
    HWND uiHwnd = hwnd_;
    auto upBytes = std::make_shared<std::vector<uint8_t>>(std::move(bytes));
    baseProjUploadThread_ = std::thread([this, upName = std::move(fileName), upBytes = std::move(upBytes), uiHwnd]() {
        bool ok = client_.uploadBaseProjectFile(upName, *upBytes, &baseProjUploadCancel_);
        if (baseProjUploadCancel_.load(std::memory_order_acquire)) return;
        if (uiHwnd && IsWindow(uiHwnd)) {
            auto* msg = new std::string(ok ? "底稿已上传" : "底稿上传失败，请重新建房或手动发送");
            PostMessageW(uiHwnd, WM_APP_STATUS_TEXT, 0, reinterpret_cast<LPARAM>(msg));
        }
    });
}

void TeaDrawWindow::handleAsyncConnectResult(AsyncConnectResult* rawRes) {
    std::unique_ptr<AsyncConnectResult> res(rawRes);
    if (!connectInFlight_.load(std::memory_order_acquire) &&
        connectThread_.joinable() && connectThread_.get_id() != std::this_thread::get_id()) {
        connectThread_.join();
    }
    if (!res) {
        connectingAsync_ = false;
        updateControlVisibility();
        return;
    }
    const bool stale = (res->reqGen != connectReqGen_.load(std::memory_order_acquire));
    if (stale || res->cancelled) {
        // Stale/cancelled background attempt finished: clean up quietly without touching current UI state
        if (res->ok) client_.disconnect();
        if (!stale) {
            connectingAsync_ = false;
            toastText_ = "已取消连接";
            updateControlVisibility();
        }
        return;
    }
    connectingAsync_ = false;
    if (!res->ok) {
        toastText_.clear();
        updateControlVisibility();
        MessageBoxW(hwnd_, utf8ToWide(res->errMsg).c_str(),
                    res->isRemoteCreate ? L"创建房间失败" : L"加入房间失败", MB_ICONERROR);
        return;
    }

    if (res->isRemoteCreate) {
        const std::string assignedRid = client_.roomId();
        const uint64_t    tok         = client_.hostToken();
        roomAddressText_     = res->host + ":" + std::to_string(res->port) +
                               (assignedRid.empty() ? "" : ("/" + assignedRid));
        roomNetBadgeText_    = "服务器";
        activeRemoteRoomKey_ = roomAddressText_;
        if (tok != 0) {
            saveHostToken(activeRemoteRoomKey_, tok);
        }
        // Pre-fill Join address box with complete copy-pasteable address so returning after 暂退 is 1 click!
        {
            SetWindowTextW(editHost_, utf8ToWide(roomAddressText_).c_str());
            saveJoinHostW(utf8ToWide(roomAddressText_));
        }

        lastJoinHost_      = res->host;
        lastJoinPort_      = res->port;
        lastJoinRoomId_    = assignedRid;
        lastJoinHostToken_ = tok;
        lastJoinNick_      = res->nick;
        lastJoinPass_      = res->password;
        canAutoReconnect_  = true;
        reconnecting_      = false;
        disconnectedAlert_ = false;
        reconnectAttempt_  = 0;

        if (!res->cfg.baseProjectFileName.empty() && !res->cfg.baseProjectBytes.empty()) {
            startManagedBaseProjectUpload(std::move(res->cfg.baseProjectFileName),
                                          std::move(res->cfg.baseProjectBytes));
        }
        if (res->useDirectRouteB) {
            directRasterMode_ = true;
            SetWindowTextW(btnSyncNow_, L"在 CSP 中定位选中图层 / 强制同步");
            writeUiLog("onCreateRoom(remote) directRasterMode=1 canvas=" + std::to_string(res->cfg.canvasWidth) + "x" +
                       std::to_string(res->cfg.canvasHeight) + " hostHasOpenCanvas=" +
                       std::to_string(res->hostHasOpenCanvas ? 1 : 0));
            if (!res->hostHasOpenCanvas) {
                autoOpenBlankCanvasInCsp(res->cfg.canvasWidth, res->cfg.canvasHeight);
            } else {
                autoOpenedBlankCanvas_ = true;
                {
                    std::lock_guard<std::mutex> lk(directSyncMutex_);
                    boundDocRootPtr_ = res->liveDoc.docRootPtr;
                }
                lastSyncText_ = "正在同步图层...";
                importExistingProjectLayersToRoom(res->cfg.canvasWidth, res->cfg.canvasHeight);
            }
            HWND cspWnd = (res->hasLiveDoc && res->liveDoc.hwnd && IsWindow(res->liveDoc.hwnd))
                ? res->liveDoc.hwnd
                : CspNativeBridge::instance().getNativeMainWindow();
            if (!cspWnd) cspWnd = CspProcessBridge::instance().cspMainWindow();
            if (cspWnd && IsWindow(cspWnd)) SetForegroundWindow(cspWnd);
        }
        if (toastText_ == "正在连接...") toastText_.clear();
        updateControlVisibility();
        return;
    }

    // Remote/LAN Join succeeded
    const std::string fullAddr = res->host + ":" + std::to_string(res->port) +
                                 (res->roomId.empty() ? "" : ("/" + res->roomId));
    activeRemoteRoomKey_ = (!res->roomId.empty() && client_.isRemoteServerRoom()) ? fullAddr : std::string();
    lastJoinHost_        = res->host;
    lastJoinPort_        = res->port;
    lastJoinRoomId_      = res->roomId;
    lastJoinHostToken_   = client_.hostToken() != 0 ? client_.hostToken() : res->savedHostTok;
    lastJoinNick_        = res->nick;
    lastJoinPass_        = res->password;
    canAutoReconnect_    = true;
    reconnecting_        = false;
    disconnectedAlert_   = false;
    reconnectAttempt_    = 0;
    if (compactMode_) {
        writeUiLog("onJoinRoom directRasterMode=1 roomCanvas=" +
                   std::to_string(client_.canvasWidth()) + "x" + std::to_string(client_.canvasHeight()));
        directRasterMode_        = true;
        autoOpenedBlankCanvas_   = false;
        waitingForBlankCanvas_   = false;
        matchedLocalClipProject_ = false;
        // NOTE: Do NOT reset projectFileIncoming_ here! connectToRoom() on connectThread_ may have
        // already received ProjectFileBegin/Chunk and set projectFileIncoming_=true before this UI message ran.
        joinConnectedTick_     = GetTickCount64();
        preAutoOpenDocRootPtr_ = CspNativeBridge::instance().getCurrentDocumentRootPtr();
        lastSyncText_ = "正在准备画布...";
        HWND cspWnd = CspNativeBridge::instance().getNativeMainWindow();
        if (!cspWnd) cspWnd = CspProcessBridge::instance().cspMainWindow();
        if (cspWnd && IsWindow(cspWnd)) SetForegroundWindow(cspWnd);
    }
    toastText_.clear();
    updateControlVisibility();
}

void TeaDrawWindow::onCreateRoom() {
    if (connectingAsync_) {
        cancelPendingAsyncConnect(false);
        toastText_ = "已取消连接";
        updateControlVisibility();
        return;
    }
    if (connectInFlight_.load(std::memory_order_acquire)) {
        toastText_ = "上一次连接正在结束，请稍候...";
        InvalidateRect(hwnd_, nullptr, FALSE);
        return;
    }
    std::string nick = wideToUtf8(getControlTextW(editNick_));
    while (!nick.empty() && std::isspace(static_cast<unsigned char>(nick.front()))) nick.erase(nick.begin());
    while (!nick.empty() && std::isspace(static_cast<unsigned char>(nick.back())))  nick.pop_back();
    if (nick.empty()) {
        nickErrorHighlight_ = true;
        toastText_ = "请先填写昵称";
        SetFocus(editNick_);
        InvalidateRect(hwnd_, nullptr, FALSE);
        return;
    }
    nickErrorHighlight_ = false;
    saveNicknameW(utf8ToWide(nick));
    saveCreateOnRemoteServer(createOnRemoteServer_);
    onDisconnect();

    int portVal = _wtoi(getControlTextW(editPort_).c_str());
    if (portVal <= 0 || portVal > 65535) portVal = kDefaultPort;
    if (!createOnRemoteServer_) {
        savePort(static_cast<uint16_t>(portVal));
    }

    // Query currently focused CSP canvas live
    NativeCspDocumentInfo liveDoc{};
    bool hasLiveDoc = false;
    if (compactMode_ && CspNativeBridge::instance().isReady()) {
        hasLiveDoc = CspNativeBridge::instance().queryActiveDocumentInfo(liveDoc);
    }

    RoomConfig cfg;
    cfg.roomName = hasLiveDoc && !liveDoc.titleUtf8.empty()
        ? (liveDoc.titleUtf8 + " · " + nick)
        : (nick + " 的房间");
    cfg.port = static_cast<uint16_t>(portVal);
    cfg.password = wideToUtf8(getControlTextW(editPassword_));
    cfg.autoCreatePeerLayer = true;

    if (compactMode_ && !CspDirectRasterBridge::instance().isReady()) {
        CspLiveRenderLayer::instance().initializeInCurrentProcess();
    }
    const bool useDirectRouteB = (compactMode_ && CspDirectRasterBridge::instance().isReady() &&
                                  CspNativeBridge::instance().isReady());
    if (compactMode_ && !useDirectRouteB) {
        writeUiLog("onCreateRoom aborted: native direct raster bridge not ready!");
        MessageBoxW(hwnd_,
                    L"图层同步未就绪，请重启 CSP 后重试。\n日志：%TEMP%\\CSPPaletea.log",
                    L"无法创建房间", MB_ICONERROR);
        return;
    }
    const bool hostHasOpenCanvas = (hasLiveDoc && liveDoc.docRootPtr != 0);
    if (useDirectRouteB && hostHasOpenCanvas) {
        // Always import existing raster layers cleanly in bottom-to-top order (no extra duplicate blank layer).
        cfg.autoCreateHostLayer = false;
    }

    uint32_t cspW = 0, cspH = 0;
    if (hasLiveDoc && liveDoc.width > 0 && liveDoc.height > 0) {
        cfg.canvasWidth  = static_cast<uint16_t>(std::min<uint32_t>(liveDoc.width, 8192));
        cfg.canvasHeight = static_cast<uint16_t>(std::min<uint32_t>(liveDoc.height, 8192));
    } else if (CspNativeBridge::instance().isReady() &&
               CspNativeBridge::instance().getCurrentCanvasSize(cspW, cspH)) {
        cfg.canvasWidth  = static_cast<uint16_t>(std::min<uint32_t>(cspW, 8192));
        cfg.canvasHeight = static_cast<uint16_t>(std::min<uint32_t>(cspH, 8192));
    } else if (sizePreset_ == 1) {
        cfg.canvasWidth = 1920; cfg.canvasHeight = 1080;
    } else if (sizePreset_ == 2) {
        cfg.canvasWidth = 2480; cfg.canvasHeight = 3508;
    } else {
        cfg.canvasWidth = 2000; cfg.canvasHeight = 2000;
    }

    // Load optional attached .clip base project file ONLY when collabExistingMode_ & attachClipEnabled_ are both ON!
    if (collabExistingMode_ && attachClipEnabled_ && !attachedClipPath_.empty() && !attachedClipName_.empty()) {
        std::ifstream ifs(attachedClipPath_, std::ios::binary | std::ios::ate);
        if (ifs) {
            auto fsz = ifs.tellg();
            if (fsz > 0 && static_cast<uint64_t>(fsz) <= 256ULL * 1024ULL * 1024ULL) {
                cfg.baseProjectBytes.resize(static_cast<size_t>(fsz));
                ifs.seekg(0, std::ios::beg);
                ifs.read(reinterpret_cast<char*>(cfg.baseProjectBytes.data()), fsz);
                cfg.baseProjectFileName = attachedClipName_;
            }
        }
    }

    std::string err;
    activeRemoteRoomKey_.clear();
    if (compactMode_ && createOnRemoteServer_) {
        std::wstring rawSrvW = getControlTextW(editCreateServer_);
        std::string rawSrv = wideToUtf8(rawSrvW);
        std::string srvHost;
        uint16_t srvPort = kDefaultPort;
        std::string ignoredRid;
        if (!parseRoomAddress(rawSrv, srvHost, srvPort, ignoredRid) || srvHost.empty()) {
            toastText_ = "请先填写服务器地址";
            SetFocus(editCreateServer_);
            InvalidateRect(hwnd_, nullptr, FALSE);
            return;
        }
        saveCreateServerW(utf8ToWide(srvHost + ":" + std::to_string(srvPort)));

        // Non-blocking cancellable remote room creation so slow/unreachable servers never freeze the UI!
        if (connectThread_.joinable()) connectThread_.join();
        const uint64_t myGen = connectReqGen_.fetch_add(1, std::memory_order_acq_rel) + 1;
        connectingAsync_ = true;
        connectInFlight_.store(true, std::memory_order_release);
        connectAbort_.store(false, std::memory_order_release);
        toastText_ = "正在连接服务器...";
        updateControlVisibility();

        auto job = std::make_shared<AsyncConnectResult>();
        job->reqGen            = myGen;
        job->isRemoteCreate    = true;
        job->host              = srvHost;
        job->port              = srvPort;
        job->nick              = nick;
        job->password          = cfg.password;
        job->cfg               = std::move(cfg);
        job->useDirectRouteB   = useDirectRouteB;
        job->hostHasOpenCanvas = hostHasOpenCanvas;
        job->hasLiveDoc        = hasLiveDoc;
        job->liveDoc           = liveDoc;
        HWND uiHwnd = hwnd_;

        connectThread_ = std::thread([this, job, myGen, uiHwnd]() {
            std::string cerr;
            bool ok = false;
            if (!connectAbort_.load(std::memory_order_acquire) &&
                connectReqGen_.load(std::memory_order_acquire) == myGen) {
                ok = client_.createRemoteRoom(job->host, job->port, job->nick, job->password,
                                              job->cfg.canvasWidth, job->cfg.canvasHeight,
                                              job->cfg.roomName, job->cfg.autoCreateHostLayer, &cerr);
            }
            const bool cancelled = connectAbort_.load(std::memory_order_acquire) ||
                                   connectReqGen_.load(std::memory_order_acquire) != myGen;
            if (cancelled && ok) {
                client_.disconnect();
                ok = false;
            }
            connectInFlight_.store(false, std::memory_order_release);
            auto* out = new AsyncConnectResult(std::move(*job));
            out->ok        = ok;
            out->cancelled = cancelled;
            out->errMsg    = std::move(cerr);
            if (uiHwnd && IsWindow(uiHwnd)) {
                PostMessageW(uiHwnd, WM_APP_CONNECT_RESULT, 0, reinterpret_cast<LPARAM>(out));
            } else {
                delete out;
            }
        });
        return;
    } else {
        if (!server_.start(cfg, &err)) {
            MessageBoxW(hwnd_, utf8ToWide(err).c_str(), L"创建房间失败", MB_ICONERROR);
            return;
        }

        uint16_t actualPort = server_.boundPort();
        auto bestNet = pickBestShareableIP();
        roomAddressText_  = bestNet.ip + ":" + std::to_string(actualPort);
        roomNetBadgeText_ = bestNet.label;
        SetWindowTextW(editPort_, std::to_wstring(actualPort).c_str());

        if (!client_.connectToRoom("127.0.0.1", actualPort, nick, cfg.password, &err)) {
            server_.stop();
            return;
        }
        canAutoReconnect_ = false;
    }
    if (useDirectRouteB) {
        // Route B: 100% Native Multi-Layer Direct Sync (ZERO adjustment layer, true Alpha, native .clip save!)
        directRasterMode_ = true;
        SetWindowTextW(btnSyncNow_, L"在 CSP 中定位选中图层 / 强制同步");
        writeUiLog("onCreateRoom directRasterMode=1 canvas=" + std::to_string(cfg.canvasWidth) + "x" +
                   std::to_string(cfg.canvasHeight) + " existingMode=" + std::to_string(collabExistingMode_ ? 1 : 0) +
                   " hostHasOpenCanvas=" + std::to_string(hostHasOpenCanvas ? 1 : 0));
        if (!hostHasOpenCanvas) {
            // Host started from an empty CSP window (no canvas open yet): auto-generate & open a blank collab canvas!
            autoOpenBlankCanvasInCsp(cfg.canvasWidth, cfg.canvasHeight);
        } else {
            autoOpenedBlankCanvas_ = true; // Host uses their own selected canvas!
            {
                std::lock_guard<std::mutex> lk(directSyncMutex_);
                boundDocRootPtr_ = liveDoc.docRootPtr;
            }
            lastSyncText_ = "正在同步图层...";
            importExistingProjectLayersToRoom(cfg.canvasWidth, cfg.canvasHeight);
        }
        HWND cspWnd = (hasLiveDoc && liveDoc.hwnd && IsWindow(liveDoc.hwnd))
            ? liveDoc.hwnd
            : CspNativeBridge::instance().getNativeMainWindow();
        if (!cspWnd) cspWnd = CspProcessBridge::instance().cspMainWindow();
        if (cspWnd && IsWindow(cspWnd)) SetForegroundWindow(cspWnd);
    }
    toastText_.clear();
    updateControlVisibility();
}

void TeaDrawWindow::onJoinRoom() {
    if (connectingAsync_) {
        cancelPendingAsyncConnect(false);
        toastText_ = "已取消连接";
        updateControlVisibility();
        return;
    }
    if (connectInFlight_.load(std::memory_order_acquire)) {
        toastText_ = "上一次连接正在结束，请稍候...";
        InvalidateRect(hwnd_, nullptr, FALSE);
        return;
    }
    std::string nick = wideToUtf8(getControlTextW(editNick_));
    while (!nick.empty() && std::isspace(static_cast<unsigned char>(nick.front()))) nick.erase(nick.begin());
    while (!nick.empty() && std::isspace(static_cast<unsigned char>(nick.back())))  nick.pop_back();
    if (nick.empty()) {
        nickErrorHighlight_ = true;
        toastText_ = "请先填写昵称";
        SetFocus(editNick_);
        InvalidateRect(hwnd_, nullptr, FALSE);
        return;
    }
    nickErrorHighlight_ = false;
    saveNicknameW(utf8ToWide(nick));
    onDisconnect();

    std::string rawHost = wideToUtf8(getControlTextW(editHost_));
    std::string host;
    uint16_t parsedPort = 0;
    std::string roomId;
    parseRoomAddress(rawHost, host, parsedPort, roomId);
    if (host.empty()) host = "127.0.0.1";
    int portVal = parsedPort > 0
        ? static_cast<int>(parsedPort)
        : (compactMode_ ? static_cast<int>(kDefaultPort) : _wtoi(getControlTextW(editPort_).c_str()));
    if (portVal <= 0 || portVal > 65535) portVal = kDefaultPort;
    const std::string fullAddr = host + ":" + std::to_string(portVal) + (roomId.empty() ? "" : ("/" + roomId));
    if (compactMode_) {
        SetWindowTextW(editHost_, utf8ToWide(fullAddr).c_str());
        saveJoinHostW(utf8ToWide(fullAddr));
    } else {
        std::string displayHost = roomId.empty() ? host : (host + "/" + roomId);
        if (parsedPort > 0) {
            SetWindowTextW(editHost_, utf8ToWide(displayHost).c_str());
            SetWindowTextW(editPort_, std::to_wstring(portVal).c_str());
        }
        saveJoinHostW(utf8ToWide(displayHost));
        savePort(static_cast<uint16_t>(portVal));
    }
    std::string password = wideToUtf8(getControlTextW(editPassword_));

    roomAddressText_ = fullAddr;
    if (!roomId.empty()) {
        roomNetBadgeText_ = "服务器";
    } else if (host.rfind("100.", 0) == 0) {
        roomNetBadgeText_ = "Tailscale";
    } else if (host.rfind("192.168.", 0) == 0 || host.rfind("10.", 0) == 0 || host.rfind("172.", 0) == 0) {
        roomNetBadgeText_ = "局域网";
    } else if (host == "127.0.0.1" || host == "localhost") {
        roomNetBadgeText_ = "本机";
    } else {
        roomNetBadgeText_ = "远程";
    }
    if (compactMode_) {
        if (!CspDirectRasterBridge::instance().isReady()) {
            CspLiveRenderLayer::instance().initializeInCurrentProcess();
        }
        const bool joinDirectReady = CspDirectRasterBridge::instance().isReady();
        const bool joinNativeReady = CspNativeBridge::instance().isReady();
        writeUiLog("onJoinRoom precheck directReady=" + std::to_string(joinDirectReady ? 1 : 0) +
                   " nativeReady=" + std::to_string(joinNativeReady ? 1 : 0));
        if (!joinDirectReady || !joinNativeReady) {
            MessageBoxW(hwnd_,
                        L"图层同步未就绪，请重启 CSP 后重试。\n日志：%TEMP%\\CSPPaletea.log",
                        L"无法加入房间", MB_ICONERROR);
            return;
        }
    }

    const uint64_t savedHostTok = roomId.empty() ? 0 : loadSavedHostToken(fullAddr);

    // Reset project-file incoming state BEFORE connectToRoom() starts so early ProjectFileBegin packets
    // arriving on the receive thread during handshake are never overwritten after connect completes!
    matchedLocalClipProject_ = false;
    projectFileIncoming_.store(false, std::memory_order_release);

    // Non-blocking cancellable join so unreachable/slow networks never freeze the panel!
    if (connectThread_.joinable()) connectThread_.join();
    const uint64_t myGen = connectReqGen_.fetch_add(1, std::memory_order_acq_rel) + 1;
    connectingAsync_ = true;
    connectInFlight_.store(true, std::memory_order_release);
    connectAbort_.store(false, std::memory_order_release);
    toastText_ = "正在连接...";
    updateControlVisibility();

    auto job = std::make_shared<AsyncConnectResult>();
    job->reqGen         = myGen;
    job->isRemoteCreate = false;
    job->host           = host;
    job->port           = static_cast<uint16_t>(portVal);
    job->roomId         = roomId;
    job->savedHostTok   = savedHostTok;
    job->nick           = nick;
    job->password       = password;
    HWND uiHwnd = hwnd_;

    connectThread_ = std::thread([this, job, myGen, uiHwnd]() {
        std::string cerr;
        bool ok = false;
        if (!connectAbort_.load(std::memory_order_acquire) &&
            connectReqGen_.load(std::memory_order_acquire) == myGen) {
            ok = client_.connectToRoom(job->host, job->port, job->nick, job->password, &cerr,
                                       /*isReconnect=*/false, job->roomId, job->savedHostTok);
        }
        const bool cancelled = connectAbort_.load(std::memory_order_acquire) ||
                               connectReqGen_.load(std::memory_order_acquire) != myGen;
        if (cancelled && ok) {
            client_.disconnect();
            ok = false;
        }
        connectInFlight_.store(false, std::memory_order_release);
        auto* out = new AsyncConnectResult(std::move(*job));
        out->ok        = ok;
        out->cancelled = cancelled;
        out->errMsg    = std::move(cerr);
        if (uiHwnd && IsWindow(uiHwnd)) {
            PostMessageW(uiHwnd, WM_APP_CONNECT_RESULT, 0, reinterpret_cast<LPARAM>(out));
        } else {
            delete out;
        }
    });
}

void TeaDrawWindow::cancelAutoReconnect() {
    reconnectStop_.store(true, std::memory_order_release);
    client_.cancelPendingConnect();
    reconnecting_      = false;
    canAutoReconnect_  = false;
    reconnectAttempt_  = 0;
    nextReconnectTick_ = 0;
    if (reconnectThread_.joinable() && reconnectThread_.get_id() != std::this_thread::get_id()) {
        client_.disconnect();
        reconnectThread_.join();
    }
    reconnectInFlight_.store(false, std::memory_order_release);
    reconnectStop_.store(false, std::memory_order_release);
}

void TeaDrawWindow::handleUnexpectedDisconnect() {
    directSessionGen_.fetch_add(1, std::memory_order_acq_rel);
    setCursorAnimTimer(false);
    smoothedCursors_.clear();
    if (cursorOverlayHwnd_ && IsWindow(cursorOverlayHwnd_)) {
        ShowWindow(cursorOverlayHwnd_, SW_HIDE);
    }

    // Only auto-reconnect when we are a joining remote peer (not the local Host)
    if (!canAutoReconnect_ || server_.isRunning() || lastJoinHost_.empty()) {
        directRasterMode_  = false;
        reconnecting_      = false;
        disconnectedAlert_ = true;
        toastText_         = "已断开连接";
        lastSyncText_      = toastText_;
        if (hwnd_ && IsWindow(hwnd_) && !IsWindowVisible(hwnd_)) {
            hiddenByUser_ = false;
            hiddenByTab_  = false;
            ShowWindow(hwnd_, SW_SHOWNOACTIVATE);
        }
        updateControlVisibility();
        return;
    }

    // Preserve existing CSP native layer bindings & bound document so auto-reconnect
    // seamlessly reuses the open canvas with ZERO duplicate tabs and ZERO duplicate layers!
    const uint8_t prevMyUid = client_.localUserId();
    auto prevRoomLayers = client_.getLayerList();
    std::unordered_set<uint32_t> prevOwnIds;
    for (const auto& rl : prevRoomLayers) {
        if (prevMyUid != 0 && rl.ownerUserId == prevMyUid) prevOwnIds.insert(rl.layerId);
    }
    {
        std::lock_guard<std::mutex> lk(directSyncMutex_);
        for (auto& kv : roomToDirect_) {
            ReconnectSavedLayer saved;
            saved.roomLayerId    = kv.first;
            saved.nativePtr      = kv.second.nativePtr;
            saved.nativeCtrl     = kv.second.nativeCtrl;
            saved.nativeNameUtf8    = kv.second.nativeNameUtf8;
            saved.isFolder          = kv.second.isFolder;
            saved.lastParentLayerId = kv.second.lastParentLayerId;
            saved.wasOwnLayer       = (prevOwnIds.count(kv.first) > 0);
            saved.lastSyncedRGBA = std::move(kv.second.lastSyncedRGBA);
            saved.undoGuard      = std::move(kv.second.undoGuard);
            saved.prevExtL       = kv.second.prevExtL;
            saved.prevExtT       = kv.second.prevExtT;
            saved.prevExtR       = kv.second.prevExtR;
            saved.prevExtB       = kv.second.prevExtB;
            reconnectSavedLayers_[kv.first] = std::move(saved);
        }
        roomToDirect_.clear();
        directPtrToRoom_.clear();
        creatingNativeForRoom_.clear();
        deferredRemoteWriteLayers_.clear();
        failedRemoteWriteRects_.clear();
        skippedInitialFolders_.clear();
        layerOrderSync_.reset();
    }
    {
        std::lock_guard<std::mutex> lk(sendQueueMutex_);
        sendQueue_.clear();
        initialUploadQueue_.clear();
    }
    directPollInFlight_.store(false, std::memory_order_release);

    reconnecting_      = true;
    disconnectedAlert_ = true;
    reconnectAttempt_  = 0;
    nextReconnectTick_ = GetTickCount64() + 1500ULL;
    toastText_         = "连接断开，重连中...";
    lastSyncText_      = toastText_;
    writeUiLog("Unexpected disconnect detected -> starting seamless auto-reconnect to " +
               lastJoinHost_ + ":" + std::to_string(lastJoinPort_));

    // Surface panel gently without stealing stylus/keyboard focus from CSP!
    if (hwnd_ && IsWindow(hwnd_) && !IsWindowVisible(hwnd_)) {
        hiddenByUser_ = false;
        hiddenByTab_  = false;
        ShowWindow(hwnd_, SW_SHOWNOACTIVATE);
    }
    MessageBeep(MB_ICONEXCLAMATION);
    updateControlVisibility();
}

void TeaDrawWindow::pumpAutoReconnect() {
    if (!reconnecting_ || reconnectInFlight_.load(std::memory_order_acquire)) return;
    if (GetTickCount64() < nextReconnectTick_) return;

    constexpr int kMaxReconnectAttempts = 12;
    ++reconnectAttempt_;
    if (reconnectAttempt_ > kMaxReconnectAttempts) {
        reconnecting_      = false;
        canAutoReconnect_  = false;
        directRasterMode_  = false;
        disconnectedAlert_ = true;
        {
            std::lock_guard<std::mutex> lk(directSyncMutex_);
            reconnectSavedLayers_.clear();
        }
        toastText_    = "重连失败，请重新加入";
        lastSyncText_ = toastText_;
        writeUiLog("Auto-reconnect exhausted after 12 attempts.");
        if (hwnd_ && IsWindow(hwnd_)) {
            collapsedMini_ = false;
            hiddenByUser_  = false;
            hiddenByTab_   = false;
            ShowWindow(hwnd_, SW_SHOWNOACTIVATE);
        }
        MessageBeep(MB_ICONHAND);
        updateControlVisibility();
        return;
    }

    toastText_    = "重连中 (" + std::to_string(reconnectAttempt_) + "/12)...";
    lastSyncText_ = toastText_;
    InvalidateRect(hwnd_, nullptr, FALSE);

    if (reconnectThread_.joinable()) {
        reconnectThread_.join();
    }
    reconnectInFlight_.store(true, std::memory_order_release);
    const std::string host   = lastJoinHost_;
    const uint16_t    port   = lastJoinPort_;
    const std::string roomId = lastJoinRoomId_;
    const uint64_t    tok    = lastJoinHostToken_;
    const std::string nick   = lastJoinNick_;
    const std::string pass   = lastJoinPass_;
    HWND uiHwnd = hwnd_;

    reconnectThread_ = std::thread([this, host, port, roomId, tok, nick, pass, uiHwnd]() {
        std::string err;
        bool ok = false;
        if (!reconnectStop_.load(std::memory_order_acquire)) {
            ok = client_.connectToRoom(host, port, nick, pass, &err, /*isReconnect=*/true, roomId, tok);
        }
        if (uiHwnd && IsWindow(uiHwnd)) {
            auto* errCopy = new std::string(std::move(err));
            PostMessageW(uiHwnd, WM_APP_RECONNECT_RESULT, ok ? 1 : 0, reinterpret_cast<LPARAM>(errCopy));
        } else {
            reconnectInFlight_.store(false, std::memory_order_release);
        }
    });
}

void TeaDrawWindow::handleReconnectResult(bool ok, const std::string& errMsg) {
    if (reconnectThread_.joinable()) {
        reconnectThread_.join();
    }
    reconnectInFlight_.store(false, std::memory_order_release);

    if (!reconnecting_) {
        // User cancelled reconnect while attempt was in flight
        if (ok) client_.disconnect();
        return;
    }

    if (!ok) {
        nextReconnectTick_ = GetTickCount64() + 2500ULL;
        (void)errMsg;
        toastText_ = "重连中 (" + std::to_string(reconnectAttempt_) + "/12)...";
        lastSyncText_ = toastText_;
        InvalidateRect(hwnd_, nullptr, FALSE);
        return;
    }

    // Reconnected cleanly! Reuse existing open CSP document & layers (NO new blank tab!)
    reconnecting_      = false;
    disconnectedAlert_ = false;
    reconnectAttempt_  = 0;
    if (compactMode_) {
        directRasterMode_      = true;
        autoOpenedBlankCanvas_ = true;
        waitingForBlankCanvas_ = false;
        waitingForProjectOpen_ = false;
        initialDirectPushDone_ = false;
        projectFileIncoming_.store(false, std::memory_order_release);
    }
    toastText_    = "已重新连接";
    lastSyncText_ = toastText_;
    writeUiLog("Seamless auto-reconnect succeeded!");
    updateControlVisibility();
    refreshLayerList();
}

void TeaDrawWindow::onToggleCreateMode() {
    createOnRemoteServer_ = !createOnRemoteServer_;
    saveCreateOnRemoteServer(createOnRemoteServer_);
    toastText_.clear();
    updateControlVisibility();
    if (createOnRemoteServer_ && editCreateServer_) {
        SetFocus(editCreateServer_);
    }
}

int TeaDrawWindow::promptRemoteHostLeaveChoice() {
    // Sleek dark/theme-matched 3-choice modal dialog:
    //   1 = 暂退（保留房间）, 2 = 关闭房间, 0 = 取消
    struct LeaveDlgState {
        TeaDrawWindow* owner  = nullptr;
        int            choice = 0;
        bool           done   = false;
        HWND           btnTemp   = nullptr;
        HWND           btnClose  = nullptr;
        HWND           btnCancel = nullptr;
    };
    LeaveDlgState st{};
    st.owner = this;

    static const wchar_t* kDlgClass = L"CSPPaleteaHostLeaveDlgClass";
    static bool dlgClassReg = false;
    auto dlgProc = [](HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) -> LRESULT {
        LeaveDlgState* s = nullptr;
        if (msg == WM_NCCREATE) {
            auto* cs = reinterpret_cast<CREATESTRUCTW*>(lp);
            s = reinterpret_cast<LeaveDlgState*>(cs->lpCreateParams);
            SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(s));
        } else {
            s = reinterpret_cast<LeaveDlgState*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
        }
        if (!s || !s->owner) return DefWindowProcW(hwnd, msg, wp, lp);
        auto* w = s->owner;
        switch (msg) {
        case WM_ERASEBKGND:
            return 1;
        case WM_PAINT: {
            PAINTSTRUCT ps{};
            HDC hdc = BeginPaint(hwnd, &ps);
            RECT rc{};
            GetClientRect(hwnd, &rc);
            HBRUSH bgBr = CreateSolidBrush(w->theme_.card);
            FillRect(hdc, &rc, bgBr);
            DeleteObject(bgBr);
            HPEN pen = CreatePen(PS_SOLID, 1, w->theme_.cardBorder);
            HGDIOBJ op = SelectObject(hdc, pen);
            HGDIOBJ ob = SelectObject(hdc, GetStockObject(NULL_BRUSH));
            Rectangle(hdc, 0, 0, rc.right, rc.bottom);
            SelectObject(hdc, ob);
            SelectObject(hdc, op);
            DeleteObject(pen);

            SetBkMode(hdc, TRANSPARENT);
            HGDIOBJ of = SelectObject(hdc, w->fontSection_);
            SetTextColor(hdc, w->theme_.textPrimary);
            RECT tRc{w->S(14), w->S(12), rc.right - w->S(14), w->S(32)};
            DrawTextW(hdc, L"离开服务器房间", -1, &tRc, DT_LEFT | DT_VCENTER | DT_SINGLELINE);

            SelectObject(hdc, w->fontSmall_);
            SetTextColor(hdc, w->theme_.textMuted);
            RECT dRc{w->S(14), w->S(34), rc.right - w->S(14), w->S(62)};
            DrawTextW(hdc, L"暂退会保留房间，随时可用原房间号回来续画。", -1, &dRc,
                      DT_LEFT | DT_WORDBREAK);
            SelectObject(hdc, of);
            EndPaint(hwnd, &ps);
            return 0;
        }
        case WM_CTLCOLORBTN: {
            HDC hdc = reinterpret_cast<HDC>(wp);
            SetBkMode(hdc, TRANSPARENT);
            SetBkColor(hdc, w->theme_.card);
            return reinterpret_cast<LRESULT>(w->brushCard_);
        }
        case WM_DRAWITEM: {
            auto* dis = reinterpret_cast<const DRAWITEMSTRUCT*>(lp);
            if (!dis) break;
            RECT rc = dis->rcItem;
            int bw = rc.right - rc.left, bh = rc.bottom - rc.top;
            if (bw <= 0 || bh <= 0) return TRUE;
            bool pressed = (dis->itemState & ODS_SELECTED) != 0;
            COLORREF bg = w->theme_.secondaryBtn, bd = w->theme_.cardBorder, txt = w->theme_.textPrimary;
            if (dis->CtlID == 101) {
                bg = pressed ? w->theme_.primaryDown : w->theme_.primaryBtn;
                bd = bg;
                txt = RGB(255, 255, 255);
            } else if (dis->CtlID == 102) {
                bg = pressed ? w->theme_.dangerBorder : w->theme_.dangerBg;
                bd = w->theme_.dangerBorder;
                txt = w->theme_.dangerText;
            } else if (pressed) {
                bg = w->theme_.cardBorder;
            }
            HDC mem = CreateCompatibleDC(dis->hDC);
            HBITMAP bmp = CreateCompatibleBitmap(dis->hDC, bw, bh);
            HGDIOBJ ob = SelectObject(mem, bmp);
            RECT lrc{0, 0, bw, bh};
            HBRUSH pbr = CreateSolidBrush(w->theme_.card);
            FillRect(mem, &lrc, pbr);
            DeleteObject(pbr);
            drawRoundedBox(mem, lrc, w->S(4), bg, bd);
            wchar_t cap[64] = {};
            GetWindowTextW(dis->hwndItem, cap, 64);
            SetBkMode(mem, TRANSPARENT);
            SetTextColor(mem, txt);
            HGDIOBJ of = SelectObject(mem, w->fontSmall_);
            DrawTextW(mem, cap, -1, &lrc, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
            SelectObject(mem, of);
            BitBlt(dis->hDC, rc.left, rc.top, bw, bh, mem, 0, 0, SRCCOPY);
            SelectObject(mem, ob);
            DeleteObject(bmp);
            DeleteDC(mem);
            return TRUE;
        }
        case WM_COMMAND: {
            int id = LOWORD(wp);
            if (id == 101) { s->choice = 1; s->done = true; DestroyWindow(hwnd); return 0; }
            if (id == 102) { s->choice = 2; s->done = true; DestroyWindow(hwnd); return 0; }
            if (id == 103 || id == IDCANCEL) { s->choice = 0; s->done = true; DestroyWindow(hwnd); return 0; }
            break;
        }
        case WM_KEYDOWN:
            if (wp == VK_ESCAPE) { s->choice = 0; s->done = true; DestroyWindow(hwnd); return 0; }
            break;
        case WM_CLOSE:
            s->choice = 0; s->done = true; DestroyWindow(hwnd); return 0;
        }
        return DefWindowProcW(hwnd, msg, wp, lp);
    };

    if (!dlgClassReg) {
        WNDCLASSEXW wc{};
        wc.cbSize        = sizeof(wc);
        wc.lpfnWndProc   = +dlgProc;
        wc.hInstance     = hInst_;
        wc.hCursor       = LoadCursorW(nullptr, IDC_ARROW);
        wc.lpszClassName = kDlgClass;
        if (RegisterClassExW(&wc)) dlgClassReg = true;
    }

    const int dlgW = S(284);
    const int dlgH = S(114);
    RECT ownerRc{};
    GetWindowRect(hwnd_, &ownerRc);
    int dx = ownerRc.left + ((ownerRc.right - ownerRc.left) - dlgW) / 2;
    int dy = ownerRc.top  + ((ownerRc.bottom - ownerRc.top) - dlgH) / 2;

    HWND dlg = CreateWindowExW(WS_EX_TOPMOST | WS_EX_TOOLWINDOW, kDlgClass, L"离开服务器房间",
                               WS_POPUP | WS_CLIPCHILDREN, dx, dy, dlgW, dlgH, hwnd_, nullptr, hInst_, &st);
    if (!dlg) return 0;

    auto mk = [&](const wchar_t* text, int id, int x, int y, int bw, int bh) {
        HWND b = CreateWindowExW(0, L"BUTTON", text, WS_CHILD | WS_VISIBLE | WS_CLIPSIBLINGS | BS_OWNERDRAW,
                                 x, y, bw, bh, dlg, reinterpret_cast<HMENU>(static_cast<INT_PTR>(id)), hInst_, nullptr);
        SendMessageW(b, WM_SETFONT, reinterpret_cast<WPARAM>(fontSmall_), TRUE);
        return b;
    };
    const int pad = S(12), gap = S(6), btnY = S(74), btnH = S(28);
    const int w1 = S(116), w2 = S(76), w3 = dlgW - pad * 2 - w1 - w2 - gap * 2;
    st.btnTemp   = mk(L"暂退（保留房间）", 101, pad, btnY, w1, btnH);
    st.btnClose  = mk(L"关闭房间",        102, pad + w1 + gap, btnY, w2, btnH);
    st.btnCancel = mk(L"取消",            103, pad + w1 + gap + w2 + gap, btnY, w3, btnH);

    EnableWindow(hwnd_, FALSE);
    ShowWindow(dlg, SW_SHOW);
    UpdateWindow(dlg);

    MSG msg{};
    while (!st.done && IsWindow(dlg) && GetMessageW(&msg, nullptr, 0, 0) > 0) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
    EnableWindow(hwnd_, TRUE);
    SetForegroundWindow(hwnd_);
    return st.choice;
}

void TeaDrawWindow::onLeaveClicked() {
    if (reconnecting_) {
        onDisconnect();
        return;
    }
    if (client_.isConnected() && client_.isRemoteServerRoom() && client_.isHost()) {
        int choice = promptRemoteHostLeaveChoice();
        if (choice == 0) return; // Cancelled
        if (choice == 2) {
            // Freeze ALL direct CSP writes/deletes/reorders IMMEDIATELY before sending CloseRoom
            // so zero in-flight packets or queued main-thread lambdas can mutate the Host's canvas!
            const bool prevDirectMode = directRasterMode_;
            directSessionGen_.fetch_add(1, std::memory_order_acq_rel);
            directRasterMode_ = false;
            closingRoomExplicitly_ = true;
            closedRoomExplicitlyTick_ = GetTickCount64();
            const bool confirmed = client_.sendCloseRoomAndWait(1500);
            closingRoomExplicitly_ = false;
            if (!confirmed) {
                closedRoomExplicitlyTick_ = 0;
                directRasterMode_ = prevDirectMode;
                toastText_ = "未收到服务器确认，请重试关闭";
                InvalidateRect(hwnd_, nullptr, FALSE);
                return;
            }
            if (!activeRemoteRoomKey_.empty()) {
                eraseSavedHostToken(activeRemoteRoomKey_);
            }
            onDisconnect();
            toastText_ = "已关闭房间";
            InvalidateRect(hwnd_, nullptr, FALSE);
            return;
        }
        // choice == 1: Temporary leave (keep room alive on remote server)
        onDisconnect();
        toastText_ = "已暂退，房间保持运行";
        InvalidateRect(hwnd_, nullptr, FALSE);
        return;
    }
    onDisconnect();
}

void TeaDrawWindow::onDisconnect() {
    cancelPendingAsyncConnect(false);
    cancelBaseProjectUpload();
    cancelAutoReconnect();
    disconnectedAlert_ = false;
    directSessionGen_.fetch_add(1, std::memory_order_acq_rel);
    directRasterMode_ = false;
    {
        std::lock_guard<std::mutex> lk(directSyncMutex_);
        roomToDirect_.clear();
        reconnectSavedLayers_.clear();
        directPtrToRoom_.clear();
        creatingNativeForRoom_.clear();
        deferredRemoteWriteLayers_.clear();
        locallyDeletedRoomLayers_.clear();
        deferredUndoRestoreLayers_.clear();
        skipNativeRoomLayers_.clear();
        skippedInitialFolders_.clear();
        pendingInitialPushPtrs_.clear();
        boundDocRootPtr_          = 0;
        autoPaperLayerPtr_        = 0;
        pendingHostImportPending_ = false;
        pendingHostImportW_       = 0;
        pendingHostImportH_       = 0;
        layerOrderSync_.reset();
        failedRemoteWriteRects_.clear();
        pendingUserNativeLayers_.clear();
        pendingUserNativePtrs_.clear();
    }
    {
        std::lock_guard<std::mutex> lk(sendQueueMutex_);
        sendQueue_.clear();
        initialUploadQueue_.clear();
        previewSourceQueue_.clear();
        previewAccumRGBA_.clear();
        previewBaseAlpha_.clear();
    }
    setCursorAnimTimer(false);
    smoothedCursors_.clear();
    if (cursorOverlayHwnd_ && IsWindow(cursorOverlayHwnd_)) {
        ShowWindow(cursorOverlayHwnd_, SW_HIDE);
    }
    collapsedMini_ = false;
    roomNetBadgeText_.clear();
    previewBuildActive_.store(false, std::memory_order_relaxed);
    initialUploadInFlight_.store(false, std::memory_order_relaxed);
    waitingForProjectOpen_   = false;
    waitingForBlankCanvas_   = false;
    autoOpenedBlankCanvas_   = false;
    matchedLocalClipProject_ = false;
    docBindingBlocked_       = false;
    projectFileIncoming_.store(false, std::memory_order_release);
    preAutoOpenDocRootPtr_ = 0;
    joinConnectedTick_     = 0;
    projectOpenStartTick_  = 0;
    directPollInFlight_.store(false, std::memory_order_relaxed);
    initialDirectPushDone_    = false;
    wasPenDownOnCanvas_       = false;
    wasLButtonDownForDefer_   = false;
    strokeFastBboxValid_      = false;
    needFullSweepAfterStroke_ = false;
    fullSweepDueTick_         = 0;
    lastFullSweepTick_        = 0;
    CspLiveRenderLayer::instance().resetSession();
    client_.disconnect();
    server_.stop();
    activeLayerId_ = 0;
    publishLayerId_ = 0;
    selectNextCreatedLayer_ = false;
    canvasDirtyQueued_.store(false, std::memory_order_relaxed);
    knownNativeLayerPtrs_.clear();
    nativePtrToRoomId_.clear();
    syncedRoomLayerIds_.clear();
    pendingRemoteLayersToCreateInCsp_ = 0;
    initialNativeLayersSynced_ = false;
    pendingRemotePull_ = false;
    toastText_.clear();
    updateControlVisibility();
}

void TeaDrawWindow::onCopyAddress() {
    copyTextToClipboard(hwnd_, utf8ToWide(roomAddressText_));
    toastText_ = "已复制地址";
    InvalidateRect(hwnd_, nullptr, FALSE);
}

void TeaDrawWindow::onTriggerSyncNow() {
    if (directRasterMode_ && client_.isConnected()) {
        // Select the bound native CSP layer in CSP & trigger an immediate outbound sync!
        uintptr_t nPtr = 0, nCtrl = 0;
        {
            std::lock_guard<std::mutex> lk(directSyncMutex_);
            auto it = roomToDirect_.find(activeLayerId_);
            if (it != roomToDirect_.end()) {
                nPtr  = it->second.nativePtr;
                nCtrl = it->second.nativeCtrl;
            }
        }
        if (nPtr != 0 && nCtrl != 0) {
            NativeCspLayerInfo info{};
            info.ptr = nPtr;
            info.ptrRef = nCtrl;
            CspProcessBridge::instance().runOnCspMainThread([info]() {
                CspNativeBridge::instance().selectNativeLayer(info, true);
            });
        }
        initialDirectPushDone_ = false;
        pollActiveNativeLayerDirect();
        toastText_ = "已同步";
        InvalidateRect(hwnd_, nullptr, FALSE);
        return;
    }

    toastText_ = "同步未就绪，请重新连接";
    InvalidateRect(hwnd_, nullptr, FALSE);
}

void TeaDrawWindow::onPeerNewLayer() {
    if (!client_.isConnected()) return;
    selectNextCreatedLayer_ = true;
    // Pass empty name so RoomServer assigns the unified global sequence: "图层 N (创建者)"
    client_.sendCreateLayer("", true);
}

void TeaDrawWindow::onToggleSelectedLayerVisibility() {
    if (!client_.isConnected() || activeLayerId_ == 0) return;
    for (const auto& m : cachedLayers_) {
        if (m.layerId == activeLayerId_) {
            if (m.treePath == "__BASE_PREVIEW__") {
                toastText_ = "底稿参考层已锁定";
                InvalidateRect(hwnd_, nullptr, FALSE);
                break;
            }
            LayerMeta updated = m;
            updated.visible = !m.visible;
            client_.sendUpdateLayer(updated);
            toastText_ = updated.visible ? ("已显示图层: " + updated.name) : ("已隐藏图层: " + updated.name);
            InvalidateRect(hwnd_, nullptr, FALSE);
            break;
        }
    }
}

void TeaDrawWindow::beginPeerStroke(float cx, float cy) {
    if (!client_.isConnected() || activeLayerId_ == 0) return;
    isDrawing_ = true;
    lastX_ = cx;
    lastY_ = cy;
    StrokeDabsCmd cmd;
    cmd.layerId = activeLayerId_;
    cmd.colorRGBA = brushColor_;
    cmd.strokeStart = true;
    cmd.dabs.push_back(Dab{cx, cy, brushRadius_, 1.0f});
    client_.sendStrokeDabs(cmd);
}

void TeaDrawWindow::continuePeerStroke(float cx, float cy) {
    if (!isDrawing_ || !client_.isConnected() || activeLayerId_ == 0) return;
    float dx = cx - lastX_, dy = cy - lastY_;
    int steps = std::max(1, static_cast<int>(std::ceil(std::sqrt(dx * dx + dy * dy) / 2.0f)));
    StrokeDabsCmd cmd;
    cmd.layerId = activeLayerId_;
    cmd.colorRGBA = brushColor_;
    for (int i = 1; i <= steps; ++i) {
        float t = static_cast<float>(i) / static_cast<float>(steps);
        cmd.dabs.push_back(Dab{lastX_ + dx * t, lastY_ + dy * t, brushRadius_, 1.0f});
    }
    lastX_ = cx;
    lastY_ = cy;
    client_.sendStrokeDabs(cmd);
}

void TeaDrawWindow::endPeerStroke() {
    if (!isDrawing_) return;
    isDrawing_ = false;
    if (!client_.isConnected() || activeLayerId_ == 0) return;
    StrokeDabsCmd cmd;
    cmd.layerId = activeLayerId_;
    cmd.colorRGBA = brushColor_;
    cmd.strokeEnd = true;
    cmd.dabs.push_back(Dab{lastX_, lastY_, brushRadius_, 0.0f});
    client_.sendStrokeDabs(cmd);
}

LRESULT TeaDrawWindow::handleMessage(UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
    case WM_CREATE:
        createControls();
        return 0;

    case WM_SIZE:
        layoutControls(LOWORD(lp), HIWORD(lp));
        InvalidateRect(hwnd_, nullptr, FALSE);
        return 0;

    case WM_NCHITTEST:
        if (compactMode_) {
            POINT pt{static_cast<short>(LOWORD(lp)), static_cast<short>(HIWORD(lp))};
            ScreenToClient(hwnd_, &pt);
            if (pt.y >= 0 && pt.y <= S(30)) {
                return HTCAPTION; // Drag anywhere on our slim 30px frameless header bar!
            }
        }
        break;

    case WM_ENTERSIZEMOVE:
        if (compactMode_ && dockMode_ != 0) {
            dockMode_ = 0; // Automatically switch to free-floating when user drags the palette!
            SetWindowTextW(btnDockMode_, L"悬浮");
        }
        return 0;

    case WM_CLOSE:
        if (compactMode_ && (client_.isConnected() || reconnecting_)) {
            onHidePanel(); // NEVER destroy/close the room when user clicks X! Just hide cleanly!
            return 0;
        }
        DestroyWindow(hwnd_);
        return 0;

    case WM_ERASEBKGND:
        return 1;

    case WM_PAINT: {
        PAINTSTRUCT ps{};
        HDC hdc = BeginPaint(hwnd_, &ps);
        RECT rc{};
        GetClientRect(hwnd_, &rc);
        paintBackgroundAndCards(hdc, rc.right, rc.bottom);
        EndPaint(hwnd_, &ps);
        return 0;
    }

    case WM_DRAWITEM:
        drawOwnerButton(reinterpret_cast<const DRAWITEMSTRUCT*>(lp));
        return TRUE;

    case WM_CTLCOLORBTN: {
        HDC hdc = reinterpret_cast<HDC>(wp);
        HWND ctl = reinterpret_cast<HWND>(lp);
        SetBkMode(hdc, TRANSPARENT);
        if (compactMode_) {
            if (ctl == btnDockMode_ || ctl == btnCollapseMini_ || ctl == btnHidePanel_) {
                SetBkColor(hdc, theme_.bg);
                return reinterpret_cast<LRESULT>(brushBg_);
            }
            if (ctl == btnTabCreate_ || ctl == btnTabJoin_ || ctl == btnCopyAddr_) {
                SetBkColor(hdc, theme_.inputBg);
                return reinterpret_cast<LRESULT>(brushInput_);
            }
            SetBkColor(hdc, theme_.card);
            return reinterpret_cast<LRESULT>(brushCard_);
        }
        SetBkColor(hdc, theme_.bg);
        return reinterpret_cast<LRESULT>(brushBg_);
    }

    case WM_CTLCOLOREDIT:
    case WM_CTLCOLORLISTBOX:
    case WM_CTLCOLORSTATIC: {
        HDC hdc = reinterpret_cast<HDC>(wp);
        SetTextColor(hdc, theme_.textPrimary);
        SetBkColor(hdc, theme_.inputBg);
        return reinterpret_cast<LRESULT>(brushInput_);
    }

    case WM_TIMER:
        if (wp == kTimerRefreshId) {
            refreshState();
            return 0;
        }
        if (wp == kTimerCursorSendId && compactMode_ && client_.isConnected()) {
            sendLocalCspCursorIfMoved();
            return 0;
        }
        if (wp == kTimerCursorAnimId && compactMode_ && client_.isConnected()) {
            requestViewportTransformRefresh();
            updateCursorOverlay();
            return 0;
        }
        if (wp == kTimerLiveFlushId && compactMode_ && client_.isConnected()) {
            requestViewportTransformRefresh();
            if (!cursorAnimTimerActive_) {
                // Re-arm 60fps cursor animation seamlessly if CSP regains focus while a peer is active
                updateCursorOverlay();
            }
            if (directRasterMode_) {
                const uint64_t nowTick = GetTickCount64();
                const bool duePostStroke = (needFullSweepAfterStroke_ && nowTick >= fullSweepDueTick_);
                const bool recentUndo    = (CspProcessBridge::instance().msSinceLastUndoKey() < 800ULL);
                const bool recentAction  = (CspProcessBridge::instance().msSinceLastEditAction() < 1200ULL);
                if (!initialDirectPushDone_ || duePostStroke || recentUndo || recentAction ||
                    (nowTick - lastFullSweepTick_) >= 900ULL) {
                    pollActiveNativeLayerDirect(false);
                }
                // Flush any deferred/failed remote writes promptly (e.g. after returning to collab tab)
                bool hasDeferredWrites = false;
                {
                    std::lock_guard<std::mutex> lk(directSyncMutex_);
                    hasDeferredWrites = !failedRemoteWriteRects_.empty();
                }
                if (hasDeferredWrites) {
                    retryFailedRemoteWritesDirect();
                }
                return 0;
            }
            if (publishLayerId_ != 0 && CspLiveRenderLayer::instance().hasActiveCollabLayer()) {
                auto patches = CspLiveRenderLayer::instance().flushDirtyLocalTiles(publishLayerId_);
                if (!patches.empty()) {
                    for (const auto& p : patches) {
                        client_.sendTilePatch(p);
                    }
                    lastSyncText_ = "实时已推送 " + std::to_string(patches.size()) + " 块 · " + currentTimeHHMMSS();
                    toastText_.clear();
                }
                return 0;
            }
        }
        break;

    case WM_COMMAND: {
        int id = LOWORD(wp), code = HIWORD(wp);
        if (code == BN_CLICKED) {
            if (id == ID_TAB_CREATE) {
                if (connectingAsync_) { cancelPendingAsyncConnect(false); toastText_.clear(); }
                setupTab_ = 0;
                updateControlVisibility();
                return 0;
            }
            if (id == ID_TAB_JOIN) {
                if (connectingAsync_) { cancelPendingAsyncConnect(false); toastText_.clear(); }
                setupTab_ = 1;
                updateControlVisibility();
                return 0;
            }
            if (id == ID_BTN_SIZE_PRESET) {
                sizePreset_ = (sizePreset_ + 1) % 3;
                const wchar_t* labels[3] = {
                    L"画布: 2000 × 2000 (点此切换)",
                    L"画布: 1920 × 1080 (点此切换)",
                    L"画布: 2480 × 3508 (点此切换)"
                };
                SetWindowTextW(btnSizePreset_, labels[sizePreset_]);
                return 0;
            }
            if (id == ID_BTN_PRIMARY_GO) {
                if (compactMode_ && setupTab_ == 0) onCreateRoom();
                else onJoinRoom();
                return 0;
            }
            if (id == ID_BTN_CREATE_MODE)   { onToggleCreateMode(); return 0; }
            if (id == ID_BTN_COLLAB_MODE)   { onToggleCollabMode(); return 0; }
            if (id == ID_BTN_ATTACH_CLIP)   { onAttachClipFile(); return 0; }
            if (id == ID_BTN_CLEAR_CLIP)    { onClearClipFile(); return 0; }
            if (id == ID_BTN_COPY_ADDR)     { onCopyAddress(); return 0; }
            if (id == ID_BTN_SYNC_NOW)      { onTriggerSyncNow(); return 0; }
            if (id == ID_BTN_AUTO_PULL)      { onToggleAutoPull(); return 0; }
            if (id == ID_BTN_DOCK_MODE)      { onCycleDockMode(); return 0; }
            if (id == ID_BTN_TOGGLE_CURSORS) { onTogglePeerCursors(); return 0; }
            if (id == ID_BTN_COLLAPSE_MINI)  { onToggleCollapseMini(); return 0; }
            if (id == ID_BTN_HIDE_PANEL)     { onHidePanel(); return 0; }
            if (id == ID_BTN_LEAVE)          { onLeaveClicked(); return 0; }
            if (id == ID_BTN_ADD_LAYER)     { onPeerNewLayer(); return 0; }
            if (id == ID_BTN_TOGGLE_VIS)    { onToggleSelectedLayerVisibility(); return 0; }
        }
        if (id == ID_EDIT_NICK && code == EN_CHANGE) {
            if (nickErrorHighlight_) {
                nickErrorHighlight_ = false;
                toastText_.clear();
                InvalidateRect(hwnd_, nullptr, FALSE);
            }
            return 0;
        }
        if (id == ID_LIST_LAYERS && code == LBN_SELCHANGE) {
            int sel = static_cast<int>(SendMessageW(listLayers_, LB_GETCURSEL, 0, 0));
            if (sel >= 0) {
                LRESULT data = SendMessageW(listLayers_, LB_GETITEMDATA, sel, 0);
                if (data != LB_ERR && data > 0) {
                    activeLayerId_ = static_cast<uint32_t>(data);
                    // If user selected one of their OWN layers in CSP, also publish future tiles there
                    const uint8_t myUid = client_.localUserId();
                    for (const auto& m : cachedLayers_) {
                        if (m.layerId == activeLayerId_ && m.ownerUserId == myUid) {
                            publishLayerId_ = activeLayerId_;
                            break;
                        }
                    }
                    // In Route B Direct Native mode, clicking a layer in our panel jumps CSP straight to that native layer!
                    if (directRasterMode_) {
                        uintptr_t nPtr = 0, nCtrl = 0;
                        {
                            std::lock_guard<std::mutex> lk(directSyncMutex_);
                            auto it = roomToDirect_.find(activeLayerId_);
                            if (it != roomToDirect_.end()) {
                                nPtr = it->second.nativePtr;
                                nCtrl = it->second.nativeCtrl;
                            }
                        }
                        if (nPtr != 0 && nCtrl != 0) {
                            NativeCspLayerInfo info{};
                            info.ptr = nPtr;
                            info.ptrRef = nCtrl;
                            CspProcessBridge::instance().runOnCspMainThread([info]() {
                                CspNativeBridge::instance().selectNativeLayer(info, true);
                            });
                        }
                    }
                }
            }
            return 0;
        }
        break;
    }

    case WM_LBUTTONDOWN:
        if (!compactMode_) {
            float cx = 0, cy = 0;
            if (screenToCanvas(static_cast<short>(LOWORD(lp)), static_cast<short>(HIWORD(lp)), cx, cy)) {
                SetCapture(hwnd_);
                beginPeerStroke(cx, cy);
            }
            return 0;
        }
        break;

    case WM_MOUSEMOVE:
        if (!compactMode_) {
            const int mx = static_cast<short>(LOWORD(lp));
            const int my = static_cast<short>(HIWORD(lp));
            float cx = 0, cy = 0;
            if (screenToCanvas(mx, my, cx, cy)) {
                if (isDrawing_) {
                    continuePeerStroke(cx, cy);
                }
                if (client_.isConnected()) {
                    const uint64_t nowTick = GetTickCount64();
                    const bool moved = (std::abs(mx - lastLocalCursorSx_) >= 2 || std::abs(my - lastLocalCursorSy_) >= 2);
                    const bool stateChanged = (isDrawing_ != lastLocalCursorDrawing_);
                    // Ignore Windows synthetic WM_MOUSEMOVE fired when an overlay hides/shows over this window!
                    if ((moved || stateChanged || isDrawing_) &&
                        (stateChanged || nowTick - lastCursorSendTick_ >= kCursorSendIntervalMs)) {
                        lastLocalCursorSx_      = mx;
                        lastLocalCursorSy_      = my;
                        lastLocalCursorDrawing_ = isDrawing_;
                        lastCursorSendTick_     = nowTick;
                        client_.sendCursorMove(activeLayerId_, cx, cy, isDrawing_);
                    }
                }
            }
            return 0;
        }
        break;

    case WM_LBUTTONUP:
        if (!compactMode_ && isDrawing_) {
            endPeerStroke();
            ReleaseCapture();
            if (client_.isConnected()) {
                lastLocalCursorDrawing_ = false;
                client_.sendCursorMove(activeLayerId_, lastX_, lastY_, false);
            }
            return 0;
        }
        break;

    case WM_APP_CANVAS_DIRTY:
        canvasDirtyQueued_.store(false, std::memory_order_release);
        if (compactMode_) {
            if (directRasterMode_) {
                applyRemoteDirtyRectsToDirectCsp();
            }
        } else {
            InvalidateRect(hwnd_, nullptr, FALSE);
        }
        return 0;
    case WM_APP_TAB_TOGGLE:
        if (compactMode_ && hwnd_ && IsWindow(hwnd_)) {
            hiddenByTab_ = !hiddenByTab_;
            if (!hiddenByUser_) {
                ShowWindow(hwnd_, hiddenByTab_ ? SW_HIDE : SW_SHOWNOACTIVATE);
            }
            updateCursorOverlay();
        }
        return 0;
    case WM_APP_SHOW_USER:
        if (hwnd_ && IsWindow(hwnd_)) {
            hiddenByUser_ = false;
            hiddenByTab_  = false;
            ShowWindow(hwnd_, SW_SHOW);
            SetForegroundWindow(hwnd_);
            updateCursorOverlay();
        }
        return 0;
    case WM_APP_HIDE_USER:
        if (hwnd_ && IsWindow(hwnd_)) {
            hiddenByUser_ = true;
            ShowWindow(hwnd_, SW_HIDE);
        }
        return 0;
    case WM_APP_FORCE_CLOSE:
        if (hwnd_ && IsWindow(hwnd_)) {
            DestroyWindow(hwnd_);
        }
        return 0;
    case WM_APP_DIRECT_READ_DONE:
        handleDirectReadResult(reinterpret_cast<DirectReadPayload*>(lp));
        return 0;
    case WM_APP_LAYERS_DIRTY:
        refreshLayerList();
        return 0;
    case WM_APP_PEERS_DIRTY:
        if (compactMode_) {
            if (!cursorAnimTimerActive_) {
                // Immediately wake up the 60fps cursor overlay on the very first remote cursor packet
                updateCursorOverlay();
                InvalidateRect(hwnd_, nullptr, FALSE);
            }
        } else {
            InvalidateRect(hwnd_, nullptr, FALSE);
        }
        return 0;
    case WM_APP_PROJECT_PROGRESS: {
        auto* s = reinterpret_cast<std::string*>(lp);
        if (s) {
            lastSyncText_ = *s;
            toastText_ = *s;
            delete s;
            InvalidateRect(hwnd_, nullptr, FALSE);
        }
        return 0;
    }
    case WM_APP_PROJECT_RECEIVED: {
        handleProjectFileReceived(reinterpret_cast<ReceivedProjectPayload*>(lp));
        return 0;
    }
    case WM_APP_STATUS_TEXT: {
        auto* s = reinterpret_cast<std::string*>(lp);
        if (s) {
            if (!s->empty() && !reconnecting_) {
                lastSyncText_ = *s;
                toastText_    = *s;
            }
            delete s;
            InvalidateRect(hwnd_, nullptr, FALSE);
        }
        return 0;
    }
    case WM_APP_UNEXPECTED_DISCONNECT:
        handleUnexpectedDisconnect();
        return 0;
    case WM_APP_RECONNECT_RESULT: {
        auto* s = reinterpret_cast<std::string*>(lp);
        std::string errMsg = s ? *s : std::string();
        delete s;
        handleReconnectResult(wp != 0, errMsg);
        return 0;
    }
    case WM_APP_CONNECT_RESULT:
        handleAsyncConnectResult(reinterpret_cast<AsyncConnectResult*>(lp));
        return 0;
    case WM_APP_ERROR_TEXT: {
        auto* s = reinterpret_cast<std::string*>(lp);
        if (s) {
            std::string errText = *s;
            delete s;
            if (errText.find("房主已关闭房间") != std::string::npos) {
                const bool recentlyClosedBySelf =
                    closingRoomExplicitly_ ||
                    (closedRoomExplicitlyTick_ != 0 && (GetTickCount64() - closedRoomExplicitlyTick_) < 3000ULL);
                if (!recentlyClosedBySelf) {
                    onDisconnect();
                    disconnectedAlert_ = true;
                    toastText_         = "房主已关闭房间";
                    lastSyncText_      = toastText_;
                    if (hwnd_ && IsWindow(hwnd_) && !IsWindowVisible(hwnd_)) {
                        hiddenByUser_ = false;
                        hiddenByTab_  = false;
                        ShowWindow(hwnd_, SW_SHOWNOACTIVATE);
                    }
                    InvalidateRect(hwnd_, nullptr, FALSE);
                }
            } else {
                MessageBoxW(hwnd_, utf8ToWide(errText).c_str(), L"CSP茶绘", MB_ICONWARNING);
            }
        }
        return 0;
    }

    case WM_DESTROY:
        if (compactMode_) {
            std::wstring curNick = getControlTextW(editNick_);
            if (!curNick.empty()) saveNicknameW(curNick);
            std::wstring curSrv = getControlTextW(editCreateServer_);
            if (!curSrv.empty()) saveCreateServerW(curSrv);
            saveCreateOnRemoteServer(createOnRemoteServer_);
        }
        cancelPendingAsyncConnect(true);
        cancelBaseProjectUpload();
        cancelAutoReconnect();
        KillTimer(hwnd_, kTimerRefreshId);
        KillTimer(hwnd_, kTimerLiveFlushId);
        KillTimer(hwnd_, kTimerCursorSendId);
        setCursorAnimTimer(false);
        smoothedCursors_.clear();
        releaseCursorOverlaySurface();
        if (cursorOverlayHwnd_ && IsWindow(cursorOverlayHwnd_)) {
            DestroyWindow(cursorOverlayHwnd_);
            cursorOverlayHwnd_ = nullptr;
        }
        if (gdiplusToken_) {
            Gdiplus::GdiplusShutdown(gdiplusToken_);
            gdiplusToken_ = 0;
        }
        client_.disconnect();
        server_.stop();
        PostQuitMessage(0);
        return 0;
    }

    return DefWindowProcW(hwnd_, msg, wp, lp);
}

} // namespace cspdp
