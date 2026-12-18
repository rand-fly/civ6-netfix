#include "lan_fix.h"
#include "config.h"
#include "hook_utils.h"

#include <winsock2.h>
#include <ws2tcpip.h>
#include <iphlpapi.h>
#include <windows.h>

#include <vector>
#include <set>
#include <map>
#include <string>
#include <cstring>
#include <cwctype>

namespace LanFix {

using SendToFn = int (WSAAPI*)(SOCKET s, const char* buf, int len, int flags, const sockaddr* to, int tolen);
using GetHostByNameFn = hostent* (WSAAPI*)(const char* name);
using JoinGameByJoinCodeFn = bool (__fastcall*)(void* thisPtr, const char* szJoinCode);

static SendToFn g_origSendTo = nullptr;
static GetHostByNameFn g_origGetHostByName = nullptr;
static JoinGameByJoinCodeFn g_origJoinByJoinCode = nullptr;
static uint32_t g_lastLoggedPrimaryIp = 0;

static std::mutex g_bcastCacheMutex;
static std::vector<uint32_t> g_cachedBroadcasts;
static ULONGLONG g_cachedBroadcastsTick = 0;

static bool WStrContainsCI(const wchar_t* hay, const wchar_t* needle) {
    if (!hay || !needle || !*needle) return false;
    size_t nLen = wcslen(needle);
    size_t hLen = wcslen(hay);
    if (nLen > hLen) return false;
    for (size_t i = 0; i + nLen <= hLen; ++i) {
        bool ok = true;
        for (size_t j = 0; j < nLen; ++j) {
            if (towlower(hay[i + j]) != towlower(needle[j])) { ok = false; break; }
        }
        if (ok) return true;
    }
    return false;
}

static bool IsFakeOrApipaOrLoopback(uint32_t ipHost) {
    uint8_t a = static_cast<uint8_t>(ipHost >> 24);
    uint8_t b = static_cast<uint8_t>((ipHost >> 16) & 0xFF);
    if (a == 127) return true;                         // Loopback 127.0.0.0/8
    if (a == 169 && b == 254) return true;             // APIPA 169.254.0.0/16
    if (a == 198 && (b == 18 || b == 19)) return true; // Clash / TUN Fake-IP 198.18.0.0/15
    if (a == 0) return true;
    return false;
}

// Classify every active local IPv4 address into priority tier:
//   0 = Physical Ethernet/Wi-Fi with gateway (best LAN candidate)
//   1 = Physical without gateway or gaming VPN (ZeroTier/Radmin/Tailscale/Hamachi/WireGuard)
//   2 = Virtual/Proxy/Hyper-V/WSL/VMware/VirtualBox/Fake-IP/APIPA (deprioritized/filtered)
static std::map<uint32_t, int> ClassifyLocalIPv4Tiers() {
    std::map<uint32_t, int> tiers;

    ULONG bufLen = 24576;
    std::vector<uint8_t> buf(bufLen);
    auto* addrs = reinterpret_cast<PIP_ADAPTER_ADDRESSES>(buf.data());
    ULONG flags = GAA_FLAG_SKIP_ANYCAST | GAA_FLAG_SKIP_MULTICAST | GAA_FLAG_SKIP_DNS_SERVER | GAA_FLAG_INCLUDE_GATEWAYS;
    ULONG ret = GetAdaptersAddresses(AF_INET, flags, nullptr, addrs, &bufLen);
    if (ret == ERROR_BUFFER_OVERFLOW) {
        buf.resize(bufLen);
        addrs = reinterpret_cast<PIP_ADAPTER_ADDRESSES>(buf.data());
        ret = GetAdaptersAddresses(AF_INET, flags, nullptr, addrs, &bufLen);
    }
    if (ret != NO_ERROR) return tiers;

    for (auto* a = addrs; a != nullptr; a = a->Next) {
        if (a->OperStatus != IfOperStatusUp) continue;

        const wchar_t* desc = a->Description ? a->Description : L"";
        const wchar_t* name = a->FriendlyName ? a->FriendlyName : L"";

        bool isGamingVpn =
            WStrContainsCI(desc, L"ZeroTier") || WStrContainsCI(name, L"ZeroTier") ||
            WStrContainsCI(desc, L"Radmin") || WStrContainsCI(name, L"Radmin") ||
            WStrContainsCI(desc, L"Hamachi") || WStrContainsCI(name, L"Hamachi") ||
            WStrContainsCI(desc, L"Tailscale") || WStrContainsCI(name, L"Tailscale") ||
            WStrContainsCI(desc, L"WireGuard") || WStrContainsCI(name, L"WireGuard");

        bool isVirtualJunk = !isGamingVpn && (
            a->IfType == IF_TYPE_SOFTWARE_LOOPBACK ||
            WStrContainsCI(desc, L"Hyper-V") || WStrContainsCI(name, L"vEthernet") ||
            WStrContainsCI(name, L"WSL") || WStrContainsCI(desc, L"WSL") ||
            WStrContainsCI(desc, L"VirtualBox") || WStrContainsCI(name, L"VirtualBox") ||
            WStrContainsCI(desc, L"VMware") || WStrContainsCI(name, L"VMnet") ||
            WStrContainsCI(desc, L"Clash") || WStrContainsCI(name, L"Clash") ||
            WStrContainsCI(desc, L"Mihomo") || WStrContainsCI(name, L"Mihomo") ||
            WStrContainsCI(desc, L"Meta") || WStrContainsCI(name, L"Meta") ||
            WStrContainsCI(desc, L"sing-box") || WStrContainsCI(name, L"sing-box") ||
            WStrContainsCI(desc, L"Wintun") || WStrContainsCI(name, L"Wintun") ||
            WStrContainsCI(desc, L"Npcap") || WStrContainsCI(desc, L"TAP-Windows"));

        bool isPhysical = !isVirtualJunk && !isGamingVpn &&
                          (a->IfType == IF_TYPE_ETHERNET_CSMACD || a->IfType == IF_TYPE_IEEE80211);
        bool hasGateway = (a->FirstGatewayAddress != nullptr);

        for (auto* ua = a->FirstUnicastAddress; ua != nullptr; ua = ua->Next) {
            if (!ua->Address.lpSockaddr || ua->Address.lpSockaddr->sa_family != AF_INET) continue;
            auto* sin = reinterpret_cast<sockaddr_in*>(ua->Address.lpSockaddr);
            uint32_t ipNet = sin->sin_addr.s_addr;
            uint32_t ipHost = ntohl(ipNet);

            int tier = 1;
            if (IsFakeOrApipaOrLoopback(ipHost) || isVirtualJunk) {
                tier = 2;
            } else if (isPhysical && hasGateway) {
                tier = 0;
            } else {
                tier = 1;
            }
            auto it = tiers.find(ipNet);
            if (it == tiers.end() || tier < it->second) {
                tiers[ipNet] = tier;
            }
        }
    }
    return tiers;
}

static std::vector<uint32_t> CollectSubnetBroadcasts() {
    std::vector<uint32_t> result;
    std::set<uint32_t> seen;

    ULONG bufLen = 16384;
    std::vector<uint8_t> buf(bufLen);
    auto* addrs = reinterpret_cast<PIP_ADAPTER_ADDRESSES>(buf.data());
    ULONG flags = GAA_FLAG_SKIP_ANYCAST | GAA_FLAG_SKIP_MULTICAST | GAA_FLAG_SKIP_DNS_SERVER;
    ULONG ret = GetAdaptersAddresses(AF_INET, flags, nullptr, addrs, &bufLen);
    if (ret == ERROR_BUFFER_OVERFLOW) {
        buf.resize(bufLen);
        addrs = reinterpret_cast<PIP_ADAPTER_ADDRESSES>(buf.data());
        ret = GetAdaptersAddresses(AF_INET, flags, nullptr, addrs, &bufLen);
    }
    if (ret != NO_ERROR) return result;

    for (auto* a = addrs; a != nullptr; a = a->Next) {
        if (a->OperStatus != IfOperStatusUp) continue;
        if (a->IfType == IF_TYPE_SOFTWARE_LOOPBACK) continue;

        for (auto* ua = a->FirstUnicastAddress; ua != nullptr; ua = ua->Next) {
            if (!ua->Address.lpSockaddr || ua->Address.lpSockaddr->sa_family != AF_INET) continue;
            auto* sin = reinterpret_cast<sockaddr_in*>(ua->Address.lpSockaddr);
            uint32_t ipHost = ntohl(sin->sin_addr.s_addr);
            if (IsFakeOrApipaOrLoopback(ipHost)) continue;

            uint8_t prefix = ua->OnLinkPrefixLength;
            // Skip /0 or /32 point-to-point adapters (no subnet broadcast; use Direct IP for Tailscale/WG)
            if (prefix == 0 || prefix >= 32) continue;

            uint32_t maskHost = (prefix == 32) ? 0xFFFFFFFFu : (~0u << (32 - prefix));
            uint32_t bcastNet = htonl(ipHost | ~maskHost);
            if (bcastNet != INADDR_BROADCAST && seen.insert(bcastNet).second) {
                result.push_back(bcastNet);
            }
        }
    }
    return result;
}

static bool ResolveIPv4(const std::string& host, uint32_t& outNetIp) {
    in_addr ia{};
    if (inet_pton(AF_INET, host.c_str(), &ia) == 1) {
        outNetIp = ia.s_addr;
        return true;
    }
    addrinfo hints{};
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_DGRAM;
    addrinfo* res = nullptr;
    if (getaddrinfo(host.c_str(), nullptr, &hints, &res) == 0 && res) {
        outNetIp = reinterpret_cast<sockaddr_in*>(res->ai_addr)->sin_addr.s_addr;
        freeaddrinfo(res);
        return true;
    }
    return false;
}

static hostent* WSAAPI Hooked_GetHostByName(const char* name) {
    hostent* he = g_origGetHostByName(name);
    if (!he || he->h_addrtype != AF_INET || he->h_length != 4 || !he->h_addr_list) {
        return he;
    }
    if (!g_cfg.filterVirtualNicIP && g_cfg.preferredLanIP.empty()) {
        return he;
    }

    // Only filter/reorder when resolving the local machine's own hostname
    char localHost[256] = {};
    bool isLocalQuery = (name == nullptr || name[0] == '\0');
    if (!isLocalQuery && gethostname(localHost, sizeof(localHost) - 1) == 0) {
        isLocalQuery = (_stricmp(name, localHost) == 0);
    }
    if (!isLocalQuery) {
        return he;
    }

    struct LocalHostentStorage {
        hostent he;
        char* addrPtrs[33];
        uint32_t addrs[32];
    };
    static thread_local LocalHostentStorage tls{};

    std::vector<uint32_t> tier0, tier1, tier2;
    std::set<uint32_t> seen;

    // 1. Optional explicit PreferredLanIP override from civ6_netfix.ini
    if (!g_cfg.preferredLanIP.empty()) {
        in_addr pref{};
        if (inet_pton(AF_INET, g_cfg.preferredLanIP.c_str(), &pref) == 1) {
            tier0.push_back(pref.s_addr);
            seen.insert(pref.s_addr);
        }
    }

    auto tiers = ClassifyLocalIPv4Tiers();
    for (int i = 0; he->h_addr_list[i] != nullptr; ++i) {
        uint32_t ipNet = 0;
        memcpy(&ipNet, he->h_addr_list[i], sizeof(ipNet));
        if (!seen.insert(ipNet).second) continue;

        uint32_t ipHost = ntohl(ipNet);
        int t = 1;
        auto it = tiers.find(ipNet);
        if (it != tiers.end()) {
            t = it->second;
        } else if (IsFakeOrApipaOrLoopback(ipHost)) {
            t = 2;
        }

        if (t == 0) tier0.push_back(ipNet);
        else if (t == 1) tier1.push_back(ipNet);
        else tier2.push_back(ipNet);
    }

    std::vector<uint32_t> ordered;
    ordered.insert(ordered.end(), tier0.begin(), tier0.end());
    ordered.insert(ordered.end(), tier1.begin(), tier1.end());
    if (ordered.empty()) {
        // Fallback so we never return an empty address list
        ordered.insert(ordered.end(), tier2.begin(), tier2.end());
    }
    if (ordered.empty()) {
        return he;
    }

    size_t count = (ordered.size() < 32) ? ordered.size() : 32;
    tls.he = *he;
    for (size_t i = 0; i < count; ++i) {
        tls.addrs[i] = ordered[i];
        tls.addrPtrs[i] = reinterpret_cast<char*>(&tls.addrs[i]);
    }
    tls.addrPtrs[count] = nullptr;
    tls.he.h_addr_list = tls.addrPtrs;

    if (ordered[0] != g_lastLoggedPrimaryIp) {
        g_lastLoggedPrimaryIp = ordered[0];
        char ipStr[INET_ADDRSTRLEN] = {};
        in_addr ia{};
        ia.s_addr = ordered[0];
        inet_ntop(AF_INET, &ia, ipStr, sizeof(ipStr));
        SetTelemetryPrimaryLanIp(ipStr);
        Logf("[LAN] Filtered local IPv4 list: primary=%s (kept=%zu, filtered_virtual=%zu)",
             ipStr, count, tier2.size());
    }
    return &tls.he;
}

static int WSAAPI Hooked_SendTo(SOCKET s, const char* buf, int len, int flags, const sockaddr* to, int tolen) {
    if (to && tolen >= static_cast<int>(sizeof(sockaddr_in)) && to->sa_family == AF_INET) {
        const auto* sin = reinterpret_cast<const sockaddr_in*>(to);
        const uint16_t port = ntohs(sin->sin_port);

        // Detect Civ 6 FLANLobby discovery probe: 4 bytes to 255.255.255.255:62900..62999
        if (sin->sin_addr.s_addr == INADDR_BROADCAST && port >= 62900 && port <= 62999 && len == 4) {
            const uint16_t maxPort = static_cast<uint16_t>(62900 + g_cfg.lanBroadcastPortCount - 1);

            // 1. Direct IP unicast probes (sent once per refresh cycle when port == 62900)
            if (g_cfg.enableLanDirectIp && port == 62900) {
                auto targets = GetAllDirectIps();
                for (const auto& t : targets) {
                    uint32_t ipNet = 0;
                    if (!ResolveIPv4(t.host, ipNet)) {
                        Logf("[LAN] DirectIP resolve failed: %s", t.host.c_str());
                        continue;
                    }
                    sockaddr_in dst{};
                    dst.sin_family = AF_INET;
                    dst.sin_addr.s_addr = ipNet;

                    if (t.port != 0) {
                        dst.sin_port = htons(t.port);
                        g_origSendTo(s, buf, len, flags, reinterpret_cast<const sockaddr*>(&dst), sizeof(dst));
                        Logf("[LAN] DirectIP unicast probe -> %s:%u", t.host.c_str(), t.port);
                    } else {
                        // Probe default LAN host ports 62900..62905
                        for (uint16_t p = 62900; p <= 62905; ++p) {
                            dst.sin_port = htons(p);
                            g_origSendTo(s, buf, len, flags, reinterpret_cast<const sockaddr*>(&dst), sizeof(dst));
                        }
                        Logf("[LAN] DirectIP unicast probe -> %s:62900-62905", t.host.c_str());
                    }
                }
            }

            // 2. Throttle excess ports beyond BroadcastPortCount to avoid Wi-Fi broadcast storm blocking
            if (g_cfg.enableLanMultiNicBroadcast && port > maxPort) {
                return len;
            }

            // 3. Multi-NIC directed subnet broadcasts (cached for 2s to avoid 10x GetAdaptersAddresses calls per scan)
            if (g_cfg.enableLanMultiNicBroadcast) {
                std::vector<uint32_t> bcasts;
                {
                    std::lock_guard<std::mutex> lk(g_bcastCacheMutex);
                    ULONGLONG now = GetTickCount64();
                    if (g_cachedBroadcasts.empty() || port == 62900 || (now - g_cachedBroadcastsTick) > 2000) {
                        g_cachedBroadcasts = CollectSubnetBroadcasts();
                        g_cachedBroadcastsTick = now;
                    }
                    bcasts = g_cachedBroadcasts;
                }
                for (uint32_t bcastNet : bcasts) {
                    sockaddr_in dst = *sin;
                    dst.sin_addr.s_addr = bcastNet;
                    g_origSendTo(s, buf, len, flags, reinterpret_cast<const sockaddr*>(&dst), sizeof(dst));
                }
                if (port == 62900) {
                    Logf("[LAN] Sent directed subnet broadcast to %zu active IPv4 subnet(s) (ports 62900..%u)",
                         bcasts.size(), maxPort);
                }
            }
        }
    }
    return g_origSendTo(s, buf, len, flags, to, tolen);
}

static bool __fastcall Hooked_JoinGameByJoinCode(void* thisPtr, const char* szJoinCode) {
    if (g_cfg.enableLanDirectIp && szJoinCode != nullptr && _strnicmp(szJoinCode, "DIRECTIP:", 9) == 0) {
        SetRuntimeDirectIp(szJoinCode + 9);
        return false; // Handled by UI Direct-IP flow
    }
    return g_origJoinByJoinCode(thisPtr, szJoinCode);
}

void Install() {
    if (g_cfg.enableLanMultiNicBroadcast || g_cfg.enableLanDirectIp) {
        // WS2_32.dll Ordinal #20 = sendto
        bool ok = HookUtils::HookIAT(nullptr, "WS2_32.dll", nullptr, 20,
                                     reinterpret_cast<void*>(&Hooked_SendTo),
                                     reinterpret_cast<void**>(&g_origSendTo));
        if (!ok) {
            ok = HookUtils::HookIAT(nullptr, "WS2_32.dll", "sendto", 0,
                                    reinterpret_cast<void*>(&Hooked_SendTo),
                                    reinterpret_cast<void**>(&g_origSendTo));
        }
        Logf("[LAN] HookIAT(WS2_32!sendto): %s", ok ? "OK" : "FAILED");
    }

    if (g_cfg.filterVirtualNicIP || !g_cfg.preferredLanIP.empty()) {
        // WS2_32.dll Ordinal #52 = gethostbyname
        bool ok = HookUtils::HookIAT(nullptr, "WS2_32.dll", nullptr, 52,
                                     reinterpret_cast<void*>(&Hooked_GetHostByName),
                                     reinterpret_cast<void**>(&g_origGetHostByName));
        if (!ok) {
            ok = HookUtils::HookIAT(nullptr, "WS2_32.dll", "gethostbyname", 0,
                                    reinterpret_cast<void*>(&Hooked_GetHostByName),
                                    reinterpret_cast<void**>(&g_origGetHostByName));
        }
        Logf("[LAN] HookIAT(WS2_32!gethostbyname): %s (FilterVirtual=%d, PreferredIP=%s)",
             ok ? "OK" : "FAILED", g_cfg.filterVirtualNicIP ? 1 : 0,
             g_cfg.preferredLanIP.empty() ? "<auto>" : g_cfg.preferredLanIP.c_str());
    }

    // Always install JoinGameByJoinCode bridge so both DIRECTIP: and NETFIX: UI commands work
    uint8_t* textBase = nullptr;
    size_t textSize = 0;
    if (HookUtils::GetMainModuleTextRange(textBase, textSize)) {
        static const int kJoinCodePat[] = {
            0x48, 0x89, 0x5C, 0x24, 0x08, 0x55, 0x56, 0x57,
            0x41, 0x54, 0x41, 0x55, 0x41, 0x56, 0x41, 0x57,
            0x48, 0x8D, 0xAC, 0x24, 0x10, 0xE0, 0xFF, 0xFF,
            0xB8, 0xF0, 0x20, 0x00, 0x00, 0xE8, -1, -1, -1, -1,
            0x48, 0x2B, 0xE0, 0x4C, 0x8B, 0xEA, 0x48, 0xC7, 0x85, 0x48, 0x20, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00
        };
        uint8_t* fn = HookUtils::FindPattern(textBase, textSize, kJoinCodePat, sizeof(kJoinCodePat) / sizeof(int));
        if (fn) {
            bool ok = HookUtils::InstallInlineHook(fn, reinterpret_cast<void*>(&Hooked_JoinGameByJoinCode),
                                                   16, reinterpret_cast<void**>(&g_origJoinByJoinCode));
            Logf("[LAN] InlineHook(JoinGameByJoinCode @ %p): %s", fn, ok ? "OK" : "FAILED");
        } else {
            Logf("[LAN] JoinGameByJoinCode AOB not found (UI bridge disabled; INI settings still work)");
        }
    }
}

} // namespace LanFix
