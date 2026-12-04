#ifndef GAME_CLIENT_AUTO_UNFREEZE_H
#define GAME_CLIENT_AUTO_UNFREEZE_H

#include <base/math.h>
#include <base/vmath.h>

#include <game/client/prediction/entities/character.h>
#include <game/client/prediction/gameworld.h>
#include <game/collision.h>
#include <game/mapitems.h>

#include <algorithm>
#include <cmath>
#include <limits>

// Find a laser line to the target's predicted position. The target and shooter
// are both led by a small number of physics ticks to compensate for input delay.
inline bool FindAutoUnfreezeLaserAim(CGameWorld *pWorld, CCharacter *pShooter, CCharacter *pTarget, vec2 &OutDirection, float LeadTicks = 1.0f)
{
	if(!pWorld || !pWorld->Collision() || !pShooter || !pTarget ||
		pShooter == pTarget || pShooter->m_FreezeTime > 0 ||
		pShooter->Core()->m_DeepFrozen || pShooter->LaserHitDisabled() ||
		!pTarget->CanCollide(pShooter->GetCid()))
	{
		return false;
	}

	const int TuneZone = pShooter->GetOverriddenTuneZone();
	const CTuningParams *pTuning = pWorld->GetTuning(TuneZone);
	const float LaserReach = pTuning->m_LaserReach;
	const float BounceCost = pTuning->m_LaserBounceCost;
	int MaxBounces = pTuning->m_LaserBounceNum;
	if(MaxBounces < 0)
		MaxBounces = 0;
	// Very long ricochet chains are too fragile for an automatic rescue shot.
	MaxBounces = std::min(MaxBounces, 12);
	if(LaserReach <= 0.0f)
		return false;

	const vec2 ShooterPos = pShooter->Core()->m_Pos;
	const vec2 TargetPos = pTarget->Core()->m_Pos;
	const vec2 ShooterVelocity = pShooter->Core()->m_Vel;
	const vec2 TargetVelocity = pTarget->Core()->m_Vel;
	LeadTicks = std::clamp(LeadTicks, 0.0f, 4.0f);
	const vec2 From = ShooterPos + ShooterVelocity * LeadTicks;
	const vec2 PredictedTargetPos = TargetPos + TargetVelocity * LeadTicks;
	const vec2 ToTarget = PredictedTargetPos - From;
	if(length(ToTarget) < 1.0f)
		return false;

	// Successful results are reusable only for this exact predicted tick.
	// Failed results are deliberately not cached: a moving blocker may clear
	// the line on the very next call.
	struct SAutoUnfreezeCache
	{
		const CGameWorld *m_pWorld = nullptr;
		const CCharacter *m_pShooter = nullptr;
		const CCharacter *m_pTarget = nullptr;
		vec2 m_ShooterPos;
		vec2 m_TargetPos;
		vec2 m_ShooterVelocity;
		vec2 m_TargetVelocity;
		vec2 m_Direction;
		int m_TuneZone = -1;
		int m_FreezeStart = -1;
		int m_Tick = -1;
		float m_LaserReach = 0.0f;
		float m_BounceCost = 0.0f;
		float m_LeadTicks = -1.0f;
		int m_MaxBounces = -1;
		bool m_Result = false;
	};
	static SAutoUnfreezeCache s_aAutoUnfreezeCache[4];
	static unsigned s_AutoUnfreezeCacheCursor = 0;
	const int FreezeStart = pTarget->Core()->m_FreezeStart;
	const int CurrentTick = pWorld->GameTick();
	SAutoUnfreezeCache *pCache = nullptr;
	for(auto &Cache : s_aAutoUnfreezeCache)
	{
		if(Cache.m_pWorld == pWorld && Cache.m_pShooter == pShooter && Cache.m_pTarget == pTarget)
		{
			pCache = &Cache;
			break;
		}
	}
	if(!pCache)
		pCache = &s_aAutoUnfreezeCache[s_AutoUnfreezeCacheCursor++ % 4];

	if(pCache->m_Result && pCache->m_pWorld == pWorld &&
		pCache->m_pShooter == pShooter && pCache->m_pTarget == pTarget &&
		pCache->m_ShooterPos == ShooterPos && pCache->m_TargetPos == TargetPos &&
		pCache->m_ShooterVelocity == ShooterVelocity && pCache->m_TargetVelocity == TargetVelocity &&
		pCache->m_TuneZone == TuneZone && pCache->m_FreezeStart == FreezeStart &&
		pCache->m_LaserReach == LaserReach && pCache->m_BounceCost == BounceCost &&
		pCache->m_LeadTicks == LeadTicks && pCache->m_MaxBounces == MaxBounces &&
		CurrentTick == pCache->m_Tick)
	{
		OutDirection = pCache->m_Direction;
		return true;
	}

	auto SaveCache = [&]() {
		pCache->m_pWorld = pWorld;
		pCache->m_pShooter = pShooter;
		pCache->m_pTarget = pTarget;
		pCache->m_ShooterPos = ShooterPos;
		pCache->m_TargetPos = TargetPos;
		pCache->m_ShooterVelocity = ShooterVelocity;
		pCache->m_TargetVelocity = TargetVelocity;
		pCache->m_Direction = OutDirection;
		pCache->m_TuneZone = TuneZone;
		pCache->m_FreezeStart = FreezeStart;
		pCache->m_Tick = CurrentTick;
		pCache->m_LaserReach = LaserReach;
		pCache->m_BounceCost = BounceCost;
		pCache->m_LeadTicks = LeadTicks;
		pCache->m_MaxBounces = MaxBounces;
		pCache->m_Result = true;
	};

	auto Trace = [&](vec2 Origin, vec2 Direction, int &OutBounces, float &OutTravelCost) {
		Direction = normalize(Direction);
		// CLaser is spawned in front of the tee, not at its center.
		vec2 Pos = Origin + Direction * (pShooter->GetProximityRadius() * 0.75f);
		float Energy = LaserReach;
		OutBounces = 0;
		OutTravelCost = 0.0f;
		bool ZeroEnergyBounceInLastTick = false;

		for(int Segment = 0; Segment <= MaxBounces; ++Segment)
		{
			vec2 CollisionPos;
			vec2 End = Pos + Direction * Energy;
			const int Collision = pWorld->Collision()->IntersectLineTeleWeapon(Pos, End, &CollisionPos, &End);

			// Check the predicted target position and every other character on
			// this segment. The closest character wins, just like CLaser::HitCharacter.
			vec2 TargetHitPos;
			const bool TargetHit = closest_point_on_line(Pos, End, PredictedTargetPos, TargetHitPos) &&
				distance(PredictedTargetPos, TargetHitPos) < pTarget->m_ProximityRadius;
			const float TargetHitDistance = TargetHit ? distance(Pos, TargetHitPos) : std::numeric_limits<float>::max();

			const bool IgnoreShooter = pWorld->m_WorldConfig.m_OldLaser ||
				!pWorld->m_WorldConfig.m_IsDDRace || OutBounces == 0;
			float NearestCharacterDistance = std::numeric_limits<float>::max();
			for(CEntity *pEntity = pWorld->FindFirst(CGameWorld::ENTTYPE_CHARACTER); pEntity; pEntity = pEntity->TypeNext())
			{
				CCharacter *pCharacter = static_cast<CCharacter *>(pEntity);
				if(pCharacter == pTarget || (pCharacter == pShooter && IgnoreShooter) ||
					!pCharacter->CanCollide(pShooter->GetCid()))
				{
					continue;
				}

				vec2 HitPos;
				if(closest_point_on_line(Pos, End, pCharacter->m_Pos, HitPos) &&
					distance(pCharacter->m_Pos, HitPos) < pCharacter->m_ProximityRadius)
				{
					NearestCharacterDistance = std::min(NearestCharacterDistance, distance(Pos, HitPos));
				}
			}

			if(TargetHit && TargetHitDistance < NearestCharacterDistance)
			{
				OutTravelCost += TargetHitDistance;
				return true;
			}
			if(NearestCharacterDistance < std::numeric_limits<float>::max())
				return false;

			if(Collision == 0 || OutBounces >= MaxBounces)
				return false;

			// Mirror CLaser::DoBounce, including its temporary-solid handling.
			vec2 BouncePos = End;
			vec2 BounceDirection = Direction * 4.0f;
			int PreviousTile = 0;
			const int TileX = round_to_int(CollisionPos.x);
			const int TileY = round_to_int(CollisionPos.y);
			if(Collision == -1)
			{
				PreviousTile = pWorld->Collision()->GetTile(TileX, TileY);
				pWorld->Collision()->SetCollisionAt(TileX, TileY, TILE_SOLID);
			}
			pWorld->Collision()->MovePoint(&BouncePos, &BounceDirection, 1.0f, nullptr);
			if(Collision == -1)
				pWorld->Collision()->SetCollisionAt(TileX, TileY, PreviousTile);

			const float Travelled = distance(Pos, BouncePos);
			if(Travelled == 0.0f && ZeroEnergyBounceInLastTick)
				return false;
			ZeroEnergyBounceInLastTick = Travelled == 0.0f;

			OutTravelCost += Travelled + BounceCost;
			Energy -= Travelled + BounceCost;
			++OutBounces;
			if(OutBounces > MaxBounces || Energy < 0.0f || length(BounceDirection) < 0.001f)
				return false;

			Pos = BouncePos;
			Direction = normalize(BounceDirection);
		}
		return false;
	};

	const vec2 DirectDirection = normalize(ToTarget);
	int BestBounces = std::numeric_limits<int>::max();
	float BestTravelCost = std::numeric_limits<float>::max();
	float BestAlignment = -2.0f;
	bool Found = false;

	auto TryDirection = [&](vec2 Direction) {
		int Bounces = 0;
		float TravelCost = 0.0f;
		Direction = normalize(Direction);
		if(!Trace(From, Direction, Bounces, TravelCost))
			return;

		const float Alignment = dot(Direction, DirectDirection);
		const bool Better = !Found || Bounces < BestBounces ||
			(Bounces == BestBounces && (TravelCost < BestTravelCost - 0.01f ||
				(std::fabs(TravelCost - BestTravelCost) <= 0.01f && Alignment > BestAlignment)));
		if(Better)
		{
			Found = true;
			BestBounces = Bounces;
			BestTravelCost = TravelCost;
			BestAlignment = Alignment;
			OutDirection = Direction;
		}
	};

	// Check the predicted direct line first; only fan out when a wall or
	// another character blocks it. Half-degree sampling keeps narrow targets hittable.
	int DirectBounces = 0;
	float DirectTravelCost = 0.0f;
	if(Trace(From, DirectDirection, DirectBounces, DirectTravelCost))
	{
		OutDirection = DirectDirection;
		if(DirectBounces == 0)
		{
			SaveCache();
			return true;
		}
		Found = true;
		BestBounces = DirectBounces;
		BestTravelCost = DirectTravelCost;
		BestAlignment = 1.0f;
	}

	constexpr int ANGLE_STEPS = 720;
	constexpr float PI = 3.14159265358979323846f;
	for(int i = 0; i < ANGLE_STEPS; ++i)
	{
		const float Angle = (2.0f * PI * i) / ANGLE_STEPS;
		TryDirection(vec2(std::cos(Angle), std::sin(Angle)));
	}

	if(!Found)
	{
		pCache->m_Result = false;
		return false;
	}

	SaveCache();
	return true;
}

#endif
