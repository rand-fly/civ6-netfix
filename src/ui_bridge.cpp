#include "ui_bridge.h"
#include "config.h"
#include "hook_utils.h"

#include <windows.h>
#include <cstdint>
#include <cstring>
#include <cstdlib>
#include <string>

namespace UiBridge {

using LuaCFunction = int (__cdecl*)(void* L);
using LuaGetTopFn = int (__cdecl*)(void* L);
using LuaToLStringFn = const char* (__cdecl*)(void* L, int idx, size_t* len);
using LuaPushFStringFn = const char* (__cdecl*)(void* L, const char* fmt, ...);

static LuaCFunction g_origGetNetworkVersion = nullptr;

static LuaGetTopFn g_luaGetTop = nullptr;
static LuaToLStringFn g_luaToLString = nullptr;
static LuaPushFStringFn g_luaPushFString = nullptr;

static bool EnsureHavokApis() {
    if (g_luaGetTop && g_luaToLString && g_luaPushFString) return true;
    HMODULE hks = GetModuleHandleA("HavokScript_FinalRelease.dll");
    if (!hks) return false;
    g_luaGetTop      = reinterpret_cast<LuaGetTopFn>(GetProcAddress(hks, "?lua_gettop@@YAHPEAUlua_State@@@Z"));
    g_luaToLString   = reinterpret_cast<LuaToLStringFn>(GetProcAddress(hks, "?lua_tolstring@@YAPEBDPEAUlua_State@@HPEA_K@Z"));
    g_luaPushFString = reinterpret_cast<LuaPushFStringFn>(GetProcAddress(hks, "?lua_pushfstring@@YAPEBDPEAUlua_State@@PEBDZZ"));
    return (g_luaGetTop && g_luaToLString && g_luaPushFString);
}

static std::string HandleNetFixQuery(const char* cmd) {
    if (!cmd) return "";

    if (strcmp(cmd, "PING") == 0) {
        return "OK";
    }
    if (strcmp(cmd, "STATUS") == 0) {
        return GetUiStatusText(true);
    }
    if (strcmp(cmd, "STATUS_CHAT") == 0) {
        return GetUiStatusText(false);
    }
    if (strcmp(cmd, "LOGS") == 0) {
        return GetUiLogsText(10, false, "[NEWLINE]", 82, true);
    }
    if (strcmp(cmd, "LOGS_CHAT") == 0) {
        return GetUiLogsText(12, false, "\n", 140, false);
    }
    if (strcmp(cmd, "LOGS_SHORT") == 0) {
        return GetUiLogsText(4, false, "[NEWLINE]", 80, true);
    }
    if (strcmp(cmd, "DESYNC") == 0) {
        return GetUiLogsText(8, true, "[NEWLINE]", 82, true);
    }
    if (strcmp(cmd, "DESYNC_CHAT") == 0) {
        return GetUiLogsText(12, true, "\n", 140, false);
    }
    if (strcmp(cmd, "LAST") == 0) {
        return GetUiLastLineText();
    }
    if (strncmp(cmd, "FEED:", 5) == 0) {
        uint64_t afterSeq = _strtoui64(cmd + 5, nullptr, 10);
        return GetUiFeedSince(afterSeq, 8);
    }
    if (strcmp(cmd, "CLEAR") == 0) {
        ClearUiLogs();
        return "OK";
    }
    if (strcmp(cmd, "SET_STAR=1") == 0) {
        SetRuntimeStarTopology(true);
        return "OK";
    }
    if (strcmp(cmd, "SET_STAR=0") == 0) {
        SetRuntimeStarTopology(false);
        return "OK";
    }
    if (strcmp(cmd, "SET_SDR=1") == 0) {
        SetRuntimeSteamSdr(true);
        return "OK";
    }
    if (strcmp(cmd, "SET_SDR=0") == 0) {
        SetRuntimeSteamSdr(false);
        return "OK";
    }
    if (strncmp(cmd, "SET_DIRECTIP=", 13) == 0) {
        SetRuntimeDirectIp(cmd + 13);
        return "OK";
    }
    return "UNKNOWN_CMD";
}

static int __cdecl Hooked_Lua_GetNetworkVersion(void* L) {
    if (EnsureHavokApis() && g_luaGetTop(L) >= 1) {
        size_t len = 0;
        const char* arg = g_luaToLString(L, 1, &len);
        if (arg && len >= 8 && strncmp(arg, "@NETFIX:", 8) == 0) {
            std::string res = HandleNetFixQuery(arg + 8);
            g_luaPushFString(L, "%s", res.c_str());
            return 1;
        }
    }
    return g_origGetNetworkVersion ? g_origGetNetworkVersion(L) : 0;
}

static bool GetMainModuleSection(const char* secName, uint8_t*& base, size_t& size) {
    HMODULE exe = GetModuleHandleA(nullptr);
    if (!exe) return false;
    auto* dos = reinterpret_cast<IMAGE_DOS_HEADER*>(exe);
    if (dos->e_magic != IMAGE_DOS_SIGNATURE) return false;
    auto* nt = reinterpret_cast<IMAGE_NT_HEADERS64*>(reinterpret_cast<uint8_t*>(exe) + dos->e_lfanew);
    if (nt->Signature != IMAGE_NT_SIGNATURE) return false;
    auto* sec = IMAGE_FIRST_SECTION(nt);
    size_t nameLen = strlen(secName);
    for (WORD i = 0; i < nt->FileHeader.NumberOfSections; ++i, ++sec) {
        if (memcmp(sec->Name, secName, nameLen) == 0) {
            base = reinterpret_cast<uint8_t*>(exe) + sec->VirtualAddress;
            size = sec->Misc.VirtualSize;
            return true;
        }
    }
    return false;
}

// Locate Lua_UI_GetNetworkVersion via unique string "GetNetworkVersion\0" -> unique LEA R8 -> preceding LEA RDX
static uint8_t* FindLuaGetNetworkVersion(uint8_t* textBase, size_t textSize) {
    uint8_t* rdataBase = nullptr;
    size_t rdataSize = 0;
    if (!GetMainModuleSection(".rdata", rdataBase, rdataSize)) return nullptr;

    static const char kTargetStr[] = "GetNetworkVersion";
    constexpr size_t kTargetLen = sizeof(kTargetStr); // includes NUL terminator
    uint8_t* strAddr = nullptr;
    for (size_t i = 0; i + kTargetLen <= rdataSize; ++i) {
        if (memcmp(rdataBase + i, kTargetStr, kTargetLen) == 0) {
            strAddr = rdataBase + i;
            break;
        }
    }
    if (!strAddr) return nullptr;

    // Find unique LEA R8, [rip+disp32] referencing "GetNetworkVersion"
    uint8_t* refAddr = nullptr;
    size_t refCount = 0;
    for (size_t i = 0; i + 7 <= textSize; ++i) {
        if (textBase[i] == 0x4C && textBase[i + 1] == 0x8D && textBase[i + 2] == 0x05) {
            int32_t disp = 0;
            memcpy(&disp, textBase + i + 3, sizeof(disp));
            if (textBase + i + 7 + disp == strAddr) {
                refAddr = textBase + i;
                ++refCount;
            }
        }
    }
    if (refCount != 1 || !refAddr || refAddr < textBase + 24) return nullptr;

    // Search the 24 bytes immediately before refAddr for LEA RDX, [rip+disp32] (48 8D 15 disp32)
    for (int back = 24; back >= 7; --back) {
        uint8_t* p = refAddr - back;
        if (p[0] == 0x48 && p[1] == 0x8D && p[2] == 0x15) {
            int32_t disp = 0;
            memcpy(&disp, p + 3, sizeof(disp));
            uint8_t* fn = p + 7 + disp;
            if (fn >= textBase && fn + 17 <= textBase + textSize) {
                return fn;
            }
        }
    }
    return nullptr;
}

void Install() {
    uint8_t* textBase = nullptr;
    size_t textSize = 0;
    if (!HookUtils::GetMainModuleTextRange(textBase, textSize)) return;

    uint8_t* targetFn = FindLuaGetNetworkVersion(textBase, textSize);
    if (!targetFn) {
        Logf("[UI-Bridge] Failed to locate Lua_UI_GetNetworkVersion");
        return;
    }

    // Verify clean 17-byte prologue (identical on DX11 0x1A69D0 & DX12 0x1A7200, zero RIP-rel):
    // 40 53  48 81 EC 30 02 00 00  48 8B D9  48 8D 54 24 20
    static const uint8_t kExpectedPrologue[17] = {
        0x40, 0x53,
        0x48, 0x81, 0xEC, 0x30, 0x02, 0x00, 0x00,
        0x48, 0x8B, 0xD9,
        0x48, 0x8D, 0x54, 0x24, 0x20
    };
    if (memcmp(targetFn, kExpectedPrologue, sizeof(kExpectedPrologue)) != 0) {
        Logf("[UI-Bridge] Lua_UI_GetNetworkVersion prologue mismatch at %p", targetFn);
        return;
    }

    bool ok = HookUtils::InstallInlineHook(targetFn,
                                           reinterpret_cast<void*>(&Hooked_Lua_GetNetworkVersion),
                                           17,
                                           reinterpret_cast<void**>(&g_origGetNetworkVersion));
    Logf("[UI-Bridge] InlineHook(Lua_UI_GetNetworkVersion @ %p): %s", targetFn, ok ? "OK" : "FAILED");
}

} // namespace UiBridge
