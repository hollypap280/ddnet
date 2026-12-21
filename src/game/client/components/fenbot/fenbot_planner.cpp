#include "fenbot_planner.h"

#include "../macros/macro_world.h"

#include <base/time.h>
#include <base/vmath.h>

#include <game/client/prediction/entities/character.h>
#include <game/client/prediction/entities/laser.h>
#include <game/client/prediction/entities/projectile.h>
#include <game/collision.h>
#include <game/mapitems.h>

#include <algorithm>
#include <cmath>
#include <limits>
#include <iterator>
#include <memory>
#include <unordered_set>
#include <utility>
#include <vector>

namespace
{
	constexpr int FENBOT_SLICE_MICROSECONDS = 1800;
	constexpr float FENBOT_TILE_SIZE = 32.0f;

	bool IsHazardTile(const CCollision &Collision, int Index)
	{
		if(Index < 0)
			return true;
		const int GameTile = Collision.GetTileIndex(Index);
		const int FrontTile = Collision.GetFrontTileIndex(Index);
		auto IsHazard = [](int Tile) {
			return Tile == TILE_DEATH || Tile == TILE_FREEZE || Tile == TILE_DFREEZE || Tile == TILE_LFREEZE;
		};
		return IsHazard(GameTile) || IsHazard(FrontTile);
	}

	void CaptureFrame(SFenbotFrame &Frame, CCharacter &Character, const CNetObj_PlayerInput &Input, int GameTick,
		const CCharacterCore &Before, int BeforeWeapon, int BeforeAttackTick, int BeforeFreezeTime, bool BeforeFrozen)
	{
		Frame.m_Input = Input;
		Frame.m_Tick = GameTick;
		Frame.m_PrePosition = Before.m_Pos;
		Frame.m_PreVelocity = Before.m_Vel;
		Before.Write(&Frame.m_PreCore);
		Frame.m_PreWeapon = BeforeWeapon;
		Frame.m_PreAttackTick = BeforeAttackTick;
		Frame.m_PreFreezeTime = BeforeFreezeTime;
		Frame.m_PreFrozenLastTick = BeforeFrozen ? 1 : 0;
		for(int Weapon = 0; Weapon < NUM_WEAPONS; ++Weapon)
			Frame.m_aPreWeaponAmmo[Weapon] = Before.m_aWeapons[Weapon].m_Ammo;

		const CCharacterCore After = Character.GetCore();
		After.Write(&Frame.m_Core);
		Frame.m_Position = After.m_Pos;
		Frame.m_Velocity = After.m_Vel;
		Frame.m_Weapon = Character.GetActiveWeapon();
		Frame.m_AttackTick = Character.GetAttackTick();
		Frame.m_FreezeTime = Character.m_FreezeTime;
		Frame.m_FrozenLastTick = Character.m_FrozenLastTick ? 1 : 0;
		for(int Weapon = 0; Weapon < NUM_WEAPONS; ++Weapon)
		{
			Frame.m_aWeaponGot[Weapon] = After.m_aWeapons[Weapon].m_Got ? 1 : 0;
			Frame.m_aWeaponAmmo[Weapon] = After.m_aWeapons[Weapon].m_Ammo;
		}
		static_cast<CNetObj_CharacterCore &>(Frame.m_Character) = Frame.m_Core;
		Frame.m_Character.m_Weapon = Frame.m_Weapon;
		Frame.m_Character.m_AttackTick = Frame.m_AttackTick;
		Frame.m_Character.m_Tick = GameTick;
	}
}

void CFenbotPlanner::Clear()
{
	m_vBeam.clear();
	m_vNext.clear();
	m_vSolutions.clear();
	m_vPartialOptions.clear();
	m_vCurrentActions.clear();
	m_vMainRoute.clear();
	m_vChallengeRoute.clear();
	m_pBestPartial.reset();
	m_ParentIndex = 0;
	m_ActionIndex = 0;
	m_Depth = 0;
	m_ExpandedNodes = 0;
	m_GoalMode = 0;
	m_SelectedRoute = 0;
	m_BestPartialScore = std::numeric_limits<float>::max();
	m_Goal = vec2(0.0f, 0.0f);
	m_ActionsReady = false;
	m_Searching = false;
	m_Solved = false;
	m_FinishedSignal = false;
}

bool CFenbotPlanner::TakeFinished()
{
	const bool Finished = m_FinishedSignal;
	m_FinishedSignal = false;
	return Finished;
}

bool CFenbotPlanner::FindFinish(CGameWorld &World, int ClientId, vec2 &Goal) const
{
	CCollision *pCollision = World.Collision();
	CCharacter *pCharacter = World.GetCharacterById(ClientId);
	if(!pCollision || !pCharacter || pCollision->GetWidth() <= 0 || pCollision->GetHeight() <= 0)
		return false;

	float BestDistance = std::numeric_limits<float>::max();
	bool Found = false;
	for(int y = 0; y < pCollision->GetHeight(); ++y)
	{
		for(int x = 0; x < pCollision->GetWidth(); ++x)
		{
			const vec2 TileCenter(x * FENBOT_TILE_SIZE + 16.0f, y * FENBOT_TILE_SIZE + 16.0f);
			const int Index = pCollision->GetPureMapIndex(TileCenter);
			if(Index < 0 || (pCollision->GetTileIndex(Index) != TILE_FINISH &&
				 pCollision->GetFrontTileIndex(Index) != TILE_FINISH))
				continue;

			const float Distance = distance(pCharacter->Core()->m_Pos, TileCenter);
			if(Distance < BestDistance)
			{
				BestDistance = Distance;
				Goal = TileCenter;
				Found = true;
			}
		}
	}
	return Found;
}

bool CFenbotPlanner::IsGoal(CGameWorld &World, int ClientId) const
{
	CCharacter *pCharacter = World.GetCharacterById(ClientId);
	if(!pCharacter)
		return false;

	const vec2 Position = pCharacter->Core()->m_Pos;
	if(m_GoalMode == 2)
	{
		const int CurrentTile = World.Collision()->GetPureMapIndex(Position);
		const int TargetTile = World.Collision()->GetPureMapIndex(m_Goal);
		return CurrentTile == TargetTile && distance(Position, m_Goal) <= 24.0f;
	}
	return distance(Position, m_Goal) <= (m_GoalMode == 0 ? 22.0f : 26.0f);
}

bool CFenbotPlanner::IsSafe(CGameWorld &World, int ClientId) const
{
	CCharacter *pCharacter = World.GetCharacterById(ClientId);
	CCollision *pCollision = World.Collision();
	if(!pCharacter || !pCollision)
		return false;

	const CCharacterCore *pCore = pCharacter->Core();
	if(pCharacter->m_FreezeTime > 0 || pCharacter->m_FrozenLastTick || pCore->m_DeepFrozen || pCore->m_LiveFrozen)
		return false;

	const float Radius = pCharacter->GetProximityRadius();
	const float Diagonal = Radius * 0.70710678f;
	const vec2 Position = pCore->m_Pos;
	const vec2 aChecks[] = {
		Position,
		Position + vec2(-Radius, 0.0f),
		Position + vec2(Radius, 0.0f),
		Position + vec2(0.0f, -Radius),
		Position + vec2(0.0f, Radius),
		Position + vec2(-Diagonal, -Diagonal),
		Position + vec2(Diagonal, -Diagonal),
		Position + vec2(-Diagonal, Diagonal),
		Position + vec2(Diagonal, Diagonal),
	};
	for(const vec2 &Check : aChecks)
	{
		if(IsHazardTile(*pCollision, pCollision->GetPureMapIndex(Check)))
			return false;
	}
	return true;
}

float CFenbotPlanner::Score(CGameWorld &World, int ClientId, int Depth) const
{
	CCharacter *pCharacter = World.GetCharacterById(ClientId);
	if(!pCharacter)
		return std::numeric_limits<float>::max();

	const CCharacterCore *pCore = pCharacter->Core();
	const vec2 ToGoal = m_Goal - pCore->m_Pos;
	const float Distance = length(ToGoal);
	const float Speed = length(pCore->m_Vel);
	float DirectionBonus = 0.0f;
	if(Distance > 0.01f && Speed > 0.01f)
		DirectionBonus = dot(normalize(ToGoal), normalize(pCore->m_Vel)) * std::min(Speed, 40.0f);

	return Distance - DirectionBonus * 0.42f + Depth * 0.0125f;
}

uint64_t CFenbotPlanner::StateHash(CGameWorld &World, int ClientId, int FirstAction) const
{
	CCharacter *pCharacter = World.GetCharacterById(ClientId);
	if(!pCharacter)
		return 0;

	const CCharacterCore *pCore = pCharacter->Core();
	const int X = round_to_int(pCore->m_Pos.x / 4.0f);
	const int Y = round_to_int(pCore->m_Pos.y / 4.0f);
	const int VX = round_to_int(pCore->m_Vel.x / 2.0f);
	const int VY = round_to_int(pCore->m_Vel.y / 2.0f);
	uint64_t Hash = 0x9e3779b97f4a7c15ULL;
	auto Mix = [&Hash](uint64_t Value) {
		Hash ^= Value + 0x9e3779b97f4a7c15ULL + (Hash << 6) + (Hash >> 2);
	};
	Mix((uint32_t)X);
	Mix((uint32_t)Y);
	Mix((uint32_t)VX);
	Mix((uint32_t)VY);
	Mix((uint32_t)pCore->m_HookState);
	Mix((uint32_t)pCore->m_HookTick);
	Mix((uint32_t)pCore->HookedPlayer());
	Mix((uint32_t)round_to_int(pCore->m_HookPos.x / 8.0f));
	Mix((uint32_t)round_to_int(pCore->m_HookPos.y / 8.0f));
	Mix((uint32_t)pCore->m_NewHook);
	Mix((uint32_t)pCore->m_Jumped);
	Mix((uint32_t)pCore->m_JumpedTotal);
	Mix((uint32_t)pCore->m_Direction);
	Mix((uint32_t)pCore->m_ActiveWeapon);
	for(int Weapon = 0; Weapon < NUM_WEAPONS; ++Weapon)
	{
		Mix((uint32_t)pCore->m_aWeapons[Weapon].m_Got);
		Mix((uint32_t)pCore->m_aWeapons[Weapon].m_Ammo);
	}
	const CNetObj_PlayerInput &Input = pCharacter->GetInput();
	Mix((uint32_t)Input.m_Direction);
	Mix((uint32_t)Input.m_Jump);
	Mix((uint32_t)Input.m_Hook);
	Mix((uint32_t)Input.m_Fire);
	Mix((uint32_t)Input.m_WantedWeapon);
	Mix((uint32_t)Input.m_TargetX);
	Mix((uint32_t)Input.m_TargetY);
	Mix((uint32_t)pCharacter->m_FreezeTime);
	Mix((uint32_t)FirstAction);

	// Keep moving projectiles, lasers, other tees and switch state in the
	// identity: the same tee pose can otherwise hide different future physics.
	for(int Type = 0; Type < CGameWorld::NUM_ENTTYPES; ++Type)
	{
		for(CEntity *pEntity = World.FindFirst(Type); pEntity; pEntity = pEntity->TypeNext())
		{
			const vec2 Position = pEntity->GetPos();
			Mix((uint32_t)Type);
			Mix((uint32_t)(pEntity->GetId() + 1));
			Mix((uint32_t)round_to_int(Position.x / 4.0f));
			Mix((uint32_t)round_to_int(Position.y / 4.0f));
			Mix((uint32_t)round_to_int(pEntity->GetProximityRadius()));
			Mix((uint32_t)pEntity->m_Number);
			Mix((uint32_t)pEntity->m_Layer);

			if(Type == CGameWorld::ENTTYPE_PROJECTILE)
			{
				const auto *pProjectile = static_cast<const CProjectile *>(pEntity);
				const vec2 Direction = pProjectile->GetDirection();
				Mix((uint32_t)round_to_int(Direction.x * 1024.0f));
				Mix((uint32_t)round_to_int(Direction.y * 1024.0f));
				Mix((uint32_t)(pProjectile->GetOwner() + 1));
				Mix((uint32_t)pProjectile->GetStartTick());
			}
			else if(Type == CGameWorld::ENTTYPE_LASER)
			{
				const auto *pLaser = static_cast<const CLaser *>(pEntity);
				const vec2 From = pLaser->GetFrom();
				Mix((uint32_t)round_to_int(From.x / 4.0f));
				Mix((uint32_t)round_to_int(From.y / 4.0f));
				Mix((uint32_t)(pLaser->GetOwner() + 1));
				Mix((uint32_t)pLaser->GetEvalTick());
				Mix((uint32_t)pLaser->IsActive());
			}
			else if(Type == CGameWorld::ENTTYPE_CHARACTER)
			{
				const auto *pOther = static_cast<const CCharacter *>(pEntity);
				const CCharacterCore *pOtherCore = pOther->Core();
				Mix((uint32_t)(pOther->GetCid() + 1));
				Mix((uint32_t)round_to_int(pOtherCore->m_Vel.x / 2.0f));
				Mix((uint32_t)round_to_int(pOtherCore->m_Vel.y / 2.0f));
				Mix((uint32_t)pOtherCore->m_ActiveWeapon);
				Mix((uint32_t)pOther->m_FreezeTime);
				for(int Weapon = 0; Weapon < NUM_WEAPONS; ++Weapon)
				{
					Mix((uint32_t)pOtherCore->m_aWeapons[Weapon].m_Got);
					Mix((uint32_t)pOtherCore->m_aWeapons[Weapon].m_Ammo);
				}
			}
		}
	}

	const auto &vSwitchers = World.Switchers();
	Mix((uint32_t)vSwitchers.size());
	for(const SSwitchers &Switcher : vSwitchers)
	{
		Mix((uint32_t)Switcher.m_Initial);
		for(int Team = 0; Team < NUM_DDRACE_TEAMS; ++Team)
		{
			Mix((uint32_t)Switcher.m_aStatus[Team]);
			Mix((uint32_t)Switcher.m_aEndTick[Team]);
			Mix((uint32_t)Switcher.m_aType[Team]);
			Mix((uint32_t)Switcher.m_aLastUpdateTick[Team]);
		}
	}
	return Hash;
}

int CFenbotPlanner::ActionSignature(const SAction &Action)
{
	const unsigned Direction = (unsigned)(Action.m_Direction + 1) & 3U;
	const unsigned Weapon = (unsigned)(Action.m_Weapon + 1) & 7U;
	return (int)(Direction | ((unsigned)Action.m_Jump << 2) | ((unsigned)Action.m_Hook << 3) |
		(Weapon << 4) | ((unsigned)Action.m_Fire << 8) | ((unsigned)Action.m_AimMode << 9));
}

void CFenbotPlanner::BuildActions(CCharacter &Character)
{
	m_vCurrentActions.clear();
	m_vCurrentActions.reserve(64);
	const SAction aMovement[] = {
		{0, 0, 0, -1, 0, false},
		{-1, 0, 0, -1, 0, false},
		{1, 0, 0, -1, 0, false},
		{-1, 1, 0, -1, 0, false},
		{1, 1, 0, -1, 0, false},
		{0, 1, 0, -1, 0, false},
		{-1, 0, 1, -1, 0, false},
		{1, 0, 1, -1, 0, false},
		{0, 0, 1, -1, 0, false},
		{-1, 1, 1, -1, 0, false},
		{1, 1, 1, -1, 0, false},
	};
	m_vCurrentActions.insert(m_vCurrentActions.end(), std::begin(aMovement), std::end(aMovement));

	const CCharacterCore Core = Character.GetCore();
	for(int Weapon = WEAPON_GUN; Weapon < NUM_WEAPONS; ++Weapon)
	{
		if(!Core.m_aWeapons[Weapon].m_Got || Core.m_aWeapons[Weapon].m_Ammo == 0)
			continue;
		// Aim at the goal, sweep eight compass directions, and test the
		// reverse of the goal direction. Search effort never changes live ticks.
		for(int AimMode = 0; AimMode <= 9; ++AimMode)
		{
			const int AimDirection = AimMode >= 1 && AimMode <= 8 ?
				(AimMode == 2 || AimMode == 3 || AimMode == 4 ? 1 :
				 AimMode == 6 || AimMode == 7 || AimMode == 8 ? -1 : 0) :
				(m_Goal.x >= Core.m_Pos.x ? 1 : -1);
			const int MoveDirection = AimMode == 9 ? -AimDirection : AimDirection;
			m_vCurrentActions.push_back({MoveDirection, 0, 0, Weapon, AimMode, true});
			if(Weapon == WEAPON_GRENADE || Weapon == WEAPON_SHOTGUN || Weapon == WEAPON_LASER)
				m_vCurrentActions.push_back({0, 0, 0, Weapon, AimMode, true});
		}
	}
	m_ActionsReady = true;
}

std::vector<SFenbotFrame> CFenbotPlanner::RebuildPath(const std::shared_ptr<const SPathLink> &pPath) const
{
	std::vector<SFenbotFrame> Result;
	for(auto pLink = pPath; pLink; pLink = pLink->m_pPrevious)
		Result.push_back(pLink->m_Frame);
	std::reverse(Result.begin(), Result.end());
	return Result;
}

void CFenbotPlanner::BuildChallengeRoute(const std::vector<SFenbotFrame> *pAlternative)
{
	m_vChallengeRoute.clear();
	if(m_vMainRoute.size() < 2)
		return;

	if(pAlternative && !pAlternative->empty())
	{
		const size_t SharedCount = std::min(m_vMainRoute.size(), pAlternative->size());
		size_t Divergence = 0;
		while(Divergence < SharedCount &&
			distance(m_vMainRoute[Divergence].m_Position, (*pAlternative)[Divergence].m_Position) < 18.0f &&
			m_vMainRoute[Divergence].m_Input.m_Direction == (*pAlternative)[Divergence].m_Input.m_Direction &&
			m_vMainRoute[Divergence].m_Input.m_Jump == (*pAlternative)[Divergence].m_Input.m_Jump &&
			m_vMainRoute[Divergence].m_Input.m_Hook == (*pAlternative)[Divergence].m_Input.m_Hook &&
			m_vMainRoute[Divergence].m_Input.m_Fire == (*pAlternative)[Divergence].m_Input.m_Fire &&
			m_vMainRoute[Divergence].m_Input.m_WantedWeapon == (*pAlternative)[Divergence].m_Input.m_WantedWeapon &&
			m_vMainRoute[Divergence].m_Input.m_TargetX == (*pAlternative)[Divergence].m_Input.m_TargetX &&
			m_vMainRoute[Divergence].m_Input.m_TargetY == (*pAlternative)[Divergence].m_Input.m_TargetY)
			++Divergence;

		const size_t Start = Divergence > 8 ? Divergence - 8 : 0;
		size_t End = std::min(pAlternative->size(), Divergence + 40);
		for(size_t Index = Divergence + 4; Index < SharedCount; ++Index)
		{
			if(distance(m_vMainRoute[Index].m_Position, (*pAlternative)[Index].m_Position) < 36.0f)
			{
				End = std::min(pAlternative->size(), Index + 8);
				break;
			}
		}
		if(End > Start)
			m_vChallengeRoute.assign(pAlternative->begin() + Start, pAlternative->begin() + End);
	}

	if(!m_vChallengeRoute.empty())
		return;

	size_t HardPoint = 0;
	float HighestDifficulty = -1.0f;
	for(size_t Index = 0; Index < m_vMainRoute.size(); ++Index)
	{
		const SFenbotFrame &Frame = m_vMainRoute[Index];
		float Difficulty = (Frame.m_Input.m_Hook ? 3.0f : 0.0f) +
			(Frame.m_Input.m_Jump ? 2.0f : 0.0f) +
			(Frame.m_Input.m_Fire & 1 ? 2.5f : 0.0f) +
			(Frame.m_PreWeapon != Frame.m_Weapon ? 3.0f : 0.0f);
		if(Index > 0)
		{
			const vec2 PrevVelocity = m_vMainRoute[Index - 1].m_Velocity;
			const vec2 CurrentVelocity = Frame.m_Velocity;
			if(length(PrevVelocity) > 1.0f && length(CurrentVelocity) > 1.0f)
				Difficulty += (1.0f - dot(normalize(PrevVelocity), normalize(CurrentVelocity))) * 2.0f;
		}
		if(Difficulty > HighestDifficulty)
		{
			HighestDifficulty = Difficulty;
			HardPoint = Index;
		}
	}

	const size_t Start = HardPoint > 8 ? HardPoint - 8 : 0;
	const size_t End = std::min(m_vMainRoute.size(), HardPoint + 20);
	m_vChallengeRoute.assign(m_vMainRoute.begin() + Start, m_vMainRoute.begin() + End);
}

void CFenbotPlanner::RememberPartial(const SNode &Node)
{
	if(Node.m_FirstAction < 0 || !Node.m_pPath)
		return;

	auto It = std::find_if(m_vPartialOptions.begin(), m_vPartialOptions.end(), [&](const SSolution &Option) {
		return Option.m_FirstAction == Node.m_FirstAction;
	});
	if(It == m_vPartialOptions.end())
		m_vPartialOptions.push_back({Node.m_pPath, Node.m_Score, Node.m_FirstAction});
	else if(Node.m_Score < It->m_Score)
	{
		It->m_pPath = Node.m_pPath;
		It->m_Score = Node.m_Score;
	}

	std::stable_sort(m_vPartialOptions.begin(), m_vPartialOptions.end(), [](const SSolution &A, const SSolution &B) {
		return A.m_Score < B.m_Score;
	});
	if(m_vPartialOptions.size() > 8)
		m_vPartialOptions.resize(8);
}

void CFenbotPlanner::FinishSearch(bool Solved)
{
	const int PreviousSelection = m_SelectedRoute;
	m_Searching = false;
	m_Solved = Solved;
	m_vMainRoute.clear();
	m_vChallengeRoute.clear();

	if(Solved && !m_vSolutions.empty())
	{
		std::stable_sort(m_vSolutions.begin(), m_vSolutions.end(), [](const SSolution &A, const SSolution &B) {
			return A.m_Score < B.m_Score;
		});
		m_vMainRoute = RebuildPath(m_vSolutions.front().m_pPath);
		for(size_t Index = 1; Index < m_vSolutions.size(); ++Index)
		{
			if(m_vSolutions[Index].m_FirstAction == m_vSolutions.front().m_FirstAction)
				continue;
			const std::vector<SFenbotFrame> Alternative = RebuildPath(m_vSolutions[Index].m_pPath);
			BuildChallengeRoute(&Alternative);
			break;
		}
	}
	else
	{
		std::stable_sort(m_vPartialOptions.begin(), m_vPartialOptions.end(), [](const SSolution &A, const SSolution &B) {
			return A.m_Score < B.m_Score;
		});
		if(!m_vPartialOptions.empty())
		{
			m_vMainRoute = RebuildPath(m_vPartialOptions.front().m_pPath);
			if(m_vPartialOptions.size() > 1)
			{
				const std::vector<SFenbotFrame> Alternative = RebuildPath(m_vPartialOptions[1].m_pPath);
				BuildChallengeRoute(&Alternative);
			}
		}
		else
		{
			auto pPartial = m_pBestPartial;
			if(!pPartial && !m_vBeam.empty())
				pPartial = m_vBeam.front().m_pPath;
			m_vMainRoute = RebuildPath(pPartial);
		}
	}

	if(m_vChallengeRoute.empty())
		BuildChallengeRoute(nullptr);
	m_SelectedRoute = RouteCount() > 0 ? std::clamp(PreviousSelection, 0, RouteCount() - 1) : 0;
	m_FinishedSignal = true;
}

void CFenbotPlanner::FinishDepth()
{
	if(!m_vSolutions.empty())
	{
		FinishSearch(true);
		return;
	}

	std::stable_sort(m_vNext.begin(), m_vNext.end(), [](const SNode &A, const SNode &B) {
		return A.m_Score < B.m_Score;
	});

	std::unordered_set<uint64_t> SeenStates;
	SeenStates.reserve(m_vNext.size());
	std::vector<SNode> NextBeam;
	NextBeam.reserve((size_t)m_BeamWidth);
	for(SNode &Candidate : m_vNext)
	{
		if(NextBeam.size() >= (size_t)m_BeamWidth)
			break;
		if(!SeenStates.insert(Candidate.m_StateHash).second)
			continue;
		NextBeam.push_back(std::move(Candidate));
	}
	m_vNext.clear();

	if(m_ExpandedNodes >= m_NodeLimit || m_Depth + 1 >= m_Horizon || NextBeam.empty())
	{
		m_vBeam = std::move(NextBeam);
		FinishSearch(false);
		return;
	}

	m_vBeam = std::move(NextBeam);
	++m_Depth;
	m_ParentIndex = 0;
	m_ActionIndex = 0;
	m_ActionsReady = false;

	// Publish different partial prefixes after every completed search layer.
	if(!m_vPartialOptions.empty())
	{
		const int PreviousSelection = m_SelectedRoute;
		m_vMainRoute = RebuildPath(m_vPartialOptions.front().m_pPath);
		m_vChallengeRoute.clear();
		if(m_vPartialOptions.size() > 1)
		{
			const std::vector<SFenbotFrame> Alternative = RebuildPath(m_vPartialOptions[1].m_pPath);
			BuildChallengeRoute(&Alternative);
		}
		if(m_vChallengeRoute.empty())
			BuildChallengeRoute(nullptr);
		m_SelectedRoute = RouteCount() > 0 ? std::clamp(PreviousSelection, 0, RouteCount() - 1) : 0;
	}
	else if(m_pBestPartial)
	{
		const int PreviousSelection = m_SelectedRoute;
		m_vMainRoute = RebuildPath(m_pBestPartial);
		BuildChallengeRoute(nullptr);
		m_SelectedRoute = RouteCount() > 0 ? std::clamp(PreviousSelection, 0, RouteCount() - 1) : 0;
	}
}

bool CFenbotPlanner::BeginSearch(CGameWorld &Source, int ClientId, int GoalMode, vec2 RequestedGoal, int SearchMode)
{
	Clear();
	if(!Source.Collision() || !Source.GetCharacterById(ClientId))
		return false;

	m_GoalMode = std::clamp(GoalMode, 0, 2);
	m_Goal = RequestedGoal;
	if(m_GoalMode == 0 && !FindFinish(Source, ClientId, m_Goal))
		return false;
	if(m_GoalMode == 2)
	{
		m_Goal.x = std::floor(m_Goal.x / FENBOT_TILE_SIZE) * FENBOT_TILE_SIZE + 16.0f;
		m_Goal.y = std::floor(m_Goal.y / FENBOT_TILE_SIZE) * FENBOT_TILE_SIZE + 16.0f;
	}

	m_SearchMode = std::clamp(SearchMode, 0, 2);
	m_BeamWidth = m_SearchMode == 0 ? 12 : m_SearchMode == 1 ? 32 : 56;
	m_Horizon = m_SearchMode == 0 ? 80 : m_SearchMode == 1 ? 150 : 220;
	m_NodeLimit = m_SearchMode == 0 ? 6000 : m_SearchMode == 1 ? 40000 : 120000;

	SNode Root;
	Root.m_pWorld = std::make_unique<CGameWorld>();
	MacroPractice::CopyWorldDetached(*Root.m_pWorld, Source);
	Root.m_pWorld->m_LocalClientId = ClientId;
	if(!IsSafe(*Root.m_pWorld, ClientId))
		return false;
	Root.m_Score = Score(*Root.m_pWorld, ClientId, 0);
	Root.m_StateHash = StateHash(*Root.m_pWorld, ClientId, -1);
	m_BestPartialScore = Root.m_Score;
	m_vBeam.push_back(std::move(Root));
	m_Searching = true;
	return true;
}

bool CFenbotPlanner::AdvanceSearch()
{
	if(!m_Searching)
		return false;

	const int64_t Deadline = time_get() + std::max<int64_t>(1, time_freq() * FENBOT_SLICE_MICROSECONDS / 1000000);
	while(m_Searching && time_get() < Deadline)
	{
		if(m_ParentIndex >= m_vBeam.size())
		{
			FinishDepth();
			continue;
		}

		SNode &Parent = m_vBeam[m_ParentIndex];
		CCharacter *pParentCharacter = Parent.m_pWorld ? Parent.m_pWorld->GetCharacterById(Parent.m_pWorld->m_LocalClientId) : nullptr;
		if(!pParentCharacter)
		{
			++m_ParentIndex;
			m_ActionsReady = false;
			continue;
		}
		if(!m_ActionsReady)
			BuildActions(*pParentCharacter);
		if(m_ActionIndex >= m_vCurrentActions.size())
		{
			++m_ParentIndex;
			m_ActionIndex = 0;
			m_ActionsReady = false;
			continue;
		}

		const SAction Action = m_vCurrentActions[m_ActionIndex++];
		SNode Child;
		Child.m_pWorld = std::make_unique<CGameWorld>();
		MacroPractice::CopyWorldDetached(*Child.m_pWorld, *Parent.m_pWorld);
		Child.m_pWorld->m_LocalClientId = Parent.m_pWorld->m_LocalClientId;
		const int ClientId = Child.m_pWorld->m_LocalClientId;
		CCharacter *pCharacter = Child.m_pWorld->GetCharacterById(ClientId);
		if(!pCharacter)
			continue;

		const CCharacterCore Before = pCharacter->GetCore();
		const int BeforeWeapon = pCharacter->GetActiveWeapon();
		const int BeforeAttackTick = pCharacter->GetAttackTick();
		const int BeforeFreezeTime = pCharacter->m_FreezeTime;
		const bool BeforeFrozen = pCharacter->m_FrozenLastTick;
		CNetObj_PlayerInput Input = pCharacter->GetInput();
		Input.m_PlayerFlags = PLAYERFLAG_PLAYING;
		Input.m_Direction = Action.m_Direction;
		Input.m_Jump = Action.m_Jump;
		Input.m_Hook = Action.m_Hook;
		Input.m_WantedWeapon = Action.m_Weapon >= 0 ? Action.m_Weapon + 1 : 0;

		vec2 Aim = m_Goal - Before.m_Pos;
		static const vec2 aAimDirections[] = {
			vec2(0.0f, -1.0f),
			vec2(0.70710678f, -0.70710678f),
			vec2(1.0f, 0.0f),
			vec2(0.70710678f, 0.70710678f),
			vec2(0.0f, 1.0f),
			vec2(-0.70710678f, 0.70710678f),
			vec2(-1.0f, 0.0f),
			vec2(-0.70710678f, -0.70710678f),
		};
		if(Action.m_AimMode >= 1 && Action.m_AimMode <= 8)
			Aim = aAimDirections[Action.m_AimMode - 1];
		else if(Action.m_AimMode == 9)
			Aim *= -1.0f;
		if(length(Aim) < 0.01f)
			Aim = vec2(1.0f, 0.0f);
		Aim = normalize(Aim) * 1000.0f;
		Input.m_TargetX = round_to_int(Aim.x);
		Input.m_TargetY = round_to_int(Aim.y);

		int FireState = Input.m_Fire & INPUT_STATE_MASK;
		if(Action.m_Fire)
		{
			if(!(FireState & 1))
				++FireState;
		}
		else if(FireState & 1)
			++FireState;
		Input.m_Fire = FireState & INPUT_STATE_MASK;

		pCharacter->OnPredictedInput(&Input);
		pCharacter->OnDirectInput(&Input);
		++Child.m_pWorld->m_GameTick;
		Child.m_pWorld->Tick();
		++m_ExpandedNodes;

		pCharacter = Child.m_pWorld->GetCharacterById(ClientId);
		if(!pCharacter || !IsSafe(*Child.m_pWorld, ClientId))
			continue;

		SFenbotFrame Frame;
		CaptureFrame(Frame, *pCharacter, Input, Child.m_pWorld->m_GameTick, Before, BeforeWeapon, BeforeAttackTick, BeforeFreezeTime, BeforeFrozen);
		Child.m_pPath = std::make_shared<SPathLink>(SPathLink{Parent.m_pPath, Frame});
		Child.m_FirstAction = m_Depth == 0 ? ActionSignature(Action) : Parent.m_FirstAction;
		Child.m_Score = Score(*Child.m_pWorld, ClientId, m_Depth + 1);
		Child.m_StateHash = StateHash(*Child.m_pWorld, ClientId, Child.m_FirstAction);
		RememberPartial(Child);

		if(Child.m_Score < m_BestPartialScore)
		{
			m_BestPartialScore = Child.m_Score;
			m_pBestPartial = Child.m_pPath;
		}
		if(IsGoal(*Child.m_pWorld, ClientId))
		{
			const bool DuplicateFirstAction = std::any_of(m_vSolutions.begin(), m_vSolutions.end(), [&](const SSolution &Solution) {
				return Solution.m_FirstAction == Child.m_FirstAction;
			});
			if(!DuplicateFirstAction)
				m_vSolutions.push_back({Child.m_pPath, Child.m_Score, Child.m_FirstAction});
			continue;
		}
		m_vNext.push_back(std::move(Child));

		if(m_ExpandedNodes >= m_NodeLimit)
		{
			m_ParentIndex = m_vBeam.size();
			break;
		}
	}
	return TakeFinished();
}

bool CFenbotPlanner::SelectRoute(int Index)
{
	if(Index < 0 || Index >= RouteCount())
		return false;
	m_SelectedRoute = Index;
	return true;
}

const std::vector<SFenbotFrame> &CFenbotPlanner::Route(int Index) const
{
	static const std::vector<SFenbotFrame> s_vEmpty;
	if(Index == 0)
		return m_vMainRoute;
	if(Index == 1)
		return m_vChallengeRoute;
	return s_vEmpty;
}
