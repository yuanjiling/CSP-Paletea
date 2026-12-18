// Room lifecycle, async connect, auto-reconnect, .clip project matching & leave dialog.
#include "plugin_ui_internal.h"

namespace cspdp {
using namespace ui_internal;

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
        std::vector<std::wstring> extraDirs;
        std::wstring customDir = loadSavedProjectSaveDirW();
        if (!customDir.empty()) extraDirs.push_back(customDir);
        located = autoLocateClipFileByTitle(curTitle, foundPath, foundBytes, extraDirs);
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

void TeaDrawWindow::refreshSaveDirButtonText() {
    if (!btnSaveDir_) return;
    SetWindowTextW(btnSaveDir_, formatProjectSaveDirLabelW().c_str());
    InvalidateRect(btnSaveDir_, nullptr, FALSE);
}

void TeaDrawWindow::onChooseProjectSaveDir() {
    HRESULT comHr = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
    const bool didComInit = (comHr == S_OK || comHr == S_FALSE);

    std::wstring chosenDir;
    IFileOpenDialog* dlg = nullptr;
    HRESULT hr = CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_INPROC_SERVER,
                                  IID_PPV_ARGS(&dlg));
    if (SUCCEEDED(hr) && dlg) {
        DWORD opts = 0;
        if (SUCCEEDED(dlg->GetOptions(&opts))) {
            dlg->SetOptions(opts | FOS_PICKFOLDERS | FOS_FORCEFILESYSTEM | FOS_PATHMUSTEXIST);
        }
        dlg->SetTitle(L"选择文件保存目录");

        std::filesystem::path curDir = resolveEffectiveProjectSaveDir(true);
        IShellItem* initFolder = nullptr;
        if (SUCCEEDED(SHCreateItemFromParsingName(curDir.wstring().c_str(), nullptr,
                                                  IID_PPV_ARGS(&initFolder))) && initFolder) {
            dlg->SetFolder(initFolder);
            initFolder->Release();
        }

        if (SUCCEEDED(dlg->Show(hwnd_))) {
            IShellItem* item = nullptr;
            if (SUCCEEDED(dlg->GetResult(&item)) && item) {
                PWSTR pathPtr = nullptr;
                if (SUCCEEDED(item->GetDisplayName(SIGDN_FILESYSPATH, &pathPtr)) && pathPtr) {
                    chosenDir = pathPtr;
                    CoTaskMemFree(pathPtr);
                }
                item->Release();
            }
        }
        dlg->Release();
    } else {
        BROWSEINFOW bi{};
        bi.hwndOwner = hwnd_;
        bi.lpszTitle = L"选择文件保存目录";
        bi.ulFlags   = BIF_RETURNONLYFSDIRS | BIF_NEWDIALOGSTYLE;
        if (PIDLIST_ABSOLUTE pidl = SHBrowseForFolderW(&bi)) {
            wchar_t pathBuf[MAX_PATH] = {};
            if (SHGetPathFromIDListW(pidl, pathBuf) && pathBuf[0]) {
                chosenDir = pathBuf;
            }
            CoTaskMemFree(pidl);
        }
    }

    if (didComInit) {
        CoUninitialize();
    }

    if (chosenDir.empty()) return;

    std::error_code ec;
    std::filesystem::path picked(chosenDir);
    std::filesystem::create_directories(picked, ec);
    std::filesystem::path defDir = getDefaultProjectSaveDirPath();

    // Normalize comparison so picking the default directory displays cleanly as "默认: ..."
    std::wstring pickedNorm = picked.lexically_normal().wstring();
    std::wstring defNorm    = defDir.lexically_normal().wstring();
    while (pickedNorm.size() > 3 && (pickedNorm.back() == L'\\' || pickedNorm.back() == L'/')) pickedNorm.pop_back();
    while (defNorm.size() > 3 && (defNorm.back() == L'\\' || defNorm.back() == L'/')) defNorm.pop_back();

    if (_wcsicmp(pickedNorm.c_str(), defNorm.c_str()) == 0) {
        saveProjectSaveDirW(L"");
        toastText_ = "已恢复默认保存目录";
    } else {
        saveProjectSaveDirW(pickedNorm);
        toastText_ = "已更新文件保存目录";
    }
    refreshSaveDirButtonText();
    InvalidateRect(hwnd_, nullptr, FALSE);
}

void TeaDrawWindow::onOpenProjectSaveDir() {
    std::filesystem::path dir = resolveEffectiveProjectSaveDir(true);
    ShellExecuteW(nullptr, L"explore", dir.wstring().c_str(), nullptr, nullptr, SW_SHOWNORMAL);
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

    int matchedPaths  = 0;
    int matchedCustom = 0;
    for (const auto& rl : roomLayers) {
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
        (matchedPaths >= 1 && localRasterCount >= 4) ||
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

    std::filesystem::path projDir = resolveEffectiveProjectSaveDir(true);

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

    std::filesystem::path projDir = resolveEffectiveProjectSaveDir(true);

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

    preAutoOpenDocRootPtr_  = CspNativeBridge::instance().getCurrentDocumentRootPtr();
    autoOpenedBlankCanvas_  = true;
    openedBlankPaperCanvas_ = true;
    waitingForBlankCanvas_  = true;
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
            startDirectCommitObserver();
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
        startDirectCommitObserver();
        autoOpenedBlankCanvas_   = false;
        openedBlankPaperCanvas_  = false;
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
        hostShareableIPs_   = detectLocalShareableIPs();
        hostShareableIPIdx_ = 0;
        hostRoomPort_       = actualPort;
        const LocalNetAddress bestNet = hostShareableIPs_.empty()
            ? LocalNetAddress{"127.0.0.1", "本机", false, false, false}
            : hostShareableIPs_.front();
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
        // Route B: 100% Native Multi-Layer Direct Sync (ZERO adjustment layer, true Alpha, sparse tiles!)
        directRasterMode_ = true;
        startDirectCommitObserver();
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

    hostShareableIPs_.clear();
    hostShareableIPIdx_ = 0;
    roomAddressText_ = fullAddr;
    if (!roomId.empty()) {
        roomNetBadgeText_ = "服务器";
    } else if (host.rfind("100.", 0) == 0) {
        roomNetBadgeText_ = "异地组网";
    } else if (host.rfind("26.", 0) == 0) {
        roomNetBadgeText_ = "Radmin VPN";
    } else if (host.rfind("25.", 0) == 0) {
        roomNetBadgeText_ = "Hamachi";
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
    stopDirectCommitObserver();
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
            saved.lastSyncedTiles = std::move(kv.second.lastSyncedTiles);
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
        pendingRemoteDeletes_.clear();
        pendingRemoteDeletePtrs_.clear();
        remoteDeleteInFlight_.store(false, std::memory_order_release);
        layerOrderSync_.reset();
    }
    {
        std::lock_guard<std::mutex> lk(sendQueueMutex_);
        sendQueue_.clear();
        initialUploadQueue_.clear();
        initialUploadInFlight_.store(false, std::memory_order_release);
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
        startDirectCommitObserver();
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

    HWND dlg = CreateWindowExW(WS_EX_TOOLWINDOW, kDlgClass, L"离开服务器房间",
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

void TeaDrawWindow::startDirectCommitObserver() {
    if (!compactMode_ || !hwnd_ || !IsWindow(hwnd_)) return;
    cspCommitQueued_->store(false, std::memory_order_release);
    cspKeyWakeupQueued_->store(false, std::memory_order_release);

    HWND uiHwnd = hwnd_;
    auto commitQueued = cspCommitQueued_;
    const bool hookActive = CspDirectRasterBridge::instance().startCommitObserver(
        [uiHwnd, commitQueued]() {
            if (!uiHwnd || !IsWindow(uiHwnd)) return;
            if (!commitQueued->exchange(true, std::memory_order_acq_rel)) {
                if (!PostMessageW(uiHwnd, WM_APP_CSP_COMMIT, 0, 0)) {
                    commitQueued->store(false, std::memory_order_release);
                }
            }
        });

    auto keyQueued = cspKeyWakeupQueued_;
    CspProcessBridge::instance().setCommitWakeupCallback(
        [uiHwnd, keyQueued]() {
            if (!uiHwnd || !IsWindow(uiHwnd)) return;
            if (!keyQueued->exchange(true, std::memory_order_acq_rel)) {
                if (!PostMessageW(uiHwnd, WM_APP_CSP_COMMIT, 1, 0)) {
                    keyQueued->store(false, std::memory_order_release);
                }
            }
        });

    writeUiLog("startDirectCommitObserver: submitUndoHook=" + std::string(hookActive ? "1" : "0"));
}

void TeaDrawWindow::stopDirectCommitObserver() {
    CspDirectRasterBridge::instance().stopCommitObserver();
    CspProcessBridge::instance().setCommitWakeupCallback(nullptr);
    cspCommitQueued_->store(false, std::memory_order_release);
    cspKeyWakeupQueued_->store(false, std::memory_order_release);
    if (hwnd_ && IsWindow(hwnd_)) {
        KillTimer(hwnd_, kTimerCommitSyncId);
    }
}

void TeaDrawWindow::onDisconnect() {
    cancelPendingAsyncConnect(false);
    cancelBaseProjectUpload();
    cancelAutoReconnect();
    stopDirectCommitObserver();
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
        pendingRemoteDeletes_.clear();
        pendingRemoteDeletePtrs_.clear();
        remoteDeleteInFlight_.store(false, std::memory_order_release);
    }
    {
        std::lock_guard<std::mutex> lk(sendQueueMutex_);
        sendQueue_.clear();
        initialUploadQueue_.clear();
    }
    setCursorAnimTimer(false);
    smoothedCursors_.clear();
    if (cursorOverlayHwnd_ && IsWindow(cursorOverlayHwnd_)) {
        ShowWindow(cursorOverlayHwnd_, SW_HIDE);
    }
    collapsedMini_ = false;
    collabCanvasState_ = CollabCanvasState::Normal;
    lastPingSentTick_  = 0;
    roomNetBadgeText_.clear();
    hostShareableIPs_.clear();
    hostShareableIPIdx_ = 0;
    addrChipRect_ = RECT{};
    initialUploadInFlight_.store(false, std::memory_order_relaxed);
    waitingForProjectOpen_   = false;
    waitingForBlankCanvas_   = false;
    autoOpenedBlankCanvas_   = false;
    openedBlankPaperCanvas_  = false;
    matchedLocalClipProject_ = false;
    docBindingBlocked_       = false;
    projectFileIncoming_.store(false, std::memory_order_release);
    preAutoOpenDocRootPtr_ = 0;
    joinConnectedTick_     = 0;
    projectOpenStartTick_  = 0;
    directPollInFlight_.store(false, std::memory_order_relaxed);
    hostImportInFlight_.store(false, std::memory_order_release);
    initialDirectPushDone_    = false;
    wasPenDownOnCanvas_       = false;
    wasLButtonDownForDefer_   = false;
    strokeFastBboxValid_      = false;
    needFullSweepAfterStroke_ = false;
    fullSweepDueTick_         = 0;
    lastFullSweepTick_        = 0;
    // Releasing thousands of sparse tiles during the next room's handshake
    // blocks both the local server and the client. Retire both snapshots now.
    CanvasEngine oldClient, oldServer;
    client_.disconnect(&oldClient);
    server_.stop(&oldServer);
    if (!oldClient.layers().empty() || !oldServer.layers().empty()) {
        if (canvasCleanupThread_.joinable()) canvasCleanupThread_.join();
        canvasCleanupThread_ = std::thread(
            [](CanvasEngine clientCanvas, CanvasEngine serverCanvas) {
                clientCanvas.reset(0, 0);
                serverCanvas.reset(0, 0);
            }, std::move(oldClient), std::move(oldServer));
    }
    activeLayerId_ = 0;
    publishLayerId_ = 0;
    selectNextCreatedLayer_ = false;
    canvasDirtyQueued_.store(false, std::memory_order_relaxed);
    layerRefreshQueued_.store(false, std::memory_order_relaxed);
    toastText_.clear();
    updateControlVisibility();
}


} // namespace cspdp
