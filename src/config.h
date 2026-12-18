#pragma once
#include <string>
#include <vector>
#include <mutex>
#include <cstdint>

struct DirectIpEntry {
    std::string host;
    uint16_t port; // 0 = scan default LAN ports (62900..62909)
};

struct NetFixConfig {
    // [General]
    bool enableFileLog = false;          // Default OFF: logs stream directly to in-game UI instead of disk
    bool preventBackgroundThrottle = true;

    // [LAN]
    bool enableLanMultiNicBroadcast = true;
    int  lanBroadcastPortCount = 10;     // Default 62900..62909 (reduces 100-pkt storm on Wi-Fi routers)
    bool enableLanDirectIp = true;
    bool filterVirtualNicIP = true;      // Filter TUN Fake-IP / Hyper-V / WSL / VMware / APIPA in gethostbyname
    std::string preferredLanIP;          // Optional explicit local IPv4 override for LAN advertising
    bool relaxEnetTimeout = true;        // Relax LAN ENet peer timeout (40s/120s -> 90s/240s)
    int  enetTimeoutMinSeconds = 90;
    int  enetTimeoutMaxSeconds = 240;
    std::vector<DirectIpEntry> directIps; // Pre-configured + UI-entered direct IPs

    // [Topology]
    bool forceStarTopology = true;       // Force all non-host peer links through Host's native FNetRelayMgr
    bool forceStarOnLan = true;
    bool forceStarOnSteam = true;

    // [Steam]
    bool enableSteamSdrUpgrade = true;   // Bridge SteamNetworking005 -> SteamNetworkingMessages002 (Valve SDR)
    bool unblockSteamHeartbeat = true;   // Send 2-byte keepalive/ping as UnreliableNoDelay
    bool liftSteamLobbyLimit = true;     // Call AddRequestLobbyListResultCountFilter before RequestLobbyList
    int steamMaxLobbies = 500;

    // [Diagnostics]
    bool enableDesyncCapture = true;     // Hook FireWire DefaultLogSink to capture Desync & network faults
};

extern NetFixConfig g_cfg;
extern std::mutex g_directIpMutex;

void InitPathsAndLogging(void* hModule);
void LoadConfig();
void SetRuntimeDirectIp(const std::string& spec); // "IP" or "IP:port"
void SetRuntimeStarTopology(bool enabled);
void SetRuntimeSteamSdr(bool enabled);
std::vector<DirectIpEntry> GetAllDirectIps();

// Telemetry updates surfaced directly in the in-game UI
void SetTelemetryHostExeInfo(const std::string& info);
void SetTelemetryPrimaryLanIp(const std::string& ip);
void SetTelemetrySdrActive(bool active);
void SetTelemetrySdrProxyCreated(bool created);
bool IsTelemetrySdrProxyCreated();
void IncTelemetryStarRelayCount();

// Logging (always written to in-memory UI ring buffer; optionally mirrored to disk when EnableFileLog=1)
void Logf(const char* fmt, ...);
void LogDesyncf(const char* fmt, ...);
void CloseLog();

// In-game UI query API (consumed by HavokScript Lua bridge)
std::string GetUiStatusText(bool forLightBg = true);
std::string GetUiLogsText(int maxLines, bool desyncOnly, const char* sep = "[NEWLINE]", size_t maxBytesPerLine = 96, bool forLightBg = true);
std::string GetUiLastLineText();
std::string GetUiFeedSince(uint64_t afterSeq, int maxLines);
void ClearUiLogs();
