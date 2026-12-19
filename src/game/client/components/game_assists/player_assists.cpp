/* (c) Magnus Auvinen. See licence.txt in the root of the distribution for more information. */
/* If you are missing that file, acquire a complete release at teeworlds.com.                */
#include "../controls.h"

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

// [GAME / CATCH-UNDER-FALL] bounded passive air-control correction.
// [GAME / AIM-TRACKSHOT] predictive aim while the user holds fire; never fires by itself.

void CControls::ApplyCatchUnderFall(int Connection, CNetObj_PlayerInput &Input)
{
	Connection = std::clamp(Connection, 0, NUM_DUMMIES - 1);
	if(!g_Config.m_ClCatchUnderFall || m_MacroPlaying || m_MacroPlaybackLive ||
		m_MacroRecording || m_FentBotActive || m_FentBotPlanningOnly)
		return;
	CGameWorld &World = m_MacroPracticeActive ? m_MacroPracticeWorld : GameClient()->m_PredictedWorld;
	const int LocalId = m_MacroPracticeActive ? m_MacroPracticeLocalId : GameClient()->m_aLocalIds[Connection];
	CCharacter *pLocal = World.GetCharacterById(LocalId);
	if(!pLocal || pLocal->m_FreezeTime > 0 || pLocal->Core()->m_DeepFrozen || pLocal->Core()->m_LiveFrozen)
		return;

	const CCharacterCore *pLocalCore = pLocal->Core();
	const bool LocalAirborne = Input.m_Jump || (pLocalCore->m_Jumped & 1) != 0 || std::abs(pLocalCore->m_Vel.y) > 0.5f;
	const bool SelfAlreadyJumping = LocalAirborne;
	CCharacter *pBestTarget = nullptr;
	float BestScore = std::numeric_limits<float>::max();
	vec2 BestIntercept{};
	for(int ClientId = 0; ClientId < MAX_CLIENTS; ++ClientId)
	{
		if(ClientId == LocalId)
			continue;
		CCharacter *pCandidate = World.GetCharacterById(ClientId);
		if(!pCandidate || pCandidate->Core()->m_Super)
			continue;
		const CCharacterCore *pTargetCore = pCandidate->Core();
		const bool TargetFalling = pTargetCore->m_Vel.y > 0.5f && pTargetCore->m_Pos.y < pLocalCore->m_Pos.y + 48.0f;
		if(!SelfAlreadyJumping && !TargetFalling)
			continue;
		const float VerticalGap = pLocalCore->m_Pos.y - pTargetCore->m_Pos.y;
		if(VerticalGap < -24.0f || VerticalGap > 220.0f)
			continue;
		const float RelativeFallSpeed = std::max(1.0f, pTargetCore->m_Vel.y - pLocalCore->m_Vel.y);
		const float Ticks = std::clamp(VerticalGap / RelativeFallSpeed, 0.0f, 8.0f);
		const float Gravity = pCandidate->GetTuning(pCandidate->GetOverriddenTuneZone())->m_Gravity;
		const vec2 Intercept = pTargetCore->m_Pos + pTargetCore->m_Vel * Ticks +
				       vec2(0.0f, Gravity * Ticks * (Ticks + 1.0f) * 0.5f);
		const float HorizontalGap = std::abs(Intercept.x - pLocalCore->m_Pos.x);
		if(HorizontalGap > 88.0f)
			continue;
		const float Score = HorizontalGap + std::abs(Intercept.y - pLocalCore->m_Pos.y) * 0.20f;
		if(Score < BestScore)
		{
			BestScore = Score;
			BestIntercept = Intercept;
			pBestTarget = pCandidate;
		}
	}
	// Never initiate horizontal movement while grounded. When the local tee is
	// already airborne, steer only inside the bounded interception zone.
	if(!pBestTarget || !LocalAirborne)
		return;
	const float HorizontalError = BestIntercept.x - pLocalCore->m_Pos.x;
	// Correct existing manual airborne movement only; neutral input stays neutral.
	if(std::abs(HorizontalError) >= 18.0f && std::abs(HorizontalError) <= 88.0f)
		Input.m_Direction = HorizontalError > 0.0f ? 1 : -1;
}

void CControls::ApplyAimTrackshot(int Connection, CNetObj_PlayerInput &Input)
{
	Connection = std::clamp(Connection, 0, NUM_DUMMIES - 1);
	const bool FireHeld = (Input.m_Fire & 1) != 0;
	m_aShotAimPreviousFire[Connection] = FireHeld;
	if(!g_Config.m_ClAimTrackshot || !FireHeld || Input.m_WantedWeapon != 0)
		return;

	CGameWorld &World = m_MacroPracticeActive ? m_MacroPracticeWorld : GameClient()->m_PredictedWorld;
	const int LocalId = m_MacroPracticeActive ? m_MacroPracticeLocalId : GameClient()->m_aLocalIds[Connection];
	CCharacter *pLocal = World.GetCharacterById(LocalId);
	if(!pLocal)
		return;
	const int Weapon = pLocal->GetActiveWeapon();
	if(Weapon < WEAPON_GUN || Weapon > WEAPON_LASER || !pLocal->GetWeaponGot(Weapon) ||
		(!GameClient()->m_GameInfo.m_UnlimitedAmmo && pLocal->GetWeaponAmmo(Weapon) == 0))
		return;

	CCharacter *pBestTarget = nullptr;
	float BestScore = std::numeric_limits<float>::max();
	vec2 BestAim{};
	const int FreezeFilter = std::clamp(g_Config.m_ClAimTrackshotFreezeFilter, 0, 2);
	const CTuningParams *pLocalTuning = pLocal->GetTuning(pLocal->GetOverriddenTuneZone());
	for(int ClientId = 0; ClientId < MAX_CLIENTS; ++ClientId)
	{
		if(ClientId == LocalId)
			continue;
		CCharacter *pCandidate = World.GetCharacterById(ClientId);
		if(!pCandidate || pCandidate->Core()->m_Super)
			continue;
		const bool Frozen = pCandidate->m_FreezeTime > 0 || pCandidate->Core()->m_DeepFrozen ||
				    pCandidate->Core()->m_LiveFrozen || pCandidate->Core()->m_IsInFreeze;
		if((FreezeFilter == 1 && !Frozen) || (FreezeFilter == 2 && Frozen))
			continue;

		const CTuningParams *pTargetTuning = pCandidate->GetTuning(pCandidate->GetOverriddenTuneZone());
		const vec2 LocalPosition = pLocal->Core()->m_Pos;
		float ProjectileSpeed = std::numeric_limits<float>::max();
		switch(Weapon)
		{
		case WEAPON_GUN: ProjectileSpeed = pLocalTuning->m_GunSpeed; break;
		case WEAPON_SHOTGUN: ProjectileSpeed = pLocalTuning->m_ShotgunSpeed; break;
		case WEAPON_GRENADE: ProjectileSpeed = pLocalTuning->m_GrenadeSpeed; break;
		case WEAPON_LASER: break;
		default: continue;
		}
		vec2 PredictedTarget = pCandidate->Core()->m_Pos;
		float FlightTicks = 0.0f;
		for(int Iteration = 0; Iteration < 3 && Weapon != WEAPON_LASER; ++Iteration)
		{
			const float Distance = distance(PredictedTarget, LocalPosition);
			FlightTicks = std::clamp(Distance / std::max(1.0f, ProjectileSpeed) * World.GameTickSpeed(), 0.0f, 18.0f);
			PredictedTarget = pCandidate->Core()->m_Pos + pCandidate->Core()->m_Vel * FlightTicks +
					  vec2(0.0f, pTargetTuning->m_Gravity * FlightTicks * (FlightTicks + 1.0f) * 0.5f);
		}
		vec2 CollisionPosition{};
		vec2 BeforeCollisionPosition{};
		if(CCollision *pCollision = World.Collision(); pCollision &&
			pCollision->IntersectLine(LocalPosition, PredictedTarget, &CollisionPosition, &BeforeCollisionPosition))
			continue;
		const float Distance = distance(PredictedTarget, LocalPosition);
		const float Score = Distance + (Frozen ? -12.0f : 0.0f);
		if(Score < BestScore)
		{
			BestScore = Score;
			pBestTarget = pCandidate;
			BestAim = PredictedTarget - LocalPosition;
		}
	}
	if(!pBestTarget || length(BestAim) < 1.0f)
		return;
	Input.m_TargetX = round_to_int(BestAim.x);
	Input.m_TargetY = round_to_int(BestAim.y);
	if(Input.m_TargetX == 0 && Input.m_TargetY == 0)
		Input.m_TargetX = 1;
	m_aMousePos[Connection] = vec2((float)Input.m_TargetX, (float)Input.m_TargetY);
}
