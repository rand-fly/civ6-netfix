-------------------------------------------------
-- Network Connection Logic (Civ6 NetFix Enhanced)
-- 
-- Common scripting logic used for updating player network connection status.
-- Fixes stock bug where remote players with 0ms / -1ms broken handshake
-- were displayed as GREEN instead of RED warning.
-------------------------------------------------
-- Connection Icon Strings
local PlayerConnectedStr = Locale.Lookup( "LOC_MP_PLAYER_CONNECTED" );
local PlayerConnectingStr = Locale.Lookup( "LOC_MP_PLAYER_CONNECTING" );
local PlayerNotConnectedStr = Locale.Lookup( "LOC_MP_PLAYER_NOTCONNECTED" );
local PlayerNotModReadyStr = Locale.Lookup( "LOC_MP_PLAYER_NOT_MOD_READY" );
local PlayerResyncingStr = Locale.Lookup( "LOC_MP_PLAYER_RESYNCING" );

-- Connection Label Strings.
local PlayerConnectedSummaryStr = Locale.Lookup( "LOC_MP_PLAYER_CONNECTED_SUMMARY" );
local PlayerConnectingSummaryStr = Locale.Lookup( "LOC_MP_PLAYER_CONNECTING_SUMMARY" );
local PlayerNotConnectedSummaryStr = Locale.Lookup( "LOC_MP_PLAYER_NOTCONNECTED_SUMMARY" );
local PlayerNotModReadySummaryStr = Locale.Lookup( "LOC_MP_PLAYER_NOT_MOD_READY_SUMMARY" );
local PlayerResyncingSummaryStr = Locale.Lookup( "LOC_MP_PLAYER_RESYNCING_SUMMARY" );

-- Ping Time Strings
local secondsStr = Locale.Lookup( "LOC_TIME_SECONDS" );
local millisecondsStr = Locale.Lookup( "LOC_TIME_MILLISECONDS" );

local PING_GREAT	= 100; -- [Milliseconds] Player's ping is considered to be great (green) if under this number.
local PING_OK		= 200; -- [Milliseconds] Player's ping is considered to be ok (yellow) if under this number.

local UNMEASURED_PING_TT = " (暂未测得直连延迟；若长时间无法就绪或卡顿可重进)";
local RELAY_PEER_TT      = " (经房主中继，无直连测速)";
local DIRECT_ZERO_MS_TT  = " (测速中/极低延迟)";

local function ClassifyRemotePing(playerID :number, iPingTime)
	local localID = Network.GetLocalPlayerID();
	if (playerID == localID) then
		return "local";
	end
	if (iPingTime == nil or iPingTime <= 0) then
		-- Under Star Topology (or NAT relay), non-host peers have no direct FNetLink to each other,
		-- so FNetSession::GetPingTime returns -1 (or 0) even when fully connected via Host relay.
		local isHost = Network.IsGameHost and Network.IsGameHost() or false;
		local hostID = Network.GetGameHostPlayerID and Network.GetGameHostPlayerID() or -1;
		if (not isHost) and (hostID >= 0) and (playerID ~= hostID) then
			return "relayed";
		end
		if (iPingTime == 0) then
			if (GameConfiguration and GameConfiguration.IsLANMultiplayer and GameConfiguration.IsLANMultiplayer()) then
				return "lan_zero";
			end
			return "direct_zero";
		end
		return "unmeasured";
	end
	return "normal";
end

----------------------------------------------------------------
-- UpdateNetConnectionIcon
----------------------------------------------------------------
function UpdateNetConnectionIcon(playerID :number, connectIcon)
	local pPlayerConfig = PlayerConfigurations[playerID];
	local slotStatus = pPlayerConfig:GetSlotStatus();
	if(slotStatus == SlotStatus.SS_TAKEN or slotStatus == SlotStatus.SS_OBSERVER) then
		local iPingTime = Network.GetPingTime( playerID );
		local isLocalPlayer = (playerID == Network.GetLocalPlayerID());
		local pingKind = ClassifyRemotePing(playerID, iPingTime);
		local pingStr = "";
		if(not isLocalPlayer) then
			if (pingKind == "relayed" or pingKind == "unmeasured") then
				pingStr = "";
			elseif (iPingTime < 1000) then
				pingStr = " " .. tostring(iPingTime) .. millisecondsStr;
			else
				pingStr = " " .. tostring(iPingTime/1000) .. secondsStr;
			end
		end

		connectIcon:SetHide(false);
		if(Network.IsPlayerHotJoining(playerID)) then
			connectIcon:SetString("[ICON_HotjoiningPip]");
			connectIcon:SetToolTipString( PlayerConnectingStr .. pingStr );
		elseif(Network.IsPlayerConnected(playerID)) then
			if(not pPlayerConfig:GetModReady()) then
				connectIcon:SetString("[ICON_NotModReadyPip]");
				connectIcon:SetToolTipString( PlayerNotModReadyStr .. pingStr );
			elseif(Network.IsPlayerResyncing(playerID)) then
				connectIcon:SetString("[ICON_ResyncingPip]");
				connectIcon:SetToolTipString( PlayerResyncingStr .. pingStr );
			else
				-- fully connected: icon changes based on ping time and pause state.
				if(pPlayerConfig:GetWantsPause()) then
					if(pingKind == "unmeasured" or pingKind == "direct_zero") then -- yellow (measuring / unmeasured direct)
						connectIcon:SetString("[ICON_PausedYellowPingPig]");
					elseif(pingKind == "relayed" or pingKind == "lan_zero" or pingKind == "local" or iPingTime < PING_GREAT) then -- green
						connectIcon:SetString("[ICON_PausedGreenPingPip]");
					elseif(iPingTime < PING_OK) then -- yellow
						connectIcon:SetString("[ICON_PausedYellowPingPig]");
					else -- red
						connectIcon:SetString("[ICON_PausedRedPingPig]");
					end
				else
					if(pingKind == "unmeasured" or pingKind == "direct_zero") then -- yellow (measuring / unmeasured direct)
						connectIcon:SetString("[ICON_OnlineYellowPingPig]");
					elseif(pingKind == "relayed" or pingKind == "lan_zero" or pingKind == "local" or iPingTime < PING_GREAT) then -- green
						connectIcon:SetString("[ICON_OnlineGreenPingPip]");
					elseif(iPingTime < PING_OK) then -- yellow
						connectIcon:SetString("[ICON_OnlineYellowPingPig]");
					else -- red
						connectIcon:SetString("[ICON_OnlineRedPingPig]");
					end
				end	
				
				if (pingKind == "unmeasured") then
					connectIcon:SetToolTipString( PlayerConnectedStr .. UNMEASURED_PING_TT );
				elseif (pingKind == "relayed") then
					connectIcon:SetToolTipString( PlayerConnectedStr .. RELAY_PEER_TT );
				elseif (pingKind == "direct_zero") then
					connectIcon:SetToolTipString( PlayerConnectedStr .. pingStr .. DIRECT_ZERO_MS_TT );
				else
					connectIcon:SetToolTipString( PlayerConnectedStr .. pingStr );
				end
			end
		else
			connectIcon:SetString("[ICON_OfflinePip]");
			connectIcon:SetToolTipString( PlayerNotConnectedStr );		
		end		
	else
		connectIcon:SetHide(true);
	end
end

----------------------------------------------------------------
-- UpdateNetConnectionLabel
----------------------------------------------------------------
function UpdateNetConnectionLabel(playerID :number, connectLabel :table)
	local pPlayerConfig = PlayerConfigurations[playerID];
	local slotStatus = pPlayerConfig:GetSlotStatus();
	if(slotStatus == SlotStatus.SS_TAKEN or slotStatus == SlotStatus.SS_OBSERVER) then
		local statusString :string;
		local tooltipString :string;
		if(Network.IsPlayerHotJoining(playerID)) then
			statusString = PlayerConnectingSummaryStr;
			tooltipString = PlayerConnectingStr;
		elseif(Network.IsPlayerConnected(playerID)) then
			if(not pPlayerConfig:GetModReady()) then
				statusString = PlayerNotModReadySummaryStr;
				tooltipString = PlayerNotModReadyStr;
			elseif(Network.IsPlayerResyncing(playerID)) then
				statusString = PlayerResyncingSummaryStr;
				tooltipString = PlayerResyncingStr;
			else
				local iPingTime = Network.GetPingTime( playerID );
				local pingKind = ClassifyRemotePing(playerID, iPingTime);
				statusString = PlayerConnectedSummaryStr;
				if (pingKind == "unmeasured") then
					tooltipString = PlayerConnectedStr .. UNMEASURED_PING_TT;
				elseif (pingKind == "relayed") then
					tooltipString = PlayerConnectedStr .. RELAY_PEER_TT;
				elseif (pingKind == "direct_zero") then
					tooltipString = PlayerConnectedStr .. " 0" .. millisecondsStr .. DIRECT_ZERO_MS_TT;
				else
					tooltipString = PlayerConnectedStr;
				end
			end
		else
			statusString = PlayerNotConnectedSummaryStr;
			tooltipString = PlayerNotConnectedStr;
		end	
		
		connectLabel:SetText(statusString);
		connectLabel:SetToolTipString(tooltipString);
	end
end
