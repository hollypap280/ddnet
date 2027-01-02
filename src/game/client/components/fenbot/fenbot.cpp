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
	// Fast mode spans more map tiles per segment so short routes do not
	// spend several full search windows merely stitching nearby waypoints.
	// Keep route checkpoints close enough that a failed segment rewinds about
	// two tiles instead of throwing away a long, already verified stretch.
	// Keep Fast segments at the same practical horizon as Normal. Larger
	// 24-tile legs made the "fast" search explore a much harder problem and
	// often took longer than the ordinary mode on precision maps.
	const int DefaultWaypointTiles = SearchMode == 0 ? 4 : (SearchMode == 1 ? 4 : 2);
	if(FreshRun)
	{
		m_FenbotNoProgressSegments = 0;
		m_FenbotWaypointTiles = DefaultWaypointTiles;
		m_FenbotPendingRejectedInputValid = false;
		m_FenbotPlaybackPending = false;
		m_FenbotAutoContinue = false;
		m_FenbotPlanner.ClearRejectedInitialInputs();
		m_vFenbotObservedPath.clear();
		m_vFenbotRenderPath.clear();
		m_FenbotRouteVisibleLength = 0.0f;
		m_FenbotRouteRenderInitialized = false;
		m_FenbotGoalCompleted = false;
		m_FenbotRetryAfterTick = 0;
	}
	if(m_vFenbotObservedPath.empty())
		m_vFenbotObservedPath.push_back(pStartCharacter->Core()->m_Pos);

	m_FenbotRecoveryPending = false;
	m_FenbotSegmentStartPathSize = m_vFenbotObservedPath.size();

	if(GameClient()->m_Menus.IsActive() || GameClient()->m_Chat.IsActive())
	{
		m_FenbotPlanner.Clear();
		m_FenbotSearchStartPending = true;
		return true;
	}
	m_FenbotSearchStartPending = false;

	const vec2 Goal = GoalMode == 0 ? vec2(0.0f, 0.0f) : m_FenbotRequestedGoal;
	std::vector<std::pair<vec2, vec2>> vGuideSegments;
	const size_t SegmentCount = m_vVortDrawSegments.size();
	const size_t SampleStep = std::max<size_t>(1, (SegmentCount + 23) / 24);
	for(size_t Index = 0; Index < SegmentCount; Index += SampleStep)
		vGuideSegments.emplace_back(m_vVortDrawSegments[Index].m_From, m_vVortDrawSegments[Index].m_To);
	if(SegmentCount > 0 && (SegmentCount - 1) % SampleStep != 0)
		vGuideSegments.emplace_back(m_vVortDrawSegments.back().m_From, m_vVortDrawSegments.back().m_To);

	// Freeze avoidance is global, not tied to a specific map name. The planner
	// will only allow egress from a freeze state it already started inside.
	const bool Started = m_FenbotPlanner.BeginSearch(GameClient()->m_PredictedWorld, ClientId,
		GoalMode, Goal, SearchMode, m_FenbotWaypointTiles, g_Config.m_ClFenbotAllowWeapons != 0, vGuideSegments, true);
	if(!Started)
	{
		m_FenbotRecoveryPending = false;
		m_FenbotRetryAfterTick = 0;
		return false;
	}
	m_FenbotCameraFollowRequested = true;
	if(m_FenbotPlanner.GoalReached(GameClient()->m_PredictedWorld, ClientId))
	{
		m_FenbotPlanner.CancelSearch();
		m_FenbotAutoContinue = false;
		m_FenbotRecoveryPending = false;
		m_FenbotGoalCompleted = true;
		m_FenbotCameraFollowRequested = false;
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
	if(m_FenbotSearchStartPending)
	{
		if(UiCapturesInput)
			return;
		m_FenbotSearchStartPending = false;
		if(StartFenbot(false))
			GameClient()->Echo("Fenbot: ESC закрыт. Постепенно строю голубой маршрут; тии не двигаю.");
		else
			GameClient()->Echo("Fenbot: не удалось начать поиск после закрытия меню.");
		return;
	}

	if(m_FenbotPlaybackPending)
	{
		if(UiCapturesInput)
			return;
		m_FenbotPlaybackPending = false;
		if(PlayFenbotRoute())
		{
			GameClient()->Echo("Fenbot: меню закрыто. Запускаю полный подготовленный маршрут.");
			return;
		}
		m_FenbotRecoveryPending = false;
		m_FenbotRetryAfterTick = 0;
		GameClient()->Echo("Fenbot: не удалось запустить ручной сегмент. Маршрут оставлен на экране.");
		return;
	}

	if(UiCapturesInput)
		return;

	if(m_FenbotRecoveryPending)
	{
		m_FenbotRecoveryPending = false;
		if(StartFenbot(false))
			GameClient()->Echo("Fenbot: фриз обнаружен. Перестраиваю маршрут безопасного выхода с текущей позиции.");
		else
			GameClient()->Echo("Fenbot: не удалось построить безопасный выход после фриза. Макро остановлено.");
		return;
	}

	if(!m_FenbotPlanner.AdvanceSearch())
		return;

	const int RouteTicks = (int)m_FenbotPlanner.MainRoute().size();
	m_FenbotAutoContinue = false;
	m_FenbotRecoveryPending = false;

	if(m_FenbotPlanner.Solved())
	{
		char aMessage[192];
		str_format(aMessage, sizeof(aMessage), "Fenbot: полный маршрут найден. %d тиков; проверено состояний: %d.",
			RouteTicks, m_FenbotPlanner.ExpandedNodes());
		GameClient()->Echo(aMessage);
	}
	else if(RouteTicks > 0)
	{
		char aMessage[192];
		str_format(aMessage, sizeof(aMessage), "Fenbot: сохранён частичный путь (%d тиков); конечная цель не достигнута.",
			RouteTicks);
		GameClient()->Echo(aMessage);
	}
}
void CControls::StopFenbot()
{
	m_FenbotCameraFollowRequested = false;
	m_FenbotAutoContinue = false;
	m_FenbotRecoveryPending = false;
	m_FenbotSearchStartPending = false;
	m_FenbotPlaybackPending = false;
	m_FenbotRetryAfterTick = 0;
	m_FenbotTargetPicking = false;
	if(m_FenbotPlanner.Searching())
		m_FenbotPlanner.CancelSearch();
	if(m_FenbotPlaybackActive && (m_MacroPlaying || m_MacroPlaybackLive))
		StopMacroRecording();
	m_FenbotPlaybackActive = false;
	m_FenbotPlaybackPositionOffsetValid = false;
	m_FenbotPlaybackFreezeTicks = 0;
}

bool CControls::CreateUniqueFenbotMacroName(const char *pBaseName, char *pName, unsigned NameSize) const
{
	if(!pBaseName || !pBaseName[0] || !pName || NameSize == 0 || std::strlen(pBaseName) > 80)
		return false;

	for(int Suffix = 1; Suffix <= 99999; ++Suffix)
	{
		std::snprintf(pName, NameSize, "%s_%03d", pBaseName, Suffix);
		if(std::strlen(pName) >= NameSize)
			return false;
		char aExistingPath[192];
		std::snprintf(aExistingPath, sizeof(aExistingPath), "macros/fenbot/%s.dmacro", pName);
		if(!Storage()->FileExists(aExistingPath, IStorage::TYPE_SAVE))
			return true;
	}
	return false;
}

bool CControls::SaveFenbotMacro(const char *pName, char *pSavedName, unsigned SavedNameSize)
{
	if(!pName || !pName[0] || m_FenbotPlanner.Searching() || m_MacroRecording ||
		m_MacroPlaying || m_MacroPlaybackLive || m_MacroPracticeActive)
		return false;
	if(std::strchr(pName, '/') || std::strchr(pName, '\\') || std::strstr(pName, ".."))
		return false;

	char aUniqueName[96];
	if(!CreateUniqueFenbotMacroName(pName, aUniqueName, sizeof(aUniqueName)) ||
		(pSavedName && (SavedNameSize == 0 || std::strlen(aUniqueName) >= SavedNameSize)))
		return false;
	if(pSavedName)
		str_copy(pSavedName, aUniqueName, SavedNameSize);

	char aMacroPath[256];
	std::snprintf(aMacroPath, sizeof(aMacroPath), "fenbot/%s", aUniqueName);

	const auto &vRoute = m_FenbotPlanner.Route(m_FenbotPlanner.SelectedRoute());
	const size_t RouteFrameCount = vRoute.size();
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
	const int Connection = std::clamp(m_FenbotConnection, 0, NUM_DUMMIES - 1);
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
		char aPartialName[96];
		char aPartialPath[112];
		if(!CreateUniqueFenbotMacroName("Partial", aPartialName, sizeof(aPartialName)))
			return false;
		std::snprintf(aPartialPath, sizeof(aPartialPath), "fenbot/%s", aPartialName);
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

		const bool Saved = SaveMacro(aPartialPath);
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
	if(m_FenbotPlanner.Searching() || m_FenbotPlanner.MainRoute().empty() ||
		m_MacroPlaying || m_MacroPlaybackLive || m_MacroRecording || m_MacroPracticeActive)
		return false;
	if(GameClient()->m_Chat.IsActive() || GameClient()->m_Menus.IsActive())
	{
		m_FenbotPlaybackPending = true;
		return true;
	}

	const int PreviousSelection = m_FenbotPlanner.SelectedRoute();
	if(!m_FenbotPlanner.SelectRoute(0))
		return false;
	const auto &vGeneratedRoute = m_FenbotPlanner.MainRoute();
	if(vGeneratedRoute.empty())
	{
		m_FenbotPlanner.SelectRoute(PreviousSelection);
		return false;
	}
	// Capture the exact route origin and goal before restoring the UI selection:
	// otherwise the cross-map offset could be measured from a different route.
	const vec2 GeneratedStartPosition = vGeneratedRoute.front().m_PrePosition;
	const vec2 GeneratedGoal = m_FenbotPlanner.Goal();
	char aGeneratedName[96];
	const bool Saved = SaveFenbotMacro("Generated", aGeneratedName, sizeof(aGeneratedName));
	m_FenbotPlanner.SelectRoute(PreviousSelection);
	if(!Saved)
		return false;

	const int Connection = std::clamp(m_FenbotConnection, 0, NUM_DUMMIES - 1);
	const int ClientId = GameClient()->m_aLocalIds[Connection];
	CCharacter *pCharacter = ClientId >= 0 ? GameClient()->m_PredictedWorld.GetCharacterById(ClientId) : nullptr;
	if(!pCharacter)
		return false;

	// Fenbot macros are input routes. Their recorded map coordinates are a
	// reference origin, not an absolute spawn requirement: translate validation
	// by the offset from the exact route that was saved above.
	m_FenbotPlaybackPositionOffset = pCharacter->Core()->m_Pos - GeneratedStartPosition;
	m_FenbotPlaybackPositionOffsetValid = true;
	m_FenbotSegmentStartPathSize = m_vFenbotObservedPath.size();
	m_FenbotSegmentStartPosition = pCharacter->Core()->m_Pos;
	m_FenbotSegmentStartGoalDistance = distance(GeneratedGoal, m_FenbotSegmentStartPosition);
	m_FenbotRetryAfterTick = 0;
	const int PreviousDummy = g_Config.m_ClDummy;
	g_Config.m_ClDummy = Connection;
	char aGeneratedPath[112];
	std::snprintf(aGeneratedPath, sizeof(aGeneratedPath), "fenbot/%s", aGeneratedName);
	if(!PlayMacro(aGeneratedPath))
	{
		g_Config.m_ClDummy = PreviousDummy;
		return false;
	}

	const int SearchMode = std::clamp(g_Config.m_ClFenbotSearchMode, 0, 2);
	m_MacroPlaybackRate = SearchMode == 0 ? 150 : (SearchMode == 1 ? 75 : 25);
	m_FenbotPlaybackFreezeTicks = 0;
	char aRateMessage[144];
	str_format(aRateMessage, sizeof(aRateMessage),
		"Fenbot: режим %d макро-тиков/с; live-физика сервера %d тиков/с.",
		m_MacroPlaybackRate, std::min(m_MacroPlaybackRate, (int)SERVER_TICK_SPEED));
	GameClient()->Echo(aRateMessage);
	m_FenbotPlaybackActive = true;
	m_FenbotCameraFollowRequested = true;
	m_FenbotAutoContinue = false;
	m_FenbotRecoveryPending = false;
	return true;
}

bool CControls::ValidateFenbotPlaybackFrame(int FrameIndex)
{
	if(!m_FenbotPlaybackActive || FrameIndex < 0 || FrameIndex >= (int)m_vMacroFrames.size())
		return true;

	const SMacroFrame &Frame = m_vMacroFrames[FrameIndex];
	if(!Frame.m_HasPrecisePhysicsState)
		return true;

	const int Connection = std::clamp(m_MacroPlaybackDummy, 0, NUM_DUMMIES - 1);
	const int ClientId = GameClient()->m_aLocalIds[Connection];
	CCharacter *pCharacter = ClientId >= 0 ? GameClient()->m_PredictedWorld.GetCharacterById(ClientId) : nullptr;
	const bool FreezeTimerActive = pCharacter && (pCharacter->m_FreezeTime > 0 || pCharacter->m_FrozenLastTick);
	const bool DeepOrLiveFrozen = pCharacter && (pCharacter->Core()->m_DeepFrozen || pCharacter->Core()->m_LiveFrozen);
	const bool ExpectedFrozen = Frame.m_PreFreezeTime > 0 || Frame.m_PreFrozenLastTick;
	m_FenbotPlaybackFreezeTicks = FreezeTimerActive ? m_FenbotPlaybackFreezeTicks + 1 : 0;
	const bool Frozen = DeepOrLiveFrozen || (FreezeTimerActive && !ExpectedFrozen);
	const bool DeepSearch = g_Config.m_ClFenbotSearchMode == 2;
	const vec2 ExpectedPosition = Frame.m_PrePosition +
		(m_FenbotPlaybackPositionOffsetValid ? m_FenbotPlaybackPositionOffset : vec2(0.0f, 0.0f));
	const float PositionMismatch = pCharacter ? distance(pCharacter->Core()->m_Pos, ExpectedPosition) : 0.0f;
	const float VelocityMismatch = pCharacter ? distance(pCharacter->Core()->m_Vel, Frame.m_PreVelocity) : 0.0f;
	const bool SeverePhysicsMismatch = !DeepSearch && pCharacter && PositionMismatch > 96.0f && VelocityMismatch > 48.0f;

	if(pCharacter && !Frozen && !SeverePhysicsMismatch)
		return true;

	m_FenbotPlanner.TruncateMainRoute((size_t)FrameIndex);
	m_MacroDisplayedTick = FrameIndex;
	// Keep every position that was actually reached safely. A new plan starts
	// from the current world state; truncating this path to the previous segment
	// origin made rollback look like only a few pixels of progress.
	m_FenbotAutoContinue = false;
	m_FenbotRecoveryPending = false;
	StopMacroRecording();
	m_FenbotPlaybackActive = false;
	m_FenbotPlaybackPositionOffsetValid = false;
	m_FenbotRecoveryPending = FreezeTimerActive && !DeepOrLiveFrozen && pCharacter;
	if(Frozen)
		GameClient()->Echo("Fenbot: неожиданный фриз. Макро остановлено; ищу безопасный выход с текущей позиции.");
	else if(!pCharacter)
		GameClient()->Echo("Fenbot: персонаж недоступен. Запуск остановлен; маршрут сохранён на экране.");
	else
		GameClient()->Echo("Fenbot: сильное расхождение физики. Запуск остановлен без отката и перестройки маршрута.");
	return false;
}

bool CControls::FenbotCameraTarget(vec2 &Target) const
{
	if(!m_FenbotCameraFollowRequested || !g_Config.m_ClFenbotCameraFollow)
		return false;

	const bool Active = m_FenbotPlanner.Searching() || m_FenbotPlanner.HasRoutes() || m_FenbotPlaybackActive;
	if(!Active)
		return false;

	// Follow the live end of the blue route line, not the final point that may
	// be many screens ahead before the line has been revealed.
	if(!m_vFenbotRenderPath.empty())
	{
		Target = m_vFenbotRenderPath.front();
		float RemainingLength = std::max(0.0f, m_FenbotRouteVisibleLength);
		for(size_t Index = 1; Index < m_vFenbotRenderPath.size(); ++Index)
		{
			const vec2 From = m_vFenbotRenderPath[Index - 1];
			const vec2 To = m_vFenbotRenderPath[Index];
			const float SegmentLength = distance(From, To);
			if(SegmentLength <= 0.001f)
				continue;
			if(RemainingLength >= SegmentLength)
			{
				Target = To;
				RemainingLength -= SegmentLength;
			}
			else
			{
				Target = From + (To - From) * (RemainingLength / SegmentLength);
				break;
			}
		}
		return true;
	}

	const auto &vRoute = m_FenbotPlanner.MainRoute();
	if(!vRoute.empty())
		Target = vRoute.front().m_PrePosition;
	else if(m_FenbotPlanner.Searching())
		Target = m_FenbotPlanner.CurrentSearchPosition();
	else
		return false;
	return true;
}

void CControls::RenderFenbotRoutes()
{
	if(Client()->State() != IClient::STATE_ONLINE && Client()->State() != IClient::STATE_DEMOPLAYBACK)
		return;

	constexpr size_t MaxDrawPoints = 4096;
	constexpr size_t PrefixDrawPoints = 1024;
	constexpr size_t MaxGuideDrawPoints = 1024;
	static thread_local std::vector<vec2> s_vTargetPath;
	static thread_local std::vector<vec2> s_vVisiblePath;
	static thread_local std::vector<vec2> s_vGuidePath;
	auto &vTargetPath = s_vTargetPath;
	auto &vVisiblePath = s_vVisiblePath;
	auto &vGuidePath = s_vGuidePath;
	vTargetPath.clear();
	vVisiblePath.clear();
	vGuidePath.clear();
	if(vTargetPath.capacity() < MaxDrawPoints)
		vTargetPath.reserve(MaxDrawPoints);
	if(vVisiblePath.capacity() < MaxDrawPoints)
		vVisiblePath.reserve(MaxDrawPoints);

	const bool ShowPlannedSegment = m_FenbotPlanner.Searching() || m_FenbotPlanner.HasRoutes() || m_FenbotPlaybackActive;
	size_t PrefixCount = m_vFenbotObservedPath.size();
	if(ShowPlannedSegment)
		PrefixCount = std::min(m_FenbotSegmentStartPathSize, m_vFenbotObservedPath.size());

	auto AppendObservedPath = [&](size_t Count, size_t Budget) {
		if(Count == 0 || Budget == 0)
			return;
		const size_t StartSize = vTargetPath.size();
		const size_t Step = std::max<size_t>(1, (Count + Budget - 1) / Budget);
		for(size_t Index = 0; Index < Count && vTargetPath.size() - StartSize < Budget; Index += Step)
		{
			const vec2 Position = m_vFenbotObservedPath[Index];
			if(vTargetPath.empty() || distance(vTargetPath.back(), Position) >= 0.25f)
				vTargetPath.push_back(Position);
		}
		const vec2 LastPosition = m_vFenbotObservedPath[Count - 1];
		if(vTargetPath.empty() || distance(vTargetPath.back(), LastPosition) >= 0.25f)
		{
			if(vTargetPath.size() - StartSize < Budget)
				vTargetPath.push_back(LastPosition);
			else
				vTargetPath.back() = LastPosition;
		}
	};
	AppendObservedPath(PrefixCount, ShowPlannedSegment ? PrefixDrawPoints : MaxDrawPoints);

	if(ShowPlannedSegment)
	{
		const auto &vRoute = m_FenbotPlanner.MainRoute();
		if(!vRoute.empty())
		{
			const vec2 RouteStart = vRoute.front().m_PrePosition;
			if(vTargetPath.empty() || distance(vTargetPath.back(), RouteStart) > 0.25f)
				vTargetPath.push_back(RouteStart);
			const size_t VisibleFrames = m_FenbotPlaybackActive ?
				std::min(vRoute.size(), (size_t)std::max(0, m_MacroDisplayedTick)) : vRoute.size();
			const size_t RouteBudget = vTargetPath.size() < MaxDrawPoints ?
				MaxDrawPoints - vTargetPath.size() : 0;
			if(VisibleFrames > 0 && RouteBudget > 0)
			{
				const size_t Step = std::max<size_t>(1, (VisibleFrames + RouteBudget - 1) / RouteBudget);
				const size_t StartSize = vTargetPath.size();
				for(size_t Index = 0; Index < VisibleFrames && vTargetPath.size() - StartSize < RouteBudget; Index += Step)
				{
					const vec2 Position = vRoute[Index].m_Position;
					if(vTargetPath.empty() || distance(vTargetPath.back(), Position) >= 0.25f)
						vTargetPath.push_back(Position);
				}
				const vec2 LastPosition = vRoute[VisibleFrames - 1].m_Position;
				if(vTargetPath.empty() || distance(vTargetPath.back(), LastPosition) >= 0.25f)
				{
					if(vTargetPath.size() - StartSize < RouteBudget)
						vTargetPath.push_back(LastPosition);
					else
						vTargetPath.back() = LastPosition;
				}
			}
		}
	}

	auto PolylineLength = [](const std::vector<vec2> &vPoints) {
		float Total = 0.0f;
		for(size_t Index = 1; Index < vPoints.size(); ++Index)
			Total += distance(vPoints[Index - 1], vPoints[Index]);
		return Total;
	};
	auto PointAtLength = [](const std::vector<vec2> &vPoints, float ArcLength,
		size_t &SegmentIndex, float &SegmentStart) {
		if(vPoints.empty())
			return vec2(0.0f, 0.0f);
		while(SegmentIndex + 1 < vPoints.size())
		{
			const vec2 From = vPoints[SegmentIndex];
			const vec2 To = vPoints[SegmentIndex + 1];
			const float SegmentLength = distance(From, To);
			if(SegmentLength <= 0.001f)
			{
				++SegmentIndex;
				continue;
			}
			if(ArcLength <= SegmentStart + SegmentLength)
			{
				const float Amount = std::clamp((ArcLength - SegmentStart) / SegmentLength, 0.0f, 1.0f);
				return From + (To - From) * Amount;
			}
			SegmentStart += SegmentLength;
			++SegmentIndex;
		}
		return vPoints.back();
	};

	const float CurrentPathLength = PolylineLength(m_vFenbotRenderPath);
	const float TargetPathLength = PolylineLength(vTargetPath);
	float SharedPathLength = 0.0f;
	if(!m_vFenbotRenderPath.empty() && !vTargetPath.empty())
	{
		const float CompareLength = std::min(CurrentPathLength, TargetPathLength);
		size_t CurrentSegment = 0;
		size_t TargetSegment = 0;
		float CurrentSegmentStart = 0.0f;
		float TargetSegmentStart = 0.0f;
		for(float SampleLength = 0.0f;;)
		{
			const vec2 CurrentPoint = PointAtLength(m_vFenbotRenderPath, SampleLength,
				CurrentSegment, CurrentSegmentStart);
			const vec2 TargetPoint = PointAtLength(vTargetPath, SampleLength,
				TargetSegment, TargetSegmentStart);
			if(distance(CurrentPoint, TargetPoint) > 2.5f)
				break;
			SharedPathLength = SampleLength;
			if(SampleLength >= CompareLength)
				break;
			SampleLength = std::min(SampleLength + 8.0f, CompareLength);
		}
	}

	float TargetVisibleLength = TargetPathLength;
	bool ReplacePathAfterRetraction = false;
	if(!m_FenbotRouteRenderInitialized)
	{
		m_vFenbotRenderPath = vTargetPath;
		m_FenbotRouteVisibleLength = 0.0f;
		m_FenbotRouteRenderInitialized = true;
	}
	else if(CurrentPathLength <= SharedPathLength + 1.0f)
	{
		const bool GeometryChanged = m_vFenbotRenderPath.size() != vTargetPath.size() ||
			(!vTargetPath.empty() && (m_vFenbotRenderPath.empty() ||
			 distance(m_vFenbotRenderPath.back(), vTargetPath.back()) > 0.1f));
		if(GeometryChanged)
			m_vFenbotRenderPath = vTargetPath;
	}
	else
	{
		TargetVisibleLength = TargetPathLength <= SharedPathLength + 1.0f ?
			TargetPathLength : SharedPathLength;
		ReplacePathAfterRetraction = true;
	}

	const float DeltaTime = std::clamp(Client()->RenderFrameTime(), 0.0f, 0.05f);
	const float RevealSpeed = 2400.0f;
	const float RetractSpeed = 2100.0f;
	if(m_FenbotRouteVisibleLength < TargetVisibleLength)
		m_FenbotRouteVisibleLength = std::min(TargetVisibleLength,
			m_FenbotRouteVisibleLength + RevealSpeed * DeltaTime);
	else if(m_FenbotRouteVisibleLength > TargetVisibleLength)
		m_FenbotRouteVisibleLength = std::max(TargetVisibleLength,
			m_FenbotRouteVisibleLength - RetractSpeed * DeltaTime);

	if(ReplacePathAfterRetraction && m_FenbotRouteVisibleLength <= TargetVisibleLength + 4.0f)
	{
		m_vFenbotRenderPath = vTargetPath;
		m_FenbotRouteVisibleLength = std::min(m_FenbotRouteVisibleLength, TargetPathLength);
	}
	m_FenbotRouteVisibleLength = std::clamp(m_FenbotRouteVisibleLength, 0.0f,
		PolylineLength(m_vFenbotRenderPath));

	if(m_FenbotRouteVisibleLength > 0.0f && !m_vFenbotRenderPath.empty())
	{
		vVisiblePath.push_back(m_vFenbotRenderPath.front());
		float RemainingLength = m_FenbotRouteVisibleLength;
		for(size_t Index = 1; Index < m_vFenbotRenderPath.size() && RemainingLength > 0.0f; ++Index)
		{
			const vec2 From = m_vFenbotRenderPath[Index - 1];
			const vec2 To = m_vFenbotRenderPath[Index];
			const float SegmentLength = distance(From, To);
			if(SegmentLength <= 0.001f)
				continue;
			if(RemainingLength >= SegmentLength)
			{
				vVisiblePath.push_back(To);
				RemainingLength -= SegmentLength;
			}
			else
			{
				vVisiblePath.push_back(From + (To - From) * (RemainingLength / SegmentLength));
				break;
			}
		}
	}

	const CScreenRect RouteScreen = Graphics()->GetScreen();
	const vec2 RouteWorldSize = RouteScreen.Size();
	const float RouteScreenWidth = (float)Graphics()->ScreenWidth();
	const float RouteScreenHeight = (float)Graphics()->ScreenHeight();
	const float WorldUnitsPerPixel = RouteScreenWidth > 0.0f && RouteScreenHeight > 0.0f &&
		RouteWorldSize.x > 0.0f && RouteWorldSize.y > 0.0f ?
		std::max(RouteWorldSize.x / RouteScreenWidth, RouteWorldSize.y / RouteScreenHeight) : 1.0f;
	auto DrawPolyline = [&](const std::vector<vec2> &vPoints, float Red, float Green, float Blue, float WidthPixels, float Alpha) {
		if(vPoints.size() < 2)
			return;
		static thread_local std::vector<IGraphics::CFreeformItem> s_vRibbon;
		auto &vRibbon = s_vRibbon;
		vRibbon.clear();
		if(vRibbon.capacity() < vPoints.size() - 1)
			vRibbon.reserve(vPoints.size() - 1);
		const float HalfWidth = WidthPixels * WorldUnitsPerPixel * 0.5f;
		for(size_t Index = 1; Index < vPoints.size(); ++Index)
		{
			const vec2 From = vPoints[Index - 1];
			const vec2 To = vPoints[Index];
			const vec2 Delta = To - From;
			const float SegmentLength = length(Delta);
			if(SegmentLength < 0.1f)
				continue;
			const vec2 Normal(-Delta.y / SegmentLength, Delta.x / SegmentLength);
			const vec2 Offset = Normal * HalfWidth;
			vRibbon.emplace_back(From + Offset, To + Offset, From - Offset, To - Offset);
		}
		if(vRibbon.empty())
			return;
		Graphics()->TextureClear();
		Graphics()->QuadsBegin();
		Graphics()->SetColor(Red, Green, Blue, Alpha);
		Graphics()->QuadsDrawFreeform(vRibbon.data(), (int)vRibbon.size());
		Graphics()->QuadsEnd();
		Graphics()->SetColor(1.0f, 1.0f, 1.0f, 1.0f);
	};
	const auto &vGuideSegments = m_FenbotPlanner.GuideRenderSegments();
	const size_t GuideStep = std::max<size_t>(1, (vGuideSegments.size() + MaxGuideDrawPoints - 1) / MaxGuideDrawPoints);
	if(vGuidePath.capacity() < MaxGuideDrawPoints * 2)
		vGuidePath.reserve(MaxGuideDrawPoints * 2);
	for(size_t Index = 0; Index < vGuideSegments.size(); Index += GuideStep)
	{
		const auto &Segment = vGuideSegments[Index];
		if(vGuidePath.empty() || distance(vGuidePath.back(), Segment.first) > 1.0f)
			vGuidePath.push_back(Segment.first);
		if(vGuidePath.empty() || distance(vGuidePath.back(), Segment.second) > 1.0f)
			vGuidePath.push_back(Segment.second);
	}
	if(!vGuideSegments.empty() && !vGuidePath.empty() &&
		distance(vGuidePath.back(), vGuideSegments.back().second) > 1.0f)
		vGuidePath.push_back(vGuideSegments.back().second);

	DrawPolyline(vGuidePath, 0.035f, 0.20f, 0.43f, 1.15f, 0.70f);
	DrawPolyline(vVisiblePath, 0.14f, 0.65f, 1.0f, 2.65f, 0.96f);

	// Keep the alternate difficult-section data for route selection and saving,
	// but do not draw its red overlay on the playfield.

	if(m_FenbotRequestedGoalValid && g_Config.m_ClFenbotGoalMode != 0)
	{
		const CScreenRect WorldScreen = Graphics()->GetScreen();
		const vec2 WorldSize = WorldScreen.Size();
		const float ScreenWidth = (float)Graphics()->ScreenWidth();
		const float ScreenHeight = (float)Graphics()->ScreenHeight();
		if(WorldSize.x > 0.001f && WorldSize.y > 0.001f && ScreenWidth > 0.0f && ScreenHeight > 0.0f)
		{
			vec2 ScreenPosition(
				(m_FenbotRequestedGoal.x - WorldScreen.m_TopLeft.x) * ScreenWidth / WorldSize.x,
				(m_FenbotRequestedGoal.y - WorldScreen.m_TopLeft.y) * ScreenHeight / WorldSize.y);
			const float HalfSize = 9.0f;
			ScreenPosition.x = std::clamp(ScreenPosition.x, HalfSize + 2.0f, ScreenWidth - HalfSize - 2.0f);
			ScreenPosition.y = std::clamp(ScreenPosition.y, HalfSize + 2.0f, ScreenHeight - HalfSize - 2.0f);

			const CScreenRect PreviousScreen = Graphics()->GetScreen();
			Graphics()->MapScreenToSize(ScreenWidth, ScreenHeight);
			IGraphics::CQuadItem Shadow(ScreenPosition.x - 10.0f, ScreenPosition.y - 10.0f, 20.0f, 20.0f);
			IGraphics::CQuadItem Border(ScreenPosition.x - 8.0f, ScreenPosition.y - 8.0f, 16.0f, 16.0f);
			IGraphics::CQuadItem Square(ScreenPosition.x - 5.0f, ScreenPosition.y - 5.0f, 10.0f, 10.0f);
			Graphics()->TextureClear();
			Graphics()->QuadsBegin();
			Graphics()->SetColor(0.01f, 0.015f, 0.025f, 1.0f);
			Graphics()->QuadsDrawTL(&Shadow, 1);
			Graphics()->SetColor(1.0f, 1.0f, 1.0f, 1.0f);
			Graphics()->QuadsDrawTL(&Border, 1);
			Graphics()->SetColor(1.0f, 0.10f, 0.07f, 1.0f);
			Graphics()->QuadsDrawTL(&Square, 1);
			Graphics()->QuadsEnd();
			Graphics()->SetColor(1.0f, 1.0f, 1.0f, 1.0f);
			Graphics()->MapScreen(PreviousScreen);
		}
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
	char aSavedName[96];
	if(!pSelf->SaveFenbotMacro(pName, aSavedName, sizeof(aSavedName)))
		pSelf->GameClient()->Echo("Fenbot: нечего сохранить или выбранный участок пуст.");
	else
	{
		char aMessage[160];
		std::snprintf(aMessage, sizeof(aMessage), "Fenbot: сохранено как fenbot/%s.", aSavedName);
		pSelf->GameClient()->Echo(aMessage);
	}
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
