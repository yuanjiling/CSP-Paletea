// Hook-free click-through Peer Cursor Overlay & CSP Viewport Transform sync.
#include "plugin_ui_internal.h"

namespace Gdiplus {
using std::min;
using std::max;
}
#include <gdiplus.h>

namespace cspdp {
using namespace ui_internal;

namespace {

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

} // namespace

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
    const bool cspPanelActive = isCspForegroundForOverlay();
    HWND fg = cspPanelActive ? GetForegroundWindow() : nullptr;
    const bool clickingInsideCsp = cspPanelActive && (fg != hwnd_ && (!hwnd_ || !IsChild(hwnd_, fg)));
    if ((drawing || clickedSinceLast) && clickingInsideCsp) {
        CspProcessBridge::instance().recordDirectCanvasEdit(false);
        if (!drawing && clickedSinceLast && directRasterMode_ && !wasPenDownOnCanvas_) {
            // Quick tap (<33ms) inside CSP (e.g. Layer Palette eye/lock/clip/opacity button):
            // trigger an instant 25ms full sweep instead of waiting for the 1.8s idle sweep!
            needFullSweepAfterStroke_ = false;
            SetTimer(hwnd_, kTimerCommitSyncId, 25, nullptr);
        }
    }

    // Direction A: Instant pen-up edge trigger (0~33ms response, zero contention while drawing!)
    if (!drawing && wasPenDownOnCanvas_) {
        wasPenDownOnCanvas_ = false;
        wasLButtonDownForDefer_ = false;
        CspProcessBridge::instance().recordDirectCanvasEdit(false);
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
            if (clickingInsideCsp) {
                // Non-canvas click/drag release inside CSP (Layer Palette eye toggle, opacity slider,
                // blend mode dropdown, lock/clipping mask, layer drag-reorder — most don't fire SubmitUndo!):
                // sweep layer metadata 25ms after mouse-up so visibility/opacity syncs almost instantaneously!
                SetTimer(hwnd_, kTimerCommitSyncId, 25, nullptr);
            }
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


} // namespace cspdp
