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
