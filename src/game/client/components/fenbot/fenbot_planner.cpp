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
#include <array>
#include <cmath>
#include <functional>
#include <iterator>
#include <limits>
#include <memory>
#include <ranges>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace
{
	// Keep planning below the per-tick CPU cost used by V108. The planner is
	// advanced from the input/prediction path, so a long slice blocks network
	// processing as well as rendering.
	constexpr int FENBOT_FAST_SLICE_MICROSECONDS = 3100;
	constexpr int FENBOT_NORMAL_SLICE_MICROSECONDS = 2600;
	constexpr int FENBOT_DEEP_SLICE_MICROSECONDS = 2800;
	constexpr int FENBOT_FAST_ADVANCE_INTERVAL_MILLISECONDS = 1;
	constexpr int FENBOT_NORMAL_ADVANCE_INTERVAL_MILLISECONDS = 3;
	constexpr int FENBOT_DEEP_ADVANCE_INTERVAL_MILLISECONDS = 5;
	constexpr int FENBOT_MAX_OPERATIONS_PER_SLICE = 3600;
	constexpr size_t FENBOT_FAST_FRONTIER_LIMIT = 88;
	constexpr size_t FENBOT_NORMAL_FRONTIER_LIMIT = 112;
	constexpr size_t FENBOT_DEEP_FRONTIER_LIMIT = 160;
	constexpr int FENBOT_MAX_HOOK_SEARCH_LEVEL = 4;
	constexpr int FENBOT_MAX_WAIT_FREEZE_TICKS = 3 * SERVER_TICK_SPEED;
	constexpr int FENBOT_FULL_FREEZE_STUCK_TICKS = 4 * SERVER_TICK_SPEED;
	constexpr float FENBOT_TILE_SIZE = 32.0f;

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

	bool IsDeathMapTile(const CCollision &Collision, int Index)
	{
		return Collision.GetTileIndex(Index) == TILE_DEATH ||
			Collision.GetFrontTileIndex(Index) == TILE_DEATH;
	}

	bool IsMapHazardTile(const CCollision &Collision, int Index)
	{
		const int Main = Collision.GetTileIndex(Index);
		const int Front = Collision.GetFrontTileIndex(Index);
		const auto IsHazard = [](int Tile) { return Tile == TILE_FREEZE || Tile == TILE_DFREEZE || Tile == TILE_LFREEZE || Tile == TILE_DEATH; };
		return IsHazard(Main) || IsHazard(Front);
	}

	float NearestHazardClearance(const CCollision &Collision, vec2 Position,
		std::unordered_map<int, float> &Cache)
	{
		const int Width = Collision.GetWidth();
		const int MapIndex = Collision.GetPureMapIndex(Position);
		if(Width <= 0 || MapIndex < 0)
			return 128.0f;

		auto It = Cache.find(MapIndex);
		if(It == Cache.end())
		{
			const int CenterX = MapIndex % Width;
			const int CenterY = MapIndex / Width;
			const vec2 Center(CenterX * FENBOT_TILE_SIZE + FENBOT_TILE_SIZE * 0.5f,
				CenterY * FENBOT_TILE_SIZE + FENBOT_TILE_SIZE * 0.5f);
			float BestDistance = 128.0f;
			for(int OffsetY = -2; OffsetY <= 2; ++OffsetY)
			{
				for(int OffsetX = -2; OffsetX <= 2; ++OffsetX)
				{
					const int TileX = CenterX + OffsetX;
					const int TileY = CenterY + OffsetY;
					if(TileX < 0 || TileY < 0 || TileX >= Width || TileY >= Collision.GetHeight())
						continue;
					if(!IsMapHazardTile(Collision, TileY * Width + TileX))
						continue;

					const float Left = TileX * FENBOT_TILE_SIZE;
					const float Top = TileY * FENBOT_TILE_SIZE;
					const float Right = Left + FENBOT_TILE_SIZE;
					const float Bottom = Top + FENBOT_TILE_SIZE;
					const float Dx = std::max(std::max(Left - Center.x, 0.0f), Center.x - Right);
					const float Dy = std::max(std::max(Top - Center.y, 0.0f), Center.y - Bottom);
					BestDistance = std::min(BestDistance, std::sqrt(Dx * Dx + Dy * Dy));
				}
			}
			It = Cache.emplace(MapIndex, BestDistance).first;
		}

		const int CenterX = MapIndex % Width;
		const int CenterY = MapIndex / Width;
		const vec2 Center(CenterX * FENBOT_TILE_SIZE + FENBOT_TILE_SIZE * 0.5f,
			CenterY * FENBOT_TILE_SIZE + FENBOT_TILE_SIZE * 0.5f);
		// Distance-to-hazard is 1-Lipschitz, so this can only overestimate
		// risk, never make a point appear farther from danger than it is.
		return std::max(0.0f, It->second - distance(Position, Center));
	}

	float HazardProximityPenalty(const CCollision &Collision, vec2 Position, vec2 Velocity,
		std::unordered_map<int, float> &Cache)
	{
		const float CurrentClearance = NearestHazardClearance(Collision, Position, Cache);
		const float OneTickClearance = NearestHazardClearance(Collision, Position + Velocity, Cache);
		const float TwoTickClearance = NearestHazardClearance(Collision, Position + Velocity * 2.0f, Cache);
		const float ThreeTickClearance = NearestHazardClearance(Collision, Position + Velocity * 3.0f, Cache);
		const float ClosestClearance = std::min(
			std::min(CurrentClearance, OneTickClearance),
			std::min(TwoTickClearance, ThreeTickClearance));
		const float FutureClearance = std::min(
			std::min(OneTickClearance, TwoTickClearance), ThreeTickClearance);
		const float ProximityRisk = std::clamp((48.0f - ClosestClearance) * 0.06f, 0.0f, 2.8f);
		const float InboundRisk = std::clamp((CurrentClearance - FutureClearance) * 0.03f, 0.0f, 1.2f);
		return std::min(ProximityRisk + InboundRisk, 3.5f);
	}

	bool HasSafeAdjacentTile(const CCollision &Collision, vec2 Position)
	{
		constexpr float TileSize = 32.0f;
		const vec2 aOffsets[] = {
			{-TileSize, -TileSize}, {0.0f, -TileSize}, {TileSize, -TileSize},
			{-TileSize, 0.0f}, {TileSize, 0.0f},
			{-TileSize, TileSize}, {0.0f, TileSize}, {TileSize, TileSize}};
		for(const vec2 &Offset : aOffsets)
		{
			const vec2 Candidate = Position + Offset;
			const int Index = Collision.GetPureMapIndex(Candidate);
			if(Index < 0 || IsMapHazardTile(Collision, Index) ||
				Collision.TestBox(Candidate, vec2(28.0f, 28.0f)))
				continue;

			// Empty air beside a freeze pit is not an escape point by itself.
			// Require a nearby, non-hazardous landing surface so a tee frozen
			// in a vertical shaft is not mistaken for a recoverable route.
			const vec2 FootPosition = Candidate + vec2(0.0f, TileSize * 0.5f);
			const int FootIndex = Collision.GetPureMapIndex(FootPosition);
			if(FootIndex < 0 || IsMapHazardTile(Collision, FootIndex))
				continue;
			if(Collision.TestBox(FootPosition, vec2(28.0f, 28.0f)))
				return true;
		}
		return false;
	}

	bool BuildSafeMapGuide(CCollision &Collision, vec2 Start, vec2 Goal, std::vector<vec2> &GuidePoints, bool &ReachedGoal, bool AvoidHazards, SFenbotMapGuideScratch &Scratch)
	{
		GuidePoints.clear();
		ReachedGoal = false;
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
		if(Scratch.m_pCollision != &Collision || Scratch.m_Width != Width || Scratch.m_Height != Height)
		{
			Scratch.m_pCollision = &Collision;
			Scratch.m_Width = Width;
			Scratch.m_Height = Height;
			Scratch.m_Walkable.reserve(2048);
			Scratch.m_HazardPenalty.reserve(2048);
			Scratch.m_Cost.reserve(4096);
			Scratch.m_Parent.reserve(4096);
			Scratch.m_Closed.reserve(4096);
			Scratch.m_vOpenEntries.reserve(4096);
			Scratch.m_vReversePath.reserve(2048);
		}
		// The guide only visits a small fraction of a map before its per-call
		// deadline. Sparse state avoids allocating and zeroing arrays for every
		// tile on the first ESC press.
		Scratch.m_Walkable.clear();
		Scratch.m_HazardPenalty.clear();
		Scratch.m_Cost.clear();
		Scratch.m_Parent.clear();
		Scratch.m_Closed.clear();
		Scratch.m_vOpenEntries.clear();
		Scratch.m_vReversePath.clear();

		auto IsWalkable = [&](int X, int Y) {
			if(X < 0 || Y < 0 || X >= Width || Y >= Height)
				return false;
			const int Index = Y * Width + X;
			auto [It, Inserted] = Scratch.m_Walkable.try_emplace(Index, 0xFF);
			(void)Inserted;
			unsigned char &Cached = It->second;
			if(Cached != 0xFF)
				return Cached != 0;
			const vec2 Center(X * FENBOT_TILE_SIZE + FENBOT_TILE_SIZE * 0.5f,
				Y * FENBOT_TILE_SIZE + FENBOT_TILE_SIZE * 0.5f);
			// Keep the static route in safe cells whenever possible. The
			// current start cell is the only hazard exception, so FenBot can
			// plan an exit if the player is already frozen at the start.
			const bool Hazard = AvoidHazards && Index != StartIndex && IsMapHazardTile(Collision, Index);
			// A 28x28 box leaves a small margin inside a 32px cell, preserving
			// genuinely passable one-tile corridors.
			Cached = (Collision.TestBox(Center, vec2(28.0f, 28.0f)) || Hazard) ? 0 : 1;
			return Cached != 0;
		};
		if(!IsWalkable(StartX, StartY) || !IsWalkable(GoalX, GoalY))
			return false;

		const int aDx[8] = {-1, 0, 1, -1, 1, -1, 0, 1};
		const int aDy[8] = {-1, -1, -1, 0, 0, 1, 1, 1};
		auto HazardPenalty = [&](int X, int Y) {
			const int Index = Y * Width + X;
			auto [It, Inserted] = Scratch.m_HazardPenalty.try_emplace(Index, 0xFF);
			(void)Inserted;
			unsigned char &Cached = It->second;
			if(Cached != 0xFF)
				return Cached * (1.0f / 20.0f);

			float Penalty = 0.0f;
			const int Radius = AvoidHazards ? 3 : 4;
			for(int OffsetY = -Radius; OffsetY <= Radius; ++OffsetY)
			{
				for(int OffsetX = -Radius; OffsetX <= Radius; ++OffsetX)
				{
					const int HazardX = X + OffsetX;
					const int HazardY = Y + OffsetY;
					if(HazardX < 0 || HazardY < 0 || HazardX >= Width || HazardY >= Height)
						continue;
					if(!IsMapHazardTile(Collision, HazardY * Width + HazardX))
						continue;

					const float TileDistance = std::sqrt((float)(OffsetX * OffsetX + OffsetY * OffsetY));
					if(AvoidHazards)
					{
						// Stay in the middle of a safe corridor instead of skimming
						// along the edge of freeze/death tiles. This is a soft
						// clearance cost: narrow passages remain usable if they are
						// the only physically possible route.
						float ClearancePenalty = 0.0f;
						if(TileDistance <= 1.0f)
							ClearancePenalty = 10.0f;
						else if(TileDistance <= 1.5f)
							ClearancePenalty = 7.0f;
						else if(TileDistance <= 2.0f)
							ClearancePenalty = 4.5f;
						else if(TileDistance <= 3.0f)
							ClearancePenalty = 1.5f;
						Penalty = std::max(Penalty, ClearancePenalty);
					}
					else
						Penalty = std::max(Penalty, std::max(0.0f, 4.0f - TileDistance) * 1.5f);
				}
			}
			Cached = (unsigned char)std::clamp((int)(Penalty * 20.0f + 0.5f), 0, 254);
			return Cached * (1.0f / 20.0f);
		};
		auto EnsureNode = [&](int Index) {
			// -1 means untouched in this search; -2 marks an initialized root.
			auto [ParentIt, Inserted] = Scratch.m_Parent.try_emplace(Index, -1);
			(void)Inserted;
			if(ParentIt->second == -1)
			{
				Scratch.m_Cost[Index] = Infinity;
				ParentIt->second = -2;
				Scratch.m_Closed.erase(Index);
			}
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
				if(CellX < 0 || CellY < 0 || CellX >= Width || CellY >= Height ||
					Collision.TestBox(Position, vec2(28.0f, 28.0f)))
					return false;
				if(AvoidHazards)
				{
					const int EdgeTile = Collision.GetPureMapIndex(Position);
					if(EdgeTile < 0 || (EdgeTile != StartIndex && IsMapHazardTile(Collision, EdgeTile)))
						return false;
				}
			}
			return true;
		};
		auto Heuristic = [&](int X, int Y) {
			const float Dx = (float)std::abs(GoalX - X);
			const float Dy = (float)std::abs(GoalY - Y);
			const float Min = std::min(Dx, Dy);
			return std::max(Dx, Dy) + (1.41421356f - 1.0f) * Min;
		};

		using SOpenEntry = std::pair<float, int>;
		const std::greater<> HeapCompare;
		auto OpenPush = [&](const SOpenEntry &Entry) {
			Scratch.m_vOpenEntries.push_back(Entry);
			std::push_heap(Scratch.m_vOpenEntries.begin(), Scratch.m_vOpenEntries.end(), HeapCompare);
		};
		auto OpenPop = [&]() {
			std::pop_heap(Scratch.m_vOpenEntries.begin(), Scratch.m_vOpenEntries.end(), HeapCompare);
			Scratch.m_vOpenEntries.pop_back();
		};

		EnsureNode(StartIndex);
		Scratch.m_Parent[StartIndex] = -2;
		Scratch.m_Cost[StartIndex] = 0.0f;
		OpenPush({Heuristic(StartX, StartY), StartIndex});
		bool Found = false;
		constexpr int MaxGuideExpandedNodes = 12000;
		int GuideExpandedNodes = 0;
		const int64_t GuideDeadline = time_get() + std::max<int64_t>(1, time_freq() * 3000 / 1000000);
		while(!Scratch.m_vOpenEntries.empty() &&
			GuideExpandedNodes < MaxGuideExpandedNodes && time_get() < GuideDeadline)
		{
			const int CurrentIndex = Scratch.m_vOpenEntries.front().second;
			OpenPop();
			if(Scratch.m_Closed.find(CurrentIndex) != Scratch.m_Closed.end())
				continue;
			Scratch.m_Closed.insert(CurrentIndex);
			++GuideExpandedNodes;
			if(CurrentIndex == GoalIndex)
			{
				Found = true;
				break;
			}
			const int X = CurrentIndex % Width;
			const int Y = CurrentIndex / Width;
			for(int Direction = 0; Direction < 8 && time_get() < GuideDeadline; ++Direction)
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
				EnsureNode(NextIndex);
				if(Scratch.m_Closed.find(NextIndex) != Scratch.m_Closed.end())
					continue;
				const float StepCost = (aDx[Direction] != 0 && aDy[Direction] != 0) ? 1.41421356f : 1.0f;
				const float NewCost = Scratch.m_Cost[CurrentIndex] + StepCost + HazardPenalty(NextX, NextY);
				if(NewCost >= Scratch.m_Cost[NextIndex])
					continue;
				Scratch.m_Cost[NextIndex] = NewCost;
				Scratch.m_Parent[NextIndex] = CurrentIndex;
				OpenPush({NewCost + Heuristic(NextX, NextY), NextIndex});
			}
			if(time_get() >= GuideDeadline || GuideExpandedNodes >= MaxGuideExpandedNodes)
				break;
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
						EnsureNode(TeleIndex);
						if(Scratch.m_Closed.find(TeleIndex) == Scratch.m_Closed.end())
						{
							const float NewCost = Scratch.m_Cost[CurrentIndex] + 1.8f + HazardPenalty(TeleX, TeleY);
							if(NewCost < Scratch.m_Cost[TeleIndex])
							{
								Scratch.m_Cost[TeleIndex] = NewCost;
								Scratch.m_Parent[TeleIndex] = CurrentIndex;
								OpenPush({NewCost + Heuristic(TeleX, TeleY), TeleIndex});
							}
						}
					}
				}
			}
		}
		int EndIndex = Found ? GoalIndex : -1;
		if(!Found)
		{
			while(!Scratch.m_vOpenEntries.empty())
			{
				const int CandidateIndex = Scratch.m_vOpenEntries.front().second;
				if(CandidateIndex >= 0 && CandidateIndex < CellCount &&
					Scratch.m_Closed.find(CandidateIndex) == Scratch.m_Closed.end() && CandidateIndex != StartIndex)
				{
					EndIndex = CandidateIndex;
					break;
				}
				OpenPop();
			}
		}
		if(EndIndex < 0)
			return false;

		ReachedGoal = Found;
		auto &vReversePath = Scratch.m_vReversePath;
		for(int Index = EndIndex; Index >= 0; Index = Scratch.m_Parent[Index])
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
		{
			if(!ReachedGoal)
				return false;
			GuidePoints.push_back(Goal);
		}
		else if(ReachedGoal)
			GuidePoints.back() = Goal;
		return GuidePoints.size() >= 2;
	}
}

void CFenbotPlanner::Clear()
{
	m_OpenSet.clear();
	m_BestCosts.clear();
	m_HazardClearanceCache.clear();
	m_pExpandingNode.reset();
	m_pWorkingWorld.reset();
	m_MapGuideScratch.m_pCollision = nullptr;
	m_pInitialWorld = nullptr;
	m_pInitialWorldSnapshot.reset();
	m_InitializationPending = false;
	m_InitializationPhase = 0;
	m_FinishScanIndex = 0;
	m_FinishScanCellCount = 0;
	m_FinishScanBestDistance = 0.0f;
	m_FinishScanBestGoal = vec2(0.0f, 0.0f);
	m_vCurrentActions.clear();
	m_vMainRoute.clear();
	m_vChallengeRoute.clear();
	m_vGuideSegments.clear();
	m_vGuideRenderSegments.clear();
	m_pPendingPreviewPath.reset();
	m_vSafeMapGuidePoints.clear();
	m_SafeMapGuideReachedGoal = false;
	m_SafeMapGuideCursor = 0;
	m_vRequestedGuideSegments.clear();
	m_vCheckpoints.clear();
	m_AccumulatedRouteFrames = 0;
	m_pBestPartial.reset();
	m_pSolutionPath.reset();
	m_pSegmentRoot.reset();
	m_pBestPartialNode.reset();
	m_pSolutionNode.reset();
	m_ActionIndex = 0;
	m_ExpandedNodes = 0;
	m_SearchStartedAt = 0;
	m_BudgetEscalation = 0;
	m_LastAdvanceAt = 0;
	m_SearchElapsedMilliseconds = 0;
	m_LastPreviewRefreshAt = 0;
	m_GoalMode = 0;
	m_SelectedRoute = 0;
	m_ClientId = -1;
	m_WaypointTiles = 13;
	m_SegmentRetryCount = 0;
	m_BacktrackCount = 0;
	m_CompletedCheckpointCount = 0;
	m_AllowWeapons = false;
	m_AvoidFreezes = false;
	m_HasLastAttemptedInitialInput = false;
	m_LastAttemptedInitialInput = {};
	m_LastAttemptedInitialActionDurationTicks = 1;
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
}

void CFenbotPlanner::CancelSearch()
{
	m_pPendingPreviewPath.reset();
	m_Searching = false;
	m_InitializationPending = false;
	m_InitializationPhase = 0;
	m_pInitialWorld = nullptr;
	m_pInitialWorldSnapshot.reset();
	m_pExpandingNode.reset();
	m_pWorkingWorld.reset();
	m_pSegmentRoot.reset();
	m_pBestPartialNode.reset();
	m_pSolutionNode.reset();
	m_pBestPartial.reset();
	m_CompletedCheckpointCount = m_vCheckpoints.empty() ? 0 : (int)m_vCheckpoints.size() - 1;
	m_pSolutionPath.reset();
	m_vCheckpoints.clear();
	m_HasLastAttemptedInitialInput = false;
	m_LastAttemptedInitialActionDurationTicks = 1;
	m_OpenSet.clear();
	m_BestCosts.clear();
	m_vCurrentActions.clear();
	m_FinishedSignal = false;
}

void CFenbotPlanner::ClearRejectedInitialInputs()
{
	m_vRejectedInitialInputs.clear();
}

void CFenbotPlanner::TruncateMainRoute(size_t FrameCount)
{
	FrameCount = std::min(FrameCount, m_vMainRoute.size());
	if(FrameCount == m_vMainRoute.size())
		return;

	m_vMainRoute.resize(FrameCount);
	m_AccumulatedRouteFrames = FrameCount;
	m_Solved = false;
	BuildChallengeRoute(nullptr);
	m_SelectedRoute = RouteCount() > 0 ? std::clamp(m_SelectedRoute, 0, RouteCount() - 1) : 0;
}

uint64_t CFenbotPlanner::InputSignature(const CNetObj_PlayerInput &Input, int ActionDurationTicks)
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
	Mix((uint32_t)Input.m_NextWeapon);
	Mix((uint32_t)Input.m_PrevWeapon);
	if(Input.m_Fire & 1)
	{
		const float Angle = std::atan2((float)Input.m_TargetY, (float)Input.m_TargetX);
		int Sector = round_to_int(Angle * (16.0f / (2.0f * 3.14159265358979323846f)));
		Sector = (Sector % 16 + 16) % 16;
		Mix((uint32_t)Sector);
	}
	else
	{
		Mix((uint32_t)Input.m_TargetX);
		Mix((uint32_t)Input.m_TargetY);
	}
	// Distinguish identical first-tick inputs with different held durations.
	// Without this, rejecting a failed 16-tick run also rejected 2/4-tick tries.
	Mix((uint32_t)std::clamp(ActionDurationTicks, 1, 20));
	return Hash;
}

void CFenbotPlanner::RejectInitialInput(CGameWorld &World, int ClientId, const CNetObj_PlayerInput &Input,
	size_t GuideCursor, bool InitialFreezeEgressActive, int FrozenStuckTicks, int ActionDurationTicks)
{
	if(!World.GetCharacterById(ClientId))
		return;
	const std::pair<uint64_t, uint64_t> Rejected{
		SearchStateHash(World, ClientId, GuideCursor, InitialFreezeEgressActive, FrozenStuckTicks),
		InputSignature(Input, ActionDurationTicks)};
	if(Rejected.first == 0 || Rejected.second == 0 ||
		std::find(m_vRejectedInitialInputs.begin(), m_vRejectedInitialInputs.end(), Rejected) != m_vRejectedInitialInputs.end())
		return;
	m_vRejectedInitialInputs.push_back(Rejected);
}

bool CFenbotPlanner::IsInitialInputRejected(uint64_t StartHash, const CNetObj_PlayerInput &Input,
	int ActionDurationTicks) const
{
	const std::pair<uint64_t, uint64_t> Candidate{StartHash, InputSignature(Input, ActionDurationTicks)};
	return std::find(m_vRejectedInitialInputs.begin(), m_vRejectedInitialInputs.end(), Candidate) != m_vRejectedInitialInputs.end();
}

bool CFenbotPlanner::TakeFinished()
{
	const bool Finished = m_FinishedSignal;
	m_FinishedSignal = false;
	return Finished;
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

bool CFenbotPlanner::IsSafe(CGameWorld &World, int ClientId, bool InitialFreezeEgressActive) const
{
	CCharacter *pCharacter = World.GetCharacterById(ClientId);
	if(!pCharacter || !World.Collision())
		return false;

	const CCharacterCore *pCore = pCharacter->Core();
	if(pCore->m_DeepFrozen || pCore->m_LiveFrozen ||
		pCharacter->m_FreezeTime > FENBOT_MAX_WAIT_FREEZE_TICKS)
		return false;

	const int CurrentTile = World.Collision()->GetPureMapIndex(pCore->m_Pos);
	if(CurrentTile < 0 || IsDeathMapTile(*World.Collision(), CurrentTile))
		return false;

	const bool OnFreezeTile = IsFreezeMapTile(*World.Collision(), CurrentTile);
	const bool CanLeaveStartingFreezeTile =
		m_AllowStartFreezeEgress && CurrentTile == m_StartMapTile && OnFreezeTile;
	if(m_AvoidFreezes)
	{
		// On freeze-avoidance maps never enter a new freeze strip. If the tee
		// starts frozen, allow only the initial egress segment.
		if(OnFreezeTile && !(InitialFreezeEgressActive && CurrentTile == m_StartMapTile))
			return false;
		const bool Frozen = pCharacter->m_FreezeTime > 0 ||
			pCharacter->m_FrozenLastTick || pCore->m_IsInFreeze;
		return !Frozen || InitialFreezeEgressActive;
	}

	// On other maps a recoverable freeze can be a necessary part of a tight
	// timed passage. Keep it as a fallback, but its freeze timer and entry cost
	// make a fully safe no-freeze route preferable.
	const bool RecoverableFreeze = pCharacter->m_FreezeTime > 0 ||
		pCharacter->m_FrozenLastTick || (pCore->m_IsInFreeze && OnFreezeTile);
	if(RecoverableFreeze)
		return true;
	return !pCore->m_IsInFreeze || CanLeaveStartingFreezeTile;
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
					     std::max(0.0f, -dot(normalize(ToGoal), normalize(Core.m_Vel))) * 2.0f :
					     0.0f;
	const float HookPenalty = Core.m_HookState == HOOK_GRABBED ? 0.0f : 0.12f;
	float DirectBacktrackPenalty = 0.0f;
	const vec2 DirectPath = m_SearchGoal - m_StartPosition;
	const float DirectLengthSquared = dot(DirectPath, DirectPath);
	if(DirectLengthSquared > 1.0f)
	{
		const vec2 FromStart = Core.m_Pos - m_StartPosition;
		const float DirectLength = std::sqrt(DirectLengthSquared);
		const float Along = dot(FromStart, DirectPath) / DirectLengthSquared;
		const float BacktrackDistance = std::max(0.0f, -Along) * DirectLength;
		const float CrossTrackDistance = std::abs(DirectPath.x * FromStart.y - DirectPath.y * FromStart.x) / DirectLength;
		// Stay near the direct corridor unless collision geometry or the safe
		// map guide requires a real detour. This suppresses broad loops and
		// repeated left/right curling on otherwise clear sections.
		DirectBacktrackPenalty = std::min(
			BacktrackDistance * 0.018f + std::max(0.0f, CrossTrackDistance - 24.0f) * 0.014f,
			3.25f);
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
		const float OffGuidePreference = std::min(OffGuideDistance * 0.012f, 2.25f);
		const float GuideProgressPreference = std::min(std::max(0.0f, GuidedTicks - TravelEstimate) * 0.04f, 1.5f);
		GuidePenalty = OffGuidePreference + GuideProgressPreference;
		(void)ClosestAlong;
	}
	const float FreezeWaitTicks = (float)std::max(0, pCharacter->m_FreezeTime);
	return TravelEstimate + ReversePenalty + HookPenalty + DirectBacktrackPenalty + GuidePenalty + FreezeWaitTicks;
}

uint64_t CFenbotPlanner::StateHash(CGameWorld &World, int ClientId) const
{
	CCharacter *pCharacter = World.GetCharacterById(ClientId);
	if(!pCharacter)
		return 0;

	const CCharacterCore *pCore = pCharacter->Core();
	const int X = round_to_int(pCore->m_Pos.x);
	const int Y = round_to_int(pCore->m_Pos.y);
	const int VX = round_to_int(pCore->m_Vel.x * 2.0f);
	const int VY = round_to_int(pCore->m_Vel.y * 2.0f);
	uint64_t Hash = 0x9e3779b97f4a7c15ULL;
	auto Mix = [&Hash](uint64_t Value) {
		Hash ^= Value + 0x9e3779b97f4a7c15ULL + (Hash << 6) + (Hash >> 2);
	};
	auto MixCoreCapabilities = [&](const CCharacterCore &Core) {
		Mix((uint32_t)Core.m_Jetpack);
		Mix((uint32_t)Core.m_CollisionDisabled);
		Mix((uint32_t)Core.m_EndlessHook);
		Mix((uint32_t)Core.m_EndlessJump);
		Mix((uint32_t)Core.m_HammerHitDisabled);
		Mix((uint32_t)Core.m_GrenadeHitDisabled);
		Mix((uint32_t)Core.m_LaserHitDisabled);
		Mix((uint32_t)Core.m_ShotgunHitDisabled);
		Mix((uint32_t)Core.m_HookHitDisabled);
		Mix((uint32_t)Core.m_Solo);
		Mix((uint32_t)Core.m_Super);
		Mix((uint32_t)Core.m_Invincible);
		Mix((uint32_t)Core.m_HasTelegunGun);
		Mix((uint32_t)Core.m_HasTelegunGrenade);
		Mix((uint32_t)Core.m_HasTelegunLaser);
	};
	auto MixInput = [&](const CNetObj_PlayerInput &PlayerInput) {
		Mix((uint32_t)PlayerInput.m_Direction);
		Mix((uint32_t)PlayerInput.m_Jump);
		Mix((uint32_t)PlayerInput.m_Hook);
		Mix((uint32_t)PlayerInput.m_Fire);
		Mix((uint32_t)PlayerInput.m_NextWeapon);
		Mix((uint32_t)PlayerInput.m_PrevWeapon);
		Mix((uint32_t)PlayerInput.m_WantedWeapon);
		Mix((uint32_t)PlayerInput.m_TargetX);
		Mix((uint32_t)PlayerInput.m_TargetY);
	};
	Mix((uint32_t)X);
	Mix((uint32_t)Y);
	Mix((uint32_t)VX);
	Mix((uint32_t)VY);
	Mix((uint32_t)pCore->m_HookState);
	Mix((uint32_t)pCore->m_HookTick);
	Mix((uint32_t)pCore->HookedPlayer());
	Mix((uint32_t)round_to_int(pCore->m_HookPos.x / 4.0f));
	Mix((uint32_t)round_to_int(pCore->m_HookPos.y / 4.0f));
	Mix((uint32_t)round_to_int(pCore->m_HookDir.x * 1024.0f));
	Mix((uint32_t)round_to_int(pCore->m_HookDir.y * 1024.0f));
	Mix((uint32_t)round_to_int(pCore->m_HookTeleBase.x / 4.0f));
	Mix((uint32_t)round_to_int(pCore->m_HookTeleBase.y / 4.0f));
	Mix((uint32_t)pCore->m_NewHook);
	Mix((uint32_t)pCore->m_Jumped);
	Mix((uint32_t)pCore->m_JumpedTotal);
	Mix((uint32_t)pCore->m_Jumps);
	Mix((uint32_t)pCore->m_Direction);
	Mix((uint32_t)pCore->m_Angle);
	Mix((uint32_t)((pCore->m_aWeapons[WEAPON_NINJA].m_Got || pCore->m_Ninja.m_CurrentMoveTime > 0) ?
		World.m_GameTick - pCore->m_Ninja.m_ActivationTick : 0));
	Mix((uint32_t)round_to_int(pCore->m_Ninja.m_ActivationDir.x * 1024.0f));
	Mix((uint32_t)round_to_int(pCore->m_Ninja.m_ActivationDir.y * 1024.0f));
	Mix((uint32_t)pCore->m_Ninja.m_CurrentMoveTime);
	Mix((uint32_t)pCore->m_Ninja.m_OldVelAmount);
	Mix((uint32_t)pCore->m_ActiveWeapon);
	Mix((uint32_t)pCharacter->GetReloadTimer());
		Mix((uint32_t)pCharacter->GetLastWeapon());
	Mix((uint32_t)pCharacter->NinjaDurationOverrideTicks());
	Mix((uint32_t)pCharacter->GetMoveRestrictions());
	Mix((uint32_t)pCharacter->GetPureTuneZone());
	Mix((uint32_t)pCharacter->m_GameTeam);
	Mix((uint32_t)pCharacter->m_TeleCheckpoint);
	Mix((uint32_t)pCharacter->m_LastRefillJumps);
	Mix((uint32_t)pCharacter->m_TileIndex);
	Mix((uint32_t)pCharacter->m_TileFIndex);
	Mix((uint32_t)pCharacter->m_NinjaJetpack);
	Mix((uint32_t)pCharacter->m_KeepHooked);
	Mix((uint32_t)pCharacter->m_CanMoveInFreeze);
	Mix((uint32_t)pCharacter->GetStrongWeakId());
	MixCoreCapabilities(*pCore);
	for(const auto &Weapon : pCore->m_aWeapons)
	{
		Mix((uint32_t)Weapon.m_Got);
		Mix((uint32_t)Weapon.m_Ammo);
		Mix((uint32_t)(Weapon.m_AmmoRegenStart > 0 ? World.m_GameTick - Weapon.m_AmmoRegenStart : 0));
	}
	const CNetObj_PlayerInput &Input = pCharacter->GetInput();
	MixInput(Input);
	Mix((uint32_t)pCharacter->m_FreezeTime);
	Mix((uint32_t)pCharacter->m_FrozenLastTick);
	const bool PrimaryFrozen = pCharacter->m_FreezeTime > 0 || pCore->m_DeepFrozen || pCore->m_LiveFrozen;
	Mix((uint32_t)(PrimaryFrozen ? World.m_GameTick - pCore->m_FreezeStart : 0));
	Mix((uint32_t)(PrimaryFrozen ? pCore->m_FreezeEnd - World.m_GameTick : 0));
	Mix((uint32_t)pCore->m_DeepFrozen);
	Mix((uint32_t)pCore->m_LiveFrozen);
	Mix((uint32_t)pCore->m_IsInFreeze);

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
				Mix((uint32_t)(World.m_GameTick - pProjectile->GetStartTick()));
			}
			else if(Type == CGameWorld::ENTTYPE_LASER)
			{
				const auto *pLaser = static_cast<const CLaser *>(pEntity);
				const vec2 From = pLaser->GetFrom();
				Mix((uint32_t)round_to_int(From.x / 4.0f));
				Mix((uint32_t)round_to_int(From.y / 4.0f));
				Mix((uint32_t)(pLaser->GetOwner() + 1));
				Mix((uint32_t)(pLaser->IsActive() ? World.m_GameTick - pLaser->GetEvalTick() : 0));
				Mix((uint32_t)pLaser->IsActive());
			}
			else if(Type == CGameWorld::ENTTYPE_CHARACTER)
			{
				const auto *pOther = static_cast<const CCharacter *>(pEntity);
				const CCharacterCore *pOtherCore = pOther->Core();
				Mix((uint32_t)(pOther->GetId() + 1));
				Mix((uint32_t)round_to_int(pOtherCore->m_Vel.x / 2.0f));
				Mix((uint32_t)round_to_int(pOtherCore->m_Vel.y / 2.0f));
				Mix((uint32_t)pOtherCore->m_HookState);
				Mix((uint32_t)pOtherCore->m_HookTick);
				Mix((uint32_t)pOtherCore->HookedPlayer());
				Mix((uint32_t)round_to_int(pOtherCore->m_HookPos.x / 8.0f));
				Mix((uint32_t)round_to_int(pOtherCore->m_HookPos.y / 8.0f));
				Mix((uint32_t)round_to_int(pOtherCore->m_HookDir.x * 1024.0f));
				Mix((uint32_t)round_to_int(pOtherCore->m_HookDir.y * 1024.0f));
				Mix((uint32_t)round_to_int(pOtherCore->m_HookTeleBase.x / 4.0f));
				Mix((uint32_t)round_to_int(pOtherCore->m_HookTeleBase.y / 4.0f));
				Mix((uint32_t)pOtherCore->m_NewHook);
				Mix((uint32_t)pOtherCore->m_Jumped);
				Mix((uint32_t)pOtherCore->m_JumpedTotal);
				Mix((uint32_t)pOtherCore->m_Jumps);
				Mix((uint32_t)pOtherCore->m_Direction);
				Mix((uint32_t)pOtherCore->m_Angle);
				Mix((uint32_t)((pOtherCore->m_aWeapons[WEAPON_NINJA].m_Got || pOtherCore->m_Ninja.m_CurrentMoveTime > 0) ?
					World.m_GameTick - pOtherCore->m_Ninja.m_ActivationTick : 0));
				Mix((uint32_t)round_to_int(pOtherCore->m_Ninja.m_ActivationDir.x * 1024.0f));
				Mix((uint32_t)round_to_int(pOtherCore->m_Ninja.m_ActivationDir.y * 1024.0f));
				Mix((uint32_t)pOtherCore->m_Ninja.m_CurrentMoveTime);
				Mix((uint32_t)pOtherCore->m_Ninja.m_OldVelAmount);
				Mix((uint32_t)pOtherCore->m_ActiveWeapon);
				Mix((uint32_t)pOther->GetReloadTimer());
								Mix((uint32_t)pOther->GetLastWeapon());
				Mix((uint32_t)pOther->NinjaDurationOverrideTicks());
				Mix((uint32_t)pOther->GetMoveRestrictions());
				Mix((uint32_t)pOther->GetPureTuneZone());
				Mix((uint32_t)pOther->m_GameTeam);
				Mix((uint32_t)pOther->m_TeleCheckpoint);
				Mix((uint32_t)pOther->m_LastRefillJumps);
				Mix((uint32_t)pOther->m_TileIndex);
				Mix((uint32_t)pOther->m_TileFIndex);
				Mix((uint32_t)pOther->m_NinjaJetpack);
				Mix((uint32_t)pOther->m_KeepHooked);
				Mix((uint32_t)pOther->m_CanMoveInFreeze);
				Mix((uint32_t)pOther->GetStrongWeakId());
				Mix((uint32_t)pOther->m_FreezeTime);
				Mix((uint32_t)pOther->m_FrozenLastTick);
				const bool OtherFrozen = pOther->m_FreezeTime > 0 || pOtherCore->m_DeepFrozen || pOtherCore->m_LiveFrozen;
				Mix((uint32_t)(OtherFrozen ? World.m_GameTick - pOtherCore->m_FreezeStart : 0));
				Mix((uint32_t)(OtherFrozen ? pOtherCore->m_FreezeEnd - World.m_GameTick : 0));
				Mix((uint32_t)pOtherCore->m_DeepFrozen);
				Mix((uint32_t)pOtherCore->m_LiveFrozen);
				Mix((uint32_t)pOtherCore->m_IsInFreeze);
				MixCoreCapabilities(*pOtherCore);
				MixInput(pOther->GetInput());
				for(const auto &Weapon : pOtherCore->m_aWeapons)
				{
					Mix((uint32_t)Weapon.m_Got);
					Mix((uint32_t)Weapon.m_Ammo);
					Mix((uint32_t)(Weapon.m_AmmoRegenStart > 0 ? World.m_GameTick - Weapon.m_AmmoRegenStart : 0));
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
			const bool SwitchTimerActive = Switcher.m_aEndTick[Team] > World.m_GameTick;
			Mix((uint32_t)(SwitchTimerActive ? Switcher.m_aEndTick[Team] - World.m_GameTick : 0));
			Mix((uint32_t)Switcher.m_aType[Team]);
			Mix((uint32_t)(SwitchTimerActive && Switcher.m_aLastUpdateTick[Team] > 0 ?
				World.m_GameTick - Switcher.m_aLastUpdateTick[Team] : 0));
		}
	}
	return Hash;
}

uint64_t CFenbotPlanner::SearchStateHash(CGameWorld &World, int ClientId, size_t GuideCursor,
	bool InitialFreezeEgressActive, int FrozenStuckTicks) const
{
	uint64_t Hash = StateHash(World, ClientId);
	const uint64_t PlannerState = (uint64_t)std::max(0, FrozenStuckTicks) |
		((uint64_t)InitialFreezeEgressActive << 32);
	Hash ^= PlannerState + 0x9e3779b97f4a7c15ULL + (Hash << 6) + (Hash >> 2);
	Hash ^= (uint64_t)GuideCursor + 0x517cc1b727220a95ULL + (Hash << 6) + (Hash >> 2);
	return Hash;
}

int CFenbotPlanner::ActionSignature(const SAction &Action)
{
	const uint32_t Direction = (uint32_t)(Action.m_Direction + 1) & 3U;
	const uint32_t Jump = (uint32_t)Action.m_Jump & 1U;
	const uint32_t Hook = (uint32_t)Action.m_Hook & 1U;
	const uint32_t AimDirection = (uint32_t)Action.m_AimDirection & 0x7fU;
	const uint32_t WeaponMode = (uint32_t)Action.m_WeaponMode & 3U;
	const uint32_t Weapon = (uint32_t)(Action.m_Weapon + 1) & 7U;
	const uint32_t WeaponDirection = (uint32_t)Action.m_WeaponDirection & 0x7fU;
	const uint32_t DurationTicks = (uint32_t)std::clamp(Action.m_DurationTicks, 1, 31) & 0x1fU;
	return (int)(Direction | (Jump << 2) | (Hook << 3) | (AimDirection << 4) |
		     (WeaponMode << 11) | (Weapon << 13) | (WeaponDirection << 16) | (DurationTicks << 23));
}

void CFenbotPlanner::ResetSegmentBudget()
{
	m_BudgetEscalation = 0;
}

void CFenbotPlanner::BuildActions(CGameWorld &World, int ClientId)
{
	m_vCurrentActions.clear();
	CCharacter *pCharacter = World.GetCharacterById(ClientId);
	CCollision *pCollision = World.Collision();
	if(!pCharacter || !pCollision)
		return;

	const vec2 Origin = pCharacter->Core()->m_Pos;
	const vec2 ToGoal = m_SearchGoal - Origin;
	const vec2 GoalDirection = length(ToGoal) > 1.0f ? normalize(ToGoal) : vec2(1.0f, 0.0f);
	const int WalkDirection = ToGoal.x > 4.0f ? 1 : (ToGoal.x < -4.0f ? -1 : 0);
	const CCharacterCore &Core = *pCharacter->Core();
	const int PreferredMoveDirection = WalkDirection != 0 ? WalkDirection : (Core.m_Vel.x > 2.0f ? 1 : (Core.m_Vel.x < -2.0f ? -1 : 1));
	const float FlightSpeed = length(Core.m_Vel);
	const vec2 FlightDirection = FlightSpeed > 2.0f ? normalize(Core.m_Vel) : GoalDirection;
	const float FlightBias = FlightSpeed > 5.0f ? 0.78f : (FlightSpeed > 2.0f ? 0.58f : 0.30f);
	const int PreferredFlightDirection = Core.m_Vel.x > 2.0f ? 1 :
		(Core.m_Vel.x < -2.0f ? -1 : (WalkDirection != 0 ? WalkDirection : 1));
	const int aHookMovementDirections[] = {
		PreferredFlightDirection, 0,
		(m_SearchMode == 0 && m_BudgetEscalation == 0) ? PreferredFlightDirection : -PreferredFlightDirection};
	auto AddAction = [&](int Direction, int Jump, int Hook, int AimDirection, int DurationTicks) {
		SAction Action;
		Action.m_Direction = Direction;
		Action.m_Jump = Jump;
		Action.m_Hook = Hook;
		Action.m_AimDirection = AimDirection;
		Action.m_DurationTicks = std::clamp(DurationTicks, 1, 20);
		m_vCurrentActions.push_back(Action);
	};

	// Prefer the direct horizontal direction, then neutral, then reverse.
	// Long holds are expanded first in fast mode, but every held tick is still
	// simulated and checked against freeze/death tiles before entering the frontier.
	const int aMoveDirections[] = {PreferredMoveDirection, 0, -PreferredMoveDirection};
	const int MoveDirectionCount = m_SearchMode == 0 && m_BudgetEscalation == 0 ? 2 : 3;
	for(int DirectionIndex = 0; DirectionIndex < MoveDirectionCount; ++DirectionIndex)
	{
		const int Direction = aMoveDirections[DirectionIndex];
		bool DuplicateDirection = false;
		for(int Previous = 0; Previous < DirectionIndex; ++Previous)
			DuplicateDirection |= aMoveDirections[Previous] == Direction;
		if(DuplicateDirection)
			continue;

		if(m_SearchMode == 0)
		{
			// Fast favors useful mid-length holds first; very long moves are
			// reserved for a later widening pass so they cannot skip tight turns.
			for(const int Duration : {4, 6, 8, 10})
				AddAction(Direction, 0, 0, 0, Duration);
			if(m_BudgetEscalation >= 1)
			{
				AddAction(Direction, 0, 0, 0, 2);
				AddAction(Direction, 0, 0, 0, 12);
			}
			if(m_BudgetEscalation >= 2)
				AddAction(Direction, 0, 0, 0, 16);
		}
		else if(m_SearchMode == 1)
		{
			for(const int Duration : {2, 4, 6, 8, 12})
				AddAction(Direction, 0, 0, 0, Duration);
			if(m_BudgetEscalation >= 1)
			{
				AddAction(Direction, 0, 0, 0, 5);
				AddAction(Direction, 0, 0, 0, 7);
				AddAction(Direction, 0, 0, 0, 10);
				AddAction(Direction, 0, 0, 0, 12);
			}
			if(m_BudgetEscalation >= 2)
			{
				AddAction(Direction, 0, 0, 0, 16);
				AddAction(Direction, 0, 0, 0, 20);
			}
		}
		else
		{
			for(const int Duration : {1, 2, 3, 4, 6, 8})
				AddAction(Direction, 0, 0, 0, Duration);
			if(m_BudgetEscalation >= 1)
			{
				AddAction(Direction, 0, 0, 0, 5);
				AddAction(Direction, 0, 0, 0, 7);
				AddAction(Direction, 0, 0, 0, 10);
				AddAction(Direction, 0, 0, 0, 12);
			}
			if(m_BudgetEscalation >= 2)
			{
				AddAction(Direction, 0, 0, 0, 16);
				AddAction(Direction, 0, 0, 0, 20);
			}
		}
		AddAction(Direction, 1, 0, 0, 1);
	}

	if(Core.m_HookState == HOOK_FLYING || Core.m_HookState == HOOK_GRABBED)
	{
		const vec2 HookAim = Core.m_HookPos - Origin;
		if(length(HookAim) > 1.0f)
		{
			const float Angle = std::atan2(HookAim.y, HookAim.x);
			int Sector = round_to_int(Angle * (64.0f / (2.0f * 3.14159265358979323846f)));
			Sector = (Sector % 64 + 64) % 64;
			for(const int Direction : aHookMovementDirections)
			{
				AddAction(Direction, 0, 1, Sector + 1, 2);
				AddAction(Direction, 0, 1, Sector + 1, 4);
				AddAction(Direction, 0, 1, Sector + 1, 8);
				AddAction(Direction, 1, 1, Sector + 1, 1);
				AddAction(Direction, 0, 0, 0, 1);
			}
		}
	}
	else
	{
		struct SHookTarget
		{
			bool m_Valid = false;
			int m_AimDirection = 0;
			int m_TileX = 0;
			int m_TileY = 0;
			float m_Distance = 0.0f;
			vec2 m_AimPosition{};
		};
		struct SHookTargetCache
		{
			std::array<SHookTarget, 64> m_aSegments{};
			vec2 m_Origin{};
			float m_HookLength = 380.0f;
			bool m_Built = false;
		};
		static std::unordered_map<uint64_t, SHookTargetCache> s_HookTargetCache;
		static const CCollision *s_pHookCacheCollision = nullptr;
		static int s_HookCacheWidth = 0;
		static int s_HookCacheHeight = 0;
		if(s_pHookCacheCollision != pCollision ||
			s_HookCacheWidth != pCollision->GetWidth() ||
			s_HookCacheHeight != pCollision->GetHeight())
		{
			s_HookTargetCache.clear();
			s_pHookCacheCollision = pCollision;
			s_HookCacheWidth = pCollision->GetWidth();
			s_HookCacheHeight = pCollision->GetHeight();
		}

		float HookLength = Core.m_Tuning.m_HookLength;
		if(HookLength < 1.0f || HookLength > 10000.0f)
			HookLength = 380.0f;

		auto IsHookableHit = [](int Hit) {
			return Hit == TILE_SOLID || Hit == TILE_TELEINHOOK ||
				(Hit > 0 && Hit != TILE_NOHOOK && Hit != TILE_DEATH);
		};
		auto CastHookRay = [&](vec2 RayOrigin, float Angle, SHookTarget &Target) {
			const vec2 Direction(std::cos(Angle), std::sin(Angle));
			vec2 HitPosition;
			const int Hit = pCollision->IntersectLineTeleHook(
				RayOrigin, RayOrigin + Direction * HookLength, &HitPosition, nullptr);
			if(!IsHookableHit(Hit) || distance(RayOrigin, HitPosition) < 24.0f)
				return false;
			const vec2 AimPosition = HitPosition + Direction * 0.75f;
			const vec2 Aim = AimPosition - RayOrigin;
			const float AimAngle = std::atan2(Aim.y, Aim.x);
			int AimSector = round_to_int(AimAngle *
				(64.0f / (2.0f * 3.14159265358979323846f)));
			AimSector = (AimSector % 64 + 64) % 64;
			Target.m_Valid = true;
			Target.m_AimDirection = AimSector + 1;
			Target.m_TileX = (int)std::floor(AimPosition.x / FENBOT_TILE_SIZE);
			Target.m_TileY = (int)std::floor(AimPosition.y / FENBOT_TILE_SIZE);
			Target.m_Distance = distance(RayOrigin, HitPosition);
			Target.m_AimPosition = AimPosition;
			return true;
		};
		auto RescanHookSegment = [&](int Segment, SHookTarget &Target) {
			Target = SHookTarget{};
			static constexpr float aFractions[] = {1.0f / 6.0f, 0.5f, 5.0f / 6.0f};
			const float SegmentArc = 2.0f * 3.14159265358979323846f / 64.0f;
			for(float Fraction : aFractions)
			{
				const float Angle = -3.14159265358979323846f +
					((float)Segment + Fraction) * SegmentArc;
				SHookTarget Candidate;
				if(CastHookRay(Origin, Angle, Candidate) &&
					(!Target.m_Valid || Candidate.m_Distance < Target.m_Distance))
					Target = Candidate;
			}
		};
		auto HookTargetAlive = [&](SHookTarget &Target) {
			if(!Target.m_Valid)
				return false;
			const vec2 Aim = Target.m_AimPosition - Origin;
			const float AimLength = length(Aim);
			if(AimLength < 1.0f || AimLength > HookLength + 1.0f)
				return false;
			vec2 HitPosition;
			const int Hit = pCollision->IntersectLineTeleHook(Origin, Target.m_AimPosition, &HitPosition, nullptr);
			if(!IsHookableHit(Hit) || distance(Origin, HitPosition) < 24.0f)
				return false;
			const vec2 Direction = Aim / AimLength;
			const vec2 NewAim = HitPosition + Direction * 0.75f;
			if((int)std::floor(NewAim.x / FENBOT_TILE_SIZE) != Target.m_TileX ||
				(int)std::floor(NewAim.y / FENBOT_TILE_SIZE) != Target.m_TileY)
				return false;
			const float NewAngle = std::atan2(NewAim.y - Origin.y, NewAim.x - Origin.x);
			int NewSector = round_to_int(NewAngle *
				(64.0f / (2.0f * 3.14159265358979323846f)));
			NewSector = (NewSector % 64 + 64) % 64;
			Target.m_AimDirection = NewSector + 1;
			Target.m_AimPosition = NewAim;
			Target.m_Distance = distance(Origin, HitPosition);
			return true;
		};

		const int CellX = (int)std::floor(Origin.x / 64.0f);
		const int CellY = (int)std::floor(Origin.y / 64.0f);
		const uint64_t CacheKey = ((uint64_t)(uint32_t)CellX << 32) | (uint32_t)CellY;
		auto CacheIt = s_HookTargetCache.find(CacheKey);
		if(CacheIt == s_HookTargetCache.end())
		{
			if(s_HookTargetCache.size() >= 2048)
				s_HookTargetCache.clear();
			CacheIt = s_HookTargetCache.emplace(CacheKey, SHookTargetCache{}).first;
		}
		SHookTargetCache &Cache = CacheIt->second;
		auto BuildHookTargets = [&]() {
			Cache = SHookTargetCache{};
			Cache.m_Built = true;
			Cache.m_Origin = Origin;
			Cache.m_HookLength = HookLength;
			// The 144-ray scan is paid once per 64px cell, not once per search node.
			for(int RayIndex = 0; RayIndex < 144; ++RayIndex)
			{
				const float Angle = -3.14159265358979323846f +
					((float)RayIndex + 0.5f) * (2.0f * 3.14159265358979323846f / 144.0f);
				SHookTarget Ray;
				if(!CastHookRay(Origin, Angle, Ray))
					continue;
				const int Segment = std::clamp(
					(int)std::floor((Angle + 3.14159265358979323846f) *
						64.0f / (2.0f * 3.14159265358979323846f)), 0, 63);
				SHookTarget &Slot = Cache.m_aSegments[Segment];
				if(!Slot.m_Valid || Ray.m_Distance < Slot.m_Distance)
					Slot = Ray;
			}
		};
		if(!Cache.m_Built || std::abs(Cache.m_HookLength - HookLength) > 1.0f)
			BuildHookTargets();
		else
		{
			const bool RescanTargets = distance(Cache.m_Origin, Origin) > 16.0f;
			for(int Segment = 0; Segment < 64; ++Segment)
			{
				SHookTarget &Target = Cache.m_aSegments[Segment];
				if(RescanTargets)
				{
					if(Target.m_Valid)
					{
						if(!HookTargetAlive(Target))
							RescanHookSegment(Segment, Target);
					}
					else
						RescanHookSegment(Segment, Target);
				}
				else if(Target.m_Valid)
				{
					const vec2 Aim = Target.m_AimPosition - Origin;
					const float AimLength = length(Aim);
					if(AimLength < 1.0f || AimLength > HookLength + 1.0f)
					{
						Target.m_Valid = false;
						continue;
					}
					const float Angle = std::atan2(Aim.y, Aim.x);
					int Sector = round_to_int(Angle * (64.0f / (2.0f * 3.14159265358979323846f)));
					Sector = (Sector % 64 + 64) % 64;
					Target.m_AimDirection = Sector + 1;
					Target.m_Distance = AimLength;
				}
			}
			if(RescanTargets)
				Cache.m_Origin = Origin;
		}
		const auto &aTargets = Cache.m_aSegments;

		std::array<int, 64> aTargetOrder{};
		for(int Index = 0; Index < (int)aTargetOrder.size(); ++Index)
			aTargetOrder[Index] = Index;
		auto TargetScore = [&](int Index) {
			const SHookTarget &Target = aTargets[Index];
			if(!Target.m_Valid)
				return std::numeric_limits<float>::max();
			const vec2 Direction = normalize(Target.m_AimPosition - Origin);
			const float GoalAnglePenalty = 1.0f - dot(GoalDirection, Direction);
			const float FlightAnglePenalty = 1.0f - dot(FlightDirection, Direction);
			const float DistancePenalty = Target.m_Distance / std::max(1.0f, HookLength * 4.0f);
			return GoalAnglePenalty * (1.0f - FlightBias) + FlightAnglePenalty * FlightBias + DistancePenalty;
		};
		std::sort(aTargetOrder.begin(), aTargetOrder.end(), [&](int A, int B) {
			const float ScoreA = TargetScore(A);
			const float ScoreB = TargetScore(B);
			return ScoreA == ScoreB ? A < B : ScoreA < ScoreB;
		});

		const int BaseHookTargets = m_SearchMode == 0 ? 18 : (m_SearchMode == 1 ? 28 : 48);
		const int HookTargetLimit = std::min(64, BaseHookTargets + m_BudgetEscalation * 8);
		bool HasHookTarget = false;
		for(int TargetIndex = 0; TargetIndex < HookTargetLimit; ++TargetIndex)
		{
			const SHookTarget &Target = aTargets[aTargetOrder[TargetIndex]];
			if(!Target.m_Valid)
				break;
			HasHookTarget = true;
			const vec2 Aim = Target.m_AimPosition - Origin;
			const float AimLength = length(Aim);
			if(AimLength < 24.0f || AimLength > HookLength + 1.0f)
				continue;

			// Aiming steeply upward may need a jump, but it must be a pulse,
			// not a long hold. Keep the sustained hook pull jump-free.
			if(Aim.y < -0.65f * AimLength)
				for(const int Direction : aHookMovementDirections)
					AddAction(Direction, 1, 1, Target.m_AimDirection, 1);
			for(const int Direction : aHookMovementDirections)
			{
				AddAction(Direction, 0, 1, Target.m_AimDirection, 3);
				AddAction(Direction, 0, 1, Target.m_AimDirection, 6);
				AddAction(Direction, 0, 1, Target.m_AimDirection, 10);
			}

			// A short pulse can brake or redirect existing momentum before the
			// hook pull carries the tee past a one-tile opening.
			if(Aim.y < -0.25f * AimLength)
			{
				const int TravelDirection = PreferredFlightDirection;
				if(Aim.x * TravelDirection > -0.20f * AimLength)
				{
					AddAction(TravelDirection, 0, 1, Target.m_AimDirection, 2);
					AddAction(TravelDirection, 0, 1, Target.m_AimDirection, 4);
				}
			}
		}

		// Preserve the old goal-directed hook as a fallback for dynamic hooks
		// and map settings where the collision ray has no static hook surface.
		if(!HasHookTarget)
			for(const int Direction : aHookMovementDirections)
				AddAction(Direction, 0, 1, 0, 8);
	}

	// Only broaden to blind compass sampling after a branch has genuinely
	// failed. Real surface targets above are searched from the first pass.
	const int AimDirectionCount = m_BudgetEscalation <= 0 ? 0 :
		(m_BudgetEscalation == 1 ? 8 : (m_BudgetEscalation == 2 ? 16 :
			(m_BudgetEscalation == 3 ? 32 : 64)));
	const int AimStride = AimDirectionCount > 0 ? 64 / AimDirectionCount : 64;
	if(AimDirectionCount > 0)
	{
		for(int Sector = 0; Sector < 64; Sector += AimStride)
		{
			for(const int Direction : aHookMovementDirections)
				AddAction(Direction, 0, 1, Sector + 1, 8);
		}
	}

	// Weapon switches and shots stay one-tick edges. Grenades are considered
	// only when their actual muzzle ray reaches a nearby solid block; this avoids
	// random throws into empty space and still lets the ray pass through freeze tiles.
	if(m_AllowWeapons)
	{
		const int aWeapons[] = {WEAPON_GRENADE, WEAPON_SHOTGUN, WEAPON_LASER, WEAPON_GUN};
		for(const int Weapon : aWeapons)
		{
			if(!pCharacter->GetWeaponGot(Weapon) || pCharacter->GetWeaponAmmo(Weapon) == 0)
				continue;
			std::vector<int> vAimSectors;
			if(Weapon == WEAPON_GUN)
			{
				// A gun is useful for tee interactions, not for blind compass sweeps.
				// Lead moving targets by a few exact simulation ticks so the aim
				// accounts for their current velocity.
				std::vector<std::pair<float, int>> vGunTargets;
				for(CEntity *pEntity = World.FindFirst(CGameWorld::ENTTYPE_CHARACTER);
					pEntity; pEntity = pEntity->TypeNext())
				{
					CCharacter *pTarget = static_cast<CCharacter *>(pEntity);
					if(pTarget->GetId() == ClientId)
						continue;
					const CCharacterCore &TargetCore = *pTarget->Core();
					for(const int LeadTicks : {0, 2, 4})
					{
						const vec2 TargetPosition = TargetCore.m_Pos + TargetCore.m_Vel * (float)LeadTicks;
						const vec2 Aim = TargetPosition - Origin;
						const float TargetDistance = length(Aim);
						if(TargetDistance < 20.0f || TargetDistance > 900.0f)
							continue;
						int Sector = round_to_int(std::atan2(Aim.y, Aim.x) *
							(64.0f / (2.0f * 3.14159265358979323846f)));
						Sector = (Sector % 64 + 64) % 64;
						vGunTargets.emplace_back(TargetDistance + (float)LeadTicks * 3.0f, Sector);
					}
				}
				std::sort(vGunTargets.begin(), vGunTargets.end());
				std::array<bool, 64> aUsedSectors{};
				for(const auto &[Score, Sector] : vGunTargets)
				{
					(void)Score;
					if(aUsedSectors[Sector])
						continue;
					aUsedSectors[Sector] = true;
					vAimSectors.push_back(Sector);
					if(vAimSectors.size() >= 12)
						break;
				}
				// If no other tee can be targeted, don't waste a tick switching
				// to the gun or firing into empty space.
				if(vAimSectors.empty())
					continue;
			}
			else if(Weapon == WEAPON_GRENADE)
			{
				struct SNearbyBlockAim
				{
					float m_Score;
					int m_Sector;
				};
				std::vector<SNearbyBlockAim> vNearbyBlockAims;
				vNearbyBlockAims.reserve(64);
				const vec2 DesiredPushDirection = length(ToGoal) > 1.0f ?
					normalize(GoalDirection * 0.75f + normalize(FlightDirection) * 0.25f) : FlightDirection;
				// Grenade boosts are sparse and map-dependent. Scan all angles;
				// impulse alignment and nearby-block checks keep this focused on
				// shots that can actually move the tee toward the waypoint.
				const int GrenadeSectorStride = m_SearchMode == 0 && m_BudgetEscalation == 0 ? 2 : 1;
				for(int Sector = 0; Sector < 64; Sector += GrenadeSectorStride)
				{
					const float Angle = Sector * (2.0f * 3.14159265358979323846f / 64.0f);
					const vec2 Direction(std::cos(Angle), std::sin(Angle));
					// Live DDNet starts a projectile 75% of the tee proximity radius ahead.
					const vec2 MuzzlePosition = Origin + Direction * (pCharacter->GetProximityRadius() * 0.75f);
					vec2 HitPosition;
					vec2 BeforeHit;
					const int Hit = pCollision->IntersectLine(
						MuzzlePosition, MuzzlePosition + Direction * 96.0f, &HitPosition, &BeforeHit);
					const float BlockDistance = distance(MuzzlePosition, HitPosition);
					if(Hit <= 0 || Hit == TILE_NOHOOK || BlockDistance < 1.0f || BlockDistance > 96.0f)
						continue;

					// Explosion impulse points away from the block, so prefer surfaces
					// behind the tee's travel direction. A freeze tile along the ray
					// is harmless to this check: only actual collision blocks stop it.
					const float PushAlignment = dot(-Direction, DesiredPushDirection);
					// Reject poorly aligned shots that waste ammo instead of boosting
					// toward the next waypoint. Deep escalation can still test edge cases.
					const float MinimumPushAlignment = m_BudgetEscalation >= 1 ? 0.12f : 0.18f;
					if(PushAlignment < MinimumPushAlignment)
						continue;
					const float Score = BlockDistance * 0.006f + (1.0f - PushAlignment) * 2.0f;
					vNearbyBlockAims.push_back({Score, Sector});
				}
				std::sort(vNearbyBlockAims.begin(), vNearbyBlockAims.end(),
					[](const SNearbyBlockAim &A, const SNearbyBlockAim &B) {
						return A.m_Score == B.m_Score ? A.m_Sector < B.m_Sector : A.m_Score < B.m_Score;
					});
				const size_t AimLimit = m_SearchMode == 0 ? (m_BudgetEscalation >= 2 ? 16 : 12) :
					(m_BudgetEscalation >= 3 ? 32 : (m_BudgetEscalation >= 2 ? 24 : 16));
				for(size_t Index = 0; Index < std::min(AimLimit, vNearbyBlockAims.size()); ++Index)
					vAimSectors.push_back(vNearbyBlockAims[Index].m_Sector);
			}
			else
			{
				const int WeaponAimDirectionCount =
					(m_BudgetEscalation >= 3 ? 64 : (m_BudgetEscalation >= 1 ? 32 : 16));
				const int WeaponAimStride = std::max(1, 64 / WeaponAimDirectionCount);
				int GoalSector = 0;
				if(length(ToGoal) > 1.0f)
				{
					GoalSector = round_to_int(std::atan2(ToGoal.y, ToGoal.x) *
						(64.0f / (2.0f * 3.14159265358979323846f)));
					GoalSector = (GoalSector % 64 + 64) % 64;
				}
				for(int AimIndex = 0; AimIndex < WeaponAimDirectionCount; ++AimIndex)
				{
					int Offset = 0;
					if(AimIndex > 0)
					{
						const int Radius = (AimIndex + 1) / 2;
						Offset = (AimIndex % 2 == 1 ? Radius : -Radius) * WeaponAimStride;
					}
					vAimSectors.push_back((GoalSector + Offset + 128) % 64);
				}
			}

			if(vAimSectors.empty())
				continue;

			SAction Switch;
			Switch.m_WeaponMode = 1;
			Switch.m_Weapon = Weapon;
			m_vCurrentActions.push_back(Switch);

			for(const int Sector : vAimSectors)
			{
				if(Weapon == WEAPON_GRENADE)
				{
					const int DesiredMoveDirection = WalkDirection != 0 ? WalkDirection : PreferredFlightDirection;
					const int aFireDirections[] = {DesiredMoveDirection, 0, -DesiredMoveDirection};
					const int DirectionCount = m_BudgetEscalation >= 3 ? 3 : (m_BudgetEscalation >= 1 ? 2 : 1);
					for(int DirectionIndex = 0; DirectionIndex < DirectionCount; ++DirectionIndex)
					{
						const int FireDirection = aFireDirections[DirectionIndex];
						bool DuplicateDirection = false;
						for(int PreviousIndex = 0; PreviousIndex < DirectionIndex; ++PreviousIndex)
							DuplicateDirection |= aFireDirections[PreviousIndex] == FireDirection;
						if(DuplicateDirection)
							continue;
						SAction Fire;
						Fire.m_Direction = FireDirection;
						Fire.m_WeaponMode = 2;
						Fire.m_Weapon = Weapon;
						Fire.m_WeaponDirection = Sector + 1;
						m_vCurrentActions.push_back(Fire);

						// A one-tick jump+grenade throw adds a high arc without
						// holding jump through the projectile's flight.
						if((m_SearchMode == 0 || m_BudgetEscalation >= 2) && FireDirection == DesiredMoveDirection)
						{
							SAction JumpFire = Fire;
							JumpFire.m_Jump = 1;
							m_vCurrentActions.push_back(JumpFire);
						}
					}
				}
				else
				{
					SAction Fire;
					Fire.m_WeaponMode = 2;
					Fire.m_Weapon = Weapon;
					Fire.m_WeaponDirection = Sector + 1;
					m_vCurrentActions.push_back(Fire);
				}
			}
		}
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

	if(HighestDifficulty < 1.0f)
		return;

	const size_t Start = HardPoint > 8 ? HardPoint - 8 : 0;
	const size_t End = std::min(pSource->size(), HardPoint + 21);
	if(End > Start)
		m_vChallengeRoute.assign(pSource->begin() + Start, pSource->begin() + End);
}

void CFenbotPlanner::RefreshRoutePreview(const std::shared_ptr<const SPathLink> &pPath)
{
	if(pPath)
		m_pPendingPreviewPath = pPath;
	else
		m_pPendingPreviewPath.reset();

	const int64_t Now = time_get();
	const int PreviewIntervalMilliseconds = m_SearchMode == 0 ? 70 : (m_SearchMode == 1 ? 140 : 500);
	const int64_t PreviewInterval = std::max<int64_t>(1, time_freq() * PreviewIntervalMilliseconds / 1000);
	if(m_Searching && m_LastPreviewRefreshAt > 0 && Now - m_LastPreviewRefreshAt < PreviewInterval)
		return;
	m_LastPreviewRefreshAt = Now;
	if(m_vMainRoute.size() > m_AccumulatedRouteFrames)
		m_vMainRoute.resize(m_AccumulatedRouteFrames);
	if(m_pPendingPreviewPath)
	{
		std::vector<SFenbotFrame> vCurrent = RebuildPath(m_pPendingPreviewPath);
		m_vMainRoute.insert(m_vMainRoute.end(), vCurrent.begin(), vCurrent.end());
	}
	m_pPendingPreviewPath.reset();
	BuildChallengeRoute(nullptr);
	m_SelectedRoute = RouteCount() > 0 ? std::clamp(m_SelectedRoute, 0, RouteCount() - 1) : 0;
}

void CFenbotPlanner::FinishSearch(bool Solved)
{
	m_CompletedCheckpointCount = m_vCheckpoints.empty() ? 0 : (int)m_vCheckpoints.size() - 1;
	m_Searching = false;
	m_InitializationPending = false;
	m_InitializationPhase = 0;
	m_pInitialWorld = nullptr;
	m_pInitialWorldSnapshot.reset();
	m_pPendingPreviewPath.reset();
	m_Solved = Solved;
	if(m_vMainRoute.size() > m_AccumulatedRouteFrames)
		m_vMainRoute.resize(m_AccumulatedRouteFrames);
	BuildChallengeRoute(nullptr);
	m_SelectedRoute = RouteCount() > 0 ? std::clamp(m_SelectedRoute, 0, RouteCount() - 1) : 0;
	m_pExpandingNode.reset();
	m_pWorkingWorld.reset();
	m_pSegmentRoot.reset();
	m_pBestPartialNode.reset();
	m_pSolutionNode.reset();
	m_pBestPartial.reset();
	m_pSolutionPath.reset();
	m_vCheckpoints.clear();
	m_HasLastAttemptedInitialInput = false;
	m_OpenSet.clear();
	m_BestCosts.clear();
	m_vCurrentActions.clear();
	m_FinishedSignal = true;
}

size_t CFenbotPlanner::FindSafeMapGuideCursor(vec2 Position, size_t MinimumIndex) const
{
	if(m_vSafeMapGuidePoints.empty())
		return 0;

	MinimumIndex = std::min(MinimumIndex, m_vSafeMapGuidePoints.size() - 1);
	const size_t MaximumIndex = std::min(MinimumIndex + 8, m_vSafeMapGuidePoints.size() - 1);
	size_t BestIndex = MinimumIndex;
	float BestDistance = distance(Position, m_vSafeMapGuidePoints[BestIndex]);
	for(size_t Index = MinimumIndex + 1; Index <= MaximumIndex; ++Index)
	{
		const float CandidateDistance = distance(Position, m_vSafeMapGuidePoints[Index]);
		if(CandidateDistance < BestDistance)
		{
			BestDistance = CandidateDistance;
			BestIndex = Index;
		}
	}
	return BestIndex;
}

bool CFenbotPlanner::StartSegmentSearch(CGameWorld &Source, int ClientId, bool ContinueInitialFreezeEgress,
	int InitialFrozenStuckTicks)
{
	if(!Source.Collision())
		return false;
	CCharacter *pSourceCharacter = Source.GetCharacterById(ClientId);
	if(!pSourceCharacter)
		return false;

	m_ClientId = ClientId;
	m_LastPreviewRefreshAt = 0;
	m_HasLastAttemptedInitialInput = false;
	m_LastAttemptedInitialActionDurationTicks = 1;
	m_StartPosition = pSourceCharacter->Core()->m_Pos;
	m_StartMapTile = Source.Collision()->GetPureMapIndex(m_StartPosition);
	const CCharacterCore &StartCore = *pSourceCharacter->Core();
	const bool StartFrozen = pSourceCharacter->m_FreezeTime > 0 ||
		pSourceCharacter->m_FrozenLastTick || StartCore.m_IsInFreeze;
	m_AllowStartFreezeEgress = IsFreezeMapTile(*Source.Collision(), m_StartMapTile) || StartFrozen;

	std::vector<vec2> vSafeMapGuidePoints;
	bool SafeMapGuideReachedGoal = m_SafeMapGuideReachedGoal;
	bool HasSafeMapGuide = false;
	bool SafeGuideExtended = false;
	if(m_AvoidFreezes)
	{
		if(m_vSafeMapGuidePoints.size() >= 2)
		{
			// Reuse the same corridor on every checkpoint and rollback.
			vSafeMapGuidePoints = m_vSafeMapGuidePoints;
			HasSafeMapGuide = true;
			if(!SafeMapGuideReachedGoal &&
				m_SafeMapGuideCursor + 4 >= vSafeMapGuidePoints.size() - 1)
			{
				// Extend only the unfinished end. The explored prefix stays cached.
				std::vector<vec2> vExtension;
				bool ExtensionReachedGoal = false;
				if(BuildSafeMapGuide(*Source.Collision(), vSafeMapGuidePoints.back(), m_Goal,
					vExtension, ExtensionReachedGoal, true, m_MapGuideScratch) &&
					vExtension.size() > 1)
				{
					vSafeMapGuidePoints.insert(vSafeMapGuidePoints.end(),
						vExtension.begin() + 1, vExtension.end());
					SafeGuideExtended = true;
					SafeMapGuideReachedGoal = ExtensionReachedGoal;
					m_vSafeMapGuidePoints = vSafeMapGuidePoints;
					m_SafeMapGuideReachedGoal = ExtensionReachedGoal;
				}
			}
		}
		else
		{
			HasSafeMapGuide = BuildSafeMapGuide(*Source.Collision(), m_StartPosition, m_Goal,
				vSafeMapGuidePoints, SafeMapGuideReachedGoal, true, m_MapGuideScratch);
			if(HasSafeMapGuide && vSafeMapGuidePoints.size() >= 2)
			{
				// Cache partial paths too, not only completed map routes.
				m_vSafeMapGuidePoints = vSafeMapGuidePoints;
				m_SafeMapGuideReachedGoal = SafeMapGuideReachedGoal;
				SafeGuideExtended = true;
			}
		}
	}

	std::vector<vec2> vMapGuidePoints;
	bool MapGuideReachedGoal = false;
	if(HasSafeMapGuide && vSafeMapGuidePoints.size() >= 2)
	{
		// Reuse the full safe route after every checkpoint. Project the new
		// simulated start onto its nearest guide point and plan the next leg
		// from there instead of rebuilding the entire map A* path each time.
		const size_t FirstGuideIndex = std::min(m_SafeMapGuideCursor, vSafeMapGuidePoints.size() - 1);
		const size_t GuideProjectionWindow = (size_t)std::clamp(m_WaypointTiles * 4, 8, 24);
		const size_t LastGuideIndex = std::min(FirstGuideIndex + GuideProjectionWindow, vSafeMapGuidePoints.size() - 1);
		size_t NearestIndex = FirstGuideIndex;
		float NearestDistance = std::numeric_limits<float>::max();
		for(size_t Index = FirstGuideIndex; Index <= LastGuideIndex; ++Index)
		{
			const float CandidateDistance = distance(m_StartPosition, vSafeMapGuidePoints[Index]);
			if(CandidateDistance < NearestDistance)
			{
				NearestDistance = CandidateDistance;
				NearestIndex = Index;
			}
		}
		m_SafeMapGuideCursor = NearestIndex;
		vMapGuidePoints.assign(vSafeMapGuidePoints.begin() + NearestIndex, vSafeMapGuidePoints.end());
		MapGuideReachedGoal = SafeMapGuideReachedGoal;
	}
	else
		BuildSafeMapGuide(*Source.Collision(), m_StartPosition, m_Goal,
			vMapGuidePoints, MapGuideReachedGoal, false, m_MapGuideScratch);

	// Keep one persistent dark-blue corridor for the whole run. It grows only
	// when the partial safe-map guide is extended; it is not replaced on rollback.
	if(HasSafeMapGuide && vSafeMapGuidePoints.size() >= 2 &&
		(m_vGuideRenderSegments.empty() || SafeGuideExtended))
	{
		m_vGuideRenderSegments.clear();
		size_t SegmentStart = 0;
		vec2 PreviousDirection = normalize(vSafeMapGuidePoints[1] - vSafeMapGuidePoints[0]);
		for(size_t Index = 2; Index < vSafeMapGuidePoints.size(); ++Index)
		{
			const vec2 Delta = vSafeMapGuidePoints[Index] - vSafeMapGuidePoints[Index - 1];
			if(length(Delta) < 0.1f)
				continue;
			const vec2 Direction = normalize(Delta);
			if(dot(PreviousDirection, Direction) < 0.999f)
			{
				if(distance(vSafeMapGuidePoints[SegmentStart], vSafeMapGuidePoints[Index - 1]) > 0.1f)
					m_vGuideRenderSegments.emplace_back(vSafeMapGuidePoints[SegmentStart], vSafeMapGuidePoints[Index - 1]);
				SegmentStart = Index - 1;
			}
			PreviousDirection = Direction;
		}
		if(SegmentStart + 1 < vSafeMapGuidePoints.size() &&
			distance(vSafeMapGuidePoints[SegmentStart], vSafeMapGuidePoints.back()) > 0.1f)
			m_vGuideRenderSegments.emplace_back(vSafeMapGuidePoints[SegmentStart], vSafeMapGuidePoints.back());
	}
	else if(m_vGuideRenderSegments.empty())
		m_vGuideRenderSegments = m_vRequestedGuideSegments;

	m_SearchGoal = m_Goal;
	m_UsingIntermediateGoal = false;
	const size_t LookaheadTiles = (size_t)std::clamp(m_WaypointTiles * 4, 8, 24);
	if(vMapGuidePoints.size() >= 2)
	{
		const size_t LastGuideIndex = vMapGuidePoints.size() - 1;
		if(!MapGuideReachedGoal || LastGuideIndex > LookaheadTiles)
		{
			size_t TargetIndex = std::min(LookaheadTiles, LastGuideIndex);
			auto IsGuideHazard = [&](size_t Index) {
				const int MapIndex = Source.Collision()->GetPureMapIndex(vMapGuidePoints[Index]);
				return MapIndex >= 0 && IsMapHazardTile(*Source.Collision(), MapIndex);
			};
			// Never ask the physics planner to stop on a freeze/death waypoint.
			// Move the checkpoint beyond the whole hazard strip so a jump can
			// clear it in one simulated segment. If the final goal itself is
			// hazardous, fall back to the closest safe point before it.
			if(IsGuideHazard(TargetIndex))
			{
				while(TargetIndex < LastGuideIndex && IsGuideHazard(TargetIndex))
					++TargetIndex;
				if(IsGuideHazard(TargetIndex))
				{
					TargetIndex = std::min(LookaheadTiles, LastGuideIndex);
					while(TargetIndex > 1 && IsGuideHazard(TargetIndex))
						--TargetIndex;
				}
			}
			m_SearchGoal = vMapGuidePoints[TargetIndex];
			m_UsingIntermediateGoal = true;
			vMapGuidePoints.resize(TargetIndex + 1);
			vMapGuidePoints.back() = m_SearchGoal;
		}
	}

	m_vGuideSegments.clear();
	if(vMapGuidePoints.size() >= 2)
	{
		const size_t SegmentCount = vMapGuidePoints.size() - 1;
		const size_t SampleStep = std::max<size_t>(1, (SegmentCount + 23) / 24);
		for(size_t Index = 0; Index < SegmentCount; Index += SampleStep)
		{
			const size_t End = std::min(Index + SampleStep, SegmentCount);
			m_vGuideSegments.emplace_back(vMapGuidePoints[Index], vMapGuidePoints[End]);
		}
	}
	else
		m_vGuideSegments = m_vRequestedGuideSegments;

	m_vCurrentActions.clear();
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
	Root->m_pWorld = std::make_shared<CGameWorld>();
	MacroPractice::CopyWorldDetached(*Root->m_pWorld, Source);
	Root->m_pWorld->m_LocalClientId = ClientId;
	CCharacter *pRootCharacter = Root->m_pWorld->GetCharacterById(ClientId);
	if(!pRootCharacter)
		return false;
	Root->m_StartingFreezeEgress = ContinueInitialFreezeEgress || m_AllowStartFreezeEgress;
	Root->m_FrozenStuckTicks = std::max(0, InitialFrozenStuckTicks);
	if(!IsSafe(*Root->m_pWorld, ClientId, Root->m_StartingFreezeEgress))
		return false;
	Root->m_SafeMapGuideCursor = m_SafeMapGuideCursor;
	Root->m_Heuristic = EstimateRemainingTicks(*Root->m_pWorld, ClientId);
	Root->m_StateHash = SearchStateHash(*Root->m_pWorld, ClientId,
		Root->m_SafeMapGuideCursor, Root->m_StartingFreezeEgress, Root->m_FrozenStuckTicks);
	m_BestCosts.emplace(Root->m_StateHash, 0.0f);
	m_BestHeuristic = Root->m_Heuristic;
	m_OpenSet.insert(Root);
	m_pSegmentRoot = Root;
	m_Searching = true;
	RefreshRoutePreview(nullptr);
	return true;
}

bool CFenbotPlanner::BacktrackToPreviousCheckpoint()
{
	++m_SegmentRetryCount;
	int RewindDepth = 1;
	if(m_SegmentRetryCount >= 3)
		RewindDepth = 2;
	if(m_SegmentRetryCount >= 5)
		RewindDepth = 3;

	if(m_pBestPartialNode && m_pSegmentRoot &&
		m_pBestPartialNode->m_pWorld && m_pSegmentRoot->m_pWorld)
	{
		CCharacter *pRootCharacter = m_pSegmentRoot->m_pWorld->GetCharacterById(m_ClientId);
		CCharacter *pPartialCharacter = m_pBestPartialNode->m_pWorld->GetCharacterById(m_ClientId);
		if(pRootCharacter && pPartialCharacter)
		{
			const float FailedDetourDistance = distance(
				pRootCharacter->Core()->m_Pos, pPartialCharacter->Core()->m_Pos);
			if(m_SegmentRetryCount >= 2 && FailedDetourDistance >= 160.0f)
				RewindDepth = 3;
			else if(m_SegmentRetryCount >= 2 && FailedDetourDistance >= 96.0f)
				RewindDepth = std::max(RewindDepth, 2);
		}
	}

	int Rewound = 0;
	while(m_vCheckpoints.size() > 1)
	{
		SCheckpoint FailedCheckpoint = std::move(m_vCheckpoints.back());
		m_vCheckpoints.pop_back();
		SCheckpoint &ParentCheckpoint = m_vCheckpoints.back();
		++m_BacktrackCount;
		++Rewound;

		if(!ParentCheckpoint.m_pWorld)
			continue;
		if(m_AvoidFreezes)
		{
			CCharacter *pParentCharacter = ParentCheckpoint.m_pWorld->GetCharacterById(m_ClientId);
			if(pParentCharacter)
				ParentCheckpoint.m_SafeMapGuideCursor = FindSafeMapGuideCursor(
					pParentCharacter->Core()->m_Pos, ParentCheckpoint.m_SafeMapGuideCursor);
		}
		m_SafeMapGuideCursor = ParentCheckpoint.m_SafeMapGuideCursor;

		// Reject the transition into every skipped checkpoint. A deeper rewind
		// must not regenerate the same failed prefix on the next search.
		if(FailedCheckpoint.m_HasIncomingInput)
			RejectInitialInput(*ParentCheckpoint.m_pWorld, m_ClientId,
				FailedCheckpoint.m_IncomingInput, ParentCheckpoint.m_SafeMapGuideCursor,
				ParentCheckpoint.m_StartingFreezeEgress, ParentCheckpoint.m_FrozenStuckTicks,
				FailedCheckpoint.m_IncomingActionDurationTicks);

		m_vMainRoute.resize(std::min(m_vMainRoute.size(), ParentCheckpoint.m_RouteFrameCount));
		m_AccumulatedRouteFrames = m_vMainRoute.size();
		m_CompletedCheckpointCount = (int)m_vCheckpoints.size() - 1;
		m_LastPreviewRefreshAt = 0;
		RefreshRoutePreview(nullptr);

		if(Rewound < RewindDepth)
			continue;

		if(m_vCheckpoints.size() > 1)
			ResetSegmentBudget();
		if(StartSegmentSearch(*ParentCheckpoint.m_pWorld, m_ClientId,
			ParentCheckpoint.m_StartingFreezeEgress, ParentCheckpoint.m_FrozenStuckTicks))
		{
			ParentCheckpoint.m_SafeMapGuideCursor = m_SafeMapGuideCursor;
			// StartSegmentSearch may project the cursor forward. Record the rejected
			// input again under the exact state hash used by the new search root.
			if(FailedCheckpoint.m_HasIncomingInput)
				RejectInitialInput(*ParentCheckpoint.m_pWorld, m_ClientId,
					FailedCheckpoint.m_IncomingInput, ParentCheckpoint.m_SafeMapGuideCursor,
					ParentCheckpoint.m_StartingFreezeEgress, ParentCheckpoint.m_FrozenStuckTicks,
					FailedCheckpoint.m_IncomingActionDurationTicks);
			return true;
		}
	}

	// If every branch from the initial state has been exhausted, start another
	// broad pass instead of declaring "no route". Search ends only on success
	// or an explicit user stop.
	if(m_vCheckpoints.size() == 1 && m_vCheckpoints.front().m_pWorld)
	{
		SCheckpoint &RootCheckpoint = m_vCheckpoints.front();
		m_vMainRoute.resize(std::min(m_vMainRoute.size(), RootCheckpoint.m_RouteFrameCount));
		m_AccumulatedRouteFrames = m_vMainRoute.size();
		m_CompletedCheckpointCount = 0;
		m_LastPreviewRefreshAt = 0;
		RefreshRoutePreview(nullptr);
		if(m_BudgetEscalation < FENBOT_MAX_HOOK_SEARCH_LEVEL)
		{
			++m_BudgetEscalation;
			if(StartSegmentSearch(*RootCheckpoint.m_pWorld, m_ClientId,
				RootCheckpoint.m_StartingFreezeEgress, RootCheckpoint.m_FrozenStuckTicks))
			{
				RootCheckpoint.m_SafeMapGuideCursor = m_SafeMapGuideCursor;
				return true;
			}
		}
	}
	FinishSearch(false);
	return false;
}

void CFenbotPlanner::PushCheckpoint(SCheckpoint &&Checkpoint)
{
	m_vCheckpoints.push_back(std::move(Checkpoint));
	// Two-tile segments create many more checkpoints on long maps. Keep the
	// original root and a bounded rolling history of recent safe states.
	constexpr size_t MaxCheckpoints = 65;
	if(m_vCheckpoints.size() > MaxCheckpoints)
		m_vCheckpoints.erase(m_vCheckpoints.begin() + 1);
	m_CompletedCheckpointCount = (int)m_vCheckpoints.size() - 1;
}

bool CFenbotPlanner::FinishCurrentSegment()
{
	if(m_pSolutionNode && m_pSolutionNode->m_pWorld && m_pSegmentRoot && m_pSegmentRoot->m_pWorld)
	{
		std::vector<SFenbotFrame> vSegment = RebuildPath(m_pSolutionNode->m_pPath);
		if(vSegment.empty())
			return BacktrackToPreviousCheckpoint();

		const std::shared_ptr<SNode> pCandidate = m_pSolutionNode;
		if(m_vMainRoute.size() > m_AccumulatedRouteFrames)
			m_vMainRoute.resize(m_AccumulatedRouteFrames);
		m_vMainRoute.insert(m_vMainRoute.end(), vSegment.begin(), vSegment.end());
		m_AccumulatedRouteFrames = m_vMainRoute.size();

		SCheckpoint Checkpoint;
		Checkpoint.m_pWorld = pCandidate->m_pWorld;
		Checkpoint.m_RouteFrameCount = m_AccumulatedRouteFrames;
		Checkpoint.m_SafeMapGuideCursor = pCandidate->m_SafeMapGuideCursor;
		Checkpoint.m_StartingFreezeEgress = pCandidate->m_StartingFreezeEgress;
		Checkpoint.m_FrozenStuckTicks = pCandidate->m_FrozenStuckTicks;
		Checkpoint.m_IncomingInput = vSegment.front().m_Input;
		Checkpoint.m_IncomingActionDurationTicks = vSegment.front().m_ActionDurationTicks;
		Checkpoint.m_HasIncomingInput = true;
		PushCheckpoint(std::move(Checkpoint));
		m_SegmentRetryCount = 0;
		m_CompletedCheckpointCount = (int)m_vCheckpoints.size() - 1;

		BuildChallengeRoute(nullptr);
		m_SelectedRoute = RouteCount() > 0 ? std::clamp(m_SelectedRoute, 0, RouteCount() - 1) : 0;
		if(GoalReached(*pCandidate->m_pWorld, m_ClientId))
		{
			FinishSearch(true);
			return false;
		}

		ResetSegmentBudget();
		if(StartSegmentSearch(*pCandidate->m_pWorld, m_ClientId,
			pCandidate->m_StartingFreezeEgress, pCandidate->m_FrozenStuckTicks))
		{
			m_vCheckpoints.back().m_SafeMapGuideCursor = m_SafeMapGuideCursor;
			return true;
		}
		return BacktrackToPreviousCheckpoint();
	}

	// Every frame in the best partial branch already passed the real DDNet
	// physics and safety checks. Keep useful forward progress as a new rolling
	// checkpoint; restarting from the previous one discarded this verified work.
	const std::shared_ptr<SNode> pPartialNode = m_pBestPartialNode;
	if(pPartialNode && pPartialNode->m_pWorld && pPartialNode->m_pPath &&
		m_pSegmentRoot && m_pSegmentRoot->m_pWorld)
	{
		const std::vector<SFenbotFrame> vPartial = RebuildPath(pPartialNode->m_pPath);
		CCharacter *pRootCharacter = m_pSegmentRoot->m_pWorld->GetCharacterById(m_ClientId);
		CCharacter *pPartialCharacter = pPartialNode->m_pWorld->GetCharacterById(m_ClientId);
		if(vPartial.size() >= 12 && pRootCharacter && pPartialCharacter)
		{
			const float HeuristicImprovement = m_pSegmentRoot->m_Heuristic - pPartialNode->m_Heuristic;
			const float DistanceImprovement =
				distance(pRootCharacter->Core()->m_Pos, m_SearchGoal) -
				distance(pPartialCharacter->Core()->m_Pos, m_SearchGoal);
			const float DetourDistance = distance(pRootCharacter->Core()->m_Pos, pPartialCharacter->Core()->m_Pos);
			const bool StrongGoalProgress = DistanceImprovement >= FENBOT_TILE_SIZE;
			const bool StrongHeuristicProgress = HeuristicImprovement >= 2.5f && DetourDistance >= 24.0f;
			const bool UsefulDetour = DetourDistance >= 48.0f &&
				pPartialNode->m_Heuristic <= m_pSegmentRoot->m_Heuristic + 12.0f;
			if(StrongGoalProgress || StrongHeuristicProgress || UsefulDetour)
			{
				if(m_vMainRoute.size() > m_AccumulatedRouteFrames)
					m_vMainRoute.resize(m_AccumulatedRouteFrames);
				m_vMainRoute.insert(m_vMainRoute.end(), vPartial.begin(), vPartial.end());
				m_AccumulatedRouteFrames = m_vMainRoute.size();

				SCheckpoint Checkpoint;
				Checkpoint.m_pWorld = pPartialNode->m_pWorld;
				Checkpoint.m_RouteFrameCount = m_AccumulatedRouteFrames;
				Checkpoint.m_SafeMapGuideCursor = pPartialNode->m_SafeMapGuideCursor;
				Checkpoint.m_StartingFreezeEgress = pPartialNode->m_StartingFreezeEgress;
				Checkpoint.m_FrozenStuckTicks = pPartialNode->m_FrozenStuckTicks;
				Checkpoint.m_IncomingInput = vPartial.front().m_Input;
				Checkpoint.m_IncomingActionDurationTicks = vPartial.front().m_ActionDurationTicks;
				Checkpoint.m_HasIncomingInput = true;
				PushCheckpoint(std::move(Checkpoint));
				m_SegmentRetryCount = 0;
				m_CompletedCheckpointCount = (int)m_vCheckpoints.size() - 1;
				BuildChallengeRoute(nullptr);
				m_SelectedRoute = RouteCount() > 0 ? std::clamp(m_SelectedRoute, 0, RouteCount() - 1) : 0;

				if(GoalReached(*pPartialNode->m_pWorld, m_ClientId))
				{
					FinishSearch(true);
					return false;
				}
				ResetSegmentBudget();
				if(StartSegmentSearch(*pPartialNode->m_pWorld, m_ClientId,
					pPartialNode->m_StartingFreezeEgress, pPartialNode->m_FrozenStuckTicks))
				{
					m_vCheckpoints.back().m_SafeMapGuideCursor = m_SafeMapGuideCursor;
					return true;
				}
				return BacktrackToPreviousCheckpoint();
			}
		}
	}

	// No useful partial progress was found. First reject the failed opening
	// input and try another route from this same safe checkpoint.
	CNetObj_PlayerInput FailedInput{};
	int FailedActionDurationTicks = 1;
	bool HasFailedInput = false;
	if(m_pBestPartialNode && m_pBestPartialNode->m_pPath)
	{
		const std::vector<SFenbotFrame> vFailedPath = RebuildPath(m_pBestPartialNode->m_pPath);
		if(!vFailedPath.empty())
		{
			FailedInput = vFailedPath.front().m_Input;
			FailedActionDurationTicks = vFailedPath.front().m_ActionDurationTicks;
			HasFailedInput = true;
		}
	}
	if(!HasFailedInput && m_HasLastAttemptedInitialInput)
	{
		FailedInput = m_LastAttemptedInitialInput;
		FailedActionDurationTicks = m_LastAttemptedInitialActionDurationTicks;
		HasFailedInput = true;
	}

	if(HasFailedInput && !m_vCheckpoints.empty() && m_vCheckpoints.back().m_pWorld)
	{
		SCheckpoint &Checkpoint = m_vCheckpoints.back();
		const uint64_t CheckpointHash = SearchStateHash(*Checkpoint.m_pWorld, m_ClientId,
			Checkpoint.m_SafeMapGuideCursor, Checkpoint.m_StartingFreezeEgress,
			Checkpoint.m_FrozenStuckTicks);
		if(!IsInitialInputRejected(CheckpointHash, FailedInput, FailedActionDurationTicks))
		{
			// Keep the active search tier at the root so each failed first move
			// is replaced by a new one. A later checkpoint starts with the cheap tier.
			if(m_vCheckpoints.size() > 1)
				ResetSegmentBudget();
			if(StartSegmentSearch(*Checkpoint.m_pWorld, m_ClientId,
				Checkpoint.m_StartingFreezeEgress, Checkpoint.m_FrozenStuckTicks))
			{
				Checkpoint.m_SafeMapGuideCursor = m_SafeMapGuideCursor;
				RejectInitialInput(*Checkpoint.m_pWorld, m_ClientId, FailedInput,
					Checkpoint.m_SafeMapGuideCursor, Checkpoint.m_StartingFreezeEgress,
					Checkpoint.m_FrozenStuckTicks, FailedActionDurationTicks);
				return true;
			}
		}
	}

	// If the narrow action set is exhausted without hitting a numeric budget,
	// make one wider pass with directional hook combinations before rewinding.
	if(m_BudgetEscalation < FENBOT_MAX_HOOK_SEARCH_LEVEL &&
		!m_vCheckpoints.empty() && m_vCheckpoints.back().m_pWorld)
	{
		++m_BudgetEscalation;
		if(StartSegmentSearch(*m_vCheckpoints.back().m_pWorld, m_ClientId,
			m_vCheckpoints.back().m_StartingFreezeEgress, m_vCheckpoints.back().m_FrozenStuckTicks))
		{
			m_vCheckpoints.back().m_SafeMapGuideCursor = m_SafeMapGuideCursor;
			return true;
		}
	}

	return BacktrackToPreviousCheckpoint();
}

bool CFenbotPlanner::BeginSearch(CGameWorld &Source, int ClientId, int GoalMode, vec2 RequestedGoal, int SearchMode,
	int WaypointTiles, bool AllowWeapons, const std::vector<std::pair<vec2, vec2>> &GuideSegments, bool AvoidFreezes)
{
	Clear();
	m_HazardClearanceCache.reserve(4096);
	CCollision *pCollision = Source.Collision();
	CCharacter *pCharacter = Source.GetCharacterById(ClientId);
	if(!pCollision || !pCharacter)
		return false;

	m_GoalMode = std::clamp(GoalMode, 0, 2);
	vec2 Goal = RequestedGoal;
	if(m_GoalMode == 0)
	{
		const int Width = pCollision->GetWidth();
		const int Height = pCollision->GetHeight();
		const int64_t CellCount = (int64_t)Width * Height;
		if(Width <= 0 || Height <= 0 || CellCount <= 0 || CellCount > 1500000)
			return false;
		m_FinishScanCellCount = (int)CellCount;
	}
	else if(pCollision->GetPureMapIndex(Goal) < 0)
		return false;

	if(m_GoalMode == 2)
	{
		Goal.x = std::floor(Goal.x / FENBOT_TILE_SIZE) * FENBOT_TILE_SIZE + 16.0f;
		Goal.y = std::floor(Goal.y / FENBOT_TILE_SIZE) * FENBOT_TILE_SIZE + 16.0f;
	}

	m_SearchMode = std::clamp(SearchMode, 0, 2);
	m_BudgetEscalation = 0;
	m_AllowWeapons = AllowWeapons;
	m_AvoidFreezes = AvoidFreezes;
	m_BacktrackCount = 0;
	m_CompletedCheckpointCount = 0;
	m_SearchStartedAt = time_get();
	ResetSegmentBudget();
	// No wall-clock deadline for the overall route: verified checkpoints remain
	// available until the route is solved or the user stops the planner.
	m_SearchElapsedMilliseconds = 0;
	m_Goal = Goal;
	m_SearchGoal = Goal;
	m_GoalValid = m_GoalMode != 0;
	m_ClientId = ClientId;
	m_WaypointTiles = std::clamp(WaypointTiles, 2, 20);
	m_vRequestedGuideSegments = GuideSegments;
	m_SegmentRetryCount = 0;
	m_AccumulatedRouteFrames = 0;
	m_vCheckpoints.clear();
	m_StartPosition = pCharacter->Core()->m_Pos;
	m_pInitialWorld = &Source;
	m_InitializationPending = true;
	m_InitializationPhase = 0;
	m_FinishScanIndex = 0;
	m_FinishScanBestDistance = std::numeric_limits<float>::max();
	m_FinishScanBestGoal = Goal;
	m_LastAdvanceAt = 0;
	m_Searching = true;
	m_Solved = false;
	m_FinishedSignal = false;
	return true;
}

bool CFenbotPlanner::AdvanceSearch()
{
	if(!m_Searching)
		return false;

	const int64_t AdvanceNow = time_get();
	if(m_pPendingPreviewPath)
		RefreshRoutePreview(m_pPendingPreviewPath);
	const int AdvanceIntervalMilliseconds = m_SearchMode == 0 ? FENBOT_FAST_ADVANCE_INTERVAL_MILLISECONDS :
		(m_SearchMode == 1 ? FENBOT_NORMAL_ADVANCE_INTERVAL_MILLISECONDS : FENBOT_DEEP_ADVANCE_INTERVAL_MILLISECONDS);
	const int64_t AdvanceInterval = std::max<int64_t>(1, time_freq() * AdvanceIntervalMilliseconds / 1000);
	if(m_LastAdvanceAt > 0 && AdvanceNow - m_LastAdvanceAt < AdvanceInterval)
	{
		if(m_SearchStartedAt > 0)
			m_SearchElapsedMilliseconds = (int)((AdvanceNow - m_SearchStartedAt) * 1000 / time_freq());
		return false;
	}
	m_LastAdvanceAt = AdvanceNow;
	// Run in short, regularly spaced slices instead of consuming a slice on
	// every render frame. This bounds background CPU use and keeps planning
	// visibly incremental even on high-FPS clients.
	const int SliceMicroseconds = m_SearchMode == 0 ? FENBOT_FAST_SLICE_MICROSECONDS :
		(m_SearchMode == 1 ? FENBOT_NORMAL_SLICE_MICROSECONDS : FENBOT_DEEP_SLICE_MICROSECONDS);
	const int64_t SliceDeadline = AdvanceNow + std::max<int64_t>(1, time_freq() * SliceMicroseconds / 1000000);
	int SliceOperations = 0;
	while(m_Searching && time_get() < SliceDeadline && SliceOperations < FENBOT_MAX_OPERATIONS_PER_SLICE)
	{
		++SliceOperations;
		const int64_t Now = time_get();
		m_SearchElapsedMilliseconds = 0;
		if(m_SearchStartedAt > 0)
			m_SearchElapsedMilliseconds = (int)((Now - m_SearchStartedAt) * 1000 / time_freq());
		if(m_InitializationPending)
		{
			if(m_InitializationPhase == 0)
			{
				if(!m_pInitialWorld || !m_pInitialWorld->Collision() ||
					!m_pInitialWorld->GetCharacterById(m_ClientId))
				{
					FinishSearch(false);
					break;
				}
				m_pInitialWorldSnapshot = std::make_unique<CGameWorld>();
				MacroPractice::CopyWorldDetached(*m_pInitialWorldSnapshot, *m_pInitialWorld);
				m_pInitialWorldSnapshot->m_LocalClientId = m_ClientId;
				if(CCharacter *pStartCharacter = m_pInitialWorldSnapshot->GetCharacterById(m_ClientId))
					m_StartPosition = pStartCharacter->Core()->m_Pos;
				m_pInitialWorld = nullptr;
				m_InitializationPhase = 1;
				break;
			}
			if(m_InitializationPhase == 1)
			{
				if(m_GoalMode == 0)
				{
					CGameWorld *pInitialWorld = m_pInitialWorldSnapshot.get();
					CCollision *pCollision = pInitialWorld ? pInitialWorld->Collision() : nullptr;
					if(!pCollision || !pInitialWorld->GetCharacterById(m_ClientId) ||
						pCollision->GetWidth() <= 0 ||
						(int64_t)pCollision->GetWidth() * pCollision->GetHeight() != m_FinishScanCellCount)
					{
						FinishSearch(false);
						break;
					}
					const int Width = pCollision->GetWidth();
					while(m_FinishScanIndex < m_FinishScanCellCount && time_get() < SliceDeadline)
					{
						const int Index = m_FinishScanIndex++;
						if(pCollision->GetTileIndex(Index) != TILE_FINISH &&
							pCollision->GetFrontTileIndex(Index) != TILE_FINISH)
							continue;
						const int X = Index % Width;
						const int Y = Index / Width;
						const vec2 Candidate(X * FENBOT_TILE_SIZE + 16.0f, Y * FENBOT_TILE_SIZE + 16.0f);
						const float CandidateDistance = distance(m_StartPosition, Candidate);
						if(CandidateDistance < m_FinishScanBestDistance)
						{
							m_FinishScanBestDistance = CandidateDistance;
							m_FinishScanBestGoal = Candidate;
						}
					}
					if(m_FinishScanIndex < m_FinishScanCellCount)
						break;
					if(m_FinishScanBestDistance == std::numeric_limits<float>::max())
					{
						FinishSearch(false);
						break;
					}
					m_Goal = m_FinishScanBestGoal;
					m_SearchGoal = m_Goal;
					m_GoalValid = true;
				}
				m_InitializationPhase = 2;\n				continue;
			}
			if(m_InitializationPhase == 2)
			{
				if(!m_pInitialWorldSnapshot || !StartSegmentSearch(*m_pInitialWorldSnapshot, m_ClientId))
				{
					FinishSearch(false);
					break;
				}
				m_pInitialWorldSnapshot.reset();
				m_InitializationPhase = 3;\n				continue;
			}
			if(m_InitializationPhase == 3)
			{
				if(m_OpenSet.empty() || !(*m_OpenSet.begin())->m_pWorld)
				{
					FinishSearch(false);
					break;
				}
				const std::shared_ptr<SNode> &pRoot = *m_OpenSet.begin();
				SCheckpoint StartCheckpoint;
				StartCheckpoint.m_pWorld = pRoot->m_pWorld;
				StartCheckpoint.m_RouteFrameCount = 0;
				StartCheckpoint.m_SafeMapGuideCursor = pRoot->m_SafeMapGuideCursor;
				StartCheckpoint.m_StartingFreezeEgress = pRoot->m_StartingFreezeEgress;
				StartCheckpoint.m_FrozenStuckTicks = pRoot->m_FrozenStuckTicks;
				m_vCheckpoints.push_back(std::move(StartCheckpoint));
				m_InitializationPending = false;
				m_InitializationPhase = 0;
				continue;
			}
			FinishSearch(false);
			break;
		}
		// No segment or stall deadline: continue exploring until a checkpoint
		// is solved, every branch is exhausted, or the user presses Stop.
		if(!m_pExpandingNode)
		{
			if(m_pSolutionNode)
			{
				const float ExplorationMargin = m_SearchMode == 2 ? 24.0f : 0.0f;
				const bool FrontierCanImprove = !m_OpenSet.empty() &&
					(*m_OpenSet.begin())->m_Cost + (*m_OpenSet.begin())->m_Heuristic <= m_BestSolutionScore + ExplorationMargin;
				if(!FrontierCanImprove)
				{
					FinishCurrentSegment();
					if(!m_Searching)
						break;
					continue;
				}
			}
			if(m_OpenSet.empty())
			{
				FinishCurrentSegment();
				if(!m_Searching)
					break;
				continue;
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
			BuildActions(*m_pExpandingNode->m_pWorld, m_ClientId);
		}

		if(m_ActionIndex >= m_vCurrentActions.size())
		{
			m_pExpandingNode.reset();
			m_vCurrentActions.clear();
			continue;
		}

		const std::shared_ptr<SNode> Parent = m_pExpandingNode;
		const SAction Action = m_vCurrentActions[m_ActionIndex++];
		const int ClientId = Parent->m_pWorld->m_LocalClientId;
		CCharacter *pParentCharacter = Parent->m_pWorld->GetCharacterById(ClientId);
		if(!pParentCharacter)
			continue;

		bool EasyStraightGuide = false;
		int EasyGuideDirection = 0;
		if(m_SearchMode <= 1 && m_AvoidFreezes &&
			Parent->m_SafeMapGuideCursor < m_vSafeMapGuidePoints.size())
		{
			const size_t GuideTargetIndex = std::min(
				Parent->m_SafeMapGuideCursor + 3, m_vSafeMapGuidePoints.size() - 1);
			const vec2 GuideTarget = m_vSafeMapGuidePoints[GuideTargetIndex];
			const vec2 CurrentPosition = pParentCharacter->Core()->m_Pos;
			const vec2 GuideDelta = GuideTarget - CurrentPosition;
			if(std::abs(GuideDelta.x) >= 72.0f && std::abs(GuideDelta.y) <= 14.0f)
			{
				EasyGuideDirection = GuideDelta.x > 0.0f ? 1 : -1;
				bool Clear = true;
				for(int Sample = 1; Sample <= 6; ++Sample)
				{
					const vec2 SamplePosition = CurrentPosition + GuideDelta * (Sample / 6.0f);
					const int SampleTile = Parent->m_pWorld->Collision()->GetPureMapIndex(SamplePosition);
					if(SampleTile < 0 ||
						Parent->m_pWorld->Collision()->TestBox(SamplePosition, vec2(28.0f, 28.0f)) ||
						IsMapHazardTile(*Parent->m_pWorld->Collision(), SampleTile))
					{
						Clear = false;
						break;
					}
				}
				EasyStraightGuide = Clear;
			}
		}
		// Long walk commands are only expanded after a clear horizontal lane
		// has been verified. Hooked/jumping actions retain their tick-by-tick
		// safety validation even when they use a longer held input.
		// Short 2- and 4-tick walk commands are essential for precise timing;
		// only long holds require a fully verified straight safe corridor.
		if(Action.m_DurationTicks > 4 && !Action.m_Hook && Action.m_Jump == 0 &&
			(!EasyStraightGuide || Action.m_Direction != EasyGuideDirection))
			continue;
		if(!m_pWorkingWorld)
			m_pWorkingWorld = std::make_unique<CGameWorld>();
		MacroPractice::CopyWorldDetached(*m_pWorkingWorld, *Parent->m_pWorld);
		m_pWorkingWorld->m_LocalClientId = ClientId;
		CGameWorld &WorkingWorld = *m_pWorkingWorld;
		if(m_AllowWeapons)
			WorkingWorld.m_WorldConfig.m_PredictWeapons = true;
		CCharacter *pCharacter = WorkingWorld.GetCharacterById(ClientId);
		if(!pCharacter)
			continue;
		if(Action.m_WeaponMode != 0)
		{
			if(!pCharacter->GetWeaponGot(Action.m_Weapon) || pCharacter->GetWeaponAmmo(Action.m_Weapon) == 0)
				continue;
			if(Action.m_WeaponMode == 1 && pCharacter->GetActiveWeapon() == Action.m_Weapon)
				continue;
			if(Action.m_WeaponMode == 2 &&
				(pCharacter->GetActiveWeapon() != Action.m_Weapon || pCharacter->GetReloadTimer() > 0))
				continue;
		}

		const int PreviousDirection = pParentCharacter->GetInput().m_Direction;
		const vec2 StartPosition = pParentCharacter->Core()->m_Pos;

		CNetObj_PlayerInput Input = pCharacter->GetInput();
		Input.m_PlayerFlags = PLAYERFLAG_PLAYING;
		Input.m_Direction = Action.m_Direction;
		Input.m_Jump = Action.m_Jump;
		Input.m_Hook = Action.m_Hook;
		Input.m_WantedWeapon = Action.m_WeaponMode == 1 ? Action.m_Weapon + 1 : 0;
		if(Input.m_NextWeapon & 1)
			++Input.m_NextWeapon;
		if(Input.m_PrevWeapon & 1)
			++Input.m_PrevWeapon;
		Input.m_NextWeapon &= INPUT_STATE_MASK;
		Input.m_PrevWeapon &= INPUT_STATE_MASK;
		if(Action.m_WeaponMode == 2)
		{
			if(!(Input.m_Fire & 1))
				++Input.m_Fire;
		}
		else if(Input.m_Fire & 1)
			++Input.m_Fire;
		Input.m_Fire &= INPUT_STATE_MASK;

		// Hook and weapon actions use explicit aim directions; ordinary walking
		// keeps its aim toward the active waypoint.
		vec2 AimDirection = m_SearchGoal - StartPosition;
		const int AimDirectionIndex = Action.m_WeaponMode == 2 ? Action.m_WeaponDirection : Action.m_AimDirection;
		if(AimDirectionIndex >= 1 && AimDirectionIndex <= 64)
		{
			const float Angle = (float)(AimDirectionIndex - 1) *
				(2.0f * 3.14159265358979323846f / 64.0f);
			AimDirection = vec2(std::cos(Angle), std::sin(Angle));
		}
		if(length(AimDirection) < 0.01f)
			AimDirection = vec2(1.0f, 0.0f);
		AimDirection = normalize(AimDirection) * 1000.0f;
		Input.m_TargetX = round_to_int(AimDirection.x);
		Input.m_TargetY = round_to_int(AimDirection.y);

		if(Parent->m_Depth == 0 && IsInitialInputRejected(Parent->m_StateHash, Input, Action.m_DurationTicks))
			continue;
		if(Parent->m_Depth == 0)
		{
			m_LastAttemptedInitialInput = Input;
			m_LastAttemptedInitialActionDurationTicks = Action.m_DurationTicks;
			m_HasLastAttemptedInitialInput = true;
		}

		std::vector<SFenbotFrame> vActionFrames;
		vActionFrames.reserve(Action.m_DurationTicks);
		int ChildFrozenStuckTicks = Parent->m_FrozenStuckTicks;
		bool ChildStartingFreezeEgress = Parent->m_StartingFreezeEgress;
		bool EnteredNormalFreeze = false;
		bool ReachedGoal = false;
		bool Valid = true;

		// Simulate every tick of a held command in the detached world. This
		// recreates V108's long actions while still validating every intermediate
		// position against the current planner's freeze/death safety rules.
		for(int Tick = 0; Tick < Action.m_DurationTicks; ++Tick)
		{
			pCharacter = WorkingWorld.GetCharacterById(ClientId);
			if(!pCharacter)
			{
				Valid = false;
				break;
			}

			const CCharacterCore Before = pCharacter->GetCore();
			const int BeforeWeapon = pCharacter->GetActiveWeapon();
			const int BeforeAttackTick = pCharacter->GetAttackTick();
			const int BeforeFreezeTime = pCharacter->m_FreezeTime;
			const bool BeforeFrozen = pCharacter->m_FrozenLastTick;

			pCharacter->OnPredictedInput(&Input);
			pCharacter->OnDirectInput(&Input);
			++WorkingWorld.m_GameTick;
			WorkingWorld.Tick();

			pCharacter = WorkingWorld.GetCharacterById(ClientId);
			if(!pCharacter)
			{
				Valid = false;
				break;
			}

			const int ChildMapTile = WorkingWorld.Collision()->GetPureMapIndex(pCharacter->Core()->m_Pos);
			const bool OnFreezeTile = ChildMapTile >= 0 && IsFreezeMapTile(*WorkingWorld.Collision(), ChildMapTile);
			const CCharacterCore &AfterCore = *pCharacter->Core();
			const bool Frozen = pCharacter->m_FreezeTime > 0 || pCharacter->m_FrozenLastTick ||
				AfterCore.m_DeepFrozen || AfterCore.m_LiveFrozen || (AfterCore.m_IsInFreeze && OnFreezeTile);

			const bool OnInitialFreezeTile = ChildMapTile == m_StartMapTile && OnFreezeTile;
			if(ChildStartingFreezeEgress && !Frozen && !OnInitialFreezeTile)
				ChildStartingFreezeEgress = false;
			if(!IsSafe(WorkingWorld, ClientId, ChildStartingFreezeEgress))
			{
				Valid = false;
				break;
			}

			const bool FrozenWithoutEscape = Frozen && distance(Before.m_Pos, AfterCore.m_Pos) <= 1.5f;
			const bool FrozenAndEnclosed = FrozenWithoutEscape &&
				!HasSafeAdjacentTile(*WorkingWorld.Collision(), AfterCore.m_Pos);
			ChildFrozenStuckTicks = FrozenWithoutEscape ? ChildFrozenStuckTicks + 1 : 0;
			if(FrozenAndEnclosed || ChildFrozenStuckTicks >= FENBOT_FULL_FREEZE_STUCK_TICKS)
			{
				Valid = false;
				break;
			}

			EnteredNormalFreeze |= BeforeFreezeTime <= 0 && !BeforeFrozen &&
				(pCharacter->m_FreezeTime > 0 || pCharacter->m_FrozenLastTick);

			SFenbotFrame Frame;
			CaptureFrame(Frame, *pCharacter, Input, WorkingWorld.m_GameTick,
				Before, BeforeWeapon, BeforeAttackTick, BeforeFreezeTime, BeforeFrozen);
			if(Tick == 0)
				Frame.m_ActionDurationTicks = Action.m_DurationTicks;
			vActionFrames.push_back(std::move(Frame));

			if(IsGoal(WorkingWorld, ClientId))
			{
				ReachedGoal = true;
				break;
			}
		}

		if(!Valid || vActionFrames.empty())
			continue;
		pCharacter = WorkingWorld.GetCharacterById(ClientId);
		if(!pCharacter)
			continue;
		++m_ExpandedNodes;

		const CCharacterCore &AfterCore = *pCharacter->Core();
		const vec2 EndPosition = AfterCore.m_Pos;
		const int ExecutedTicks = (int)vActionFrames.size();
		const float DistanceBefore = distance(StartPosition, m_SearchGoal);
		const float DistanceAfter = distance(EndPosition, m_SearchGoal);
		const float RetreatPenalty = std::clamp(
			std::max(0.0f, DistanceAfter - DistanceBefore - 2.0f) * 0.075f, 0.0f, 2.4f);
		const float FreezeEntryPenalty = EnteredNormalFreeze ? 30.0f : 0.0f;
		float HazardRiskPenalty = 0.0f;
		if(m_AvoidFreezes && WorkingWorld.Collision())
		{
			float RiskSum = 0.0f;
			float RiskPeak = 0.0f;
			for(const SFenbotFrame &Frame : vActionFrames)
			{
				const float Risk = HazardProximityPenalty(*WorkingWorld.Collision(), Frame.m_Position, Frame.m_Velocity, m_HazardClearanceCache);
				RiskSum += Risk;
				RiskPeak = std::max(RiskPeak, Risk);
			}
			const float RiskAverage = RiskSum / (float)vActionFrames.size();
			HazardRiskPenalty = std::min(RiskPeak * 0.90f + RiskAverage * 0.90f, 3.2f);
		}
		const float HookActionPenalty = Action.m_Hook ?
			(m_SearchMode == 0 && m_AvoidFreezes ? 0.02f : 0.06f) : 0.0f;
		const float MovementActionPenalty = (Action.m_Jump ? 0.35f : 0.0f) + HookActionPenalty;
		const float WeaponActionPenalty = Action.m_WeaponMode == 1 ? 0.12f : (Action.m_WeaponMode == 2 ? 0.32f : 0.0f);
		float DirectionActionPenalty = 0.0f;
		if(Action.m_Direction != PreviousDirection)
		{
			if(PreviousDirection != 0 && Action.m_Direction == -PreviousDirection)
				DirectionActionPenalty = m_SearchMode == 0 ? 0.62f : 0.38f;
			else if(Action.m_Direction == 0)
				DirectionActionPenalty = 0.14f;
			else
				DirectionActionPenalty = 0.06f;
		}
		const vec2 ToGoal = m_SearchGoal - StartPosition;
		if(Action.m_Direction != 0 && std::abs(ToGoal.x) > 8.0f && Action.m_Direction * ToGoal.x < 0.0f)
			DirectionActionPenalty += m_SearchMode == 0 ? 0.55f : 0.30f;
		float TravelDistance = 0.0f;
		vec2 PreviousPosition = StartPosition;
		for(const SFenbotFrame &Frame : vActionFrames)
		{
			TravelDistance += distance(PreviousPosition, Frame.m_Position);
			PreviousPosition = Frame.m_Position;
		}
		const vec2 ProgressDirection = length(ToGoal) > 1.0f ? normalize(ToGoal) : vec2(1.0f, 0.0f);
		const float ForwardProgress = dot(EndPosition - StartPosition, ProgressDirection);
		const float CurvingDistance = std::max(0.0f, TravelDistance - ForwardProgress - 8.0f);
		const float CurvingPenalty = std::min(CurvingDistance * (Action.m_Hook ? 0.018f : 0.035f), 1.8f);
		const float ActionComplexityPenalty = MovementActionPenalty + WeaponActionPenalty +
			DirectionActionPenalty + RetreatPenalty + CurvingPenalty;
		const float ChildCost = Parent->m_Cost + (float)ExecutedTicks +
			ActionComplexityPenalty + FreezeEntryPenalty + HazardRiskPenalty;
		const int ChildFirstAction = Parent->m_Depth == 0 ? ActionSignature(Action) : Parent->m_FirstAction;
		const float ChildHeuristic = EstimateRemainingTicks(WorkingWorld, ClientId);
		const size_t ChildSafeMapGuideCursor = m_AvoidFreezes ?
			FindSafeMapGuideCursor(EndPosition, Parent->m_SafeMapGuideCursor) :
			Parent->m_SafeMapGuideCursor;
		const uint64_t ChildStateHash = SearchStateHash(WorkingWorld, ClientId, ChildSafeMapGuideCursor,
			ChildStartingFreezeEgress, ChildFrozenStuckTicks);

		const auto Existing = m_BestCosts.find(ChildStateHash);
		if(Existing != m_BestCosts.end() && Existing->second <= ChildCost)
			continue;
		m_BestCosts[ChildStateHash] = ChildCost;

		std::shared_ptr<const SPathLink> ChildPath = Parent->m_pPath;
		for(const SFenbotFrame &Frame : vActionFrames)
			ChildPath = std::make_shared<SPathLink>(SPathLink{ChildPath, Frame});

		auto Child = std::make_shared<SNode>();
		Child->m_pPath = std::move(ChildPath);
		Child->m_Depth = Parent->m_Depth + 1;
		Child->m_FrozenStuckTicks = ChildFrozenStuckTicks;
		Child->m_StartingFreezeEgress = ChildStartingFreezeEgress;
		Child->m_SafeMapGuideCursor = ChildSafeMapGuideCursor;
		Child->m_Cost = ChildCost;
		Child->m_FirstAction = ChildFirstAction;
		Child->m_Heuristic = ChildHeuristic;
		Child->m_StateHash = ChildStateHash;
		auto PreserveWorkingWorld = [&]() {
			if(!Child->m_pWorld)
			{
				Child->m_pWorld = std::move(m_pWorkingWorld);
				Child->m_pWorld->m_LocalClientId = ClientId;
			}
		};

		const float PartialScore = ChildCost + ChildHeuristic;
		const bool BetterPartialScore = !m_pBestPartial || PartialScore < m_BestPartialScore;
		const bool BetterForwardProgress = m_pBestPartialNode &&
			ChildHeuristic + 0.35f < m_BestHeuristic && PartialScore <= m_BestPartialScore + 1.0f;
		if(BetterPartialScore || BetterForwardProgress)
		{
			PreserveWorkingWorld();
			m_BestPartialScore = std::min(m_BestPartialScore, PartialScore);
			m_BestHeuristic = std::min(m_BestHeuristic, ChildHeuristic);
			m_pBestPartial = Child->m_pPath;
			m_pBestPartialNode = Child;
			if(!m_pSolutionPath)
				RefreshRoutePreview(m_pBestPartial);
		}

		if(ReachedGoal || IsGoal(WorkingWorld, ClientId))
		{
			const float SolutionScore = ChildCost + ChildHeuristic;
			if(!m_pSolutionPath || SolutionScore < m_BestSolutionScore)
			{
				PreserveWorkingWorld();
				m_BestSolutionScore = SolutionScore;
				m_pSolutionPath = Child->m_pPath;
				m_pSolutionNode = Child;
				RefreshRoutePreview(m_pSolutionPath);
			}
			continue;
		}

		PreserveWorkingWorld();
		m_OpenSet.insert(Child);
		// V108 kept a narrow beam instead of allowing explored states to grow
		// without bound. Retain the cheapest frontier entries and release the
		// hash for discarded entries so they can be reconsidered after a rewind.
		const size_t FrontierLimit = m_SearchMode == 0 ? FENBOT_FAST_FRONTIER_LIMIT :
			(m_SearchMode == 1 ? FENBOT_NORMAL_FRONTIER_LIMIT : FENBOT_DEEP_FRONTIER_LIMIT);
		if(m_OpenSet.size() > FrontierLimit)
		{
			auto Worst = std::prev(m_OpenSet.end());
			const std::shared_ptr<SNode> pWorstNode = *Worst;
			const auto WorstCost = m_BestCosts.find(pWorstNode->m_StateHash);
			if(WorstCost != m_BestCosts.end() &&
				WorstCost->second >= pWorstNode->m_Cost - 0.0001f)
				m_BestCosts.erase(WorstCost);
			m_OpenSet.erase(Worst);
		}
	}
	if(m_SearchStartedAt > 0)
		m_SearchElapsedMilliseconds = (int)((time_get() - m_SearchStartedAt) * 1000 / time_freq());
	return TakeFinished();
}

vec2 CFenbotPlanner::CurrentSearchPosition() const
{
	CGameWorld *pWorld = m_pWorkingWorld.get();
	if(!pWorld && m_pExpandingNode && m_pExpandingNode->m_pWorld)
		pWorld = m_pExpandingNode->m_pWorld.get();
	if(!pWorld && m_pBestPartialNode && m_pBestPartialNode->m_pWorld)
		pWorld = m_pBestPartialNode->m_pWorld.get();
	if(!pWorld && m_pSolutionNode && m_pSolutionNode->m_pWorld)
		pWorld = m_pSolutionNode->m_pWorld.get();

	if(pWorld)
	{
		CCharacter *pCharacter = pWorld->GetCharacterById(m_ClientId);
		if(pCharacter)
			return pCharacter->Core()->m_Pos;
	}
	if(!m_vMainRoute.empty())
		return m_vMainRoute.back().m_Position;
	return m_StartPosition;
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
