---------------------------------------------------------------- 
-- Globals (Civ6 NetFix Enhanced JoiningRoom)
----------------------------------------------------------------  
local PADDING:number = 60;
local MIN_SIZE_X:number = 250;
local MIN_SIZE_Y:number = 200;
local g_waitingForJoinGameComplete : boolean = true;
local g_waitingForContentConfigure : boolean = true;

-- Civ6 NetFix: Live elapsed timer & stage tracking
local g_joinElapsed : number = 0;
local g_lastShownSec : number = -1;
local g_joinStageText : string = "";
local g_joinStageKey : string = "";
local g_lastNetFixLine : string = "";

local function NetFixQuery(cmd : string)
	if (UI == nil or UI.GetNetworkVersion == nil) then return nil; end
	local ok, res = pcall(UI.GetNetworkVersion, "@NETFIX:" .. cmd);
	if (not ok or res == nil) then return nil; end
	return res;
end

local function IsNetFixBridgeReady()
	return (NetFixQuery("PING") == "OK");
end

local function GetRecentLogsBlock()
	if (not IsNetFixBridgeReady()) then return ""; end
	local logs = NetFixQuery("LOGS_SHORT");
	if (logs == nil or logs == "") then return ""; end
	return "[NEWLINE][NEWLINE]--- 最近实时网络诊断 ---[NEWLINE]" .. logs;
end

local downloadPendingStr = Locale.Lookup("LOC_MODS_SUBSCRIPTION_DOWNLOAD_PENDING");

-------------------------------------------------
-- Civ6 NetFix: Stage text + elapsed timer helper
-------------------------------------------------
local function StopJoinTimer()
	ContextPtr:ClearUpdate();
	g_joinElapsed = 0;
	g_lastShownSec = -1;
end

local function RenderJoinLabel()
	local sec = math.floor(g_joinElapsed);
	local text = g_joinStageText .. " (" .. tostring(sec) .. "s)";
	if (g_lastNetFixLine ~= nil and g_lastNetFixLine ~= "") then
		text = text .. "[NEWLINE]" .. g_lastNetFixLine;
	end
	if (sec >= 15) then
		if (g_joinStageKey == "CONNECTING_PEERS") then
			text = text .. "[NEWLINE][color:255,210,120]提示：卡在“正在连接其他玩家”通常是队友间 P2P 握手慢，推荐在 NetFix 控制台开启【强制星型拓扑】。[ENDCOLOR]";
		elseif (g_joinStageKey == "JOINING_HOST" or g_joinStageKey == "JOINING_ROOM") then
			text = text .. "[NEWLINE][color:255,210,120]提示：连接房主较慢，请检查双方 EnableSteamSDR 配置是否一致，或局域网防火墙是否放行。[ENDCOLOR]";
		elseif (g_joinStageKey == "CONFIGURING_CONTENT") then
			text = text .. "[NEWLINE][color:255,210,120]提示：正在校验/加载房主的 Mod 与 DLC 配置，大 Mod 包可能需要 30~60 秒。[ENDCOLOR]";
		end
	end
	Controls.JoiningLabel:SetText(text);
end

local function SetJoinStage(stageKey : string, displayText : string)
	g_joinStageKey = stageKey;
	g_joinStageText = displayText;
	g_lastShownSec = math.floor(g_joinElapsed);
	if (IsNetFixBridgeReady()) then
		g_lastNetFixLine = NetFixQuery("LAST") or "";
	end
	RenderJoinLabel();
end

local function OnJoiningUpdate(fDeltaTime : number)
	if (ContextPtr:IsHidden()) then
		StopJoinTimer();
		return;
	end
	g_joinElapsed = g_joinElapsed + fDeltaTime;
	local sec = math.floor(g_joinElapsed);
	if (sec ~= g_lastShownSec) then
		g_lastShownSec = sec;
		if (IsNetFixBridgeReady()) then
			g_lastNetFixLine = NetFixQuery("LAST") or "";
		end
		RenderJoinLabel();
	end
end

----------------------------------------------------------------        
-- Input Handler
----------------------------------------------------------------        
function OnInputHandler( uiMsg, wParam, lParam )
	if uiMsg == KeyEvents.KeyUp then
		if wParam == Keys.VK_ESCAPE then
			HandleExitRequest();
		end
	end
	return true;
end

-------------------------------------------------
-- Leave the game we're trying to join.
-------------------------------------------------
function HandleExitRequest()
	print("JoiningRoom::HandleExitRequest() leaving the network session.");
	StopJoinTimer();
	Network.LeaveGame();
	UIManager:DequeuePopup( ContextPtr );
end


-------------------------------------------------
-- Trigger transition to the staging room.
-------------------------------------------------
function DoTransitionToStagingRoom()
	StopJoinTimer();
	-- Staging room must be notified before this is dequeued
	-- or the screen below will be shown (for a frame) and
	-- that lobby screen will attempt to disconnect.
	LuaEvents.JoiningRoom_ShowStagingRoom();	
	UIManager:DequeuePopup( ContextPtr );	
end


-------------------------------------------------
-- Event Handler: MultiplayerJoinRoomComplete
-------------------------------------------------
function OnJoinRoomComplete()
	if (not ContextPtr:IsHidden()) then
		if(not Network.IsNetSessionHost()) then
			SetJoinStage("JOINING_HOST", Locale.ToUpper(Locale.Lookup("LOC_MULTIPLAYER_JOINING_HOST")));
		end
	end
end

-------------------------------------------------
-- Event Handler: MultiplayerJoinRoomFailed
-------------------------------------------------
function OnJoinRoomFailed( iExtendedError)
	if (not ContextPtr:IsHidden()) then
		if(Network.IsMatchMaking()) then
			print("Ignoring JoinRoomFailed because we are matchmaking.");
		else
			if iExtendedError == JoinGameErrorType.JOINGAME_ROOM_FULL then
				LuaEvents.MultiplayerPopup( "LOC_MP_ROOM_FULL", "LOC_MP_ROOM_FULL_TITLE" );
			elseif iExtendedError == JoinGameErrorType.JOINGAME_GAME_STARTED then
				LuaEvents.MultiplayerPopup( "LOC_MP_ROOM_GAME_STARTED", "LOC_MP_ROOM_GAME_STARTED_TITLE" );
			elseif iExtendedError == JoinGameErrorType.JOINGAME_TOO_MANY_MATCHES then
				LuaEvents.MultiplayerPopup( "LOC_MP_ROOM_TOO_MANY_MATCHES", "LOC_MP_ROOM_TOO_MANY_MATCHES_TITLE" );
			else
				local errMsg = "加入房间失败（阶段：" .. g_joinStageText .. "，耗时 " .. tostring(math.floor(g_joinElapsed)) .. "s，错误码：" .. tostring(iExtendedError) .. "）。[NEWLINE]排查：1. 双方 EnableSteamSDR 配置需一致；2. 局域网直连确认放行 UDP 62900-62909。" .. GetRecentLogsBlock();
				LuaEvents.MultiplayerPopup( errMsg, "加入房间失败 (Civ6 NetFix 诊断)" );
			end
			print("JoiningRoom::OnJoinRoomFailed() leaving the network session. code=" .. tostring(iExtendedError));
			StopJoinTimer();
			Network.LeaveGame();
			UIManager:DequeuePopup( ContextPtr );
		end
	end
end

-------------------------------------------------
-- Event Handler: MultiplayerJoinGameComplete
-------------------------------------------------
function OnJoinGameComplete()
	print("OnJoinGameComplete()");
	if (not ContextPtr:IsHidden()) then
		g_waitingForJoinGameComplete = false;
		CheckTransitionToStagingRoom();

		if (not ContextPtr:IsHidden()) then
			SetJoinStage("CONFIGURING_CONTENT", Locale.ToUpper(Locale.Lookup("LOC_MULTIPLAYER_CONFIGURING_CONTENT")));
		end
	end
end

-- Transition to staging room if the conditions are right.
function CheckTransitionToStagingRoom()
	print("CheckTransitionToStagingRoom()");

	if(g_waitingForJoinGameComplete) then
		return;
	end

	if(not Network.IsNetSessionHost() and g_waitingForContentConfigure) then
		return;
	end

	DoTransitionToStagingRoom();
end

function OnMultiplayerMatchmakingFailed()
	if (not ContextPtr:IsHidden()) then
		LuaEvents.MultiplayerPopup( "匹配失败（耗时 " .. tostring(math.floor(g_joinElapsed)) .. "s）。请检查网络连接或重试。", "匹配失败" );
		print("JoiningRoom::OnMultiplayerMatchmakingFailed() leaving the network session.");
		StopJoinTimer();
		Network.LeaveGame();
		UIManager:DequeuePopup( ContextPtr );
	end
end

-------------------------------------------------
-- Event Handler: FinishedGameplayContentConfigure
-------------------------------------------------
function OnFinishedGameplayContentConfigure( kEvent )
	print("OnFinishedGameplayContentConfigure() g_waitingForContentConfigure=" .. tostring(g_waitingForContentConfigure));
	if (not ContextPtr:IsHidden() 
		and kEvent.Success == true) then
		g_waitingForContentConfigure = false;
		CheckTransitionToStagingRoom();
	end 
end

-------------------------------------------------
-- Event Handler: MultiplayerGameAbandoned (Granular KickReason diagnostics)
-------------------------------------------------
function OnMultiplayerGameAbandoned(eReason)
	if (not ContextPtr:IsHidden()) then
		if(Network.IsMatchMaking()) then
			print("Ignoring MultiplayerGameAbandoned because we are matchmaking.");
		else
			local elapsedStr = tostring(math.floor(g_joinElapsed)) .. "s";
			if (eReason == KickReason.KICK_HOST) then
				LuaEvents.MultiplayerPopup( "LOC_GAME_ABANDONED_KICKED", "LOC_GAME_ABANDONED_KICKED_TITLE" );
			elseif (eReason == KickReason.KICK_NO_HOST) then
				LuaEvents.MultiplayerPopup( "与房主失去连接或房主拒绝了连接（阶段：" .. g_joinStageText .. "，耗时 " .. elapsedStr .. "）。[NEWLINE]排查：确认双方 EnableSteamSDR 设置一致、房主未关闭房间或切后台卡死。" .. GetRecentLogsBlock(), "连接房主失败 (KICK_NO_HOST)" );
			elseif (eReason == KickReason.KICK_NO_ROOM) then
				LuaEvents.MultiplayerPopup( "LOC_GAME_ABANDONED_ROOM_FULL", "LOC_GAME_ABANDONED_ROOM_FULL_TITLE" );
			elseif (eReason == KickReason.KICK_VERSION_MISMATCH) then
				LuaEvents.MultiplayerPopup( "游戏版本或网络协议版本与房主不一致（KICK_VERSION_MISMATCH）。[NEWLINE]请确认全员均为同一 Steam 版本且已启用相同的规则集/DLC。", "版本不匹配" );
			elseif (eReason == KickReason.KICK_MOD_ERROR) then
				local modErr = (Modding and Modding.GetLastModErrorString and Modding.GetLastModErrorString()) or "";
				local msg = "Mod 加载或版本校验失败（KICK_MOD_ERROR）。请检查双方 Mod 版本是否一致，或清理缓存后重试。";
				if (modErr ~= nil and modErr ~= "") then
					msg = msg .. "[NEWLINE][NEWLINE]引擎详情：" .. tostring(modErr);
				end
				LuaEvents.MultiplayerPopup( msg, "Mod 校验失败" );
			elseif (eReason == KickReason.KICK_MOD_MISSING) then
				local modMissingErrorStr = Modding.GetLastModErrorString();
				LuaEvents.MultiplayerPopup( modMissingErrorStr, "LOC_GAME_ABANDONED_MOD_MISSING_TITLE" );
			elseif (eReason == KickReason.KICK_MATCH_DELETED) then
				LuaEvents.MultiplayerPopup( "LOC_GAME_ABANDONED_MATCH_DELETED", "LOC_GAME_ABANDONED_MATCH_DELETED_TITLE" );
			elseif (KickReason.KICK_TIMEOUT ~= nil and eReason == KickReason.KICK_TIMEOUT) then
				LuaEvents.MultiplayerPopup( "连接超时被移出（KICK_TIMEOUT，阶段：" .. g_joinStageText .. "，耗时 " .. elapsedStr .. "）。[NEWLINE]建议开启【强制星型拓扑】跳过队友间 NAT 打洞。" .. GetRecentLogsBlock(), "连接超时 (KICK_TIMEOUT)" );
			elseif (KickReason.KICK_UNRECOGNIZED ~= nil and eReason == KickReason.KICK_UNRECOGNIZED) then
				LuaEvents.MultiplayerPopup( "房主未能识别你的会话凭据（KICK_UNRECOGNIZED，耗时 " .. elapsedStr .. "），请直接重试加入。" .. GetRecentLogsBlock(), "会话未识别 (KICK_UNRECOGNIZED)" );
			elseif (KickReason.KICK_UNAUTHORIZED ~= nil and eReason == KickReason.KICK_UNAUTHORIZED) then
				LuaEvents.MultiplayerPopup( "未通过房间权限或私有房间校验（KICK_UNAUTHORIZED）。请确认房间未设为仅好友或需要密码/邀请。", "权限校验失败 (KICK_UNAUTHORIZED)" );
			else
				LuaEvents.MultiplayerPopup( "加入游戏意外中断（阶段：" .. g_joinStageText .. "，耗时 " .. elapsedStr .. "，KickReason=" .. tostring(eReason) .. "）。" .. GetRecentLogsBlock(), "加入中断 (Civ6 NetFix 诊断)" );
			end

			print("JoiningRoom::OnMultiplayerGameAbandoned() leaving the network session. reason=" .. tostring(eReason));
			StopJoinTimer();
			Network.LeaveGame();
			UIManager:DequeuePopup( ContextPtr );	
		end
	end
end

-- ===========================================================================
-- Event Handler: BeforeMultiplayerInviteProcessing
-- ===========================================================================
function OnBeforeMultiplayerInviteProcessing()
	StopJoinTimer();
	UIManager:DequeuePopup( ContextPtr );
end

-- ===========================================================================
-- Event Handler: ModStatusUpdated
-- ===========================================================================
function OnModStatusUpdated(playerID: number, modState : number, bytesDownloaded : number, bytesTotal : number,
							modsRemaining : number, modsRequired : number)
	if (not ContextPtr:IsHidden() and playerID == Network.GetLocalPlayerID()) then	
		if(modState == 1) then -- MOD_STATE_DOWNLOADING
			local modStatusString = downloadPendingStr;
			modStatusString = modStatusString .. "[NEWLINE][Icon_AdditionalContent]" .. tostring(modsRemaining) .. "/" .. tostring(modsRequired);
			SetJoinStage("MOD_DOWNLOAD", modStatusString);
		end
	end
end

-------------------------------------------------
-- Event Handler: ConnectedToNetSessionHost
-------------------------------------------------
function OnConnectedToNetSessionHost()
	if (not ContextPtr:IsHidden()) then
		SetJoinStage("CONNECTING_PEERS", Locale.ToUpper(Locale.Lookup("LOC_MULTIPLAYER_CONNECTING_TO_PLAYERS")));
	end
end

-------------------------------------------------
-- Civ6 NetFix: Restored Firaxis APPNETTODO Event Handlers
-------------------------------------------------
function OnMultiplayerConnectionFailed()
	if (not ContextPtr:IsHidden()) then
		LuaEvents.MultiplayerPopup( "无法与房主建立底层网络连接（MultiplayerConnectionFailed，耗时 " .. tostring(math.floor(g_joinElapsed)) .. "s）。[NEWLINE]请确认：1. 双方 EnableSteamSDR 设置一致；2. 局域网直连确认目标 IP 可达且防火墙放行。" .. GetRecentLogsBlock(), "底层连接失败 (Civ6 NetFix 诊断)" );
		print("JoiningRoom::OnMultiplayerConnectionFailed() leaving the network session.");
		StopJoinTimer();
		Network.LeaveGame();
		UIManager:DequeuePopup( ContextPtr );
	end
end

function OnNetRegistered()
	if (not ContextPtr:IsHidden()) then
		local txt = Locale.Lookup("LOC_MULTIPLAYER_JOINING_GAMESTATE");
		if (txt == "LOC_MULTIPLAYER_JOINING_GAMESTATE") then
			txt = "正在同步房间游戏状态...";
		end
		SetJoinStage("JOINING_GAMESTATE", Locale.ToUpper(txt));
	end
end

function OnVersionMismatch( iPlayerID, playerName, bIsHost )
	if (not ContextPtr:IsHidden()) then
		if( bIsHost ) then
			LuaEvents.MultiplayerPopup( "玩家 " .. tostring(playerName or iPlayerID) .. " 的游戏版本与房主不一致，已自动移出。", "版本不匹配" );
			if (Matchmaking and Matchmaking.KickPlayer) then
				Matchmaking.KickPlayer( iPlayerID );
			end
		else
			LuaEvents.MultiplayerPopup( "你的游戏版本与房主不一致，无法加入此房间。", "版本不匹配" );
			HandleExitRequest();
		end
	end
end


-- ===========================================================================
--	UI Event
--	Screen is now shown....
-- ===========================================================================
function OnShow()
	UITutorialManager:SetActiveAlways( false );
	UITutorialManager:EnableOverlay( false );
	UITutorialManager:HideAll();
	UITutorialManager:ClearPersistantInputControls();	

	g_waitingForJoinGameComplete = true;
	g_waitingForContentConfigure = true;
	g_joinElapsed = 0;
	g_lastShownSec = -1;
	
	if(Network.IsMatchMaking()) then
		SetJoinStage("MATCHMAKING", Locale.ToUpper(Locale.Lookup("LOC_MULTIPLAYER_MATCHMAKING")));
	else
		SetJoinStage("JOINING_ROOM", Locale.ToUpper(Locale.Lookup("LOC_MULTIPLAYER_JOINING_ROOM")));
	end
	ContextPtr:SetUpdate(OnJoiningUpdate);
	
	LuaEvents.JoiningRoom_Showing();
end


-------------------------------------------------
function AdjustScreenSize()
	local screenX, screenY:number = UIManager:GetScreenSizeVal();
	local hideLogo = true;
	if(screenY >= Controls.MainWindow:GetSizeY() + Controls.LogoContainer:GetSizeY()+ Controls.LogoContainer:GetOffsetY()) then
		hideLogo = false;
	end
	Controls.LogoContainer:SetHide(hideLogo);
	Controls.MainGrid:ReprocessAnchoring();
end

-------------------------------------------------
function OnUpdateUI( type, tag, iData1, iData2, strData1)
	if( type == SystemUpdateUI.ScreenResize ) then
		AdjustScreenSize();
	end
end


-- ===========================================================================
--	Initialize screen
-- ===========================================================================
function Initialize()

	ContextPtr:SetShowHandler( OnShow );
	ContextPtr:SetInputHandler( OnInputHandler );

	Events.MultiplayerJoinRoomComplete.Add( OnJoinRoomComplete );
	Events.MultiplayerJoinRoomFailed.Add( OnJoinRoomFailed );
	Events.MultiplayerJoinGameComplete.Add( OnJoinGameComplete);
	Events.MultiplayerMatchmakingFailed.Add( OnMultiplayerMatchmakingFailed);
	Events.FinishedGameplayContentConfigure.Add(OnFinishedGameplayContentConfigure);
	Events.MultiplayerGameAbandoned.Add( OnMultiplayerGameAbandoned );
	Events.SystemUpdateUI.Add( OnUpdateUI );
	Events.BeforeMultiplayerInviteProcessing.Add( OnBeforeMultiplayerInviteProcessing );
	Events.ModStatusUpdated.Add( OnModStatusUpdated );
	Events.ConnectedToNetSessionHost.Add ( OnConnectedToNetSessionHost );

	-- Defensively register restored Firaxis APPNETTODO events
	if (Events.MultiplayerConnectionFailed ~= nil) then
		Events.MultiplayerConnectionFailed.Add( OnMultiplayerConnectionFailed );
	end
	if (Events.MultiplayerNetRegistered ~= nil) then
		Events.MultiplayerNetRegistered.Add( OnNetRegistered );
	end
	if (Events.PlayerVersionMismatchEvent ~= nil) then
		Events.PlayerVersionMismatchEvent.Add( OnVersionMismatch );
	end

	Controls.CancelButton:RegisterCallback(Mouse.eLClick, HandleExitRequest);
	AdjustScreenSize();
end
Initialize();
