#include "fenbot_planner.h"

#include <base/vmath.h>

#include <game/client/prediction/entities/character.h>
#include <game/client/prediction/gameworld.h>
#include <game/collision.h>
#include <game/mapitems.h>

#include <algorithm>
#include <cmath>
#include <limits>

namespace
{
	constexpr std::int32_t TILE_SIZE = 32;
	constexpr std::uint64_t MAX_COLLISION_CELLS = 4'000'000;
	constexpr std::uint32_t FLAG_SOLO = 1U << 0;
	constexpr std::uint32_t FLAG_JETPACK = 1U << 1;
	constexpr std::uint32_t FLAG_COLLISION_DISABLED = 1U << 2;
	constexpr std::uint32_t FLAG_ENDLESS_HOOK = 1U << 3;
	constexpr std::uint32_t FLAG_ENDLESS_JUMP = 1U << 4;
	constexpr std::uint32_t FLAG_HAMMER_HIT_DISABLED = 1U << 5;
	constexpr std::uint32_t FLAG_SHOTGUN_HIT_DISABLED = 1U << 6;
	constexpr std::uint32_t FLAG_GRENADE_HIT_DISABLED = 1U << 7;
	constexpr std::uint32_t FLAG_LASER_HIT_DISABLED = 1U << 8;
	constexpr std::uint32_t FLAG_HOOK_HIT_DISABLED = 1U << 9;
	constexpr std::uint32_t FLAG_SUPER = 1U << 10;
	constexpr std::uint32_t FLAG_INVINCIBLE = 1U << 11;
	constexpr std::uint32_t FLAG_TELEGUN_GUN = 1U << 12;
	constexpr std::uint32_t FLAG_TELEGUN_GRENADE = 1U << 13;
	constexpr std::uint32_t FLAG_TELEGUN_LASER = 1U << 14;
	constexpr std::uint32_t FLAG_DEEP_FROZEN = 1U << 15;
	constexpr std::uint32_t FLAG_LIVE_FROZEN = 1U << 16;
	constexpr std::uint32_t FLAG_IN_FREEZE = 1U << 17;
}

void CFenbotPlanner::Clear()
{
	m_NodeCount = 0;
	m_OpenSize = 0;
	m_ExpandingNode = INVALID_NODE;
	m_BestPartialNode = INVALID_NODE;
	m_SolutionNode = INVALID_NODE;
	m_ExpandedNodes = 0;
	m_ActionIndex = 0;
	m_GuideSegmentCount = 0;
	m_ClientId = -1;
	m_SearchMode = 1;
	m_OperationsPerTick = 128;
	m_Horizon = 128;
	m_GoalMode = 0;
	m_SelectedRoute = 0;
	m_BestHeuristic = std::numeric_limits<float>::max();
	m_Goal = vec2(0.0f, 0.0f);
	m_pCollision = nullptr;
	m_NoWeakHookAndBounce = false;
	m_PredictDDRace = false;
	m_Searching = false;
	m_Solved = false;
	m_FinishedSignal = false;
	m_GoalValid = false;
	m_vInitialSwitchers.clear();
	m_vHazardTiles.clear();
	m_vMainRoute.clear();
	m_vChallengeRoute.clear();
	m_vRebuildScratch.clear();
}

void CFenbotPlanner::CancelSearch()
{
	m_Searching = false;
	m_OpenSize = 0;
	m_ExpandingNode = INVALID_NODE;
	m_ActionIndex = 0;
	m_FinishedSignal = false;
}

bool CFenbotPlanner::TakeFinished()
{
	const bool Finished = m_FinishedSignal;
	m_FinishedSignal = false;
	return Finished;
}

void CFenbotPlanner::BuildActions()
{
	std::size_t Index = 0;
	for(int Direction : {-1, 0, 1})
	{
		for(int Jump = 0; Jump <= 1; ++Jump)
		{
			for(int Hook = 0; Hook <= 1; ++Hook)
			{
				m_aActions[Index++] = {Direction, Jump, Hook};
			}
		}
	}
}

void CFenbotPlanner::CaptureState(SCoreState &State) const
{
	m_SimCore.Write(&State.m_Core);
	State.m_Input = m_SimCore.m_Input;
	State.m_Position = m_SimCore.m_Pos;
	State.m_Velocity = m_SimCore.m_Vel;
	State.m_HookPosition = m_SimCore.m_HookPos;
	State.m_HookDirection = m_SimCore.m_HookDir;
	State.m_HookTeleBase = m_SimCore.m_HookTeleBase;
	State.m_Jumps = m_SimCore.m_Jumps;
	State.m_JumpedTotal = m_SimCore.m_JumpedTotal;
	State.m_ActiveWeapon = m_SimCore.m_ActiveWeapon;
	State.m_FreezeStart = m_SimCore.m_FreezeStart;
	State.m_FreezeEnd = m_SimCore.m_FreezeEnd;
	State.m_TriggeredEvents = m_SimCore.m_TriggeredEvents;
	State.m_Colliding = m_SimCore.m_Colliding;
	State.m_Flags = 0;
	State.m_Flags |= m_SimCore.m_Solo ? FLAG_SOLO : 0;
	State.m_Flags |= m_SimCore.m_Jetpack ? FLAG_JETPACK : 0;
	State.m_Flags |= m_SimCore.m_CollisionDisabled ? FLAG_COLLISION_DISABLED : 0;
	State.m_Flags |= m_SimCore.m_EndlessHook ? FLAG_ENDLESS_HOOK : 0;
	State.m_Flags |= m_SimCore.m_EndlessJump ? FLAG_ENDLESS_JUMP : 0;
	State.m_Flags |= m_SimCore.m_HammerHitDisabled ? FLAG_HAMMER_HIT_DISABLED : 0;
	State.m_Flags |= m_SimCore.m_ShotgunHitDisabled ? FLAG_SHOTGUN_HIT_DISABLED : 0;
	State.m_Flags |= m_SimCore.m_GrenadeHitDisabled ? FLAG_GRENADE_HIT_DISABLED : 0;
	State.m_Flags |= m_SimCore.m_LaserHitDisabled ? FLAG_LASER_HIT_DISABLED : 0;
	State.m_Flags |= m_SimCore.m_HookHitDisabled ? FLAG_HOOK_HIT_DISABLED : 0;
	State.m_Flags |= m_SimCore.m_Super ? FLAG_SUPER : 0;
	State.m_Flags |= m_SimCore.m_Invincible ? FLAG_INVINCIBLE : 0;
	State.m_Flags |= m_SimCore.m_HasTelegunGun ? FLAG_TELEGUN_GUN : 0;
	State.m_Flags |= m_SimCore.m_HasTelegunGrenade ? FLAG_TELEGUN_GRENADE : 0;
	State.m_Flags |= m_SimCore.m_HasTelegunLaser ? FLAG_TELEGUN_LASER : 0;
	State.m_Flags |= m_SimCore.m_DeepFrozen ? FLAG_DEEP_FROZEN : 0;
	State.m_Flags |= m_SimCore.m_LiveFrozen ? FLAG_LIVE_FROZEN : 0;
	State.m_Flags |= m_SimCore.m_IsInFreeze ? FLAG_IN_FREEZE : 0;
	State.m_NewHook = m_SimCore.m_NewHook;
	State.m_LeftWall = m_SimCore.m_LeftWall;
	for(int Weapon = 0; Weapon < NUM_WEAPONS; ++Weapon)
	{
		State.m_aWeaponAmmo[Weapon] = m_SimCore.m_aWeapons[Weapon].m_Ammo;
		State.m_aWeaponGot[Weapon] = m_SimCore.m_aWeapons[Weapon].m_Got ? 1 : 0;
	}
}

void CFenbotPlanner::RestoreState(const SCoreState &State)
{
	// A FenBot search branch contains one simulated tee only. Player-hook
	// attachments are therefore intentionally detached at each branch restore.
	m_SimCore.SetHookedPlayer(-1);
	m_SimCore.m_AttachedPlayers.clear();
	m_SimCore.Read(&State.m_Core);
	m_SimCore.m_Pos = State.m_Position;
	m_SimCore.m_Vel = State.m_Velocity;
	m_SimCore.m_HookPos = State.m_HookPosition;
	m_SimCore.m_HookDir = State.m_HookDirection;
	m_SimCore.m_Input = State.m_Input;
	m_SimCore.m_HookTeleBase = State.m_HookTeleBase;
	m_SimCore.m_Jumps = State.m_Jumps;
	m_SimCore.m_JumpedTotal = State.m_JumpedTotal;
	m_SimCore.m_ActiveWeapon = State.m_ActiveWeapon;
	m_SimCore.m_FreezeStart = State.m_FreezeStart;
	m_SimCore.m_FreezeEnd = State.m_FreezeEnd;
	m_SimCore.m_TriggeredEvents = State.m_TriggeredEvents;
	m_SimCore.m_Colliding = State.m_Colliding;
	m_SimCore.m_Solo = (State.m_Flags & FLAG_SOLO) != 0;
	m_SimCore.m_Jetpack = (State.m_Flags & FLAG_JETPACK) != 0;
	m_SimCore.m_CollisionDisabled = (State.m_Flags & FLAG_COLLISION_DISABLED) != 0;
	m_SimCore.m_EndlessHook = (State.m_Flags & FLAG_ENDLESS_HOOK) != 0;
	m_SimCore.m_EndlessJump = (State.m_Flags & FLAG_ENDLESS_JUMP) != 0;
	m_SimCore.m_HammerHitDisabled = (State.m_Flags & FLAG_HAMMER_HIT_DISABLED) != 0;
	m_SimCore.m_ShotgunHitDisabled = (State.m_Flags & FLAG_SHOTGUN_HIT_DISABLED) != 0;
	m_SimCore.m_GrenadeHitDisabled = (State.m_Flags & FLAG_GRENADE_HIT_DISABLED) != 0;
	m_SimCore.m_LaserHitDisabled = (State.m_Flags & FLAG_LASER_HIT_DISABLED) != 0;
	m_SimCore.m_HookHitDisabled = (State.m_Flags & FLAG_HOOK_HIT_DISABLED) != 0;
	m_SimCore.m_Super = (State.m_Flags & FLAG_SUPER) != 0;
	m_SimCore.m_Invincible = (State.m_Flags & FLAG_INVINCIBLE) != 0;
	m_SimCore.m_HasTelegunGun = (State.m_Flags & FLAG_TELEGUN_GUN) != 0;
	m_SimCore.m_HasTelegunGrenade = (State.m_Flags & FLAG_TELEGUN_GRENADE) != 0;
	m_SimCore.m_HasTelegunLaser = (State.m_Flags & FLAG_TELEGUN_LASER) != 0;
	m_SimCore.m_DeepFrozen = (State.m_Flags & FLAG_DEEP_FROZEN) != 0;
	m_SimCore.m_LiveFrozen = (State.m_Flags & FLAG_LIVE_FROZEN) != 0;
	m_SimCore.m_IsInFreeze = (State.m_Flags & FLAG_IN_FREEZE) != 0;
	m_SimCore.m_NewHook = State.m_NewHook;
	m_SimCore.m_LeftWall = State.m_LeftWall;
	for(int Weapon = 0; Weapon < NUM_WEAPONS; ++Weapon)
	{
		m_SimCore.m_aWeapons[Weapon].m_Ammo = State.m_aWeaponAmmo[Weapon];
		m_SimCore.m_aWeapons[Weapon].m_Got = State.m_aWeaponGot[Weapon] != 0;
	}
	m_SimCore.m_Tuning = m_SimTuning;
}

int CFenbotPlanner::SearchTick(std::uint32_t Depth) const
{
	const std::int64_t Tick = (std::int64_t)m_SearchStartTick + Depth;
	return (int)std::clamp<std::int64_t>(Tick, 0, std::numeric_limits<int>::max());
}

void CFenbotPlanner::RestoreSwitchers(std::uint32_t Depth)
{
	const std::size_t Count = m_vInitialSwitchers.size();
	if(m_SimWorld.m_vSwitchers.size() != Count)
		m_SimWorld.m_vSwitchers.resize(Count);
	std::copy(m_vInitialSwitchers.begin(), m_vInitialSwitchers.end(), m_SimWorld.m_vSwitchers.begin());

	const int Tick = SearchTick(Depth);
	for(SSwitchers &Switcher : m_SimWorld.m_vSwitchers)
	{
		for(int Team = 0; Team < NUM_DDRACE_TEAMS; ++Team)
		{
			if(Switcher.m_aEndTick[Team] <= Tick && Switcher.m_aType[Team] == TILE_SWITCHTIMEDOPEN)
			{
				Switcher.m_aStatus[Team] = false;
				Switcher.m_aEndTick[Team] = 0;
				Switcher.m_aType[Team] = TILE_SWITCHCLOSE;
			}
			else if(Switcher.m_aEndTick[Team] <= Tick && Switcher.m_aType[Team] == TILE_SWITCHTIMEDCLOSE)
			{
				Switcher.m_aStatus[Team] = true;
				Switcher.m_aEndTick[Team] = 0;
				Switcher.m_aType[Team] = TILE_SWITCHOPEN;
			}
		}
	}
}

void CFenbotPlanner::SimulateAction(const SNode &Parent, const SAction &Action, CNetObj_PlayerInput &Input)
{
	RestoreState(Parent.m_State);
	RestoreSwitchers(Parent.m_Depth);

	Input = {};
	Input.m_PlayerFlags = PLAYERFLAG_PLAYING;
	Input.m_Direction = Action.m_Direction;
	Input.m_Jump = Action.m_Jump;
	Input.m_Hook = Action.m_Hook;

	vec2 Aim = m_Goal - m_SimCore.m_Pos;
	if(length(Aim) < 0.01f)
		Aim = vec2(1.0f, 0.0f);
	Aim = normalize(Aim) * 1000.0f;
	Input.m_TargetX = round_to_int(Aim.x);
	Input.m_TargetY = round_to_int(Aim.y);
	if(Input.m_TargetX == 0 && Input.m_TargetY == 0)
		Input.m_TargetX = 1;

	m_SimCore.m_Input = Input;
	m_SimCore.Tick(true, !m_NoWeakHookAndBounce);
	if(m_NoWeakHookAndBounce)
		m_SimCore.TickDeferred();

	// Mirror the deterministic jump-state portion of CCharacter::DDRacePostCoreTick.
	// Special tile actions are filtered by the cached map mask below.
	if(m_PredictDDRace)
	{
		if(m_SimCore.m_EndlessHook)
			m_SimCore.m_HookTick = 0;

		if(m_SimCore.m_Jumps == -1 || m_SimCore.m_Jumps == 0)
			m_SimCore.m_Jumped |= 2;
		else if(m_SimCore.m_Jumps == 1 && m_SimCore.m_Jumped > 0)
			m_SimCore.m_Jumped |= 2;
		else if(m_SimCore.m_JumpedTotal < m_SimCore.m_Jumps - 1 && m_SimCore.m_Jumped > 1)
			m_SimCore.m_Jumped = 1;

		if((m_SimCore.m_Super || m_SimCore.m_EndlessJump) && m_SimCore.m_Jumped > 1)
			m_SimCore.m_Jumped = 1;
	}

	m_SimCore.Move();
	m_SimCore.Quantize();
}

bool CFenbotPlanner::IsHazardAt(vec2 Position) const
{
	if(!m_pCollision)
		return true;
	const int Index = m_pCollision->GetPureMapIndex(Position);
	return Index < 0 || (std::size_t)Index >= m_vHazardTiles.size() || m_vHazardTiles[Index] != 0;
}

bool CFenbotPlanner::IsSafe() const
{
	if(!m_pCollision || m_SimCore.m_DeepFrozen || m_SimCore.m_LiveFrozen || m_SimCore.m_IsInFreeze)
		return false;

	const vec2 Position = m_SimCore.m_Pos;
	const float Radius = CCharacterCore::PhysicalSize();
	const float Diagonal = Radius * 0.70710678f;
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
		if(IsHazardAt(Check))
			return false;
	}
	return true;
}

bool CFenbotPlanner::IsGoal() const
{
	if(!m_pCollision)
		return false;

	const vec2 Position = m_SimCore.m_Pos;
	if(m_GoalMode == 2)
	{
		const int CurrentTile = m_pCollision->GetPureMapIndex(Position);
		const int TargetTile = m_pCollision->GetPureMapIndex(m_Goal);
		return CurrentTile == TargetTile && distance(Position, m_Goal) <= 24.0f;
	}
	return distance(Position, m_Goal) <= (m_GoalMode == 0 ? 22.0f : 26.0f);
}

float CFenbotPlanner::EstimateRemainingTicks() const
{
	const vec2 ToGoal = m_Goal - m_SimCore.m_Pos;
	const float Distance = length(ToGoal);
	if(Distance <= 0.01f)
		return 0.0f;

	const float Speed = length(m_SimCore.m_Vel);
	float EffectiveSpeed = 10.0f;
	if(Speed > 0.01f)
	{
		const float Alignment = dot(normalize(ToGoal), normalize(m_SimCore.m_Vel));
		EffectiveSpeed = std::clamp(10.0f + Speed * std::max(0.0f, Alignment), 8.0f, 26.0f);
	}
	const float TravelEstimate = Distance / EffectiveSpeed;
	const float ReverseAlignment = -dot(normalize(ToGoal), normalize(m_SimCore.m_Vel));
	const float ReversePenalty = Speed > 1.0f ? std::max(0.0f, ReverseAlignment) * 1.35f : 0.0f;
	const float HookPenalty = m_SimCore.m_HookState == HOOK_GRABBED ? 0.0f : 0.12f;
	float GuidePenalty = 0.0f;
	if(m_GuideSegmentCount > 0)
	{
		float ClosestDistanceSquared = std::numeric_limits<float>::max();
		for(std::uint32_t Index = 0; Index < m_GuideSegmentCount; ++Index)
		{
			const SGuideSegment &Segment = m_aGuideSegments[Index];
			const vec2 Delta = Segment.m_To - Segment.m_From;
			const float LengthSquared = dot(Delta, Delta);
			float Along = 0.0f;
			if(LengthSquared > 0.001f)
				Along = std::clamp(dot(m_SimCore.m_Pos - Segment.m_From, Delta) / LengthSquared, 0.0f, 1.0f);
			const vec2 Offset = m_SimCore.m_Pos - (Segment.m_From + Delta * Along);
			ClosestDistanceSquared = std::min(ClosestDistanceSquared, dot(Offset, Offset));
		}
		GuidePenalty = std::min(std::sqrt(ClosestDistanceSquared) * 0.018f, 24.0f);
	}
	return TravelEstimate + ReversePenalty + HookPenalty + GuidePenalty;
}

std::uint64_t CFenbotPlanner::StateHash(const SCoreState &State, int FirstAction, std::uint32_t Depth) const
{
	std::uint64_t Hash = 0x9e3779b97f4a7c15ULL;
	auto Mix = [&Hash](std::uint64_t Value) {
		Hash ^= Value + 0x9e3779b97f4a7c15ULL + (Hash << 6) + (Hash >> 2);
	};
	const CNetObj_CharacterCore &Core = State.m_Core;
	Mix((std::uint32_t)round_to_int(State.m_Position.x * 4.0f));
	Mix((std::uint32_t)round_to_int(State.m_Position.y * 4.0f));
	Mix((std::uint32_t)round_to_int(State.m_Velocity.x * 64.0f));
	Mix((std::uint32_t)round_to_int(State.m_Velocity.y * 64.0f));
	Mix((std::uint32_t)round_to_int(State.m_HookPosition.x * 4.0f));
	Mix((std::uint32_t)round_to_int(State.m_HookPosition.y * 4.0f));
	Mix((std::uint32_t)round_to_int(State.m_HookDirection.x * 1024.0f));
	Mix((std::uint32_t)round_to_int(State.m_HookDirection.y * 1024.0f));
	Mix((std::uint32_t)round_to_int(State.m_HookTeleBase.x * 4.0f));
	Mix((std::uint32_t)round_to_int(State.m_HookTeleBase.y * 4.0f));
	Mix((std::uint32_t)State.m_ActiveWeapon);
	Mix((std::uint32_t)State.m_FreezeStart);
	Mix((std::uint32_t)State.m_FreezeEnd);
	for(int Weapon = 0; Weapon < NUM_WEAPONS; ++Weapon)
	{
		Mix((std::uint32_t)State.m_aWeaponAmmo[Weapon]);
		Mix((std::uint32_t)State.m_aWeaponGot[Weapon]);
	}
	Mix((std::uint32_t)round_to_int(Core.m_X / 4.0f));
	Mix((std::uint32_t)round_to_int(Core.m_Y / 4.0f));
	Mix((std::uint32_t)round_to_int(Core.m_VelX / 512.0f));
	Mix((std::uint32_t)round_to_int(Core.m_VelY / 512.0f));
	Mix((std::uint32_t)Core.m_HookState);
	Mix((std::uint32_t)Core.m_HookTick);
	Mix((std::uint32_t)(Core.m_HookedPlayer + 1));
	Mix((std::uint32_t)round_to_int(Core.m_HookX / 8.0f));
	Mix((std::uint32_t)round_to_int(Core.m_HookY / 8.0f));
	Mix((std::uint32_t)Core.m_Jumped);
	Mix((std::uint32_t)Core.m_Direction);
	Mix((std::uint32_t)State.m_Jumps);
	Mix((std::uint32_t)State.m_JumpedTotal);
	Mix((std::uint32_t)State.m_NewHook);
	Mix((std::uint32_t)State.m_Input.m_Direction);
	Mix((std::uint32_t)State.m_Input.m_Jump);
	Mix((std::uint32_t)State.m_Input.m_Hook);
	Mix((std::uint32_t)State.m_Input.m_Fire);
	Mix((std::uint32_t)State.m_Input.m_WantedWeapon);
	Mix((std::uint32_t)State.m_Input.m_NextWeapon);
	Mix((std::uint32_t)State.m_Input.m_PrevWeapon);
	Mix((std::uint32_t)State.m_Input.m_TargetX);
	Mix((std::uint32_t)State.m_Input.m_TargetY);
	Mix((std::uint32_t)State.m_Flags);
	Mix((std::uint32_t)round_to_int(State.m_HookTeleBase.x / 8.0f));
	Mix((std::uint32_t)round_to_int(State.m_HookTeleBase.y / 8.0f));
	Mix((std::uint32_t)FirstAction);
	Mix(Depth);
	return Hash;
}

int CFenbotPlanner::FindHashSlot(std::uint64_t Hash) const
{
	const std::size_t Mask = HASH_CAPACITY - 1;
	std::size_t Slot = (std::size_t)Hash & Mask;
	for(std::size_t Probe = 0; Probe < HASH_CAPACITY; ++Probe)
	{
		const SHashEntry &Entry = m_aVisited[Slot];
		if(Entry.m_Generation != m_SearchGeneration || Entry.m_Hash == Hash)
			return (int)Slot;
		Slot = (Slot + 1) & Mask;
	}
	return -1;
}

bool CFenbotPlanner::IsBetterNode(std::uint32_t Left, std::uint32_t Right) const
{
	const SNode &A = m_aNodes[Left];
	const SNode &B = m_aNodes[Right];
	const float ScoreA = A.m_Cost + A.m_Heuristic;
	const float ScoreB = B.m_Cost + B.m_Heuristic;
	if(ScoreA != ScoreB)
		return ScoreA < ScoreB;
	if(A.m_Heuristic != B.m_Heuristic)
		return A.m_Heuristic < B.m_Heuristic;
	if(A.m_Hash != B.m_Hash)
		return A.m_Hash < B.m_Hash;
	return Left < Right;
}

void CFenbotPlanner::HeapPush(std::uint32_t Node)
{
	if(m_OpenSize >= m_aOpenHeap.size())
		return;
	std::uint32_t Index = m_OpenSize++;
	while(Index > 0)
	{
		const std::uint32_t Parent = (Index - 1) / 2;
		if(!IsBetterNode(Node, m_aOpenHeap[Parent]))
			break;
		m_aOpenHeap[Index] = m_aOpenHeap[Parent];
		Index = Parent;
	}
	m_aOpenHeap[Index] = Node;
}

std::uint32_t CFenbotPlanner::HeapPop()
{
	if(m_OpenSize == 0)
		return INVALID_NODE;

	const std::uint32_t Result = m_aOpenHeap[0];
	const std::uint32_t Last = m_aOpenHeap[--m_OpenSize];
	if(m_OpenSize == 0)
		return Result;

	std::uint32_t Index = 0;
	while(true)
	{
		const std::uint32_t Left = Index * 2 + 1;
		const std::uint32_t Right = Left + 1;
		if(Left >= m_OpenSize)
			break;
		std::uint32_t Best = Left;
		if(Right < m_OpenSize && IsBetterNode(m_aOpenHeap[Right], m_aOpenHeap[Left]))
			Best = Right;
		if(!IsBetterNode(m_aOpenHeap[Best], Last))
			break;
		m_aOpenHeap[Index] = m_aOpenHeap[Best];
		Index = Best;
	}
	m_aOpenHeap[Index] = Last;
	return Result;
}

std::uint32_t CFenbotPlanner::FirstActionSignature(const SAction &Action)
{
	const std::uint32_t Direction = (std::uint32_t)(Action.m_Direction + 1) & 3U;
	return Direction | ((std::uint32_t)Action.m_Jump << 2) | ((std::uint32_t)Action.m_Hook << 3);
}

void CFenbotPlanner::BuildRoute(std::uint32_t EndNode)
{
	m_vMainRoute.clear();
	m_vChallengeRoute.clear();
	m_vRebuildScratch.clear();
	if(EndNode == INVALID_NODE || EndNode >= m_NodeCount)
		return;

	std::uint32_t Current = EndNode;
	while(Current != INVALID_NODE && Current < m_NodeCount && m_vRebuildScratch.size() < MAX_ROUTE_FRAMES)
	{
		const SNode &Node = m_aNodes[Current];
		if(Node.m_Parent == INVALID_NODE)
			break;

		const SNode &Parent = m_aNodes[Node.m_Parent];
		SFenbotFrame Frame{};
		Frame.m_Input = Node.m_Input;
		Frame.m_PreCore = Parent.m_State.m_Core;
		Frame.m_Core = Node.m_State.m_Core;
		Frame.m_PrePosition = Parent.m_State.m_Position;
		Frame.m_PreVelocity = Parent.m_State.m_Velocity;
		Frame.m_Position = Node.m_State.m_Position;
		Frame.m_Velocity = Node.m_State.m_Velocity;
		Frame.m_Tick = SearchTick(Node.m_Depth);
		Frame.m_PreWeapon = Parent.m_State.m_ActiveWeapon;
		Frame.m_Weapon = Node.m_State.m_ActiveWeapon;
		Frame.m_PreFreezeTime = 0;
		Frame.m_FreezeTime = 0;
		Frame.m_PreFrozenLastTick = 0;
		Frame.m_FrozenLastTick = 0;
		std::copy(std::begin(Parent.m_State.m_aWeaponAmmo), std::end(Parent.m_State.m_aWeaponAmmo), std::begin(Frame.m_aPreWeaponAmmo));
		std::copy(std::begin(Node.m_State.m_aWeaponAmmo), std::end(Node.m_State.m_aWeaponAmmo), std::begin(Frame.m_aWeaponAmmo));
		std::copy(std::begin(Node.m_State.m_aWeaponGot), std::end(Node.m_State.m_aWeaponGot), std::begin(Frame.m_aWeaponGot));
		static_cast<CNetObj_CharacterCore &>(Frame.m_Character) = Frame.m_Core;
		Frame.m_Character.m_Weapon = Frame.m_Weapon;
		Frame.m_Character.m_AttackTick = Frame.m_AttackTick;
		Frame.m_Character.m_Tick = Frame.m_Tick;
		Frame.m_Character.m_X = (int)Frame.m_Position.x;
		Frame.m_Character.m_Y = (int)Frame.m_Position.y;
		m_vRebuildScratch.push_back(Frame);
		Current = Node.m_Parent;
	}

	std::reverse(m_vRebuildScratch.begin(), m_vRebuildScratch.end());
	m_vMainRoute.assign(m_vRebuildScratch.begin(), m_vRebuildScratch.end());
	BuildChallengeRoute();
	m_SelectedRoute = RouteCount() > 0 ? std::clamp(m_SelectedRoute, 0, RouteCount() - 1) : 0;
}

void CFenbotPlanner::BuildChallengeRoute()
{
	m_vChallengeRoute.clear();
	if(m_vMainRoute.size() < 2)
		return;

	std::size_t HardPoint = 0;
	float HighestDifficulty = -1.0f;
	for(std::size_t Index = 0; Index < m_vMainRoute.size(); ++Index)
	{
		const SFenbotFrame &Frame = m_vMainRoute[Index];
		float Difficulty = (Frame.m_Input.m_Hook ? 2.5f : 0.0f) + (Frame.m_Input.m_Jump ? 2.0f : 0.0f);
		if(Index > 0)
		{
			const vec2 PreviousVelocity = m_vMainRoute[Index - 1].m_Velocity;
			const vec2 CurrentVelocity = Frame.m_Velocity;
			const float PreviousSpeed = length(PreviousVelocity);
			const float CurrentSpeed = length(CurrentVelocity);
			if(PreviousSpeed > 1.0f && CurrentSpeed > 1.0f)
				Difficulty += (1.0f - dot(normalize(PreviousVelocity), normalize(CurrentVelocity))) * 2.5f;
			Difficulty += std::min(std::abs(CurrentSpeed - PreviousSpeed) / 12.0f, 2.0f);
		}
		if(Difficulty > HighestDifficulty)
		{
			HighestDifficulty = Difficulty;
			HardPoint = Index;
		}
	}

	const std::size_t Start = HardPoint > 8 ? HardPoint - 8 : 0;
	const std::size_t End = std::min(m_vMainRoute.size(), HardPoint + 21);
	for(std::size_t Index = Start; Index < End; ++Index)
		m_vChallengeRoute.push_back(m_vMainRoute[Index]);
}

void CFenbotPlanner::FinishSearch(bool Solved)
{
	m_Searching = false;
	m_Solved = Solved && m_SolutionNode != INVALID_NODE;
	const std::uint32_t EndNode = m_Solved ? m_SolutionNode : m_BestPartialNode;
	if(EndNode != INVALID_NODE)
		BuildRoute(EndNode);
	else
	{
		m_vMainRoute.clear();
		m_vChallengeRoute.clear();
	}
	m_ExpandingNode = INVALID_NODE;
	m_ActionIndex = 0;
	m_FinishedSignal = true;
}

bool CFenbotPlanner::BeginSearch(CGameWorld &Source, int ClientId, int GoalMode, vec2 RequestedGoal, int SearchMode,
	const std::vector<std::pair<vec2, vec2>> &GuideSegments)
{
	Clear();
	if(!Source.Collision() || !Source.GetCharacterById(ClientId) || !Source.Teams())
		return false;

	CCharacter *pCharacter = Source.GetCharacterById(ClientId);
	if(!pCharacter || pCharacter->m_FreezeTime > 0 || pCharacter->m_FrozenLastTick ||
		pCharacter->Core()->HookedPlayer() >= 0)
		return false;

	m_vMainRoute.reserve(MAX_ROUTE_FRAMES);
	m_vRebuildScratch.reserve(MAX_ROUTE_FRAMES);
	m_vChallengeRoute.reserve(32);

	m_pCollision = Source.Collision();
	const int MapWidth = m_pCollision->GetWidth();
	const int MapHeight = m_pCollision->GetHeight();
	if(MapWidth <= 0 || MapHeight <= 0)
		return false;
	const std::uint64_t CellCount = (std::uint64_t)MapWidth * (std::uint64_t)MapHeight;
	if(CellCount > MAX_COLLISION_CELLS)
		return false;
	m_vHazardTiles.resize((std::size_t)CellCount);
	for(std::uint32_t Index = 0; Index < CellCount; ++Index)
	{
		const int GameTile = m_pCollision->GetTileIndex((int)Index);
		const int FrontTile = m_pCollision->GetFrontTileIndex((int)Index);
		const int SwitchTile = m_pCollision->GetSwitchType((int)Index);
		auto IsHazard = [](int Tile) {
			return Tile == TILE_DEATH || Tile == TILE_FREEZE || Tile == TILE_DFREEZE || Tile == TILE_LFREEZE;
		};
		auto IsSupportedTile = [](int Tile) {
			switch(Tile)
			{
			case TILE_AIR:
			case TILE_SOLID:
			case TILE_NOHOOK:
			case TILE_NOLASER:
			case TILE_THROUGH_CUT:
			case TILE_THROUGH:
			case TILE_THROUGH_ALL:
			case TILE_THROUGH_DIR:
			case TILE_START:
			case TILE_FINISH:
			case TILE_CP:
			case TILE_CP_F:
				return true;
			default:
				return Tile >= TILE_TIME_CHECKPOINT_FIRST && Tile <= TILE_TIME_CHECKPOINT_LAST;
			}
		};
		// The core-only simulator does not execute CCharacter::HandleTiles,
		// HandleSkippableTiles or HandleTuneLayer. Only ordinary collision tiles
		// and non-physical markers are admitted; unknown tile controllers fail closed.
		const bool HasUnsupportedCoreBehavior =
			!IsSupportedTile(GameTile) || !IsSupportedTile(FrontTile) ||
			IsHazard(GameTile) || IsHazard(FrontTile) || IsHazard(SwitchTile) ||
			SwitchTile != 0 || m_pCollision->IsTune((int)Index) != 0;
		m_vHazardTiles[Index] = HasUnsupportedCoreBehavior ? 1 : 0;
	}
	m_ClientId = ClientId;
	m_SearchStartTick = (std::uint32_t)std::max(0, Source.GameTick());
	m_NoWeakHookAndBounce = Source.m_WorldConfig.m_NoWeakHookAndBounce;
	m_PredictDDRace = Source.m_WorldConfig.m_PredictDDRace;
	m_GoalMode = std::clamp(GoalMode, 0, 3);
	m_SearchMode = std::clamp(SearchMode, 0, 2);
	switch(m_SearchMode)
	{
	case 0:
		m_Horizon = 512;
		m_NodeLimit = 3500;
		m_OperationsPerTick = 64;
		break;
	case 1:
		m_Horizon = 2048;
		m_NodeLimit = 10000;
		m_OperationsPerTick = 128;
		break;
	default:
		m_Horizon = 4096;
		m_NodeLimit = (std::uint32_t)MAX_SEARCH_NODES;
		m_OperationsPerTick = 256;
		break;
	}
	m_Goal = RequestedGoal;

	if(m_GoalMode == 0)
	{
		float BestDistanceSquared = std::numeric_limits<float>::max();
		bool FoundFinish = false;
		const int Width = m_pCollision->GetWidth();
		const int Height = m_pCollision->GetHeight();
		if(Width <= 0 || Height <= 0)
			return false;

		for(int Y = 0; Y < Height; ++Y)
		{
			for(int X = 0; X < Width; ++X)
			{
				const vec2 TileCenter(X * (float)TILE_SIZE + 16.0f, Y * (float)TILE_SIZE + 16.0f);
				const int Index = m_pCollision->GetPureMapIndex(TileCenter);
				if(Index < 0)
					continue;
				const int GameTile = m_pCollision->GetTileIndex(Index);
				const int FrontTile = m_pCollision->GetFrontTileIndex(Index);
				const bool IsFinishTile = GameTile == TILE_FINISH || FrontTile == TILE_FINISH;
				if(!IsFinishTile)
					continue;

				const vec2 Delta = TileCenter - pCharacter->Core()->m_Pos;
				const float DistanceSquared = dot(Delta, Delta);
				if(DistanceSquared < BestDistanceSquared)
				{
					BestDistanceSquared = DistanceSquared;
					m_Goal = TileCenter;
					FoundFinish = true;
				}
			}
		}
		if(!FoundFinish)
			return false;
	}
	else if(m_pCollision->GetPureMapIndex(m_Goal) < 0)
	{
		return false;
	}

	if(m_GoalMode == 2)
	{
		m_Goal.x = std::floor(m_Goal.x / TILE_SIZE) * TILE_SIZE + 16.0f;
		m_Goal.y = std::floor(m_Goal.y / TILE_SIZE) * TILE_SIZE + 16.0f;
	}
	m_GoalValid = true;

	m_GuideSegmentCount = (std::uint32_t)std::min<std::size_t>(GuideSegments.size(), MAX_GUIDE_SEGMENTS);
	for(std::uint32_t Index = 0; Index < m_GuideSegmentCount; ++Index)
	{
		m_aGuideSegments[Index].m_From = GuideSegments[Index].first;
		m_aGuideSegments[Index].m_To = GuideSegments[Index].second;
	}

	// All dynamic storage used by AdvanceSearch is reserved here, before the
	// first search slice. Node, heap and visited storage are fixed-size arrays.
	m_vInitialSwitchers.clear();
	m_vInitialSwitchers.reserve(Source.Switchers().size());
	m_vInitialSwitchers.assign(Source.Switchers().begin(), Source.Switchers().end());
	m_SimWorld.m_vSwitchers.clear();
	m_SimWorld.m_vSwitchers.reserve(m_vInitialSwitchers.size());
	m_SimWorld.m_vSwitchers.assign(m_vInitialSwitchers.begin(), m_vInitialSwitchers.end());
	m_vMainRoute.clear();
	m_vChallengeRoute.clear();
	m_vRebuildScratch.clear();
	m_vMainRoute.reserve(MAX_ROUTE_FRAMES);
	m_vChallengeRoute.reserve(32);
	m_vRebuildScratch.reserve(MAX_ROUTE_FRAMES);

	m_SimTeams = *Source.Teams();
	m_SimWorld.m_pPrng = nullptr;
	m_SimWorld.SetGameTickSpeed(Source.GameTickSpeed());
	std::fill(std::begin(m_SimWorld.m_apCharacters), std::end(m_SimWorld.m_apCharacters), nullptr);
	m_SimWorld.m_apCharacters[ClientId] = &m_SimCore;
	m_SimCore.Init(&m_SimWorld, m_pCollision, &m_SimTeams);
	m_SimCore.m_Id = ClientId;
	m_SimTuning = pCharacter->Core()->m_Tuning;
	m_SimCore.m_Tuning = m_SimTuning;
	m_SimCore.Reset();
	m_SimCore.m_Tuning = m_SimTuning;
	CNetObj_CharacterCore InitialCore{};
	pCharacter->Core()->Write(&InitialCore);
	m_SimCore.Read(&InitialCore);
	m_SimCore.m_Pos = pCharacter->Core()->m_Pos;
	m_SimCore.m_Vel = pCharacter->Core()->m_Vel;
	m_SimCore.m_HookPos = pCharacter->Core()->m_HookPos;
	m_SimCore.m_HookDir = pCharacter->Core()->m_HookDir;
	m_SimCore.m_Input = pCharacter->GetInput();
	m_SimCore.m_HookTeleBase = pCharacter->Core()->m_HookTeleBase;
	m_SimCore.m_Jumps = pCharacter->Core()->m_Jumps;
	m_SimCore.m_JumpedTotal = pCharacter->Core()->m_JumpedTotal;
	m_SimCore.m_ActiveWeapon = pCharacter->Core()->m_ActiveWeapon;
	m_SimCore.m_NewHook = pCharacter->Core()->m_NewHook;
	m_SimCore.m_LeftWall = pCharacter->Core()->m_LeftWall;
	m_SimCore.m_FreezeStart = pCharacter->Core()->m_FreezeStart;
	m_SimCore.m_FreezeEnd = pCharacter->Core()->m_FreezeEnd;
	m_SimCore.m_IsInFreeze = pCharacter->Core()->m_IsInFreeze;
	m_SimCore.m_DeepFrozen = pCharacter->Core()->m_DeepFrozen;
	m_SimCore.m_LiveFrozen = pCharacter->Core()->m_LiveFrozen;
	m_SimCore.m_EndlessHook = pCharacter->Core()->m_EndlessHook;
	m_SimCore.m_EndlessJump = pCharacter->Core()->m_EndlessJump;
	m_SimCore.m_Jetpack = pCharacter->Core()->m_Jetpack;
	m_SimCore.m_CollisionDisabled = pCharacter->Core()->m_CollisionDisabled;
	m_SimCore.m_Solo = pCharacter->Core()->m_Solo;
	m_SimCore.m_HookHitDisabled = pCharacter->Core()->m_HookHitDisabled;
	m_SimCore.m_Super = pCharacter->Core()->m_Super;
	m_SimCore.m_Invincible = pCharacter->Core()->m_Invincible;
	m_SimCore.m_HammerHitDisabled = pCharacter->Core()->m_HammerHitDisabled;
	m_SimCore.m_ShotgunHitDisabled = pCharacter->Core()->m_ShotgunHitDisabled;
	m_SimCore.m_GrenadeHitDisabled = pCharacter->Core()->m_GrenadeHitDisabled;
	m_SimCore.m_LaserHitDisabled = pCharacter->Core()->m_LaserHitDisabled;
	m_SimCore.m_HasTelegunGun = pCharacter->Core()->m_HasTelegunGun;
	m_SimCore.m_HasTelegunGrenade = pCharacter->Core()->m_HasTelegunGrenade;
	m_SimCore.m_HasTelegunLaser = pCharacter->Core()->m_HasTelegunLaser;
	for(int Weapon = 0; Weapon < NUM_WEAPONS; ++Weapon)
	{
		m_SimCore.m_aWeapons[Weapon] = pCharacter->Core()->m_aWeapons[Weapon];
	}
	if(!IsSafe())
		return false;

	if(++m_SearchGeneration == 0)
	{
		for(SHashEntry &Entry : m_aVisited)
			Entry.m_Generation = 0;
		m_SearchGeneration = 1;
	}

	BuildActions();
	m_NodeCount = 1;
	m_OpenSize = 0;
	m_ExpandedNodes = 0;
	m_ExpandingNode = INVALID_NODE;
	m_BestPartialNode = 0;
	m_SolutionNode = INVALID_NODE;
	m_ActionIndex = 0;
	m_BestHeuristic = EstimateRemainingTicks();

	SNode &Root = m_aNodes[0];
	Root = {};
	CaptureState(Root.m_State);
	Root.m_Input = Root.m_State.m_Input;
	Root.m_Parent = INVALID_NODE;
	Root.m_Depth = 0;
	Root.m_Cost = 0.0f;
	Root.m_Heuristic = m_BestHeuristic;
	Root.m_FirstAction = 0;
	Root.m_Hash = StateHash(Root.m_State, -1, 0);

	const int RootSlot = FindHashSlot(Root.m_Hash);
	if(RootSlot < 0)
	{
		Clear();
		return false;
	}
	m_aVisited[RootSlot] = {Root.m_Hash, 0, m_SearchGeneration};
	HeapPush(0);
	m_Searching = true;
	m_Solved = false;
	m_FinishedSignal = false;
	return true;
}

bool CFenbotPlanner::AdvanceSearch()
{
	if(!m_Searching)
		return false;

	std::uint32_t Operations = 0;
	while(m_Searching && Operations < m_OperationsPerTick)
	{
		if(m_ExpandingNode == INVALID_NODE)
		{
			if(m_OpenSize == 0)
			{
				FinishSearch(false);
				break;
			}

			const std::uint32_t Candidate = HeapPop();
			++Operations;
			if(Candidate >= m_NodeCount)
				continue;

			const SNode &Node = m_aNodes[Candidate];
			const int Slot = FindHashSlot(Node.m_Hash);
			if(Slot < 0 || m_aVisited[Slot].m_Node != Candidate || Node.m_Depth >= m_Horizon)
				continue;

			m_ExpandingNode = Candidate;
			m_ActionIndex = 0;
			continue;
		}

		if(m_ActionIndex >= m_aActions.size())
		{
			m_ExpandingNode = INVALID_NODE;
			continue;
		}

		const std::uint32_t ParentIndex = m_ExpandingNode;
		const SNode &Parent = m_aNodes[ParentIndex];
		const SAction Action = m_aActions[m_ActionIndex++];
		CNetObj_PlayerInput Input{};
		SimulateAction(Parent, Action, Input);
		++Operations;
		++m_ExpandedNodes;
		if(!IsSafe())
		{
			if(m_ExpandedNodes >= m_NodeLimit)
				FinishSearch(false);
			continue;
		}

		if(m_NodeCount >= m_NodeLimit || m_NodeCount >= MAX_SEARCH_NODES)
		{
			FinishSearch(false);
			break;
		}

		const std::uint32_t Depth = (std::uint32_t)Parent.m_Depth + 1;
		SNode &Child = m_aNodes[m_NodeCount];
		Child = {};
		CaptureState(Child.m_State);
		Child.m_Input = Input;
		Child.m_Parent = ParentIndex;
		Child.m_Depth = (std::uint16_t)std::min<std::uint32_t>(Depth, std::numeric_limits<std::uint16_t>::max());
		Child.m_Cost = (float)Depth;
		Child.m_FirstAction = Parent.m_Depth == 0 ? (std::uint8_t)FirstActionSignature(Action) : Parent.m_FirstAction;
		Child.m_Heuristic = EstimateRemainingTicks();
		Child.m_Hash = StateHash(Child.m_State, Child.m_FirstAction, Depth);

		const int Slot = FindHashSlot(Child.m_Hash);
		if(Slot < 0)
		{
			FinishSearch(false);
			break;
		}
		SHashEntry &Entry = m_aVisited[Slot];
		if(Entry.m_Generation == m_SearchGeneration && Entry.m_Hash == Child.m_Hash)
		{
			if(Entry.m_Node < m_NodeCount && m_aNodes[Entry.m_Node].m_Cost <= Child.m_Cost)
			{
				if(m_ExpandedNodes >= m_NodeLimit)
					FinishSearch(false);
				continue;
			}
		}

		const std::uint32_t ChildIndex = m_NodeCount++;
		Entry.m_Hash = Child.m_Hash;
		Entry.m_Node = ChildIndex;
		Entry.m_Generation = m_SearchGeneration;

		if(Child.m_Heuristic < m_BestHeuristic)
		{
			m_BestHeuristic = Child.m_Heuristic;
			m_BestPartialNode = ChildIndex;
			BuildRoute(ChildIndex);
		}

		if(IsGoal())
		{
			m_SolutionNode = ChildIndex;
			FinishSearch(true);
			break;
		}

		if(Child.m_Depth < m_Horizon)
			HeapPush(ChildIndex);

		if(m_ExpandedNodes >= m_NodeLimit || m_NodeCount >= MAX_SEARCH_NODES)
			FinishSearch(false);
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
