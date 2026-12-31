# Civ6 NetFix (`bink2w64.dll` 代理补丁 + 联机前端与局内实时诊断 UI Mod)

针对《文明 6》（Steam Windows 64 位，同时兼容 **DX11** 与 **DX12**，`1.0.12.74` 实测特征码唯一匹配）的轻量外挂式联机优化补丁，**不修改原版 `.exe` 文件**，删掉即可完全还原。

## 核心改造一览

### 一、传输层改造 (`bink2w64.dll`，原版自动备份为 `bink2w64_orig.dll` 并零开销转发全部 83 个导出)
1. **局域网连接优化（多网卡定向广播 + 防风暴 + 虚拟网卡过滤 + 直连 IP）**
   - 拦截 `FLANLobby` 发往 `255.255.255.255:62900~62999` 的 4 字节探测包，遍历本机所有活跃 IPv4 网卡向每个子网发送定向广播，并默认限流扫描 `62900~62909`（10 个端口）避免触发路由器广播风暴抑制；
   - **虚拟网卡 / Fake-IP 过滤**：Hook `WS2_32!gethostbyname`，自动过滤或降权 TUN Fake-IP (`198.18.0.0/15`)、APIPA (`169.254.0.0/16`)、WSL2 / Hyper-V / VMware / VirtualBox 等虚拟网卡，优先宣告真实物理网卡或联机虚拟局域网（ZeroTier / Radmin / Tailscale / WireGuard），并支持 `PreferredLanIP=` 手动指定；
   - 支持 `civ6_netfix.ini` 常驻 `DirectConnectIPs` 与 UI 动态输入直连 IP（含跨网段、虚拟局域网、公网 IP 端口映射）。
2. **强制星型中心架构 + 修复原版两处中继引擎 Bug**
   - Hook 局域网与 Steam 两种模式下的 `FPendingConnQueue` 非房主建连函数，跳过非房主间 P2P 打洞，立刻触发原生房主中转（`FNetRelayMgr`）；
   - **修复原版 FireWire 引擎 `BroadcastMessage` + `FNetRelayMgr` 共享缓冲区包头污染 Bug**：原版在按 `playerID = 0..63` 循环广播共享序列化缓冲区时，前序中继玩家改写包头 `m_iRelayedDestPlayerID` 后，后续直连玩家（尤其是读档换房主/房主迁移后 `HostID > 0` 的房主）未重置回 `-1`，导致房主把发给自己的 `NetRegister` 误转发给其他玩家、新人永久卡在“加入中”。补丁已常驻挂钩 `FNetRelayMgr::ResolveBroadcastTarget` 自动重置直连包头；
   - **修复原版 `NetIntroduction` / `NetIntroductionSteam` 中继路径未出队 Bug**：挂钩 `.rdata` 唯一 vtable 槽，当已走中继的队友仍滞留在 `FPendingConnQueue` 队头时精准校验 `playerID` 并安全出队，防止 4+ 人混合中继局卡在“正在检索创建人信息”；
   - **支持在游戏大厅“NetFix 设置”弹窗及聊天框（`/star on|off`）实时热切换星型模式**（立即生效并写入 `civ6_netfix.ini`）。
3. **Steam Networking 升级与调优**
   - 桥接废弃的 `SteamNetworking005` → 现代 Valve SDR（`SteamNetworkingMessages002` 自动接入 SDR 全球中继骨干网）；
   - **SDR 大包缓冲与背压防丢片**：接入 SDR 时通过 `ISteamNetworkingUtils004::SetConfigValue` 将默认 512 KB `SendBufferSize` / 1 MB `RecvBufferSize` 提升至 **`32 MB`**、`RecvBufferMessages` 从 1000 提升至 **`32768`**、`SendRateMax` 从 256 KB/s 提升至 **`16 MB/s`**，并在可靠包遇 `k_EResultLimitExceeded` 时退避重试，彻底解决联机读档与中后期重同步发送大体积 `NetSnapshot`（>512 KB）时因文明 6 忽略发包返回值而静默丢片、全员卡死加载的问题；
   - 2 字节心跳/Ping 保活包改用 `UnreliableNoDelay` 无阻塞发送；
   - 解锁 Steam 互联网大厅默认 50 房截断至 `500` 房。

### 二、会话层与诊断增强 (`session_diag.cpp` + `ui_bridge.cpp`)
4. **Desync（不同步）根因捕获 + 实时直写游戏内 UI（默认不写盘）**
   - 挂钩 FireWire 引擎核心日志入口 `DefaultLogSink`（即使未开启原版全量日志也生效），所有网络事件与 Desync（`AutoArchive out of sync`、`Requesting full snapshot`、`Resync`、`Host Migration`、超时断连等）写入内存环形缓冲区，通过挂钩 `Lua_UI_GetNetworkVersion`（`UI.GetNetworkVersion`）双向桥接直接推送到游戏内 UI；
   - 默认 `EnableFileLog=0`（不往游戏目录写 `.log` 文件）；若需落盘排查，可在 `civ6_netfix.ini` 改为 `EnableFileLog=1`。
5. **修复局域网 ENet 超时开关失效 Bug**
   - 原版 `enet_protocol_check_timeouts` 读取了一处位于 `.bss` 永为 `0` 的未初始化全局标志位，导致局域网队友异常掉线/崩溃后永不超时清理、拖死整局。补丁将失效跳转（`74 51`）改为 2 字节 NOP（`66 90`），让原版 `40s / 120s` 死连接超时清理恢复正常工作。
6. **禁止 Windows 后台降频与休眠（防房主切后台全房掉线）**
   - 调用 `SetThreadExecutionState(ES_CONTINUOUS | ES_SYSTEM_REQUIRED)` 并通过 `SetProcessInformation(ProcessPowerThrottling)` 显式关闭 Windows 11 EcoQoS 效率模式限速。

### 三、前端大厅与局内实时诊断 UI (`mod\Civ6NetFix_UI`)
7. **大厅列表防抖合批**：修复原版 `Lobby.lua` 中 `-- NETTODO` 留下的每来 1 个房间就全量重排重绘的 O(N²) 卡顿（150ms 防抖合批）。
8. **直连 IP 自动进房 + 大厅实时控制台与日志面板**：
   - 局域网大厅右上角点击 **“直连 IP / 设置”**，支持 **“探测并刷新”** 与 **“直连并自动进房”**；
   - Steam 互联网大厅右上角点击 **“NetFix 设置”**（或在任意大厅右键 **“刷新”** 按钮），实时展示星型拓扑、Steam SDR、本机 LAN IP、跳过 P2P 次数与 Desync 计数，并可弹窗直接查看**实时网络日志**与 **Desync 记录**。
9. **进房细粒度报错 + 实时诊断流**：进房界面每秒刷新耗时与最新底层日志行；一旦进房失败或超时，错误弹窗自动内嵌最近诊断记录，无需翻找日志文件。
10. **准备房间 & 对局聊天框实时推送 + 本地指令**：`StagingRoom.lua` 与局内 `ChatPanel.lua` 自动本地推送 `【NetFix】` 诊断与 Desync 告警（仅自己可见），聊天框输入 `/netfix`、`/log`、`/desync`、`/star on`、`/star off`、`/clearlog` 即可实时查看或切换；并修复原版 Mod 下载期间 `StagingRoom.lua:1924` 与折叠聊天下拉框 `ChatPanel.lua:934` 两处空值报错。
11. **准备房间 & 局内连接状态优化**：优化 `NetConnectionIconLogic.lua`，正确区分星型中继（无直连测速显示正常绿灯 + `经房主中继` 提示）与刚进房暂未测得延迟的黄灯提示，避免误报连接异常。

---

## 安装与卸载

- **自动安装**：双击 `Install_Civ6NetFix.bat`（自动将原版 `bink2w64.dll` 备份为 `bink2w64_orig.dll`，安装代理 `bink2w64.dll` 与 `civ6_netfix.ini`，并将 UI Mod 复制到 `Mods\Civ6NetFix_UI\`）。
- **启用 UI Mod**：启动游戏后，在 **主菜单 → 额外内容 → 模组** 勾选启用 **Civ6 NetFix - 联机前端与局内实时诊断 UI**（`AffectsSavedGames=0`，纯客户端生效，不影响联机 Mod 校验）。
- **卸载**：双击 `Uninstall_Civ6NetFix.bat` 自动还原 `bink2w64_orig.dll → bink2w64.dll` 并移除 Mod，100% 恢复原版。

## 联机兼容性说明

| 配置项 | 仅自己装能否与原版玩家联机？ | 说明 |
| :--- | :---: | :--- |
| `EnableMultiNicBroadcast` / `EnableDirectIP` / `FilterVirtualNicIP` | ✅ 兼容 | 仅优化本机局域网发现与 IP 宣告 |
| `ForceStarTopology=1` | ✅ 兼容原版房主 | 自己跳过非房主 P2P；**全员都装**可彻底消灭全网 Mesh |
| `UnblockHeartbeat` / `LiftLobbyLimit` / `EnableDesyncCapture` / `PreventBackgroundThrottle` | ✅ 兼容 | 本机单边优化与诊断，零协议破坏 |
| `FixEnetTimeoutSwitch` | ✅ 兼容 | 仅修复本机局域网 ENet 死连接永不超时清理的原版 Bug |
| **`EnableSteamSDR=1`** | ❌ **需全员同开/同关** | 新旧 Steam 传输协议不互通！与未打补丁的原版玩家打 Steam 互联网局时，请在“NetFix 联机设置”或 INI 中关闭 `EnableSteamSDR` 并重启游戏 |

## 致谢与参考

- 感谢 [xaxys/injciv6](https://github.com/xaxys/injciv6)（`v0.4.0`）：原版文明 6 引擎中 `enet_protocol_check_timeouts` 超时开关失效与 `NetIntroduction::Execute` 中继路径出队遗漏这两处底层 Bug 的发现与定位均参考自该项目。
