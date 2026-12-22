#include "star_topology.h"
#include "config.h"
#include "hook_utils.h"
#include <cstdint>
#include <cstring>

namespace StarTopology {

// FPendingConn layout verified in CivilizationVI.exe (DX11 & DX12):
//   +0x50 : int32_t  m_playerID
//   +0x54 : int32_t  m_connectionID
//   +0x58 : uint8_t  m_isHost
//   +0x5C : uint32_t m_state (10 / 0x0A = FAILED_ALL -> triggers HandleFrontFailed -> sends NetPeerFailure -> Host broadcasts NetRelay)
static constexpr uintptr_t kOffPlayerID = 0x50;
static constexpr uintptr_t kOffIsHost   = 0x58;
static constexpr uintptr_t kOffState    = 0x5C;
static constexpr uint32_t  kStateFailedAll = 10;

using TryConnectPrivateFn = bool (__fastcall*)(void* thisPtr, void* conn);
using TryConnectPublicFn  = bool (__fastcall*)(void* thisPtr, void* conn, uint8_t secondTry);
using TryConnectSteamFn   = bool (__fastcall*)(void* thisPtr, void* conn);
using ResolveBroadcastTargetFn = int32_t (__fastcall*)(void* relayMgr, void* stream, int32_t targetPlayerID);
using PatchMessageHeaderFn = void (__fastcall*)(
    void* stream,
    const int32_t* pField0,
    const int32_t* pField1,
    const int32_t* pField2,
    const int32_t* pRelayedDestPlayerID,
    const int32_t* pField4,
    const int32_t* pField5,
    const int32_t* pField6);

static TryConnectPrivateFn g_origLanPrivate = nullptr;
static TryConnectPublicFn  g_origLanPublic  = nullptr;
static TryConnectSteamFn   g_origSteamConn  = nullptr;
static ResolveBroadcastTargetFn g_origResolveBroadcastTarget = nullptr;
static PatchMessageHeaderFn g_patchMessageHeader = nullptr;

// Safe relayed FPendingConnQueue::PopFront fix for NetIntroduction & NetIntroductionSteam:
// In vanilla Civ 6, both NetIntroduction::Execute and NetIntroductionSteam::Execute jump past
// FPendingConnQueue::PopFront whenever IsRelayedWithLocalPlayer(msg->m_iPlayerID) is true.
// In 4+ player mixed P2P/Relay lobbies (or if NetRelay arrives before HandleFrontFailed pops),
// the relayed peer can remain stuck at FPendingConnQueue::Front(), blocking players behind it
// in "Retrieving Host Information" forever.
// Unlike a blind jmp patch (which could pop a DIFFERENT peer or bind that peer's IP onto Host),
// we hook the unique .rdata vtable slots and pop ONLY if Front()->m_playerID == msg->m_iPlayerID.
static constexpr uintptr_t kOffIntroMsgPlayerID = 0x38;
using NetMsgExecuteFn       = void  (__fastcall*)(void* msg, void* session);
using SessionGetMgrFn       = void* (__fastcall*)(void* session);
using IsRelayedWithLocalFn  = bool  (__fastcall*)(void* relayMgr, int32_t playerID);
using PendingFrontFn        = void* (__fastcall*)(void* pendingQueue);
using PendingPopFrontFn     = void  (__fastcall*)(void* pendingQueue, uint8_t keepConnAlive);

static NetMsgExecuteFn      g_origNetIntroLan    = nullptr;
static NetMsgExecuteFn      g_origNetIntroSteam  = nullptr;
static IsRelayedWithLocalFn g_isRelayedWithLocal = nullptr;
static PendingFrontFn       g_pendingFront       = nullptr;
static PendingPopFrontFn    g_pendingPopFront    = nullptr;

static void TryPopMatchingRelayedPending(void* msg, void* session, const char* tag) {
    if (!msg || !session || !g_isRelayedWithLocal || !g_pendingFront || !g_pendingPopFront) return;
    int32_t playerID = *reinterpret_cast<int32_t*>(reinterpret_cast<uintptr_t>(msg) + kOffIntroMsgPlayerID);
    auto** sessionVt = *reinterpret_cast<void***>(session);
    if (!sessionVt) return;

    auto getRelayMgr = reinterpret_cast<SessionGetMgrFn>(sessionVt[0x288 / sizeof(void*)]);
    void* relayMgr = getRelayMgr ? getRelayMgr(session) : nullptr;
    if (!relayMgr || !g_isRelayedWithLocal(relayMgr, playerID)) return;

    auto getPendingQ = reinterpret_cast<SessionGetMgrFn>(sessionVt[0x268 / sizeof(void*)]);
    void* pendingQ = getPendingQ ? getPendingQ(session) : nullptr;
    if (!pendingQ) return;

    void* front = g_pendingFront(pendingQ);
    if (!front) return;
    int32_t frontPlayerID = *reinterpret_cast<int32_t*>(reinterpret_cast<uintptr_t>(front) + kOffPlayerID);
    if (frontPlayerID == playerID) {
        g_pendingPopFront(pendingQ, 0); // Cancel unused direct attempt & pop matching peer
        Logf("[Star/%s] Popped stale relayed pending connection for playerID=%d", tag, playerID);
    }
}

static void __fastcall Hooked_NetIntroLanExecute(void* msg, void* session) {
    if (g_origNetIntroLan) g_origNetIntroLan(msg, session);
    TryPopMatchingRelayedPending(msg, session, "IntroLAN");
}

static void __fastcall Hooked_NetIntroSteamExecute(void* msg, void* session) {
    if (g_origNetIntroSteam) g_origNetIntroSteam(msg, session);
    TryPopMatchingRelayedPending(msg, session, "IntroSteam");
}

static uint8_t* ResolveRel32Call(uint8_t* callSite) {
    if (!callSite || callSite[0] != 0xE8) return nullptr;
    int32_t rel = 0;
    memcpy(&rel, callSite + 1, sizeof(rel));
    return callSite + 5 + rel;
}

// Fixes a genuine vanilla Civ 6 FireWire bug in FNetSession::BroadcastMessage + FNetRelayMgr:
// BroadcastMessage serializes a message ONCE into a shared FStream and loops playerID = 0..63.
// When an earlier playerID is relayed through the Host, FNetRelayMgr::ResolveBroadcastTarget
// mutates the shared stream's header field #3 (m_iRelayedDestPlayerID) in-place to that peer's ID.
// For any subsequent DIRECT peer (most critically, the Host when HostPlayerID > RelayedPeerID,
// e.g. loaded saves where Host != slot 0, or 4+ player mixed mesh/relay games), vanilla returns
// targetPlayerID WITHOUT resetting m_iRelayedDestPlayerID back to -1. The Host then receives a
// packet still tagged "relay to earlier peer", forwards a duplicate to that peer, and NEVER
// executes the message itself (leaving the joining player stuck in "Joining" forever!).
static int32_t __fastcall Hooked_ResolveBroadcastTarget(void* relayMgr, void* stream, int32_t targetPlayerID) {
    int32_t sendTo = g_origResolveBroadcastTarget(relayMgr, stream, targetPlayerID);
    if (sendTo == targetPlayerID && stream && g_patchMessageHeader) {
        int32_t noRelay = -1;
        g_patchMessageHeader(stream, nullptr, nullptr, nullptr, &noRelay, nullptr, nullptr, nullptr);
    }
    return sendTo;
}

static bool ShouldForceRelay(void* conn, const char* tag) {
    if (!conn) return false;
    uint8_t isHost = *reinterpret_cast<uint8_t*>(reinterpret_cast<uintptr_t>(conn) + kOffIsHost);
    if (isHost != 0) return false; // Always connect directly to Host!

    int32_t playerID = *reinterpret_cast<int32_t*>(reinterpret_cast<uintptr_t>(conn) + kOffPlayerID);
    *reinterpret_cast<uint32_t*>(reinterpret_cast<uintptr_t>(conn) + kOffState) = kStateFailedAll;
    IncTelemetryStarRelayCount();
    Logf("[Star/%s] Bypassed P2P mesh to non-host peer playerID=%d -> instant Host NetRelay", tag, playerID);
    return true;
}

static bool __fastcall Hooked_LanTryConnectPrivate(void* thisPtr, void* conn) {
    if (g_cfg.forceStarTopology && g_cfg.forceStarOnLan && ShouldForceRelay(conn, "LAN-Priv")) {
        return false;
    }
    return g_origLanPrivate(thisPtr, conn);
}

static bool __fastcall Hooked_LanTryConnectPublic(void* thisPtr, void* conn, uint8_t secondTry) {
    if (g_cfg.forceStarTopology && g_cfg.forceStarOnLan && ShouldForceRelay(conn, "LAN-Pub")) {
        return false;
    }
    return g_origLanPublic(thisPtr, conn, secondTry);
}

static bool __fastcall Hooked_SteamTryConnect(void* thisPtr, void* conn) {
    if (g_cfg.forceStarTopology && g_cfg.forceStarOnSteam && ShouldForceRelay(conn, "Steam")) {
        return false;
    }
    return g_origSteamConn(thisPtr, conn);
}

void Install() {
    // Always install lightweight hooks so ForceStarTopology can be toggled live from the Lobby UI!
    uint8_t* textBase = nullptr;
    size_t textSize = 0;
    if (!HookUtils::GetMainModuleTextRange(textBase, textSize)) return;

    if (true) {
        static const int kLanPrivPat[] = {
            0x48, 0x89, 0x5C, 0x24, 0x08, 0x48, 0x89, 0x6C, 0x24, 0x18,
            0x48, 0x89, 0x74, 0x24, 0x20, 0x57, 0x48, 0x83, 0xEC, 0x50,
            0x40, 0x32, 0xF6, 0x48, 0x8B, 0xDA, 0x48, 0x8B, 0xE9, 0xBF,
            0x0A, 0x00, 0x00, 0x00, 0x48, 0x85, 0xD2
        };
        if (uint8_t* fn = HookUtils::FindPattern(textBase, textSize, kLanPrivPat, sizeof(kLanPrivPat) / sizeof(int))) {
            bool ok = HookUtils::InstallInlineHook(fn, reinterpret_cast<void*>(&Hooked_LanTryConnectPrivate),
                                                   16, reinterpret_cast<void**>(&g_origLanPrivate));
            Logf("[Star] InlineHook(LAN_TryConnectPrivate @ %p): %s", fn, ok ? "OK" : "FAILED");
        } else {
            Logf("[Star] LAN_TryConnectPrivate AOB not found");
        }

        static const int kLanPubPat[] = {
            0x48, 0x89, 0x5C, 0x24, 0x08, 0x48, 0x89, 0x6C, 0x24, 0x18,
            0x56, 0x57, 0x41, 0x56, 0x48, 0x83, 0xEC, 0x50, 0x40, 0x32,
            0xED, 0x41, 0x0F, 0xB6, 0xF0, 0x48, 0x8B, 0xFA, 0x4C, 0x8B,
            0xF1, 0xBB, 0x0A, 0x00, 0x00, 0x00, 0x48, 0x85, 0xD2
        };
        if (uint8_t* fn = HookUtils::FindPattern(textBase, textSize, kLanPubPat, sizeof(kLanPubPat) / sizeof(int))) {
            bool ok = HookUtils::InstallInlineHook(fn, reinterpret_cast<void*>(&Hooked_LanTryConnectPublic),
                                                   18, reinterpret_cast<void**>(&g_origLanPublic));
            Logf("[Star] InlineHook(LAN_TryConnectPublic @ %p): %s", fn, ok ? "OK" : "FAILED");
        } else {
            Logf("[Star] LAN_TryConnectPublic AOB not found");
        }
    }

    if (true) {
        static const int kSteamConnPat[] = {
            0x48, 0x89, 0x5C, 0x24, 0x08, 0x57, 0x48, 0x83, 0xEC, 0x40,
            0x45, 0x32, 0xD2, 0x48, 0x8B, 0xDA, 0xBF, 0x0A, 0x00, 0x00,
            0x00, 0x48, 0x85, 0xD2, 0x0F, 0x84, 0xCF, 0x00, 0x00, 0x00,
            0x48, 0x8B, 0x52, 0x78
        };
        if (uint8_t* fn = HookUtils::FindPattern(textBase, textSize, kSteamConnPat, sizeof(kSteamConnPat) / sizeof(int))) {
            bool ok = HookUtils::InstallInlineHook(fn, reinterpret_cast<void*>(&Hooked_SteamTryConnect),
                                                   16, reinterpret_cast<void**>(&g_origSteamConn));
            Logf("[Star] InlineHook(Steam_TryConnect @ %p): %s", fn, ok ? "OK" : "FAILED");
        } else {
            Logf("[Star] Steam_TryConnect AOB not found");
        }
    }

    // Always install the vanilla FireWire broadcast-relay header reset fix (needed whenever
    // any NetRelay link exists and a higher-ID direct peer such as Host != slot 0 is present).
    {
        static const int kPatchHdrPat[] = {
            0x48, 0x89, 0x5C, 0x24, 0x08, 0x48, 0x89, 0x6C, 0x24, 0x10, 0x48, 0x89, 0x74, 0x24, 0x18,
            0x48, 0x89, 0x7C, 0x24, 0x20, 0x41, 0x56, 0x48, 0x83, 0xEC, 0x20, 0x48, 0x8B, 0x01,
            0x49, 0x8B, 0xE9, 0x49, 0x8B, 0xF0, 0x48, 0x8B, 0xDA, 0x48, 0x8B, 0xF9, 0xFF, 0x50, 0x10
        };
        static const int kResolveBroadcastPat[] = {
            0x48, 0x89, 0x6C, 0x24, 0x10, 0x44, 0x89, 0x44, 0x24, 0x18, 0x56, 0x57, 0x41, 0x56,
            0x48, 0x83, 0xEC, 0x40, 0x4C, 0x8B, 0xF2, 0x48, 0x8B, 0xE9, 0x8B, 0x51, 0x28, 0x41,
            0x8B, 0xF8, 0x48, 0x8B, 0x0D, -1, -1, -1, -1, 0xE8
        };
        uint8_t* patchHdrFn = HookUtils::FindPattern(textBase, textSize, kPatchHdrPat, sizeof(kPatchHdrPat) / sizeof(int));
        uint8_t* resolveFn  = HookUtils::FindPattern(textBase, textSize, kResolveBroadcastPat, sizeof(kResolveBroadcastPat) / sizeof(int));
        if (patchHdrFn && resolveFn) {
            g_patchMessageHeader = reinterpret_cast<PatchMessageHeaderFn>(patchHdrFn);
            // Prologue: mov [rsp+10],rbp (5) + mov [rsp+18],r8d (5) + push rsi (1) + push rdi (1) + push r14 (2) = 14 bytes
            bool ok = HookUtils::InstallInlineHook(resolveFn, reinterpret_cast<void*>(&Hooked_ResolveBroadcastTarget),
                                                   14, reinterpret_cast<void**>(&g_origResolveBroadcastTarget));
            Logf("[Star] RelayBroadcastFix(Resolve @ %p, PatchHdr @ %p): %s", resolveFn, patchHdrFn, ok ? "OK" : "FAILED");
        } else {
            Logf("[Star] RelayBroadcastFix AOB not found (resolve=%p, patchHdr=%p)", resolveFn, patchHdrFn);
        }
    }

    // Safe relayed PopFront fix for both LAN (NetIntroduction) and Steam (NetIntroductionSteam)
    {
        static const int kNetIntroLanPat[] = {
            0x48, 0x85, 0xD2, 0x0F, 0x84, 0x62, 0x03, 0x00, 0x00, 0x48, 0x8B, 0xC4, 0x55, 0x41, 0x56, 0x41, 0x57,
            0x48, 0x8D, 0xA8, 0x08, 0xFE, 0xFF, 0xFF, 0x48, 0x81, 0xEC, 0xE0, 0x02, 0x00, 0x00
        };
        static const int kNetIntroSteamPat[] = {
            0x48, 0x85, 0xD2, 0x0F, 0x84, 0x58, 0x03, 0x00, 0x00, 0x48, 0x8B, 0xC4, 0x55, 0x41, 0x56, 0x41, 0x57,
            0x48, 0x8D, 0xA8, 0x08, 0xFE, 0xFF, 0xFF, 0x48, 0x81, 0xEC, 0xE0, 0x02, 0x00, 0x00
        };
        uint8_t* introLan   = HookUtils::FindPattern(textBase, textSize, kNetIntroLanPat, sizeof(kNetIntroLanPat) / sizeof(int));
        uint8_t* introSteam = HookUtils::FindPattern(textBase, textSize, kNetIntroSteamPat, sizeof(kNetIntroSteamPat) / sizeof(int));
        if (introLan && introSteam) {
            uint8_t* fnIsRelayed1 = ResolveRel32Call(introLan + 0x45);
            uint8_t* fnIsRelayed2 = ResolveRel32Call(introSteam + 0x45);
            uint8_t* fnFront1     = ResolveRel32Call(introLan + 0x83);
            uint8_t* fnFront2     = ResolveRel32Call(introSteam + 0x83);
            uint8_t* fnPopFront   = ResolveRel32Call(introSteam + 0x2EC);
            if (fnIsRelayed1 && fnIsRelayed1 == fnIsRelayed2 && fnFront1 && fnFront1 == fnFront2 && fnPopFront) {
                g_isRelayedWithLocal = reinterpret_cast<IsRelayedWithLocalFn>(fnIsRelayed1);
                g_pendingFront       = reinterpret_cast<PendingFrontFn>(fnFront1);
                g_pendingPopFront    = reinterpret_cast<PendingPopFrontFn>(fnPopFront);
                bool okLan   = HookUtils::HookUniqueRdataPtr(introLan, reinterpret_cast<void*>(&Hooked_NetIntroLanExecute),
                                                             reinterpret_cast<void**>(&g_origNetIntroLan));
                bool okSteam = HookUtils::HookUniqueRdataPtr(introSteam, reinterpret_cast<void*>(&Hooked_NetIntroSteamExecute),
                                                             reinterpret_cast<void**>(&g_origNetIntroSteam));
                Logf("[Star] RelayedIntroPopFix(LAN=%s @ %p, Steam=%s @ %p)",
                     okLan ? "OK" : "FAILED", introLan, okSteam ? "OK" : "FAILED", introSteam);
            } else {
                Logf("[Star] RelayedIntroPopFix helper call verification failed");
            }
        } else {
            Logf("[Star] RelayedIntroPopFix AOB not found (lan=%p, steam=%p)", introLan, introSteam);
        }
    }
}

} // namespace StarTopology
