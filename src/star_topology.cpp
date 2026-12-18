#include "star_topology.h"
#include "config.h"
#include "hook_utils.h"
#include <cstdint>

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
}

} // namespace StarTopology
