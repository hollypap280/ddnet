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
		m_FenbotAutoContinue = false;
		m_FenbotPlanner.ClearRejectedInitialInputs();
		m_vFenbotObservedPath.clear();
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
	const size_t SampleStep = std::max<size_t>(1, (SegmentCount + 63) / 64);
	for(size_t Index = 0; Index < SegmentCount; Index += SampleStep)
		vGuideSegments.emplace_back(m_vVortDrawSegments[Index].m_From, m_vVortDrawSegments[Index].m_To);
	if(SegmentCount > 0 && (SegmentCount - 1) % SampleStep != 0)
		vGuideSegments.emplace_back(m_vVortDrawSegments.back().m_From, m_vVortDrawSegments.back().m_To);

	const bool Started = m_FenbotPlanner.BeginSearch(GameClient()->m_PredictedWorld, ClientId,
		GoalMode, Goal, SearchMode, m_FenbotWaypointTiles, g_Config.m_ClFenbotAllowWeapons != 0, vGuideSegments);
	if(!Started)
	{
		m_FenbotRecoveryPending = false;
		m_FenbotRetryAfterTick = 0;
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

	if(!m_FenbotPlanner.AdvanceSearch())
		return;

	const int RouteTicks = (int)m_FenbotPlanner.MainRoute().size();
	m_FenbotAutoContinue = false;
	m_FenbotRecoveryPending = false;

	char aMessage[192];
	if(m_FenbotPlanner.Solved())
		str_format(aMessage, sizeof(aMessage), "Fenbot: полный маршрут найден. %d тиков; проверено состояний: %d.",
			RouteTicks, m_FenbotPlanner.ExpandedNodes());
	else if(RouteTicks > 0)
		str_format(aMessage, sizeof(aMessage), "Fenbot: сохранён частичный путь (%d тиков); конечная цель не достигнута.",
			RouteTicks);
	else if(m_FenbotPlanner.SearchBudgetReached())
		str_copy(aMessage, "Fenbot: лимит поиска достигнут; безопасный маршрут не найден.");
	else
		str_copy(aMessage, "Fenbot: безопасный маршрут не найден.");
	GameClient()->Echo(aMessage);
}
void CControls::StopFenbot()
{
	m_FenbotFreezeWaitStartTick = -1;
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
	m_FenbotFreezeWaitStartTick = -1;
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

	m_FenbotPlaybackActive = true;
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
	const bool Frozen = FreezeTimerActive || DeepOrLiveFrozen;
	const bool DeepSearch = g_Config.m_ClFenbotSearchMode == 2;
	const bool ResumingAfterFreeze = m_FenbotFreezeWaitStartTick >= 0;
	const vec2 ExpectedPosition = Frame.m_PrePosition +
		(m_FenbotPlaybackPositionOffsetValid ? m_FenbotPlaybackPositionOffset : vec2(0.0f, 0.0f));
	const float PositionMismatch = pCharacter ? distance(pCharacter->Core()->m_Pos, ExpectedPosition) : 0.0f;
	const int CurrentMacroTick = MacroPlaybackClockTick();
	if(Frozen)
	{
		if(m_FenbotFreezeWaitStartTick < 0)
		{
			m_FenbotFreezeWaitStartTick = CurrentMacroTick;
			GameClient()->Echo("Fenbot: персонаж заморожен. Отпускаю управление и жду до 3 секунд разморозки.");
		}
		if(CurrentMacroTick - m_FenbotFreezeWaitStartTick <= SERVER_TICK_SPEED * 3 + 2)
		{
			// Keep the same macro frame pending while the normal freeze timer runs.
			// Neutralize both local tees so no stale movement, hook or fire remains held.
			for(int Tee = 0; Tee < NUM_DUMMIES; ++Tee)
			{
				CNetObj_PlayerInput &Input = m_aInputData[Tee];
				Input.m_Direction = 0;
				Input.m_Jump = 0;
				Input.m_Hook = 0;
				Input.m_WantedWeapon = 0;
				if(Input.m_Fire & 1)
					++Input.m_Fire;
				if(Input.m_NextWeapon & 1)
					++Input.m_NextWeapon;
				if(Input.m_PrevWeapon & 1)
					++Input.m_PrevWeapon;
				Input.m_Fire &= INPUT_STATE_MASK;
				Input.m_NextWeapon &= INPUT_STATE_MASK;
				Input.m_PrevWeapon &= INPUT_STATE_MASK;
				m_aInputDirectionLeft[Tee] = false;
				m_aInputDirectionRight[Tee] = false;
				m_aManualHook[Tee] = false;
			}
			GameClient()->m_DummyInput = m_aInputData[1];
			GameClient()->m_DummyFire = 0;
			// Freeze pauses the macro clock as well as its current frame. Without
			// rebasing here, the accumulated tick debt would flush several frames
			// in one callback immediately after the tee unfreezes.
			m_MacroPlaybackLastTick = CurrentMacroTick;
			m_MacroPlaybackLastInputSendTick = CurrentMacroTick;
			m_MacroPlaybackSendAccumulator = 0;
			m_MacroPracticeAccumulator = 0;
			m_MacroPracticePhysicsRemainder = 0;
			return false;
		}
	}
	else if(ResumingAfterFreeze)
	{
		m_FenbotFreezeWaitStartTick = -1;
		GameClient()->Echo("Fenbot: разморозка завершилась. Продолжаю маршрут с сохранённого тика.");
		// A normal freeze may cancel accumulated velocity. Resume from the same
		// planned position instead of rejecting the route solely for that change.
		if(pCharacter && PositionMismatch <= 96.0f)
			return true;
	}
	const float VelocityMismatch = pCharacter ? distance(pCharacter->Core()->m_Vel, Frame.m_PreVelocity) : 0.0f;
	const bool SeverePhysicsMismatch = !DeepSearch && pCharacter && PositionMismatch > 96.0f && VelocityMismatch > 48.0f;

	if(pCharacter && !Frozen && !SeverePhysicsMismatch)
		return true;

	m_FenbotPlanner.TruncateMainRoute((size_t)FrameIndex);
	m_MacroDisplayedTick = FrameIndex;
	if(m_vFenbotObservedPath.size() > m_FenbotSegmentStartPathSize)
		m_vFenbotObservedPath.resize(m_FenbotSegmentStartPathSize);
	m_FenbotAutoContinue = false;
	m_FenbotRecoveryPending = false;
	StopMacroRecording();
	m_FenbotPlaybackActive = false;
	m_FenbotPlaybackPositionOffsetValid = false;
	if(Frozen)
	{
		m_FenbotFreezeWaitStartTick = -1;
		GameClient()->Echo("Fenbot: фриз не закончился за 3 секунды. Запуск остановлен; проверенный участок маршрута сохранён.");
	}
	else if(!pCharacter)
		GameClient()->Echo("Fenbot: персонаж недоступен. Запуск остановлен; маршрут сохранён на экране.");
	else
		GameClient()->Echo("Fenbot: сильное расхождение физики. Запуск остановлен без отката и перестройки маршрута.");
	return false;
}

void CControls::RenderFenbotRoutes()
{
	if(Client()->State() != IClient::STATE_ONLINE && Client()->State() != IClient::STATE_DEMOPLAYBACK)
		return;

	// The macro keeps every exact tick. Only the visual line is decimated so a
	// very long route cannot allocate hundreds of thousands of GPU line items.
	constexpr size_t MaxDrawPoints = 8192;
	constexpr size_t PrefixDrawPoints = 2048;
	std::vector<vec2> vDisplayPath;
	vDisplayPath.reserve(MaxDrawPoints);
	const bool ShowPlannedSegment = m_FenbotPlanner.Searching() || m_FenbotPlanner.HasRoutes() || m_FenbotPlaybackActive;
	size_t PrefixCount = m_vFenbotObservedPath.size();
	if(ShowPlannedSegment)
		PrefixCount = std::min(m_FenbotSegmentStartPathSize, m_vFenbotObservedPath.size());

	auto AppendObservedPath = [&](size_t Count, size_t Budget) {
		if(Count == 0 || Budget == 0)
			return;
		const size_t StartSize = vDisplayPath.size();
		const size_t Step = std::max<size_t>(1, (Count + Budget - 1) / Budget);
		for(size_t Index = 0; Index < Count && vDisplayPath.size() - StartSize < Budget; Index += Step)
		{
			const vec2 Position = m_vFenbotObservedPath[Index];
			if(vDisplayPath.empty() || distance(vDisplayPath.back(), Position) >= 1.0f)
				vDisplayPath.push_back(Position);
		}
		const vec2 LastPosition = m_vFenbotObservedPath[Count - 1];
		if(vDisplayPath.empty() || distance(vDisplayPath.back(), LastPosition) >= 1.0f)
		{
			if(vDisplayPath.size() - StartSize < Budget)
				vDisplayPath.push_back(LastPosition);
			else
				vDisplayPath.back() = LastPosition;
		}
	};
	AppendObservedPath(PrefixCount, ShowPlannedSegment ? PrefixDrawPoints : MaxDrawPoints);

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
			const size_t RouteBudget = MaxDrawPoints - vDisplayPath.size();
			if(VisibleFrames > 0 && RouteBudget > 0)
			{
				const size_t Step = std::max<size_t>(1, (VisibleFrames + RouteBudget - 1) / RouteBudget);
				const size_t StartSize = vDisplayPath.size();
				for(size_t Index = 0; Index < VisibleFrames && vDisplayPath.size() - StartSize < RouteBudget; Index += Step)
				{
					const vec2 Position = vRoute[Index].m_Position;
					if(vDisplayPath.empty() || distance(vDisplayPath.back(), Position) >= 1.0f)
						vDisplayPath.push_back(Position);
				}
				const vec2 LastPosition = vRoute[VisibleFrames - 1].m_Position;
				if(vDisplayPath.empty() || distance(vDisplayPath.back(), LastPosition) >= 1.0f)
				{
					if(vDisplayPath.size() - StartSize < RouteBudget)
						vDisplayPath.push_back(LastPosition);
					else
						vDisplayPath.back() = LastPosition;
				}
			}
		}
	}

	auto DrawPolyline = [&](const std::vector<vec2> &vPoints, float Red, float Green, float Blue) {
		if(vPoints.size() < 2)
			return;
		std::vector<IGraphics::CLineItem> vLines;
		vLines.reserve(vPoints.size() - 1);
		for(size_t Index = 1; Index < vPoints.size(); ++Index)
			vLines.emplace_back(vPoints[Index - 1], vPoints[Index]);
		Graphics()->LinesBegin();
		Graphics()->SetColor(Red, Green, Blue, 1.0f);
		Graphics()->LinesDraw(vLines.data(), vLines.size());
		Graphics()->LinesEnd();
		Graphics()->SetColor(1.0f, 1.0f, 1.0f, 1.0f);
	};
	DrawPolyline(vDisplayPath, 0.16f, 0.68f, 1.0f);

	if(m_FenbotPlanner.Searching() || m_FenbotPlaybackActive)
	{
		const vec2 ProgressPosition = m_FenbotPlaybackActive && !vDisplayPath.empty() ?
			vDisplayPath.back() : m_FenbotPlanner.CurrentSearchPosition();
		const CScreenRect WorldScreen = Graphics()->GetScreen();
		const vec2 WorldSize = WorldScreen.Size();
		const float ScreenWidth = (float)Graphics()->ScreenWidth();
		const float ScreenHeight = (float)Graphics()->ScreenHeight();
		if(WorldSize.x > 0.001f && WorldSize.y > 0.001f && ScreenWidth > 0.0f && ScreenHeight > 0.0f)
		{
			vec2 ScreenPosition(
				(ProgressPosition.x - WorldScreen.m_TopLeft.x) * ScreenWidth / WorldSize.x,
				(ProgressPosition.y - WorldScreen.m_TopLeft.y) * ScreenHeight / WorldSize.y);
			const float HalfSize = 12.0f;
			ScreenPosition.x = std::clamp(ScreenPosition.x, HalfSize + 2.0f, ScreenWidth - HalfSize - 2.0f);
			ScreenPosition.y = std::clamp(ScreenPosition.y, HalfSize + 2.0f, ScreenHeight - HalfSize - 2.0f);

			const CScreenRect PreviousScreen = Graphics()->GetScreen();
			Graphics()->MapScreenToSize(ScreenWidth, ScreenHeight);
			IGraphics::CQuadItem Shadow(ScreenPosition.x - 12.0f, ScreenPosition.y - 12.0f, 24.0f, 24.0f);
			IGraphics::CQuadItem Glow(ScreenPosition.x - 8.0f, ScreenPosition.y - 8.0f, 16.0f, 16.0f);
			IGraphics::CQuadItem Core(ScreenPosition.x - 4.0f, ScreenPosition.y - 4.0f, 8.0f, 8.0f);
			Graphics()->TextureClear();
			Graphics()->QuadsBegin();
			Graphics()->SetColor(0.015f, 0.07f, 0.16f, 0.88f);
			Graphics()->QuadsDrawTL(&Shadow, 1);
			Graphics()->SetColor(0.10f, 0.62f, 1.0f, 0.95f);
			Graphics()->QuadsDrawTL(&Glow, 1);
			Graphics()->SetColor(0.72f, 0.95f, 1.0f, 1.0f);
			Graphics()->QuadsDrawTL(&Core, 1);
			Graphics()->QuadsEnd();
			Graphics()->SetColor(1.0f, 1.0f, 1.0f, 1.0f);
			Graphics()->MapScreen(PreviousScreen);
		}
	}

	const auto &vChallengeRoute = m_FenbotPlanner.ChallengeRoute();
	if(vChallengeRoute.size() >= 2)
	{
		std::vector<vec2> vChallengePath;
		vChallengePath.reserve(vChallengeRoute.size());
		for(const SFenbotFrame &Frame : vChallengeRoute)
			vChallengePath.push_back(Frame.m_Position);
		DrawPolyline(vChallengePath, 1.0f, 0.16f, 0.16f);
	}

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
