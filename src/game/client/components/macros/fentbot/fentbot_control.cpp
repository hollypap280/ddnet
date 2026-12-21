/* (c) Magnus Auvinen. See licence.txt in the root of the distribution for more information. */
/* If you are missing that file, acquire a complete release at teeworlds.com.                */
#include "../../controls.h"

#include <base/color.h>
#include <base/dbg.h>
#include <base/io.h>
#include <base/mem.h>
#include <base/str.h>
#include <base/time.h>
#include <base/vmath.h>

#include <engine/client.h>
#include <engine/graphics.h>
#include <engine/kernel.h>
#include <engine/keys.h>
#include <engine/shared/config.h>
#include <engine/storage.h>

#include <generated/client_data.h>
#include <generated/protocol.h>

#include <game/client/components/camera.h>
#include <game/client/components/chat.h>
#include <game/client/components/macros/macro_world.h>
#include <game/client/components/menus.h>
#include <game/client/components/scoreboard.h>
#include <game/client/gameclient.h>
#include <game/client/laser_data.h>
#include <game/client/pickup_data.h>
#include <game/client/prediction/entities/character.h>
#include <game/client/prediction/entities/door.h>
#include <game/client/prediction/entities/dragger.h>
#include <game/client/prediction/entities/laser.h>
#include <game/client/prediction/entities/pickup.h>
#include <game/client/prediction/entities/projectile.h>
#include <game/collision.h>
#include <game/localization.h>
#include <game/mapitems.h>

#include <algorithm>
#include <array>
#include <cctype>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <functional>
#include <limits>
#include <memory>
#include <queue>
#include <ranges>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

// [FENBOT / CORE-SPEED] route lifecycle and macro export.

void CControls::BeginAutoPassTargetPick()
{
	m_FentBotPlanningOnly = false;
	m_FentBotRouteReady = false;
	m_FentBotActive = false;
	g_Config.m_ClAutoPass = 0;
	m_AutoPassTargetPicking = true;
	StopVortDrawStroke();
	GameClient()->Echo("Fentbot: закрой меню и нажми ЛКМ по точке назначения. Без своей точки можно идти к TILE_FINISH.");
}

void CControls::ClearAutoPassTarget()
{
	m_AutoPassTargetPicking = false;
	m_AutoPassHasTarget = false;
	m_aAutoPassTargetMapName[0] = '\0';
	m_FentBotPlanningOnly = false;
	m_FentBotRouteReady = false;
	m_FentBotActive = false;
	g_Config.m_ClAutoPass = 0;
	ResetAutoPassPath();
	GameClient()->Echo("Fentbot: пользовательская цель очищена.");
}

void CControls::PlanFentBotRoute()
{
	if(m_MacroRecording || m_MacroPlaying || m_MacroPlaybackLive)
	{
		GameClient()->Echo("Fentbot: останови запись или воспроизведение макроса перед планированием.");
		return;
	}
	if(Client()->State() != IClient::STATE_ONLINE ||
		(!m_MacroPracticeActive && GameClient()->m_Snap.m_SpecInfo.m_Active))
	{
		GameClient()->Echo("Fentbot: для расчёта пути нужен подключённый игрок, не режим наблюдателя.");
		return;
	}
	if(m_AutoPassTargetPicking)
	{
		GameClient()->Echo("Fentbot: сначала выбери точку на карте.");
		return;
	}

	g_Config.m_ClAutoPass = 0;
	m_AutoPassAutoStartPlanning = false;
	m_AutoPassAutoStartPlanningStartTick = -1;
	m_FentBotPlanningOnly = true;
	m_FentBotRouteReady = false;
	m_FentBotActive = false;
	m_AutoPassNavOnly = false;
	ResetAutoPassPath();
	m_FentBotPlanningOnly = true;
	m_AutoPassReplanPending = true;
	m_AutoPassRetryAfter = 0;
	char aStatus[160];
	str_format(aStatus, sizeof(aStatus), "FENBOT/CORE-SPEED [%s]: строю маршрут в фоне.", FentBotProfileName());
	GameClient()->Echo(aStatus);
}

void CControls::StartFentBot()
{
	if(!m_FentBotRouteReady || !m_FentBotPlanningComplete || m_vAutoPassCommands.empty())
	{
		GameClient()->Echo(m_FentBotPlanningOnly ? "Fentbot: маршрут ещё строится." : "Fentbot: сначала построй маршрут.");
		return;
	}
	if(Client()->State() != IClient::STATE_ONLINE ||
		(!m_MacroPracticeActive && GameClient()->m_Snap.m_SpecInfo.m_Active))
	{
		GameClient()->Echo("Fentbot: запуск доступен в обычной игре или в FP-мире.");
		return;
	}
	const int Dummy = std::clamp(g_Config.m_ClDummy, 0, NUM_DUMMIES - 1);
	const int ClientId = m_MacroPracticeActive ? m_MacroPracticeLocalId : GameClient()->m_aLocalIds[Dummy];
	CCharacter *pCharacter = m_MacroPracticeActive ?
					 m_MacroPracticeWorld.GetCharacterById(ClientId) :
					 GameClient()->m_PredictedWorld.GetCharacterById(ClientId);
	const char *pCurrentMap = GameClient()->Map() ? GameClient()->Map()->BaseName() : "";
	if(!pCharacter || !pCurrentMap[0] || str_comp_nocase(m_aAutoPassMapName, pCurrentMap) != 0)
	{
		StopFentBot();
		GameClient()->Echo("Fentbot: карта или персонаж изменились. Построй маршрут заново.");
		return;
	}
	if(distance(pCharacter->Core()->m_Pos, m_AutoPassLastProgressPosition) > 32.0f)
	{
		PlanFentBotRoute();
		GameClient()->Echo("Fentbot: стартовая позиция изменилась. Перестраиваю маршрут от текущей позиции.");
		return;
	}

	m_FentBotRouteReady = false;
	m_FentBotPlanningOnly = false;
	m_FentBotActive = true;
	m_AutoPassAutoStartPlanning = false;
	m_AutoPassAutoStartPlanningStartTick = -1;
	g_Config.m_ClAutoPass = 1;
	m_AutoPassLastProcessedTick = m_MacroPracticeActive ?
					      m_MacroPracticeWorld.GameTick() :
					      Client()->PredGameTick(Dummy);
	m_FentBotLastProgressSaveTime = 0;
	if(m_MacroPracticeActive)
		GameClient()->Echo("FENBOT/CORE-SPEED: маршрут запущен в изолированном FP-мире.");
	else
	{
		char aStatus[160];
		str_format(aStatus, sizeof(aStatus), "FENBOT/CORE-SPEED [%s]: маршрут запущен.", FentBotProfileName());
		GameClient()->Echo(aStatus);
	}
}

bool CControls::SaveFentBotRouteAsMacro()
{
	const bool HasExportCommands = !m_vAutoPassCommands.empty();
	const bool ExportingActiveRun = m_FentBotActive && !m_FentBotPlanningOnly && HasExportCommands;
	const bool ExportingReadyRoute = m_FentBotRouteReady && m_FentBotPlanningComplete && HasExportCommands;
	if(!ExportingActiveRun && !ExportingReadyRoute)
	{
		GameClient()->Echo("Fentbot: сначала построй маршрут или запусти уже рассчитанный маршрут.");
		return false;
	}
	if(m_MacroRecording || m_MacroPlaying || m_MacroPlaybackLive)
	{
		GameClient()->Echo("Fentbot: останови текущую запись или воспроизведение перед экспортом.");
		return false;
	}
	if(m_AutoPassGrenadePhase != 0)
	{
		GameClient()->Echo("Fentbot: дождись завершения текущего гранатного этапа, затем повтори экспорт.");
		return false;
	}

	const int Dummy = std::clamp(g_Config.m_ClDummy, 0, NUM_DUMMIES - 1);
	CGameWorld &RouteWorld = m_MacroPracticeActive ? m_MacroPracticeWorld : GameClient()->m_PredictedWorld;
	const int ClientId = m_MacroPracticeActive ? m_MacroPracticeLocalId : GameClient()->m_aLocalIds[Dummy];
	CCharacter *pCharacter = RouteWorld.GetCharacterById(ClientId);
	const char *pCurrentMap = GameClient()->Map() ? GameClient()->Map()->BaseName() : "";
	if(!pCharacter || !pCurrentMap[0] || str_comp_nocase(m_aAutoPassMapName, pCurrentMap) != 0)
	{
		GameClient()->Echo("Fentbot: карта или персонаж не совпадают с активным маршрутом. Экспорт отменён.");
		return false;
	}
	bool PositionMatchesRoute = false;
	if(ExportingActiveRun && !m_vAutoPassWaypoints.empty() && m_AutoPassWaypointIndex >= 0 && m_AutoPassWaypointIndex < (int)m_vAutoPassWaypoints.size())
		PositionMatchesRoute = distance(pCharacter->Core()->m_Pos, m_vAutoPassWaypoints[m_AutoPassWaypointIndex]) <= 32.0f;
	else if(ExportingReadyRoute)
		PositionMatchesRoute = distance(pCharacter->Core()->m_Pos, m_AutoPassLastProgressPosition) <= 32.0f;
	if(!PositionMatchesRoute)
	{
		GameClient()->Echo("Fentbot: текущая позиция не совпадает с точкой маршрута. Экспорт отменён.");
		return false;
	}
	const int StartWeapon = pCharacter->GetActiveWeapon();

	const int FirstCommand = ExportingActiveRun ? m_AutoPassCommandIndex : 0;
	if(FirstCommand < 0 || FirstCommand >= (int)m_vAutoPassCommands.size())
		return false;
	std::vector<SAutoPassCommand> vExportCommands;
	vExportCommands.reserve(m_vAutoPassCommands.size() - FirstCommand);
	for(int Index = FirstCommand; Index < (int)m_vAutoPassCommands.size(); ++Index)
	{
		SAutoPassCommand Command = m_vAutoPassCommands[Index];
		if(Index == FirstCommand && ExportingActiveRun && !Command.m_GrenadeBoost &&
			m_AutoPassCommandTicksRemaining > 0)
			Command.m_DurationTicks = std::min(Command.m_DurationTicks, m_AutoPassCommandTicksRemaining);
		if(Command.m_DurationTicks <= 0)
			return false;
		vExportCommands.push_back(std::move(Command));
	}
	if(vExportCommands.empty())
		return false;

	// A live export starts at the current tee snapshot and contains only the
	// not-yet-played suffix. A ready-route export contains the whole certified path.
	std::vector<CNetObj_PlayerInput> vTimeline;
	vTimeline.reserve(std::min<size_t>(MACRO_MAX_FILE_FRAMES, vExportCommands.size() * 4));
	int FireCounter = m_MacroPracticeActive ? m_MacroPracticeInput.m_Fire : m_aInputData[Dummy].m_Fire;
	FireCounter &= INPUT_STATE_MASK;
	auto AppendFrame = [&](CNetObj_PlayerInput Input) {
		if(vTimeline.size() >= MACRO_MAX_FILE_FRAMES)
			return false;
		Input.m_PlayerFlags = PLAYERFLAG_PLAYING;
		Input.m_Direction = std::clamp(Input.m_Direction, -1, 1);
		Input.m_Jump = Input.m_Jump ? 1 : 0;
		Input.m_Hook = Input.m_Hook ? 1 : 0;
		if(Input.m_TargetX == 0 && Input.m_TargetY == 0)
			Input.m_TargetX = 1;
		vTimeline.push_back(Input);
		return true;
	};
	auto MakeInput = [](const SAutoPassCommand &Command) {
		CNetObj_PlayerInput Input{};
		Input.m_Direction = Command.m_Direction;
		Input.m_Jump = Command.m_Jump;
		Input.m_Hook = Command.m_Hook;
		Input.m_TargetX = Command.m_TargetX;
		Input.m_TargetY = Command.m_TargetY;
		return Input;
	};

	for(const SAutoPassCommand &Command : vExportCommands)
	{
		if(!Command.m_GrenadeBoost)
		{
			CNetObj_PlayerInput Input = MakeInput(Command);
			Input.m_Fire = FireCounter;
			for(int Tick = 0; Tick < Command.m_DurationTicks; ++Tick)
			{
				if(!AppendFrame(Input))
				{
					GameClient()->Echo("Fentbot: оставшийся маршрут превышает лимит кадров макроса.");
					return false;
				}
			}
			continue;
		}

		vec2 Aim = Command.m_GrenadeAim;
		if(length(Aim) <= 0.001f)
			Aim = vec2((float)Command.m_TargetX, (float)Command.m_TargetY);
		if(length(Aim) <= 0.001f)
			Aim = vec2(1.0f, 0.0f);
		Aim = normalize(Aim);
		CNetObj_PlayerInput Input{};
		Input.m_TargetX = round_to_int(Aim.x * 1000.0f);
		Input.m_TargetY = round_to_int(Aim.y * 1000.0f);
		Input.m_Fire = FireCounter;

		// Match the live sequence: request grenade, allow the weapon change,
		// issue a one-tick fire edge, release it, wait for the simulated blast,
		// then return to the weapon held at the start of this macro.
		Input.m_WantedWeapon = WEAPON_GRENADE + 1;
		if(!AppendFrame(Input))
			return false;
		Input.m_WantedWeapon = 0;
		if(!AppendFrame(Input))
			return false;
		if(FireCounter & 1)
		{
			FireCounter = (FireCounter + 1) & INPUT_STATE_MASK;
			Input.m_Fire = FireCounter;
			if(!AppendFrame(Input))
				return false;
		}
		FireCounter = (FireCounter + 1) & INPUT_STATE_MASK;
		Input.m_Fire = FireCounter;
		if(!AppendFrame(Input))
			return false;
		FireCounter = (FireCounter + 1) & INPUT_STATE_MASK;
		Input.m_Fire = FireCounter;
		if(!AppendFrame(Input))
			return false;
		const int WaitTicks = std::clamp(Command.m_GrenadeWaitTicks, 1, 500);
		for(int Tick = 0; Tick < WaitTicks; ++Tick)
		{
			if(!AppendFrame(Input))
			{
				GameClient()->Echo("Fentbot: гранатный этап превышает лимит кадров макроса.");
				return false;
			}
		}
		if(StartWeapon != WEAPON_GRENADE)
		{
			Input.m_WantedWeapon = StartWeapon + 1;
			if(!AppendFrame(Input))
				return false;
			Input.m_WantedWeapon = 0;
			if(!AppendFrame(Input))
				return false;
		}
	}
	if(vTimeline.empty())
		return false;

	const int RouteRecordRate = SERVER_TICK_SPEED;
	const uint32_t FrameCount = (uint32_t)vTimeline.size();
	char aMacroName[96];
	bool FoundName = false;
	for(int Suffix = 1; Suffix < 100000; ++Suffix)
	{
		str_format(aMacroName, sizeof(aMacroName), "FentBot_%03d", Suffix);
		char aPath[160];
		if(MacroFilePath(aMacroName, aPath, sizeof(aPath)) &&
			!Storage()->FileExists(aPath, IStorage::TYPE_SAVE))
		{
			FoundName = true;
			break;
		}
	}
	if(!FoundName)
	{
		GameClient()->Echo("Fentbot: не удалось подобрать свободное имя макроса.");
		return false;
	}

	std::vector<SMacroFrame> SavedFrames = std::move(m_vMacroFrames);
	std::vector<uint32_t> SavedFrameTimes = std::move(m_vMacroFrameTicks);
	std::vector<SMacroEventSample> SavedEvents = std::move(m_vMacroEvents);
	std::vector<SMacroInputSample> SavedInputSamples[NUM_DUMMIES];
	for(int Connection = 0; Connection < NUM_DUMMIES; ++Connection)
		SavedInputSamples[Connection] = std::move(m_avMacroInputSamples[Connection]);
	char aSavedMapName[sizeof(m_aMacroMapName)];
	str_copy(aSavedMapName, m_aMacroMapName, sizeof(aSavedMapName));
	const int SavedRecordingRate = m_MacroRecordingRate;

	m_vMacroFrames.clear();
	m_vMacroFrames.reserve(FrameCount);
	m_vMacroFrameTicks.clear();
	m_vMacroFrameTicks.reserve(FrameCount);
	m_vMacroEvents.clear();
	for(auto &vSamples : m_avMacroInputSamples)
		vSamples.clear();
	str_copy(m_aMacroMapName, pCurrentMap);
	m_MacroRecordingRate = RouteRecordRate;

	CNetObj_CharacterCore StartCore{};
	pCharacter->Core()->Write(&StartCore);
	const int StartAttackTick = pCharacter->GetAttackTick();
	const int StartFreezeTime = pCharacter->m_FreezeTime;
	const int StartFrozenLastTick = pCharacter->m_FrozenLastTick ? 1 : 0;
	for(uint32_t FrameIndex = 0; FrameIndex < FrameCount; ++FrameIndex)
	{
		SMacroFrame Frame{};
		Frame.m_Input = vTimeline[FrameIndex];
		Frame.m_ClientId = -2 - Dummy;
		Frame.m_Tick = (int)FrameIndex + 1;
		Frame.m_ShowHookColl = m_aShowHookColl[Dummy] != 0;
		if(FrameIndex == 0)
		{
			Frame.m_HasCoordinates = 1;
			Frame.m_PreCore = StartCore;
			Frame.m_Core = StartCore;
			Frame.m_PreWeapon = StartWeapon;
			Frame.m_Weapon = StartWeapon;
			Frame.m_PreAttackTick = StartAttackTick;
			Frame.m_AttackTick = StartAttackTick;
			Frame.m_PreFreezeTime = StartFreezeTime;
			Frame.m_FreezeTime = StartFreezeTime;
			Frame.m_PreFrozenLastTick = StartFrozenLastTick;
			Frame.m_FrozenLastTick = StartFrozenLastTick;
			Frame.m_HasWeaponInventoryState = 1;
			for(int Weapon = 0; Weapon < NUM_WEAPONS; ++Weapon)
			{
				Frame.m_aPreWeaponAmmo[Weapon] = pCharacter->Core()->m_aWeapons[Weapon].m_Ammo;
				Frame.m_aWeaponAmmo[Weapon] = pCharacter->Core()->m_aWeapons[Weapon].m_Ammo;
				Frame.m_aWeaponGot[Weapon] = pCharacter->Core()->m_aWeapons[Weapon].m_Got ? 1 : 0;
			}
			static_cast<CNetObj_CharacterCore &>(Frame.m_Character) = Frame.m_Core;
			Frame.m_Character.m_Weapon = Frame.m_Weapon;
			Frame.m_Character.m_AttackTick = Frame.m_AttackTick;
			Frame.m_Character.m_Tick = Frame.m_Tick;
		}
		m_vMacroFrames.push_back(Frame);
		m_vMacroFrameTicks.push_back(FrameIndex);
	}

	const bool Saved = SaveMacro(aMacroName);
	m_vMacroFrames = std::move(SavedFrames);
	m_vMacroFrameTicks = std::move(SavedFrameTimes);
	m_vMacroEvents = std::move(SavedEvents);
	for(int Connection = 0; Connection < NUM_DUMMIES; ++Connection)
		m_avMacroInputSamples[Connection] = std::move(SavedInputSamples[Connection]);
	str_copy(m_aMacroMapName, aSavedMapName, sizeof(m_aMacroMapName));
	m_MacroRecordingRate = SavedRecordingRate;

	if(Saved)
	{
		char aMessage[192];
		str_format(aMessage, sizeof(aMessage),
			"Fentbot: %sэкспортирован как «%s»: %u кадров (%d Гц).",
			ExportingActiveRun ? "оставшийся маршрут " : "маршрут ",
			aMacroName, FrameCount, RouteRecordRate);
		GameClient()->Echo(aMessage);
	}
	else
		GameClient()->Echo("Fentbot: не удалось записать файл макроса.");
	return Saved;
}

void CControls::ConFentBotSaveMacro(IConsole::IResult *pResult, void *pUserData)
{
	(void)pResult;
	CControls *pSelf = static_cast<CControls *>(pUserData);
	if(!pSelf->SaveFentBotRouteAsMacro())
		pSelf->GameClient()->Echo("Fentbot: экспорт макроса не выполнен.");
}

// [FENBOT / REWIND-FIX] Preserve the active route and re-anchor only its tick clock.
void CControls::OnFentBotMacroRewind(int Connection)
{
	if(Connection < 0 || Connection >= NUM_DUMMIES)
		return;

	ResetLaserUnfreezeCache(Connection);
	if(!m_FentBotActive && !m_FentBotPlanningOnly && !g_Config.m_ClAutoPass)
		return;

	if(m_MacroPracticeActive)
		m_AutoPassLastProcessedTick = m_MacroPracticeWorld.GameTick();
	else
		m_AutoPassLastProcessedTick = Client()->PredGameTick(Connection);
	m_AutoPassStuckTicks = 0;
	m_AutoPassDriftTicks = 0;

	int ClientId = GameClient()->m_aLocalIds[Connection];
	if(m_MacroPracticeActive)
		ClientId = m_MacroPracticeLocalId;
	CCharacter *pCharacter = nullptr;
	if(m_MacroPracticeActive)
		pCharacter = m_MacroPracticeWorld.GetCharacterById(ClientId);
	else
		pCharacter = GameClient()->m_PredictedWorld.GetCharacterById(ClientId);
	if(pCharacter)
		m_AutoPassLastProgressPosition = pCharacter->Core()->m_Pos;
}

// [FENBOT / DUMMY-SWAP] invalidate both slot caches without touching route/input ownership.
void CControls::OnFentBotDummySwap(int Connection)
{
	Connection = std::clamp(Connection, 0, NUM_DUMMIES - 1);
	ResetLaserUnfreezeCache(Connection);
	ResetLaserUnfreezeCache(1 - Connection);
	if(!m_FentBotActive && !m_FentBotPlanningOnly && !g_Config.m_ClAutoPass)
		return;

	// Dummy slots can have different predicted tick epochs and positions.
	// Continue from the newly selected tee without charging the old slot's
	// elapsed ticks to the active route.
	m_AutoPassLastProcessedTick = m_MacroPracticeActive ?
		m_MacroPracticeWorld.GameTick() : Client()->PredGameTick(Connection);
	m_AutoPassStuckTicks = 0;
	m_AutoPassDriftTicks = 0;

	const int ClientId = m_MacroPracticeActive ? m_MacroPracticeLocalId : GameClient()->m_aLocalIds[Connection];
	CGameWorld &World = m_MacroPracticeActive ? m_MacroPracticeWorld : GameClient()->m_PredictedWorld;
	CCharacter *pCharacter = World.GetCharacterById(ClientId);
	if(pCharacter)
		m_AutoPassLastProgressPosition = pCharacter->Core()->m_Pos;
}

// [FENBOT / REWIND-NO-RESTART] preserve the validated prefix and return to its latest checkpoint.
void CControls::BeginFentBotRecovery(int Connection, CNetObj_PlayerInput &Input, int CurrentTick, const char *pMessage)
{
	Connection = std::clamp(Connection, 0, NUM_DUMMIES - 1);
	if(!m_FentBotActive && !m_FentBotPlanningOnly && !g_Config.m_ClAutoPass)
		return;

	if(m_FentBotRecoveryPhase == EFentBotRecoveryPhase::RETURN_TO_CHECKPOINT)
	{
		// The previous virtual planner root is the checkpoint, not the tee's
		// current position. After another collision, rebuild only the temporary
		// return leg from the live character while preserving the saved checkpoint,
		// original goal, failed-action penalties and verified route history.
		const int CurrentClientId = m_MacroPracticeActive ? m_MacroPracticeLocalId : GameClient()->m_aLocalIds[Connection];
		CGameWorld &CurrentWorld = m_MacroPracticeActive ? m_MacroPracticeWorld : GameClient()->m_PredictedWorld;
		CCharacter *pCurrentCharacter = CurrentWorld.GetCharacterById(CurrentClientId);
		if(pCurrentCharacter)
			m_AutoPassLastProgressPosition = pCurrentCharacter->Core()->m_Pos;

		m_vFentBotRecoveryEscapeTiles.clear();
		m_FentBotRecoveryEscapeStartTile = -1;
		m_FentBotRecoveryEscapeActive = false;
		m_AutoPassNavInitialized = false;
		m_FentBotPlanningOnly = true;
		m_FentBotRouteReady = false;
		m_FentBotActive = true;
		m_FentBotPlanningCoreValid = false;
		m_FentBotPlanningComplete = false;
		m_FentBotPlanningRetryCount = 0;
		m_FentBotPlanningStallCount = 0;
		m_vFentBotPlanningCommands.clear();
		m_vFentBotPlanningWaypoints.clear();
		m_vFentBotPlanningCheckpoints.clear();
		m_vAutoPassCommands.clear();
		m_vAutoPassWaypoints.clear();
		m_AutoPassCommandIndex = 0;
		m_AutoPassCommandTicksRemaining = 0;
		m_AutoPassWaypointIndex = 0;
		m_AutoPassDriftTicks = 0;
		m_AutoPassStuckTicks = 0;
		m_AutoPassAutoStartPlanning = true;
		m_AutoPassAutoStartPlanningStartTick = CurrentTick;
		m_AutoPassReplanPending = true;
		m_AutoPassRetryAfter = 0;
		m_AutoPassLastProcessedTick = CurrentTick;
		m_AutoPassHasTarget = true;
		m_AutoPassTarget = m_FentBotRecovery.m_Checkpoint.m_Position;
		str_copy(m_aAutoPassTargetMapName, m_aAutoPassMapName);
		g_Config.m_ClAutoPass = 1;

		Input.m_Direction = 0;
		Input.m_Jump = 0;
		Input.m_Hook = 0;
		if(m_MacroPracticeActive)
		{
			m_MacroPracticeDirectionLeft = false;
			m_MacroPracticeDirectionRight = false;
		}
		else
		{
			m_aInputDirectionLeft[Connection] = false;
			m_aInputDirectionRight[Connection] = false;
			m_aManualHook[Connection] = false;
		}
		GameClient()->Echo(pMessage && pMessage[0] ? pMessage :
			"FENBOT/REWIND-FIX: повторный срыв возврата; перестраиваю путь к той же контрольной точке.");
		SaveFentBotProgress(true);
		return;
	}

	const int RecoveryClientId = m_MacroPracticeActive ? m_MacroPracticeLocalId : GameClient()->m_aLocalIds[Connection];
	CGameWorld &RecoveryWorld = m_MacroPracticeActive ? m_MacroPracticeWorld : GameClient()->m_PredictedWorld;
	CCharacter *pRecoveryCharacter = RecoveryWorld.GetCharacterById(RecoveryClientId);
	const std::vector<SAutoPassCommand> &vPrefixCommands =
		m_vFentBotPlanningCommands.empty() ? m_vAutoPassCommands : m_vFentBotPlanningCommands;
	const std::vector<vec2> &vPrefixWaypoints =
		m_vFentBotPlanningWaypoints.empty() ? m_vAutoPassWaypoints : m_vFentBotPlanningWaypoints;
	const int FailedCommand = std::clamp(m_AutoPassCommandIndex, 0,
		std::max(0, (int)vPrefixCommands.size() - 1));
	const SFentBotPlanningCheckpoint *pCheckpoint = nullptr;
	SFentBotPlanningCheckpoint FallbackCheckpoint{};
	for(const SFentBotPlanningCheckpoint &Checkpoint : m_vFentBotPlanningCheckpoints)
	{
		if(Checkpoint.m_CommandCount > (size_t)FailedCommand ||
			Checkpoint.m_CommandCount > vPrefixCommands.size() ||
			Checkpoint.m_WaypointCount > vPrefixWaypoints.size())
			continue;
		if(!pCheckpoint || Checkpoint.m_CommandCount > pCheckpoint->m_CommandCount)
			pCheckpoint = &Checkpoint;
	}

	// A runtime route may outlive its planner scratch buffer. Fall back to the
	// last confirmed waypoint instead of idling or resetting the whole run.
	if(!pCheckpoint)
	{
		FallbackCheckpoint.m_Core = m_FentBotPlanningCore;
		FallbackCheckpoint.m_Core.m_Pos = m_AutoPassLastProgressPosition;
		if(pRecoveryCharacter)
		{
			FallbackCheckpoint.m_Core = *pRecoveryCharacter->Core();
			FallbackCheckpoint.m_Core.m_Pos = m_AutoPassLastProgressPosition;
			FallbackCheckpoint.m_TeleCheckpoint = pRecoveryCharacter->m_TeleCheckpoint;
			FallbackCheckpoint.m_MoveRestrictions = pRecoveryCharacter->GetMoveRestrictions();
			FallbackCheckpoint.m_TuneZone = pRecoveryCharacter->GetPureTuneZone();
		}
		else
		{
			FallbackCheckpoint.m_TeleCheckpoint = m_FentBotPlanningTeleCheckpoint;
			FallbackCheckpoint.m_MoveRestrictions = m_FentBotPlanningMoveRestrictions;
			FallbackCheckpoint.m_TuneZone = m_FentBotPlanningTuneZone;
		}
		FallbackCheckpoint.m_CommandCount = (size_t)std::max(0, FailedCommand);
		FallbackCheckpoint.m_WaypointCount = 0;
		if(!vPrefixWaypoints.empty())
			FallbackCheckpoint.m_WaypointCount = std::min(vPrefixWaypoints.size(), (size_t)std::max(1, m_AutoPassWaypointIndex));
		if(!vPrefixWaypoints.empty())
		{
			const size_t SafeWaypoint = std::min(FallbackCheckpoint.m_WaypointCount - 1,
				vPrefixWaypoints.size() - 1);
			FallbackCheckpoint.m_Core.m_Pos = vPrefixWaypoints[SafeWaypoint];
		}
		pCheckpoint = &FallbackCheckpoint;
	}

	m_FentBotRecovery = {};
	m_FentBotRecovery.m_Checkpoint.m_Position = pCheckpoint->m_Core.m_Pos;
	m_FentBotRecovery.m_Checkpoint.m_CommandCount = pCheckpoint->m_CommandCount;
	m_FentBotRecovery.m_Checkpoint.m_WaypointCount = pCheckpoint->m_WaypointCount;
	m_FentBotRecovery.m_Checkpoint.m_TeleCheckpoint = pCheckpoint->m_TeleCheckpoint;
	m_FentBotRecovery.m_Checkpoint.m_MoveRestrictions = pCheckpoint->m_MoveRestrictions;
	m_FentBotRecovery.m_Checkpoint.m_TuneZone = pCheckpoint->m_TuneZone;
	m_FentBotRecovery.m_OriginalHasTarget = m_AutoPassHasTarget;
	m_FentBotRecovery.m_OriginalUsingCustomTarget = m_AutoPassUsingCustomTarget;
	m_FentBotRecovery.m_OriginalTarget = m_AutoPassTarget;
	m_FentBotRecovery.m_OriginalGoal = m_AutoPassGoal;
	str_copy(m_FentBotRecovery.m_aOriginalTargetMapName, m_aAutoPassTargetMapName);
	str_copy(m_FentBotRecovery.m_aOriginalRouteMapName, m_aAutoPassMapName);
	m_FentBotRecovery.m_Valid = true;

	// Keep the verified prefix and drop only the failed segment and its suffix.
	for(size_t Index = 0; Index < pCheckpoint->m_CommandCount && Index < vPrefixCommands.size(); ++Index)
	{
		if(m_vFentBotHistoryCommands.size() >= 200000)
			m_vFentBotHistoryCommands.erase(m_vFentBotHistoryCommands.begin());
		m_vFentBotHistoryCommands.push_back(vPrefixCommands[Index]);
	}
	for(size_t Index = 0; Index < pCheckpoint->m_WaypointCount && Index < vPrefixWaypoints.size(); ++Index)
	{
		const vec2 Waypoint = vPrefixWaypoints[Index];
		if(m_vFentBotHistoryWaypoints.empty() ||
			distance(m_vFentBotHistoryWaypoints.back(), Waypoint) > 2.0f)
		{
			if(m_vFentBotHistoryWaypoints.size() >= 2000000)
				m_vFentBotHistoryWaypoints.erase(m_vFentBotHistoryWaypoints.begin());
			m_vFentBotHistoryWaypoints.push_back(Waypoint);
		}
	}

	if(pRecoveryCharacter)
		m_AutoPassLastProgressPosition = pRecoveryCharacter->Core()->m_Pos;
	m_FentBotRecoveryPhase = EFentBotRecoveryPhase::RETURN_TO_CHECKPOINT;
	m_vFentBotRecoveryEscapeTiles.clear();
	m_FentBotRecoveryEscapeStartTile = -1;
	m_FentBotRecoveryEscapeActive = false;
	m_AutoPassNavInitialized = false;
	m_AutoPassHasTarget = true;
	m_AutoPassTarget = pCheckpoint->m_Core.m_Pos;
	str_copy(m_aAutoPassTargetMapName, m_aAutoPassMapName);

	m_vAutoPassCommands.clear();
	m_vAutoPassWaypoints.clear();
	m_vFentBotPlanningCommands.clear();
	m_vFentBotPlanningWaypoints.clear();
	m_vFentBotPlanningCheckpoints.clear();
	m_FentBotPlanningCoreValid = false;
	m_FentBotPlanningComplete = false;
	m_FentBotPlanningRetryCount = 0;
	m_FentBotPlanningStallCount = 0;
	m_AutoPassCommandIndex = 0;
	m_AutoPassCommandTicksRemaining = 0;
	m_AutoPassWaypointIndex = 0;
	m_AutoPassDriftTicks = 0;
	m_AutoPassStuckTicks = 0;
	m_AutoPassLastProcessedTick = CurrentTick;
	m_AutoPassReplanPending = true;
	m_AutoPassRetryAfter = 0;
	m_FentBotPlanningOnly = true;
	m_FentBotRouteReady = false;
	m_FentBotActive = true;
	m_AutoPassAutoStartPlanning = true;
	m_AutoPassAutoStartPlanningStartTick = CurrentTick;
	g_Config.m_ClAutoPass = 1;

	Input.m_Direction = 0;
	Input.m_Jump = 0;
	Input.m_Hook = 0;
	if(m_MacroPracticeActive)
	{
		m_MacroPracticeDirectionLeft = false;
		m_MacroPracticeDirectionRight = false;
	}
	else
	{
		m_aInputDirectionLeft[Connection] = false;
		m_aInputDirectionRight[Connection] = false;
		m_aManualHook[Connection] = false;
	}
	GameClient()->Echo(pMessage && pMessage[0] ? pMessage :
		"FENBOT/REWIND-FIX: возвращаюсь к последней безопасной контрольной точке.");
	SaveFentBotProgress(true);
}

void CControls::ResumeFentBotFromRecoveryCheckpoint(int Connection, CCharacter *pCharacter, CNetObj_PlayerInput &Input, int CurrentTick)
{
	Connection = std::clamp(Connection, 0, NUM_DUMMIES - 1);
	if(!pCharacter || !m_FentBotRecovery.m_Valid ||
		m_FentBotRecoveryPhase != EFentBotRecoveryPhase::RETURN_TO_CHECKPOINT)
		return;

	// Restore the original finish/custom target and seed the next search from
	// the physical state at the reached checkpoint or its resolved safe tile.
	// The old verified prefix is kept in m_vFentBotHistoryCommands/Waypoints.
	m_AutoPassHasTarget = m_FentBotRecovery.m_OriginalHasTarget;
	m_AutoPassTarget = m_FentBotRecovery.m_OriginalTarget;
	str_copy(m_aAutoPassTargetMapName, m_FentBotRecovery.m_aOriginalTargetMapName);
	str_copy(m_aAutoPassMapName, m_FentBotRecovery.m_aOriginalRouteMapName);
	m_AutoPassUsingCustomTarget = m_FentBotRecovery.m_OriginalUsingCustomTarget;
	m_AutoPassGoal = m_FentBotRecovery.m_OriginalGoal;

	m_FentBotPlanningCore = *pCharacter->Core();
	m_FentBotPlanningTeleCheckpoint = pCharacter->m_TeleCheckpoint;
	m_FentBotPlanningMoveRestrictions = pCharacter->GetMoveRestrictions();
	m_FentBotPlanningTuneZone = pCharacter->GetPureTuneZone();
	m_FentBotPlanningCoreValid = true;
	m_FentBotPlanningComplete = false;
	m_FentBotPlanningRetryCount = 0;
	m_FentBotPlanningStallCount = 0;
	m_FentBotPlanningStartPosition = pCharacter->Core()->m_Pos;

	m_vFentBotPlanningCommands.clear();
	m_vFentBotPlanningWaypoints.clear();
	m_vFentBotPlanningWaypoints.push_back(pCharacter->Core()->m_Pos);
	m_vFentBotPlanningCheckpoints.clear();
	SFentBotPlanningCheckpoint Checkpoint;
	Checkpoint.m_Core = *pCharacter->Core();
	Checkpoint.m_CommandCount = 0;
	Checkpoint.m_WaypointCount = 1;
	Checkpoint.m_TeleCheckpoint = pCharacter->m_TeleCheckpoint;
	Checkpoint.m_MoveRestrictions = pCharacter->GetMoveRestrictions();
	Checkpoint.m_TuneZone = pCharacter->GetPureTuneZone();
	m_vFentBotPlanningCheckpoints.push_back(Checkpoint);

	m_vAutoPassCommands.clear();
	m_vAutoPassWaypoints.clear();
	m_AutoPassCommandIndex = 0;
	m_AutoPassCommandTicksRemaining = 0;
	m_AutoPassWaypointIndex = 0;
	m_AutoPassDriftTicks = 0;
	m_AutoPassStuckTicks = 0;
	m_AutoPassLastProgressPosition = pCharacter->Core()->m_Pos;
	m_AutoPassLastProcessedTick = CurrentTick;
	m_AutoPassReplanPending = true;
	m_AutoPassRetryAfter = 0;
	m_FentBotRecoveryPhase = EFentBotRecoveryPhase::REPLAN_FROM_CHECKPOINT;
	m_FentBotRecoveryWaitForThaw = false;
	m_FentBotRecoveryFreezeConfirmed = false;
	m_FentBotRecoveryFreezeContactTick = -1;
	m_vFentBotRecoveryEscapeTiles.clear();
	m_FentBotRecoveryEscapeStartTile = -1;
	m_FentBotRecoveryEscapeActive = false;
	m_AutoPassNavInitialized = false;
	m_FentBotPlanningOnly = true;
	m_FentBotRouteReady = false;
	m_FentBotActive = true;
	m_AutoPassAutoStartPlanning = true;
	m_AutoPassAutoStartPlanningStartTick = CurrentTick;
	g_Config.m_ClAutoPass = 1;

	Input.m_Direction = 0;
	Input.m_Jump = 0;
	Input.m_Hook = 0;
	if(m_MacroPracticeActive)
	{
		m_MacroPracticeDirectionLeft = false;
		m_MacroPracticeDirectionRight = false;
	}
	else
	{
		m_aInputDirectionLeft[Connection] = false;
		m_aInputDirectionRight[Connection] = false;
		m_aManualHook[Connection] = false;
	}
	GameClient()->Echo("FENBOT/REWIND-FIX: безопасная точка возврата достигнута; продолжаю поиск от неё.");
	SaveFentBotProgress(true);
}

void CControls::StopFentBot()
{
	m_AutoPassRespawnPending = false;
	m_AutoPassRespawnAutoStart = false;
	if(m_FentBotActive || m_FentBotRouteReady)
		SaveFentBotProgress(true);
	g_Config.m_ClAutoPass = 0;
	m_FentBotPlanningOnly = false;
	m_FentBotRouteReady = false;
	m_FentBotActive = false;
	ResetAutoPassPath();

	// Stop takes effect in the same UI/input event: don't wait for the next
	// route segment and don't leave a held movement or hook state behind.
	const int Dummy = std::clamp(g_Config.m_ClDummy, 0, NUM_DUMMIES - 1);
	if(m_MacroPracticeActive)
	{
		m_MacroPracticeInput.m_Direction = 0;
		m_MacroPracticeInput.m_Jump = 0;
		m_MacroPracticeInput.m_Hook = 0;
		m_MacroPracticeDirectionLeft = false;
		m_MacroPracticeDirectionRight = false;
	}
	else
	{
		m_aInputData[Dummy].m_Direction = 0;
		m_aInputData[Dummy].m_Jump = 0;
		m_aInputData[Dummy].m_Hook = 0;
		m_aInputDirectionLeft[Dummy] = 0;
		m_aInputDirectionRight[Dummy] = 0;
		m_aManualHook[Dummy] = false;
	}
	GameClient()->Echo("Fentbot остановлен.");
}
