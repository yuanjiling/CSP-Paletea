// Native CSP Multi-Layer Direct Sync Engine (sparse 64x64 tiles, Z-order & folder sync).
#include "plugin_ui_internal.h"
#include "csp_paletea/raster_strip.h"
#include <chrono>

namespace cspdp {
using namespace ui_internal;

static const char* initialReadPauseReason(uintptr_t expectedDoc) {
    if ((GetAsyncKeyState(VK_LBUTTON) & 0x8000) != 0) return "pointer";
    if (CspProcessBridge::instance().msSinceLastUndoKey() < 95ULL) return "undo";
    if (expectedDoc && CspNativeBridge::instance().getCurrentDocumentRootPtr() != expectedDoc)
        return "document";
    return nullptr;
}

void TeaDrawWindow::flushDeferredRemoteLayerDirect(uint32_t roomLayerId) {
    if (!directRasterMode_ || !client_.isConnected()) return;
    const uint16_t cw = client_.canvasWidth();
    const uint16_t ch = client_.canvasHeight();
    if (cw == 0 || ch == 0) return;

    uintptr_t nPtr = 0, nCtrl = 0;
    int rx = 0, ry = 0, rw = 0, rh = 0;
    std::vector<uint8_t> rectBuf;
    client_.withCanvas([&](const CanvasEngine& engine) {
        const Layer* l = engine.findLayer(roomLayerId);
        if (!l || l->meta.isFolder || l->pixels.empty()) return;
        int exL = 0, exT = 0, exR = 0, exB = 0;
        if (!l->pixels.computeTightBounds(cw, ch, exL, exT, exR, exB)) return;
        rx = exL; ry = exT; rw = exR - exL; rh = exB - exT;
        rectBuf.resize(static_cast<size_t>(rw) * rh * 4u);
        l->pixels.readRectRGBA(rx, ry, rw, rh, rectBuf.data());
    });
    if (rw <= 0 || rh <= 0 || rectBuf.empty()) return;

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
                                         b.lastSyncedTiles, bufPtr->data());
            b.lastSyncedTiles.writeRectRGBA(rx, ry, rw, rh, bufPtr->data());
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
            static std::atomic<int> flushFailLogs{0};
            if (flushFailLogs.fetch_add(1) < 5) {
                writeUiLog("flushDeferredRemoteLayerDirect writeNativeLayerRectRGBA failed for layerId=" +
                           std::to_string(roomLayerId) + " rect=(" + std::to_string(rx) + "," +
                           std::to_string(ry) + "," + std::to_string(rw) + "x" + std::to_string(rh) + ")");
            }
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
    hostImportInFlight_.store(true, std::memory_order_release);
    const bool posted = CspProcessBridge::instance().runOnCspMainThread([this, cw, ch, sessionGen, expectedDoc, uiHwnd]() {
        struct ImportInFlightGuard {
            TeaDrawWindow* self;
            ~ImportInFlightGuard() { self->hostImportInFlight_.store(false, std::memory_order_release); }
        } importGuard{this};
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

        std::vector<NativeCspLayerInfo> importItems;
        size_t writableCount = 0;
        for (const auto& l : allLayers) {
            if (isPaperLayerName(l.nameUtf8) || isExcluded3DLayerName(l.nameUtf8)) continue;
            if (!l.isGroup) {
                if (!direct.isWritableRasterLayer(l.ptr, cw, ch)) continue;
                ++writableCount;
            }
            importItems.push_back(l);
        }

        // If the existing project has no writable raster layers yet (e.g. Paper/Vector/3D only), create one cleanly
        if (writableCount == 0) {
            if (native.createNativeLayer()) {
                NativeCspLayerInfo cur{};
                if (native.getCurrentLayer(cur) && !isPaperLayerName(cur.nameUtf8) &&
                    !isExcluded3DLayerName(cur.nameUtf8) &&
                    direct.isWritableRasterLayer(cur.ptr, cw, ch)) {
                    importItems.push_back(cur);
                    ++writableCount;
                }
            }
        }
        if (writableCount == 0) return;

        // Sparse 64x64 tile storage allocates 0 bytes for blank tiles across Server & Clients,
        // so ALL existing folders and writable raster layers are imported cleanly 1:1 with ZERO flattening!
        writeUiLog("importExisting: total=" + std::to_string(allLayers.size()) +
                   " writable=" + std::to_string(writableCount) + " (sparse native full-tree import)");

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
            bool alreadyTracked = false;
            {
                std::lock_guard<std::mutex> lk(directSyncMutex_);
                if (directPtrToRoom_.count(l.ptr) > 0 || pendingUserNativePtrs_.count(l.ptr) > 0) {
                    alreadyTracked = true;
                } else {
                    pendingUserNativePtrs_.insert(l.ptr);
                    pendingUserNativeLayers_.push_back(PendingLocalNativeLayer{
                        l.ptr, l.ptrRef, l.isGroup, 0, l.parentPtr, l.nameUtf8, l.treePath, true});
                    if (!l.isGroup) {
                        pendingInitialPushPtrs_.insert(l.ptr);
                    }
                }
            }
            if (!alreadyTracked) {
                client_.sendCreateLayerFull(m);
            }
        }
    });
    if (!posted) {
        hostImportInFlight_.store(false, std::memory_order_release);
    }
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

void TeaDrawWindow::requeueInitialUpload(uint64_t sessionGen, uint32_t roomLayerId, uintptr_t nativePtr) {
    std::lock_guard<std::mutex> lk(sendQueueMutex_);
    if (sessionGen != directSessionGen_.load(std::memory_order_acquire)) return;
    initialUploadQueue_.push_back({roomLayerId, nativePtr});
}

void TeaDrawWindow::resumePendingInitialUploadsIfReady() {
    if (!directRasterMode_ || !client_.isConnected()) return;
    if (initialUploadInFlight_.load(std::memory_order_acquire)) return;
    if ((GetAsyncKeyState(VK_LBUTTON) & 0x8000) != 0) return;
    if (CspProcessBridge::instance().msSinceLastUndoKey() < 95ULL) return;
    bool hasPending = false;
    {
        std::lock_guard<std::mutex> lk(sendQueueMutex_);
        hasPending = !initialUploadQueue_.empty();
    }
    if (hasPending) {
        uintptr_t expectedDoc = 0;
        {
            std::lock_guard<std::mutex> lk(directSyncMutex_);
            expectedDoc = boundDocRootPtr_;
        }
        if (expectedDoc && CspNativeBridge::instance().getCurrentDocumentRootPtr() != expectedDoc) return;
        pumpNextInitialUpload();
    }
}

void TeaDrawWindow::uploadInitialNativeLayerPixels(uint32_t roomLayerId, uintptr_t nativePtr, uint16_t cw, uint16_t ch) {
    const uint64_t sessionGen = directSessionGen_.load(std::memory_order_acquire);
    uintptr_t expectedDoc = 0;
    {
        std::lock_guard<std::mutex> lk(directSyncMutex_);
        expectedDoc = boundDocRootPtr_;
    }

    const bool posted = CspProcessBridge::instance().runOnCspMainThread([this, sessionGen, expectedDoc, roomLayerId, nativePtr, cw, ch]() {
        auto finishAndAdvance = [&]() {
            if (sessionGen == directSessionGen_.load(std::memory_order_acquire)) {
                initialUploadInFlight_.store(false, std::memory_order_release);
                pumpNextInitialUpload();
            }
        };
        auto pauseAndRequeue = [&]() {
            if (sessionGen != directSessionGen_.load(std::memory_order_acquire)) return;
            {
                std::lock_guard<std::mutex> lk(sendQueueMutex_);
                initialUploadQueue_.push_front({roomLayerId, nativePtr});
            }
            initialUploadInFlight_.store(false, std::memory_order_release);
        };

        if (sessionGen != directSessionGen_.load(std::memory_order_acquire) ||
            !directRasterMode_ || !client_.isConnected()) {
            if (sessionGen == directSessionGen_.load(std::memory_order_acquire)) {
                initialUploadInFlight_.store(false, std::memory_order_release);
            }
            return;
        }
        // Yield immediately if user is actively drawing, pressing Undo/Redo, or viewing another tab
        if (auto reason = initialReadPauseReason(expectedDoc)) {
            writeUiLog("uploadInitial pause: rid=" + std::to_string(roomLayerId) + " reason=" + reason);
            pauseAndRequeue();
            return;
        }

        uint64_t seqSnap = 0;
        bool bound = false;
        {
            std::lock_guard<std::mutex> lk(directSyncMutex_);
            auto it = roomToDirect_.find(roomLayerId);
            bound = it != roomToDirect_.end() && it->second.nativePtr == nativePtr;
            if (bound) seqSnap = it->second.writeSeq;
        }
        if (!bound) {
            finishAndAdvance();
            return;
        }
        auto& direct = CspDirectRasterBridge::instance();
        int exL = 0, exT = 0, exR = 0, exB = 0;
        if (!direct.getNativeLayerExtentRect(nativePtr, cw, ch, exL, exT, exR, exB)) {
            finishAndAdvance();
            return;
        }
        exL = std::clamp(exL, 0, static_cast<int>(cw));
        exT = std::clamp(exT, 0, static_cast<int>(ch));
        exR = std::clamp(exR, 0, static_cast<int>(cw));
        exB = std::clamp(exB, 0, static_cast<int>(ch));
        if (exR <= exL || exB <= exT) {
            // Empty layer -> 0ms, 0 bytes sent; move straight to next layer!
            finishAndAdvance();
            return;
        }

        const int uL = (exL / kTileSize) * kTileSize;
        const int uT = (exT / kTileSize) * kTileSize;
        const int uR = std::min<int>(cw, ((exR + kTileSize - 1) / kTileSize) * kTileSize);
        const int uB = std::min<int>(ch, ((exB + kTileSize - 1) / kTileSize) * kTileSize);

        auto payload = std::make_unique<DirectReadPayload>();
        payload->roomLayerId = roomLayerId;
        payload->writeSeq    = seqSnap;
        payload->canvasW     = cw;
        payload->canvasH     = ch;
        payload->ux = uL; payload->uy = uT;
        payload->uw = uR - uL; payload->uh = uB - uT;
        payload->exL = exL; payload->exT = exT;
        payload->exR = exR; payload->exB = exB;
        payload->source      = DirectReadPayload::Source::Initial;
        payload->sessionGen  = sessionGen;
        payload->layerPtr    = nativePtr;

        writeUiLog("uploadInitial start: rid=" + std::to_string(roomLayerId) +
                   " ext=(" + std::to_string(exL) + "," + std::to_string(exT) + "," +
                   std::to_string(exR) + "," + std::to_string(exB) + ") rect=" +
                   std::to_string(payload->uw) + "x" + std::to_string(payload->uh));

        const uint64_t totalPixels = static_cast<uint64_t>(payload->uw) * payload->uh;
        if (totalPixels <= 1024ULL * 1024ULL) {
            // Small layer (<= 1 MP): fast single-shot read with zero extra strip allocation
            if (!direct.readNativeLayerRectRGBA(nativePtr, cw, ch, payload->ux, payload->uy,
                                                payload->uw, payload->uh, payload->rectRGBA)) {
                writeUiLog("uploadInitial readNativeLayerRectRGBA failed!");
                finishAndAdvance();
                return;
            }
            writeUiLog("uploadInitial readOk: rid=" + std::to_string(roomLayerId));
            enqueueDirectReadPayload(std::move(payload));
            return;
        }

        const int stripH = initialStripHeight(payload->uw);
        writeUiLog("uploadInitial sliced: rid=" + std::to_string(roomLayerId) +
                   " rows=" + std::to_string(stripH));

        auto job = std::make_shared<DirectReadSliceJob>();
        job->sessionGen      = sessionGen;
        job->layerPtr        = nativePtr;
        job->expectedDocRoot = expectedDoc;
        job->nextRowOff      = 0;
        job->stripHeight     = stripH;
        job->payload         = std::move(payload);

        pumpInitialUploadSlice(std::move(job), false);
    });
    if (!posted && sessionGen == directSessionGen_.load(std::memory_order_acquire)) {
        requeueInitialUpload(sessionGen, roomLayerId, nativePtr);
        initialUploadInFlight_.store(false, std::memory_order_release);
    }
}

bool TeaDrawWindow::DirectReadSliceJob::readNextStrip() {
    auto& p = *payload;
    return appendRasterStrip(p.uw, p.uh, stripHeight, nextRowOff, p.rectRGBA,
        [&](int row, int rows, std::vector<uint8_t>& strip) {
            return CspDirectRasterBridge::instance().readNativeLayerRectRGBA(
                layerPtr, p.canvasW, p.canvasH, p.ux, p.uy + row, p.uw, rows,
                strip, currentExtentEmpty);
        });
}

void TeaDrawWindow::pumpInitialUploadSlice(std::shared_ptr<DirectReadSliceJob> job, bool deferFirstSlice) {
    if (!job || !job->payload) {
        initialUploadInFlight_.store(false, std::memory_order_release);
        return;
    }

    auto runSlice = [this, job]() {
        const uint64_t curGen = directSessionGen_.load(std::memory_order_acquire);
        if (job->sessionGen != curGen || !directRasterMode_ || !client_.isConnected()) {
            if (job->sessionGen == curGen) {
                initialUploadInFlight_.store(false, std::memory_order_release);
            }
            return;
        }
        auto finishAndAdvance = [&]() {
            if (job->sessionGen == directSessionGen_.load(std::memory_order_acquire)) {
                initialUploadInFlight_.store(false, std::memory_order_release);
                pumpNextInitialUpload();
            }
        };
        auto pauseAndRequeue = [&]() {
            if (job->sessionGen != directSessionGen_.load(std::memory_order_acquire)) return;
            {
                std::lock_guard<std::mutex> lk(sendQueueMutex_);
                initialUploadQueue_.push_front({job->payload->roomLayerId, job->layerPtr});
            }
            initialUploadInFlight_.store(false, std::memory_order_release);
        };

        // Yield immediately on pen-down, Undo/Redo, or tab switch; requeue so re-read is clean & tear-free!
        if (auto reason = initialReadPauseReason(job->expectedDocRoot)) {
            writeUiLog("uploadInitial pause: rid=" + std::to_string(job->payload->roomLayerId) +
                       " row=" + std::to_string(job->nextRowOff) + " reason=" + reason);
            pauseAndRequeue();
            return;
        }
        auto& p = *job->payload;
        bool bound = false;
        bool unchanged = false;
        {
            std::lock_guard<std::mutex> lk(directSyncMutex_);
            auto it = roomToDirect_.find(p.roomLayerId);
            bound = it != roomToDirect_.end() && it->second.nativePtr == job->layerPtr;
            unchanged = bound && it->second.writeSeq == p.writeSeq;
        }
        if (!unchanged) {
            if (bound) pauseAndRequeue();
            else finishAndAdvance();
            return;
        }
        const auto started = std::chrono::steady_clock::now();
        if (!job->readNextStrip()) {
            writeUiLog("uploadInitial readNativeLayerRectRGBA(slice) failed!");
            finishAndAdvance();
            return;
        }

        const auto elapsed = std::chrono::steady_clock::now() - started;
        job->maxStripMs = std::max<uint64_t>(job->maxStripMs,
            std::chrono::duration_cast<std::chrono::milliseconds>(elapsed).count());
        if (job->nextRowOff >= p.uh) {
            writeUiLog("uploadInitial readOk: rid=" + std::to_string(p.roomLayerId) +
                       " maxStripMs=" + std::to_string(job->maxStripMs));
            enqueueDirectReadPayload(std::move(job->payload));
            return;
        }
        // Yield back to CSP's message loop and continue on the next turn!
        pumpInitialUploadSlice(job, true);
    };

    if (job->nextRowOff == 0 && !deferFirstSlice) {
        runSlice();
    } else if (!CspProcessBridge::instance().runOnCspMainThread(std::move(runSlice))) {
        if (job->sessionGen == directSessionGen_.load(std::memory_order_acquire)) {
            requeueInitialUpload(job->sessionGen, job->payload->roomLayerId, job->layerPtr);
            initialUploadInFlight_.store(false, std::memory_order_release);
        }
    }
}

void TeaDrawWindow::enqueueDirectReadPayload(std::unique_ptr<DirectReadPayload> payload) {
    if (!payload) return;
    {
        std::lock_guard<std::mutex> lk(sendQueueMutex_);
        if (payload->source != DirectReadPayload::Source::Initial) {
            // Live user stroke: jump ahead of any queued background initial-layer uploads for OTHER layers!
            const uint32_t targetRid = payload->roomLayerId;
            auto insertPos = sendQueue_.end();
            for (auto it = sendQueue_.begin(); it != sendQueue_.end(); ++it) {
                if (*it && (*it)->source == DirectReadPayload::Source::Initial && (*it)->roomLayerId != targetRid) {
                    insertPos = it;
                    break;
                }
            }
            sendQueue_.insert(insertPos, std::move(payload));
        } else {
            sendQueue_.push_back(std::move(payload));
        }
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
            const bool wasInitial = item->source == DirectReadPayload::Source::Initial;
            const auto gen = item->sessionGen;
            if (gen != directSessionGen_.load(std::memory_order_acquire)) continue;
            const auto rid = item->roomLayerId;
            const auto started = GetTickCount64();
            handleDirectReadResult(item.release());
            const auto elapsed = GetTickCount64() - started;
            if (elapsed >= 100) {
                writeUiLog("sendWorker slow: rid=" + std::to_string(rid) +
                           " initial=" + std::to_string(wasInitial) + " ms=" + std::to_string(elapsed));
            }
            if (wasInitial && gen == directSessionGen_.load(std::memory_order_acquire)) {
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
            const std::string expectedClipName = client_.roomBaseProjectName();
            // 1. Check local .clip match IMMEDIATELY (0ms wait if the friend already opened the same .clip!)
            if (tryMatchOpenLocalClip(cw, ch, roomLayers, expectedClipName)) {
                // Matched 1:1 to open .clip!
            } else if (client_.welcomeHasProjectMeta()) {
                // Authoritative protocol declaration from WelcomeExt — ZERO 900ms blind guessing!
                if (client_.roomHasBaseProject()) {
                    // Server confirmed a .clip base project is attached; wait cleanly for ProjectFileBegin/End.
                    projectFileIncoming_.store(true, std::memory_order_release);
                    return;
                }
                if (autoOpenBlankCanvasInCsp(cw, ch)) {
                    return;
                }
                autoOpenedBlankCanvas_ = true;
            } else {
                // Backward compatibility for older servers without WelcomeExt base-project metadata
                if (joinConnectedTick_ != 0 && (GetTickCount64() - joinConnectedTick_) < 900ULL) {
                    return;
                }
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
                writeUiLog("docBindingBlocked: curRoot=" + std::to_string(curRoot) +
                           " preRoot=" + std::to_string(preAutoOpenDocRootPtr_) +
                           " curSize=" + std::to_string(curW) + "x" + std::to_string(curH) +
                           " wantSize=" + std::to_string(cw) + "x" + std::to_string(ch));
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
    // P1 #3: If a REMOTE peer deleted a layer (i.e. NOT in locallyDeletedRoomLayers_), queue it for reliable
    // native deletion with mouse-idle deferral, direct native delete + command fallback, and bounded retries!
    // Safety guard: NEVER prune when roomLayers is empty (e.g. transient disconnect/snapshot reset)!
    std::vector<PendingRemoteDeleteLayer> deleteBatch;
    uintptr_t boundDocSnapForSync = 0;
    const uint64_t syncSessionGen = directSessionGen_.load(std::memory_order_acquire);
    const uint64_t deleteNowTick  = GetTickCount64();
    const bool userDrawingNow     = ((GetAsyncKeyState(VK_LBUTTON) & 0x8000) != 0);
    {
        std::unordered_set<uint32_t> activeRoomIds;
        for (const auto& rl : roomLayers) activeRoomIds.insert(rl.layerId);
        std::lock_guard<std::mutex> lk(directSyncMutex_);
        boundDocSnapForSync = boundDocRootPtr_;
        if (!activeRoomIds.empty()) {
            for (auto it = roomToDirect_.begin(); it != roomToDirect_.end(); ) {
                if (activeRoomIds.find(it->first) == activeRoomIds.end()) {
                    if (locallyDeletedRoomLayers_.count(it->first) == 0 && it->second.nativePtr != 0) {
                        if (pendingRemoteDeletePtrs_.insert(it->second.nativePtr).second) {
                            PendingRemoteDeleteLayer item;
                            item.roomLayerId = it->first;
                            item.nativePtr   = it->second.nativePtr;
                            item.nativeCtrl  = it->second.nativeCtrl;
                            pendingRemoteDeletes_.push_back(item);
                        }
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
        if (!pendingRemoteDeletes_.empty() && !userDrawingNow &&
            !remoteDeleteInFlight_.load(std::memory_order_acquire)) {
            std::deque<PendingRemoteDeleteLayer> remaining;
            while (!pendingRemoteDeletes_.empty()) {
                auto item = pendingRemoteDeletes_.front();
                pendingRemoteDeletes_.pop_front();
                if (item.nextTryTick == 0 || deleteNowTick >= item.nextTryTick) {
                    deleteBatch.push_back(item);
                } else {
                    remaining.push_back(item);
                }
            }
            pendingRemoteDeletes_ = std::move(remaining);
            if (!deleteBatch.empty()) {
                remoteDeleteInFlight_.store(true, std::memory_order_release);
            }
        }
    }

    if (!deleteBatch.empty()) {
        const bool postedDel = CspProcessBridge::instance().runOnCspMainThread([this, syncSessionGen, deleteBatch, boundDocSnapForSync, cw, ch]() {
            struct InFlightReset {
                std::atomic<bool>& flag;
                ~InFlightReset() { flag.store(false, std::memory_order_release); }
            } resetGuard{remoteDeleteInFlight_};

            if (syncSessionGen != directSessionGen_.load(std::memory_order_acquire) ||
                !directRasterMode_ || !client_.isConnected()) {
                return;
            }
            auto& native = CspNativeBridge::instance();
            auto& direct = CspDirectRasterBridge::instance();
            auto requeueAll = [&](uint64_t delayMs) {
                const uint64_t retryAt = GetTickCount64() + delayMs;
                std::lock_guard<std::mutex> lk(directSyncMutex_);
                if (syncSessionGen != directSessionGen_.load(std::memory_order_acquire)) return;
                for (auto item : deleteBatch) {
                    item.nextTryTick = retryAt;
                    pendingRemoteDeletePtrs_.insert(item.nativePtr);
                    pendingRemoteDeletes_.push_back(item);
                }
            };
            if (boundDocSnapForSync != 0 && native.getCurrentDocumentRootPtr() != boundDocSnapForSync) {
                requeueAll(300ULL);
                return;
            }
            if ((GetAsyncKeyState(VK_LBUTTON) & 0x8000) != 0) {
                requeueAll(200ULL);
                return;
            }

            NativeCspLayerInfo prevLayer{};
            bool hadPrev = native.getCurrentLayer(prevLayer);
            std::unordered_set<uintptr_t> deletedPtrs;
            for (const auto& item : deleteBatch) deletedPtrs.insert(item.nativePtr);

            auto isPtrStillInTree = [&](uintptr_t ptr) -> bool {
                for (const auto& alive : native.listAllLayersRecursive()) {
                    if (alive.ptr == ptr) return true;
                }
                return false;
            };

            std::vector<PendingRemoteDeleteLayer> retryItems;
            std::vector<uintptr_t> finishedPtrs;

            direct.runWithoutCspUndoOnMainThread([&]() {
                for (auto item : deleteBatch) {
                    if (!isPtrStillInTree(item.nativePtr)) {
                        finishedPtrs.push_back(item.nativePtr);
                        continue;
                    }
                    NativeCspLayerInfo target{};
                    target.ptr    = item.nativePtr;
                    target.ptrRef = item.nativeCtrl;
                    bool selOk    = native.selectNativeLayer(target, true);
                    bool removed  = false;
                    const char* method = "none";
                    if (selOk) {
                        if (native.hasDirectDeleteLayerFunc() && native.deleteNativeLayerDirect()) {
                            method = "direct";
                            removed = !isPtrStillInTree(item.nativePtr);
                        }
                        if (!removed && native.deleteNativeLayerViaCommand()) {
                            method = "cmd";
                            removed = !isPtrStillInTree(item.nativePtr);
                        }
                    }

                    writeUiLog("remoteDelete: rid=" + std::to_string(item.roomLayerId) +
                               " sel=" + std::to_string(selOk ? 1 : 0) +
                               " via=" + method +
                               " removed=" + std::to_string(removed ? 1 : 0) +
                               " attempt=" + std::to_string(item.attempts + 1));

                    if (removed) {
                        finishedPtrs.push_back(item.nativePtr);
                        continue;
                    }

                    // Immediately hide + wipe pixels on first miss so the visual canvas matches right away
                    // even while we retry native removal from the Layer Palette!
                    if (!item.fallbackApplied) {
                        direct.setNativeLayerVisibleOnMainThread(item.nativePtr, item.nativeCtrl, false);
                        int exL = 0, exT = 0, exR = 0, exB = 0;
                        if (direct.getNativeLayerExtentRect(item.nativePtr, cw, ch, exL, exT, exR, exB)) {
                            exL = std::clamp(exL, 0, static_cast<int>(cw));
                            exT = std::clamp(exT, 0, static_cast<int>(ch));
                            exR = std::clamp(exR, 0, static_cast<int>(cw));
                            exB = std::clamp(exB, 0, static_cast<int>(ch));
                            if (exR > exL && exB > exT) {
                                std::vector<uint8_t> zeros(static_cast<size_t>(exR - exL) * (exB - exT) * 4, 0);
                                direct.writeNativeLayerRectRGBA(item.nativePtr, item.nativeCtrl, cw, ch,
                                                                exL, exT, exR - exL, exB - exT, zeros.data());
                            }
                        }
                        item.fallbackApplied = true;
                    }

                    ++item.attempts;
                    if (item.attempts < 6) {
                        static constexpr uint64_t kRetryDelaysMs[] = {250, 500, 1000, 1500, 2000, 2000};
                        const uint64_t delay = kRetryDelaysMs[std::min(item.attempts - 1, 5)];
                        item.nextTryTick = GetTickCount64() + delay;
                        retryItems.push_back(item);
                    } else {
                        finishedPtrs.push_back(item.nativePtr);
                    }
                }
                if (hadPrev && deletedPtrs.count(prevLayer.ptr) == 0 && isPtrStillInTree(prevLayer.ptr)) {
                    native.selectNativeLayer(prevLayer, true);
                }
            });

            {
                std::lock_guard<std::mutex> lk(directSyncMutex_);
                if (syncSessionGen != directSessionGen_.load(std::memory_order_acquire)) return;
                for (uintptr_t p : finishedPtrs) {
                    pendingRemoteDeletePtrs_.erase(p);
                }
                for (const auto& item : retryItems) {
                    pendingRemoteDeletePtrs_.insert(item.nativePtr);
                    pendingRemoteDeletes_.push_back(item);
                }
            }
        });
        if (!postedDel) {
            std::lock_guard<std::mutex> lk(directSyncMutex_);
            for (const auto& item : deleteBatch) {
                pendingRemoteDeletePtrs_.insert(item.nativePtr);
                pendingRemoteDeletes_.push_back(item);
            }
            remoteDeleteInFlight_.store(false, std::memory_order_release);
        }
    }

    // P1 #3: Apply remote LayerReorder (Z-order) and Layer Folder re-parenting back into native CSP Layer Palette!
    {
        std::vector<uint32_t> roomBoundOrder;
        std::unordered_map<uint32_t, std::pair<uintptr_t, uintptr_t>> ridToNative;
        std::unordered_map<uint32_t, uint32_t> ridToWantParentRid;
        uint64_t roomReorderSeq = 0;
        uint8_t  roomReorderSenderUid = 0;
        uint32_t ackedReorderOpId = 0;
        client_.getLastReorderInfo(roomReorderSeq, roomReorderSenderUid, &ackedReorderOpId);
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
                    // If this layer has an unacknowledged local metadata/parent update in flight,
                    // keep our desired local parentLayerId so remoteReorder never yanks a folder child out!
                    const bool localMetaPending = (it->second.pendingMetaSentTick != 0 &&
                                                   nowTick >= it->second.pendingMetaSentTick &&
                                                   (nowTick - it->second.pendingMetaSentTick) < 4000ULL);
                    ridToWantParentRid[rl.layerId] = localMetaPending
                        ? it->second.lastParentLayerId
                        : rl.parentLayerId;
                }
            }
            // Never run remoteReorder while the host is still bulk-importing/binding its own local project tree!
            if (pendingUserNativeLayers_.empty()) {
                shouldApplyOrder = layerOrderSync_.shouldApplyRoomOrder(
                    roomBoundOrder, roomReorderSeq, roomReorderSenderUid, myUid, nowTick, userHoldingMouse, ackedReorderOpId);
            }
        }
        if (shouldApplyOrder) {
            CspProcessBridge::instance().runOnCspMainThread([this, sessionGenSnap, roomBoundOrder, ridToNative,
                                                             ridToWantParentRid, boundDocSnapForSync]() {
                std::vector<uint32_t> finalObservedOrder;
                std::unordered_map<uint32_t, uint32_t> finalActualParentRid;
                bool needFollowupReorder = false;
                struct FinishGuard {
                    TeaDrawWindow* self;
                    uint64_t gen;
                    std::vector<uint32_t>& observed;
                    std::unordered_map<uint32_t, uint32_t>& actualParents;
                    bool& rearmReorder;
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
                            if (rearmReorder) {
                                self->layerOrderSync_.markRemoteLayerBound();
                            }
                        }
                    }
                } finishGuard{this, sessionGenSnap, finalObservedOrder, finalActualParentRid, needFollowupReorder};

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

                std::unordered_set<uint32_t> aliveBeforeSet(beforeOrd.begin(), beforeOrd.end());
                std::vector<uint32_t> effectiveTargetOrder;
                effectiveTargetOrder.reserve(beforeOrd.size());
                for (uint32_t rid : roomBoundOrder) {
                    if (aliveBeforeSet.count(rid) > 0) {
                        effectiveTargetOrder.push_back(rid);
                    }
                }
                const size_t missingCount = (roomBoundOrder.size() >= effectiveTargetOrder.size())
                    ? (roomBoundOrder.size() - effectiveTargetOrder.size())
                    : 0;

                if (!anyParentMismatch && (effectiveTargetOrder.size() < 2 || beforeOrd == effectiveTargetOrder)) {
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

                    int budget = std::clamp<int>(
                        static_cast<int>(effectiveTargetOrder.size() * effectiveTargetOrder.size()) + 32,
                        96, 512);

                    // Phase 1: Re-parent layers/folders into or out of their target synced Layer Folder!
                    if (anyParentMismatch) {
                        for (uint32_t rid : effectiveTargetOrder) {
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
                    for (size_t targetIdx = 0; targetIdx < effectiveTargetOrder.size() && budget > 0; ++targetIdx) {
                        uint32_t wantRid = effectiveTargetOrder[targetIdx];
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
                if (finalObservedOrder != effectiveTargetOrder &&
                    finalObservedOrder.size() == effectiveTargetOrder.size() &&
                    finalObservedOrder != beforeOrd) {
                    // Partial progress hit budget on a very large reversed stack: continue on next tick!
                    needFollowupReorder = true;
                }
                auto fmtIds = [](const std::vector<uint32_t>& ids) {
                    std::string s = "[";
                    for (size_t i = 0; i < ids.size(); ++i) {
                        if (i > 0) s += ",";
                        s += std::to_string(ids[i]);
                    }
                    s += "]";
                    return s;
                };
                writeUiLog("remoteReorder: target=" + fmtIds(effectiveTargetOrder) +
                           " before=" + fmtIds(beforeOrd) +
                           " after=" + fmtIds(finalObservedOrder) +
                           " missing=" + std::to_string(missingCount) +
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
            if (skipNativeRoomLayers_.count(rl.layerId) > 0) {
                continue;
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

                // Deterministic clientOpId confirmation: hold off stale pre-echo room metadata until
                // the server explicitly echoes our clientOpId back (works cleanly even across multi-second WAN spikes!).
                bool skipStaleMeta = false;
                if (it->second.pendingMetaOpId != 0) {
                    const uint32_t ackedOp = client_.lastAckedMetaOpId(rl.layerId);
                    const bool ackedByOpId = (ackedOp >= it->second.pendingMetaOpId);
                    const bool echoMatched =
                        (it->second.lastVisible == rl.visible) &&
                        (it->second.lastOpacity == rl.opacity) &&
                        (it->second.lastBlendMode == rlBlend) &&
                        (it->second.lastClippingMask == rl.clippingMask) &&
                        (it->second.lastLocked == rl.locked) &&
                        (it->second.lastMaskVisible == rl.maskVisible) &&
                        (rl.name.empty() || it->second.nativeNameUtf8 == rl.name) &&
                        (it->second.lastParentLayerId == rl.parentLayerId);
                    const bool fallbackExpired = (metaNowTick >= it->second.pendingMetaSentTick &&
                                                  (metaNowTick - it->second.pendingMetaSentTick) >= 8000ULL);
                    if (ackedByOpId || echoMatched || fallbackExpired) {
                        it->second.pendingMetaOpId = 0;
                        it->second.pendingMetaSentTick = 0;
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
                if (!native.isNativeLayerAlive(metaPtr, metaCtrl)) {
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
            continue;
        }

        // Check if this room layer corresponds to a native CSP layer the user just created locally!
        if (rl.ownerUserId == myUid) {
            uintptr_t uPtr = 0, uCtrl = 0;
            std::string uTargetName = rl.name;
            bool needNativeRename = false;
            bool needInitialUpload = false;
            bool matchedUserLocal = false;
            bool checkNativeOrder = true;
            bool needParentBackfill = false;
            LayerMeta parentBackfillMeta;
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
                        // An import already follows native tree order. Compare the whole
                        // tree once the batch binds, preserving checks for interactive edits.
                        checkNativeOrder = !entry.fromProjectImport || pendingUserNativeLayers_.empty();
                        pendingUserNativePtrs_.erase(entry.ptr);
                        uPtr  = entry.ptr;
                        uCtrl = entry.ptrRef;
                        needNativeRename  = (!uTargetName.empty() && entry.nameUtf8 != uTargetName);
                        needInitialUpload = (!rl.isFolder && pendingInitialPushPtrs_.erase(uPtr) > 0);

                        // Backfill parentLayerId if connected to an older relay server that didn't infer it from treePath
                        uint32_t effectiveParentRid = rl.parentLayerId;
                        if (effectiveParentRid == 0 && entry.nativeParentPtr != 0) {
                            auto pIt = directPtrToRoom_.find(entry.nativeParentPtr);
                            if (pIt != directPtrToRoom_.end()) {
                                auto prIt = roomToDirect_.find(pIt->second);
                                if (prIt != roomToDirect_.end() && prIt->second.isFolder) {
                                    effectiveParentRid = pIt->second;
                                    parentBackfillMeta = rl;
                                    parentBackfillMeta.parentLayerId = effectiveParentRid;
                                    needParentBackfill = true;
                                }
                            }
                        }

                        DirectLayerBinding b;
                        b.roomLayerId       = rl.layerId;
                        b.nativePtr         = uPtr;
                        b.nativeCtrl        = uCtrl;
                        b.nativeNameUtf8    = uTargetName;
                        b.isFolder          = rl.isFolder;
                        b.lastParentLayerId = effectiveParentRid;
                        if (needParentBackfill) {
                            b.pendingMetaSentTick = GetTickCount64();
                        }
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
                if (needParentBackfill) {
                    const uint32_t opId = client_.sendUpdateLayerTracked(parentBackfillMeta);
                    if (opId != 0) {
                        std::lock_guard<std::mutex> lk(directSyncMutex_);
                        auto bIt = roomToDirect_.find(parentBackfillMeta.layerId);
                        if (bIt != roomToDirect_.end()) {
                            bIt->second.pendingMetaOpId = opId;
                            bIt->second.pendingMetaSentTick = GetTickCount64();
                        }
                    }
                }
                if (needInitialUpload) {
                    {
                        std::lock_guard<std::mutex> lk(sendQueueMutex_);
                        initialUploadQueue_.push_back({rl.layerId, uPtr});
                    }
                    pumpNextInitialUpload();
                }
                if (!checkNativeOrder && !needNativeRename) continue;
                const uint64_t localBindSessionGen = directSessionGen_.load(std::memory_order_acquire);
                // Only rename when CSP gave it a generic default name ("图层 N"); never touch custom names!
                CspProcessBridge::instance().runOnCspMainThread([this, localBindSessionGen, uPtr, uCtrl, uTargetName,
                                                                 needNativeRename, checkNativeOrder, boundDocSnapForSync]() {
                    if (localBindSessionGen != directSessionGen_.load(std::memory_order_acquire) ||
                        !directRasterMode_ || !client_.isConnected()) {
                        return;
                    }
                    auto& native = CspNativeBridge::instance();
                    if (boundDocSnapForSync != 0 && native.getCurrentDocumentRootPtr() != boundDocSnapForSync) {
                        return;
                    }
                    if (needNativeRename) {
                        CspDirectRasterBridge::instance().setNativeLayerNameOnMainThread(uPtr, uCtrl, utf8ToWide(uTargetName));
                    }
                    if (!checkNativeOrder) return;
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
                            orderToSend = cspBoundOrder;
                        }
                    }
                    if (!orderToSend.empty()) {
                        const uint32_t opId = client_.sendReorderLayersTracked(orderToSend);
                        if (opId != 0) {
                            std::lock_guard<std::mutex> lk(directSyncMutex_);
                            layerOrderSync_.setPendingLocalReorderOpId(opId);
                        }
                    }
                });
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
                            b.lastSyncedTiles = std::move(savedShared->lastSyncedTiles);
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
        // Only allow reusing an existing pre-room layer when ZERO room layers are bound or queued for creation,
        // and we did NOT auto-open a fresh blank canvas (whose only pre-existing layer is the locked Paper layer).
        bool bindExistingFirstOwn = false;
        {
            std::lock_guard<std::mutex> lk(directSyncMutex_);
            bindExistingFirstOwn = (!rl.isFolder && isOwnLayer &&
                                    !openedBlankPaperCanvas_ &&
                                    roomToDirect_.empty() &&
                                    creatingNativeForRoom_.empty() &&
                                    pendingUserNativePtrs_.empty() &&
                                    autoPaperLayerPtr_ == 0);
            creatingNativeForRoom_.insert(rl.layerId);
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

        const bool matchedLocalSnap = matchedLocalClipProject_;
        const bool posted = CspProcessBridge::instance().runOnCspMainThread([this, targetRid, isOwnLayer, isFolderLayer, targetParentRid,
                                                         targetParentNativePtr, targetParentNativeCtrl,
                                                         initVis, initClip, initLock,
                                                         initMaskVis, initOp, initBm, creatorNick, roomName,
                                                         targetPath, bindExistingFirstOwn, matchedLocalSnap,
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
            bool createdFreshNative = false;
            bool skipUncreatableFolder = false;

            auto isNativePtrUnclaimedLocked = [&](uintptr_t ptr) -> bool {
                return ptr != 0 &&
                       ptr != autoPaperLayerPtr_ &&
                       directPtrToRoom_.find(ptr) == directPtrToRoom_.end() &&
                       pendingUserNativePtrs_.find(ptr) == pendingUserNativePtrs_.end() &&
                       pendingRemoteDeletePtrs_.find(ptr) == pendingRemoteDeletePtrs_.end();
            };

            // 1. Existing .clip project 1:1 Tree-Path Matcher (binds existing raster layers & folders
            //    verbatim with ZERO duplicates when both CSP artists open the same .clip base project!)
            if (!targetPath.empty() && (isOwnLayer || matchedLocalSnap)) {
                auto allLayers = native.listAllLayersRecursive();
                std::lock_guard<std::mutex> lk(directSyncMutex_);
                for (const auto& l : allLayers) {
                    if (l.isGroup == isFolderLayer && !isPaperLayerName(l.nameUtf8) && l.treePath == targetPath &&
                        isNativePtrUnclaimedLocked(l.ptr) &&
                        (isFolderLayer || direct.isWritableRasterLayer(l.ptr, cw, ch))) {
                        boundInfo       = l;
                        gotBound        = true;
                        boundByTreePath = true;
                        break;
                    }
                }
            }

            // 1b. Exact name match for returning Host/peer (or any layer in a matched local .clip project)
            //     when treePath sibling index shifted by 1+ (prevents creating duplicate identical layers!)
            const bool isDefaultName = (isFolderLayer ? isDefaultCspFolderName(roomName) : isDefaultCspLayerName(roomName));
            if (!gotBound && !roomName.empty() &&
                ((isOwnLayer && !isDefaultName) || matchedLocalSnap)) {
                auto allLayers = native.listAllLayersRecursive();
                std::lock_guard<std::mutex> lk(directSyncMutex_);
                std::vector<NativeCspLayerInfo> sameParentCands;
                std::vector<NativeCspLayerInfo> anyParentCands;
                for (const auto& l : allLayers) {
                    if (l.isGroup == isFolderLayer && !isPaperLayerName(l.nameUtf8) && l.nameUtf8 == roomName &&
                        isNativePtrUnclaimedLocked(l.ptr) &&
                        (isFolderLayer || direct.isWritableRasterLayer(l.ptr, cw, ch))) {
                        if (l.parentPtr == targetParentNativePtr) {
                            sameParentCands.push_back(l);
                        }
                        anyParentCands.push_back(l);
                    }
                }
                if (!isDefaultName) {
                    if (!sameParentCands.empty()) {
                        boundInfo = sameParentCands.front();
                        gotBound = true;
                        boundByTreePath = true;
                    } else if (!anyParentCands.empty()) {
                        boundInfo = anyParentCands.front();
                        gotBound = true;
                        boundByTreePath = true;
                    }
                } else if (matchedLocalSnap) {
                    // For generic names ("图层 1") on a matched local project, only bind if uniquely identified
                    if (sameParentCands.size() == 1) {
                        boundInfo = sameParentCands.front();
                        gotBound = true;
                        boundByTreePath = true;
                    } else if (anyParentCands.size() == 1) {
                        boundInfo = anyParentCands.front();
                        gotBound = true;
                        boundByTreePath = true;
                    }
                }
            }

            if (!gotBound && bindExistingFirstOwn) {
                bool stillEligibleFirstOwn = false;
                auto checkUnclaimed = [&](uintptr_t ptr) -> bool {
                    std::lock_guard<std::mutex> lk(directSyncMutex_);
                    return roomToDirect_.empty() && isNativePtrUnclaimedLocked(ptr);
                };
                {
                    std::lock_guard<std::mutex> lk(directSyncMutex_);
                    stillEligibleFirstOwn = (roomToDirect_.empty() && autoPaperLayerPtr_ == 0);
                }
                // Canvas-protection guard: ONLY bind an existing CSP layer via bindExistingFirstOwn if that
                // CSP layer is UNCLAIMED and EMPTY (or room layer has zero pixels) — NEVER hijack a layer
                // already bound to another room layer or an unrelated non-empty artwork layer!
                auto isLayerBlankOrRoomEmpty = [&](uintptr_t layerPtr) -> bool {
                    int exL = 0, exT = 0, exR = 0, exB = 0;
                    if (direct.getNativeLayerExtentRect(layerPtr, cw, ch, exL, exT, exR, exB) &&
                        (exR <= exL || exB <= exT)) {
                        return true; // Native CSP layer is blank -> safe to bind
                    }
                    bool roomHasPixels = false;
                    client_.withCanvas([&](const CanvasEngine& eng) {
                        if (const Layer* rlObj = eng.findLayer(targetRid)) {
                            roomHasPixels = rlObj->pixels.hasAnyNonZeroAlpha();
                        }
                    });
                    return !roomHasPixels;
                };
                NativeCspLayerInfo cur{};
                if (stillEligibleFirstOwn &&
                    native.getCurrentLayer(cur) &&
                    !cur.isGroup &&
                    !isPaperLayerName(cur.nameUtf8) &&
                    checkUnclaimed(cur.ptr) &&
                    direct.isWritableRasterLayer(cur.ptr, cw, ch) &&
                    isLayerBlankOrRoomEmpty(cur.ptr)) {
                    boundInfo = cur;
                    gotBound  = true;
                } else if (stillEligibleFirstOwn) {
                    auto allLayers = native.listAllLayersRecursive();
                    for (int i = static_cast<int>(allLayers.size()) - 1; i >= 0; --i) {
                        if (!allLayers[i].isGroup &&
                            !isPaperLayerName(allLayers[i].nameUtf8) &&
                            checkUnclaimed(allLayers[i].ptr) &&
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
                    bool roomLayerHasPixels = false;
                    if (!isFolderLayer) {
                        client_.withCanvas([&](const CanvasEngine& eng) {
                            if (const Layer* rlObj = eng.findLayer(targetRid)) {
                                roomLayerHasPixels = !rlObj->pixels.empty();
                            }
                        });
                    }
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
                        } else if (prevInFolder && hasRootAnchor) {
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
                                createdFreshNative = true;
                            } else {
                                auto after = native.listAllLayersRecursive();
                                for (const auto& l : after) {
                                    if (l.isGroup == isFolderLayer && beforeSet.find(l.ptr) == beforeSet.end()) {
                                        boundInfo = l;
                                        gotBound  = true;
                                        createdFreshNative = true;
                                        break;
                                    }
                                }
                            }
                            // Safety fallback: if a root-level layer/folder still landed inside a local folder
                            // (e.g., all root items were folders), step it out to root level (depth == 0)!
                            if (targetParentNativePtr == 0 && gotBound && boundInfo.ptr != 0) {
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

                    if (!isOwnLayer || roomLayerHasPixels) {
                        // Temporarily suppress CSP SubmitUndo (~1ms) so teammate or reclaimed snapshot
                        // layer creation NEVER pollutes Ctrl+Z!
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
                    // Already matched 1:1 to existing .clip layer: keep native CSP name in sync with roomName
                    // so pollDirectNativeLayers never bounces a stale name back to the room.
                    if (!roomName.empty() && boundInfo.nameUtf8 != roomName) {
                        if (direct.setNativeLayerNameOnMainThread(boundInfo.ptr, boundInfo.ptrRef, utf8ToWide(roomName))) {
                            boundInfo.nameUtf8 = roomName;
                        }
                    }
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
                    auto existingOwner = directPtrToRoom_.find(boundInfo.ptr);
                    if (existingOwner != directPtrToRoom_.end() && existingOwner->second != targetRid) {
                        writeUiLog("syncDirect: blocked duplicate nativePtr bind for rid=" +
                                   std::to_string(targetRid) + " (already bound to rid=" +
                                   std::to_string(existingOwner->second) + ")");
                    } else {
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
                        if (!isFolderLayer && (deferredRemoteWriteLayers_.erase(targetRid) > 0 || !isOwnLayer || createdFreshNative)) {
                            needDeferredFlush = true;
                        }
                        if (!isOwnLayer || createdFreshNative || actualParentRid != targetParentRid) {
                            layerOrderSync_.markRemoteLayerBound();
                        }
                        if (isOwnLayer && !isFolderLayer) {
                            initialDirectPushDone_ = false;
                        }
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
                if (!l || l->meta.isFolder) return;
                for (size_t i = start; i < end; ++i) {
                    const auto& dr = layerRects[i];
                    BatchItem bi;
                    bi.x = dr.x; bi.y = dr.y; bi.w = dr.w; bi.h = dr.h;
                    bi.rgba.resize(static_cast<size_t>(dr.w) * dr.h * 4);
                    l->pixels.readRectRGBA(dr.x, dr.y, dr.w, dr.h, bi.rgba.data());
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

                // Single O(1)/zero-alloc liveness verification for the entire atomic main-thread batch!
                // If temporarily missing (e.g. local Ctrl+Z just popped a teammate's layer that will auto-restore),
                // requeue all rects so no remote strokes are ever dropped!
                if (!native.isNativeLayerAlive(nPtr, nCtrl)) {
                    static std::atomic<int> deadLogs{0};
                    if (deadLogs.fetch_add(1) < 5) {
                        writeUiLog("applyRemoteDirtyRects: layer not alive rid=" + std::to_string(rid));
                    }
                    std::lock_guard<std::mutex> lk(directSyncMutex_);
                    for (const auto& bi : *batch) {
                        queueFailedRemoteWriteLocked(rid, bi.x, bi.y, bi.w, bi.h, 1);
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
                        if (it != roomToDirect_.end() && it->second.nativePtr == nPtr) {
                            if (it->second.lastSyncedTiles.empty()) {
                                alreadyMatches = SparseTileSurface::isBufferAllZero(bi.rgba.data(), bi.rgba.size());
                            } else {
                                std::vector<uint8_t> curBase(bi.rgba.size());
                                it->second.lastSyncedTiles.readRectRGBA(bi.x, bi.y, bi.w, bi.h, curBase.data());
                                alreadyMatches = (std::memcmp(curBase.data(), bi.rgba.data(), bi.rgba.size()) == 0);
                            }
                        }
                    }
                    if (alreadyMatches) continue;

                    if (direct.writeNativeLayerRectRGBA(nPtr, nCtrl, cw, ch, bi.x, bi.y, bi.w, bi.h, bi.rgba.data(), false, true)) {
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
                    const bool notifyOk = direct.notifyLayerChangedOnMainThread(nPtr, nCtrl, true);
                    static std::atomic<bool> loggedFirstRemoteWrite{false};
                    if (!loggedFirstRemoteWrite.exchange(true)) {
                        writeUiLog("firstRemoteWrite ok: layerId=" + std::to_string(rid) +
                                   " rects=" + std::to_string(succeededIdx.size()) +
                                   " notify=" + std::to_string(notifyOk ? 1 : 0));
                    } else if (!notifyOk) {
                        static std::atomic<int> notifyFailLogs{0};
                        if (notifyFailLogs.fetch_add(1) < 5) {
                            writeUiLog("notifyLayerChangedOnMainThread failed for layerId=" + std::to_string(rid));
                        }
                    }

                    // Commit lastSyncedTiles baseline ONLY AFTER CSP write succeeded!
                    std::lock_guard<std::mutex> lk(directSyncMutex_);
                    if (sessionGen == directSessionGen_.load(std::memory_order_acquire)) {
                        auto it = roomToDirect_.find(rid);
                        if (it != roomToDirect_.end() && it->second.nativePtr == nPtr) {
                            auto& b = it->second;
                            for (size_t idx : succeededIdx) {
                                const auto& bi = (*batch)[idx];
                                b.undoGuard.recordRemoteRect(cw, ch, bi.x, bi.y, bi.w, bi.h,
                                                             b.lastSyncedTiles, bi.rgba.data());
                                b.lastSyncedTiles.writeRectRGBA(bi.x, bi.y, bi.w, bi.h, bi.rgba.data());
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
            if (!l || l->meta.isFolder) return;
            for (const auto& item : kv.second) {
                RetryBufItem rbi;
                rbi.meta = item;
                rbi.rgba.resize(static_cast<size_t>(item.w) * item.h * 4);
                l->pixels.readRectRGBA(item.x, item.y, item.w, item.h, rbi.rgba.data());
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

            if (!native.isNativeLayerAlive(nPtr, nCtrl)) {
                std::lock_guard<std::mutex> lk(directSyncMutex_);
                for (const auto& rbi : *batch) {
                    if (rbi.meta.attempts < 5) {
                        queueFailedRemoteWriteLocked(rid, rbi.meta.x, rbi.meta.y, rbi.meta.w, rbi.meta.h, rbi.meta.attempts + 1);
                    }
                }
                return;
            }

            std::vector<size_t> succeededIdx;
            succeededIdx.reserve(batch->size());
            bool clearedFailureToast = false;
            for (size_t i = 0; i < batch->size(); ++i) {
                const auto& rbi = (*batch)[i];
                bool ok = direct.writeNativeLayerRectRGBA(
                    nPtr, nCtrl, cw, ch, rbi.meta.x, rbi.meta.y, rbi.meta.w, rbi.meta.h, rbi.rgba.data(), false, true);
                if (ok) {
                    succeededIdx.push_back(i);
                    if (rbi.meta.attempts > 0) clearedFailureToast = true;
                } else if (rbi.meta.attempts < 5) {
                    std::lock_guard<std::mutex> lk(directSyncMutex_);
                    queueFailedRemoteWriteLocked(rid, rbi.meta.x, rbi.meta.y, rbi.meta.w, rbi.meta.h, rbi.meta.attempts + 1);
                }
            }

            if (!succeededIdx.empty() && nCtrl != 0) {
                direct.notifyLayerChangedOnMainThread(nPtr, nCtrl, true);

                std::lock_guard<std::mutex> lk(directSyncMutex_);
                if (sessionGen == directSessionGen_.load(std::memory_order_acquire)) {
                    auto it = roomToDirect_.find(rid);
                    if (it != roomToDirect_.end() && it->second.nativePtr == nPtr) {
                        auto& b = it->second;
                        for (size_t idx : succeededIdx) {
                            const auto& rbi = (*batch)[idx];
                            b.undoGuard.recordRemoteRect(cw, ch, rbi.meta.x, rbi.meta.y, rbi.meta.w, rbi.meta.h,
                                                         b.lastSyncedTiles, rbi.rgba.data());
                            b.lastSyncedTiles.writeRectRGBA(rbi.meta.x, rbi.meta.y, rbi.meta.w, rbi.meta.h, rbi.rgba.data());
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
            CspProcessBridge::instance().recordUndoKeyPressed(false);
        } else if (yDown || (zDown && shiftDown)) {
            CspProcessBridge::instance().recordRedoKeyPressed(false);
        }
    }
    // Never contend with CSP's active brush stroke lock while stylus/mouse button is held down,
    // or during the brief 95ms Undo/Redo debounce window right after Ctrl+Z / Ctrl+Y!
    if ((GetAsyncKeyState(VK_LBUTTON) & 0x8000) != 0) return;
    if (!useFastStrokeBbox && CspProcessBridge::instance().msSinceLastUndoKey() < 95ULL) return;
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
            std::vector<std::pair<uint32_t, SparseTileSurface>> layersToClearPixels;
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
                                if (roomLayers.size() <= 1 && !it->second.lastSyncedTiles.empty()) {
                                    layersToClearPixels.push_back({rid, std::move(it->second.lastSyncedTiles)});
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
                                it->second.pendingMetaSentTick = GetTickCount64();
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
                        newOrderToSend = cspBoundOrder;
                    }
                }
            }

            for (const auto& upd : metaUpdates) {
                const uint32_t opId = client_.sendUpdateLayerTracked(upd);
                if (opId != 0) {
                    std::lock_guard<std::mutex> lk(directSyncMutex_);
                    auto bIt = roomToDirect_.find(upd.layerId);
                    if (bIt != roomToDirect_.end()) {
                        bIt->second.pendingMetaOpId     = opId;
                        bIt->second.pendingMetaSentTick = GetTickCount64();
                    }
                }
            }
            if (!newOrderToSend.empty()) {
                std::string ordStr = "[";
                for (size_t i = 0; i < cspBoundOrder.size(); ++i) {
                    if (i > 0) ordStr += ",";
                    ordStr += std::to_string(cspBoundOrder[i]);
                }
                ordStr += "]";
                writeUiLog("localReorder: sending=" + ordStr);
                const uint32_t opId = client_.sendReorderLayersTracked(newOrderToSend);
                if (opId != 0) {
                    std::lock_guard<std::mutex> lk(directSyncMutex_);
                    layerOrderSync_.setPendingLocalReorderOpId(opId);
                }
            }

            // If user deleted the very last layer in the room, clear only its allocated sparse 64x64 tiles!
            for (const auto& item : layersToClearPixels) {
                const uint32_t rid = item.first;
                const auto& surf = item.second;
                for (const auto& kv : surf.tiles()) {
                    const uint16_t tx = static_cast<uint16_t>(SparseTileSurface::keyTileX(kv.first) * kTileSize);
                    const uint16_t ty = static_cast<uint16_t>(SparseTileSurface::keyTileY(kv.first) * kTileSize);
                    if (tx >= cw || ty >= ch) continue;
                    const uint16_t tw = static_cast<uint16_t>(std::min<int>(kTileSize, cw - tx));
                    const uint16_t th = static_cast<uint16_t>(std::min<int>(kTileSize, ch - ty));
                    TilePatchCmd cmd;
                    cmd.layerId = rid;
                    cmd.x = tx;
                    cmd.y = ty;
                    cmd.w = tw;
                    cmd.h = th;
                    std::vector<uint8_t> zeroTile(static_cast<size_t>(tw) * th * 4, 0);
                    cmd.rleRGBA = rleEncodeRGBA(zeroTile.data(), static_cast<size_t>(tw) * th);
                    client_.sendTilePatch(cmd);
                }
            }
            for (uint32_t rid : layersToDeleteInRoom) {
                client_.sendDeleteLayer(rid);
            }

            // Never auto-register local layers/folders while the host is still importing its project tree,
            // or while a peer who just rejoined on a matching local .clip is still binding incoming room layers!
            const bool isHostNow = (myUid != 0 && myUid == client_.hostUserId());
            const bool peerRejoinBindingWindow =
                (!isHostNow && matchedLocalClipProject_ &&
                 ((joinConnectedTick_ != 0 && (GetTickCount64() - joinConnectedTick_) < 1500ULL) ||
                  client_.snapshotInProgress()));
            bool allRoomLayersAccounted = true;
            if (!isHostNow && matchedLocalClipProject_) {
                std::lock_guard<std::mutex> lk(directSyncMutex_);
                for (const auto& rl : roomLayers) {
                    if (roomToDirect_.count(rl.layerId) == 0 &&
                        skipNativeRoomLayers_.count(rl.layerId) == 0 &&
                        locallyDeletedRoomLayers_.count(rl.layerId) == 0) {
                        allRoomLayersAccounted = false;
                        break;
                    }
                }
            }
            const bool allowLocalAutoRegister =
                !hostImportInFlight_.load(std::memory_order_acquire) &&
                !peerRejoinBindingWindow &&
                allRoomLayersAccounted;

            // Detect newly created local Layer Folders ("图层组") in the bound document and sync them to the room!
            std::vector<LayerMeta> newFoldersToCreate;
            {
                std::lock_guard<std::mutex> lk(directSyncMutex_);
                const bool inBoundDocF = (boundDocRootPtr_ != 0 && curDocRoot == boundDocRootPtr_);
                if (allowLocalAutoRegister && inBoundDocF &&
                    creatingNativeForRoom_.empty() && pendingUserNativePtrs_.empty()) {
                    for (const auto& nl : allAlive) {
                        if (!nl.isGroup || nl.ptr == 0 || nl.ptrRef == 0) continue;
                        if (directPtrToRoom_.find(nl.ptr) != directPtrToRoom_.end()) continue;
                        if (pendingUserNativePtrs_.find(nl.ptr) != pendingUserNativePtrs_.end()) continue;
                        if (pendingRemoteDeletePtrs_.find(nl.ptr) != pendingRemoteDeletePtrs_.end()) continue;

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
                            nl.ptr, nl.ptrRef, true, parentRid, nl.parentPtr, nl.nameUtf8, nl.treePath});
                        newFoldersToCreate.push_back(std::move(fm));
                    }
                }
            }
            for (const auto& fm : newFoldersToCreate) {
                client_.sendCreateLayerFull(fm);
            }
        }

        const bool isJoinerOnLocalClip =
            (client_.localUserId() != 0 && client_.localUserId() != client_.hostUserId() && matchedLocalClipProject_);
        const bool allowLocalLayerAutoRegister =
            !hostImportInFlight_.load(std::memory_order_acquire) &&
            !client_.snapshotInProgress() &&
            !(isJoinerOnLocalClip &&
              joinConnectedTick_ != 0 && (GetTickCount64() - joinConnectedTick_) < 1500ULL);
        std::vector<LayerMeta> roomLayersForBindCheck;
        if (!useFast && allowLocalLayerAutoRegister && isJoinerOnLocalClip) {
            roomLayersForBindCheck = client_.getLayerList();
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
            } else if (!useFast && allowLocalLayerAutoRegister && inBoundDoc &&
                       creatingNativeForRoom_.empty() &&
                       pendingUserNativePtrs_.empty() &&
                       pendingRemoteDeletePtrs_.find(cur.ptr) == pendingRemoteDeletePtrs_.end()) {
                bool pendingRoomBind = false;
                if (isJoinerOnLocalClip) {
                    for (const auto& rl : roomLayersForBindCheck) {
                        if (roomToDirect_.count(rl.layerId) == 0 &&
                            skipNativeRoomLayers_.count(rl.layerId) == 0 &&
                            locallyDeletedRoomLayers_.count(rl.layerId) == 0) {
                            pendingRoomBind = true;
                            break;
                        }
                    }
                }
                if (!pendingRoomBind) {
                    needRegisterLocalNative = true;
                }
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
                const uintptr_t curNativeParentPtr = (aIt != aliveByPtr.end()) ? aIt->second->parentPtr : 0;
                pendingUserNativeLayers_.push_back(PendingLocalNativeLayer{
                    cur.ptr, cur.ptrRef, false, parentRid, curNativeParentPtr, cur.nameUtf8, m.treePath});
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
            payload->sessionGen        = sessionGen;
            payload->layerPtr          = tgt.ptr;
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
        jobs.back()->payload->source = DirectReadPayload::Source::PollEnd;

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
        // Immediately yield if the user started drawing a new stroke OR pressed Ctrl+Z / Ctrl+Y mid-sweep!
        if ((GetAsyncKeyState(VK_LBUTTON) & 0x8000) != 0 ||
            CspProcessBridge::instance().msSinceLastUndoKey() < 95ULL) {
            needFullSweepAfterStroke_ = true;
            fullSweepDueTick_ = GetTickCount64() + 140ULL;
            directPollInFlight_.store(false, std::memory_order_release);
            return;
        }

        auto& native = CspNativeBridge::instance();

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
        auto& p = *job->payload;
        bool bound = false;
        bool unchanged = false;
        {
            std::lock_guard<std::mutex> lk(directSyncMutex_);
            auto it = roomToDirect_.find(p.roomLayerId);
            bound = it != roomToDirect_.end() && it->second.nativePtr == job->layerPtr;
            unchanged = bound && it->second.writeSeq == p.writeSeq;
        }
        if (!unchanged) {
            advanceOrFinish();
            return;
        }
        if (!job->readNextStrip()) {
            advanceOrFinish();
            return;
        }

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
    const bool releasePoll = payload && payload->source == DirectReadPayload::Source::PollEnd;
    if (!payload || !directRasterMode_ || !client_.isConnected()) {
        if (releasePoll) directPollInFlight_.store(false, std::memory_order_release);
        return;
    }

    std::vector<SharedLayerUndoGuard::RectPatch> rawTiles;
    std::vector<SharedLayerUndoGuard::RectPatch> restoreRects;
    uintptr_t restorePtr = 0, restoreCtrl = 0;
    const uint64_t sessionGen = directSessionGen_.load(std::memory_order_acquire);
    const uint16_t cw = payload->canvasW;
    const uint16_t ch = payload->canvasH;
    {
        std::unique_lock<std::mutex> lk(directSyncMutex_);
        auto it = roomToDirect_.find(payload->roomLayerId);
        if (payload->sessionGen != directSessionGen_.load(std::memory_order_acquire)) return;
        const bool bound = it != roomToDirect_.end() && it->second.nativePtr == payload->layerPtr;
        if (!bound || it->second.writeSeq != payload->writeSeq) {
            lk.unlock();
            if (bound && payload->source == DirectReadPayload::Source::Initial)
                requeueInitialUpload(sessionGen, payload->roomLayerId, payload->layerPtr);
            if (releasePoll) directPollInFlight_.store(false, std::memory_order_release);
            return;
        }
        auto& b = it->second;
        const bool wasEmpty = b.lastSyncedTiles.empty();
        b.undoGuard.diffAndProtectLocalRead(
            cw, ch,
            payload->ux, payload->uy, payload->uw, payload->uh,
            wasEmpty, payload->undoProtectActive,
            payload->rectRGBA, b.lastSyncedTiles,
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
            payload->writeSeq = b.writeSeq;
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
            if (!native.isNativeLayerAlive(restorePtr, restoreCtrl)) {
                std::lock_guard<std::mutex> lk(directSyncMutex_);
                for (const auto& rr : *sharedRestore) {
                    queueFailedRemoteWriteLocked(rid, rr.x, rr.y, rr.w, rr.h, 1);
                }
                return;
            }
            bool anyOk = false;
            for (const auto& rr : *sharedRestore) {
                if (direct.writeNativeLayerRectRGBA(restorePtr, restoreCtrl, cw, ch,
                                                    rr.x, rr.y, rr.w, rr.h, rr.rgba.data(), false, true)) {
                    anyOk = true;
                } else {
                    std::lock_guard<std::mutex> lk(directSyncMutex_);
                    queueFailedRemoteWriteLocked(rid, rr.x, rr.y, rr.w, rr.h, 1);
                }
            }
            if (anyOk && restoreCtrl != 0) {
                direct.notifyLayerChangedOnMainThread(restorePtr, restoreCtrl, true);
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

        const bool useLowPriority = payload->source == DirectReadPayload::Source::Initial;
        const bool abortOnNewUndo = (!payload->undoProtectActive && rawTiles.size() >= 64);
        std::vector<size_t> unsentRawIdx;
        if (useMacro && !macroTiles.empty()) {
            std::vector<uint8_t> macroBuf;
            bool aborted = false;
            for (size_t mi = 0; mi < macroTiles.size(); ++mi) {
                const auto& mt = macroTiles[mi];
                if (sessionGen != directSessionGen_.load(std::memory_order_acquire)) return;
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
                if (!client_.sendTilePatchWithBackpressure(cmd, sendWorkerStop_, 5000, useLowPriority)) {
                    aborted = true;
                    unsentRawIdx.insert(unsentRawIdx.end(), mt.coveredRawIdx.begin(), mt.coveredRawIdx.end());
                    writeUiLog("sendTilePatch(macro) backpressure/failure at " + std::to_string(mi) +
                               "/" + std::to_string(macroTiles.size()) + " -> rolling back unsent baseline!");
                }
            }
        } else {
            size_t failedFromIdx = rawTiles.size();
            for (size_t i = 0; i < rawTiles.size(); ++i) {
                if (sessionGen != directSessionGen_.load(std::memory_order_acquire)) return;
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
                if (!client_.sendTilePatchWithBackpressure(cmd, sendWorkerStop_, 5000, useLowPriority)) {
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
            // Poll sweeps cover selected layers only. Retry interrupted imports explicitly.
            if (useLowPriority) requeueInitialUpload(sessionGen, payload->roomLayerId, payload->layerPtr);
            // Roll back unsent tiles in lastSyncedTiles & expand prevExt so the next sweep re-diffs & sends them!
            std::lock_guard<std::mutex> lk(directSyncMutex_);
            if (sessionGen == directSessionGen_.load(std::memory_order_acquire)) {
                auto it = roomToDirect_.find(payload->roomLayerId);
                if (it != roomToDirect_.end() && it->second.nativePtr == payload->layerPtr &&
                    it->second.writeSeq == payload->writeSeq) {
                    auto& b = it->second;
                    for (size_t i : unsentRawIdx) {
                        const auto& rt = rawTiles[i];
                        if (rt.beforeRgba.size() != static_cast<size_t>(rt.w) * rt.h * 4) continue;
                        b.lastSyncedTiles.writeRectRGBA(rt.x, rt.y, rt.w, rt.h, rt.beforeRgba.data());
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


} // namespace cspdp
