#pragma once
#include <windows.h>
#include <cstdint>
#include <cstddef>

namespace HookUtils {
    // Get a PE section range of main executable (e.g. ".text", ".rdata")
    bool GetMainModuleSectionRange(const char* secName, uint8_t*& base, size_t& size);

    // Get .text section range of main executable
    bool GetMainModuleTextRange(uint8_t*& base, size_t& size);

    // AOB scan with -1 as wildcard
    uint8_t* FindPattern(const uint8_t* start, size_t len, const int* pattern, size_t patLen);

    // Hook a unique 8-byte function pointer in main module's .rdata (e.g. a vtable slot)
    bool HookUniqueRdataPtr(void* targetFn, void* detour, void** origOut);

    // IAT hook by function name or ordinal (if funcName == nullptr, match ordinal)
    bool HookIAT(HMODULE mod, const char* dllName, const char* funcName, uint16_t ordinal, void* detour, void** origOut);

    // Safe x64 inline hook for prologues with NO RIP-relative instructions (copyLen >= 14)
    bool InstallInlineHook(void* target, void* detour, size_t copyLen, void** trampolineOut);

    // Allocate executable/readable memory within +/-1.5GB of nearAddr (for RIP-relative disp32 patching)
    void* AllocNear(void* nearAddr, size_t size, DWORD protect);

    // Patch RIP-relative disp32 in an 8-byte instruction (e.g. F2 0F 10 35 [disp32]) to point to newTarget
    bool PatchRipDisp32(uint8_t* instrAddr, size_t dispOffset, size_t instrLen, void* newTarget);
}
