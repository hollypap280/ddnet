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

bool CControls::StartFenbot(bool AutoContinue)
{
	if(m_MacroRecording || m_MacroPlaying || m_MacroPlaybackLive || m_MacroPracticeActive ||
		m_FenbotPlanner.Searching() || m_FenbotTargetPicking)
		return false;

	const int Connection = std::clamp(g_Config.m_ClDummy, 0, NUM_DUMMIES - 1);
	const int ClientId = GameClient()->m_aLocalIds[Connection];
	if(ClientId < 0 || !GameClient()->m_PredictedWorld.GetCharacterById(ClientId))
	{
		GameClient()->Echo("Fenbot: нужен активный локальный персонаж.");
		return false;
	}

	const bool IsContinuation = AutoContinue && m_FenbotAutoContinue;
	if(!IsContinuation)
	{
		m_FenbotReplanCount = 0;
		m_FenbotNoProgressSegments = 0;
		m_FenbotWaypointTiles = 6;
		m_FenbotPendingRejectedInputValid = false;
		m_FenbotPlanner.ClearRejectedInitialInputs();
		m_FenbotProgressPositionValid = false;
		m_vFenbotObservedPath.clear();
		CCharacter *pStartCharacter = GameClient()->m_PredictedWorld.GetCharacterById(ClientId);
		if(pStartCharacter)
		{
			m_FenbotLastProgressPosition = pStartCharacter->Core()->m_Pos;
			m_FenbotProgressPositionValid = true;
		}
	}

	const int GoalMode = std::clamp(g_Config.m_ClFenbotGoalMode, 0, 2);
	if(GoalMode != 0 && !m_FenbotRequestedGoalValid)
	{
		GameClient()->Echo("Fenbot: сначала нажми «Выбрать точку» и поставь её ЛКМ на карте.");
		return false;
	}
	const vec2 Goal = GoalMode == 0 ? vec2(0.0f, 0.0f) : m_FenbotRequestedGoal;
	std::vector<std::pair<vec2, vec2>> vGuideSegments;
	const size_t SegmentCount = m_vVortDrawSegments.size();
	const size_t SampleStep = std::max<size_t>(1, (SegmentCount + 63) / 64);
	for(size_t Index = 0; Index < SegmentCount; Index += SampleStep)
		vGuideSegments.emplace_back(m_vVortDrawSegments[Index].m_From, m_vVortDrawSegments[Index].m_To);
	if(SegmentCount > 0 && (SegmentCount - 1) % SampleStep != 0)
		vGuideSegments.emplace_back(m_vVortDrawSegments.back().m_From, m_vVortDrawSegments.back().m_To);
	m_FenbotPlaybackActive = false;
	const int AdaptiveSearchMode = std::clamp(g_Config.m_ClFenbotSearchMode +
		(m_FenbotNoProgressSegments >= 2 ? 2 : m_FenbotNoProgressSegments), 0, 2);
	const bool Started = m_FenbotPlanner.BeginSearch(GameClient()->m_PredictedWorld, ClientId,
		GoalMode, Goal, AdaptiveSearchMode, m_FenbotWaypointTiles,
		g_Config.m_ClFenbotUseGun != 0, g_Config.m_ClFenbotUseGrenade != 0, vGuideSegments);
	m_FenbotAutoContinue = Started && AutoContinue;
	m_FenbotRecoveryPending = false;
	return Started;
}

bool CControls::SetFenbotGoalMode(int Mode)
{
	if(m_FenbotPlanner.Searching() || m_FenbotPlaybackActive || m_MacroRecording ||
		m_MacroPlaying || m_MacroPlaybackLive || m_MacroPracticeActive)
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
	if(m_FenbotPlanner.Searching() || m_FenbotPlaybackActive || m_MacroRecording ||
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
	if(m_FenbotPlanner.Searching() || m_FenbotPlaybackActive || m_MacroRecording ||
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
	if(m_FenbotPlanner.AdvanceSearch())
	{
		char aMessage[192];
		const int RouteTicks = (int)m_FenbotPlanner.MainRoute().size();
		if(m_FenbotPlanner.Solved())
			str_format(aMessage, sizeof(aMessage), "Fenbot: следующий участок найден. %d тиков; проверено состояний: %d.",
				RouteTicks, m_FenbotPlanner.ExpandedNodes());
		else if(m_FenbotPlanner.SearchBudgetReached())
			str_format(aMessage, sizeof(aMessage), "Fenbot: лимит поиска достигнут. Безопасный участок: %d тиков; его можно пройти и продолжить поиск.",
				RouteTicks);
		else
			str_format(aMessage, sizeof(aMessage), "Fenbot: полный путь пока не найден. Безопасный участок: %d тиков.",
				RouteTicks);
		GameClient()->Echo(aMessage);

		if(m_FenbotAutoContinue)
		{
			const int Connection = std::clamp(g_Config.m_ClDummy, 0, NUM_DUMMIES - 1);
			const int ClientId = GameClient()->m_aLocalIds[Connection];
			const bool ShortPartial = !m_FenbotPlanner.Solved() && RouteTicks < 25;
			if(ShortPartial)
			{
				if(!m_FenbotPlanner.MainRoute().empty() && ClientId >= 0 &&
					GameClient()->m_PredictedWorld.GetCharacterById(ClientId))
					m_FenbotPlanner.RejectInitialInput(GameClient()->m_PredictedWorld, ClientId,
						m_FenbotPlanner.MainRoute().front().m_Input);
				m_FenbotWaypointTiles = std::max(2, m_FenbotWaypointTiles - 1);
				m_FenbotNoProgressSegments = std::min(m_FenbotNoProgressSegments + 1, 1000000);
				if(StartFenbot())
					GameClient()->Echo("Fenbot: короткий вариант отброшен. Ищу другой проход до следующей точки.");
				else
				{
					m_FenbotAutoContinue = false;
					GameClient()->Echo("Fenbot: не удалось перезапустить поиск из текущего состояния.");
				}
			}
			else if(m_FenbotPlanner.HasRoutes() && !m_FenbotPlanner.MainRoute().empty())
			{
				if(!PlayFenbotRoute())
				{
					m_FenbotAutoContinue = false;
					GameClient()->Echo("Fenbot: не удалось запустить проверенный участок.");
				}
			}
			else
			{
				m_FenbotWaypointTiles = std::max(2, m_FenbotWaypointTiles - 1);
				m_FenbotNoProgressSegments = std::min(m_FenbotNoProgressSegments + 1, 1000000);
				if(StartFenbot())
					GameClient()->Echo("Fenbot: путь пока не найден. Укорачиваю участок и продолжаю поиск.");
				else
				{
					m_FenbotAutoContinue = false;
					GameClient()->Echo("Fenbot: не удалось продолжить поиск.");
				}
			}
		}
	}
}

void CControls::StopFenbot()
{
	m_FenbotAutoContinue = false;
	m_FenbotRecoveryPending = false;
	m_FenbotReplanCount = 0;
	m_FenbotTargetPicking = false;
	if(m_FenbotPlaybackActive && (m_MacroPlaying || m_MacroPlaybackLive))
	{
		StopMacroRecording();
		if(m_MacroPracticeActive)
			StopMacroPractice();
	}
	m_FenbotPlaybackActive = false;
	// Stop/cancel must keep the last safe route visible and saveable.
	if(m_FenbotPlanner.Searching())
		m_FenbotPlanner.CancelSearch();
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
	const bool HasPlaybackProgress = (m_FenbotPlaybackActive || m_FenbotRecoveryPending) && (m_MacroPlaying || m_MacroPlaybackLive || m_FenbotRecoveryPending) && !m_vMacroFrames.empty();
	if(HasPlaybackProgress)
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
			m_FenbotReplanCount = 0;
			if(m_MacroPlaying || m_MacroPlaybackLive)
				StopMacroRecording();
			if(m_MacroPracticeActive)
				StopMacroPractice();
			m_FenbotPlaybackActive = false;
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
		m_FenbotReplanCount = 0;
	}
	return Saved;
}

bool CControls::PlayFenbotRoute()
{
	// The green route is always the executable route. A safe partial segment
	// is useful too: when it ends, the live tee becomes the next search origin.
	if(m_FenbotPlanner.MainRoute().empty())
		return false;

	const int PreviousSelection = m_FenbotPlanner.SelectedRoute();
	if(!m_FenbotPlanner.SelectRoute(0))
		return false;
	const bool Saved = SaveFenbotMacro("Generated");
	m_FenbotPlanner.SelectRoute(PreviousSelection);
	if(!Saved)
		return false;
	m_FenbotSegmentStartPathSize = m_vFenbotObservedPath.size();
	if(!PlayMacro("fenbot/Generated"))
		return false;
	if(!m_FenbotAutoContinue)
		m_FenbotReplanCount = 0;
	m_FenbotRecoveryPending = false;
	m_FenbotAutoContinue = true;
	m_FenbotPlaybackActive = true;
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
	CCharacter *pCharacter = ClientId >= 0 ?
		GameClient()->m_PredictedWorld.GetCharacterById(ClientId) : nullptr;
	const bool Frozen = pCharacter &&
		(pCharacter->m_FreezeTime > 0 || pCharacter->m_FrozenLastTick ||
		 pCharacter->Core()->m_DeepFrozen || pCharacter->Core()->m_LiveFrozen);
	const bool PredictedFreeze = Frame.m_FreezeTime > 0 || Frame.m_FrozenLastTick;
	const bool PhysicsMismatch = pCharacter &&
		(distance(pCharacter->Core()->m_Pos, Frame.m_PrePosition) > 24.0f ||
		 distance(pCharacter->Core()->m_Vel, Frame.m_PreVelocity) > 12.0f);
	if(pCharacter && !Frozen && !PredictedFreeze && !PhysicsMismatch)
		return true;

	if(pCharacter && !Frozen && PhysicsMismatch)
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
	GameClient()->Echo(Frozen || PredictedFreeze ?
		"Fenbot: опасный кадр отброшен. Перестраиваю путь после освобождения." :
		"Fenbot: физика разошлась с прогнозом. Отменил неверный кадр и ищу другой путь.");
	return false;
}

void CControls::RenderFenbotRoutes()
{
	if(Client()->State() != IClient::STATE_ONLINE && Client()->State() != IClient::STATE_DEMOPLAYBACK)
		return;

	if(m_vFenbotObservedPath.size() >= 2)
	{
		std::vector<IGraphics::CLineItem> vLines;
		vLines.reserve(m_vFenbotObservedPath.size() - 1);
		for(size_t Index = 1; Index < m_vFenbotObservedPath.size(); ++Index)
			vLines.emplace_back(m_vFenbotObservedPath[Index - 1], m_vFenbotObservedPath[Index]);
		Graphics()->LinesBegin();
		Graphics()->SetColor(0.04f, 0.78f, 1.0f, 1.0f);
		Graphics()->LinesDraw(vLines.data(), vLines.size());
		Graphics()->LinesEnd();
		Graphics()->SetColor(1.0f, 1.0f, 1.0f, 1.0f);
	}

	if(m_FenbotAutoContinue || m_FenbotPlaybackActive || m_FenbotPlanner.Searching() ||
		m_FenbotPlanner.HasRoutes() || m_FenbotRecoveryPending || !m_vFenbotObservedPath.empty())
	{
		const int Connection = std::clamp(g_Config.m_ClDummy, 0, NUM_DUMMIES - 1);
		const int ClientId = GameClient()->m_aLocalIds[Connection];
		CCharacter *pCharacter = ClientId >= 0 ?
			GameClient()->m_PredictedWorld.GetCharacterById(ClientId) : nullptr;
		if(pCharacter)
		{
			const vec2 Position = pCharacter->Core()->m_Pos;
			IGraphics::CQuadItem Dot(Position.x - 3.5f, Position.y - 3.5f, 7.0f, 7.0f);
			Graphics()->TextureClear();
			Graphics()->QuadsBegin();
			Graphics()->SetColor(0.04f, 0.84f, 1.0f, 1.0f);
			Graphics()->QuadsDraw(&Dot, 1);
			Graphics()->QuadsEnd();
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
