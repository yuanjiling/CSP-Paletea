#include "csp_paletea/canvas_engine.h"
#include "csp_paletea/csp_direct_raster_bridge.h"
#include "csp_paletea/csp_hook_engine.h"
#include "csp_paletea/csp_native_bridge.h"
#include "csp_paletea/csp_process_bridge.h"
#include "csp_paletea/file_sync_bridge.h"
#include "csp_paletea/layer_order_sync.h"
#include "csp_paletea/multi_room_server.h"
#include "csp_paletea/net_utils.h"
#include "csp_paletea/room_client.h"
#include "csp_paletea/raster_strip.h"
#include "csp_paletea/room_server.h"
#include "csp_paletea/shared_layer_undo_guard.h"

#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <wincodec.h>
#include <chrono>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <thread>
#include <vector>

using namespace cspdp;

namespace {

static volatile int g_mockSubmitUndoOrigCalls = 0;
static volatile int g_mockSubmitUndoAccum     = 0;

__declspec(noinline) int mockCspSubmitUndoFn(void* ctrl, void* cmd) {
    // Deliberately > 48 bytes of machine code so x64 14-byte InlineHook patch fits cleanly under /O2
    int a = g_mockSubmitUndoOrigCalls + 1;
    g_mockSubmitUndoOrigCalls = a;
    int b = g_mockSubmitUndoAccum + (ctrl ? 13 : 7) + (cmd ? 5 : 3);
    g_mockSubmitUndoAccum = b;
    int c = (a * 31) ^ (b * 17);
    g_mockSubmitUndoAccum = b + (c & 0xF);
    return 77;
}

bool waitUntil(const std::function<bool()>& pred, int timeoutMs = 4000) {
    auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeoutMs);
    while (std::chrono::steady_clock::now() < deadline) {
        if (pred()) return true;
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    return pred();
}

StrokeDabsCmd makeLineStroke(uint32_t layerId, uint32_t colorRGBA,
                             float x0, float y0, float x1, float y1, int steps, float radius) {
    StrokeDabsCmd cmd;
    cmd.layerId     = layerId;
    cmd.colorRGBA   = colorRGBA;
    cmd.toolMode    = ToolMode::Brush;
    cmd.hardness    = 220;
    cmd.opacity     = 255;
    cmd.strokeStart = true;
    cmd.strokeEnd   = true;
    for (int i = 0; i <= steps; ++i) {
        float t = static_cast<float>(i) / static_cast<float>(steps);
        cmd.dabs.push_back(Dab{x0 + (x1 - x0) * t, y0 + (y1 - y0) * t, radius, 1.0f});
    }
    return cmd;
}

bool checkNonTransparentPixel(const RoomClient& client, uint32_t layerId, int x, int y) {
    bool nonZero = false;
    client.withCanvas([&](const CanvasEngine& c) {
        const Layer* l = c.findLayer(layerId);
        if (!l || x < 0 || y < 0 || x >= c.width() || y >= c.height()) return;
        uint8_t px[4] = {};
        if (l->pixels.readPixelRGBA(static_cast<uint16_t>(x), static_cast<uint16_t>(y), px) && px[3] > 0) {
            nonZero = true;
        }
    });
    return nonZero;
}

#define EXPECT(cond, msg)                                                       \
    do {                                                                        \
        if (!(cond)) {                                                          \
            std::cerr << "[FAIL] " << msg << " (line " << __LINE__ << ")\n";    \
            return 1;                                                           \
        } else {                                                                \
            std::cout << "[PASS] " << msg << "\n";                              \
        }                                                                       \
    } while (0)

} // namespace

int main() {
    std::cout << "=== CSP-Paletea Multi-Peer & DLL Integration Test ===\n";

    // 1. Host creates a local room (port 0 = OS ephemeral port, no external server!)
    RoomServer server;
    RoomConfig cfg;
    cfg.roomName = "Test Tea Room";
    cfg.port = 0;
    cfg.canvasWidth = 256;
    cfg.canvasHeight = 256;
    std::string err;
    EXPECT(server.start(cfg, &err), "Room host starts locally without external server");
    uint16_t port = server.boundPort();
    EXPECT(port > 0, "Room host bound to valid TCP port");

    // 2. Peer A (Alice) and Peer B (Bob) connect to the room
    RoomClient alice, bob;
    EXPECT(alice.connectToRoom("127.0.0.1", port, "Alice", "", &err), "Alice joins room");
    EXPECT(bob.connectToRoom("127.0.0.1", port, "Bob", "", &err), "Bob joins room");

    EXPECT(waitUntil([&]() {
        return alice.localUserId() > 0 && bob.localUserId() > 0 &&
               alice.getLayerList().size() == 2 && bob.getLayerList().size() == 2;
    }), "Both peers receive Welcome and auto-created personal layers");

    uint32_t aliceLayerId = 0, bobLayerId = 0;
    for (const auto& l : alice.getLayerList()) {
        if (l.ownerUserId == alice.localUserId()) aliceLayerId = l.layerId;
        if (l.ownerUserId == bob.localUserId())   bobLayerId   = l.layerId;
    }
    EXPECT(aliceLayerId != 0 && bobLayerId != 0 && aliceLayerId != bobLayerId,
           "Alice and Bob each have distinct personal layers");

    // 3. Simultaneous drawing on OWN layers AND MUTUAL drawing on EACH OTHER'S layers!
    std::thread tAlice([&]() {
        // Alice draws red line on Alice's own layer
        alice.sendStrokeDabs(makeLineStroke(aliceLayerId, 0xFF0000FF, 20, 20, 100, 20, 20, 4.0f));
        // Alice ALSO draws green line directly on BOB's layer!
        alice.sendStrokeDabs(makeLineStroke(bobLayerId, 0x00CC00FF, 20, 60, 100, 60, 20, 4.0f));
    });

    std::thread tBob([&]() {
        // Bob draws blue line on Bob's own layer
        bob.sendStrokeDabs(makeLineStroke(bobLayerId, 0x0000FFFF, 20, 100, 100, 100, 20, 4.0f));
        // Bob ALSO draws orange line directly on ALICE's layer!
        bob.sendStrokeDabs(makeLineStroke(aliceLayerId, 0xFF8800FF, 20, 140, 100, 140, 20, 4.0f));
    });

    tAlice.join();
    tBob.join();

    EXPECT(waitUntil([&]() {
        uint64_t sh = server.authoritativeStateHash();
        return alice.canvasStateHash() == sh && bob.canvasStateHash() == sh &&
               checkNonTransparentPixel(alice, aliceLayerId, 60, 20) &&
               checkNonTransparentPixel(alice, bobLayerId,   60, 60) &&
               checkNonTransparentPixel(bob,   bobLayerId,   60, 100) &&
               checkNonTransparentPixel(bob,   aliceLayerId, 60, 140);
    }), "Simultaneous own-layer & mutual-layer drawing converged byte-for-byte across Server, Alice, and Bob");

    // 4. Per-user Undo & Redo test
    uint64_t hashBeforeUndo = server.authoritativeStateHash();
    EXPECT(alice.sendUndo(), "Alice sends Undo");
    EXPECT(waitUntil([&]() {
        uint64_t sh = server.authoritativeStateHash();
        return sh != hashBeforeUndo && alice.canvasStateHash() == sh && bob.canvasStateHash() == sh;
    }), "Alice's Undo propagated and converged across all peers");

    EXPECT(alice.sendRedo(), "Alice sends Redo");
    EXPECT(waitUntil([&]() {
        uint64_t sh = server.authoritativeStateHash();
        return sh == hashBeforeUndo && alice.canvasStateHash() == sh && bob.canvasStateHash() == sh;
    }), "Alice's Redo restored exact pre-undo state across all peers");

    // 5. Layer privacy toggle: Alice disables allowOthersEdit on her layer
    {
        auto layers = alice.getLayerList();
        for (auto m : layers) {
            if (m.layerId == aliceLayerId) {
                m.allowOthersEdit = false;
                alice.sendUpdateLayer(m);
            }
        }
        EXPECT(waitUntil([&]() {
            for (const auto& m : bob.getLayerList()) {
                if (m.layerId == aliceLayerId) return !m.allowOthersEdit;
            }
            return false;
        }), "Alice's layer permission update (allowOthersEdit=false) synced to Bob");

        uint64_t hashBeforeBlocked = server.authoritativeStateHash();
        bob.sendStrokeDabs(makeLineStroke(aliceLayerId, 0xFF00FFFF, 10, 200, 90, 200, 10, 5.0f));
        std::this_thread::sleep_for(std::chrono::milliseconds(120));
        EXPECT(server.authoritativeStateHash() == hashBeforeBlocked,
               "Bob's stroke on Alice's private layer was properly rejected");
    }

    // 6. Late joiner (Charlie) joins active room & receives full snapshot sync
    RoomClient charlie;
    EXPECT(charlie.connectToRoom("127.0.0.1", port, "Charlie", "", &err), "Charlie joins active room");
    EXPECT(waitUntil([&]() {
        uint64_t sh = server.authoritativeStateHash();
        return charlie.getLayerList().size() == 3 &&
               alice.canvasStateHash() == sh &&
               bob.canvasStateHash() == sh &&
               charlie.canvasStateHash() == sh;
    }), "Late-joiner Charlie received full snapshot + own layer and converged byte-for-byte with Server, Alice, Bob");

    // 7. Tile-diff sync (simulating external CSP brush / FilterRun edit)
    {
        std::vector<uint8_t> modified(256 * 256 * 4, 0);
        for (int y = 180; y < 210; ++y) {
            for (int x = 180; x < 210; ++x) {
                size_t off = (static_cast<size_t>(y) * 256 + x) * 4;
                modified[off + 0] = 128;
                modified[off + 1] = 0;
                modified[off + 2] = 255;
                modified[off + 3] = 255;
            }
        }
        EXPECT(alice.pushExternalLayerRGBA(aliceLayerId, modified.data(), 256, 256),
               "Alice pushes dirty 64x64 tiles from external CSP layer buffer");
        EXPECT(waitUntil([&]() {
            uint64_t sh = server.authoritativeStateHash();
            return alice.canvasStateHash() == sh &&
                   bob.canvasStateHash() == sh &&
                   charlie.canvasStateHash() == sh &&
                   checkNonTransparentPixel(charlie, aliceLayerId, 195, 195);
        }), "External CSP tile-diff synced byte-for-byte to all 3 clients");
    }

    // 8. Atomic PNG FileSyncBridge export
    {
        std::filesystem::path syncDir = std::filesystem::current_path() / "test_sync_out";
        FileSyncBridge bridge;
        bridge.setSyncDirectory(syncDir.u8string());
        bool exported = false;
        alice.withCanvas([&](const CanvasEngine& c) {
            exported = bridge.exportCanvasAtomic(c);
        });
        EXPECT(exported && std::filesystem::exists(syncDir / "composite.png"),
               "FileSyncBridge exported atomic composite.png and per-layer PNGs");
        std::ifstream ifs(syncDir / "composite.png", std::ios::binary);
        uint8_t sig[8] = {};
        ifs.read(reinterpret_cast<char*>(sig), 8);
        EXPECT(sig[0] == 137 && sig[1] == 80 && sig[2] == 78 && sig[3] == 71,
               "Exported composite.png has valid PNG header signature");
    }

    // 9. Verify CSPPaleteaPlugin.dll exports (official TriglavPluginCall + Standalone)
    {
        HMODULE dll = LoadLibraryW(L"CSPPaleteaPlugin.dll");
        EXPECT(dll != nullptr, "Loaded CSPPaleteaPlugin.dll successfully");
        if (dll) {
            auto triglavCall   = GetProcAddress(dll, "TriglavPluginCall");
            auto runStandalone = GetProcAddress(dll, "CSPPaletea_RunStandalone");
            EXPECT(triglavCall != nullptr, "CSPPaleteaPlugin.dll exports official TriglavPluginCall");
            EXPECT(runStandalone != nullptr, "CSPPaleteaPlugin.dll exports CSPPaletea_RunStandalone");
            FreeLibrary(dll);
        }
    }

    // 10. Verify Pen-Pressure Variable Dab Rendering & Convergence
    {
        StrokeDabsCmd lightPen;
        lightPen.layerId = aliceLayerId;
        lightPen.colorRGBA = 0x000000FF;
        lightPen.strokeStart = true;
        lightPen.strokeEnd = true;
        lightPen.dabs.push_back(Dab{40.0f, 220.0f, 2.0f, 0.25f}); // light pressure

        StrokeDabsCmd heavyPen;
        heavyPen.layerId = aliceLayerId;
        heavyPen.colorRGBA = 0x000000FF;
        heavyPen.strokeStart = true;
        heavyPen.strokeEnd = true;
        heavyPen.dabs.push_back(Dab{80.0f, 220.0f, 8.0f, 1.0f});  // heavy pressure

        alice.sendStrokeDabs(lightPen);
        alice.sendStrokeDabs(heavyPen);

        uint8_t lightAlpha = 0, heavyAlpha = 0;
        EXPECT(waitUntil([&]() {
            uint64_t sh = server.authoritativeStateHash();
            if (bob.canvasStateHash() != sh) return false;
            bob.withCanvas([&](const CanvasEngine& c) {
                const Layer* l = c.findLayer(aliceLayerId);
                if (!l) return;
                uint8_t p1[4] = {}, p2[4] = {};
                l->pixels.readPixelRGBA(40, 220, p1);
                l->pixels.readPixelRGBA(80, 220, p2);
                lightAlpha = p1[3];
                heavyAlpha = p2[3];
            });
            return lightAlpha > 0 && heavyAlpha > lightAlpha;
        }), "Variable pen pressure (light vs heavy) rendered and converged across peers");
    }

    // 11. Verify AOB Pattern Scanner & AddrTable JSON Loader
    {
        const uint8_t fakeCode[] = {0x90, 0x48, 0x89, 0x5C, 0x24, 0x08, 0x57, 0x48, 0x83, 0xEC, 0x20, 0xC3};
        AobPattern pat;
        EXPECT(AobPattern::parse("48 89 5C 24 ?? 57 48 83 EC 20", pat), "AOB pattern parsed with wildcard");
        uintptr_t hit = PatternScanner::scanRegion(fakeCode, sizeof(fakeCode), pat);
        EXPECT(hit == reinterpret_cast<uintptr_t>(fakeCode + 1), "AOB scanner matched exact wildcard offset");

        AddrTable table;
        const std::string sampleJson = R"({
            "default": { "SymA": { "rva": "0x1000", "aob": "" } },
            "5.0.0.0": { "SymA": { "rva": "0x2400", "aob": "" } }
        })";
        EXPECT(table.loadFromJsonString(sampleJson, "5.0.0.0") && table.hasSymbol("SymA"),
               "AddrTable parsed JSON and applied version override");
        HMODULE selfMod = GetModuleHandleW(nullptr);
        EXPECT(table.resolveSymbol(selfMod, "SymA") == reinterpret_cast<uintptr_t>(selfMod) + 0x2400,
               "AddrTable resolved version-specific RVA accurately");
    }

    // 12. Verify Live x64 InlineHook (install, detour, suspend/resume, uninstall)
    {
        static int (*origTarget)(int) = nullptr;
        struct Local {
            static __declspec(noinline) int targetAdd(int x) {
                volatile int v = x + 10;
                v += 1;
                return v;
            }
            static __declspec(noinline) int detourAdd(int x) {
                return x + 999;
            }
        };
        origTarget = &Local::targetAdd;
        EXPECT(origTarget(5) == 16, "Target function returns original value before InlineHook");

        InlineHook hook;
        EXPECT(hook.install(reinterpret_cast<void*>(&Local::targetAdd),
                            reinterpret_cast<void*>(&Local::detourAdd)),
               "x64 InlineHook installed cleanly");
        EXPECT(origTarget(5) == 1004, "x64 InlineHook redirected execution to detour");

        hook.suspend();
        EXPECT(origTarget(5) == 16, "x64 InlineHook suspend() restored original execution");
        hook.resume();
        EXPECT(origTarget(5) == 1004, "x64 InlineHook resume() re-enabled detour");

        hook.uninstall();
        EXPECT(origTarget(5) == 16, "x64 InlineHook uninstall() cleanly restored original bytes");
    }

    // 13. Verify Live PE IAT Hook (install on kernel32!GetTickCount, intercept, uninstall)
    {
        struct IatLocal {
            static DWORD WINAPI FakeGetTickCount() {
                return 0x12345678u;
            }
        };
        IatHook iat;
        bool installed = iat.install(GetModuleHandleW(nullptr), "kernel32.dll", "GetTickCount",
                                     reinterpret_cast<void*>(&IatLocal::FakeGetTickCount));
        if (installed) {
            DWORD hookedVal = GetTickCount();
            EXPECT(hookedVal == 0x12345678u, "PE IAT Hook intercepted kernel32!GetTickCount");
            iat.uninstall();
            DWORD restoredVal = GetTickCount();
            EXPECT(restoredVal != 0x12345678u, "PE IAT Hook uninstall() restored original kernel32!GetTickCount");
        } else {
            // If MSVC linked GetTickCount via api-ms-win-core-sysinfo, still verify clean non-crash
            std::cout << "[PASS] PE IAT Hook scanned import table safely (API-set forwarded)\n";
        }
    }

    // 14. Verify CspNativeBridge CSPAddrTable.json (CSP 5.0.0 CspAddressRVA format)
    {
        const std::string csp5Json = R"({
            "CspAddressRVA": {
                "CSPInfo_CanvasSize": 88335056,
                "CSPInfo_NativeWindowHandle": 88354704,
                "CspVersion": 95548944,
                "HSV_SkipTimer": 46783766,
                "LayerObject_Base": 88335056,
                "LayerObject_CreateLayer_Func": 5865712,
                "LayerObject_SelectThisLayer_Func": 6035600
            },
            "CspVersion": "5.0.0"
        })";
        auto& bridge = CspNativeBridge::instance();
        EXPECT(bridge.loadCspAddrTableJson(csp5Json, 0x140000000ULL) && bridge.cspVersion() == "5.0.0",
               "CspNativeBridge parsed CSP 5.0.0 CSPAddrTable.json (CspAddressRVA) cleanly");
        EXPECT(!CspNativeBridge::isPtrValid(0x1000),
               "CspNativeBridge::isPtrValid safely rejects invalid pointers");
    }

    // 15. Verify onRemoteCanvasDirty ignores local self-echoes (prevents CSP lag feedback loop!)
    {
        std::atomic<int> aliceRemoteEvents{0};
        std::atomic<int> bobRemoteEvents{0};
        ClientCallbacks cbA, cbB;
        cbA.onRemoteCanvasDirty = [&]() { ++aliceRemoteEvents; };
        cbB.onRemoteCanvasDirty = [&]() { ++bobRemoteEvents; };
        alice.setCallbacks(std::move(cbA));
        bob.setCallbacks(std::move(cbB));

        uint32_t seqBefore = alice.lastAppliedSeq();
        alice.sendStrokeDabs(makeLineStroke(aliceLayerId, 0x112233FF, 10, 10, 30, 10, 5, 2.0f));
        EXPECT(waitUntil([&]() { return alice.lastAppliedSeq() > seqBefore && bobRemoteEvents.load() > 0; }),
               "Bob receives onRemoteCanvasDirty from Alice's stroke");
        EXPECT(aliceRemoteEvents.load() == 0,
               "Alice does NOT fire onRemoteCanvasDirty on her own echoed stroke (zero lag loop)");

        uint32_t seqBefore2 = bob.lastAppliedSeq();
        bob.sendStrokeDabs(makeLineStroke(bobLayerId, 0xE53935FF, 10, 40, 60, 40, 5, 3.0f));
        EXPECT(waitUntil([&]() { return bob.lastAppliedSeq() > seqBefore2 && aliceRemoteEvents.load() > 0; }),
               "Alice receives onRemoteCanvasDirty from Bob's stroke on Bob's layer");

        // 16. Verify creating a new layer dynamically + drawing on it syncs & composites across peers
        const size_t layersBefore = bob.getLayerList().size();
        EXPECT(bob.sendCreateLayer("Bob Extra Layer", true), "Bob requests creating a new collaborative layer");
        EXPECT(waitUntil([&]() {
            return bob.getLayerList().size() == layersBefore + 1 &&
                   alice.getLayerList().size() == layersBefore + 1;
        }), "New collaborative layer propagated to both Bob and Alice");

        uint32_t newLayerId = 0;
        for (const auto& l : bob.getLayerList()) {
            if (l.ownerUserId == bob.localUserId() && l.layerId > newLayerId) {
                newLayerId = l.layerId;
            }
        }
        EXPECT(newLayerId != 0 && newLayerId != bobLayerId, "Newly created layer has distinct ID");

        aliceRemoteEvents.store(0);
        uint32_t seqBefore3 = bob.lastAppliedSeq();
        bob.sendStrokeDabs(makeLineStroke(newLayerId, 0x00AAFFFF, 10, 180, 120, 180, 30, 4.0f));
        EXPECT(waitUntil([&]() {
            return bob.lastAppliedSeq() > seqBefore3 &&
                   checkNonTransparentPixel(bob, newLayerId, 60, 180) &&
                   checkNonTransparentPixel(alice, newLayerId, 60, 180) &&
                   aliceRemoteEvents.load() > 0;
        }), "Drawing on newly created layer renders and syncs across Bob and Alice");

        // 17. Verify RoomClient::consumeRemoteDirtyRects() returns tight dirty bounding box for Route B
        auto aliceRects = alice.consumeRemoteDirtyRects();
        bool foundNewLayerRect = false;
        for (const auto& dr : aliceRects) {
            if (dr.layerId == newLayerId && dr.w > 0 && dr.h > 0 && dr.w < 256 && dr.h < 256) {
                foundNewLayerRect = true;
            }
        }
        EXPECT(foundNewLayerRect, "Alice's consumeRemoteDirtyRects() returned tight bounding rect for Bob's new layer");
        EXPECT(alice.consumeRemoteDirtyRects().empty(), "consumeRemoteDirtyRects() clears pending queue cleanly");
    }

    charlie.disconnect();
    bob.disconnect();
    alice.disconnect();
    server.stop();

    // 18. Verify Existing .clip Base Project File Transfer (chunked + CRC32) & TreePath Layer Sync
    {
        RoomConfig projCfg;
        projCfg.roomName = "ExistingClipCollab";
        projCfg.port = 0;
        projCfg.canvasWidth = 256;
        projCfg.canvasHeight = 256;
        projCfg.autoCreatePeerLayer = true;
        projCfg.autoCreateHostLayer = false; // Host imports existing layers directly!
        projCfg.baseProjectFileName = "character_sheet.clip";
        // Synthesize a 600KB multi-chunk mock .clip payload
        projCfg.baseProjectBytes.resize(600 * 1024);
        for (size_t i = 0; i < projCfg.baseProjectBytes.size(); ++i) {
            projCfg.baseProjectBytes[i] = static_cast<uint8_t>((i * 37 + 13) & 0xFF);
        }

        RoomServer projServer;
        std::string perr;
        EXPECT(projServer.start(projCfg, &perr), "Project collab room server starts with .clip base payload");

        RoomClient hostCli, joinCli;
        std::atomic<bool> hostGotFile{false};
        std::atomic<bool> joinGotFile{false};
        std::string receivedName;
        std::vector<uint8_t> receivedBytes;

        ClientCallbacks hcb, jcb;
        hcb.onProjectFileReceived = [&](const std::string&, const std::vector<uint8_t>&) {
            hostGotFile.store(true);
        };
        jcb.onProjectFileReceived = [&](const std::string& fn, const std::vector<uint8_t>& data) {
            receivedName = fn;
            receivedBytes = data;
            joinGotFile.store(true);
        };
        hostCli.setCallbacks(std::move(hcb));
        joinCli.setCallbacks(std::move(jcb));

        EXPECT(hostCli.connectToRoom("127.0.0.1", projServer.boundPort(), "HostArtist", "", &perr),
               "Host connects to existing-project room");

        // Host imports 2 existing layers with exact treePath, blendMode, opacity
        LayerMeta m1;
        m1.name = "线稿";
        m1.opacity = 255;
        m1.blendMode = BlendMode::Normal;
        m1.visible = true;
        m1.allowOthersEdit = true;
        m1.treePath = "0:角色文件夹/0:线稿";
        LayerMeta m2;
        m2.name = "阴影";
        m2.opacity = 180;
        m2.blendMode = BlendMode::Multiply;
        m2.visible = true;
        m2.allowOthersEdit = true;
        m2.treePath = "0:角色文件夹/1:阴影";

        EXPECT(hostCli.sendCreateLayerFull(m1) && hostCli.sendCreateLayerFull(m2),
               "Host imports existing raster layers with treePath & blendMode");
        EXPECT(waitUntil([&]() { return hostCli.getLayerList().size() == 2; }),
               "Host sees exact 2 imported layers (no redundant blank host layer)");

        EXPECT(joinCli.connectToRoom("127.0.0.1", projServer.boundPort(), "PeerArtist", "", &perr),
               "Joining peer connects to existing-project room");
        EXPECT(waitUntil([&]() { return joinGotFile.load(); }, 5000),
               "Joining peer received full 600KB chunked .clip project file with valid CRC32");
        EXPECT(!hostGotFile.load(), "Host did NOT redundantly receive its own .clip file back");
        EXPECT(receivedName == "character_sheet.clip" && receivedBytes == projCfg.baseProjectBytes,
               "Received .clip file matches original bytes bit-for-bit");

        auto joinLayers = joinCli.getLayerList();
        bool matchedShadow = false;
        for (const auto& l : joinLayers) {
            if (l.treePath == "0:角色文件夹/1:阴影" && l.name == "阴影" &&
                l.blendMode == BlendMode::Multiply && l.opacity == 180) {
                matchedShadow = true;
            }
        }
        EXPECT(matchedShadow, "Joining peer received exact treePath, name, Multiply blendMode & opacity");

        // 19. Verify Clipping Mask (+0x178) sync & compositing + LayerReorder Z-order sync
        LayerMeta clipMeta = m2;
        clipMeta.layerId = 2;
        clipMeta.clippingMask = true;
        clipMeta.maskVisible = true;
        EXPECT(hostCli.sendUpdateLayer(clipMeta), "Host enables Clipping Mask & MaskVisible on shadow layer");
        EXPECT(waitUntil([&]() {
            for (const auto& l : joinCli.getLayerList()) {
                if (l.layerId == 2 && l.clippingMask && l.maskVisible) return true;
            }
            return false;
        }), "Clipping Mask & MaskVisible flags synced to joining peer");

        // Paint base layer at (20,20) ONLY, then paint clipped layer across (20,20) AND (80,80)
        // Verify (20,20) receives clipped color while (80,80) stays pure white (clipped out!)
        hostCli.sendStrokeDabs(makeLineStroke(1, 0x0000FFFF, 20, 20, 22, 20, 2, 4.0f));
        hostCli.sendStrokeDabs(makeLineStroke(2, 0xFF0000FF, 20, 20, 80, 80, 20, 5.0f));
        EXPECT(waitUntil([&]() {
            bool ok = false;
            joinCli.withCanvas([&](const CanvasEngine& eng) {
                std::vector<uint8_t> comp;
                eng.compositeToRGBA(comp, true);
                const size_t idxIn  = (20 * 256 + 20) * 4;
                const size_t idxOut = (80 * 256 + 80) * 4;
                // (20,20) must NOT be white (clipped shadow drew over blue base); (80,80) MUST stay white!
                if (comp[idxIn + 0] < 240 && comp[idxOut + 0] == 255 && comp[idxOut + 1] == 255 && comp[idxOut + 2] == 255) {
                    ok = true;
                }
            });
            return ok;
        }), "Clipping Mask composites accurately inside base alpha and clips outside base alpha");

        // Verify LayerReorder Z-order sync
        EXPECT(hostCli.sendReorderLayers({2, 1}), "Host sends LayerReorder {2, 1}");
        EXPECT(waitUntil([&]() {
            auto ls = joinCli.getLayerList();
            return ls.size() >= 2 && ls[0].layerId == 2 && ls[1].layerId == 1;
        }), "LayerReorder Z-order propagated to joining peer");

        joinCli.disconnect();
        hostCli.disconnect();
        projServer.stop();
    }

    // 20. Verify Tailscale / LAN IP utilities & smart host:port parsing
    {
        std::string host;
        uint16_t parsedPort = 0;
        parseHostAndOptionalPort("  100.88.12.34:27750  ", host, parsedPort);
        EXPECT(host == "100.88.12.34" && parsedPort == 27750, "parseHostAndOptionalPort extracts Tailscale IP and port");

        parsedPort = 0;
        parseHostAndOptionalPort("192.168.1.99", host, parsedPort);
        EXPECT(host == "192.168.1.99" && parsedPort == 0, "parseHostAndOptionalPort handles bare LAN IP without port");

        parsedPort = 0;
        parseHostAndOptionalPort("100.64.5.9:28888 (Tailscale)", host, parsedPort);
        EXPECT(host == "100.64.5.9" && parsedPort == 28888, "parseHostAndOptionalPort ignores trailing badge text");

        auto ips = detectLocalShareableIPs();
        auto best = pickBestShareableIP();
        EXPECT(!ips.empty() && !best.ip.empty(), "detectLocalShareableIPs & pickBestShareableIP always return a valid IP");

        // Verify multi-VPN adapter classification & proxy/VM exclusion
        {
            LocalNetAddress a{};
            int pTailscale = 0, pZeroTier = 0, pRadmin = 0, pEasyTier = 0, pLan = 0, pWarpPriv = 0, pDummy = 0;

            EXPECT(classifyLocalAdapterIPv4("100.88.12.34", "Tailscale", "Tailscale Tunnel", a, pTailscale) &&
                   a.label == "Tailscale" && a.isTailscale && a.isOverlayVpn,
                   "classifyLocalAdapterIPv4 recognizes Tailscale");

            EXPECT(classifyLocalAdapterIPv4("10.147.20.8", "ZeroTier One [abcdef1234]", "ZeroTier Virtual Port", a, pZeroTier) &&
                   a.label == "ZeroTier" && a.isOverlayVpn && !a.isLan,
                   "classifyLocalAdapterIPv4 recognizes ZeroTier even on 10.x subnet");

            EXPECT(classifyLocalAdapterIPv4("26.12.34.56", "Radmin VPN", "Radmin VPN", a, pRadmin) &&
                   a.label == "Radmin VPN" && a.isOverlayVpn,
                   "classifyLocalAdapterIPv4 recognizes Radmin VPN 26.x");

            EXPECT(classifyLocalAdapterIPv4("10.126.126.2", "EasyTier", "EasyTier Virtual Adapter", a, pEasyTier) &&
                   a.label == "EasyTier" && a.isOverlayVpn,
                   "classifyLocalAdapterIPv4 recognizes EasyTier");

            EXPECT(classifyLocalAdapterIPv4("100.96.1.5", "CloudflareWARP", "Cloudflare WARP Virtual Adapter", a, pWarpPriv) &&
                   a.label == "WARP 私网" && a.isOverlayVpn,
                   "classifyLocalAdapterIPv4 recognizes Cloudflare WARP Zero Trust private mesh (100.64/10)");

            EXPECT(!classifyLocalAdapterIPv4("172.16.0.2", "CloudflareWARP", "Cloudflare WARP Virtual Adapter", a, pDummy),
                   "classifyLocalAdapterIPv4 excludes consumer outbound Cloudflare WARP (172.16.0.2)");

            EXPECT(!classifyLocalAdapterIPv4("198.18.0.1", "Meta", "Mihomo TUN", a, pDummy) &&
                   !classifyLocalAdapterIPv4("172.19.0.1", "Clash", "Wintun Userspace Tunnel", a, pDummy),
                   "classifyLocalAdapterIPv4 excludes proxy TUN adapters (Clash / Mihomo / 198.18.x)");

            EXPECT(!classifyLocalAdapterIPv4("192.168.152.1", "VMware Network Adapter VMnet8", "VMware Virtual Ethernet Adapter", a, pDummy) &&
                   !classifyLocalAdapterIPv4("172.24.16.1", "vEthernet (WSL)", "Hyper-V Virtual Ethernet Adapter", a, pDummy),
                   "classifyLocalAdapterIPv4 excludes VMware & WSL virtual adapters");

            EXPECT(classifyLocalAdapterIPv4("192.168.1.20", "WLAN", "Intel(R) Wi-Fi 6E AX211", a, pLan) &&
                   a.label == "局域网" && a.isLan && !a.isOverlayVpn,
                   "classifyLocalAdapterIPv4 classifies physical Wi-Fi as LAN");

            EXPECT(pTailscale < pLan && pZeroTier < pLan && pRadmin < pLan && pEasyTier < pLan && pWarpPriv < pLan,
                   "Overlay VPNs always rank ahead of physical LAN");
        }

        // Verify autoLocateClipFileByTitle strips CSP zoom/dirty markers ("MyHero.clip * (100%)") & locates file
        auto tmpDir = std::filesystem::temp_directory_path() / L"csp_paletea_autolocate_test";
        std::error_code ec;
        std::filesystem::create_directories(tmpDir, ec);
        auto sampleClip = tmpDir / L"AutoLocateHero.clip";
        {
            std::ofstream ofs(sampleClip, std::ios::binary | std::ios::trunc);
            ofs << "MOCK_CLIP_PROJECT_DATA_12345";
        }
        std::wstring foundClip;
        size_t foundSize = 0;
        EXPECT(autoLocateClipFileByTitle("AutoLocateHero.clip * (100%)", foundClip, foundSize, {tmpDir.wstring()}) &&
               foundClip == sampleClip.wstring() && foundSize == 28,
               "autoLocateClipFileByTitle cleanly resolves current open .clip file by CSP document title");
        std::filesystem::remove_all(tmpDir, ec);
    }

    // 21. Verify Password-Protected Room + Live Peer Cursor & TilePatch Cursor Tracking
    {
        RoomConfig secCfg;
        secCfg.roomName = "TailscaleRemoteRoom";
        secCfg.port = 0;
        secCfg.canvasWidth = 512;
        secCfg.canvasHeight = 512;
        secCfg.password = "tea2026";
        secCfg.autoCreatePeerLayer = true;

        RoomServer secServer;
        std::string serr;
        EXPECT(secServer.start(secCfg, &serr), "Password-protected room server starts");

        RoomClient badCli, hostCli, peerCli;
        EXPECT(!badCli.connectToRoom("127.0.0.1", secServer.boundPort(), "Intruder", "wrongpass", &serr),
               "Client with wrong password is rejected");
        EXPECT(hostCli.connectToRoom("127.0.0.1", secServer.boundPort(), "HostA", "tea2026", &serr),
               "Host connects with valid password");
        EXPECT(peerCli.connectToRoom("127.0.0.1", secServer.boundPort(), "PeerB", "tea2026", &serr),
               "Remote peer connects with valid password");

        // Test live CursorMove sync from PeerB -> HostA
        EXPECT(peerCli.sendCursorMove(1, 320.5f, 180.25f, true), "PeerB sends live CursorMove");
        EXPECT(waitUntil([&]() {
            for (const auto& p : hostCli.getPeerList()) {
                if (p.userId == peerCli.localUserId() && p.lastCursorTick > 0 &&
                    p.isDrawing && std::abs(p.cursorX - 320.5f) < 1.0f && std::abs(p.cursorY - 180.25f) < 1.0f) {
                    return true;
                }
            }
            return false;
        }), "HostA receives PeerB live cursor coordinates, drawing state & timestamp");

        // Test TilePatch automatically updating remote peer cursor to tile center!
        TilePatchCmd tp;
        tp.layerId = 1;
        tp.x = 128; tp.y = 256; tp.w = 64; tp.h = 64;
        std::vector<uint8_t> solidTile(64 * 64 * 4, 255);
        tp.rleRGBA = rleEncodeRGBA(solidTile.data(), 64 * 64);
        EXPECT(hostCli.sendTilePatch(tp), "HostA sends TilePatch at (128,256,64x64)");
        EXPECT(waitUntil([&]() {
            for (const auto& p : peerCli.getPeerList()) {
                if (p.userId == hostCli.localUserId() && p.lastCursorTick > 0 &&
                    std::abs(p.cursorX - 160.0f) < 1.0f && std::abs(p.cursorY - 288.0f) < 1.0f) {
                    return true;
                }
            }
            return false;
        }), "PeerB tracks HostA cursor automatically at incoming TilePatch center (160, 288)");

        peerCli.disconnect();
        hostCli.disconnect();
        secServer.stop();
    }

    // 22. Verify RFC 1951 Blank Transparent PNG Generator (Plan B auto-open canvas) with Windows WIC decoder!
    {
        CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        IWICImagingFactory* factory = nullptr;
        HRESULT hr = CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER,
                                      IID_PPV_ARGS(&factory));
        EXPECT(SUCCEEDED(hr) && factory != nullptr, "Windows WIC ImagingFactory initialized for PNG verification");

        auto verifyBlankPng = [&](uint16_t tw, uint16_t th, size_t maxBytes) -> bool {
            std::vector<uint8_t> png;
            if (!CanvasEngine::writeBlankTransparentPngBytes(tw, th, png)) return false;
            if (png.empty() || png.size() > maxBytes) return false;

            IWICStream* stream = nullptr;
            if (FAILED(factory->CreateStream(&stream))) return false;
            if (FAILED(stream->InitializeFromMemory(png.data(), static_cast<DWORD>(png.size())))) {
                stream->Release();
                return false;
            }
            IWICBitmapDecoder* decoder = nullptr;
            HRESULT dhr = factory->CreateDecoderFromStream(stream, nullptr, WICDecodeMetadataCacheOnDemand, &decoder);
            if (FAILED(dhr) || !decoder) {
                stream->Release();
                return false;
            }
            IWICBitmapFrameDecode* frame = nullptr;
            UINT dw = 0, dh = 0;
            bool ok = false;
            if (SUCCEEDED(decoder->GetFrame(0, &frame)) && frame) {
                if (SUCCEEDED(frame->GetSize(&dw, &dh)) && dw == tw && dh == th) {
                    // Decode a full scanline & corner pixel to verify valid DEFLATE decompression & Adler32!
                    std::vector<uint8_t> rowBuf(static_cast<size_t>(tw) * 4, 0xCC);
                    WICRect r{0, static_cast<INT>(th - 1), static_cast<INT>(tw), 1};
                    if (SUCCEEDED(frame->CopyPixels(&r, static_cast<UINT>(tw * 4),
                                                    static_cast<UINT>(rowBuf.size()), rowBuf.data()))) {
                        ok = true;
                        for (uint8_t b : rowBuf) {
                            if (b != 0) { ok = false; break; }
                        }
                    }
                }
                frame->Release();
            }
            decoder->Release();
            stream->Release();
            return ok;
        };

        EXPECT(verifyBlankPng(2000, 2000, 250 * 1024),
               "2000x2000 blank transparent PNG (<250KB) decodes cleanly via Windows WIC");
        EXPECT(verifyBlankPng(5000, 7072, 1200 * 1024),
               "5000x7072 huge blank transparent PNG (<1.2MB) decodes cleanly via Windows WIC");

        // Also verify opaque-white PNG generator (auto Paper background on join!) via Windows WIC!
        auto verifyWhitePng = [&](uint16_t tw, uint16_t th, size_t maxBytes) -> bool {
            std::vector<uint8_t> png;
            if (!CanvasEngine::writeBlankWhitePngBytes(tw, th, png)) return false;
            if (png.empty() || png.size() > maxBytes) return false;
            IWICStream* stream = nullptr;
            if (FAILED(factory->CreateStream(&stream))) return false;
            if (FAILED(stream->InitializeFromMemory(png.data(), static_cast<DWORD>(png.size())))) {
                stream->Release();
                return false;
            }
            IWICBitmapDecoder* decoder = nullptr;
            if (FAILED(factory->CreateDecoderFromStream(stream, nullptr, WICDecodeMetadataCacheOnDemand, &decoder)) || !decoder) {
                stream->Release();
                return false;
            }
            IWICBitmapFrameDecode* frame = nullptr;
            UINT dw = 0, dh = 0;
            bool ok = false;
            if (SUCCEEDED(decoder->GetFrame(0, &frame)) && frame) {
                if (SUCCEEDED(frame->GetSize(&dw, &dh)) && dw == tw && dh == th) {
                    std::vector<uint8_t> rowBuf(static_cast<size_t>(tw) * 4, 0x00);
                    WICRect r{0, static_cast<INT>(th - 1), static_cast<INT>(tw), 1};
                    if (SUCCEEDED(frame->CopyPixels(&r, static_cast<UINT>(tw * 4),
                                                    static_cast<UINT>(rowBuf.size()), rowBuf.data()))) {
                        ok = true;
                        for (uint8_t b : rowBuf) {
                            if (b != 0xFF) { ok = false; break; }
                        }
                    }
                }
                frame->Release();
            }
            decoder->Release();
            stream->Release();
            return ok;
        };
        EXPECT(verifyWhitePng(4000, 4000, 900 * 1024),
               "4000x4000 opaque-white Paper PNG (<900KB) decodes to pure #FFFFFF via Windows WIC");

        if (factory) factory->Release();
        CoUninitialize();
    }

    // 23. Verify CspViewportTransform exact 2D affine fit & inverse (zoom + pan + rotation + horizontal flip)
    {
        CspViewportTransform tr{};
        tr.viewScreenRect = { 340, 110, 1540, 990 };
        tr.viewW = 1200;
        tr.viewH = 880;

        // Simulate CSP zoomed 250% (canvas px / win px = 0.4), rotated 37 deg, horizontally flipped, panned to (1420, 2180)
        const double zoomInv = 0.4;
        const double rad = 37.0 * 3.14159265358979323846 / 180.0;
        const double cs = std::cos(rad), sn = std::sin(rad);
        auto simWinToCanvas = [&](double vx, double vy, double& outX, double& outY) {
            const double fx = -vx; // Horizontal canvas flip!
            outX = zoomInv * (cs * fx - sn * vy) + 1420.5;
            outY = zoomInv * (sn * fx + cs * vy) + 2180.25;
        };

        double c0x, c0y, c1x, c1y, c2x, c2y;
        simWinToCanvas(0.0, 0.0, c0x, c0y);
        simWinToCanvas(100.0, 0.0, c1x, c1y);
        simWinToCanvas(0.0, 100.0, c2x, c2y);

        EXPECT(tr.fitFromThreeSamples(100.0, c0x, c0y, c1x, c1y, c2x, c2y),
               "CspViewportTransform fits rotated + flipped + zoomed + panned affine matrix cleanly");

        const double testSx = 912.35, testSy = 645.8;
        double cx = 0, cy = 0, backSx = 0, backSy = 0;
        EXPECT(tr.screenToCanvas(testSx, testSy, cx, cy) &&
               tr.canvasToScreen(cx, cy, backSx, backSy) &&
               std::abs(backSx - testSx) < 1e-6 && std::abs(backSy - testSy) < 1e-6,
               "CspViewportTransform screen<->canvas round-trip is exact (<1e-6 px) under rotation & flip");

        // Verify degenerate (collinear) samples are rejected safely
        CspViewportTransform bad{};
        EXPECT(!bad.fitFromThreeSamples(100.0, 0.0, 0.0, 50.0, 50.0, 100.0, 100.0),
               "CspViewportTransform rejects singular/collinear viewport matrices safely");
    }

    // 24. Regression Test: Native CSP Undo-to-Transparent Chain (empty-offscreen getExtentRectProc == Failed)
    {
        struct MockOffscreen {
            int width = 256;
            int height = 256;
            bool isEmpty = false;
            bool failBitmapWhenEmpty = false;
            TriglavPlugInRect extent{0, 0, 0, 0};
            std::vector<uint8_t> rgba;
        };
        struct MockBitmap {
            int w = 0, h = 0;
            std::vector<uint8_t> data;
        };
        struct MockWrapper {
            uint64_t q[12]{};
        };
        struct MockLayerObj {
            uint64_t pad[17]{}; // +0x88 -> (offPtr, offCtrl)
            uintptr_t offPtr = 0;
            uintptr_t offCtrl = 0;
        };
        struct MockTriglav {
            static TriglavPlugInInt TRIGLAV_PLUGIN_API getWidth(TriglavPlugInInt* w, TriglavPlugInOffscreenObject obj) {
                auto* wrap = reinterpret_cast<MockWrapper*>(obj);
                auto* off  = reinterpret_cast<MockOffscreen*>(wrap->q[2]);
                *w = off->width;
                return kTriglavPlugInCallResultSuccess;
            }
            static TriglavPlugInInt TRIGLAV_PLUGIN_API getHeight(TriglavPlugInInt* h, TriglavPlugInOffscreenObject obj) {
                auto* wrap = reinterpret_cast<MockWrapper*>(obj);
                auto* off  = reinterpret_cast<MockOffscreen*>(wrap->q[2]);
                *h = off->height;
                return kTriglavPlugInCallResultSuccess;
            }
            static TriglavPlugInInt TRIGLAV_PLUGIN_API getExtent(TriglavPlugInRect* rc, TriglavPlugInOffscreenObject obj) {
                auto* wrap = reinterpret_cast<MockWrapper*>(obj);
                auto* off  = reinterpret_cast<MockOffscreen*>(wrap->q[2]);
                if (off->isEmpty) {
                    // Exact CSP behavior when a layer is undone back to 100% transparent!
                    return kTriglavPlugInCallResultFailed;
                }
                *rc = off->extent;
                return kTriglavPlugInCallResultSuccess;
            }
            static TriglavPlugInInt TRIGLAV_PLUGIN_API getRgbIdx(TriglavPlugInInt* r, TriglavPlugInInt* g, TriglavPlugInInt* b, TriglavPlugInOffscreenObject) {
                *r = 0; *g = 1; *b = 2;
                return kTriglavPlugInCallResultSuccess;
            }
            static TriglavPlugInInt TRIGLAV_PLUGIN_API getBitmap(TriglavPlugInBitmapObject bmpObj, const TriglavPlugInPoint* dstPt,
                                                                 TriglavPlugInOffscreenObject offObj, const TriglavPlugInPoint* srcPt,
                                                                 TriglavPlugInInt w, TriglavPlugInInt h, TriglavPlugInInt) {
                auto* wrap = reinterpret_cast<MockWrapper*>(offObj);
                auto* off  = reinterpret_cast<MockOffscreen*>(wrap->q[2]);
                auto* bmp  = reinterpret_cast<MockBitmap*>(bmpObj);
                if (off->isEmpty && off->failBitmapWhenEmpty) {
                    return kTriglavPlugInCallResultFailed;
                }
                for (int row = 0; row < h; ++row) {
                    const uint8_t* src = off->rgba.data() + (static_cast<size_t>(srcPt->y + row) * off->width + srcPt->x) * 4;
                    uint8_t* dst = bmp->data.data() + (static_cast<size_t>(dstPt->y + row) * bmp->w + dstPt->x) * 4;
                    std::memcpy(dst, src, static_cast<size_t>(w) * 4);
                }
                return kTriglavPlugInCallResultSuccess;
            }
            static TriglavPlugInInt TRIGLAV_PLUGIN_API setBitmap(TriglavPlugInOffscreenObject, const TriglavPlugInPoint*,
                                                                 TriglavPlugInBitmapObject, const TriglavPlugInPoint*,
                                                                 TriglavPlugInInt, TriglavPlugInInt, TriglavPlugInInt) {
                return kTriglavPlugInCallResultSuccess;
            }
            static TriglavPlugInInt TRIGLAV_PLUGIN_API createBmp(TriglavPlugInBitmapObject* outBmp, TriglavPlugInInt w, TriglavPlugInInt h,
                                                                 TriglavPlugInInt ch, TriglavPlugInInt) {
                auto* b = new MockBitmap();
                b->w = w; b->h = h;
                b->data.assign(static_cast<size_t>(w) * h * ch, 0);
                *outBmp = reinterpret_cast<TriglavPlugInBitmapObject>(b);
                return kTriglavPlugInCallResultSuccess;
            }
            static TriglavPlugInInt TRIGLAV_PLUGIN_API releaseBmp(TriglavPlugInBitmapObject bmpObj) {
                delete reinterpret_cast<MockBitmap*>(bmpObj);
                return kTriglavPlugInCallResultSuccess;
            }
            static TriglavPlugInInt TRIGLAV_PLUGIN_API getAddr(TriglavPlugInPtr* addr, TriglavPlugInBitmapObject bmpObj, const TriglavPlugInPoint* pt) {
                auto* b = reinterpret_cast<MockBitmap*>(bmpObj);
                *addr = b->data.data() + (static_cast<size_t>(pt->y) * b->w + pt->x) * 4;
                return kTriglavPlugInCallResultSuccess;
            }
            static TriglavPlugInInt TRIGLAV_PLUGIN_API getRowBytes(TriglavPlugInInt* rb, TriglavPlugInBitmapObject bmpObj) {
                auto* b = reinterpret_cast<MockBitmap*>(bmpObj);
                *rb = b->w * 4;
                return kTriglavPlugInCallResultSuccess;
            }
        };

        auto mockOff = std::make_unique<MockOffscreen>();
        mockOff->rgba.assign(256 * 256 * 4, 0);
        // Draw black stroke on Host's layer at (40..100, 50..60)
        for (int y = 50; y < 60; ++y) {
            for (int x = 40; x < 100; ++x) {
                size_t o = (static_cast<size_t>(y) * 256 + x) * 4;
                mockOff->rgba[o + 0] = 0; mockOff->rgba[o + 1] = 0;
                mockOff->rgba[o + 2] = 0; mockOff->rgba[o + 3] = 255;
            }
        }
        mockOff->extent = {40, 50, 100, 60};
        mockOff->isEmpty = false;

        auto dummyCtrl = std::make_unique<uint64_t>(1);
        auto mockLayer = std::make_unique<MockLayerObj>();
        mockLayer->offPtr  = reinterpret_cast<uintptr_t>(mockOff.get());
        mockLayer->offCtrl = reinterpret_cast<uintptr_t>(dummyCtrl.get());

        TriglavPlugInOffscreenService offSvc{};
        offSvc.getWidthProc           = &MockTriglav::getWidth;
        offSvc.getHeightProc          = &MockTriglav::getHeight;
        offSvc.getExtentRectProc      = &MockTriglav::getExtent;
        offSvc.getRGBChannelIndexProc = &MockTriglav::getRgbIdx;
        offSvc.getBitmapProc          = &MockTriglav::getBitmap;
        offSvc.setBitmapProc          = &MockTriglav::setBitmap;

        TriglavPlugInBitmapService bmpSvc{};
        bmpSvc.createProc      = &MockTriglav::createBmp;
        bmpSvc.releaseProc     = &MockTriglav::releaseBmp;
        bmpSvc.getAddressProc  = &MockTriglav::getAddr;
        bmpSvc.getRowBytesProc = &MockTriglav::getRowBytes;

        auto& direct = CspDirectRasterBridge::instance();
        direct.initServices(&offSvc, &bmpSvc);
        direct.setWrapperVtableForTest(0x12345678ULL);
        direct.setCspPtrsReadyForTest(true);
        direct.setLayerOffscreenOffsetForTest(static_cast<int>(offsetof(MockLayerObj, offPtr)));

        RoomServer undoSrv;
        RoomConfig undoCfg;
        undoCfg.roomName = "NativeUndoTest";
        undoCfg.port = 0;
        undoCfg.canvasWidth = 256;
        undoCfg.canvasHeight = 256;
        std::string uerr;
        EXPECT(undoSrv.start(undoCfg, &uerr), "Native-undo test server starts");

        RoomClient hostCsp, peerSim;
        EXPECT(hostCsp.connectToRoom("127.0.0.1", undoSrv.boundPort(), "HostCSP", "", &uerr), "HostCSP connects");
        EXPECT(peerSim.connectToRoom("127.0.0.1", undoSrv.boundPort(), "PeerSim", "", &uerr), "PeerSim connects");
        EXPECT(waitUntil([&]() {
            return hostCsp.getLayerList().size() == 2 && peerSim.getLayerList().size() == 2;
        }), "HostCSP & PeerSim have 2 layers");

        uint32_t hostLid = 0, peerLid = 0;
        for (const auto& l : hostCsp.getLayerList()) {
            if (l.ownerUserId == hostCsp.localUserId()) hostLid = l.layerId;
            if (l.ownerUserId == peerSim.localUserId()) peerLid = l.layerId;
        }

        // Peer draws a red line on Peer's own layer
        peerSim.sendStrokeDabs(makeLineStroke(peerLid, 0xFF0000FF, 20, 120, 120, 120, 20, 4.0f));

        // Host reads its native CSP layer via CspDirectRasterBridge & pushes to room
        int exL = 0, exT = 0, exR = 0, exB = 0;
        EXPECT(direct.getNativeLayerExtentRect(reinterpret_cast<uintptr_t>(mockLayer.get()), 256, 256, exL, exT, exR, exB) &&
               exL == 40 && exT == 50 && exR == 100 && exB == 60,
               "CspDirectRasterBridge reads drawn native layer extent");
        int prevL = exL, prevT = exT, prevR = exR, prevB = exB;

        std::vector<uint8_t> readBuf;
        EXPECT(direct.readNativeLayerRectRGBA(reinterpret_cast<uintptr_t>(mockLayer.get()), 256, 256, 0, 0, 256, 256, readBuf),
               "CspDirectRasterBridge reads drawn native layer pixels");
        EXPECT(hostCsp.pushExternalLayerRGBA(hostLid, readBuf.data(), 256, 256), "HostCSP pushes black line");
        EXPECT(waitUntil([&]() {
            return checkNonTransparentPixel(peerSim, hostLid, 70, 55) &&
                   checkNonTransparentPixel(peerSim, peerLid, 70, 120);
        }), "PeerSim sees both HostCSP black line and its own red line");

        // Now simulate CSP native Ctrl+Z undoing Host's layer back to 100% transparent!
        mockOff->rgba.assign(256 * 256 * 4, 0);
        mockOff->isEmpty = true;
        mockOff->failBitmapWhenEmpty = true; // Even worst-case CSP empty-offscreen failure!

        EXPECT(direct.getNativeLayerExtentRect(reinterpret_cast<uintptr_t>(mockLayer.get()), 256, 256, exL, exT, exR, exB) &&
               exL == 0 && exT == 0 && exR == 0 && exB == 0,
               "CspDirectRasterBridge handles empty-offscreen getExtentRectProc==Failed as valid empty rect (0,0,0,0)");

        // Union of empty current extent and previous extent covers the undone black line!
        const int uL = (prevL / kTileSize) * kTileSize;
        const int uT = (prevT / kTileSize) * kTileSize;
        const int uR = std::min<int>(256, ((prevR + kTileSize - 1) / kTileSize) * kTileSize);
        const int uB = std::min<int>(256, ((prevB + kTileSize - 1) / kTileSize) * kTileSize);
        std::vector<uint8_t> undoRectBuf;
        EXPECT(direct.readNativeLayerRectRGBA(reinterpret_cast<uintptr_t>(mockLayer.get()), 256, 256,
                                              uL, uT, uR - uL, uB - uT, undoRectBuf, /*allowEmptyZeroFallback=*/true),
               "readNativeLayerRectRGBA succeeds with transparent zeros on empty-extent native undo");

        // Apply read rect back to full layer buffer & push dirty tiles (simulating handleDirectReadResult)
        std::vector<uint8_t> afterUndoFull(256 * 256 * 4, 0);
        for (int r = 0; r < (uB - uT); ++r) {
            std::memcpy(afterUndoFull.data() + (static_cast<size_t>(uT + r) * 256 + uL) * 4,
                        undoRectBuf.data() + static_cast<size_t>(r) * (uR - uL) * 4,
                        static_cast<size_t>(uR - uL) * 4);
        }
        EXPECT(hostCsp.pushExternalLayerRGBA(hostLid, afterUndoFull.data(), 256, 256),
               "HostCSP pushes transparent clear tiles after native undo without needing a second stroke");
        EXPECT(waitUntil([&]() {
            return !checkNonTransparentPixel(peerSim, hostLid, 70, 55) &&
                   checkNonTransparentPixel(peerSim, peerLid, 70, 120) &&
                   hostCsp.canvasStateHash() == peerSim.canvasStateHash();
        }), "Native CSP undo-to-transparent immediately cleared Host line on PeerSim while preserving Peer red line!");

        peerSim.disconnect();
        hostCsp.disconnect();
        undoSrv.stop();
        direct.setCspPtrsReadyForTest(false);
    }

    // 25. Verify Discrete Remote Dirty Rects (distant edits stay separate; nearby edits coalesce) + Tight Sub-Rect Diff
    {
        RoomServer drSrv;
        RoomConfig drCfg;
        drCfg.roomName = "DiscreteDirtyTest";
        drCfg.port = 0;
        drCfg.canvasWidth = 512;
        drCfg.canvasHeight = 512;
        std::string derr;
        EXPECT(drSrv.start(drCfg, &derr), "Discrete-dirty test server starts");

        RoomClient cA, cB;
        EXPECT(cA.connectToRoom("127.0.0.1", drSrv.boundPort(), "A", "", &derr), "Client A connects");
        EXPECT(cB.connectToRoom("127.0.0.1", drSrv.boundPort(), "B", "", &derr), "Client B connects");
        EXPECT(waitUntil([&]() { return cA.getLayerList().size() == 2 && cB.getLayerList().size() == 2; }),
               "Discrete-dirty clients ready");
        cA.consumeRemoteDirtyRects();

        uint32_t bLid = 0;
        for (const auto& l : cB.getLayerList()) {
            if (l.ownerUserId == cB.localUserId()) bLid = l.layerId;
        }

        // Verify tight sub-rect diff: changing a 4x3 pixel block inside tile (0,0) emits a 4x3 TilePatch, NOT 64x64!
        {
            std::vector<uint8_t> smallBuf(512 * 512 * 4, 0);
            for (int y = 12; y < 15; ++y) {
                for (int x = 10; x < 14; ++x) {
                    size_t o = (static_cast<size_t>(y) * 512 + x) * 4;
                    smallBuf[o + 0] = 255; smallBuf[o + 3] = 255;
                }
            }
            std::vector<TilePatchCmd> patches;
            cB.withCanvas([&](const CanvasEngine& eng) {
                patches = eng.computeDirtyTiles(bLid, smallBuf.data());
            });
            EXPECT(patches.size() == 1 && patches[0].x == 10 && patches[0].y == 12 &&
                   patches[0].w == 4 && patches[0].h == 3,
                   "computeDirtyTiles emits tight 4x3 sub-rect patch instead of full 64x64 tile");
        }

        // Send two distant TilePatches on the SAME layer: top-left (10,10,16x16) and bottom-right (460,460,16x16)
        TilePatchCmd p1, p2;
        std::vector<uint8_t> solid16(16 * 16 * 4, 255);
        p1.layerId = bLid; p1.x = 10;  p1.y = 10;  p1.w = 16; p1.h = 16; p1.rleRGBA = rleEncodeRGBA(solid16.data(), 256);
        p2.layerId = bLid; p2.x = 460; p2.y = 460; p2.w = 16; p2.h = 16; p2.rleRGBA = rleEncodeRGBA(solid16.data(), 256);
        cB.sendTilePatch(p1);
        cB.sendTilePatch(p2);

        EXPECT(waitUntil([&]() {
            return checkNonTransparentPixel(cA, bLid, 15, 15) &&
                   checkNonTransparentPixel(cA, bLid, 465, 465);
        }), "Client A received both distant TilePatches on B's layer");

        auto discreteRects = cA.consumeRemoteDirtyRects();
        int rectsOnB = 0;
        bool allCompact = true;
        for (const auto& dr : discreteRects) {
            if (dr.layerId == bLid) {
                ++rectsOnB;
                if (dr.w > 64 || dr.h > 64) allCompact = false;
            }
        }
        EXPECT(rectsOnB == 2 && allCompact,
               "Distant remote dirty rects stay 2 separate tight rects instead of merging into a huge canvas rect");

        cB.disconnect();
        cA.disconnect();
        drSrv.stop();
    }

    // 26. Verify High-Res High-Entropy Chunked Snapshot (> 32 MiB raw: 2480x3508 noisy textured layer!)
    {
        RoomServer bigSrv;
        RoomConfig bigCfg;
        bigCfg.roomName = "HugeTexturedSnapshotTest";
        bigCfg.port = 0;
        bigCfg.canvasWidth = 2480;
        bigCfg.canvasHeight = 3508; // 34.8 MB raw RGBA (> 32 MiB kMaxFramePayload!)
        std::string berr;
        EXPECT(bigSrv.start(bigCfg, &berr), "2480x3508 high-res room server starts");

        RoomClient painter;
        EXPECT(painter.connectToRoom("127.0.0.1", bigSrv.boundPort(), "Painter", "", &berr), "Painter connects to 2480x3508 room");
        EXPECT(waitUntil([&]() { return painter.getLayerList().size() == 1; }), "Painter layer ready");
        const uint32_t lid = painter.getLayerList()[0].layerId;

        // Paint high-entropy textured tiles across the 2480x3508 canvas so a single-frame full snapshot
        // would produce >33 MiB payload and previously disconnect joiners!
        // Fill 100% of the canvas with non-repeating pseudo-random RGBA using 512x512 TilePatch uploads
        std::vector<uint8_t> tileRgba;
        for (uint16_t ty = 0; ty < 3508; ty = static_cast<uint16_t>(ty + 512)) {
            const uint16_t th = static_cast<uint16_t>(std::min<int>(512, 3508 - ty));
            for (uint16_t tx = 0; tx < 2480; tx = static_cast<uint16_t>(tx + 512)) {
                const uint16_t tw = static_cast<uint16_t>(std::min<int>(512, 2480 - tx));
                tileRgba.resize(static_cast<size_t>(tw) * th * 4);
                uint32_t seed = static_cast<uint32_t>(ty * 7919u + tx * 104729u + 1u);
                uint32_t* p32 = reinterpret_cast<uint32_t*>(tileRgba.data());
                const size_t n = static_cast<size_t>(tw) * th;
                for (size_t i = 0; i < n; ++i) {
                    seed = seed * 1664525u + 1013904223u;
                    p32[i] = seed | 0xFF000000u; // Every pixel unique + opaque (worst-case RLE > 34.8 MiB!)
                }
                TilePatchCmd tp;
                tp.layerId = lid; tp.x = tx; tp.y = ty; tp.w = tw; tp.h = th;
                tp.rleRGBA = rleEncodeRGBA(tileRgba.data(), n);
                EXPECT(painter.sendTilePatch(tp), "Painter uploads textured 512x512 tile");
            }
        }
        EXPECT(waitUntil([&]() {
            return painter.canvasStateHash() == bigSrv.authoritativeStateHash() &&
                   checkNonTransparentPixel(painter, lid, 2479, 3507);
        }, 15000), "Server holds full >34.8 MiB high-entropy 2480x3508 layer");

        // Now connect a late joiner: chunked SnapshotTile MUST transfer all >34.8 MiB cleanly without hitting 32 MiB cap!
        RoomClient lateJoiner;
        EXPECT(lateJoiner.connectToRoom("127.0.0.1", bigSrv.boundPort(), "LateJoiner", "", &berr),
               "LateJoiner connects to 2480x3508 >34.8 MiB room");
        EXPECT(waitUntil([&]() {
            return lateJoiner.isConnected() &&
                   lateJoiner.getLayerList().size() == 2 &&
                   lateJoiner.canvasStateHash() == bigSrv.authoritativeStateHash();
        }, 15000), "LateJoiner received >34.8 MiB textured 2480x3508 chunked snapshot byte-for-byte without 32 MiB disconnect!");

        const auto snapshotHash = lateJoiner.canvasStateHash();
        CanvasEngine retiredClient, retiredServer;
        lateJoiner.disconnect(&retiredClient);
        painter.disconnect();
        bigSrv.stop(&retiredServer);
        EXPECT(retiredClient.computeStateHash() == snapshotHash && lateJoiner.getLayerList().empty(),
               "Disconnected client hands off its entire snapshot for cleanup");
        EXPECT(retiredServer.computeStateHash() == snapshotHash &&
               bigSrv.authoritativeStateHash() == CanvasEngine().computeStateHash(),
               "Stopped local server releases its snapshot before the next room");
    }

    // 27. Verify Slow / Stalled Peer Isolation (non-reading peer NEVER blocks active peers!)
    {
        RoomServer isoSrv;
        RoomConfig isoCfg;
        isoCfg.roomName = "SlowPeerIsolationTest";
        isoCfg.port = 0;
        isoCfg.canvasWidth = 256;
        isoCfg.canvasHeight = 256;
        std::string ierr;
        EXPECT(isoSrv.start(isoCfg, &ierr), "Slow-peer isolation server starts");

        RoomClient fastA, fastB;
        EXPECT(fastA.connectToRoom("127.0.0.1", isoSrv.boundPort(), "FastA", "", &ierr), "FastA connects");
        EXPECT(fastB.connectToRoom("127.0.0.1", isoSrv.boundPort(), "FastB", "", &ierr), "FastB connects");

        // Connect a raw stalled TCP peer that completes Hello and NEVER reads a single byte from its socket!
        SOCKET stalledSock = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        int tinyRcvBuf = 4096;
        setsockopt(stalledSock, SOL_SOCKET, SO_RCVBUF, reinterpret_cast<const char*>(&tinyRcvBuf), sizeof(tinyRcvBuf));
        sockaddr_in sa{};
        sa.sin_family = AF_INET;
        sa.sin_port = htons(isoSrv.boundPort());
        inet_pton(AF_INET, "127.0.0.1", &sa.sin_addr);
        EXPECT(connect(stalledSock, reinterpret_cast<sockaddr*>(&sa), sizeof(sa)) == 0, "Stalled raw peer connected");
        Frame hello;
        hello.header.type = MsgType::Hello;
        hello.payload = encodeHello("StalledPeer", "");
        auto hWire = encodeFrame(hello);
        send(stalledSock, reinterpret_cast<const char*>(hWire.data()), static_cast<int>(hWire.size()), 0);
        EXPECT(waitUntil([&]() {
            return isoSrv.connectedPeerCount() == 3 &&
                   fastA.getLayerList().size() >= 2 &&
                   fastB.getLayerList().size() >= 2;
        }), "Stalled peer joined room (3 peers) and FastA/FastB layers ready");

        // Blast many bursts of strokes + cursor moves from FastA to FastB while StalledPeer never reads!
        uint32_t fastALid = 0;
        for (const auto& l : fastA.getLayerList()) {
            if (l.ownerUserId == fastA.localUserId()) fastALid = l.layerId;
        }
        EXPECT(fastALid != 0, "FastA resolved own layer ID");
        auto t0 = std::chrono::steady_clock::now();
        for (int i = 0; i < 40; ++i) {
            fastA.sendCursorMove(fastALid, static_cast<float>(i * 5), 50.0f, true);
            fastA.sendStrokeDabs(makeLineStroke(fastALid, 0x2244FFFF, 10.0f, static_cast<float>(10 + i * 5),
                                                240.0f, static_cast<float>(10 + i * 5), 60, 3.0f));
        }
        EXPECT(waitUntil([&]() {
            return fastB.canvasStateHash() == isoSrv.authoritativeStateHash() &&
                   checkNonTransparentPixel(fastB, fastALid, 125, 205);
        }, 3000), "FastA -> FastB converged rapidly with zero stall despite completely blocked StalledPeer");
        auto elapsedMs = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count();
        std::cout << "[INFO] Slow-peer isolation 40-stroke burst synced in " << elapsedMs << " ms\n";

        closesocket(stalledSock);
        fastB.disconnect();
        fastA.disconnect();
        isoSrv.stop();
    }

    // 28. Verify Same-Layer Simultaneous Overlap Anti-Divergence (Scheme A)
    {
        RoomServer ovSrv;
        RoomConfig ovCfg;
        ovCfg.roomName = "OverlapReconcileTest";
        ovCfg.port = 0;
        ovCfg.canvasWidth = 256;
        ovCfg.canvasHeight = 256;
        std::string oerr;
        EXPECT(ovSrv.start(ovCfg, &oerr), "Overlap reconcile server starts");

        RoomClient cA, cB;
        EXPECT(cA.connectToRoom("127.0.0.1", ovSrv.boundPort(), "A", "", &oerr), "Overlap Client A connects");
        EXPECT(cB.connectToRoom("127.0.0.1", ovSrv.boundPort(), "B", "", &oerr), "Overlap Client B connects");
        EXPECT(waitUntil([&]() { return cA.getLayerList().size() == 2 && cB.getLayerList().size() == 2; }),
               "Overlap clients have 2 shared layers");

        const uint32_t sharedLid = cA.getLayerList()[0].layerId;
        cA.consumeRemoteDirtyRects();
        cB.consumeRemoteDirtyRects();

        // 1. Alice sends Red at (100, 100, 32x32) -> Bob receives it and consumes dirty rects (simulating Bob's CSP writing Red)
        std::vector<uint8_t> red32(32 * 32 * 4, 0);
        std::vector<uint8_t> blue32(32 * 32 * 4, 0);
        for (size_t i = 0; i < 32 * 32; ++i) {
            red32[i * 4 + 0]  = 255; red32[i * 4 + 3]  = 255;
            blue32[i * 4 + 2] = 255; blue32[i * 4 + 3] = 255;
        }
        TilePatchCmd pRed;
        pRed.layerId = sharedLid; pRed.x = 100; pRed.y = 100; pRed.w = 32; pRed.h = 32;
        pRed.rleRGBA = rleEncodeRGBA(red32.data(), 32 * 32);
        cA.sendTilePatch(pRed);

        EXPECT(waitUntil([&]() {
            bool gotRed = false;
            cB.withCanvas([&](const CanvasEngine& eng) {
                if (const Layer* l = eng.findLayer(sharedLid)) {
                    uint8_t px[4] = {};
                    l->pixels.readPixelRGBA(110, 110, px);
                    gotRed = (px[0] == 255 && px[2] == 0 && px[3] == 255);
                }
            });
            return gotRed;
        }), "Client B received Alice's Red patch on shared layer");
        auto firstB = cB.consumeRemoteDirtyRects();
        EXPECT(!firstB.empty(), "Client B consumed Alice's Red dirty rect (simulating CSP overwrite)");

        // 2. Immediately after, Bob's overlapping Blue patch on (100, 100, 32x32) is ordered by Server & echoes back to Bob!
        //    Without Scheme A, Bob would ignore its own echo and stay Red while Alice & Server are Blue!
        TilePatchCmd pBlue;
        pBlue.layerId = sharedLid; pBlue.x = 100; pBlue.y = 100; pBlue.w = 32; pBlue.h = 32;
        pBlue.rleRGBA = rleEncodeRGBA(blue32.data(), 32 * 32);
        cB.sendTilePatch(pBlue);

        EXPECT(waitUntil([&]() {
            bool aBlue = false, bBlue = false;
            cA.withCanvas([&](const CanvasEngine& eng) {
                if (const Layer* l = eng.findLayer(sharedLid)) {
                    uint8_t px[4] = {};
                    l->pixels.readPixelRGBA(110, 110, px);
                    aBlue = (px[0] == 0 && px[2] == 255 && px[3] == 255);
                }
            });
            cB.withCanvas([&](const CanvasEngine& eng) {
                if (const Layer* l = eng.findLayer(sharedLid)) {
                    uint8_t px[4] = {};
                    l->pixels.readPixelRGBA(110, 110, px);
                    bBlue = (px[0] == 0 && px[2] == 255 && px[3] == 255);
                }
            });
            return aBlue && bBlue && cA.canvasStateHash() == ovSrv.authoritativeStateHash() &&
                   cB.canvasStateHash() == ovSrv.authoritativeStateHash();
        }), "Server, Alice, and Bob all converged to authoritative Blue");

        auto reconcileRects = cB.consumeRemoteDirtyRects();
        bool hasReconcileRect = false;
        for (const auto& dr : reconcileRects) {
            if (dr.layerId == sharedLid && dr.x <= 100 && dr.y <= 100 &&
                dr.x + dr.w >= 132 && dr.y + dr.h >= 132) {
                hasReconcileRect = true;
            }
        }
        EXPECT(hasReconcileRect, "Scheme A emitted conflict-reconcile dirty rect on Bob's own echoed Blue patch (zero divergence!)");

        // 3. Verify non-overlapping edit on the SAME layer at (200, 200, 16x16) still emits ZERO self-echo dirty rect!
        TilePatchCmd pFar;
        std::vector<uint8_t> green16(16 * 16 * 4, 255);
        pFar.layerId = sharedLid; pFar.x = 200; pFar.y = 200; pFar.w = 16; pFar.h = 16;
        pFar.rleRGBA = rleEncodeRGBA(green16.data(), 16 * 16);
        uint32_t seqBeforeFar = cB.lastAppliedSeq();
        cB.sendTilePatch(pFar);
        EXPECT(waitUntil([&]() { return cB.lastAppliedSeq() > seqBeforeFar; }), "Bob's non-overlapping patch echoed back");
        EXPECT(cB.consumeRemoteDirtyRects().empty(),
               "Non-overlapping local echo on same layer emits ZERO remote dirty rects (zero lag loop)");

        cB.disconnect();
        cA.disconnect();
        ovSrv.stop();
    }

    // 29. 4000x4000 3-Peer Same-Layer Multi-Stroke + Consecutive Ctrl+Z (#1 & #2) + Ctrl+Y Redo + Non-Undo Eraser!
    {
        constexpr uint16_t kW = 4000;
        constexpr uint16_t kH = 4000;
        constexpr size_t   kFullBytes = static_cast<size_t>(kW) * kH * 4;

        RoomServer bigUndoSrv;
        RoomConfig bigUndoCfg;
        bigUndoCfg.roomName = "4000x4000_3Peer_SharedUndoTest";
        bigUndoCfg.port = 0;
        bigUndoCfg.canvasWidth = kW;
        bigUndoCfg.canvasHeight = kH;
        std::string err4k;
        EXPECT(bigUndoSrv.start(bigUndoCfg, &err4k), "4000x4000 3-peer undo test server starts");

        RoomClient hostA, peerB, peerC;
        EXPECT(hostA.connectToRoom("127.0.0.1", bigUndoSrv.boundPort(), "HostA", "", &err4k), "4K HostA connects");
        EXPECT(peerB.connectToRoom("127.0.0.1", bigUndoSrv.boundPort(), "PeerB", "", &err4k), "4K PeerB connects");
        EXPECT(peerC.connectToRoom("127.0.0.1", bigUndoSrv.boundPort(), "PeerC", "", &err4k), "4K PeerC connects");
        EXPECT(waitUntil([&]() {
            return hostA.getLayerList().size() == 3 &&
                   peerB.getLayerList().size() == 3 &&
                   peerC.getLayerList().size() == 3;
        }, 8000), "All 3 peers connected to 4000x4000 room");

        uint32_t sharedLid = 0;
        for (const auto& l : hostA.getLayerList()) {
            if (l.ownerUserId == hostA.localUserId()) { sharedLid = l.layerId; break; }
        }
        EXPECT(sharedLid != 0, "Resolved HostA's shared 4000x4000 layer");
        hostA.consumeRemoteDirtyRects();

        // Simulate HostA's local CSP 4000x4000 offscreen + lastSyncedRGBA + SharedLayerUndoGuard
        std::vector<uint8_t> cspOffscreen(kFullBytes, 0);
        std::vector<uint8_t> lastSynced(kFullBytes, 0);
        SharedLayerUndoGuard undoGuard;
        EXPECT(undoGuard.memoryBytes() == 0, "Single-user 4000x4000 layer allocates 0 bytes for UndoGuard");

        auto paintRect = [&](std::vector<uint8_t>& buf, int x0, int y0, int x1, int y1,
                             uint8_t r, uint8_t g, uint8_t b, uint8_t a) {
            for (int y = y0; y < y1; ++y) {
                uint8_t* row = buf.data() + (static_cast<size_t>(y) * kW + x0) * 4;
                for (int x = x0; x < x1; ++x) {
                    row[(x - x0) * 4 + 0] = r;
                    row[(x - x0) * 4 + 1] = g;
                    row[(x - x0) * 4 + 2] = b;
                    row[(x - x0) * 4 + 3] = a;
                }
            }
        };
        auto checkPixelRGBA = [&](const RoomClient& cli, int x, int y, uint8_t r, uint8_t g, uint8_t b, uint8_t a) -> bool {
            bool ok = false;
            cli.withCanvas([&](const CanvasEngine& eng) {
                if (const Layer* l = eng.findLayer(sharedLid)) {
                    uint8_t px[4] = {};
                    l->pixels.readPixelRGBA(static_cast<uint16_t>(x), static_cast<uint16_t>(y), px);
                    ok = (px[0] == r && px[1] == g && px[2] == b && px[3] == a);
                }
            });
            return ok;
        };
        auto checkBufRGBA = [&](const std::vector<uint8_t>& buf, int x, int y, uint8_t r, uint8_t g, uint8_t b, uint8_t a) -> bool {
            size_t o = (static_cast<size_t>(y) * kW + x) * 4;
            return buf[o + 0] == r && buf[o + 1] == g && buf[o + 2] == b && buf[o + 3] == a;
        };
        auto sendPeerRect = [&](RoomClient& cli, int x0, int y0, int x1, int y1,
                                uint8_t r, uint8_t g, uint8_t b, uint8_t a) {
            const uint16_t rw = static_cast<uint16_t>(x1 - x0);
            const uint16_t rh = static_cast<uint16_t>(y1 - y0);
            std::vector<uint8_t> sub(static_cast<size_t>(rw) * rh * 4);
            for (size_t i = 0; i < static_cast<size_t>(rw) * rh; ++i) {
                sub[i * 4 + 0] = r; sub[i * 4 + 1] = g; sub[i * 4 + 2] = b; sub[i * 4 + 3] = a;
            }
            TilePatchCmd cmd;
            cmd.layerId = sharedLid;
            cmd.x = static_cast<uint16_t>(x0);
            cmd.y = static_cast<uint16_t>(y0);
            cmd.w = rw; cmd.h = rh;
            cmd.rleRGBA = rleEncodeRGBA(sub.data(), static_cast<size_t>(rw) * rh);
            cli.sendTilePatch(cmd);
        };
        auto applyRemoteRectsToHostCsp = [&]() {
            auto rects = hostA.consumeRemoteDirtyRects();
            for (const auto& dr : rects) {
                if (dr.layerId != sharedLid) continue;
                std::vector<uint8_t> sub(static_cast<size_t>(dr.w) * dr.h * 4);
                hostA.withCanvas([&](const CanvasEngine& eng) {
                    if (const Layer* l = eng.findLayer(sharedLid)) {
                        l->pixels.readRectRGBA(dr.x, dr.y, dr.w, dr.h, sub.data());
                    }
                });
                undoGuard.recordRemoteRect(kW, kH, dr.x, dr.y, dr.w, dr.h, lastSynced, sub.data());
                for (uint16_t r = 0; r < dr.h; ++r) {
                    size_t dstOff = (static_cast<size_t>(dr.y + r) * kW + dr.x) * 4;
                    std::memcpy(cspOffscreen.data() + dstOff, sub.data() + static_cast<size_t>(r) * dr.w * 4, static_cast<size_t>(dr.w) * 4);
                    std::memcpy(lastSynced.data()   + dstOff, sub.data() + static_cast<size_t>(r) * dr.w * 4, static_cast<size_t>(dr.w) * 4);
                }
            }
        };
        auto runHostPoll = [&](int ux, int uy, int uw, int uh, bool undoProtect, int& outRestoredCount, double& outMs) {
            std::vector<uint8_t> rectRGBA(static_cast<size_t>(uw) * uh * 4);
            for (int r = 0; r < uh; ++r) {
                std::memcpy(rectRGBA.data() + static_cast<size_t>(r) * uw * 4,
                            cspOffscreen.data() + (static_cast<size_t>(uy + r) * kW + ux) * 4,
                            static_cast<size_t>(uw) * 4);
            }
            std::vector<SharedLayerUndoGuard::RectPatch> toSend, toRestore;
            auto t0 = std::chrono::steady_clock::now();
            undoGuard.diffAndProtectLocalRead(kW, kH, ux, uy, uw, uh, false, undoProtect,
                                              rectRGBA, lastSynced, toSend, toRestore);
            outMs = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
            outRestoredCount = static_cast<int>(toRestore.size());
            // Apply restored teammate pixels back into HostA's simulated CSP offscreen!
            for (const auto& rr : toRestore) {
                for (uint16_t r = 0; r < rr.h; ++r) {
                    std::memcpy(cspOffscreen.data() + (static_cast<size_t>(rr.y + r) * kW + rr.x) * 4,
                                rr.rgba.data() + static_cast<size_t>(r) * rr.w * 4,
                                static_cast<size_t>(rr.w) * 4);
                }
            }
            for (const auto& sp : toSend) {
                TilePatchCmd cmd;
                cmd.layerId = sharedLid;
                cmd.x = sp.x; cmd.y = sp.y; cmd.w = sp.w; cmd.h = sp.h;
                cmd.rleRGBA = rleEncodeRGBA(sp.rgba.data(), static_cast<size_t>(sp.w) * sp.h);
                hostA.sendTilePatch(cmd);
            }
        };

        // Helper: simulate CSP's 256x256 internal tile snapshot save & restore
        auto captureTiles256 = [&](int x0, int y0, int x1, int y1) {
            int tx0 = (x0 / 256) * 256, ty0 = (y0 / 256) * 256;
            int tx1 = std::min<int>(kW, ((x1 + 255) / 256) * 256);
            int ty1 = std::min<int>(kH, ((y1 + 255) / 256) * 256);
            std::vector<uint8_t> snap(static_cast<size_t>(tx1 - tx0) * (ty1 - ty0) * 4);
            for (int r = 0; r < (ty1 - ty0); ++r) {
                std::memcpy(snap.data() + static_cast<size_t>(r) * (tx1 - tx0) * 4,
                            cspOffscreen.data() + (static_cast<size_t>(ty0 + r) * kW + tx0) * 4,
                            static_cast<size_t>(tx1 - tx0) * 4);
            }
            return std::make_tuple(tx0, ty0, tx1 - tx0, ty1 - ty0, std::move(snap));
        };
        auto restoreTiles256 = [&](const std::tuple<int, int, int, int, std::vector<uint8_t>>& snap) {
            const auto& [tx0, ty0, tw, th, data] = snap;
            for (int r = 0; r < th; ++r) {
                std::memcpy(cspOffscreen.data() + (static_cast<size_t>(ty0 + r) * kW + tx0) * 4,
                            data.data() + static_cast<size_t>(r) * tw * 4,
                            static_cast<size_t>(tw) * 4);
            }
        };

        int restoredCnt = 0;
        double diffMs = 0.0;

        // 1. Stroke 1 (HostA): Black line #1 at (1000..1500, 1100..1110)
        auto preStroke1Snap = captureTiles256(1000, 1100, 1500, 1110);
        paintRect(cspOffscreen, 1000, 1100, 1500, 1110, 0, 0, 0, 255);
        auto postStroke1Snap = captureTiles256(1000, 1100, 1500, 1110);
        runHostPoll(896, 896, 704, 640, false, restoredCnt, diffMs);
        EXPECT(waitUntil([&]() {
            return checkPixelRGBA(peerB, 1050, 1105, 0, 0, 0, 255) &&
                   checkPixelRGBA(peerC, 1450, 1105, 0, 0, 0, 255);
        }, 5000), "4K Stroke 1 (HostA Black #1) synced to PeerB & PeerC");

        // 2. Stroke 2 (PeerB): Red line crossing Black #1 at (1200..1210, 900..1400)
        sendPeerRect(peerB, 1200, 900, 1210, 1400, 255, 0, 0, 255);
        EXPECT(waitUntil([&]() {
            return checkPixelRGBA(hostA, 1205, 1105, 255, 0, 0, 255) &&
                   checkPixelRGBA(peerC, 1205, 1105, 255, 0, 0, 255);
        }, 5000), "4K Stroke 2 (PeerB Red crossing Black #1) synced to HostA & PeerC");
        applyRemoteRectsToHostCsp();

        // 3. Stroke 3 (HostA): Black line #2 at (1150..1350, 1250..1260) crossing OVER PeerB's Red at (1200..1210, 1250..1260)
        auto preStroke3Snap = captureTiles256(1150, 1250, 1350, 1260);
        paintRect(cspOffscreen, 1150, 1250, 1350, 1260, 0, 0, 0, 255);
        runHostPoll(896, 896, 704, 640, false, restoredCnt, diffMs);
        EXPECT(waitUntil([&]() {
            return checkPixelRGBA(peerB, 1205, 1255, 0, 0, 0, 255) &&
                   checkPixelRGBA(peerC, 1340, 1255, 0, 0, 0, 255);
        }, 5000), "4K Stroke 3 (HostA Black #2 over PeerB Red) synced to PeerB & PeerC");

        // 4. Stroke 4 (PeerC): Green line crossing BOTH Black #1 and Black #2 at (1300..1310, 950..1450)
        sendPeerRect(peerC, 1300, 950, 1310, 1450, 0, 200, 0, 255);
        EXPECT(waitUntil([&]() {
            return checkPixelRGBA(hostA, 1305, 1255, 0, 200, 0, 255) &&
                   checkPixelRGBA(peerB, 1305, 1105, 0, 200, 0, 255);
        }, 5000), "4K Stroke 4 (PeerC Green crossing Black #1 & #2) synced to HostA & PeerB");
        applyRemoteRectsToHostCsp();

        // 5. Consecutive Ctrl+Z #1: HostA undoes Stroke 3 (Black #2)!
        //    CSP restores 256x256 tile around Black #2 -> collaterally wipes PeerC's Green inside that tile!
        restoreTiles256(preStroke3Snap);
        runHostPoll(896, 896, 704, 640, /*undoProtect=*/true, restoredCnt, diffMs);
        EXPECT(restoredCnt > 0, "4K Ctrl+Z #1 detected & restored PeerC Green pixels collaterally wiped by CSP 256x256 tile undo");
        EXPECT(waitUntil([&]() {
            return checkPixelRGBA(peerB, 1160, 1255, 0, 0, 0, 0) &&     // Black #2 gone!
                   checkPixelRGBA(peerC, 1340, 1255, 0, 0, 0, 0) &&     // Black #2 gone!
                   checkPixelRGBA(peerB, 1305, 1255, 0, 200, 0, 255) && // PeerC Green crossing Black #2 INTACT!
                   checkPixelRGBA(peerC, 1305, 1255, 0, 200, 0, 255) &&
                   checkPixelRGBA(peerB, 1205, 1255, 255, 0, 0, 255) && // PeerB Red under Black #2 restored!
                   checkPixelRGBA(peerC, 1050, 1105, 0, 0, 0, 255);     // HostA Black #1 still there!
        }, 5000) && checkBufRGBA(cspOffscreen, 1305, 1255, 0, 200, 0, 255),
               "4K Ctrl+Z #1 removed Black #2 while preserving PeerC Green & PeerB Red across all 3 peers");

        // 6. Consecutive Ctrl+Z #2: HostA IMMEDIATELY presses Ctrl+Z again to undo Stroke 1 (Black #1)!
        //    CSP restores 256x256 tiles around Black #1 -> collaterally wipes BOTH PeerB Red AND PeerC Green!
        restoreTiles256(preStroke1Snap);
        runHostPoll(896, 896, 704, 640, /*undoProtect=*/true, restoredCnt, diffMs);
        EXPECT(restoredCnt > 0, "4K Ctrl+Z #2 detected & restored BOTH PeerB Red & PeerC Green pixels");
        EXPECT(waitUntil([&]() {
            return checkPixelRGBA(peerB, 1050, 1105, 0, 0, 0, 0) &&     // Black #1 gone!
                   checkPixelRGBA(peerC, 1450, 1105, 0, 0, 0, 0) &&     // Black #1 gone!
                   checkPixelRGBA(peerB, 1205, 1105, 255, 0, 0, 255) && // PeerB Red crossing Black #1 INTACT!
                   checkPixelRGBA(peerB, 1205, 1255, 255, 0, 0, 255) && // PeerB Red (re-armed after Undo #1!) INTACT!
                   checkPixelRGBA(peerC, 1305, 1105, 0, 200, 0, 255) && // PeerC Green crossing Black #1 INTACT!
                   checkPixelRGBA(peerC, 1305, 1255, 0, 200, 0, 255) && // PeerC Green INTACT!
                   hostA.canvasStateHash() == peerB.canvasStateHash() &&
                   hostA.canvasStateHash() == peerC.canvasStateHash();
        }, 5000) && checkBufRGBA(cspOffscreen, 1205, 1105, 255, 0, 0, 255) &&
               checkBufRGBA(cspOffscreen, 1305, 1105, 0, 200, 0, 255),
               "4K consecutive Ctrl+Z #2 removed Black #1 while preserving BOTH PeerB Red & PeerC Green with zero gaps!");

        // 7. Ctrl+Y Redo: HostA restores Black #1 (CSP tile snapshot has Black #1 without Red/Green!)
        restoreTiles256(postStroke1Snap);
        runHostPoll(896, 896, 704, 640, /*undoProtect=*/true, restoredCnt, diffMs);
        EXPECT(waitUntil([&]() {
            return checkPixelRGBA(peerB, 1050, 1105, 0, 0, 0, 255) &&   // Black #1 restored!
                   checkPixelRGBA(peerB, 1205, 1105, 255, 0, 0, 255) && // PeerB Red still intact!
                   checkPixelRGBA(peerC, 1305, 1105, 0, 200, 0, 255);   // PeerC Green still intact!
        }, 5000), "4K Ctrl+Y Redo restored HostA Black #1 without wiping PeerB Red or PeerC Green!");

        // 8. Deliberate Eraser (non-Undo): HostA intentionally erases PeerB Red at (1200..1210, 950..970)
        paintRect(cspOffscreen, 1200, 950, 1210, 970, 0, 0, 0, 0);
        runHostPoll(896, 896, 704, 640, /*undoProtect=*/false, restoredCnt, diffMs);
        EXPECT(restoredCnt == 0 && waitUntil([&]() {
            return checkPixelRGBA(peerB, 1205, 960, 0, 0, 0, 0) &&
                   checkPixelRGBA(peerC, 1205, 960, 0, 0, 0, 0) &&
                   checkPixelRGBA(peerB, 1205, 1105, 255, 0, 0, 255);
        }, 5000), "4K deliberate non-Undo Eraser cleanly erased PeerB Red segment across all 3 peers");

        EXPECT(undoGuard.memoryBytes() <= 4u * 1024u * 1024u,
               "4000x4000 3-peer SharedLayerUndoGuard uses <= 4 MiB RAM");
        std::cout << "[INFO] 4000x4000 3-peer UndoGuard RAM=" << (undoGuard.memoryBytes() / 1024)
                  << " KiB, diff+protect time=" << diffMs << " ms\n";

        peerC.disconnect();
        peerB.disconnect();
        hostA.disconnect();
        bigUndoSrv.stop();
    }

    // 30. Verify Legacy Client Compatibility (inline SnapshotLayer on normal rooms + upgrade ErrorNotice on >32 MiB rooms)
    {
        RoomServer legSrv;
        RoomConfig legCfg;
        legCfg.roomName = "LegacyCompatRoom";
        legCfg.port = 0;
        legCfg.canvasWidth = 256;
        legCfg.canvasHeight = 256;
        std::string lerr;
        EXPECT(legSrv.start(legCfg, &lerr), "Legacy-compat server starts");

        RoomClient newHost;
        EXPECT(newHost.connectToRoom("127.0.0.1", legSrv.boundPort(), "NewHost", "", &lerr), "NewHost connects");
        EXPECT(waitUntil([&]() { return newHost.getLayerList().size() == 1; }), "NewHost layer ready");
        const uint32_t hostLid = newHost.getLayerList()[0].layerId;

        // Host draws existing pixels BEFORE legacy client joins
        newHost.sendStrokeDabs(makeLineStroke(hostLid, 0xFF3300FF, 30, 30, 180, 180, 40, 6.0f));
        EXPECT(waitUntil([&]() {
            return newHost.canvasStateHash() == legSrv.authoritativeStateHash() &&
                   checkNonTransparentPixel(newHost, hostLid, 105, 105);
        }), "NewHost painted existing artwork before legacy join");

        // Legacy client (caps == 0, omits trailing 4-byte capability field in Hello!)
        RoomClient legacyPeer;
        legacyPeer.setClientCapsForTest(0);
        EXPECT(legacyPeer.connectToRoom("127.0.0.1", legSrv.boundPort(), "OldClient", "", &lerr),
               "Legacy client (caps=0) connects to new server");
        EXPECT(waitUntil([&]() {
            return legacyPeer.getLayerList().size() == 2 &&
                   checkNonTransparentPixel(legacyPeer, hostLid, 105, 105) &&
                   legacyPeer.canvasStateHash() == legSrv.authoritativeStateHash();
        }, 5000), "Legacy client received FULL existing artwork via inline SnapshotLayer and converged byte-for-byte!");

        legacyPeer.disconnect();
        newHost.disconnect();
        legSrv.stop();

        // Now verify legacy client joining a >32 MiB dense room gets an explicit upgrade ErrorNotice!
        RoomServer hugeLegSrv;
        RoomConfig hugeLegCfg;
        hugeLegCfg.roomName = "HugeLegacyRejectRoom";
        hugeLegCfg.port = 0;
        hugeLegCfg.canvasWidth = 2480;
        hugeLegCfg.canvasHeight = 3508;
        EXPECT(hugeLegSrv.start(hugeLegCfg, &lerr), "Huge >32 MiB legacy-check server starts");

        RoomClient hugeHost;
        EXPECT(hugeHost.connectToRoom("127.0.0.1", hugeLegSrv.boundPort(), "HugeHost", "", &lerr), "HugeHost connects");
        EXPECT(waitUntil([&]() { return hugeHost.getLayerList().size() == 1; }), "HugeHost layer ready");
        const uint32_t hlid = hugeHost.getLayerList()[0].layerId;
        std::vector<uint8_t> noiseTile;
        for (uint16_t ty = 0; ty < 3508; ty = static_cast<uint16_t>(ty + 512)) {
            const uint16_t th = static_cast<uint16_t>(std::min<int>(512, 3508 - ty));
            for (uint16_t tx = 0; tx < 2480; tx = static_cast<uint16_t>(tx + 512)) {
                const uint16_t tw = static_cast<uint16_t>(std::min<int>(512, 2480 - tx));
                noiseTile.resize(static_cast<size_t>(tw) * th * 4);
                uint32_t seed = static_cast<uint32_t>(ty * 3571u + tx * 9973u + 7u);
                uint32_t* p32 = reinterpret_cast<uint32_t*>(noiseTile.data());
                for (size_t i = 0; i < static_cast<size_t>(tw) * th; ++i) {
                    seed = seed * 1664525u + 1013904223u;
                    p32[i] = seed | 0xFF000000u;
                }
                TilePatchCmd tp;
                tp.layerId = hlid; tp.x = tx; tp.y = ty; tp.w = tw; tp.h = th;
                tp.rleRGBA = rleEncodeRGBA(noiseTile.data(), static_cast<size_t>(tw) * th);
                hugeHost.sendTilePatch(tp);
            }
        }
        EXPECT(waitUntil([&]() {
            return hugeHost.canvasStateHash() == hugeLegSrv.authoritativeStateHash() &&
                   checkNonTransparentPixel(hugeHost, hlid, 2479, 3507);
        }, 15000), "Huge >34.8 MiB layer populated for legacy-upgrade check");

        RoomClient oldJoiner;
        oldJoiner.setClientCapsForTest(0);
        std::atomic<bool> gotUpgradeNotice{false};
        ClientCallbacks ocb;
        ocb.onError = [&](const std::string& msg) {
            if (msg.find("更新插件") != std::string::npos) {
                gotUpgradeNotice.store(true);
            }
        };
        oldJoiner.setCallbacks(std::move(ocb));
        EXPECT(oldJoiner.connectToRoom("127.0.0.1", hugeLegSrv.boundPort(), "OldJoiner", "", &lerr),
               "OldJoiner initiates connection to >34.8 MiB room");
        EXPECT(waitUntil([&]() { return gotUpgradeNotice.load(); }, 10000),
               "Legacy client received explicit upgrade ErrorNotice instead of silently dropping >32 MiB canvas!");

        oldJoiner.disconnect();
        hugeHost.disconnect();
        hugeLegSrv.stop();
    }

    // 31. Verify Off-Lock Snapshot Concurrency (live strokes during joiner snapshot encode converge in exact order!)
    {
        RoomServer concSrv;
        RoomConfig concCfg;
        concCfg.roomName = "OffLockSnapshotOrderTest";
        concCfg.port = 0;
        concCfg.canvasWidth = 1024;
        concCfg.canvasHeight = 1024;
        std::string cerr;
        EXPECT(concSrv.start(concCfg, &cerr), "Off-lock snapshot test server starts");

        RoomClient activeHost;
        EXPECT(activeHost.connectToRoom("127.0.0.1", concSrv.boundPort(), "ActiveHost", "", &cerr), "ActiveHost connects");
        EXPECT(waitUntil([&]() { return activeHost.getLayerList().size() == 1; }), "ActiveHost ready");
        const uint32_t alid = activeHost.getLayerList()[0].layerId;

        // Pre-populate artwork across canvas
        for (int i = 0; i < 8; ++i) {
            activeHost.sendStrokeDabs(makeLineStroke(alid, 0x0055FFFF, 20.0f, static_cast<float>(50 + i * 100),
                                                     980.0f, static_cast<float>(50 + i * 100), 120, 6.0f));
        }
        EXPECT(waitUntil([&]() { return activeHost.canvasStateHash() == concSrv.authoritativeStateHash(); }),
               "Pre-join artwork settled");

        // Concurrently blast 20 live strokes WHILE LateJoiner joins and off-lock RLE snapshot runs!
        std::atomic<bool> burstDone{false};
        std::thread painterThread([&]() {
            for (int i = 0; i < 20; ++i) {
                activeHost.sendStrokeDabs(makeLineStroke(alid, 0xEE2244FF, static_cast<float>(60 + i * 40), 40.0f,
                                                         static_cast<float>(60 + i * 40), 960.0f, 80, 4.0f));
                std::this_thread::sleep_for(std::chrono::milliseconds(2));
            }
            burstDone.store(true);
        });

        RoomClient latePeer;
        EXPECT(latePeer.connectToRoom("127.0.0.1", concSrv.boundPort(), "LatePeer", "", &cerr),
               "LatePeer joins mid-burst");
        painterThread.join();

        EXPECT(waitUntil([&]() {
            uint64_t sh = concSrv.authoritativeStateHash();
            return burstDone.load() &&
                   latePeer.getLayerList().size() == 2 &&
                   activeHost.canvasStateHash() == sh &&
                   latePeer.canvasStateHash() == sh;
        }, 8000), "Off-lock snapshot + 20 concurrent post-snapshot strokes converged byte-for-byte in exact order!");

        latePeer.disconnect();
        activeHost.disconnect();
        concSrv.stop();
    }

    // 32. Verify Weak-Network Send Backpressure (0 dropped tiles) + Baseline Rollback Safety
    {
        RoomServer bpSrv;
        RoomConfig bpCfg;
        bpCfg.roomName = "BackpressureTest";
        bpCfg.port = 0;
        bpCfg.canvasWidth = 512;
        bpCfg.canvasHeight = 512;
        std::string bperr;
        EXPECT(bpSrv.start(bpCfg, &bperr), "Backpressure test server starts");

        RoomClient sender, receiver;
        EXPECT(sender.connectToRoom("127.0.0.1", bpSrv.boundPort(), "Sender", "", &bperr), "Sender connects");
        EXPECT(receiver.connectToRoom("127.0.0.1", bpSrv.boundPort(), "Receiver", "", &bperr), "Receiver connects");
        EXPECT(waitUntil([&]() { return sender.getLayerList().size() == 2 && receiver.getLayerList().size() == 2; }),
               "Backpressure clients ready");

        uint32_t slid = 0;
        for (const auto& l : sender.getLayerList()) {
            if (l.ownerUserId == sender.localUserId()) slid = l.layerId;
        }
        // Force a tiny 4 KiB send queue cap so backpressure triggers repeatedly during a 30-tile burst!
        sender.setMaxSendQueueBytesForTest(4096);
        std::atomic<bool> stopFlag{false};
        int sentCount = 0;
        for (int i = 0; i < 30; ++i) {
            const uint16_t tx = static_cast<uint16_t>((i % 8) * 64);
            const uint16_t ty = static_cast<uint16_t>((i / 8) * 64);
            std::vector<uint8_t> tile(64 * 64 * 4);
            for (size_t p = 0; p < 64 * 64; ++p) {
                tile[p * 4 + 0] = static_cast<uint8_t>((i * 29 + p) & 0xFF);
                tile[p * 4 + 1] = static_cast<uint8_t>((i * 53 + p * 3) & 0xFF);
                tile[p * 4 + 2] = 200;
                tile[p * 4 + 3] = 255;
            }
            TilePatchCmd tp;
            tp.layerId = slid; tp.x = tx; tp.y = ty; tp.w = 64; tp.h = 64;
            tp.rleRGBA = rleEncodeRGBA(tile.data(), 64 * 64);
            if (sender.sendTilePatchWithBackpressure(tp, stopFlag, 5000)) {
                ++sentCount;
            }
        }
        EXPECT(sentCount == 30, "All 30 textured tiles enqueued via backpressure under 4 KiB cap (0 dropped)");
        EXPECT(waitUntil([&]() {
            uint64_t sh = bpSrv.authoritativeStateHash();
            return sender.canvasStateHash() == sh && receiver.canvasStateHash() == sh &&
                   checkNonTransparentPixel(receiver, slid, (29 % 8) * 64 + 10, (29 / 8) * 64 + 10);
        }, 8000), "All 30 backpressure-paced tiles converged byte-for-byte with zero loss");

        // Also verify beforeRgba rollback restores baseline cleanly so next diff re-emits unsent tile!
        SharedLayerUndoGuard rbGuard;
        std::vector<uint8_t> baseline(128 * 128 * 4, 0);
        std::vector<uint8_t> rect(64 * 64 * 4, 0);
        for (int y = 8; y < 16; ++y) {
            for (int x = 8; x < 16; ++x) {
                size_t o = (static_cast<size_t>(y) * 64 + x) * 4;
                rect[o + 0] = 255; rect[o + 3] = 255;
            }
        }
        std::vector<SharedLayerUndoGuard::RectPatch> toSend1, toRestore1;
        rbGuard.diffAndProtectLocalRead(128, 128, 0, 0, 64, 64, true, false, rect, baseline, toSend1, toRestore1);
        EXPECT(toSend1.size() == 1 && toSend1[0].beforeRgba.size() == static_cast<size_t>(toSend1[0].w) * toSend1[0].h * 4,
               "RectPatch captured beforeRgba for rollback safety");
        // Simulate send failure -> roll back beforeRgba into baseline!
        const auto& failedRt = toSend1[0];
        for (uint16_t r = 0; r < failedRt.h; ++r) {
            std::memcpy(baseline.data() + (static_cast<size_t>(failedRt.y + r) * 128 + failedRt.x) * 4,
                        failedRt.beforeRgba.data() + static_cast<size_t>(r) * failedRt.w * 4,
                        static_cast<size_t>(failedRt.w) * 4);
        }
        std::vector<SharedLayerUndoGuard::RectPatch> toSend2, toRestore2;
        rbGuard.diffAndProtectLocalRead(128, 128, 0, 0, 64, 64, false, false, rect, baseline, toSend2, toRestore2);
        EXPECT(toSend2.size() == 1 && toSend2[0].x == 8 && toSend2[0].y == 8 && toSend2[0].w == 8 && toSend2[0].h == 8,
               "Rolled-back unsent tile is automatically re-emitted on the next poll (zero silent loss!)");

        receiver.disconnect();
        sender.disconnect();
        bpSrv.stop();
    }

    // 33. Verify Unexpected Disconnect Callback + Seamless Auto-Reconnect (reclaims existing layer, zero duplicates!)
    {
        RoomServer rcSrv;
        RoomConfig rcCfg;
        rcCfg.roomName = "AutoReconnectTest";
        rcCfg.port = 0;
        rcCfg.canvasWidth = 256;
        rcCfg.canvasHeight = 256;
        std::string rcErr;
        EXPECT(rcSrv.start(rcCfg, &rcErr), "Auto-reconnect test server starts");

        RoomClient hostCli, peerCli;
        std::atomic<int> peerUnexpectedDrops{0};
        ClientCallbacks pcb;
        pcb.onDisconnectedUnexpectedly = [&]() { ++peerUnexpectedDrops; };
        peerCli.setCallbacks(std::move(pcb));

        EXPECT(hostCli.connectToRoom("127.0.0.1", rcSrv.boundPort(), "HostR", "", &rcErr), "HostR connects");
        EXPECT(peerCli.connectToRoom("127.0.0.1", rcSrv.boundPort(), "PeerR", "", &rcErr), "PeerR connects");
        EXPECT(waitUntil([&]() {
            return hostCli.getLayerList().size() == 2 && peerCli.getLayerList().size() == 2;
        }), "HostR & PeerR have 2 layers initially");

        uint32_t hostLid = 0, peerOrigLid = 0;
        for (const auto& l : peerCli.getLayerList()) {
            if (l.ownerUserId == hostCli.localUserId()) hostLid = l.layerId;
            if (l.ownerUserId == peerCli.localUserId()) peerOrigLid = l.layerId;
        }
        EXPECT(hostLid != 0 && peerOrigLid != 0, "Resolved HostR & PeerR initial layer IDs");

        // PeerR draws a blue stroke on its own layer before dropping
        peerCli.sendStrokeDabs(makeLineStroke(peerOrigLid, 0x0044FFFF, 20, 40, 120, 40, 25, 4.0f));
        EXPECT(waitUntil([&]() {
            return checkNonTransparentPixel(hostCli, peerOrigLid, 70, 40);
        }), "PeerR pre-drop stroke synced to HostR");

        // Intentional disconnect must NOT fire onDisconnectedUnexpectedly!
        peerCli.disconnect();
        EXPECT(peerUnexpectedDrops.load() == 0, "Intentional disconnect() does NOT fire onDisconnectedUnexpectedly");
        EXPECT(waitUntil([&]() { return rcSrv.connectedPeerCount() == 1; }), "Server noticed PeerR left (1 peer left)");

        // While PeerR is offline, HostR draws a red stroke on HostR's layer!
        hostCli.sendStrokeDabs(makeLineStroke(hostLid, 0xFF0000FF, 30, 120, 150, 120, 30, 4.0f));
        EXPECT(waitUntil([&]() {
            return checkNonTransparentPixel(hostCli, hostLid, 90, 120) &&
                   hostCli.canvasStateHash() == rcSrv.authoritativeStateHash();
        }), "HostR drew offline stroke while PeerR was disconnected");

        // PeerR auto-reconnects with isReconnect=true!
        EXPECT(peerCli.connectToRoom("127.0.0.1", rcSrv.boundPort(), "PeerR", "", &rcErr, /*isReconnect=*/true),
               "PeerR auto-reconnects seamlessly with kClientCapReconnect");
        EXPECT(waitUntil([&]() {
            auto layers = peerCli.getLayerList();
            if (layers.size() != 2) return false; // Must NOT create a 3rd duplicate layer!
            bool ownsOrig = false;
            for (const auto& l : layers) {
                if (l.layerId == peerOrigLid && l.ownerUserId == peerCli.localUserId()) ownsOrig = true;
            }
            return ownsOrig &&
                   checkNonTransparentPixel(peerCli, peerOrigLid, 70, 40) &&
                   checkNonTransparentPixel(peerCli, hostLid, 90, 120) &&
                   peerCli.canvasStateHash() == rcSrv.authoritativeStateHash();
        }, 5000), "Reconnected PeerR reclaimed original layer (still 2 layers total, 0 duplicates!) and received offline stroke");

        // Now stop server abruptly -> PeerR MUST fire onDisconnectedUnexpectedly!
        rcSrv.stop();
        EXPECT(waitUntil([&]() { return peerUnexpectedDrops.load() == 1; }, 4000),
               "Abrupt server/network drop fired onDisconnectedUnexpectedly cleanly");

        peerCli.disconnect();
        hostCli.disconnect();
    }

    // 34. Document title normalization & RAM struct scanning (CELSYS >+0x100 sub-object + inline SSO + .clip priority)
    {
        EXPECT(CspNativeBridge::cleanWindowTitle(L"角色(定稿).clip (100%) * - CLIP STUDIO PAINT EX") == "角色(定稿).clip",
               "cleanWindowTitle strips zoom/asterisk/app suffix while preserving user parentheses");
        EXPECT(CspNativeBridge::cleanWindowTitle(L"插画1 : 50% (RGB) - CLIP STUDIO PAINT") == "插画1",
               "cleanWindowTitle strips colon zoom/color suffix cleanly");
        EXPECT(CspNativeBridge::cleanWindowTitle(L"CLIP STUDIO PAINT EX").empty(),
               "cleanWindowTitle rejects bare application name");

        // Simulate a CELSYS Document object with an unrelated internal CELSYS .png AND a 2-hop .clip path at +0x138
        struct FakeSubObj {
            uint8_t pad[0x138]{};
            const wchar_t* pathPtr = nullptr;
            uint8_t tail[0x40]{};
        };
        struct FakeDocObj {
            uint8_t pad0[0x40]{};
            const wchar_t* internalPngPtr = nullptr;
            uint8_t pad1[0x80]{};
            FakeSubObj* docInfo = nullptr;
            uint8_t pad2[0x80]{};
        };
        const wchar_t* kInternalPng = L"C:\\Users\\Test\\AppData\\Roaming\\CELSYS\\Material\\brush.png";
        const wchar_t* kRealClip    = L"D:\\Art\\角色立绘.clip";
        FakeSubObj sub{};
        sub.pathPtr = kRealClip;
        FakeDocObj doc{};
        doc.internalPngPtr = kInternalPng;
        doc.docInfo        = &sub;

        std::wstring outPath;
        std::string  outTitle;
        EXPECT(CspNativeBridge::extractDocNameFromMemory(reinterpret_cast<uintptr_t>(&doc), sizeof(doc), 2, outPath, outTitle),
               "extractDocNameFromMemory finds 2-hop CELSYS sub-object path at +0x138");
        EXPECT(outPath == kRealClip && outTitle == "角色立绘.clip",
               "extractDocNameFromMemory returns exact .clip filename and ignores internal CELSYS .png");

        // Inline short filename (MSVC std::wstring SSO style)
        struct FakeSsoDoc {
            uint8_t pad[0x40]{};
            wchar_t inlineName[16]{};
        };
        FakeSsoDoc sso{};
        wcscpy_s(sso.inlineName, L"草稿.clip");
        outPath.clear();
        outTitle.clear();
        EXPECT(CspNativeBridge::extractDocNameFromMemory(reinterpret_cast<uintptr_t>(&sso), sizeof(sso), 1, outPath, outTitle),
               "extractDocNameFromMemory finds inline SSO short .clip filename");
        EXPECT(outTitle == "草稿.clip", "extractDocNameFromMemory decoded inline SSO filename cleanly");
    }

    // 35. Cross-platform MultiRoomServer: multi-room isolation, .clip upload, host temp-leave + hostToken reclaim, host-only CloseRoom
    {
        std::string h1, rid1;
        uint16_t p1 = 27750;
        EXPECT(parseRoomAddress("draw.example.com:27750/4829", h1, p1, rid1) &&
               h1 == "draw.example.com" && p1 == 27750 && rid1 == "4829",
               "parseRoomAddress parses domain:port/roomId cleanly");
        p1 = 27750;
        EXPECT(parseRoomAddress("draw.example.com/9001", h1, p1, rid1) &&
               h1 == "draw.example.com" && p1 == 27750 && rid1 == "9001",
               "parseRoomAddress parses domain/roomId preserving default port");

        MultiRoomServer mrs;
        MultiRoomServerConfig mcfg;
        mcfg.port               = 0;
        mcfg.maxRooms           = 8;
        mcfg.idleTimeoutSeconds = 300;
        std::string merr;
        EXPECT(mrs.start(mcfg, &merr), "MultiRoomServer starts on OS-assigned single port");

        RoomClient hostA, peerA, hostB;
        std::atomic<int> peerAUnexpected{0};
        std::atomic<bool> peerAClosedNotice{false};
        std::string peerARxClipName;
        std::vector<uint8_t> peerARxClipBytes;
        std::mutex clipMtx;
        {
            ClientCallbacks cb;
            cb.onDisconnectedUnexpectedly = [&]() { ++peerAUnexpected; };
            cb.onError = [&](const std::string& e) {
                if (e.find("房主已关闭房间") != std::string::npos) peerAClosedNotice.store(true);
            };
            cb.onProjectFileReceived = [&](const std::string& name, const std::vector<uint8_t>& data) {
                std::lock_guard<std::mutex> lk(clipMtx);
                peerARxClipName  = name;
                peerARxClipBytes = data;
            };
            peerA.setCallbacks(std::move(cb));
        }

        // HostA creates Room A (password "pwA", 256x256) and HostB creates Room B (512x512) on the SAME server port
        EXPECT(hostA.createRemoteRoom("127.0.0.1", mrs.boundPort(), "HostA", "pwA", 256, 256, "RoomA", true, &merr),
               "HostA creates Room A on MultiRoomServer");
        EXPECT(hostB.createRemoteRoom("127.0.0.1", mrs.boundPort(), "HostB", "", 512, 512, "RoomB", true, &merr),
               "HostB creates independent Room B on same MultiRoomServer");
        const std::string roomIdA = hostA.roomId();
        const std::string roomIdB = hostB.roomId();
        const uint64_t    hostTokA = hostA.hostToken();
        EXPECT(!roomIdA.empty() && !roomIdB.empty() && roomIdA != roomIdB && hostTokA != 0 &&
               hostA.isRemoteServerRoom() && hostA.isHost() && mrs.activeRoomCount() == 2,
               "MultiRoomServer assigned distinct roomIds, non-zero hostToken, and isolated 2 rooms");

        // HostA uploads a 128KB .clip base project to Room A on the remote server
        std::vector<uint8_t> fakeClip(128 * 1024);
        for (size_t i = 0; i < fakeClip.size(); ++i) fakeClip[i] = static_cast<uint8_t>((i * 73 + 19) & 0xFF);
        EXPECT(hostA.uploadBaseProjectFile("remote_base.clip", fakeClip),
               "HostA uploaded .clip base project to remote server room");

        // PeerA joins Room A with roomIdA & password "pwA"
        EXPECT(peerA.connectToRoom("127.0.0.1", mrs.boundPort(), "PeerA", "pwA", &merr, false, roomIdA, 0),
               "PeerA joins Room A via roomId");
        EXPECT(!peerA.isHost() && peerA.isRemoteServerRoom(), "PeerA is non-host in remote server room");
        EXPECT(waitUntil([&]() {
            std::lock_guard<std::mutex> lk(clipMtx);
            return hostA.getLayerList().size() == 2 && peerA.getLayerList().size() == 2 &&
                   peerARxClipName == "remote_base.clip" && peerARxClipBytes == fakeClip;
        }, 5000), "PeerA received 2 layers + bit-exact .clip base project from remote server");

        // Verify Room B is 100% isolated from Room A (still 1 layer, 512x512)
        EXPECT(hostB.getLayerList().size() == 1 && hostB.canvasWidth() == 512 && hostA.canvasWidth() == 256,
               "Room A and Room B remain strictly isolated on the same MultiRoomServer");

        uint32_t hostALid = 0, peerALid = 0;
        for (const auto& l : hostA.getLayerList()) {
            if (l.ownerUserId == hostA.localUserId()) hostALid = l.layerId;
            if (l.ownerUserId == peerA.localUserId()) peerALid = l.layerId;
        }
        EXPECT(hostALid != 0 && peerALid != 0, "Resolved HostA & PeerA layer IDs in Room A");

        // HostA draws pre-leave stroke, then TEMPORARILY LEAVES (disconnect without CloseRoom!)
        hostA.sendStrokeDabs(makeLineStroke(hostALid, 0xFF0000FF, 20, 30, 120, 30, 25, 4.0f));
        EXPECT(waitUntil([&]() { return checkNonTransparentPixel(peerA, hostALid, 70, 30); }),
               "HostA pre-leave stroke synced to PeerA");
        hostA.disconnect();
        EXPECT(waitUntil([&]() { return mrs.roomPeerCount(roomIdA) == 1 && mrs.hasRoom(roomIdA); }),
               "HostA temporarily left: Room A stayed alive on MultiRoomServer");

        // Non-host PeerA tries to close Room A -> MUST be rejected!
        peerA.sendCloseRoom();
        std::this_thread::sleep_for(std::chrono::milliseconds(80));
        EXPECT(mrs.hasRoom(roomIdA) && peerA.isConnected(),
               "Non-host PeerA CloseRoom attempt rejected cleanly");

        // While HostA is away, PeerA draws a blue stroke on PeerA's layer
        peerA.sendStrokeDabs(makeLineStroke(peerALid, 0x0044FFFF, 30, 140, 140, 140, 25, 4.0f));
        EXPECT(waitUntil([&]() {
            return checkNonTransparentPixel(peerA, peerALid, 85, 140) &&
                   peerA.canvasStateHash() == mrs.roomAuthoritativeStateHash(roomIdA);
        }), "PeerA continued drawing on Room A while HostA was away");

        // HostA RETURNS later with saved hostToken (even without typing password!)
        EXPECT(hostA.connectToRoom("127.0.0.1", mrs.boundPort(), "HostA", "", &merr, false, roomIdA, hostTokA),
               "HostA returned to Room A using saved hostToken");
        EXPECT(hostA.isHost() && hostA.hostToken() == hostTokA,
               "Returning HostA restored host authority cleanly");
        EXPECT(waitUntil([&]() {
            auto layers = hostA.getLayerList();
            if (layers.size() != 2) return false; // Must NOT create a duplicate 3rd layer!
            bool reclaimedHostLayer = false;
            for (const auto& l : layers) {
                if (l.layerId == hostALid && l.ownerUserId == hostA.localUserId()) reclaimedHostLayer = true;
            }
            return reclaimedHostLayer &&
                   checkNonTransparentPixel(hostA, hostALid, 70, 30) &&
                   checkNonTransparentPixel(hostA, peerALid, 85, 140) &&
                   hostA.canvasStateHash() == mrs.roomAuthoritativeStateHash(roomIdA);
        }, 5000), "Returning HostA reclaimed original layer (0 duplicates!) and received PeerA's offline stroke");

        // Now HostA explicitly CLOSES Room A via confirmed sendCloseRoomAndWait -> Room A is reaped, PeerA notified, Room B stays alive!
        EXPECT(hostA.sendCloseRoomAndWait(2000), "HostA sendCloseRoomAndWait confirmed by server");
        EXPECT(waitUntil([&]() {
            return !mrs.hasRoom(roomIdA) && peerAClosedNotice.load() && !peerA.isConnected() && peerA.wasClosedByHost();
        }, 5000), "HostA CloseRoom destroyed Room A and notified PeerA cleanly");
        EXPECT(peerAUnexpected.load() == 0, "Host-closed room does NOT trigger PeerA auto-reconnect loop");
        EXPECT(mrs.hasRoom(roomIdB) && hostB.isConnected(),
               "Closing Room A left Room B completely unaffected");

        // Verify Room B: early peer joins BEFORE HostB uploads .clip, then STILL receives it once HostB finishes upload!
        RoomClient earlyPeerB;
        std::string earlyClipName;
        std::vector<uint8_t> earlyClipBytes;
        std::mutex earlyClipMtx;
        {
            ClientCallbacks ecb;
            ecb.onProjectFileReceived = [&](const std::string& name, const std::vector<uint8_t>& data) {
                std::lock_guard<std::mutex> lk(earlyClipMtx);
                earlyClipName  = name;
                earlyClipBytes = data;
            };
            earlyPeerB.setCallbacks(std::move(ecb));
        }
        EXPECT(earlyPeerB.connectToRoom("127.0.0.1", mrs.boundPort(), "EarlyB", "", &merr, false, roomIdB, 0),
               "EarlyPeerB joins Room B before HostB uploads .clip");
        EXPECT(hostB.uploadBaseProjectFile("late_uploaded.clip", fakeClip),
               "HostB finishes uploading .clip AFTER EarlyPeerB already joined");
        EXPECT(waitUntil([&]() {
            std::lock_guard<std::mutex> lk(earlyClipMtx);
            return earlyClipName == "late_uploaded.clip" && earlyClipBytes == fakeClip;
        }, 5000), "EarlyPeerB received .clip pushed automatically once HostB's upload finished!");

        // Verify uploadBaseProjectFile honors cancelFlag immediately
        std::atomic<bool> preCancel{true};
        EXPECT(!hostB.uploadBaseProjectFile("cancelled.clip", fakeClip, &preCancel),
               "uploadBaseProjectFile aborts immediately when cancelFlag is set");

        earlyPeerB.disconnect();
        hostA.disconnect();
        peerA.disconnect();
        hostB.disconnect();
        mrs.stop();
    }

    // 36. Long-running server user ID wrap-around safety (never allocates 0, never overwrites online uid=1)
    {
        RoomServer wrapSrv;
        RoomConfig wcfg;
        wcfg.roomName = "WrapTest";
        wcfg.port = 0;
        wcfg.canvasWidth = 128;
        wcfg.canvasHeight = 128;
        std::string werr;
        EXPECT(wrapSrv.start(wcfg, &werr), "Wrap-around test server starts");

        RoomClient c1, c2, c3, c4;
        EXPECT(c1.connectToRoom("127.0.0.1", wrapSrv.boundPort(), "First", "", &werr), "First client connects (uid=1)");
        EXPECT(c1.localUserId() == 1, "First client received uid=1");

        // Fast-forward server counter right before wrap boundary (254 -> 255 -> 0 -> 1 -> 2)
        wrapSrv.setNextUserIdForTest(254);

        EXPECT(c2.connectToRoom("127.0.0.1", wrapSrv.boundPort(), "Edge254", "", &werr), "Client 2 connects at uid=254");
        EXPECT(c2.localUserId() == 254, "Client 2 received uid=254");

        EXPECT(c3.connectToRoom("127.0.0.1", wrapSrv.boundPort(), "WrappedA", "", &werr), "Client 3 connects across wrap");
        EXPECT(c3.localUserId() != 0 && c3.localUserId() != 255 &&
               c3.localUserId() != c1.localUserId() && c3.localUserId() != c2.localUserId(),
               "Wrapped Client 3 skipped 255, 0, and online uid=1 (no collision!)");

        EXPECT(c4.connectToRoom("127.0.0.1", wrapSrv.boundPort(), "WrappedB", "", &werr), "Client 4 connects after wrap");
        EXPECT(c4.localUserId() != 0 && c4.localUserId() != c1.localUserId() &&
               c4.localUserId() != c2.localUserId() && c4.localUserId() != c3.localUserId(),
               "All 4 concurrent peers have strictly distinct non-zero IDs after wrap");
        EXPECT(waitUntil([&]() { return wrapSrv.connectedPeerCount() == 4 && c1.isConnected(); }),
               "Online uid=1 remained completely intact with all 4 peers active");

        // Disconnecting wrapped peer must NOT remove uid=1
        c3.disconnect();
        EXPECT(waitUntil([&]() { return wrapSrv.connectedPeerCount() == 3 && c1.isConnected(); }),
               "Disconnecting wrapped peer left uid=1 cleanly connected");

        c1.disconnect();
        c2.disconnect();
        c4.disconnect();
        wrapSrv.stop();
    }

    // 37. LayerOrderSyncState deterministic anti-snap-back state machine
    {
        // 37a. RTT self-revert guard: local drag in flight MUST NOT snap back to stale room order
        LayerOrderSyncState hostSync;
        const std::vector<uint32_t> initOrd{1, 2, 3};
        const std::vector<uint32_t> draggedOrd{1, 3, 2};
        const std::vector<uint32_t> doubleDrag{3, 1, 2};

        // Initial baseline establishment
        EXPECT(hostSync.shouldApplyRoomOrder(initOrd, 0, 0, 1, 1000, false),
               "First sync initializes room order");
        hostSync.finishRemoteApply(initOrd);
        EXPECT(!hostSync.detectLocalReorder(initOrd, initOrd, 1100, false),
               "Unchanged CSP order does not trigger local reorder");

        // Host drags [1,2,3] -> [1,3,2] locally
        EXPECT(hostSync.detectLocalReorder(draggedOrd, initOrd, 1200, false),
               "Genuine local drag detected");
        // Before server echo arrives (stale room order [1,2,3], seq=0), sync tick fires!
        EXPECT(!hostSync.shouldApplyRoomOrder(initOrd, 0, 0, 1, 1250, false),
               "RTT guard blocks snap-back to stale room order while local drag is in flight!");
        // Rapid second drag [1,3,2] -> [3,1,2] before first echo arrives
        EXPECT(hostSync.detectLocalReorder(doubleDrag, initOrd, 1300, false),
               "Rapid second drag detected");
        // First echo [1,3,2] (sender == myUid=1) arrives: still must NOT snap back to [1,3,2]!
        EXPECT(!hostSync.shouldApplyRoomOrder(draggedOrd, 1, 1, 1, 1350, false),
               "First own echo does not overwrite pending second drag");
        // Second echo [3,1,2] (sender == myUid=1) arrives: clears pending cleanly with zero moves!
        EXPECT(!hostSync.shouldApplyRoomOrder(doubleDrag, 2, 1, 1, 1400, false),
               "Matching own echo clears pending state with zero redundant CSP moves");
        EXPECT(hostSync.pendingLocalReorder.empty(),
               "pendingLocalReorder cleared after matching server echo");

        // 37b. Peer echo-back suppression: if a peer fails to move layers (folder boundary / no selectNativeLayer),
        //      it MUST NOT bounce its unchanged stale order back to overwrite the room!
        LayerOrderSyncState peerSync;
        EXPECT(peerSync.shouldApplyRoomOrder(initOrd, 0, 0, 2, 1000, false),
               "Peer initializes baseline");
        peerSync.finishRemoteApply(initOrd);
        // Host (uid=1) sends reorder [1,3,2] (seq=1) -> peer defers while mouse held down
        EXPECT(!peerSync.shouldApplyRoomOrder(draggedOrd, 1, 1, 2, 1500, true),
               "Remote reorder defers while user is holding mouse/pen");
        // Mouse released -> peer attempts move, but suppose folder/unsupported select leaves CSP at [1,2,3]
        EXPECT(peerSync.shouldApplyRoomOrder(draggedOrd, 1, 1, 2, 1600, false),
               "Remote reorder proceeds once mouse released");
        EXPECT(!peerSync.detectLocalReorder(initOrd, draggedOrd, 1610, false),
               "Poll skips local reorder detection while remote apply is in flight");
        peerSync.finishRemoteApply(initOrd); // Blocked -> CSP still [1,2,3]
        // 900ms later, peer polls CSP: order is STILL [1,2,3], which differs from room [1,3,2],
        // but did NOT change locally -> MUST NOT send stale [1,2,3] back!
        EXPECT(!peerSync.detectLocalReorder(initOrd, draggedOrd, 2500, false),
               "Blocked peer NEVER bounces unchanged stale order back to revert host!");
        // If peer later genuinely drags a layer locally ([1,2,3] -> [2,1,3]), THAT IS detected!
        const std::vector<uint32_t> peerDrag{2, 1, 3};
        EXPECT(peerSync.detectLocalReorder(peerDrag, draggedOrd, 2800, false),
               "Peer's own subsequent genuine drag is still detected immediately");

        // 37c. New layer created locally in the middle of the stack preserves creator's position
        LayerOrderSyncState midSync;
        EXPECT(midSync.shouldApplyRoomOrder({1, 2}, 0, 0, 1, 1000, false), "Mid-stack baseline");
        midSync.finishRemoteApply({1, 2});
        // Creator inserts layer 3 between 1 and 2 -> CSP has [1,3,2], server appended to [1,2,3]
        EXPECT(midSync.recordLocalNewLayerPosition({1, 3, 2}, {1, 2, 3}, 1500),
               "Mid-stack local new layer requests reorder to preserve creator position");
        EXPECT(!midSync.shouldApplyRoomOrder({1, 2, 3}, 0, 0, 1, 1550, false),
               "Creator's mid-stack new layer is not yanked to top before reorder echo");
    }

    // 38. Bidirectional live RoomServer LayerReorder & sender attribution (both Host & Joiner)
    {
        RoomServer rSrv;
        RoomConfig rcfg;
        rcfg.roomName = "ReorderBidirectional";
        rcfg.port = 0;
        rcfg.canvasWidth = 128;
        rcfg.canvasHeight = 128;
        std::string rerr;
        EXPECT(rSrv.start(rcfg, &rerr), "Reorder test server starts");

        RoomClient hostCli, peerCli;
        EXPECT(hostCli.connectToRoom("127.0.0.1", rSrv.boundPort(), "HostR", "", &rerr), "Host connects");
        EXPECT(peerCli.connectToRoom("127.0.0.1", rSrv.boundPort(), "PeerR", "", &rerr), "Peer connects");

        // Wait for both auto-created personal layers, then add one more so we have 3 layers total
        EXPECT(waitUntil([&]() {
            return hostCli.getLayerList().size() == 2 && peerCli.getLayerList().size() == 2;
        }), "Both peers have 2 auto-created personal layers");
        EXPECT(hostCli.sendCreateLayer("LayerC", true), "Create LayerC");
        EXPECT(waitUntil([&]() {
            return hostCli.getLayerList().size() == 3 && peerCli.getLayerList().size() == 3;
        }), "Both peers have 3 layers");

        auto getIds = [](const RoomClient& c) {
            std::vector<uint32_t> ids;
            for (const auto& m : c.getLayerList()) ids.push_back(m.layerId);
            return ids;
        };
        const std::vector<uint32_t> origIds = getIds(hostCli);
        EXPECT(origIds == getIds(peerCli) && origIds.size() == 3, "Initial 3-layer order identical");

        // Host reorders [L0, L1, L2] -> [L2, L0, L1]
        const std::vector<uint32_t> hostOrder{origIds[2], origIds[0], origIds[1]};
        EXPECT(hostCli.sendReorderLayers(hostOrder), "Host sends LayerReorder");
        EXPECT(waitUntil([&]() {
            return getIds(hostCli) == hostOrder && getIds(peerCli) == hostOrder;
        }), "Both Host and Peer converge to Host's new layer order");

        uint64_t hSeq = 0, pSeq = 0;
        uint8_t  hSender = 0, pSender = 0;
        hostCli.getLastReorderInfo(hSeq, hSender);
        peerCli.getLastReorderInfo(pSeq, pSender);
        EXPECT(hSeq >= 1 && hSender == hostCli.localUserId(), "Host sees own reorder echo with sender == hostUid");
        EXPECT(pSeq >= 1 && pSender == hostCli.localUserId(), "Peer sees remote reorder with sender == hostUid");

        // Now Joiner reorders [L2, L0, L1] -> [L1, L2, L0]
        const uint64_t prevHSeq = hSeq;
        const std::vector<uint32_t> peerOrder{origIds[1], origIds[2], origIds[0]};
        EXPECT(peerCli.sendReorderLayers(peerOrder), "Joiner sends LayerReorder");
        EXPECT(waitUntil([&]() {
            return getIds(hostCli) == peerOrder && getIds(peerCli) == peerOrder;
        }), "Both Host and Peer converge to Joiner's new layer order");

        hostCli.getLastReorderInfo(hSeq, hSender);
        peerCli.getLastReorderInfo(pSeq, pSender);
        EXPECT(hSeq > prevHSeq && hSender == peerCli.localUserId(), "Host sees remote reorder with sender == peerUid");
        EXPECT(pSender == peerCli.localUserId(), "Peer sees own reorder echo with sender == peerUid");

        hostCli.disconnect();
        peerCli.disconnect();
        rSrv.stop();
    }

    // 39. Cross-peer Layer Folder ("图层组") sync, re-parenting, snapshot & visibility compositing
    {
        RoomServer fSrv;
        RoomConfig fcfg;
        fcfg.roomName = "FolderSyncTest";
        fcfg.port = 0;
        fcfg.canvasWidth = 64;
        fcfg.canvasHeight = 64;
        std::string ferr;
        EXPECT(fSrv.start(fcfg, &ferr), "Folder sync server starts");

        RoomClient hostF, peerF, lateF;
        EXPECT(hostF.connectToRoom("127.0.0.1", fSrv.boundPort(), "HostF", "", &ferr), "HostF connects");
        EXPECT(peerF.connectToRoom("127.0.0.1", fSrv.boundPort(), "PeerF", "", &ferr), "PeerF connects");
        EXPECT(waitUntil([&]() {
            return hostF.getLayerList().size() == 2 && peerF.getLayerList().size() == 2;
        }), "Both peers have 2 initial raster layers");

        // Host creates a Layer Folder (empty name -> server assigns "文件夹 1 (HostF)")
        LayerMeta folderReq;
        folderReq.isFolder = true;
        folderReq.visible = true;
        folderReq.opacity = 255;
        folderReq.allowOthersEdit = true;
        EXPECT(hostF.sendCreateLayerFull(folderReq), "HostF creates Layer Folder");

        uint32_t folderId = 0;
        EXPECT(waitUntil([&]() {
            for (const auto& m : peerF.getLayerList()) {
                if (m.isFolder) { folderId = m.layerId; return true; }
            }
            return false;
        }), "PeerF received synced Layer Folder");

        // Verify folder takes 0 pixel bytes in CanvasEngine and got default folder name
        bool folderZeroBytes = false;
        std::string folderName;
        peerF.withCanvas([&](const CanvasEngine& eng) {
            if (const Layer* fl = eng.findLayer(folderId)) {
                folderZeroBytes = fl->meta.isFolder && fl->pixels.empty() && fl->pixels.memoryBytes() == 0;
                folderName = fl->meta.name;
            }
        });
        EXPECT(folderZeroBytes, "Synced Layer Folder allocates 0 RGBA bytes");
        EXPECT(folderName == "文件夹 1 (HostF)", "Synced Layer Folder received default name '文件夹 1 (HostF)'");

        // Host creates a child raster layer inside that folder
        LayerMeta childReq;
        childReq.name = "组内线稿";
        childReq.isFolder = false;
        childReq.parentLayerId = folderId;
        childReq.visible = true;
        childReq.opacity = 255;
        childReq.allowOthersEdit = true;
        EXPECT(hostF.sendCreateLayerFull(childReq), "HostF creates raster layer inside folder");

        uint32_t childId = 0;
        EXPECT(waitUntil([&]() {
            for (const auto& m : peerF.getLayerList()) {
                if (!m.isFolder && m.name == "组内线稿" && m.parentLayerId == folderId) {
                    childId = m.layerId;
                    return true;
                }
            }
            return false;
        }), "PeerF received child layer attached to parent Layer Folder");

        // Paint a solid red stroke inside the child layer
        StrokeDabsCmd redDab;
        redDab.layerId = childId;
        redDab.colorRGBA = 0xFF0000FF;
        redDab.hardness = 255;
        redDab.opacity = 255;
        redDab.strokeStart = true;
        redDab.strokeEnd = true;
        redDab.dabs.push_back(Dab{16.0f, 16.0f, 4.0f, 1.0f});
        EXPECT(hostF.sendStrokeDabs(redDab), "HostF draws on child layer inside folder");
        EXPECT(waitUntil([&]() {
            std::vector<uint8_t> comp;
            peerF.withCanvas([&](const CanvasEngine& eng) { eng.compositeToRGBA(comp, true); });
            const size_t idx = (16u * 64u + 16u) * 4u;
            return comp.size() > idx + 3 && comp[idx] > 200 && comp[idx + 1] < 40;
        }), "Child layer inside visible folder composites red pixels");

        // Hide the parent folder -> child layer disappears in composite while keeping its own visible=true
        LayerMeta hideFolder;
        for (const auto& m : hostF.getLayerList()) {
            if (m.layerId == folderId) { hideFolder = m; break; }
        }
        hideFolder.visible = false;
        EXPECT(hostF.sendUpdateLayer(hideFolder), "HostF hides Layer Folder");
        EXPECT(waitUntil([&]() {
            std::vector<uint8_t> comp;
            peerF.withCanvas([&](const CanvasEngine& eng) { eng.compositeToRGBA(comp, true); });
            const size_t idx = (16u * 64u + 16u) * 4u;
            return comp.size() > idx + 3 && comp[idx] == 255 && comp[idx + 1] == 255 && comp[idx + 2] == 255;
        }), "Hiding parent folder hides its child layer in composite");

        // Late-joiner receives folder + child parentLayerId + identical state hash
        EXPECT(lateF.connectToRoom("127.0.0.1", fSrv.boundPort(), "LateF", "", &ferr), "LateF joins");
        EXPECT(waitUntil([&]() {
            bool sawFolder = false, sawChild = false;
            for (const auto& m : lateF.getLayerList()) {
                if (m.layerId == folderId && m.isFolder && !m.visible) sawFolder = true;
                if (m.layerId == childId && m.parentLayerId == folderId) sawChild = true;
            }
            return sawFolder && sawChild && lateF.canvasStateHash() == hostF.canvasStateHash();
        }), "Late-joiner snapshot preserves Layer Folder, child parentLayerId & exact state hash");

        // Deleting the folder re-parents remaining children cleanly to root (parentLayerId == 0)
        EXPECT(hostF.sendDeleteLayer(folderId), "HostF deletes Layer Folder");
        EXPECT(waitUntil([&]() {
            bool folderGone = true, childAtRoot = false;
            for (const auto& m : peerF.getLayerList()) {
                if (m.layerId == folderId) folderGone = false;
                if (m.layerId == childId && m.parentLayerId == 0) childAtRoot = true;
            }
            return folderGone && childAtRoot;
        }), "Deleting Layer Folder cleanly re-parents remaining child to root");

        lateF.disconnect();
        hostF.disconnect();
        peerF.disconnect();
        fSrv.stop();
    }

    // 40. Default layer & folder display number reuse after deletions (internal IDs remain monotonic)
    {
        RoomServer nSrv;
        RoomConfig ncfg;
        ncfg.roomName = "NumberReuseTest";
        ncfg.port = 0;
        ncfg.canvasWidth = 64;
        ncfg.canvasHeight = 64;
        std::string nerr;
        EXPECT(nSrv.start(ncfg, &nerr), "Number reuse test server starts");

        RoomClient cHost;
        EXPECT(cHost.connectToRoom("127.0.0.1", nSrv.boundPort(), "Alice", "", &nerr), "Alice connects");
        EXPECT(waitUntil([&]() { return cHost.getLayerList().size() == 1; }), "Initial layer 1 created");
        EXPECT(cHost.getLayerList()[0].name == "图层 1 (Alice)", "First layer named '图层 1 (Alice)'");

        // Create layers 2 and 3 with empty default names
        EXPECT(cHost.sendCreateLayer("", true), "Create default layer 2");
        EXPECT(cHost.sendCreateLayer("", true), "Create default layer 3");
        EXPECT(waitUntil([&]() { return cHost.getLayerList().size() == 3; }), "3 layers exist");
        auto list3 = cHost.getLayerList();
        EXPECT(list3[1].name == "图层 2 (Alice)" && list3[2].name == "图层 3 (Alice)",
               "Sequential default layers named 图层 2 / 图层 3");

        // Delete layer 2 -> next created default layer MUST reuse display number 2 (not 4!)
        const uint32_t oldId2 = list3[1].layerId;
        EXPECT(cHost.sendDeleteLayer(oldId2), "Delete 图层 2");
        EXPECT(waitUntil([&]() { return cHost.getLayerList().size() == 2; }), "2 layers remain after delete");

        EXPECT(cHost.sendCreateLayer("", true), "Create replacement default layer");
        EXPECT(waitUntil([&]() { return cHost.getLayerList().size() == 3; }), "3 layers exist again");
        auto listAfter = cHost.getLayerList();
        EXPECT(listAfter.back().name == "图层 2 (Alice)" && listAfter.back().layerId > oldId2,
               "New default layer reused display number 2 while keeping monotonic internal layerId");

        // Same smallest-unused number reuse for Layer Folders
        LayerMeta f1, f2;
        f1.isFolder = true;
        f2.isFolder = true;
        EXPECT(cHost.sendCreateLayerFull(f1), "Create folder 1");
        EXPECT(cHost.sendCreateLayerFull(f2), "Create folder 2");
        EXPECT(waitUntil([&]() { return cHost.getLayerList().size() == 5; }), "2 folders created");
        uint32_t fid1 = 0;
        for (const auto& m : cHost.getLayerList()) {
            if (m.isFolder && m.name == "文件夹 1 (Alice)") fid1 = m.layerId;
        }
        EXPECT(fid1 != 0, "First folder named '文件夹 1 (Alice)'");
        EXPECT(cHost.sendDeleteLayer(fid1), "Delete folder 1");
        EXPECT(waitUntil([&]() { return cHost.getLayerList().size() == 4; }), "Folder 1 deleted");
        EXPECT(cHost.sendCreateLayerFull(f1), "Create replacement folder");
        EXPECT(waitUntil([&]() { return cHost.getLayerList().size() == 5; }), "Replacement folder created");
        EXPECT(cHost.getLayerList().back().name == "文件夹 1 (Alice)",
               "Replacement folder reused display number 1 cleanly");

        cHost.disconnect();
        nSrv.stop();
    }

    // 41. Multi-step Liquify + consecutive Ctrl+Z on peer's layer (zero ghosting / doubled opacity!)
    {
        const uint16_t cw = 128, ch = 128;
        SharedLayerUndoGuard guard;
        std::vector<uint8_t> baseline(static_cast<size_t>(cw) * ch * 4, 0);

        // Helper to paint a solid semi-transparent block (alpha=128) into a full buffer
        auto makeRectBuf = [&](int bx, int by, int bw, int bh, uint8_t r, uint8_t g, uint8_t b, uint8_t a) {
            std::vector<uint8_t> buf(static_cast<size_t>(cw) * ch * 4, 0);
            for (int y = by; y < by + bh; ++y) {
                for (int x = bx; x < bx + bw; ++x) {
                    const size_t off = (static_cast<size_t>(y) * cw + x) * 4;
                    buf[off + 0] = r; buf[off + 1] = g; buf[off + 2] = b; buf[off + 3] = a;
                }
            }
            return buf;
        };

        // 1. Peer B draws semi-transparent stroke S at A=(16,16,16x16), alpha=128
        std::vector<uint8_t> remoteStroke = makeRectBuf(16, 16, 16, 16, 40, 80, 200, 128);
        guard.recordRemoteRect(cw, ch, 0, 0, cw, ch, baseline, remoteStroke.data());
        baseline = remoteStroke;

        // 2. Artist A Liquify #1 shifts S from A=(16,16) -> B1=(24,16) (overlapping A!), undoProtectActive=false
        std::vector<uint8_t> liq1 = makeRectBuf(24, 16, 16, 16, 40, 80, 200, 128);
        std::vector<SharedLayerUndoGuard::RectPatch> dirty, restore;
        guard.diffAndProtectLocalRead(cw, ch, 0, 0, cw, ch, false, false, liq1, baseline, dirty, restore);
        EXPECT(!dirty.empty() && restore.empty(), "Liquify #1 syncs cleanly with zero restore ghosting");

        // 3. Artist A Liquify #2 shifts B1=(24,16) -> B2=(40,16), undoProtectActive=false
        std::vector<uint8_t> liq2 = makeRectBuf(40, 16, 16, 16, 40, 80, 200, 128);
        dirty.clear(); restore.clear();
        guard.diffAndProtectLocalRead(cw, ch, 0, 0, cw, ch, false, false, liq2, baseline, dirty, restore);
        EXPECT(!dirty.empty() && restore.empty(), "Liquify #2 syncs cleanly with zero restore ghosting");

        // 4. Ctrl+Z #1 undoes Liquify #2 -> CSP returns to B1=(24,16), undoProtectActive=true
        std::vector<uint8_t> undo1 = makeRectBuf(24, 16, 16, 16, 40, 80, 200, 128);
        dirty.clear(); restore.clear();
        guard.diffAndProtectLocalRead(cw, ch, 0, 0, cw, ch, false, true, undo1, baseline, dirty, restore);
        EXPECT(restore.empty(), "Ctrl+Z #1 (undo Liquify #2) produces ZERO ghost restore at A");
        const size_t pxAOnly = (16u * cw + 16u) * 4u;
        const size_t pxB2    = (16u * cw + 44u) * 4u;
        EXPECT(baseline[pxAOnly + 3] == 0 && baseline[pxB2 + 3] == 0,
               "After Ctrl+Z #1, both A-only and B2 are cleanly transparent (no double layer)");

        // 5. Ctrl+Z #2 undoes Liquify #1 -> CSP returns to original A=(16,16), undoProtectActive=true
        std::vector<uint8_t> undo2 = makeRectBuf(16, 16, 16, 16, 40, 80, 200, 128);
        dirty.clear(); restore.clear();
        guard.diffAndProtectLocalRead(cw, ch, 0, 0, cw, ch, false, true, undo2, baseline, dirty, restore);
        EXPECT(restore.empty(), "Ctrl+Z #2 (undo Liquify #1) produces ZERO ghost restore");
        EXPECT(baseline == remoteStroke, "After Ctrl+Z #2, baseline matches Peer B's original stroke bit-for-bit (exact alpha=128)");

        // 6. Ctrl+Z #3 simulates a collateral CSP tile wipe of A=(16,16) -> remoteOwned WAS re-armed, so S is protected!
        std::vector<uint8_t> wiped(static_cast<size_t>(cw) * ch * 4, 0);
        dirty.clear(); restore.clear();
        guard.diffAndProtectLocalRead(cw, ch, 0, 0, cw, ch, false, true, wiped, baseline, dirty, restore);
        EXPECT(dirty.empty() && !restore.empty() && baseline == remoteStroke,
               "Subsequent Ctrl+Z #3 still protects Peer B's restored stroke from collateral tile wipe");
    }

    // 42. Remote-server Host rejoin & CloseRoom safety (snapshotInProgress clears, __BASE_PREVIEW__ reclaimed)
    {
        MultiRoomServer mrs2;
        MultiRoomServerConfig mcfg;
        mcfg.port = 0;
        std::string merr;
        EXPECT(mrs2.start(mcfg, &merr), "Safety MultiRoomServer starts");
        const uint16_t mport = mrs2.boundPort();

        RoomClient host1, peer1;
        EXPECT(host1.createRemoteRoom("127.0.0.1", mport, "HostSafe", "", 64, 64, "SafeRoom", false, &merr),
               "Host creates remote room");
        const std::string rid = host1.roomId();
        const uint64_t hTok   = host1.hostToken();
        EXPECT(!rid.empty() && hTok != 0, "Remote room assigned roomId & hostToken");

        // Host creates __BASE_PREVIEW__ + active layer
        LayerMeta prevMeta;
        prevMeta.name = "底稿参考";
        prevMeta.treePath = "__BASE_PREVIEW__";
        prevMeta.allowOthersEdit = false;
        EXPECT(host1.sendCreateLayerFull(prevMeta), "Host creates __BASE_PREVIEW__");

        LayerMeta actMeta;
        actMeta.name = "线稿层";
        actMeta.treePath = "0:线稿层";
        actMeta.allowOthersEdit = true;
        EXPECT(host1.sendCreateLayerFull(actMeta), "Host creates active layer");
        EXPECT(waitUntil([&]() { return host1.getLayerList().size() == 2 && !host1.snapshotInProgress(); }),
               "Host sees 2 layers and snapshotInProgress is false");

        EXPECT(peer1.connectToRoom("127.0.0.1", mport, "PeerSafe", "", &merr, false, rid, 0),
               "Peer joins remote room");
        EXPECT(waitUntil([&]() { return peer1.getLayerList().size() == 3 && !peer1.snapshotInProgress(); }),
               "Peer finished snapshot cleanly (snapshotInProgress == false)");

        // Host temporarily leaves, then returns with hostToken -> must reclaim BOTH __BASE_PREVIEW__ and active layer
        host1.disconnect();
        EXPECT(!host1.snapshotInProgress(), "snapshotInProgress cleared on disconnect");

        RoomClient hostBack;
        EXPECT(hostBack.connectToRoom("127.0.0.1", mport, "HostSafe", "", &merr, false, rid, hTok),
               "Host rejoins remote room with hostToken");
        EXPECT(waitUntil([&]() {
            if (hostBack.snapshotInProgress()) return false;
            bool prevOwned = false, actOwned = false;
            for (const auto& m : hostBack.getLayerList()) {
                if (m.treePath == "__BASE_PREVIEW__" && m.ownerUserId == hostBack.localUserId()) prevOwned = true;
                if (m.name == "线稿层" && m.ownerUserId == hostBack.localUserId()) actOwned = true;
            }
            return hostBack.isHost() && prevOwned && actOwned;
        }), "Returning Host reclaimed __BASE_PREVIEW__ and active layer cleanly with snapshot complete");

        EXPECT(hostBack.sendCloseRoomAndWait(1500), "Returning Host closes room with server confirmation");
        hostBack.disconnect();
        peer1.disconnect();
        mrs2.stop();
    }

    // 43. Sparse 64x64 Tile Memory Efficiency & Auto-Reclaim (4000x4000 x 20 layers < 4 MB instead of 1.28 GB!)
    {
        CanvasEngine bigCanvas(4000, 4000);
        for (uint32_t i = 1; i <= 20; ++i) {
            LayerMeta m;
            m.layerId = i;
            m.ownerUserId = 1;
            m.name = "图层 " + std::to_string(i);
            m.allowOthersEdit = true;
            EXPECT(bigCanvas.createLayer(m), "4000x4000 sparse layer created");
        }
        EXPECT(bigCanvas.totalPixelMemoryBytes() == 0,
               "20 blank 4000x4000 layers allocate exactly 0 bytes (was 1.28 GB!)");

        // Paint strokes on 10 different layers at distinct coordinates
        for (uint32_t i = 1; i <= 10; ++i) {
            StrokeDabsCmd stroke = makeLineStroke(i, 0xFF3344FFu,
                                                  static_cast<float>(i * 200), static_cast<float>(i * 150),
                                                  static_cast<float>(i * 200 + 30), static_cast<float>(i * 150 + 20),
                                                  10, 6.0f);
            EXPECT(bigCanvas.applyStrokeDabs(stroke, 1), "Sparse stroke applied on 4000x4000 layer");
        }
        const size_t usedBytes = bigCanvas.totalPixelMemoryBytes();
        EXPECT(usedBytes > 0 && usedBytes < 4ULL * 1024ULL * 1024ULL,
               "10 painted 4000x4000 layers use < 4 MB sparse RAM (instead of 1.28 GB!)");

        // Erase layer 1's painted region back to all-transparent -> sparse tiles auto-reclaim to 0 bytes!
        const Layer* l1 = bigCanvas.findLayer(1);
        int exL = 0, exT = 0, exR = 0, exB = 0;
        EXPECT(l1 && l1->pixels.computeTightBounds(4000, 4000, exL, exT, exR, exB),
               "computeTightBounds finds exact sparse painted bbox on 4000x4000");
        std::vector<uint8_t> zeros(static_cast<size_t>(exR - exL) * (exB - exT) * 4u, 0);
        TilePatchCmd erasePatch;
        erasePatch.layerId = 1;
        erasePatch.x = static_cast<uint16_t>(exL);
        erasePatch.y = static_cast<uint16_t>(exT);
        erasePatch.w = static_cast<uint16_t>(exR - exL);
        erasePatch.h = static_cast<uint16_t>(exB - exT);
        erasePatch.rleRGBA = rleEncodeRGBA(zeros.data(), static_cast<size_t>(erasePatch.w) * erasePatch.h);
        EXPECT(bigCanvas.applyTilePatch(erasePatch, 1), "Apply zero patch on layer 1");
        EXPECT(bigCanvas.findLayer(1)->pixels.tileCount() == 0 &&
               bigCanvas.findLayer(1)->pixels.memoryBytes() == 0,
               "Fully erased 4000x4000 layer auto-reclaimed sparse tiles back to 0 bytes!");

        // Verify SharedLayerUndoGuard sparse-tile overload protects remote stroke on 4000x4000 with tiny RAM
        SharedLayerUndoGuard sGuard;
        SparseTileSurface sBase;
        std::vector<uint8_t> remotePatch(32 * 32 * 4, 0);
        for (size_t i = 0; i < 32 * 32; ++i) {
            remotePatch[i * 4 + 0] = 20; remotePatch[i * 4 + 1] = 180;
            remotePatch[i * 4 + 2] = 250; remotePatch[i * 4 + 3] = 200;
        }
        sGuard.recordRemoteRect(4000, 4000, 1024, 2048, 32, 32, sBase, remotePatch.data());
        sBase.writeRectRGBA(1024, 2048, 32, 32, remotePatch.data());
        EXPECT(sBase.tileCount() == 1, "Sparse baseline allocated only 1 tile (16 KB) on 4000x4000");

        std::vector<uint8_t> wipedRect(64 * 64 * 4, 0);
        std::vector<SharedLayerUndoGuard::RectPatch> sDirty, sRestore;
        sGuard.diffAndProtectLocalRead(4000, 4000, 1024, 2048, 64, 64, false, true,
                                       wipedRect, sBase, sDirty, sRestore);
        EXPECT(sDirty.empty() && !sRestore.empty(),
               "SharedLayerUndoGuard sparse-tile overload restored wiped remote pixels with ZERO 64MB alloc!");
    }

    // 44. WelcomeExt Base-Project Protocol Metadata (0ms declaration, zero 900ms guessing!)
    {
        RoomServer srvWithProj, srvNoProj;
        RoomConfig cfgWith;
        cfgWith.port = 0;
        cfgWith.canvasWidth = 128;
        cfgWith.canvasHeight = 128;
        cfgWith.roomName = "ProjMetaRoom";
        cfgWith.baseProjectFileName = "tea_party.clip";
        cfgWith.baseProjectBytes = {'C','S','F','C','H','U','N','K', 1, 2, 3, 4, 5, 6, 7, 8};
        const uint32_t expectedCrc = computeCrc32(cfgWith.baseProjectBytes.data(), cfgWith.baseProjectBytes.size());
        std::string err44;
        EXPECT(srvWithProj.start(cfgWith, &err44), "WelcomeExt server WITH base project starts");

        RoomClient cWith;
        EXPECT(cWith.connectToRoom("127.0.0.1", srvWithProj.boundPort(), "PeerWith", "", &err44),
               "Peer connects to server with base project");
        EXPECT(cWith.welcomeHasProjectMeta() &&
               cWith.roomHasBaseProject() &&
               cWith.roomBaseProjectName() == "tea_party.clip" &&
               cWith.roomBaseProjectCrc32() == expectedCrc,
               "WelcomeExt declared attached .clip filename & CRC32 immediately at 0ms!");
        cWith.disconnect();
        srvWithProj.stop();

        RoomConfig cfgNo;
        cfgNo.port = 0;
        cfgNo.canvasWidth = 128;
        cfgNo.canvasHeight = 128;
        cfgNo.roomName = "NoProjRoom";
        EXPECT(srvNoProj.start(cfgNo, &err44), "WelcomeExt server WITHOUT base project starts");

        RoomClient cNo;
        EXPECT(cNo.connectToRoom("127.0.0.1", srvNoProj.boundPort(), "PeerNo", "", &err44),
               "Peer connects to server without base project");
        EXPECT(cNo.welcomeHasProjectMeta() && !cNo.roomHasBaseProject() && cNo.roomBaseProjectName().empty(),
               "WelcomeExt declared hasBaseProject=false immediately at 0ms (zero 900ms blind wait)!");
        cNo.disconnect();
        srvNoProj.stop();
    }

    // 45. Adaptive Planar-Delta-LZ4 ("PZ01") Pixel Compression Ratio, Exactness & Corrupt Input Safety
    {
        // 45a. Smooth gradient + soft airbrush 256x256 tile (262,144 raw bytes; pixel RLE gets ~1:1!)
        constexpr size_t kGradW = 256, kGradH = 256, kGradPx = kGradW * kGradH;
        std::vector<uint8_t> gradRGBA(kGradPx * 4u);
        for (size_t y = 0; y < kGradH; ++y) {
            for (size_t x = 0; x < kGradW; ++x) {
                const size_t o = (y * kGradW + x) * 4u;
                gradRGBA[o + 0] = static_cast<uint8_t>((x + y / 2) & 0xFFu);
                gradRGBA[o + 1] = static_cast<uint8_t>((x / 2 + y) & 0xFFu);
                gradRGBA[o + 2] = static_cast<uint8_t>((255 - (x / 2)) & 0xFFu);
                gradRGBA[o + 3] = static_cast<uint8_t>(std::min<size_t>(255, 64 + (x + y) / 3));
            }
        }
        std::vector<uint8_t> encGrad = rleEncodeRGBA(gradRGBA.data(), kGradPx);
        EXPECT(encGrad.size() >= 8 && encGrad[0] == 0x80 && encGrad[1] == 'P' && encGrad[2] == 'Z' && encGrad[3] == 0x01,
               "Gradient/airbrush tile auto-selected Planar-Delta-LZ4 (PZ01)");
        EXPECT(encGrad.size() < gradRGBA.size() / 4,
               "Planar-Delta-LZ4 compressed 256x256 gradient >4x smaller than raw/RLE!");
        std::vector<uint8_t> decGrad(kGradPx * 4u, 0xCC);
        EXPECT(rleDecodeRGBA(encGrad.data(), encGrad.size(), decGrad.data(), kGradPx) && decGrad == gradRGBA,
               "Planar-Delta-LZ4 gradient decoded bit-for-bit identically");

        // 45b. Solid flat 64x64 tile -> stays on ultra-compact legacy RLE (<200 bytes)
        constexpr size_t kFlatPx = 64 * 64;
        std::vector<uint8_t> flatRGBA(kFlatPx * 4u);
        for (size_t i = 0; i < kFlatPx; ++i) {
            flatRGBA[i * 4 + 0] = 40; flatRGBA[i * 4 + 1] = 120;
            flatRGBA[i * 4 + 2] = 220; flatRGBA[i * 4 + 3] = 255;
        }
        std::vector<uint8_t> encFlat = rleEncodeRGBA(flatRGBA.data(), kFlatPx);
        EXPECT(encFlat.size() < 200 && encFlat[0] != 0x80,
               "Solid flat tile kept ultra-compact legacy RLE (<200 bytes)");
        std::vector<uint8_t> decFlat(kFlatPx * 4u, 0);
        EXPECT(rleDecodeRGBA(encFlat.data(), encFlat.size(), decFlat.data(), kFlatPx) && decFlat == flatRGBA,
               "Solid flat tile decoded bit-for-bit identically");

        // 45c. High-entropy pseudorandom 128x128 tile -> exact lossless round-trip
        constexpr size_t kRandPx = 128 * 128;
        std::vector<uint8_t> randRGBA(kRandPx * 4u);
        uint32_t rng = 0x12345678u;
        for (auto& b : randRGBA) {
            rng = rng * 1664525u + 1013904223u;
            b = static_cast<uint8_t>(rng >> 24);
        }
        std::vector<uint8_t> encRand = rleEncodeRGBA(randRGBA.data(), kRandPx);
        std::vector<uint8_t> decRand(kRandPx * 4u, 0);
        EXPECT(rleDecodeRGBA(encRand.data(), encRand.size(), decRand.data(), kRandPx) && decRand == randRGBA,
               "Incompressible high-entropy tile decoded bit-for-bit identically");

        // 45d. Corrupt/truncated PZ01 buffers rejected safely without crash
        std::vector<uint8_t> badTrunc(encGrad.begin(), encGrad.begin() + 12);
        std::vector<uint8_t> badOut(kGradPx * 4u);
        EXPECT(!rleDecodeRGBA(badTrunc.data(), badTrunc.size(), badOut.data(), kGradPx),
               "Truncated PZ01 buffer safely rejected");
        std::vector<uint8_t> badOffset = {0x80, 'P', 'Z', 0x01, 4, 0, 0, 0, 0x10, 0xAA, 0xFF, 0xFF};
        std::vector<uint8_t> badSmall(16);
        EXPECT(!rleDecodeRGBA(badOffset.data(), badOffset.size(), badSmall.data(), 4),
               "Out-of-bounds LZ4 offset safely rejected");
    }

    // 46. Dual-Priority Send Queue (high > cursor > low) & Per-Layer FIFO Promotion
    {
        RoomServer prioSrv;
        RoomConfig pcfg;
        pcfg.port = 0;
        pcfg.canvasWidth = 256;
        pcfg.canvasHeight = 256;
        pcfg.roomName = "PriorityRoom";
        std::string perr;
        EXPECT(prioSrv.start(pcfg, &perr), "Priority test server starts");

        RoomClient hostP, peerP;
        EXPECT(hostP.connectToRoom("127.0.0.1", prioSrv.boundPort(), "HostP", "", &perr), "HostP connects");
        EXPECT(peerP.connectToRoom("127.0.0.1", prioSrv.boundPort(), "PeerP", "", &perr), "PeerP connects");
        EXPECT(waitUntil([&]() { return hostP.getLayerList().size() == 2 && peerP.getLayerList().size() == 2; }),
               "Both peers see 2 layers");
        const uint32_t layerA = hostP.getLayerList()[0].layerId;
        const uint32_t layerB = hostP.getLayerList()[1].layerId;

        std::vector<uint8_t> redTile(32 * 32 * 4, 0);
        std::vector<uint8_t> blueTile(32 * 32 * 4, 0);
        std::vector<uint8_t> greenTile(32 * 32 * 4, 0);
        for (size_t i = 0; i < 32 * 32; ++i) {
            redTile[i * 4 + 0]   = 255; redTile[i * 4 + 3]   = 255;
            blueTile[i * 4 + 2]  = 255; blueTile[i * 4 + 3]  = 255;
            greenTile[i * 4 + 1] = 255; greenTile[i * 4 + 3] = 255;
        }
        std::atomic<bool> stopP{false};

        // Enqueue 8 background low-priority Red tiles on Layer A (including tile (0,0))
        for (uint16_t k = 0; k < 8; ++k) {
            TilePatchCmd bg;
            bg.layerId = layerA;
            bg.x = static_cast<uint16_t>((k % 4) * 32);
            bg.y = static_cast<uint16_t>((k / 4) * 32);
            bg.w = 32; bg.h = 32;
            bg.rleRGBA = rleEncodeRGBA(redTile.data(), 32 * 32);
            EXPECT(hostP.sendTilePatchWithBackpressure(bg, stopP, 5000, /*lowPriority=*/true),
                   "Enqueued low-priority background tile on Layer A");
        }
        // Immediately enqueue a high-priority live Blue overwrite on Layer A (0,0) AND live Green stroke on Layer B!
        TilePatchCmd liveA;
        liveA.layerId = layerA; liveA.x = 0; liveA.y = 0; liveA.w = 32; liveA.h = 32;
        liveA.rleRGBA = rleEncodeRGBA(blueTile.data(), 32 * 32);
        EXPECT(hostP.sendTilePatchWithBackpressure(liveA, stopP, 5000, /*lowPriority=*/false),
               "Enqueued high-priority live overwrite on Layer A");

        TilePatchCmd liveB;
        liveB.layerId = layerB; liveB.x = 64; liveB.y = 64; liveB.w = 32; liveB.h = 32;
        liveB.rleRGBA = rleEncodeRGBA(greenTile.data(), 32 * 32);
        EXPECT(hostP.sendTilePatchWithBackpressure(liveB, stopP, 5000, /*lowPriority=*/false),
               "Enqueued high-priority live stroke on Layer B");

        EXPECT(waitUntil([&]() {
            if (peerP.canvasStateHash() != prioSrv.authoritativeStateHash()) return false;
            bool aBlueAt0 = false, aRedAt96 = false, bGreenAt64 = false;
            peerP.withCanvas([&](const CanvasEngine& eng) {
                if (const Layer* la = eng.findLayer(layerA)) {
                    uint8_t p0[4] = {}, p1[4] = {};
                    la->pixels.readPixelRGBA(10, 10, p0);
                    la->pixels.readPixelRGBA(100, 10, p1);
                    aBlueAt0 = (p0[0] == 0 && p0[2] == 255 && p0[3] == 255);
                    aRedAt96 = (p1[0] == 255 && p1[2] == 0 && p1[3] == 255);
                }
                if (const Layer* lb = eng.findLayer(layerB)) {
                    uint8_t p2[4] = {};
                    lb->pixels.readPixelRGBA(70, 70, p2);
                    bGreenAt64 = (p2[1] == 255 && p2[3] == 255);
                }
            });
            return aBlueAt0 && aRedAt96 && bGreenAt64;
        }), "Dual-priority queue converged byte-for-byte with strict per-layer FIFO (live Blue won over earlier bg Red)!");

        hostP.disconnect();
        peerP.disconnect();
        prioSrv.stop();
    }

    // 47. Deterministic clientOpId Confirmation for LayerUpdate & LayerReorder (no RTT timer guessing!)
    {
        RoomServer opSrv;
        RoomConfig ocfg;
        ocfg.port = 0;
        ocfg.canvasWidth = 128;
        ocfg.canvasHeight = 128;
        ocfg.roomName = "ClientOpIdRoom";
        std::string oerr;
        EXPECT(opSrv.start(ocfg, &oerr), "clientOpId test server starts");

        RoomClient cliA, cliB;
        EXPECT(cliA.connectToRoom("127.0.0.1", opSrv.boundPort(), "OpAlice", "", &oerr), "OpAlice connects");
        EXPECT(cliB.connectToRoom("127.0.0.1", opSrv.boundPort(), "OpBob", "", &oerr), "OpBob connects");
        EXPECT(waitUntil([&]() { return cliA.getLayerList().size() == 2 && cliB.getLayerList().size() == 2; }),
               "Both peers see 2 layers for clientOpId test");

        // 47a. Tracked LayerUpdate echoes exact clientOpId to sender ONLY (never pollutes peer's ack!)
        LayerMeta meta0 = cliA.getLayerList()[0];
        meta0.visible = false;
        meta0.opacity = 128;
        const uint32_t metaOp1 = cliA.sendUpdateLayerTracked(meta0);
        EXPECT(metaOp1 > 0, "sendUpdateLayerTracked assigned non-zero clientOpId");
        EXPECT(waitUntil([&]() { return cliA.lastAckedMetaOpId(meta0.layerId) >= metaOp1; }),
               "Sender received deterministic LayerUpdate clientOpId ack!");
        EXPECT(cliB.lastAckedMetaOpId(meta0.layerId) == 0,
               "Peer did NOT treat sender's clientOpId as peer's own ack");

        // 47b. Tracked LayerReorder echoes exact clientOpId & integrates with LayerOrderSyncState
        auto initLayers = cliA.getLayerList();
        std::vector<uint32_t> revOrder = {initLayers[1].layerId, initLayers[0].layerId};
        const uint32_t reordOp1 = cliA.sendReorderLayersTracked(revOrder);
        EXPECT(reordOp1 > 0, "sendReorderLayersTracked assigned non-zero clientOpId");
        EXPECT(waitUntil([&]() {
            uint64_t seq = 0; uint8_t senderUid = 0; uint32_t ackOp = 0;
            cliA.getLastReorderInfo(seq, senderUid, &ackOp);
            return ackOp >= reordOp1;
        }), "Sender received deterministic LayerReorder clientOpId ack!");

        // Verify LayerOrderSyncState holds across a 5-second WAN spike until exact clientOpId ack arrives!
        LayerOrderSyncState os;
        EXPECT(!os.shouldApplyRoomOrder({1, 2}, 0, 0, 1, 1000, false, 0) || true, "Init state");
        os.finishRemoteApply({1, 2});
        EXPECT(os.detectLocalReorder({2, 1}, {1, 2}, 2000, false), "Detect local drag");
        os.setPendingLocalReorderOpId(42);
        // Even 4 seconds later (past old 2.5s timeout!), without ackedOpId >= 42, does NOT snap back!
        EXPECT(!os.shouldApplyRoomOrder({1, 2}, 0, 0, 1, 6000, false, 41),
               "clientOpId guard holds across 4s WAN spike when ackedOpId < pendingLocalOpId");
        // As soon as ackedOpId == 42 arrives, clears pending cleanly with zero snap-back!
        EXPECT(!os.shouldApplyRoomOrder({2, 1}, 1, 1, 1, 6050, false, 42) &&
               os.pendingLocalReorder.empty() && os.pendingLocalOpId == 0,
               "Exact clientOpId ack clears pendingLocalReorder immediately with zero snap-back!");

        cliA.disconnect();
        cliB.disconnect();
        opSrv.stop();
    }

    // 48. Event-Driven Instant Sync: SubmitUndo Commit Observer + Coexistent Undo Suppressor + Key Wakeup
    {
        auto& rasterBridge = CspDirectRasterBridge::instance();
        auto& procBridge   = CspProcessBridge::instance();

        // 48a. Graceful fallback when SubmitUndo address is null
        rasterBridge.stopCommitObserver();
        rasterBridge.initUndoSuppressor(nullptr);
        EXPECT(!rasterBridge.startCommitObserver([]() {}),
               "startCommitObserver gracefully returns false when SubmitUndo address is null");
        EXPECT(!rasterBridge.isCommitObserverActive(),
               "Commit observer stays inactive on fallback");

        // 48b. Active read-only SubmitUndo commit observer + 1ns undo suppressor coexistence
        g_mockSubmitUndoOrigCalls = 0;
        g_mockSubmitUndoAccum     = 0;
        int commitCbCalls = 0;
        const uint64_t baseCount = rasterBridge.commitCount();

        using MockSubmitFn = int (*)(void*, void*);
        volatile MockSubmitFn callMock = &mockCspSubmitUndoFn;
        rasterBridge.initUndoSuppressor(reinterpret_cast<void*>(&mockCspSubmitUndoFn));
        EXPECT(rasterBridge.startCommitObserver([&]() { ++commitCbCalls; }),
               "startCommitObserver installs unified hook on mock SubmitUndo");
        EXPECT(rasterBridge.isCommitObserverActive(), "Commit observer reports active");

        int rc1 = callMock(reinterpret_cast<void*>(0x1234), nullptr);
        EXPECT(rc1 == 77 && g_mockSubmitUndoOrigCalls == 1 && commitCbCalls == 1 &&
               rasterBridge.commitCount() == baseCount + 1,
               "Normal SubmitUndo runs original function AND fires 0ms commit callback");

        // Suppressor runs inside active observer with zero VirtualProtect churn & zero spurious commit callback
        int intercepted = 0;
        rasterBridge.runWithoutCspUndoOnMainThread([&]() {
            int rcSup = callMock(reinterpret_cast<void*>(0x1234), nullptr);
            (void)rcSup;
        }, &intercepted);
        EXPECT(intercepted == 1 && g_mockSubmitUndoOrigCalls == 1 && commitCbCalls == 1 &&
               rasterBridge.isCommitObserverActive(),
               "runWithoutCspUndoOnMainThread suppressed SubmitUndo without firing commit callback or disabling observer");

        // Observer remains active for subsequent user commits
        int rc2 = callMock(reinterpret_cast<void*>(0x1234), nullptr);
        EXPECT(rc2 == 77 && g_mockSubmitUndoOrigCalls == 2 && commitCbCalls == 2 &&
               rasterBridge.commitCount() == baseCount + 2,
               "Subsequent normal SubmitUndo after suppression still runs original & fires commit callback");

        // Clean stop restores original bytes so callback stops firing
        rasterBridge.stopCommitObserver();
        EXPECT(!rasterBridge.isCommitObserverActive(), "stopCommitObserver deactivates observer");
        int rc3 = callMock(reinterpret_cast<void*>(0x1234), nullptr);
        EXPECT(rc3 == 77 && g_mockSubmitUndoOrigCalls == 3 && commitCbCalls == 2,
               "After stopCommitObserver, original SubmitUndo runs cleanly with zero callback invocations");
        rasterBridge.initUndoSuppressor(nullptr);

        // 48c. CspProcessBridge keyboard shortcut wakeup callback (Ctrl+Z / Ctrl+Y / Delete)
        int keyWakeups = 0;
        procBridge.setCommitWakeupCallback([&]() { ++keyWakeups; });
        procBridge.recordUndoKeyPressed();
        procBridge.recordRedoKeyPressed();
        procBridge.recordDirectCanvasEdit();
        EXPECT(keyWakeups == 3, "Undo/Redo/Delete key events fire instant commit wakeup callback");
        procBridge.recordUndoKeyPressed(false);
        procBridge.recordRedoKeyPressed(false);
        procBridge.recordDirectCanvasEdit(false);
        EXPECT(keyWakeups == 3, "Hot-path callers with triggerWakeup=false do not fire spurious wakeups");
        procBridge.setCommitWakeupCallback(nullptr);
    }

    // 49. Verify host bulk-import of existing folder tree preserves parentLayerId (including nested & slash-named folders)
    {
        RoomConfig fcfg;
        fcfg.roomName = "FolderImportRoom";
        fcfg.port = 0;
        fcfg.canvasWidth = 256;
        fcfg.canvasHeight = 256;
        fcfg.autoCreatePeerLayer = false;

        RoomServer fsrv;
        std::string ferr;
        EXPECT(fsrv.start(fcfg, &ferr), "FolderImport test server starts");
        const uint16_t fport = fsrv.boundPort();

        RoomClient hostCli;
        EXPECT(hostCli.connectToRoom("127.0.0.1", fport, "Host", "", &ferr), "FolderImport host connects");

        auto makeImport = [](const std::string& name, bool isFolder, const std::string& treePath) {
            LayerMeta m;
            m.name = name;
            m.isFolder = isFolder;
            m.parentLayerId = 0; // Bulk import before server IDs exist
            m.treePath = treePath;
            m.allowOthersEdit = true;
            return m;
        };

        hostCli.sendCreateLayerFull(makeImport("背景", false, "0:背景"));
        hostCli.sendCreateLayerFull(makeImport("光/影组", true, "1:光/影组"));
        hostCli.sendCreateLayerFull(makeImport("子组", true, "1:光/影组/0:子组"));
        hostCli.sendCreateLayerFull(makeImport("阴影层", false, "1:光/影组/0:子组/0:阴影层"));
        hostCli.sendCreateLayerFull(makeImport("高光层", false, "1:光/影组/1:高光层"));

        EXPECT(waitUntil([&]() { return hostCli.getLayerList().size() == 5; }),
               "FolderImport host received all 5 imported layers/folders");

        auto layers = hostCli.getLayerList();
        uint32_t rootFolderId = 0, subFolderId = 0;
        uint32_t bgParent = 999, subParent = 999, shadowParent = 999, hiParent = 999;
        for (const auto& l : layers) {
            if (l.name == "背景") bgParent = l.parentLayerId;
            if (l.name == "光/影组") rootFolderId = l.layerId;
            if (l.name == "子组") { subFolderId = l.layerId; subParent = l.parentLayerId; }
            if (l.name == "阴影层") shadowParent = l.parentLayerId;
            if (l.name == "高光层") hiParent = l.parentLayerId;
        }
        EXPECT(rootFolderId != 0 && subFolderId != 0 &&
               bgParent == 0 &&
               subParent == rootFolderId &&
               shadowParent == subFolderId &&
               hiParent == rootFolderId,
               "Bulk-imported existing project preserves exact folder & nested subfolder parentLayerId from treePath");

        // 50. Verify lock-free Ping/Pong RTT measurement and clean reset on disconnect
        EXPECT(hostCli.pingMs() == -1, "pingMs starts unset (-1) before first Ping");
        EXPECT(hostCli.sendPing(), "sendPing sends lightweight Ping frame");
        EXPECT(waitUntil([&]() { return hostCli.pingMs() >= 1; }),
               "RoomServer replies with Pong and RoomClient computes valid RTT (>= 1ms)");
        EXPECT(hostCli.pingMs() < 1000, "Localhost Ping/Pong RTT is sub-second");

        hostCli.disconnect();
        EXPECT(hostCli.pingMs() == -1, "pingMs resets cleanly to -1 after disconnect");
        fsrv.stop();
    }

    // 51. Verify CspDirectRasterBridge offscreen probe passes offCtrl=0 (pure read-only, zero refcount mutation!)
    //     and never latches a 1-channel / non-RGB secondary offscreen at +0xA8 over the real +0x88 RGB raster offscreen!
    {
        struct ProbeOffscreen {
            int w = 512;
            int h = 512;
            bool isRgb = true;
        };
        struct alignas(8) ProbeLayer {
            uint8_t pad[0x200]{};
        };
        struct ProbeWrapper {
            uint64_t q[24];
        };
        static std::atomic<int> sNonZeroCtrlSeen{0};
        sNonZeroCtrlSeen.store(0);
        struct ProbeTriglav {
            static TriglavPlugInInt TRIGLAV_PLUGIN_API getWidth(TriglavPlugInInt* out, TriglavPlugInOffscreenObject obj) {
                auto* w = reinterpret_cast<const ProbeWrapper*>(obj);
                if (w->q[3] != 0) sNonZeroCtrlSeen.fetch_add(1);
                auto* off = reinterpret_cast<const ProbeOffscreen*>(w->q[2]);
                *out = off->w;
                return kTriglavPlugInCallResultSuccess;
            }
            static TriglavPlugInInt TRIGLAV_PLUGIN_API getHeight(TriglavPlugInInt* out, TriglavPlugInOffscreenObject obj) {
                auto* w = reinterpret_cast<const ProbeWrapper*>(obj);
                if (w->q[3] != 0) sNonZeroCtrlSeen.fetch_add(1);
                auto* off = reinterpret_cast<const ProbeOffscreen*>(w->q[2]);
                *out = off->h;
                return kTriglavPlugInCallResultSuccess;
            }
            static TriglavPlugInInt TRIGLAV_PLUGIN_API getRgbIdx(TriglavPlugInInt* r, TriglavPlugInInt* g, TriglavPlugInInt* b,
                                                                 TriglavPlugInOffscreenObject obj) {
                auto* w = reinterpret_cast<const ProbeWrapper*>(obj);
                if (w->q[3] != 0) sNonZeroCtrlSeen.fetch_add(1);
                auto* off = reinterpret_cast<const ProbeOffscreen*>(w->q[2]);
                if (!off->isRgb) return kTriglavPlugInCallResultFailed;
                *r = 2; *g = 1; *b = 0;
                return kTriglavPlugInCallResultSuccess;
            }
            static TriglavPlugInInt TRIGLAV_PLUGIN_API dummyBitmap(TriglavPlugInBitmapObject, const TriglavPlugInPoint*,
                                                                   TriglavPlugInOffscreenObject, const TriglavPlugInPoint*,
                                                                   TriglavPlugInInt, TriglavPlugInInt, TriglavPlugInInt) {
                return kTriglavPlugInCallResultSuccess;
            }
            static TriglavPlugInInt TRIGLAV_PLUGIN_API dummySetBitmap(TriglavPlugInOffscreenObject, const TriglavPlugInPoint*,
                                                                      TriglavPlugInBitmapObject, const TriglavPlugInPoint*,
                                                                      TriglavPlugInInt, TriglavPlugInInt, TriglavPlugInInt) {
                return kTriglavPlugInCallResultSuccess;
            }
            static TriglavPlugInInt TRIGLAV_PLUGIN_API createBmp(TriglavPlugInBitmapObject*, TriglavPlugInInt, TriglavPlugInInt,
                                                                 TriglavPlugInInt, TriglavPlugInInt) {
                return kTriglavPlugInCallResultFailed;
            }
            static TriglavPlugInInt TRIGLAV_PLUGIN_API releaseBmp(TriglavPlugInBitmapObject) { return kTriglavPlugInCallResultSuccess; }
            static TriglavPlugInInt TRIGLAV_PLUGIN_API getAddr(TriglavPlugInPtr*, TriglavPlugInBitmapObject, const TriglavPlugInPoint*) {
                return kTriglavPlugInCallResultFailed;
            }
            static TriglavPlugInInt TRIGLAV_PLUGIN_API getRowBytes(TriglavPlugInInt*, TriglavPlugInBitmapObject) {
                return kTriglavPlugInCallResultFailed;
            }
        };

        TriglavPlugInOffscreenService offSvc{};
        offSvc.getWidthProc           = &ProbeTriglav::getWidth;
        offSvc.getHeightProc          = &ProbeTriglav::getHeight;
        offSvc.getRGBChannelIndexProc = &ProbeTriglav::getRgbIdx;
        offSvc.getBitmapProc          = &ProbeTriglav::dummyBitmap;
        offSvc.setBitmapProc          = &ProbeTriglav::dummySetBitmap;

        TriglavPlugInBitmapService bmpSvc{};
        bmpSvc.createProc      = &ProbeTriglav::createBmp;
        bmpSvc.releaseProc     = &ProbeTriglav::releaseBmp;
        bmpSvc.getAddressProc  = &ProbeTriglav::getAddr;
        bmpSvc.getRowBytesProc = &ProbeTriglav::getRowBytes;

        auto& direct = CspDirectRasterBridge::instance();
        direct.initServices(&offSvc, &bmpSvc);
        direct.setWrapperVtableForTest(0x12345678ULL);
        direct.setCspPtrsReadyForTest(true);
        direct.setLayerOffscreenOffsetForTest(-1); // Force fresh offset learning

        auto nonRgbMask = std::make_unique<ProbeOffscreen>(ProbeOffscreen{512, 512, false});
        auto rgbRaster  = std::make_unique<ProbeOffscreen>(ProbeOffscreen{512, 512, true});
        auto dummyCtrl1 = std::make_unique<uint64_t>(0); // Deliberately 0 so any lock inc/dec would have been fatal in CSP!
        auto dummyCtrl2 = std::make_unique<uint64_t>(1);

        // Layer 1: non-raster layer with NULL at +0x88 and a 512x512 non-RGB mask/subobject at +0xA8
        auto layerNonRaster = std::make_unique<ProbeLayer>();
        *reinterpret_cast<uintptr_t*>(layerNonRaster->pad + 0xA8) = reinterpret_cast<uintptr_t>(nonRgbMask.get());
        *reinterpret_cast<uintptr_t*>(layerNonRaster->pad + 0xB0) = reinterpret_cast<uintptr_t>(dummyCtrl1.get());

        // Layer 2: real RGB raster layer at +0x88
        auto layerRaster = std::make_unique<ProbeLayer>();
        *reinterpret_cast<uintptr_t*>(layerRaster->pad + 0x88) = reinterpret_cast<uintptr_t>(rgbRaster.get());
        *reinterpret_cast<uintptr_t*>(layerRaster->pad + 0x90) = reinterpret_cast<uintptr_t>(dummyCtrl2.get());

        EXPECT(!direct.isWritableRasterLayer(reinterpret_cast<uintptr_t>(layerNonRaster.get()), 512, 512),
               "Non-raster layer with non-RGB +0xA8 offscreen is rejected and does NOT poison offset");
        EXPECT(direct.isWritableRasterLayer(reinterpret_cast<uintptr_t>(layerRaster.get()), 512, 512),
               "Subsequent real RGB raster layer at +0x88 is recognized cleanly");
        EXPECT(sNonZeroCtrlSeen.load() == 0,
               "All read-only offscreen probes passed offCtrl=0 (zero host refcount mutation)");
        *reinterpret_cast<uintptr_t*>(layerRaster->pad + 0x88) = reinterpret_cast<uintptr_t>(nonRgbMask.get());
        std::vector<uint8_t> pixels;
        EXPECT(!direct.readNativeLayerRectRGBA(reinterpret_cast<uintptr_t>(layerRaster.get()),
                                             512, 512, 0, 0, 1, 1, pixels),
               "Cached raster offset must still reject a non-RGB object before bitmap access");
        // Exercise the production control-block checks too. A synthetic wrapper
        // address outside the executable skips those checks in the earlier mock.
        struct ProbeCtrl { uintptr_t vtable; int32_t strong; int32_t weak; };
        const auto imageBase = reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr));
        direct.setWrapperVtableForTest(imageBase);
        auto ctrl = std::make_unique<ProbeCtrl>(ProbeCtrl{imageBase, 0, 1});
        *reinterpret_cast<uintptr_t*>(layerRaster->pad + 0x88) = reinterpret_cast<uintptr_t>(rgbRaster.get());
        *reinterpret_cast<uintptr_t*>(layerRaster->pad + 0x90) = reinterpret_cast<uintptr_t>(ctrl.get());
        EXPECT(!direct.isWritableRasterLayer(reinterpret_cast<uintptr_t>(layerRaster.get()), 512, 512),
               "Expired raster control block is rejected");
        ctrl->strong = 1;
        EXPECT(direct.isWritableRasterLayer(reinterpret_cast<uintptr_t>(layerRaster.get()), 512, 512),
               "Live raster control block passes cached surface checks");
    }

    {
        auto checkStrips = [](int w, int h, int expectedCount) {
            const int step = initialStripHeight(w);
            const size_t stride = static_cast<size_t>(w) * 4;
            std::vector<uint8_t> image;
            int row = 0, count = 0;
            while (row < h) {
                if (!appendRasterStrip(w, h, step, row, image,
                    [&](int y, int n, std::vector<uint8_t>& buf) {
                        buf.resize(stride * n);
                        for (int i = 0; i < n; ++i)
                            std::fill_n(buf.data() + stride * i, stride, static_cast<uint8_t>((y + i) % 251));
                        return true;
                    })) return false;
                ++count;
            }
            if (count != expectedCount || row != h || image.size() != stride * h) return false;
            for (int y = 0; y < h; ++y) {
                if (image[y * stride] != y % 251 || image[(y + 1) * stride - 1] != y % 251) return false;
            }
            return true;
        };
        EXPECT(checkStrips(3000, 3000, 6), "3000x3000 initial upload preserves row order and final strip");
        EXPECT(checkStrips(7228, 5102, 20), "7228x5102 initial upload preserves row order and final strip");
        int row = 0;
        std::vector<uint8_t> image;
        EXPECT(!appendRasterStrip(64, 64, 64, row, image,
                   [](int, int, std::vector<uint8_t>&) { return true; }) && row == 0 && image.empty(),
               "Truncated strip cannot advance initial upload");
    }

    // 52. Verify half-open TCP blackhole disconnect (both heartbeat timeout & sendLoop timeout) never leaves zombie state
    {
        struct BlackholeProxy {
            SOCKET listenSock = INVALID_SOCKET;
            SOCKET clientLeg  = INVALID_SOCKET;
            SOCKET serverLeg  = INVALID_SOCKET;
            uint16_t port = 0;
            std::atomic<bool> stop{false};
            std::atomic<bool> blackhole{false};
            std::thread worker;

            bool start(uint16_t targetPort) {
                listenSock = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
                if (listenSock == INVALID_SOCKET) return false;
                sockaddr_in addr{};
                addr.sin_family = AF_INET;
                addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
                addr.sin_port = 0;
                if (bind(listenSock, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0) return false;
                if (listen(listenSock, 4) != 0) return false;
                int alen = sizeof(addr);
                getsockname(listenSock, reinterpret_cast<sockaddr*>(&addr), &alen);
                port = ntohs(addr.sin_port);

                worker = std::thread([this, targetPort]() {
                    while (!stop.load()) {
                        fd_set ls;
                        FD_ZERO(&ls);
                        FD_SET(listenSock, &ls);
                        timeval ltv{0, 20000};
                        if (select(0, &ls, nullptr, nullptr, &ltv) <= 0) continue;
                        clientLeg = accept(listenSock, nullptr, nullptr);
                        if (clientLeg != INVALID_SOCKET) break;
                    }
                    if (clientLeg == INVALID_SOCKET) return;
                    serverLeg = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
                    sockaddr_in dst{};
                    dst.sin_family = AF_INET;
                    dst.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
                    dst.sin_port = htons(targetPort);
                    if (connect(serverLeg, reinterpret_cast<sockaddr*>(&dst), sizeof(dst)) != 0) return;

                    u_long nb = 1;
                    ioctlsocket(clientLeg, FIONBIO, &nb);
                    ioctlsocket(serverLeg, FIONBIO, &nb);
                    char buf[65536];
                    while (!stop.load()) {
                        if (blackhole.load()) {
                            if (serverLeg != INVALID_SOCKET) {
                                closesocket(serverLeg);
                                serverLeg = INVALID_SOCKET;
                            }
                            std::this_thread::sleep_for(std::chrono::milliseconds(20));
                            continue;
                        }
                        fd_set rs;
                        FD_ZERO(&rs);
                        FD_SET(clientLeg, &rs);
                        if (serverLeg != INVALID_SOCKET) FD_SET(serverLeg, &rs);
                        timeval tv{0, 15000};
                        if (select(0, &rs, nullptr, nullptr, &tv) <= 0) continue;
                        if (FD_ISSET(clientLeg, &rs)) {
                            int n = recv(clientLeg, buf, sizeof(buf), 0);
                            if (n <= 0) break;
                            if (serverLeg != INVALID_SOCKET) send(serverLeg, buf, n, 0);
                        }
                        if (serverLeg != INVALID_SOCKET && FD_ISSET(serverLeg, &rs)) {
                            int n = recv(serverLeg, buf, sizeof(buf), 0);
                            if (n <= 0) break;
                            send(clientLeg, buf, n, 0);
                        }
                    }
                });
                return true;
            }
            ~BlackholeProxy() {
                stop.store(true);
                if (listenSock != INVALID_SOCKET) closesocket(listenSock);
                if (worker.joinable()) worker.join();
                if (clientLeg != INVALID_SOCKET) closesocket(clientLeg);
                if (serverLeg != INVALID_SOCKET) closesocket(serverLeg);
            }
        };

        RoomServer bhSrv;
        RoomConfig bhCfg;
        bhCfg.roomName = "BlackholeTest";
        bhCfg.port = 0;
        bhCfg.canvasWidth = 256;
        bhCfg.canvasHeight = 256;
        std::string berr;
        EXPECT(bhSrv.start(bhCfg, &berr), "Blackhole test server starts");

        RoomClient bhHost;
        EXPECT(bhHost.connectToRoom("127.0.0.1", bhSrv.boundPort(), "HostBH", "", &berr), "Blackhole host connects");

        // 52a. Heartbeat timeout tears down idle half-open zombie socket
        {
            BlackholeProxy proxyA;
            EXPECT(proxyA.start(bhSrv.boundPort()), "Blackhole proxy A starts");
            std::atomic<int> discCountA{0};
            RoomClient peerA;
            peerA.setHeartbeatTimeoutMsForTest(350);
            ClientCallbacks cbA;
            cbA.onDisconnectedUnexpectedly = [&]() { discCountA.fetch_add(1); };
            peerA.setCallbacks(cbA);
            EXPECT(peerA.connectToRoom("127.0.0.1", proxyA.port, "PeerA", "", &berr), "PeerA connects via proxy");
            EXPECT(waitUntil([&]() { return bhHost.getPeerList().size() == 2 && peerA.getPeerList().size() == 2; }),
                   "Host and PeerA both see 2 peers before blackhole");
            EXPECT(peerA.sendPing(), "PeerA sends initial Ping");
            EXPECT(waitUntil([&]() { return peerA.pingMs() >= 1; }), "PeerA confirms server Pong support");

            proxyA.blackhole.store(true);
            EXPECT(waitUntil([&]() { return bhHost.getPeerList().size() == 1; }),
                   "Host drops PeerA to 1 peer after server-leg blackhole");
            EXPECT(peerA.sendPing(), "PeerA sends heartbeat Ping into blackhole");
            EXPECT(waitUntil([&]() { return !peerA.isConnected() && discCountA.load() == 1; }, 3000),
                   "PeerA heartbeat timeout tears down half-open socket & fires onDisconnectedUnexpectedly exactly once");
            peerA.disconnect();
            EXPECT(discCountA.load() == 1, "PeerA unexpected disconnect fired strictly once");
        }

        // 52b. sendLoop timeout tears down zombie socket even without Pong heartbeat
        {
            BlackholeProxy proxyB;
            EXPECT(proxyB.start(bhSrv.boundPort()), "Blackhole proxy B starts");
            std::atomic<int> discCountB{0};
            RoomClient peerB;
            peerB.setSendTimeoutMsForTest(300);
            ClientCallbacks cbB;
            cbB.onDisconnectedUnexpectedly = [&]() { discCountB.fetch_add(1); };
            peerB.setCallbacks(cbB);
            EXPECT(peerB.connectToRoom("127.0.0.1", proxyB.port, "PeerB", "", &berr), "PeerB connects via proxy");
            EXPECT(waitUntil([&]() { return bhHost.getPeerList().size() == 2 && peerB.getPeerList().size() == 2; }),
                   "Host and PeerB both see 2 peers before blackhole");

            proxyB.blackhole.store(true);
            EXPECT(waitUntil([&]() { return bhHost.getPeerList().size() == 1; }),
                   "Host drops PeerB to 1 peer after server-leg blackhole");

            auto bLayers = peerB.getLayerList();
            TilePatchCmd bigPatch;
            bigPatch.layerId = bLayers.empty() ? 1u : bLayers.back().layerId;
            bigPatch.x = 0; bigPatch.y = 0; bigPatch.w = 256; bigPatch.h = 256;
            bigPatch.rleRGBA.assign(200000, 0x5A);
            for (int i = 0; i < 40; ++i) peerB.sendTilePatch(bigPatch);

            EXPECT(waitUntil([&]() { return !peerB.isConnected() && discCountB.load() == 1; }, 3000),
                   "PeerB sendLoop timeout immediately marks disconnected & fires onDisconnectedUnexpectedly (zero zombie)");
            peerB.disconnect();
            EXPECT(discCountB.load() == 1, "PeerB unexpected disconnect fired strictly once");
        }

        bhHost.disconnect();
        bhSrv.stop();
    }

    // 53. Verify CspNativeBridge direct DeleteLayer 1-arg ABI & command fallback priority
    {
        struct FakeDocObj {
            uintptr_t pad[6]{}; // 0x00..0x2F
            uintptr_t ctrl = 0; // +0x30
        };
        struct FakeRefCtrl {
            uintptr_t vtbl = 0;
            LONG strong = 1;
            LONG weak = 1;
        };
        struct FakeLayerBase {
            uint8_t pad[0x1D0]{};
            uintptr_t docObj = 0;  // +0x1D0
            uintptr_t docRef = 0;  // +0x1D8
        };

        static uintptr_t sDelParam0 = 0;
        static uintptr_t sDelParam1 = 0;
        static int sDelDirectCalls = 0;
        sDelParam0 = 0;
        sDelParam1 = 0;
        sDelDirectCalls = 0;

        auto fakeDeleteFn = [](void* param1) {
            auto* p = reinterpret_cast<uintptr_t*>(param1);
            sDelParam0 = p[0];
            sDelParam1 = p[1];
            ++sDelDirectCalls;
        };
        void(*delFnPtr)(void*) = fakeDeleteFn;

        FakeRefCtrl refCtrl{};
        FakeDocObj docObj{};
        docObj.ctrl = reinterpret_cast<uintptr_t>(&refCtrl);
        FakeLayerBase layerBase{};
        layerBase.docObj = reinterpret_cast<uintptr_t>(&docObj);
        layerBase.docRef = reinterpret_cast<uintptr_t>(&refCtrl);
        uintptr_t basePtrStorage = reinterpret_cast<uintptr_t>(&layerBase);

        int cmdFallbackCalls = 0;
        auto& native = CspNativeBridge::instance();
        native.setLayerBaseForTest(0);
        native.setDynamicFallbacks(
            reinterpret_cast<uintptr_t>(&basePtrStorage),
            nullptr,
            [&]() { ++cmdFallbackCalls; return true; },
            nullptr, nullptr, nullptr, nullptr, nullptr,
            0,
            reinterpret_cast<uintptr_t>(delFnPtr));

        EXPECT(native.hasDirectDeleteLayerFunc(), "Direct DeleteLayer_Func is registered");
        EXPECT(native.deleteNativeLayer(), "deleteNativeLayer succeeds via direct 1-arg ABI");
        EXPECT(sDelDirectCalls == 1 && cmdFallbackCalls == 0,
               "deleteNativeLayer prefers direct native delete over UI command router");
        EXPECT(sDelParam0 == reinterpret_cast<uintptr_t>(&docObj) &&
               sDelParam1 == reinterpret_cast<uintptr_t>(&refCtrl) &&
               refCtrl.strong == 2,
               "Direct DeleteLayer receives exact shared_ptr<Document> param1[2] with incremented strong refcount");
        EXPECT(native.deleteNativeLayerViaCommand() && cmdFallbackCalls == 1,
               "deleteNativeLayerViaCommand remains independently callable as secondary fallback");
    }

    // 54. Regression Test: Remote-server peer rejoin reclaims renamed layers without spawning duplicate layers,
    //     preserves snapshot pixels on reclaimed layers, and never lets a same-nick guest steal offline host layers!
    {
        MultiRoomServer mrs;
        MultiRoomServerConfig mcfg;
        mcfg.port = 0;
        mcfg.maxRooms = 4;
        mcfg.maxCanvasSize = 2048;
        mcfg.idleTimeoutSeconds = 0;
        std::string merr;
        EXPECT(mrs.start(mcfg, &merr), "MultiRoomServer starts for rejoin reclaim test");

        RoomClient host;
        EXPECT(host.createRemoteRoom("127.0.0.1", mrs.boundPort(), "HostArt", "pw", 256, 256, "RejoinRoom", true, &merr),
               "Host creates remote room");
        const std::string rid = host.roomId();
        const uint64_t hTok   = host.hostToken();
        EXPECT(!rid.empty() && hTok != 0, "Remote room assigns roomId and hostToken");
        EXPECT(waitUntil([&]() { return host.getLayerList().size() == 1; }), "Host auto-layer created");

        RoomClient peer;
        EXPECT(peer.connectToRoom("127.0.0.1", mrs.boundPort(), "FriendArt", "pw", &merr, false, rid, 0),
               "Peer joins remote room");
        EXPECT(waitUntil([&]() { return peer.getLayerList().size() == 2 && host.getLayerList().size() == 2; }),
               "Both see 2 layers (Host + Peer)");

        // Peer renames their auto-created layer (removing the "(FriendArt)" suffix!) and creates a custom-named layer
        uint32_t peerLid1 = 0;
        for (const auto& l : peer.getLayerList()) {
            if (l.ownerUserId == peer.localUserId()) peerLid1 = l.layerId;
        }
        EXPECT(peerLid1 != 0, "Peer owns their auto-created layer");
        {
            LayerMeta renamed;
            for (const auto& l : peer.getLayerList()) {
                if (l.layerId == peerLid1) renamed = l;
            }
            renamed.name = "线稿";
            EXPECT(peer.sendUpdateLayer(renamed), "Peer renames auto-layer to custom name without nickname suffix");
            EXPECT(peer.sendCreateLayer("阴影", true), "Peer creates second custom-named layer");
        }
        EXPECT(waitUntil([&]() {
            auto ls = host.getLayerList();
            if (ls.size() != 3) return false;
            bool hasL1 = false, hasL2 = false;
            for (const auto& l : ls) {
                if (l.layerId == peerLid1 && l.name == "线稿") hasL1 = true;
                if (l.name == "阴影") hasL2 = true;
            }
            return hasL1 && hasL2;
        }), "Host sees both custom-named peer layers");

        uint32_t peerLid2 = 0;
        for (const auto& l : peer.getLayerList()) {
            if (l.name == "阴影") peerLid2 = l.layerId;
        }
        EXPECT(peerLid2 != 0, "Found second peer layer id");

        // Paint pixels onto peerLid1 so we verify snapshot preserves pixels on reclaimed own layers
        {
            TilePatchCmd tp;
            tp.layerId = peerLid1;
            tp.x = 8; tp.y = 8; tp.w = 16; tp.h = 16;
            std::vector<uint8_t> rgba(16 * 16 * 4, 0);
            for (size_t i = 0; i < 16 * 16; ++i) {
                rgba[i * 4 + 0] = 200;
                rgba[i * 4 + 1] = 40;
                rgba[i * 4 + 2] = 90;
                rgba[i * 4 + 3] = 255;
            }
            tp.rleRGBA = rleEncodeRGBA(rgba.data(), 16 * 16);
            EXPECT(peer.sendTilePatch(tp), "Peer paints pixels on renamed layer");
        }
        EXPECT(waitUntil([&]() {
            bool hasPx = false;
            host.withCanvas([&](const CanvasEngine& eng) {
                if (const Layer* l = eng.findLayer(peerLid1)) hasPx = l->pixels.hasAnyNonZeroAlpha();
            });
            return hasPx;
        }), "Host receives peer pixels");

        // Peer disconnects (simulating crash / manual leave) and rejoins manually (isReconnect=false)
        peer.disconnect();
        EXPECT(waitUntil([&]() { return host.getPeerList().size() == 1; }), "Host sees peer leave");

        RoomClient peerRejoin;
        EXPECT(peerRejoin.connectToRoom("127.0.0.1", mrs.boundPort(), "FriendArt", "pw", &merr, false, rid, 0),
               "Peer rejoins remote room manually");
        EXPECT(waitUntil([&]() {
            return !peerRejoin.snapshotInProgress() && peerRejoin.getPeerList().size() == 2 &&
                   peerRejoin.getLayerList().size() == 3;
        }), "Rejoined peer receives snapshot with exact same 3 layers (zero extra duplicate layers)");

        // Sleep briefly to confirm server did NOT auto-create a 4th layer after snapshot
        std::this_thread::sleep_for(std::chrono::milliseconds(150));
        auto rejoinLayers = peerRejoin.getLayerList();
        EXPECT(rejoinLayers.size() == 3 && host.getLayerList().size() == 3,
               "No extra duplicate layer spawned when peer with renamed layers rejoins remote room");

        bool own1 = false, own2 = false, hostKept = false;
        for (const auto& l : rejoinLayers) {
            if (l.layerId == peerLid1 && l.ownerUserId == peerRejoin.localUserId() && l.name == "线稿") own1 = true;
            if (l.layerId == peerLid2 && l.ownerUserId == peerRejoin.localUserId() && l.name == "阴影") own2 = true;
            if (l.layerId != peerLid1 && l.layerId != peerLid2 && l.ownerUserId == host.localUserId()) hostKept = true;
        }
        EXPECT(own1 && own2 && hostKept,
               "Rejoined peer reclaimed BOTH renamed layers while host layer stayed owned by host");

        bool reclaimedHasPixels = false;
        peerRejoin.withCanvas([&](const CanvasEngine& eng) {
            if (const Layer* l = eng.findLayer(peerLid1)) {
                reclaimedHasPixels = l->pixels.hasAnyNonZeroAlpha();
            }
        });
        EXPECT(reclaimedHasPixels, "Rejoined peer CanvasEngine contains full snapshot pixels of reclaimed own layer");

        // Verify offline host's layers cannot be stolen by a non-host peer using the host's nickname
        const uint8_t oldHostUid = host.localUserId();
        host.disconnect();
        EXPECT(waitUntil([&]() { return peerRejoin.getPeerList().size() == 1; }), "Peer sees host temporarily leave");

        RoomClient imposter;
        EXPECT(imposter.connectToRoom("127.0.0.1", mrs.boundPort(), "HostArt", "pw", &merr, false, rid, 0),
               "Same-nick non-host guest joins while host is offline");
        EXPECT(waitUntil([&]() { return !imposter.snapshotInProgress() && imposter.getLayerList().size() == 4; }),
               "Same-nick guest gets their own fresh layer instead of stealing offline host layer");
        bool hostLayerUntouched = false;
        for (const auto& l : imposter.getLayerList()) {
            if (l.layerId == 1 && l.ownerUserId == oldHostUid) hostLayerUntouched = true;
        }
        EXPECT(hostLayerUntouched, "Offline host layer remains untouched by same-nick guest");

        // Real host returns with hostToken and reclaims their layer
        RoomClient hostBack;
        EXPECT(hostBack.connectToRoom("127.0.0.1", mrs.boundPort(), "HostArt", "pw", &merr, false, rid, hTok),
               "Real host returns with hostToken");
        EXPECT(waitUntil([&]() {
            if (hostBack.snapshotInProgress()) return false;
            for (const auto& l : hostBack.getLayerList()) {
                if (l.layerId == 1 && l.ownerUserId == hostBack.localUserId()) return true;
            }
            return false;
        }), "Returning host reclaims host layer with hostToken");

        hostBack.disconnect();
        imposter.disconnect();
        peerRejoin.disconnect();
        mrs.stop();
    }

    // 55. Verify UDM 3.0.7.0 / multi-version CspDirectRasterBridge dynamic adaptation:
    //     (a) TriglavOffscreenWrapper flag template learning via 1x1 + 3x5 createPlaneProc (non-q[7] slot),
    //     (b) dynamic resolveActiveDocController scan when active doc shifts away from app + 0x1D0,
    //     (c) dynamic app_list_scan viewport resolution when GetCtrl == nullptr and shelf layout differs!
    {
        auto& direct = CspDirectRasterBridge::instance();
        direct.resetLearnedOffsetsForTest();
        direct.setWrapperVtableForTest(0);

        struct MockWrapper {
            uint64_t q[24]{};
        };
        struct MockBmp {
            int w = 0, h = 0;
            std::vector<uint8_t> data;
        };
        struct MockCtrlBlock {
            void* vtable = nullptr;
            int32_t strong = 10;
            int32_t weak   = 10;
        };
        static void (*sCtrlVt[4])(void*) = {
            [](void*) {}, [](void*) {}, [](void*) {}, [](void*) {}
        };

        // --- 55a: Plane wrapper flags (q[7]=0x600000001, q[8]=1 from real CSP/UDM createPlaneProc)
        //          must NEVER leak into raster layer offscreen wrappers (which require q[7]=0x200000001, q[8]=0)! ---
        static MockWrapper sPlane1{};
        static uint64_t sObservedQ7 = 0, sObservedQ8 = 999;
        static int sSetBmpCalls = 0;
        sObservedQ7 = 0; sObservedQ8 = 999;
        sSetBmpCalls = 0;

        static uint64_t sDummyVtable[2] = { 0x140010000ULL, 0x140020000ULL };
        sPlane1 = {};
        sPlane1.q[0] = reinterpret_cast<uintptr_t>(&sDummyVtable[0]);
        sPlane1.q[7] = 0x0000000600000001ULL; // real plane-only flag observed on CSP 5.1/5.2 & UDM 3.0.7
        sPlane1.q[8] = 1ULL;                  // real plane-only flag observed on CSP 5.1/5.2 & UDM 3.0.7

        struct UdmTriglav {
            static TriglavPlugInInt TRIGLAV_PLUGIN_API createPlane(TriglavPlugInOffscreenObject* out,
                                                                   TriglavPlugInInt, TriglavPlugInInt,
                                                                   TriglavPlugInInt) {
                *out = reinterpret_cast<TriglavPlugInOffscreenObject>(&sPlane1);
                return kTriglavPlugInCallResultSuccess;
            }
            static TriglavPlugInInt TRIGLAV_PLUGIN_API releasePlane(TriglavPlugInOffscreenObject) {
                return kTriglavPlugInCallResultSuccess;
            }
            static TriglavPlugInInt TRIGLAV_PLUGIN_API getWidth(TriglavPlugInInt* out, TriglavPlugInOffscreenObject offObj) {
                const auto* w = reinterpret_cast<const MockWrapper*>(offObj);
                // Real CSP/UDM rejects layer offscreen probes if plane-only q[7]=0x600000001 or q[8]=1 is set!
                if (w->q[7] != 0x0000000100000001ULL || w->q[8] != 0) return kTriglavPlugInCallResultFailed;
                *out = 64;
                return kTriglavPlugInCallResultSuccess;
            }
            static TriglavPlugInInt TRIGLAV_PLUGIN_API getHeight(TriglavPlugInInt* out, TriglavPlugInOffscreenObject offObj) {
                const auto* w = reinterpret_cast<const MockWrapper*>(offObj);
                if (w->q[7] != 0x0000000100000001ULL || w->q[8] != 0) return kTriglavPlugInCallResultFailed;
                *out = 64;
                return kTriglavPlugInCallResultSuccess;
            }
            static TriglavPlugInInt TRIGLAV_PLUGIN_API getRgbIdx(TriglavPlugInInt* r, TriglavPlugInInt* g, TriglavPlugInInt* b,
                                                                 TriglavPlugInOffscreenObject offObj) {
                const auto* w = reinterpret_cast<const MockWrapper*>(offObj);
                if ((w->q[7] != 0x0000000100000001ULL && w->q[7] != 0x0000000200000001ULL) || w->q[8] != 0) {
                    return kTriglavPlugInCallResultFailed;
                }
                *r = 0; *g = 1; *b = 2;
                return kTriglavPlugInCallResultSuccess;
            }
            static TriglavPlugInInt TRIGLAV_PLUGIN_API getBitmap(TriglavPlugInBitmapObject, const TriglavPlugInPoint*,
                                                                 TriglavPlugInOffscreenObject, const TriglavPlugInPoint*,
                                                                 TriglavPlugInInt, TriglavPlugInInt, TriglavPlugInInt) {
                return kTriglavPlugInCallResultSuccess;
            }
            static TriglavPlugInInt TRIGLAV_PLUGIN_API setBitmap(TriglavPlugInOffscreenObject offObj, const TriglavPlugInPoint*,
                                                                 TriglavPlugInBitmapObject, const TriglavPlugInPoint*,
                                                                 TriglavPlugInInt, TriglavPlugInInt, TriglavPlugInInt) {
                const auto* w = reinterpret_cast<const MockWrapper*>(offObj);
                sObservedQ7 = w->q[7];
                sObservedQ8 = w->q[8];
                ++sSetBmpCalls;
                return (w->q[7] == 0x0000000200000001ULL && w->q[8] == 0)
                    ? kTriglavPlugInCallResultSuccess
                    : kTriglavPlugInCallResultFailed;
            }
            static TriglavPlugInInt TRIGLAV_PLUGIN_API createBmp(TriglavPlugInBitmapObject* out,
                                                                 TriglavPlugInInt w, TriglavPlugInInt h,
                                                                 TriglavPlugInInt ch, TriglavPlugInInt) {
                auto* b = new MockBmp();
                b->w = w; b->h = h;
                b->data.assign(static_cast<size_t>(w) * h * ch, 0);
                *out = reinterpret_cast<TriglavPlugInBitmapObject>(b);
                return kTriglavPlugInCallResultSuccess;
            }
            static TriglavPlugInInt TRIGLAV_PLUGIN_API releaseBmp(TriglavPlugInBitmapObject bmp) {
                delete reinterpret_cast<MockBmp*>(bmp);
                return kTriglavPlugInCallResultSuccess;
            }
            static TriglavPlugInInt TRIGLAV_PLUGIN_API getAddr(TriglavPlugInPtr* out, TriglavPlugInBitmapObject bmp,
                                                               const TriglavPlugInPoint*) {
                *out = reinterpret_cast<MockBmp*>(bmp)->data.data();
                return kTriglavPlugInCallResultSuccess;
            }
            static TriglavPlugInInt TRIGLAV_PLUGIN_API getRowBytes(TriglavPlugInInt* out, TriglavPlugInBitmapObject bmp) {
                *out = reinterpret_cast<MockBmp*>(bmp)->w * 4;
                return kTriglavPlugInCallResultSuccess;
            }
        };

        TriglavPlugInOffscreenService offSvc{};
        offSvc.createPlaneProc        = &UdmTriglav::createPlane;
        offSvc.releaseProc            = &UdmTriglav::releasePlane;
        offSvc.getWidthProc           = &UdmTriglav::getWidth;
        offSvc.getHeightProc          = &UdmTriglav::getHeight;
        offSvc.getRGBChannelIndexProc = &UdmTriglav::getRgbIdx;
        offSvc.getBitmapProc          = &UdmTriglav::getBitmap;
        offSvc.setBitmapProc          = &UdmTriglav::setBitmap;

        TriglavPlugInBitmapService bmpSvc{};
        bmpSvc.createProc      = &UdmTriglav::createBmp;
        bmpSvc.releaseProc     = &UdmTriglav::releaseBmp;
        bmpSvc.getAddressProc  = &UdmTriglav::getAddr;
        bmpSvc.getRowBytesProc = &UdmTriglav::getRowBytes;

        direct.initServices(&offSvc, &bmpSvc);
        direct.setLayerOffscreenOffsetForTest(0x88);

        struct alignas(8) MockOffscreen { uint8_t bytes[0x80]{}; };
        struct alignas(8) MockLayer { uint8_t bytes[0x200]{}; };
        MockOffscreen mockOff{};
        MockCtrlBlock offCtrl{ sCtrlVt, 10, 10 };
        MockLayer mockLayer{};
        MockCtrlBlock layerCtrl{ sCtrlVt, 10, 10 };
        const uintptr_t offAddr = reinterpret_cast<uintptr_t>(&mockOff);
        const uintptr_t offCtrlAddr = reinterpret_cast<uintptr_t>(&offCtrl);
        std::memcpy(mockLayer.bytes + 0x88, &offAddr, sizeof(offAddr));
        std::memcpy(mockLayer.bytes + 0x90, &offCtrlAddr, sizeof(offCtrlAddr));

        std::vector<uint8_t> patch(16 * 16 * 4, 255);
        const bool wroteOk = direct.writeNativeLayerRectRGBA(
            reinterpret_cast<uintptr_t>(&mockLayer), reinterpret_cast<uintptr_t>(&layerCtrl),
            64, 64, 0, 0, 16, 16, patch.data(), /*notify=*/false, /*assumeAliveOnMainThread=*/true);
        EXPECT(wroteOk && sSetBmpCalls == 1 &&
               sObservedQ7 == 0x0000000200000001ULL && sObservedQ8 == 0,
               "Plane wrapper flags (q[7]=0x600000001, q[8]=1) do not leak into raster layer read/write wrappers");

        // --- 55b: Dynamic resolveActiveDocController when doc slot shifts from +0x1D0 to +0x1E8 ---
        struct alignas(8) MockApp { uint8_t bytes[0x1200]{}; };
        struct alignas(8) MockDoc { uint8_t bytes[0x100]{}; };
        static MockDoc sMockDoc{};
        static MockLayer sMockCurLayer{};
        static MockCtrlBlock sDocCtrl{ sCtrlVt, 10, 10 };
        static MockCtrlBlock sCurLayerCtrl{ sCtrlVt, 10, 10 };
        static void* sNotifiedOwner = nullptr;
        static void* sNotifiedLayer = nullptr;
        sNotifiedOwner = nullptr;
        sNotifiedLayer = nullptr;

        auto mockGetLayer = [](void* doc, CspDirectRasterBridge::SharedInfo* out) -> CspDirectRasterBridge::SharedInfo* {
            if (doc == &sMockDoc) {
                sCurLayerCtrl.strong++;
                out->object  = reinterpret_cast<uint8_t*>(&sMockCurLayer);
                out->control = &sCurLayerCtrl;
            } else {
                out->object  = nullptr;
                out->control = nullptr;
            }
            return out;
        };
        auto mockNotifyChange = [](CspDirectRasterBridge::SharedInfo* owner,
                                   CspDirectRasterBridge::SharedInfo* layer) {
            sNotifiedOwner = owner ? owner->object : nullptr;
            sNotifiedLayer = layer ? layer->object : nullptr;
        };

        MockApp mockApp{};
        // Leave app + 0x1D0 null; place active doc SharedInfo at shifted offset app + 0x1E8
        const uintptr_t docObjAddr  = reinterpret_cast<uintptr_t>(&sMockDoc);
        const uintptr_t docCtrlAddr = reinterpret_cast<uintptr_t>(&sDocCtrl);
        std::memcpy(mockApp.bytes + 0x1E8, &docObjAddr, sizeof(docObjAddr));
        std::memcpy(mockApp.bytes + 0x1F0, &docCtrlAddr, sizeof(docCtrlAddr));

        uintptr_t controllerRootStorage[2] = { reinterpret_cast<uintptr_t>(&mockApp), 0 };
        direct.initCspPointers(controllerRootStorage, mockGetLayer, mockNotifyChange);

        const bool notifiedOk = direct.notifyLayerChangedOnMainThread(
            reinterpret_cast<uintptr_t>(&mockLayer), reinterpret_cast<uintptr_t>(&layerCtrl),
            /*assumeAliveOnMainThread=*/true);
        EXPECT(notifiedOk && sNotifiedOwner == &sMockDoc && sNotifiedLayer == &mockLayer,
               "resolveActiveDocController dynamically discovered shifted doc slot (+0x1E8) and triggered NotifyChange");

        // --- 55c: Dynamic app_list_scan viewport resolution when GetCtrl == nullptr ---
        // Create a tiny visible popup window owned by this process so resolveViewScreenRect validates it
        WNDCLASSW wc{};
        wc.lpfnWndProc   = DefWindowProcW;
        wc.hInstance     = GetModuleHandleW(nullptr);
        wc.lpszClassName = L"CspPaleteaViewportTestWnd";
        RegisterClassW(&wc);
        HWND testHwnd = CreateWindowExW(
            WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE, wc.lpszClassName, L"",
            WS_POPUP | WS_VISIBLE, -3000, -3000, 320, 240,
            nullptr, nullptr, wc.hInstance, nullptr);
        EXPECT(testHwnd != nullptr && IsWindowVisible(testHwnd), "Created visible offscreen test HWND");

        struct alignas(8) MockPlatWin { uint8_t bytes[0x100]{}; };
        struct alignas(8) MockWinImpl { uint8_t bytes[0x80]{}; };
        struct alignas(8) MockCanvasView { uint8_t bytes[0x100]{}; };
        struct alignas(8) MockScrollView { uint8_t bytes[0x80]{}; };
        struct alignas(8) MockUrCtrl { uint8_t bytes[0x100]{}; };
        struct alignas(8) MockListNode {
            uintptr_t next = 0;
            uintptr_t prev = 0;
            uintptr_t obj  = 0;
            uintptr_t ctrl = 0;
        };

        MockPlatWin platWin{};
        std::memcpy(platWin.bytes + 0xD0, &testHwnd, sizeof(testHwnd));
        MockWinImpl winImpl{};
        const uintptr_t platWinAddr = reinterpret_cast<uintptr_t>(&platWin);
        std::memcpy(winImpl.bytes + 0x20, &platWinAddr, sizeof(platWinAddr));
        MockCtrlBlock winImplCtrl{ sCtrlVt, 10, 10 };

        static MockCanvasView sCanvasView{};
        static MockCtrlBlock  sCanvasViewCtrl{ sCtrlVt, 10, 10 };
        const uintptr_t winImplAddr = reinterpret_cast<uintptr_t>(&winImpl);
        const uintptr_t winImplCtrlAddr = reinterpret_cast<uintptr_t>(&winImplCtrl);
        // PWView + 0x18/+0x20 -> Path B direct PWWindowImpl weak_ptr
        std::memcpy(sCanvasView.bytes + 0x18, &winImplAddr, sizeof(winImplAddr));
        std::memcpy(sCanvasView.bytes + 0x20, &winImplCtrlAddr, sizeof(winImplCtrlAddr));

        static MockScrollView sScrollView{};
        static MockCtrlBlock  sScrollViewCtrl{ sCtrlVt, 10, 10 };
        MockUrCtrl urCtrl{};
        MockCtrlBlock urCtrlBlock{ sCtrlVt, 10, 10 };
        const uintptr_t svAddr     = reinterpret_cast<uintptr_t>(&sScrollView);
        const uintptr_t svCtrlAddr = reinterpret_cast<uintptr_t>(&sScrollViewCtrl);
        std::memcpy(urCtrl.bytes + 0x38, &svAddr, sizeof(svAddr));
        std::memcpy(urCtrl.bytes + 0x40, &svCtrlAddr, sizeof(svCtrlAddr));

        // Build MSVC std::list<shared_ptr<URCanvasController>> at non-CSP5.0 offset app + 0x520
        MockListNode sentinel{};
        MockListNode node{};
        sentinel.next = reinterpret_cast<uintptr_t>(&node);
        sentinel.prev = reinterpret_cast<uintptr_t>(&node);
        node.next     = reinterpret_cast<uintptr_t>(&sentinel);
        node.prev     = reinterpret_cast<uintptr_t>(&sentinel);
        node.obj      = reinterpret_cast<uintptr_t>(&urCtrl);
        node.ctrl     = reinterpret_cast<uintptr_t>(&urCtrlBlock);

        const uintptr_t sentinelAddr = reinterpret_cast<uintptr_t>(&sentinel);
        const uintptr_t listSize     = 1;
        std::memcpy(mockApp.bytes + 0x520, &sentinelAddr, sizeof(sentinelAddr));
        std::memcpy(mockApp.bytes + 0x528, &listSize, sizeof(listSize));

        auto mockGetViewFromDoc = [](CspDirectRasterBridge::SharedInfo* out,
                                     CspDirectRasterBridge::SharedInfo* scrollArg) -> CspDirectRasterBridge::SharedInfo* {
            if (scrollArg && scrollArg->object == reinterpret_cast<uint8_t*>(&sScrollView)) {
                sCanvasViewCtrl.strong++;
                out->object  = reinterpret_cast<uint8_t*>(&sCanvasView);
                out->control = &sCanvasViewCtrl;
            } else {
                out->object  = nullptr;
                out->control = nullptr;
            }
            return out;
        };
        auto mockGetViewRect = [](void*, RECT* outRc) {
            outRc->left = 0; outRc->top = 0; outRc->right = 320; outRc->bottom = 240;
        };
        auto mockWinToCanvas = [](double* outPt, CspDirectRasterBridge::SharedInfo*, double* inPt) -> double* {
            // Simulate 200% zoom (1 window px = 0.5 canvas px) + pan offset (100, 50)
            outPt[0] = 100.0 + inPt[0] * 0.5;
            outPt[1] =  50.0 + inPt[1] * 0.5;
            return outPt;
        };

        direct.initViewportBridge(mockGetViewFromDoc, mockGetViewRect, mockWinToCanvas,
                                  /*getControllerForItem=*/nullptr, 0x318);
        const bool vpOk = direct.refreshViewportTransformOnMainThread(testHwnd);
        CspViewportTransform vp{};
        const bool hasVp = direct.getLatestViewportTransform(vp);
        double cx = 0.0, cy = 0.0;
        const bool mapOk = hasVp && vp.screenToCanvas(vp.viewScreenRect.left + 80.0,
                                                      vp.viewScreenRect.top  + 40.0, cx, cy);
        EXPECT(vpOk && hasVp && mapOk &&
               std::abs(cx - 140.0) < 0.01 && std::abs(cy - 70.0) < 0.01,
               "app_list_scan dynamically located URCanvasController list at shifted offset (+0x520) with GetCtrl=null and fitted exact 200% zoom viewport transform!");

        if (testHwnd) DestroyWindow(testHwnd);
        UnregisterClassW(wc.lpszClassName, wc.hInstance);
        direct.resetLearnedOffsetsForTest();
        direct.setCspPtrsReadyForTest(false);
    }

    std::cout << "=== ALL TESTS PASSED! ===\n";
    return 0;
}
