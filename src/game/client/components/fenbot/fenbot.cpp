#include "../controls.h"
#include "fenbot_planner.h"

#include <base/str.h>

#include <engine/config.h>
#include <engine/graphics.h>
#include <engine/shared/config.h>

#include <game/client/gameclient.h>
#include <game/client/prediction/entities/character.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <utility>

bool CControls::StartFenbot(bool FreshRun)
{
	if(m_MacroRecording || m_MacroPlaying || m_MacroPlaybackLive || m_MacroPracticeActive ||
		m_FenbotPlanner.Searching() || m_FenbotPlaybackActive || m_FenbotTargetPicking)
		return false;

	const int RequestedConnection = FreshRun ? g_Config.m_ClDummy : m_FenbotConnection;
	const int Connection = std::clamp(RequestedConnection, 0, NUM_DUMMIES - 1);
	if(FreshRun)
		m_FenbotConnection = Connection;
	const int ClientId = GameClient()->m_aLocalIds[Connection];
	CCharacter *pStartCharacter = ClientId >= 0 ? GameClient()->m_PredictedWorld.GetCharacterById(ClientId) : nullptr;
	if(!pStartCharacter)
		return false;

	const int GoalMode = std::clamp(g_Config.m_ClFenbotGoalMode, 0, 2);
	if(GoalMode != 0 && !m_FenbotRequestedGoalValid)
	{
		GameClient()->Echo("Fenbot: сначала выбери клетку назначения на карте.");
		return false;
	}

	const int SearchMode = std::clamp(g_Config.m_ClFenbotSearchMode, 0, 2);
	const int DefaultWaypointTiles = 6 + SearchMode * 7;
	if(FreshRun)
	{
		m_FenbotNoProgressSegments = 0;
		m_FenbotWaypointTiles = DefaultWaypointTiles;
		m_FenbotPendingRejectedInputValid = false;
		m_FenbotPlaybackPending = false;
		m_FenbotPlanner.ClearRejectedInitialInputs();
		m_vFenbotObservedPath.clear();
		m_FenbotGoalCompleted = false;
		m_FenbotRetryAfterTick = 0;
	}
	if(m_vFenbotObservedPath.empty())
		m_vFenbotObservedPath.push_back(pStartCharacter->Core()->m_Pos);

	m_FenbotAutoContinue = true;
	m_FenbotRecoveryPending = false;
	m_FenbotSegmentStartPathSize = m_vFenbotObservedPath.size();

	const vec2 Goal = GoalMode == 0 ? vec2(0.0f, 0.0f) : m_FenbotRequestedGoal;
	std::vector<std::pair<vec2, vec2>> vGuideSegments;
	const size_t SegmentCount = m_vVortDrawSegments.size();
	const size_t SampleStep = std::max<size_t>(1, (SegmentCount + 63) / 64);
	for(size_t Index = 0; Index < SegmentCount; Index += SampleStep)
		vGuideSegments.emplace_back(m_vVortDrawSegments[Index].m_From, m_vVortDrawSegments[Index].m_To);
	if(SegmentCount > 0 && (SegmentCount - 1) % SampleStep != 0)
		vGuideSegments.emplace_back(m_vVortDrawSegments.back().m_From, m_vVortDrawSegments.back().m_To);

	const bool Started = m_FenbotPlanner.BeginSearch(GameClient()->m_PredictedWorld, ClientId,
		GoalMode, Goal, SearchMode, m_FenbotWaypointTiles,
		g_Config.m_ClFenbotUseGun != 0, g_Config.m_ClFenbotUseGrenade != 0, vGuideSegments);
	if(!Started)
	{
		m_FenbotRecoveryPending = true;
		m_FenbotRetryAfterTick = Client()->PredGameTick(Connection) + SERVER_TICK_SPEED / 2;
		return false;
	}
	if(m_FenbotPlanner.GoalReached(GameClient()->m_PredictedWorld, ClientId))
	{
		m_FenbotPlanner.CancelSearch();
		m_FenbotAutoContinue = false;
		m_FenbotRecoveryPending = false;
		m_FenbotGoalCompleted = true;
		GameClient()->Echo("Fenbot: тии уже находится в целевой клетке.");
	}
	return true;
}

bool CControls::SetFenbotGoalMode(int Mode)
{
	if(FenbotActive() || m_MacroRecording || m_MacroPlaying || m_MacroPlaybackLive || m_MacroPracticeActive)
		return false;

	Mode = std::clamp(Mode, 0, 2);
	if(g_Config.m_ClFenbotGoalMode == Mode)
		return true;

	g_Config.m_ClFenbotGoalMode = Mode;
	m_FenbotTargetPicking = false;
	m_FenbotPlanner.Clear();
	m_FenbotPlanner.ClearRejectedInitialInputs();
	if(Mode == 0)
	{
		m_FenbotRequestedGoal = {};
		m_FenbotRequestedGoalValid = false;
	}
	return true;
}

bool CControls::BeginFenbotTargetPick()
{
	if(m_FenbotPlanner.Searching() || m_MacroRecording ||
		m_MacroPlaying || m_MacroPlaybackLive || m_MacroPracticeActive)
		return false;
	if(Client()->State() != IClient::STATE_ONLINE || !GameClient()->Collision())
	{
		GameClient()->Echo("Fenbot: открой карту в подключённой игре, чтобы выбрать точку.");
		return false;
	}

	if(g_Config.m_ClFenbotGoalMode == 0)
		g_Config.m_ClFenbotGoalMode = 1;
	m_FenbotPlanner.Clear();
	m_FenbotRequestedGoal = {};
	m_FenbotRequestedGoalValid = false;
	m_FenbotTargetPicking = true;
	StopVortDrawStroke();
	GameClient()->Echo("Fenbot: закрой меню и нажми ЛКМ по клетке назначения на карте.");
	return true;
}

void CControls::CancelFenbotTargetPick()
{
	if(!m_FenbotTargetPicking)
		return;
	m_FenbotTargetPicking = false;
	GameClient()->Echo("Fenbot: выбор точки отменён.");
}

bool CControls::ClearFenbotTarget()
{
	if(m_FenbotPlanner.Searching() || m_MacroRecording ||
		m_MacroPlaying || m_MacroPlaybackLive || m_MacroPracticeActive)
		return false;
	m_FenbotTargetPicking = false;
	m_FenbotRequestedGoal = {};
	m_FenbotRequestedGoalValid = false;
	m_FenbotPlanner.Clear();
	GameClient()->Echo("Fenbot: пользовательская точка очищена.");
	return true;
}

void CControls::UpdateFenbotSearch()
{
	const bool UiCapturesInput = GameClient()->m_Chat.IsActive() || GameClient()->m_Menus.IsActive();
	if(m_FenbotPlaybackPending)
	{
		if(UiCapturesInput)
			return;
		m_FenbotPlaybackPending = false;
		if(PlayFenbotRoute())
		{
			GameClient()->Echo("Fenbot: меню закрыто. Запускаю подготовленный сегмент.");
			return;
		}
		m_FenbotRecoveryPending = true;
		const int Connection = std::clamp(m_FenbotConnection, 0, NUM_DUMMIES - 1);
		m_FenbotRetryAfterTick = Client()->PredGameTick(Connection) + SERVER_TICK_SPEED / 2;
		return;
	}

	if(!m_FenbotPlanner.AdvanceSearch())
		return;

	const int RouteTicks = (int)m_FenbotPlanner.MainRoute().size();
	const bool WaypointReached = m_FenbotPlanner.Solved();
	const int SearchMode = std::clamp(g_Config.m_ClFenbotSearchMode, 0, 2);
	const int MinimumPartialTicks = SearchMode == 0 ? 16 : (SearchMode == 1 ? 32 : 48);
	const bool LongVerifiedPrefix = !WaypointReached && RouteTicks >= MinimumPartialTicks;

	if(m_FenbotAutoContinue)
	{
		if(RouteTicks > 0 && (WaypointReached || LongVerifiedPrefix) && PlayFenbotRoute())
		{
			char aMessage[192];
			if(m_FenbotPlaybackPending)
				str_copy(aMessage, "Fenbot: безопасный сегмент готов. Ожидаю закрытия ESC/чата.");
			else if(WaypointReached)
				str_format(aMessage, sizeof(aMessage),
					"Fenbot: waypoint достигнут в симуляции (%d тиков). Прохожу сегмент и проверяю тии.",
					RouteTicks);
			else
				str_format(aMessage, sizeof(aMessage),
					"Fenbot: проверенный частичный участок (%d тиков). Прохожу его и продолжу поиск.",
					RouteTicks);
			GameClient()->Echo(aMessage);
			return;
		}

		// A short best-so-far prefix is not a completed segment and is never
		// turned into a generated macro.
		if(RouteTicks > 0)
		{
			const int Connection = std::clamp(m_FenbotConnection, 0, NUM_DUMMIES - 1);
			const int ClientId = GameClient()->m_aLocalIds[Connection];
			if(ClientId >= 0)
				m_FenbotPlanner.RejectInitialInput(GameClient()->m_PredictedWorld, ClientId,
					m_FenbotPlanner.MainRoute().front().m_Input);
		}
		++m_FenbotNoProgressSegments;
		m_FenbotWaypointTiles = std::max(2, m_FenbotWaypointTiles - 1);
		m_FenbotRecoveryPending = true;
		const int Connection = std::clamp(m_FenbotConnection, 0, NUM_DUMMIES - 1);
		m_FenbotRetryAfterTick = Client()->PredGameTick(Connection) + SERVER_TICK_SPEED / 2;
		GameClient()->Echo("Fenbot: найден только короткий/неполный черновик. Не проигрываю его; проверяю другой вариант.");
		return;
	}

	char aMessage[192];
	if(WaypointReached)
		str_format(aMessage, sizeof(aMessage), "Fenbot: waypoint найден. %d тиков; проверено состояний: %d.",
			RouteTicks, m_FenbotPlanner.ExpandedNodes());
	else if(RouteTicks > 0)
		str_format(aMessage, sizeof(aMessage), "Fenbot: безопасный черновик %d тиков; waypoint не достигнут.",
			RouteTicks);
	else if(m_FenbotPlanner.SearchBudgetReached())
		str_copy(aMessage, "Fenbot: лимит поиска достигнут; безопасный участок не найден.");
	else
		str_copy(aMessage, "Fenbot: безопасный участок не найден.");
	GameClient()->Echo(aMessage);
}

void CControls::StopFenbot()
{
	m_FenbotAutoContinue = false;
	m_FenbotRecoveryPending = false;
	m_FenbotPlaybackPending = false;
	m_FenbotRetryAfterTick = 0;
	m_FenbotTargetPicking = false;
	if(m_FenbotPlanner.Searching())
		m_FenbotPlanner.CancelSearch();
	if(m_FenbotPlaybackActive && (m_MacroPlaying || m_MacroPlaybackLive))
		StopMacroRecording();
	m_FenbotPlaybackActive = false;
}

bool CControls::SaveFenbotMacro(const char *pName)
{
	if(!pName || !pName[0] || m_MacroRecording || m_MacroPlaying || m_MacroPlaybackLive ||
		m_MacroPracticeActive)
		return false;
	if(std::strchr(pName, '/') || std::strchr(pName, '\\') || std::strstr(pName, ".."))
		return false;

	char aMacroPath[256];
	const size_t NameLength = std::strlen(pName);
	if(NameLength > sizeof(aMacroPath) - sizeof("fenbot/"))
		return false;
	std::snprintf(aMacroPath, sizeof(aMacroPath), "fenbot/%s", pName);

	const auto &vRoute = m_FenbotPlanner.Route(m_FenbotPlanner.SelectedRoute());
	const size_t RouteFrameCount = std::min<size_t>(vRoute.size(), 5000);
	if(RouteFrameCount == 0)
		return false;

	auto vOldFrames = std::move(m_vMacroFrames);
	auto vOldTicks = std::move(m_vMacroFrameTicks);
	auto vOldEvents = std::move(m_vMacroEvents);
	std::array<std::vector<SMacroInputSample>, NUM_DUMMIES> vOldSamples;
	for(int Connection = 0; Connection < NUM_DUMMIES; ++Connection)
		vOldSamples[Connection] = std::move(m_avMacroInputSamples[Connection]);
	char aOldMapName[sizeof(m_aMacroMapName)];
	str_copy(aOldMapName, m_aMacroMapName);
	const int OldRate = m_MacroRecordingRate;

	m_vMacroFrames.clear();
	m_vMacroFrameTicks.clear();
	m_vMacroEvents.clear();
	for(auto &vSamples : m_avMacroInputSamples)
		vSamples.clear();
	m_vMacroFrames.reserve(RouteFrameCount);
	m_vMacroFrameTicks.reserve(RouteFrameCount);
	const int Connection = std::clamp(g_Config.m_ClDummy, 0, NUM_DUMMIES - 1);
	for(size_t Index = 0; Index < RouteFrameCount; ++Index)
	{
		const SFenbotFrame &SourceFrame = vRoute[Index];
		SMacroFrame Frame{};
		Frame.m_Input = SourceFrame.m_Input;
		Frame.m_PreCore = SourceFrame.m_PreCore;
		Frame.m_Core = SourceFrame.m_Core;
		Frame.m_PreWeapon = SourceFrame.m_PreWeapon;
		Frame.m_Weapon = SourceFrame.m_Weapon;
		Frame.m_PreAttackTick = SourceFrame.m_PreAttackTick;
		Frame.m_AttackTick = SourceFrame.m_AttackTick;
		Frame.m_Tick = SourceFrame.m_Tick;
		Frame.m_HasCoordinates = 1;
		Frame.m_ClientId = Connection == 0 ? -2 : -3;
		Frame.m_PreFreezeTime = SourceFrame.m_PreFreezeTime;
		Frame.m_FreezeTime = SourceFrame.m_FreezeTime;
		Frame.m_PreFrozenLastTick = SourceFrame.m_PreFrozenLastTick;
		Frame.m_FrozenLastTick = SourceFrame.m_FrozenLastTick;
		Frame.m_HasPrecisePhysicsState = 1;
		Frame.m_PrePosition = SourceFrame.m_PrePosition;
		Frame.m_PreVelocity = SourceFrame.m_PreVelocity;
		Frame.m_Position = SourceFrame.m_Position;
		Frame.m_Velocity = SourceFrame.m_Velocity;
		Frame.m_HasWeaponInventoryState = 1;
		for(int Weapon = 0; Weapon < NUM_WEAPONS; ++Weapon)
		{
			Frame.m_aPreWeaponAmmo[Weapon] = SourceFrame.m_aPreWeaponAmmo[Weapon];
			Frame.m_aWeaponAmmo[Weapon] = SourceFrame.m_aWeaponAmmo[Weapon];
			Frame.m_aWeaponGot[Weapon] = SourceFrame.m_aWeaponGot[Weapon];
		}
		static_cast<CNetObj_CharacterCore &>(Frame.m_Character) = Frame.m_Core;
		Frame.m_Character.m_Weapon = Frame.m_Weapon;
		Frame.m_Character.m_AttackTick = Frame.m_AttackTick;
		Frame.m_Character.m_Tick = Frame.m_Tick;
		m_vMacroFrames.push_back(Frame);
		m_vMacroFrameTicks.push_back((uint32_t)Index);

		SMacroInputSample Sample{};
		Sample.m_Tick = (uint32_t)Index;
		Sample.m_Input = SourceFrame.m_Input;
		m_avMacroInputSamples[Connection].push_back(Sample);
	}
	m_MacroRecordingRate = SERVER_TICK_SPEED;
	if(GameClient()->Map())
		str_copy(m_aMacroMapName, GameClient()->Map()->BaseName());
	else
		str_copy(m_aMacroMapName, "Unknown map");

	const bool Saved = SaveMacro(aMacroPath);
	m_vMacroFrames = std::move(vOldFrames);
	m_vMacroFrameTicks = std::move(vOldTicks);
	m_vMacroEvents = std::move(vOldEvents);
	for(int Index = 0; Index < NUM_DUMMIES; ++Index)
		m_avMacroInputSamples[Index] = std::move(vOldSamples[Index]);
	str_copy(m_aMacroMapName, aOldMapName);
	m_MacroRecordingRate = OldRate;
	return Saved;
}

bool CControls::SaveFenbotProgress()
{
	if(m_FenbotPlanner.Searching() && m_FenbotPlanner.MainRoute().empty())
		return false;

	if(m_FenbotPlaybackActive && (m_MacroPlaying || m_MacroPlaybackLive) && !m_vMacroFrames.empty())
	{
		const size_t Progress = std::min(m_vMacroFrames.size(),
			(size_t)std::max(1, m_MacroDisplayedTick));
		auto vSavedFrames = std::move(m_vMacroFrames);
		auto vSavedTicks = std::move(m_vMacroFrameTicks);
		auto vSavedEvents = std::move(m_vMacroEvents);
		std::array<std::vector<SMacroInputSample>, NUM_DUMMIES> vSavedSamples;
		for(int Connection = 0; Connection < NUM_DUMMIES; ++Connection)
			vSavedSamples[Connection] = std::move(m_avMacroInputSamples[Connection]);

		m_vMacroFrames.assign(vSavedFrames.begin(), vSavedFrames.begin() + Progress);
		if(vSavedTicks.size() >= Progress)
			m_vMacroFrameTicks.assign(vSavedTicks.begin(), vSavedTicks.begin() + Progress);
		else
		{
			m_vMacroFrameTicks.resize(Progress);
			for(size_t Index = 0; Index < Progress; ++Index)
				m_vMacroFrameTicks[Index] = (uint32_t)Index;
		}
		const uint32_t LastTick = m_vMacroFrameTicks.back();
		const auto EventEnd = std::upper_bound(vSavedEvents.begin(), vSavedEvents.end(), LastTick,
			[](uint32_t Tick, const SMacroEventSample &Event) { return Tick < Event.m_Tick; });
		m_vMacroEvents.assign(vSavedEvents.begin(), EventEnd);
		for(int Connection = 0; Connection < NUM_DUMMIES; ++Connection)
		{
			const auto &vSource = vSavedSamples[Connection];
			const auto SampleEnd = std::upper_bound(vSource.begin(), vSource.end(), LastTick,
				[](uint32_t Tick, const SMacroInputSample &Sample) { return Tick < Sample.m_Tick; });
			m_avMacroInputSamples[Connection].assign(vSource.begin(), SampleEnd);
		}

		const bool Saved = SaveMacro("fenbot/Partial");
		m_vMacroFrames = std::move(vSavedFrames);
		m_vMacroFrameTicks = std::move(vSavedTicks);
		m_vMacroEvents = std::move(vSavedEvents);
		for(int Connection = 0; Connection < NUM_DUMMIES; ++Connection)
			m_avMacroInputSamples[Connection] = std::move(vSavedSamples[Connection]);
		if(Saved)
		{
			m_FenbotAutoContinue = false;
			m_FenbotRecoveryPending = false;
			m_FenbotPlaybackPending = false;
			m_FenbotPlaybackActive = false;
			StopMacroRecording();
		}
		return Saved;
	}

	if(m_FenbotPlanner.Searching())
		m_FenbotPlanner.CancelSearch();
	const int PreviousSelection = m_FenbotPlanner.SelectedRoute();
	if(!m_FenbotPlanner.SelectRoute(0))
		return false;
	const bool Saved = SaveFenbotMacro("Partial");
	m_FenbotPlanner.SelectRoute(PreviousSelection);
	if(Saved)
	{
		m_FenbotAutoContinue = false;
		m_FenbotRecoveryPending = false;
		m_FenbotPlaybackPending = false;
	}
	return Saved;
}

bool CControls::PlayFenbotRoute()
{
	if(m_FenbotPlanner.MainRoute().empty() || m_MacroPlaying || m_MacroPlaybackLive ||
		m_MacroRecording || m_MacroPracticeActive)
		return false;
	if(GameClient()->m_Chat.IsActive() || GameClient()->m_Menus.IsActive())
	{
		m_FenbotPlaybackPending = true;
		return true;
	}

	const int PreviousSelection = m_FenbotPlanner.SelectedRoute();
	if(!m_FenbotPlanner.SelectRoute(0))
		return false;
	const bool Saved = SaveFenbotMacro("Generated");
	m_FenbotPlanner.SelectRoute(PreviousSelection);
	if(!Saved)
		return false;

	const int Connection = std::clamp(m_FenbotConnection, 0, NUM_DUMMIES - 1);
	const int ClientId = GameClient()->m_aLocalIds[Connection];
	CCharacter *pCharacter = ClientId >= 0 ? GameClient()->m_PredictedWorld.GetCharacterById(ClientId) : nullptr;
	if(!pCharacter)
		return false;

	m_FenbotSegmentStartPathSize = m_vFenbotObservedPath.size();
	m_FenbotSegmentStartPosition = pCharacter->Core()->m_Pos;
	m_FenbotSegmentStartGoalDistance = distance(m_FenbotPlanner.Goal(), m_FenbotSegmentStartPosition);
	m_FenbotRetryAfterTick = 0;
	const int PreviousDummy = g_Config.m_ClDummy;
	g_Config.m_ClDummy = Connection;
	if(!PlayMacro("fenbot/Generated"))
	{
		g_Config.m_ClDummy = PreviousDummy;
		return false;
	}

	m_FenbotPlaybackActive = true;
	m_FenbotAutoContinue = true;
	m_FenbotRecoveryPending = false;
	return true;
}

bool CControls::ValidateFenbotPlaybackFrame(int FrameIndex)
{
	if(!m_FenbotPlaybackActive || !m_FenbotAutoContinue ||
		FrameIndex < 0 || FrameIndex >= (int)m_vMacroFrames.size())
		return true;

	const SMacroFrame &Frame = m_vMacroFrames[FrameIndex];
	if(!Frame.m_HasPrecisePhysicsState)
		return true;

	const int Connection = std::clamp(m_MacroPlaybackDummy, 0, NUM_DUMMIES - 1);
	const int ClientId = GameClient()->m_aLocalIds[Connection];
	CCharacter *pCharacter = ClientId >= 0 ? GameClient()->m_PredictedWorld.GetCharacterById(ClientId) : nullptr;
	const bool FreezeTimerActive = pCharacter && (pCharacter->m_FreezeTime > 0 || pCharacter->m_FrozenLastTick);
	const bool DeepOrLiveFrozen = pCharacter && (pCharacter->Core()->m_DeepFrozen || pCharacter->Core()->m_LiveFrozen);
	const bool Frozen = FreezeTimerActive || DeepOrLiveFrozen;
	const bool PredictedFreeze = Frame.m_FreezeTime > 0 || Frame.m_FrozenLastTick;
	const float PositionMismatch = pCharacter ? distance(pCharacter->Core()->m_Pos, Frame.m_PrePosition) : 0.0f;
	const float VelocityMismatch = pCharacter ? distance(pCharacter->Core()->m_Vel, Frame.m_PreVelocity) : 0.0f;
	const bool PhysicsMismatch = pCharacter && (PositionMismatch > 64.0f || VelocityMismatch > 32.0f);
	if(pCharacter && !Frozen && !PredictedFreeze && !PhysicsMismatch)
		return true;

	if(pCharacter && !Frozen && !PredictedFreeze && PhysicsMismatch)
		m_FenbotPlanner.RejectInitialInput(GameClient()->m_PredictedWorld, ClientId, Frame.m_Input);
	else
	{
		m_FenbotPendingRejectedInput = Frame.m_Input;
		m_FenbotPendingRejectedInputValid = true;
	}

	m_FenbotRecoveryPending = true;
	if(m_vFenbotObservedPath.size() > m_FenbotSegmentStartPathSize)
		m_vFenbotObservedPath.resize(m_FenbotSegmentStartPathSize);
	StopMacroRecording();
	if(Frozen || PredictedFreeze)
		GameClient()->Echo("Fenbot: замечен фриз. Сегмент отменён, после освобождения ищу другой.");
	else
		GameClient()->Echo("Fenbot: фактическая физика ушла от расчёта. Перестраиваю путь от текущей позиции.");
	return false;
}

void CControls::RenderFenbotRoutes()
{
	if(Client()->State() != IClient::STATE_ONLINE && Client()->State() != IClient::STATE_DEMOPLAYBACK)
		return;

	std::vector<vec2> vDisplayPath;
	const bool ShowPlannedSegment = m_FenbotPlanner.Searching() || m_FenbotPlaybackActive;
	size_t PrefixCount = m_vFenbotObservedPath.size();
	if(ShowPlannedSegment)
		PrefixCount = std::min(m_FenbotSegmentStartPathSize, m_vFenbotObservedPath.size());
	vDisplayPath.insert(vDisplayPath.end(), m_vFenbotObservedPath.begin(),
		m_vFenbotObservedPath.begin() + PrefixCount);

	if(ShowPlannedSegment)
	{
		const auto &vRoute = m_FenbotPlanner.MainRoute();
		if(!vRoute.empty())
		{
			const vec2 RouteStart = vRoute.front().m_PrePosition;
			if(vDisplayPath.empty() || distance(vDisplayPath.back(), RouteStart) > 1.0f)
				vDisplayPath.push_back(RouteStart);
			size_t VisibleFrames = vRoute.size();
			if(m_FenbotPlaybackActive)
				VisibleFrames = std::min(vRoute.size(), (size_t)std::max(0, m_MacroDisplayedTick));
			for(size_t Index = 0; Index < VisibleFrames; ++Index)
			{
				const SFenbotFrame &Frame = vRoute[Index];
				if(vDisplayPath.empty() || distance(vDisplayPath.back(), Frame.m_Position) >= 1.0f)
					vDisplayPath.push_back(Frame.m_Position);
			}
		}
	}

	if(vDisplayPath.size() >= 2)
	{
		std::vector<IGraphics::CLineItem> vLines;
		vLines.reserve(vDisplayPath.size() - 1);
		for(size_t Index = 1; Index < vDisplayPath.size(); ++Index)
			vLines.emplace_back(vDisplayPath[Index - 1], vDisplayPath[Index]);
		Graphics()->LinesBegin();
		Graphics()->SetColor(0.04f, 0.78f, 1.0f, 1.0f);
		Graphics()->LinesDraw(vLines.data(), vLines.size());
		Graphics()->LinesEnd();
		Graphics()->SetColor(1.0f, 1.0f, 1.0f, 1.0f);
	}

	if(m_FenbotRequestedGoalValid && g_Config.m_ClFenbotGoalMode != 0)
	{
		const vec2 Center = m_FenbotRequestedGoal;
		const float Left = Center.x - 16.0f;
		const float Top = Center.y - 16.0f;
		const float Right = Center.x + 16.0f;
		const float Bottom = Center.y + 16.0f;
		IGraphics::CQuadItem Fill(Left, Top, 32.0f, 32.0f);
		IGraphics::CQuadItem Border[4] = {
			IGraphics::CQuadItem(Left, Top, 32.0f, 4.0f),
			IGraphics::CQuadItem(Left, Bottom - 4.0f, 32.0f, 4.0f),
			IGraphics::CQuadItem(Left, Top + 4.0f, 4.0f, 24.0f),
			IGraphics::CQuadItem(Right - 4.0f, Top + 4.0f, 4.0f, 24.0f)};
		Graphics()->TextureClear();
		Graphics()->QuadsBegin();
		Graphics()->SetColor(0.95f, 0.08f, 0.06f, 0.24f);
		Graphics()->QuadsDraw(&Fill, 1);
		Graphics()->SetColor(0.95f, 0.08f, 0.06f, 0.95f);
		Graphics()->QuadsDraw(Border, std::size(Border));
		Graphics()->QuadsEnd();

		const float Inset = 7.0f;
		const IGraphics::CLineItem InnerBorder[] = {
			IGraphics::CLineItem(vec2(Left + Inset, Top + Inset), vec2(Right - Inset, Top + Inset)),
			IGraphics::CLineItem(vec2(Right - Inset, Top + Inset), vec2(Right - Inset, Bottom - Inset)),
			IGraphics::CLineItem(vec2(Right - Inset, Bottom - Inset), vec2(Left + Inset, Bottom - Inset)),
			IGraphics::CLineItem(vec2(Left + Inset, Bottom - Inset), vec2(Left + Inset, Top + Inset))};
		Graphics()->LinesBegin();
		Graphics()->SetColor(1.0f, 1.0f, 1.0f, 0.95f);
		Graphics()->LinesDraw(InnerBorder, std::size(InnerBorder));
		Graphics()->LinesEnd();
		Graphics()->SetColor(1.0f, 1.0f, 1.0f, 1.0f);
	}
}

void CControls::ConFenbotStart(IConsole::IResult *pResult, void *pUserData)
{
	(void)pResult;
	CControls *pSelf = static_cast<CControls *>(pUserData);
	if(!pSelf->StartFenbot())
		pSelf->GameClient()->Echo("Fenbot: не удалось начать поиск. Проверь цель, карту и состояние тии.");
	else
		pSelf->GameClient()->Echo("Fenbot: ищу и прохожу сегменты до фактической цели.");
}

void CControls::ConFenbotStop(IConsole::IResult *pResult, void *pUserData)
{
	(void)pResult;
	static_cast<CControls *>(pUserData)->StopFenbot();
}

void CControls::ConFenbotSave(IConsole::IResult *pResult, void *pUserData)
{
	CControls *pSelf = static_cast<CControls *>(pUserData);
	const char *pName = pResult->GetString(0);
	if(!pSelf->SaveFenbotMacro(pName))
		pSelf->GameClient()->Echo("Fenbot: нечего сохранить или выбранный участок пуст.");
	else
		pSelf->GameClient()->Echo("Fenbot: выбранный участок сохранён как макрос.");
}

void CControls::ConFenbotPlay(IConsole::IResult *pResult, void *pUserData)
{
	(void)pResult;
	CControls *pSelf = static_cast<CControls *>(pUserData);
	if(!pSelf->PlayFenbotRoute())
		pSelf->GameClient()->Echo("Fenbot: сначала построй безопасный участок.");
}

void CControls::ConFenbotChoose(IConsole::IResult *pResult, void *pUserData)
{
	CControls *pSelf = static_cast<CControls *>(pUserData);
	const int Option = pResult->GetInteger(0);
	if(!pSelf->SelectFenbotRoute(Option - 1))
		pSelf->GameClient()->Echo("Fenbot: такого участка нет. Выбери 1 или 2.");
	else
		pSelf->GameClient()->Echo("Fenbot: выбран участок. Зелёный — основной маршрут, красный — сложный момент.");
}

void CControls::ConFenbotCancel(IConsole::IResult *pResult, void *pUserData)
{
	(void)pResult;
	static_cast<CControls *>(pUserData)->StopFenbot();
}
