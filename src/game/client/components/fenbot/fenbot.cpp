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
#include <cstdlib>
#include <utility>

void CControls::LoadFenbotCheckpoints()
{
	if(m_FenbotCheckpointsLoaded)
		return;
	m_FenbotCheckpointsLoaded = true;
	m_FenbotCheckpointCount = 0;
	char aSerialized[sizeof(g_Config.m_ClFenbotPoints)];
	str_copy(aSerialized, g_Config.m_ClFenbotPoints);
	char *pCurrent = aSerialized;
	while(*pCurrent && m_FenbotCheckpointCount < MAX_FENBOT_CHECKPOINTS)
	{
		char *pEnd = nullptr;
		const long X = std::strtol(pCurrent, &pEnd, 10);
		if(pEnd == pCurrent || *pEnd != ',')
			break;
		pCurrent = pEnd + 1;
		const long Y = std::strtol(pCurrent, &pEnd, 10);
		if(pEnd == pCurrent || (*pEnd != ';' && *pEnd != '\0'))
			break;
		m_aFenbotCheckpoints[m_FenbotCheckpointCount++].m_Position =
			vec2((float)std::clamp<long>(X, -10000000L, 10000000L),
				(float)std::clamp<long>(Y, -10000000L, 10000000L));
		if(*pEnd == ';')
			++pEnd;
		pCurrent = pEnd;
	}
	m_FenbotSelectedCheckpoint = std::clamp(m_FenbotSelectedCheckpoint, 0,
		std::max(0, m_FenbotCheckpointCount - 1));
}

void CControls::StoreFenbotCheckpoints()
{
	char aSerialized[sizeof(g_Config.m_ClFenbotPoints)]{};
	size_t Offset = 0;
	for(int Index = 0; Index < m_FenbotCheckpointCount; ++Index)
	{
		const vec2 Position = m_aFenbotCheckpoints[Index].m_Position;
		const int Written = str_format(aSerialized + Offset, sizeof(aSerialized) - Offset,
			"%s%d,%d", Index == 0 ? "" : ";",
			round_to_int(Position.x), round_to_int(Position.y));
		if(Written < 0 || (size_t)Written >= sizeof(aSerialized) - Offset)
			break;
		Offset += (size_t)Written;
	}
	str_copy(g_Config.m_ClFenbotPoints, aSerialized);
}

int CControls::FenbotCheckpointCount()
{
	LoadFenbotCheckpoints();
	return m_FenbotCheckpointCount;
}

vec2 CControls::FenbotCheckpointAt(int Index)
{
	LoadFenbotCheckpoints();
	if(Index < 0 || Index >= m_FenbotCheckpointCount)
		return vec2(0.0f, 0.0f);
	return m_aFenbotCheckpoints[Index].m_Position;
}

bool CControls::AddFenbotCheckpoint(vec2 Position)
{
	LoadFenbotCheckpoints();
	if(!Collision() || Collision()->GetWidth() <= 0 || Collision()->GetHeight() <= 0 ||
		Position.x < 0.0f || Position.y < 0.0f ||
		Position.x >= Collision()->GetWidth() * 32.0f ||
		Position.y >= Collision()->GetHeight() * 32.0f ||
		m_FenbotCheckpointCount >= MAX_FENBOT_CHECKPOINTS)
		return false;
	m_aFenbotCheckpoints[m_FenbotCheckpointCount++].m_Position = Position;
	m_FenbotSelectedCheckpoint = m_FenbotCheckpointCount - 1;
	m_FenbotRequestedGoal = Position;
	m_FenbotRequestedGoalValid = true;
	m_FenbotGoalLocked = true;
	StoreFenbotCheckpoints();
	return true;
}

bool CControls::AddFenbotCheckpointFromCursor()
{
	LoadFenbotCheckpoints();
	return AddFenbotCheckpoint(CursorWorldPos());
}

bool CControls::MoveFenbotCheckpoint(vec2 Position)
{
	LoadFenbotCheckpoints();
	if(m_FenbotSelectedCheckpoint < 0 ||
		m_FenbotSelectedCheckpoint >= m_FenbotCheckpointCount ||
		!Collision() || Collision()->GetWidth() <= 0 || Collision()->GetHeight() <= 0 ||
		Position.x < 0.0f || Position.y < 0.0f ||
		Position.x >= Collision()->GetWidth() * 32.0f ||
		Position.y >= Collision()->GetHeight() * 32.0f)
		return false;
	m_aFenbotCheckpoints[m_FenbotSelectedCheckpoint].m_Position = Position;
	m_FenbotRequestedGoal = Position;
	m_FenbotRequestedGoalValid = true;
	m_FenbotGoalLocked = true;
	StoreFenbotCheckpoints();
	return true;
}

bool CControls::MoveFenbotCheckpointToCursor()
{
	LoadFenbotCheckpoints();
	return MoveFenbotCheckpoint(CursorWorldPos());
}

bool CControls::DeleteFenbotCheckpoint()
{
	LoadFenbotCheckpoints();
	if(m_FenbotSelectedCheckpoint < 0 ||
		m_FenbotSelectedCheckpoint >= m_FenbotCheckpointCount)
		return false;
	for(int Index = m_FenbotSelectedCheckpoint; Index + 1 < m_FenbotCheckpointCount; ++Index)
		m_aFenbotCheckpoints[Index] = m_aFenbotCheckpoints[Index + 1];
	--m_FenbotCheckpointCount;
	m_FenbotSelectedCheckpoint = std::clamp(m_FenbotSelectedCheckpoint, 0,
		std::max(0, m_FenbotCheckpointCount - 1));
	m_FenbotRequestedGoalValid = m_FenbotCheckpointCount > 0;
	m_FenbotGoalLocked = m_FenbotRequestedGoalValid;
	if(m_FenbotRequestedGoalValid)
		m_FenbotRequestedGoal = m_aFenbotCheckpoints[m_FenbotSelectedCheckpoint].m_Position;
	StoreFenbotCheckpoints();
	return true;
}

bool CControls::SelectFenbotCheckpoint(int Index)
{
	LoadFenbotCheckpoints();
	if(Index < 0 || Index >= m_FenbotCheckpointCount)
		return false;
	m_FenbotSelectedCheckpoint = Index;
	m_FenbotRequestedGoal = m_aFenbotCheckpoints[Index].m_Position;
	m_FenbotRequestedGoalValid = true;
	m_FenbotGoalLocked = true;
	return true;
}

bool CControls::SelectFenbotRoute(int Index)
{
	if(Index == 0 && !m_FenbotPlanner.HasRoutes())
		return false;
	if(Index == 1 && !m_FenbotChallengePlanner.HasRoutes())
		return false;
	if(Index < 0 || Index > 1)
		return false;
	m_FenbotSelectedRoute = Index;
	return true;
}

bool CControls::BeginFenbotSegment(vec2 Goal, int GoalMode)
{
	const int Connection = std::clamp(g_Config.m_ClDummy, 0, NUM_DUMMIES - 1);
	const int ClientId = GameClient()->m_aLocalIds[Connection];
	if(ClientId < 0 || !GameClient()->m_PredictedWorld.GetCharacterById(ClientId))
		return false;
	if(GoalMode != 0)
	{
		CCollision *pCollision = Collision();
		if(!pCollision || pCollision->GetWidth() <= 0 || pCollision->GetHeight() <= 0 ||
			Goal.x < 0.0f || Goal.y < 0.0f ||
			Goal.x >= pCollision->GetWidth() * 32.0f ||
			Goal.y >= pCollision->GetHeight() * 32.0f)
			return false;
	}

	std::vector<std::pair<vec2, vec2>> vGuideSegments;
	if(g_Config.m_ClFenbotRouteMode == 1)
	{
		const size_t SegmentCount = m_vVortDrawSegments.size();
		const size_t SampleStep = std::max<size_t>(1, (SegmentCount + 63) / 64);
		for(size_t Index = 0; Index < SegmentCount; Index += SampleStep)
			vGuideSegments.emplace_back(m_vVortDrawSegments[Index].m_From, m_vVortDrawSegments[Index].m_To);
		if(SegmentCount > 0 && (SegmentCount - 1) % SampleStep != 0)
			vGuideSegments.emplace_back(m_vVortDrawSegments.back().m_From, m_vVortDrawSegments.back().m_To);
	}
	m_FenbotPlaybackActive = false;
	const bool Started = m_FenbotPlanner.BeginSearch(GameClient()->m_PredictedWorld, ClientId,
		GoalMode, Goal, g_Config.m_ClFenbotSearchMode,
		vGuideSegments);
	if(Started)
		m_FenbotLastSearchTick = GameClient()->m_PredictedWorld.GameTick();
	if(Started && m_FenbotFinishModeActive && GoalMode == 0)
	{
		++m_FenbotFinishSegmentIndex;
		CCharacter *pCharacter = GameClient()->m_PredictedWorld.GetCharacterById(ClientId);
		if(pCharacter)
			m_FenbotFinishDistanceAtStart = distance(pCharacter->Core()->m_Pos, m_FenbotPlanner.Goal());
		else
			m_FenbotFinishDistanceAtStart = 0.0f;
	}
	return Started;
}

bool CControls::StartFenbot()
{
	if(m_MacroRecording || m_MacroPlaying || m_MacroPlaybackLive || m_MacroPracticeActive ||
		m_FenbotPlanner.Searching() || m_FenbotChallengePlanner.Searching())
		return false;

	LoadFenbotCheckpoints();
	m_FenbotChallengePlanner.Clear();
	m_FenbotSelectedRoute = 0;
	const int RouteMode = std::clamp(g_Config.m_ClFenbotRouteMode, 0, 2);
	const int GoalMode = RouteMode == 2 ? 0 : 1;

	m_FenbotRouteModeActive = false;
	m_FenbotAutoChainActive = RouteMode == 2;
	m_FenbotFinishModeActive = RouteMode == 2;
	m_FenbotFinishNoProgressCount = 0;
	m_FenbotFinishDistanceAtStart = 0.0f;
	m_FenbotFinishSegmentIndex = 0;
	m_FenbotSegmentFinished = false;
	m_FenbotCheckpointRetries = 0;

	if(RouteMode == 1)
	{
		if(m_vVortDrawSegments.empty())
		{
			GameClient()->Echo("Fenbot: сначала нарисуй маршрут.");
			m_FenbotAutoChainActive = false;
			m_FenbotFinishModeActive = false;
			return false;
		}
		m_FenbotRequestedGoal = m_vVortDrawSegments.back().m_To;
		m_FenbotRequestedGoalValid = true;
		m_FenbotGoalLocked = true;
	}
	else if(RouteMode == 0 && m_FenbotCheckpointCount > 0)
	{
		m_FenbotSelectedCheckpoint = std::clamp(m_FenbotSelectedCheckpoint, 0,
			m_FenbotCheckpointCount - 1);
		m_FenbotRequestedGoal = m_aFenbotCheckpoints[m_FenbotSelectedCheckpoint].m_Position;
		m_FenbotRequestedGoalValid = true;
		m_FenbotGoalLocked = true;
	}

	if(GoalMode != 0 && !m_FenbotRequestedGoalValid)
	{
		GameClient()->Echo("Сначала поставь цель ПКМ или нарисуй маршрут.");
		return false;
	}

	const vec2 Goal = GoalMode == 0 ? CursorWorldPos() : m_FenbotRequestedGoal;
	if(!BeginFenbotSegment(Goal, GoalMode))
	{
		m_FenbotAutoChainActive = false;
		m_FenbotFinishModeActive = false;
		return false;
	}

	const int Connection = std::clamp(g_Config.m_ClDummy, 0, NUM_DUMMIES - 1);
	const int ClientId = GameClient()->m_aLocalIds[Connection];
	if(!m_vFenbotChallengeDrawSegments.empty() && ClientId >= 0)
	{
		std::vector<std::pair<vec2, vec2>> vChallengeGuideSegments;
		const size_t SegmentCount = m_vFenbotChallengeDrawSegments.size();
		const size_t SampleStep = std::max<size_t>(1, (SegmentCount + 63) / 64);
		for(size_t Index = 0; Index < SegmentCount; Index += SampleStep)
			vChallengeGuideSegments.emplace_back(
				m_vFenbotChallengeDrawSegments[Index].m_From,
				m_vFenbotChallengeDrawSegments[Index].m_To);
		if((SegmentCount - 1) % SampleStep != 0)
			vChallengeGuideSegments.emplace_back(
				m_vFenbotChallengeDrawSegments.back().m_From,
				m_vFenbotChallengeDrawSegments.back().m_To);

		const vec2 ChallengeGoal = m_vFenbotChallengeDrawSegments.back().m_To;
		if(!m_FenbotChallengePlanner.BeginSearch(GameClient()->m_PredictedWorld, ClientId,
			   1, ChallengeGoal, g_Config.m_ClFenbotSearchMode, vChallengeGuideSegments))
		{
			m_FenbotChallengePlanner.Clear();
			GameClient()->Echo("Fenbot: красный сегмент не принят — нет безопасной начальной позиции или цель вне карты.");
		}
	}
	return true;
}

void CControls::UpdateFenbotSearch()
{
	if(m_FenbotSegmentFinished)
	{
		m_FenbotSegmentFinished = false;
		if(m_FenbotFinishModeActive)
		{
			const int Connection = std::clamp(g_Config.m_ClDummy, 0, NUM_DUMMIES - 1);
			const int ClientId = GameClient()->m_aLocalIds[Connection];
			CCharacter *pCharacter = nullptr;
			if(ClientId >= 0)
				pCharacter = GameClient()->m_PredictedWorld.GetCharacterById(ClientId);
			if(!pCharacter || !m_FenbotPlanner.HasGoal())
			{
				m_FenbotAutoChainActive = false;
				m_FenbotFinishModeActive = false;
				m_FenbotPlaybackActive = false;
				GameClient()->Echo("Fenbot: потерян персонаж или цель; автопрохождение остановлено.");
				return;
			}

			const float RemainingDistance = distance(pCharacter->Core()->m_Pos, m_FenbotPlanner.Goal());
			if(RemainingDistance <= 22.0f)
			{
				m_FenbotAutoChainActive = false;
				m_FenbotFinishModeActive = false;
				m_FenbotPlaybackActive = false;
				GameClient()->Echo("Fenbot: финиш достигнут.");
				return;
			}

			if(RemainingDistance >= m_FenbotFinishDistanceAtStart - 2.0f)
				++m_FenbotFinishNoProgressCount;
			else
				m_FenbotFinishNoProgressCount = 0;

			if(m_FenbotFinishNoProgressCount > 3)
			{
				m_FenbotAutoChainActive = false;
				m_FenbotFinishModeActive = false;
				m_FenbotPlaybackActive = false;
				GameClient()->Echo("Fenbot: дистанция до финиша не сокращается; автопрохождение остановлено.");
				return;
			}

			if(!BeginFenbotSegment(m_FenbotPlanner.Goal(), 0))
			{
				m_FenbotAutoChainActive = false;
				m_FenbotFinishModeActive = false;
				m_FenbotPlaybackActive = false;
				GameClient()->Echo("Fenbot: не удалось построить следующий участок до финиша.");
			}
			return;
		}

		if(m_FenbotRouteModeActive)
		{
			if(m_FenbotNextCheckpoint < 0 || m_FenbotNextCheckpoint >= m_FenbotCheckpointCount)
			{
				m_FenbotRouteModeActive = false;
				m_FenbotAutoChainActive = false;
				m_FenbotFinishModeActive = false;
				m_FenbotPlaybackActive = false;
				GameClient()->Echo("Fenbot: список контрольных точек изменился; маршрут остановлен.");
				return;
			}
			const int Connection = std::clamp(g_Config.m_ClDummy, 0, NUM_DUMMIES - 1);
			const int ClientId = GameClient()->m_aLocalIds[Connection];
			CCharacter *pCharacter = nullptr;
			if(ClientId >= 0)
				pCharacter = GameClient()->m_PredictedWorld.GetCharacterById(ClientId);
			const vec2 Goal = m_aFenbotCheckpoints[m_FenbotNextCheckpoint].m_Position;
			const bool Reached = pCharacter && distance(pCharacter->Core()->m_Pos, Goal) <= 30.0f;
			if(!Reached)
			{
				if(++m_FenbotCheckpointRetries > 3)
				{
					m_FenbotRouteModeActive = false;
					m_FenbotAutoChainActive = false;
					m_FenbotFinishModeActive = false;
					m_FenbotPlaybackActive = false;
					GameClient()->Echo("Fenbot: точка не достигнута после трёх пересчётов; маршрут остановлен.");
					return;
				}
			}
			else
			{
				m_FenbotCheckpointRetries = 0;
				++m_FenbotNextCheckpoint;
			}
			if(m_FenbotNextCheckpoint >= m_FenbotCheckpointCount)
			{
				m_FenbotRouteModeActive = false;
				m_FenbotAutoChainActive = false;
				m_FenbotFinishModeActive = false;
				m_FenbotPlaybackActive = false;
				GameClient()->Echo("Fenbot: все контрольные точки маршрута достигнуты.");
				return;
			}
			m_FenbotSelectedCheckpoint = m_FenbotNextCheckpoint;
			const vec2 NextGoal = m_aFenbotCheckpoints[m_FenbotNextCheckpoint].m_Position;
			m_FenbotRequestedGoal = NextGoal;
			m_FenbotRequestedGoalValid = true;
			if(!BeginFenbotSegment(NextGoal, 3))
			{
				m_FenbotRouteModeActive = false;
				m_FenbotAutoChainActive = false;
				m_FenbotFinishModeActive = false;
				m_FenbotPlaybackActive = false;
				GameClient()->Echo("Fenbot: не удалось пересчитать путь к следующей точке.");
			}
			return;
		}
	}

	if(!m_FenbotPlanner.Searching() && !m_FenbotChallengePlanner.Searching())
		return;
	const int SearchTick = GameClient()->m_PredictedWorld.GameTick();
	if(SearchTick == m_FenbotLastSearchTick)
		return;
	m_FenbotLastSearchTick = SearchTick;

	const bool MainFinished = m_FenbotPlanner.Searching() && m_FenbotPlanner.AdvanceSearch();
	const bool ChallengeFinished = m_FenbotChallengePlanner.Searching() &&
					       m_FenbotChallengePlanner.AdvanceSearch();
	if(ChallengeFinished)
	{
		if(m_FenbotChallengePlanner.HasRoutes())
			GameClient()->Echo(m_FenbotChallengePlanner.Solved() ?
						   "Fenbot: независимый красный маршрут найден." :
						   "Fenbot: сохранён лучший красный частичный маршрут.");
		else
			GameClient()->Echo("Fenbot: безопасный красный маршрут не найден.");
	}
	if(MainFinished)
	{
		char aMessage[160];
		str_format(aMessage, sizeof(aMessage), "Fenbot: %s; обработано состояний: %d; участков: %d.",
			m_FenbotPlanner.Solved() ? "маршрут до цели найден" : "сохранён лучший незавершённый путь",
			m_FenbotPlanner.ExpandedNodes(), m_FenbotPlanner.RouteCount());
		GameClient()->Echo(aMessage);
		if(m_FenbotAutoChainActive)
		{
			if(m_FenbotPlanner.HasRoutes())
			{
				if(!PlayFenbotRoute())
				{
					m_FenbotRouteModeActive = false;
					m_FenbotAutoChainActive = false;
					m_FenbotFinishModeActive = false;
					m_FenbotPlaybackActive = false;
					GameClient()->Echo("Fenbot: не удалось запустить найденный участок маршрута.");
				}
			}
			else
			{
				const bool FinishMode = m_FenbotFinishModeActive;
				m_FenbotRouteModeActive = false;
				m_FenbotAutoChainActive = false;
				m_FenbotFinishModeActive = false;
				m_FenbotPlaybackActive = false;
				if(FinishMode)
					GameClient()->Echo("Fenbot: путь до финиша не найден.");
				else
					GameClient()->Echo("Fenbot: путь к контрольной точке не найден.");
			}
		}
	}
}

void CControls::StopFenbot()
{
	m_FenbotRouteModeActive = false;
	m_FenbotAutoChainActive = false;
	m_FenbotFinishModeActive = false;
	m_FenbotFinishSegmentIndex = 0;
	m_FenbotSegmentFinished = false;
	if(m_FenbotPlaybackActive && (m_MacroPlaying || m_MacroPlaybackLive))
	{
		StopMacroRecording();
		if(m_MacroPracticeActive)
			StopMacroPractice();
	}
	m_FenbotPlaybackActive = false;
	m_FenbotLastSearchTick = -1;
	m_FenbotSelectedRoute = 0;
	m_FenbotPlanner.Clear();
	m_FenbotChallengePlanner.Clear();
}

bool CControls::SaveFenbotMacro(const char *pName)
{
	if(!pName || !pName[0] || m_MacroRecording || m_MacroPlaying || m_MacroPlaybackLive ||
		m_MacroPracticeActive)
		return false;
	const auto &vRoute = m_FenbotSelectedRoute == 1 ?
				     m_FenbotChallengePlanner.MainRoute() :
				     m_FenbotPlanner.MainRoute();
	if(vRoute.empty() || vRoute.size() > 5000)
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
	m_vMacroFrames.reserve(vRoute.size());
	m_vMacroFrameTicks.reserve(vRoute.size());
	const int Connection = std::clamp(g_Config.m_ClDummy, 0, NUM_DUMMIES - 1);
	for(size_t Index = 0; Index < vRoute.size(); ++Index)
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

	const bool Saved = SaveMacro(pName);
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
			StopMacroRecording();
			if(m_MacroPracticeActive)
				StopMacroPractice();
			m_FenbotPlaybackActive = false;
			m_FenbotPlanner.Clear();
			m_FenbotChallengePlanner.Clear();
		}
		return Saved;
	}

	if(m_FenbotPlanner.Searching())
		m_FenbotPlanner.CancelSearch();
	if(m_FenbotChallengePlanner.Searching())
		m_FenbotChallengePlanner.CancelSearch();
	const bool Saved = SaveFenbotMacro("fenbot/Partial");
	if(Saved)
	{
		m_FenbotPlanner.Clear();
		m_FenbotChallengePlanner.Clear();
	}
	return Saved;
}

bool CControls::PlayFenbotRoute()
{
	// A bounded search can produce a verified best-effort segment without
	// reaching the final goal. It is still executable: refusing it here made
	// FenBot appear inert whenever the node/horizon budget expired first.
	const auto &vRoute = m_FenbotSelectedRoute == 1 ?
				     m_FenbotChallengePlanner.MainRoute() :
				     m_FenbotPlanner.MainRoute();
	if(vRoute.size() < 2 || !SaveFenbotMacro("fenbot/Generated"))
		return false;
	if(!PlayMacro("fenbot/Generated"))
		return false;
	m_FenbotPlaybackActive = true;
	return true;
}

void CControls::RenderFenbotRoutes()
{
	LoadFenbotCheckpoints();
	const CFenbotPlanner &SelectedPlanner =
		m_FenbotSelectedRoute == 1 ? m_FenbotChallengePlanner : m_FenbotPlanner;
	const bool DrawRequestedGoal =
		m_FenbotSelectedRoute == 0 && !m_FenbotPlanner.HasGoal() &&
		m_FenbotRequestedGoalValid && g_Config.m_ClFenbotRouteMode != 2;
	const bool DrawCheckpointPath =
		g_Config.m_ClFenbotRouteMode == 0 && m_FenbotCheckpointCount > 0;
	if(!m_FenbotPlanner.HasRoutes() && !m_FenbotChallengePlanner.HasRoutes() &&
		!m_FenbotPlanner.HasGoal() && !m_FenbotChallengePlanner.HasGoal() &&
		!DrawRequestedGoal && !DrawCheckpointPath)
		return;

	auto DrawRoute = [&](const std::vector<SFenbotFrame> &vRoute, float Red,
				 float Green, float Blue, float Alpha, size_t LastPoint) {
		if(!m_FenbotShowRoute || vRoute.size() < 2)
			return;
		LastPoint = std::min(LastPoint, vRoute.size() - 1);
		if(LastPoint == 0)
			return;

		constexpr size_t BATCH_SIZE = 128;
		std::array<IGraphics::CLineItem, BATCH_SIZE> aLines{};
		Graphics()->LinesBegin();
		Graphics()->SetColor(Red, Green, Blue, Alpha);
		size_t Count = 0;
		for(size_t Index = 1; Index <= LastPoint; ++Index)
		{
			aLines[Count++] = IGraphics::CLineItem(
				vRoute[Index - 1].m_Position, vRoute[Index].m_Position);
			if(Count == BATCH_SIZE)
			{
				Graphics()->LinesDraw(aLines.data(), Count);
				Count = 0;
			}
		}
		if(Count > 0)
			Graphics()->LinesDraw(aLines.data(), Count);
		Graphics()->LinesEnd();
	};

	if(m_FenbotShowRoute)
	{
		const auto &vMainRoute = m_FenbotPlanner.MainRoute();
		if(!vMainRoute.empty())
		{
			const size_t RouteEnd = vMainRoute.size() - 1;
			DrawRoute(vMainRoute, 0.12f, 0.72f, 0.24f,
				m_FenbotPlaybackActive ? 0.30f : 0.94f, RouteEnd);
		}
		const auto &vChallengeRoute = m_FenbotChallengePlanner.MainRoute();
		if(!vChallengeRoute.empty())
			DrawRoute(vChallengeRoute, 1.0f, 0.18f, 0.18f, 0.96f, vChallengeRoute.size() - 1);

		if(DrawCheckpointPath && m_FenbotCheckpointCount > 1)
		{
			constexpr size_t BATCH_SIZE = 64;
			std::array<IGraphics::CLineItem, BATCH_SIZE> aLines{};
			Graphics()->LinesBegin();
			Graphics()->SetColor(0.24f, 0.92f, 0.42f, 0.92f);
			size_t Count = 0;
			for(int Index = 1; Index < m_FenbotCheckpointCount; ++Index)
			{
				aLines[Count++] = IGraphics::CLineItem(
					m_aFenbotCheckpoints[Index - 1].m_Position,
					m_aFenbotCheckpoints[Index].m_Position);
				if(Count == BATCH_SIZE)
				{
					Graphics()->LinesDraw(aLines.data(), Count);
					Count = 0;
				}
			}
			if(Count > 0)
				Graphics()->LinesDraw(aLines.data(), Count);
			Graphics()->LinesEnd();
		}

		if(m_FenbotPlaybackActive && m_MacroDisplayedTick > 0)
		{
			const auto &vActiveRoute = SelectedPlanner.MainRoute();
			if(!vActiveRoute.empty())
			{
				const size_t Progress = std::min(vActiveRoute.size() - 1, (size_t)(m_MacroDisplayedTick - 1));
				DrawRoute(vActiveRoute, 0.05f, 0.78f, 1.0f, 1.0f, Progress);
				const vec2 Position = vActiveRoute[Progress].m_Position;
				const std::array<IGraphics::CLineItem, 2> aMarker = {
					IGraphics::CLineItem(Position + vec2(-11.0f, 0.0f), Position + vec2(11.0f, 0.0f)),
					IGraphics::CLineItem(Position + vec2(0.0f, -11.0f), Position + vec2(0.0f, 11.0f))};
				Graphics()->LinesBegin();
				Graphics()->SetColor(0.04f, 0.84f, 1.0f, 1.0f);
				Graphics()->LinesDraw(aMarker.data(), aMarker.size());
				Graphics()->LinesEnd();
				Graphics()->SetColor(1.0f, 1.0f, 1.0f, 1.0f);
			}
		}
	}

	auto DrawRoundedSquare = [&](vec2 Center) {
		constexpr int CORNER_COUNT = 4;
		constexpr int CORNER_STEPS = 4;
		constexpr int POINT_COUNT = CORNER_COUNT * CORNER_STEPS;
		constexpr float OuterHalf = 15.0f;
		constexpr float OuterRadius = 4.0f;
		constexpr float InnerHalf = 11.6f;
		constexpr float InnerRadius = 2.6f;
		const std::array<vec2, CORNER_COUNT> aOuterCornerCenters = {
			vec2(-OuterHalf + OuterRadius, -OuterHalf + OuterRadius),
			vec2(OuterHalf - OuterRadius, -OuterHalf + OuterRadius),
			vec2(OuterHalf - OuterRadius, OuterHalf - OuterRadius),
			vec2(-OuterHalf + OuterRadius, OuterHalf - OuterRadius)};
		const std::array<vec2, CORNER_COUNT> aInnerCornerCenters = {
			vec2(-InnerHalf + InnerRadius, -InnerHalf + InnerRadius),
			vec2(InnerHalf - InnerRadius, -InnerHalf + InnerRadius),
			vec2(InnerHalf - InnerRadius, InnerHalf - InnerRadius),
			vec2(-InnerHalf + InnerRadius, InnerHalf - InnerRadius)};
		const std::array<float, CORNER_COUNT> aStartAngles = {pi, pi * 1.5f, 0.0f, pi * 0.5f};
		std::array<vec2, POINT_COUNT> aOuter{};
		std::array<vec2, POINT_COUNT> aInner{};
		std::array<IGraphics::CFreeformItem, POINT_COUNT> aFill{};
		std::array<IGraphics::CLineItem, POINT_COUNT> aBorder{};
		for(int Corner = 0; Corner < CORNER_COUNT; ++Corner)
		{
			for(int Step = 0; Step < CORNER_STEPS; ++Step)
			{
				const int Index = Corner * CORNER_STEPS + Step;
				const float Angle = aStartAngles[Corner] + (pi * 0.5f * Step / CORNER_STEPS);
				const vec2 Direction(std::cos(Angle), std::sin(Angle));
				aOuter[Index] = Center + aOuterCornerCenters[Corner] + Direction * OuterRadius;
				aInner[Index] = Center + aInnerCornerCenters[Corner] + Direction * InnerRadius;
			}
		}
		for(int Index = 0; Index < POINT_COUNT; ++Index)
		{
			const int Next = (Index + 1) % POINT_COUNT;
			aFill[Index] = IGraphics::CFreeformItem(Center, aOuter[Index], aOuter[Next], aOuter[Next]);
			aBorder[Index] = IGraphics::CLineItem(aInner[Index], aInner[Next]);
		}

		Graphics()->TextureClear();
		Graphics()->QuadsBegin();
		Graphics()->SetColor(0.78f, 0.17f, 0.13f, 1.0f);
		Graphics()->QuadsDrawFreeform(aFill.data(), (int)aFill.size());
		Graphics()->QuadsEnd();
		Graphics()->LinesBegin();
		Graphics()->SetColor(1.0f, 1.0f, 1.0f, 1.0f);
		Graphics()->LinesDraw(aBorder.data(), aBorder.size());
		Graphics()->LinesEnd();
		Graphics()->SetColor(1.0f, 1.0f, 1.0f, 1.0f);
	};

	if(DrawCheckpointPath)
	{
		for(int Index = 0; Index < m_FenbotCheckpointCount; ++Index)
			DrawRoundedSquare(m_aFenbotCheckpoints[Index].m_Position);
	}

	if(SelectedPlanner.HasGoal() || DrawRequestedGoal)
	{
		const vec2 Goal = SelectedPlanner.HasGoal() ? SelectedPlanner.Goal() : m_FenbotRequestedGoal;
		int GoalMode = 1;
		if(SelectedPlanner.HasGoal())
			GoalMode = SelectedPlanner.GoalMode();
		else if(g_Config.m_ClFenbotGoalMode == 2)
			GoalMode = 2;
		if(GoalMode != 0)
			DrawRoundedSquare(Goal);

		if(GoalMode == 0 || GoalMode == 2)
		{
			std::array<IGraphics::CLineItem, 6> aMarker{};
			size_t Count = 0;
			if(GoalMode == 0)
			{
				const float Radius = 8.0f;
				aMarker[Count++] = IGraphics::CLineItem(
					Goal + vec2(-Radius, 0.0f), Goal + vec2(Radius, 0.0f));
				aMarker[Count++] = IGraphics::CLineItem(
					Goal + vec2(0.0f, -Radius), Goal + vec2(0.0f, Radius));
			}
			else
			{
				const float Left = std::floor(Goal.x / 32.0f) * 32.0f;
				const float Top = std::floor(Goal.y / 32.0f) * 32.0f;
				const vec2 TopLeft(Left, Top);
				const vec2 TopRight(Left + 32.0f, Top);
				const vec2 BottomRight(Left + 32.0f, Top + 32.0f);
				const vec2 BottomLeft(Left, Top + 32.0f);
				aMarker[Count++] = IGraphics::CLineItem(TopLeft, TopRight);
				aMarker[Count++] = IGraphics::CLineItem(TopRight, BottomRight);
				aMarker[Count++] = IGraphics::CLineItem(BottomRight, BottomLeft);
				aMarker[Count++] = IGraphics::CLineItem(BottomLeft, TopLeft);
			}
			Graphics()->LinesBegin();
			Graphics()->SetColor(1.0f, 0.84f, 0.18f, 0.98f);
			Graphics()->LinesDraw(aMarker.data(), Count);
			Graphics()->LinesEnd();
			Graphics()->SetColor(1.0f, 1.0f, 1.0f, 1.0f);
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
		pSelf->GameClient()->Echo("Fenbot: поиск запущен в фоне; режим поиска не меняет скорость будущего воспроизведения.");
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
		pSelf->GameClient()->Echo("Fenbot: для автопрохождения выбери основной завершённый маршрут.");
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
