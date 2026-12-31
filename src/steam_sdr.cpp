#include "steam_sdr.h"
#include "config.h"
#include "hook_utils.h"

#include <windows.h>
#include <cstdint>
#include <cstddef>
#include <cstring>
#include <mutex>
#include <vector>
#include <unordered_map>
#include <algorithm>

namespace SteamSdr {

// =========================================================================
// Steamworks Win64 ABI Structures (Verified against CivilizationVI.exe & SDK)
// =========================================================================

// CCallbackBase with explicit MSVC x64 overload vtable order:
//   slot[0]: Run(void* pvParam, bool bIOFailure, uint64_t hSteamAPICall)
//   slot[1]: Run(void* pvParam)
//   slot[2]: GetCallbackSizeBytes()
struct SteamCallbackBase {
    virtual void RunEx(void* pvParam, bool bIOFailure, uint64_t hSteamAPICall) = 0;
    virtual void Run(void* pvParam) = 0;
    virtual int  GetCallbackSizeBytes() = 0;

    uint8_t m_nCallbackFlags = 0;
    int     m_iCallback = 0;
};

#pragma pack(push, 8)
struct P2PSessionRequest_t {
    uint64_t m_steamIDRemote;
};
struct P2PSessionConnectFail_t {
    uint64_t m_steamIDRemote;
    uint8_t  m_eP2PSessionError;
};
static_assert(offsetof(P2PSessionConnectFail_t, m_eP2PSessionError) == 8, "P2PSessionConnectFail_t offset mismatch");
struct P2PSessionState_t {
    uint8_t  m_bConnectionActive;
    uint8_t  m_bConnecting;
    uint8_t  m_eP2PSessionError;
    uint8_t  m_bUsingRelay;
    int32_t  m_nBytesQueuedForSend;
    int32_t  m_nPacketsQueuedForSend;
    uint32_t m_nRemoteIP;
    uint16_t m_nRemotePort;
};
#pragma pack(pop)

#pragma pack(push, 1)
struct SteamNetworkingIdentity {
    int32_t m_eType;  // 16 = k_ESteamNetworkingIdentityType_SteamID
    int32_t m_cbSize; // 8 for SteamID
    union {
        uint64_t m_steamID64;
        uint8_t  m_genericBytes[128];
    };
};
#pragma pack(pop)
static_assert(sizeof(SteamNetworkingIdentity) == 136, "SteamNetworkingIdentity must be 136 bytes");

#pragma pack(push, 8)
struct SteamNetworkingMessage_t {
    void*    m_pData;
    int32_t  m_cbSize;
    uint32_t m_conn;
    SteamNetworkingIdentity m_identityPeer;
    int64_t  m_nConnUserData;
    int64_t  m_usecTimeReceived;
    int64_t  m_nMessageNumber;
    void (*m_pfnFreeData)(SteamNetworkingMessage_t* pMsg);
    void (*m_pfnRelease)(SteamNetworkingMessage_t* pMsg);
    int32_t  m_nChannel;
    int32_t  m_nFlags;
    int64_t  m_nUserData;

    void Release() {
        if (m_pfnRelease) m_pfnRelease(this);
    }
};
#pragma pack(pop)
static_assert(offsetof(SteamNetworkingMessage_t, m_pfnRelease) == 0xB8, "m_pfnRelease offset mismatch");

#pragma pack(push, 8)
struct SteamNetworkingMessagesSessionRequest_t {
    SteamNetworkingIdentity m_identityRemote;
};
struct SteamNetworkingMessagesSessionFailed_t {
    // First member of SteamNetConnectionInfo_t is SteamNetworkingIdentity m_identityRemote
    SteamNetworkingIdentity m_identityRemote;
    uint8_t m_rest[560];
};
#pragma pack(pop)
static_assert(sizeof(SteamNetworkingMessagesSessionFailed_t) == 696, "SteamNetConnectionInfo_t must be 696 bytes");

// SteamNetworkingMessages002 interface (all 6 slots verified against CAdapterSteamNetworkingMessages002 in steamclient64.dll)
struct ISteamNetworkingMessages {
    virtual int  SendMessageToUser(const SteamNetworkingIdentity& identityRemote, const void* pubData, uint32_t cubData, int nSendFlags, int nRemoteChannel) = 0;
    virtual int  ReceiveMessagesOnChannel(int nLocalChannel, SteamNetworkingMessage_t** ppOutMessages, int nMaxMessages) = 0;
    virtual bool AcceptSessionWithUser(const SteamNetworkingIdentity& identityRemote) = 0;
    virtual bool CloseSessionWithUser(const SteamNetworkingIdentity& identityRemote) = 0;
    virtual bool CloseChannelWithUser(const SteamNetworkingIdentity& identityRemote, int nLocalChannel) = 0;
    virtual int  GetSessionConnectionInfo(const SteamNetworkingIdentity& identityRemote, void* pConnectionInfo, void* pQuickStatus) = 0;
};

// Legacy SteamNetworking005 interface
struct ISteamNetworking005 {
    virtual bool     SendP2PPacket(uint64_t steamIDRemote, const void* pubData, uint32_t cubData, int eP2PSendType, int nChannel) = 0;
    virtual bool     IsP2PPacketAvailable(uint32_t* pcubMsgSize, int nChannel) = 0;
    virtual bool     ReadP2PPacket(void* pubDest, uint32_t cubDest, uint32_t* pcubMsgSize, uint64_t* psteamIDRemote, int nChannel) = 0;
    virtual bool     AcceptP2PSessionWithUser(uint64_t steamIDRemote) = 0;
    virtual bool     CloseP2PSessionWithUser(uint64_t steamIDRemote) = 0;
    virtual bool     CloseP2PChannelWithUser(uint64_t steamIDRemote, int nChannel) = 0;
    virtual bool     GetP2PSessionState(uint64_t steamIDRemote, P2PSessionState_t* pConnectionState) = 0;
    virtual bool     AllowP2PPacketRelay(bool bAllow) = 0;
    virtual uint32_t CreateListenSocket(int nVirtualP2PPort, uint32_t nIP, uint16_t nPort, bool bAllowUseOfPacketRelay) = 0;
    virtual uint32_t CreateP2PConnectionSocket(uint64_t steamIDTarget, int nVirtualPort, int nTimeoutSec, bool bAllowUseOfPacketRelay) = 0;
    virtual uint32_t CreateConnectionSocket(uint32_t nIP, uint16_t nPort, int nTimeoutSec) = 0;
    virtual bool     DestroySocket(uint32_t hSocket, bool bNotifyRemoteEnd) = 0;
    virtual bool     DestroyListenSocket(uint32_t hSocket, bool bNotifyRemoteEnd) = 0;
    virtual bool     SendDataOnSocket(uint32_t hSocket, void* pubData, uint32_t cubData, bool bReliable) = 0;
    virtual bool     IsDataAvailableOnSocket(uint32_t hSocket, uint32_t* pcubMsgSize) = 0;
    virtual bool     RetrieveDataFromSocket(uint32_t hSocket, void* pubDest, uint32_t cubDest, uint32_t* pcubMsgSize) = 0;
    virtual bool     IsDataAvailable(uint32_t hListenSocket, uint32_t* pcubMsgSize, uint32_t* phSocket) = 0;
    virtual bool     RetrieveData(uint32_t hListenSocket, void* pubDest, uint32_t cubDest, uint32_t* pcubMsgSize, uint32_t* phSocket) = 0;
    virtual bool     GetSocketInfo(uint32_t hSocket, uint64_t* pSteamIDRemote, int* peSocketStatus, uint32_t* punIPRemote, uint16_t* punPortRemote) = 0;
    virtual bool     GetListenSocketInfo(uint32_t hListenSocket, uint32_t* pnIP, uint16_t* pnPort) = 0;
    virtual int      GetSocketConnectionType(uint32_t hSocket) = 0;
    virtual int      GetMaxPacketSize(uint32_t hSocket) = 0;
};

static constexpr int k_iCbP2PSessionRequest     = 1202;
static constexpr int k_iCbP2PSessionConnectFail = 1203;
static constexpr int k_iCbSdrSessionRequest     = 1251;
static constexpr int k_iCbSdrSessionFailed      = 1252;

static constexpr int k_nSendUnreliable              = 0;
static constexpr int k_nSendNoNagle                 = 1;
static constexpr int k_nSendNoDelay                 = 4;
static constexpr int k_nSendReliable                = 8;
static constexpr int k_nSendAutoRestartBrokenSession = 32;

static constexpr int k_EResultOK                    = 1;
static constexpr int k_EResultLimitExceeded         = 25;

// Verified against steamclient64.dll (.data config table & CSteamNetworkingUtilsSteamClient::SetConfigValue @ slot 16)
static constexpr int32_t k_ESteamNetworkingConfig_Global             = 1;
static constexpr int32_t k_ESteamNetworkingConfig_Int32              = 1;
static constexpr int32_t k_ESteamNetworkingConfig_SendBufferSize     = 9;
static constexpr int32_t k_ESteamNetworkingConfig_SendRateMin        = 10;
static constexpr int32_t k_ESteamNetworkingConfig_SendRateMax        = 11;
static constexpr int32_t k_ESteamNetworkingConfig_RecvBufferSize     = 47;
static constexpr int32_t k_ESteamNetworkingConfig_RecvBufferMessages = 48;

static constexpr int32_t k_SdrSendBufferBytes   = 32 * 1024 * 1024; // 32 MB (default 512 KB overflows on Civ6 NetSnapshot!)
static constexpr int32_t k_SdrRecvBufferBytes   = 32 * 1024 * 1024; // 32 MB (default 1 MB)
static constexpr int32_t k_SdrRecvBufferMsgs    = 32768;            // 32768 msgs (default 1000)
static constexpr int32_t k_SdrSendRateMinBytes  = 512 * 1024;       // 512 KB/s (default 128 KB/s)
static constexpr int32_t k_SdrSendRateMaxBytes  = 16 * 1024 * 1024; // 16 MB/s (default 256 KB/s)

static void ConfigureSdrBuffersAndRates() {
    HMODULE hSteamApi = GetModuleHandleA("steam_api64.dll");
    if (!hSteamApi) {
        Logf("[SteamSDR] WARN: steam_api64.dll handle unavailable for buffer tuning");
        return;
    }
    using CreateInterfaceFn = void* (__cdecl*)(const char* pszVersion);
    auto createIf = reinterpret_cast<CreateInterfaceFn>(GetProcAddress(hSteamApi, "SteamInternal_CreateInterface"));
    if (!createIf) {
        Logf("[SteamSDR] WARN: SteamInternal_CreateInterface export not found");
        return;
    }
    void* utils = createIf("SteamNetworkingUtils004");
    if (!utils) {
        Logf("[SteamSDR] WARN: SteamNetworkingUtils004 unavailable (relying on retry fallback)");
        return;
    }
    auto** vtable = *reinterpret_cast<void***>(utils);
    if (!vtable || !vtable[16]) {
        Logf("[SteamSDR] WARN: SteamNetworkingUtils004 vtable[16] invalid");
        return;
    }

    // Verified slot[16] (+0x80) = ISteamNetworkingUtils004::SetConfigValue
    using SetConfigValueFn = bool (__fastcall*)(
        void* thisPtr, int32_t eValue, int32_t eScopeType, intptr_t scopeObj, int32_t eDataType, const void* pArg);
    auto setConfig = reinterpret_cast<SetConfigValueFn>(vtable[16]);

    auto setGlobalInt32 = [&](int32_t cfg, int32_t val) -> bool {
        return setConfig(utils, cfg, k_ESteamNetworkingConfig_Global, 0, k_ESteamNetworkingConfig_Int32, &val);
    };

    bool okSendBuf  = setGlobalInt32(k_ESteamNetworkingConfig_SendBufferSize,     k_SdrSendBufferBytes);
    bool okRecvBuf  = setGlobalInt32(k_ESteamNetworkingConfig_RecvBufferSize,     k_SdrRecvBufferBytes);
    bool okRecvMsgs = setGlobalInt32(k_ESteamNetworkingConfig_RecvBufferMessages, k_SdrRecvBufferMsgs);
    // Raise SendRateMax before SendRateMin so min never exceeds max
    bool okRateMax  = setGlobalInt32(k_ESteamNetworkingConfig_SendRateMax,        k_SdrSendRateMaxBytes);
    bool okRateMin  = setGlobalInt32(k_ESteamNetworkingConfig_SendRateMin,        k_SdrSendRateMinBytes);

    Logf("[SteamSDR] Configured buffers/rates: SendBuf=32MB(%d) RecvBuf=32MB(%d) RecvMsgs=32768(%d) Rate=512KB..16MB/s(%d/%d)",
         okSendBuf ? 1 : 0, okRecvBuf ? 1 : 0, okRecvMsgs ? 1 : 0, okRateMin ? 1 : 0, okRateMax ? 1 : 0);
}

static inline SteamNetworkingIdentity MakeSteamIdentity(uint64_t steamID64) {
    SteamNetworkingIdentity id{};
    id.m_eType = 16; // k_ESteamNetworkingIdentityType_SteamID
    id.m_cbSize = 8;
    id.m_steamID64 = steamID64;
    return id;
}

// =========================================================================
// Global State & Captured Steam API Function Pointers
// =========================================================================

using FindOrCreateUserIfFn  = void* (__cdecl*)(int32_t hSteamUser, const char* pszVersion);
using RegisterCallbackFn    = void  (__cdecl*)(SteamCallbackBase* pCallback, int iCallback);
using UnregisterCallbackFn  = void  (__cdecl*)(SteamCallbackBase* pCallback);
using RequestLobbyListFn    = uint64_t (__fastcall*)(void* thisPtr);

static FindOrCreateUserIfFn g_origFindUserIf     = nullptr;
static RegisterCallbackFn   g_origRegCallback    = nullptr;
static UnregisterCallbackFn g_origUnregCallback  = nullptr;
static RequestLobbyListFn   g_origRequestLobby   = nullptr;
static bool                 g_matchmakingPatched = false;

static std::mutex g_cbMutex;
static std::vector<SteamCallbackBase*> g_civP2PRequestCbs;
static std::vector<SteamCallbackBase*> g_civP2PFailCbs;

static ISteamNetworkingMessages* g_sdrMessages = nullptr;
static bool g_sdrCallbacksRegistered = false;

// =========================================================================
// SDR -> Legacy Callback Translators (1251 -> 1202, 1252 -> 1203)
// =========================================================================

struct SdrSessionRequestListener final : public SteamCallbackBase {
    void RunEx(void* pvParam, bool, uint64_t) override { Run(pvParam); }
    void Run(void* pvParam) override {
        if (!pvParam) return;
        auto* req = reinterpret_cast<SteamNetworkingMessagesSessionRequest_t*>(pvParam);
        uint64_t sid = req->m_identityRemote.m_steamID64;
        Logf("[SteamSDR] Incoming SDR session request from SteamID=%llu", static_cast<unsigned long long>(sid));

        std::vector<SteamCallbackBase*> targets;
        {
            std::lock_guard<std::mutex> lk(g_cbMutex);
            targets = g_civP2PRequestCbs;
        }
        if (!targets.empty()) {
            P2PSessionRequest_t legacy{ sid };
            for (auto* cb : targets) {
                cb->Run(&legacy);
            }
        } else if (g_sdrMessages) {
            // Fallback auto-accept if Civ6 has not yet registered its handler
            g_sdrMessages->AcceptSessionWithUser(req->m_identityRemote);
        }
    }
    int GetCallbackSizeBytes() override { return sizeof(SteamNetworkingMessagesSessionRequest_t); }
};

struct SdrSessionFailedListener final : public SteamCallbackBase {
    void RunEx(void* pvParam, bool, uint64_t) override { Run(pvParam); }
    void Run(void* pvParam) override {
        if (!pvParam) return;
        auto* fail = reinterpret_cast<SteamNetworkingMessagesSessionFailed_t*>(pvParam);
        uint64_t sid = fail->m_identityRemote.m_steamID64;
        Logf("[SteamSDR] SDR session failed for SteamID=%llu", static_cast<unsigned long long>(sid));

        std::vector<SteamCallbackBase*> targets;
        {
            std::lock_guard<std::mutex> lk(g_cbMutex);
            targets = g_civP2PFailCbs;
        }
        P2PSessionConnectFail_t legacy{ sid, 4 /* k_EP2PSessionErrorTimeout */ };
        for (auto* cb : targets) {
            cb->Run(&legacy);
        }
    }
    int GetCallbackSizeBytes() override { return sizeof(SteamNetworkingMessagesSessionFailed_t); }
};

static SdrSessionRequestListener g_sdrReqListener;
static SdrSessionFailedListener  g_sdrFailListener;

// =========================================================================
// SteamNetworking005 Proxy (Bridges to SteamNetworkingMessages002 SDR or
// passes through to legacy SteamNetworking005 with Heartbeat-Unblock)
// =========================================================================

class SteamNetworkingProxy final : public ISteamNetworking005 {
public:
    SteamNetworkingProxy(ISteamNetworking005* realLegacy, ISteamNetworkingMessages* sdrMsg)
        : m_real(realLegacy), m_sdr(sdrMsg) {}

    bool SendP2PPacket(uint64_t steamIDRemote, const void* pubData, uint32_t cubData, int eP2PSendType, int nChannel) override {
        if (m_sdr) {
            SteamNetworkingIdentity id = MakeSteamIdentity(steamIDRemote);
            int flags = k_nSendAutoRestartBrokenSession;

            if (g_cfg.unblockSteamHeartbeat && nChannel == 0 && cubData == 2 && eP2PSendType == 2) {
                // Civ 6 2-byte ping/keepalive (verified @ 0x862BC7): bypass reliable queue completely
                flags |= (k_nSendUnreliable | k_nSendNoNagle | k_nSendNoDelay);
            } else {
                switch (eP2PSendType) {
                    case 0: // k_EP2PSendUnreliable
                        flags |= k_nSendUnreliable;
                        break;
                    case 1: // k_EP2PSendUnreliableNoDelay
                        flags |= (k_nSendUnreliable | k_nSendNoNagle | k_nSendNoDelay);
                        break;
                    case 3: // k_EP2PSendReliableWithBuffering
                        flags |= k_nSendReliable;
                        break;
                    case 2: // k_EP2PSendReliable
                    default:
                        flags |= (k_nSendReliable | k_nSendNoNagle);
                        break;
                }
            }

            int res = m_sdr->SendMessageToUser(id, pubData, cubData, flags, nChannel);
            if (res == k_EResultLimitExceeded && (flags & k_nSendReliable)) {
                // Civ 6's FSteamTransportThread ignores SendP2PPacket()==false and frees the chunk queue.
                // Pace briefly on buffer-full so Valve SDR's background thread can drain instead of dropping chunks.
                static ULONGLONG s_lastRetryLogTick = 0;
                ULONGLONG startTick = GetTickCount64();
                int attempts = 0;
                while (res == k_EResultLimitExceeded && (GetTickCount64() - startTick) < 10000ULL) {
                    Sleep(attempts < 10 ? 2 : (attempts < 40 ? 5 : 10));
                    attempts++;
                    res = m_sdr->SendMessageToUser(id, pubData, cubData, flags, nChannel);
                }
                ULONGLONG now = GetTickCount64();
                if (now - s_lastRetryLogTick > 3000) {
                    s_lastRetryLogTick = now;
                    Logf("[SteamSDR] Backpressure retry on reliable packet (size=%u, attempts=%d, elapsed=%llums, EResult=%d)",
                         cubData, attempts, static_cast<unsigned long long>(now - startTick), res);
                }
            }
            if (res != k_EResultOK) {
                static ULONGLONG s_lastErrTick = 0;
                ULONGLONG now = GetTickCount64();
                if (now - s_lastErrTick > 3000) {
                    s_lastErrTick = now;
                    Logf("[SteamSDR] WARN: SendMessageToUser failed (EResult=%d, size=%u, ch=%d)", res, cubData, nChannel);
                }
            }
            return (res == k_EResultOK);
        }

        // Legacy fallback mode: still unblock 2-byte heartbeat packets on channel 0!
        int sendType = eP2PSendType;
        if (g_cfg.unblockSteamHeartbeat && nChannel == 0 && cubData == 2 && sendType == 2) {
            sendType = 1; // k_EP2PSendUnreliableNoDelay
        }
        return m_real->SendP2PPacket(steamIDRemote, pubData, cubData, sendType, nChannel);
    }

    bool IsP2PPacketAvailable(uint32_t* pcubMsgSize, int nChannel) override {
        if (m_sdr) {
            std::lock_guard<std::mutex> lk(m_peekMutex);
            auto it = m_peeked.find(nChannel);
            if (it == m_peeked.end() || it->second == nullptr) {
                SteamNetworkingMessage_t* msg = nullptr;
                int n = m_sdr->ReceiveMessagesOnChannel(nChannel, &msg, 1);
                if (n <= 0 || !msg) {
                    if (pcubMsgSize) *pcubMsgSize = 0;
                    return false;
                }
                m_peeked[nChannel] = msg;
            }
            if (pcubMsgSize) *pcubMsgSize = static_cast<uint32_t>(m_peeked[nChannel]->m_cbSize);
            return true;
        }
        return m_real->IsP2PPacketAvailable(pcubMsgSize, nChannel);
    }

    bool ReadP2PPacket(void* pubDest, uint32_t cubDest, uint32_t* pcubMsgSize, uint64_t* psteamIDRemote, int nChannel) override {
        if (m_sdr) {
            SteamNetworkingMessage_t* msg = nullptr;
            {
                std::lock_guard<std::mutex> lk(m_peekMutex);
                auto it = m_peeked.find(nChannel);
                if (it != m_peeked.end() && it->second != nullptr) {
                    msg = it->second;
                    it->second = nullptr;
                } else {
                    m_sdr->ReceiveMessagesOnChannel(nChannel, &msg, 1);
                }
            }
            if (!msg) {
                if (pcubMsgSize) *pcubMsgSize = 0;
                return false;
            }

            uint32_t msgLen = (msg->m_cbSize > 0) ? static_cast<uint32_t>(msg->m_cbSize) : 0;
            uint32_t copyLen = (std::min)(cubDest, msgLen);
            if (pubDest && msg->m_pData && copyLen > 0) {
                memcpy(pubDest, msg->m_pData, copyLen);
            }
            if (pcubMsgSize) *pcubMsgSize = copyLen;
            if (psteamIDRemote) *psteamIDRemote = msg->m_identityPeer.m_steamID64;

            msg->Release();
            return true;
        }
        return m_real->ReadP2PPacket(pubDest, cubDest, pcubMsgSize, psteamIDRemote, nChannel);
    }

    bool AcceptP2PSessionWithUser(uint64_t steamIDRemote) override {
        if (m_sdr) {
            SteamNetworkingIdentity id = MakeSteamIdentity(steamIDRemote);
            bool ok = m_sdr->AcceptSessionWithUser(id);
            Logf("[SteamSDR] AcceptSessionWithUser(%llu) -> %d", static_cast<unsigned long long>(steamIDRemote), ok ? 1 : 0);
            return ok;
        }
        return m_real->AcceptP2PSessionWithUser(steamIDRemote);
    }

    bool CloseP2PSessionWithUser(uint64_t steamIDRemote) override {
        if (m_sdr) {
            SteamNetworkingIdentity id = MakeSteamIdentity(steamIDRemote);
            return m_sdr->CloseSessionWithUser(id);
        }
        return m_real->CloseP2PSessionWithUser(steamIDRemote);
    }

    bool CloseP2PChannelWithUser(uint64_t steamIDRemote, int nChannel) override {
        if (m_sdr) {
            SteamNetworkingIdentity id = MakeSteamIdentity(steamIDRemote);
            return m_sdr->CloseChannelWithUser(id, nChannel);
        }
        return m_real->CloseP2PChannelWithUser(steamIDRemote, nChannel);
    }

    bool GetP2PSessionState(uint64_t steamIDRemote, P2PSessionState_t* pConnectionState) override {
        if (m_sdr) {
            if (!pConnectionState) return false;
            memset(pConnectionState, 0, sizeof(*pConnectionState));
            SteamNetworkingIdentity id = MakeSteamIdentity(steamIDRemote);
            int state = m_sdr->GetSessionConnectionInfo(id, nullptr, nullptr);
            // ESteamNetworkingConnectionState: 1=Connecting, 2=FindingRoute, 3=Connected, 4=ClosedByPeer, 5=ProblemLocal
            pConnectionState->m_bConnectionActive = (state == 3) ? 1 : 0;
            pConnectionState->m_bConnecting       = (state == 1 || state == 2) ? 1 : 0;
            pConnectionState->m_eP2PSessionError  = (state == 4 || state == 5) ? 4 : 0;
            pConnectionState->m_bUsingRelay       = (state == 3) ? 1 : 0;
            return (state >= 1 && state <= 3);
        }
        return m_real->GetP2PSessionState(steamIDRemote, pConnectionState);
    }

    bool AllowP2PPacketRelay(bool bAllow) override {
        return m_sdr ? true : m_real->AllowP2PPacketRelay(bAllow);
    }

    // Legacy socket methods (unused by Civ 6, forwarded directly)
    uint32_t CreateListenSocket(int a, uint32_t b, uint16_t c, bool d) override { return m_real->CreateListenSocket(a, b, c, d); }
    uint32_t CreateP2PConnectionSocket(uint64_t a, int b, int c, bool d) override { return m_real->CreateP2PConnectionSocket(a, b, c, d); }
    uint32_t CreateConnectionSocket(uint32_t a, uint16_t b, int c) override { return m_real->CreateConnectionSocket(a, b, c); }
    bool     DestroySocket(uint32_t a, bool b) override { return m_real->DestroySocket(a, b); }
    bool     DestroyListenSocket(uint32_t a, bool b) override { return m_real->DestroyListenSocket(a, b); }
    bool     SendDataOnSocket(uint32_t a, void* b, uint32_t c, bool d) override { return m_real->SendDataOnSocket(a, b, c, d); }
    bool     IsDataAvailableOnSocket(uint32_t a, uint32_t* b) override { return m_real->IsDataAvailableOnSocket(a, b); }
    bool     RetrieveDataFromSocket(uint32_t a, void* b, uint32_t c, uint32_t* d) override { return m_real->RetrieveDataFromSocket(a, b, c, d); }
    bool     IsDataAvailable(uint32_t a, uint32_t* b, uint32_t* c) override { return m_real->IsDataAvailable(a, b, c); }
    bool     RetrieveData(uint32_t a, void* b, uint32_t c, uint32_t* d, uint32_t* e) override { return m_real->RetrieveData(a, b, c, d, e); }
    bool     GetSocketInfo(uint32_t a, uint64_t* b, int* c, uint32_t* d, uint16_t* e) override { return m_real->GetSocketInfo(a, b, c, d, e); }
    bool     GetListenSocketInfo(uint32_t a, uint32_t* b, uint16_t* c) override { return m_real->GetListenSocketInfo(a, b, c); }
    int      GetSocketConnectionType(uint32_t a) override { return m_real->GetSocketConnectionType(a); }
    int      GetMaxPacketSize(uint32_t a) override { return m_real->GetMaxPacketSize(a); }

private:
    ISteamNetworking005*      m_real;
    ISteamNetworkingMessages* m_sdr;
    std::mutex                m_peekMutex;
    std::unordered_map<int, SteamNetworkingMessage_t*> m_peeked;
};

static SteamNetworkingProxy* g_netProxy = nullptr;
static std::mutex g_proxyInitMutex;

// =========================================================================
// SteamMatchMaking009 RequestLobbyList Vtable Hook (50 -> 500 lobbies)
// =========================================================================

static uint64_t __fastcall Hooked_RequestLobbyList(void* thisPtr) {
    if (thisPtr && g_cfg.liftSteamLobbyLimit) {
        // ISteamMatchmaking slot 10 (+0x50) = AddRequestLobbyListResultCountFilter(int cMaxResults)
        using SetCountFilterFn = void (__fastcall*)(void*, int);
        auto** vtable = *reinterpret_cast<void***>(thisPtr);
        auto setCountFilter = reinterpret_cast<SetCountFilterFn>(vtable[10]);
        setCountFilter(thisPtr, g_cfg.steamMaxLobbies);
        Logf("[SteamLobby] Applied AddRequestLobbyListResultCountFilter(%d)", g_cfg.steamMaxLobbies);
    }
    return g_origRequestLobby(thisPtr);
}

static void PatchSteamMatchmakingVtable(void* matchmakingObj) {
    if (!matchmakingObj || g_matchmakingPatched) return;
    auto** vtable = *reinterpret_cast<void***>(matchmakingObj);
    if (!vtable || !vtable[4]) return;

    DWORD oldProt = 0;
    if (VirtualProtect(&vtable[4], sizeof(void*), PAGE_READWRITE, &oldProt)) {
        g_origRequestLobby = reinterpret_cast<RequestLobbyListFn>(vtable[4]);
        vtable[4] = reinterpret_cast<void*>(&Hooked_RequestLobbyList);
        VirtualProtect(&vtable[4], sizeof(void*), oldProt, &oldProt);
        g_matchmakingPatched = true;
        Logf("[SteamLobby] Hooked ISteamMatchmaking::RequestLobbyList (slot 4) OK");
    }
}

// =========================================================================
// Steam API IAT Hooks
// =========================================================================

static void* __cdecl Hooked_FindOrCreateUserInterface(int32_t hSteamUser, const char* pszVersion) {
    void* realObj = g_origFindUserIf(hSteamUser, pszVersion);
    if (!realObj || !pszVersion) return realObj;

    if (strcmp(pszVersion, "SteamMatchMaking009") == 0) {
        std::lock_guard<std::mutex> lk(g_proxyInitMutex);
        if (g_cfg.liftSteamLobbyLimit) {
            PatchSteamMatchmakingVtable(realObj);
        }
        return realObj;
    }

    if (strcmp(pszVersion, "SteamNetworking005") == 0 &&
        (g_cfg.enableSteamSdrUpgrade || g_cfg.unblockSteamHeartbeat)) {
        std::lock_guard<std::mutex> lk(g_proxyInitMutex);
        if (!g_netProxy) {
            ISteamNetworkingMessages* sdrMsg = nullptr;
            if (g_cfg.enableSteamSdrUpgrade) {
                sdrMsg = static_cast<ISteamNetworkingMessages*>(
                    g_origFindUserIf(hSteamUser, "SteamNetworkingMessages002"));
                if (sdrMsg) {
                    g_sdrMessages = sdrMsg;
                    ConfigureSdrBuffersAndRates();
                    if (!g_sdrCallbacksRegistered && g_origRegCallback) {
                        g_origRegCallback(&g_sdrReqListener, k_iCbSdrSessionRequest);
                        g_origRegCallback(&g_sdrFailListener, k_iCbSdrSessionFailed);
                        g_sdrCallbacksRegistered = true;
                    }
                    SetTelemetrySdrActive(true);
                    Logf("[SteamSDR] Bridged SteamNetworking005 -> SteamNetworkingMessages002 (Valve SDR ACTIVE)");
                } else {
                    Logf("[SteamSDR] SteamNetworkingMessages002 unavailable, falling back to legacy SteamNetworking005");
                }
            } else {
                Logf("[SteamSDR] SDR disabled by config; wrapping legacy SteamNetworking005 for heartbeat unblock");
            }
            g_netProxy = new SteamNetworkingProxy(static_cast<ISteamNetworking005*>(realObj), sdrMsg);
            SetTelemetrySdrProxyCreated(true);
        }
        return g_netProxy;
    }

    return realObj;
}

static void __cdecl Hooked_RegisterCallback(SteamCallbackBase* pCallback, int iCallback) {
    if (pCallback && (pCallback->m_nCallbackFlags & 0x02) == 0) {
        std::lock_guard<std::mutex> lk(g_cbMutex);
        if (iCallback == k_iCbP2PSessionRequest) {
            if (std::find(g_civP2PRequestCbs.begin(), g_civP2PRequestCbs.end(), pCallback) == g_civP2PRequestCbs.end())
                g_civP2PRequestCbs.push_back(pCallback);
        } else if (iCallback == k_iCbP2PSessionConnectFail) {
            if (std::find(g_civP2PFailCbs.begin(), g_civP2PFailCbs.end(), pCallback) == g_civP2PFailCbs.end())
                g_civP2PFailCbs.push_back(pCallback);
        }
    }
    g_origRegCallback(pCallback, iCallback);
}

static void __cdecl Hooked_UnregisterCallback(SteamCallbackBase* pCallback) {
    if (pCallback) {
        std::lock_guard<std::mutex> lk(g_cbMutex);
        g_civP2PRequestCbs.erase(std::remove(g_civP2PRequestCbs.begin(), g_civP2PRequestCbs.end(), pCallback), g_civP2PRequestCbs.end());
        g_civP2PFailCbs.erase(std::remove(g_civP2PFailCbs.begin(), g_civP2PFailCbs.end(), pCallback), g_civP2PFailCbs.end());
    }
    g_origUnregCallback(pCallback);
}

void Install() {
    if (g_cfg.enableSteamSdrUpgrade || g_cfg.unblockSteamHeartbeat || g_cfg.liftSteamLobbyLimit) {
        bool ok1 = HookUtils::HookIAT(nullptr, "steam_api64.dll", "SteamInternal_FindOrCreateUserInterface", 0,
                                      reinterpret_cast<void*>(&Hooked_FindOrCreateUserInterface),
                                      reinterpret_cast<void**>(&g_origFindUserIf));
        bool ok2 = HookUtils::HookIAT(nullptr, "steam_api64.dll", "SteamAPI_RegisterCallback", 0,
                                      reinterpret_cast<void*>(&Hooked_RegisterCallback),
                                      reinterpret_cast<void**>(&g_origRegCallback));
        bool ok3 = HookUtils::HookIAT(nullptr, "steam_api64.dll", "SteamAPI_UnregisterCallback", 0,
                                      reinterpret_cast<void*>(&Hooked_UnregisterCallback),
                                      reinterpret_cast<void**>(&g_origUnregCallback));
        Logf("[SteamSDR] IAT hooks: FindUserIf=%d, RegCb=%d, UnregCb=%d", ok1 ? 1 : 0, ok2 ? 1 : 0, ok3 ? 1 : 0);
    }
}

} // namespace SteamSdr
