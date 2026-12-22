#include "session_diag.h"
#include "config.h"
#include "hook_utils.h"

#include <windows.h>
#include <cstdint>
#include <cstring>
#include <cctype>
#include <string>

namespace SessionDiag {

// ---------------------------------------------------------------------------
// 1. Prevent Windows background sleep / Windows 11 EcoQoS host throttling
// ---------------------------------------------------------------------------
struct NetFixPowerThrottlingState {
    ULONG Version;
    ULONG ControlMask;
    ULONG StateMask;
};

static void ApplyAntiThrottling() {
    if (!g_cfg.preventBackgroundThrottle) return;

    EXECUTION_STATE prev = SetThreadExecutionState(ES_CONTINUOUS | ES_SYSTEM_REQUIRED);
    Logf("[Session] SetThreadExecutionState(ES_CONTINUOUS|ES_SYSTEM_REQUIRED): %s", prev ? "OK" : "FAILED");

    HMODULE k32 = GetModuleHandleA("kernel32.dll");
    if (k32) {
        using SetProcessInfoFn = BOOL (WINAPI*)(HANDLE, int, LPVOID, DWORD);
        auto pSetProcessInfo = reinterpret_cast<SetProcessInfoFn>(GetProcAddress(k32, "SetProcessInformation"));
        if (pSetProcessInfo) {
            constexpr int kProcessPowerThrottling = 4;
            constexpr ULONG kVersion = 1;
            constexpr ULONG kExecutionSpeed = 0x1;
            NetFixPowerThrottlingState st{};
            st.Version = kVersion;
            st.ControlMask = kExecutionSpeed;
            st.StateMask = 0; // Explicitly disable EcoQoS throttling
            BOOL ok = pSetProcessInfo(GetCurrentProcess(), kProcessPowerThrottling, &st, sizeof(st));
            Logf("[Session] Disable EcoQoS ProcessPowerThrottling: %s", ok ? "OK" : "SKIPPED/UNSUPPORTED");
        }
    }
}

// ---------------------------------------------------------------------------
// 2. Fix vanilla LAN ENet timeout switch in enet_protocol_check_timeouts
//    Vanilla checks an uninitialized .bss byte that is never written anywhere
//    in the binary (always 0 -> je 0x51 always taken), causing crashed/dead
//    LAN peers to NEVER time out and hang the entire match.
//    NOPing the 2-byte jump restores ENet's native 40s/120s dead-peer cleanup.
//    Verified unique 1-hit AOB on both DX11 (0xC66551) and DX12 (0xC74A11).
// ---------------------------------------------------------------------------
static void FixEnetTimeoutSwitch(uint8_t* textBase, size_t textSize) {
    if (!g_cfg.fixEnetTimeoutSwitch) {
        Logf("[Session/ENet] Timeout switch fix disabled by config");
        return;
    }

    static const int kEnetSwitchPat[] = {
        0x3D, 0x00, 0x5C, 0x26, 0x05, 0x72, 0x03, 0x89, 0x4B, 0x5C,
        0x80, 0x3D, -1, -1, -1, -1, 0x00, 0x74, 0x51,
        0x8B, 0x4B, 0x5C, 0x85, 0xC9, 0x74, 0x4A
    };
    uint8_t* p = HookUtils::FindPattern(textBase, textSize, kEnetSwitchPat, sizeof(kEnetSwitchPat) / sizeof(int));
    if (!p) {
        Logf("[Session/ENet] enet_protocol_check_timeouts switch AOB not found");
        return;
    }
    uint8_t* patchAddr = p + 17;
    if (patchAddr[0] != 0x74 || patchAddr[1] != 0x51) {
        Logf("[Session/ENet] Unexpected bytes at %p: %02X %02X", patchAddr, patchAddr[0], patchAddr[1]);
        return;
    }

    DWORD oldProt = 0;
    if (!VirtualProtect(patchAddr, 2, PAGE_EXECUTE_READWRITE, &oldProt)) {
        Logf("[Session/ENet] VirtualProtect failed at %p", patchAddr);
        return;
    }
    patchAddr[0] = 0x66;
    patchAddr[1] = 0x90; // 2-byte NOP
    VirtualProtect(patchAddr, 2, oldProt, &oldProt);
    FlushInstructionCache(GetCurrentProcess(), patchAddr, 2);
    Logf("[Session/ENet] Fixed dead ENet timeout switch @ %p (74 51 -> 66 90): OK", patchAddr);
}

// ---------------------------------------------------------------------------
// 3. FireWire DefaultLogSink Hook: Desync & Network Diagnostics Capture
//    Captures Desync/OOS/HostMigration/Timeout events EVEN WHEN EnableLog=0
// ---------------------------------------------------------------------------
using DefaultLogSinkFn = void (__fastcall*)(const char* logChannel, const char* message, int lenOrFlags);
static DefaultLogSinkFn g_origDefaultLogSink = nullptr;

static bool ContainsCaseInsensitive(const char* haystack, size_t hayLen, const char* needle) {
    if (!haystack || !needle || !*needle) return false;
    size_t nLen = strlen(needle);
    if (nLen > hayLen) return false;
    for (size_t i = 0; i + nLen <= hayLen; ++i) {
        bool match = true;
        for (size_t j = 0; j < nLen; ++j) {
            if (std::tolower(static_cast<unsigned char>(haystack[i + j])) !=
                std::tolower(static_cast<unsigned char>(needle[j]))) {
                match = false;
                break;
            }
        }
        if (match) return true;
    }
    return false;
}

static bool IsInterestingChannel(const char* ch, size_t chLen) {
    if (!ch || chLen == 0) return false;
    return ContainsCaseInsensitive(ch, chLen, "net") ||
           ContainsCaseInsensitive(ch, chLen, "sync") ||
           ContainsCaseInsensitive(ch, chLen, "multiplayer") ||
           ContainsCaseInsensitive(ch, chLen, "steam") ||
           ContainsCaseInsensitive(ch, chLen, "enet") ||
           ContainsCaseInsensitive(ch, chLen, "gamecore");
}

static void __fastcall Hooked_DefaultLogSink(const char* logChannel, const char* message, int lenOrFlags) {
    if (g_cfg.enableDesyncCapture && logChannel && message && message[0] != '\0') {
        size_t chLen = strnlen(logChannel, 128);
        if (IsInterestingChannel(logChannel, chLen)) {
            size_t maxScan = (lenOrFlags > 0 && lenOrFlags < 2048) ? static_cast<size_t>(lenOrFlags) : 2048;
            size_t msgLen = strnlen(message, maxScan);
            while (msgLen > 0 && (message[msgLen - 1] == '\r' || message[msgLen - 1] == '\n')) {
                --msgLen;
            }

            if (msgLen > 0) {
                bool isDesync =
                    ContainsCaseInsensitive(message, msgLen, "out of sync") ||
                    ContainsCaseInsensitive(message, msgLen, "autoarchive") ||
                    ContainsCaseInsensitive(message, msgLen, "full snapshot") ||
                    ContainsCaseInsensitive(message, msgLen, "desync") ||
                    ContainsCaseInsensitive(message, msgLen, "resync") ||
                    ContainsCaseInsensitive(message, msgLen, "hash mismatch") ||
                    ContainsCaseInsensitive(message, msgLen, "checksum");

                if (isDesync) {
                    LogDesyncf("[DESYNC][%.*s] %.*s",
                               static_cast<int>(chLen), logChannel,
                               static_cast<int>(msgLen), message);
                } else {
                    bool isNetFault =
                        ContainsCaseInsensitive(message, msgLen, "host migration") ||
                        ContainsCaseInsensitive(message, msgLen, "time out on connection") ||
                        ContainsCaseInsensitive(message, msgLen, "timed out") ||
                        ContainsCaseInsensitive(message, msgLen, "p2p connection failed") ||
                        ContainsCaseInsensitive(message, msgLen, "dropping net relayed player") ||
                        ContainsCaseInsensitive(message, msgLen, "critical connection required") ||
                        ContainsCaseInsensitive(message, msgLen, "netpeerfailure") ||
                        ContainsCaseInsensitive(message, msgLen, "netrelay") ||
                        ContainsCaseInsensitive(message, msgLen, "kicking player") ||
                        ContainsCaseInsensitive(message, msgLen, "version mismatch");
                    if (isNetFault) {
                        Logf("[NET-DIAG][%.*s] %.*s",
                             static_cast<int>(chLen), logChannel,
                             static_cast<int>(msgLen), message);
                    }
                }
            }
        }
    }
    g_origDefaultLogSink(logChannel, message, lenOrFlags);
}

static void InstallDesyncHook(uint8_t* textBase, size_t textSize) {
    if (!g_cfg.enableDesyncCapture) {
        Logf("[Session/Diag] Desync capture disabled by config");
        return;
    }

    // Unique LogSinkDispatch AOB (DX11 0x989D40, DX12 0x9986F0)
    static const int kLogDispatchPat[] = {
        0x33, 0xC0, 0x41, 0xB9, 0x01, 0x00, 0x00, 0x00,
        0xF0, 0x44, 0x0F, 0xB1, 0x0D, -1, -1, -1, -1,
        0x74, 0x1C, 0x0F, 0x1F, 0x40, 0x00
    };
    uint8_t* dispatch = HookUtils::FindPattern(textBase, textSize, kLogDispatchPat, sizeof(kLogDispatchPat) / sizeof(int));
    if (!dispatch) {
        Logf("[Session/Diag] LogSinkDispatch AOB not found");
        return;
    }

    // At +0x2F: 48 8B 05 [disp32]  (mov rax, [g_pLogSinkFn])
    if (dispatch[0x2F] != 0x48 || dispatch[0x30] != 0x8B || dispatch[0x31] != 0x05) {
        Logf("[Session/Diag] Unexpected instruction at LogSinkDispatch+0x2F");
        return;
    }
    int32_t disp = 0;
    memcpy(&disp, dispatch + 0x2F + 3, sizeof(disp));
    uint8_t** pGlobalSinkPtr = reinterpret_cast<uint8_t**>(dispatch + 0x2F + 7 + disp);
    uint8_t* defaultSink = *pGlobalSinkPtr;
    if (!defaultSink || defaultSink < textBase || defaultSink + 15 > textBase + textSize) {
        Logf("[Session/Diag] g_pLogSinkFn out of .text range (%p)", defaultSink);
        return;
    }

    // Verify clean 15-byte prologue (no RIP-rel instructions):
    // 48 89 5C 24 08  48 89 74 24 10  48 89 7C 24 18
    static const uint8_t kExpectedPrologue[15] = {
        0x48, 0x89, 0x5C, 0x24, 0x08,
        0x48, 0x89, 0x74, 0x24, 0x10,
        0x48, 0x89, 0x7C, 0x24, 0x18
    };
    if (memcmp(defaultSink, kExpectedPrologue, sizeof(kExpectedPrologue)) != 0) {
        Logf("[Session/Diag] DefaultLogSink prologue mismatch at %p", defaultSink);
        return;
    }

    bool ok = HookUtils::InstallInlineHook(defaultSink,
                                           reinterpret_cast<void*>(&Hooked_DefaultLogSink),
                                           15,
                                           reinterpret_cast<void**>(&g_origDefaultLogSink));
    Logf("[Session/Diag] InlineHook(DefaultLogSink @ %p): %s", defaultSink, ok ? "OK" : "FAILED");
}

void Install() {
    ApplyAntiThrottling();

    uint8_t* textBase = nullptr;
    size_t textSize = 0;
    if (!HookUtils::GetMainModuleTextRange(textBase, textSize)) return;

    FixEnetTimeoutSwitch(textBase, textSize);
    InstallDesyncHook(textBase, textSize);
}

} // namespace SessionDiag
