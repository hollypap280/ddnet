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
		m_MacroRecording)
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

namespace
{
struct SAimTrackshotProbe
{
	CGameWorld *m_pWorld = nullptr;
	int m_TargetId = -1;
	bool m_Hit = false;
};

void OnAimTrackshotProbeResult(void *pUser, int OwnerId, int Weapon, int StartTick, bool Hit, vec2 Position)
{
	(void)OwnerId;
	(void)Weapon;
	(void)StartTick;
	auto *pProbe = static_cast<SAimTrackshotProbe *>(pUser);
	if(!pProbe || !pProbe->m_pWorld || !Hit)
		return;
	CCharacter *pTarget = pProbe->m_pWorld->GetCharacterById(pProbe->m_TargetId);
	if(pTarget && distance(Position, pTarget->Core()->m_Pos) <= pTarget->GetProximityRadius() + 10.0f)
		pProbe->m_Hit = true;
}

void PlaceAimProbeTarget(CCharacter *pTarget, vec2 Position)
{
	if(!pTarget)
		return;
	CCharacterCore Core = pTarget->GetCore();
	Core.m_Pos = Position;
	Core.m_Vel = vec2(0.0f, 0.0f);
	pTarget->SetCore(Core);
	pTarget->m_Pos = Position;
	pTarget->m_PrevPos = Position;
	pTarget->m_PrevPrevPos = Position;
}

bool ProbeLaserAim(CGameWorld &SourceWorld, int ShooterId, int TargetId, vec2 TargetPosition, vec2 Direction, int Weapon)
{
	CGameWorld ProbeWorld;
	MacroPractice::CopyWorldDetached(ProbeWorld, SourceWorld);
	CCharacter *pShooter = ProbeWorld.GetCharacterById(ShooterId);
	CCharacter *pTarget = ProbeWorld.GetCharacterById(TargetId);
	if(!pShooter || !pTarget || !ProbeWorld.Collision() || !ProbeWorld.TuningList())
		return false;
	PlaceAimProbeTarget(pTarget, TargetPosition);
	SAimTrackshotProbe Probe{&ProbeWorld, TargetId, false};
	ProbeWorld.SetMacroTrajectoryShotCallback(&Probe, OnAimTrackshotProbeResult);
	const vec2 Aim = normalize(Direction);
	const vec2 Start = pShooter->Core()->m_Pos + Aim * (pShooter->GetProximityRadius() * 0.75f);
	const int TuneZone = pShooter->GetPureTuneZone();
	const float Reach = ProbeWorld.GetTuning(TuneZone)->m_LaserReach;
	CLaser *pLaser = new CLaser(&ProbeWorld, Start, Aim, Reach, ShooterId, Weapon);
	for(int Tick = 0; Tick < 500 && pLaser->IsActive() && !Probe.m_Hit; ++Tick)
	{
		++ProbeWorld.m_GameTick;
		pLaser->Tick();
	}
	return Probe.m_Hit;
}

bool ProbeGrenadeAim(CGameWorld &SourceWorld, int ShooterId, int TargetId, vec2 TargetPosition, vec2 Direction)
{
	CGameWorld ProbeWorld;
	MacroPractice::CopyWorldDetached(ProbeWorld, SourceWorld);
	CCharacter *pShooter = ProbeWorld.GetCharacterById(ShooterId);
	CCharacter *pTarget = ProbeWorld.GetCharacterById(TargetId);
	if(!pShooter || !pTarget || !ProbeWorld.Collision() || !ProbeWorld.TuningList())
		return false;
	PlaceAimProbeTarget(pTarget, TargetPosition);
	SAimTrackshotProbe Probe{&ProbeWorld, TargetId, false};
	ProbeWorld.SetMacroTrajectoryShotCallback(&Probe, OnAimTrackshotProbeResult);
	const vec2 Aim = normalize(Direction);
	const vec2 Start = pShooter->Core()->m_Pos + Aim * (pShooter->GetProximityRadius() * 0.75f);
	const int TuneZone = pShooter->GetPureTuneZone();
	const float LifetimeSeconds = ProbeWorld.GetTuning(TuneZone)->m_GrenadeLifetime;
	const int Lifetime = std::clamp((int)(LifetimeSeconds * ProbeWorld.GameTickSpeed()), 1, 250);
	CProjectile *pProjectile = new CProjectile(&ProbeWorld, WEAPON_GRENADE, ShooterId, Start, Aim,
		Lifetime, false, true, SOUND_GRENADE_EXPLODE);
	for(int Tick = 0; Tick < Lifetime && pProjectile->IsActive() && !Probe.m_Hit; ++Tick)
	{
		++ProbeWorld.m_GameTick;
		pProjectile->Tick();
		// A grenade can hit the intended tee with its explosion even when the
		// projectile collides with a nearby wall rather than the tee itself.
		if(distance(pTarget->Core()->m_Vel, vec2(0.0f, 0.0f)) > 0.5f)
			Probe.m_Hit = true;
	}
	return Probe.m_Hit;
}

bool ProbeGunAim(CGameWorld &SourceWorld, int ShooterId, int TargetId, vec2 TargetPosition, vec2 Direction)
{
	CGameWorld ProbeWorld;
	MacroPractice::CopyWorldDetached(ProbeWorld, SourceWorld);
	CCharacter *pShooter = ProbeWorld.GetCharacterById(ShooterId);
	CCharacter *pTarget = ProbeWorld.GetCharacterById(TargetId);
	if(!pShooter || !pTarget || !ProbeWorld.Collision() || !ProbeWorld.TuningList())
		return false;

	PlaceAimProbeTarget(pTarget, TargetPosition);
	SAimTrackshotProbe Probe{&ProbeWorld, TargetId, false};
	ProbeWorld.SetMacroTrajectoryShotCallback(&Probe, OnAimTrackshotProbeResult);
	const vec2 Aim = normalize(Direction);
	const vec2 Start = pShooter->Core()->m_Pos + Aim * (pShooter->GetProximityRadius() * 0.75f);
	const CTuningParams *pTuning = pShooter->GetTuning(pShooter->GetOverriddenTuneZone());
	const int Lifetime = std::clamp((int)(pTuning->m_GunLifetime * ProbeWorld.GameTickSpeed()), 1, 250);
	CProjectile *pProjectile = new CProjectile(&ProbeWorld, WEAPON_GUN, ShooterId, Start, Aim,
		Lifetime, false, false, 0);
	for(int Tick = 0; Tick < Lifetime && pProjectile->IsActive() && !Probe.m_Hit; ++Tick)
	{
		++ProbeWorld.m_GameTick;
		pProjectile->Tick();
	}
	return Probe.m_Hit;
}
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

	const int FreezeFilter = std::clamp(g_Config.m_ClAimTrackshotFreezeFilter, 0, 2);
	const CTuningParams *pLocalTuning = pLocal->GetTuning(pLocal->GetOverriddenTuneZone());
	const bool IsDDraceShotgun = Weapon == WEAPON_SHOTGUN && World.m_WorldConfig.m_IsDDRace;
	float ProjectileSpeed = 0.0f;
	float ProjectileCurvature = 0.0f;
	switch(Weapon)
	{
	case WEAPON_GUN:
		ProjectileSpeed = pLocalTuning->m_GunSpeed;
		ProjectileCurvature = pLocalTuning->m_GunCurvature;
		break;
	case WEAPON_SHOTGUN:
		if(!IsDDraceShotgun)
		{
			ProjectileSpeed = pLocalTuning->m_ShotgunSpeed;
			ProjectileCurvature = pLocalTuning->m_ShotgunCurvature;
		}
		break;
	case WEAPON_GRENADE:
		ProjectileSpeed = pLocalTuning->m_GrenadeSpeed;
		ProjectileCurvature = pLocalTuning->m_GrenadeCurvature;
		break;
	case WEAPON_LASER:
		break;
	default:
		return;
	}

	const vec2 LocalPosition = pLocal->Core()->m_Pos;
	vec2 RequestedAim((float)Input.m_TargetX, (float)Input.m_TargetY);
	if(length(RequestedAim) < 1.0f)
		RequestedAim = m_aMousePos[Connection];
	if(length(RequestedAim) < 1.0f)
		RequestedAim = vec2(1.0f, 0.0f);
	const vec2 RequestedDirection = normalize(RequestedAim);
	CCharacter *pBestTarget = nullptr;
	float BestScore = std::numeric_limits<float>::max();
	vec2 BestAim{};
	vec2 BestTargetPosition{};
	for(int ClientId = 0; ClientId < MAX_CLIENTS; ++ClientId)
	{
		if(ClientId == LocalId)
			continue;
		CCharacter *pCandidate = World.GetCharacterById(ClientId);
		if(!pCandidate || pCandidate->Core()->m_Super || !pLocal->CanCollide(ClientId))
			continue;
		const bool Frozen = pCandidate->m_FreezeTime > 0 || pCandidate->Core()->m_DeepFrozen ||
			pCandidate->Core()->m_LiveFrozen || pCandidate->Core()->m_IsInFreeze;
		if((FreezeFilter == 1 && !Frozen) || (FreezeFilter == 2 && Frozen))
			continue;

		const CTuningParams *pTargetTuning = pCandidate->GetTuning(pCandidate->GetOverriddenTuneZone());
		vec2 PredictedTarget = pCandidate->Core()->m_Pos;
		vec2 RequiredAim = PredictedTarget - LocalPosition;
		float FlightTicks = 0.0f;
		if(ProjectileSpeed > 0.0f)
		{
			for(int Iteration = 0; Iteration < 5; ++Iteration)
			{
				const float FlightSeconds = FlightTicks / (float)World.GameTickSpeed();
				const float TargetGravity = pTargetTuning->m_Gravity * FlightTicks * (FlightTicks + 1.0f) * 0.5f;
				PredictedTarget = pCandidate->Core()->m_Pos +
					pCandidate->Core()->m_Vel * FlightTicks + vec2(0.0f, TargetGravity);
				// CProjectile::GetPos uses Curvature / 10000 * (Speed * Time)^2.
				// The previous curvature * seconds^2 estimate missed the real
				// projectile drop by several orders of magnitude.
				const float ProjectileTravelDistance = ProjectileSpeed * FlightSeconds;
				const float ProjectileDropY = ProjectileCurvature / 10000.0f *
					ProjectileTravelDistance * ProjectileTravelDistance;
				RequiredAim = PredictedTarget - LocalPosition - vec2(0.0f, ProjectileDropY);
				FlightTicks = std::clamp(length(RequiredAim) / std::max(1.0f, ProjectileSpeed) *
					(float)World.GameTickSpeed(), 0.0f, 36.0f);
			}
		}
		else
		{
			PredictedTarget += pCandidate->Core()->m_Vel;
			RequiredAim = PredictedTarget - LocalPosition;
		}

		const float Distance = distance(PredictedTarget, LocalPosition);
		if(length(RequiredAim) < 1.0f)
			continue;
		const float AimAlignment = dot(normalize(RequiredAim), RequestedDirection);
		// Do not snap across the screen to a nearer tee the player is not aiming at.
		if(AimAlignment < 0.55f)
			continue;
		const bool IsOtherLocalTee = ClientId == GameClient()->m_aLocalIds[1 - Connection];
		const float Score = Distance * 0.035f + (1.0f - AimAlignment) * 500.0f +
			(Frozen ? -18.0f : 0.0f) - (IsOtherLocalTee ? 72.0f : 0.0f);
		if(Score < BestScore)
		{
			BestScore = Score;
			pBestTarget = pCandidate;
			BestAim = RequiredAim;
			BestTargetPosition = PredictedTarget;
		}
	}
	if(!pBestTarget || length(BestAim) < 1.0f)
		return;

	vec2 FinalAim = BestAim;
	vec2 CollisionPosition{};
	vec2 BeforeCollisionPosition{};
	const bool DirectBlocked = World.Collision() &&
		World.Collision()->IntersectLine(LocalPosition, BestTargetPosition, &CollisionPosition, &BeforeCollisionPosition);
	if(Weapon == WEAPON_GUN || DirectBlocked)
	{
		static constexpr float aAngleOffsets[] = {0.0f, -10.0f, 10.0f, -20.0f, 20.0f, -35.0f, 35.0f};
		bool FoundShot = false;
		if(Weapon == WEAPON_LASER || IsDDraceShotgun)
		{
			for(const float Offset : aAngleOffsets)
			{
				const float Angle = std::atan2(BestAim.y, BestAim.x) + Offset * pi / 180.0f;
				const vec2 Direction(std::cos(Angle), std::sin(Angle));
				if(ProbeLaserAim(World, LocalId, pBestTarget->GetCid(), BestTargetPosition, Direction, Weapon))
				{
					FinalAim = Direction * length(BestAim);
					FoundShot = true;
					break;
				}
			}
		}
		else if(Weapon == WEAPON_GRENADE)
		{
			for(const float Offset : aAngleOffsets)
			{
				const float Angle = std::atan2(BestAim.y, BestAim.x) + Offset * pi / 180.0f;
				const vec2 Direction(std::cos(Angle), std::sin(Angle));
				if(ProbeGrenadeAim(World, LocalId, pBestTarget->GetCid(), BestTargetPosition, Direction))
				{
					FinalAim = Direction * length(BestAim);
					FoundShot = true;
					break;
				}
			}
		}
		else if(Weapon == WEAPON_GUN)
		{
			// Follow DDNet's actual curved projectile and character-hit collision.
			if(ProbeGunAim(World, LocalId, pBestTarget->GetCid(), BestTargetPosition, BestAim))
				FoundShot = true;
			else
			{
				static constexpr float aGunAngleOffsets[] = {-12.0f, -8.0f, -5.0f, -3.0f, 3.0f, 5.0f, 8.0f, 12.0f};
				for(const float Offset : aGunAngleOffsets)
				{
					const float Angle = std::atan2(BestAim.y, BestAim.x) + Offset * pi / 180.0f;
					const vec2 Direction(std::cos(Angle), std::sin(Angle));
					if(ProbeGunAim(World, LocalId, pBestTarget->GetCid(), BestTargetPosition, Direction))
					{
						FinalAim = Direction * length(BestAim);
						FoundShot = true;
						break;
					}
				}
			}
		}
		if(!FoundShot)
			return;
	}

	Input.m_TargetX = round_to_int(FinalAim.x);
	Input.m_TargetY = round_to_int(FinalAim.y);
	if(Input.m_TargetX == 0 && Input.m_TargetY == 0)
		Input.m_TargetX = 1;
	m_aMousePos[Connection] = vec2((float)Input.m_TargetX, (float)Input.m_TargetY);
}
