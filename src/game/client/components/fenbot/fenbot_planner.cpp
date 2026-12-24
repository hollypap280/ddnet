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
#include <functional>
#include <iterator>
#include <limits>
#include <memory>
#include <queue>
#include <ranges>
#include <unordered_set>
#include <utility>
#include <vector>

namespace
{
	constexpr int FENBOT_SLICE_MICROSECONDS = 1800;
	constexpr float FENBOT_TILE_SIZE = 32.0f;

	enum EFenbotWeaponAction
	{
		FENBOT_WEAPON_NONE = 0,
		FENBOT_SELECT_GUN = 1,
		FENBOT_FIRE_GUN = 2,
		FENBOT_SELECT_GRENADE = 3,
		FENBOT_FIRE_GRENADE = 4,
	};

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

	bool IsFreezeMapTile(const CCollision &Collision, int Index)
	{
		const int Main = Collision.GetTileIndex(Index);
		const int Front = Collision.GetFrontTileIndex(Index);
		const auto IsFreeze = [](int Tile) { return Tile == TILE_FREEZE || Tile == TILE_DFREEZE || Tile == TILE_LFREEZE; };
		return IsFreeze(Main) || IsFreeze(Front);
	}

	bool IsMapHazardTile(const CCollision &Collision, int Index)
	{
		const int Main = Collision.GetTileIndex(Index);
		const int Front = Collision.GetFrontTileIndex(Index);
		const auto IsHazard = [](int Tile) { return Tile == TILE_FREEZE || Tile == TILE_DFREEZE || Tile == TILE_LFREEZE || Tile == TILE_DEATH; };
		return IsHazard(Main) || IsHazard(Front);
	}

	bool BuildSafeMapGuide(CCollision &Collision, vec2 Start, vec2 Goal, std::vector<vec2> &GuidePoints)
	{
		GuidePoints.clear();
		const int Width = Collision.GetWidth();
		const int Height = Collision.GetHeight();
		if(Width <= 0 || Height <= 0 || (int64_t)Width * Height > 1500000)
			return false;
		if(Start.x < 0.0f || Start.y < 0.0f || Goal.x < 0.0f || Goal.y < 0.0f ||
			Start.x >= Width * FENBOT_TILE_SIZE || Goal.x >= Width * FENBOT_TILE_SIZE ||
			Start.y >= Height * FENBOT_TILE_SIZE || Goal.y >= Height * FENBOT_TILE_SIZE)
			return false;

		const int StartX = std::clamp((int)(Start.x / FENBOT_TILE_SIZE), 0, Width - 1);
		const int StartY = std::clamp((int)(Start.y / FENBOT_TILE_SIZE), 0, Height - 1);
		const int GoalX = std::clamp((int)(Goal.x / FENBOT_TILE_SIZE), 0, Width - 1);
		const int GoalY = std::clamp((int)(Goal.y / FENBOT_TILE_SIZE), 0, Height - 1);
		const int StartIndex = StartY * Width + StartX;
		const int GoalIndex = GoalY * Width + GoalX;
		const int CellCount = Width * Height;
		const float Infinity = std::numeric_limits<float>::infinity();

		auto IsWalkable = [&](int X, int Y) {
			if(X < 0 || Y < 0 || X >= Width || Y >= Height)
				return false;
			const int Index = Y * Width + X;
			if(Index != StartIndex && IsMapHazardTile(Collision, Index))
				return false;
			const vec2 Center(X * FENBOT_TILE_SIZE + FENBOT_TILE_SIZE * 0.5f,
				Y * FENBOT_TILE_SIZE + FENBOT_TILE_SIZE * 0.5f);
			// A 28x28 box leaves a small margin inside a 32px cell, so a real
			// one-tile corridor remains traversable instead of being over-pruned.
			return !Collision.TestBox(Center, vec2(28.0f, 28.0f));
		};
		if(!IsWalkable(StartX, StartY) || !IsWalkable(GoalX, GoalY))
			return false;

		const int aDx[8] = {-1, 0, 1, -1, 1, -1, 0, 1};
		const int aDy[8] = {-1, -1, -1, 0, 0, 1, 1, 1};
		std::vector<float> vCost((size_t)CellCount, Infinity);
		std::vector<int> vParent((size_t)CellCount, -1);
		std::vector<unsigned char> vClosed((size_t)CellCount, 0);
		using SOpenEntry = std::pair<float, int>;
		std::priority_queue<SOpenEntry, std::vector<SOpenEntry>, std::greater<SOpenEntry>> Open;

		auto Heuristic = [&](int X, int Y) {
			const float Dx = (float)std::abs(GoalX - X);
			const float Dy = (float)std::abs(GoalY - Y);
			const float Min = std::min(Dx, Dy);
			return std::max(Dx, Dy) + (1.41421356f - 1.0f) * Min;
		};
		auto HazardPenalty = [&](int X, int Y) {
			float Penalty = 0.0f;
			for(int OffsetY = -4; OffsetY <= 4; ++OffsetY)
			{
				for(int OffsetX = -4; OffsetX <= 4; ++OffsetX)
				{
					const int HazardX = X + OffsetX;
					const int HazardY = Y + OffsetY;
					if(HazardX < 0 || HazardY < 0 || HazardX >= Width || HazardY >= Height)
						continue;
					if(!IsMapHazardTile(Collision, HazardY * Width + HazardX))
						continue;
					const float TileDistance = std::sqrt((float)(OffsetX * OffsetX + OffsetY * OffsetY));
					Penalty = std::max(Penalty, std::max(0.0f, 4.0f - TileDistance) * 1.5f);
				}
			}
			return Penalty;
		};
		auto EdgeIsClear = [&](int X, int Y, int NextX, int NextY) {
			const vec2 From(X * FENBOT_TILE_SIZE + 16.0f, Y * FENBOT_TILE_SIZE + 16.0f);
			const vec2 To(NextX * FENBOT_TILE_SIZE + 16.0f, NextY * FENBOT_TILE_SIZE + 16.0f);
			for(int Sample = 1; Sample <= 3; ++Sample)
			{
				const float Amount = Sample * 0.25f;
				const vec2 Position = From + (To - From) * Amount;
				const int CellX = (int)(Position.x / FENBOT_TILE_SIZE);
				const int CellY = (int)(Position.y / FENBOT_TILE_SIZE);
				const int CellIndex = CellY * Width + CellX;
				if(CellX < 0 || CellY < 0 || CellX >= Width || CellY >= Height ||
					(CellIndex != StartIndex && IsMapHazardTile(Collision, CellIndex)) ||
					Collision.TestBox(Position, vec2(28.0f, 28.0f)))
					return false;
			}
			return true;
		};

		vCost[StartIndex] = 0.0f;
		Open.emplace(Heuristic(StartX, StartY), StartIndex);
		bool Found = false;
		while(!Open.empty())
		{
			const int CurrentIndex = Open.top().second;
			Open.pop();
			if(vClosed[CurrentIndex])
				continue;
			vClosed[CurrentIndex] = 1;
			if(CurrentIndex == GoalIndex)
			{
				Found = true;
				break;
			}
			const int X = CurrentIndex % Width;
			const int Y = CurrentIndex / Width;
			for(int Direction = 0; Direction < 8; ++Direction)
			{
				const int NextX = X + aDx[Direction];
				const int NextY = Y + aDy[Direction];
				if(!IsWalkable(NextX, NextY))
					continue;
				if(aDx[Direction] != 0 && aDy[Direction] != 0 &&
					(!IsWalkable(X + aDx[Direction], Y) || !IsWalkable(X, Y + aDy[Direction])))
					continue;
				if(!EdgeIsClear(X, Y, NextX, NextY))
					continue;
				const int NextIndex = NextY * Width + NextX;
				if(vClosed[NextIndex])
					continue;
				const float StepCost = (aDx[Direction] != 0 && aDy[Direction] != 0) ? 1.41421356f : 1.0f;
				const float NewCost = vCost[CurrentIndex] + StepCost + HazardPenalty(NextX, NextY);
				if(NewCost >= vCost[NextIndex])
					continue;
				vCost[NextIndex] = NewCost;
				vParent[NextIndex] = CurrentIndex;
				Open.emplace(NewCost + Heuristic(NextX, NextY), NextIndex);
			}
			const int NormalTeleport = Collision.IsTeleport(CurrentIndex);
			const int TeleportNumber = NormalTeleport != 0 ? NormalTeleport : Collision.IsEvilTeleport(CurrentIndex);
			if(TeleportNumber > 0)
			{
				const std::vector<vec2> &vOutputs = Collision.TeleOuts(TeleportNumber - 1);
				if(vOutputs.size() == 1)
				{
					const int TeleX = (int)(vOutputs.front().x / FENBOT_TILE_SIZE);
					const int TeleY = (int)(vOutputs.front().y / FENBOT_TILE_SIZE);
					if(IsWalkable(TeleX, TeleY))
					{
						const int TeleIndex = TeleY * Width + TeleX;
						if(!vClosed[TeleIndex])
						{
							const float NewCost = vCost[CurrentIndex] + 1.8f + HazardPenalty(TeleX, TeleY);
							if(NewCost < vCost[TeleIndex])
							{
								vCost[TeleIndex] = NewCost;
								vParent[TeleIndex] = CurrentIndex;
								Open.emplace(NewCost + Heuristic(TeleX, TeleY), TeleIndex);
							}
						}
					}
				}
			}
		}
		if(!Found)
			return false;

		std::vector<int> vReversePath;
		for(int Index = GoalIndex; Index >= 0; Index = vParent[Index])
		{
			vReversePath.push_back(Index);
			if(Index == StartIndex)
				break;
			if(vReversePath.size() > (size_t)CellCount)
				return false;
		}
		if(vReversePath.empty() || vReversePath.back() != StartIndex)
			return false;
		GuidePoints.reserve(vReversePath.size() + 1);
		GuidePoints.push_back(Start);
		for(auto It = vReversePath.rbegin(); It != vReversePath.rend(); ++It)
		{
			if(*It == StartIndex)
				continue;
			const int X = *It % Width;
			const int Y = *It / Width;
			GuidePoints.emplace_back(X * FENBOT_TILE_SIZE + 16.0f, Y * FENBOT_TILE_SIZE + 16.0f);
		}
		if(GuidePoints.size() == 1)
			GuidePoints.push_back(Goal);
		else
			GuidePoints.back() = Goal;
		return GuidePoints.size() >= 2;
	}
}

void CFenbotPlanner::Clear()
{
	m_OpenSet.clear();
	m_BestCosts.clear();
	m_pExpandingNode.reset();
	m_vCurrentActions.clear();
	m_vMainRoute.clear();
	m_vChallengeRoute.clear();
	m_vGuideSegments.clear();
	m_vRequestedGuideSegments.clear();
	m_vAccumulatedRoute.clear();
	m_pBestPartial.reset();
	m_pSolutionPath.reset();
	m_pSegmentRoot.reset();
	m_pBestPartialNode.reset();
	m_pSolutionNode.reset();
	m_ActionIndex = 0;
	m_ExpandedNodes = 0;
	m_SearchStartedAt = 0;
	m_SearchTimeLimit = 0;
	m_SearchElapsedMilliseconds = 0;
	m_GoalMode = 0;
	m_SelectedRoute = 0;
	m_ClientId = -1;
	m_WaypointTiles = 13;
	m_SegmentRetryCount = 0;
	m_UseGun = false;
	m_UseGrenade = false;
	m_BestHeuristic = std::numeric_limits<float>::max();
	m_BestPartialScore = std::numeric_limits<float>::max();
	m_BestSolutionScore = std::numeric_limits<float>::max();
	m_StartPosition = vec2(0.0f, 0.0f);
	m_Goal = vec2(0.0f, 0.0f);
	m_SearchGoal = vec2(0.0f, 0.0f);
	m_StartMapTile = -1;
	m_GoalValid = false;
	m_UsingIntermediateGoal = false;
	m_AllowStartFreezeEgress = false;
	m_Searching = false;
	m_Solved = false;
	m_FinishedSignal = false;
	m_SearchBudgetReached = false;
}

void CFenbotPlanner::CancelSearch()
{
	m_Searching = false;
	m_pExpandingNode.reset();
	m_OpenSet.clear();
	m_BestCosts.clear();
	m_vCurrentActions.clear();
	m_FinishedSignal = false;
}

void CFenbotPlanner::ClearRejectedInitialInputs()
{
	m_vRejectedInitialInputs.clear();
}

uint64_t CFenbotPlanner::InputSignature(const CNetObj_PlayerInput &Input)
{
	uint64_t Hash = 0x84222325cbf29ce4ULL;
	auto Mix = [&Hash](uint64_t Value) {
		Hash ^= Value;
		Hash *= 0x100000001b3ULL;
	};
	Mix((uint32_t)Input.m_Direction);
	Mix((uint32_t)Input.m_Jump);
	Mix((uint32_t)Input.m_Hook);
	Mix((uint32_t)Input.m_WantedWeapon);
	Mix((uint32_t)(Input.m_Fire & 1));
	const int TargetXSign = (Input.m_TargetX > 0) - (Input.m_TargetX < 0);
	const int TargetYSign = (Input.m_TargetY > 0) - (Input.m_TargetY < 0);
	Mix((uint32_t)TargetXSign);
	Mix((uint32_t)TargetYSign);
	return Hash;
}

void CFenbotPlanner::RejectInitialInput(CGameWorld &World, int ClientId, const CNetObj_PlayerInput &Input)
{
	if(!World.GetCharacterById(ClientId))
		return;
	const std::pair<uint64_t, uint64_t> Rejected{StateHash(World, ClientId, -1), InputSignature(Input)};
	if(Rejected.first == 0 || Rejected.second == 0 ||
		std::find(m_vRejectedInitialInputs.begin(), m_vRejectedInitialInputs.end(), Rejected) != m_vRejectedInitialInputs.end())
		return;
	m_vRejectedInitialInputs.push_back(Rejected);
	if(m_vRejectedInitialInputs.size() > 256)
		m_vRejectedInitialInputs.erase(m_vRejectedInitialInputs.begin(), m_vRejectedInitialInputs.begin() + 64);
}

bool CFenbotPlanner::IsInitialInputRejected(uint64_t StartHash, const CNetObj_PlayerInput &Input) const
{
	const std::pair<uint64_t, uint64_t> Candidate{StartHash, InputSignature(Input)};
	return std::find(m_vRejectedInitialInputs.begin(), m_vRejectedInitialInputs.end(), Candidate) != m_vRejectedInitialInputs.end();
}

bool CFenbotPlanner::TakeFinished()
{
	const bool Finished = m_FinishedSignal;
	m_FinishedSignal = false;
	return Finished;
}

bool CFenbotPlanner::FindFinish(CGameWorld &World, int ClientId, vec2 &Goal, std::vector<vec2> &GuidePoints) const
{
	CCollision *pCollision = World.Collision();
	CCharacter *pCharacter = World.GetCharacterById(ClientId);
	if(!pCollision || !pCharacter || pCollision->GetWidth() <= 0 || pCollision->GetHeight() <= 0)
		return false;

	std::vector<std::pair<float, vec2>> vCandidates;
	for(int Y = 0; Y < pCollision->GetHeight(); ++Y)
	{
		for(int X = 0; X < pCollision->GetWidth(); ++X)
		{
			const int Index = Y * pCollision->GetWidth() + X;
			if(pCollision->GetTileIndex(Index) != TILE_FINISH &&
				pCollision->GetFrontTileIndex(Index) != TILE_FINISH)
				continue;
			const vec2 TileCenter(X * FENBOT_TILE_SIZE + 16.0f, Y * FENBOT_TILE_SIZE + 16.0f);
			vCandidates.emplace_back(distance(pCharacter->Core()->m_Pos, TileCenter), TileCenter);
		}
	}
	if(vCandidates.empty())
		return false;

	std::sort(vCandidates.begin(), vCandidates.end(),
		[](const auto &Left, const auto &Right) { return Left.first < Right.first; });
	const size_t CandidateLimit = std::min<size_t>(vCandidates.size(), 32);
	for(size_t Index = 0; Index < CandidateLimit; ++Index)
	{
		std::vector<vec2> CandidateGuide;
		if(BuildSafeMapGuide(*pCollision, pCharacter->Core()->m_Pos, vCandidates[Index].second, CandidateGuide))
		{
			Goal = vCandidates[Index].second;
			GuidePoints = std::move(CandidateGuide);
			return true;
		}
	}
	// Preserve the nearest finish as a physics-search goal when the coarse
	// tile guide cannot represent a jump, teleport, or other map mechanic.
	Goal = vCandidates.front().second;
	GuidePoints.clear();
	return true;
}

bool CFenbotPlanner::IsGoal(CGameWorld &World, int ClientId) const
{
	CCharacter *pCharacter = World.GetCharacterById(ClientId);
	CCollision *pCollision = World.Collision();
	if(!pCharacter || !pCollision)
		return false;

	const vec2 Position = pCharacter->Core()->m_Pos;
	const int CurrentTile = pCollision->GetPureMapIndex(Position);
	const int TargetTile = pCollision->GetPureMapIndex(m_SearchGoal);
	if(m_GoalMode == 0 || m_GoalMode == 2 || m_UsingIntermediateGoal)
		return CurrentTile >= 0 && CurrentTile == TargetTile;
	return distance(Position, m_SearchGoal) <= 12.0f;
}

bool CFenbotPlanner::IsFinalGoal(CGameWorld &World, int ClientId) const
{
	CCharacter *pCharacter = World.GetCharacterById(ClientId);
	CCollision *pCollision = World.Collision();
	if(!pCharacter || !pCollision)
		return false;

	const vec2 Position = pCharacter->Core()->m_Pos;
	const int CurrentTile = pCollision->GetPureMapIndex(Position);
	const int TargetTile = pCollision->GetPureMapIndex(m_Goal);
	// All selected targets are map cells; completing a waypoint never completes
	// the final task. Only entering the exact final target cell does.
	return CurrentTile >= 0 && TargetTile >= 0 && CurrentTile == TargetTile;
}

bool CFenbotPlanner::IsSafe(CGameWorld &World, int ClientId) const
{
	CCharacter *pCharacter = World.GetCharacterById(ClientId);
	if(!pCharacter || !World.Collision())
		return false;

	// Follow the exact tile/freeze state produced by DDNet prediction.
	// Full-radius neighbour sampling wrongly rejects passable one-tile corridors.
	const CCharacterCore *pCore = pCharacter->Core();
	const int CurrentTile = World.Collision()->GetPureMapIndex(pCore->m_Pos);
	const bool CanLeaveStartingFreezeTile = m_AllowStartFreezeEgress && CurrentTile == m_StartMapTile && IsFreezeMapTile(*World.Collision(), CurrentTile);
	return pCharacter->m_FreezeTime <= 0 && !pCharacter->m_FrozenLastTick && !pCore->m_DeepFrozen && !pCore->m_LiveFrozen && (!pCore->m_IsInFreeze || CanLeaveStartingFreezeTile);
}

float CFenbotPlanner::EstimateRemainingTicks(CGameWorld &World, int ClientId) const
{
	CCharacter *pCharacter = World.GetCharacterById(ClientId);
	if(!pCharacter)
		return std::numeric_limits<float>::max();

	const CCharacterCore &Core = pCharacter->GetCore();
	const vec2 ToGoal = m_SearchGoal - Core.m_Pos;
	const float Distance = length(ToGoal);
	if(Distance <= 0.01f)
		return 0.0f;

	const float Speed = length(Core.m_Vel);
	float EffectiveSpeed = 10.0f;
	if(Speed > 0.01f)
	{
		const float Alignment = dot(normalize(ToGoal), normalize(Core.m_Vel));
		EffectiveSpeed = std::clamp(10.0f + Speed * std::max(0.0f, Alignment), 8.0f, 26.0f);
	}
	const float TravelEstimate = Distance / EffectiveSpeed;
	const float ReversePenalty = Speed > 1.0f ?
					     std::max(0.0f, -dot(normalize(ToGoal), normalize(Core.m_Vel))) * 1.35f :
					     0.0f;
	const float HookPenalty = Core.m_HookState == HOOK_GRABBED ? 0.0f : 0.12f;
	float LowerDetourPenalty = 0.0f;
	const vec2 DirectPath = m_SearchGoal - m_StartPosition;
	const float DirectLengthSquared = dot(DirectPath, DirectPath);
	if(DirectLengthSquared > 1.0f)
	{
		const float Along = std::clamp(dot(Core.m_Pos - m_StartPosition, DirectPath) / DirectLengthSquared, 0.0f, 1.0f);
		const float DirectY = m_StartPosition.y + DirectPath.y * Along;
		// Screen coordinates grow downwards: avoid needless drops below the
		// direct start-to-goal corridor, while allowing them when necessary.
		LowerDetourPenalty = std::min(std::max(0.0f, Core.m_Pos.y - DirectY) * 0.025f, 18.0f);
	}
	float GuidePenalty = 0.0f;
	if(!m_vGuideSegments.empty())
	{
		float ClosestDistanceSquared = std::numeric_limits<float>::max();
		size_t ClosestSegment = 0;
		float ClosestAlong = 0.0f;
		vec2 ClosestPoint = m_vGuideSegments.front().first;
		for(size_t Index = 0; Index < m_vGuideSegments.size(); ++Index)
		{
			const auto &Segment = m_vGuideSegments[Index];
			const vec2 Delta = Segment.second - Segment.first;
			const float LengthSquared = dot(Delta, Delta);
			const float Along = LengthSquared > 0.001f ?
						    std::clamp(dot(Core.m_Pos - Segment.first, Delta) / LengthSquared, 0.0f, 1.0f) :
						    0.0f;
			const vec2 Closest = Segment.first + Delta * Along;
			const vec2 Offset = Core.m_Pos - Closest;
			const float DistanceSquared = dot(Offset, Offset);
			if(DistanceSquared < ClosestDistanceSquared)
			{
				ClosestDistanceSquared = DistanceSquared;
				ClosestSegment = Index;
				ClosestAlong = Along;
				ClosestPoint = Closest;
			}
		}
		float RemainingGuideDistance = distance(ClosestPoint, m_vGuideSegments[ClosestSegment].second);
		for(size_t Index = ClosestSegment + 1; Index < m_vGuideSegments.size(); ++Index)
			RemainingGuideDistance += distance(m_vGuideSegments[Index].first, m_vGuideSegments[Index].second);
		const float OffGuideDistance = std::sqrt(ClosestDistanceSquared);
		const float GuidedTicks = (RemainingGuideDistance + OffGuideDistance * 1.5f) / EffectiveSpeed;
		GuidePenalty = std::max(0.0f, GuidedTicks - TravelEstimate) + std::min(OffGuideDistance * 0.08f, 48.0f);
		(void)ClosestAlong;
	}
	return TravelEstimate + ReversePenalty + HookPenalty + LowerDetourPenalty + GuidePenalty;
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
	for(const auto &Weapon : pCore->m_aWeapons)
	{
		Mix((uint32_t)Weapon.m_Got);
		Mix((uint32_t)Weapon.m_Ammo);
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
	for(const int Type : std::views::iota(0, (int)CGameWorld::NUM_ENTTYPES))
	{
		for(CEntity *pEntity = World.FindFirst(Type); pEntity; pEntity = pEntity->TypeNext())
		{
			const vec2 Position = pEntity->GetPos();
			Mix((uint32_t)Type);
			Mix((uint32_t)(pEntity->GetId() + 1));
			Mix((uint32_t)round_to_int(Position.x / 4.0f));
			Mix((uint32_t)round_to_int(Position.y / 4.0f));
			Mix((uint32_t)round_to_int(pEntity->GetProximityRadius()));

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
				Mix((uint32_t)(pOther->GetId() + 1));
				Mix((uint32_t)round_to_int(pOtherCore->m_Vel.x / 2.0f));
				Mix((uint32_t)round_to_int(pOtherCore->m_Vel.y / 2.0f));
				Mix((uint32_t)pOtherCore->m_ActiveWeapon);
				Mix((uint32_t)pOther->m_FreezeTime);
				for(const auto &Weapon : pOtherCore->m_aWeapons)
				{
					Mix((uint32_t)Weapon.m_Got);
					Mix((uint32_t)Weapon.m_Ammo);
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
	return (int)(Direction | ((unsigned)Action.m_Jump << 2) |
		     ((unsigned)Action.m_Hook << 3) | ((unsigned)Action.m_WeaponAction << 4) |
		     ((unsigned)Action.m_AimDirection << 7));
}

void CFenbotPlanner::BuildActions(bool UseGun, bool UseGrenade)
{
	m_vCurrentActions.clear();
	m_vCurrentActions.reserve(20 + (UseGun ? 2 : 0) + (UseGrenade ? 2 : 0));
	const SAction aMovement[] = {
		{0, 0, 0},
		{-1, 0, 0},
		{1, 0, 0},
		{-1, 1, 0},
		{1, 1, 0},
		{0, 1, 0},
		{-1, 0, 1},
		{1, 0, 1},
		{0, 0, 1},
		{-1, 1, 1},
		{1, 1, 1},
		{0, 1, 1},
	};
	m_vCurrentActions.insert(m_vCurrentActions.end(), std::begin(aMovement), std::end(aMovement));
	// A hook is a directional action, not just "hook toward the finish". Add
	// eight independent anchor-search directions so walls and ledges can be used.
	for(int AimDirection = 1; AimDirection <= 8; ++AimDirection)
		m_vCurrentActions.push_back({0, 0, 1, FENBOT_WEAPON_NONE, AimDirection});
	if(UseGun)
	{
		m_vCurrentActions.push_back({0, 0, 0, FENBOT_SELECT_GUN});
		m_vCurrentActions.push_back({0, 0, 0, FENBOT_FIRE_GUN});
	}
	if(UseGrenade)
	{
		m_vCurrentActions.push_back({0, 0, 0, FENBOT_SELECT_GRENADE});
		m_vCurrentActions.push_back({0, 0, 0, FENBOT_FIRE_GRENADE});
	}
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

	const std::vector<SFenbotFrame> *pSource = pAlternative && pAlternative->size() >= 2 ?
							   pAlternative :
							   &m_vMainRoute;
	if(pSource->size() < 2)
		return;

	// The red drawing is a focused drill, not a second full route. Select the
	// most demanding local sequence from the alternative path when available.
	size_t HardPoint = 0;
	float HighestDifficulty = -1.0f;
	for(size_t Index = 0; Index < pSource->size(); ++Index)
	{
		const SFenbotFrame &Frame = (*pSource)[Index];
		float Difficulty = (Frame.m_Input.m_Hook ? 3.0f : 0.0f) +
				   (Frame.m_Input.m_Jump ? 2.0f : 0.0f) +
				   ((Frame.m_Input.m_Fire & 1) ? 2.5f : 0.0f) +
				   (Frame.m_PreWeapon != Frame.m_Weapon ? 3.0f : 0.0f) +
				   (Frame.m_PreFreezeTime > 0 || Frame.m_FreezeTime > 0 ? 4.0f : 0.0f);
		if(Index > 0)
		{
			const vec2 PreviousVelocity = (*pSource)[Index - 1].m_Velocity;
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

	const size_t Start = HardPoint > 8 ? HardPoint - 8 : 0;
	const size_t End = std::min(pSource->size(), HardPoint + 21);
	if(End > Start)
		m_vChallengeRoute.assign(pSource->begin() + Start, pSource->begin() + End);
}

void CFenbotPlanner::RefreshRoutePreview(const std::shared_ptr<const SPathLink> &pPath)
{
	m_vMainRoute = m_vAccumulatedRoute;
	if(pPath)
	{
		std::vector<SFenbotFrame> vCurrent = RebuildPath(pPath);
		m_vMainRoute.insert(m_vMainRoute.end(), vCurrent.begin(), vCurrent.end());
	}
	BuildChallengeRoute(nullptr);
	m_SelectedRoute = RouteCount() > 0 ? std::clamp(m_SelectedRoute, 0, RouteCount() - 1) : 0;
}

void CFenbotPlanner::FinishSearch(bool Solved)
{
	m_Searching = false;
	m_Solved = Solved;
	m_vMainRoute = m_vAccumulatedRoute;
	BuildChallengeRoute(nullptr);
	m_SelectedRoute = RouteCount() > 0 ? std::clamp(m_SelectedRoute, 0, RouteCount() - 1) : 0;
	m_pExpandingNode.reset();
	m_OpenSet.clear();
	m_BestCosts.clear();
	m_vCurrentActions.clear();
	m_FinishedSignal = true;
}

bool CFenbotPlanner::StartSegmentSearch(CGameWorld &Source, int ClientId)
{
	if(!Source.Collision())
		return false;
	CCharacter *pSourceCharacter = Source.GetCharacterById(ClientId);
	if(!pSourceCharacter)
		return false;

	m_ClientId = ClientId;
	m_StartPosition = pSourceCharacter->Core()->m_Pos;
	m_StartMapTile = Source.Collision()->GetPureMapIndex(m_StartPosition);
	m_AllowStartFreezeEgress = IsFreezeMapTile(*Source.Collision(), m_StartMapTile);

	std::vector<vec2> vMapGuidePoints;
	BuildSafeMapGuide(*Source.Collision(), m_StartPosition, m_Goal, vMapGuidePoints);
	m_SearchGoal = m_Goal;
	m_UsingIntermediateGoal = false;
	const size_t LookaheadTiles = (size_t)std::clamp(m_WaypointTiles, 2, 20);
	if(vMapGuidePoints.size() > LookaheadTiles + 1)
	{
		m_SearchGoal = vMapGuidePoints[LookaheadTiles];
		m_UsingIntermediateGoal = true;
		vMapGuidePoints.resize(LookaheadTiles + 1);
		vMapGuidePoints.back() = m_SearchGoal;
	}

	m_vGuideSegments.clear();
	if(vMapGuidePoints.size() >= 2)
	{
		const size_t SegmentCount = vMapGuidePoints.size() - 1;
		const size_t SampleStep = std::max<size_t>(1, (SegmentCount + 63) / 64);
		for(size_t Index = 0; Index < SegmentCount; Index += SampleStep)
		{
			const size_t End = std::min(Index + SampleStep, SegmentCount);
			m_vGuideSegments.emplace_back(vMapGuidePoints[Index], vMapGuidePoints[End]);
		}
	}
	else
		m_vGuideSegments = m_vRequestedGuideSegments;

	BuildActions(m_UseGun, m_UseGrenade);
	m_OpenSet.clear();
	m_BestCosts.clear();
	m_pExpandingNode.reset();
	m_pBestPartial.reset();
	m_pSolutionPath.reset();
	m_pBestPartialNode.reset();
	m_pSolutionNode.reset();
	m_ActionIndex = 0;
	m_BestHeuristic = std::numeric_limits<float>::max();
	m_BestPartialScore = std::numeric_limits<float>::max();
	m_BestSolutionScore = std::numeric_limits<float>::max();

	auto Root = std::make_shared<SNode>();
	Root->m_pWorld = std::make_unique<CGameWorld>();
	MacroPractice::CopyWorldDetached(*Root->m_pWorld, Source);
	Root->m_pWorld->m_LocalClientId = ClientId;
	CCharacter *pRootCharacter = Root->m_pWorld->GetCharacterById(ClientId);
	if(!pRootCharacter || pRootCharacter->m_FreezeTime > 0 || pRootCharacter->m_FrozenLastTick ||
		pRootCharacter->Core()->m_DeepFrozen || pRootCharacter->Core()->m_LiveFrozen)
		return false;
	Root->m_Heuristic = EstimateRemainingTicks(*Root->m_pWorld, ClientId);
	Root->m_StateHash = StateHash(*Root->m_pWorld, ClientId, -1);
	m_BestCosts.emplace(Root->m_StateHash, 0.0f);
	m_BestHeuristic = Root->m_Heuristic;
	m_OpenSet.insert(Root);
	m_pSegmentRoot = Root;
	m_Searching = true;
	RefreshRoutePreview(nullptr);
	return true;
}

bool CFenbotPlanner::FinishCurrentSegment(bool AllowContinue)
{
	const std::shared_ptr<SNode> pCandidate = m_pSolutionNode ? m_pSolutionNode : m_pBestPartialNode;
	if(!pCandidate || !pCandidate->m_pWorld || !m_pSegmentRoot || !m_pSegmentRoot->m_pWorld)
	{
		m_vMainRoute = m_vAccumulatedRoute;
		FinishSearch(false);
		return false;
	}

	std::vector<SFenbotFrame> vSegment = RebuildPath(pCandidate->m_pPath);
	if(vSegment.empty())
	{
		m_vMainRoute = m_vAccumulatedRoute;
		FinishSearch(false);
		return false;
	}

	const bool ReachedWaypoint = (bool)m_pSolutionNode;
	CCharacter *pStart = m_pSegmentRoot->m_pWorld->GetCharacterById(m_ClientId);
	CCharacter *pEnd = pCandidate->m_pWorld->GetCharacterById(m_ClientId);
	bool MadeProgress = ReachedWaypoint;
	if(pStart && pEnd && !ReachedWaypoint)
	{
		const CCharacterCore &StartCore = pStart->GetCore();
		const CCharacterCore &EndCore = pEnd->GetCore();
		const vec2 ToGoal = m_SearchGoal - StartCore.m_Pos;
		const vec2 Direction = length(ToGoal) > 0.001f ? normalize(ToGoal) : vec2(0.0f, 0.0f);
		const float ForwardVelocityGain = dot(EndCore.m_Vel - StartCore.m_Vel, Direction);
		const bool HookChanged = EndCore.m_HookState != StartCore.m_HookState ||
			EndCore.HookedPlayer() != StartCore.HookedPlayer();
		MadeProgress = distance(StartCore.m_Pos, EndCore.m_Pos) >= 8.0f ||
			ForwardVelocityGain >= 1.5f || HookChanged;
	}

	if(!MadeProgress)
	{
		RejectInitialInput(*m_pSegmentRoot->m_pWorld, m_ClientId, vSegment.front().m_Input);
		if(AllowContinue && !m_SearchBudgetReached &&
			m_SegmentRetryCount < std::min<int>((int)m_vCurrentActions.size(), 16))
		{
			++m_SegmentRetryCount;
			if(StartSegmentSearch(*m_pSegmentRoot->m_pWorld, m_ClientId))
				return true;
		}
		m_vMainRoute = m_vAccumulatedRoute;
		FinishSearch(false);
		return false;
	}

	m_vAccumulatedRoute.insert(m_vAccumulatedRoute.end(), vSegment.begin(), vSegment.end());
	m_SegmentRetryCount = 0;
	m_vMainRoute = m_vAccumulatedRoute;
	BuildChallengeRoute(nullptr);
	m_SelectedRoute = RouteCount() > 0 ? std::clamp(m_SelectedRoute, 0, RouteCount() - 1) : 0;

	if(GoalReached(*pCandidate->m_pWorld, m_ClientId))
	{
		FinishSearch(true);
		return false;
	}

	const bool BudgetExpired = m_SearchStartedAt > 0 &&
		time_get() - m_SearchStartedAt >= m_SearchTimeLimit;
	if(!AllowContinue || m_SearchBudgetReached || BudgetExpired || m_ExpandedNodes >= m_NodeLimit)
	{
		FinishSearch(false);
		return false;
	}

	if(StartSegmentSearch(*pCandidate->m_pWorld, m_ClientId))
		return true;
	FinishSearch(false);
	return false;
}

bool CFenbotPlanner::BeginSearch(CGameWorld &Source, int ClientId, int GoalMode, vec2 RequestedGoal, int SearchMode,
	int WaypointTiles, bool UseGun, bool UseGrenade, const std::vector<std::pair<vec2, vec2>> &GuideSegments)
{
	Clear();
	if(!Source.Collision() || !Source.GetCharacterById(ClientId))
		return false;

	m_GoalMode = std::clamp(GoalMode, 0, 2);
	vec2 Goal = RequestedGoal;
	std::vector<vec2> vMapGuidePoints;
	if(m_GoalMode == 0 && !FindFinish(Source, ClientId, Goal, vMapGuidePoints))
		return false;
	if(m_GoalMode != 0 && Source.Collision()->GetPureMapIndex(Goal) < 0)
		return false;
	if(m_GoalMode == 2)
	{
		Goal.x = std::floor(Goal.x / FENBOT_TILE_SIZE) * FENBOT_TILE_SIZE + 16.0f;
		Goal.y = std::floor(Goal.y / FENBOT_TILE_SIZE) * FENBOT_TILE_SIZE + 16.0f;
	}

	m_SearchMode = std::clamp(SearchMode, 0, 2);
	m_SearchStartedAt = time_get();
	m_SearchTimeLimit = time_freq() * (m_SearchMode == 0 ? 6 : (m_SearchMode == 1 ? 15 : 30));
	m_SearchElapsedMilliseconds = 0;
	m_Horizon = m_SearchMode == 0 ? 600 : (m_SearchMode == 1 ? 3000 : 9000);
	m_NodeLimit = m_SearchMode == 0 ? 30000 : (m_SearchMode == 1 ? 120000 : 300000);
	m_FrontierLimit = m_SearchMode == 0 ? 4096 : (m_SearchMode == 1 ? 8192 : 16384);
	m_Goal = Goal;
	m_SearchGoal = Goal;
	m_GoalValid = true;
	m_ClientId = ClientId;
	m_WaypointTiles = std::clamp(WaypointTiles, 2, 20);
	m_UseGun = UseGun;
	m_UseGrenade = UseGrenade;
	m_vRequestedGuideSegments = GuideSegments;
	m_SegmentRetryCount = 0;
	m_vAccumulatedRoute.clear();
	if(!StartSegmentSearch(Source, ClientId))
	{
		Clear();
		return false;
	}
	return true;
}

bool CFenbotPlanner::AdvanceSearch()
{
	if(!m_Searching)
		return false;

	const int64_t SliceDeadline = time_get() + std::max<int64_t>(1, time_freq() * FENBOT_SLICE_MICROSECONDS / 1000000);
	while(m_Searching && time_get() < SliceDeadline)
	{
		const int64_t Now = time_get();
		m_SearchElapsedMilliseconds = 0;
		if(m_SearchStartedAt > 0)
			m_SearchElapsedMilliseconds = (int)((Now - m_SearchStartedAt) * 1000 / time_freq());
		if(m_SearchStartedAt > 0 && Now - m_SearchStartedAt >= m_SearchTimeLimit)
		{
			m_SearchBudgetReached = true;
			FinishCurrentSegment(false);
			break;
		}
		if(!m_pExpandingNode)
		{
			if(m_pSolutionNode)
			{
				const bool FrontierCanImprove = !m_OpenSet.empty() &&
					(*m_OpenSet.begin())->m_Cost + (*m_OpenSet.begin())->m_Heuristic < m_BestSolutionScore;
				if(!FrontierCanImprove)
				{
					FinishCurrentSegment(true);
					if(!m_Searching)
						break;
					continue;
				}
			}
			if(m_OpenSet.empty())
			{
				FinishSearch(m_pSolutionPath != nullptr);
				break;
			}
			if(m_ExpandedNodes >= m_NodeLimit)
			{
				m_SearchBudgetReached = true;
				FinishSearch(m_pSolutionPath != nullptr);
				break;
			}
			auto BestNode = m_OpenSet.begin();
			m_pExpandingNode = *BestNode;
			m_OpenSet.erase(BestNode);
			m_ActionIndex = 0;

			const auto Best = m_BestCosts.find(m_pExpandingNode->m_StateHash);
			if(Best != m_BestCosts.end() && m_pExpandingNode->m_Cost > Best->second + 0.0001f)
			{
				m_pExpandingNode.reset();
				continue;
			}
			if(m_pExpandingNode->m_Depth >= m_Horizon)
			{
				m_pExpandingNode.reset();
				continue;
			}
		}

		if(m_ActionIndex >= m_vCurrentActions.size())
		{
			m_pExpandingNode.reset();
			continue;
		}

		const std::shared_ptr<SNode> Parent = m_pExpandingNode;
		const SAction Action = m_vCurrentActions[m_ActionIndex++];
		const int ClientId = Parent->m_pWorld->m_LocalClientId;
		CCharacter *pParentCharacter = Parent->m_pWorld->GetCharacterById(ClientId);
		if(!pParentCharacter)
			continue;
		const CCharacterCore *pParentCore = pParentCharacter->Core();
		const auto HasWeapon = [pParentCore](int Weapon) {
			return pParentCore->m_aWeapons[Weapon].m_Got && pParentCore->m_aWeapons[Weapon].m_Ammo != 0;
		};
		const int ActiveWeapon = pParentCharacter->GetActiveWeapon();
		switch(Action.m_WeaponAction)
		{
		case FENBOT_SELECT_GUN:
			if(!pParentCore->m_Jetpack || !HasWeapon(WEAPON_GUN) || ActiveWeapon == WEAPON_GUN)
				continue;
			break;
		case FENBOT_FIRE_GUN:
			if(!pParentCore->m_Jetpack || !HasWeapon(WEAPON_GUN) || ActiveWeapon != WEAPON_GUN)
				continue;
			break;
		case FENBOT_SELECT_GRENADE:
			if(!HasWeapon(WEAPON_GRENADE) || ActiveWeapon == WEAPON_GRENADE)
				continue;
			break;
		case FENBOT_FIRE_GRENADE:
			if(!HasWeapon(WEAPON_GRENADE) || ActiveWeapon != WEAPON_GRENADE)
				continue;
			break;
		default:
			break;
		}

		auto Child = std::make_shared<SNode>();
		Child->m_pWorld = std::make_unique<CGameWorld>();
		MacroPractice::CopyWorldDetached(*Child->m_pWorld, *Parent->m_pWorld);
		Child->m_pWorld->m_LocalClientId = ClientId;
		CCharacter *pCharacter = Child->m_pWorld->GetCharacterById(ClientId);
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
		Input.m_WantedWeapon = Action.m_WeaponAction == FENBOT_SELECT_GUN ? WEAPON_GUN + 1 : (Action.m_WeaponAction == FENBOT_SELECT_GRENADE ? WEAPON_GRENADE + 1 : 0);
		if(Input.m_NextWeapon & 1)
			++Input.m_NextWeapon;
		if(Input.m_PrevWeapon & 1)
			++Input.m_PrevWeapon;
		Input.m_NextWeapon &= INPUT_STATE_MASK;
		Input.m_PrevWeapon &= INPUT_STATE_MASK;
		const bool FireWeapon = Action.m_WeaponAction == FENBOT_FIRE_GUN || Action.m_WeaponAction == FENBOT_FIRE_GRENADE;
		if(FireWeapon)
		{
			if(!(Input.m_Fire & 1))
				++Input.m_Fire;
		}
		else if(Input.m_Fire & 1)
			++Input.m_Fire;
		Input.m_Fire &= INPUT_STATE_MASK;

		// Movement hooks can target any of the eight map directions. Gun and
		// grenade aiming remains goal-relative for the opt-in recoil actions.
		vec2 AimDirection = FireWeapon ? Before.m_Pos - m_SearchGoal : m_SearchGoal - Before.m_Pos;
		switch(Action.m_AimDirection)
		{
		case 1: AimDirection = vec2(1.0f, 0.0f); break;
		case 2: AimDirection = vec2(1.0f, 1.0f); break;
		case 3: AimDirection = vec2(0.0f, 1.0f); break;
		case 4: AimDirection = vec2(-1.0f, 1.0f); break;
		case 5: AimDirection = vec2(-1.0f, 0.0f); break;
		case 6: AimDirection = vec2(-1.0f, -1.0f); break;
		case 7: AimDirection = vec2(0.0f, -1.0f); break;
		case 8: AimDirection = vec2(1.0f, -1.0f); break;
		default: break;
		}
		if(length(AimDirection) < 0.01f)
			AimDirection = vec2(1.0f, 0.0f);
		AimDirection = normalize(AimDirection) * 1000.0f;
		Input.m_TargetX = round_to_int(AimDirection.x);
		Input.m_TargetY = round_to_int(AimDirection.y);

		if(Parent->m_Depth == 0 && IsInitialInputRejected(Parent->m_StateHash, Input))
			continue;

		pCharacter->OnPredictedInput(&Input);
		pCharacter->OnDirectInput(&Input);
		++Child->m_pWorld->m_GameTick;
		Child->m_pWorld->Tick();
		++m_ExpandedNodes;

		pCharacter = Child->m_pWorld->GetCharacterById(ClientId);
		if(!pCharacter || !IsSafe(*Child->m_pWorld, ClientId))
		{
			if(m_ExpandedNodes >= m_NodeLimit)
			{
				m_SearchBudgetReached = true;
				FinishSearch(m_pSolutionPath != nullptr);
			}
			continue;
		}

		SFenbotFrame Frame;
		CaptureFrame(Frame, *pCharacter, Input, Child->m_pWorld->m_GameTick,
			Before, BeforeWeapon, BeforeAttackTick, BeforeFreezeTime, BeforeFrozen);
		Child->m_pPath = std::make_shared<SPathLink>(SPathLink{Parent->m_pPath, Frame});
		Child->m_Depth = Parent->m_Depth + 1;
		const float WeaponPenalty = FireWeapon ? 0.35f : (Action.m_WeaponAction != FENBOT_WEAPON_NONE ? 0.15f : 0.0f);
		const float ActionComplexityPenalty = (Action.m_Jump ? 0.08f : 0.0f) + (Action.m_Hook ? 0.06f : 0.0f) + (Action.m_Direction != pParentCharacter->GetInput().m_Direction ? 0.05f : 0.0f) + WeaponPenalty;
		Child->m_Cost = Parent->m_Cost + 1.0f + ActionComplexityPenalty;
		Child->m_FirstAction = Parent->m_Depth == 0 ? ActionSignature(Action) : Parent->m_FirstAction;
		Child->m_Heuristic = EstimateRemainingTicks(*Child->m_pWorld, ClientId);
		Child->m_StateHash = StateHash(*Child->m_pWorld, ClientId, Child->m_FirstAction);

		const auto Existing = m_BestCosts.find(Child->m_StateHash);
		if(Existing != m_BestCosts.end() && Existing->second <= Child->m_Cost)
		{
			if(m_ExpandedNodes >= m_NodeLimit)
			{
				m_SearchBudgetReached = true;
				FinishSearch(m_pSolutionPath != nullptr);
			}
			continue;
		}
		m_BestCosts[Child->m_StateHash] = Child->m_Cost;

		const float PartialScore = Child->m_Cost + Child->m_Heuristic;
		if(!m_pBestPartial || PartialScore < m_BestPartialScore)
		{
			m_BestPartialScore = PartialScore;
			m_BestHeuristic = Child->m_Heuristic;
			m_pBestPartial = Child->m_pPath;
			m_pBestPartialNode = Child;
			if(!m_pSolutionPath)
				RefreshRoutePreview(m_pBestPartial);
		}

		if(IsGoal(*Child->m_pWorld, ClientId))
		{
			const float SolutionScore = Child->m_Cost + Child->m_Heuristic;
			if(!m_pSolutionPath || SolutionScore < m_BestSolutionScore)
			{
				m_BestSolutionScore = SolutionScore;
				m_pSolutionPath = Child->m_pPath;
				m_pSolutionNode = Child;
				RefreshRoutePreview(m_pSolutionPath);
			}
			// A reached waypoint is a candidate, not the end of a Deep/Normal search.
			// Keep exploring until the selected time/node budget expires.
			continue;
		}

		if(Child->m_Depth < m_Horizon)
		{
			m_OpenSet.insert(Child);
			if((int)m_OpenSet.size() > m_FrontierLimit)
			{
				auto WorstNode = std::prev(m_OpenSet.end());
				const uint64_t WorstHash = (*WorstNode)->m_StateHash;
				const float WorstCost = (*WorstNode)->m_Cost;
				m_OpenSet.erase(WorstNode);
				auto WorstBest = m_BestCosts.find(WorstHash);
				if(WorstBest != m_BestCosts.end() && WorstBest->second == WorstCost)
					m_BestCosts.erase(WorstBest);
			}
		}
		if(m_ExpandedNodes >= m_NodeLimit)
		{
			m_SearchBudgetReached = true;
			FinishSearch(m_pSolutionPath != nullptr);
		}
	}
	if(m_SearchStartedAt > 0)
		m_SearchElapsedMilliseconds = (int)((time_get() - m_SearchStartedAt) * 1000 / time_freq());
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
