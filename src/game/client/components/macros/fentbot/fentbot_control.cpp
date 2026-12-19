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
	if(!m_FentBotRouteReady || !m_FentBotPlanningComplete || m_vAutoPassCommands.empty())
	{
		GameClient()->Echo("Fentbot: сначала построй полный маршрут.");
		return false;
	}
	if(m_MacroRecording || m_MacroPlaying || m_MacroPlaybackLive)
	{
		GameClient()->Echo("Fentbot: останови текущую запись или воспроизведение перед экспортом.");
		return false;
	}
	if(m_AutoPassGrenadePhase != 0)
	{
		GameClient()->Echo("Fentbot: маршрут ещё содержит незавершённый гранатный этап. Экспорт пока недоступен.");
		return false;
	}

	const int Dummy = std::clamp(g_Config.m_ClDummy, 0, NUM_DUMMIES - 1);
	CGameWorld &RouteWorld = m_MacroPracticeActive ? m_MacroPracticeWorld : GameClient()->m_PredictedWorld;
	const int ClientId = m_MacroPracticeActive ? m_MacroPracticeLocalId : GameClient()->m_aLocalIds[Dummy];
	CCharacter *pCharacter = RouteWorld.GetCharacterById(ClientId);
	const char *pCurrentMap = GameClient()->Map() ? GameClient()->Map()->BaseName() : "";
	if(!pCharacter || !pCurrentMap[0] || str_comp_nocase(m_aAutoPassMapName, pCurrentMap) != 0 ||
		distance(pCharacter->Core()->m_Pos, m_AutoPassLastProgressPosition) > 32.0f)
	{
		GameClient()->Echo("Fentbot: стартовая позиция или карта изменилась. Перестрой маршрут перед экспортом.");
		return false;
	}

	uint64_t TotalTicks = 0;
	for(const SAutoPassCommand &Command : m_vAutoPassCommands)
	{
		if(Command.m_DurationTicks <= 0)
		{
			GameClient()->Echo("Fentbot: маршрут содержит некорректную длительность действия.");
			return false;
		}
		TotalTicks += (uint64_t)Command.m_DurationTicks;
		if(TotalTicks > (uint64_t)MACRO_MAX_FILE_FRAMES)
		{
			GameClient()->Echo("Fentbot: маршрут длиннее предельной длительности макроса при 50 Гц.");
			return false;
		}
	}
	if(TotalTicks == 0)
		return false;

	// One saved frame is one simulated source tick. Never downsample a route:
	// that would change hook/fire press and release boundaries.
	const int RouteRecordRate = SERVER_TICK_SPEED;
	const int SourceTicksPerFrame = 1;
	const uint64_t FrameCount64 = TotalTicks;
	if(FrameCount64 == 0 || FrameCount64 > MACRO_MAX_FILE_FRAMES)
	{
		GameClient()->Echo("Fentbot: маршрут превышает лимит кадров макроса.");
		return false;
	}
	const uint32_t FrameCount = (uint32_t)FrameCount64;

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

	// SaveMacro writes the standard .dmacro format. Temporarily stage an
	// input-only timeline, then restore every in-memory macro buffer so an
	// already loaded recording or playback is never overwritten by export.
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
	const int StartWeapon = pCharacter->GetActiveWeapon();
	const int StartAttackTick = pCharacter->GetAttackTick();
	const int StartFreezeTime = pCharacter->m_FreezeTime;
	const int StartFrozenLastTick = pCharacter->m_FrozenLastTick ? 1 : 0;

	uint32_t FrameIndex = 0;
	int CommandIndex = 0;
	uint64_t CommandEndTick = (uint64_t)m_vAutoPassCommands.front().m_DurationTicks;
	for(; FrameIndex < FrameCount; ++FrameIndex)
	{
		const uint64_t SourceTick = (uint64_t)FrameIndex * SourceTicksPerFrame;
		while(CommandIndex + 1 < (int)m_vAutoPassCommands.size() && SourceTick >= CommandEndTick)
		{
			++CommandIndex;
			CommandEndTick += (uint64_t)m_vAutoPassCommands[CommandIndex].m_DurationTicks;
		}
		const SAutoPassCommand &Command = m_vAutoPassCommands[CommandIndex];

		CNetObj_PlayerInput Input{};
		Input.m_PlayerFlags = PLAYERFLAG_PLAYING;
		Input.m_Direction = std::clamp(Command.m_Direction, -1, 1);
		Input.m_Jump = Command.m_Jump ? 1 : 0;
		Input.m_Hook = Command.m_Hook ? 1 : 0;
		Input.m_TargetX = Command.m_TargetX;
		Input.m_TargetY = Command.m_TargetY;
		if(Input.m_TargetX == 0 && Input.m_TargetY == 0)
			Input.m_TargetX = 1;

		SMacroFrame Frame{};
		Frame.m_Input = Input;
		Frame.m_ClientId = -2 - Dummy;
		Frame.m_Tick = (int)FrameIndex + 1;
		Frame.m_ShowHookColl = m_aShowHookColl[Dummy] != 0;
		Frame.m_HasCoordinates = 0;
		if(FrameIndex == 0)
		{
			// Preserve the exact starting snapshot for macro preview and restore.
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
		char aMessage[160];
		str_format(aMessage, sizeof(aMessage), "Fentbot: маршрут сохранён как «%s»: %u кадров, %llu исходных тиков, %d кадров/с.", aMacroName, FrameIndex, (unsigned long long)TotalTicks, RouteRecordRate);
		GameClient()->Echo(aMessage);
	}
	else
		GameClient()->Echo("Fentbot: не удалось записать файл макроса.");
	return Saved;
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
}

bool CControls::SaveFentBotProgress(bool Force)
{
	constexpr uint32_t ProgressMagic = 0x544E4546;
	constexpr uint32_t ProgressVersion = 1;
	constexpr uint32_t MaxCommands = 200000;
	constexpr uint32_t MaxWaypoints = 2000000;
	constexpr uint32_t MaxPathPoints = 2000000;
	constexpr uint32_t MaxFailures = 512;

	if((!m_FentBotActive && !m_FentBotRouteReady) || m_vAutoPassCommands.empty() || m_vAutoPassWaypoints.empty() ||
		m_AutoPassCommandIndex < 0 || m_AutoPassCommandIndex >= (int)m_vAutoPassCommands.size() ||
		m_AutoPassWaypointIndex < 0 || m_AutoPassWaypointIndex >= (int)m_vAutoPassWaypoints.size() ||
		m_AutoPassCommandTicksRemaining <= 0)
		return false;
	if(m_vAutoPassCommands.size() > MaxCommands || m_vAutoPassWaypoints.size() > MaxWaypoints ||
		m_vAutoPassFailures.size() > MaxFailures)
		return false;

	const int64_t Now = time_get();
	if(!Force && m_FentBotLastProgressSaveTime > 0 &&
		Now - m_FentBotLastProgressSaveTime < time_freq() / 2)
		return true;

	const int Dummy = std::clamp(g_Config.m_ClDummy, 0, NUM_DUMMIES - 1);
	CGameWorld &World = m_MacroPracticeActive ? m_MacroPracticeWorld : GameClient()->m_PredictedWorld;
	const int ClientId = m_MacroPracticeActive ? m_MacroPracticeLocalId : GameClient()->m_aLocalIds[Dummy];
	CCharacter *pCharacter = World.GetCharacterById(ClientId);
	if(!pCharacter)
		return false;

	const char *pCurrentMap = GameClient()->Map() ? GameClient()->Map()->BaseName() : "";
	if(!pCurrentMap[0] || str_comp_nocase(m_aAutoPassMapName, pCurrentMap) != 0)
		return false;

	uint64_t TotalPathPoints = 0;
	for(const SAutoPassCommand &Command : m_vAutoPassCommands)
	{
		if(Command.m_DurationTicks <= 0 || Command.m_vPathPositions.size() > MaxPathPoints)
			return false;
		TotalPathPoints += Command.m_vPathPositions.size();
		if(TotalPathPoints > MaxPathPoints)
			return false;
	}

	Storage()->CreateFolder("fentbot", IStorage::TYPE_SAVE);
	const char *pPath = "fentbot/progress.bin";
	const char *pTempPath = "fentbot/progress.tmp";
	const char *pBackupPath = "fentbot/progress.bak";
	Storage()->RemoveFile(pTempPath, IStorage::TYPE_SAVE);

	IOHANDLE File = Storage()->OpenFile(pTempPath, IOFLAG_WRITE, IStorage::TYPE_SAVE);
	if(!File)
		return false;

	auto Write = [&](const void *pData, size_t Size) {
		return io_write(File, pData, (int64_t)Size) == (int64_t)Size;
	};
	const uint32_t CommandCount = (uint32_t)m_vAutoPassCommands.size();
	const uint32_t WaypointCount = (uint32_t)m_vAutoPassWaypoints.size();
	const uint32_t FailureCount = (uint32_t)m_vAutoPassFailures.size();
	const int32_t CommandIndex = m_AutoPassCommandIndex;
	const int32_t CommandTicksRemaining = m_AutoPassCommandTicksRemaining;
	const int32_t WaypointIndex = m_AutoPassWaypointIndex;
	const int32_t DriftTicks = m_AutoPassDriftTicks;
	const int32_t StuckTicks = m_AutoPassStuckTicks;
	const uint8_t UsingCustomTarget = m_AutoPassUsingCustomTarget ? 1 : 0;
	const vec2 SavedProgressPosition = m_AutoPassLastProgressPosition;
	const vec2 SavedCurrentPosition = pCharacter->Core()->m_Pos;
	const vec2 SavedGoal = m_AutoPassGoal;
	char aStoredMapName[sizeof(m_aAutoPassMapName)];
	str_copy(aStoredMapName, m_aAutoPassMapName, sizeof(aStoredMapName));

	bool Written =
		Write(&ProgressMagic, sizeof(ProgressMagic)) &&
		Write(&ProgressVersion, sizeof(ProgressVersion)) &&
		Write(&CommandCount, sizeof(CommandCount)) &&
		Write(&WaypointCount, sizeof(WaypointCount)) &&
		Write(&FailureCount, sizeof(FailureCount)) &&
		Write(&CommandIndex, sizeof(CommandIndex)) &&
		Write(&CommandTicksRemaining, sizeof(CommandTicksRemaining)) &&
		Write(&WaypointIndex, sizeof(WaypointIndex)) &&
		Write(&DriftTicks, sizeof(DriftTicks)) &&
		Write(&StuckTicks, sizeof(StuckTicks)) &&
		Write(&UsingCustomTarget, sizeof(UsingCustomTarget)) &&
		Write(&SavedProgressPosition, sizeof(SavedProgressPosition)) &&
		Write(&SavedCurrentPosition, sizeof(SavedCurrentPosition)) &&
		Write(&SavedGoal, sizeof(SavedGoal)) &&
		Write(aStoredMapName, sizeof(aStoredMapName));

	if(Written)
		Written = Write(m_vAutoPassWaypoints.data(), m_vAutoPassWaypoints.size() * sizeof(vec2));

	for(const SAutoPassCommand &Command : m_vAutoPassCommands)
	{
		if(!Written)
			break;
		const int32_t Direction = Command.m_Direction;
		const int32_t Jump = Command.m_Jump;
		const int32_t Hook = Command.m_Hook;
		const int32_t TargetX = Command.m_TargetX;
		const int32_t TargetY = Command.m_TargetY;
		const int32_t DurationTicks = Command.m_DurationTicks;
		const uint8_t GrenadeBoost = Command.m_GrenadeBoost ? 1 : 0;
		const int32_t GrenadeWaitTicks = Command.m_GrenadeWaitTicks;
		const uint32_t PathPointCount = (uint32_t)Command.m_vPathPositions.size();
		Written =
			Write(&Direction, sizeof(Direction)) &&
			Write(&Jump, sizeof(Jump)) &&
			Write(&Hook, sizeof(Hook)) &&
			Write(&TargetX, sizeof(TargetX)) &&
			Write(&TargetY, sizeof(TargetY)) &&
			Write(&DurationTicks, sizeof(DurationTicks)) &&
			Write(&Command.m_EndPosition, sizeof(Command.m_EndPosition)) &&
			Write(&GrenadeBoost, sizeof(GrenadeBoost)) &&
			Write(&Command.m_GrenadeAim, sizeof(Command.m_GrenadeAim)) &&
			Write(&GrenadeWaitTicks, sizeof(GrenadeWaitTicks)) &&
			Write(&PathPointCount, sizeof(PathPointCount));
		if(Written && PathPointCount > 0)
			Written = Write(Command.m_vPathPositions.data(), (size_t)PathPointCount * sizeof(vec2));
	}

	if(Written)
	{
		for(const SAutoPassFailure &Failure : m_vAutoPassFailures)
		{
			const int32_t aFailure[] = {
				Failure.m_TileIndex, Failure.m_Direction, Failure.m_Jump,
				Failure.m_Hook, Failure.m_AimSector, Failure.m_FailureCount};
			if(!Write(aFailure, sizeof(aFailure)))
			{
				Written = false;
				break;
			}
		}
	}
	io_close(File);
	if(!Written)
	{
		Storage()->RemoveFile(pTempPath, IStorage::TYPE_SAVE);
		return false;
	}

	const bool HadPrevious = Storage()->FileExists(pPath, IStorage::TYPE_SAVE);
	Storage()->RemoveFile(pBackupPath, IStorage::TYPE_SAVE);
	if(HadPrevious && !Storage()->RenameFile(pPath, pBackupPath, IStorage::TYPE_SAVE))
	{
		Storage()->RemoveFile(pTempPath, IStorage::TYPE_SAVE);
		return false;
	}
	if(!Storage()->RenameFile(pTempPath, pPath, IStorage::TYPE_SAVE))
	{
		if(HadPrevious)
			Storage()->RenameFile(pBackupPath, pPath, IStorage::TYPE_SAVE);
		Storage()->RemoveFile(pTempPath, IStorage::TYPE_SAVE);
		return false;
	}
	if(HadPrevious)
		Storage()->RemoveFile(pBackupPath, IStorage::TYPE_SAVE);

	m_FentBotLastProgressSaveTime = Now;
	if(Force)
		GameClient()->Echo("Fentbot: прогресс маршрута сохранён в fentbot/progress.bin.");
	return true;
}

bool CControls::LoadFentBotProgress()
{
	constexpr uint32_t ProgressMagic = 0x544E4546;
	constexpr uint32_t ProgressVersion = 1;
	constexpr uint32_t MaxCommands = 200000;
	constexpr uint32_t MaxWaypoints = 2000000;
	constexpr uint32_t MaxPathPoints = 2000000;
	constexpr uint32_t MaxFailures = 512;

	if(m_MacroRecording || m_MacroPlaying || m_MacroPlaybackLive)
	{
		GameClient()->Echo("Fentbot: сначала останови запись или воспроизведение макроса.");
		return false;
	}
	if(Client()->State() != IClient::STATE_ONLINE || !GameClient()->Map())
	{
		GameClient()->Echo("Fentbot: загрузка прогресса доступна только на подключённой карте.");
		return false;
	}

	IOHANDLE File = Storage()->OpenFile("fentbot/progress.bin", IOFLAG_READ, IStorage::TYPE_SAVE);
	if(!File)
		File = Storage()->OpenFile("fentbot/progress.bak", IOFLAG_READ, IStorage::TYPE_SAVE);
	if(!File)
	{
		GameClient()->Echo("Fentbot: файл сохранённого прогресса не найден.");
		return false;
	}

	auto Read = [&](void *pData, size_t Size) {
		return io_read(File, pData, (int64_t)Size) == (int64_t)Size;
	};

	uint32_t Magic = 0;
	uint32_t Version = 0;
	uint32_t CommandCount = 0;
	uint32_t WaypointCount = 0;
	uint32_t FailureCount = 0;
	int32_t CommandIndex = -1;
	int32_t CommandTicksRemaining = 0;
	int32_t WaypointIndex = -1;
	int32_t DriftTicks = 0;
	int32_t StuckTicks = 0;
	uint8_t UsingCustomTarget = 0;
	vec2 SavedProgressPosition{};
	vec2 SavedCurrentPosition{};
	vec2 SavedGoal{};
	char aStoredMapName[sizeof(m_aAutoPassMapName)]{};

	bool ReadOk =
		Read(&Magic, sizeof(Magic)) &&
		Read(&Version, sizeof(Version)) &&
		Read(&CommandCount, sizeof(CommandCount)) &&
		Read(&WaypointCount, sizeof(WaypointCount)) &&
		Read(&FailureCount, sizeof(FailureCount)) &&
		Read(&CommandIndex, sizeof(CommandIndex)) &&
		Read(&CommandTicksRemaining, sizeof(CommandTicksRemaining)) &&
		Read(&WaypointIndex, sizeof(WaypointIndex)) &&
		Read(&DriftTicks, sizeof(DriftTicks)) &&
		Read(&StuckTicks, sizeof(StuckTicks)) &&
		Read(&UsingCustomTarget, sizeof(UsingCustomTarget)) &&
		Read(&SavedProgressPosition, sizeof(SavedProgressPosition)) &&
		Read(&SavedCurrentPosition, sizeof(SavedCurrentPosition)) &&
		Read(&SavedGoal, sizeof(SavedGoal)) &&
		Read(aStoredMapName, sizeof(aStoredMapName));

	aStoredMapName[sizeof(aStoredMapName) - 1] = '\0';
	ReadOk =
		ReadOk && Magic == ProgressMagic && Version == ProgressVersion &&
		CommandCount > 0 && CommandCount <= MaxCommands &&
		WaypointCount > 0 && WaypointCount <= MaxWaypoints &&
		FailureCount <= MaxFailures && CommandIndex >= 0 &&
		(uint32_t)CommandIndex < CommandCount && CommandTicksRemaining > 0 &&
		WaypointIndex >= 0 && (uint32_t)WaypointIndex < WaypointCount &&
		UsingCustomTarget <= 1 && aStoredMapName[0] != '\0';

	std::vector<SAutoPassCommand> vCommands;
	std::vector<vec2> vWaypoints;
	std::vector<SAutoPassFailure> vFailures;
	if(ReadOk)
	{
		vWaypoints.resize(WaypointCount);
		ReadOk = Read(vWaypoints.data(), vWaypoints.size() * sizeof(vec2));
	}
	uint64_t TotalPathPoints = 0;
	if(ReadOk)
	{
		vCommands.reserve(CommandCount);
		for(uint32_t Index = 0; Index < CommandCount && ReadOk; ++Index)
		{
			SAutoPassCommand Command;
			int32_t Direction = 0;
			int32_t Jump = 0;
			int32_t Hook = 0;
			int32_t TargetX = 1;
			int32_t TargetY = 0;
			int32_t DurationTicks = 0;
			uint8_t GrenadeBoost = 0;
			int32_t GrenadeWaitTicks = 0;
			uint32_t PathPointCount = 0;
			ReadOk =
				Read(&Direction, sizeof(Direction)) &&
				Read(&Jump, sizeof(Jump)) &&
				Read(&Hook, sizeof(Hook)) &&
				Read(&TargetX, sizeof(TargetX)) &&
				Read(&TargetY, sizeof(TargetY)) &&
				Read(&DurationTicks, sizeof(DurationTicks)) &&
				Read(&Command.m_EndPosition, sizeof(Command.m_EndPosition)) &&
				Read(&GrenadeBoost, sizeof(GrenadeBoost)) &&
				Read(&Command.m_GrenadeAim, sizeof(Command.m_GrenadeAim)) &&
				Read(&GrenadeWaitTicks, sizeof(GrenadeWaitTicks)) &&
				Read(&PathPointCount, sizeof(PathPointCount));
			if(!ReadOk)
				break;
			TotalPathPoints += PathPointCount;
			if(Direction < -1 || Direction > 1 || (Jump != 0 && Jump != 1) ||
				(Hook != 0 && Hook != 1) || DurationTicks <= 0 ||
				GrenadeBoost > 1 || GrenadeWaitTicks < 0 || GrenadeWaitTicks > 500 ||
				TotalPathPoints > MaxPathPoints)
			{
				ReadOk = false;
				break;
			}
			Command.m_Direction = Direction;
			Command.m_Jump = Jump;
			Command.m_Hook = Hook;
			Command.m_TargetX = TargetX;
			Command.m_TargetY = TargetY;
			Command.m_DurationTicks = DurationTicks;
			Command.m_GrenadeBoost = GrenadeBoost != 0;
			Command.m_GrenadeWaitTicks = GrenadeWaitTicks;
			if(PathPointCount > 0)
			{
				Command.m_vPathPositions.resize(PathPointCount);
				ReadOk = Read(Command.m_vPathPositions.data(), (size_t)PathPointCount * sizeof(vec2));
			}
			if(ReadOk)
				vCommands.push_back(std::move(Command));
		}
	}
	if(ReadOk)
	{
		vFailures.reserve(FailureCount);
		for(uint32_t Index = 0; Index < FailureCount; ++Index)
		{
			int32_t aFailure[6]{};
			if(!Read(aFailure, sizeof(aFailure)))
			{
				ReadOk = false;
				break;
			}
			SAutoPassFailure Failure;
			Failure.m_TileIndex = aFailure[0];
			Failure.m_Direction = aFailure[1];
			Failure.m_Jump = aFailure[2];
			Failure.m_Hook = aFailure[3];
			Failure.m_AimSector = aFailure[4];
			Failure.m_FailureCount = std::clamp(aFailure[5], 1, 8);
			vFailures.push_back(Failure);
		}
	}
	io_close(File);
	if(!ReadOk || vCommands.size() != CommandCount)
	{
		GameClient()->Echo("Fentbot: файл прогресса повреждён или имеет неподдерживаемый формат.");
		return false;
	}

	const char *pCurrentMap = GameClient()->Map()->BaseName();
	if(str_comp_nocase(aStoredMapName, pCurrentMap) != 0)
	{
		GameClient()->Echo("Fentbot: сохранённый маршрут относится к другой карте.");
		return false;
	}
	const int Dummy = std::clamp(g_Config.m_ClDummy, 0, NUM_DUMMIES - 1);
	const int ClientId = m_MacroPracticeActive ? m_MacroPracticeLocalId : GameClient()->m_aLocalIds[Dummy];
	CGameWorld &ResumeWorld = m_MacroPracticeActive ? m_MacroPracticeWorld : GameClient()->m_PredictedWorld;
	CCharacter *pCharacter = ResumeWorld.GetCharacterById(ClientId);
	if(!pCharacter || distance(pCharacter->Core()->m_Pos, SavedCurrentPosition) > 32.0f)
	{
		GameClient()->Echo("Fentbot: позиция не совпадает с последней сохранённой точкой. Сначала верни тии к точке сохранения.");
		return false;
	}

	m_vAutoPassCommands = std::move(vCommands);
	m_vAutoPassWaypoints = std::move(vWaypoints);
	m_vAutoPassFailures = std::move(vFailures);
	m_AutoPassCommandIndex = CommandIndex;
	m_AutoPassCommandTicksRemaining = std::min(CommandTicksRemaining,
		m_vAutoPassCommands[CommandIndex].m_DurationTicks);
	m_AutoPassWaypointIndex = WaypointIndex;
	m_AutoPassDriftTicks = std::clamp(DriftTicks, 0, SERVER_TICK_SPEED * 10);
	m_AutoPassStuckTicks = std::clamp(StuckTicks, 0, SERVER_TICK_SPEED * 10);
	m_AutoPassLastProgressPosition = SavedCurrentPosition;
	m_AutoPassGoal = SavedGoal;
	m_AutoPassUsingCustomTarget = UsingCustomTarget != 0;
	str_copy(m_aAutoPassMapName, aStoredMapName, sizeof(m_aAutoPassMapName));
	m_AutoPassReplanPending = false;
	m_AutoPassRetryAfter = 0;
	m_AutoPassGrenadePhase = 0;
	m_AutoPassLastProcessedTick = Client()->PredGameTick(Dummy);
	m_FentBotPlanningComplete = true;
	m_FentBotPlanningOnly = false;
	m_FentBotRouteReady = true;
	m_FentBotActive = false;
	m_FentBotLastProgressSaveTime = 0;
	StartFentBot();
	if(m_FentBotActive)
		GameClient()->Echo("Fentbot: сохранённый прогресс восстановлен, продолжаю с сохранённого тика.");
	return m_FentBotActive;
}

void CControls::ConFentBotSaveProgress(IConsole::IResult *pResult, void *pUserData)
{
	(void)pResult;
	CControls *pSelf = static_cast<CControls *>(pUserData);
	if(!pSelf->SaveFentBotProgress(true))
		pSelf->GameClient()->Echo("Fentbot: нет активного маршрута для сохранения или запись файла не удалась.");
}

void CControls::ConFentBotResumeProgress(IConsole::IResult *pResult, void *pUserData)
{
	(void)pResult;
	static_cast<CControls *>(pUserData)->LoadFentBotProgress();
}

void CControls::StopFentBot()
{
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
