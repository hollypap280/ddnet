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

// [AUTO-UNFREEZE] laser self-unfreeze planning and movement ownership.
namespace
{

	bool IsActiveTimedFreezeIndex(CGameWorld &World, int Index, int Team)
	{
		CCollision *pCollision = World.Collision();
		if(!pCollision || Index < 0)
			return false;
		if(pCollision->GetTileIndex(Index) == TILE_FREEZE ||
			pCollision->GetFrontTileIndex(Index) == TILE_FREEZE)
			return true;
		if(pCollision->GetSwitchType(Index) != TILE_FREEZE)
			return false;
		const int Number = pCollision->GetSwitchNumber(Index);
		// Switch zero has no toggle state: its freeze tile is always active.
		if(Number == 0)
			return true;
		if(Number < 0)
			return false;
		const auto &vSwitchers = World.Switchers();
		return Team >= 0 && Team < NUM_DDRACE_TEAMS &&
		       Number < (int)vSwitchers.size() && vSwitchers[Number].m_aStatus[Team];
	}

	bool IsActiveTimedFreezeAt(CGameWorld &World, vec2 Pos, int Team)
	{
		CCollision *pCollision = World.Collision();
		return pCollision && IsActiveTimedFreezeIndex(World, pCollision->GetPureMapIndex(Pos), Team);
	}

	bool IsActiveHardFreezeIndex(CGameWorld &World, int Index, int Team)
	{
		CCollision *pCollision = World.Collision();
		if(!pCollision || Index < 0)
			return false;
		auto IsHardFreeze = [](int Tile) { return Tile == TILE_DFREEZE || Tile == TILE_LFREEZE; };
		if(IsHardFreeze(pCollision->GetTileIndex(Index)) || IsHardFreeze(pCollision->GetFrontTileIndex(Index)))
			return true;
		const int SwitchType = pCollision->GetSwitchType(Index);
		if(!IsHardFreeze(SwitchType))
			return false;
		const int Number = pCollision->GetSwitchNumber(Index);
		if(Number == 0)
			return true;
		if(Number < 0 || Team < 0 || Team >= NUM_DDRACE_TEAMS || Number >= (int)World.Switchers().size())
			return false;
		return World.Switchers()[Number].m_aStatus[Team];
	}

	bool IsActiveHardFreezeAt(CGameWorld &World, vec2 Pos, int Team)
	{
		CCollision *pCollision = World.Collision();
		return pCollision && IsActiveHardFreezeIndex(World, pCollision->GetPureMapIndex(Pos), Team);
	}

	uint64_t LaserUnfreezeSwitchStateHash(CGameWorld &World, int Team, SLaserUnfreezeSearchState *pState)
	{
		CCollision *pCollision = World.Collision();
		if(!pCollision)
			return 0;
		const int CurrentTick = World.GameTick();
		if(pState && pState->m_pCollision == pCollision &&
			pState->m_Team == Team && pState->m_SwitchStateHashTick == CurrentTick)
			return pState->m_SwitchStateHash;

		uint64_t Hash = 1469598103934665603ULL;
		if(Team >= 0 && Team < NUM_DDRACE_TEAMS)
		{
			for(const auto &Switcher : World.Switchers())
			{
				Hash ^= Switcher.m_aStatus[Team] ? 1ULL : 0ULL;
				Hash *= 1099511628211ULL;
			}
		}
		if(pState)
		{
			if(pState->m_pCollision != pCollision || pState->m_Team != Team ||
				pState->m_SwitchStateHash != Hash)
				pState->m_MTileHazards.clear();
			pState->m_pCollision = pCollision;
			pState->m_Team = Team;
			pState->m_SwitchStateHash = Hash;
			pState->m_SwitchStateHashTick = CurrentTick;
		}
		return Hash;
	}

	unsigned char LaserUnfreezeTileHazardFlags(CGameWorld &World, int Index, int Team)
	{
		CCollision *pCollision = World.Collision();
		if(!pCollision || Index < 0)
			return 0;
		unsigned char Flags = 0;
		if(IsActiveTimedFreezeIndex(World, Index, Team))
			Flags |= 1;
		if(IsActiveHardFreezeIndex(World, Index, Team))
			Flags |= 4;
		if(pCollision->GetTileIndex(Index) == TILE_DEATH ||
			pCollision->GetFrontTileIndex(Index) == TILE_DEATH)
			Flags |= 2;
		else if(pCollision->GetSwitchType(Index) == TILE_DEATH)
		{
			const int Number = pCollision->GetSwitchNumber(Index);
			if(Number > 0 && (Team < 0 || Team >= NUM_DDRACE_TEAMS ||
						 Number >= (int)World.Switchers().size() ||
						 World.Switchers()[Number].m_aStatus[Team]))
				Flags |= 2;
		}
		return Flags;
	}

	// Return false only when no tee-sized path reaches the edge of a bounded
	// collision window. Ambiguous/out-of-map starts stay open so this shortcut
	// cannot falsely reject a route that the full solver could find.
	bool HasReachableEscapeCell(CGameWorld &World, vec2 Position, int Team,
		SLaserUnfreezeSearchState *pSearchState, int64_t SearchDeadline)
	{
		CCollision *pCollision = World.Collision();
		if(!pCollision)
			return true;

		const int Width = pCollision->GetWidth();
		const int Height = pCollision->GetHeight();
		const int StartIndex = pCollision->GetPureMapIndex(Position);
		if(Width <= 0 || Height <= 0 || StartIndex < 0 || StartIndex >= Width * Height)
			return true;

		const uint64_t SwitchHash = LaserUnfreezeSwitchStateHash(World, Team, pSearchState);
		constexpr int WindowRadius = 8;
		constexpr int WindowSize = WindowRadius * 2 + 1;
		constexpr int CellCount = WindowSize * WindowSize;
		const int StartX = StartIndex % Width;
		const int StartY = StartIndex / Width;
		const vec2 StartCellCenter(StartX * 32.0f + 16.0f, StartY * 32.0f + 16.0f);
		// The cell graph is centered on tile centers. If the tee is far from
		// that center or its real 28x28 box does not fit at the current point,
		// stay conservative and let the complete V167-style route solver run.
		if(distance(Position, StartCellCenter) > 6.0f ||
			!pCollision->TestBox(Position, CCharacterCore::PhysicalSizeVec2()))
			return true;
		const int StartOffsetX = round_to_int(Position.x - StartCellCenter.x);
		const int StartOffsetY = round_to_int(Position.y - StartCellCenter.y);

		struct SDepFreezeCache
		{
			const CCollision *m_pCollision = nullptr;
			const CLayers *m_pLayers = nullptr;
			const CTile *m_pGameLayer = nullptr;
			const CTile *m_pFrontLayer = nullptr;
			const CSwitchTile *m_pSwitchLayer = nullptr;
			const CTuneTile *m_pTuneLayer = nullptr;
			int m_HighestSwitchNumber = 0;
			int m_StartIndex = -1;
			int m_StartOffsetX = 0;
			int m_StartOffsetY = 0;
			int m_Team = -1;
			int m_Width = 0;
			int m_Height = 0;
			uint64_t m_SwitchHash = 0;
			bool m_HasResult = false;
			bool m_HasEscape = true;
		};
		static thread_local SDepFreezeCache s_Cache;
		if(s_Cache.m_HasResult && s_Cache.m_pCollision == pCollision &&
			s_Cache.m_pLayers == pCollision->Layers() &&
			s_Cache.m_pGameLayer == pCollision->GameLayer() &&
			s_Cache.m_pFrontLayer == pCollision->FrontLayer() &&
			s_Cache.m_pSwitchLayer == pCollision->SwitchLayer() &&
			s_Cache.m_pTuneLayer == pCollision->TuneLayer() &&
			s_Cache.m_HighestSwitchNumber == pCollision->m_HighestSwitchNumber &&
			s_Cache.m_StartIndex == StartIndex &&
			s_Cache.m_StartOffsetX == StartOffsetX && s_Cache.m_StartOffsetY == StartOffsetY &&
			s_Cache.m_Team == Team &&
			s_Cache.m_Width == Width && s_Cache.m_Height == Height &&
			s_Cache.m_SwitchHash == SwitchHash)
			return s_Cache.m_HasEscape;

		std::array<unsigned char, CellCount> aPassable{};
		std::array<unsigned char, CellCount> aVisited{};
		std::array<int, CellCount> aQueue{};
		auto IsPassable = [&](int LocalX, int LocalY) {
			if(LocalX < 0 || LocalX >= WindowSize || LocalY < 0 || LocalY >= WindowSize)
				return false;
			const int MapX = StartX + LocalX - WindowRadius;
			const int MapY = StartY + LocalY - WindowRadius;
			if(MapX < 0 || MapX >= Width || MapY < 0 || MapY >= Height)
				return false;
			const int LocalIndex = LocalY * WindowSize + LocalX;
			if(aPassable[LocalIndex] == 0)
			{
				const vec2 CellCenter(MapX * 32.0f + 16.0f, MapY * 32.0f + 16.0f);
				aPassable[LocalIndex] = pCollision->TestBox(CellCenter, CCharacterCore::PhysicalSizeVec2()) ? 1 : 2;
			}
			return aPassable[LocalIndex] == 2;
		};

		// A pair of passable tile centers is not enough to prove a real tee
		// path: a diagonal or narrow corner can still clip the 28x28 box.
		// Sweep the box between neighboring centers before adding that edge.
		bool ProbeBudgetExpired = false;
		auto CanTraverse = [&](int FromX, int FromY, int ToX, int ToY) {
			const vec2 From(StartX + FromX - WindowRadius, StartY + FromY - WindowRadius);
			const vec2 To(StartX + ToX - WindowRadius, StartY + ToY - WindowRadius);
			const vec2 Start = From * 32.0f + vec2(16.0f, 16.0f);
			const vec2 End = To * 32.0f + vec2(16.0f, 16.0f);
			const int Samples = std::max(1, (int)std::ceil(distance(Start, End) / 8.0f));
			for(int Sample = 1; Sample < Samples; ++Sample)
			{
				if((Sample & 3) == 0 && time_get() >= SearchDeadline)
				{
					ProbeBudgetExpired = true;
					return false;
				}
				const vec2 Probe = Start + (End - Start) * ((float)Sample / (float)Samples);
				if(!pCollision->TestBox(Probe, CCharacterCore::PhysicalSizeVec2()))
					return false;
			}
			return true;
		};

		// Seed the current tile even if the tee overlaps neighbouring blocks.
		// Every new cell must fit the full 28x28 character collision box.
		const int StartLocalIndex = WindowRadius * WindowSize + WindowRadius;
		aVisited[StartLocalIndex] = 1;
		int QueueHead = 0;
		int QueueTail = 0;
		aQueue[QueueTail++] = StartLocalIndex;
		static constexpr int s_aNeighborX[] = {1, -1, 0, 0, 1, -1, 1, -1};
		static constexpr int s_aNeighborY[] = {0, 0, 1, -1, 1, 1, -1, -1};
		bool HasEscape = false;
		while(QueueHead < QueueTail)
		{
			// The dep-freeze probe shares the same per-tick CPU deadline as the
			// laser solver. If the budget is gone, fail open and let the normal
			// solver defer its work instead of stalling the game tick here.
			if((QueueHead & 15) == 0 && time_get() >= SearchDeadline)
				return true;
			const int Current = aQueue[QueueHead++];
			const int CurrentX = Current % WindowSize;
			const int CurrentY = Current / WindowSize;
			if(CurrentX == 0 || CurrentX == WindowSize - 1 ||
				CurrentY == 0 || CurrentY == WindowSize - 1)
			{
				HasEscape = true;
				break;
			}

			for(int Neighbor = 0; Neighbor < 8; ++Neighbor)
			{
				const int NextX = CurrentX + s_aNeighborX[Neighbor];
				const int NextY = CurrentY + s_aNeighborY[Neighbor];
				const int Next = NextY * WindowSize + NextX;
				if(aVisited[Next] || !IsPassable(NextX, NextY))
					continue;
				if(!CanTraverse(CurrentX, CurrentY, NextX, NextY))
				{
					if(ProbeBudgetExpired)
						return true; // Do not cache a sealed result from an expired probe.
					continue;
				}
				// A diagonal move cannot squeeze between two blocked side cells.
				if(Neighbor >= 4 &&
					(!IsPassable(CurrentX + s_aNeighborX[Neighbor], CurrentY) ||
					 !IsPassable(CurrentX, CurrentY + s_aNeighborY[Neighbor])))
					continue;
				aVisited[Next] = 1;
				aQueue[QueueTail++] = Next;
			}
		}

		s_Cache.m_pCollision = pCollision;
		s_Cache.m_pLayers = pCollision->Layers();
		s_Cache.m_pGameLayer = pCollision->GameLayer();
		s_Cache.m_pFrontLayer = pCollision->FrontLayer();
		s_Cache.m_pSwitchLayer = pCollision->SwitchLayer();
		s_Cache.m_pTuneLayer = pCollision->TuneLayer();
		s_Cache.m_HighestSwitchNumber = pCollision->m_HighestSwitchNumber;
		s_Cache.m_StartIndex = StartIndex;
		s_Cache.m_StartOffsetX = StartOffsetX;
		s_Cache.m_StartOffsetY = StartOffsetY;
		s_Cache.m_Team = Team;
		s_Cache.m_Width = Width;
		s_Cache.m_Height = Height;
		s_Cache.m_SwitchHash = SwitchHash;
		s_Cache.m_HasResult = true;
		s_Cache.m_HasEscape = HasEscape;
		return HasEscape;
	}

	constexpr int MAX_LASER_UNFREEZE_BOUNCES = 64;

	struct SPredictedDraggerState
	{
		CDragger *m_pDragger;
		int m_TargetId;
		vec2 m_Position;
		vec2 m_Core;
	};

	bool FindLaserSelfUnfreezeAim(CGameWorld &World, CCharacter *pShooter,
		const std::vector<CCharacterCore> &vPredictedTeeCores,
		const std::vector<std::vector<SPredictedDraggerState>> &vPredictedDraggerHistory,
		const std::vector<int> &vPredictedMoveRestrictions, const std::vector<int> &vPredictedTuneZones, int FreezeInTicks,
		const vec2 *pCachedAim, bool AllowFullScan, bool QuickScan, vec2 *pAim,
		std::vector<vec2> *pPath, int *pBounceCount, int *pHitDelayTicks, CNetObj_PlayerInput *pEscapeInput,
		bool ZenBlockPrecision, SLaserUnfreezeSearchState *pSearchState, bool *pSearchComplete, int64_t SearchDeadline)
	{
		if(!pShooter || vPredictedTeeCores.empty() || vPredictedMoveRestrictions.size() < vPredictedTeeCores.size() ||
			vPredictedTuneZones.size() < vPredictedTeeCores.size() || !World.Collision() || !World.TuningList() ||
			!pAim || !pPath || !pBounceCount || !pHitDelayTicks || !pEscapeInput)
			return false;
		if(pSearchComplete)
			*pSearchComplete = false;
		if(AllowFullScan && (!pSearchState || !pSearchComplete))
			return false;

		if(AllowFullScan && !pSearchState->m_Active)
		{
			pSearchState->ResetSearch();
			pSearchState->m_Active = true;
			pSearchState->m_QuickScan = QuickScan;
		}
		// Limit all cached and full-search work to one bounded CPU slice per
		// server tick. Input prediction can call this helper several times in
		// the same tick; the next tick resumes from the saved candidate cursor.
		if(pSearchState)
		{
			if(pSearchState->m_LastBudgetTick == World.GameTick())
				return false;
			pSearchState->m_LastBudgetTick = World.GameTick();
		}
		const bool SearchQuickScan = AllowFullScan ? pSearchState->m_QuickScan : QuickScan;
		const vec2 StartPos = pShooter->Core()->m_Pos;
		const vec2 OriginalEntityPos = pShooter->m_Pos;
		const float TargetRadius = std::max(1.0f, pShooter->GetProximityRadius() - 0.5f);
		const int OwnerId = pShooter->GetCid();
		const bool DoDeferredTick = !World.m_WorldConfig.m_NoWeakHookAndBounce;
		const CNetObj_PlayerInput &EscapeInput = vPredictedTeeCores.front().m_Input;
		CCollision *pCollision = World.Collision();
		const int ShooterTeam = pShooter->Team();
		// Refresh switch state once per game tick; quick and full scans reuse
		// the same persistent per-map/per-team tile hazard cache.
		if(pSearchState)
			LaserUnfreezeSwitchStateHash(World, ShooterTeam, pSearchState);
		std::unordered_map<int, unsigned char> LocalTileHazardCache;
		auto &TileHazardCache = pSearchState ? pSearchState->m_MTileHazards : LocalTileHazardCache;
		if(TileHazardCache.bucket_count() < 8192)
			TileHazardCache.reserve(8192);
		auto CachedTileHazards = [&](int Index) -> unsigned char {
			if(Index < 0)
				return 0;
			auto It = TileHazardCache.find(Index);
			if(It != TileHazardCache.end())
				return It->second;
			if(TileHazardCache.size() >= 8192)
				TileHazardCache.clear();
			const unsigned char Flags = LaserUnfreezeTileHazardFlags(World, Index, ShooterTeam);
			TileHazardCache.emplace(Index, Flags);
			return Flags;
		};
		auto IsFreezeAtCached = [&](vec2 Position) {
			return (CachedTileHazards(pCollision->GetPureMapIndex(Position)) & 1) != 0;
		};
		auto IsDeathIndexCached = [&](int Index) {
			return (CachedTileHazards(Index) & 2) != 0;
		};
		auto CrossesFreezeCached = [&](vec2 From, vec2 To) {
			const float SegmentLength = distance(From, To);
			const int Samples = std::max(1, (int)std::ceil(SegmentLength / 4.0f));
			for(int Sample = 1; Sample <= Samples; ++Sample)
			{
				const vec2 Position = From + (To - From) * ((float)Sample / (float)Samples);
				if(IsFreezeAtCached(Position))
					return true;
			}
			return false;
		};
		// One deadline is shared with the movement forecast in ApplyLaserUnfreezeInput.
		auto SearchBudgetExpired = [&]() { return time_get() >= SearchDeadline; };

		std::vector<float> vLocalEscapeQuality;
		std::vector<CNetObj_PlayerInput> vLocalEscapeInputs;
		auto &vEscapeQuality = pSearchState ? pSearchState->m_vEscapeQuality : vLocalEscapeQuality;
		auto &vEscapeInputs = pSearchState ? pSearchState->m_vEscapeInputs : vLocalEscapeInputs;
		vEscapeQuality.assign(vPredictedTeeCores.size(), -1.0f);
		vEscapeInputs.resize(vPredictedTeeCores.size());
		const int DraggerUpdateInterval = std::max(1, (int)(World.GameTickSpeed() * 0.15f));

		float BestScore = std::numeric_limits<float>::max();
		float BestMissDistance = std::numeric_limits<float>::max();
		vec2 BestDirection(0.0f, 0.0f);
		std::vector<vec2> vLocalBestPath;
		auto &BestPath = pSearchState ? pSearchState->m_vBestPath : vLocalBestPath;
		BestPath.clear();
		int BestBounceCount = 0;
		int BestHitDelayTicks = 0;
		CNetObj_PlayerInput BestEscapeInput = EscapeInput;
		// Sweep the complete 360-degree circle, then spend the bounded refinement
		// budget only on the best geometric routes. The candidate cursor resumes
		// over later ticks, so this does not place the full sweep in one frame.
		const size_t MaxRefinedAngleCandidates = SearchQuickScan ? 36u : 48u;
		const float AngleCandidateSeparation = ZenBlockPrecision ? 0.35f * pi / 180.0f : (SearchQuickScan ? 0.55f : 0.75f) * pi / 180.0f;
		std::vector<SLaserUnfreezeSearchCandidate> vLocalAngleCandidates;
		auto &vAngleCandidates = AllowFullScan ? pSearchState->m_vCandidates :
							 (pSearchState ? pSearchState->m_vQuickCandidates : vLocalAngleCandidates);
		if(!AllowFullScan)
			vAngleCandidates.clear();

		auto RouteScore = [&](float MissDistance, float PathLength, int BounceCount, float CornerPenalty, int HitDelayTicks) {
			const float TeeSpeed = HitDelayTicks >= 0 && HitDelayTicks < (int)vPredictedTeeCores.size() ? length(vPredictedTeeCores[HitDelayTicks].m_Vel) : 0.0f;
			const float EscapeQuality = HitDelayTicks >= 0 && HitDelayTicks < (int)vEscapeQuality.size() ? vEscapeQuality[HitDelayTicks] : -1.0f;
			// Do not blindly choose the first possible hit: a tee with low speed
			// needs a verified exit window. Prefer a later, faster and safer hit
			// over an early hit that leaves almost no room to escape.
			const int TicksAfterFreeze = HitDelayTicks - FreezeInTicks;
			const int DesiredPostFreezeTicks = TeeSpeed >= 24.0f ? 1 : (TeeSpeed >= 12.0f ? 2 : 3);
			const float TimingScore = std::abs((float)TicksAfterFreeze - DesiredPostFreezeTicks) * (ZenBlockPrecision ? 180.0f : 140.0f);
			const float LateHitPenalty = TicksAfterFreeze > 6 ? 350.0f + (TicksAfterFreeze - 6) * 35.0f : 0.0f;
			const float AccuracyScore = MissDistance * 320.0f + PathLength * 0.10f + BounceCount * 90.0f + CornerPenalty * 2.0f;
			const float LowSpeedPenalty = std::max(0.0f, 16.0f - TeeSpeed) * 24.0f;
			const float EscapeQualityBonus = EscapeQuality >= 0.0f ? EscapeQuality * 70.0f : 0.0f;
			return TimingScore + LateHitPenalty + AccuracyScore + LowSpeedPenalty - EscapeQualityBonus;
		};
		auto AddAngleCandidate = [&](float Angle, float Score) {
			for(auto &Candidate : vAngleCandidates)
			{
				const float Difference = std::abs(std::remainder(Candidate.m_Angle - Angle, 2.0f * pi));
				if(Difference < AngleCandidateSeparation)
				{
					if(Score < Candidate.m_Score)
					{
						Candidate.m_Score = Score;
						Candidate.m_Angle = Angle;
					}
					std::sort(vAngleCandidates.begin(), vAngleCandidates.end(),
						[](const SLaserUnfreezeSearchCandidate &A, const SLaserUnfreezeSearchCandidate &B) { return A.m_Score < B.m_Score; });
					return;
				}
			}
			vAngleCandidates.push_back({Score, Angle});
			std::sort(vAngleCandidates.begin(), vAngleCandidates.end(),
				[](const SLaserUnfreezeSearchCandidate &A, const SLaserUnfreezeSearchCandidate &B) { return A.m_Score < B.m_Score; });
			if(vAngleCandidates.size() > MaxRefinedAngleCandidates)
				vAngleCandidates.resize(MaxRefinedAngleCandidates);
		};

		auto CanEscapeAfterUnfreeze = [&](int HitDelayTicks, CNetObj_PlayerInput *pBestInput) {
			if(HitDelayTicks < 0 || HitDelayTicks >= (int)vPredictedTeeCores.size())
				return false;
			if(vEscapeQuality[HitDelayTicks] != -1.0f)
			{
				if(vEscapeQuality[HitDelayTicks] >= 0.0f && pBestInput)
					*pBestInput = vEscapeInputs[HitDelayTicks];
				return vEscapeQuality[HitDelayTicks] >= 0.0f;
			}
			vEscapeQuality[HitDelayTicks] = -2.0f;
			if(HitDelayTicks >= (int)vPredictedDraggerHistory.size())
				return false;

			const CCharacterCore &StartCore = vPredictedTeeCores[HitDelayTicks];
			const vec2 EscapeStartPos = StartCore.m_Pos;
			const int FreezeTileIndex = pCollision->GetPureMapIndex(EscapeStartPos);
			CCharacterCore *pOriginalCore = World.m_Core.m_apCharacters[OwnerId];
			float BestEscapeQuality = -1.0f;
			CNetObj_PlayerInput BestExitActionInput = EscapeInput;
			const int EscapeTicks = ZenBlockPrecision ? 26 : 20;
			const int RequiredSafeTicks = ZenBlockPrecision ? 4 : 3;

			// Never invent movement after unfreezing. First verify a neutral
			// continuation, then (only when the user is already holding movement)
			// verify the exact current direction/jump/hook input as a second option.
			// Both paths use the same tee physics, dragger history and tile hazards.
			CNetObj_PlayerInput NeutralExitInput = EscapeInput;
			NeutralExitInput.m_Direction = 0;
			NeutralExitInput.m_Jump = 0;
			NeutralExitInput.m_Hook = 0;
			NeutralExitInput.m_Fire = 0;
			NeutralExitInput.m_NextWeapon = 0;
			NeutralExitInput.m_PrevWeapon = 0;
			NeutralExitInput.m_WantedWeapon = 0;
			CNetObj_PlayerInput IntentExitInput = EscapeInput;
			IntentExitInput.m_Fire = 0;
			IntentExitInput.m_NextWeapon = 0;
			IntentExitInput.m_PrevWeapon = 0;
			IntentExitInput.m_WantedWeapon = 0;
			const bool HasMovementIntent = IntentExitInput.m_Direction != 0 ||
				IntentExitInput.m_Jump != 0 || IntentExitInput.m_Hook != 0;
			const CNetObj_PlayerInput aEscapeActions[] = {NeutralExitInput, IntentExitInput};
			const int NumEscapeActions = HasMovementIntent ? 2 : 1;

			auto IsDeathIndex = [&](int Index) {
				if(Index < 0)
					return false;
				return IsDeathIndexCached(Index);
			};

			for(int EscapeActionIndex = 0; EscapeActionIndex < NumEscapeActions; ++EscapeActionIndex)
			{
				const CNetObj_PlayerInput &EscapeAction = aEscapeActions[EscapeActionIndex];
				if(SearchBudgetExpired())
					return false;
				CCharacterCore EscapeCore = StartCore;
				static thread_local std::vector<SPredictedDraggerState> s_vEscapeDraggers;
				s_vEscapeDraggers.assign(vPredictedDraggerHistory[HitDelayTicks].begin(),
					vPredictedDraggerHistory[HitDelayTicks].end());
				auto &vEscapeDraggers = s_vEscapeDraggers;
				// Use the collision/tuning state at the predicted hit tick, not today's tile.
				int MoveRestrictions = vPredictedMoveRestrictions[HitDelayTicks];
				int TuneZone = vPredictedTuneZones[HitDelayTicks];
				int ConsecutiveSafeTicks = 0;
				int ExitTick = EscapeTicks;
				bool Escaped = false;
				bool ForecastRemainsSafe = true;
				bool Landed = false;
				int LandingTick = EscapeTicks;
				vec2 LandingPosition = EscapeStartPos;
				float EscapeQuality = -1.0f;
				World.m_Core.m_apCharacters[OwnerId] = &EscapeCore;

				for(int EscapeTick = 0; EscapeTick < EscapeTicks; ++EscapeTick)
				{
					if(SearchBudgetExpired())
					{
						World.m_Core.m_apCharacters[OwnerId] = pOriginalCore;
						return false;
					}
					const int EscapeGameTick = World.GameTick() + HitDelayTicks + EscapeTick + 1;
					for(auto &Dragger : vEscapeDraggers)
					{
						if(EscapeGameTick % DraggerUpdateInterval == 0)
						{
							Dragger.m_pDragger->AdvancePredictionPosition(Dragger.m_Position, Dragger.m_Core);
							Dragger.m_TargetId = Dragger.m_pDragger->FindPredictionTarget(
								Dragger.m_TargetId, OwnerId, EscapeCore.m_Pos, Dragger.m_Position);
						}
						Dragger.m_pDragger->ApplyPredictedForce(Dragger.m_TargetId, pShooter,
							EscapeCore, Dragger.m_Position, EscapeCore.m_Pos, MoveRestrictions);
					}

					EscapeCore.m_Input = EscapeAction;
					EscapeCore.Tick(true, DoDeferredTick);
					if(!DoDeferredTick)
						EscapeCore.TickDeferred();
					const vec2 PreviousPosition = EscapeCore.m_Pos;
					EscapeCore.Move();
					EscapeCore.Quantize();
					pShooter->ApplyPredictedMovementTiles(EscapeCore, PreviousPosition,
						MoveRestrictions, TuneZone, true);

					bool HitAnotherHazard = CrossesFreezeCached(PreviousPosition, EscapeCore.m_Pos);
					const float EscapeSegmentLength = distance(PreviousPosition, EscapeCore.m_Pos);
					const int EscapeSamples = std::max(1, (int)std::ceil(EscapeSegmentLength / 4.0f));
					for(int Sample = 1; Sample <= EscapeSamples && !HitAnotherHazard; ++Sample)
					{
						const vec2 SamplePosition = PreviousPosition +
									    (EscapeCore.m_Pos - PreviousPosition) * ((float)Sample / (float)EscapeSamples);
						HitAnotherHazard |= IsDeathIndex(pCollision->GetPureMapIndex(SamplePosition));
					}

					const float DeathOffset = pShooter->GetProximityRadius() / 3.0f;
					const vec2 aDeathOffsets[] = {
						vec2(0.0f, 0.0f),
						vec2(-DeathOffset, -DeathOffset), vec2(DeathOffset, -DeathOffset),
						vec2(-DeathOffset, DeathOffset), vec2(DeathOffset, DeathOffset)};
					for(const vec2 &Offset : aDeathOffsets)
					{
						const vec2 Sample = EscapeCore.m_Pos + Offset;
						const int SampleIndex = pCollision->GetPureMapIndex(Sample);
						HitAnotherHazard |= IsDeathIndex(SampleIndex);
						HitAnotherHazard |= pCollision->GetCollisionAt(Sample.x, Sample.y) == TILE_DEATH;
						HitAnotherHazard |= pCollision->GetFrontCollisionAt(Sample.x, Sample.y) == TILE_DEATH;
					}
					if(HitAnotherHazard || IsFreezeAtCached(EscapeCore.m_Pos) ||
						EscapeCore.m_DeepFrozen || EscapeCore.m_LiveFrozen)
					{
						ForecastRemainsSafe = false;
						break;
					}

					const int CurrentIndex = pCollision->GetPureMapIndex(EscapeCore.m_Pos);
					const bool LeftStartingTile = CurrentIndex >= 0 && CurrentIndex != FreezeTileIndex;
					if(LeftStartingTile)
						++ConsecutiveSafeTicks;
					else
						ConsecutiveSafeTicks = 0;
					if(!Escaped && ConsecutiveSafeTicks >= RequiredSafeTicks)
					{
						Escaped = true;
						ExitTick = EscapeTick;
					}
					// Continue simulating after leaving freeze. An escape that exits
					// briefly and then falls into another hazard must be rejected.
					if(Escaped && !Landed && pCollision->IsOnGround(EscapeCore.m_Pos, pShooter->GetProximityRadius()))
					{
						Landed = true;
						LandingTick = EscapeTick;
						LandingPosition = EscapeCore.m_Pos;
					}
				}

				if(ForecastRemainsSafe && Escaped)
				{
					const float FinalSpeed = length(EscapeCore.m_Vel);
					const float MovementQuality = distance(EscapeStartPos, Landed ? LandingPosition : EscapeCore.m_Pos) * 0.12f;
					const float SpeedQuality = std::min(FinalSpeed, 24.0f) * 0.35f;
					const float HookQuality = EscapeCore.m_HookState == HOOK_GRABBED ? 2.0f : 0.0f;
					const float LandingQuality = Landed ? std::max(0.0f, 24.0f - LandingTick * 0.35f) : -12.0f;
					// A small preference for a verified continuation of the user's
					// held input keeps the tee travelling along the chosen route;
					// neutral input still wins whenever it is materially safer.
					const float IntentContinuity = EscapeActionIndex == 1 ? 2.5f : 0.0f;
					EscapeQuality = (float)(EscapeTicks - ExitTick) + SpeedQuality + MovementQuality +
						HookQuality + LandingQuality + IntentContinuity;
				}
				if(ForecastRemainsSafe && Escaped && EscapeQuality > BestEscapeQuality)
				{
					BestEscapeQuality = EscapeQuality;
					BestExitActionInput = EscapeAction;
				}
			}

			World.m_Core.m_apCharacters[OwnerId] = pOriginalCore;
			if(BestEscapeQuality < 0.0f)
				return false;
			vEscapeQuality[HitDelayTicks] = BestEscapeQuality;
			vEscapeInputs[HitDelayTicks] = BestExitActionInput;
			if(pBestInput)
				*pBestInput = BestExitActionInput;
			return true;
		};

		// Before scanning laser directions, verify that the predicted tee can
		// physically leave the timed-freeze pocket after a self-hit. This rejects
		// enclosed freeze walls early; the same escape simulation is reused later
		// by candidate scoring, so the preflight does not duplicate accepted work.
		if(AllowFullScan && pSearchState && pSearchComplete)
		{
			const int SpeedProbeTick = std::clamp(FreezeInTicks + 1, 0, (int)vPredictedTeeCores.size() - 1);
			const float SpeedAtFreeze = length(vPredictedTeeCores[SpeedProbeTick].m_Vel);
			const int PreferredDelay = SpeedAtFreeze >= 24.0f ? 1 : (SpeedAtFreeze >= 12.0f ? 2 : 3);
			const int PreferredHitTick = FreezeInTicks + PreferredDelay;
			const int AlternateHitTick = PreferredHitTick + 2;
			bool HasSafeExit = PreferredHitTick < (int)vPredictedTeeCores.size() &&
				CanEscapeAfterUnfreeze(PreferredHitTick, nullptr);
			if(!HasSafeExit && !SearchBudgetExpired() && AlternateHitTick < (int)vPredictedTeeCores.size())
				HasSafeExit = CanEscapeAfterUnfreeze(AlternateHitTick, nullptr);
			if(!HasSafeExit && !SearchBudgetExpired())
			{
				pSearchState->ResetSearch();
				*pSearchComplete = true;
				return false;
			}
			if(SearchBudgetExpired())
				return false;
		}

		auto TestAngle = [&](float Angle) {
			if(SearchBudgetExpired())
				return;
			const vec2 InitialDirection(std::cos(Angle), std::sin(Angle));
			// Laser tuning is selected at the muzzle position, not from the tee override.
			vec2 LaserPos = StartPos + InitialDirection * (pShooter->GetProximityRadius() * 0.75f);
			const int TuneZone = World.m_WorldConfig.m_UseTuneZones ? pCollision->IsTune(pCollision->GetMapIndex(LaserPos)) : 0;
			const CTuningParams *pLaserTuning = World.GetTuning(TuneZone);
			const int BounceIntervalTicks = std::max(1, (int)(World.GameTickSpeed() * pLaserTuning->m_LaserBounceDelay / 1000.0f) + 1);
			const int MaxBounces = std::clamp((int)pLaserTuning->m_LaserBounceNum, 0, MAX_LASER_UNFREEZE_BOUNCES);
			const int MaxPostFreezeTicks = std::min(48, MaxBounces * BounceIntervalTicks);
			if(MaxBounces <= 0 || pLaserTuning->m_LaserReach <= 0.0f)
				return;
			vec2 Direction = InitialDirection;
			float RemainingEnergy = pLaserTuning->m_LaserReach;
			const float BounceCost = pLaserTuning->m_LaserBounceCost;
			float PathLength = 0.0f, CornerPenalty = 0.0f;
			int BounceCount = 0;
			bool ZeroEnergyBounceInLastTick = false;
			vec2 aPath[MAX_LASER_UNFREEZE_BOUNCES + 2];
			int NumPathPoints = 1;
			aPath[0] = LaserPos;
			while(true)
			{
				if(SearchBudgetExpired())
					return;
				vec2 CollisionPos;
				vec2 SegmentEnd = LaserPos + Direction * RemainingEnergy;
				const int Hit = pCollision->IntersectLineTeleWeapon(LaserPos, SegmentEnd, &CollisionPos, &SegmentEnd);
				const int HitDelayTicks = BounceCount * BounceIntervalTicks;
				const bool CanHitSelfOnThisLeg = BounceCount > 0 && HitDelayTicks < (int)vPredictedTeeCores.size();
				const bool DontHitSelf = BounceCount == 0;
				const vec2 TargetPos = CanHitSelfOnThisLeg ? vPredictedTeeCores[HitDelayTicks].m_Pos : OriginalEntityPos;
				if(CanHitSelfOnThisLeg)
					pShooter->m_Pos = TargetPos;
				vec2 CharacterHitPos;
				CCharacter *pHitCharacter = World.IntersectCharacter(LaserPos, SegmentEnd, 0.0f,
					CharacterHitPos, DontHitSelf ? pShooter : nullptr, OwnerId);
				pShooter->m_Pos = OriginalEntityPos;
				if(CanHitSelfOnThisLeg && HitDelayTicks - FreezeInTicks >= 1 && HitDelayTicks - FreezeInTicks <= MaxPostFreezeTicks && !pHitCharacter)
				{
					vec2 ClosestTarget;
					if(closest_point_on_line(LaserPos, SegmentEnd, TargetPos, ClosestTarget))
					{
						const float MissDistance = distance(TargetPos, ClosestTarget);
						if(MissDistance <= TargetRadius + 24.0f)
							AddAngleCandidate(Angle, RouteScore(MissDistance, PathLength + distance(LaserPos, ClosestTarget),
											 BounceCount, CornerPenalty, HitDelayTicks));
					}
				}
				if(pHitCharacter)
				{
					CNetObj_PlayerInput CandidateEscapeInput = EscapeInput;
					if(pHitCharacter == pShooter && CanHitSelfOnThisLeg &&
						HitDelayTicks - FreezeInTicks >= 1 && HitDelayTicks - FreezeInTicks <= MaxPostFreezeTicks &&
						CanEscapeAfterUnfreeze(HitDelayTicks, &CandidateEscapeInput))
					{
						vec2 ClosestTarget = CharacterHitPos;
						closest_point_on_line(LaserPos, SegmentEnd, TargetPos, ClosestTarget);
						const float MissDistance = distance(TargetPos, ClosestTarget);
						if(MissDistance <= TargetRadius)
						{
							const float Score = RouteScore(MissDistance, PathLength + distance(LaserPos, ClosestTarget),
								BounceCount, CornerPenalty, HitDelayTicks);
							AddAngleCandidate(Angle, Score);
							if(Score < BestScore)
							{
								BestScore = Score;
								BestMissDistance = MissDistance;
								BestDirection = InitialDirection;
								BestPath.assign(aPath, aPath + NumPathPoints);
								BestPath.push_back(CharacterHitPos);
								BestBounceCount = BounceCount;
								BestHitDelayTicks = HitDelayTicks;
								BestEscapeInput = CandidateEscapeInput;
							}
						}
					}
					return;
				}
				if(!Hit || Hit == TILE_TELEINWEAPON || BounceCount >= MaxBounces)
					return;
				vec2 BouncePos = SegmentEnd;
				vec2 BounceDirection = Direction * 4.0f;
				int OriginalTile = 0, TileX = 0, TileY = 0;
				if(Hit == -1)
				{
					TileX = round_to_int(CollisionPos.x);
					TileY = round_to_int(CollisionPos.y);
					OriginalTile = pCollision->GetTile(TileX, TileY);
					pCollision->SetCollisionAt(TileX, TileY, TILE_SOLID);
				}
				int BounceAxes = 0;
				pCollision->MovePoint(&BouncePos, &BounceDirection, 1.0f, &BounceAxes);
				if(Hit == -1)
					pCollision->SetCollisionAt(TileX, TileY, OriginalTile);
				if(length(BounceDirection) < 0.001f)
					return;
				if(BounceAxes == 0)
				{
					if(dot(normalize(BounceDirection), Direction) > 0.99f)
						return;
					BounceAxes = 2;
				}
				const float Distance = distance(LaserPos, BouncePos);
				if(Distance == 0.0f && ZeroEnergyBounceInLastTick)
					return;
				RemainingEnergy -= Distance + BounceCost;
				if(RemainingEnergy <= 0.0f)
					return;
				PathLength += Distance;
				if(BounceAxes > 1)
					CornerPenalty += 80.0f;
				++BounceCount;
				ZeroEnergyBounceInLastTick = Distance == 0.0f;
				LaserPos = BouncePos;
				Direction = normalize(BounceDirection);
				aPath[NumPathPoints++] = LaserPos;
			}
		};

		// Real CLaser probe adapted from Kinetix-Client's copied-world test.
		// Unlike the geometric estimate above, this runs the client's own laser,
		// bounce delay, weapon switching and tee-unfreeze code in an isolated world.
		auto ProbeActualLaser = [&](float Angle, vec2 *pVerifiedAim, std::vector<vec2> *pVerifiedPath, int *pVerifiedBounces, int *pVerifiedHitDelay, CNetObj_PlayerInput *pVerifiedEscape) {
			if(SearchBudgetExpired() || !pVerifiedAim || !pVerifiedPath || !pVerifiedBounces || !pVerifiedHitDelay || !pVerifiedEscape)
				return false;

			const vec2 Direction(std::cos(Angle), std::sin(Angle));
			CGameWorld ProbeWorld;
			// OnlyCharacterId copies the controlled tee and movement draggers.
			// The probe also does not consume predicted events, so skip that
			// potentially large vector copy without changing normal world clones.
			ProbeWorld.CopyWorld(&World, OwnerId, false, pShooter->Team());
			if(SearchBudgetExpired())
				return false;
			ProbeWorld.m_WorldConfig.m_PredictWeapons = true;
			ProbeWorld.m_WorldConfig.m_InfiniteAmmo = true;
			if(!ProbeWorld.GetCharacterById(OwnerId))
				return false;

			CCharacter *pProbeCharacter = ProbeWorld.GetCharacterById(OwnerId);
			if(!pProbeCharacter)
				return false;

			CNetObj_PlayerInput ProbeInput = EscapeInput;
			ProbeInput.m_PlayerFlags = PLAYERFLAG_PLAYING;
			ProbeInput.m_TargetX = round_to_int(Direction.x * 1000000.0f);
			ProbeInput.m_TargetY = round_to_int(Direction.y * 1000000.0f);
			if(ProbeInput.m_TargetX == 0 && ProbeInput.m_TargetY == 0)
				ProbeInput.m_TargetX = 1;
			ProbeInput.m_Fire = 1;

			auto IsProbeFrozen = [](const CCharacter *pCharacter) {
				return !pCharacter || pCharacter->m_FreezeTime > 0 || pCharacter->Core()->m_DeepFrozen || pCharacter->Core()->m_LiveFrozen || pCharacter->Core()->m_IsInFreeze;
			};

			static thread_local std::vector<vec2> s_vProbePath;
			auto &ProbePath = s_vProbePath;
			ProbePath.clear();
			if(ProbePath.capacity() < 64)
				ProbePath.reserve(64);
			int ProbeBounces = 0;
			vec2 LastSegmentFrom(0.0f, 0.0f);
			bool HasLastSegmentFrom = false;
			bool SawFreeze = IsProbeFrozen(pProbeCharacter);
			bool LaserResolved = false;
			int LaserHitDelay = -1;
			const int MaxProbeTicks = std::clamp(FreezeInTicks + 56, 24, 96);

			auto AddProbePathPoint = [&](vec2 Point) {
				if(ProbePath.empty() || distance(ProbePath.back(), Point) > 1.0f)
					ProbePath.push_back(Point);
			};

			for(int Step = 0; Step < MaxProbeTicks; ++Step)
			{
				if(SearchBudgetExpired())
					return false;
				pProbeCharacter = ProbeWorld.GetCharacterById(OwnerId);
				if(!pProbeCharacter)
					return false;

				// Keep the original movement input while probing. The freeze
				// physics blocks it, and after the verified laser hit it gives
				// the tee the same chance to leave the tile as Kinetix's probe.
				CNetObj_PlayerInput StepInput = ProbeInput;
				if(pProbeCharacter->GetActiveWeapon() != WEAPON_LASER)
					StepInput.m_WantedWeapon = WEAPON_LASER + 1;
				else
					StepInput.m_WantedWeapon = 0;

				pProbeCharacter->OnDirectInput(&StepInput);
				++ProbeWorld.m_GameTick;
				pProbeCharacter->OnPredictedInput(&StepInput);
				ProbeWorld.Tick();

				pProbeCharacter = ProbeWorld.GetCharacterById(OwnerId);
				if(!pProbeCharacter)
					return false;
				const bool FrozenNow = IsProbeFrozen(pProbeCharacter);
				SawFreeze |= FrozenNow;

				for(CEntity *pEntity = ProbeWorld.FindFirst(CGameWorld::ENTTYPE_LASER); pEntity; pEntity = pEntity->TypeNext())
				{
					CLaser *pLaser = static_cast<CLaser *>(pEntity);
					if(pLaser->GetOwner() != OwnerId)
						continue;

					const vec2 SegmentFrom = pLaser->GetFrom();
					if(!HasLastSegmentFrom || distance(SegmentFrom, LastSegmentFrom) > 2.0f)
					{
						if(HasLastSegmentFrom)
							++ProbeBounces;
						LastSegmentFrom = SegmentFrom;
						HasLastSegmentFrom = true;
					}
					AddProbePathPoint(SegmentFrom);
					AddProbePathPoint(pLaser->GetPos());
					if(!pLaser->IsActive())
					{
						LaserResolved = true;
						if(LaserHitDelay < 0)
							LaserHitDelay = Step + 1;
					}
				}

				if(LaserResolved)
				{
					if(SawFreeze && LaserHitDelay > FreezeInTicks &&
						LaserHitDelay - FreezeInTicks <= 48 && !FrozenNow)
					{
						CNetObj_PlayerInput EscapeAction = EscapeInput;
						if(CanEscapeAfterUnfreeze(LaserHitDelay, &EscapeAction))
						{
							*pVerifiedAim = Direction * 1000000.0f;
							pVerifiedPath->assign(ProbePath.begin(), ProbePath.end());
							*pVerifiedBounces = ProbeBounces;
							*pVerifiedHitDelay = LaserHitDelay;
							*pVerifiedEscape = EscapeAction;
							return true;
						}
					}
					// The first beam has reached a terminal collision. Do not
					// mistake a later laser shot for the same planned trickshot.
					if(Step + 1 - LaserHitDelay >= 4 || (SawFreeze && !FrozenNow))
						return false;
				}
			}
			return false;
		};

		if(!AllowFullScan && pCachedAim && length(*pCachedAim) > 1.0f)
		{
			// The cached direction was already accepted by ProbeActualLaser during
			// the last full scan. Revalidate its current geometric path and escape
			// window here, but do not copy and step a complete CGameWorld again on
			// every intervening tick. Full scans still run the real laser probe.
			TestAngle(std::atan2(pCachedAim->y, pCachedAim->x));
			if(BestScore != std::numeric_limits<float>::max() && BestMissDistance <= TargetRadius)
			{
				*pAim = BestDirection * 1000000.0f;
				pPath->assign(BestPath.begin(), BestPath.end());
				BestPath.clear();
				*pBounceCount = BestBounceCount;
				*pHitDelayTicks = BestHitDelayTicks;
				*pEscapeInput = BestEscapeInput;
				return true;
			}
		}
		if(!AllowFullScan || !pSearchState || SearchBudgetExpired())
			return false;
		const int CoarseSamples = 360;
		const float CoarseAngleStep = 2.0f * pi / CoarseSamples;
		const int FirstRefinementSteps = SearchQuickScan ? 10 : 32;
		const float FirstRefinementStep = SearchQuickScan ? 0.08f : 0.02f;
		const int FineRefinementSteps = SearchQuickScan ? 6 : 24;
		const float FineRefinementStep = SearchQuickScan ? 0.01f : 0.00075f;

		// Phase 0: full 360-degree, one-degree ray sweep. The cursor and best
		// candidate set survive between calls, so a frame budget never restarts it.
		if(pSearchState->m_Phase == 0)
		{
			while(pSearchState->m_CoarseIndex < CoarseSamples && !SearchBudgetExpired())
			{
				TestAngle(pSearchState->m_CoarseIndex * CoarseAngleStep);
				if(SearchBudgetExpired())
				{
					if(++pSearchState->m_AngleTimeouts < 3)
						return false;
					// Skip only a single angle that repeatedly exhausts the whole
					// search slice; never hold the entire laser planner hostage.
				}
				pSearchState->m_AngleTimeouts = 0;
				++pSearchState->m_CoarseIndex;
			}
			if(pSearchState->m_CoarseIndex < CoarseSamples)
				return false;
			pSearchState->m_vCoarseCandidates = pSearchState->m_vCandidates;
			pSearchState->m_vCandidates.clear();
			pSearchState->m_Phase = 1;
			pSearchState->m_RefineCandidate = 0;
			pSearchState->m_RefineOffset = -FirstRefinementSteps;
		}

		// Phase 1: first refinement around the best coarse angles.
		if(pSearchState->m_Phase == 1)
		{
			while(pSearchState->m_RefineCandidate < (int)pSearchState->m_vCoarseCandidates.size() &&
				!SearchBudgetExpired())
			{
				const auto &Candidate = pSearchState->m_vCoarseCandidates[pSearchState->m_RefineCandidate];
				TestAngle(Candidate.m_Angle + pSearchState->m_RefineOffset * (FirstRefinementStep * pi / 180.0f));
				if(SearchBudgetExpired() && ++pSearchState->m_AngleTimeouts < 3)
					return false;
				pSearchState->m_AngleTimeouts = 0;
				++pSearchState->m_RefineOffset;
				if(pSearchState->m_RefineOffset > FirstRefinementSteps)
				{
					pSearchState->m_RefineOffset = -FirstRefinementSteps;
					++pSearchState->m_RefineCandidate;
				}
			}
			if(pSearchState->m_RefineCandidate < (int)pSearchState->m_vCoarseCandidates.size())
				return false;
			pSearchState->m_vFineCandidates = pSearchState->m_vCandidates;
			pSearchState->m_vCandidates.clear();
			pSearchState->m_Phase = 2;
			pSearchState->m_FineCandidate = 0;
			pSearchState->m_FineOffset = -FineRefinementSteps;
		}

		// Phase 2: very fine refinement, also resumed at the next tick.
		if(pSearchState->m_Phase == 2)
		{
			const int FinalCandidateCount = std::min<int>(
				SearchQuickScan ? 3 : 6, pSearchState->m_vFineCandidates.size());
			while(pSearchState->m_FineCandidate < FinalCandidateCount && !SearchBudgetExpired())
			{
				const auto &Candidate = pSearchState->m_vFineCandidates[pSearchState->m_FineCandidate];
				TestAngle(Candidate.m_Angle + pSearchState->m_FineOffset * (FineRefinementStep * pi / 180.0f));
				if(SearchBudgetExpired() && ++pSearchState->m_AngleTimeouts < 3)
					return false;
				pSearchState->m_AngleTimeouts = 0;
				++pSearchState->m_FineOffset;
				if(pSearchState->m_FineOffset > FineRefinementSteps)
				{
					pSearchState->m_FineOffset = -FineRefinementSteps;
					++pSearchState->m_FineCandidate;
				}
			}
			if(pSearchState->m_FineCandidate < FinalCandidateCount)
				return false;

			pSearchState->m_vProbeAngles.clear();
			auto AddActualProbeAngle = [&](float CandidateAngle) {
				for(float ExistingAngle : pSearchState->m_vProbeAngles)
					if(std::abs(std::remainder(ExistingAngle - CandidateAngle, 2.0f * pi)) < 0.25f * pi / 180.0f)
						return;
				pSearchState->m_vProbeAngles.push_back(CandidateAngle);
			};
			// The 360-degree geometric scan is cheap and exhaustive; only the
			// four highest-ranked angles need a full copied-world laser simulation.
			constexpr size_t MaxActualProbeAngles = 4u;
			for(const auto &Candidate : pSearchState->m_vCandidates)
			{
				if(pSearchState->m_vProbeAngles.size() >= MaxActualProbeAngles)
					break;
				AddActualProbeAngle(Candidate.m_Angle);
			}
			pSearchState->m_ProbeCandidate = 0;
			pSearchState->m_Phase = 3;
		}

		// Phase 3: at most twelve real copied-world CLaser probes, one per bounded
		// frame slice. A direction is accepted only after actual physics succeeds.
		if(pSearchState->m_Phase == 3)
		{
			if(pSearchState->m_vProbeAngles.empty() ||
				pSearchState->m_ProbeCandidate >= (int)pSearchState->m_vProbeAngles.size())
			{
				pSearchState->ResetSearch();
				*pSearchComplete = true;
				return false;
			}
			// CopyWorld is not preemptible. Keep enough of the shared tick budget
			// in reserve before starting it; leave the candidate queued when there
			// is not enough time instead of classifying it as a miss.
			const int64_t MinimumProbeBudget = std::max<int64_t>(1, time_freq() / 2500);
			if(SearchDeadline - time_get() < MinimumProbeBudget)
				return false;
			const float CandidateAngle = pSearchState->m_vProbeAngles[pSearchState->m_ProbeCandidate];
			vec2 VerifiedAim;
			std::vector<vec2> VerifiedPath;
			int VerifiedBounces = 0;
			int VerifiedHitDelay = 0;
			CNetObj_PlayerInput VerifiedEscape = EscapeInput;
			if(ProbeActualLaser(CandidateAngle, &VerifiedAim, &VerifiedPath, &VerifiedBounces, &VerifiedHitDelay, &VerifiedEscape))
			{
				*pAim = VerifiedAim;
				*pPath = std::move(VerifiedPath);
				*pBounceCount = VerifiedBounces;
				*pHitDelayTicks = VerifiedHitDelay;
				*pEscapeInput = VerifiedEscape;
				pSearchState->ResetSearch();
				*pSearchComplete = true;
				return true;
			}
			// A probe that ran out of budget is inconclusive. Retry it on a later
			// tick twice; if it still cannot finish, skip it rather than firing from
			// an incomplete simulation. A completed miss advances immediately.
			if(SearchBudgetExpired())
			{
				if(++pSearchState->m_ProbeTimeouts < 3)
					return false;
				pSearchState->m_ProbeTimeouts = 0;
			}
			else
				pSearchState->m_ProbeTimeouts = 0;
			++pSearchState->m_ProbeCandidate;
			if(pSearchState->m_ProbeCandidate >= (int)pSearchState->m_vProbeAngles.size())
			{
				pSearchState->ResetSearch();
				*pSearchComplete = true;
			}
			return false;
		}

		return false;
	}

}

void CControls::ResetLaserUnfreezeCache(int Connection)
{
	if(Connection < 0 || Connection >= NUM_DUMMIES)
		return;

	// Rewind/swap invalidates only this slot's helper-owned input edges and
	// search cache. Never release a fire press that was already held manually.
	const bool PracticeSlot = m_MacroPracticeActive && Connection == g_Config.m_ClDummy;
	const bool HadOwnedInput = m_aLaserUnfreezeOwned[Connection] || m_aLaserUnfreezeReleaseNextTick[Connection] || m_aLaserUnfreezeShotStartTick[Connection] >= 0;
	if(HadOwnedInput)
	{
		if(!m_aLaserUnfreezePreviousFire[Connection])
		{
			if(PracticeSlot && (m_MacroPracticeInput.m_Fire & 1))
				m_MacroPracticeInput.m_Fire = (m_MacroPracticeInput.m_Fire + 1) & INPUT_STATE_MASK;
			else if(!PracticeSlot && (m_aInputData[Connection].m_Fire & 1))
				m_aInputData[Connection].m_Fire = (m_aInputData[Connection].m_Fire + 1) & INPUT_STATE_MASK;
		}
		if(PracticeSlot)
		{
			m_MacroPracticeInput.m_Direction = 0;
			m_MacroPracticeInput.m_Jump = 0;
			m_MacroPracticeInput.m_Hook = 0;
			if(m_aLaserUnfreezeForcedWeapon[Connection] && m_MacroPracticeInput.m_WantedWeapon == WEAPON_LASER + 1)
				m_MacroPracticeInput.m_WantedWeapon = 0;
			m_MacroPracticeDirectionLeft = false;
			m_MacroPracticeDirectionRight = false;
		}
		else
		{
			m_aInputData[Connection].m_Direction = 0;
			m_aInputData[Connection].m_Jump = 0;
			m_aInputData[Connection].m_Hook = 0;
			if(m_aLaserUnfreezeForcedWeapon[Connection] && m_aInputData[Connection].m_WantedWeapon == WEAPON_LASER + 1)
				m_aInputData[Connection].m_WantedWeapon = 0;
			m_aInputDirectionLeft[Connection] = false;
			m_aInputDirectionRight[Connection] = false;
			m_aManualHook[Connection] = false;
		}
	}

	m_aLaserUnfreezeOwned[Connection] = false;
	m_aLaserUnfreezePreviousFire[Connection] = false;
	m_aLaserUnfreezeForcedWeapon[Connection] = false;
	m_aLaserUnfreezeReleaseNextTick[Connection] = false;
	m_aLaserUnfreezeExitInputActive[Connection] = false;
	m_aLaserUnfreezeExitInputSafeTicks[Connection] = 0;
	m_aLaserUnfreezeExitLastSafeTick[Connection] = -1;
	m_aLaserUnfreezeShotStartTick[Connection] = -1;
	m_aLaserUnfreezeShotOwner[Connection] = -1;
	m_aLaserUnfreezeLastAimTick[Connection] = -1;
	m_aLaserUnfreezeLastFullSearchTick[Connection] = -1;
	m_aLaserUnfreezeLastAimOrigin[Connection] = vec2(0.0f, 0.0f);
	m_aLaserUnfreezeLastAimTarget[Connection] = vec2(0.0f, 0.0f);
	m_aLaserUnfreezeCachedAim[Connection] = vec2(0.0f, 0.0f);
	m_aLaserUnfreezeCachedInput[Connection] = CNetObj_PlayerInput{};
	m_aLaserUnfreezeCachedExitInput[Connection] = CNetObj_PlayerInput{};
	m_aLaserUnfreezeCachedResult[Connection] = false;
	m_aLaserUnfreezeCachedFireTicks[Connection] = 0;
	m_aLaserUnfreezeCachedFreezeTicks[Connection] = -1;
	m_aLaserUnfreezeCachedBounceCount[Connection] = 0;
	m_aLaserUnfreezeCachedHitDelayTicks[Connection] = 0;
	m_avLaserUnfreezeCachedPath[Connection].clear();
	m_aLaserUnfreezeSearchState[Connection].Reset();
	m_aLaserUnfreezePreviewActive[Connection] = false;
	m_aLaserUnfreezePreviewReady[Connection] = false;
	m_aLaserUnfreezePreviewLastValidTick[Connection] = -1;
	m_aLaserUnfreezePreviewExpireTick[Connection] = 0;
	m_avLaserUnfreezePreviewPath[Connection].clear();
	m_avLaserUnfreezePredictedFallPath[Connection].clear();
}

bool CControls::ApplyLaserUnfreezeInput(int Connection, CNetObj_PlayerInput &Input, bool PracticeWorld, const CNetObj_PlayerInput *pOtherInput)
{
	(void)pOtherInput;
	if(Connection < 0 || Connection >= NUM_DUMMIES)
		return false;
	const bool SelfUnfreezeMode = g_Config.m_ClLaserUnfreezeFp != 0 || m_AutoUnfreezeBindActive;
	const bool WasOwned = m_aLaserUnfreezeOwned[Connection];

	// The laser helper must never leave a movement key latched. Clear both the
	// outgoing packet copy and the source state so the next tick cannot restore
	// a stale direction, jump or hook after the freeze timer reaches zero.
	auto ClearMovementInput = [&]() {
		Input.m_Direction = 0;
		Input.m_Jump = 0;
		Input.m_Hook = 0;
		if(PracticeWorld)
		{
			m_MacroPracticeInput.m_Direction = 0;
			m_MacroPracticeInput.m_Jump = 0;
			m_MacroPracticeInput.m_Hook = 0;
			m_MacroPracticeDirectionLeft = false;
			m_MacroPracticeDirectionRight = false;
		}
		else
		{
			m_aInputData[Connection].m_Direction = 0;
			m_aInputData[Connection].m_Jump = 0;
			m_aInputData[Connection].m_Hook = 0;
			m_aInputDirectionLeft[Connection] = false;
			m_aInputDirectionRight[Connection] = false;
		}
		// A laser self-unfreeze owns the full movement state until the exit
		// window is confirmed. Release helper-generated fire transitions too;
		// never cancel a fire button that was already held by the player.
		if(!m_aLaserUnfreezePreviousFire[Connection] && (Input.m_Fire & 1))
			Input.m_Fire = (Input.m_Fire + 1) & INPUT_STATE_MASK;
		if(PracticeWorld)
		{
			if(!m_aLaserUnfreezePreviousFire[Connection] && (m_MacroPracticeInput.m_Fire & 1))
				m_MacroPracticeInput.m_Fire = (m_MacroPracticeInput.m_Fire + 1) & INPUT_STATE_MASK;
			m_MacroPracticeInput.m_Fire &= INPUT_STATE_MASK;
			m_MacroPracticeInput.m_WantedWeapon = 0;
		}
		else
		{
			if(!m_aLaserUnfreezePreviousFire[Connection] && (m_aInputData[Connection].m_Fire & 1))
				m_aInputData[Connection].m_Fire = (m_aInputData[Connection].m_Fire + 1) & INPUT_STATE_MASK;
			m_aInputData[Connection].m_Fire &= INPUT_STATE_MASK;
			m_aInputData[Connection].m_WantedWeapon = 0;
		}
		m_aManualHook[Connection] = false;
		m_aAutoHookActive[Connection] = false;
		m_aAutoHookFireActive[Connection] = false;
		m_aAutoAvoidActive[Connection] = false;
		m_aAutoEdgeHookActive[Connection] = false;
		m_aAutoHammerOwned[Connection] = false;
		m_aAutoHammerPreviousFire[Connection] = false;
		m_aAutoHammerForcedWeapon[Connection] = false;
		m_aAutoHammerPreviousWeapon[Connection] = -1;
		if(Connection == g_Config.m_ClDummy)
		{
			m_AutoHookBindActive = false;
			m_AutoHammerBindActive = false;
			m_AutoTripleflyBindActive = false;
		}
	};

	auto ClearPreview = [&]() {
		m_aLaserUnfreezeSearchState[Connection].ResetSearch();
		m_aLaserUnfreezePreviewActive[Connection] = false;
		m_aLaserUnfreezePreviewReady[Connection] = false;
		m_aLaserUnfreezePreviewLastValidTick[Connection] = -1;
		m_avLaserUnfreezePreviewPath[Connection].clear();
		m_avLaserUnfreezePredictedFallPath[Connection].clear();
	};
	if(m_MacroPlaying || m_MacroPlaybackLive)
	{
		m_aLaserUnfreezeExitInputActive[Connection] = false;
		m_aLaserUnfreezeExitInputSafeTicks[Connection] = 0;
		m_aLaserUnfreezeExitLastSafeTick[Connection] = -1;
		m_aLaserUnfreezeOwned[Connection] = false;
		m_aLaserUnfreezePreviousFire[Connection] = false;
		m_aLaserUnfreezeForcedWeapon[Connection] = false;
		m_aLaserUnfreezeReleaseNextTick[Connection] = false;
		m_aLaserUnfreezeShotStartTick[Connection] = -1;
		m_aLaserUnfreezeShotOwner[Connection] = -1;
		m_aLaserUnfreezePreviewExpireTick[Connection] = 0;
		m_aLaserUnfreezeCachedResult[Connection] = false;
		m_aLaserUnfreezeLastAimTick[Connection] = -1;
		m_aLaserUnfreezeLastFullSearchTick[Connection] = -1;
		ClearPreview();
		return false;
	}
	auto ReleaseOwnedInput = [&]() {
		if(!WasOwned)
			return false;
		if(!m_aLaserUnfreezePreviousFire[Connection] && (Input.m_Fire & 1))
			Input.m_Fire = (Input.m_Fire + 1) & INPUT_STATE_MASK;
		if(m_aLaserUnfreezeForcedWeapon[Connection] && Input.m_WantedWeapon == WEAPON_LASER + 1)
			Input.m_WantedWeapon = 0;
		ClearMovementInput();
		m_aLaserUnfreezeOwned[Connection] = false;
		m_aLaserUnfreezePreviousFire[Connection] = false;
		m_aLaserUnfreezeForcedWeapon[Connection] = false;
		return true;
	};
	if(m_aLaserUnfreezeReleaseNextTick[Connection])
	{
		m_aLaserUnfreezeReleaseNextTick[Connection] = false;
		return ReleaseOwnedInput();
	}
	// Automatic mode: the forecast itself decides whether a laser shot is
	// needed. No hook bind or held mouse button is required.
	const bool WrongWorld = PracticeWorld ? !m_MacroPracticeActive : m_MacroPracticeActive;
	if(!SelfUnfreezeMode || WrongWorld || Client()->State() != IClient::STATE_ONLINE)
	{
		m_aLaserUnfreezeExitInputActive[Connection] = false;
		m_aLaserUnfreezeShotStartTick[Connection] = -1;
		m_aLaserUnfreezeShotOwner[Connection] = -1;
		m_aLaserUnfreezePreviewExpireTick[Connection] = 0;
		ClearPreview();
		return ReleaseOwnedInput();
	}
	const int LiveConnectionId = GameClient()->m_aLocalIds[Connection];
	const int ShooterId = PracticeWorld && LiveConnectionId == m_MacroPracticeLocalId ? m_MacroPracticeLocalId : LiveConnectionId;
	CGameWorld &World = PracticeWorld ? m_MacroPracticeWorld : GameClient()->m_PredictedWorld;
	if(ShooterId < 0 || ShooterId >= MAX_CLIENTS || !World.Collision() || !World.TuningList())
	{
		m_aLaserUnfreezeExitInputActive[Connection] = false;
		m_aLaserUnfreezeShotStartTick[Connection] = -1;
		m_aLaserUnfreezeShotOwner[Connection] = -1;
		m_aLaserUnfreezePreviewExpireTick[Connection] = 0;
		ClearPreview();
		return ReleaseOwnedInput();
	}
	CCharacter *pShooter = World.GetCharacterById(ShooterId);
	if(!pShooter)
	{
		m_aLaserUnfreezeExitInputActive[Connection] = false;
		m_aLaserUnfreezeShotStartTick[Connection] = -1;
		m_aLaserUnfreezeShotOwner[Connection] = -1;
		m_aLaserUnfreezePreviewExpireTick[Connection] = 0;
		ClearPreview();
		return ReleaseOwnedInput();
	}
	// Manual fire always takes priority. The forecast below decides whether a
	// freeze is imminent; neutral input must still be allowed to detect falls.
	if(!WasOwned && (Input.m_Fire & 1))
		return ReleaseOwnedInput();
	// Once the predicted laser hit is confirmed, keep the best verified escape
	// controls until the tee has left the freeze tile or the safety window ends.
	if(m_aLaserUnfreezeExitInputActive[Connection])
	{
		// Neutral exit is intentional: never auto-walk, jump or hook after
		// the laser unfreezes the tee. The search only accepted neutral-safe hits.
		ClearMovementInput();
		const bool StillFrozen = pShooter->m_FreezeTime > 0 || IsActiveTimedFreezeAt(World, pShooter->Core()->m_Pos, pShooter->Team());
		const int CurrentWorldTick = World.GameTick();
		if(CurrentWorldTick != m_aLaserUnfreezeExitLastSafeTick[Connection])
		{
			m_aLaserUnfreezeExitLastSafeTick[Connection] = CurrentWorldTick;
			if(!StillFrozen)
				++m_aLaserUnfreezeExitInputSafeTicks[Connection];
			else
				m_aLaserUnfreezeExitInputSafeTicks[Connection] = 0;
		}
		const bool ExitConfirmed = m_aLaserUnfreezeExitInputSafeTicks[Connection] >= 5;
		const bool ExitTimedOut = CurrentWorldTick >= m_aLaserUnfreezeExitInputUntil[Connection];
		if(ExitConfirmed || ExitTimedOut)
		{
			m_aLaserUnfreezeExitInputActive[Connection] = false;
			m_aLaserUnfreezeExitInput[Connection].m_Hook = 0;
			m_aLaserUnfreezeExitInput[Connection].m_Jump = 0;
			if(ExitConfirmed)
			{
				// Do not inherit manual or previously automated movement after
				// an unfreeze. Direction, jump and hook stay released.
				m_aLaserUnfreezeExitInput[Connection] = CNetObj_PlayerInput{};
				m_aLaserUnfreezeCachedExitInput[Connection] = CNetObj_PlayerInput{};
				m_aLaserUnfreezeCachedResult[Connection] = false;
				m_aLaserUnfreezeCachedFreezeTicks[Connection] = -1;
				m_aLaserUnfreezeExitInputSafeTicks[Connection] = 0;
				m_aLaserUnfreezeExitInputUntil[Connection] = 0;
				m_aLaserUnfreezeExitLastSafeTick[Connection] = -1;
				m_aLaserUnfreezeSearchState[Connection].ResetSearch();
				m_aLaserUnfreezeOwned[Connection] = false;
				m_aLaserUnfreezePreviousFire[Connection] = false;
				m_aLaserUnfreezeForcedWeapon[Connection] = false;
				return true;
			}
		}
		else
		{
			const CNetObj_PlayerInput &ExitInput = m_aLaserUnfreezeExitInput[Connection];
			Input.m_TargetX = ExitInput.m_TargetX;
			Input.m_TargetY = ExitInput.m_TargetY;
			ClearMovementInput();
			return true;
		}
	}
	// Do not erase the preview while its actual laser is still travelling.
	if(m_aLaserUnfreezeShotStartTick[Connection] >= 0)
	{
		if(World.GameTick() < m_aLaserUnfreezePreviewExpireTick[Connection])
		{
			m_aLaserUnfreezePreviewActive[Connection] = true;
			// The planned angle remains valid for macro capture while the beam
			// travels; only OnMacroTrajectoryShotResolved may activate the exit.
			m_aLaserUnfreezePreviewReady[Connection] = true;
			// Keep the laser helper in control until the beam resolves. Returning
			// ReleaseOwnedInput() here used to hand the same packet to AutoHammer
			// on every tick after the first release, while the laser was still flying.
			ClearMovementInput();
			return true;
		}
		m_aLaserUnfreezeShotStartTick[Connection] = -1;
		m_aLaserUnfreezeShotOwner[Connection] = -1;
		m_aLaserUnfreezePreviewExpireTick[Connection] = 0;
		m_aLaserUnfreezeCachedResult[Connection] = false;
		m_aLaserUnfreezeLastAimTick[Connection] = -1;
		m_aLaserUnfreezeLastFullSearchTick[Connection] = -1;
		m_aLaserUnfreezeCooldownUntil[Connection] = 0;
		ClearPreview();
	}
	const int CurrentWorldTick = World.GameTick();
	static thread_local const CGameWorld *s_pLaserBudgetWorld = nullptr;
	static thread_local int s_LaserBudgetTick = -1;
	static thread_local int64_t s_LaserBudgetDeadline = 0;
	if(s_pLaserBudgetWorld != &World || s_LaserBudgetTick != CurrentWorldTick)
	{
		s_pLaserBudgetWorld = &World;
		s_LaserBudgetTick = CurrentWorldTick;
		s_LaserBudgetDeadline = time_get() + std::max<int64_t>(1, time_freq() / 1000);
	}
	const int64_t SearchDeadline = s_LaserBudgetDeadline;
	auto SearchBudgetExpired = [&]() { return time_get() >= SearchDeadline; };
	SLaserUnfreezeSearchState &TileHazardState = m_aLaserUnfreezeSearchState[Connection];
	LaserUnfreezeSwitchStateHash(World, pShooter->Team(), &TileHazardState);
	auto &FreezeTileCache = TileHazardState.m_MTileHazards;
	if(FreezeTileCache.bucket_count() < 8192)
		FreezeTileCache.reserve(8192);
	auto IsTimedFreezeCached = [&](int Index) {
		if(Index < 0)
			return false;
		auto It = FreezeTileCache.find(Index);
		if(It != FreezeTileCache.end())
			return (It->second & 1) != 0;
		if(FreezeTileCache.size() >= 8192)
			FreezeTileCache.clear();
		const unsigned char Flags = LaserUnfreezeTileHazardFlags(World, Index, pShooter->Team());
		FreezeTileCache.emplace(Index, Flags);
		return (Flags & 1) != 0;
	};
	auto IsTimedFreezeAtCached = [&](vec2 Position) {
		return IsTimedFreezeCached(World.Collision()->GetPureMapIndex(Position));
	};
	auto CrossesTimedFreezeCached = [&](vec2 From, vec2 To) {
		const float SegmentLength = distance(From, To);
		const int Samples = std::max(1, (int)std::ceil(SegmentLength / 4.0f));
		for(int Sample = 1; Sample <= Samples; ++Sample)
		{
			const vec2 Position = From + (To - From) * ((float)Sample / (float)Samples);
			if(IsTimedFreezeAtCached(Position))
				return true;
		}
		return false;
	};
	// Keep the last verified beam visible while the next scheduled angle scan
	// runs. The failure branch below expires it after a short grace period.

	// A normal timed freeze blocks weapon firing, so plan the self-hit before
	// the freeze begins. Deep/live freeze cannot be removed by a normal laser.
	if(pShooter->m_FreezeTime > 0 || pShooter->Core()->m_DeepFrozen ||
		pShooter->Core()->m_LiveFrozen || IsActiveHardFreezeAt(World, pShooter->Core()->m_Pos, pShooter->Team()) || pShooter->LaserHitDisabled() ||
		!pShooter->GetWeaponGot(WEAPON_LASER))
		return ReleaseOwnedInput();
	if(!World.m_WorldConfig.m_InfiniteAmmo && pShooter->GetWeaponAmmo(WEAPON_LASER) == 0)
		return ReleaseOwnedInput();
	if(World.GameTick() < m_aLaserUnfreezeCooldownUntil[Connection])
		return ReleaseOwnedInput();

	const CNetObj_PlayerInput &LastForecastInput = m_aLaserUnfreezeCachedInput[Connection];
	bool HookAimChanged = false;
	if(Input.m_Hook || LastForecastInput.m_Hook)
	{
		HookAimChanged = LastForecastInput.m_TargetX != Input.m_TargetX;
		HookAimChanged |= LastForecastInput.m_TargetY != Input.m_TargetY;
	}
	const bool DirectionChanged = LastForecastInput.m_Direction != Input.m_Direction;
	const bool JumpChanged = LastForecastInput.m_Jump != Input.m_Jump;
	const bool HookChanged = LastForecastInput.m_Hook != Input.m_Hook;
	const bool ForecastInputChanged = DirectionChanged || JumpChanged || HookChanged || HookAimChanged;
	const vec2 LastForecastOrigin = m_aLaserUnfreezeLastAimOrigin[Connection];
	const float ForecastPositionDrift = distance(pShooter->Core()->m_Pos, LastForecastOrigin);
	const bool CachedNoFreeze =
		m_aLaserUnfreezeCachedFreezeTicks[Connection] < 0 && !m_aLaserUnfreezeCachedResult[Connection];
	const bool FreezeTimeActive = pShooter->m_FreezeTime > 0;
	const bool FreezeTileActive = IsTimedFreezeAtCached(pShooter->Core()->m_Pos);
	const bool CurrentlyFrozen = FreezeTimeActive || FreezeTileActive;
	const bool SameWorldTick = CurrentWorldTick == m_aLaserUnfreezeLastAimTick[Connection];
	const bool PositionStillClose = ForecastPositionDrift <= 8.0f;
	const bool SameTickForecast = SameWorldTick && PositionStillClose;
	const bool TickDidNotRewind = CurrentWorldTick >= m_aLaserUnfreezeLastAimTick[Connection];
	const bool WithinNoFreezeCacheTicks =
		CurrentWorldTick - m_aLaserUnfreezeLastAimTick[Connection] < 2;
	const bool PositionWithinNoFreezeCache = ForecastPositionDrift <= 64.0f;
	const bool ReuseNoFreezeByTick = CachedNoFreeze && TickDidNotRewind;
	const bool ReuseNoFreezeByPosition = WithinNoFreezeCacheTicks && PositionWithinNoFreezeCache;
	const bool ReuseNoFreezeForecast = ReuseNoFreezeByTick && ReuseNoFreezeByPosition;
	const bool HasPreviousForecast = m_aLaserUnfreezeLastAimTick[Connection] >= 0;
	const bool ReuseCachedForecast =
		!CurrentlyFrozen && !ForecastInputChanged &&
		HasPreviousForecast && (SameTickForecast || ReuseNoFreezeForecast);
	if(ReuseCachedForecast)
	{
		if(m_aLaserUnfreezeOwned[Connection])
		{
			ClearMovementInput();
			return true;
		}
		return ReleaseOwnedInput();
	}
	auto DeferOwnedInputForBudget = [&]() {
		if(!WasOwned)
			return false;
		ClearMovementInput();
		if(m_aLaserUnfreezeForcedWeapon[Connection] && pShooter->GetActiveWeapon() != WEAPON_LASER)
		{
			Input.m_WantedWeapon = WEAPON_LASER + 1;
			if(PracticeWorld)
				m_MacroPracticeInput.m_WantedWeapon = WEAPON_LASER + 1;
			else
				m_aInputData[Connection].m_WantedWeapon = WEAPON_LASER + 1;
		}
		return true;
	};
	CCharacterCore PredictedCore = pShooter->GetCore();
	// Hook direction is part of movement physics. Keep the actual target vector
	// instead of forcing every predicted flight to move to the right.
	CNetObj_PlayerInput PredictionInput = Input;
	PredictedCore.m_Input = PredictionInput;
	PredictedCore.SetCoreWorld(&World.m_Core, World.Collision(), World.Teams());
	CCharacterCore *pOriginalCore = World.m_Core.m_apCharacters[ShooterId];
	World.m_Core.m_apCharacters[ShooterId] = &PredictedCore;
	const vec2 ShooterPosition = PredictedCore.m_Pos;
	// Laser tuning is selected at the muzzle. Each candidate angle checks its
	// own tune zone inside FindLaserSelfUnfreezeAim, so do not reject a map
	// merely because the tee's current tile has zero laser bounces.
	constexpr int MaxPostFreezeTicks = 48;
	constexpr int MaxLaserHitTicks = 48;
	constexpr int FireWindowTicks = 1;
	const float CurrentSpeed = length(PredictedCore.m_Vel);
	const float DirectionalSpeed = PredictedCore.m_Vel.x * Input.m_Direction;
	const bool DirectionCommitted = Input.m_Direction != 0 && DirectionalSpeed >= 2.0f;
	const bool HookCommitted = Input.m_Hook != 0;
	const bool MovementCommitted = Input.m_Jump || HookCommitted || DirectionCommitted || CurrentSpeed >= 8.0f;
	// Keep the normal manual-play lead window; speed scales the extra
	// preparation time without depending on any route automation.
	const int BaseLeadTicks = MovementCommitted ? 10 : 5;
	const int MaxSpeedLeadTicks = MovementCommitted ? 8 : 4;
	const int MaxLeadTicks = BaseLeadTicks + MaxSpeedLeadTicks;
	// Continue the prediction beyond the freeze tile so delayed multi-bounce
	// trickshots have a real target position and a verifiable escape window.
	const int ForecastTicks = std::min(MaxLeadTicks + MaxLaserHitTicks + 6, 80);
	const int InitialForecastTicks = std::min(ForecastTicks, MaxLeadTicks + 4);
	// A TP may place the tee directly on timed freeze between prediction snapshots.
	int FreezeInTicks = IsTimedFreezeAtCached(PredictedCore.m_Pos) ? 0 : -1;
	vec2 FreezePosition = PredictedCore.m_Pos;
	static thread_local std::vector<CCharacterCore> s_vPredictedTeeCores;
	static thread_local std::vector<SPredictedDraggerState> s_vPredictedDraggers;
	static thread_local std::vector<std::vector<SPredictedDraggerState>> s_vPredictedDraggerHistory;
	static thread_local std::vector<int> s_vPredictedMoveRestrictions;
	static thread_local std::vector<int> s_vPredictedTuneZones;
	auto &vPredictedTeeCores = s_vPredictedTeeCores;
	auto &vPredictedDraggers = s_vPredictedDraggers;
	auto &vPredictedDraggerHistory = s_vPredictedDraggerHistory;
	auto &vPredictedMoveRestrictions = s_vPredictedMoveRestrictions;
	auto &vPredictedTuneZones = s_vPredictedTuneZones;
	vPredictedTeeCores.clear();
	if(vPredictedTeeCores.capacity() < (size_t)ForecastTicks + 1)
		vPredictedTeeCores.reserve(ForecastTicks + 1);
	vPredictedTeeCores.push_back(PredictedCore);
	vPredictedDraggers.clear();
	for(CEntity *pEntity = World.FindFirst(CGameWorld::ENTTYPE_DRAGGER); pEntity; pEntity = pEntity->TypeNext())
	{
		CDragger *pDragger = static_cast<CDragger *>(pEntity);
		// An inactive switch/team dragger cannot affect this tee during the
		// forecast. Excluding it avoids carrying useless map entities through
		// every predicted tick and every escape-history snapshot.
		if(!pDragger->IsActiveForTeam(pShooter->Team()))
			continue;
		vPredictedDraggers.push_back({pDragger, pDragger->GetTargetId(),
			pDragger->GetPosition(), pDragger->GetMoverCore()});
	}
	if(vPredictedDraggerHistory.size() < (size_t)ForecastTicks + 1)
		vPredictedDraggerHistory.resize(ForecastTicks + 1);
	for(auto &History : vPredictedDraggerHistory)
		if(History.capacity() < vPredictedDraggers.size())
			History.reserve(vPredictedDraggers.size());
	vPredictedDraggerHistory[0].assign(vPredictedDraggers.begin(), vPredictedDraggers.end());
	auto HasOpenEscapeProbe = [&](vec2 Position) {
		return HasReachableEscapeCell(World, Position, pShooter->Team(),
			&m_aLaserUnfreezeSearchState[Connection], SearchDeadline);
	};
	auto AbortSealedFreezeSearch = [&]() {
		World.m_Core.m_apCharacters[ShooterId] = pOriginalCore;
		m_aLaserUnfreezeCachedFreezeTicks[Connection] = FreezeInTicks;
		m_aLaserUnfreezeCachedResult[Connection] = false;
		m_aLaserUnfreezeCachedExitInput[Connection] = CNetObj_PlayerInput{};
		m_aLaserUnfreezeLastAimTick[Connection] = -1;
		m_aLaserUnfreezeLastFullSearchTick[Connection] = World.GameTick();
		m_aLaserUnfreezeSearchState[Connection].ResetSearch();
		ClearPreview();
		return ReleaseOwnedInput();
	};
	if(FreezeInTicks == 0 && !HasOpenEscapeProbe(FreezePosition))
		return AbortSealedFreezeSearch();

	const int DraggerUpdateInterval = std::max(1, (int)(World.GameTickSpeed() * 0.15f));
	const bool ModernTeleport = !g_Config.m_SvOldTeleportHook && !g_Config.m_SvOldTeleportWeapons;
	int PredictedTeleCheckpoint = pShooter->m_TeleCheckpoint;
	CNetObj_PlayerInput FrozenInput = PredictionInput;
	FrozenInput.m_Direction = 0;
	FrozenInput.m_Jump = 0;
	FrozenInput.m_Hook = 0;
	int PredictedMoveRestrictions = pShooter->GetMoveRestrictions();
	int PredictedTuneZone = pShooter->GetPureTuneZone();
	vPredictedMoveRestrictions.clear();
	vPredictedTuneZones.clear();
	if(vPredictedMoveRestrictions.capacity() < (size_t)ForecastTicks + 1)
		vPredictedMoveRestrictions.reserve(ForecastTicks + 1);
	if(vPredictedTuneZones.capacity() < (size_t)ForecastTicks + 1)
		vPredictedTuneZones.reserve(ForecastTicks + 1);
	vPredictedMoveRestrictions.push_back(PredictedMoveRestrictions);
	vPredictedTuneZones.push_back(PredictedTuneZone);
	const bool DoDeferredTick = !World.m_WorldConfig.m_NoWeakHookAndBounce;
	for(int Tick = 1; Tick <= ForecastTicks; ++Tick)
	{
		if(SearchBudgetExpired())
		{
			World.m_Core.m_apCharacters[ShooterId] = pOriginalCore;
			m_aLaserUnfreezeCachedResult[Connection] = false;
			m_aLaserUnfreezeLastAimTick[Connection] = -1;
			return DeferOwnedInputForBudget();
		}
		const int PredictedGameTick = World.GameTick() + Tick;
		if(PredictedGameTick % DraggerUpdateInterval == 0)
		{
			for(auto &Dragger : vPredictedDraggers)
			{
				Dragger.m_pDragger->AdvancePredictionPosition(Dragger.m_Position, Dragger.m_Core);
				Dragger.m_TargetId = Dragger.m_pDragger->FindPredictionTarget(
					Dragger.m_TargetId, ShooterId, PredictedCore.m_Pos, Dragger.m_Position);
			}
		}
		// Once the tee enters timed freeze, dragger forces cannot move it.
		// Keep advancing mover/target history for the later escape forecast, but
		// skip these repeated collision/range probes while the tee is frozen.
		if(FreezeInTicks < 0)
		{
			for(auto &Dragger : vPredictedDraggers)
				Dragger.m_pDragger->ApplyPredictedForce(Dragger.m_TargetId, pShooter,
					PredictedCore, Dragger.m_Position, PredictedCore.m_Pos, PredictedMoveRestrictions);
		}
		PredictedCore.m_Input = FreezeInTicks < 0 ? Input : FrozenInput;
		PredictedCore.Tick(true, DoDeferredTick);
		if(!DoDeferredTick)
			PredictedCore.TickDeferred();
		const vec2 PreviousPosition = PredictedCore.m_Pos;
		PredictedCore.Move();
		PredictedCore.Quantize();
		pShooter->ApplyPredictedMovementTiles(PredictedCore, PreviousPosition,
			PredictedMoveRestrictions, PredictedTuneZone, true);

		// DFREEZE/LFREEZE cannot be removed by the normal laser self-hit.
		// Stop as soon as the predicted tee enters one instead of spending the
		// remaining scan budget on routes that this weapon cannot complete.
		if(IsActiveHardFreezeAt(World, PredictedCore.m_Pos, pShooter->Team()) ||
			PredictedCore.m_DeepFrozen || PredictedCore.m_LiveFrozen)
		{
			World.m_Core.m_apCharacters[ShooterId] = pOriginalCore;
			m_aLaserUnfreezeCachedFreezeTicks[Connection] = -1;
			m_aLaserUnfreezeCachedResult[Connection] = false;
			m_aLaserUnfreezeCachedExitInput[Connection] = CNetObj_PlayerInput{};
			m_aLaserUnfreezeLastAimTick[Connection] = -1;
			m_aLaserUnfreezeLastFullSearchTick[Connection] = World.GameTick();
			m_aLaserUnfreezeSearchState[Connection].ResetSearch();
			ClearPreview();
			return ReleaseOwnedInput();
		}

		// This forecast advances CCharacterCore directly, so mirror the
		// teleport handling normally performed by CCharacter::HandleTiles.
		vec2 FreezeCheckStart = PreviousPosition;
		const int MapIndex = World.Collision()->GetPureMapIndex(PredictedCore.m_Pos);
		if(MapIndex >= 0)
		{
			const int Checkpoint = World.Collision()->IsTeleCheckpoint(MapIndex);
			if(Checkpoint > 0)
				PredictedTeleCheckpoint = Checkpoint;
		}

		int NormalTeleportNumber = MapIndex >= 0 ? World.Collision()->IsTeleport(MapIndex) : 0;
		int EvilTeleportNumber = MapIndex >= 0 ? World.Collision()->IsEvilTeleport(MapIndex) : 0;
		bool CheckTeleport = MapIndex >= 0 && World.Collision()->IsCheckTeleport(MapIndex);
		bool CheckEvilTeleport = MapIndex >= 0 && World.Collision()->IsCheckEvilTeleport(MapIndex);

		const float TeleportSampleDistance = distance(PreviousPosition, PredictedCore.m_Pos);
		if(MapIndex >= 0 && NormalTeleportNumber == 0 && EvilTeleportNumber == 0 &&
			!CheckTeleport && !CheckEvilTeleport && TeleportSampleDistance > 16.0f)
		{
			const int TeleportSamples = std::max(1, (int)std::ceil(TeleportSampleDistance / 4.0f));
			for(int Sample = 1; Sample <= TeleportSamples; ++Sample)
			{
				const vec2 SamplePosition = PreviousPosition +
							    (PredictedCore.m_Pos - PreviousPosition) * ((float)Sample / (float)TeleportSamples);
				const int CrossedIndex = World.Collision()->GetPureMapIndex(SamplePosition);
				if(CrossedIndex < 0)
					continue;
				const int CrossedCheckpoint = World.Collision()->IsTeleCheckpoint(CrossedIndex);
				if(CrossedCheckpoint > 0)
					PredictedTeleCheckpoint = CrossedCheckpoint;
				if(NormalTeleportNumber == 0)
					NormalTeleportNumber = World.Collision()->IsTeleport(CrossedIndex);
				if(EvilTeleportNumber == 0)
					EvilTeleportNumber = World.Collision()->IsEvilTeleport(CrossedIndex);
				CheckTeleport |= World.Collision()->IsCheckTeleport(CrossedIndex);
				CheckEvilTeleport |= World.Collision()->IsCheckEvilTeleport(CrossedIndex);
				if(NormalTeleportNumber > 0 || EvilTeleportNumber > 0 || CheckTeleport || CheckEvilTeleport)
					break;
			}
		}

		const std::vector<vec2> *pTeleportOutputs = nullptr;
		bool StopVelocityOnTeleport = false;
		bool ResetHookOnTeleport = false;
		if(ModernTeleport && NormalTeleportNumber > 0)
		{
			pTeleportOutputs = &World.Collision()->TeleOuts(NormalTeleportNumber - 1);
			ResetHookOnTeleport = !g_Config.m_SvTeleportHoldHook;
		}
		else if(EvilTeleportNumber > 0)
		{
			pTeleportOutputs = &World.Collision()->TeleOuts(EvilTeleportNumber - 1);
			StopVelocityOnTeleport = ModernTeleport;
			ResetHookOnTeleport = ModernTeleport && !g_Config.m_SvTeleportHoldHook;
		}
		else if(CheckEvilTeleport || CheckTeleport)
		{
			const int CheckpointIndex = PredictedTeleCheckpoint - 1;
			if(CheckpointIndex >= 0)
				pTeleportOutputs = &World.Collision()->TeleCheckOuts(CheckpointIndex);
			StopVelocityOnTeleport = CheckEvilTeleport;
			ResetHookOnTeleport = !g_Config.m_SvTeleportHoldHook;
		}

		if(pTeleportOutputs && pTeleportOutputs->size() == 1)
		{
			// Single-output teleporters can be predicted exactly. Never guess
			// the server's random choice when a teleporter has multiple exits.
			const vec2 TeleportOutput = pTeleportOutputs->front();
			PredictedCore.m_Pos = TeleportOutput;
			FreezeCheckStart = TeleportOutput;
			if(StopVelocityOnTeleport)
				PredictedCore.m_Vel = vec2(0.0f, 0.0f);
			if(ResetHookOnTeleport)
			{
				PredictedCore.SetHookedPlayer(-1);
				PredictedCore.m_HookState = HOOK_RETRACTED;
				PredictedCore.m_HookPos = TeleportOutput;
				PredictedCore.m_HookTick = 0;
			}
			// Update tune/restriction state at the exit without sweeping the
			// impossible line through the map between the input and output.
			pShooter->ApplyPredictedMovementTiles(PredictedCore, TeleportOutput,
				PredictedMoveRestrictions, PredictedTuneZone, true);
		}

		vPredictedTeeCores.push_back(PredictedCore);
		vPredictedMoveRestrictions.push_back(PredictedMoveRestrictions);
		vPredictedTuneZones.push_back(PredictedTuneZone);
		vPredictedDraggerHistory[Tick].assign(vPredictedDraggers.begin(), vPredictedDraggers.end());
		if(FreezeInTicks < 0 && CrossesTimedFreezeCached(FreezeCheckStart, PredictedCore.m_Pos))
		{
			FreezeInTicks = Tick;
			FreezePosition = PredictedCore.m_Pos;
			if(!HasOpenEscapeProbe(FreezePosition))
				return AbortSealedFreezeSearch();
		}
		if(Tick == InitialForecastTicks && (FreezeInTicks < 0 || FreezeInTicks > MaxLeadTicks))
		{
			World.m_Core.m_apCharacters[ShooterId] = pOriginalCore;
			m_aLaserUnfreezeLastFullSearchTick[Connection] = World.GameTick();
			m_aLaserUnfreezeLastAimTick[Connection] = World.GameTick();
			m_aLaserUnfreezeLastAimOrigin[Connection] = ShooterPosition;
			m_aLaserUnfreezeLastAimTarget[Connection] = FreezePosition;
			m_aLaserUnfreezeCachedInput[Connection] = Input;
			m_aLaserUnfreezeCachedFreezeTicks[Connection] = FreezeInTicks;
			m_aLaserUnfreezeCachedResult[Connection] = false;
			ClearPreview();
			return ReleaseOwnedInput();
		}
	}
	World.m_Core.m_apCharacters[ShooterId] = pOriginalCore;
	const int SpeedSampleIndex = std::clamp(FreezeInTicks, 0, (int)vPredictedTeeCores.size() - 1);
	const float CurrentTeeSpeed = length(vPredictedTeeCores.front().m_Vel);
	const float SpeedAtFreeze = length(vPredictedTeeCores[SpeedSampleIndex].m_Vel);
	const float RelevantTeeSpeed = std::max(CurrentTeeSpeed, SpeedAtFreeze);
	const int SpeedLeadTicks = std::clamp(round_to_int(RelevantTeeSpeed * 0.25f), 0, MaxSpeedLeadTicks);
	const int LeadTicks = BaseLeadTicks + SpeedLeadTicks;
	const int SearchWindowTicks = LeadTicks;
	// The faster the tee moves, the earlier weapon selection and aim preparation begin.
	if(FreezeInTicks < 0 || FreezeInTicks > LeadTicks)
	{
		// Publish the latest forecast even when it is outside the firing window.
		// Otherwise a route preview can keep seeing an old "freeze <= 12 ticks" value
		// after the tee has already changed trajectory or moved away from the tile.
		m_aLaserUnfreezeCachedFreezeTicks[Connection] = FreezeInTicks;
		m_aLaserUnfreezeCachedResult[Connection] = false;
		m_aLaserUnfreezeCachedExitInput[Connection] = CNetObj_PlayerInput{};
		m_aLaserUnfreezeLastAimTick[Connection] = -1;
		m_aLaserUnfreezeLastFullSearchTick[Connection] = -1;
		if(FreezeInTicks < 0)
			ClearPreview();
		return ReleaseOwnedInput();
	}

	vec2 Aim(0.0f, 0.0f);
	auto &Path = m_aLaserUnfreezeSearchState[Connection].m_vResultPath;
	Path.clear();
	int BounceCount = 0, HitDelayTicks = 0;
	const bool EnteringSearchWindow = m_aLaserUnfreezeCachedFreezeTicks[Connection] > SearchWindowTicks &&
					  FreezeInTicks <= SearchWindowTicks;
	const bool NeedFinalShotScan = FreezeInTicks <= 2 && m_aLaserUnfreezeCachedFreezeTicks[Connection] > 2;
	const int FullSearchInterval = FreezeInTicks <= 3 ? 4 : (FreezeInTicks <= 8 ? 6 : (FreezeInTicks <= 12 ? 8 : 10));
	const CNetObj_PlayerInput &CachedInput = m_aLaserUnfreezeCachedInput[Connection];
	const bool MovementInputChanged =
		CachedInput.m_Direction != Input.m_Direction ||
		CachedInput.m_Jump != Input.m_Jump ||
		CachedInput.m_Hook != Input.m_Hook;
	// Fast movement is expected near freeze. Do not force a full 360-degree
	// rescan on every tick just because the tee moved one character width.
	const bool PredictionDrifted =
		distance(ShooterPosition, m_aLaserUnfreezeLastAimOrigin[Connection]) > 96.0f ||
		distance(FreezePosition, m_aLaserUnfreezeLastAimTarget[Connection]) > 96.0f;
	bool AllowFullScan = m_aLaserUnfreezeLastFullSearchTick[Connection] < 0;
	AllowFullScan |= World.GameTick() - m_aLaserUnfreezeLastFullSearchTick[Connection] >= FullSearchInterval;
	AllowFullScan |= m_aLaserUnfreezeSearchState[Connection].m_Active;
	const bool EmergencyNearFreezeScan = MovementInputChanged && FreezeInTicks <= 2;
	AllowFullScan |= EnteringSearchWindow || NeedFinalShotScan || EmergencyNearFreezeScan || PredictionDrifted;
	const bool QuickScan = true;
	const int AimRefreshInterval = FreezeInTicks <= 2 ? 1 : (FreezeInTicks <= 5 ? 2 : 3);
	const bool RefreshAim = m_aLaserUnfreezeLastAimTick[Connection] < 0 ||
				World.GameTick() - m_aLaserUnfreezeLastAimTick[Connection] >= AimRefreshInterval ||
				MovementInputChanged || PredictionDrifted;
	bool FoundAim = false, RanFullScan = false, SearchComplete = false;
	CNetObj_PlayerInput EscapeInput = vPredictedTeeCores.front().m_Input;
	// Preserve V167's known-good profile: ZenBlock receives extended
	// post-freeze verification; other maps keep the faster baseline scan.
	// The dep-freeze preflight above now proves tee-sized paths between cells
	// and fails open when a real-position route cannot be established safely.
	const bool ZenBlockPrecision = GameClient()->Map() &&
		str_comp_nocase(GameClient()->Map()->BaseName(), "ZenBlock") == 0;
	if(RefreshAim)
	{
		if(!AllowFullScan && m_aLaserUnfreezeCachedResult[Connection])
			FoundAim = FindLaserSelfUnfreezeAim(World, pShooter, vPredictedTeeCores,
				vPredictedDraggerHistory, vPredictedMoveRestrictions, vPredictedTuneZones, FreezeInTicks,
				&m_aLaserUnfreezeCachedAim[Connection], false, QuickScan,
				&Aim, &Path, &BounceCount, &HitDelayTicks, &EscapeInput, ZenBlockPrecision,
				&m_aLaserUnfreezeSearchState[Connection], nullptr, SearchDeadline);
		// A cached direction can miss briefly as the tee swings. Keep it until
		// the scheduled full scan or the final three-tick fire window.
		if(AllowFullScan)
		{
			FoundAim = FindLaserSelfUnfreezeAim(World, pShooter, vPredictedTeeCores,
				vPredictedDraggerHistory, vPredictedMoveRestrictions, vPredictedTuneZones, FreezeInTicks, nullptr, true, QuickScan,
				&Aim, &Path, &BounceCount, &HitDelayTicks, &EscapeInput, ZenBlockPrecision,
				&m_aLaserUnfreezeSearchState[Connection], &SearchComplete, SearchDeadline);
			RanFullScan = true;
			if(SearchComplete)
				m_aLaserUnfreezeLastFullSearchTick[Connection] = World.GameTick();
		}
		m_aLaserUnfreezeLastAimTick[Connection] = World.GameTick();
		m_aLaserUnfreezeLastAimOrigin[Connection] = ShooterPosition;
		m_aLaserUnfreezeLastAimTarget[Connection] = FreezePosition;
	}
	else if(m_aLaserUnfreezeCachedResult[Connection])
	{
		FoundAim = true;
		Aim = m_aLaserUnfreezeCachedAim[Connection];
		Path = m_avLaserUnfreezeCachedPath[Connection];
		BounceCount = m_aLaserUnfreezeCachedBounceCount[Connection];
		HitDelayTicks = m_aLaserUnfreezeCachedHitDelayTicks[Connection];
		EscapeInput = m_aLaserUnfreezeCachedExitInput[Connection];
	}
	m_aLaserUnfreezeCachedFireTicks[Connection] = FireWindowTicks;
	m_aLaserUnfreezeCachedFreezeTicks[Connection] = FreezeInTicks;
	m_aLaserUnfreezeCachedInput[Connection] = Input;
	if(FoundAim && (HitDelayTicks - FreezeInTicks < 1 || HitDelayTicks - FreezeInTicks > MaxPostFreezeTicks))
	{
		FoundAim = false;
		m_aLaserUnfreezeCachedResult[Connection] = false;
	}
	if(!FoundAim)
	{
		// A cached beam that failed the current movement-aware recheck is no
		// longer a valid plan, even if the next full 360-degree scan is scheduled
		// a few ticks later.
		m_aLaserUnfreezeCachedResult[Connection] = false;
		m_aLaserUnfreezeCachedExitInput[Connection] = CNetObj_PlayerInput{};
		const int PreviewAge = CurrentWorldTick - m_aLaserUnfreezePreviewLastValidTick[Connection];
		const bool KeepVerifiedPreview = !m_avLaserUnfreezePreviewPath[Connection].empty() && PreviewAge >= 0 && PreviewAge <= 5;
		if(KeepVerifiedPreview)
			m_aLaserUnfreezePreviewActive[Connection] = true;
		else
			ClearPreview();
		if((!RanFullScan || !SearchComplete) && WasOwned)
		{
			m_aLaserUnfreezeOwned[Connection] = true;
			if(m_aLaserUnfreezeForcedWeapon[Connection] && pShooter->GetActiveWeapon() != WEAPON_LASER)
				Input.m_WantedWeapon = WEAPON_LASER + 1;
			return true;
		}
		return ReleaseOwnedInput();
	}
	m_aLaserUnfreezeCachedAim[Connection] = Aim;
	m_avLaserUnfreezeCachedPath[Connection] = Path;
	m_aLaserUnfreezeCachedBounceCount[Connection] = BounceCount;
	m_aLaserUnfreezeCachedHitDelayTicks[Connection] = HitDelayTicks;
	m_aLaserUnfreezeCachedExitInput[Connection] = EscapeInput;
	m_aLaserUnfreezeCachedResult[Connection] = true;
	const int TicksAfterFreeze = HitDelayTicks - FreezeInTicks;
	// PracticeWorld receives one input sample for every simulated physics tick,
	// even when those ticks are paced slower in wall-clock time.
	const int InputIntervalTicks = 1;
	const int FreezeTriggerWindowTicks = std::clamp(InputIntervalTicks + 2, 3, 18);
	// Fire shortly before, or on the same input sample as entering timed freeze.
	// Once m_FreezeTime is active, the game rejects weapon fire outright.
	const bool CanFireBeforeFreeze = pShooter->m_FreezeTime == 0;
	const bool FreezeIsImminent = CanFireBeforeFreeze && FreezeInTicks >= 0 && FreezeInTicks <= FreezeTriggerWindowTicks;
	const bool LaserArrivesAfterFreeze = TicksAfterFreeze >= 1 && TicksAfterFreeze <= MaxPostFreezeTicks;
	const bool ReadyToFire = FreezeIsImminent && LaserArrivesAfterFreeze;
	const int PredictedHitIndex = std::clamp(HitDelayTicks, 0, (int)vPredictedTeeCores.size() - 1);
	m_aLaserUnfreezePreviewEnd[Connection] = vPredictedTeeCores[PredictedHitIndex].m_Pos;
	m_avLaserUnfreezePreviewPath[Connection] = Path;
	m_avLaserUnfreezePredictedFallPath[Connection].clear();
	const int LastFallIndex = std::clamp(FreezeInTicks, 0, (int)vPredictedTeeCores.size() - 1);
	for(int Tick = 0; Tick <= LastFallIndex; ++Tick)
		m_avLaserUnfreezePredictedFallPath[Connection].push_back(vPredictedTeeCores[Tick].m_Pos);
	m_aLaserUnfreezePreviewReady[Connection] = ReadyToFire;
	m_aLaserUnfreezePreviewActive[Connection] = true;
	m_aLaserUnfreezePreviewLastValidTick[Connection] = CurrentWorldTick;
	if(!WasOwned)
		m_aLaserUnfreezePreviousFire[Connection] = (Input.m_Fire & 1) != 0;
	if(pShooter->GetActiveWeapon() != WEAPON_LASER)
	{
		Input.m_WantedWeapon = WEAPON_LASER + 1;
		m_aLaserUnfreezeForcedWeapon[Connection] = true;
		m_aLaserUnfreezeOwned[Connection] = true;
		ClearMovementInput();
		return true;
	}
	if(pShooter->GetReloadTimer() > 0)
	{
		m_aLaserUnfreezeOwned[Connection] = true;
		ClearMovementInput();
		return true;
	}
	if(!ReadyToFire)
	{
		m_aLaserUnfreezeOwned[Connection] = WasOwned;
		if(WasOwned)
			ClearMovementInput();
		return WasOwned;
	}
	Input.m_TargetX = round_to_int(Aim.x);
	Input.m_TargetY = round_to_int(Aim.y);
	if(!(Input.m_Fire & 1))
		Input.m_Fire = (Input.m_Fire + 1) & INPUT_STATE_MASK;
	m_aLaserUnfreezeOwned[Connection] = true;
	ClearMovementInput();
	m_aLaserUnfreezeReleaseNextTick[Connection] = true;
	m_aLaserUnfreezeShotStartTick[Connection] = World.GameTick();
	m_aLaserUnfreezeShotOwner[Connection] = ShooterId;
	// Register this shot at the source, so result confirmation also works
	// when fire was already held or every trajectory visual is disabled.
	RegisterMacroTrajectoryShot(World, pShooter, Input);
	m_aLaserUnfreezeExitInput[Connection] = EscapeInput;
	m_aLaserUnfreezeExitInputActive[Connection] = false;
	m_aLaserUnfreezeExitInputSafeTicks[Connection] = 0;
	m_aLaserUnfreezeExitLastSafeTick[Connection] = -1;
	m_aLaserUnfreezeExitInputUntil[Connection] = World.GameTick() + HitDelayTicks + 30;
	m_aLaserUnfreezePreviewExpireTick[Connection] = World.GameTick() + HitDelayTicks + 12;
	m_aLaserUnfreezeCooldownUntil[Connection] = World.GameTick() + HitDelayTicks + 4;
	return true;
}
