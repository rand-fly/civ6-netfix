#include "hook_utils.h"
#include "config.h"
#include <cstring>
#include <cmath>

namespace HookUtils {

bool GetMainModuleSectionRange(const char* secName, uint8_t*& base, size_t& size) {
    HMODULE exe = GetModuleHandleA(nullptr);
    if (!exe || !secName) return false;
    auto* dos = reinterpret_cast<IMAGE_DOS_HEADER*>(exe);
    if (dos->e_magic != IMAGE_DOS_SIGNATURE) return false;
    auto* nt = reinterpret_cast<IMAGE_NT_HEADERS64*>(reinterpret_cast<uint8_t*>(exe) + dos->e_lfanew);
    if (nt->Signature != IMAGE_NT_SIGNATURE) return false;

    const size_t nameLen = strlen(secName);
    auto* sec = IMAGE_FIRST_SECTION(nt);
    for (WORD i = 0; i < nt->FileHeader.NumberOfSections; ++i, ++sec) {
        char buf[9] = {};
        memcpy(buf, sec->Name, 8);
        if (strlen(buf) == nameLen && memcmp(buf, secName, nameLen) == 0) {
            base = reinterpret_cast<uint8_t*>(exe) + sec->VirtualAddress;
            size = sec->Misc.VirtualSize;
            return true;
        }
    }
    return false;
}

bool GetMainModuleTextRange(uint8_t*& base, size_t& size) {
    return GetMainModuleSectionRange(".text", base, size);
}

bool HookUniqueRdataPtr(void* targetFn, void* detour, void** origOut) {
    if (!targetFn || !detour) return false;
    uint8_t* rdataBase = nullptr;
    size_t rdataSize = 0;
    if (!GetMainModuleSectionRange(".rdata", rdataBase, rdataSize) || rdataSize < sizeof(void*)) return false;

    void** slot = nullptr;
    size_t hitCount = 0;
    for (size_t off = 0; off + sizeof(void*) <= rdataSize; off += sizeof(void*)) {
        auto* p = reinterpret_cast<void**>(rdataBase + off);
        if (*p == targetFn) {
            slot = p;
            ++hitCount;
            if (hitCount > 1) {
                Logf("[HookUtils] WARN: .rdata pointer %p matched multiple slots (>1), refusing ambiguous hook!", targetFn);
                return false;
            }
        }
    }
    if (hitCount != 1 || !slot) return false;

    DWORD oldProt = 0;
    if (!VirtualProtect(slot, sizeof(void*), PAGE_READWRITE, &oldProt)) return false;
    if (origOut) *origOut = *slot;
    InterlockedExchangePointer(slot, detour);
    VirtualProtect(slot, sizeof(void*), oldProt, &oldProt);
    return true;
}

uint8_t* FindPattern(const uint8_t* start, size_t len, const int* pattern, size_t patLen) {
    if (!start || len < patLen || patLen == 0) return nullptr;
    const size_t limit = len - patLen;
    uint8_t* hit = nullptr;
    size_t hitCount = 0;
    for (size_t i = 0; i <= limit; ++i) {
        bool ok = true;
        for (size_t j = 0; j < patLen; ++j) {
            if (pattern[j] != -1 && start[i + j] != static_cast<uint8_t>(pattern[j])) {
                ok = false;
                break;
            }
        }
        if (ok) {
            hit = const_cast<uint8_t*>(start + i);
            ++hitCount;
            if (hitCount > 1) {
                // Strict safety: refuse to patch if pattern is ambiguous on an unknown build
                Logf("[HookUtils] WARN: AOB pattern matched multiple locations (>1), refusing ambiguous patch!");
                return nullptr;
            }
        }
    }
    return (hitCount == 1) ? hit : nullptr;
}

bool HookIAT(HMODULE mod, const char* dllName, const char* funcName, uint16_t ordinal, void* detour, void** origOut) {
    if (!mod) mod = GetModuleHandleA(nullptr);
    auto* base = reinterpret_cast<uint8_t*>(mod);
    auto* dos = reinterpret_cast<IMAGE_DOS_HEADER*>(base);
    if (dos->e_magic != IMAGE_DOS_SIGNATURE) return false;
    auto* nt = reinterpret_cast<IMAGE_NT_HEADERS64*>(base + dos->e_lfanew);
    if (nt->Signature != IMAGE_NT_SIGNATURE) return false;

    auto& dir = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
    if (!dir.VirtualAddress) return false;

    auto* imp = reinterpret_cast<IMAGE_IMPORT_DESCRIPTOR*>(base + dir.VirtualAddress);
    for (; imp->Name != 0; ++imp) {
        const char* curDll = reinterpret_cast<const char*>(base + imp->Name);
        if (_stricmp(curDll, dllName) != 0) continue;

        auto* origThunk = reinterpret_cast<IMAGE_THUNK_DATA64*>(
            base + (imp->OriginalFirstThunk ? imp->OriginalFirstThunk : imp->FirstThunk));
        auto* iatThunk = reinterpret_cast<IMAGE_THUNK_DATA64*>(base + imp->FirstThunk);

        for (; origThunk->u1.AddressOfData != 0; ++origThunk, ++iatThunk) {
            bool match = false;
            if (IMAGE_SNAP_BY_ORDINAL64(origThunk->u1.Ordinal)) {
                if (funcName == nullptr && IMAGE_ORDINAL64(origThunk->u1.Ordinal) == ordinal) {
                    match = true;
                }
            } else if (funcName != nullptr) {
                auto* byName = reinterpret_cast<IMAGE_IMPORT_BY_NAME*>(base + origThunk->u1.AddressOfData);
                if (strcmp(byName->Name, funcName) == 0) {
                    match = true;
                }
            }
            if (match) {
                DWORD oldProt = 0;
                if (!VirtualProtect(&iatThunk->u1.Function, sizeof(ULONGLONG), PAGE_READWRITE, &oldProt))
                    return false;
                if (origOut) *origOut = reinterpret_cast<void*>(iatThunk->u1.Function);
                iatThunk->u1.Function = reinterpret_cast<ULONGLONG>(detour);
                VirtualProtect(&iatThunk->u1.Function, sizeof(ULONGLONG), oldProt, &oldProt);
                return true;
            }
        }
    }
    return false;
}

bool InstallInlineHook(void* target, void* detour, size_t copyLen, void** trampolineOut) {
    if (!target || !detour || copyLen < 14) return false;

    // Allocate executable trampoline: [copied prologue bytes] + [FF 25 00 00 00 00 <target+copyLen>]
    auto* tramp = static_cast<uint8_t*>(VirtualAlloc(nullptr, copyLen + 14, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE));
    if (!tramp) return false;

    memcpy(tramp, target, copyLen);
    tramp[copyLen + 0] = 0xFF;
    tramp[copyLen + 1] = 0x25;
    *reinterpret_cast<uint32_t*>(tramp + copyLen + 2) = 0;
    *reinterpret_cast<uint64_t*>(tramp + copyLen + 6) = reinterpret_cast<uint64_t>(target) + copyLen;

    DWORD oldProt = 0;
    if (!VirtualProtect(target, copyLen, PAGE_EXECUTE_READWRITE, &oldProt)) {
        VirtualFree(tramp, 0, MEM_RELEASE);
        return false;
    }

    auto* t = static_cast<uint8_t*>(target);
    t[0] = 0xFF;
    t[1] = 0x25;
    *reinterpret_cast<uint32_t*>(t + 2) = 0;
    *reinterpret_cast<uint64_t*>(t + 6) = reinterpret_cast<uint64_t>(detour);
    for (size_t i = 14; i < copyLen; ++i) t[i] = 0x90; // NOP pad remaining bytes

    VirtualProtect(target, copyLen, oldProt, &oldProt);
    FlushInstructionCache(GetCurrentProcess(), target, copyLen);
    FlushInstructionCache(GetCurrentProcess(), tramp, copyLen + 14);

    if (trampolineOut) *trampolineOut = tramp;
    return true;
}

void* AllocNear(void* nearAddr, size_t size, DWORD protect) {
    SYSTEM_INFO si{};
    GetSystemInfo(&si);
    const uintptr_t gran = si.dwAllocationGranularity;
    const uintptr_t base = reinterpret_cast<uintptr_t>(nearAddr) & ~(gran - 1);
    const uintptr_t maxDelta = 0x50000000ULL; // ~1.25GB safe within +/-2GB

    for (uintptr_t delta = gran; delta < maxDelta; delta += gran) {
        if (base + delta > base) {
            void* p = VirtualAlloc(reinterpret_cast<void*>(base + delta), size, MEM_COMMIT | MEM_RESERVE, protect);
            if (p) return p;
        }
        if (base > delta) {
            void* p = VirtualAlloc(reinterpret_cast<void*>(base - delta), size, MEM_COMMIT | MEM_RESERVE, protect);
            if (p) return p;
        }
    }
    return nullptr;
}

bool PatchRipDisp32(uint8_t* instrAddr, size_t dispOffset, size_t instrLen, void* newTarget) {
    intptr_t nextIp = reinterpret_cast<intptr_t>(instrAddr + instrLen);
    intptr_t target = reinterpret_cast<intptr_t>(newTarget);
    intptr_t diff = target - nextIp;
    if (diff < INT32_MIN || diff > INT32_MAX) return false;

    DWORD oldProt = 0;
    if (!VirtualProtect(instrAddr + dispOffset, 4, PAGE_EXECUTE_READWRITE, &oldProt)) return false;
    *reinterpret_cast<int32_t*>(instrAddr + dispOffset) = static_cast<int32_t>(diff);
    VirtualProtect(instrAddr + dispOffset, 4, oldProt, &oldProt);
    FlushInstructionCache(GetCurrentProcess(), instrAddr, instrLen);
    return true;
}

} // namespace HookUtils
