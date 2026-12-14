/* (c) Shereef Marzouk. See "licence DDRace.txt" and the readme.txt in the root of the distribution for more information. */
#include "dragger.h"

#include "character.h"

#include <engine/shared/config.h>

#include <generated/protocol.h>

#include <game/client/laser_data.h>
#include <game/collision.h>
#include <game/mapitems.h>

namespace
{
	bool DraggerSwitchCanBeToggled(const CCollision *pCollision, int Number)
	{
		return pCollision && pCollision->SwitchHasToggleTiles(Number);
	}
}

bool CDragger::IsActiveForTeam(int Team)
{
	if(m_Layer != LAYER_SWITCH || m_Number <= 0 || !m_SwitchCanBeToggled)
		return true;
	const auto &vSwitchers = GameWorld()->Switchers();
	if(m_Number >= (int)vSwitchers.size() || Team < 0 || Team >= NUM_DDRACE_TEAMS)
		return true;
	return vSwitchers[m_Number].m_aStatus[Team];
}

void CDragger::Tick()
{
	if(GameWorld()->GameTick() % (int)(GameWorld()->GameTickSpeed() * 0.15f) == 0)
	{
		Collision()->MoverSpeed(m_Pos.x, m_Pos.y, &m_Core);
		m_Pos += m_Core;

		LookForPlayersToDrag();
	}

	DraggerBeamTick();
}

void CDragger::LookForPlayersToDrag()
{
	// Create a list of players who are in the range of the dragger
	CEntity *apPlayersInRange[MAX_CLIENTS];
	std::fill(std::begin(apPlayersInRange), std::end(apPlayersInRange), nullptr);

	int NumPlayersInRange = GameWorld()->FindEntities(m_Pos,
		g_Config.m_SvDraggerRange - CCharacterCore::PhysicalSize(),
		apPlayersInRange, MAX_CLIENTS, CGameWorld::ENTTYPE_CHARACTER);

	// The closest player (within range) in a team is selected as the target
	int ClosestTargetId = -1;
	bool CanStillBeTeamTarget = false;
	int MinDistInTeam = 0;

	for(int i = 0; i < NumPlayersInRange; i++)
	{
		CCharacter *pTarget = static_cast<CCharacter *>(apPlayersInRange[i]);
		const int &TargetTeam = pTarget->Team();

		// Do not create a dragger beam for super player
		if(TargetTeam == pTarget->TeamsCore()->TeamSuper())
		{
			continue;
		}
		// If the dragger is disabled for the target's team, no dragger beam will be generated
		if(!IsActiveForTeam(TargetTeam))
		{
			continue;
		}

		// Dragger beams can be created only for reachable, alive players
		int IsReachable =
			m_IgnoreWalls ?
				!Collision()->IntersectNoLaserNoWalls(m_Pos, pTarget->m_Pos, nullptr, nullptr) :
				!Collision()->IntersectNoLaser(m_Pos, pTarget->m_Pos, nullptr, nullptr);
		if(IsReachable)
		{
			const int &TargetClientId = pTarget->GetCid();
			int Distance = distance(pTarget->m_Pos, m_Pos);
			if(MinDistInTeam == 0 || MinDistInTeam > Distance)
			{
				MinDistInTeam = Distance;
				ClosestTargetId = TargetClientId;
			}
			if(TargetClientId == m_TargetId)
			{
				CanStillBeTeamTarget = true;
			}
		}
	}

	// Set the closest player for each team as a target if the team does not have a target player yet
	if((m_TargetId != -1 && !CanStillBeTeamTarget) || m_TargetId == -1)
	{
		m_TargetId = ClosestTargetId;
	}
}

void CDragger::AdvancePredictionPosition(vec2 &Position, vec2 &Core)
{
	Collision()->MoverSpeed(Position.x, Position.y, &Core);
	Position += Core;
}

int CDragger::FindPredictionTarget(int CurrentTargetId, int PredictedClientId, vec2 PredictedPosition,
	vec2 DraggerPosition)
{
	CEntity *pEntity = GameWorld()->FindFirst(CGameWorld::ENTTYPE_CHARACTER);
	int ClosestTargetId = -1;
	bool CanStillBeTarget = false;
	float MinDistance = g_Config.m_SvDraggerRange;
	for(; pEntity; pEntity = pEntity->TypeNext())
	{
		CCharacter *pTarget = static_cast<CCharacter *>(pEntity);
		const int TargetTeam = pTarget->Team();
		if(TargetTeam == pTarget->TeamsCore()->TeamSuper() || !IsActiveForTeam(TargetTeam))
			continue;
		const vec2 TargetPosition = pTarget->GetCid() == PredictedClientId ? PredictedPosition : pTarget->m_Pos;
		const float DistanceToDragger = distance(TargetPosition, DraggerPosition);
		if(DistanceToDragger >= g_Config.m_SvDraggerRange)
			continue;
		const bool IsReachable = m_IgnoreWalls ?
						 !Collision()->IntersectNoLaserNoWalls(DraggerPosition, TargetPosition, nullptr, nullptr) :
						 !Collision()->IntersectNoLaser(DraggerPosition, TargetPosition, nullptr, nullptr);
		if(!IsReachable)
			continue;
		const int TargetClientId = pTarget->GetCid();
		if(DistanceToDragger < MinDistance)
		{
			MinDistance = DistanceToDragger;
			ClosestTargetId = TargetClientId;
		}
		if(TargetClientId == CurrentTargetId)
			CanStillBeTarget = true;
	}
	if((CurrentTargetId != -1 && !CanStillBeTarget) || CurrentTargetId == -1)
		return ClosestTargetId;
	return CurrentTargetId;
}

void CDragger::ApplyPredictedForce(int TargetId, CCharacter *pTarget, CCharacterCore &Core,
	vec2 DraggerPosition, vec2 TeePosition, int MoveRestrictions)
{
	if(!pTarget || TargetId != pTarget->GetCid() || !IsActiveForTeam(pTarget->Team()))
		return;
	const float DistanceToDragger = distance(TeePosition, DraggerPosition);
	if(DistanceToDragger >= g_Config.m_SvDraggerRange ||
		(m_IgnoreWalls ?
				Collision()->IntersectNoLaserNoWalls(DraggerPosition, TeePosition, nullptr, nullptr) :
				Collision()->IntersectNoLaser(DraggerPosition, TeePosition, nullptr, nullptr)))
		return;
	if(DistanceToDragger > 28.0f)
		pTarget->AddPredictedVelocity(Core, normalize(DraggerPosition - TeePosition) * m_Strength, MoveRestrictions);
}

void CDragger::DraggerBeamReset()
{
	m_TargetId = -1;
}

void CDragger::DraggerBeamTick()
{
	CCharacter *pTarget = GameWorld()->GetCharacterById(m_TargetId);
	if(!pTarget)
	{
		DraggerBeamReset();
		return;
	}

	if(GameWorld()->GameTick() % (int)(GameWorld()->GameTickSpeed() * 0.15f) == 0)
	{
		if(!IsActiveForTeam(pTarget->Team()))
		{
			DraggerBeamReset();
			return;
		}
	}

	// When the dragger can no longer reach the target player, the dragger beam dissolves
	if(distance(pTarget->m_Pos, m_Pos) >= g_Config.m_SvDraggerRange ||
		(m_IgnoreWalls ?
				Collision()->IntersectNoLaserNoWalls(m_Pos, pTarget->m_Pos, nullptr, nullptr) :
				Collision()->IntersectNoLaser(m_Pos, pTarget->m_Pos, nullptr, nullptr)))
	{
		DraggerBeamReset();
		return;
	}
	// In the center of the dragger a tee does not experience speed-up
	else if(distance(pTarget->m_Pos, m_Pos) > 28)
	{
		pTarget->AddVelocity(normalize(m_Pos - pTarget->m_Pos) * m_Strength);
	}
}

CDragger::CDragger(CGameWorld *pGameWorld, int Id, const CLaserData *pData) :
	CEntity(pGameWorld, CGameWorld::ENTTYPE_DRAGGER)
{
	m_Core = vec2(0.f, 0.f);
	m_Id = Id;
	m_TargetId = -1;

	m_Strength = 0;
	m_IgnoreWalls = false;
	if(0 <= pData->m_Subtype && pData->m_Subtype < NUM_LASERDRAGGERTYPES)
	{
		m_IgnoreWalls = (pData->m_Subtype & 1);
		m_Strength = (pData->m_Subtype >> 1) + 1;
	}
	m_Number = pData->m_SwitchNumber;
	m_Layer = m_Number > 0 ? LAYER_SWITCH : LAYER_GAME;
	m_SwitchCanBeToggled = DraggerSwitchCanBeToggled(pGameWorld->Collision(), m_Number);

	Read(pData);
}

void CDragger::Read(const CLaserData *pData)
{
	m_Pos = pData->m_From;
	m_TargetId = pData->m_Owner;
}

bool CDragger::Match(CDragger *pDragger)
{
	return pDragger->m_Strength == m_Strength && pDragger->m_Number == m_Number && pDragger->m_IgnoreWalls == m_IgnoreWalls;
}
