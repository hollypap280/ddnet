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

// Finds a real laser path to the frozen tee. The trace mirrors CLaser::DoBounce
// so walls, bounce limits, bounce costs and self-hits are checked before firing.
inline bool FindAutoUnfreezeLaserAim(CGameWorld *pWorld, CCharacter *pShooter, CCharacter *pTarget, vec2 &OutDirection)
{
	if(!pWorld || !pWorld->Collision() || !pShooter || !pTarget ||
		pShooter == pTarget || pShooter->m_FreezeTime > 0 ||
		pShooter->Core()->m_DeepFrozen || pShooter->LaserHitDisabled() ||
		!pShooter->CanCollide(pTarget->GetCid()))
	{
		return false;
	}

	const int TuneZone = pShooter->GetOverriddenTuneZone();
	const CTuningParams *pTuning = pWorld->GetTuning(TuneZone);
	const float LaserReach = pTuning->m_LaserReach;
	const float BounceCost = pTuning->m_LaserBounceCost;
	const int MaxBounces = std::max(0, pTuning->m_LaserBounceNum);
	if(LaserReach <= 0.0f)
		return false;

	const vec2 From = pShooter->Core()->m_Pos;
	const vec2 ToTarget = pTarget->Core()->m_Pos - From;
	if(length(ToTarget) < 1.0f)
		return false;

	auto Trace = [&](vec2 Direction, int &OutBounces, float &OutTravelCost) {
		Direction = normalize(Direction);
		vec2 Pos = From;
		float Energy = LaserReach;
		OutBounces = 0;
		OutTravelCost = 0.0f;
		bool ZeroEnergyBounceInLastTick = false;

		for(int Segment = 0; Segment <= MaxBounces; ++Segment)
		{
			vec2 CollisionPos;
			vec2 End = Pos + Direction * Energy;
			const int Collision = pWorld->Collision()->IntersectLineTeleWeapon(Pos, End, &CollisionPos, &End);

			// This is the same self-hit rule used by CLaser::HitCharacter.
			const bool IgnoreShooter = pWorld->m_WorldConfig.m_OldLaser ||
				!pWorld->m_WorldConfig.m_IsDDRace || OutBounces == 0;
			vec2 HitPos;
			CCharacter *pHit = pWorld->IntersectCharacter(
				Pos, End, 0.0f, HitPos, IgnoreShooter ? pShooter : nullptr, pShooter->GetCid());
			if(pHit)
			{
				if(pHit != pTarget)
					return false;
				OutTravelCost += distance(Pos, HitPos);
				return true;
			}

			if(Collision == 0 || OutBounces >= MaxBounces)
				return false;

			// Reproduce the laser's collision response, including the special
			// temporary-solid handling used for a -1 collision result.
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
		if(!Trace(Direction, Bounces, TravelCost))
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

	// Prefer a direct shot immediately. Otherwise search the full circle at
	// half-degree resolution and choose the path with the fewest/cheapest bounces.
	int DirectBounces = 0;
	float DirectTravelCost = 0.0f;
	if(Trace(DirectDirection, DirectBounces, DirectTravelCost))
	{
		OutDirection = DirectDirection;
		if(DirectBounces == 0)
			return true;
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

	return Found;
}

#endif
