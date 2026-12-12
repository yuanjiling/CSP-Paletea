#include "csp_paletea/csp_process_bridge.h"
#include "csp_paletea/csp_direct_raster_bridge.h"
#include "csp_paletea/csp_live_render_layer.h"
#include "csp_paletea/csp_native_bridge.h"

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <fstream>

namespace cspdp {

namespace {

constexpr UINT WM_CSP_RUN_TASK        = WM_APP + 0x511;
constexpr UINT kCmdIdOpenPaleteaMenu = 0xD91E;

bool menuContainsAnyHint(HMENU hMenu) {
    if (!hMenu) return false;
    int cnt = GetMenuItemCount(hMenu);
    if (cnt < 3) return false;
    for (int i = 0; i < cnt; ++i) {
        wchar_t buf[96] = {};
        if (GetMenuStringW(hMenu, i, buf, 96, MF_BYPOSITION) > 0) {
            std::wstring s(buf);
            if (s.find(L"导航器") != std::wstring::npos ||
                s.find(L"Navigator") != std::wstring::npos ||
                s.find(L"ナビゲーター") != std::wstring::npos ||
                s.find(L"图层属性") != std::wstring::npos ||
                s.find(L"Layer Property") != std::wstring::npos ||
                s.find(L"工作区") != std::wstring::npos ||
                s.find(L"Workspace") != std::wstring::npos) {
                return true;
            }
        }
    }
    return false;
}

void ensureMenuItemInSubmenu(HMENU hSub) {
    if (!hSub) return;
    MENUITEMINFOW check{};
    check.cbSize = sizeof(check);
    if (GetMenuItemInfoW(hSub, kCmdIdOpenPaleteaMenu, FALSE, &check)) {
        return;
    }
    AppendMenuW(hSub, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(hSub, MF_STRING, kCmdIdOpenPaleteaMenu, L"茶绘面板\tCtrl+Shift+D");
}

void installCspWindowMenuEntry(HWND cspHwnd) {
    if (!cspHwnd || !IsWindow(cspHwnd)) return;
    HMENU mainMenu = GetMenu(cspHwnd);
    if (!mainMenu) return;

    MENUITEMINFOW check{};
    check.cbSize = sizeof(check);
    if (GetMenuItemInfoW(mainMenu, kCmdIdOpenPaleteaMenu, FALSE, &check)) {
        return;
    }

    HMENU targetSub = nullptr;
    int topCount = GetMenuItemCount(mainMenu);
    for (int i = 0; i < topCount; ++i) {
        wchar_t buf[64] = {};
        if (GetMenuStringW(mainMenu, i, buf, 64, MF_BYPOSITION) > 0) {
            std::wstring label(buf);
            if (label.find(L"窗口") != std::wstring::npos ||
                label.find(L"視窗") != std::wstring::npos ||
                label.find(L"Window") != std::wstring::npos ||
                label.find(L"ウィンドウ") != std::wstring::npos) {
                targetSub = GetSubMenu(mainMenu, i);
                if (targetSub) break;
            }
        }
    }

    if (targetSub) {
        ensureMenuItemInSubmenu(targetSub);
    } else {
        AppendMenuW(mainMenu, MF_STRING, kCmdIdOpenPaleteaMenu, L"茶绘联机(&D)");
    }
    DrawMenuBar(cspHwnd);
}

bool isCspHostExecutable() {
    wchar_t exePath[MAX_PATH] = {};
    if (GetModuleFileNameW(nullptr, exePath, MAX_PATH) == 0) return false;
    std::wstring name = std::filesystem::path(exePath).filename().wstring();
    std::transform(name.begin(), name.end(), name.begin(), ::towlower);
    return name.find(L"clipstudiopaint") != std::wstring::npos ||
           name.find(L"udmpaint") != std::wstring::npos;
}

void writeHookLog(const std::string& msg) {
    wchar_t tmpDir[MAX_PATH] = {};
    if (GetTempPathW(MAX_PATH, tmpDir) == 0) return;
    std::filesystem::path logPath = std::filesystem::path(tmpDir) / "CSPPaletea.log";
    std::ofstream ofs(logPath, std::ios::app);
    if (ofs) {
        ofs << msg << "\n";
    }
}

struct EnumCtx {
    DWORD pid = 0;
    HWND  found = nullptr;
};

BOOL CALLBACK EnumPidMainWindowProc(HWND hwnd, LPARAM lp) {
    auto* ctx = reinterpret_cast<EnumCtx*>(lp);
    DWORD wpid = 0;
    GetWindowThreadProcessId(hwnd, &wpid);
    if (wpid == ctx->pid && IsWindowVisible(hwnd) && GetWindow(hwnd, GW_OWNER) == nullptr) {
        RECT rc{};
        if (GetWindowRect(hwnd, &rc) && (rc.right - rc.left) >= 600 && (rc.bottom - rc.top) >= 400) {
            ctx->found = hwnd;
            return FALSE;
        }
    }
    return TRUE;
}

} // namespace

CspProcessBridge& CspProcessBridge::instance() {
    static CspProcessBridge inst;
    return inst;
}

void CspProcessBridge::initialize(HINSTANCE pluginModule, std::function<void()> onOpenPanelCallback) {
    onOpenPanel_ = std::move(onOpenPanelCallback);
    if (!isCspHostExecutable()) {
        return;
    }
    if (attachThread_.joinable()) {
        return;
    }
    stopRequested_.store(false);
    attachThread_ = std::thread(&CspProcessBridge::attachWorker, this, pluginModule);
}

void CspProcessBridge::shutdown() {
    stopRequested_.store(true);
    if (attachThread_.joinable()) {
        attachThread_.join();
    }

    iatGetPointerPenInfo_.uninstall();
    setCommitWakeupCallback(nullptr);
    CspDirectRasterBridge::instance().stopCommitObserver();
    CspLiveRenderLayer::instance().shutdown();

    if (cspKeyHook_) {
        UnhookWindowsHookEx(cspKeyHook_);
        cspKeyHook_ = nullptr;
    }
    if (cspMainHwnd_ && IsWindow(cspMainHwnd_)) {
        if (HMENU m = GetMenu(cspMainHwnd_)) {
            RemoveMenu(m, kCmdIdOpenPaleteaMenu, MF_BYCOMMAND);
            DrawMenuBar(cspMainHwnd_);
        }
    }
    if (cspMainHwnd_ && origCspProc_ && IsWindow(cspMainHwnd_)) {
        SetWindowLongPtrW(cspMainHwnd_, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(origCspProc_));
    }
    cspMainHwnd_ = nullptr;
    origCspProc_ = nullptr;
    attachedToCsp_.store(false);
    drainPosted_.store(false, std::memory_order_release);
    {
        std::lock_guard<std::mutex> lock(taskMutex_);
        mainThreadTasks_.clear();
    }
}

void CspProcessBridge::setPenCaptureCallback(std::function<void(const CapturedPenSample&)> cb) {
    onPenSample_ = std::move(cb);
}

void CspProcessBridge::setTabToggleCallback(std::function<void()> cb) {
    onTabToggle_ = std::move(cb);
}

void CspProcessBridge::setCommitWakeupCallback(std::function<void()> cb) {
    std::lock_guard<std::mutex> lk(wakeupCbMutex_);
    onCommitWakeup_ = std::move(cb);
}

void CspProcessBridge::fireCommitWakeup() {
    std::function<void()> cb;
    {
        std::lock_guard<std::mutex> lk(wakeupCbMutex_);
        cb = onCommitWakeup_;
    }
    if (cb) cb();
}

bool CspProcessBridge::runOnCspMainThread(std::function<void()> task, const char* file, unsigned line) {
    if (!cspMainHwnd_ || !IsWindow(cspMainHwnd_) || !task) return false;
    std::lock_guard<std::mutex> lock(taskMutex_);
    mainThreadTasks_.push_back({std::move(task), GetTickCount64(), file, line});
    if (!drainPosted_.exchange(true, std::memory_order_acq_rel)) {
        if (!PostMessageW(cspMainHwnd_, WM_CSP_RUN_TASK, 0, 0)) {
            mainThreadTasks_.pop_back();
            drainPosted_.store(false, std::memory_order_release);
            return false;
        }
    }
    return true;
}

uint64_t CspProcessBridge::msSinceLastUndoKey() const {
    uint64_t t = lastUndoKeyTick_.load(std::memory_order_relaxed);
    if (t == 0) return 60000ULL;
    uint64_t now = GetTickCount64();
    return (now >= t) ? (now - t) : 0ULL;
}

uint64_t CspProcessBridge::msSinceLastEditAction() const {
    uint64_t t1 = lastUndoKeyTick_.load(std::memory_order_relaxed);
    uint64_t t2 = lastWmCommandTick_.load(std::memory_order_relaxed);
    uint64_t t3 = lastEditActionTick_.load(std::memory_order_relaxed);
    uint64_t t4 = lastUndoOrRedoTick_.load(std::memory_order_relaxed);
    uint64_t latest = std::max(std::max(t1, t2), std::max(t3, t4));
    if (latest == 0) return 60000ULL;
    uint64_t now = GetTickCount64();
    return (now >= latest) ? (now - latest) : 0ULL;
}

bool CspProcessBridge::isUndoRedoProtectionActive(uint64_t windowMs) const {
    uint64_t u = lastUndoOrRedoTick_.load(std::memory_order_relaxed);
    if (u == 0) return false;
    uint64_t d = lastDirectEditTick_.load(std::memory_order_relaxed);
    if (d >= u) return false;
    uint64_t now = GetTickCount64();
    return (now >= u) && ((now - u) <= windowMs);
}

void CspProcessBridge::notifySyncFilterEntered() {
    uint64_t now = GetTickCount64();
    uint64_t lastTick = lastWmCommandTick_.load();
    uint32_t lastId = lastWmCommandId_.load();
    if (lastId != 0 && (now - lastTick) < 1200 && learnedSyncCmdId_.load() == 0) {
        learnedSyncCmdId_.store(lastId);
        writeHookLog("[CSPPaletea] Learned CSP Sync Filter WM_COMMAND ID: " + std::to_string(lastId));
    }
}

bool CspProcessBridge::triggerSyncFilterIfIdle() {
    if (!cspMainHwnd_ || !IsWindow(cspMainHwnd_)) return false;
    if (GetForegroundWindow() != cspMainHwnd_) return false;
    // Never interrupt while user is actively holding pen/mouse button or modifier keys
    if ((GetAsyncKeyState(VK_LBUTTON) & 0x8000) != 0) return false;
    if ((GetAsyncKeyState(VK_CONTROL) & 0x8000) != 0 ||
        (GetAsyncKeyState(VK_MENU)    & 0x8000) != 0) return false;

    uint64_t now = GetTickCount64();
    uint64_t prev = lastAutoTriggerTick_.load();
    if (now - prev < 450) return false;
    lastAutoTriggerTick_.store(now);

    uint32_t cmdId = learnedSyncCmdId_.load();
    if (cmdId != 0) {
        PostMessageW(cspMainHwnd_, WM_COMMAND, static_cast<WPARAM>(cmdId), 0);
    } else {
        INPUT inputs[2]{};
        inputs[0].type       = INPUT_KEYBOARD;
        inputs[0].ki.wVk     = VK_F12;
        inputs[0].ki.wScan   = static_cast<WORD>(MapVirtualKeyW(VK_F12, MAPVK_VK_TO_VSC));
        inputs[1].type       = INPUT_KEYBOARD;
        inputs[1].ki.wVk     = VK_F12;
        inputs[1].ki.wScan   = inputs[0].ki.wScan;
        inputs[1].ki.dwFlags = KEYEVENTF_KEYUP;
        SendInput(2, inputs, sizeof(INPUT));
    }
    return true;
}

void CspProcessBridge::drainMainThreadTasks() {
    // Work posted by a running task (including the next raster strip) belongs
    // to a later message, even when several jobs are already queued.
    size_t remaining = 0;
    {
        std::lock_guard<std::mutex> lock(taskMutex_);
        remaining = mainThreadTasks_.size();
        drainPosted_.store(false, std::memory_order_release);
    }

    LARGE_INTEGER freq{}, start{}, now{};
    QueryPerformanceFrequency(&freq);
    QueryPerformanceCounter(&start);

    // Leave ample frame time for CSP's pen/stylus input & canvas compositing:
    // tight 4ms budget while pen/mouse button is held down, 8ms when idle.
    const bool penDown = ((GetAsyncKeyState(VK_LBUTTON) & 0x8000) != 0);
    const double budgetMs = penDown ? 4.0 : 8.0;

    bool hasMore = false;
    while (remaining > 0) {
        MainThreadTask task{};
        {
            std::lock_guard<std::mutex> lock(taskMutex_);
            if (mainThreadTasks_.empty()) {
                hasMore = false;
                break;
            }
            task = std::move(mainThreadTasks_.front());
            mainThreadTasks_.pop_front();
            hasMore = !mainThreadTasks_.empty();
        }
        const auto begin = GetTickCount64();
        task.run();
        const auto end = GetTickCount64();
        // Log one backlog sample per second, plus every slow host callback.
        static thread_local uint64_t lastBacklog = 0;
        if (end - begin >= 100 || (begin - task.queuedAt >= 250 && end - lastBacklog >= 1000)) {
            lastBacklog = end;
            const std::string path(task.file);
            writeHookLog("[CspTask] tick=" + std::to_string(end) + " caller=" +
                         path.substr(path.find_last_of("/\\") + 1) + ":" + std::to_string(task.line) +
                         " waitMs=" + std::to_string(begin - task.queuedAt) +
                         " runMs=" + std::to_string(end - begin) + " batchLeft=" + std::to_string(remaining-1));
        }
        --remaining;

        if (!hasMore) break;
        QueryPerformanceCounter(&now);
        const double elapsedMs = (freq.QuadPart > 0)
            ? (static_cast<double>(now.QuadPart - start.QuadPart) * 1000.0 / static_cast<double>(freq.QuadPart))
            : 0.0;
        if (elapsedMs >= budgetMs) {
            break;
        }
    }

    if (hasMore && cspMainHwnd_ && IsWindow(cspMainHwnd_)) {
        if (!drainPosted_.exchange(true, std::memory_order_acq_rel)) {
            if (!PostMessageW(cspMainHwnd_, WM_CSP_RUN_TASK, 0, 0)) {
                drainPosted_.store(false, std::memory_order_release);
            }
        }
    }
}

void CspProcessBridge::attachWorker(HINSTANCE pluginModule) {
    HMODULE hostMod = GetModuleHandleW(nullptr);
    hostVersion_ = AddrTable::queryModuleFileVersion(hostMod);
    writeHookLog("[CSPPaletea] Attached to host version: " + hostVersion_);

    bool nativeOk = CspNativeBridge::instance().initialize(pluginModule);
    writeHookLog(std::string("[CSPPaletea] CspNativeBridge ready: ") + (nativeOk ? "YES" : "NO"));

    bool liveRenderOk = CspLiveRenderLayer::instance().initializeInCurrentProcess();
    writeHookLog(std::string("[CSPPaletea] CspLiveRenderLayer ready: ") + (liveRenderOk ? "YES" : "NO"));

    installInputHooks();

    for (int attempt = 0; attempt < 120 && !stopRequested_.load(); ++attempt) {
        if (findAndSubclassCspWindow()) {
            attachedToCsp_.store(true);
            HWND mainHwnd = cspMainHwnd_;
            runOnCspMainThread([this, mainHwnd]() {
                installCspWindowMenuEntry(mainHwnd);
                if (!cspKeyHook_) {
                    DWORD tid = GetWindowThreadProcessId(mainHwnd, nullptr);
                    cspKeyHook_ = SetWindowsHookExW(WH_KEYBOARD, &CspProcessBridge::CspKeyboardHookProc, nullptr, tid);
                }
            });
            writeHookLog("[CSPPaletea] Ready (manual open via Window/Filter menu or Ctrl+Shift+D)");
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(250));
    }
}

void CspProcessBridge::installInputHooks() {
    HMODULE hostMod = GetModuleHandleW(nullptr);
    if (!hostMod) return;
    iatGetPointerPenInfo_.install(
        hostMod,
        "user32.dll",
        "GetPointerPenInfo",
        reinterpret_cast<void*>(&CspProcessBridge::HookedGetPointerPenInfo));
}

bool CspProcessBridge::findAndSubclassCspWindow() {
    HWND found = CspNativeBridge::instance().getNativeMainWindow();
    if (!found || !IsWindowVisible(found)) {
        EnumCtx ctx{};
        ctx.pid = GetCurrentProcessId();
        EnumWindows(&EnumPidMainWindowProc, reinterpret_cast<LPARAM>(&ctx));
        found = ctx.found;
    }
    if (!found) return false;

    cspMainHwnd_ = found;
    origCspProc_ = reinterpret_cast<WNDPROC>(
        SetWindowLongPtrW(cspMainHwnd_, GWLP_WNDPROC,
                          reinterpret_cast<LONG_PTR>(&CspProcessBridge::CspSubclassWndProc)));
    return true;
}

LRESULT CALLBACK CspProcessBridge::CspSubclassWndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    auto& self = CspProcessBridge::instance();

    if (msg == WM_CSP_RUN_TASK) {
        self.drainMainThreadTasks();
        return 0;
    }

    if (msg == WM_INITMENUPOPUP) {
        LRESULT res = self.origCspProc_
            ? CallWindowProcW(self.origCspProc_, hwnd, msg, wp, lp)
            : DefWindowProcW(hwnd, msg, wp, lp);
        HMENU hSub = reinterpret_cast<HMENU>(wp);
        if (menuContainsAnyHint(hSub)) {
            ensureMenuItemInSubmenu(hSub);
        }
        return res;
    }

    if (msg == WM_COMMAND && LOWORD(wp) != 0) {
        if (LOWORD(wp) == kCmdIdOpenPaleteaMenu) {
            if (self.onOpenPanel_) self.onOpenPanel_();
            return 0;
        }
        self.lastWmCommandId_.store(static_cast<uint32_t>(LOWORD(wp)));
        self.lastWmCommandTick_.store(GetTickCount64());
        if ((GetKeyState(VK_CONTROL) & 0x8000) != 0 &&
            (GetKeyState('Z') & 0x8000) != 0 &&
            (GetKeyState(VK_SHIFT) & 0x8000) == 0) {
            self.recordUndoKeyPressed();
        }
    }

    if (msg == WM_KEYDOWN && wp == VK_TAB && ((lp & (1LL << 30)) == 0)) {
        bool ctrl  = (GetKeyState(VK_CONTROL) & 0x8000) != 0;
        bool alt   = (GetKeyState(VK_MENU)    & 0x8000) != 0;
        if (!ctrl && !alt) {
            HWND focus = GetFocus();
            wchar_t cls[32]{};
            bool inTextEdit = (focus && GetClassNameW(focus, cls, 32) > 0 && _wcsicmp(cls, L"Edit") == 0);
            if (!inTextEdit && self.onTabToggle_) {
                self.onTabToggle_();
            }
        }
    }

    if (msg == WM_KEYDOWN && (wp == 'Z' || wp == 'Y' || wp == VK_DELETE || wp == VK_BACK)) {
        bool ctrl  = (GetKeyState(VK_CONTROL) & 0x8000) != 0;
        bool shift = (GetKeyState(VK_SHIFT) & 0x8000) != 0;
        bool alt   = (GetKeyState(VK_MENU) & 0x8000) != 0;
        if (wp == 'Z' && ctrl && !shift && !alt) {
            self.recordUndoKeyPressed();
        } else if ((wp == 'Z' && ctrl && shift && !alt) ||
                   (wp == 'Y' && ctrl && !alt)) {
            self.recordRedoKeyPressed();
        } else if (wp == VK_DELETE || wp == VK_BACK) {
            self.recordDirectCanvasEdit();
        }
    }

    if (msg == WM_KEYDOWN && wp == 'D') {
        bool ctrl  = (GetKeyState(VK_CONTROL) & 0x8000) != 0;
        bool shift = (GetKeyState(VK_SHIFT) & 0x8000) != 0;
        if (ctrl && shift) {
            if (self.onOpenPanel_) self.onOpenPanel_();
            return 0;
        }
    }

    if (self.origCspProc_) {
        return CallWindowProcW(self.origCspProc_, hwnd, msg, wp, lp);
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

LRESULT CALLBACK CspProcessBridge::CspKeyboardHookProc(int code, WPARAM wp, LPARAM lp) {
    auto& self = CspProcessBridge::instance();
    if (code == HC_ACTION) {
        const bool keyDown   = ((lp & (1LL << 31)) == 0);
        const bool wasDown   = ((lp & (1LL << 30)) != 0);
        if (keyDown && !wasDown) {
            if (wp == 'D') {
                bool ctrl  = (GetKeyState(VK_CONTROL) & 0x8000) != 0;
                bool shift = (GetKeyState(VK_SHIFT)   & 0x8000) != 0;
                if (ctrl && shift && self.onOpenPanel_) {
                    self.onOpenPanel_();
                    return 1;
                }
            } else if (wp == 'Z' || wp == 'Y' || wp == VK_DELETE || wp == VK_BACK) {
                bool ctrl  = (GetKeyState(VK_CONTROL) & 0x8000) != 0;
                bool shift = (GetKeyState(VK_SHIFT)   & 0x8000) != 0;
                bool alt   = (GetKeyState(VK_MENU)    & 0x8000) != 0;
                if (wp == 'Z' && ctrl && !shift && !alt) {
                    self.recordUndoKeyPressed();
                } else if ((wp == 'Z' && ctrl && shift && !alt) ||
                           (wp == 'Y' && ctrl && !alt)) {
                    self.recordRedoKeyPressed();
                } else if (wp == VK_DELETE || wp == VK_BACK) {
                    self.recordDirectCanvasEdit();
                }
            }
        }
    }
    return CallNextHookEx(self.cspKeyHook_, code, wp, lp);
}

BOOL WINAPI CspProcessBridge::HookedGetPointerPenInfo(UINT32 pointerId, POINTER_PEN_INFO* penInfo) {
    auto& self = CspProcessBridge::instance();
    using OrigFn = BOOL(WINAPI*)(UINT32, POINTER_PEN_INFO*);
    auto orig = reinterpret_cast<OrigFn>(self.iatGetPointerPenInfo_.original());
    BOOL ok = orig ? orig(pointerId, penInfo) : FALSE;

    if (ok && penInfo && self.penCaptureEnabled_.load() && self.onPenSample_) {
        CapturedPenSample sample;
        sample.screenX   = penInfo->pointerInfo.ptPixelLocation.x;
        sample.screenY   = penInfo->pointerInfo.ptPixelLocation.y;
        sample.pressure  = ((penInfo->penMask & PEN_MASK_PRESSURE) != 0)
                               ? std::clamp(static_cast<float>(penInfo->pressure) / 1024.0f, 0.02f, 1.0f)
                               : 1.0f;
        sample.inContact = (penInfo->pointerInfo.pointerFlags & POINTER_FLAG_INCONTACT) != 0;
        sample.isEraser  = (penInfo->penFlags & PEN_FLAG_ERASER) != 0;
        self.onPenSample_(sample);
    }
    return ok;
}

} // namespace cspdp
