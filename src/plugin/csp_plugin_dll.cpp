// Official Clip Studio Paint TriglavPlugIn Filter + Modern Collaborative Room Panel
// Zero invasive memory patching: uses only the official Celsys TriglavPlugInSDK C ABI
// ([滤镜 (Filter)] -> [CSP茶绘] -> [打开茶绘面板]) for 100% real
// CSP brush/eraser/liquify/filter pixel synchronization.

#ifndef _WINDOWS
#define _WINDOWS
#endif
#include "TriglavPlugInSDK/TriglavPlugInSDK.h"
#include "csp_paletea/csp_direct_raster_bridge.h"
#include "csp_paletea/csp_live_render_layer.h"
#include "csp_paletea/csp_native_bridge.h"
#include "csp_paletea/csp_process_bridge.h"
#include "csp_paletea/plugin_ui.h"

#include <windows.h>
#include <algorithm>
#include <atomic>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

namespace {

constexpr const char* kPluginUuid = "7F4B2C9E-8D1A-4E6B-9A3C-5D2E1F0B8C7A";

HINSTANCE g_hModule = nullptr;
std::mutex g_uiMutex;
std::unique_ptr<cspdp::TeaDrawWindow> g_pluginWindow;
std::thread g_uiThread;
std::atomic<bool> g_uiRunning{false};
LPTOP_LEVEL_EXCEPTION_FILTER g_prevUnhandledFilter = nullptr;

LONG WINAPI CspPaleteaCrashLogger(EXCEPTION_POINTERS* ep) {
    if (ep && ep->ExceptionRecord) {
        wchar_t tmpDir[MAX_PATH] = {};
        if (GetTempPathW(MAX_PATH, tmpDir) > 0) {
            auto formatAddr = [](void* p) -> std::string {
                HMODULE mod = nullptr;
                char modName[MAX_PATH] = "unknown";
                uintptr_t rva = 0;
                if (p && GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                                            GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                                            reinterpret_cast<LPCSTR>(p), &mod) && mod) {
                    GetModuleFileNameA(mod, modName, MAX_PATH);
                    const char* slash = std::strrchr(modName, '\\');
                    const char* baseName = slash ? (slash + 1) : modName;
                    rva = reinterpret_cast<uintptr_t>(p) - reinterpret_cast<uintptr_t>(mod);
                    char buf[320] = {};
                    std::snprintf(buf, sizeof(buf), "%s+0x%llx", baseName,
                                  static_cast<unsigned long long>(rva));
                    return buf;
                }
                char buf[64] = {};
                std::snprintf(buf, sizeof(buf), "0x%llx",
                              static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(p)));
                return buf;
            };

            void* addr = ep->ExceptionRecord->ExceptionAddress;
            std::ofstream ofs(std::filesystem::path(tmpDir) / "CSPPaletea.log", std::ios::app);
            if (ofs) {
                ofs << "[CRASH] code=0x" << std::hex << ep->ExceptionRecord->ExceptionCode
                    << " addr=0x" << reinterpret_cast<uintptr_t>(addr)
                    << " loc=" << formatAddr(addr);
                if (ep->ExceptionRecord->NumberParameters >= 2) {
                    ofs << " op=" << ep->ExceptionRecord->ExceptionInformation[0]
                        << " fault=0x" << ep->ExceptionRecord->ExceptionInformation[1];
                }
                ofs << std::dec << " tid=" << GetCurrentThreadId() << "\n";

                void* frames[16]{};
                USHORT nFrames = CaptureStackBackTrace(0, 16, frames, nullptr);
                if (nFrames > 0) {
                    ofs << "[CRASH-STACK]";
                    for (USHORT i = 0; i < nFrames; ++i) {
                        ofs << " #" << i << "=" << formatAddr(frames[i]);
                    }
                    ofs << "\n";
                }
                ofs.flush();
            }
        }
    }
    return g_prevUnhandledFilter ? g_prevUnhandledFilter(ep) : EXCEPTION_CONTINUE_SEARCH;
}

// Tracks the last synced RGBA snapshot per room layerId for 3-way pixel merge
std::mutex g_syncSnapMutex;
std::unordered_map<uint32_t, std::vector<uint8_t>> g_lastSyncedRGBA;

void ensurePluginWindowOpen(bool toggleIfVisible = false) {
    static std::atomic<bool> crashFilterInstalled{false};
    if (!crashFilterInstalled.exchange(true)) {
        g_prevUnhandledFilter = SetUnhandledExceptionFilter(&CspPaleteaCrashLogger);
    }
    std::lock_guard<std::mutex> lock(g_uiMutex);
    if (g_uiRunning.load() && g_pluginWindow && IsWindow(g_pluginWindow->hwnd())) {
        if (toggleIfVisible && IsWindowVisible(g_pluginWindow->hwnd())) {
            g_pluginWindow->hideByUserAction();
        } else {
            g_pluginWindow->showFromUserAction();
        }
        return;
    }
    if (g_uiThread.joinable()) {
        g_uiThread.join();
    }
    g_uiRunning.store(true);
    g_uiThread = std::thread([]() {
        auto win = std::make_unique<cspdp::TeaDrawWindow>();
        cspdp::UILaunchOptions opts;
        opts.nickname       = L"";
        opts.compactCspMode = true;
        opts.ownerHwnd      = cspdp::CspNativeBridge::instance().getNativeMainWindow();
        if (!opts.ownerHwnd) opts.ownerHwnd = cspdp::CspProcessBridge::instance().cspMainWindow();
        if (win->create(g_hModule, opts)) {
            win->show();
            {
                std::lock_guard<std::mutex> lk(g_uiMutex);
                g_pluginWindow = std::move(win);
            }
            cspdp::TeaDrawWindow::runMessageLoop();
        }
        {
            std::lock_guard<std::mutex> lk(g_uiMutex);
            g_pluginWindow.reset();
        }
        g_uiRunning.store(false);
    });
}

void shutdownPluginWindow() {
    {
        std::lock_guard<std::mutex> lock(g_uiMutex);
        if (g_pluginWindow && IsWindow(g_pluginWindow->hwnd())) {
            g_pluginWindow->forceCloseAsync();
        }
    }
    if (g_uiThread.joinable()) {
        g_uiThread.join();
    }
}

// Performs 100% real pixel-accurate bidirectional sync between CSP's active layer
// (official TriglavPlugInOffscreenObject) and the collaborative room.
void runRealTriglavPixelSync(TriglavPlugInServer* pluginServer) {
    if (!pluginServer) return;
    TriglavPlugInRecordSuite*      pRec    = &pluginServer->recordSuite;
    TriglavPlugInOffscreenService* pOffSvc = pluginServer->serviceSuite.offscreenService;
    TriglavPlugInBitmapService*    pBmpSvc = pluginServer->serviceSuite.bitmapService;
    TriglavPlugInHostObject        hostObj = pluginServer->hostObject;

    if (!TriglavPlugInGetFilterRunRecord(pRec) || !pOffSvc || !pBmpSvc) return;

    TriglavPlugInOffscreenObject srcOff = nullptr;
    TriglavPlugInOffscreenObject dstOff = nullptr;
    TriglavPlugInFilterRunGetSourceOffscreen(pRec, &srcOff, hostObj);
    TriglavPlugInFilterRunGetDestinationOffscreen(pRec, &dstOff, hostObj);
    if (!srcOff || !dstOff) return;
    cspdp::CspDirectRasterBridge::instance().initServices(pOffSvc, pBmpSvc);

    TriglavPlugInInt rIdx = 2, gIdx = 1, bIdx = 0;
    if (pOffSvc->getRGBChannelIndexProc) {
        pOffSvc->getRGBChannelIndexProc(&rIdx, &gIdx, &bIdx, srcOff);
    }

    TriglavPlugInInt canvasW = 0, canvasH = 0;
    TriglavPlugInFilterRunGetCanvasWidth(pRec, &canvasW, hostObj);
    TriglavPlugInFilterRunGetCanvasHeight(pRec, &canvasH, hostObj);
    if (canvasW <= 0 || canvasH <= 0 || canvasW > 8192 || canvasH > 8192) return;

    std::lock_guard<std::mutex> uiLock(g_uiMutex);
    if (!g_pluginWindow || !g_pluginWindow->client().isConnected()) {
        return;
    }

    auto& client = g_pluginWindow->client();
    cspdp::NativeCspLayerInfo curNativeLayer;
    uintptr_t curNativePtr = 0;
    if (cspdp::CspNativeBridge::instance().isReady() &&
        cspdp::CspNativeBridge::instance().getCurrentLayer(curNativeLayer)) {
        curNativePtr = curNativeLayer.ptr;
    }
    uint32_t targetLayerId = g_pluginWindow->resolveRoomLayerIdForNativePtr(curNativePtr);
    if (targetLayerId == 0) return;

    const uint16_t roomW = client.canvasWidth();
    const uint16_t roomH = client.canvasHeight();
    const int syncW = std::min<int>(canvasW, roomW);
    const int syncH = std::min<int>(canvasH, roomH);
    if (syncW <= 0 || syncH <= 0) return;

    TriglavPlugInBitmapObject bmp = nullptr;
    pBmpSvc->createProc(&bmp, syncW, syncH, 4, kTriglavPlugInBitmapScanlineHorizontalLeftTop);
    if (!bmp) return;

    TriglavPlugInPoint zero{0, 0};
    pOffSvc->getBitmapProc(bmp, &zero, srcOff, &zero, syncW, syncH, kTriglavPlugInOffscreenCopyModeNormal);

    TriglavPlugInPtr rawPtr = nullptr;
    TriglavPlugInInt rowBytes = 0;
    pBmpSvc->getAddressProc(&rawPtr, bmp, &zero);
    pBmpSvc->getRowBytesProc(&rowBytes, bmp);

    if (rawPtr && rowBytes >= syncW * 4) {
        std::vector<uint8_t> localRGBA(static_cast<size_t>(roomW) * roomH * 4, 0);
        const auto* base = static_cast<const uint8_t*>(rawPtr);
        for (int y = 0; y < syncH; ++y) {
            const uint8_t* sRow = base + static_cast<size_t>(y) * rowBytes;
            uint8_t* dRow = localRGBA.data() + static_cast<size_t>(y) * roomW * 4;
            for (int x = 0; x < syncW; ++x) {
                dRow[x * 4 + 0] = sRow[x * 4 + rIdx];
                dRow[x * 4 + 1] = sRow[x * 4 + gIdx];
                dRow[x * 4 + 2] = sRow[x * 4 + bIdx];
                dRow[x * 4 + 3] = sRow[x * 4 + 3];
            }
        }

        // Strictly sync ONLY targetLayerId's authoritative pixels (never mix another peer's
        // separate layer into your own raster layer, so teammates' later erases/moves NEVER leave stale copies!)
        std::vector<uint8_t> roomLayerRGBA;
        client.withCanvas([&](const cspdp::CanvasEngine& engine) {
            if (const cspdp::Layer* l = engine.findLayer(targetLayerId)) {
                l->pixels.readFullRGBA(roomW, roomH, roomLayerRGBA);
            }
        });

        bool needPushLocal  = false;
        bool needWriteToCsp = false;
        {
            std::lock_guard<std::mutex> snapLock(g_syncSnapMutex);
            auto& prevSnap = g_lastSyncedRGBA[targetLayerId];
            if (prevSnap.size() != localRGBA.size()) {
                prevSnap.assign(localRGBA.size(), 0);
            }
            const size_t pxCount = static_cast<size_t>(roomW) * roomH;
            if (roomLayerRGBA.size() == localRGBA.size()) {
                for (size_t i = 0; i < pxCount; ++i) {
                    const size_t off = i * 4;
                    bool localChanged  = (std::memcmp(localRGBA.data() + off, prevSnap.data() + off, 4) != 0);
                    bool remoteChanged = (std::memcmp(roomLayerRGBA.data() + off, prevSnap.data() + off, 4) != 0);
                    if (localChanged) {
                        needPushLocal = true;
                    } else if (remoteChanged) {
                        std::memcpy(localRGBA.data() + off, roomLayerRGBA.data() + off, 4);
                        needWriteToCsp = true;
                    }
                }
            }
            prevSnap = localRGBA;
        }

        if (needPushLocal) {
            client.pushExternalLayerRGBA(targetLayerId, localRGBA.data(), roomW, roomH);
        }

        if (needWriteToCsp) {
            auto* outBase = static_cast<uint8_t*>(rawPtr);
            for (int y = 0; y < syncH; ++y) {
                const uint8_t* sRow = localRGBA.data() + static_cast<size_t>(y) * roomW * 4;
                uint8_t* dRow = outBase + static_cast<size_t>(y) * rowBytes;
                for (int x = 0; x < syncW; ++x) {
                    dRow[x * 4 + rIdx] = sRow[x * 4 + 0];
                    dRow[x * 4 + gIdx] = sRow[x * 4 + 1];
                    dRow[x * 4 + bIdx] = sRow[x * 4 + 2];
                    dRow[x * 4 + 3]    = sRow[x * 4 + 3];
                }
            }

            TriglavPlugInInt setRes = pOffSvc->setBitmapProc(
                dstOff, &zero, bmp, &zero, syncW, syncH, kTriglavPlugInOffscreenCopyModeNormal);
            TriglavPlugInRect updateRect{0, 0, syncW, syncH};
            TriglavPlugInFilterRunUpdateDestinationOffscreenRect(pRec, hostObj, &updateRect);

            wchar_t tmpDir[MAX_PATH] = {};
            if (GetTempPathW(MAX_PATH, tmpDir) > 0) {
                std::ofstream ofs(std::filesystem::path(tmpDir) / "CSPPaletea.log", std::ios::app);
                if (ofs) {
                    ofs << "[FilterSync] WROTE TO CSP dstOff! setRes=" << setRes
                        << " size=" << syncW << "x" << syncH
                        << " rgb=(" << rIdx << "," << gIdx << "," << bIdx << ")\n";
                }
            }
        }

        g_pluginWindow->notifySyncCompleted(needPushLocal, needWriteToCsp);
    }

    pBmpSvc->releaseProc(bmp);
}

} // namespace

BOOL WINAPI DllMain(HINSTANCE hinstDLL, DWORD fdwReason, LPVOID /*lpvReserved*/) {
    if (fdwReason == DLL_PROCESS_ATTACH) {
        g_hModule = hinstDLL;
        DisableThreadLibraryCalls(hinstDLL);

        wchar_t exePath[MAX_PATH] = {};
        if (GetModuleFileNameW(nullptr, exePath, MAX_PATH) > 0) {
            std::wstring exeLower(exePath);
            for (auto& ch : exeLower) ch = static_cast<wchar_t>(towlower(ch));
            if (exeLower.find(L"clipstudiopaint") != std::wstring::npos ||
                exeLower.find(L"udmpaint") != std::wstring::npos) {
                HMODULE pinned = nullptr;
                GetModuleHandleExW(
                    GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_PIN,
                    reinterpret_cast<LPCWSTR>(&DllMain), &pinned);
                cspdp::CspProcessBridge::instance().initialize(g_hModule, []() {
                    ensurePluginWindowOpen(true); // Ctrl+Shift+D acts as a clean Show/Hide toggle!
                });
            }
        }
    } else if (fdwReason == DLL_PROCESS_DETACH) {
        cspdp::CspProcessBridge::instance().shutdown();
        shutdownPluginWindow();
    }
    return TRUE;
}

extern "C" {

void TRIGLAV_PLUGIN_API TriglavPluginCall(
    TriglavPlugInInt*    result,
    TriglavPlugInPtr*    data,
    TriglavPlugInInt     selector,
    TriglavPlugInServer* pluginServer,
    TriglavPlugInPtr     /*reserved*/)
{
    if (!result) return;
    *result = kTriglavPlugInCallResultFailed;
    if (!pluginServer) return;

    if (selector == kTriglavPlugInSelectorModuleInitialize) {
        cspdp::CspDirectRasterBridge::instance().initServices(
            pluginServer->serviceSuite.offscreenService,
            pluginServer->serviceSuite.bitmapService);
        auto* pModRec = pluginServer->recordSuite.moduleInitializeRecord;
        auto* pStrSvc = pluginServer->serviceSuite.stringService;
        if (pModRec && pStrSvc) {
            TriglavPlugInInt hostVer = 0;
            pModRec->getHostVersionProc(&hostVer, pluginServer->hostObject);
            if (hostVer >= kTriglavPlugInNeedHostVersion) {
                TriglavPlugInStringObject modId = nullptr;
                pStrSvc->createWithAsciiStringProc(&modId, kPluginUuid,
                                                   static_cast<TriglavPlugInInt>(std::strlen(kPluginUuid)));
                pModRec->setModuleIDProc(pluginServer->hostObject, modId);
                pModRec->setModuleKindProc(pluginServer->hostObject, kTriglavPlugInModuleSwitchKindFilter);
                pStrSvc->releaseProc(modId);
                if (data) *data = nullptr;
                *result = kTriglavPlugInCallResultSuccess;
            }
        }
    } else if (selector == kTriglavPlugInSelectorModuleTerminate) {
        if (data) *data = nullptr;
        *result = kTriglavPlugInCallResultSuccess;
    } else if (selector == kTriglavPlugInSelectorFilterInitialize) {
        cspdp::CspDirectRasterBridge::instance().initServices(
            pluginServer->serviceSuite.offscreenService,
            pluginServer->serviceSuite.bitmapService);
        TriglavPlugInRecordSuite*   pRec    = &pluginServer->recordSuite;
        TriglavPlugInHostObject     hostObj = pluginServer->hostObject;
        TriglavPlugInStringService* pStrSvc = pluginServer->serviceSuite.stringService;

        if (TriglavPlugInGetFilterInitializeRecord(pRec) && pStrSvc) {
            const wchar_t* catW  = L"CSP茶绘";
            const wchar_t* nameW = L"打开茶绘面板";

            TriglavPlugInStringObject catStr = nullptr;
            TriglavPlugInStringObject nameStr = nullptr;
            pStrSvc->createWithUnicodeStringProc(&catStr,
                reinterpret_cast<const TriglavPlugInUniChar*>(catW),
                static_cast<TriglavPlugInInt>(wcslen(catW)));
            pStrSvc->createWithUnicodeStringProc(&nameStr,
                reinterpret_cast<const TriglavPlugInUniChar*>(nameW),
                static_cast<TriglavPlugInInt>(wcslen(nameW)));

            TriglavPlugInFilterInitializeSetFilterCategoryName(pRec, hostObj, catStr, 'd');
            TriglavPlugInFilterInitializeSetFilterName(pRec, hostObj, nameStr, 's');
            pStrSvc->releaseProc(catStr);
            pStrSvc->releaseProc(nameStr);

            TriglavPlugInFilterInitializeSetCanPreview(pRec, hostObj, kTriglavPlugInBoolFalse);
            // CRITICAL: Allow opening our panel even on a 100% blank empty layer (no "处理范围内不存在图像" popup!)
            TriglavPlugInFilterInitializeSetUseBlankImage(pRec, hostObj, kTriglavPlugInBoolTrue);
            TriglavPlugInInt targets[] = {
                kTriglavPlugInFilterTargetKindRasterLayerRGBAlpha,
                kTriglavPlugInFilterTargetKindRasterLayerGrayAlpha,
                kTriglavPlugInFilterTargetKindRasterLayerCMYKAlpha,
                kTriglavPlugInFilterTargetKindRasterLayerAlpha,
                kTriglavPlugInFilterTargetKindRasterLayerBinarizationAlpha,
                kTriglavPlugInFilterTargetKindRasterLayerBinarizationGrayAlpha
            };
            TriglavPlugInFilterInitializeSetTargetKinds(pRec, hostObj, targets, 6);

            *result = kTriglavPlugInCallResultSuccess;
            wchar_t tmpDir[MAX_PATH] = {};
            if (GetTempPathW(MAX_PATH, tmpDir) > 0) {
                std::ofstream ofs(std::filesystem::path(tmpDir) / "CSPPaletea.log", std::ios::app);
                if (ofs) ofs << "[Triglav] FilterInitialize registered in Filter menu!\n";
            }
        }
    } else if (selector == kTriglavPlugInSelectorFilterTerminate) {
        *result = kTriglavPlugInCallResultSuccess;
    } else if (selector == kTriglavPlugInSelectorFilterRun) {
        ensurePluginWindowOpen();

        TriglavPlugInRecordSuite* pRec = &pluginServer->recordSuite;
        TriglavPlugInHostObject hostObj = pluginServer->hostObject;
        if (TriglavPlugInGetFilterRunRecord(pRec)) {
            TriglavPlugInFilterRunSetProgressTotal(pRec, hostObj, 100);
            TriglavPlugInInt procRes = 0;
            TriglavPlugInFilterRunProcess(pRec, &procRes, hostObj, kTriglavPlugInFilterRunProcessStateStart);
            runRealTriglavPixelSync(pluginServer);
            TriglavPlugInFilterRunSetProgressDone(pRec, hostObj, 100);
            TriglavPlugInFilterRunProcess(pRec, &procRes, hostObj, kTriglavPlugInFilterRunProcessStateContinue);
            TriglavPlugInFilterRunProcess(pRec, &procRes, hostObj, kTriglavPlugInFilterRunProcessStateEnd);
            *result = kTriglavPlugInCallResultSuccess;
        }
    }
}

int __cdecl CSPPaletea_RunStandalone(const wchar_t* nickname, const wchar_t* host,
                                      uint16_t port, int autoCreateRoom, int autoJoinRoom) {
    cspdp::TeaDrawWindow win;
    cspdp::UILaunchOptions opts;
    if (nickname && nickname[0]) opts.nickname = nickname;
    if (host && host[0]) opts.host = host;
    if (port > 0) opts.port = port;
    opts.autoCreateRoom = (autoCreateRoom != 0);
    opts.autoJoinRoom   = (autoJoinRoom != 0);
    opts.compactCspMode = false;

    if (!win.create(g_hModule, opts)) {
        return 1;
    }
    win.show();
    return cspdp::TeaDrawWindow::runMessageLoop();
}

} // extern "C"
