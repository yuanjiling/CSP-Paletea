// Main Win32 Studio Panel, custom dark theme painting, message loop & Peer-2 simulator.
#include "plugin_ui_internal.h"

namespace Gdiplus {
using std::min;
using std::max;
}
#include <gdiplus.h>

namespace cspdp {

namespace ui_internal {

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

} // namespace ui_internal

using namespace ui_internal;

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
    // IMPORTANT: Do NOT set WS_EX_TOPMOST on a window owned by CSP's main HWND — Windows promotes the
    // owner (CSP itself!) to TOPMOST, blocking reference apps like PureRef / browsers.
    // Ownership by opts.ownerHwnd already keeps this palette floating above CSP naturally!
    DWORD exStyle = compactMode_ ? WS_EX_TOOLWINDOW : 0;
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
        refreshSaveDirButtonText();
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
    cb.onLayersChanged = [targetHwnd, queued = &layerRefreshQueued_]() {
        // Each refresh reads the latest snapshot, so one pending notification is sufficient.
        if (queued->exchange(true, std::memory_order_acq_rel)) return;
        if (!IsWindow(targetHwnd) || !PostMessageW(targetHwnd, WM_APP_LAYERS_DIRTY, 0, 0))
            queued->store(false, std::memory_order_release);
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
    if (canvasCleanupThread_.joinable()) canvasCleanupThread_.join();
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
            winH = S(324);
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
    btnSaveDir_     = makeBtn(formatProjectSaveDirLabelW().c_str(), ID_BTN_SAVE_DIR);
    btnOpenSaveDir_ = makeBtn(L"打开", ID_BTN_OPEN_SAVE_DIR);
    btnPrimaryGo_   = makeBtn(L"创建房间", ID_BTN_PRIMARY_GO);

    // Connected & frameless titlebar controls
    btnCopyAddr_      = makeBtn(L"复制", ID_BTN_COPY_ADDR);
    btnToggleCursors_ = makeBtn(L"用户光标: 开", ID_BTN_TOGGLE_CURSORS);
    btnCollapseMini_  = makeBtn(L"—", ID_BTN_COLLAPSE_MINI);
    btnHidePanel_     = makeBtn(L"×", ID_BTN_HIDE_PANEL);
    btnDockMode_      = makeBtn(L"右侧", ID_BTN_DOCK_MODE);
    btnLeave_         = makeBtn(L"离开房间", ID_BTN_LEAVE);
    btnToggleVis_     = makeBtn(L"显示/隐藏", ID_BTN_TOGGLE_VIS);

    // CSP has its own layer panel. Even a hidden LISTBOX processes every item synchronously.
    if (!compactMode_) {
        listLayers_ = CreateWindowExW(0, L"LISTBOX", L"",
                                     WS_CHILD | WS_VISIBLE | WS_BORDER | WS_VSCROLL | LBS_NOTIFY | LBS_NOINTEGRALHEIGHT,
                                     0, 0, 10, 10, hwnd_, reinterpret_cast<HMENU>(static_cast<INT_PTR>(ID_LIST_LAYERS)), hInst_, nullptr);
        SendMessageW(listLayers_, WM_SETFONT, reinterpret_cast<WPARAM>(fontBody_), TRUE);
    }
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
        ShowWindow(btnSaveDir_,       showJoin ? SW_SHOW : SW_HIDE);
        ShowWindow(btnOpenSaveDir_,   showJoin ? SW_SHOW : SW_HIDE);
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

        // Peer-2 Simulator layer list controls stay hidden in native CSP mode (CSP manages layers natively!)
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
        ShowWindow(btnSaveDir_,       SW_HIDE);
        ShowWindow(btnOpenSaveDir_,   SW_HIDE);
        ShowWindow(btnCopyAddr_,      SW_HIDE);
        ShowWindow(btnToggleCursors_, SW_HIDE);
        ShowWindow(btnCollapseMini_,  SW_HIDE);
        ShowWindow(btnHidePanel_,     SW_HIDE);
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
            int openW = S(44);
            MoveWindow(btnSaveDir_,     inX, S(232), inW - openW - gap, S(24), TRUE);
            MoveWindow(btnOpenSaveDir_, inX + inW - openW, S(232), openW, S(24), TRUE);
            MoveWindow(btnPrimaryGo_, inX, S(266), inW, S(32), TRUE);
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

    if (id == ID_BTN_PRIMARY_GO) {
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
    } else if (id == ID_BTN_SAVE_DIR) {
        useFont = fontSmall_;
        bg      = pressed ? theme_.secondaryBtn : theme_.inputBg;
        bd      = theme_.cardBorder;
        text    = theme_.textPrimary;
        radius  = S(4);
    } else if (id == ID_BTN_CLEAR_CLIP || id == ID_BTN_COPY_ADDR || id == ID_BTN_OPEN_SAVE_DIR) {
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

    wchar_t caption[512] = {};
    GetWindowTextW(dis->hwndItem, caption, 512);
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
    } else if (id == ID_BTN_SAVE_DIR) {
        RECT textRc = localRc;
        textRc.left  += S(7);
        textRc.right -= S(7);
        DrawTextW(memDC, caption, -1, &textRc, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_PATH_ELLIPSIS);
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

            // Subtle color-coded RTT pill right next to "在线 · N人" (hidden for local direct host)
            if (!reconnecting_ && !server_.isRunning()) {
                const int32_t rtt = client_.pingMs();
                if (rtt >= 0) {
                    SIZE lblSz{};
                    GetTextExtentPoint32W(memDC, miniLabel.c_str(), static_cast<int>(miniLabel.size()), &lblSz);
                    const int pingX = S(24) + lblSz.cx + S(6);
                    if (pingX < w - S(94)) {
                        std::wstring pingTxt = (rtt > 999) ? L"999+ms" : (std::to_wstring(rtt) + L"ms");
                        COLORREF pingCol = (rtt < 80) ? theme_.greenText
                                         : (rtt < 180) ? RGB(251, 146, 60)
                                                       : RGB(248, 113, 113);
                        SelectObject(memDC, fontSmall_);
                        SetTextColor(memDC, pingCol);
                        RECT pRc{pingX, S(3), w - S(72), h - S(2)};
                        DrawTextW(memDC, pingTxt.c_str(), -1, &pRc, DT_LEFT | DT_VCENTER | DT_SINGLELINE);
                    }
                }
            }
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

            // Subtle color-coded RTT pill right next to "在线 · N人" (hidden for local direct host)
            if (isLiveConn && !reconnecting_ && !server_.isRunning()) {
                const int32_t rtt = client_.pingMs();
                if (rtt >= 0) {
                    SIZE lblSz{};
                    GetTextExtentPoint32W(memDC, hdrTxt.c_str(), static_cast<int>(hdrTxt.size()), &lblSz);
                    const int pingX = S(22) + lblSz.cx + S(7);
                    if (pingX < w - S(118)) {
                        std::wstring pingTxt = (rtt > 999) ? L"999+ms" : (std::to_wstring(rtt) + L"ms");
                        COLORREF pingCol = (rtt < 80) ? theme_.greenText
                                         : (rtt < 180) ? RGB(251, 146, 60)
                                                       : RGB(248, 113, 113);
                        SelectObject(memDC, fontSmall_);
                        SetTextColor(memDC, pingCol);
                        RECT pRc{pingX, S(5), w - S(96), S(28)};
                        DrawTextW(memDC, pingTxt.c_str(), -1, &pRc, DT_LEFT | DT_VCENTER | DT_SINGLELINE);
                    }
                }
            }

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
                    drawLabel(inX, S(215), L"茶绘文件保存目录");
                    if (!toastText_.empty()) {
                        RECT noteRc{inX, S(300), inX + inW, h - S(6)};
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
                // Recessed Address Chip (clickable on Host when multiple IPs are available)
                RECT addrRc{inX, S(38), inX + inW, S(76)};
                addrChipRect_ = RECT{inX, S(38), inX + inW - S(52), S(76)};
                drawRoundedBox(memDC, addrRc, S(4), theme_.inputBg, theme_.cardBorder);

                SelectObject(memDC, fontSection_);
                SetTextColor(memDC, theme_.textPrimary);
                std::wstring roomLine = utf8ToWide(roomAddressText_);
                TextOutW(memDC, inX + S(8), S(42), roomLine.c_str(), static_cast<int>(roomLine.size()));

                SelectObject(memDC, fontSmall_);
                SetTextColor(memDC, theme_.greenText);
                std::wstring badgeW = utf8ToWide(roomNetBadgeText_);
                if (canCycleHostAddress()) {
                    badgeW += L" \x25BE"; // "▾" subtle switch indicator
                }
                std::wstring dimLine = L"[" + badgeW + L"] " +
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

                // Quiet single-line status / hide hint (or bright amber reconnect / canvas-closed alert!)
                SelectObject(memDC, fontSmall_);
                std::string subUtf8;
                COLORREF subCol = theme_.textMuted;
                if (reconnecting_) {
                    subUtf8 = toastText_.empty() ? "连接断开，正在重连..." : toastText_;
                    subCol  = RGB(251, 146, 60);
                } else if (collabCanvasState_ == CollabCanvasState::Closed) {
                    subUtf8 = server_.isRunning()
                        ? "画布已关闭，请离开后重新建房"
                        : "画布已关闭，请离开后重新进房";
                    subCol  = RGB(251, 146, 60);
                } else if (collabCanvasState_ == CollabCanvasState::SwitchedAway) {
                    subUtf8 = "非联机画布，同步已暂停";
                    subCol  = RGB(251, 146, 60);
                } else if (!toastText_.empty()) {
                    subUtf8 = toastText_;
                    subCol  = theme_.greenText;
                } else {
                    subUtf8 = "Ctrl+Shift+D 切换面板";
                    subCol  = theme_.textMuted;
                }
                SetTextColor(memDC, subCol);
                std::wstring sub = utf8ToWide(subUtf8);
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
        std::lock_guard<std::mutex> lk(directSyncMutex_);
        auto it = directPtrToRoom_.find(nativePtr);
        if (it != directPtrToRoom_.end() && it->second != 0) {
            return it->second;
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
    }
    InvalidateRect(hwnd_, nullptr, FALSE);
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
        SetWindowPos(hwnd_, nullptr, x, y, myW, myH, SWP_NOZORDER | SWP_NOACTIVATE);
    }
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
            // Periodic lightweight Ping/Pong RTT measurement (skip for local direct host and during snapshot load)
            if (!server_.isRunning() && !client_.snapshotInProgress()) {
                const uint64_t nowTick = GetTickCount64();
                if (lastPingSentTick_ == 0 || (nowTick - lastPingSentTick_) >= 3000ULL) {
                    lastPingSentTick_ = nowTick;
                    client_.sendPing();
                }
            }
            // Track whether the bound collaboration canvas is currently active, switched away, or closed
            uintptr_t boundSnap = 0;
            {
                std::lock_guard<std::mutex> lk(directSyncMutex_);
                boundSnap = boundDocRootPtr_;
            }
            if (boundSnap == 0 || waitingForProjectOpen_ || docBindingBlocked_) {
                collabCanvasState_ = CollabCanvasState::Normal;
            } else {
                const uintptr_t curDoc = CspNativeBridge::instance().getCurrentDocumentRootPtr();
                if (curDoc == boundSnap) {
                    collabCanvasState_ = CollabCanvasState::Normal;
                    resumePendingInitialUploadsIfReady();
                } else if (curDoc == 0) {
                    collabCanvasState_ = CollabCanvasState::Closed;
                } else {
                    collabCanvasState_ = CollabCanvasState::SwitchedAway;
                }
            }
        } else {
            collabCanvasState_ = CollabCanvasState::Normal;
        }
    }
    // Live-refresh the Host's target CSP canvas/window selector while not in a room
    if (!client_.isConnected() && !reconnecting_ && compactMode_ && setupTab_ == 0) {
        refreshTargetDocList(false);
    }
    InvalidateRect(hwnd_, nullptr, FALSE);
}


void TeaDrawWindow::onCopyAddress() {
    copyTextToClipboard(hwnd_, utf8ToWide(roomAddressText_));
    toastText_ = "已复制地址";
    InvalidateRect(hwnd_, nullptr, FALSE);
}

bool TeaDrawWindow::canCycleHostAddress() const {
    return server_.isRunning() && hostShareableIPs_.size() > 1;
}

void TeaDrawWindow::onCycleHostAddress() {
    if (!canCycleHostAddress()) return;
    hostShareableIPIdx_ = (hostShareableIPIdx_ + 1) % hostShareableIPs_.size();
    const auto& cur = hostShareableIPs_[hostShareableIPIdx_];
    roomAddressText_  = cur.ip + ":" + std::to_string(hostRoomPort_);
    roomNetBadgeText_ = cur.label;
    toastText_ = "已切换 (" + std::to_string(hostShareableIPIdx_ + 1) + "/" +
                 std::to_string(hostShareableIPs_.size()) + ") " + cur.label;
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
        if (wp == kTimerCommitSyncId) {
            KillTimer(hwnd_, kTimerCommitSyncId);
            if (compactMode_ && directRasterMode_ && client_.isConnected()) {
                const uint64_t sinceUndo = CspProcessBridge::instance().msSinceLastUndoKey();
                if ((GetAsyncKeyState(VK_LBUTTON) & 0x8000) == 0) {
                    if (sinceUndo < 95ULL) {
                        // Still inside rapid Ctrl+Z / Ctrl+Y debounce window: yield CSP main thread!
                        SetTimer(hwnd_, kTimerCommitSyncId, 110, nullptr);
                    } else if (directPollInFlight_.load(std::memory_order_acquire)) {
                        SetTimer(hwnd_, kTimerCommitSyncId, 30, nullptr);
                    } else {
                        needFullSweepAfterStroke_ = false;
                        pollActiveNativeLayerDirect(false);
                        retryFailedRemoteWritesDirect();
                    }
                }
            }
            return 0;
        }
        if (wp == kTimerLiveFlushId && compactMode_ && client_.isConnected()) {
            requestViewportTransformRefresh();
            if (!cursorAnimTimerActive_) {
                // Re-arm 60fps cursor animation seamlessly if CSP regains focus while a peer is active
                updateCursorOverlay();
            }
            if (directRasterMode_) {
                const uint64_t nowTick   = GetTickCount64();
                const uint64_t sinceUndo = CspProcessBridge::instance().msSinceLastUndoKey();
                const bool undoDebouncing = (sinceUndo < 150ULL);
                if (!undoDebouncing) {
                    const bool duePostStroke = (needFullSweepAfterStroke_ && nowTick >= fullSweepDueTick_);
                    const bool observerOn    = CspDirectRasterBridge::instance().isCommitObserverActive();
                    // Only poll aggressively via timer when SubmitUndo commit observer is unavailable;
                    // when observer is active, SubmitUndo + debounced Undo timer handle commits without
                    // hammering CSP's main thread every 100ms for 800~1200ms after each Undo/stroke!
                    const bool fallbackRecentEdit = !observerOn &&
                        (CspProcessBridge::instance().msSinceLastEditAction() < 900ULL || sinceUndo < 600ULL);
                    // Safety net for non-Undo ops (e.g. custom hotkeys toggling layer visibility/properties):
                    // 450ms while actively using CSP (idle >1000ms still returns at 0.00% CPU inside pollActiveNativeLayerDirect).
                    const uint64_t idleSweepMs = observerOn ? 450ULL : 400ULL;
                    if (!initialDirectPushDone_ || duePostStroke || fallbackRecentEdit ||
                        (nowTick - lastFullSweepTick_) >= idleSweepMs) {
                        pollActiveNativeLayerDirect(false);
                    }
                }
                // Flush any deferred/failed remote writes promptly (e.g. after returning to collab tab)
                bool hasDeferredWrites = false;
                {
                    std::lock_guard<std::mutex> lk(directSyncMutex_);
                    hasDeferredWrites = !failedRemoteWriteRects_.empty();
                }
                if (hasDeferredWrites && !undoDebouncing) {
                    retryFailedRemoteWritesDirect();
                }
                if (!undoDebouncing) {
                    resumePendingInitialUploadsIfReady();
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
            if (id == ID_BTN_ATTACH_CLIP)    { onAttachClipFile(); return 0; }
            if (id == ID_BTN_CLEAR_CLIP)     { onClearClipFile(); return 0; }
            if (id == ID_BTN_SAVE_DIR)       { onChooseProjectSaveDir(); return 0; }
            if (id == ID_BTN_OPEN_SAVE_DIR)  { onOpenProjectSaveDir(); return 0; }
            if (id == ID_BTN_COPY_ADDR)      { onCopyAddress(); return 0; }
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

    case WM_SETCURSOR:
        if (compactMode_ && !collapsedMini_ && client_.isConnected() && canCycleHostAddress() &&
            LOWORD(lp) == HTCLIENT) {
            POINT pt{};
            if (GetCursorPos(&pt) && ScreenToClient(hwnd_, &pt) && PtInRect(&addrChipRect_, pt)) {
                SetCursor(LoadCursorW(nullptr, IDC_HAND));
                return TRUE;
            }
        }
        break;

    case WM_LBUTTONDOWN:
        if (compactMode_) {
            if (!collapsedMini_ && client_.isConnected() && canCycleHostAddress()) {
                POINT pt{static_cast<short>(LOWORD(lp)), static_cast<short>(HIWORD(lp))};
                if (PtInRect(&addrChipRect_, pt)) {
                    onCycleHostAddress();
                    return 0;
                }
            }
            break;
        } else {
            float cx = 0, cy = 0;
            if (screenToCanvas(static_cast<short>(LOWORD(lp)), static_cast<short>(HIWORD(lp)), cx, cy)) {
                SetCapture(hwnd_);
                beginPeerStroke(cx, cy);
            }
            return 0;
        }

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
        // Allow changes during the snapshot to schedule another pass.
        layerRefreshQueued_.store(false, std::memory_order_release);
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
    case WM_APP_CSP_COMMIT: {
        if (wp == 0) {
            // Post-SubmitUndo event from CSP's commit hook: pixels & layer state are ALREADY committed!
            cspCommitQueued_->store(false, std::memory_order_release);
            if (!compactMode_ || !directRasterMode_ || !client_.isConnected()) return 0;
            CspProcessBridge::instance().recordEditActionTick();
            // Never contend with CSP while the stylus/mouse button is held down
            if ((GetAsyncKeyState(VK_LBUTTON) & 0x8000) != 0) return 0;
            if (wasPenDownOnCanvas_) {
                wasPenDownOnCanvas_ = false;
                wasLButtonDownForDefer_ = false;
                CspProcessBridge::instance().recordDirectCanvasEdit(false);
            }
            if (directPollInFlight_.load(std::memory_order_acquire)) {
                // Coalesce: a read is already in flight; run a follow-up full sweep right after it finishes
                SetTimer(hwnd_, kTimerCommitSyncId, 30, nullptr);
            } else if (strokeFastBboxValid_) {
                // 0ms instant fast-bbox sync for brush strokes, plus a 45ms full sweep safety follow-up
                needFullSweepAfterStroke_ = false;
                pollActiveNativeLayerDirect(true);
                SetTimer(hwnd_, kTimerCommitSyncId, 45, nullptr);
            } else {
                // 0ms instant full-sweep sync for Liquify, Fill, Transform, Paste, Layer ops, etc.
                needFullSweepAfterStroke_ = false;
                pollActiveNativeLayerDirect(false);
            }
            retryFailedRemoteWritesDirect();
        } else {
            // Keyboard shortcut wakeup (Ctrl+Z / Ctrl+Y / Delete / Backspace):
            // Debounce Undo/Redo by 110ms so CSP finishes local undo/repaint with zero main-thread
            // contention (and rapid multi-Ctrl+Z bursts coalesce into a single clean sync!).
            cspKeyWakeupQueued_->store(false, std::memory_order_release);
            if (compactMode_ && directRasterMode_ && client_.isConnected()) {
                const bool isUndoKey = (CspProcessBridge::instance().msSinceLastUndoKey() < 200ULL);
                SetTimer(hwnd_, kTimerCommitSyncId, isUndoKey ? 110 : 25, nullptr);
            }
        }
        return 0;
    }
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
        stopDirectCommitObserver();
        KillTimer(hwnd_, kTimerRefreshId);
        KillTimer(hwnd_, kTimerLiveFlushId);
        KillTimer(hwnd_, kTimerCursorSendId);
        KillTimer(hwnd_, kTimerCommitSyncId);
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
