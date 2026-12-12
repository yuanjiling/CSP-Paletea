#pragma once

// Deep In-Process CSP Integration Bridge:
//   - Automatically detects CLIPStudioPaint.exe / UDMPAINT.exe
//   - Subclasses CSP's main window to support safe main-thread execution
//     (e.g. calling CSP's native LayerObject::CreateLayer() on CSP's UI thread!)
//   - Captures live pen (GetPointerPenInfo IAT Hook) AND mouse strokes inside CSP
//   - Supports Ctrl+Shift+D hotkey to toggle the compact Room Bar

#include "csp_paletea/csp_hook_engine.h"
#include <windows.h>
#include <atomic>
#include <deque>
#include <functional>
#include <mutex>
#include <string>
#include <thread>

namespace cspdp {

struct CapturedPenSample {
    int   screenX   = 0;
    int   screenY   = 0;
    float pressure  = 1.0f; // 0.0 .. 1.0
    bool  inContact = false;
    bool  isEraser  = false;
};

class CspProcessBridge {
public:
    static CspProcessBridge& instance();

    void initialize(HINSTANCE pluginModule, std::function<void()> onOpenPanelCallback);
    void shutdown();

    void setPenCaptureEnabled(bool enabled) { penCaptureEnabled_.store(enabled); }
    bool isPenCaptureEnabled() const { return penCaptureEnabled_.load(); }
    void setPenCaptureCallback(std::function<void(const CapturedPenSample&)> cb);
    void setTabToggleCallback(std::function<void()> cb);
    void setCommitWakeupCallback(std::function<void()> cb);

    // Executes a task safely on CSP's own UI main thread (required for LayerObject::CreateLayer!)
    bool runOnCspMainThread(std::function<void()> task, const char* file = __builtin_FILE(),
                            unsigned line = __builtin_LINE());

    // Auto-sync trigger: remembers our Triglav Filter's exact WM_COMMAND ID on first run
    // (or falls back to VK_F12 if CSP dispatches menus internally)
    void notifySyncFilterEntered();
    bool triggerSyncFilterIfIdle();
    bool hasLearnedSyncCommand() const { return learnedSyncCmdId_.load() != 0; }

    bool isAttachedToCsp() const { return attachedToCsp_.load(); }
    std::string hostVersion() const { return hostVersion_; }
    HWND cspMainWindow() const { return cspMainHwnd_; }
    void recordUndoKeyPressed(bool triggerWakeup = true) {
        uint64_t now = GetTickCount64();
        lastUndoKeyTick_.store(now, std::memory_order_relaxed);
        lastUndoOrRedoTick_.store(now, std::memory_order_relaxed);
        if (triggerWakeup) fireCommitWakeup();
    }
    void recordRedoKeyPressed(bool triggerWakeup = true) {
        uint64_t now = GetTickCount64();
        lastUndoOrRedoTick_.store(now, std::memory_order_relaxed);
        lastEditActionTick_.store(now, std::memory_order_relaxed);
        if (triggerWakeup) fireCommitWakeup();
    }
    void recordDirectCanvasEdit(bool triggerWakeup = true) {
        uint64_t now = GetTickCount64();
        lastDirectEditTick_.store(now, std::memory_order_relaxed);
        lastEditActionTick_.store(now, std::memory_order_relaxed);
        if (triggerWakeup) fireCommitWakeup();
    }
    uint64_t msSinceLastUndoKey() const;
    void recordEditActionTick() { lastEditActionTick_.store(GetTickCount64(), std::memory_order_relaxed); }
    uint64_t msSinceLastEditAction() const;
    bool isUndoRedoProtectionActive(uint64_t windowMs = 2500ULL) const;

private:
    CspProcessBridge() = default;
    ~CspProcessBridge() { shutdown(); }

    void attachWorker(HINSTANCE pluginModule);
    bool findAndSubclassCspWindow();
    void installInputHooks();
    void drainMainThreadTasks();

    static LRESULT CALLBACK CspSubclassWndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp);
    static LRESULT CALLBACK CspKeyboardHookProc(int code, WPARAM wp, LPARAM lp);
    static BOOL WINAPI HookedGetPointerPenInfo(UINT32 pointerId, POINTER_PEN_INFO* penInfo);

    std::atomic<bool> stopRequested_{false};
    std::atomic<bool> attachedToCsp_{false};
    std::atomic<bool> penCaptureEnabled_{true}; // ALWAYS ON by default once in a room!
    std::thread       attachThread_;

    HWND        cspMainHwnd_  = nullptr;
    WNDPROC     origCspProc_  = nullptr;
    HHOOK       cspKeyHook_   = nullptr;
    std::string hostVersion_;

    AddrTable   addrTable_;
    IatHook     iatGetPointerPenInfo_;

    std::mutex                        taskMutex_;
    struct MainThreadTask {
        std::function<void()> run;
        uint64_t queuedAt;
        const char* file;
        unsigned line;
    };
    std::deque<MainThreadTask> mainThreadTasks_;
    std::atomic<bool>                 drainPosted_{false};

    std::atomic<uint32_t> lastWmCommandId_{0};
    std::atomic<uint64_t> lastWmCommandTick_{0};
    std::atomic<uint32_t> learnedSyncCmdId_{0};
    std::atomic<uint64_t> lastAutoTriggerTick_{0};
    std::atomic<uint64_t> lastUndoKeyTick_{0};
    std::atomic<uint64_t> lastUndoOrRedoTick_{0};
    std::atomic<uint64_t> lastDirectEditTick_{0};
    std::atomic<uint64_t> lastEditActionTick_{0};

    void fireCommitWakeup();

    std::function<void()> onOpenPanel_;
    std::function<void()> onTabToggle_;
    std::mutex            wakeupCbMutex_;
    std::function<void()> onCommitWakeup_;
    std::function<void(const CapturedPenSample&)> onPenSample_;
};

} // namespace cspdp
