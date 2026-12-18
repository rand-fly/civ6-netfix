#include "config.h"
#include <windows.h>
#include <cstdio>
#include <cstdarg>
#include <cstring>
#include <algorithm>
#include <deque>
#include <atomic>

NetFixConfig g_cfg;
std::mutex g_directIpMutex;

struct UiLogEntry {
    uint64_t seq;
    int level; // 0=info, 1=action/ok, 2=warn/diag, 3=desync/error
    std::string time;
    std::string text;
};

static std::mutex g_logMutex;
static FILE* g_logFile = nullptr;
static FILE* g_desyncFile = nullptr;
static std::string g_baseDir;
static std::string g_iniPath;
static DirectIpEntry g_runtimeDirectIp{};
static bool g_hasRuntimeDirectIp = false;

static std::deque<UiLogEntry> g_uiLogs;
static std::deque<UiLogEntry> g_desyncLogs;
static uint64_t g_nextLogSeq = 1;
static std::string g_hostExeInfo;
static std::string g_primaryLanIp;
static std::atomic<bool> g_sdrActive{false};
static std::atomic<bool> g_sdrProxyCreated{false};
static std::atomic<uint32_t> g_relayCount{0};
static std::atomic<uint32_t> g_desyncCount{0};

static constexpr size_t kMaxUiLogs = 200;
static constexpr size_t kMaxDesyncLogs = 60;

static std::string Trim(const std::string& s) {
    size_t b = s.find_first_not_of(" \t\r\n");
    if (b == std::string::npos) return "";
    size_t e = s.find_last_not_of(" \t\r\n");
    return s.substr(b, e - b + 1);
}

// UTF-8 safe truncation so we never split a multi-byte Chinese character
static std::string TruncateUtf8(const std::string& s, size_t maxBytes) {
    if (s.size() <= maxBytes) return s;
    size_t cut = maxBytes;
    while (cut > 0 && (static_cast<unsigned char>(s[cut]) & 0xC0) == 0x80) {
        --cut;
    }
    return s.substr(0, cut) + "...";
}

// Escape '[' and ']' so Civ 6's rich-text label parser never swallows tags like [LAN] or [Star/Steam]
static std::string SanitizeForCiv6Ui(const std::string& raw, size_t maxBytes = 120) {
    std::string out;
    out.reserve(raw.size() + 16);
    for (char c : raw) {
        if (c == '[') out += "(";
        else if (c == ']') out += ")";
        else if (c == '\r' || c == '\n') out += " ";
        else out.push_back(c);
    }
    return TruncateUtf8(out, maxBytes);
}

static std::string FormatColoredUiLine(const UiLogEntry& e, size_t maxBytes = 110, bool forLightBg = false) {
    const char* color = forLightBg ? "[color:35,40,50]" : "[color:215,220,230]";
    if (e.level == 3) color = forLightBg ? "[color:185,25,25]" : "[color:Civ6Red]";
    else if (e.level == 2) color = forLightBg ? "[color:175,90,0]" : "[color:255,210,115]";
    else if (e.level == 1) color = forLightBg ? "[color:15,120,40]" : "[color:135,235,145]";
    return std::string(color) + "(" + e.time + ") " + SanitizeForCiv6Ui(e.text, maxBytes) + " [ENDCOLOR]";
}

static int ClassifyLogLevel(const char* line) {
    if (!line) return 0;
    if (strstr(line, "[DESYNC]") || strstr(line, "FAILED") || strstr(line, "Error")) return 3;
    if (strstr(line, "[NET-DIAG]") || strstr(line, "WARN") || strstr(line, "not found") || strstr(line, "timed out")) return 2;
    if (strstr(line, "[Star/") || strstr(line, "[SDR]") || strstr(line, "[LAN]") || strstr(line, "[UI-Cmd]") || strstr(line, "OK")) return 1;
    return 0;
}

static bool ParseDirectIpSpec(const std::string& raw, DirectIpEntry& out) {
    std::string s = Trim(raw);
    if (s.empty()) return false;
    size_t colon = s.rfind(':');
    if (colon != std::string::npos) {
        out.host = Trim(s.substr(0, colon));
        int p = atoi(s.substr(colon + 1).c_str());
        out.port = (p > 0 && p <= 65535) ? static_cast<uint16_t>(p) : 0;
    } else {
        out.host = s;
        out.port = 0;
    }
    return !out.host.empty();
}

void InitPathsAndLogging(void* hModule) {
    char modPath[MAX_PATH] = {};
    GetModuleFileNameA(static_cast<HMODULE>(hModule), modPath, MAX_PATH);
    std::string p(modPath);
    size_t slash = p.find_last_of("\\/");
    g_baseDir = (slash != std::string::npos) ? p.substr(0, slash) : ".";
    g_iniPath = g_baseDir + "\\civ6_netfix.ini";

    LoadConfig();

    if (g_cfg.enableFileLog) {
        std::string logPath = g_baseDir + "\\civ6_netfix.log";
        g_logFile = fopen(logPath.c_str(), "w");
        if (g_logFile) {
            setvbuf(g_logFile, nullptr, _IONBF, 0);
        }
    }
}

void LoadConfig() {
    auto getInt = [&](const char* sec, const char* key, int defVal) -> int {
        return GetPrivateProfileIntA(sec, key, defVal, g_iniPath.c_str());
    };
    auto getStr = [&](const char* sec, const char* key, const char* defVal) -> std::string {
        char buf[1024] = {};
        GetPrivateProfileStringA(sec, key, defVal, buf, sizeof(buf), g_iniPath.c_str());
        return std::string(buf);
    };

    // Default EnableFileLog=0 so logs go straight to UI instead of cluttering disk
    g_cfg.enableFileLog              = getInt("General", "EnableFileLog", 0) != 0;
    g_cfg.preventBackgroundThrottle  = getInt("General", "PreventBackgroundThrottle", 1) != 0;

    g_cfg.enableLanMultiNicBroadcast = getInt("LAN", "EnableMultiNicBroadcast", 1) != 0;
    g_cfg.lanBroadcastPortCount      = (std::max)(1, (std::min)(100, getInt("LAN", "BroadcastPortCount", 10)));
    g_cfg.enableLanDirectIp          = getInt("LAN", "EnableDirectIP", 1) != 0;
    g_cfg.filterVirtualNicIP         = getInt("LAN", "FilterVirtualNicIP", 1) != 0;
    g_cfg.preferredLanIP             = Trim(getStr("LAN", "PreferredLanIP", ""));
    g_cfg.relaxEnetTimeout           = getInt("LAN", "RelaxEnetTimeout", 1) != 0;
    g_cfg.enetTimeoutMinSeconds      = (std::max)(40, (std::min)(600, getInt("LAN", "EnetTimeoutMinSeconds", 90)));
    g_cfg.enetTimeoutMaxSeconds      = (std::max)(g_cfg.enetTimeoutMinSeconds,
                                       (std::min)(1200, getInt("LAN", "EnetTimeoutMaxSeconds", 240)));

    std::string ips = getStr("LAN", "DirectConnectIPs", "");
    std::lock_guard<std::mutex> lk(g_directIpMutex);
    g_cfg.directIps.clear();
    size_t pos = 0;
    while (pos < ips.size()) {
        size_t comma = ips.find(',', pos);
        std::string tok = (comma == std::string::npos) ? ips.substr(pos) : ips.substr(pos, comma - pos);
        DirectIpEntry e{};
        if (ParseDirectIpSpec(tok, e)) {
            g_cfg.directIps.push_back(e);
        }
        if (comma == std::string::npos) break;
        pos = comma + 1;
    }

    std::string lastIp = getStr("LAN", "LastDirectIP", "");
    DirectIpEntry lastEntry{};
    if (ParseDirectIpSpec(lastIp, lastEntry)) {
        g_runtimeDirectIp = lastEntry;
        g_hasRuntimeDirectIp = true;
    }

    g_cfg.forceStarTopology         = getInt("Topology", "ForceStarTopology", 1) != 0;
    g_cfg.forceStarOnLan            = getInt("Topology", "ForceStarOnLAN", 1) != 0;
    g_cfg.forceStarOnSteam          = getInt("Topology", "ForceStarOnSteam", 1) != 0;

    g_cfg.enableSteamSdrUpgrade     = getInt("Steam", "EnableSteamSDR", 1) != 0;
    g_cfg.unblockSteamHeartbeat     = getInt("Steam", "UnblockHeartbeat", 1) != 0;
    g_cfg.liftSteamLobbyLimit       = getInt("Steam", "LiftLobbyLimit", 1) != 0;
    g_cfg.steamMaxLobbies           = (std::max)(50, (std::min)(5000, getInt("Steam", "MaxLobbies", 500)));

    g_cfg.enableDesyncCapture       = getInt("Diagnostics", "EnableDesyncCapture", 1) != 0;
}

void SetRuntimeDirectIp(const std::string& spec) {
    DirectIpEntry entry{};
    if (!ParseDirectIpSpec(spec, entry)) return;
    {
        std::lock_guard<std::mutex> lk(g_directIpMutex);
        g_runtimeDirectIp = entry;
        g_hasRuntimeDirectIp = true;
    }
    std::string saved = entry.port ? (entry.host + ":" + std::to_string(entry.port)) : entry.host;
    WritePrivateProfileStringA("LAN", "LastDirectIP", saved.c_str(), g_iniPath.c_str());
    Logf("[LAN] 直连目标已设为 %s (端口=%u)", entry.host.c_str(), entry.port);
}

void SetRuntimeStarTopology(bool enabled) {
    g_cfg.forceStarTopology = enabled;
    WritePrivateProfileStringA("Topology", "ForceStarTopology", enabled ? "1" : "0", g_iniPath.c_str());
    Logf("[UI-Cmd] 强制星型拓扑已实时切换为: %s", enabled ? "开启" : "关闭(原版P2P)");
}

void SetRuntimeSteamSdr(bool enabled) {
    WritePrivateProfileStringA("Steam", "EnableSteamSDR", enabled ? "1" : "0", g_iniPath.c_str());
    if (!g_sdrProxyCreated.load()) {
        g_cfg.enableSteamSdrUpgrade = enabled;
        Logf("[UI-Cmd] Steam SDR 已实时切换为: %s (未进房前立即生效并已保存)", enabled ? "开启" : "关闭(兼容原版)");
    } else {
        Logf("[UI-Cmd] Steam SDR 配置已保存为: %s (当前会话已建连，重启游戏后生效)", enabled ? "开启" : "关闭(兼容原版)");
    }
}

std::vector<DirectIpEntry> GetAllDirectIps() {
    std::lock_guard<std::mutex> lk(g_directIpMutex);
    std::vector<DirectIpEntry> out = g_cfg.directIps;
    if (g_hasRuntimeDirectIp) {
        bool dup = false;
        for (const auto& e : out) {
            if (e.host == g_runtimeDirectIp.host && e.port == g_runtimeDirectIp.port) { dup = true; break; }
        }
        if (!dup) out.insert(out.begin(), g_runtimeDirectIp);
    }
    return out;
}

void SetTelemetryHostExeInfo(const std::string& info) {
    std::lock_guard<std::mutex> lk(g_logMutex);
    g_hostExeInfo = info;
}

void SetTelemetryPrimaryLanIp(const std::string& ip) {
    std::lock_guard<std::mutex> lk(g_logMutex);
    g_primaryLanIp = ip;
}

void SetTelemetrySdrActive(bool active) {
    g_sdrActive.store(active);
}

void SetTelemetrySdrProxyCreated(bool created) {
    g_sdrProxyCreated.store(created);
}

bool IsTelemetrySdrProxyCreated() {
    return g_sdrProxyCreated.load();
}

void IncTelemetryStarRelayCount() {
    g_relayCount.fetch_add(1);
}

static void PushUiEntryLocked(int level, const SYSTEMTIME& st, const char* line, bool isDesync) {
    char tbuf[16] = {};
    snprintf(tbuf, sizeof(tbuf), "%02u:%02u:%02u", st.wHour, st.wMinute, st.wSecond);
    UiLogEntry e{};
    e.seq = g_nextLogSeq++;
    e.level = level;
    e.time = tbuf;
    e.text = line;

    g_uiLogs.push_back(e);
    if (g_uiLogs.size() > kMaxUiLogs) g_uiLogs.pop_front();

    if (isDesync) {
        g_desyncLogs.push_back(e);
        if (g_desyncLogs.size() > kMaxDesyncLogs) g_desyncLogs.pop_front();
    }
}

void Logf(const char* fmt, ...) {
    char line[2048] = {};
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(line, sizeof(line) - 1, fmt, ap);
    va_end(ap);

    SYSTEMTIME st{};
    GetLocalTime(&st);

    std::lock_guard<std::mutex> lk(g_logMutex);
    PushUiEntryLocked(ClassifyLogLevel(line), st, line, false);

    if (g_cfg.enableFileLog && g_logFile) {
        fprintf(g_logFile, "[%02u:%02u:%02u.%03u] %s\n",
                st.wHour, st.wMinute, st.wSecond, st.wMilliseconds, line);
    }
}

void LogDesyncf(const char* fmt, ...) {
    char line[2048] = {};
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(line, sizeof(line) - 1, fmt, ap);
    va_end(ap);

    SYSTEMTIME st{};
    GetLocalTime(&st);
    g_desyncCount.fetch_add(1);

    std::lock_guard<std::mutex> lk(g_logMutex);
    PushUiEntryLocked(3, st, line, true);

    if (g_cfg.enableFileLog) {
        if (!g_desyncFile && !g_baseDir.empty()) {
            std::string desyncPath = g_baseDir + "\\civ6_desync.log";
            g_desyncFile = fopen(desyncPath.c_str(), "a");
            if (g_desyncFile) {
                setvbuf(g_desyncFile, nullptr, _IONBF, 0);
                fprintf(g_desyncFile, "\n===== Civ6 NetFix Desync Capture %04u-%02u-%02u %02u:%02u:%02u =====\n",
                        st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond);
            }
        }
        if (g_desyncFile) {
            fprintf(g_desyncFile, "[%04u-%02u-%02u %02u:%02u:%02u.%03u] %s\n",
                    st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond, st.wMilliseconds, line);
        }
        if (g_logFile) {
            fprintf(g_logFile, "[%02u:%02u:%02u.%03u] %s\n",
                    st.wHour, st.wMinute, st.wSecond, st.wMilliseconds, line);
        }
    }
}

std::string GetUiStatusText(bool forLightBg) {
    std::lock_guard<std::mutex> lk(g_logMutex);
    char buf[640] = {};
    const char* cGreen = forLightBg ? "[color:15,120,40]"  : "[color:135,235,145]";
    const char* cWarn  = forLightBg ? "[color:175,90,0]"   : "[color:255,210,115]";
    const char* cMuted = forLightBg ? "[color:85,90,100]"  : "[color:200,200,200]";

    const char* exeStr = g_hostExeInfo.empty() ? "Civ6" : g_hostExeInfo.c_str();
    std::string starStr = g_cfg.forceStarTopology
        ? (std::string(cGreen) + "已开启[ENDCOLOR]")
        : (std::string(cWarn)  + "已关闭(P2P)[ENDCOLOR]");
    std::string sdrStr = g_sdrActive.load()
        ? (std::string(cGreen) + "已激活[ENDCOLOR]")
        : (g_cfg.enableSteamSdrUpgrade
            ? (std::string(cGreen) + "已开启(进房接入)[ENDCOLOR]")
            : (std::string(cMuted) + "已关闭(原版)[ENDCOLOR]"));
    const char* ipStr = g_primaryLanIp.empty() ? "自动检测" : g_primaryLanIp.c_str();

    snprintf(buf, sizeof(buf),
             "版本: %s | 星型: %s | SDR: %s[NEWLINE]LAN IP: %s | 跳过P2P: %u次 | Desync: %u次[NEWLINE]LAN超时: %d~%ds | 日志: %zu条",
             exeStr, starStr.c_str(), sdrStr.c_str(), ipStr, g_relayCount.load(), g_desyncCount.load(),
             g_cfg.relaxEnetTimeout ? g_cfg.enetTimeoutMinSeconds : 40,
             g_cfg.relaxEnetTimeout ? g_cfg.enetTimeoutMaxSeconds : 120,
             g_uiLogs.size());
    return std::string(buf);
}

std::string GetUiLogsText(int maxLines, bool desyncOnly, const char* sep, size_t maxBytesPerLine, bool forLightBg) {
    std::lock_guard<std::mutex> lk(g_logMutex);
    const auto& src = desyncOnly ? g_desyncLogs : g_uiLogs;
    if (src.empty()) {
        const char* cGreen = forLightBg ? "[color:15,120,40]" : "[color:135,235,145]";
        const char* cMuted = forLightBg ? "[color:85,90,100]" : "[color:200,200,200]";
        return desyncOnly
            ? (std::string(cGreen) + "暂无 Desync (不同步) 记录，引擎同步正常。[ENDCOLOR]")
            : (std::string(cMuted) + "暂无实时网络诊断日志。[ENDCOLOR]");
    }
    size_t count = static_cast<size_t>((std::max)(1, maxLines));
    size_t start = (src.size() > count) ? (src.size() - count) : 0;
    std::string out;
    out.reserve(2048);
    for (size_t i = start; i < src.size(); ++i) {
        if (!out.empty()) out += sep;
        out += FormatColoredUiLine(src[i], maxBytesPerLine, forLightBg);
    }
    return out;
}

std::string GetUiLastLineText() {
    std::lock_guard<std::mutex> lk(g_logMutex);
    if (g_uiLogs.empty()) return "";
    return FormatColoredUiLine(g_uiLogs.back());
}

std::string GetUiFeedSince(uint64_t afterSeq, int maxLines) {
    std::lock_guard<std::mutex> lk(g_logMutex);
    uint64_t latestSeq = g_uiLogs.empty() ? afterSeq : g_uiLogs.back().seq;
    if (afterSeq >= latestSeq || g_uiLogs.empty()) {
        return std::to_string(latestSeq) + "\n";
    }

    // Collect matching entries after afterSeq (keep up to the newest maxLines to avoid flooding chat)
    std::vector<const UiLogEntry*> items;
    for (const auto& e : g_uiLogs) {
        if (e.seq > afterSeq) items.push_back(&e);
    }
    size_t limit = static_cast<size_t>((std::max)(1, maxLines));
    size_t start = (items.size() > limit) ? (items.size() - limit) : 0;

    std::string out = std::to_string(latestSeq);
    for (size_t i = start; i < items.size(); ++i) {
        out += "\n";
        out += FormatColoredUiLine(*items[i]);
    }
    return out;
}

void ClearUiLogs() {
    std::lock_guard<std::mutex> lk(g_logMutex);
    g_uiLogs.clear();
    g_desyncLogs.clear();
}

void CloseLog() {
    std::lock_guard<std::mutex> lk(g_logMutex);
    if (g_logFile) {
        fclose(g_logFile);
        g_logFile = nullptr;
    }
    if (g_desyncFile) {
        fclose(g_desyncFile);
        g_desyncFile = nullptr;
    }
}
