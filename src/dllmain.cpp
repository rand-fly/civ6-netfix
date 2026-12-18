#include <windows.h>
#include <cstdio>
#include <cstring>
#include <cctype>
#include <string>

#include "config.h"
#include "lan_fix.h"
#include "star_topology.h"
#include "steam_sdr.h"
#include "session_diag.h"
#include "ui_bridge.h"

static bool ContainsCI(const char* hay, const char* needle) {
    if (!hay || !needle || !*needle) return false;
    size_t hLen = strlen(hay);
    size_t nLen = strlen(needle);
    if (nLen > hLen) return false;
    for (size_t i = 0; i + nLen <= hLen; ++i) {
        bool ok = true;
        for (size_t j = 0; j < nLen; ++j) {
            if (std::tolower(static_cast<unsigned char>(hay[i + j])) !=
                std::tolower(static_cast<unsigned char>(needle[j]))) {
                ok = false;
                break;
            }
        }
        if (ok) return true;
    }
    return false;
}

static bool IsCiv6Process(std::string& outExeTag, std::string& outFileVer) {
    char exePath[MAX_PATH] = {};
    GetModuleFileNameA(nullptr, exePath, MAX_PATH);
    if (!ContainsCI(exePath, "civilizationvi")) return false;

    bool isDx12 = ContainsCI(exePath, "dx12");
    outExeTag = isDx12 ? "DX12" : "DX11";

    // Read VS_FIXEDFILEINFO directly from mapped RT_VERSION resource (no LoadLibrary / loader-lock safe)
    outFileVer = "unknown";
    HMODULE exeMod = GetModuleHandleA(nullptr);
    HRSRC hRes = FindResourceA(exeMod, MAKEINTRESOURCEA(1), RT_VERSION);
    if (hRes) {
        DWORD sz = SizeofResource(exeMod, hRes);
        HGLOBAL hGlob = LoadResource(exeMod, hRes);
        const auto* bytes = hGlob ? static_cast<const uint8_t*>(LockResource(hGlob)) : nullptr;
        if (bytes && sz >= sizeof(VS_FIXEDFILEINFO)) {
            for (DWORD i = 0; i + sizeof(VS_FIXEDFILEINFO) <= sz; i += 4) {
                uint32_t sig = 0;
                memcpy(&sig, bytes + i, sizeof(sig));
                if (sig == 0xFEEF04BDu) {
                    VS_FIXEDFILEINFO fi{};
                    memcpy(&fi, bytes + i, sizeof(fi));
                    char vbuf[64] = {};
                    snprintf(vbuf, sizeof(vbuf), "%u.%u.%u.%u",
                             static_cast<unsigned>(HIWORD(fi.dwFileVersionMS)),
                             static_cast<unsigned>(LOWORD(fi.dwFileVersionMS)),
                             static_cast<unsigned>(HIWORD(fi.dwFileVersionLS)),
                             static_cast<unsigned>(LOWORD(fi.dwFileVersionLS)));
                    outFileVer = vbuf;
                    break;
                }
            }
        }
    }
    return true;
}

BOOL APIENTRY DllMain(HMODULE hModule, DWORD reason, LPVOID) {
    if (reason == DLL_PROCESS_ATTACH) {
        DisableThreadLibraryCalls(hModule);

        std::string exeTag, fileVer;
        if (IsCiv6Process(exeTag, fileVer)) {
            InitPathsAndLogging(hModule);
            std::string hostInfo = exeTag + " v" + fileVer;
            SetTelemetryHostExeInfo(hostInfo);
            Logf("========================================");
            Logf("Civ6 NetFix loaded via bink2w64 proxy (%s, strict unique-AOB mode)", hostInfo.c_str());
            if (fileVer != "1.0.12.74" && fileVer != "unknown") {
                Logf("[WARN] Verified target is v1.0.12.74 (detected v%s); only unique AOB matches will be patched.", fileVer.c_str());
            }
            Logf("Config: MultiNIC=%d(ports=%d) DirectIP=%d FilterVNic=%d ENetTimeout=%d(%ds/%ds) Star=%d(LAN=%d,Steam=%d) SteamSDR=%d Heartbeat=%d LobbyLimit=%d DesyncDiag=%d AntiThrottle=%d",
                 g_cfg.enableLanMultiNicBroadcast ? 1 : 0, g_cfg.lanBroadcastPortCount,
                 g_cfg.enableLanDirectIp ? 1 : 0, g_cfg.filterVirtualNicIP ? 1 : 0,
                 g_cfg.relaxEnetTimeout ? 1 : 0, g_cfg.enetTimeoutMinSeconds, g_cfg.enetTimeoutMaxSeconds,
                 g_cfg.forceStarTopology ? 1 : 0, g_cfg.forceStarOnLan ? 1 : 0, g_cfg.forceStarOnSteam ? 1 : 0,
                 g_cfg.enableSteamSdrUpgrade ? 1 : 0, g_cfg.unblockSteamHeartbeat ? 1 : 0,
                 g_cfg.liftSteamLobbyLimit ? g_cfg.steamMaxLobbies : 50,
                 g_cfg.enableDesyncCapture ? 1 : 0, g_cfg.preventBackgroundThrottle ? 1 : 0);

            LanFix::Install();
            StarTopology::Install();
            SteamSdr::Install();
            SessionDiag::Install();
            UiBridge::Install();
            Logf("Civ6 NetFix initialization complete.");
        }
    } else if (reason == DLL_PROCESS_DETACH) {
        CloseLog();
    }
    return TRUE;
}
