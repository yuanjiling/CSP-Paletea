#pragma once

#include <algorithm>
#include <cstdint>
#include <vector>

namespace cspdp {

// Deterministic Z-order reconciliation state machine shared by TeaDrawWindow and unit tests.
// Eliminates:
//  1) RTT self-revert (applying stale room order while our own LayerReorder is still in flight)
//  2) Peer echo-back revert (re-broadcasting unchanged local CSP order after a blocked remote move)
//  3) False drag detection when layers are newly created/bound/deleted
struct LayerOrderSyncState {
    static constexpr uint64_t kPendingLocalTimeoutMs = 2500ULL;

    std::vector<uint32_t> lastObservedCspOrder;
    std::vector<uint32_t> lastAppliedRoomOrder;
    uint64_t              lastAppliedReorderSeq   = 0;
    std::vector<uint32_t> pendingLocalReorder;
    uint32_t              pendingLocalOpId        = 0; // Deterministic clientOpId ack (replaces RTT guessing!)
    uint64_t              pendingLocalReorderTick = 0;
    int                   remoteApplyInFlight     = 0;
    bool                  needAlignAfterBind      = false;

    static bool sameIdSet(const std::vector<uint32_t>& a, const std::vector<uint32_t>& b) {
        if (a.size() != b.size()) return false;
        if (a.empty()) return true;
        std::vector<uint32_t> sa = a;
        std::vector<uint32_t> sb = b;
        std::sort(sa.begin(), sa.end());
        std::sort(sb.begin(), sb.end());
        return sa == sb;
    }

    void reset() {
        lastObservedCspOrder.clear();
        lastAppliedRoomOrder.clear();
        lastAppliedReorderSeq = 0;
        pendingLocalReorder.clear();
        pendingLocalOpId = 0;
        pendingLocalReorderTick = 0;
        remoteApplyInFlight = 0;
        needAlignAfterBind = false;
    }

    void markRemoteLayerBound() {
        needAlignAfterBind = true;
    }

    void setPendingLocalReorderOpId(uint32_t opId) {
        if (opId != 0 && !pendingLocalReorder.empty()) {
            pendingLocalOpId = opId;
        }
    }

    // Decide whether syncDirectNativeLayers() should move native CSP layers to match `roomBoundOrder`.
    // When this returns true, `remoteApplyInFlight` has been incremented and the caller MUST
    // invoke `finishRemoteApply(actualCspBoundOrder)` once the CSP main-thread move job completes.
    bool shouldApplyRoomOrder(const std::vector<uint32_t>& roomBoundOrder,
                              uint64_t roomReorderSeq,
                              uint8_t roomReorderSenderUid,
                              uint8_t myUid,
                              uint64_t nowTick,
                              bool userHoldingMouse,
                              uint32_t ackedReorderOpId = 0) {
        if (remoteApplyInFlight > 0 || roomBoundOrder.size() < 2) {
            return false;
        }

        const bool hasNewReorderSeq = (roomReorderSeq != lastAppliedReorderSeq);
        const bool isRemoteReorder  = hasNewReorderSeq &&
                                      roomReorderSenderUid != 0 &&
                                      roomReorderSenderUid != myUid;

        if (!pendingLocalReorder.empty()) {
            const bool ackedByOpId = (pendingLocalOpId != 0 && ackedReorderOpId >= pendingLocalOpId);
            if (ackedByOpId || (pendingLocalOpId == 0 && roomBoundOrder == pendingLocalReorder)) {
                // Server deterministically acked our own reorder via clientOpId (or legacy exact-order match).
                pendingLocalReorder.clear();
                pendingLocalOpId        = 0;
                pendingLocalReorderTick = 0;
                lastAppliedRoomOrder    = roomBoundOrder;
                lastAppliedReorderSeq   = roomReorderSeq;
                needAlignAfterBind      = false;
                if (roomBoundOrder == lastObservedCspOrder) {
                    return false;
                }
                // A concurrent remote reorder happened after ours; let normal apply handle reconciliation!
            } else {
                // Only use timeout fallback for legacy servers that don't echo clientOpId (or extreme >8s loss)
                const uint64_t timeoutLimit = (pendingLocalOpId != 0) ? 8000ULL : kPendingLocalTimeoutMs;
                const bool timedOut = (nowTick >= pendingLocalReorderTick &&
                                       (nowTick - pendingLocalReorderTick) >= timeoutLimit);
                if (isRemoteReorder || timedOut) {
                    pendingLocalReorder.clear();
                    pendingLocalOpId        = 0;
                    pendingLocalReorderTick = 0;
                } else {
                    // Our own local reorder is still in-flight over the network: do NOT snap back!
                    return false;
                }
            }
        }

        if (hasNewReorderSeq && !isRemoteReorder) {
            // Our own reorder echo arrived after pendingLocalReorder already cleared: just advance seq.
            lastAppliedReorderSeq = roomReorderSeq;
            lastAppliedRoomOrder  = roomBoundOrder;
            return false;
        }

        const bool isFirstInit = lastAppliedRoomOrder.empty();
        const bool needApply   = isRemoteReorder || needAlignAfterBind || isFirstInit;
        if (!needApply) {
            lastAppliedRoomOrder = roomBoundOrder;
            return false;
        }

        if (userHoldingMouse) {
            // Defer applying remote reorder until the user releases mouse/pen so strokes are never interrupted.
            return false;
        }

        lastAppliedReorderSeq = roomReorderSeq;
        lastAppliedRoomOrder  = roomBoundOrder;
        needAlignAfterBind    = false;
        ++remoteApplyInFlight;
        return true;
    }

    void finishRemoteApply(const std::vector<uint32_t>& actualCspBoundOrder) {
        if (remoteApplyInFlight > 0) {
            --remoteApplyInFlight;
        }
        if (!actualCspBoundOrder.empty()) {
            lastObservedCspOrder = actualCspBoundOrder;
        }
    }

    // Decide whether pollActiveNativeLayerDirect() detected a genuine LOCAL user layer drag.
    // Only returns true when the same set of bound layers changed order in local CSP since last observation!
    bool detectLocalReorder(const std::vector<uint32_t>& cspBoundOrder,
                            const std::vector<uint32_t>& roomBoundOrder,
                            uint64_t nowTick,
                            bool userHoldingMouse) {
        if (remoteApplyInFlight > 0 || userHoldingMouse || cspBoundOrder.size() < 2) {
            return false;
        }
        if (lastObservedCspOrder.empty() || !sameIdSet(cspBoundOrder, lastObservedCspOrder)) {
            // Initial observation or layer set changed (layer added/deleted/bound): record baseline only.
            lastObservedCspOrder = cspBoundOrder;
            return false;
        }
        if (cspBoundOrder == lastObservedCspOrder) {
            // Local CSP did not move since last observation -> NEVER bounce stale order back!
            return false;
        }

        lastObservedCspOrder = cspBoundOrder;
        if (cspBoundOrder == roomBoundOrder) {
            pendingLocalReorder.clear();
            pendingLocalReorderTick = 0;
            return false;
        }

        pendingLocalReorder     = cspBoundOrder;
        pendingLocalReorderTick = nowTick;
        return true;
    }

    // Called on CSP main thread right after a locally-created native layer binds to its room ID.
    // Keeps the creator's natural layer position and returns true if we should push a reorder to match it.
    bool recordLocalNewLayerPosition(const std::vector<uint32_t>& cspBoundOrder,
                                     const std::vector<uint32_t>& roomBoundOrder,
                                     uint64_t nowTick) {
        if (!cspBoundOrder.empty()) {
            lastObservedCspOrder = cspBoundOrder;
        }
        if (cspBoundOrder.size() >= 2 &&
            sameIdSet(cspBoundOrder, roomBoundOrder) &&
            cspBoundOrder != roomBoundOrder) {
            pendingLocalReorder     = cspBoundOrder;
            pendingLocalReorderTick = nowTick;
            lastAppliedRoomOrder    = roomBoundOrder;
            return true;
        }
        return false;
    }
};

} // namespace cspdp
