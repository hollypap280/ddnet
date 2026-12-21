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

// [FENBOT / WEAPONS-TP] tick-synchronous grenade execution and freeze safety.

void CControls::ApplyAutoPassInput(int Dummy, CNetObj_PlayerInput *pPracticeInput)
{
	Dummy = std::clamp(Dummy, 0, NUM_DUMMIES - 1);
	const bool PracticeRoute = pPracticeInput != nullptr;
	// Rebase against the currently active simulation clock before any pause
	// branch. A suspended route must not consume ticks when it resumes.
	const int CurrentTick = m_MacroPracticeActive ?
		m_MacroPracticeWorld.GameTick() : Client()->PredGameTick(Dummy);
	if(PracticeRoute != m_MacroPracticeActive)
	{
		m_AutoPassLastProcessedTick = CurrentTick;
		return;
	}
	CNetObj_PlayerInput &Input = PracticeRoute ? *pPracticeInput : m_aInputData[Dummy];
	CGameWorld &PassWorld = PracticeRoute ? m_MacroPracticeWorld : GameClient()->m_PredictedWorld;
	CCollision *pPassCollision = PracticeRoute ? &m_MacroPracticeCollision : GameClient()->Collision();
	const int PassClientId = PracticeRoute ? m_MacroPracticeLocalId : GameClient()->m_aLocalIds[Dummy];
	// FreezeEnd describes timed/deep freeze. MOVEMENTS_DISABLED is a
	// separate live-freeze state where the server still accepts hook input.
	auto IsServerTimedFrozen = [&]() {
		if(PracticeRoute || PassClientId < 0 || PassClientId >= MAX_CLIENTS)
			return false;
		const auto &SnapCharacter = GameClient()->m_Snap.m_aCharacters[PassClientId];
		return SnapCharacter.m_Active && SnapCharacter.m_HasExtendedData &&
			SnapCharacter.m_ExtendedData.m_FreezeEnd != 0;
	};
	auto IsServerLiveFrozen = [&]() {
		if(PracticeRoute || PassClientId < 0 || PassClientId >= MAX_CLIENTS)
			return false;
		const auto &SnapCharacter = GameClient()->m_Snap.m_aCharacters[PassClientId];
		return SnapCharacter.m_Active && SnapCharacter.m_HasExtendedData &&
			(SnapCharacter.m_ExtendedData.m_Flags & CHARACTERFLAG_MOVEMENTS_DISABLED) != 0;
	};
	if(m_AutoPassGrenadePhase == 3)
	{
		// A route reset or toggle-off may happen between the grenade press and
		// its release packet. Release only a fire press issued by this helper.
		if(m_AutoPassGrenadeStartTick >= 0 && (Input.m_Fire & 1))
			Input.m_Fire = (Input.m_Fire + 1) & INPUT_STATE_MASK;
		if(m_AutoPassGrenadePreviousWeapon >= 0 && m_AutoPassGrenadePreviousWeapon < NUM_WEAPONS &&
			m_AutoPassGrenadePreviousWeapon != WEAPON_GRENADE)
			Input.m_WantedWeapon = m_AutoPassGrenadePreviousWeapon + 1;
		else
			Input.m_WantedWeapon = 0;
		m_AutoPassGrenadePhase = 0;
		m_AutoPassGrenadeStartTick = -1;
		m_AutoPassGrenadeReleaseNextTick = false;
		m_AutoPassGrenadePreviousWeapon = -1;
		m_AutoPassGrenadeDummy = -1;
		m_AutoPassLastProcessedTick = CurrentTick;
		return;
	}
	CCharacter *pWaitCharacter = PassWorld.GetCharacterById(PassClientId);
	auto IsRecoveryEscapeIndex = [&](int Index) {
		return m_FentBotRecoveryPhase == EFentBotRecoveryPhase::RETURN_TO_CHECKPOINT &&
			Index >= 0 && Index < (int)m_vFentBotRecoveryEscapeTiles.size() &&
			m_vFentBotRecoveryEscapeTiles[Index] != 0;
	};
	auto IsExpectedRecoveryFreeze = [&](vec2 Position) {
		if(m_FentBotRecoveryPhase != EFentBotRecoveryPhase::RETURN_TO_CHECKPOINT ||
			!m_FentBotRecoveryEscapeActive || !pPassCollision)
			return false;
		const float Extent = CCharacterCore::PhysicalSize() * 0.5f - 0.5f;
		const float Inner = Extent * 0.70710678f;
		const vec2 aOffsets[] = {
			vec2(0.0f, 0.0f),
			vec2(-Extent, 0.0f),
			vec2(Extent, 0.0f),
			vec2(0.0f, -Extent),
			vec2(0.0f, Extent),
			vec2(-Extent, -Extent),
			vec2(Extent, -Extent),
			vec2(-Extent, Extent),
			vec2(Extent, Extent),
			vec2(-Inner, -Inner),
			vec2(Inner, -Inner),
			vec2(-Inner, Inner),
			vec2(Inner, Inner),
		};
		return std::ranges::any_of(aOffsets, [&](const vec2 &Offset) {
			return IsRecoveryEscapeIndex(pPassCollision->GetPureMapIndex(Position + Offset));
		});
	};
	const bool WaitLocalFrozen = pWaitCharacter &&
		(pWaitCharacter->m_FreezeTime > 0 || pWaitCharacter->Core()->m_DeepFrozen);
	const bool WaitServerFrozen = IsServerTimedFrozen();
	// A timed freeze may retrigger while the tee is still on its escape tile.
	// Re-enter the wait state without discarding the already-planned recovery.
	if(m_FentBotActive &&
		m_FentBotRecoveryPhase == EFentBotRecoveryPhase::RETURN_TO_CHECKPOINT &&
		!m_FentBotRecoveryWaitForThaw && (WaitLocalFrozen || WaitServerFrozen))
	{
		m_FentBotRecoveryWaitForThaw = true;
		m_FentBotRecoveryFreezeConfirmed = true;
		m_FentBotRecoveryFreezeContactTick = CurrentTick;
		if(!pWaitCharacter || !IsExpectedRecoveryFreeze(pWaitCharacter->Core()->m_Pos))
			BeginFentBotRecovery(Dummy, Input, CurrentTick,
				"FENBOT/REWIND: новое таймерное замораживание на обратном пути; перестраиваю возврат к той же контрольной точке.");
	}
	// Plan the return leg while the tee is frozen, but never spend route ticks
	// or send movement until the timed/deep freeze has ended.
	if(m_FentBotActive && m_FentBotRecoveryWaitForThaw)
	{
		if(WaitLocalFrozen || WaitServerFrozen)
			m_FentBotRecoveryFreezeConfirmed = true;
		const int ContactAge = CurrentTick - m_FentBotRecoveryFreezeContactTick;
		const bool AwaitingServerConfirmation =
			!m_FentBotRecoveryFreezeConfirmed &&
			m_FentBotRecoveryFreezeContactTick >= 0 &&
			ContactAge >= 0 && ContactAge < SERVER_TICK_SPEED;
		const bool StillFrozen = !pWaitCharacter || WaitLocalFrozen || WaitServerFrozen || AwaitingServerConfirmation;
		if(StillFrozen)
		{
			Input.m_Direction = 0;
			Input.m_Jump = 0;
			Input.m_Hook = 0;
			m_AutoPassLastProcessedTick = CurrentTick;
			return;
		}
		m_FentBotRecoveryWaitForThaw = false;
		m_FentBotRecoveryFreezeConfirmed = false;
		m_FentBotRecoveryFreezeContactTick = -1;
	}
	if(m_FentBotPlanningOnly)
	{
		m_AutoPassLastProcessedTick = CurrentTick;
		return;
	}
	if(!g_Config.m_ClAutoPass)
	{
		m_AutoPassGrenadePhase = 0;
		m_AutoPassGrenadeReleaseNextTick = false;
		m_AutoPassLastProcessedTick = CurrentTick;
		return;
	}
	if(m_AutoPassPreviewOnly || m_MacroPlaying || m_MacroPlaybackLive ||
		GameClient()->m_Chat.IsActive() || GameClient()->m_Menus.IsActive())
	{
		m_AutoPassLastProcessedTick = CurrentTick;
		return;
	}

	CCharacter *pCharacter = PassWorld.GetCharacterById(PassClientId);
	CCollision *pCollision = pPassCollision;
	if(!pCharacter || !pCollision)
	{
		m_AutoPassLastProcessedTick = CurrentTick;
		return;
	}
	auto RestartFullPlanFromCurrent = [&](const char *pMessage) {
		BeginFentBotRecovery(Dummy, Input, CurrentTick, pMessage);
	};

	const bool CharacterImmuneToFreeze = pCharacter->Core()->m_Super || pCharacter->Core()->m_Invincible;
	auto MarkActiveFreezeIndex = [&](int Index, bool &TimedFreeze, bool &LiveFreeze) {
		if(Index < 0)
			return;
		auto MarkTile = [&](int Tile) {
			if(Tile == TILE_FREEZE || Tile == TILE_DFREEZE)
				TimedFreeze = true;
			else if(Tile == TILE_LFREEZE)
				LiveFreeze = true;
		};
		MarkTile(pCollision->GetTileIndex(Index));
		MarkTile(pCollision->GetFrontTileIndex(Index));
		if(!pCollision->SwitchLayer())
			return;
		const int Team = PassWorld.Teams()->Team(PassClientId);
		const int SwitchNumber = pCollision->GetSwitchNumber(Index);
		const auto &vSwitchers = PassWorld.Switchers();
		if(Team < 0 || Team >= NUM_DDRACE_TEAMS ||
			Team == PassWorld.Teams()->TeamSuper() ||
			SwitchNumber < 0 || SwitchNumber >= (int)vSwitchers.size() ||
			!vSwitchers[SwitchNumber].m_aStatus[Team])
			return;
		MarkTile(pCollision->GetSwitchType(Index));
	};


	// With cl_predict_freeze disabled the client clears its local freeze timer.
	// Detect the last physics tick's swept path and use the server snapshot to
	// wait until the authoritative freeze state has actually ended.
	bool CrossedTimedFreezeTile = false;
	bool CrossedLiveFreezeTile = false;
	// Once the initial escape footprint is known, keep watching the reverse
	// leg for a different freeze tile. The initial footprint itself is ignored.
	if(!CharacterImmuneToFreeze)
	{
		const vec2 PreviousTickPosition = pCharacter->m_PrevPrevPos;
		const vec2 CurrentTickPosition = pCharacter->m_PrevPos;
		if(distance(PreviousTickPosition, CurrentTickPosition) <= 256.0f)
		{
			const std::vector<int> vCrossedIndices =
				pCollision->GetMapIndices(PreviousTickPosition, CurrentTickPosition);
			for(const int Index : vCrossedIndices)
			{
				if(!IsRecoveryEscapeIndex(Index))
					MarkActiveFreezeIndex(Index, CrossedTimedFreezeTile, CrossedLiveFreezeTile);
				if(CrossedTimedFreezeTile && CrossedLiveFreezeTile)
					break;
			}
		}
		const int CurrentIndex = pCollision->GetPureMapIndex(pCharacter->Core()->m_Pos);
		if(!IsRecoveryEscapeIndex(CurrentIndex))
			MarkActiveFreezeIndex(CurrentIndex, CrossedTimedFreezeTile, CrossedLiveFreezeTile);
	}
	const bool LocalTimedFrozen = !CharacterImmuneToFreeze &&
		(pCharacter->m_FreezeTime > 0 || pCharacter->Core()->m_DeepFrozen);
	const bool ServerTimedFrozen = IsServerTimedFrozen();
	const bool ActuallyTimedFrozen = (LocalTimedFrozen || ServerTimedFrozen) &&
		!IsExpectedRecoveryFreeze(pCharacter->Core()->m_Pos);
	const bool ActuallyLiveFrozen = !CharacterImmuneToFreeze &&
		(pCharacter->Core()->m_LiveFrozen || IsServerLiveFrozen()) &&
		m_FentBotRecoveryPhase != EFentBotRecoveryPhase::RETURN_TO_CHECKPOINT;
	const bool CrossedTimedFreeze = CrossedTimedFreezeTile || ActuallyTimedFrozen;
	const bool NeedsFreezeRecovery =
		ActuallyTimedFrozen || ActuallyLiveFrozen || CrossedTimedFreezeTile || CrossedLiveFreezeTile;
	if(m_FentBotActive && NeedsFreezeRecovery)
	{
		if(m_FentBotRecoveryWaitForThaw)
		{
			Input.m_Direction = 0;
			Input.m_Jump = 0;
			Input.m_Hook = 0;
			m_AutoPassLastProcessedTick = CurrentTick;
			return;
		}
		m_FentBotRecoveryWaitForThaw = CrossedTimedFreeze || ActuallyTimedFrozen;
		m_FentBotRecoveryFreezeConfirmed = ActuallyTimedFrozen;
		m_FentBotRecoveryFreezeContactTick = m_FentBotRecoveryWaitForThaw ? CurrentTick : -1;
		RestartFullPlanFromCurrent(
			m_FentBotRecoveryWaitForThaw ?
				"FENBOT/REWIND: timed/deep freeze обнаружен; строю возврат к чекпоинту и жду подтверждения разморозки." :
				"FENBOT/REWIND: live-freeze обнаружен; строю выход хуком и возврат к чекпоинту.");
		return;
	}
	if(m_FentBotRecoveryWaitForThaw && !m_FentBotPlanningOnly)
	{
		m_FentBotRecoveryWaitForThaw = false;
		m_FentBotRecoveryFreezeConfirmed = false;
		m_FentBotRecoveryFreezeContactTick = -1;
	}

	// Legacy auto-pass can still yield to a standalone laser helper. A running
	// FenBot route owns its input and must never be paused by laser automation.
	if(!m_FentBotActive && (m_aLaserUnfreezeOwned[Dummy] ||
		m_aLaserUnfreezeShotStartTick[Dummy] >= 0 ||
		m_aLaserUnfreezeExitInputActive[Dummy]))
	{
		m_AutoPassLastProcessedTick = CurrentTick;
		return;
	}

	// A self-grenade is launched only after the detached-world simulation has
	// proved that its blast improves the route and the tee remains in a safe area.
	if(m_AutoPassGrenadePhase != 0)
	{
		Input.m_Direction = 0;
		Input.m_Jump = 0;
		Input.m_Hook = 0;
		Input.m_TargetX = round_to_int(m_AutoPassGrenadeAim.x * 1000.0f);
		Input.m_TargetY = round_to_int(m_AutoPassGrenadeAim.y * 1000.0f);
		if(Input.m_TargetX == 0 && Input.m_TargetY == 0)
			Input.m_TargetX = 1;

		if(m_AutoPassGrenadePhase == 1)
		{
			if(!pCharacter->GetWeaponGot(WEAPON_GRENADE) ||
				(!GameClient()->m_GameInfo.m_UnlimitedAmmo && pCharacter->GetWeaponAmmo(WEAPON_GRENADE) == 0))
			{
				m_AutoPassGrenadePhase = 0;
				m_AutoPassGrenadeDummy = -1;
				if(m_AutoPassGrenadePreviousWeapon >= 0 && m_AutoPassGrenadePreviousWeapon < NUM_WEAPONS &&
					m_AutoPassGrenadePreviousWeapon != WEAPON_GRENADE)
					Input.m_WantedWeapon = m_AutoPassGrenadePreviousWeapon + 1;
				m_AutoPassGrenadePreviousWeapon = -1;
				m_AutoPassReplanPending = true;
				m_AutoPassRetryAfter = 0;
				return;
			}
			// Release any pre-existing fire hold before issuing exactly one grenade tap.
			if(Input.m_Fire & 1)
			{
				Input.m_Fire = (Input.m_Fire + 1) & INPUT_STATE_MASK;
				return;
			}
			if(pCharacter->GetActiveWeapon() != WEAPON_GRENADE)
			{
				Input.m_WantedWeapon = WEAPON_GRENADE + 1;
				return;
			}
			Input.m_WantedWeapon = 0;
			if(pCharacter->GetReloadTimer() > 0)
				return;

			Input.m_Fire = (Input.m_Fire + 1) & INPUT_STATE_MASK;
			m_AutoPassGrenadeStartTick = CurrentTick;
			m_AutoPassGrenadeReleaseNextTick = true;
			m_AutoPassGrenadePhase = 2;
			return;
		}

		if(m_AutoPassGrenadePhase == 2)
		{
			if(m_AutoPassGrenadeReleaseNextTick)
			{
				if(Input.m_Fire & 1)
					Input.m_Fire = (Input.m_Fire + 1) & INPUT_STATE_MASK;
				m_AutoPassGrenadeReleaseNextTick = false;
				return;
			}
			if(CurrentTick - m_AutoPassGrenadeStartTick >= m_AutoPassGrenadeWaitTicks)
			{
				const bool PlannedRouteBoost = m_FentBotActive && m_FentBotPlanningComplete &&
							       m_AutoPassCommandIndex >= 0 && m_AutoPassCommandIndex < (int)m_vAutoPassCommands.size() &&
							       m_vAutoPassCommands[m_AutoPassCommandIndex].m_GrenadeBoost;
				m_AutoPassGrenadePhase = 0;
				m_AutoPassGrenadeStartTick = -1;
				if(m_AutoPassGrenadePreviousWeapon >= 0 && m_AutoPassGrenadePreviousWeapon < NUM_WEAPONS &&
					m_AutoPassGrenadePreviousWeapon != WEAPON_GRENADE)
					Input.m_WantedWeapon = m_AutoPassGrenadePreviousWeapon + 1;
				else
					Input.m_WantedWeapon = 0;
				m_AutoPassGrenadePreviousWeapon = -1;
				m_AutoPassGrenadeDummy = -1;
				if(PlannedRouteBoost)
				{
					m_AutoPassWaypointIndex = std::min((int)m_vAutoPassWaypoints.size() - 1,
						m_AutoPassWaypointIndex + m_vAutoPassCommands[m_AutoPassCommandIndex].m_DurationTicks);
					++m_AutoPassCommandIndex;
					if(m_AutoPassCommandIndex < (int)m_vAutoPassCommands.size())
						m_AutoPassCommandTicksRemaining = m_vAutoPassCommands[m_AutoPassCommandIndex].m_DurationTicks;
					m_AutoPassLastProgressPosition = pCharacter->Core()->m_Pos;
					m_AutoPassLastProcessedTick = CurrentTick;
					m_AutoPassStuckTicks = 0;
					if(m_FentBotActive)
						SaveFentBotProgress();
				}
				else
				{
					m_AutoPassReplanPending = true;
					m_AutoPassRetryAfter = 0;
				}
			}
			return;
		}
	}

	const vec2 Position = pCharacter->Core()->m_Pos;
	const bool AtSavedCheckpoint = m_FentBotRecovery.m_Valid &&
		distance(Position, m_FentBotRecovery.m_Checkpoint.m_Position) <= 24.0f;
	// The navigation grid may resolve an exact checkpoint beside a wall to
	// the nearest safe tile center. That resolved target is also a valid
	// physical re-anchor point; otherwise the bot reaches its planned goal but
	// waits forever for coordinates it deliberately did not route to.
	const char *pRecoveryMap = GameClient()->Map() ? GameClient()->Map()->BaseName() : "";
	const bool AtResolvedRecoveryGoal =
		m_FentBotRecoveryPhase == EFentBotRecoveryPhase::RETURN_TO_CHECKPOINT &&
		m_FentBotRecovery.m_Valid && m_FentBotPlanningComplete &&
		!m_FentBotPlanningOnly && m_AutoPassUsingCustomTarget &&
		str_comp_nocase(m_aAutoPassMapName, pRecoveryMap) == 0 &&
		distance(Position, m_AutoPassGoal) <= 24.0f;
	if(m_FentBotRecoveryPhase == EFentBotRecoveryPhase::RETURN_TO_CHECKPOINT &&
		m_FentBotRecovery.m_Valid && (AtSavedCheckpoint || AtResolvedRecoveryGoal))
	{
		ResumeFentBotFromRecoveryCheckpoint(Dummy, pCharacter, Input, CurrentTick);
		return;
	}
	const int CurrentMapIndex = pCollision->GetPureMapIndex(Position);
	const bool AtFinish = CurrentMapIndex >= 0 && (pCollision->GetTileIndex(CurrentMapIndex) == TILE_FINISH || pCollision->GetFrontTileIndex(CurrentMapIndex) == TILE_FINISH);
	const char *pCurrentMap = GameClient()->Map() ? GameClient()->Map()->BaseName() : "";
	const bool AtCustomGoal = m_AutoPassUsingCustomTarget && str_comp_nocase(m_aAutoPassMapName, pCurrentMap) == 0 && distance(Position, m_AutoPassGoal) <= 24.0f;
	if(m_FentBotRecoveryPhase == EFentBotRecoveryPhase::NONE && (AtFinish || AtCustomGoal))
	{
		Input.m_Direction = 0;
		Input.m_Jump = 0;
		Input.m_Hook = 0;
		g_Config.m_ClAutoPass = 0;
		m_FentBotPlanningOnly = false;
		m_FentBotRouteReady = false;
		m_FentBotActive = false;
		Storage()->RemoveFile("fentbot/progress.bin", IStorage::TYPE_SAVE);
		Storage()->RemoveFile("fentbot/progress.bak", IStorage::TYPE_SAVE);
		ResetAutoPassPath();
		GameClient()->Echo(AtCustomGoal ? "Fentbot: точка назначения достигнута." : "Fentbot: финиш достигнут.");
		return;
	}

	// Route search is driven by predicted server ticks. SnapInput may run more
	// than once per game tick, so actions must not advance on every packet.
	if(m_AutoPassReplanPending)
		return;
	if(m_vAutoPassCommands.empty())
	{
		// Never call ResetAutoPassPath() from a live run just because the
		// execution buffer is temporarily empty. Re-enter the planner and keep
		// the active goal/checkpoint instead of leaving FenBot idle.
		if(m_FentBotActive || g_Config.m_ClAutoPass)
		{
			m_FentBotActive = true;
			m_FentBotRouteReady = false;
			m_FentBotPlanningOnly = true;
			m_FentBotPlanningComplete = false;
			m_AutoPassAutoStartPlanning = true;
			m_AutoPassAutoStartPlanningStartTick = CurrentTick;
			m_AutoPassLastProcessedTick = CurrentTick;
			m_AutoPassReplanPending = true;
			m_AutoPassRetryAfter = 0;
			g_Config.m_ClAutoPass = 1;
		}
		return;
	}

	const bool WrongMap = str_comp_nocase(m_aAutoPassMapName, pCurrentMap) != 0;
	if(WrongMap)
	{
		// A map transition suspends execution, not the run. Keep the certified
		// prefix, failed-action penalties, target and command index untouched.
		Input.m_Direction = 0;
		Input.m_Jump = 0;
		Input.m_Hook = 0;
		m_FentBotActive = true;
		m_FentBotRouteReady = false;
		m_FentBotPlanningOnly = false;
		g_Config.m_ClAutoPass = 1;
		m_AutoPassLastProcessedTick = CurrentTick;
		if(!m_AutoPassWrongMapPauseNotified)
			GameClient()->Echo("FENBOT/REWIND-FIX: маршрут приостановлен на другой карте; проверенный путь и прогресс сохранены.");
		m_AutoPassWrongMapPauseNotified = true;
		return;
	}
	m_AutoPassWrongMapPauseNotified = false;
	if(m_AutoPassLastProcessedTick < 0)
		m_AutoPassLastProcessedTick = CurrentTick;
	int TicksElapsed = CurrentTick - m_AutoPassLastProcessedTick;
	const bool AdvancedTick = TicksElapsed > 0;
	if(TicksElapsed < 0 || TicksElapsed > SERVER_TICK_SPEED)
	{
		RestartFullPlanFromCurrent("Автопрохождение: обнаружен разрыв часов симуляции — перестраиваю маршрут.");
		return;
	}
	m_AutoPassLastProcessedTick = CurrentTick;

	auto FinishCompletedRoute = [&]() {
		const bool CustomTargetReached = m_AutoPassUsingCustomTarget;
		Input.m_Direction = 0;
		Input.m_Jump = 0;
		Input.m_Hook = 0;
		g_Config.m_ClAutoPass = 0;
		m_FentBotPlanningOnly = false;
		m_FentBotRouteReady = false;
		m_FentBotActive = false;
		m_AutoPassAutoStartPlanning = false;
		Storage()->RemoveFile("fentbot/progress.bin", IStorage::TYPE_SAVE);
		Storage()->RemoveFile("fentbot/progress.bak", IStorage::TYPE_SAVE);
		ResetAutoPassPath();
		GameClient()->Echo(CustomTargetReached ?
					   "FentBot: точка назначения достигнута, маршрут штатно завершён." :
					   "FentBot: конец нарисованного маршрута достигнут, прохождение завершено.");
	};

	// A route can run out of commands while the tee is still short of its goal
	// (for example after prediction drift or a missed collision response). In
	// that case the executor must re-root planning at the live physics state,
	// never interpret the planner's completion flag as proof of arrival.
	auto ReplanUnfinishedRoute = [&](const char *pMessage) {
		m_FentBotRecovery = {};
		m_FentBotRecovery.m_Checkpoint.m_Position = Position;
		m_FentBotRecovery.m_Checkpoint.m_TeleCheckpoint = pCharacter->m_TeleCheckpoint;
		m_FentBotRecovery.m_Checkpoint.m_MoveRestrictions = pCharacter->GetMoveRestrictions();
		m_FentBotRecovery.m_Checkpoint.m_TuneZone = pCharacter->GetPureTuneZone();
		m_FentBotRecovery.m_OriginalHasTarget = m_AutoPassHasTarget;
		m_FentBotRecovery.m_OriginalUsingCustomTarget = m_AutoPassUsingCustomTarget;
		m_FentBotRecovery.m_OriginalTarget = m_AutoPassTarget;
		m_FentBotRecovery.m_OriginalGoal = m_AutoPassGoal;
		str_copy(m_FentBotRecovery.m_aOriginalTargetMapName, m_aAutoPassTargetMapName);
		str_copy(m_FentBotRecovery.m_aOriginalRouteMapName, m_aAutoPassMapName);
		m_FentBotRecovery.m_Valid = true;
		m_FentBotRecoveryPhase = EFentBotRecoveryPhase::RETURN_TO_CHECKPOINT;
		ResumeFentBotFromRecoveryCheckpoint(Dummy, pCharacter, Input, CurrentTick);
		if(pMessage && pMessage[0])
			GameClient()->Echo(pMessage);
	};

	if(TicksElapsed > 0)
	{
		m_AutoPassStuckTicks += TicksElapsed;
		while(TicksElapsed > 0 && m_AutoPassCommandIndex < (int)m_vAutoPassCommands.size())
		{
			++m_AutoPassWaypointIndex;
			--m_AutoPassCommandTicksRemaining;
			--TicksElapsed;
			if(m_AutoPassCommandTicksRemaining <= 0)
			{
				++m_AutoPassCommandIndex;
				if(m_AutoPassCommandIndex >= (int)m_vAutoPassCommands.size())
				{
					if(m_FentBotPlanningComplete && m_FentBotRecoveryPhase == EFentBotRecoveryPhase::NONE)
					{
						if(AtFinish || AtCustomGoal)
							FinishCompletedRoute();
						else
							ReplanUnfinishedRoute("FENBOT: команды закончились до достижения цели; продолжаю поиск от текущей позиции.");
					}
					else
						RestartFullPlanFromCurrent("Автопрохождение: сегмент завершён раньше финиша — пересчитываю маршрут от текущей позиции.");
					return;
				}
				m_AutoPassCommandTicksRemaining = m_vAutoPassCommands[m_AutoPassCommandIndex].m_DurationTicks;
				m_AutoPassLastProgressPosition = Position;
			}
		}
	}

	if(m_AutoPassWaypointIndex < 0 || m_AutoPassWaypointIndex >= (int)m_vAutoPassWaypoints.size() ||
		m_AutoPassCommandIndex < 0 || m_AutoPassCommandIndex >= (int)m_vAutoPassCommands.size())
	{
		if(m_FentBotPlanningComplete && m_FentBotRecoveryPhase == EFentBotRecoveryPhase::NONE)
		{
			if(AtFinish || AtCustomGoal)
				FinishCompletedRoute();
			else
				ReplanUnfinishedRoute("FENBOT: курсор вышел за границы маршрута до цели; продолжаю от текущей позиции.");
		}
		else
			RestartFullPlanFromCurrent("FENBOT/REWIND-NO-RESTART: индекс маршрута повреждён; возвращаюсь к безопасной контрольной точке.");
		return;
	}
	auto RememberFailedAction = [&]() {
		const SAutoPassCommand &FailedCommand = m_vAutoPassCommands[m_AutoPassCommandIndex];
		const int FailureTileIndex = pCollision->GetPureMapIndex(m_AutoPassLastProgressPosition);
		if(FailureTileIndex < 0)
			return;
		const float AimAngle = std::atan2((float)FailedCommand.m_TargetY, (float)FailedCommand.m_TargetX);
		const int AimSectorValue = std::clamp((int)std::floor((AimAngle + pi) * 36.0f / (2.0f * pi)), 0, 35);
		auto It = std::find_if(m_vAutoPassFailures.begin(), m_vAutoPassFailures.end(),
			[&](const SAutoPassFailure &Failure) { return Failure.m_TileIndex == FailureTileIndex && Failure.m_Direction == FailedCommand.m_Direction && Failure.m_Jump == FailedCommand.m_Jump && Failure.m_Hook == FailedCommand.m_Hook && Failure.m_AimSector == AimSectorValue; });
		if(It != m_vAutoPassFailures.end())
			It->m_FailureCount = std::min(It->m_FailureCount + 1, 8);
		else
		{
			if(m_vAutoPassFailures.size() >= 512)
				m_vAutoPassFailures.erase(m_vAutoPassFailures.begin());
			SAutoPassFailure Failure;
			Failure.m_TileIndex = FailureTileIndex;
			Failure.m_Direction = FailedCommand.m_Direction;
			Failure.m_Jump = FailedCommand.m_Jump;
			Failure.m_Hook = FailedCommand.m_Hook;
			Failure.m_AimSector = AimSectorValue;
			m_vAutoPassFailures.push_back(Failure);
		}
	};
	bool UseGuideCorrection = false;
	vec2 CorrectionTarget{};
	const vec2 ExpectedPosition = m_vAutoPassWaypoints[m_AutoPassWaypointIndex];
	const float ExpectedDrift = distance(Position, ExpectedPosition);
	if(ExpectedDrift > 20.0f)
	{
		// Small deviations are corrected by rejoining the already certified path.
		// Replanning is reserved for positions genuinely far away from that path.
		float NearestDistance = std::numeric_limits<float>::max();
		int NearestWaypoint = -1;
		// Route progress is monotonic: never snap back to an earlier waypoint after
		// a small collision bump. Search only the current and upcoming route points.
		const int SearchBegin = std::max(0, m_AutoPassWaypointIndex);
		const int SearchEnd = std::min((int)m_vAutoPassWaypoints.size() - 1, m_AutoPassWaypointIndex + 128);
		for(int WaypointIndex = SearchBegin; WaypointIndex <= SearchEnd; ++WaypointIndex)
		{
			const float CandidateDistance = distance(Position, m_vAutoPassWaypoints[WaypointIndex]);
			if(CandidateDistance < NearestDistance)
			{
				NearestDistance = CandidateDistance;
				NearestWaypoint = WaypointIndex;
			}
		}
		if(NearestWaypoint >= 0 && NearestDistance <= 64.0f)
		{
			m_AutoPassWaypointIndex = NearestWaypoint;
			int RemainingTicks = NearestWaypoint;
			int ResyncedCommand = 0;
			while(ResyncedCommand < (int)m_vAutoPassCommands.size() &&
				RemainingTicks >= m_vAutoPassCommands[ResyncedCommand].m_DurationTicks)
			{
				RemainingTicks -= m_vAutoPassCommands[ResyncedCommand].m_DurationTicks;
				++ResyncedCommand;
			}
			if(ResyncedCommand < (int)m_vAutoPassCommands.size())
			{
				m_AutoPassCommandIndex = ResyncedCommand;
				m_AutoPassCommandTicksRemaining = std::max(1,
					m_vAutoPassCommands[ResyncedCommand].m_DurationTicks - RemainingTicks);
			}
			CorrectionTarget = m_vAutoPassWaypoints[std::min(NearestWaypoint + 1,
				(int)m_vAutoPassWaypoints.size() - 1)];
			UseGuideCorrection = true;
			m_AutoPassLastProgressPosition = Position;
			m_AutoPassStuckTicks = 0;
			m_AutoPassDriftTicks = 0;
		}
		else if(AdvancedTick && ++m_AutoPassDriftTicks >= 8)
		{
			RememberFailedAction();
			RestartFullPlanFromCurrent("FENBOT/REWIND-NO-RESTART: срыв траектории; возвращаюсь к последней безопасной точке.");
			return;
		}
	}
	else if(AdvancedTick)
	{
		m_AutoPassDriftTicks = 0;
	}
	const SAutoPassCommand &CurrentCommand = m_vAutoPassCommands[m_AutoPassCommandIndex];
	const vec2 CurrentWaypoint = CurrentCommand.m_EndPosition;
	const int StuckTimeoutTicks = CurrentCommand.m_GrenadeBoost ? 72 :
								      (CurrentCommand.m_Hook ? std::clamp(CurrentCommand.m_DurationTicks + 40, 48, 96) :
											       std::clamp(CurrentCommand.m_DurationTicks + 20, 32, 64));
	const float PreviousWaypointDistance = distance(m_AutoPassLastProgressPosition, CurrentWaypoint);
	const float CurrentWaypointDistance = distance(Position, CurrentWaypoint);
	if(CurrentWaypointDistance + 1.5f < PreviousWaypointDistance)
	{
		m_AutoPassLastProgressPosition = Position;
		m_AutoPassStuckTicks = 0;
	}
	else if(m_AutoPassStuckTicks >= StuckTimeoutTicks)
	{
		RememberFailedAction();
		RestartFullPlanFromCurrent("FENBOT/REWIND-NO-RESTART: нет прогресса; сохраняю префикс и возвращаюсь к контрольной точке.");
		return;
	}

	const SAutoPassCommand &Command = CurrentCommand;
	if(Command.m_GrenadeBoost && m_AutoPassGrenadePhase == 0)
	{
		if(!pCharacter->GetWeaponGot(WEAPON_GRENADE) ||
			(!GameClient()->m_GameInfo.m_UnlimitedAmmo && pCharacter->GetWeaponAmmo(WEAPON_GRENADE) == 0))
		{
			RememberFailedAction();
			RestartFullPlanFromCurrent("FENBOT/REWIND-NO-RESTART: гранатный импульс недоступен; исключаю действие и возвращаюсь к контрольной точке.");
			return;
		}
		m_AutoPassGrenadeAim = Command.m_GrenadeAim;
		m_AutoPassGrenadeWaitTicks = std::max(1, Command.m_GrenadeWaitTicks);
		m_AutoPassGrenadePreviousWeapon = pCharacter->GetActiveWeapon();
		m_AutoPassGrenadeDummy = Dummy;
		m_AutoPassGrenadeStartTick = -1;
		m_AutoPassGrenadeReleaseNextTick = false;
		m_AutoPassGrenadePhase = 1;
		Input.m_Direction = 0;
		Input.m_Jump = 0;
		Input.m_Hook = 0;
		Input.m_TargetX = round_to_int(m_AutoPassGrenadeAim.x * 1000.0f);
		Input.m_TargetY = round_to_int(m_AutoPassGrenadeAim.y * 1000.0f);
		m_AutoPassLastProcessedTick = CurrentTick;
		return;
	}
	Input.m_Direction = Command.m_Direction;
	Input.m_Jump = Command.m_Jump;
	Input.m_Hook = Command.m_Hook;
	Input.m_TargetX = Command.m_TargetX;
	Input.m_TargetY = Command.m_TargetY;
	if(UseGuideCorrection)
	{
		const vec2 CorrectionAim = CorrectionTarget - Position;
		if(std::abs(CorrectionAim.x) > 6.0f)
			Input.m_Direction = CorrectionAim.x > 0.0f ? 1 : -1;
		if(CorrectionAim.y < -18.0f)
			Input.m_Jump = 1;
		if(Command.m_Hook && length(CorrectionAim) > 1.0f)
		{
			Input.m_TargetX = round_to_int(CorrectionAim.x * 1000.0f);
			Input.m_TargetY = round_to_int(CorrectionAim.y * 1000.0f);
		}
	}
	if(Input.m_TargetX == 0 && Input.m_TargetY == 0)
		Input.m_TargetX = 1;
	if(m_FentBotActive)
		SaveFentBotProgress();
}
