/* (c) Magnus Auvinen. See licence.txt in the root of the distribution for more information. */
/* If you are missing that file, acquire a complete release at teeworlds.com.                */
#include "controls.h"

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

namespace
{
	void CopyMacroPracticeWorldDetached(CGameWorld &Destination, CGameWorld &Source)
	{
		std::vector<std::pair<CEntity *, CEntity *>> vOriginalEntityChildren;
		for(int Type = 0; Type < CGameWorld::NUM_ENTTYPES; ++Type)
		{
			for(CEntity *pEntity = Source.FindFirst(Type); pEntity; pEntity = pEntity->TypeNext())
				vOriginalEntityChildren.emplace_back(pEntity, pEntity->m_pChild);
		}

		CGameWorld *pOriginalSourceChild = Source.m_pChild;
		Source.m_pChild = nullptr;
		Destination.CopyWorld(&Source);
		Destination.m_IsMacroPracticeWorld = Source.m_IsMacroPracticeWorld;
		Destination.m_MacroPracticeSwitchesEnabled = Source.m_MacroPracticeSwitchesEnabled;
		Destination.m_MacroPracticeSwitchesDummyOnly = Source.m_MacroPracticeSwitchesDummyOnly;
		Destination.m_MacroPracticeSwitchAllowedClientId = Source.m_MacroPracticeSwitchAllowedClientId;
		Destination.m_pMacroTrajectoryShotUser = Source.m_pMacroTrajectoryShotUser;
		Destination.m_pfnMacroTrajectoryShotResult = Source.m_pfnMacroTrajectoryShotResult;
		Source.m_pChild = pOriginalSourceChild;
		for(const auto &Entry : vOriginalEntityChildren)
			Entry.first->m_pChild = Entry.second;

		// Copy laser doors as well as characters and weapons. Their generated
		// collision is private to the macro practice world and must be rebuilt
		// after every full-world restore.
		for(CEntity *pEntity = Source.FindFirst(CGameWorld::ENTTYPE_DOOR); pEntity; pEntity = pEntity->TypeNext())
			Destination.InsertEntity(new CDoor(*static_cast<CDoor *>(pEntity)), true);

		// A practice world is a standalone simulation, not a child prediction
		// snapshot. Keep both the world links and every entity link detached so
		// later server snapshots cannot invalidate or delete practice entities.
		Destination.m_pParent = nullptr;
		Destination.m_pChild = nullptr;
		Destination.m_IsValidCopy = false;
		for(int Type = 0; Type < CGameWorld::NUM_ENTTYPES; ++Type)
		{
			for(CEntity *pEntity = Destination.FindFirst(Type); pEntity; pEntity = pEntity->TypeNext())
			{
				pEntity->m_pParent = nullptr;
				pEntity->m_pChild = nullptr;
			}
		}
		if(Destination.m_IsMacroPracticeWorld)
			Destination.ResetDoorCollision();
	}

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
				pState->m_mTileHazards.clear();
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
		bool ZenBlockPrecision, SLaserUnfreezeSearchState *pSearchState = nullptr, bool *pSearchComplete = nullptr)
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
		auto &TileHazardCache = pSearchState ? pSearchState->m_mTileHazards : LocalTileHazardCache;
		if(TileHazardCache.bucket_count() < 128)
			TileHazardCache.reserve(128);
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
		// Hard wall-clock budget for the entire angle search. The caller retries
		// on later ticks with cached geometry instead of blocking one render frame.
		const int64_t SearchDeadline = time_get() + std::max<int64_t>(1, time_freq() * 2 / 1000);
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
		// Keep the quick scan small, but retain up to 100 distinct full-scan
		// candidates for the deferred real-laser verification phase. The search
		// still obeys its 2 ms per-update budget, so this does not create a frame spike.
		const size_t MaxRefinedAngleCandidates = 100u;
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

			// Auto-unfreeze must not turn into an automatic movement controller.
			// Accept a laser angle only when the tee can leave the timed-freeze tile
			// on its existing momentum with every movement input held neutral.
			// If that cannot be proven safe, reject this laser candidate instead.
			CNetObj_PlayerInput NeutralExitInput = EscapeInput;
			NeutralExitInput.m_Direction = 0;
			NeutralExitInput.m_Jump = 0;
			NeutralExitInput.m_Hook = 0;
			NeutralExitInput.m_Fire = 0;
			NeutralExitInput.m_NextWeapon = 0;
			NeutralExitInput.m_PrevWeapon = 0;
			NeutralExitInput.m_WantedWeapon = 0;
			const CNetObj_PlayerInput aEscapeActions[] = {NeutralExitInput};

			auto IsDeathIndex = [&](int Index) {
				if(Index < 0)
					return false;
				return IsDeathIndexCached(Index);
			};

			for(const CNetObj_PlayerInput &EscapeAction : aEscapeActions)
			{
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
				bool Escaped = false;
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
						break;

					const int CurrentIndex = pCollision->GetPureMapIndex(EscapeCore.m_Pos);
					const bool LeftStartingTile = CurrentIndex >= 0 && CurrentIndex != FreezeTileIndex;
					if(LeftStartingTile)
						++ConsecutiveSafeTicks;
					else
						ConsecutiveSafeTicks = 0;
					if(ConsecutiveSafeTicks >= RequiredSafeTicks)
					{
						Escaped = true;
						const float SpeedQuality = std::min(length(EscapeCore.m_Vel), 24.0f) * 0.35f;
						const float MovementQuality = distance(EscapeStartPos, EscapeCore.m_Pos) * 0.12f;
						const float HookQuality = EscapeCore.m_HookState == HOOK_GRABBED ? 2.0f : 0.0f;
						const float LandingQuality = ZenBlockPrecision && pCollision->IsOnGround(EscapeCore.m_Pos, pShooter->GetProximityRadius()) ? 12.0f : 0.0f;
						EscapeQuality = (float)(EscapeTicks - EscapeTick) + SpeedQuality + MovementQuality + HookQuality + LandingQuality;
						break;
					}
				}

				if(Escaped && EscapeQuality > BestEscapeQuality)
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
			ProbeWorld.CopyWorld(&World);
			ProbeWorld.m_WorldConfig.m_PredictWeapons = true;
			ProbeWorld.m_WorldConfig.m_InfiniteAmmo = true;
			if(!ProbeWorld.GetCharacterById(OwnerId))
				return false;

			// A self-unfreeze probe must not be accepted because another tee
			// happened to stop the beam first.
			for(int Id = 0; Id < MAX_CLIENTS; ++Id)
			{
				if(Id == OwnerId)
					continue;
				if(CCharacter *pOther = ProbeWorld.GetCharacterById(Id))
					delete pOther;
			}
			for(CEntity *pEntity = ProbeWorld.FindFirst(CGameWorld::ENTTYPE_LASER); pEntity;)
			{
				CEntity *pNext = pEntity->TypeNext();
				delete pEntity;
				pEntity = pNext;
			}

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

			std::vector<vec2> ProbePath;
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
							*pVerifiedPath = std::move(ProbePath);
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
		const int CoarseSamples = SearchQuickScan ? 180 : 360;
		const float CoarseAngleStep = 2.0f * pi / CoarseSamples;
		const int FirstRefinementSteps = SearchQuickScan ? 10 : 32;
		const float FirstRefinementStep = SearchQuickScan ? 0.08f : 0.02f;
		const int FineRefinementSteps = SearchQuickScan ? 6 : 24;
		const float FineRefinementStep = SearchQuickScan ? 0.01f : 0.00075f;

		// Phase 0: coarse ray sweep. The cursor and best candidate set survive
		// between calls, so a one-frame deadline never restarts the same angles.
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
			for(const auto &Candidate : pSearchState->m_vCandidates)
			{
				if(pSearchState->m_vProbeAngles.size() >= 100u)
					break;
				AddActualProbeAngle(Candidate.m_Angle);
			}
			pSearchState->m_ProbeCandidate = 0;
			pSearchState->m_Phase = 3;
		}

		// Phase 3: one real copied-world CLaser probe per frame slice. The
		// direction is not accepted until the actual physics simulation succeeds.
		if(pSearchState->m_Phase == 3)
		{
			if(pSearchState->m_vProbeAngles.empty() ||
				pSearchState->m_ProbeCandidate >= (int)pSearchState->m_vProbeAngles.size())
			{
				pSearchState->ResetSearch();
				*pSearchComplete = true;
				return false;
			}
			if(SearchBudgetExpired())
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

} // namespace

CControls::CControls()
{
	mem_zero(&m_aLastData, sizeof(m_aLastData));
	std::fill(std::begin(m_aMouseOnAction), std::end(m_aMouseOnAction), false);
	std::fill(std::begin(m_aMousePos), std::end(m_aMousePos), vec2(0.0f, 0.0f));
	std::fill(std::begin(m_aMousePosOnAction), std::end(m_aMousePosOnAction), vec2(0.0f, 0.0f));
	std::fill(std::begin(m_aTargetPos), std::end(m_aTargetPos), vec2(0.0f, 0.0f));
	std::fill(std::begin(m_aMouseInputType), std::end(m_aMouseInputType), EMouseInputType::ABSOLUTE);
}

void CControls::OnShutdown()
{
	SetMacroFlyButton(false);
	m_MacroLiveFlyHeld = false;
	m_MacroPracticeFlyHeld = false;
	m_MacroPracticeFlyReleasePending = false;
	m_MacroPlaybackObserverReleasePending = false;
	if(m_MacroRecording || m_MacroPlaying || m_MacroPlaybackLive)
		StopMacroRecording();
	m_MacroPlaybackDummySwapOffset = 0;
	m_MacroPracticeFlyHeld = false;
	m_MacroPracticeFlyReleasePending = false;
	m_MacroLiveFlyHeld = false;
	if(m_MacroPracticeActive)
		StopMacroPractice();
	else
		RestoreMacroBinds();
}

void CControls::OnReset()
{
	m_vVortDrawSegments.clear();
	m_aVortDrawMapName[0] = 0;
	m_VortDrawStrokeActive = false;
	m_vAutoPassWaypoints.clear();
	m_aAutoPassMapName[0] = '\0';
	m_FentBotPlanningOnly = false;
	m_FentBotRouteReady = false;
	m_FentBotActive = false;
	g_Config.m_ClAutoPass = 0;
	m_AutoPassWaypointIndex = 0;
	m_AutoPassStuckTicks = 0;
	m_AutoPassGrenadeDirectionCursor = 0;
	SetMacroFlyButton(false);
	m_MacroLiveFlyHeld = false;
	m_MacroPracticeFlyHeld = false;
	m_MacroPracticeFlyReleasePending = false;
	m_MacroPlaybackObserverReleasePending = false;
	// A held +auto_triplefly bind may not receive its release event when the
	// connection is reset. Restore the user's dummy settings in that case.
	if(m_AutoTripleflyBindActive)
		SetAutoTriplefly(false);
	m_TripleflyHookSent = false;
	StopMacroPractice();
	ResetInput(0);
	ResetInput(1);

	std::fill(std::begin(m_aAmmoCount), std::end(m_aAmmoCount), 0);

	m_LastSendTime = 0;
	m_MacroRecording = false;
	m_MacroPlaying = false;
	m_MacroPlaybackLive = false;
	m_MacroPlaybackStartPending = false;
	m_MacroPlaybackManualDummyOverride = false;
	m_MacroPlaybackDummySwapOffset = 0;
	m_MacroPlaybackLastTick = -1;
	m_MacroPlaybackLastInputSendTick = -1;
	m_MacroPlaybackSendAccumulator = 0;
	m_MacroRouteNextBranchIndex = 0;
	m_MacroRoutePreviousConnection = -1;
	std::fill(std::begin(m_aAutoHammerOwned), std::end(m_aAutoHammerOwned), false);
	std::fill(std::begin(m_aAutoHammerPreviousFire), std::end(m_aAutoHammerPreviousFire), false);
	std::fill(std::begin(m_aAutoHammerForcedWeapon), std::end(m_aAutoHammerForcedWeapon), false);
	std::fill(std::begin(m_aAutoHammerPreviousWeapon), std::end(m_aAutoHammerPreviousWeapon), -1);
	std::fill(std::begin(m_aAutoHookTargetClientId), std::end(m_aAutoHookTargetClientId), -1);
	std::fill(std::begin(m_aAutoHookSmoothAimValid), std::end(m_aAutoHookSmoothAimValid), false);
	std::fill(std::begin(m_aAutoHookFollowing), std::end(m_aAutoHookFollowing), false);
	std::fill(std::begin(m_aAutoHookLastSmoothTime), std::end(m_aAutoHookLastSmoothTime), 0);
	std::fill(std::begin(m_aAutoHookLastSmoothTick), std::end(m_aAutoHookLastSmoothTick), -1);
	std::fill(std::begin(m_aLaserUnfreezeLastAimTick), std::end(m_aLaserUnfreezeLastAimTick), -1);
	std::fill(std::begin(m_aLaserUnfreezeLastFullSearchTick), std::end(m_aLaserUnfreezeLastFullSearchTick), -1);
	std::fill(std::begin(m_aLaserUnfreezeCachedFreezeTicks), std::end(m_aLaserUnfreezeCachedFreezeTicks), -1);
	std::fill(std::begin(m_aLaserUnfreezeCachedResult), std::end(m_aLaserUnfreezeCachedResult), false);
	std::fill(std::begin(m_aLaserUnfreezeExitInputActive), std::end(m_aLaserUnfreezeExitInputActive), false);
	std::fill(std::begin(m_aLaserUnfreezeExitInputSafeTicks), std::end(m_aLaserUnfreezeExitInputSafeTicks), 0);
	std::fill(std::begin(m_aLaserUnfreezeExitLastSafeTick), std::end(m_aLaserUnfreezeExitLastSafeTick), -1);
	std::fill(std::begin(m_aLaserUnfreezeExitInputUntil), std::end(m_aLaserUnfreezeExitInputUntil), 0);
	std::fill(std::begin(m_aLaserUnfreezePreviewActive), std::end(m_aLaserUnfreezePreviewActive), false);
	std::fill(std::begin(m_aLaserUnfreezePreviewReady), std::end(m_aLaserUnfreezePreviewReady), false);
	std::fill(std::begin(m_aLaserUnfreezeShotStartTick), std::end(m_aLaserUnfreezeShotStartTick), -1);
	std::fill(std::begin(m_aLaserUnfreezeShotOwner), std::end(m_aLaserUnfreezeShotOwner), -1);
	std::fill(std::begin(m_aLaserUnfreezePreviewExpireTick), std::end(m_aLaserUnfreezePreviewExpireTick), 0);
	std::fill(std::begin(m_aLaserUnfreezePreviewLastValidTick), std::end(m_aLaserUnfreezePreviewLastValidTick), -1);
	for(int Connection = 0; Connection < NUM_DUMMIES; ++Connection)
	{
		m_aLaserUnfreezeSearchState[Connection].Reset();
		m_avLaserUnfreezePreviewPath[Connection].clear();
		m_avLaserUnfreezePredictedFallPath[Connection].clear();
		m_avLaserUnfreezeCachedPath[Connection].clear();
	}
	m_MacroStopAtTickArmed = false;
	m_MacroPlaybackSeekTargetIndex = -1;
	std::fill(std::begin(m_aMacroPlaybackWeaponOverride), std::end(m_aMacroPlaybackWeaponOverride), -1);
	std::fill(std::begin(m_aMacroPickupWeaponOverride), std::end(m_aMacroPickupWeaponOverride), -1);
	std::fill(std::begin(m_aMacroLiveFireOffset), std::end(m_aMacroLiveFireOffset), 0);
	std::fill(std::begin(m_aMacroLiveNextWeaponOffset), std::end(m_aMacroLiveNextWeaponOffset), 0);
	std::fill(std::begin(m_aMacroLivePrevWeaponOffset), std::end(m_aMacroLivePrevWeaponOffset), 0);
	std::fill(std::begin(m_aMacroManualDirectionActive), std::end(m_aMacroManualDirectionActive), false);
	std::fill(std::begin(m_aMacroManualJumpActive), std::end(m_aMacroManualJumpActive), false);
	std::fill(std::begin(m_aMacroManualHookActive), std::end(m_aMacroManualHookActive), false);
	std::fill(std::begin(m_aMacroManualAimActive), std::end(m_aMacroManualAimActive), false);
	std::fill(std::begin(m_aMacroPlaybackConnectionUsed), std::end(m_aMacroPlaybackConnectionUsed), false);
	m_MacroPlaybackIndex = 0;
	m_MacroCurrentFrame = {};
	m_MacroHasCurrentFrame = false;
	m_MacroHoldCurrentFrame = false;
	m_vMacroFrames.clear();
	m_vMacroFrameTicks.clear();
	m_vMacroEvents.clear();
	m_MacroPlaybackEventIndex = 0;
	m_MacroPlaybackElapsedTicks = 0;
	m_MacroRangeEditActive = false;
	m_MacroRangeEditSkipStopSample = false;
	m_MacroRangeEditStartIndex = -1;
	m_MacroRangeEditEndIndex = -1;
	m_vMacroRangeEditOriginalFrames.clear();
	m_vMacroRangeEditOriginalFrameTicks.clear();
	for(auto &vSamples : m_avMacroRangeEditOriginalInputSamples)
		vSamples.clear();
	for(auto &vSamples : m_avMacroInputSamples)
		vSamples.clear();
	m_vMacroTrajectory.clear();
	m_vMacroTrajectoryTrickshotPoints.clear();
	m_vMacroTrajectoryShots.clear();
	m_vMacroTrajectoryDots.clear();
	m_vMacroTrajectoryDotsOutline.clear();
	m_MacroRecordingStartTime = 0;
	std::fill(std::begin(m_aManualHook), std::end(m_aManualHook), false);
	std::fill(std::begin(m_aAutoHookActive), std::end(m_aAutoHookActive), false);
	std::fill(std::begin(m_aAutoHookFireActive), std::end(m_aAutoHookFireActive), false);
	std::fill(std::begin(m_aAutoAvoidActive), std::end(m_aAutoAvoidActive), false);
	std::fill(std::begin(m_aAutoEdgeHookActive), std::end(m_aAutoEdgeHookActive), false);
	m_MacroPracticeFlyHeld = false;
	m_MacroPracticeFlyReleasePending = false;
	m_MacroLiveFlyHeld = false;
	if(GameClient()->m_DummyInput.m_Fire & 1)
		++GameClient()->m_DummyInput.m_Fire;
	GameClient()->m_DummyInput.m_Fire &= INPUT_STATE_MASK;
	m_AutoHammerBindActive = false;
	m_AutoUnfreezeBindActive = false;
	m_AutoHookBindActive = false;
	m_aInputData[!g_Config.m_ClDummy] = GameClient()->m_DummyInput;
}

void CControls::ResetInput(int Dummy)
{
	m_aLastData[Dummy].m_Direction = 0;
	// simulate releasing the fire button
	if((m_aLastData[Dummy].m_Fire & 1) != 0)
		m_aLastData[Dummy].m_Fire++;
	m_aLastData[Dummy].m_Fire &= INPUT_STATE_MASK;
	m_aLastData[Dummy].m_Jump = 0;
	m_aInputData[Dummy] = m_aLastData[Dummy];

	m_aInputDirectionLeft[Dummy] = 0;
	m_aInputDirectionRight[Dummy] = 0;
}

void CControls::OnPlayerDeath()
{
	std::fill(std::begin(m_aAmmoCount), std::end(m_aAmmoCount), 0);
}

struct CInputState
{
	CControls *m_pControls;
	int *m_apVariables[NUM_DUMMIES];
	bool m_IsMouseAction;
	bool m_IsHookAction = false;
	bool m_IsJumpAction = false;
	bool m_IsFireAction = false;
	bool m_IsDirectionLeft = false;
	bool m_IsDirectionRight = false;
};

void CControls::ConKeyInputState(IConsole::IResult *pResult, void *pUserData)
{
	CInputState *pState = (CInputState *)pUserData;
	CControls *pSelf = pState->m_pControls;

	if(!pSelf->m_MacroPracticeActive && pSelf->GameClient()->m_GameInfo.m_BugDDRaceInput && pSelf->GameClient()->m_Snap.m_SpecInfo.m_Active)
		return;

	const int Stroke = pResult->GetInteger(0);
	const int Dummy = pSelf->m_MacroPlaybackLive ? pSelf->m_MacroPlaybackDummy : g_Config.m_ClDummy;

	// After the user touches an action, its live state replaces the recorded state,
	// including key release, so manual intervention can cancel a held TAS action.
	if(pSelf->m_MacroPlaybackLive || (pSelf->m_MacroPracticeActive && pSelf->m_MacroPlaying))
	{
		if(pState->m_IsDirectionLeft || pState->m_IsDirectionRight)
			pSelf->m_aMacroManualDirectionActive[Dummy] = true;
		if(pState->m_IsJumpAction)
			pSelf->m_aMacroManualJumpActive[Dummy] = true;
		if(pState->m_IsHookAction)
			pSelf->m_aMacroManualHookActive[Dummy] = true;
	}

	// Practice controls must never enter the real DDNet input buffers. Those
	// buffers are also consumed by the live prediction world, not only SnapInput.
	if(pSelf->m_MacroPracticeActive)
	{
		bool HandledPracticeInput = false;
		if(pState->m_IsDirectionLeft)
		{
			pSelf->m_MacroPracticeDirectionLeft = Stroke != 0;
			if(Stroke)
				pSelf->m_MacroPracticePendingDirectionLeft = true;
			HandledPracticeInput = true;
		}
		if(pState->m_IsDirectionRight)
		{
			pSelf->m_MacroPracticeDirectionRight = Stroke != 0;
			if(Stroke)
				pSelf->m_MacroPracticePendingDirectionRight = true;
			HandledPracticeInput = true;
		}
		if(pState->m_IsJumpAction)
		{
			pSelf->m_MacroPracticeInput.m_Jump = Stroke;
			if(Stroke)
				pSelf->m_MacroPracticePendingJump = true;
			HandledPracticeInput = true;
		}
		if(pState->m_IsHookAction)
		{
			pSelf->m_MacroPracticeInput.m_Hook = Stroke;
			pSelf->m_aManualHook[Dummy] = Stroke != 0;
			if(Stroke)
				pSelf->m_MacroPracticePendingHook = true;
			HandledPracticeInput = true;
		}
		if(HandledPracticeInput)
		{
			if(Stroke && pState->m_IsMouseAction && g_Config.m_ClSubTickAiming &&
				pSelf->GameClient()->m_Binds.m_HandlingNewBind)
			{
				pSelf->m_aMouseOnAction[Dummy] = true;
			}
			pSelf->RecordMacroInputSample(pSelf->m_MacroPracticeInput);
			return;
		}
	}

	*pState->m_apVariables[Dummy] = Stroke;
	if(pState->m_IsHookAction)
		pSelf->m_aManualHook[Dummy] = Stroke != 0;

	if(Stroke && pState->m_IsMouseAction && g_Config.m_ClSubTickAiming &&
		pSelf->GameClient()->m_Binds.m_HandlingNewBind)
	{
		pSelf->m_aMouseOnAction[Dummy] = true;
	}
}

void CControls::ConKeyInputCounter(IConsole::IResult *pResult, void *pUserData)
{
	CInputState *pState = (CInputState *)pUserData;
	CControls *pSelf = pState->m_pControls;

	if(!pSelf->m_MacroPracticeActive &&
		((pSelf->GameClient()->m_GameInfo.m_BugDDRaceInput && pSelf->GameClient()->m_Snap.m_SpecInfo.m_Active) ||
			pSelf->GameClient()->m_Spectator.IsActive()))
	{
		return;
	}

	const int Stroke = pResult->GetInteger(0);
	const int Dummy = pSelf->m_MacroPlaybackLive ? pSelf->m_MacroPlaybackDummy : g_Config.m_ClDummy;

	if(pSelf->m_MacroPracticeActive && pState->m_IsFireAction)
	{
		// Keep the normal DDNet press/release counter, but in a private buffer.
		// This preserves same-tick hammer and gun taps without an extra queue tick.
		int &Fire = pSelf->m_MacroPracticeInput.m_Fire;
		if((Fire & 1) != Stroke)
		{
			++Fire;
			if(!pSelf->m_MacroPlaying)
				++pSelf->m_MacroPracticePendingFireTransitions;
			if(pSelf->m_MacroPlaying)
				++pSelf->m_aMacroLiveFireOffset[Dummy];
		}
		Fire &= INPUT_STATE_MASK;
		if(Stroke && pState->m_IsMouseAction && g_Config.m_ClSubTickAiming &&
			pSelf->GameClient()->m_Binds.m_HandlingNewBind)
		{
			pSelf->m_aMouseOnAction[Dummy] = true;
		}
		pSelf->RecordMacroInputSample(pSelf->m_MacroPracticeInput);
		return;
	}

	int *pVariable = pState->m_apVariables[Dummy];
	if(((*pVariable) & 1) != Stroke)
	{
		++(*pVariable);
		if(pSelf->m_MacroPlaybackLive && pState->m_IsFireAction)
			++pSelf->m_aMacroLiveFireOffset[Dummy];
		if(Stroke && pState->m_IsMouseAction && g_Config.m_ClSubTickAiming &&
			pSelf->GameClient()->m_Binds.m_HandlingNewBind)
		{
			pSelf->m_aMouseOnAction[Dummy] = true;
		}
	}
	*pVariable &= INPUT_STATE_MASK;
}

void CControls::ConAutoTriplefly(IConsole::IResult *pResult, void *pUserData)
{
	(void)pResult;
	CControls *pSelf = (CControls *)pUserData;
	pSelf->SetAutoTriplefly(!pSelf->m_AutoTripleflyBindActive);
}

void CControls::ConAutoTripleflyEnable(IConsole::IResult *pResult, void *pUserData)
{
	(void)pResult;
	((CControls *)pUserData)->SetAutoTriplefly(true);
}

void CControls::ConAutoTripleflyDisable(IConsole::IResult *pResult, void *pUserData)
{
	(void)pResult;
	((CControls *)pUserData)->SetAutoTriplefly(false);
}

void CControls::ConAutoHammerEnable(IConsole::IResult *pResult, void *pUserData)
{
	(void)pResult;
	static_cast<CControls *>(pUserData)->m_AutoHammerBindActive = true;
}

void CControls::ConAutoHammerDisable(IConsole::IResult *pResult, void *pUserData)
{
	(void)pResult;
	static_cast<CControls *>(pUserData)->m_AutoHammerBindActive = false;
}

void CControls::ConAutoUnfreezeEnable(IConsole::IResult *pResult, void *pUserData)
{
	(void)pResult;
	static_cast<CControls *>(pUserData)->m_AutoUnfreezeBindActive = true;
}

void CControls::ConAutoUnfreezeDisable(IConsole::IResult *pResult, void *pUserData)
{
	(void)pResult;
	static_cast<CControls *>(pUserData)->m_AutoUnfreezeBindActive = false;
}

void CControls::ConAutoHookEnable(IConsole::IResult *pResult, void *pUserData)
{
	(void)pResult;
	static_cast<CControls *>(pUserData)->m_AutoHookBindActive = true;
}

void CControls::ConAutoHookDisable(IConsole::IResult *pResult, void *pUserData)
{
	(void)pResult;
	static_cast<CControls *>(pUserData)->m_AutoHookBindActive = false;
}

void CControls::ConToggleAutoHammer(IConsole::IResult *pResult, void *pUserData)
{
	(void)pResult;
	g_Config.m_ClAutoHammer = !g_Config.m_ClAutoHammer;
	static_cast<CControls *>(pUserData)->m_AutoHammerBindActive = false;
}

void CControls::ConToggleAutoUnfreeze(IConsole::IResult *pResult, void *pUserData)
{
	(void)pResult;
	g_Config.m_ClLaserUnfreezeFp = !g_Config.m_ClLaserUnfreezeFp;
	static_cast<CControls *>(pUserData)->m_AutoUnfreezeBindActive = false;
}

void CControls::ConToggleAutoHook(IConsole::IResult *pResult, void *pUserData)
{
	(void)pResult;
	g_Config.m_ClAutoHook = !g_Config.m_ClAutoHook;
	static_cast<CControls *>(pUserData)->m_AutoHookBindActive = false;
}

void CControls::SetAutoTriplefly(bool Enable)
{
	if(Enable == m_AutoTripleflyBindActive)
		return;

	if(Enable)
	{
		if(Client()->State() != IClient::STATE_ONLINE ||
			!Client()->DummyConnected() ||
			GameClient()->m_aLocalIds[0] < 0 ||
			GameClient()->m_aLocalIds[1] < 0)
		{
			GameClient()->Echo("Для Triplefly подключи основной тии и дамми.");
			return;
		}

		m_AutoTripleflyPreviousAuto = g_Config.m_ClAutoTriplefly;
		m_AutoTripleflyPreviousDummyCopyMoves = g_Config.m_ClDummyCopyMoves;
		m_AutoTripleflyPreviousDummyHook = g_Config.m_ClDummyHook;

		m_AutoTripleflyBindActive = true;
		g_Config.m_ClAutoTriplefly = 1;
		if(m_MacroPracticeActive && !m_MacroPracticeDummyEnabled)
		{
			m_MacroPracticeDummyInput = {};
			m_MacroPracticeDummyInput.m_PlayerFlags = PLAYERFLAG_PLAYING;
			m_MacroPracticeDummyInput.m_TargetX = 1;
		}
		g_Config.m_ClDummyCopyMoves = 1;
		g_Config.m_ClDummyHook = 0;
		// The helper adds brief hook windows and leaves hammer/fire/jump
		// settings untouched so the user's normal flight continues.
		m_TripleflyFlightActive = false;
		m_TripleflyNextHookTick = -1;
		m_TripleflyHookStartTick = -1;
		m_TripleflyHookEndTick = -1;
		m_TripleflyHookDuration = 3;
		m_TripleflyHookSent = false;
		m_TripleflyHammerBeforeHook = false;
		std::fill(std::begin(m_aTripleflyTargetFound), std::end(m_aTripleflyTargetFound), false);
		std::fill(std::begin(m_aTripleflyTargetClientId), std::end(m_aTripleflyTargetClientId), -1);
		GameClient()->Echo(m_MacroPracticeActive ?
					   "FP-флай активен: дамми целится в активного тии и бьёт молотом." :
					   "Triplefly активен, пока удерживается бинд. Начни флайт — дамми сам ищет третьего тии.");
	}
	else
	{
		m_AutoTripleflyBindActive = false;
		g_Config.m_ClAutoTriplefly = m_AutoTripleflyPreviousAuto;
		g_Config.m_ClDummyCopyMoves = m_AutoTripleflyPreviousDummyCopyMoves;
		g_Config.m_ClDummyHook = m_AutoTripleflyPreviousDummyHook;
		m_TripleflyFlightActive = false;
		m_TripleflyHammerBeforeHook = false;
		m_TripleflyNextHookTick = -1;
		m_TripleflyHookStartTick = -1;
		m_TripleflyHookEndTick = -1;
		std::fill(std::begin(m_aTripleflyTargetFound), std::end(m_aTripleflyTargetFound), false);
		std::fill(std::begin(m_aTripleflyTargetClientId), std::end(m_aTripleflyTargetClientId), -1);
		GameClient()->m_DummyInput.m_Hook = 0;
		m_aInputData[!g_Config.m_ClDummy].m_Hook = 0;
		if(m_MacroPracticeActive && !m_MacroPracticeDummyEnabled)
		{
			CNetObj_PlayerInput IdlePracticeDummy{};
			IdlePracticeDummy.m_PlayerFlags = PLAYERFLAG_PLAYING;
			IdlePracticeDummy.m_TargetX = 1;
			m_MacroPracticeDummyInput = IdlePracticeDummy;
			const int PracticeDummyId = GameClient()->m_aLocalIds[!g_Config.m_ClDummy];
			if(CCharacter *pPracticeDummy = m_MacroPracticeWorld.GetCharacterById(PracticeDummyId))
			{
				pPracticeDummy->OnPredictedInput(&IdlePracticeDummy);
				pPracticeDummy->OnDirectInput(&IdlePracticeDummy);
				pPracticeDummy->SetInput(&IdlePracticeDummy);
			}
		}
		GameClient()->Echo("Triplefly остановлен; настройки дамми восстановлены.");
	}
}

bool CControls::TripleflyHookActive() const
{
	if(!m_AutoTripleflyBindActive || !m_TripleflyFlightActive || m_TripleflyHammerBeforeHook ||
		m_TripleflyHookStartTick < 0 || m_TripleflyHookEndTick <= m_TripleflyHookStartTick)
		return false;

	const int ActiveTee = g_Config.m_ClDummy;
	if(ActiveTee < 0 || ActiveTee >= NUM_DUMMIES || !m_aTripleflyTargetFound[ActiveTee])
		return false;

	const int HookerConnection = 1 - ActiveTee;
	const int CurrentTick = m_MacroPracticeActive ? m_MacroPracticeWorld.GameTick() : Client()->GameTick(HookerConnection);
	return CurrentTick >= m_TripleflyHookStartTick && CurrentTick < m_TripleflyHookEndTick;
}
void CControls::ConMacroPracticeInput(IConsole::IResult *pResult, void *pUserData)
{
	SMacroPracticeDummyBind *pBind = (SMacroPracticeDummyBind *)pUserData;
	CControls *pSelf = pBind->m_pControls;
	const bool Pressed = pResult->GetInteger(0) != 0;
	const int Dummy = pSelf->m_MacroPlaybackLive ? pSelf->m_MacroPlaybackDummy : g_Config.m_ClDummy;

	if(pBind->m_Action == EMacroPracticeDummyAction::SHOW_HOOK_COLL)
	{
		pSelf->m_aShowHookColl[Dummy] = Pressed;
		return;
	}

	// Weapon selection commands are one-tick events and also work while a
	// macro is playing, where they become manual overrides for that tee.
	int WantedWeapon = 0;
	switch(pBind->m_Action)
	{
	case EMacroPracticeDummyAction::WEAPON_HAMMER: WantedWeapon = WEAPON_HAMMER + 1; break;
	case EMacroPracticeDummyAction::WEAPON_GUN: WantedWeapon = WEAPON_GUN + 1; break;
	case EMacroPracticeDummyAction::WEAPON_SHOTGUN: WantedWeapon = WEAPON_SHOTGUN + 1; break;
	case EMacroPracticeDummyAction::WEAPON_GRENADE: WantedWeapon = WEAPON_GRENADE + 1; break;
	case EMacroPracticeDummyAction::WEAPON_LASER: WantedWeapon = WEAPON_LASER + 1; break;
	default: break;
	}
	if(WantedWeapon > 0)
	{
		if(!Pressed)
			return;
		if(pSelf->m_MacroPlaybackLive || (pSelf->m_MacroPracticeActive && pSelf->m_MacroPlaying))
			pSelf->m_aMacroPlaybackWeaponOverride[Dummy] = WantedWeapon;
		else if(pSelf->m_MacroPracticeActive)
		{
			pSelf->m_MacroPracticePendingWantedWeapon = WantedWeapon;
			pSelf->m_MacroPracticeInput.m_WantedWeapon = 0;
		}
		else
			pSelf->m_aInputData[Dummy].m_WantedWeapon = WantedWeapon;
		return;
	}

	if(pBind->m_Action == EMacroPracticeDummyAction::NEXT_WEAPON ||
		pBind->m_Action == EMacroPracticeDummyAction::PREV_WEAPON)
	{
		int *pCounter = nullptr;
		if(pSelf->m_MacroPlaybackLive || (pSelf->m_MacroPracticeActive && pSelf->m_MacroPlaying))
		{
			pCounter = pBind->m_Action == EMacroPracticeDummyAction::NEXT_WEAPON ?
					   &pSelf->m_aMacroLiveNextWeaponOffset[Dummy] :
					   &pSelf->m_aMacroLivePrevWeaponOffset[Dummy];
		}
		else if(pSelf->m_MacroPracticeActive)
		{
			pCounter = pBind->m_Action == EMacroPracticeDummyAction::NEXT_WEAPON ?
					   &pSelf->m_MacroPracticeInput.m_NextWeapon :
					   &pSelf->m_MacroPracticeInput.m_PrevWeapon;
		}
		else
		{
			pCounter = pBind->m_Action == EMacroPracticeDummyAction::NEXT_WEAPON ?
					   &pSelf->m_aInputData[Dummy].m_NextWeapon :
					   &pSelf->m_aInputData[Dummy].m_PrevWeapon;
		}
		if(pCounter && ((*pCounter & 1) != (Pressed ? 1 : 0)))
		{
			++(*pCounter);
			*pCounter &= INPUT_STATE_MASK;
		}
		return;
	}

	if(pSelf->m_MacroPlaybackLive || (pSelf->m_MacroPracticeActive && pSelf->m_MacroPlaying))
	{
		if(pSelf->m_MacroPlaybackLive)
		{
			switch(pBind->m_Action)
			{
			case EMacroPracticeDummyAction::LEFT:
				pSelf->m_aMacroManualDirectionActive[Dummy] = true;
				pSelf->m_aInputDirectionLeft[Dummy] = Pressed;
				break;
			case EMacroPracticeDummyAction::RIGHT:
				pSelf->m_aMacroManualDirectionActive[Dummy] = true;
				pSelf->m_aInputDirectionRight[Dummy] = Pressed;
				break;
			case EMacroPracticeDummyAction::JUMP:
				pSelf->m_aMacroManualJumpActive[Dummy] = true;
				pSelf->m_aInputData[Dummy].m_Jump = Pressed;
				break;
			case EMacroPracticeDummyAction::HOOK:
				pSelf->m_aMacroManualHookActive[Dummy] = true;
				pSelf->m_aInputData[Dummy].m_Hook = Pressed;
				break;
			case EMacroPracticeDummyAction::FIRE:
			{
				int &Fire = pSelf->m_aInputData[Dummy].m_Fire;
				if((Fire & 1) != (Pressed ? 1 : 0))
				{
					++Fire;
					++pSelf->m_aMacroLiveFireOffset[Dummy];
				}
				Fire &= INPUT_STATE_MASK;
				break;
			}
			default: break;
			}
		}
		else
		{
			switch(pBind->m_Action)
			{
			case EMacroPracticeDummyAction::LEFT:
				pSelf->m_aMacroManualDirectionActive[Dummy] = true;
				pSelf->m_MacroPracticeDirectionLeft = Pressed;
				break;
			case EMacroPracticeDummyAction::RIGHT:
				pSelf->m_aMacroManualDirectionActive[Dummy] = true;
				pSelf->m_MacroPracticeDirectionRight = Pressed;
				break;
			case EMacroPracticeDummyAction::JUMP:
				pSelf->m_aMacroManualJumpActive[Dummy] = true;
				pSelf->m_MacroPracticeInput.m_Jump = Pressed;
				break;
			case EMacroPracticeDummyAction::HOOK:
				pSelf->m_aMacroManualHookActive[Dummy] = true;
				pSelf->m_MacroPracticeInput.m_Hook = Pressed;
				break;
			case EMacroPracticeDummyAction::FIRE:
			{
				int &Fire = pSelf->m_MacroPracticeInput.m_Fire;
				if((Fire & 1) != (Pressed ? 1 : 0))
				{
					++Fire;
					++pSelf->m_aMacroLiveFireOffset[Dummy];
				}
				Fire &= INPUT_STATE_MASK;
				break;
			}
			default: break;
			}
		}
		return;
	}
	if(!pSelf->m_MacroPracticeActive)
	{
		// The import button replaces only plain gameplay binds with these
		// aliases. Outside FP they behave exactly like the original bind.
		switch(pBind->m_Action)
		{
		case EMacroPracticeDummyAction::LEFT: pSelf->m_aInputDirectionLeft[Dummy] = Pressed; break;
		case EMacroPracticeDummyAction::RIGHT: pSelf->m_aInputDirectionRight[Dummy] = Pressed; break;
		case EMacroPracticeDummyAction::JUMP: pSelf->m_aInputData[Dummy].m_Jump = Pressed; break;
		case EMacroPracticeDummyAction::HOOK:
			pSelf->m_aInputData[Dummy].m_Hook = Pressed;
			pSelf->m_aManualHook[Dummy] = Pressed;
			break;
		case EMacroPracticeDummyAction::FIRE:
		{
			int &Fire = pSelf->m_aInputData[Dummy].m_Fire;
			if((Fire & 1) != (Pressed ? 1 : 0))
				Fire = (Fire + 1) & INPUT_STATE_MASK;
			break;
		}
		default: break;
		}
		return;
	}

	// Compatibility aliases write to the exact same isolated input buffer.
	switch(pBind->m_Action)
	{
	case EMacroPracticeDummyAction::LEFT:
		pSelf->m_MacroPracticeDirectionLeft = Pressed;
		if(Pressed)
			pSelf->m_MacroPracticePendingDirectionLeft = true;
		break;
	case EMacroPracticeDummyAction::RIGHT:
		pSelf->m_MacroPracticeDirectionRight = Pressed;
		if(Pressed)
			pSelf->m_MacroPracticePendingDirectionRight = true;
		break;
	case EMacroPracticeDummyAction::JUMP:
		pSelf->m_MacroPracticeInput.m_Jump = Pressed ? 1 : 0;
		if(Pressed)
			pSelf->m_MacroPracticePendingJump = true;
		break;
	case EMacroPracticeDummyAction::HOOK:
		pSelf->m_MacroPracticeInput.m_Hook = Pressed ? 1 : 0;
		pSelf->m_aManualHook[Dummy] = Pressed;
		if(Pressed)
			pSelf->m_MacroPracticePendingHook = true;
		break;
	case EMacroPracticeDummyAction::FIRE:
	{
		int &Fire = pSelf->m_MacroPracticeInput.m_Fire;
		if((Fire & 1) != (Pressed ? 1 : 0))
		{
			++Fire;
			Fire &= INPUT_STATE_MASK;
			++pSelf->m_MacroPracticePendingFireTransitions;
		}
		break;
	}
	case EMacroPracticeDummyAction::SHOW_HOOK_COLL:
	case EMacroPracticeDummyAction::WEAPON_HAMMER:
	case EMacroPracticeDummyAction::WEAPON_GUN:
	case EMacroPracticeDummyAction::WEAPON_SHOTGUN:
	case EMacroPracticeDummyAction::WEAPON_GRENADE:
	case EMacroPracticeDummyAction::WEAPON_LASER:
	case EMacroPracticeDummyAction::NEXT_WEAPON:
	case EMacroPracticeDummyAction::PREV_WEAPON:
		break;
	}
}

void CControls::ConMacroPracticeDummyInput(IConsole::IResult *pResult, void *pUserData)
{
	SMacroPracticeDummyBind *pBind = (SMacroPracticeDummyBind *)pUserData;
	CControls *pSelf = pBind->m_pControls;
	const bool Pressed = pResult->GetInteger(0) != 0;
	if(!pSelf->m_MacroPracticeActive || pSelf->m_MacroPlaying)
		return;

	if(Pressed && !pSelf->m_MacroPracticeDummyEnabled)
	{
		pSelf->m_MacroPracticeDummyEnabled = true;
		pSelf->m_MacroPracticeDummyInput = {};
		pSelf->m_MacroPracticeDummyInput.m_PlayerFlags = PLAYERFLAG_PLAYING;
		pSelf->m_MacroPracticeDummyInput.m_TargetX = 1;
		pSelf->m_MacroPracticeDummyInput.m_WantedWeapon = WEAPON_HAMMER + 1;
	}

	switch(pBind->m_Action)
	{
	case EMacroPracticeDummyAction::LEFT:
		pSelf->m_MacroPracticeDummyLeft = Pressed;
		break;
	case EMacroPracticeDummyAction::RIGHT:
		pSelf->m_MacroPracticeDummyRight = Pressed;
		break;
	case EMacroPracticeDummyAction::JUMP:
		pSelf->m_MacroPracticeDummyInput.m_Jump = Pressed ? 1 : 0;
		break;
	case EMacroPracticeDummyAction::HOOK:
		pSelf->m_MacroPracticeDummyInput.m_Hook = Pressed ? 1 : 0;
		break;
	case EMacroPracticeDummyAction::FIRE:
	{
		int &Fire = pSelf->m_MacroPracticeDummyInput.m_Fire;
		if((Fire & 1) != (Pressed ? 1 : 0))
			Fire = (Fire + 1) & INPUT_STATE_MASK;
		break;
	}
	default:
		break;
	}
}

struct CInputSet
{
	CControls *m_pControls;
	int *m_apVariables[NUM_DUMMIES];
	int m_Value;
};

void CControls::ConKeyInputSet(IConsole::IResult *pResult, void *pUserData)
{
	CInputSet *pSet = (CInputSet *)pUserData;
	if(!pResult->GetInteger(0))
		return;

	CControls *pSelf = pSet->m_pControls;
	if((pSelf->m_MacroPlaybackLive || (pSelf->m_MacroPracticeActive && pSelf->m_MacroPlaying)) &&
		pSet->m_apVariables[0] == &pSelf->m_aInputData[0].m_WantedWeapon)
	{
		const int MacroDummy = pSelf->m_MacroPlaybackLive ? pSelf->m_MacroPlaybackDummy : g_Config.m_ClDummy;
		pSelf->m_aMacroPlaybackWeaponOverride[MacroDummy] = pSet->m_Value;
		if(pSelf->m_MacroPlaybackLive && pSelf->m_MacroPlaybackPaused && pSelf->m_MacroDisplayedTick > 0)
			pSelf->m_MacroPlaybackSeekTargetIndex = pSelf->m_MacroDisplayedTick - 1;
		return;
	}
	if(pSelf->m_MacroPracticeActive &&
		pSet->m_apVariables[0] == &pSelf->m_aInputData[0].m_WantedWeapon)
	{
		pSelf->m_MacroPracticePendingWantedWeapon = pSet->m_Value;
		pSelf->m_MacroPracticeInput.m_WantedWeapon = 0;
		CNetObj_PlayerInput SampleInput = pSelf->m_MacroPracticeInput;
		SampleInput.m_WantedWeapon = pSet->m_Value;
		pSelf->RecordMacroInputSample(SampleInput);
		return;
	}

	*pSet->m_apVariables[g_Config.m_ClDummy] = pSet->m_Value;
}

void CControls::ConKeyInputNextPrevWeapon(IConsole::IResult *pResult, void *pUserData)
{
	CInputSet *pSet = (CInputSet *)pUserData;
	CControls *pSelf = pSet->m_pControls;
	const int Stroke = pResult->GetInteger(0);
	const int Dummy = pSelf->m_MacroPlaybackLive ? pSelf->m_MacroPlaybackDummy : g_Config.m_ClDummy;

	if(pSelf->m_MacroPlaybackLive || (pSelf->m_MacroPracticeActive && pSelf->m_MacroPlaying))
	{
		int *pMacroOffset = nullptr;
		if(pSet->m_apVariables[0] == &pSelf->m_aInputData[0].m_NextWeapon)
			pMacroOffset = &pSelf->m_aMacroLiveNextWeaponOffset[Dummy];
		else if(pSet->m_apVariables[0] == &pSelf->m_aInputData[0].m_PrevWeapon)
			pMacroOffset = &pSelf->m_aMacroLivePrevWeaponOffset[Dummy];
		int *pVariable = pSet->m_apVariables[Dummy];
		if(pMacroOffset && ((*pVariable & 1) != Stroke))
		{
			++(*pVariable);
			*pVariable &= INPUT_STATE_MASK;
			++(*pMacroOffset);
		}
		return;
	}

	if(pSelf->m_MacroPracticeActive)
	{
		int *pPracticeVariable = nullptr;
		if(pSet->m_apVariables[0] == &pSelf->m_aInputData[0].m_NextWeapon)
			pPracticeVariable = &pSelf->m_MacroPracticeInput.m_NextWeapon;
		else if(pSet->m_apVariables[0] == &pSelf->m_aInputData[0].m_PrevWeapon)
			pPracticeVariable = &pSelf->m_MacroPracticeInput.m_PrevWeapon;

		if(pPracticeVariable && ((*pPracticeVariable & 1) != Stroke))
		{
			++(*pPracticeVariable);
			*pPracticeVariable &= INPUT_STATE_MASK;
		}
		pSelf->RecordMacroInputSample(pSelf->m_MacroPracticeInput);
		return;
	}

	int *pVariable = pSet->m_apVariables[Dummy];
	if(((*pVariable) & 1) != Stroke)
		++(*pVariable);
	*pVariable &= INPUT_STATE_MASK;
	pSelf->m_aInputData[Dummy].m_WantedWeapon = 0;
}

void CControls::OnConsoleInit()
{
	// game commands
	{
		static CInputState s_State = {this, {&m_aInputDirectionLeft[0], &m_aInputDirectionLeft[1]}, false};
		s_State.m_IsDirectionLeft = true;
		Console()->Register("+left", "", CFGFLAG_CLIENT, ConKeyInputState, &s_State, "Move left");
	}
	{
		static CInputState s_State = {this, {&m_aInputDirectionRight[0], &m_aInputDirectionRight[1]}, false};
		s_State.m_IsDirectionRight = true;
		Console()->Register("+right", "", CFGFLAG_CLIENT, ConKeyInputState, &s_State, "Move right");
	}
	{
		static CInputState s_State = {this, {&m_aInputData[0].m_Jump, &m_aInputData[1].m_Jump}, false};
		s_State.m_IsJumpAction = true;
		Console()->Register("+jump", "", CFGFLAG_CLIENT, ConKeyInputState, &s_State, "Jump");
	}
	{
		static CInputState s_State = {this, {&m_aInputData[0].m_Hook, &m_aInputData[1].m_Hook}, true};
		s_State.m_IsHookAction = true;
		Console()->Register("+hook", "", CFGFLAG_CLIENT, ConKeyInputState, &s_State, "Hook");
	}
	{
		static CInputState s_State = {this, {&m_aInputData[0].m_Fire, &m_aInputData[1].m_Fire}, true};
		s_State.m_IsFireAction = true;
		Console()->Register("+fire", "", CFGFLAG_CLIENT, ConKeyInputCounter, &s_State, "Fire");
	}
	{
		static CInputState s_State = {this, {&m_aShowHookColl[0], &m_aShowHookColl[1]}, false};
		Console()->Register("+showhookcoll", "", CFGFLAG_CLIENT, ConKeyInputState, &s_State, "Show Hook Collision");
	}

	{
		static CInputSet s_Set = {this, {&m_aInputData[0].m_WantedWeapon, &m_aInputData[1].m_WantedWeapon}, 1};
		Console()->Register("+weapon1", "", CFGFLAG_CLIENT, ConKeyInputSet, &s_Set, "Switch to hammer");
	}
	{
		static CInputSet s_Set = {this, {&m_aInputData[0].m_WantedWeapon, &m_aInputData[1].m_WantedWeapon}, 2};
		Console()->Register("+weapon2", "", CFGFLAG_CLIENT, ConKeyInputSet, &s_Set, "Switch to gun");
	}
	{
		static CInputSet s_Set = {this, {&m_aInputData[0].m_WantedWeapon, &m_aInputData[1].m_WantedWeapon}, 3};
		Console()->Register("+weapon3", "", CFGFLAG_CLIENT, ConKeyInputSet, &s_Set, "Switch to shotgun");
	}
	{
		static CInputSet s_Set = {this, {&m_aInputData[0].m_WantedWeapon, &m_aInputData[1].m_WantedWeapon}, 4};
		Console()->Register("+weapon4", "", CFGFLAG_CLIENT, ConKeyInputSet, &s_Set, "Switch to grenade");
	}
	{
		static CInputSet s_Set = {this, {&m_aInputData[0].m_WantedWeapon, &m_aInputData[1].m_WantedWeapon}, 5};
		Console()->Register("+weapon5", "", CFGFLAG_CLIENT, ConKeyInputSet, &s_Set, "Switch to laser");
	}

	{
		static CInputSet s_Set = {this, {&m_aInputData[0].m_NextWeapon, &m_aInputData[1].m_NextWeapon}, 0};
		Console()->Register("+nextweapon", "", CFGFLAG_CLIENT, ConKeyInputNextPrevWeapon, &s_Set, "Switch to next weapon");
	}
	{
		static CInputSet s_Set = {this, {&m_aInputData[0].m_PrevWeapon, &m_aInputData[1].m_PrevWeapon}, 0};
		Console()->Register("+prevweapon", "", CFGFLAG_CLIENT, ConKeyInputNextPrevWeapon, &s_Set, "Switch to previous weapon");
	}

	Console()->Register("+auto_hook", "", CFGFLAG_CLIENT, ConAutoHookEnable, this, "Hold to automatically hook the nearest eligible tee");
	Console()->Register("-auto_hook", "", CFGFLAG_CLIENT, ConAutoHookDisable, this, "Release automatic hook");
	Console()->Register("+auto_hammer", "", CFGFLAG_CLIENT, ConAutoHammerEnable, this, "Hold to automatically select hammer and hit the selected target");
	Console()->Register("-auto_hammer", "", CFGFLAG_CLIENT, ConAutoHammerDisable, this, "Release automatic hammer");
	Console()->Register("+auto_unfreeze", "", CFGFLAG_CLIENT, ConAutoUnfreezeEnable, this, "Hold to automatically prepare and fire a verified laser self-unfreeze");
	Console()->Register("-auto_unfreeze", "", CFGFLAG_CLIENT, ConAutoUnfreezeDisable, this, "Release automatic laser self-unfreeze");
	Console()->Register("toggle_auto_hook", "", CFGFLAG_CLIENT, ConToggleAutoHook, this, "Toggle automatic smooth hook");
	Console()->Register("toggle_auto_hammer", "", CFGFLAG_CLIENT, ConToggleAutoHammer, this, "Toggle automatic hammer");
	Console()->Register("toggle_auto_unfreeze", "", CFGFLAG_CLIENT, ConToggleAutoUnfreeze, this, "Toggle automatic laser self-unfreeze");
	Console()->Register("+auto_triplefly", "", CFGFLAG_CLIENT, ConAutoTripleflyEnable, this, "Hold to assist Triplefly with dummy copy and timed third-tee hook");
	Console()->Register("-auto_triplefly", "", CFGFLAG_CLIENT, ConAutoTripleflyDisable, this, "Release to stop Triplefly assist");
	Console()->Register("+fly", "", CFGFLAG_CLIENT, ConAutoTripleflyEnable, this, "Hold to run the macro fly helper");
	Console()->Register("-fly", "", CFGFLAG_CLIENT, ConAutoTripleflyDisable, this, "Release the macro fly helper");
	Console()->Register("+macro_fly", "", CFGFLAG_CLIENT, ConAutoTripleflyEnable, this, "Hold to run the macro fly helper");
	Console()->Register("-macro_fly", "", CFGFLAG_CLIENT, ConAutoTripleflyDisable, this, "Release the macro fly helper");
	Console()->Register("toggle_auto_triplefly", "", CFGFLAG_CLIENT, ConAutoTriplefly, this, "Toggle Triplefly assist on or off");

	Console()->Register("+macro_practice_fly", "", CFGFLAG_CLIENT, ConMacroPracticeFlyInput, this, "Hold to make the practice dummy face and hammer the active tee");
	Console()->Register("macro_practice", "", CFGFLAG_CLIENT, ConMacroPractice, this, "Toggle isolated FP practice");
	Console()->Register("macro_pause", "", CFGFLAG_CLIENT, ConMacroPause, this, "Pause or resume live macro playback");
	Console()->Register("macro_record", "", CFGFLAG_CLIENT, ConMacroRecord, this, "Start recording a player input macro");
	Console()->Register("macro_stop", "", CFGFLAG_CLIENT, ConMacroStop, this, "Stop recording or playback of a player input macro");
	Console()->Register("macro_save", "s[name]", CFGFLAG_CLIENT, ConMacroSave, this, "Save the recorded player input macro");
	Console()->Register("macro_play", "s[name]", CFGFLAG_CLIENT, ConMacroPlay, this, "Play a saved player input macro");
	Console()->Register("macro_play_first", "", CFGFLAG_CLIENT, ConMacroPlayFirst, this, "Play the first saved player input macro");
	Console()->Register("macro_delete", "s[name]", CFGFLAG_CLIENT, ConMacroDelete, this, "Delete a saved player input macro");
	Console()->Register("+macro_rewind", "", CFGFLAG_CLIENT, ConMacroRewind, this, "Hold to rewind a macro; repeat speed increases while held");
	Console()->Register("+macro_seek", "", CFGFLAG_CLIENT, ConMacroSeek, this, "Jump forward by the configured number of macro ticks");
	Console()->Register("macro_rewind_step", "", CFGFLAG_CLIENT, ConMacroRewindStep, this, "Rewind once by the configured number of macro ticks");
	Console()->Register("macro_forward_step", "", CFGFLAG_CLIENT, ConMacroForwardStep, this, "Advance once by the configured number of macro ticks");
	Console()->Register("macro_record_rewind", "", CFGFLAG_CLIENT, ConMacroRecordRewind, this, "Rewind only the active macro recording by the configured number of ticks");
	Console()->Register("macro_import_binds", "", CFGFLAG_CLIENT, [](IConsole::IResult *pResult, void *pUserData) {
		(void)pResult;
		((CControls *)pUserData)->ImportMacroBinds(); }, this, "Import current game input binds into macro practice");
	Console()->Register("macro_goto", "i[tick]", CFGFLAG_CLIENT, ConMacroGoto, this, "Jump to an exact macro tick");
	Console()->Register("macro_stop_at_tick", "", CFGFLAG_CLIENT, ConMacroStopAtTick, this, "Stop macro at the configured tick");
	Console()->Register("macro_goto_configured", "", CFGFLAG_CLIENT, ConMacroGotoConfigured, this, "Jump to the configured macro tick");
	Console()->Register("fentbot_plan", "", CFGFLAG_CLIENT, [](IConsole::IResult *pResult, void *pUserData) {
		(void)pResult;
		static_cast<CControls *>(pUserData)->PlanFentBotRoute();
	}, this, "Plan a FentBot route without moving the tee");
	Console()->Register("fentbot_start", "", CFGFLAG_CLIENT, [](IConsole::IResult *pResult, void *pUserData) {
		(void)pResult;
		static_cast<CControls *>(pUserData)->StartFentBot();
	}, this, "Start the currently certified FentBot route");
	Console()->Register("fentbot_cancel", "", CFGFLAG_CLIENT, [](IConsole::IResult *pResult, void *pUserData) {
		(void)pResult;
		static_cast<CControls *>(pUserData)->StopFentBot();
	}, this, "Immediately cancel FentBot and release its controls");
	Console()->Register("fentbot_stop", "", CFGFLAG_CLIENT, [](IConsole::IResult *pResult, void *pUserData) {
		(void)pResult;
		static_cast<CControls *>(pUserData)->StopFentBot();
	}, this, "Immediately stop FentBot");
	Console()->Register("chatgpt", "r[instruction]", CFGFLAG_CLIENT, ConFentBotChatGpt, this,
		"Send a local route hint to FentBot: avoid/prefer/allow tile x y, or clear");

	static const SMacroPracticeDummyBind s_PlayerLeft{this, EMacroPracticeDummyAction::LEFT};
	static const SMacroPracticeDummyBind s_PlayerRight{this, EMacroPracticeDummyAction::RIGHT};
	static const SMacroPracticeDummyBind s_PlayerJump{this, EMacroPracticeDummyAction::JUMP};
	static const SMacroPracticeDummyBind s_PlayerHook{this, EMacroPracticeDummyAction::HOOK};
	static const SMacroPracticeDummyBind s_PlayerFire{this, EMacroPracticeDummyAction::FIRE};
	static const SMacroPracticeDummyBind s_MacroShowHookColl{this, EMacroPracticeDummyAction::SHOW_HOOK_COLL};
	Console()->Register("+macro_showhookcoll", "", CFGFLAG_CLIENT, ConMacroPracticeInput, (void *)&s_MacroShowHookColl, "Show hook collision in the FP practice tee");
	Console()->Register("+macro_left", "", CFGFLAG_CLIENT, ConMacroPracticeInput, (void *)&s_PlayerLeft, "Move the FP practice tee left");
	Console()->Register("+macro_right", "", CFGFLAG_CLIENT, ConMacroPracticeInput, (void *)&s_PlayerRight, "Move the FP practice tee right");
	Console()->Register("+macro_jump", "", CFGFLAG_CLIENT, ConMacroPracticeInput, (void *)&s_PlayerJump, "Jump with the FP practice tee");
	Console()->Register("+macro_hook", "", CFGFLAG_CLIENT, ConMacroPracticeInput, (void *)&s_PlayerHook, "Hook with the FP practice tee");
	Console()->Register("+macro_fire", "", CFGFLAG_CLIENT, ConMacroPracticeInput, (void *)&s_PlayerFire, "Fire with the FP practice tee");
	static const SMacroPracticeDummyBind s_MacroWeapon1{this, EMacroPracticeDummyAction::WEAPON_HAMMER};
	static const SMacroPracticeDummyBind s_MacroWeapon2{this, EMacroPracticeDummyAction::WEAPON_GUN};
	static const SMacroPracticeDummyBind s_MacroWeapon3{this, EMacroPracticeDummyAction::WEAPON_SHOTGUN};
	static const SMacroPracticeDummyBind s_MacroWeapon4{this, EMacroPracticeDummyAction::WEAPON_GRENADE};
	static const SMacroPracticeDummyBind s_MacroWeapon5{this, EMacroPracticeDummyAction::WEAPON_LASER};
	static const SMacroPracticeDummyBind s_MacroNextWeapon{this, EMacroPracticeDummyAction::NEXT_WEAPON};
	static const SMacroPracticeDummyBind s_MacroPrevWeapon{this, EMacroPracticeDummyAction::PREV_WEAPON};
	Console()->Register("+macro_weapon1", "", CFGFLAG_CLIENT, ConMacroPracticeInput, (void *)&s_MacroWeapon1, "Select hammer in macro practice");
	Console()->Register("+macro_weapon2", "", CFGFLAG_CLIENT, ConMacroPracticeInput, (void *)&s_MacroWeapon2, "Select gun in macro practice");
	Console()->Register("+macro_weapon3", "", CFGFLAG_CLIENT, ConMacroPracticeInput, (void *)&s_MacroWeapon3, "Select shotgun in macro practice");
	Console()->Register("+macro_weapon4", "", CFGFLAG_CLIENT, ConMacroPracticeInput, (void *)&s_MacroWeapon4, "Select grenade in macro practice");
	Console()->Register("+macro_weapon5", "", CFGFLAG_CLIENT, ConMacroPracticeInput, (void *)&s_MacroWeapon5, "Select laser in macro practice");
	Console()->Register("+macro_nextweapon", "", CFGFLAG_CLIENT, ConMacroPracticeInput, (void *)&s_MacroNextWeapon, "Switch to next weapon in macro practice");
	Console()->Register("+macro_prevweapon", "", CFGFLAG_CLIENT, ConMacroPracticeInput, (void *)&s_MacroPrevWeapon, "Switch to previous weapon in macro practice");

	static const SMacroPracticeDummyBind s_DummyLeft{this, EMacroPracticeDummyAction::LEFT};
	static const SMacroPracticeDummyBind s_DummyRight{this, EMacroPracticeDummyAction::RIGHT};
	static const SMacroPracticeDummyBind s_DummyJump{this, EMacroPracticeDummyAction::JUMP};
	static const SMacroPracticeDummyBind s_DummyHook{this, EMacroPracticeDummyAction::HOOK};
	static const SMacroPracticeDummyBind s_DummyFire{this, EMacroPracticeDummyAction::FIRE};
	Console()->Register("+macro_dummy_left", "", CFGFLAG_CLIENT, ConMacroPracticeDummyInput, (void *)&s_DummyLeft, "Move the practice dummy left");
	Console()->Register("+macro_dummy_right", "", CFGFLAG_CLIENT, ConMacroPracticeDummyInput, (void *)&s_DummyRight, "Move the practice dummy right");
	Console()->Register("+macro_dummy_jump", "", CFGFLAG_CLIENT, ConMacroPracticeDummyInput, (void *)&s_DummyJump, "Make the practice dummy jump");
	Console()->Register("+macro_dummy_hook", "", CFGFLAG_CLIENT, ConMacroPracticeDummyInput, (void *)&s_DummyHook, "Make the practice dummy hook");
	Console()->Register("+macro_dummy_fire", "", CFGFLAG_CLIENT, ConMacroPracticeDummyInput, (void *)&s_DummyFire, "Make the practice dummy fire");
}

void CControls::ConFentBotChatGpt(IConsole::IResult *pResult, void *pUserData)
{
	CControls *pSelf = static_cast<CControls *>(pUserData);
	const char *pText = pResult->GetString(0);
	if(!pText || !pText[0])
	{
		pSelf->GameClient()->Echo("FentBot: /chatgpt avoid x y | prefer x y | allow x y | clear (x/y — координаты тайлов).");
		return;
	}
	CCollision *pCollision = pSelf->GameClient()->Collision();
	const char *pMap = pSelf->GameClient()->Map() ? pSelf->GameClient()->Map()->BaseName() : nullptr;
	if(!pCollision || !pMap)
	{
		pSelf->GameClient()->Echo("FentBot: открой карту перед добавлением правил.");
		return;
	}
	pSelf->LoadFentBotHints(pMap, pCollision->GetWidth(), pCollision->GetHeight());
	char aAction[16]{};
	char aQualifier[16]{};
	int X = 0;
	int Y = 0;
	int Parsed = std::sscanf(pText, "%15s %d %d", aAction, &X, &Y);
	if(Parsed != 3)
	{
		const int QualifiedParsed = std::sscanf(pText, "%15s %15s %d %d", aAction, aQualifier, &X, &Y);
		if(QualifiedParsed == 4 && str_comp_nocase(aQualifier, "tile") == 0)
			Parsed = 3;
	}
	if(str_comp_nocase(aAction, "clear") == 0)
	{
		std::fill(pSelf->m_vFentBotHintTiles.begin(), pSelf->m_vFentBotHintTiles.end(), 0);
		pSelf->SaveFentBotHints();
		pSelf->GameClient()->Echo("FentBot: правила этой карты очищены.");
		return;
	}
	if(Parsed != 3 || (str_comp_nocase(aAction, "avoid") != 0 &&
		str_comp_nocase(aAction, "prefer") != 0 && str_comp_nocase(aAction, "allow") != 0))
	{
		pSelf->GameClient()->Echo("FentBot: формат /chatgpt avoid|prefer|allow x y или /chatgpt clear.");
		return;
	}
	if(X < 0 || Y < 0 || X >= pCollision->GetWidth() || Y >= pCollision->GetHeight())
	{
		pSelf->GameClient()->Echo("FentBot: координаты тайла вне карты.");
		return;
	}
	const int TileIndex = pCollision->GetPureMapIndex(vec2(X * 32.0f + 16.0f, Y * 32.0f + 16.0f));
	if(TileIndex < 0 || TileIndex >= (int)pSelf->m_vFentBotHintTiles.size())
	{
		pSelf->GameClient()->Echo("FentBot: не удалось определить тайл.");
		return;
	}
	const unsigned char Rule = str_comp_nocase(aAction, "avoid") == 0 ? 2 :
		(str_comp_nocase(aAction, "prefer") == 0 ? 1 : 3);
	pSelf->m_vFentBotHintTiles[TileIndex] = Rule;
	if(!pSelf->SaveFentBotHints())
	{
		pSelf->GameClient()->Echo("FentBot: правило применено на эту сессию, но сохранить файл не удалось.");
		return;
	}
	char aMessage[160];
	str_format(aMessage, sizeof(aMessage), "FentBot: правило %s сохранено для тайла %d,%d этой карты.", aAction, X, Y);
	pSelf->GameClient()->Echo(aMessage);
}

void CControls::ConTpToCursor(IConsole::IResult *pResult, void *pUserData)
{
	CControls *pSelf = (CControls *)pUserData;
	if(pSelf->m_MacroPracticeActive)
	{
		pSelf->TeleportMacroPracticeCharacter(pSelf->m_MacroPracticeLocalId, pSelf->CursorWorldPos());
		return;
	}
	if(pSelf->Client()->State() != IClient::STATE_ONLINE)
		return;

	pSelf->SendPracticeTeleportToCursor(g_Config.m_ClDummy ? IClient::CONN_DUMMY : IClient::CONN_MAIN);
}

void CControls::ConTpDummyToCursor(IConsole::IResult *pResult, void *pUserData)
{
	CControls *pSelf = (CControls *)pUserData;
	if(pSelf->m_MacroPracticeActive)
	{
		pSelf->TeleportMacroPracticeCharacter(pSelf->GameClient()->m_aLocalIds[!g_Config.m_ClDummy], pSelf->CursorWorldPos());
		return;
	}
	if(pSelf->Client()->State() != IClient::STATE_ONLINE)
		return;

	if(!pSelf->Client()->DummyConnected())
	{
		pSelf->GameClient()->Echo(Localize("Dummy is not connected"));
		return;
	}

	// Send on the inactive connection; the server only teleports the sender.
	pSelf->SendPracticeTeleportToCursor(g_Config.m_ClDummy ? IClient::CONN_MAIN : IClient::CONN_DUMMY);
}

vec2 CControls::CursorWorldPos() const
{
	const vec2 Center = GameClient()->m_Camera.m_Center;
	const vec2 TargetPos = m_aTargetPos[g_Config.m_ClDummy];
	return Center + (TargetPos - Center) * GameClient()->m_Camera.m_Zoom;
}

void CControls::TeleportMacroPracticeCharacter(int ClientId, vec2 Pos)
{
	if(!m_MacroPracticeActive || ClientId < 0 || ClientId >= MAX_CLIENTS)
		return;

	CCharacter *pCharacter = m_MacroPracticeWorld.GetCharacterById(ClientId);
	if(!pCharacter)
	{
		GameClient()->Echo("Тренировочный тии для телепорта не найден.");
		return;
	}

	CCharacterCore Core = pCharacter->GetCore();
	Core.m_Pos = Pos;
	Core.m_Vel = vec2(0.0f, 0.0f);
	pCharacter->SetCore(Core);
	pCharacter->ReleaseHook();
	pCharacter->m_Pos = Pos;
	pCharacter->m_PrevPos = Pos;
	pCharacter->m_PrevPrevPos = Pos;
	UpdateMacroPracticeGhost(pCharacter);
}

void CControls::RebaseMacroPlaybackCounters(int Dummy, int PreviousFrameIndex)
{
	if(Dummy < 0 || Dummy >= NUM_DUMMIES)
		return;

	CNetObj_PlayerInput PreviousRecordedInput{};
	const int RecordedConnection = Dummy ^
				       (m_MacroPlaybackManualDummyOverride ? m_MacroPlaybackDummySwapOffset : 0);
	for(int Index = std::min(PreviousFrameIndex, (int)m_vMacroFrames.size() - 1); Index >= 0; --Index)
	{
		const SMacroFrame &Frame = m_vMacroFrames[Index];
		const int PrimaryConnection = MacroConnectionFromStoredClientId(Frame.m_ClientId);
		const int SecondaryConnection = MacroConnectionFromStoredClientId(Frame.m_SecondaryClientId);
		if(PrimaryConnection == RecordedConnection)
		{
			PreviousRecordedInput = Frame.m_Input;
			break;
		}
		if(Frame.m_SecondaryHasState && SecondaryConnection == RecordedConnection)
		{
			PreviousRecordedInput = Frame.m_SecondaryInput;
			break;
		}
	}

	// DDNet fire/weapon fields are transition counters, not booleans. Map
	// the recorded timeline onto the live connection's last sent counters so
	// replaying the same file again cannot reuse stale counter values.
	int LastFire = m_aLastData[Dummy].m_Fire;
	if(LastFire & 1)
		++LastFire;
	LastFire &= INPUT_STATE_MASK;
	m_aMacroLiveFireOffset[Dummy] =
		(LastFire - PreviousRecordedInput.m_Fire) & INPUT_STATE_MASK;
	m_aMacroLiveNextWeaponOffset[Dummy] =
		(m_aLastData[Dummy].m_NextWeapon - PreviousRecordedInput.m_NextWeapon) & INPUT_STATE_MASK;
	m_aMacroLivePrevWeaponOffset[Dummy] =
		(m_aLastData[Dummy].m_PrevWeapon - PreviousRecordedInput.m_PrevWeapon) & INPUT_STATE_MASK;
}

int CControls::MacroConnectionFromStoredClientId(int StoredClientId) const
{
	// New files store role ids: -2 is main and -3 is dummy. Older files store
	// the server-assigned client id; keep reading those when it still matches.
	if(StoredClientId == -2)
		return 0;
	if(StoredClientId == -3)
		return 1;
	if(StoredClientId < 0 || !GameClient())
		return -1;

	for(int Connection = 0; Connection < NUM_DUMMIES; ++Connection)
	{
		if(GameClient()->m_aLocalIds[Connection] == StoredClientId)
			return Connection;
	}
	return -1;
}

void CControls::SendMacroFrame(int Index, EMacroFrameMode Mode)
{
	(void)Mode;
	if(!m_MacroPlaybackLive || Index < 0 || Index >= (int)m_vMacroFrames.size())
		return;

	const SMacroFrame &Frame = m_vMacroFrames[Index];
	m_MacroPlaybackElapsedTicks = MacroFrameTick(Index);

	// A recording can switch between the main tee and dummy. Select the
	// matching normal DDNet connection, then let SnapInput send only actions.
	{
		int RequestedDummy = MacroConnectionFromStoredClientId(Frame.m_ClientId);
		if(m_MacroPlaybackManualDummyOverride && RequestedDummy >= 0)
			RequestedDummy ^= m_MacroPlaybackDummySwapOffset;
		if(RequestedDummy >= 0 && GameClient()->m_aLocalIds[RequestedDummy] < 0)
			RequestedDummy = m_MacroPlaybackDummy;
		if(RequestedDummy >= 0 && RequestedDummy != m_MacroPlaybackDummy)
		{
			m_MacroPlaybackDummy = RequestedDummy;
			m_aMacroPlaybackConnectionUsed[RequestedDummy] = true;
			g_Config.m_ClDummy = RequestedDummy;
			// When the macro itself changes tees, keep that final selection
			// after playback instead of restoring an old camera/tee connection.
			m_MacroPlaybackOriginalDummy = RequestedDummy;
			RebaseMacroPlaybackCounters(RequestedDummy, Index - 1);
			RebaseMacroPlaybackCounters(1 - RequestedDummy, Index - 1);
			m_MacroPlaybackLastTick = Client()->PredGameTick(m_MacroPlaybackDummy);
			m_MacroPlaybackLastInputSendTick = m_MacroPlaybackLastTick;
			m_MacroPlaybackSendAccumulator = 0;
		}
	}

	// Keep the visible cursor/camera and outgoing target on the recorded aim.
	m_aMousePos[m_MacroPlaybackDummy] = vec2(Frame.m_Input.m_TargetX, Frame.m_Input.m_TargetY);
	m_aShowHookColl[m_MacroPlaybackDummy] = Frame.m_ShowHookColl;
	m_aMacroPlaybackConnectionUsed[m_MacroPlaybackDummy] = true;

	// Do not restore saved coordinates, velocity, freeze, ammo or weapon state.
	// SnapInput forwards only this frame's ordinary controls to the server.
	m_MacroCurrentFrame = Frame;
	m_MacroHasCurrentFrame = true;
	ApplyMacroInputSampleAtTick(Index, m_MacroPlaybackElapsedTicks);
}
void CControls::SendPracticeTeleport(vec2 Pos, int Conn)
{
	CNetMsg_Cl_PracticeTeleport Msg;
	Msg.m_X = round_to_int(Pos.x);
	Msg.m_Y = round_to_int(Pos.y);
	Client()->SendPackMsg(Conn, &Msg, MSGFLAG_VITAL);
}

void CControls::SendPracticeTeleportToCursor(int Conn)
{
	SendPracticeTeleport(CursorWorldPos(), Conn);
}

namespace
{
	constexpr uint32_t MACRO_FILE_MAGIC = 0x444D4143;
	constexpr uint32_t MACRO_ROUTE_FILE_MAGIC = 0x5254454D;
	constexpr uint32_t MACRO_ROUTE_FILE_VERSION = 1;
	constexpr uint32_t MACRO_MAX_ROUTE_BRANCHES = 64;
	// Version 12 stores the other local tee's input so rewind/playback can restore its hook state.
	// Versions 11, 10 and 9 remain readable through their legacy layouts.
	constexpr uint32_t MACRO_FILE_VERSION = 18;
	constexpr uint32_t MACRO_MAX_FILE_FRAMES = 18000;
	constexpr uint32_t MACRO_MAX_FILE_INPUT_SAMPLES = 500000;
	constexpr uint32_t MACRO_MAX_FILE_EVENTS = 50000;
	constexpr uint32_t MACRO_MAX_RECORDING_FRAMES = 5000;

}

void CControls::RecordMacroDiagnostic(int Code, int Detail)
{
	SMacroDiagnostic Diagnostic;
	Diagnostic.m_Tick = (uint32_t)std::min<uint64_t>(
		m_MacroRecordingElapsedTicks, std::numeric_limits<uint32_t>::max());
	Diagnostic.m_Code = Code;
	Diagnostic.m_Detail = Detail;
	constexpr size_t MAX_MACRO_DIAGNOSTICS = 128;
	if(m_vMacroDiagnostics.size() >= MAX_MACRO_DIAGNOSTICS)
		m_vMacroDiagnostics.erase(m_vMacroDiagnostics.begin());
	m_vMacroDiagnostics.push_back(Diagnostic);
}

void CControls::RecordMacroInputSample(const CNetObj_PlayerInput &Input)
{
	if(!m_MacroRecording || m_MacroRecordingPaused || !m_MacroPracticeActive ||
		m_MacroRecordingStartTime <= 0 || GameClient()->m_Chat.IsActive() || GameClient()->m_Menus.IsActive())
		return;

	int Connection = std::clamp(g_Config.m_ClDummy, 0, NUM_DUMMIES - 1);
	for(int Candidate = 0; Candidate < NUM_DUMMIES; ++Candidate)
	{
		if(GameClient()->m_aLocalIds[Candidate] == m_MacroPracticeLocalId)
		{
			Connection = Candidate;
			break;
		}
	}
	auto &vSamples = m_avMacroInputSamples[Connection];
	if(vSamples.size() >= MACRO_MAX_FILE_INPUT_SAMPLES)
	{
		RecordMacroDiagnostic(1, (int)std::min<size_t>(vSamples.size(), (size_t)std::numeric_limits<int>::max()));
		return;
	}

	SMacroInputSample Sample{};
	// Transitions are timestamped at the current completed simulation tick.
	Sample.m_Tick = MacroRecordingTick(m_MacroRecordingElapsedTicks);
	Sample.m_Input = Input;
	Sample.m_Input.m_PlayerFlags = PLAYERFLAG_PLAYING;
	Sample.m_Input.m_Direction = m_MacroPracticeDirectionLeft == m_MacroPracticeDirectionRight ? 0 :
												     (m_MacroPracticeDirectionLeft ? -1 : 1);

	// A verified auto-unfreeze shot has its own planned laser direction.
	// Preserve that direction in the timestamped input stream as well as the
	// physics frame, so live macro playback repeats the same bank shot.
	const bool PreserveLaserAim = m_aLaserUnfreezeOwned[Connection] &&
				      m_aLaserUnfreezePreviewReady[Connection];
	if(!PreserveLaserAim)
	{
		vec2 Aim = m_aMousePos[Connection];
		if(m_aMousePosOnAction[Connection] != vec2(0.0f, 0.0f))
			Aim = m_aMousePosOnAction[Connection];
		Sample.m_Input.m_TargetX = (int)Aim.x;
		Sample.m_Input.m_TargetY = (int)Aim.y;
		if(Sample.m_Input.m_TargetX == 0 && Sample.m_Input.m_TargetY == 0)
			Sample.m_Input.m_TargetX = 1;
	}
	Sample.m_ShowHookColl = m_aShowHookColl[Connection];

	if(!vSamples.empty())
	{
		const CNetObj_PlayerInput &A = vSamples.back().m_Input;
		const CNetObj_PlayerInput &B = Sample.m_Input;
		const bool SameInput = A.m_Direction == B.m_Direction &&
				       A.m_Jump == B.m_Jump && A.m_Fire == B.m_Fire && A.m_Hook == B.m_Hook &&
				       A.m_WantedWeapon == B.m_WantedWeapon && A.m_NextWeapon == B.m_NextWeapon &&
				       A.m_PrevWeapon == B.m_PrevWeapon && A.m_TargetX == B.m_TargetX &&
				       A.m_TargetY == B.m_TargetY && A.m_PlayerFlags == B.m_PlayerFlags;
		if(vSamples.back().m_ShowHookColl == Sample.m_ShowHookColl && SameInput)
			return;
	}
	vSamples.push_back(Sample);
}

void CControls::RecordMacroEvent(int Type, int Value, int DurationMs)
{
	if(!m_MacroRecording || m_MacroRecordingPaused || !m_MacroPracticeActive ||
		m_MacroRecordingStartTime <= 0 || (Type != 0 && Type != 1))
		return;
	if(m_vMacroEvents.size() >= MACRO_MAX_FILE_EVENTS)
	{
		RecordMacroDiagnostic(2, (int)std::min<size_t>(m_vMacroEvents.size(), (size_t)std::numeric_limits<int>::max()));
		return;
	}

	int Connection = std::clamp(g_Config.m_ClDummy, 0, NUM_DUMMIES - 1);
	for(int Candidate = 0; Candidate < NUM_DUMMIES; ++Candidate)
	{
		if(GameClient()->m_aLocalIds[Candidate] == m_MacroPracticeLocalId)
		{
			Connection = Candidate;
			break;
		}
	}

	SMacroEventSample Event{};
	// Emotes and eye events share the exact same simulation-tick clock as inputs.
	Event.m_Tick = MacroRecordingTick(m_MacroRecordingElapsedTicks);
	Event.m_Connection = Connection;
	Event.m_Type = Type;
	Event.m_Value = Value;
	const uint64_t DurationTicks = ((uint64_t)std::max(0, DurationMs) * (uint64_t)std::clamp(m_MacroRecordingRate, 1, (int)SERVER_TICK_SPEED) + 999u) / 1000u;
	Event.m_DurationTicks = (int)std::min<uint64_t>(DurationTicks, std::numeric_limits<int>::max());
	m_vMacroEvents.push_back(Event);
}

uint32_t CControls::MacroFrameTick(int Index) const
{
	if(Index >= 0 && (size_t)Index < m_vMacroFrameTicks.size())
		return m_vMacroFrameTicks[Index];
	return Index > 0 ? (uint32_t)Index : 0;
}

uint32_t CControls::MacroRecordingTick(uint64_t ElapsedTicks) const
{
	const uint64_t AbsoluteTick = (uint64_t)m_MacroRecordingTimeBaseTick + ElapsedTicks;
	return (uint32_t)std::min<uint64_t>(AbsoluteTick, std::numeric_limits<uint32_t>::max());
}

void CControls::SeekMacroEventsToTick(uint32_t Tick)
{
	m_MacroPlaybackElapsedTicks = Tick;
	m_MacroPracticeAccumulator = 0;
	const auto It = std::lower_bound(m_vMacroEvents.begin(), m_vMacroEvents.end(), Tick,
		[](const SMacroEventSample &Event, uint32_t CurrentTick) { return Event.m_Tick < CurrentTick; });
	m_MacroPlaybackEventIndex = (std::size_t)(It - m_vMacroEvents.begin());
}

void CControls::AdvanceMacroEvents(bool LivePlayback)
{
	if(!m_MacroPlaying ||
		(LivePlayback && (!m_MacroPlaybackLive || m_MacroPlaybackPaused || m_MacroPlaybackStartPending)))
		return;

	while(m_MacroPlaybackEventIndex < m_vMacroEvents.size() &&
		m_vMacroEvents[m_MacroPlaybackEventIndex].m_Tick <= m_MacroPlaybackElapsedTicks)
	{
		const SMacroEventSample &Event = m_vMacroEvents[m_MacroPlaybackEventIndex++];
		int Connection = std::clamp(Event.m_Connection, 0, NUM_DUMMIES - 1);
		if(m_MacroPlaybackManualDummyOverride)
			Connection ^= m_MacroPlaybackDummySwapOffset;

		if(LivePlayback)
		{
			if(GameClient()->m_aLocalIds[Connection] < 0)
				Connection = m_MacroPlaybackDummy;
			if(Event.m_Type == 0 && Event.m_Value >= 0 && Event.m_Value < NUM_EMOTICONS)
			{
				CNetMsg_Cl_Emoticon Msg;
				Msg.m_Emoticon = Event.m_Value;
				Client()->SendPackMsg(Connection, &Msg, MSGFLAG_VITAL);
			}
			else if(Event.m_Type == 1)
			{
				const char *pEmoteName = nullptr;
				switch(Event.m_Value)
				{
				case EMOTE_NORMAL: pEmoteName = "normal"; break;
				case EMOTE_PAIN: pEmoteName = "pain"; break;
				case EMOTE_HAPPY: pEmoteName = "happy"; break;
				case EMOTE_SURPRISE: pEmoteName = "surprise"; break;
				case EMOTE_ANGRY: pEmoteName = "angry"; break;
				case EMOTE_BLINK: pEmoteName = "blink"; break;
				default: break;
				}
				if(pEmoteName)
				{
					const int PreviousDummy = g_Config.m_ClDummy;
					g_Config.m_ClDummy = Connection;
					char aCommand[64];
					str_format(aCommand, sizeof(aCommand), "/emote %s %d", pEmoteName,
						std::max(1, (Event.m_DurationTicks + std::max(1, m_MacroPlaybackRate) - 1) / std::max(1, m_MacroPlaybackRate)));
					GameClient()->m_Chat.SendChat(0, aCommand);
					g_Config.m_ClDummy = PreviousDummy;
				}
			}
		}
		else if(GameClient()->m_aLocalIds[Connection] == m_MacroPracticeLocalId)
		{
			if(Event.m_Type == 0 && Event.m_Value >= 0 && Event.m_Value < NUM_EMOTICONS)
			{
				m_MacroPracticeEmoticon = Event.m_Value;
				m_MacroPracticeEmoticonStartTick = m_MacroPracticeTick;
			}
			else if(Event.m_Type == 1 && Event.m_Value >= EMOTE_NORMAL && Event.m_Value <= EMOTE_BLINK)
			{
				m_MacroPracticeEyeEmote = Event.m_Value;
				// Event duration is converted to source physics ticks at the fixed 50 Hz rate.
				const int EventDurationTicks = std::max(1, Event.m_DurationTicks);
				m_MacroPracticeEyeEmoteEndTick = m_MacroPracticeTick + EventDurationTicks;
			}
		}
	}
}

void CControls::RestoreMacroMouseAimAtFrame(int Index)
{
	if(Index < 0 || Index >= (int)m_vMacroFrames.size())
		return;

	const SMacroFrame &Frame = m_vMacroFrames[Index];
	const uint32_t FrameTick = (size_t)Index < m_vMacroFrameTicks.size() ?
					     m_vMacroFrameTicks[Index] :
					     (uint32_t)Index;

	int ActiveConnection = -1;
	for(int Connection = 0; Connection < NUM_DUMMIES; ++Connection)
	{
		if(GameClient()->m_aLocalIds[Connection] == m_MacroPracticeLocalId)
		{
			ActiveConnection = Connection;
			break;
		}
	}

	auto RestoreAim = [&](int Connection, CNetObj_PlayerInput Input) {
		if(Connection < 0 || Connection >= NUM_DUMMIES)
			return;

		const auto &vSamples = m_avMacroInputSamples[Connection];
		if(!vSamples.empty())
		{
			auto It = std::upper_bound(vSamples.begin(), vSamples.end(), FrameTick,
				[](uint32_t Time, const SMacroInputSample &Sample) { return Time < Sample.m_Tick; });
			if(It != vSamples.begin())
			{
				--It;
				Input.m_TargetX = It->m_Input.m_TargetX;
				Input.m_TargetY = It->m_Input.m_TargetY;
			}
		}

		if(Input.m_TargetX == 0 && Input.m_TargetY == 0)
			Input.m_TargetX = 1;
		m_aMousePos[Connection] = vec2((float)Input.m_TargetX, (float)Input.m_TargetY);
		m_aMousePosOnAction[Connection] = vec2(0.0f, 0.0f);

		if(Connection == ActiveConnection)
		{
			m_MacroPracticeInput.m_TargetX = Input.m_TargetX;
			m_MacroPracticeInput.m_TargetY = Input.m_TargetY;
		}
		else
		{
			m_MacroPracticeDummyInput.m_TargetX = Input.m_TargetX;
			m_MacroPracticeDummyInput.m_TargetY = Input.m_TargetY;
		}
	};

	const int PrimaryConnection = MacroConnectionFromStoredClientId(Frame.m_ClientId);
	if(PrimaryConnection >= 0)
		RestoreAim(PrimaryConnection, Frame.m_Input);

	if(Frame.m_SecondaryHasState)
	{
		int SecondaryConnection = MacroConnectionFromStoredClientId(Frame.m_SecondaryClientId);
		if(SecondaryConnection < 0 || SecondaryConnection == PrimaryConnection)
			SecondaryConnection = 1 - PrimaryConnection;
		if(SecondaryConnection >= 0 && SecondaryConnection < NUM_DUMMIES &&
			SecondaryConnection != PrimaryConnection)
		{
			RestoreAim(SecondaryConnection, Frame.m_SecondaryInput);
		}
	}
}

void CControls::ApplyMacroInputSampleAtTick(int Index, uint32_t Tick)
{
	if(!m_MacroPlaybackLive || !m_MacroPlaying || !m_MacroHasCurrentFrame ||
		Index < 0 || Index >= (int)m_vMacroFrames.size())
		return;

	// Begin with this frame's physics state, then apply the last complete input
	// state recorded at this exact source physics tick. Playback does not
	// interpolate timestamps or derive actions from wall-clock milliseconds.
	m_MacroCurrentFrame = m_vMacroFrames[Index];
	const bool HasBothLocalTees = GameClient()->m_aLocalIds[0] >= 0 && GameClient()->m_aLocalIds[1] >= 0;
	const int PrimaryRecordedConnection = MacroConnectionFromStoredClientId(m_MacroCurrentFrame.m_ClientId);
	for(int RecordedConnection = 0; RecordedConnection < NUM_DUMMIES; ++RecordedConnection)
	{
		if(!HasBothLocalTees && PrimaryRecordedConnection >= 0 && RecordedConnection != PrimaryRecordedConnection)
			continue;
		const auto &vSamples = m_avMacroInputSamples[RecordedConnection];
		if(vSamples.empty())
			continue;
		auto It = std::upper_bound(vSamples.begin(), vSamples.end(), Tick,
			[](uint32_t Time, const SMacroInputSample &Sample) { return Time < Sample.m_Tick; });
		if(It == vSamples.begin())
			continue;
		--It;

		int PlaybackConnection = RecordedConnection;
		if(m_MacroPlaybackManualDummyOverride)
			PlaybackConnection ^= m_MacroPlaybackDummySwapOffset;
		if(!HasBothLocalTees)
			PlaybackConnection = m_MacroPlaybackDummy;

		CNetObj_PlayerInput *pFrameInput = nullptr;
		if(PlaybackConnection == m_MacroPlaybackDummy)
			pFrameInput = &m_MacroCurrentFrame.m_Input;
		else if(m_MacroCurrentFrame.m_SecondaryHasState &&
			PlaybackConnection == 1 - m_MacroPlaybackDummy)
			pFrameInput = &m_MacroCurrentFrame.m_SecondaryInput;
		if(!pFrameInput)
			continue;

		*pFrameInput = It->m_Input;
		pFrameInput->m_PlayerFlags = PLAYERFLAG_PLAYING;
		if(pFrameInput->m_TargetX == 0 && pFrameInput->m_TargetY == 0)
			pFrameInput->m_TargetX = 1;
		m_aMousePos[PlaybackConnection] = vec2((float)pFrameInput->m_TargetX, (float)pFrameInput->m_TargetY);
		m_aShowHookColl[PlaybackConnection] = It->m_ShowHookColl;
		if(PlaybackConnection == m_MacroPlaybackDummy)
			m_MacroCurrentFrame.m_ShowHookColl = It->m_ShowHookColl;
	}
}

struct SMacroListContext
{
	CControls *m_pControls;
	std::vector<CControls::SMacroInfo> *m_pMacros;
	char m_aFolder[48]{};
};

struct SMacroFolderListContext
{
	std::vector<std::string> *m_pFolders;
};

struct SMacroFolderDeleteContext
{
	std::vector<std::string> m_vFiles;
	std::vector<std::string> m_vDirectories;
	bool m_UnsupportedEntry = false;
};

static int MacroFolderDeleteListCallback(const char *pName, int IsDir, int DirType, void *pUser)
{
	(void)DirType;
	auto *pContext = static_cast<SMacroFolderDeleteContext *>(pUser);
	if(!pContext || !pName || !pName[0])
	{
		if(pContext)
			pContext->m_UnsupportedEntry = true;
		return 0;
	}
	// fs_listdir includes these two normal entries on every platform.
	// Treating them as errors made every otherwise-empty folder undeletable.
	if(str_comp(pName, ".") == 0 || str_comp(pName, "..") == 0)
		return 0;
	if(str_find(pName, "/") || str_find(pName, "\\"))
	{
		pContext->m_UnsupportedEntry = true;
		return 0;
	}

	if(IsDir)
		pContext->m_vDirectories.emplace_back(pName);
	else
		pContext->m_vFiles.emplace_back(pName);
	return 0;
}

static bool IsValidMacroFolderName(const char *pName)
{
	if(!pName || !pName[0] || str_length(pName) >= 48 ||
		str_comp(pName, ".") == 0 || str_comp(pName, "..") == 0)
		return false;
	for(int i = 0; pName[i]; ++i)
	{
		const unsigned char Ch = (unsigned char)pName[i];
		if(!((Ch >= 'a' && Ch <= 'z') || (Ch >= 'A' && Ch <= 'Z') ||
			   (Ch >= '0' && Ch <= '9') || Ch == '_' || Ch == '-' || Ch == ' ' || Ch >= 0x80))
			return false;
	}
	return true;
}

bool CControls::MacroFolderPath(const char *pFolder, char *pBuffer, unsigned BufferSize) const
{
	if(!pFolder || !pFolder[0])
	{
		str_copy(pBuffer, "macros", BufferSize);
		return true;
	}
	if(!IsValidMacroFolderName(pFolder))
		return false;
	str_format(pBuffer, BufferSize, "macros/%s", pFolder);
	return true;
}

bool CControls::MacroFilePath(const char *pName, char *pBuffer, unsigned BufferSize) const
{
	if(!pName || !pName[0] || str_length(pName) >= 96)
		return false;

	char aSafeName[96];
	int Out = 0;
	int SlashCount = 0;
	int SegmentStart = 0;
	for(int i = 0; pName[i]; ++i)
	{
		const unsigned char Ch = (unsigned char)pName[i];
		if(Ch == '/')
		{
			if(++SlashCount > 1 || Out == SegmentStart)
				return false;
			const std::string Segment(aSafeName + SegmentStart, Out - SegmentStart);
			if(Segment == "." || Segment == "..")
				return false;
			aSafeName[Out++] = '/';
			SegmentStart = Out;
			continue;
		}
		if((Ch >= 'a' && Ch <= 'z') || (Ch >= 'A' && Ch <= 'Z') ||
			(Ch >= '0' && Ch <= '9') || Ch == '_' || Ch == '-' || Ch == ' ' || Ch >= 0x80)
			aSafeName[Out++] = (char)Ch;
		else
			return false;
	}
	if(Out == SegmentStart)
		return false;
	const std::string FinalSegment(aSafeName + SegmentStart, Out - SegmentStart);
	if(FinalSegment == "." || FinalSegment == "..")
		return false;
	aSafeName[Out] = '\0';
	str_format(pBuffer, BufferSize, "macros/%s.dmacro", aSafeName);
	return true;
}

bool CControls::MacroPinPath(const char *pName, char *pBuffer, unsigned BufferSize) const
{
	char aMacroPath[160];
	if(!MacroFilePath(pName, aMacroPath, sizeof(aMacroPath)))
		return false;
	str_format(pBuffer, BufferSize, "%s.pin", aMacroPath);
	return true;
}

bool CControls::MacroFolderPinPath(const char *pFolder, char *pBuffer, unsigned BufferSize) const
{
	char aFolderPath[80];
	if(!MacroFolderPath(pFolder, aFolderPath, sizeof(aFolderPath)) || !pFolder || !pFolder[0])
		return false;
	str_format(pBuffer, BufferSize, "%s/.folder.pin", aFolderPath);
	return true;
}

bool CControls::MacroRoutePath(const char *pName, char *pBuffer, unsigned BufferSize) const
{
	char aMacroPath[160];
	if(!MacroFilePath(pName, aMacroPath, sizeof(aMacroPath)))
		return false;
	const size_t Length = str_length(aMacroPath);
	if(Length < 7)
		return false;
	aMacroPath[Length - 7] = '\0';
	str_format(pBuffer, BufferSize, "%s.route", aMacroPath);
	return true;
}

void CControls::ArchiveBrokenMacroFile(const char *pName, const char *pPath)
{
	if(!pName || !pPath || str_startswith(pName, "Ошибки/"))
		return;
	Storage()->CreateFolder("macros", IStorage::TYPE_SAVE);
	Storage()->CreateFolder("macros/Ошибки", IStorage::TYPE_SAVE);
	const char *pBase = strrchr(pName, '/');
	pBase = pBase ? pBase + 1 : pName;
	char aSafeBase[72];
	str_copy(aSafeBase, pBase, sizeof(aSafeBase));
	for(int Attempt = 1; Attempt <= 999; ++Attempt)
	{
		char aArchivePath[160];
		str_format(aArchivePath, sizeof(aArchivePath), "macros/Ошибки/%s_ошибка_%03d.dmacro", aSafeBase, Attempt);
		if(Storage()->FileExists(aArchivePath, IStorage::TYPE_SAVE))
			continue;
		if(Storage()->RenameFile(pPath, aArchivePath, IStorage::TYPE_SAVE))
			return;
		break;
	}
}

bool CControls::ReadMacroStartPosition(const char *pName, vec2 &Position, char *pMapName, unsigned MapNameSize) const
{
	char aPath[160];
	if(!MacroFilePath(pName, aPath, sizeof(aPath)))
		return false;
	IOHANDLE File = Storage()->OpenFile(aPath, IOFLAG_READ, IStorage::TYPE_SAVE);
	if(!File)
		return false;

	uint32_t Magic = 0, Version = 0, Count = 0;
	char aStoredMapName[64]{};
	uint32_t RecordedRate = SERVER_TICK_SPEED;
	bool ReadOk = io_read(File, &Magic, sizeof(Magic)) == sizeof(Magic) &&
		      io_read(File, &Version, sizeof(Version)) == sizeof(Version) &&
		      io_read(File, &Count, sizeof(Count)) == sizeof(Count) &&
		      Magic == MACRO_FILE_MAGIC && Count > 0 && Count <= MACRO_MAX_FILE_FRAMES &&
		      (Version == 9 || Version == 10 || Version == 11 || Version == 12 ||
			      Version == 13 || Version == 14 || Version == 15 || Version == 16 || Version == MACRO_FILE_VERSION);
	if(ReadOk)
		ReadOk = io_read(File, aStoredMapName, sizeof(aStoredMapName)) == sizeof(aStoredMapName);
	if(ReadOk)
		ReadOk = io_read(File, &RecordedRate, sizeof(RecordedRate)) == sizeof(RecordedRate) &&
			 RecordedRate >= 1 && RecordedRate <= SERVER_TICK_SPEED;
	aStoredMapName[sizeof(aStoredMapName) - 1] = '\0';

	CNetObj_CharacterCore StartCore{};
	bool HasCoordinates = false;
	auto ReadFramesUntilPosition = [&](auto FrameTag) {
		using TFrame = decltype(FrameTag);
		for(uint32_t FrameIndex = 0; FrameIndex < Count; ++FrameIndex)
		{
			TFrame Frame{};
			if(io_read(File, &Frame, sizeof(Frame)) != sizeof(Frame))
				return false;
			if(Frame.m_HasCoordinates)
			{
				StartCore = Frame.m_PreCore;
				HasCoordinates = true;
				break;
			}
		}
		return true;
	};
	if(ReadOk)
	{
		if(Version >= 14)
			ReadOk = ReadFramesUntilPosition(SMacroFrame{});
		else if(Version >= 12)
			ReadOk = ReadFramesUntilPosition(SMacroFrameV13{});
		else if(Version == 11)
			ReadOk = ReadFramesUntilPosition(SMacroFrameV11{});
		else if(Version == 10)
			ReadOk = ReadFramesUntilPosition(SMacroFrameV10{});
		else
			ReadOk = ReadFramesUntilPosition(SMacroFrameV9{});
	}
	io_close(File);
	if(!ReadOk)
		return false;
	if(pMapName && MapNameSize > 0)
		str_copy(pMapName, aStoredMapName, MapNameSize);
	if(!HasCoordinates)
		return false;
	Position = vec2(StartCore.m_X, StartCore.m_Y);
	return true;
}

bool CControls::CheckMacroRouteTeleport(vec2 Position)
{
	if(!m_MacroRouteActive || !m_MacroPlaybackLive || !m_MacroPlaying ||
		m_MacroRouteNextBranchIndex < 0 ||
		m_MacroRouteNextBranchIndex >= (int)m_vMacroRouteBranches.size())
		return false;

	constexpr float TpMatchRadius = 160.0f;
	constexpr float TeleInRadius = 64.0f;
	constexpr float TeleOutRadius = 96.0f;
	constexpr float LargeTeleportStep = 192.0f;
	const SMacroRouteBranch &NextBranch = m_vMacroRouteBranches[m_MacroRouteNextBranchIndex];
	const bool HasStoredTargetPosition = NextBranch.m_StartPos.x >= 0.0f && NextBranch.m_StartPos.y >= 0.0f;
	const bool IsContinuationMacro = m_aMacroRouteRoot[0] &&
					 str_comp(m_aMacroRouteCurrent, m_aMacroRouteRoot) != 0;
	const bool HasPreviousPosition = m_MacroRoutePreviousPosValid &&
					 m_MacroRoutePreviousConnection == m_MacroPlaybackDummy;
	const vec2 PreviousPosition = HasPreviousPosition ? m_MacroRoutePreviousPos : Position;
	const float CurrentDistance = HasStoredTargetPosition ? distance(Position, NextBranch.m_StartPos) : std::numeric_limits<float>::max();
	const float PreviousDistance = HasStoredTargetPosition ? distance(PreviousPosition, NextBranch.m_StartPos) : std::numeric_limits<float>::max();
	const vec2 Movement = Position - PreviousPosition;
	const float MovementLength = length(Movement);

	// The TP number in the route is an order slot (TP 1, TP 2, ...), not a
	// hard-coded tile ID. Detect whichever teleport the current map actually
	// uses, then advance to the next saved route branch.
	int EnteredTeleportNumber = 0;
	bool EnteredCheckpointTeleport = false;
	CCollision *pCollision = Collision();
	if(HasPreviousPosition && pCollision)
	{
		auto CheckTeleportTile = [&](int Index) {
			if(EnteredTeleportNumber == 0)
				EnteredTeleportNumber = pCollision->IsTeleport(Index);
			if(EnteredTeleportNumber == 0)
				EnteredTeleportNumber = pCollision->IsEvilTeleport(Index);
			if(pCollision->IsCheckTeleport(Index) || pCollision->IsCheckEvilTeleport(Index))
				EnteredCheckpointTeleport = true;
		};
		CheckTeleportTile(pCollision->GetPureMapIndex(PreviousPosition));

		// Sample more densely so fast movement cannot skip a narrow TP tile.
		if(EnteredTeleportNumber == 0 && !EnteredCheckpointTeleport &&
			MovementLength <= LargeTeleportStep)
		{
			for(const int Index : pCollision->GetMapIndices(PreviousPosition, Position, 8))
			{
				CheckTeleportTile(Index);
				if(EnteredTeleportNumber > 0 || EnteredCheckpointTeleport)
					break;
			}
		}

		// Large TP jumps can skip the entrance in snapshots. Search nearby
		// inputs only in this exceptional case, not on every route tick.
		if(EnteredTeleportNumber == 0 && !EnteredCheckpointTeleport &&
			MovementLength > LargeTeleportStep)
		{
			float BestInputDistance = TeleInRadius;
			for(int Number = 1; Number <= 255; ++Number)
			{
				for(const vec2 &TeleIn : pCollision->TeleIns(Number - 1))
				{
					const float D = distance(PreviousPosition, TeleIn);
					if(D <= BestInputDistance)
					{
						BestInputDistance = D;
						EnteredTeleportNumber = Number;
					}
				}
				for(const vec2 &TeleOther : pCollision->TeleOthers(Number - 1))
				{
					const int TeleIndex = pCollision->GetPureMapIndex(TeleOther);
					if(pCollision->IsTeleportHook(TeleIndex) != 0)
						continue;
					const float D = distance(PreviousPosition, TeleOther);
					if(D <= BestInputDistance)
					{
						BestInputDistance = D;
						EnteredTeleportNumber = Number;
					}
					if((pCollision->IsCheckTeleport(TeleIndex) || pCollision->IsCheckEvilTeleport(TeleIndex)) &&
						D <= TeleInRadius)
						EnteredCheckpointTeleport = true;
				}
			}
		}
	}

	bool AtTeleportOutput = false;
	auto NearTeleportOutput = [&](int Number) {
		for(const vec2 &TeleOut : pCollision->TeleOuts(Number - 1))
			if(distance(Position, TeleOut) <= TeleOutRadius)
				return true;
		return std::ranges::any_of(pCollision->TeleCheckOuts(Number - 1), [&](const vec2 &TeleCheckOut) {
			return distance(Position, TeleCheckOut) <= TeleOutRadius;
		});
		return false;
	};
	if(pCollision && EnteredTeleportNumber > 0)
		AtTeleportOutput = NearTeleportOutput(EnteredTeleportNumber);
	// Checkpoint exits use their checkpoint number, not the input TP number.
	if(pCollision && !AtTeleportOutput &&
		(EnteredCheckpointTeleport || (!HasPreviousPosition && IsContinuationMacro) ||
			(HasPreviousPosition && MovementLength > LargeTeleportStep)))
	{
		for(int Number = 1; Number <= 255 && !AtTeleportOutput; ++Number)
			AtTeleportOutput = NearTeleportOutput(Number);
	}
	bool TeleportArrival = false;
	if(AtTeleportOutput)
	{
		TeleportArrival = EnteredTeleportNumber > 0 || EnteredCheckpointTeleport;
		TeleportArrival |= !HasPreviousPosition && IsContinuationMacro;
		TeleportArrival |= HasPreviousPosition && MovementLength > LargeTeleportStep;
	}

	m_MacroRoutePreviousConnection = m_MacroPlaybackDummy;
	m_MacroRoutePreviousPos = Position;
	m_MacroRoutePreviousPosValid = true;

	// Absolute saved coordinates remain a fallback only on the source map.
	const char *pCurrentMap = GameClient()->Map() ? GameClient()->Map()->BaseName() : nullptr;
	bool SameRecordedMap = false;
	if(m_aMacroRouteMapName[0] && pCurrentMap)
		SameRecordedMap = str_comp_nocase(m_aMacroRouteMapName, pCurrentMap) == 0;
	const bool ArrivedOnFirstSample = !HasPreviousPosition && IsContinuationMacro && CurrentDistance <= TpMatchRadius;
	const bool PreviousNearTarget = PreviousDistance <= TpMatchRadius;
	const bool CurrentNearTarget = CurrentDistance <= TpMatchRadius;
	bool EnteredStoredTarget = false;
	bool ReachedStoredTargetFromNearby = false;
	if(HasPreviousPosition)
	{
		EnteredStoredTarget = PreviousDistance > TpMatchRadius && CurrentNearTarget;
		ReachedStoredTargetFromNearby = PreviousNearTarget && CurrentNearTarget && MovementLength >= 1.0f;
	}
	bool CrossedStoredTarget = false;
	if(HasStoredTargetPosition && SameRecordedMap && HasPreviousPosition &&
		PreviousDistance > TpMatchRadius && CurrentDistance > TpMatchRadius &&
		MovementLength > 0.001f && MovementLength <= 320.0f)
	{
		const float Projection = std::clamp(
			dot(NextBranch.m_StartPos - PreviousPosition, Movement) / dot(Movement, Movement),
			0.0f, 1.0f);
		const vec2 ClosestPosition = PreviousPosition + Movement * Projection;
		CrossedStoredTarget = distance(ClosestPosition, NextBranch.m_StartPos) <= TpMatchRadius;
	}
	bool StoredCoordinateArrival = false;
	if(HasStoredTargetPosition && SameRecordedMap)
	{
		StoredCoordinateArrival = ArrivedOnFirstSample || EnteredStoredTarget;
		StoredCoordinateArrival |= ReachedStoredTargetFromNearby || CrossedStoredTarget;
	}
	if(!TeleportArrival && !StoredCoordinateArrival)
		return false;

	char aNextMacro[96];
	str_copy(aNextMacro, NextBranch.m_aName);
	const int NextOption = NextBranch.m_Option;
	++m_MacroRouteNextBranchIndex;
	m_MacroRouteSwitching = true;
	if(PlayMacro(aNextMacro))
	{
		m_MacroRoutePreviousPosValid = false;
		m_MacroRoutePreviousConnection = -1;
		char aMessage[180];
		str_format(aMessage, sizeof(aMessage), "Маршрут: TP %d → «%s».", NextOption, aNextMacro);
		GameClient()->Echo(aMessage);
	}
	else
	{
		m_MacroRouteSwitching = false;
		GameClient()->Echo("Не удалось запустить следующий TP. Маршрут остановлен.");
		StopMacroRecording();
	}
	return true;
}

void CControls::GetMacroRouteBranches(const char *pRootMacro, std::vector<SMacroRouteBranch> &vBranches) const
{
	vBranches.clear();
	char aPath[160];
	if(!MacroRoutePath(pRootMacro, aPath, sizeof(aPath)))
		return;
	IOHANDLE File = Storage()->OpenFile(aPath, IOFLAG_READ, IStorage::TYPE_SAVE);
	if(!File)
		return;

	uint32_t Magic = 0, Version = 0, Count = 0;
	const bool HeaderOk = io_read(File, &Magic, sizeof(Magic)) == sizeof(Magic) &&
			      io_read(File, &Version, sizeof(Version)) == sizeof(Version) &&
			      io_read(File, &Count, sizeof(Count)) == sizeof(Count) &&
			      Magic == MACRO_ROUTE_FILE_MAGIC && Version == MACRO_ROUTE_FILE_VERSION &&
			      Count <= MACRO_MAX_ROUTE_BRANCHES;
	if(HeaderOk)
	{
		const int64_t ExpectedLength = (int64_t)sizeof(Magic) + sizeof(Version) + sizeof(Count) +
					       (int64_t)Count * sizeof(SMacroRouteBranch);
		if(io_length(File) == ExpectedLength)
		{
			vBranches.resize(Count);
			if(Count > 0 && io_read(File, vBranches.data(), (int64_t)Count * sizeof(SMacroRouteBranch)) != (int64_t)Count * sizeof(SMacroRouteBranch))
				vBranches.clear();
		}
	}
	io_close(File);

	vBranches.erase(std::remove_if(vBranches.begin(), vBranches.end(), [&](const SMacroRouteBranch &Branch) {
		char aBranchPath[160];
		return !Branch.m_aName[0] || !MacroFilePath(Branch.m_aName, aBranchPath, sizeof(aBranchPath)) ||
		       !Storage()->FileExists(aBranchPath, IStorage::TYPE_SAVE) ||
		       Branch.m_Option < 1 || Branch.m_Option > (int)MACRO_MAX_ROUTE_BRANCHES;
	}),
		vBranches.end());
	std::sort(vBranches.begin(), vBranches.end(), [](const SMacroRouteBranch &A, const SMacroRouteBranch &B) {
		return A.m_Option < B.m_Option;
	});
}

bool CControls::SaveMacroRouteBranches(const char *pRootMacro, const std::vector<SMacroRouteBranch> &vBranches) const
{
	char aPath[160];
	if(!MacroRoutePath(pRootMacro, aPath, sizeof(aPath)) || vBranches.size() > MACRO_MAX_ROUTE_BRANCHES)
		return false;
	if(vBranches.empty())
	{
		if(Storage()->FileExists(aPath, IStorage::TYPE_SAVE))
			return Storage()->RemoveFile(aPath, IStorage::TYPE_SAVE);
		return true;
	}

	char aTempPath[180], aBackupPath[180];
	str_format(aTempPath, sizeof(aTempPath), "%s.tmp", aPath);
	str_format(aBackupPath, sizeof(aBackupPath), "%s.bak", aPath);
	IOHANDLE File = Storage()->OpenFile(aTempPath, IOFLAG_WRITE, IStorage::TYPE_SAVE);
	if(!File)
		return false;
	const uint32_t Magic = MACRO_ROUTE_FILE_MAGIC;
	const uint32_t Version = MACRO_ROUTE_FILE_VERSION;
	const uint32_t Count = (uint32_t)vBranches.size();
	bool Written = io_write(File, &Magic, sizeof(Magic)) == sizeof(Magic) &&
		       io_write(File, &Version, sizeof(Version)) == sizeof(Version) &&
		       io_write(File, &Count, sizeof(Count)) == sizeof(Count) &&
		       io_write(File, vBranches.data(), (int64_t)Count * sizeof(SMacroRouteBranch)) == (int64_t)Count * sizeof(SMacroRouteBranch);
	io_close(File);
	if(!Written)
	{
		Storage()->RemoveFile(aTempPath, IStorage::TYPE_SAVE);
		return false;
	}

	const bool HadOld = Storage()->FileExists(aPath, IStorage::TYPE_SAVE);
	if(HadOld)
	{
		Storage()->RemoveFile(aBackupPath, IStorage::TYPE_SAVE);
		if(!Storage()->RenameFile(aPath, aBackupPath, IStorage::TYPE_SAVE))
		{
			Storage()->RemoveFile(aTempPath, IStorage::TYPE_SAVE);
			return false;
		}
	}
	if(!Storage()->RenameFile(aTempPath, aPath, IStorage::TYPE_SAVE))
	{
		if(HadOld)
			Storage()->RenameFile(aBackupPath, aPath, IStorage::TYPE_SAVE);
		Storage()->RemoveFile(aTempPath, IStorage::TYPE_SAVE);
		return false;
	}
	if(HadOld)
		Storage()->RemoveFile(aBackupPath, IStorage::TYPE_SAVE);
	return true;
}

bool CControls::AddMacroRouteBranch(const char *pRootMacro, const char *pBranchMacro, int Option)
{
	auto Fail = [&](const char *pReason) {
		GameClient()->Echo(pReason);
		return false;
	};
	if(!pRootMacro || !pRootMacro[0] || !pBranchMacro || !pBranchMacro[0])
		return Fail("TP: сначала выбери главный макрос и макрос назначения.");
	if(str_comp(pRootMacro, pBranchMacro) == 0)
		return Fail("TP: нельзя назначить тот же макрос самому себе.");
	if(Option < 0 || Option > (int)MACRO_MAX_ROUTE_BRANCHES)
		return Fail("TP: неправильный номер перехода.");

	char aRootPath[160], aBranchPath[160];
	if(!MacroFilePath(pRootMacro, aRootPath, sizeof(aRootPath)) ||
		!MacroFilePath(pBranchMacro, aBranchPath, sizeof(aBranchPath)))
		return Fail("TP: неверное имя или путь макроса.");
	if(!Storage()->FileExists(aRootPath, IStorage::TYPE_SAVE))
		return Fail("TP: главный макрос не найден.");
	if(!Storage()->FileExists(aBranchPath, IStorage::TYPE_SAVE))
		return Fail("TP: выбранный макрос не найден.");

	// Absolute coordinates are optional. The route detector resolves each
	// ordered TP branch against the teleports on the currently loaded map.
	vec2 BranchPosition{};
	const bool HasBranchPosition = ReadMacroStartPosition(pBranchMacro, BranchPosition, nullptr, 0);

	std::vector<SMacroRouteBranch> vBranches;
	GetMacroRouteBranches(pRootMacro, vBranches);
	vBranches.erase(std::remove_if(vBranches.begin(), vBranches.end(), [&](const SMacroRouteBranch &Branch) {
		return str_comp(Branch.m_aName, pBranchMacro) == 0 || (Option > 0 && Branch.m_Option == Option);
	}),
		vBranches.end());
	if(vBranches.size() >= MACRO_MAX_ROUTE_BRANCHES)
		return Fail("TP: достигнут лимит точек маршрута.");
	if(Option == 0)
	{
		Option = 1;
		while(Option <= (int)MACRO_MAX_ROUTE_BRANCHES &&
			std::any_of(vBranches.begin(), vBranches.end(), [&](const SMacroRouteBranch &Branch) {
				return Branch.m_Option == Option;
			}))
			++Option;
	}
	if(Option < 1 || Option > (int)MACRO_MAX_ROUTE_BRANCHES)
		return Fail("TP: нет свободного номера перехода.");

	SMacroRouteBranch Branch{};
	str_copy(Branch.m_aName, pBranchMacro);
	Branch.m_StartPos = HasBranchPosition ? BranchPosition : vec2(-1.0f, -1.0f);
	Branch.m_Option = Option;
	vBranches.push_back(Branch);
	if(!SaveMacroRouteBranches(pRootMacro, vBranches))
		return Fail("TP: не удалось сохранить маршрут в папке macros.");
	char aMessage[160];
	str_format(aMessage, sizeof(aMessage), "TP %d добавлен: %s → %s", Option, pRootMacro, pBranchMacro);
	GameClient()->Echo(aMessage);
	return true;
}

bool CControls::RemoveMacroRouteBranch(const char *pRootMacro, const char *pBranchMacro)
{
	if(!pRootMacro || !pBranchMacro)
		return false;
	std::vector<SMacroRouteBranch> vBranches;
	GetMacroRouteBranches(pRootMacro, vBranches);
	const size_t OldSize = vBranches.size();
	vBranches.erase(std::remove_if(vBranches.begin(), vBranches.end(), [&](const SMacroRouteBranch &Branch) {
		return str_comp(Branch.m_aName, pBranchMacro) == 0;
	}),
		vBranches.end());
	return OldSize != vBranches.size() && SaveMacroRouteBranches(pRootMacro, vBranches);
}

bool CControls::IsMacroPinned(const char *pName)
{
	char aPinPath[180];
	if(!MacroPinPath(pName, aPinPath, sizeof(aPinPath)))
		return false;
	IOHANDLE File = Storage()->OpenFile(aPinPath, IOFLAG_READ, IStorage::TYPE_SAVE);
	if(!File)
		return false;
	io_close(File);
	return true;
}

int CControls::MacroListCallback(const char *pName, int IsDir, int DirType, void *pUser)
{
	(void)DirType;
	if(IsDir || !pName || !pUser)
		return 0;

	auto *pContext = static_cast<SMacroListContext *>(pUser);
	CControls *pControls = pContext->m_pControls;
	std::vector<SMacroInfo> *pvMacros = pContext->m_pMacros;
	if(!pControls || !pvMacros)
		return 0;

	const size_t NameLength = str_length(pName);
	constexpr const char *pExtension = ".dmacro";
	constexpr size_t ExtensionLength = 7;
	if(NameLength <= ExtensionLength || str_comp(pName + NameLength - ExtensionLength, pExtension) != 0)
		return 0;

	SMacroInfo Info;
	const size_t BaseNameLength = std::min(NameLength - ExtensionLength, sizeof(Info.m_aName) - 1);
	if(pContext->m_aFolder[0])
		str_format(Info.m_aName, sizeof(Info.m_aName), "%s/%.*s", pContext->m_aFolder, (int)BaseNameLength, pName);
	else
		str_copy(Info.m_aName, pName, BaseNameLength + 1);
	Info.m_aMapName[0] = '\0';
	Info.m_Pinned = pControls->IsMacroPinned(Info.m_aName);

	char aPath[160];
	if(!pControls->MacroFilePath(Info.m_aName, aPath, sizeof(aPath)))
		return 0;

	IOHANDLE File = pControls->Storage()->OpenFile(aPath, IOFLAG_READ, IStorage::TYPE_SAVE);
	if(!File)
		return 0;

	uint32_t Magic = 0;
	uint32_t Version = 0;
	uint32_t Count = 0;
	bool HeaderValid = io_read(File, &Magic, sizeof(Magic)) == sizeof(Magic) &&
			   io_read(File, &Version, sizeof(Version)) == sizeof(Version) &&
			   io_read(File, &Count, sizeof(Count)) == sizeof(Count) &&
			   Magic == MACRO_FILE_MAGIC && Version >= 1 && Version <= MACRO_FILE_VERSION &&
			   Count <= MACRO_MAX_FILE_FRAMES;
	uint32_t RecordedRate = SERVER_TICK_SPEED;
	if(HeaderValid)
	{
		Info.m_TickCount = (int)Count;
		if(Version >= 3)
		{
			char aMapName[64]{};
			HeaderValid = io_read(File, aMapName, sizeof(aMapName)) == sizeof(aMapName);
			if(HeaderValid)
				str_copy(Info.m_aMapName, aMapName);
		}
		// Current macro files store the recording rate after the map name.
		// Use it to display seconds instead of assuming a fixed 50 ticks/sec.
		if(HeaderValid && Version >= 9)
			HeaderValid = io_read(File, &RecordedRate, sizeof(RecordedRate)) == sizeof(RecordedRate) &&
				      RecordedRate >= 1 && RecordedRate <= SERVER_TICK_SPEED;
		if(HeaderValid)
			Info.m_DurationMs = (int)((uint64_t)Count * 1000 / (uint64_t)RecordedRate);
	}
	io_close(File);

	if(HeaderValid)
	{
		if(!Info.m_aMapName[0])
			str_copy(Info.m_aMapName, "Карта не записана");
		pvMacros->push_back(Info);
	}
	return 0;
}

int CControls::MacroFolderListCallback(const char *pName, int IsDir, int DirType, void *pUser)
{
	(void)DirType;
	if(!IsDir || !pName || !pUser || pName[0] == '.')
		return 0;
	if(!IsValidMacroFolderName(pName))
		return 0;
	auto *pContext = static_cast<SMacroFolderListContext *>(pUser);
	if(pContext->m_pFolders)
		pContext->m_pFolders->emplace_back(pName);
	return 0;
}

void CControls::GetMacroList(std::vector<SMacroInfo> &vMacros, const char *pFolder)
{
	vMacros.clear();
	char aFolderPath[80];
	if(!MacroFolderPath(pFolder, aFolderPath, sizeof(aFolderPath)))
		return;
	SMacroListContext Context{this, &vMacros, {}};
	if(pFolder && pFolder[0])
		str_copy(Context.m_aFolder, pFolder);
	Storage()->ListDirectory(IStorage::TYPE_SAVE, aFolderPath, MacroListCallback, &Context);
	std::sort(vMacros.begin(), vMacros.end(), [](const SMacroInfo &Left, const SMacroInfo &Right) {
		if(Left.m_Pinned != Right.m_Pinned)
			return Left.m_Pinned > Right.m_Pinned;
		return str_comp_nocase(Left.m_aName, Right.m_aName) < 0;
	});
}

void CControls::GetMacroFolders(std::vector<std::string> &vFolders)
{
	vFolders.clear();
	SMacroFolderListContext Context{&vFolders};
	Storage()->ListDirectory(IStorage::TYPE_SAVE, "macros", MacroFolderListCallback, &Context);
	std::sort(vFolders.begin(), vFolders.end(), [](const std::string &Left, const std::string &Right) {
		return str_comp_nocase(Left.c_str(), Right.c_str()) < 0;
	});
}

bool CControls::CreateMacroFolder(const char *pFolder)
{
	char aPath[80];
	if(!MacroFolderPath(pFolder, aPath, sizeof(aPath)) || !pFolder || !pFolder[0])
		return false;
	Storage()->CreateFolder("macros", IStorage::TYPE_SAVE);
	return Storage()->CreateFolder(aPath, IStorage::TYPE_SAVE) || Storage()->FolderExists(aPath, IStorage::TYPE_SAVE);
}

bool CControls::IsMacroFolderPinned(const char *pFolder)
{
	char aPath[128];
	return MacroFolderPinPath(pFolder, aPath, sizeof(aPath)) &&
	       Storage()->FileExists(aPath, IStorage::TYPE_SAVE);
}

bool CControls::ToggleMacroFolderPin(const char *pFolder)
{
	char aPath[128], aFolderPath[80];
	if(!MacroFolderPinPath(pFolder, aPath, sizeof(aPath)) ||
		!MacroFolderPath(pFolder, aFolderPath, sizeof(aFolderPath)) ||
		!Storage()->FolderExists(aFolderPath, IStorage::TYPE_SAVE))
		return false;
	if(IsMacroFolderPinned(pFolder))
		return Storage()->RemoveFile(aPath, IStorage::TYPE_SAVE);
	IOHANDLE File = Storage()->OpenFile(aPath, IOFLAG_WRITE, IStorage::TYPE_SAVE);
	if(!File)
		return false;
	io_close(File);
	return true;
}

bool CControls::DeleteMacroFolder(const char *pFolder)
{
	char aFolderPath[80];
	if(!pFolder || !pFolder[0] || IsMacroFolderPinned(pFolder) || !MacroFolderPath(pFolder, aFolderPath, sizeof(aFolderPath)) ||
		m_MacroRecording || m_MacroPlaying || m_MacroPlaybackLive ||
		!Storage()->FolderExists(aFolderPath, IStorage::TYPE_SAVE))
		return false;

	// Remove the contents of this macro folder recursively. Entry names are
	// checked before they are joined to the selected folder path.
	std::function<bool(const std::string &)> RemoveDirectory = [&](const std::string &DirectoryPath) {
		SMacroFolderDeleteContext Context;
		Storage()->ListDirectory(IStorage::TYPE_SAVE, DirectoryPath.c_str(), MacroFolderDeleteListCallback, &Context);
		if(Context.m_UnsupportedEntry)
			return false;

		for(const std::string &FileName : Context.m_vFiles)
		{
			std::string FilePath = DirectoryPath;
			FilePath += "/";
			FilePath += FileName;
			if(!Storage()->RemoveFile(FilePath.c_str(), IStorage::TYPE_SAVE))
				return false;
		}
		for(const std::string &DirectoryName : Context.m_vDirectories)
		{
			if(!IsValidMacroFolderName(DirectoryName.c_str()))
				return false;
			std::string ChildDirectoryPath = DirectoryPath;
			ChildDirectoryPath += "/";
			ChildDirectoryPath += DirectoryName;
			if(!RemoveDirectory(ChildDirectoryPath))
				return false;
		}
		return Storage()->RemoveFolder(DirectoryPath.c_str(), IStorage::TYPE_SAVE);
	};

	return RemoveDirectory(aFolderPath);
}

bool CControls::ToggleMacroPin(const char *pName)
{
	char aPinPath[180];
	char aMacroPath[160];
	if(!MacroFilePath(pName, aMacroPath, sizeof(aMacroPath)) ||
		!MacroPinPath(pName, aPinPath, sizeof(aPinPath)) ||
		!Storage()->FileExists(aMacroPath, IStorage::TYPE_SAVE))
		return false;
	if(IsMacroPinned(pName))
		return Storage()->RemoveFile(aPinPath, IStorage::TYPE_SAVE);
	IOHANDLE File = Storage()->OpenFile(aPinPath, IOFLAG_WRITE, IStorage::TYPE_SAVE);
	if(!File)
		return false;
	io_close(File);
	return true;
}

bool CControls::MoveMacroToFolder(const char *pName, const char *pFolder)
{
	char aOldPath[160], aNewName[96], aNewPath[160];
	char aOldPinPath[180], aNewPinPath[180], aFolderPath[80];
	char aOldRoutePath[160], aNewRoutePath[160];
	const bool HasRoutePath = MacroRoutePath(pName, aOldRoutePath, sizeof(aOldRoutePath));
	if(!MacroFilePath(pName, aOldPath, sizeof(aOldPath)) ||
		!MacroFolderPath(pFolder, aFolderPath, sizeof(aFolderPath)) ||
		!MacroPinPath(pName, aOldPinPath, sizeof(aOldPinPath)))
		return false;

	const char *pBaseName = strrchr(pName, '/');
	pBaseName = pBaseName ? pBaseName + 1 : pName;
	if(pFolder && pFolder[0])
		str_format(aNewName, sizeof(aNewName), "%s/%s", pFolder, pBaseName);
	else
		str_copy(aNewName, pBaseName);
	if(str_comp(pName, aNewName) == 0)
		return true;
	if(!MacroFilePath(aNewName, aNewPath, sizeof(aNewPath)) ||
		!MacroPinPath(aNewName, aNewPinPath, sizeof(aNewPinPath)) ||
		Storage()->FileExists(aNewPath, IStorage::TYPE_SAVE) ||
		Storage()->FileExists(aNewPinPath, IStorage::TYPE_SAVE))
		return false;

	if(pFolder && pFolder[0] && !Storage()->CreateFolder(aFolderPath, IStorage::TYPE_SAVE) &&
		!Storage()->FolderExists(aFolderPath, IStorage::TYPE_SAVE))
		return false;
	if(!Storage()->RenameFile(aOldPath, aNewPath, IStorage::TYPE_SAVE))
		return false;

	if(Storage()->FileExists(aOldPinPath, IStorage::TYPE_SAVE) &&
		!Storage()->RenameFile(aOldPinPath, aNewPinPath, IStorage::TYPE_SAVE))
	{
		Storage()->RenameFile(aNewPath, aOldPath, IStorage::TYPE_SAVE);
		return false;
	}
	if(HasRoutePath && Storage()->FileExists(aOldRoutePath, IStorage::TYPE_SAVE))
	{
		if(!MacroRoutePath(aNewName, aNewRoutePath, sizeof(aNewRoutePath)) ||
			Storage()->FileExists(aNewRoutePath, IStorage::TYPE_SAVE) ||
			!Storage()->RenameFile(aOldRoutePath, aNewRoutePath, IStorage::TYPE_SAVE))
		{
			Storage()->RenameFile(aNewPath, aOldPath, IStorage::TYPE_SAVE);
			if(Storage()->FileExists(aNewPinPath, IStorage::TYPE_SAVE))
				Storage()->RenameFile(aNewPinPath, aOldPinPath, IStorage::TYPE_SAVE);
			return false;
		}
	}
	return true;
}

int CControls::MoveMacrosToFolder(const std::vector<std::string> &vNames, const char *pFolder)
{
	int Moved = 0;
	for(const std::string &Name : vNames)
		if(MoveMacroToFolder(Name.c_str(), pFolder))
			++Moved;
	return Moved;
}

bool CControls::StartMacroPractice()
{
	if(m_MacroPracticeActive)
		return true;

	if(Client()->State() != IClient::STATE_ONLINE ||
		!GameClient()->m_Snap.m_pLocalCharacter ||
		GameClient()->m_Snap.m_SpecInfo.m_Active ||
		!GameClient()->Map())
	{
		GameClient()->Echo("Для записи макроса нужно находиться в игре на карте.");
		return false;
	}

	const int Dummy = std::clamp(g_Config.m_ClDummy, 0, NUM_DUMMIES - 1);
	const int LocalId = GameClient()->m_aLocalIds[Dummy];
	if(LocalId < 0 || LocalId >= MAX_CLIENTS ||
		!GameClient()->m_PredictedWorld.GetCharacterById(LocalId))
	{
		GameClient()->Echo("Не найден активный персонаж в предсказанном игровом мире.");
		return false;
	}

	// Route the user's existing movement/attack/weapon binds into the isolated
	// practice input buffer. Compound binds and unrelated commands are kept.
	ImportMacroBinds();

	// Freeze the translucent real-server tee markers at the directions they
	// were facing when the private practice world was created.
	for(int Connection = 0; Connection < NUM_DUMMIES; ++Connection)
	{
		vec2 MarkerAim = m_aMousePos[Connection];
		if(Connection != Dummy && GameClient()->PredictDummy())
		{
			const CNetObj_PlayerInput &OtherInput = g_Config.m_ClDummyHammer ? GameClient()->m_HammerInput : GameClient()->m_DummyInput;
			MarkerAim = vec2(OtherInput.m_TargetX, OtherInput.m_TargetY);
		}
		if(length(MarkerAim) < 1.0f)
			MarkerAim = vec2(1.0f, 0.0f);
		m_aMacroPracticeMarkerAim[Connection] = MarkerAim;
	}

	// Clone one coherent predicted snapshot for both local tees and every
	// interactive entity. Mixing a confirmed primary tee with a predicted
	// dummy gives the private world mismatched positions/velocities at startup.
	CopyMacroPracticeWorldDetached(m_MacroPracticeWorld, GameClient()->m_PredictedWorld);
	// Copy every team's current open/closed and timed switch status from prediction.
	m_MacroPracticeWorld.Switchers() = GameClient()->m_PredictedWorld.Switchers();
	// Use a separate collision grid: CDoor::ResetCollision and CDoor::Destroy
	// write generated door tiles, and FP must never alter the live game world.
	m_MacroPracticeCollision.Init(GameClient()->Layers());
	const int HighestSwitchNumber = m_MacroPracticeCollision.m_HighestSwitchNumber;
	if((int)m_MacroPracticeWorld.Switchers().size() <= HighestSwitchNumber)
	{
		const auto ExistingSwitchers = m_MacroPracticeWorld.Switchers();
		m_MacroPracticeWorld.m_Core.InitSwitchers(HighestSwitchNumber);
		std::copy(ExistingSwitchers.begin(), ExistingSwitchers.end(),
			m_MacroPracticeWorld.Switchers().begin());
	}
	m_MacroPracticeWorld.SetCollision(&m_MacroPracticeCollision);
	m_MacroPracticeWorld.m_IsMacroPracticeWorld = true;
	m_MacroPracticeWorld.ResetDoorCollision();

	// Use the same local physics features as normal client prediction.
	m_MacroPracticeWorld.m_WorldConfig = GameClient()->m_PredictedWorld.m_WorldConfig;
	m_MacroPracticeWorld.m_WorldConfig.m_PredictWeapons = true;
	m_MacroPracticeWorld.m_WorldConfig.m_PredictFreeze = true;
	m_MacroPracticeWorld.m_WorldConfig.m_PredictTiles = true;
	m_MacroPracticeWorld.m_WorldConfig.m_PredictDDRace = true;
	m_MacroPracticeWorld.m_WorldConfig.m_PredictEvents = true;
	m_MacroPracticeWorld.m_WorldConfig.m_UseTuneZones = true;
	m_MacroPracticeLocalId = LocalId;
	m_MacroPracticeWorld.m_LocalClientId = LocalId;
	m_MacroPracticeWorld.m_GameTick = Client()->PredGameTick(Dummy);

	CCharacter *pCharacter = m_MacroPracticeWorld.GetCharacterById(LocalId);
	if(!pCharacter)
	{
		m_MacroPracticeWorld.Clear();
		m_MacroPracticeWorld.SetCollision(nullptr);
		m_MacroPracticeCollision.Unload();
		m_MacroPracticeLocalId = -1;
		GameClient()->Echo("Не удалось скопировать персонажа в тренировочный мир.");
		RestoreMacroBinds();
		return false;
	}

	pCharacter->m_IsLocal = true;
	m_MacroPracticeActive = true;
	m_MacroPracticeDummySwapPending = false;
	m_MacroPracticeWaiting = false;
	m_MacroPracticeFlyHeld = false;
	m_MacroPracticeFlyReleasePending = false;
	m_MacroPracticeAccumulator = 0;
	m_MacroPracticePhysicsRemainder = 0;
	m_MacroPracticeLastServerTick = Client()->PredGameTick(Dummy);
	m_MacroPracticeLastUpdateTime = time_get();
	m_MacroPracticeTick = m_MacroPracticeWorld.GameTick();
	m_MacroPracticeStartTick = m_MacroPracticeTick;
	m_MacroPracticeEmoticon = -1;
	m_MacroPracticeEmoticonStartTick = -1;
	m_MacroPracticeEyeEmote = -1;
	m_MacroPracticeEyeEmoteEndTick = -1;
	m_MacroPracticeStartLocalId = LocalId;
	m_MacroPracticeBaselineValid = false;
	std::fill(std::begin(m_aMacroPracticeSnapshotInitialized), std::end(m_aMacroPracticeSnapshotInitialized), false);
	std::fill(std::begin(m_aMacroPracticeStartSnapshotInitialized), std::end(m_aMacroPracticeStartSnapshotInitialized), false);

	const int OtherConnection = 1 - Dummy;
	const int OtherLocalId = GameClient()->m_aLocalIds[OtherConnection];
	if(OtherLocalId >= 0 && OtherLocalId < MAX_CLIENTS && OtherLocalId != LocalId)
	{
		CCharacter *pPracticeOther = m_MacroPracticeWorld.GetCharacterById(OtherLocalId);
		CCharacter *pSourceOther = GameClient()->m_PredictedWorld.GetCharacterById(OtherLocalId);
		if(!pSourceOther)
			pSourceOther = GameClient()->m_GameWorld.GetCharacterById(OtherLocalId);

		CCharacterCore OtherCore{};
		bool HasOtherCore = false;
		int OtherWeapon = WEAPON_HAMMER;
		int OtherAttackTick = 0;
		int OtherFreezeTime = 0;
		bool OtherFrozenLastTick = false;
		int OtherTeleCheckpoint = 0;
		int OtherTuneZone = 0;
		int OtherGameTeam = m_MacroPracticeWorld.Teams()->Team(LocalId);

		if(pSourceOther)
		{
			OtherCore = pSourceOther->GetCore();
			HasOtherCore = true;
			OtherWeapon = pSourceOther->GetActiveWeapon();
			OtherAttackTick = pSourceOther->GetAttackTick();
			OtherFreezeTime = pSourceOther->m_FreezeTime;
			OtherFrozenLastTick = pSourceOther->m_FrozenLastTick;
			OtherTeleCheckpoint = pSourceOther->m_TeleCheckpoint;
			OtherTuneZone = pSourceOther->GetPureTuneZone();
			OtherGameTeam = GameClient()->IsTeamPlay() ?
						GameClient()->m_aClients[OtherLocalId].m_Team :
						m_MacroPracticeWorld.Teams()->Team(LocalId);
		}
		else if(pPracticeOther)
		{
			OtherCore = pPracticeOther->GetCore();
			HasOtherCore = true;
			OtherWeapon = pPracticeOther->GetActiveWeapon();
			OtherAttackTick = pPracticeOther->GetAttackTick();
			OtherFreezeTime = pPracticeOther->m_FreezeTime;
			OtherFrozenLastTick = pPracticeOther->m_FrozenLastTick;
			OtherTeleCheckpoint = pPracticeOther->m_TeleCheckpoint;
			OtherTuneZone = pPracticeOther->GetPureTuneZone();
		}
		else
		{
			OtherCore = GameClient()->m_aClients[OtherLocalId].m_Predicted;
			HasOtherCore = OtherCore.m_Id == OtherLocalId;
			OtherWeapon = OtherCore.m_ActiveWeapon;
			OtherGameTeam = GameClient()->IsTeamPlay() ?
						GameClient()->m_aClients[OtherLocalId].m_Team :
						m_MacroPracticeWorld.Teams()->Team(LocalId);
		}

		if(HasOtherCore)
		{
			CNetObj_Character OtherCharacter{};
			OtherCore.Write(&OtherCharacter);
			OtherCharacter.m_Tick = m_MacroPracticeWorld.GameTick();
			OtherCharacter.m_Weapon = OtherWeapon;
			OtherCharacter.m_AttackTick = OtherAttackTick;
			if(!pPracticeOther)
			{
				pPracticeOther = new CCharacter(&m_MacroPracticeWorld, OtherLocalId, &OtherCharacter, nullptr);
				if(!pPracticeOther)
				{
					StopMacroPractice();
					GameClient()->Echo("Не удалось создать копию второго локального тии.");
					return false;
				}
				m_MacroPracticeWorld.InsertEntity(pPracticeOther);
			}
			pPracticeOther->SetCore(OtherCore);
			// The copied core came from the live predicted world. Rebind its
			// world/collision/team pointers to the isolated FP world before
			// this tee is allowed to simulate there.
			pPracticeOther->SetCoreWorld(&m_MacroPracticeWorld);
			pPracticeOther->m_Pos = OtherCore.m_Pos;
			pPracticeOther->m_PrevPos = OtherCore.m_Pos;
			pPracticeOther->m_PrevPrevPos = OtherCore.m_Pos;
			pPracticeOther->SetActiveWeapon(OtherWeapon);
			pPracticeOther->m_FreezeTime = OtherFreezeTime;
			pPracticeOther->m_FrozenLastTick = OtherFrozenLastTick;
			pPracticeOther->m_TeleCheckpoint = OtherTeleCheckpoint;
			pPracticeOther->SetTuneZone(OtherTuneZone);
			pPracticeOther->m_GameTeam = OtherGameTeam;
			pPracticeOther->m_IsLocal = false;
			m_MacroPracticeWorld.Teams()->Team(OtherLocalId, OtherGameTeam);

			CNetObj_PlayerInput IdleOtherInput = pSourceOther ? pSourceOther->GetInput() : pPracticeOther->GetInput();
			IdleOtherInput.m_PlayerFlags = PLAYERFLAG_PLAYING;
			IdleOtherInput.m_Direction = 0;
			IdleOtherInput.m_Jump = 0;
			IdleOtherInput.m_WantedWeapon = 0;
			const bool OtherHookActive = OtherCore.m_HookState != HOOK_IDLE && OtherCore.m_HookState != HOOK_RETRACTED;
			IdleOtherInput.m_Hook = OtherHookActive || IdleOtherInput.m_Hook;
			if(IdleOtherInput.m_TargetX == 0 && IdleOtherInput.m_TargetY == 0)
				IdleOtherInput.m_TargetX = 1;
			if(IdleOtherInput.m_Fire & 1)
				++IdleOtherInput.m_Fire;
			if(IdleOtherInput.m_NextWeapon & 1)
				++IdleOtherInput.m_NextWeapon;
			if(IdleOtherInput.m_PrevWeapon & 1)
				++IdleOtherInput.m_PrevWeapon;
			IdleOtherInput.m_Fire &= INPUT_STATE_MASK;
			IdleOtherInput.m_NextWeapon &= INPUT_STATE_MASK;
			IdleOtherInput.m_PrevWeapon &= INPUT_STATE_MASK;
			pPracticeOther->SetInput(&IdleOtherInput);
			pPracticeOther->OnDirectInput(&IdleOtherInput);
			pPracticeOther->OnPredictedInput(&IdleOtherInput);
			pPracticeOther->m_IsMacroPracticeParked = false;
			m_aMacroPracticeSnapshotInitialized[OtherLocalId] = true;
		}
	}

	str_copy(m_aMacroMapName, GameClient()->Map()->BaseName());
	if(!m_aMacroMapName[0])
		str_copy(m_aMacroMapName, "Неизвестная карта");

	// Copy the dummy and the other visible tees into the same private world.
	// They receive no copied movement input, but can be hooked and hit there.
	PopulateMacroPracticeWorld();
	PopulateMacroPracticeMapDraggers();
	PopulateMacroPracticeMapDoors();
	m_MacroPracticeWorld.ResetDoorCollision();
	PopulateMacroPracticeMapPickups();
	pCharacter = m_MacroPracticeWorld.GetCharacterById(m_MacroPracticeLocalId);
	if(!pCharacter)
	{
		StopMacroPractice();
		GameClient()->Echo("Не удалось подготовить тренировочного персонажа.");
		return false;
	}

	pCharacter->Core()->Write(&m_MacroPracticeStartCore);
	m_MacroPracticeStartWeapon = pCharacter->GetActiveWeapon();
	m_MacroPracticeStartFreezeTime = pCharacter->m_FreezeTime;
	m_MacroPracticeStartFrozenLastTick = pCharacter->m_FrozenLastTick;

	// Keep a full starting snapshot for deterministic rewind within this take.
	CopyMacroPracticeWorldDetached(m_MacroPracticeStartWorld, m_MacroPracticeWorld);
	std::copy(std::begin(m_aMacroPracticeSnapshotInitialized),
		std::end(m_aMacroPracticeSnapshotInitialized),
		std::begin(m_aMacroPracticeStartSnapshotInitialized));
	m_MacroPracticeStartLocalId = m_MacroPracticeLocalId;
	m_MacroPracticeBaselineValid = true;
	str_copy(m_aMacroPracticeBaselineName, m_aMacroMapName);

	m_MacroPracticeInput = {};
	m_MacroPracticeInput.m_PlayerFlags = PLAYERFLAG_PLAYING;
	m_MacroPracticeInput.m_TargetX = 1;
	m_MacroPracticeDummyInput = {};
	m_MacroPracticeDummyInput.m_PlayerFlags = PLAYERFLAG_PLAYING;
	m_MacroPracticeDummyInput.m_TargetX = 1;
	m_MacroPracticeDummyEnabled = false;
	m_MacroPracticeFlyHeld = false;
	m_MacroPracticeFlyReleasePending = false;
	m_MacroPracticeDummyLeft = false;
	m_MacroPracticeDummyRight = false;

	// Clear held controls on both real server connections before the private
	// simulation starts. The live tees receive neutral packets only and never
	// inherit movement, hook, fire or cursor input from the practice tee.
	for(int InputDummy = 0; InputDummy < NUM_DUMMIES; ++InputDummy)
	{
		m_aInputData[InputDummy] = {};
		m_aInputData[InputDummy].m_PlayerFlags = PLAYERFLAG_PLAYING;
		m_aInputData[InputDummy].m_TargetX = 1;
		m_aLastData[InputDummy] = m_aInputData[InputDummy];
		m_aInputDirectionLeft[InputDummy] = 0;
		m_aInputDirectionRight[InputDummy] = 0;
		m_aManualHook[InputDummy] = false;
	}
	GameClient()->m_DummyInput = {};
	GameClient()->m_DummyInput.m_PlayerFlags = PLAYERFLAG_PLAYING;
	GameClient()->m_DummyInput.m_TargetX = 1;
	m_LastSendTime = 0;
	m_MacroPlaybackHistoryAvailable = false;

	m_MacroPracticePendingFireTransitions = 0;
	m_MacroPracticePendingNextWeaponTransitions = 0;
	m_MacroPracticePendingPrevWeaponTransitions = 0;
	m_MacroPracticePendingWantedWeapon = 0;
	m_MacroPracticePendingJump = false;
	m_MacroPracticePendingHook = false;
	m_MacroPracticePendingDirectionLeft = false;
	m_MacroPracticePendingDirectionRight = false;
	m_MacroPracticeDirectionLeft = false;
	m_MacroPracticeDirectionRight = false;
	m_MacroPracticeFireCounter = 0;
	m_MacroPracticeFirePressed = false;
	m_MacroPracticeNextWeaponPressed = false;
	m_MacroPracticePrevWeaponPressed = false;
	std::fill(std::begin(m_aMacroManualDirectionActive), std::end(m_aMacroManualDirectionActive), false);
	std::fill(std::begin(m_aMacroManualJumpActive), std::end(m_aMacroManualJumpActive), false);
	std::fill(std::begin(m_aMacroManualHookActive), std::end(m_aMacroManualHookActive), false);
	std::fill(std::begin(m_aMacroManualAimActive), std::end(m_aMacroManualAimActive), false);

	pCharacter->ResetInputState(&m_MacroPracticeInput);
	if(CCharacter *pPracticeOther = m_MacroPracticeWorld.GetCharacterById(GameClient()->m_aLocalIds[1 - Dummy]))
	{
		CNetObj_PlayerInput OtherInput = pPracticeOther->GetInput();
		OtherInput.m_Direction = 0;
		OtherInput.m_Jump = 0;
		OtherInput.m_WantedWeapon = 0;
		if(OtherInput.m_Fire & 1)
			++OtherInput.m_Fire;
		if(OtherInput.m_NextWeapon & 1)
			++OtherInput.m_NextWeapon;
		if(OtherInput.m_PrevWeapon & 1)
			++OtherInput.m_PrevWeapon;
		OtherInput.m_Fire &= INPUT_STATE_MASK;
		OtherInput.m_NextWeapon &= INPUT_STATE_MASK;
		OtherInput.m_PrevWeapon &= INPUT_STATE_MASK;
		pPracticeOther->ResetInputState(&OtherInput);
	}
	UpdateMacroPracticeGhost(pCharacter);
	GameClient()->Echo("Тренировочный мир готов. Обычный персонаж оставлен на месте.");
	return true;
}

void CControls::ResetMacroPracticeCharacter()
{
	if(!m_MacroPracticeActive)
		return;

	CCharacter *pCharacter = m_MacroPracticeWorld.GetCharacterById(m_MacroPracticeLocalId);
	if(!pCharacter)
		return;

	CCharacterCore Core = pCharacter->GetCore();
	Core.Read(&m_MacroPracticeStartCore);
	if(Core.m_FreezeEnd > m_MacroPracticeStartTick)
		Core.m_FreezeEnd = m_MacroPracticeWorld.GameTick() + (Core.m_FreezeEnd - m_MacroPracticeStartTick);
	Core.m_Vel = vec2(0.0f, 0.0f);
	Core.m_HookState = HOOK_IDLE;
	Core.SetHookedPlayer(-1);
	Core.m_HookPos = Core.m_Pos;
	Core.m_HookDir = vec2(0.0f, 0.0f);
	pCharacter->SetCore(Core);
	pCharacter->m_Pos = Core.m_Pos;
	pCharacter->m_PrevPos = Core.m_Pos;
	pCharacter->m_PrevPrevPos = Core.m_Pos;
	pCharacter->SetActiveWeapon(m_MacroPracticeStartWeapon);
	pCharacter->m_FreezeTime = m_MacroPracticeStartFreezeTime;
	pCharacter->m_FrozenLastTick = m_MacroPracticeStartFrozenLastTick;
	pCharacter->ReleaseHook();
	CNetObj_PlayerInput IdleInput{};
	IdleInput.m_PlayerFlags = PLAYERFLAG_PLAYING;
	IdleInput.m_TargetX = 1;
	pCharacter->SetInput(&IdleInput);

	m_MacroPracticePendingJump = false;
	m_MacroPracticePendingHook = false;
	m_MacroPracticePendingDirectionLeft = false;
	m_MacroPracticePendingDirectionRight = false;
	m_MacroPracticePendingFireTransitions = 0;
	m_MacroPracticePendingNextWeaponTransitions = 0;
	m_MacroPracticePendingPrevWeaponTransitions = 0;
	m_MacroPracticePendingWantedWeapon = 0;
	m_MacroPracticeFireCounter = m_aInputData[g_Config.m_ClDummy].m_Fire & INPUT_STATE_MASK;
	m_MacroPracticeInput = IdleInput;
	m_MacroPracticeFireCounter = 0;
	m_MacroPracticePendingFireTransitions = 0;
	UpdateMacroPracticeGhost(pCharacter);
	GameClient()->Echo("Тренировочный тии возвращён в начальную точку. Серверный персонаж не затронут.");
}

void CControls::StopMacroPractice()
{
	SetMacroFlyButton(false);
	m_MacroPracticeFlyHeld = false;
	m_MacroPracticeFlyReleasePending = false;
	const int Dummy = g_Config.m_ClDummy;
	m_aInputDirectionLeft[Dummy] = 0;
	m_aInputDirectionRight[Dummy] = 0;
	m_aInputData[Dummy] = {};
	m_aInputData[Dummy].m_PlayerFlags = PLAYERFLAG_PLAYING;
	m_aInputData[Dummy].m_TargetX = 1;
	m_aLastData[Dummy] = m_aInputData[Dummy];
	m_aManualHook[Dummy] = false;
	m_aAutoHookActive[Dummy] = false;
	m_aAutoHookFireActive[Dummy] = false;
	m_aAutoAvoidActive[Dummy] = false;
	m_aAutoEdgeHookActive[Dummy] = false;
	m_MacroRecording = false;
	m_MacroRecordingPaused = false;
	m_MacroPlaying = false;
	m_MacroPracticeActive = false;
	m_MacroPracticeDummySwapPending = false;
	m_MacroPracticeWaiting = false;
	m_MacroPracticeAccumulator = 0;
	m_MacroPracticePhysicsRemainder = 0;
	m_MacroPracticeLastServerTick = -1;
	m_MacroPracticeLastUpdateTime = 0;
	m_MacroPracticeLocalId = -1;
	m_MacroPracticeEmoticon = -1;
	m_MacroPracticeEmoticonStartTick = -1;
	m_MacroPracticeEyeEmote = -1;
	m_MacroPracticeEyeEmoteEndTick = -1;
	m_MacroPracticeStartLocalId = -1;
	std::fill(std::begin(m_aMacroPracticeSnapshotInitialized), std::end(m_aMacroPracticeSnapshotInitialized), false);
	std::fill(std::begin(m_aMacroPracticeStartSnapshotInitialized), std::end(m_aMacroPracticeStartSnapshotInitialized), false);
	m_MacroPracticeBaselineValid = false;
	m_aMacroPracticeBaselineName[0] = '\0';
	m_MacroPlaybackOwnsDummy = false;
	m_MacroPlaybackOwnsPractice = false;
	m_aRecordingMacroName[0] = '\0';
	if(m_MacroPlaybackSavedMousePosValid)
	{
		for(int SavedDummy = 0; SavedDummy < NUM_DUMMIES; ++SavedDummy)
			m_aMousePos[SavedDummy] = m_aMacroPlaybackSavedMousePos[SavedDummy];
		g_Config.m_ClDummy = m_MacroPlaybackOriginalDummy;
	}
	m_MacroPlaybackSavedMousePosValid = false;
	if(m_MacroPlaybackSavedShowHookCollValid)
	{
		for(int SavedDummy = 0; SavedDummy < NUM_DUMMIES; ++SavedDummy)
			m_aShowHookColl[SavedDummy] = m_aMacroPlaybackSavedShowHookColl[SavedDummy];
		m_MacroPlaybackSavedShowHookCollValid = false;
	}
	m_MacroPlaybackHistoryAvailable = false;
	m_MacroPlaybackLive = false;
	m_MacroPlaybackManualDummyOverride = false;
	m_MacroPlaybackLastTick = -1;
	m_MacroPlaybackLastInputSendTick = -1;
	m_MacroPlaybackSendAccumulator = 0;
	m_MacroPlaybackSeekTargetIndex = -1;
	std::fill(std::begin(m_aMacroPlaybackWeaponOverride), std::end(m_aMacroPlaybackWeaponOverride), -1);
	std::fill(std::begin(m_aMacroPickupWeaponOverride), std::end(m_aMacroPickupWeaponOverride), -1);
	std::fill(std::begin(m_aMacroLiveFireOffset), std::end(m_aMacroLiveFireOffset), 0);
	std::fill(std::begin(m_aMacroLiveNextWeaponOffset), std::end(m_aMacroLiveNextWeaponOffset), 0);
	std::fill(std::begin(m_aMacroLivePrevWeaponOffset), std::end(m_aMacroLivePrevWeaponOffset), 0);
	std::fill(std::begin(m_aMacroManualDirectionActive), std::end(m_aMacroManualDirectionActive), false);
	std::fill(std::begin(m_aMacroManualJumpActive), std::end(m_aMacroManualJumpActive), false);
	std::fill(std::begin(m_aMacroManualHookActive), std::end(m_aMacroManualHookActive), false);
	std::fill(std::begin(m_aMacroManualAimActive), std::end(m_aMacroManualAimActive), false);
	std::fill(std::begin(m_aMacroPlaybackConnectionUsed), std::end(m_aMacroPlaybackConnectionUsed), false);
	m_MacroRewindHeld = false;
	m_MacroRewindHeldSince = 0;
	m_MacroRewindNextRepeat = 0;
	m_MacroPracticePendingFireTransitions = 0;
	m_MacroPracticePendingNextWeaponTransitions = 0;
	m_MacroPracticePendingPrevWeaponTransitions = 0;
	m_MacroPracticePendingWantedWeapon = 0;
	m_MacroPracticeInput = {};
	m_MacroPracticeDummyInput = {};
	m_MacroPracticeDummyEnabled = false;
	m_MacroPracticeDummyLeft = false;
	m_MacroPracticeDummyRight = false;
	m_MacroPracticeDirectionLeft = false;
	m_MacroPracticeDirectionRight = false;
	m_MacroPracticeFirePressed = false;
	m_MacroPracticeNextWeaponPressed = false;
	m_MacroPracticePrevWeaponPressed = false;
	m_MacroPracticePendingJump = false;
	m_MacroPracticePendingHook = false;
	m_MacroPracticePendingDirectionLeft = false;
	m_MacroPracticePendingDirectionRight = false;
	m_MacroPracticeHasRenderChar = false;
	m_MacroPlaybackIndex = 0;
	m_MacroStartFrameIndex = 0;
	m_MacroDisplayedTick = 0;
	m_MacroPracticeWorld.Clear();
	m_MacroPracticeStartWorld.Clear();
	m_MacroPracticeWorld.SetCollision(nullptr);
	m_MacroPracticeStartWorld.SetCollision(nullptr);
	m_MacroPracticeCollision.Unload();
	if(GameClient())
		GameClient()->m_Ghost.ClearMacroPracticeCharacter();
	RestoreMacroBinds();
}

void CControls::UpdateMacroPracticeGhost(CCharacter *pCharacter)
{
	(void)pCharacter;
	GameClient()->m_Ghost.SetMacroPracticeWorld(&m_MacroPracticeWorld);
}

void CControls::RebuildMacroPracticeHookLinks()
{
	// CopyWorld and the extra predicted dummy clone can carry HookedPlayer ids
	// from a different CWorldCore. Rebuild both sides of every local/remote
	// hook relationship against the isolated practice world's character table.
	int aHookedPlayer[MAX_CLIENTS];
	std::fill(std::begin(aHookedPlayer), std::end(aHookedPlayer), -1);
	for(int ClientId = 0; ClientId < MAX_CLIENTS; ++ClientId)
	{
		CCharacter *pCharacter = m_MacroPracticeWorld.GetCharacterById(ClientId);
		if(!pCharacter)
			continue;

		CCharacterCore Core = pCharacter->GetCore();
		aHookedPlayer[ClientId] = Core.HookedPlayer();
		Core.m_AttachedPlayers.clear();
		Core.SetHookedPlayer(-1);
		pCharacter->SetCore(Core);
	}

	for(int ClientId = 0; ClientId < MAX_CLIENTS; ++ClientId)
	{
		const int HookedPlayer = aHookedPlayer[ClientId];
		if(HookedPlayer < 0)
			continue;

		CCharacter *pCharacter = m_MacroPracticeWorld.GetCharacterById(ClientId);
		if(!pCharacter)
			continue;

		CCharacterCore Core = pCharacter->GetCore();
		if(m_MacroPracticeWorld.GetCharacterById(HookedPlayer))
		{
			Core.SetHookedPlayer(HookedPlayer);
		}
		else
		{
			// A target that no longer exists in the practice snapshot cannot
			// remain attached to a stale server/prediction core.
			Core.m_HookState = HOOK_RETRACTED;
			Core.m_HookPos = Core.m_Pos;
			Core.m_HookDir = vec2(0.0f, 0.0f);
			Core.m_HookTick = 0;
		}
		pCharacter->SetCore(Core);
	}
}

void CControls::PopulateMacroPracticeWorld()
{
	m_MacroPracticeWorld.m_LocalClientId = m_MacroPracticeLocalId;
	m_MacroPracticeWorld.m_MacroPracticeSwitchesEnabled = g_Config.m_ClMacroPracticeSwitchMode != 2;
	m_MacroPracticeWorld.m_MacroPracticeSwitchesDummyOnly = g_Config.m_ClMacroPracticeSwitchMode == 1;
	m_MacroPracticeWorld.m_MacroPracticeSwitchAllowedClientId = GameClient()->m_aLocalIds[1];
	const int PracticeTick = m_MacroPracticeWorld.GameTick();
	m_MacroPracticeWorld.m_GameTick = Client()->GameTick(g_Config.m_ClDummy);

	for(int ClientId = 0; ClientId < MAX_CLIENTS; ++ClientId)
	{
		CCharacter *pPracticeCharacter = m_MacroPracticeWorld.GetCharacterById(ClientId);
		const auto &Info = GameClient()->m_Snap.m_aCharacters[ClientId];

		if(ClientId == m_MacroPracticeLocalId)
		{
			m_aMacroPracticeSnapshotInitialized[ClientId] = true;
			if(pPracticeCharacter)
				pPracticeCharacter->m_IsMacroPracticeParked = false;
			continue;
		}

		const bool IsOwnDummy = ClientId == GameClient()->m_aLocalIds[0] || ClientId == GameClient()->m_aLocalIds[1];
		const int LocalConnection = ClientId == GameClient()->m_aLocalIds[1] ? 1 : 0;
		const int LocalGameTeam = m_MacroPracticeWorld.Teams()->Team(m_MacroPracticeLocalId);
		const int GameTeam = GameClient()->IsTeamPlay() ? GameClient()->m_aClients[ClientId].m_Team : LocalGameTeam;

		if(IsOwnDummy)
		{
			// Local tees own persistent clones in this world. A connection swap
			// can temporarily hide one from the selected snapshot, so use its
			// predicted character and never reload stale floor coordinates.
			CCharacter *pLiveCharacter = GameClient()->m_PredictedWorld.GetCharacterById(ClientId);
			if(!pLiveCharacter)
				pLiveCharacter = GameClient()->m_GameWorld.GetCharacterById(ClientId);

			if(pLiveCharacter && (!pPracticeCharacter || !m_aMacroPracticeSnapshotInitialized[ClientId]))
			{
				CNetObj_Character Character{};
				pLiveCharacter->Core()->Write(&Character);
				Character.m_Tick = Client()->PredGameTick(LocalConnection);
				Character.m_Weapon = pLiveCharacter->GetActiveWeapon();
				Character.m_AttackTick = pLiveCharacter->GetAttackTick();
				if(!pPracticeCharacter)
				{
					pPracticeCharacter = new CCharacter(&m_MacroPracticeWorld, ClientId, &Character, nullptr);
					if(!pPracticeCharacter)
						continue;
					m_MacroPracticeWorld.InsertEntity(pPracticeCharacter);
				}

				CCharacterCore LocalCore = pLiveCharacter->GetCore();
				pPracticeCharacter->SetCore(LocalCore);
				pPracticeCharacter->SetCoreWorld(&m_MacroPracticeWorld);
				pPracticeCharacter->m_Pos = LocalCore.m_Pos;
				pPracticeCharacter->m_PrevPos = LocalCore.m_Pos;
				pPracticeCharacter->m_PrevPrevPos = LocalCore.m_Pos;
				pPracticeCharacter->SetActiveWeapon(pLiveCharacter->GetActiveWeapon());
				pPracticeCharacter->SetAttackTick(pLiveCharacter->GetAttackTick());
				pPracticeCharacter->m_FreezeTime = pLiveCharacter->m_FreezeTime;
				pPracticeCharacter->m_FrozenLastTick = pLiveCharacter->m_FrozenLastTick;
				pPracticeCharacter->m_TeleCheckpoint = pLiveCharacter->m_TeleCheckpoint;
				pPracticeCharacter->SetTuneZone(pLiveCharacter->GetPureTuneZone());

				CNetObj_PlayerInput InactiveInput = pLiveCharacter->GetInput();
				InactiveInput.m_PlayerFlags = PLAYERFLAG_PLAYING;
				InactiveInput.m_Direction = 0;
				InactiveInput.m_Jump = 0;
				InactiveInput.m_WantedWeapon = 0;
				const bool HookActive = LocalCore.m_HookState != HOOK_IDLE && LocalCore.m_HookState != HOOK_RETRACTED;
				InactiveInput.m_Hook = HookActive || InactiveInput.m_Hook;
				if(InactiveInput.m_TargetX == 0 && InactiveInput.m_TargetY == 0)
					InactiveInput.m_TargetX = 1;
				if(InactiveInput.m_Fire & 1)
					++InactiveInput.m_Fire;
				if(InactiveInput.m_NextWeapon & 1)
					++InactiveInput.m_NextWeapon;
				if(InactiveInput.m_PrevWeapon & 1)
					++InactiveInput.m_PrevWeapon;
				InactiveInput.m_Fire &= INPUT_STATE_MASK;
				InactiveInput.m_NextWeapon &= INPUT_STATE_MASK;
				InactiveInput.m_PrevWeapon &= INPUT_STATE_MASK;
				pPracticeCharacter->SetInput(&InactiveInput);
				pPracticeCharacter->OnDirectInput(&InactiveInput);
				pPracticeCharacter->OnPredictedInput(&InactiveInput);
				pPracticeCharacter->m_IsLocal = false;
				m_aMacroPracticeSnapshotInitialized[ClientId] = true;
			}
			else if(!pPracticeCharacter && Info.m_Active)
			{
				// Snapshot fallback only when no predicted local tee is available.
				CNetObj_DDNetCharacter *pExtended = Info.m_HasExtendedData ?
									    &GameClient()->m_Snap.m_aCharacters[ClientId].m_ExtendedData :
									    nullptr;
				CNetObj_Character Character = Info.m_Cur;
				pPracticeCharacter = new CCharacter(&m_MacroPracticeWorld, ClientId, &Character, pExtended);
				if(!pPracticeCharacter)
					continue;
				m_MacroPracticeWorld.InsertEntity(pPracticeCharacter);
				pPracticeCharacter->SetCoreWorld(&m_MacroPracticeWorld);
			}

			if(pPracticeCharacter)
			{
				// Do not park the other tee when it lands: gravity, momentum,
				// hook movement and character collisions must keep simulating.
				if(!m_aMacroPracticeSnapshotInitialized[ClientId])
				{
					CNetObj_PlayerInput InactiveInput = pPracticeCharacter->GetInput();
					InactiveInput.m_PlayerFlags = PLAYERFLAG_PLAYING;
					InactiveInput.m_Direction = 0;
					InactiveInput.m_Jump = 0;
					InactiveInput.m_WantedWeapon = 0;
					const bool HookActive = pPracticeCharacter->Core()->m_HookState != HOOK_IDLE &&
								pPracticeCharacter->Core()->m_HookState != HOOK_RETRACTED;
					InactiveInput.m_Hook = HookActive || InactiveInput.m_Hook;
					if(InactiveInput.m_TargetX == 0 && InactiveInput.m_TargetY == 0)
						InactiveInput.m_TargetX = 1;
					if(InactiveInput.m_Fire & 1)
						++InactiveInput.m_Fire;
					if(InactiveInput.m_NextWeapon & 1)
						++InactiveInput.m_NextWeapon;
					if(InactiveInput.m_PrevWeapon & 1)
						++InactiveInput.m_PrevWeapon;
					InactiveInput.m_Fire &= INPUT_STATE_MASK;
					InactiveInput.m_NextWeapon &= INPUT_STATE_MASK;
					InactiveInput.m_PrevWeapon &= INPUT_STATE_MASK;
					pPracticeCharacter->SetInput(&InactiveInput);
					pPracticeCharacter->OnDirectInput(&InactiveInput);
					pPracticeCharacter->OnPredictedInput(&InactiveInput);
					m_aMacroPracticeSnapshotInitialized[ClientId] = true;
				}
				pPracticeCharacter->m_IsLocal = false;
				pPracticeCharacter->m_IsMacroPracticeParked = false;
				pPracticeCharacter->m_GameTeam = GameTeam;
				m_MacroPracticeWorld.Teams()->Team(ClientId, GameTeam);
			}
			continue;
		}

		if(!g_Config.m_ClMacroPracticeShowOthers && !m_AutoTripleflyBindActive)
		{
			if(pPracticeCharacter)
				pPracticeCharacter->Destroy();
			m_aMacroPracticeSnapshotInitialized[ClientId] = false;
			continue;
		}
		if(!Info.m_Active)
		{
			if(pPracticeCharacter)
				pPracticeCharacter->Destroy();
			m_aMacroPracticeSnapshotInitialized[ClientId] = false;
			continue;
		}

		m_MacroPracticeWorld.Teams()->Team(ClientId, GameTeam);
		if(!pPracticeCharacter)
		{
			CNetObj_Character Character = Info.m_Cur;
			CNetObj_DDNetCharacter *pExtended = Info.m_HasExtendedData ?
								    &GameClient()->m_Snap.m_aCharacters[ClientId].m_ExtendedData :
								    nullptr;
			pPracticeCharacter = new CCharacter(&m_MacroPracticeWorld, ClientId, &Character, pExtended);
			pPracticeCharacter->m_IsLocal = false;
			m_MacroPracticeWorld.InsertEntity(pPracticeCharacter);
		}

		if(!m_aMacroPracticeSnapshotInitialized[ClientId])
		{
			pPracticeCharacter->Read(&GameClient()->m_Snap.m_aCharacters[ClientId].m_Cur,
				Info.m_HasExtendedData ? &GameClient()->m_Snap.m_aCharacters[ClientId].m_ExtendedData : nullptr, false);
			CCharacterCore StaticCore = pPracticeCharacter->GetCore();
			StaticCore.m_Vel = vec2(0.0f, 0.0f);
			pPracticeCharacter->SetCore(StaticCore);
			pPracticeCharacter->ReleaseHook();
			CNetObj_PlayerInput IdleInput{};
			IdleInput.m_PlayerFlags = PLAYERFLAG_PLAYING;
			IdleInput.m_TargetX = 1;
			pPracticeCharacter->SetInput(&IdleInput);
			pPracticeCharacter->OnDirectInput(&IdleInput);
			pPracticeCharacter->OnPredictedInput(&IdleInput);
			m_aMacroPracticeSnapshotInitialized[ClientId] = true;
		}
		pPracticeCharacter->m_GameTeam = GameTeam;
		if(g_Config.m_ClMacroPracticeFreezeOthers)
		{
			const bool IsHookedInPractice = pPracticeCharacter->Core()->HookedPlayer() >= 0 ||
							!pPracticeCharacter->Core()->m_AttachedPlayers.empty();
			pPracticeCharacter->m_IsMacroPracticeParked = !IsHookedInPractice;
		}
		else
			pPracticeCharacter->m_IsMacroPracticeParked = false;
	}

	m_MacroPracticeWorld.RemoveMarkedEntities();
	m_MacroPracticeWorld.m_GameTick = PracticeTick;
	RebuildMacroPracticeHookLinks();
	UpdateMacroPracticeGhost(m_MacroPracticeWorld.GetCharacterById(m_MacroPracticeLocalId));
}

void CControls::PopulateMacroPracticeMapPickups()
{
	if(!m_MacroPracticeActive)
		return;

	CCollision *pCollision = m_MacroPracticeWorld.Collision();
	if(!pCollision)
		return;

	CGameWorld &World = m_MacroPracticeWorld;
	const int Width = pCollision->GetWidth();
	const int Height = pCollision->GetHeight();
	const int aLayers[] = {LAYER_GAME, LAYER_FRONT, LAYER_SWITCH};

	for(int LayerIndex = 0; LayerIndex < (int)std::size(aLayers); ++LayerIndex)
	{
		const int Layer = aLayers[LayerIndex];
		if((Layer == LAYER_FRONT && !pCollision->FrontLayer()) ||
			(Layer == LAYER_SWITCH && !pCollision->SwitchLayer()))
			continue;

		for(int Y = 0; Y < Height; ++Y)
		{
			for(int X = 0; X < Width; ++X)
			{
				const int Entity = pCollision->Entity(X, Y, Layer);
				CPickupData Data{};
				Data.m_Subtype = 0;
				switch(Entity)
				{
				case ENTITY_ARMOR_1: Data.m_Type = POWERUP_ARMOR; break;
				case ENTITY_HEALTH_1: Data.m_Type = POWERUP_HEALTH; break;
				case ENTITY_WEAPON_SHOTGUN:
					Data.m_Type = POWERUP_WEAPON;
					Data.m_Subtype = WEAPON_SHOTGUN;
					break;
				case ENTITY_WEAPON_GRENADE:
					Data.m_Type = POWERUP_WEAPON;
					Data.m_Subtype = WEAPON_GRENADE;
					break;
				case ENTITY_WEAPON_LASER:
					Data.m_Type = POWERUP_WEAPON;
					Data.m_Subtype = WEAPON_LASER;
					break;
				case ENTITY_POWERUP_NINJA: Data.m_Type = POWERUP_NINJA; break;
				case ENTITY_ARMOR_SHOTGUN: Data.m_Type = POWERUP_ARMOR_SHOTGUN; break;
				case ENTITY_ARMOR_GRENADE: Data.m_Type = POWERUP_ARMOR_GRENADE; break;
				case ENTITY_ARMOR_NINJA: Data.m_Type = POWERUP_ARMOR_NINJA; break;
				case ENTITY_ARMOR_LASER: Data.m_Type = POWERUP_ARMOR_LASER; break;
				default: continue;
				}

				Data.m_Pos = vec2(X * 32.0f + 16.0f, Y * 32.0f + 16.0f);
				const int MapIndex = pCollision->GetPureMapIndex(Data.m_Pos);
				Data.m_SwitchNumber = Layer == LAYER_SWITCH ? pCollision->GetSwitchNumber(MapIndex) : 0;

				bool Exists = false;
				for(CPickup *pExisting = static_cast<CPickup *>(World.FindFirst(CGameWorld::ENTTYPE_PICKUP));
					pExisting; pExisting = static_cast<CPickup *>(pExisting->TypeNext()))
				{
					if(distance(pExisting->m_Pos, Data.m_Pos) < 1.0f &&
						pExisting->Type() == Data.m_Type && pExisting->Subtype() == Data.m_Subtype &&
						pExisting->m_Number == Data.m_SwitchNumber)
					{
						Exists = true;
						break;
					}
				}
				if(Exists)
					continue;

				const int PickupId = 0x40000000 + ((Y * Width + X) * 3) + LayerIndex;
				if(World.GetEntity(PickupId, CGameWorld::ENTTYPE_PICKUP))
					continue;

				auto *pPickup = new CPickup(&World, PickupId, &Data);
				World.InsertEntity(pPickup);
			}
		}
	}
}

void CControls::PopulateMacroPracticeMapDraggers()
{
	if(!m_MacroPracticeActive)
		return;

	CCollision *pCollision = m_MacroPracticeWorld.Collision();
	if(!pCollision)
		return;

	CGameWorld &World = m_MacroPracticeWorld;
	const int Width = pCollision->GetWidth();
	const int Height = pCollision->GetHeight();
	const int aLayers[] = {LAYER_GAME, LAYER_FRONT, LAYER_SWITCH};

	for(int LayerIndex = 0; LayerIndex < (int)std::size(aLayers); ++LayerIndex)
	{
		const int Layer = aLayers[LayerIndex];
		if((Layer == LAYER_FRONT && !pCollision->FrontLayer()) ||
			(Layer == LAYER_SWITCH && !pCollision->SwitchLayer()))
			continue;

		for(int Y = 0; Y < Height; ++Y)
		{
			for(int X = 0; X < Width; ++X)
			{
				const int Entity = pCollision->Entity(X, Y, Layer);
				const bool IgnoreWalls = Entity >= ENTITY_DRAGGER_WEAK_NW && Entity <= ENTITY_DRAGGER_STRONG_NW;
				const bool IsDragger = (Entity >= ENTITY_DRAGGER_WEAK && Entity <= ENTITY_DRAGGER_STRONG) || IgnoreWalls;
				if(!IsDragger)
					continue;

				const int Strength = Entity - (IgnoreWalls ? ENTITY_DRAGGER_WEAK_NW : ENTITY_DRAGGER_WEAK) + 1;
				const vec2 Position(X * 32.0f + 16.0f, Y * 32.0f + 16.0f);
				const int MapIndex = pCollision->GetPureMapIndex(Position);
				int SwitchNumber = 0;
				if(Layer == LAYER_SWITCH)
					SwitchNumber = pCollision->GetSwitchNumber(MapIndex);

				bool Exists = false;
				for(CEntity *pEntity = World.FindFirst(CGameWorld::ENTTYPE_DRAGGER);
					pEntity; pEntity = pEntity->TypeNext())
				{
					const CDragger *pExisting = static_cast<const CDragger *>(pEntity);
					if(distance(pExisting->GetPosition(), Position) < 1.0f &&
						pExisting->GetStrength() == Strength &&
						pExisting->m_Number == SwitchNumber &&
						pExisting->IgnoresWalls() == IgnoreWalls)
					{
						Exists = true;
						break;
					}
				}
				if(Exists)
					continue;

				const int DraggerId = 0x10000000 + ((Y * Width + X) * 3) + LayerIndex;
				if(World.GetEntity(DraggerId, CGameWorld::ENTTYPE_DRAGGER))
					continue;

				CLaserData Data{};
				Data.m_From = Position;
				Data.m_To = Position;
				Data.m_Type = LASERTYPE_DRAGGER;
				Data.m_Owner = -1;
				Data.m_Subtype = ((Strength - 1) << 1) | (IgnoreWalls ? 1 : 0);
				Data.m_SwitchNumber = SwitchNumber;
				World.InsertEntity(new CDragger(&World, DraggerId, &Data));
			}
		}
	}
}
void CControls::PopulateMacroPracticeMapDoors()
{
	if(!m_MacroPracticeActive)
		return;

	CCollision *pCollision = m_MacroPracticeWorld.Collision();
	if(!pCollision)
		return;

	CGameWorld &World = m_MacroPracticeWorld;
	const int Width = pCollision->GetWidth();
	const int Height = pCollision->GetHeight();
	const int aLayers[] = {LAYER_GAME, LAYER_FRONT, LAYER_SWITCH};
	const int aSideOffsetX[] = {0, 1, 1, 1, 0, -1, -1, -1};
	const int aSideOffsetY[] = {1, 1, 0, -1, -1, -1, 0, 1};

	for(int LayerIndex = 0; LayerIndex < (int)std::size(aLayers); ++LayerIndex)
	{
		const int Layer = aLayers[LayerIndex];
		if((Layer == LAYER_FRONT && !pCollision->FrontLayer()) ||
			(Layer == LAYER_SWITCH && !pCollision->SwitchLayer()))
			continue;

		for(int Y = 0; Y < Height; ++Y)
		{
			for(int X = 0; X < Width; ++X)
			{
				if(pCollision->Entity(X, Y, Layer) != ENTITY_DOOR)
					continue;

				const vec2 DoorPos(X * 32.0f + 16.0f, Y * 32.0f + 16.0f);
				const int MapIndex = pCollision->GetPureMapIndex(DoorPos);
				const int SwitchNumber = Layer == LAYER_SWITCH ? pCollision->GetSwitchNumber(MapIndex) : 0;

				for(int Side = 0; Side < 8; ++Side)
				{
					const int SideEntity = pCollision->Entity(
						X + aSideOffsetX[Side], Y + aSideOffsetY[Side], Layer);
					if(SideEntity < ENTITY_LASER_SHORT || SideEntity > ENTITY_LASER_LONG)
						continue;

					const int DoorLength = 32 * 3 + 32 * (SideEntity - ENTITY_LASER_SHORT) * 3;
					const vec2 Direction(aSideOffsetX[Side], aSideOffsetY[Side]);
					vec2 DoorEnd;
					pCollision->IntersectNoLaser(DoorPos, DoorPos + normalize(Direction) * DoorLength, &DoorEnd, nullptr);

					CLaserData Data{};
					Data.m_From = DoorEnd;
					Data.m_To = DoorPos;
					Data.m_Type = LASERTYPE_DOOR;
					Data.m_SwitchNumber = SwitchNumber;

					const int DoorId = 0x20000000 + ((Y * Width + X) * 24) + LayerIndex * 8 + Side;
					CDoor Candidate(&World, DoorId, &Data);
					bool Exists = false;
					for(CDoor *pExisting = static_cast<CDoor *>(World.FindFirst(CGameWorld::ENTTYPE_DOOR));
						pExisting; pExisting = static_cast<CDoor *>(pExisting->TypeNext()))
					{
						if(Candidate.Match(pExisting))
						{
							Exists = true;
							break;
						}
					}
					if(Exists || World.GetEntity(DoorId, CGameWorld::ENTTYPE_DOOR))
						continue;

					World.InsertEntity(new CDoor(&World, DoorId, &Data), true);
				}
			}
		}
	}
}

bool CControls::SwitchMacroPracticeCharacter(int ClientId)
{
	if(!m_MacroPracticeActive || ClientId < 0 || ClientId >= MAX_CLIENTS)
		return false;

	CCharacter *pNewCharacter = m_MacroPracticeWorld.GetCharacterById(ClientId);
	if(!pNewCharacter)
		return false;

	if(ClientId == m_MacroPracticeLocalId)
	{
		pNewCharacter->SetCoreWorld(&m_MacroPracticeWorld);
		pNewCharacter->m_IsLocal = true;
		pNewCharacter->m_IsMacroPracticeParked = false;
		m_MacroPracticeWorld.m_LocalClientId = ClientId;
		m_MacroPracticeDummySwapPending = false;
		UpdateMacroPracticeGhost(pNewCharacter);
		return true;
	}

	CCharacter *pOldCharacter = m_MacroPracticeWorld.GetCharacterById(m_MacroPracticeLocalId);
	CNetObj_PlayerInput NewDummyInput = m_MacroPracticeDummyInput;
	if(pOldCharacter)
	{
		CNetObj_PlayerInput InactiveInput = pOldCharacter->GetInput();
		InactiveInput.m_PlayerFlags = PLAYERFLAG_PLAYING;
		InactiveInput.m_Direction = 0;
		InactiveInput.m_Jump = 0;
		InactiveInput.m_WantedWeapon = 0;
		const int HookState = pOldCharacter->Core()->m_HookState;
		InactiveInput.m_Hook = (HookState != HOOK_IDLE && HookState != HOOK_RETRACTED) || InactiveInput.m_Hook;
		if(InactiveInput.m_TargetX == 0 && InactiveInput.m_TargetY == 0)
			InactiveInput.m_TargetX = 1;
		if(InactiveInput.m_Fire & 1)
			++InactiveInput.m_Fire;
		if(InactiveInput.m_NextWeapon & 1)
			++InactiveInput.m_NextWeapon;
		if(InactiveInput.m_PrevWeapon & 1)
			++InactiveInput.m_PrevWeapon;
		InactiveInput.m_Fire &= INPUT_STATE_MASK;
		InactiveInput.m_NextWeapon &= INPUT_STATE_MASK;
		InactiveInput.m_PrevWeapon &= INPUT_STATE_MASK;
		pOldCharacter->OnPredictedInput(&InactiveInput);
		pOldCharacter->OnDirectInput(&InactiveInput);
		pOldCharacter->SetInput(&InactiveInput);
		NewDummyInput = InactiveInput;
		pOldCharacter->m_IsLocal = false;
		pOldCharacter->m_IsMacroPracticeParked = false;
	}

	// Resume the selected tee from its own preserved state and rebind its core
	// pointers to this isolated world before applying its own input.
	pNewCharacter->SetCoreWorld(&m_MacroPracticeWorld);
	CNetObj_PlayerInput SelectedInput = pNewCharacter->GetInput();
	SelectedInput.m_PlayerFlags = PLAYERFLAG_PLAYING;
	const int SelectedHookState = pNewCharacter->Core()->m_HookState;
	SelectedInput.m_Hook = (SelectedHookState != HOOK_IDLE && SelectedHookState != HOOK_RETRACTED) ||
			       SelectedInput.m_Hook;
	if(SelectedInput.m_TargetX == 0 && SelectedInput.m_TargetY == 0)
		SelectedInput.m_TargetX = 1;
	pNewCharacter->m_IsLocal = true;
	pNewCharacter->m_IsMacroPracticeParked = false;
	pNewCharacter->OnPredictedInput(&SelectedInput);
	pNewCharacter->OnDirectInput(&SelectedInput);
	pNewCharacter->SetInput(&SelectedInput);

	if(ClientId == GameClient()->m_aLocalIds[0])
		g_Config.m_ClDummy = 0;
	else if(ClientId == GameClient()->m_aLocalIds[1])
		g_Config.m_ClDummy = 1;
	const int SelectedConnection = std::clamp(g_Config.m_ClDummy, 0, NUM_DUMMIES - 1);
	const int InactiveConnection = 1 - SelectedConnection;
	m_aMousePos[SelectedConnection] = vec2((float)SelectedInput.m_TargetX, (float)SelectedInput.m_TargetY);
	m_aMousePos[InactiveConnection] = vec2((float)NewDummyInput.m_TargetX, (float)NewDummyInput.m_TargetY);
	m_aMousePosOnAction[SelectedConnection] = vec2(0.0f, 0.0f);
	m_aMousePosOnAction[InactiveConnection] = vec2(0.0f, 0.0f);
	m_MacroPracticeLocalId = ClientId;
	m_MacroPracticeWorld.m_LocalClientId = ClientId;
	m_MacroPracticeLastServerTick = Client()->PredGameTick(g_Config.m_ClDummy);
	// Switching the active tee is not a new timeline: preserve the
	// fractional tick already accumulated so the swap cannot stall playback.
	// Keep the fractional clock and queued input edges across a tee swap.
	// Clearing them here made short taps disappear during recording/playback.
	m_MacroPracticeDummySwapPending = false;
	m_MacroPracticeInput = SelectedInput;
	m_MacroPracticeDummyInput = NewDummyInput;
	if(m_MacroPracticeDummyInput.m_TargetX == 0 && m_MacroPracticeDummyInput.m_TargetY == 0)
		m_MacroPracticeDummyInput.m_TargetX = 1;
	m_MacroPracticeDirectionLeft = SelectedInput.m_Direction < 0;
	m_MacroPracticeDirectionRight = SelectedInput.m_Direction > 0;
	m_MacroPracticeFireCounter = SelectedInput.m_Fire & INPUT_STATE_MASK;
	m_MacroPracticeFirePressed = (SelectedInput.m_Fire & 1) != 0;
	m_MacroPracticeNextWeaponPressed = (SelectedInput.m_NextWeapon & 1) != 0;
	m_MacroPracticePrevWeaponPressed = (SelectedInput.m_PrevWeapon & 1) != 0;
	RebuildMacroPracticeHookLinks();
	UpdateMacroPracticeGhost(pNewCharacter);
	return true;
}

bool CControls::RestoreMacroPracticeFrame(int Index)
{
	if(!m_MacroPracticeActive || Index < 0 || Index >= (int)m_vMacroFrames.size())
		return false;

	const SMacroFrame &Frame = m_vMacroFrames[Index];
	if(!Frame.m_HasCoordinates)
		return false;

	// Saved files identify the main/dummy connection, not a temporary server id.
	int PrimaryConnection = MacroConnectionFromStoredClientId(Frame.m_ClientId);
	if(PrimaryConnection < 0)
		PrimaryConnection = g_Config.m_ClDummy;
	PrimaryConnection = std::clamp(PrimaryConnection, 0, NUM_DUMMIES - 1);
	int PrimaryClientId = GameClient()->m_aLocalIds[PrimaryConnection];
	if(PrimaryClientId < 0 || PrimaryClientId >= MAX_CLIENTS)
		PrimaryClientId = m_MacroPracticeLocalId;
	if(PrimaryClientId < 0 || PrimaryClientId >= MAX_CLIENTS)
		return false;

	PopulateMacroPracticeWorld();
	CCharacter *pPrimary = m_MacroPracticeWorld.GetCharacterById(PrimaryClientId);
	if(!pPrimary)
	{
		// If the server assigned new client ids since recording, rebuild the
		// missing tee from the saved character snapshot.
		CNetObj_Character SavedCharacter = Frame.m_Character;
		pPrimary = new CCharacter(&m_MacroPracticeWorld, PrimaryClientId, &SavedCharacter, nullptr);
		if(!pPrimary)
			return false;
		m_MacroPracticeWorld.InsertEntity(pPrimary);
	}
	if(PrimaryClientId != m_MacroPracticeLocalId && !SwitchMacroPracticeCharacter(PrimaryClientId))
		return false;
	pPrimary = m_MacroPracticeWorld.GetCharacterById(PrimaryClientId);
	if(!pPrimary)
		return false;
	pPrimary->m_IsLocal = true;
	CCharacterCore Core = pPrimary->GetCore();
	Core.Read(&Frame.m_Core);
	if(Frame.m_HasWeaponInventoryState)
	{
		for(int Weapon = 0; Weapon < NUM_WEAPONS; ++Weapon)
		{
			Core.m_aWeapons[Weapon].m_Got = Frame.m_aWeaponGot[Weapon] != 0;
			Core.m_aWeapons[Weapon].m_Ammo = Frame.m_aWeaponAmmo[Weapon];
		}
	}
	else if(Frame.m_HasDDNetState)
	{
		for(int Weapon = 0; Weapon < NUM_WEAPONS; ++Weapon)
			Core.m_aWeapons[Weapon].m_Ammo = Frame.m_aWeaponAmmo[Weapon];
	}
	pPrimary->SetCore(Core);
	pPrimary->m_Pos = Core.m_Pos;
	pPrimary->m_PrevPos = Core.m_Pos;
	pPrimary->m_PrevPrevPos = Core.m_Pos;
	pPrimary->SetActiveWeapon(Frame.m_Weapon);
	pPrimary->SetAttackTick(Frame.m_AttackTick);
	pPrimary->m_FreezeTime = Frame.m_FreezeTime;
	pPrimary->m_FrozenLastTick = Frame.m_FrozenLastTick != 0;
	pPrimary->SetInput(&Frame.m_Input);
	pPrimary->ResetInputState(&Frame.m_Input);

	// Restore the second local tee from the same historical frame. It must not
	// remain at its present-day position when the macro is rewound or sought.
	if(Frame.m_SecondaryHasState)
	{
		int SecondaryConnection = MacroConnectionFromStoredClientId(Frame.m_SecondaryClientId);
		if(SecondaryConnection < 0 || SecondaryConnection == PrimaryConnection)
			SecondaryConnection = 1 - PrimaryConnection;
		const int SecondaryClientId = GameClient()->m_aLocalIds[SecondaryConnection];
		if(SecondaryClientId >= 0 && SecondaryClientId < MAX_CLIENTS && SecondaryClientId != PrimaryClientId)
		{
			CCharacter *pSecondary = m_MacroPracticeWorld.GetCharacterById(SecondaryClientId);
			if(!pSecondary)
			{
				CNetObj_Character SavedSecondary{};
				static_cast<CNetObj_CharacterCore &>(SavedSecondary) = Frame.m_SecondaryCore;
				SavedSecondary.m_Weapon = Frame.m_SecondaryWeapon;
				SavedSecondary.m_AttackTick = Frame.m_SecondaryAttackTick;
				SavedSecondary.m_Tick = Frame.m_Tick;
				pSecondary = new CCharacter(&m_MacroPracticeWorld, SecondaryClientId, &SavedSecondary, nullptr);
				if(!pSecondary)
					return false;
				pSecondary->m_IsLocal = false;
				m_MacroPracticeWorld.Teams()->Team(SecondaryClientId, m_MacroPracticeWorld.Teams()->Team(PrimaryClientId));
				m_MacroPracticeWorld.InsertEntity(pSecondary);
			}

			CCharacterCore SecondaryCore = pSecondary->GetCore();
			SecondaryCore.Read(&Frame.m_SecondaryCore);
			for(int Weapon = 0; Weapon < NUM_WEAPONS; ++Weapon)
			{
				SecondaryCore.m_aWeapons[Weapon].m_Got = Frame.m_aSecondaryWeaponGot[Weapon] != 0;
				SecondaryCore.m_aWeapons[Weapon].m_Ammo = Frame.m_aSecondaryWeaponAmmo[Weapon];
			}
			pSecondary->SetCore(SecondaryCore);
			pSecondary->m_Pos = SecondaryCore.m_Pos;
			pSecondary->m_PrevPos = SecondaryCore.m_Pos;
			pSecondary->m_PrevPrevPos = SecondaryCore.m_Pos;
			pSecondary->SetActiveWeapon(Frame.m_SecondaryWeapon);
			pSecondary->SetAttackTick(Frame.m_SecondaryAttackTick);
			pSecondary->m_FreezeTime = Frame.m_SecondaryFreezeTime;
			pSecondary->m_FrozenLastTick = Frame.m_SecondaryFrozenLastTick != 0;
			pSecondary->m_IsLocal = false;
			pSecondary->SetInput(&Frame.m_SecondaryInput);
			pSecondary->ResetInputState(&Frame.m_SecondaryInput);
			pSecondary->m_IsMacroPracticeParked = false;
		}
	}

	m_MacroPracticeWorld.m_GameTick = Frame.m_Tick;
	m_MacroPracticeTick = Frame.m_Tick;
	m_MacroPracticeInput = Frame.m_Input;
	m_MacroPracticeDirectionLeft = Frame.m_Input.m_Direction < 0;
	m_MacroPracticeDirectionRight = Frame.m_Input.m_Direction > 0;
	m_MacroPracticeFireCounter = Frame.m_Input.m_Fire & INPUT_STATE_MASK;
	m_MacroPracticePendingFireTransitions = 0;
	m_MacroPracticePendingNextWeaponTransitions = 0;
	m_MacroPracticePendingPrevWeaponTransitions = 0;
	m_MacroPracticePendingWantedWeapon = 0;
	m_MacroPracticePendingJump = false;
	m_MacroPracticePendingHook = false;
	m_MacroPracticePendingDirectionLeft = false;
	m_MacroPracticePendingDirectionRight = false;

	m_MacroPlaybackIndex = (std::size_t)Index + 1;
	m_MacroDisplayedTick = Index + 1;
	m_MacroPracticeLastUpdateTime = time_get();
	m_MacroPracticeAccumulator = 0;
	m_MacroPracticePhysicsRemainder = 0;
	m_MacroPracticeWaiting = false;
	UpdateMacroPracticeGhost(pPrimary);
	return true;
}

void CControls::SimulateMacroPracticeTick(const CNetObj_PlayerInput &LiveInput, const CNetObj_PlayerInput &DummyInput)
{
	if(!m_MacroPracticeActive)
		return;

	CCharacter *pCharacter = m_MacroPracticeWorld.GetCharacterById(m_MacroPracticeLocalId);
	if(!pCharacter)
	{
		GameClient()->Echo("Тренировочный тии потерян. Тренировка остановлена.");
		StopMacroPractice();
		return;
	}

	CNetObj_PlayerInput TickInput = LiveInput;
	TickInput.m_PlayerFlags = PLAYERFLAG_PLAYING;
	bool ReplayRecordedFrame = false;
	bool ReplayInputSwap = false;
	const SMacroFrame *pReplayFrame = nullptr;

	if(m_MacroPlaying)
	{
		if(m_MacroPlaybackIndex >= m_vMacroFrames.size())
		{
			if(g_Config.m_ClMacroLoop && !m_vMacroFrames.empty())
			{
				if(!RebuildMacroWorldToPosition(m_MacroStartFrameIndex))
				{
					m_MacroPlaying = false;
					GameClient()->Echo("Не удалось повторить макрос: не удалось восстановить FP-мир.");
				}
				return;
			}
			m_MacroPlaying = false;
			m_MacroPlaybackPaused = false;
			m_MacroPlaybackOwnsPractice = false;
			m_MacroPracticeWaiting = false;
			m_MacroPracticeInput = {};
			m_MacroPracticeInput.m_PlayerFlags = PLAYERFLAG_PLAYING;
			m_MacroPracticeInput.m_TargetX = 1;
			m_MacroPracticeDirectionLeft = false;
			m_MacroPracticeDirectionRight = false;
			CNetObj_PlayerInput IdleInput{};
			IdleInput.m_PlayerFlags = PLAYERFLAG_PLAYING;
			IdleInput.m_TargetX = 1;
			pCharacter->OnPredictedInput(&IdleInput);
			pCharacter->OnDirectInput(&IdleInput);
			pCharacter->SetInput(&IdleInput);
			GameClient()->Echo("Макрос завершён. FP-мир остался на последней позиции — можешь продолжать вручную.");
			return;
		}
		const SMacroFrame &Frame = m_vMacroFrames[m_MacroPlaybackIndex];
		pReplayFrame = &Frame;
		const int FrameConnection = MacroConnectionFromStoredClientId(Frame.m_ClientId);
		const int SecondaryFrameConnection = MacroConnectionFromStoredClientId(Frame.m_SecondaryClientId);
		if(FrameConnection >= 0 && !m_MacroPlaybackManualDummyOverride)
			m_aShowHookColl[FrameConnection] = Frame.m_ShowHookColl;
		const int PlaybackConnection = FrameConnection >= 0 ?
						       (FrameConnection ^ (m_MacroPlaybackManualDummyOverride ? m_MacroPlaybackDummySwapOffset : 0)) :
						       g_Config.m_ClDummy;
		const int MappedSecondaryConnection = SecondaryFrameConnection >= 0 ?
							      (SecondaryFrameConnection ^ (m_MacroPlaybackManualDummyOverride ? m_MacroPlaybackDummySwapOffset : 0)) :
							      -1;
		ReplayInputSwap = MappedSecondaryConnection >= 0 && PlaybackConnection == MappedSecondaryConnection;
		const int FrameClientId = PlaybackConnection >= 0 ? GameClient()->m_aLocalIds[PlaybackConnection] : m_MacroPracticeLocalId;
		if(FrameClientId >= 0 && FrameClientId != m_MacroPracticeLocalId &&
			!SwitchMacroPracticeCharacter(FrameClientId))
		{
			GameClient()->Echo("Не удалось переключить тренировочного тии по записи макроса.");
			StopMacroRecording();
			return;
		}
		pCharacter = m_MacroPracticeWorld.GetCharacterById(m_MacroPracticeLocalId);
		if(!pCharacter)
		{
			GameClient()->Echo("Тренировочный тии из макроса не найден.");
			StopMacroRecording();
			return;
		}

		// Each frame is input only. The next local DDNet physics tick
		// calculates position, velocity and collisions without coordinate teleports.
		m_MacroPracticeWaiting = false;
		TickInput = ReplayInputSwap ? Frame.m_SecondaryInput : Frame.m_Input;
		TickInput.m_PlayerFlags = PLAYERFLAG_PLAYING;

		// Manual input replaces only the action that the player has touched.
		const int MacroDummy = g_Config.m_ClDummy;
		TickInput.m_Fire = (TickInput.m_Fire + m_aMacroLiveFireOffset[MacroDummy]) & INPUT_STATE_MASK;
		TickInput.m_NextWeapon = (TickInput.m_NextWeapon + m_aMacroLiveNextWeaponOffset[MacroDummy]) & INPUT_STATE_MASK;
		TickInput.m_PrevWeapon = (TickInput.m_PrevWeapon + m_aMacroLivePrevWeaponOffset[MacroDummy]) & INPUT_STATE_MASK;
		if(m_aMacroManualDirectionActive[MacroDummy])
			TickInput.m_Direction = m_MacroPracticeDirectionLeft == m_MacroPracticeDirectionRight ? 0 :
														(m_MacroPracticeDirectionLeft ? -1 : 1);
		if(m_aMacroManualJumpActive[MacroDummy])
			TickInput.m_Jump = m_MacroPracticeInput.m_Jump;
		if(m_aMacroManualHookActive[MacroDummy])
			TickInput.m_Hook = m_MacroPracticeInput.m_Hook;
		if(m_aMacroManualAimActive[MacroDummy])
		{
			TickInput.m_TargetX = LiveInput.m_TargetX;
			TickInput.m_TargetY = LiveInput.m_TargetY;
		}
		if(m_aMacroPlaybackWeaponOverride[MacroDummy] > 0)
			TickInput.m_WantedWeapon = m_aMacroPlaybackWeaponOverride[MacroDummy];
		ReplayRecordedFrame = true;
	}

	if(!ReplayRecordedFrame)
	{
		// Preserve short movement/jump/hook taps at both slow and normal recording rates.
		if(TickInput.m_Direction == 0)
		{
			if(m_MacroPracticePendingDirectionLeft && !m_MacroPracticePendingDirectionRight)
				TickInput.m_Direction = -1;
			else if(!m_MacroPracticePendingDirectionLeft && m_MacroPracticePendingDirectionRight)
				TickInput.m_Direction = 1;
		}
		m_MacroPracticePendingDirectionLeft = false;
		m_MacroPracticePendingDirectionRight = false;

		if(m_MacroPracticePendingJump)
		{
			TickInput.m_Jump = 1;
			m_MacroPracticePendingJump = false;
		}
		if(m_MacroPracticePendingHook)
		{
			TickInput.m_Hook = 1;
			m_MacroPracticePendingHook = false;
		}
		if(m_MacroPracticePendingWantedWeapon > 0)
		{
			TickInput.m_WantedWeapon = m_MacroPracticePendingWantedWeapon;
			m_MacroPracticePendingWantedWeapon = 0;
		}
	}

	if(!ReplayRecordedFrame)
	{
		if(m_MacroPracticePendingFireTransitions > 0)
		{
			const int NextFire = (m_MacroPracticeFireCounter + 1) & INPUT_STATE_MASK;
			TickInput.m_Fire = NextFire;
			m_MacroPracticeFireCounter = NextFire;
			--m_MacroPracticePendingFireTransitions;
		}
		else
		{
			// Keep a held fire pressed, or release it on the first simulated
			// tick after the physical key was released.
			const int WantedFireState = LiveInput.m_Fire & 1;
			if((m_MacroPracticeFireCounter & 1) != WantedFireState)
				m_MacroPracticeFireCounter = (m_MacroPracticeFireCounter + 1) & INPUT_STATE_MASK;
			TickInput.m_Fire = m_MacroPracticeFireCounter;
		}
	}

	const int RecordedConnection = m_MacroPracticeLocalId == GameClient()->m_aLocalIds[1] ? 1 : 0;
	SMacroFrame NewFrame;

	if(m_MacroRecording)
	{
		NewFrame.m_Input = TickInput;
		NewFrame.m_ShowHookColl = m_aShowHookColl[RecordedConnection] != 0;
		pCharacter->Core()->Write(&NewFrame.m_PreCore);
		NewFrame.m_PreWeapon = pCharacter->GetActiveWeapon();
		for(int Weapon = 0; Weapon < NUM_WEAPONS; ++Weapon)
			NewFrame.m_aPreWeaponAmmo[Weapon] = pCharacter->Core()->m_aWeapons[Weapon].m_Ammo;
		NewFrame.m_PreFreezeTime = pCharacter->m_FreezeTime;
		NewFrame.m_PreFrozenLastTick = pCharacter->m_FrozenLastTick ? 1 : 0;
		NewFrame.m_PreAttackTick = pCharacter->GetAttackTick();
		NewFrame.m_HasDDNetState = 1;
		const CCharacterCore &PreCore = *pCharacter->Core();
		CNetObj_DDNetCharacter &DDNet = NewFrame.m_PreDDNetCharacter;
		DDNet = {};
		if(PreCore.m_Solo)
			DDNet.m_Flags |= CHARACTERFLAG_SOLO;
		if(PreCore.m_Jetpack)
			DDNet.m_Flags |= CHARACTERFLAG_JETPACK;
		if(PreCore.m_CollisionDisabled)
			DDNet.m_Flags |= CHARACTERFLAG_COLLISION_DISABLED;
		if(PreCore.m_EndlessHook)
			DDNet.m_Flags |= CHARACTERFLAG_ENDLESS_HOOK;
		if(PreCore.m_EndlessJump)
			DDNet.m_Flags |= CHARACTERFLAG_ENDLESS_JUMP;
		if(PreCore.m_Super)
			DDNet.m_Flags |= CHARACTERFLAG_SUPER;
		if(PreCore.m_Invincible)
			DDNet.m_Flags |= CHARACTERFLAG_INVINCIBLE;
		if(PreCore.m_HammerHitDisabled)
			DDNet.m_Flags |= CHARACTERFLAG_HAMMER_HIT_DISABLED;
		if(PreCore.m_ShotgunHitDisabled)
			DDNet.m_Flags |= CHARACTERFLAG_SHOTGUN_HIT_DISABLED;
		if(PreCore.m_GrenadeHitDisabled)
			DDNet.m_Flags |= CHARACTERFLAG_GRENADE_HIT_DISABLED;
		if(PreCore.m_LaserHitDisabled)
			DDNet.m_Flags |= CHARACTERFLAG_LASER_HIT_DISABLED;
		if(PreCore.m_HookHitDisabled)
			DDNet.m_Flags |= CHARACTERFLAG_HOOK_HIT_DISABLED;
		if(PreCore.m_HasTelegunGun)
			DDNet.m_Flags |= CHARACTERFLAG_TELEGUN_GUN;
		if(PreCore.m_HasTelegunGrenade)
			DDNet.m_Flags |= CHARACTERFLAG_TELEGUN_GRENADE;
		if(PreCore.m_HasTelegunLaser)
			DDNet.m_Flags |= CHARACTERFLAG_TELEGUN_LASER;
		if(PreCore.m_LiveFrozen)
			DDNet.m_Flags |= CHARACTERFLAG_MOVEMENTS_DISABLED;
		if(PreCore.m_IsInFreeze)
			DDNet.m_Flags |= CHARACTERFLAG_IN_FREEZE;
		if(PreCore.m_aWeapons[WEAPON_HAMMER].m_Got)
			DDNet.m_Flags |= CHARACTERFLAG_WEAPON_HAMMER;
		if(PreCore.m_aWeapons[WEAPON_GUN].m_Got)
			DDNet.m_Flags |= CHARACTERFLAG_WEAPON_GUN;
		if(PreCore.m_aWeapons[WEAPON_SHOTGUN].m_Got)
			DDNet.m_Flags |= CHARACTERFLAG_WEAPON_SHOTGUN;
		if(PreCore.m_aWeapons[WEAPON_GRENADE].m_Got)
			DDNet.m_Flags |= CHARACTERFLAG_WEAPON_GRENADE;
		if(PreCore.m_aWeapons[WEAPON_LASER].m_Got)
			DDNet.m_Flags |= CHARACTERFLAG_WEAPON_LASER;
		if(PreCore.m_aWeapons[WEAPON_NINJA].m_Got)
			DDNet.m_Flags |= CHARACTERFLAG_WEAPON_NINJA;
		DDNet.m_FreezeEnd = PreCore.m_DeepFrozen ? -1 : PreCore.m_FreezeEnd;
		DDNet.m_Jumps = PreCore.m_Jumps;
		DDNet.m_TeleCheckpoint = pCharacter->m_TeleCheckpoint;
		DDNet.m_StrongWeakId = pCharacter->GetStrongWeakId();
		DDNet.m_JumpedTotal = PreCore.m_JumpedTotal;
		DDNet.m_NinjaActivationTick = PreCore.m_Ninja.m_ActivationTick;
		DDNet.m_FreezeStart = PreCore.m_FreezeStart;
		DDNet.m_TargetX = PreCore.m_Input.m_TargetX;
		DDNet.m_TargetY = PreCore.m_Input.m_TargetY;
		DDNet.m_TuneZoneOverride = pCharacter->GetTuneZoneOverride();
		NewFrame.m_HasCoordinates = 1;

		NewFrame.m_ClientId = -2 - RecordedConnection;
	}

	// Keep a fixed copy of the preview endpoint for each FP shot.
	if((TickInput.m_Fire & 1) && !(pCharacter->GetInput().m_Fire & 1))
		RegisterMacroTrajectoryShot(m_MacroPracticeWorld, pCharacter, TickInput);

	// Apply the selected input only to the controlled practice tee. The other
	// local tee receives an idle input; it is still simulated so interactions,
	// momentum and map objects are reproduced when the timeline is rebuilt.
	pCharacter->OnPredictedInput(&TickInput);
	pCharacter->OnDirectInput(&TickInput);

	const int OwnId0 = GameClient()->m_aLocalIds[0];
	const int OwnId1 = GameClient()->m_aLocalIds[1];
	const int OtherLocalId = OwnId0 == m_MacroPracticeLocalId ? OwnId1 : OwnId0;
	CCharacter *pPracticeOther = m_MacroPracticeWorld.GetCharacterById(OtherLocalId);
	const bool HasPrivateDummyInput = m_AutoTripleflyBindActive ||
					  (!m_MacroPlaying && m_MacroPracticeDummyEnabled) ||
					  m_MacroPracticeFlyHeld || m_MacroPracticeFlyReleasePending;
	const bool PracticeTripleflyHammer = m_AutoTripleflyBindActive && m_TripleflyHammerBeforeHook &&
					     DummyInput.m_WantedWeapon == WEAPON_HAMMER + 1 && (DummyInput.m_Fire & 1);
	if(pPracticeOther && pPracticeOther != pCharacter)
	{
		if(ReplayRecordedFrame && pReplayFrame && pReplayFrame->m_SecondaryHasState &&
			!m_MacroPracticeFlyHeld && !m_MacroPracticeFlyReleasePending)
		{
			CNetObj_PlayerInput OtherInput = ReplayInputSwap ? pReplayFrame->m_Input : pReplayFrame->m_SecondaryInput;
			OtherInput.m_PlayerFlags = PLAYERFLAG_PLAYING;
			if(OtherInput.m_TargetX == 0 && OtherInput.m_TargetY == 0)
				OtherInput.m_TargetX = 1;
			// Recorded dual-tee frames include the second tee's physics even with
			// neutral input: gravity, momentum, hooks and map interactions continue.
			pPracticeOther->m_IsMacroPracticeParked = false;
			pPracticeOther->OnPredictedInput(&OtherInput);
			pPracticeOther->OnDirectInput(&OtherInput);
		}
		else if(HasPrivateDummyInput)
		{
			CNetObj_PlayerInput OtherInput = DummyInput;
			OtherInput.m_PlayerFlags = PLAYERFLAG_PLAYING;
			pPracticeOther->OnPredictedInput(&OtherInput);
			pPracticeOther->OnDirectInput(&OtherInput);
		}
		// No dummy controller is active: leave this tee's last input untouched.
		// This is important after a swap, because clearing it here would release
		// a hook one physics tick after the swap and drop the other tee.
	}

	// Every recorded frame is one DDNet server physics tick. Keep the private
	// simulation at exactly 50 Hz; render-frame timing never changes its clock.
	const int SimulationRate = SERVER_TICK_SPEED;
	m_MacroPracticePhysicsInputRate = SimulationRate;
	m_MacroPracticePhysicsRemainder = 0;
	++m_MacroPracticeWorld.m_GameTick;
	m_MacroPracticeWorld.Tick();
	if(PracticeTripleflyHammer)
		OnTripleflyHammerPacketSent();
	++m_MacroPracticeTick;
	if(m_MacroPracticeFlyReleasePending)
		m_MacroPracticeFlyReleasePending = false;

	pCharacter = m_MacroPracticeWorld.GetCharacterById(m_MacroPracticeLocalId);
	if(!pCharacter)
	{
		GameClient()->Echo("Тренировочный тии исчез");
		StopMacroPractice();
		return;
	}

	if(m_MacroRecording)
	{
		pCharacter->Core()->Write(&NewFrame.m_Core);
		NewFrame.m_Weapon = pCharacter->GetActiveWeapon();
		NewFrame.m_AttackTick = pCharacter->GetAttackTick();
		NewFrame.m_Tick = m_MacroPracticeTick;
		NewFrame.m_FreezeTime = pCharacter->m_FreezeTime;
		NewFrame.m_FrozenLastTick = pCharacter->m_FrozenLastTick ? 1 : 0;
		NewFrame.m_HasWeaponInventoryState = 1;
		for(int Weapon = 0; Weapon < NUM_WEAPONS; ++Weapon)
		{
			NewFrame.m_aWeaponGot[Weapon] = pCharacter->Core()->m_aWeapons[Weapon].m_Got ? 1 : 0;
			NewFrame.m_aWeaponAmmo[Weapon] = pCharacter->Core()->m_aWeapons[Weapon].m_Ammo;
		}
		static_cast<CNetObj_CharacterCore &>(NewFrame.m_Character) = NewFrame.m_Core;
		NewFrame.m_Character.m_Weapon = NewFrame.m_Weapon;
		NewFrame.m_Character.m_AttackTick = NewFrame.m_AttackTick;
		NewFrame.m_Character.m_Tick = NewFrame.m_Tick;

		if(CCharacter *pSecondary = m_MacroPracticeWorld.GetCharacterById(OtherLocalId))
		{
			NewFrame.m_SecondaryHasState = 1;
			NewFrame.m_SecondaryClientId = -2 - (1 - RecordedConnection);
			pSecondary->Core()->Write(&NewFrame.m_SecondaryCore);
			NewFrame.m_SecondaryInput = pSecondary->GetInput();
			NewFrame.m_SecondaryWeapon = pSecondary->GetActiveWeapon();
			NewFrame.m_SecondaryAttackTick = pSecondary->GetAttackTick();
			NewFrame.m_SecondaryFreezeTime = pSecondary->m_FreezeTime;
			NewFrame.m_SecondaryFrozenLastTick = pSecondary->m_FrozenLastTick ? 1 : 0;
			for(int Weapon = 0; Weapon < NUM_WEAPONS; ++Weapon)
			{
				NewFrame.m_aSecondaryWeaponGot[Weapon] = pSecondary->Core()->m_aWeapons[Weapon].m_Got ? 1 : 0;
				NewFrame.m_aSecondaryWeaponAmmo[Weapon] = pSecondary->Core()->m_aWeapons[Weapon].m_Ammo;
			}
		}
		m_vMacroFrames.push_back(NewFrame);
		// Each completed private-world physics step contributes exactly one
		// logical macro tick, irrespective of render-frame timing.
		++m_MacroRecordingElapsedTicks;
		// The input sample for this frame was captured at the preceding completed
		// simulation boundary. Keep frame and input timestamps on that same tick.
		m_vMacroFrameTicks.push_back(MacroRecordingTick(m_MacroRecordingElapsedTicks - 1));
		if(m_vMacroFrames.size() >= MACRO_MAX_RECORDING_FRAMES)
		{
			GameClient()->Echo("Запись достигла ограничения в 5000 тиков. Макрос сохраняется.");
			StopMacroRecording();
			return;
		}
	}
	else if(m_MacroPlaying && ReplayRecordedFrame)
	{
		const int PlayedFrameIndex = (int)m_MacroPlaybackIndex;
		++m_MacroPlaybackIndex;
		m_MacroDisplayedTick = PlayedFrameIndex + 1;
		if(m_MacroStopAtTickArmed && m_MacroDisplayedTick >= g_Config.m_ClMacroStopTick)
		{
			m_MacroStopAtTickArmed = false;
			m_MacroPlaying = false;
			m_MacroPlaybackPaused = false;
			m_MacroPracticeInput = {};
			m_MacroPracticeInput.m_PlayerFlags = PLAYERFLAG_PLAYING;
			m_MacroPracticeInput.m_TargetX = 1;
			m_MacroPracticeDirectionLeft = false;
			m_MacroPracticeDirectionRight = false;
			GameClient()->Echo("Макрос остановлен на выбранном тике. FP-мир оставлен для ручной игры.");
		}
	}
	UpdateMacroPracticeGhost(pCharacter);
	if(m_MacroRangeEditActive && (int)m_vMacroFrames.size() >= m_MacroRangeEditEndIndex)
	{
		FinishMacroRangeEdit();
		return;
	}
}

bool CControls::StartMacroRecording(const char *pName)
{
	if(m_MacroRecording || m_MacroPlaying || m_MacroPlaybackLive)
	{
		GameClient()->Echo("Сначала останови текущее воспроизведение или запись.");
		return false;
	}

	char aName[96];
	if(pName && pName[0])
		str_copy(aName, pName);
	else
	{
		std::vector<SMacroInfo> vMacros;
		GetMacroList(vMacros);
		for(int Suffix = 1; Suffix < 100000; ++Suffix)
		{
			str_format(aName, sizeof(aName), "Макрос_%03d", Suffix);
			const bool Exists = std::any_of(vMacros.begin(), vMacros.end(), [&](const SMacroInfo &Info) {
				return str_comp(Info.m_aName, aName) == 0;
			});
			if(!Exists)
				break;
		}
	}

	char aPath[160];
	if(!MacroFilePath(aName, aPath, sizeof(aPath)))
	{
		GameClient()->Echo("Название макроса содержит недопустимые символы.");
		return false;
	}
	IOHANDLE ExistingFile = Storage()->OpenFile(aPath, IOFLAG_READ, IStorage::TYPE_SAVE);
	const bool ReplacingExistingMacro = ExistingFile != nullptr;
	if(ExistingFile)
		io_close(ExistingFile);
	if(IsMacroPinned(aName))
	{
		GameClient()->Echo("Этот макрос закреплён ⭐. Сначала сними закрепление, чтобы перезаписать его.");
		return false;
	}
	if(strchr(aName, '/'))
	{
		char aFolder[48];
		const char *pSlash = strchr(aName, '/');
		const size_t FolderLength = pSlash ? (size_t)(pSlash - aName) : 0;
		if(FolderLength == 0 || FolderLength >= sizeof(aFolder))
			return false;
		mem_copy(aFolder, aName, FolderLength);
		aFolder[FolderLength] = '\0';
		if(!CreateMacroFolder(aFolder))
		{
			GameClient()->Echo("Не удалось открыть папку макросов.");
			return false;
		}
	}
	if(!StartMacroPractice())
		return false;

	m_vMacroFrames.clear();
	m_vMacroFrameTicks.clear();
	m_vMacroEvents.clear();
	for(auto &vSamples : m_avMacroInputSamples)
	{
		vSamples.clear();
		vSamples.reserve(1024);
	}
	m_vMacroFrames.reserve(MACRO_MAX_RECORDING_FRAMES);
	m_vMacroFrameTicks.reserve(MACRO_MAX_RECORDING_FRAMES);
	m_MacroRecordingStartTime = time_get();
	m_MacroRecordingElapsedTicks = 0;
	m_MacroRecordingTimeBaseTick = 0;
	str_copy(m_aRecordingMacroName, aName);
	// Recording follows the selected source rate; playback starts at 50 Hz.
	m_MacroRecordingRate = MacroPracticeRate();
	m_MacroPlaybackRate = SERVER_TICK_SPEED;
	m_MacroPracticeWorld.SetGameTickSpeed(SERVER_TICK_SPEED);
	m_MacroRecording = true;
	m_MacroRecordingPaused = false;
	m_MacroPlaying = false;
	RecordMacroInputSample(m_MacroPracticeInput);
	m_MacroPlaybackLive = false;
	m_MacroPlaybackStartPending = false;
	m_MacroPlaybackPaused = false;
	if(ReplacingExistingMacro)
		GameClient()->Echo("Макрос с таким именем будет заменён после сохранения новой записи.");
	m_MacroPlaybackIndex = 0;
	m_MacroDisplayedTick = 0;
	m_MacroPracticeAccumulator = 0;
	m_MacroPracticePhysicsRemainder = 0;
	m_MacroPracticeLastServerTick = Client()->PredGameTick(g_Config.m_ClDummy);
	m_MacroPracticeLastUpdateTime = time_get();
	GameClient()->Echo(Localize("Запись началась."));
	return true;
}

bool CControls::ContinueMacroRecording(const char *pName)
{
	if(!pName || !pName[0] || m_MacroRecording || m_MacroPlaying || m_MacroPlaybackLive)
		return false;
	if(IsMacroPinned(pName))
	{
		GameClient()->Echo("Этот макрос закреплён. Сними звезду, чтобы продолжить запись.");
		return false;
	}
	if(!PlayMacro(pName))
		return false;

	// PlayMacro loads and validates the complete file. Stop live playback but
	// keep the loaded frames and timestamp/input streams in memory.
	StopMacroRecording();
	if(m_vMacroFrames.empty() || !StartMacroPractice())
		return false;

	const SMacroFrame &FirstFrame = m_vMacroFrames.front();
	if(!FirstFrame.m_HasCoordinates)
	{
		StopMacroPractice();
		GameClient()->Echo("Нельзя продолжить: у первого тика макроса нет координат.");
		return false;
	}

	CCharacter *pCharacter = m_MacroPracticeWorld.GetCharacterById(m_MacroPracticeLocalId);
	if(!pCharacter)
	{
		StopMacroPractice();
		GameClient()->Echo("Не найден персонаж для продолжения макроса.");
		return false;
	}

	CCharacterCore StartCore = pCharacter->GetCore();
	StartCore.Read(&FirstFrame.m_PreCore);
	for(int Weapon = 0; Weapon < NUM_WEAPONS; ++Weapon)
		StartCore.m_aWeapons[Weapon].m_Ammo = FirstFrame.m_aPreWeaponAmmo[Weapon];
	pCharacter->SetCore(StartCore);
	pCharacter->SetCoreWorld(&m_MacroPracticeWorld);
	pCharacter->m_Pos = StartCore.m_Pos;
	pCharacter->m_PrevPos = StartCore.m_Pos;
	pCharacter->m_PrevPrevPos = StartCore.m_Pos;
	pCharacter->SetActiveWeapon(FirstFrame.m_PreWeapon);
	pCharacter->SetAttackTick(FirstFrame.m_PreAttackTick);
	pCharacter->m_FreezeTime = FirstFrame.m_PreFreezeTime;
	pCharacter->m_FrozenLastTick = FirstFrame.m_PreFrozenLastTick != 0;

	CNetObj_PlayerInput StartInput{};
	StartInput.m_PlayerFlags = PLAYERFLAG_PLAYING;
	StartInput.m_TargetX = 1;
	pCharacter->SetInput(&StartInput);
	pCharacter->ResetInputState(&StartInput);

	// The stored first frame is the first simulation step after this baseline.
	m_MacroPracticeWorld.m_GameTick = std::max(0, FirstFrame.m_Tick - 1);
	m_MacroPracticeTick = m_MacroPracticeWorld.GameTick();
	m_MacroPracticeStartTick = m_MacroPracticeTick;
	pCharacter->Core()->Write(&m_MacroPracticeStartCore);
	m_MacroPracticeStartWeapon = FirstFrame.m_PreWeapon;
	m_MacroPracticeStartFreezeTime = FirstFrame.m_PreFreezeTime;
	m_MacroPracticeStartFrozenLastTick = FirstFrame.m_PreFrozenLastTick != 0;
	m_MacroPracticeStartLocalId = m_MacroPracticeLocalId;
	CopyMacroPracticeWorldDetached(m_MacroPracticeStartWorld, m_MacroPracticeWorld);
	std::copy(std::begin(m_aMacroPracticeSnapshotInitialized),
		std::end(m_aMacroPracticeSnapshotInitialized),
		std::begin(m_aMacroPracticeStartSnapshotInitialized));
	m_MacroPracticeBaselineValid = true;

	if(!RebuildMacroWorldToPosition((int)m_vMacroFrames.size()))
	{
		StopMacroPractice();
		GameClient()->Echo("Не удалось восстановить состояние макроса. Продолжение отменено.");
		return false;
	}

	m_MacroRecording = true;
	m_MacroRecordingPaused = false;
	m_MacroPlaying = false;
	m_MacroPlaybackLive = false;
	m_MacroPlaybackStartPending = false;
	m_MacroPlaybackPaused = false;
	str_copy(m_aRecordingMacroName, pName);
	m_MacroPracticeInput = m_vMacroFrames.back().m_Input;
	m_MacroPracticeInput.m_PlayerFlags = PLAYERFLAG_PLAYING;
	m_MacroPracticeDirectionLeft = m_MacroPracticeInput.m_Direction < 0;
	m_MacroPracticeDirectionRight = m_MacroPracticeInput.m_Direction > 0;
	m_MacroPracticeFireCounter = m_MacroPracticeInput.m_Fire & INPUT_STATE_MASK;
	m_MacroPlaybackIndex = m_vMacroFrames.size();
	m_MacroDisplayedTick = (int)m_vMacroFrames.size();
	m_MacroRecordingStartTime = time_get();
	if(!m_vMacroFrameTicks.empty())
		m_MacroRecordingStartTime -= (int64_t)m_vMacroFrameTicks.back() * time_freq() / SERVER_TICK_SPEED;
	m_MacroRecordingElapsedTicks = m_vMacroFrames.size();
	const uint32_t LastRecordedTick = m_vMacroFrameTicks.empty() ? 0 : m_vMacroFrameTicks.back();
	m_MacroRecordingTimeBaseTick = LastRecordedTick > m_MacroRecordingElapsedTicks ? (uint32_t)(LastRecordedTick - m_MacroRecordingElapsedTicks) : 0;
	RestoreMacroMouseAimAtFrame((int)m_vMacroFrames.size() - 1);
	const int ActiveAimConnection = std::clamp(g_Config.m_ClDummy, 0, NUM_DUMMIES - 1);
	m_MacroPracticeInput.m_TargetX = round_to_int(m_aMousePos[ActiveAimConnection].x);
	m_MacroPracticeInput.m_TargetY = round_to_int(m_aMousePos[ActiveAimConnection].y);
	if(m_MacroPracticeInput.m_TargetX == 0 && m_MacroPracticeInput.m_TargetY == 0)
		m_MacroPracticeInput.m_TargetX = 1;
	m_MacroPracticeLastUpdateTime = time_get();
	m_MacroPracticeLastServerTick = Client()->PredGameTick(g_Config.m_ClDummy);
	m_MacroPracticeAccumulator = 0;
	m_MacroPracticePhysicsRemainder = 0;
	RecordMacroInputSample(m_MacroPracticeInput);
	GameClient()->Echo("Продолжение записи: макрос восстановлен на последнем тике. Можно отмотать назад и исправить участок.");
	return true;
}

bool CControls::BeginMacroRangeEdit(const char *pName, int StartTick, int EndTick)
{
	if(!pName || !pName[0] || StartTick < 1 || EndTick < StartTick ||
		m_MacroRecording || m_MacroPlaying || m_MacroPlaybackLive)
		return false;
	if(!ContinueMacroRecording(pName))
		return false;
	const int OriginalCount = (int)m_vMacroFrames.size();
	if(EndTick > OriginalCount)
	{
		GameClient()->Echo("Неверный диапазон: конечный тик больше длины макроса.");
		StopMacroRecording();
		return false;
	}

	const int StartIndex = StartTick - 1;
	const SMacroFrame &StartFrame = m_vMacroFrames[StartIndex];
	// Capture the chosen frame's timestamped cursor before SeekMacro truncates
	// samples after the selected starting tick.
	RestoreMacroMouseAimAtFrame(StartIndex);
	const int ActiveConnection = std::clamp(g_Config.m_ClDummy, 0, NUM_DUMMIES - 1);
	const int LiveClientId = GameClient()->m_aLocalIds[ActiveConnection];
	CCharacter *pLiveCharacter = LiveClientId >= 0 ?
					     GameClient()->m_PredictedWorld.GetCharacterById(LiveClientId) :
					     nullptr;
	CCharacterCore ExpectedStartCore;
	ExpectedStartCore.Read(&StartFrame.m_PreCore);
	const bool ExpectedFrozen = StartFrame.m_PreFreezeTime > 0 ||
				    StartFrame.m_PreFrozenLastTick != 0 || ExpectedStartCore.m_DeepFrozen;
	const bool LiveFrozen = pLiveCharacter &&
				(pLiveCharacter->m_FreezeTime > 0 || pLiveCharacter->m_FrozenLastTick ||
					pLiveCharacter->Core()->m_DeepFrozen);
	if(!pLiveCharacter ||
		distance(pLiveCharacter->Core()->m_Pos, ExpectedStartCore.m_Pos) > 28.0f ||
		distance(pLiveCharacter->Core()->m_Vel, ExpectedStartCore.m_Vel) > 4.0f ||
		LiveFrozen != ExpectedFrozen ||
		pLiveCharacter->Core()->m_DeepFrozen != ExpectedStartCore.m_DeepFrozen)
	{
		GameClient()->Echo("Не совпадает стартовая позиция или состояние фриза. Встань в точку выбранного тика и повтори.");
		StopMacroRecording();
		return false;
	}

	m_vMacroRangeEditOriginalFrames = m_vMacroFrames;
	m_vMacroRangeEditOriginalFrameTicks = m_vMacroFrameTicks;
	for(int Connection = 0; Connection < NUM_DUMMIES; ++Connection)
		m_avMacroRangeEditOriginalInputSamples[Connection] = m_avMacroInputSamples[Connection];
	m_vMacroRangeEditOriginalEvents = m_vMacroEvents;

	if(!SeekMacro(StartIndex - OriginalCount, false))
	{
		m_vMacroFrames = m_vMacroRangeEditOriginalFrames;
		m_vMacroFrameTicks = m_vMacroRangeEditOriginalFrameTicks;
		for(int Connection = 0; Connection < NUM_DUMMIES; ++Connection)
			m_avMacroInputSamples[Connection] = m_avMacroRangeEditOriginalInputSamples[Connection];
		m_vMacroEvents = m_vMacroRangeEditOriginalEvents;
		m_vMacroRangeEditOriginalEvents.clear();
		m_vMacroRangeEditOriginalFrames.clear();
		m_vMacroRangeEditOriginalFrameTicks.clear();
		for(auto &vSamples : m_avMacroRangeEditOriginalInputSamples)
			vSamples.clear();
		GameClient()->Echo("Не удалось восстановить старт выбранного участка.");
		StopMacroRecording();
		return false;
	}

	const int RangeActiveConnection = std::clamp(g_Config.m_ClDummy, 0, NUM_DUMMIES - 1);
	m_MacroPracticeInput.m_TargetX = round_to_int(m_aMousePos[RangeActiveConnection].x);
	m_MacroPracticeInput.m_TargetY = round_to_int(m_aMousePos[RangeActiveConnection].y);
	if(m_MacroPracticeInput.m_TargetX == 0 && m_MacroPracticeInput.m_TargetY == 0)
		m_MacroPracticeInput.m_TargetX = 1;
	const uint32_t LastFrameTick = m_vMacroFrameTicks.empty() ? 0 : m_vMacroFrameTicks.back();
	m_MacroRecordingStartTime = time_get() - (int64_t)LastFrameTick * time_freq() / SERVER_TICK_SPEED;
	m_MacroRecordingElapsedTicks = m_vMacroFrames.size();
	m_MacroRecordingTimeBaseTick = LastFrameTick > m_MacroRecordingElapsedTicks ? (uint32_t)(LastFrameTick - m_MacroRecordingElapsedTicks) : 0;
	m_MacroRangeEditActive = true;
	m_MacroRangeEditSkipStopSample = false;
	m_MacroRangeEditStartIndex = StartIndex;
	m_MacroRangeEditEndIndex = EndTick;
	m_MacroRecordingPaused = false;
	m_MacroPlaybackIndex = (std::size_t)StartIndex;
	m_MacroDisplayedTick = StartIndex;
	GameClient()->Echo("Редактирование участка началось. Запись автоматически завершится на выбранном конечном тике.");
	return true;
}

void CControls::FinishMacroRangeEdit()
{
	if(!m_MacroRangeEditActive || !m_MacroRecording)
		return;

	const int OriginalCount = (int)m_vMacroRangeEditOriginalFrames.size();
	const int TailStartIndex = m_MacroRangeEditEndIndex;
	bool ConnectedToTail = true;
	if(TailStartIndex >= 0 && TailStartIndex < OriginalCount)
	{
		CCharacter *pCharacter = m_MacroPracticeWorld.GetCharacterById(m_MacroPracticeLocalId);
		CCharacterCore ExpectedEndCore;
		ExpectedEndCore.Read(&m_vMacroRangeEditOriginalFrames[TailStartIndex].m_PreCore);
		const bool ExpectedFrozen = m_vMacroRangeEditOriginalFrames[TailStartIndex].m_PreFreezeTime > 0 ||
					    m_vMacroRangeEditOriginalFrames[TailStartIndex].m_PreFrozenLastTick != 0 ||
					    ExpectedEndCore.m_DeepFrozen;
		const bool CurrentFrozen = pCharacter &&
					   (pCharacter->m_FreezeTime > 0 || pCharacter->m_FrozenLastTick ||
						   pCharacter->Core()->m_DeepFrozen);
		ConnectedToTail = pCharacter &&
				  distance(pCharacter->Core()->m_Pos, ExpectedEndCore.m_Pos) <= 28.0f &&
				  distance(pCharacter->Core()->m_Vel, ExpectedEndCore.m_Vel) <= 4.0f &&
				  CurrentFrozen == ExpectedFrozen &&
				  pCharacter->Core()->m_DeepFrozen == ExpectedEndCore.m_DeepFrozen;
	}

	if(!ConnectedToTail)
	{
		m_vMacroFrames = m_vMacroRangeEditOriginalFrames;
		m_vMacroFrameTicks = m_vMacroRangeEditOriginalFrameTicks;
		for(int Connection = 0; Connection < NUM_DUMMIES; ++Connection)
			m_avMacroInputSamples[Connection] = m_avMacroRangeEditOriginalInputSamples[Connection];
		m_vMacroEvents = m_vMacroRangeEditOriginalEvents;
		m_MacroRangeEditActive = false;
		RebuildMacroWorldToPosition(OriginalCount);
		const uint32_t LastTime = m_vMacroFrameTicks.empty() ? 0 : m_vMacroFrameTicks.back();
		m_MacroRecordingStartTime = time_get() - (int64_t)LastTime * time_freq() / std::max(1, m_MacroRecordingRate);
		GameClient()->Echo("Конец участка не совпал с исходным состоянием. Исходный макрос восстановлен.");
	}
	else
	{
		RecordMacroInputSample(m_MacroPracticeInput);
		const uint32_t OldTailStartTick = TailStartIndex < (int)m_vMacroRangeEditOriginalFrameTicks.size() ?
							  m_vMacroRangeEditOriginalFrameTicks[TailStartIndex] :
							  std::numeric_limits<uint32_t>::max();
		const uint32_t NewLastTick = m_vMacroFrameTicks.empty() ? 0 : m_vMacroFrameTicks.back();
		const int64_t TickShift = (int64_t)NewLastTick + 1 - OldTailStartTick;
		for(int i = TailStartIndex; i < OriginalCount; ++i)
		{
			m_vMacroFrames.push_back(m_vMacroRangeEditOriginalFrames[i]);
			const uint32_t OldTick = i < (int)m_vMacroRangeEditOriginalFrameTicks.size() ?
				m_vMacroRangeEditOriginalFrameTicks[i] : (uint32_t)i;
			m_vMacroFrameTicks.push_back((uint32_t)std::clamp<int64_t>((int64_t)OldTick + TickShift, 0,
				std::numeric_limits<uint32_t>::max()));
		}
		for(int Connection = 0; Connection < NUM_DUMMIES; ++Connection)
		{
			auto &vCurrentSamples = m_avMacroInputSamples[Connection];
			const auto &vOriginalSamples = m_avMacroRangeEditOriginalInputSamples[Connection];
			for(const SMacroInputSample &Sample : vOriginalSamples)
			{
				if(Sample.m_Tick < OldTailStartTick)
					continue;
				SMacroInputSample ShiftedSample = Sample;
				ShiftedSample.m_Tick = (uint32_t)std::clamp<int64_t>(
					(int64_t)Sample.m_Tick + TickShift, 0, std::numeric_limits<uint32_t>::max());
				if(vCurrentSamples.size() < MACRO_MAX_FILE_INPUT_SAMPLES)
					vCurrentSamples.push_back(ShiftedSample);
			}
			std::stable_sort(vCurrentSamples.begin(), vCurrentSamples.end(),
				[](const SMacroInputSample &A, const SMacroInputSample &B) { return A.m_Tick < B.m_Tick; });
		}
		for(const SMacroEventSample &Event : m_vMacroRangeEditOriginalEvents)
		{
			if(Event.m_Tick < OldTailStartTick || m_vMacroEvents.size() >= MACRO_MAX_FILE_EVENTS)
				continue;
			SMacroEventSample ShiftedEvent = Event;
			ShiftedEvent.m_Tick = (uint32_t)std::clamp<int64_t>(
				(int64_t)Event.m_Tick + TickShift, 0, std::numeric_limits<uint32_t>::max());
			m_vMacroEvents.push_back(ShiftedEvent);
		}
		std::stable_sort(m_vMacroEvents.begin(), m_vMacroEvents.end(),
			[](const SMacroEventSample &A, const SMacroEventSample &B) { return A.m_Tick < B.m_Tick; });
		m_MacroRangeEditSkipStopSample = true;
		GameClient()->Echo("Участок заменён. Остальная часть макроса сохранена.");
	}

	m_MacroRangeEditActive = false;
	m_MacroRangeEditStartIndex = -1;
	m_MacroRangeEditEndIndex = -1;
	m_vMacroRangeEditOriginalFrames.clear();
	m_vMacroRangeEditOriginalFrameTicks.clear();
	for(auto &vSamples : m_avMacroRangeEditOriginalInputSamples)
		vSamples.clear();
	m_vMacroRangeEditOriginalEvents.clear();
	StopMacroRecording();
}

void CControls::StopMacroRecording(bool RestorePlaybackView)
{
	if(m_MacroRangeEditActive)
	{
		const int OriginalCount = (int)m_vMacroRangeEditOriginalFrames.size();
		m_vMacroFrames = m_vMacroRangeEditOriginalFrames;
		m_vMacroFrameTicks = m_vMacroRangeEditOriginalFrameTicks;
		for(int Connection = 0; Connection < NUM_DUMMIES; ++Connection)
			m_avMacroInputSamples[Connection] = m_avMacroRangeEditOriginalInputSamples[Connection];
		m_MacroRangeEditActive = false;
		m_MacroRangeEditSkipStopSample = false;
		m_MacroRangeEditStartIndex = -1;
		m_MacroRangeEditEndIndex = -1;
		if(m_MacroPracticeActive)
			RebuildMacroWorldToPosition(OriginalCount);
		const uint32_t LastTime = m_vMacroRangeEditOriginalFrameTicks.empty() ? 0 :
											  m_vMacroRangeEditOriginalFrameTicks.back();
		m_MacroRecordingStartTime = time_get() - (int64_t)LastTime * time_freq() / std::max(1, m_MacroRecordingRate);
		m_vMacroRangeEditOriginalFrames.clear();
		m_vMacroRangeEditOriginalFrameTicks.clear();
		for(auto &vSamples : m_avMacroRangeEditOriginalInputSamples)
			vSamples.clear();
		m_vMacroEvents = m_vMacroRangeEditOriginalEvents;
		m_vMacroRangeEditOriginalEvents.clear();
		GameClient()->Echo("Изменение участка отменено: исходный макрос восстановлен.");
	}
	if(m_MacroRecording && !m_MacroRangeEditSkipStopSample)
		RecordMacroInputSample(m_MacroPracticeInput);
	m_MacroRangeEditSkipStopSample = false;
	const bool WasRecording = m_MacroRecording;
	const bool WasPlaying = m_MacroPlaying;
	const bool WasLivePlayback = m_MacroPlaybackLive;
	if(WasLivePlayback && !g_Config.m_ClDummyHammer)
		m_MacroPlaybackObserverReleasePending = true;

	if(WasRecording)
	{
		m_MacroRecording = false;
		char aName[96];
		str_copy(aName, m_aRecordingMacroName);
		if(m_vMacroFrames.empty())
		{
			GameClient()->Echo("Макрос пустой: нечего сохранять.");
		}
		else if(aName[0] && SaveMacro(aName))
		{
			char aMessage[160];
			str_format(aMessage, sizeof(aMessage), "Макрос «%s» сохранён автоматически (%d тиков).", aName, (int)m_vMacroFrames.size());
			GameClient()->Echo(aMessage);
		}
		else
		{
			char aMessage[128];
			str_format(aMessage, sizeof(aMessage), "Не удалось автоматически сохранить макрос «%s».", aName);
			GameClient()->Echo(aMessage);
		}
		m_aRecordingMacroName[0] = '\0';
	}

	if(WasPlaying)
		GameClient()->Echo("Воспроизведение макроса остановлено");

	if(m_MacroPlaybackLive)
	{
		for(int Dummy = 0; Dummy < NUM_DUMMIES; ++Dummy)
		{
			if(!m_aMacroPlaybackConnectionUsed[Dummy] && Dummy != m_MacroPlaybackDummy)
				continue;
			m_aInputDirectionLeft[Dummy] = false;
			m_aInputDirectionRight[Dummy] = false;
			m_aInputData[Dummy].m_Direction = 0;
			m_aInputData[Dummy].m_Jump = 0;
			m_aInputData[Dummy].m_Hook = 0;
			m_aManualHook[Dummy] = false;
			m_aInputData[Dummy].m_Fire = m_aLastData[Dummy].m_Fire;
			m_aInputData[Dummy].m_NextWeapon = m_aLastData[Dummy].m_NextWeapon;
			m_aInputData[Dummy].m_PrevWeapon = m_aLastData[Dummy].m_PrevWeapon;
			if(m_aInputData[Dummy].m_Fire & 1)
				++m_aInputData[Dummy].m_Fire;
			if(m_aInputData[Dummy].m_NextWeapon & 1)
				++m_aInputData[Dummy].m_NextWeapon;
			if(m_aInputData[Dummy].m_PrevWeapon & 1)
				++m_aInputData[Dummy].m_PrevWeapon;
			m_aInputData[Dummy].m_Fire &= INPUT_STATE_MASK;
			m_aInputData[Dummy].m_NextWeapon &= INPUT_STATE_MASK;
			m_aInputData[Dummy].m_PrevWeapon &= INPUT_STATE_MASK;
			m_aInputData[Dummy].m_WantedWeapon = 0;
		}
	}
	if(RestorePlaybackView && m_MacroPlaybackSavedMousePosValid)
	{
		for(int Dummy = 0; Dummy < NUM_DUMMIES; ++Dummy)
			m_aMousePos[Dummy] = m_aMacroPlaybackSavedMousePos[Dummy];
		g_Config.m_ClDummy = m_MacroPlaybackOriginalDummy;
		m_MacroPlaybackSavedMousePosValid = false;
	}
	if(RestorePlaybackView && m_MacroPlaybackSavedShowHookCollValid)
	{
		for(int Dummy = 0; Dummy < NUM_DUMMIES; ++Dummy)
			m_aShowHookColl[Dummy] = m_aMacroPlaybackSavedShowHookColl[Dummy];
		m_MacroPlaybackSavedShowHookCollValid = false;
	}

	m_MacroPlaying = false;
	m_MacroRecordingPaused = false;
	m_MacroPlaybackLive = false;
	m_aMacroPlaybackName[0] = '\0';
	m_MacroPlaybackStartPending = false;
	m_MacroPlaybackManualDummyOverride = false;
	m_MacroPlaybackDummySwapOffset = 0;
	m_MacroPlaybackPaused = false;
	m_MacroStopAtTickArmed = false;
	m_MacroPlaybackSeekTargetIndex = -1;
	std::fill(std::begin(m_aMacroPlaybackWeaponOverride), std::end(m_aMacroPlaybackWeaponOverride), -1);
	std::fill(std::begin(m_aMacroPickupWeaponOverride), std::end(m_aMacroPickupWeaponOverride), -1);
	std::fill(std::begin(m_aMacroLiveFireOffset), std::end(m_aMacroLiveFireOffset), 0);
	std::fill(std::begin(m_aMacroLiveNextWeaponOffset), std::end(m_aMacroLiveNextWeaponOffset), 0);
	std::fill(std::begin(m_aMacroLivePrevWeaponOffset), std::end(m_aMacroLivePrevWeaponOffset), 0);
	std::fill(std::begin(m_aMacroManualDirectionActive), std::end(m_aMacroManualDirectionActive), false);
	std::fill(std::begin(m_aMacroManualJumpActive), std::end(m_aMacroManualJumpActive), false);
	std::fill(std::begin(m_aMacroManualHookActive), std::end(m_aMacroManualHookActive), false);
	std::fill(std::begin(m_aMacroManualAimActive), std::end(m_aMacroManualAimActive), false);
	std::fill(std::begin(m_aMacroPlaybackConnectionUsed), std::end(m_aMacroPlaybackConnectionUsed), false);

	m_MacroPlaybackOwnsPractice = false;
	m_MacroPlaybackLastTick = -1;
	m_MacroPlaybackLastInputSendTick = -1;
	m_MacroPlaybackSendAccumulator = 0;
	m_MacroPlaybackElapsedTicks = 0;
	m_MacroPlaybackEventIndex = 0;
	m_MacroRouteActive = false;
	m_MacroRoutePreviousPosValid = false;
	m_MacroRoutePreviousConnection = -1;
	m_MacroRouteNextBranchIndex = 0;
	m_vMacroRouteBranches.clear();
	m_aMacroRouteRoot[0] = '\0';
	m_aMacroRouteCurrent[0] = '\0';
	m_aMacroRouteMapName[0] = '\0';
	m_MacroRouteSwitching = false;
	m_MacroRewindHeld = false;
	m_MacroRewindHeldSince = 0;
	m_MacroRewindNextRepeat = 0;
	if(WasRecording)
		m_MacroPlaybackIndex = m_vMacroFrames.size();
	m_MacroCurrentFrame = {};
	m_MacroHasCurrentFrame = false;
	m_MacroHoldCurrentFrame = false;
	m_MacroPracticeWaiting = false;

	if(WasRecording && m_MacroPracticeActive)
	{
		StopMacroPractice();
		GameClient()->Echo("Запись сохранена. FP выключена, управление возвращено обычному DDNet.");
	}
	RestoreMacroBinds();
}

bool CControls::SaveMacro(const char *pName)
{
	char aPath[160];
	if(m_MacroRecording || m_vMacroFrames.empty() || !MacroFilePath(pName, aPath, sizeof(aPath)) || IsMacroPinned(pName))
		return false;
	Storage()->CreateFolder("macros", IStorage::TYPE_SAVE);
	const char *pSlash = strchr(pName, '/');
	if(pSlash)
	{
		char aFolder[48];
		const size_t FolderLength = (size_t)(pSlash - pName);
		if(FolderLength == 0 || FolderLength >= sizeof(aFolder))
			return false;
		mem_copy(aFolder, pName, FolderLength);
		aFolder[FolderLength] = '\0';
		if(!CreateMacroFolder(aFolder))
			return false;
	}
	char aTempPath[180], aBackupPath[180];
	str_format(aTempPath, sizeof(aTempPath), "%s.tmp", aPath);
	str_format(aBackupPath, sizeof(aBackupPath), "%s.bak", aPath);
	IOHANDLE File = Storage()->OpenFile(aTempPath, IOFLAG_WRITE, IStorage::TYPE_SAVE);
	if(!File)
		return false;
	const uint32_t Magic = MACRO_FILE_MAGIC;
	const uint32_t Version = MACRO_FILE_VERSION;
	const uint32_t Count = (uint32_t)m_vMacroFrames.size();
	if(m_vMacroEvents.size() > MACRO_MAX_FILE_EVENTS)
	{
		io_close(File);
		Storage()->RemoveFile(aTempPath, IStorage::TYPE_SAVE);
		return false;
	}
	const uint32_t EventCount = (uint32_t)m_vMacroEvents.size();
	const uint32_t RecordedRate = (uint32_t)std::clamp(m_MacroRecordingRate, 1, (int)SERVER_TICK_SPEED);
	std::vector<uint32_t> vFrameTicks = m_vMacroFrameTicks;
	if(vFrameTicks.size() != Count)
	{
		vFrameTicks.resize(Count);
		for(uint32_t i = 0; i < Count; ++i)
			vFrameTicks[i] = i;
	}
	std::vector<SMacroInputSample> vInputSamples[NUM_DUMMIES];
	uint32_t aInputSampleCounts[NUM_DUMMIES]{};
	for(int Connection = 0; Connection < NUM_DUMMIES; ++Connection)
	{
		vInputSamples[Connection] = m_avMacroInputSamples[Connection];
		if(vInputSamples[Connection].empty())
		{
			for(uint32_t i = 0; i < Count; ++i)
			{
				const SMacroFrame &Frame = m_vMacroFrames[i];
				const int Primary = MacroConnectionFromStoredClientId(Frame.m_ClientId);
				const int Secondary = MacroConnectionFromStoredClientId(Frame.m_SecondaryClientId);
				SMacroInputSample Sample{};
				Sample.m_Tick = vFrameTicks[i];
				if(Primary == Connection || (Primary < 0 && Connection == 0))
				{
					Sample.m_Input = Frame.m_Input;
					Sample.m_ShowHookColl = Frame.m_ShowHookColl;
					vInputSamples[Connection].push_back(Sample);
				}
				else if(Frame.m_SecondaryHasState &&
					(Secondary == Connection || (Secondary < 0 && Connection == 1)))
				{
					Sample.m_Input = Frame.m_SecondaryInput;
					vInputSamples[Connection].push_back(Sample);
				}
			}
		}
		if(vInputSamples[Connection].size() > MACRO_MAX_FILE_INPUT_SAMPLES)
		{
			io_close(File);
			Storage()->RemoveFile(aTempPath, IStorage::TYPE_SAVE);
			return false;
		}
		aInputSampleCounts[Connection] = (uint32_t)vInputSamples[Connection].size();
	}
	const bool Written = io_write(File, &Magic, sizeof(Magic)) == sizeof(Magic) &&
			     io_write(File, &Version, sizeof(Version)) == sizeof(Version) &&
			     io_write(File, &Count, sizeof(Count)) == sizeof(Count) &&
			     io_write(File, m_aMacroMapName, sizeof(m_aMacroMapName)) == sizeof(m_aMacroMapName) &&
			     io_write(File, &RecordedRate, sizeof(RecordedRate)) == sizeof(RecordedRate) &&
			     io_write(File, m_vMacroFrames.data(), Count * sizeof(SMacroFrame)) == Count * sizeof(SMacroFrame) &&
			     io_write(File, vFrameTicks.data(), Count * sizeof(uint32_t)) == Count * sizeof(uint32_t) &&
			     io_write(File, aInputSampleCounts, sizeof(aInputSampleCounts)) == sizeof(aInputSampleCounts) &&
			     (aInputSampleCounts[0] == 0 || io_write(File, vInputSamples[0].data(), (int64_t)aInputSampleCounts[0] * sizeof(SMacroInputSample)) == (int64_t)aInputSampleCounts[0] * sizeof(SMacroInputSample)) &&
			     (aInputSampleCounts[1] == 0 || io_write(File, vInputSamples[1].data(), (int64_t)aInputSampleCounts[1] * sizeof(SMacroInputSample)) == (int64_t)aInputSampleCounts[1] * sizeof(SMacroInputSample)) &&
			     io_write(File, &EventCount, sizeof(EventCount)) == sizeof(EventCount) &&
			     (EventCount == 0 || io_write(File, m_vMacroEvents.data(), (int64_t)EventCount * sizeof(SMacroEventSample)) == (int64_t)EventCount * sizeof(SMacroEventSample));
	io_close(File);
	if(!Written)
	{
		Storage()->RemoveFile(aTempPath, IStorage::TYPE_SAVE);
		return false;
	}
	const bool HadPrevious = Storage()->FileExists(aPath, IStorage::TYPE_SAVE);
	if(HadPrevious)
	{
		Storage()->RemoveFile(aBackupPath, IStorage::TYPE_SAVE);
		if(!Storage()->RenameFile(aPath, aBackupPath, IStorage::TYPE_SAVE))
		{
			Storage()->RemoveFile(aTempPath, IStorage::TYPE_SAVE);
			return false;
		}
	}
	if(!Storage()->RenameFile(aTempPath, aPath, IStorage::TYPE_SAVE))
	{
		if(HadPrevious)
			Storage()->RenameFile(aBackupPath, aPath, IStorage::TYPE_SAVE);
		Storage()->RemoveFile(aTempPath, IStorage::TYPE_SAVE);
		return false;
	}
	if(HadPrevious)
		Storage()->RemoveFile(aBackupPath, IStorage::TYPE_SAVE);
	return true;
}

bool CControls::PlayMacro(const char *pName)
{
	const bool IsMacroRouteSwitch = m_MacroRouteSwitching;
	bool aRouteConnectionsUsed[NUM_DUMMIES]{};
	if(IsMacroRouteSwitch)
		std::copy(std::begin(m_aMacroPlaybackConnectionUsed), std::end(m_aMacroPlaybackConnectionUsed), std::begin(aRouteConnectionsUsed));
	m_MacroRouteSwitching = false;
	if(m_MacroRecording)
	{
		GameClient()->Echo("Сначала останови и сохрани запись.");
		return false;
	}
	if(Client()->State() != IClient::STATE_ONLINE || !GameClient()->Map())
	{
		GameClient()->Echo("Для запуска макроса нужно находиться в игре.");
		return false;
	}
	if((m_MacroPlaying || m_MacroPlaybackLive) && !IsMacroRouteSwitch)
		StopMacroRecording();
	if(m_MacroPracticeActive && !IsMacroRouteSwitch)
		StopMacroPractice();

	char aName[96];
	if(pName && pName[0])
		str_copy(aName, pName);
	else
	{
		std::vector<SMacroInfo> vMacros;
		GetMacroList(vMacros);
		if(vMacros.empty())
		{
			GameClient()->Echo("Нет сохранённых макросов.");
			return false;
		}
		str_copy(aName, vMacros.front().m_aName);
	}

	if(!IsMacroRouteSwitch)
	{
		m_MacroRouteActive = false;
		m_MacroRoutePreviousPosValid = false;
		m_MacroRoutePreviousConnection = -1;
		m_MacroRouteNextBranchIndex = 0;
		m_vMacroRouteBranches.clear();
		m_aMacroRouteRoot[0] = '\0';
		m_aMacroRouteCurrent[0] = '\0';

		// Load route metadata even if this macro has no usable start coordinate.
		m_aMacroRouteMapName[0] = '\0';
		ReadMacroStartPosition(aName, m_MacroRouteRootPos,
			m_aMacroRouteMapName, sizeof(m_aMacroRouteMapName));
		GetMacroRouteBranches(aName, m_vMacroRouteBranches);
		m_MacroRouteActive = !m_vMacroRouteBranches.empty();
		if(m_MacroRouteActive)
		{
			str_copy(m_aMacroRouteRoot, aName);
			str_copy(m_aMacroRouteCurrent, aName);
		}
	}
	else
	{
		str_copy(m_aMacroRouteCurrent, aName);
	}

	char aPath[160];
	if(!MacroFilePath(aName, aPath, sizeof(aPath)))
		return false;
	IOHANDLE File = Storage()->OpenFile(aPath, IOFLAG_READ, IStorage::TYPE_SAVE);
	if(!File)
	{
		GameClient()->Echo("Файл макроса не найден.");
		return false;
	}

	// Check the exact payload length before reading frame structs. This also
	// prevents a truncated or mixed-version file from producing partial frames.
	const int64_t FileLength = io_length(File);
	uint32_t Magic = 0;
	uint32_t Version = 0;
	uint32_t Count = 0;
	uint32_t RecordedRate = SERVER_TICK_SPEED;
	char aStoredMapName[64]{};
	bool ReadOk = FileLength >= 0 &&
		      io_read(File, &Magic, sizeof(Magic)) == sizeof(Magic) &&
		      io_read(File, &Version, sizeof(Version)) == sizeof(Version) &&
		      io_read(File, &Count, sizeof(Count)) == sizeof(Count) &&
		      Magic == MACRO_FILE_MAGIC && Count > 0 && Count <= MACRO_MAX_FILE_FRAMES &&
		      (Version == 9 || Version == 10 || Version == 11 || Version == 12 || Version == 13 || Version == 14 || Version == 15 || Version == 16 || Version == MACRO_FILE_VERSION);

	if(ReadOk)
		ReadOk = io_read(File, aStoredMapName, sizeof(aStoredMapName)) == sizeof(aStoredMapName);
	if(ReadOk)
		ReadOk = io_read(File, &RecordedRate, sizeof(RecordedRate)) == sizeof(RecordedRate) &&
			 RecordedRate >= 1 && RecordedRate <= SERVER_TICK_SPEED;
	aStoredMapName[sizeof(aStoredMapName) - 1] = '\0';

	const int64_t HeaderBytes = (int64_t)sizeof(Magic) + sizeof(Version) + sizeof(Count) +
				    (int64_t)sizeof(aStoredMapName) + (int64_t)sizeof(RecordedRate);
	const int64_t FrameBytes = (int64_t)Count *
				   (Version >= 14 ? (int64_t)sizeof(SMacroFrame) : Version >= 12 ? (int64_t)sizeof(SMacroFrameV13) :
									   Version == 11         ? (int64_t)sizeof(SMacroFrameV11) :
									   Version == 10         ? (int64_t)sizeof(SMacroFrameV10) :
												   (int64_t)sizeof(SMacroFrameV9));
	const int64_t TimestampBytes = Version >= 13 ? (int64_t)Count * (int64_t)sizeof(uint32_t) : 0;
	const int64_t BasePayloadBytes = HeaderBytes + FrameBytes + TimestampBytes;
	if(ReadOk && (Version >= 15 ? FileLength < BasePayloadBytes + (int64_t)sizeof(uint32_t) * NUM_DUMMIES : FileLength != BasePayloadBytes))
		ReadOk = false;

	std::vector<SMacroFrame> vLoadedFrames;
	std::vector<uint32_t> vLoadedFrameTicks;
	std::vector<SMacroInputSample> vLoadedInputSamples[NUM_DUMMIES];
	std::vector<SMacroEventSample> vLoadedEvents;
	int64_t InputSamplesPayloadBytes = 0;
	auto InitializeLegacySecondaryInput = [](SMacroFrame &Frame) {
		CNetObj_PlayerInput Input{};
		Input.m_PlayerFlags = PLAYERFLAG_PLAYING;
		Input.m_Direction = Frame.m_SecondaryCore.m_Direction;
		Input.m_Hook = Frame.m_SecondaryCore.m_HookState != HOOK_IDLE &&
			       Frame.m_SecondaryCore.m_HookState != HOOK_RETRACTED;
		Input.m_TargetX = Frame.m_SecondaryCore.m_HookDx;
		Input.m_TargetY = Frame.m_SecondaryCore.m_HookDy;
		if(Input.m_TargetX == 0 && Input.m_TargetY == 0)
			Input.m_TargetX = 1;
		Frame.m_SecondaryInput = Input;
	};
	if(ReadOk)
	{
		vLoadedFrames.resize(Count);
		if(Version >= 14)
		{
			ReadOk = io_read(File, vLoadedFrames.data(), FrameBytes) == FrameBytes;
		}
		else if(Version >= 12)
		{
			std::vector<SMacroFrameV13> vLegacyFrames(Count);
			ReadOk = io_read(File, vLegacyFrames.data(), FrameBytes) == FrameBytes;
			if(ReadOk)
			{
				for(uint32_t i = 0; i < Count; ++i)
					mem_copy(&vLoadedFrames[i], &vLegacyFrames[i], sizeof(SMacroFrameV13));
			}
		}
		else if(Version == 11)
		{
			for(uint32_t i = 0; i < Count && ReadOk; ++i)
			{
				SMacroFrameV11 OldFrame{};
				ReadOk = io_read(File, &OldFrame, sizeof(OldFrame)) == sizeof(OldFrame);
				if(!ReadOk)
					break;
				mem_copy(&vLoadedFrames[i], &OldFrame, sizeof(OldFrame));
				InitializeLegacySecondaryInput(vLoadedFrames[i]);
			}
		}
		else if(Version == 10)
		{
			for(uint32_t i = 0; i < Count && ReadOk; ++i)
			{
				SMacroFrameV10 OldFrame{};
				ReadOk = io_read(File, &OldFrame, sizeof(OldFrame)) == sizeof(OldFrame);
				if(!ReadOk)
					break;
				mem_copy(&vLoadedFrames[i], &OldFrame, sizeof(OldFrame));
				vLoadedFrames[i].m_ShowHookColl = 0;
				InitializeLegacySecondaryInput(vLoadedFrames[i]);
			}
		}
		else
		{
			for(uint32_t i = 0; i < Count && ReadOk; ++i)
			{
				SMacroFrameV9 OldFrame{};
				ReadOk = io_read(File, &OldFrame, sizeof(OldFrame)) == sizeof(OldFrame);
				if(!ReadOk)
					break;

				SMacroFrame &Frame = vLoadedFrames[i];
				Frame.m_Input = OldFrame.m_Input;
				Frame.m_PreCore = OldFrame.m_PreCore;
				Frame.m_Core = OldFrame.m_Core;
				Frame.m_Character = OldFrame.m_Character;
				Frame.m_PreWeapon = OldFrame.m_PreWeapon;
				Frame.m_Weapon = OldFrame.m_Weapon;
				Frame.m_AttackTick = OldFrame.m_AttackTick;
				Frame.m_Tick = OldFrame.m_Tick;
				Frame.m_HasCoordinates = OldFrame.m_HasCoordinates;
				Frame.m_ClientId = OldFrame.m_ClientId;
				Frame.m_PreFreezeTime = OldFrame.m_PreFreezeTime;
				Frame.m_FreezeTime = OldFrame.m_FreezeTime;
				Frame.m_PreFrozenLastTick = OldFrame.m_PreFrozenLastTick;
				Frame.m_FrozenLastTick = OldFrame.m_FrozenLastTick;
				Frame.m_PreAttackTick = OldFrame.m_PreAttackTick;
				Frame.m_HasDDNetState = OldFrame.m_HasDDNetState;
				Frame.m_PreDDNetCharacter = OldFrame.m_PreDDNetCharacter;
				std::copy(std::begin(OldFrame.m_aPreWeaponAmmo), std::end(OldFrame.m_aPreWeaponAmmo), std::begin(Frame.m_aPreWeaponAmmo));
				std::copy(std::begin(OldFrame.m_aWeaponAmmo), std::end(OldFrame.m_aWeaponAmmo), std::begin(Frame.m_aWeaponAmmo));
			}
		}
	}
	if(ReadOk)
	{
		vLoadedFrameTicks.resize(Count);
		if(Version >= 13)
			ReadOk = io_read(File, vLoadedFrameTicks.data(), TimestampBytes) == TimestampBytes;
		else
		{
			for(uint32_t i = 0; i < Count; ++i)
				vLoadedFrameTicks[i] = i;
		}
	}
	if(ReadOk && Version >= 15)
	{
		uint32_t aInputSampleCounts[NUM_DUMMIES]{};
		ReadOk = io_read(File, aInputSampleCounts, sizeof(aInputSampleCounts)) == sizeof(aInputSampleCounts);
		uint64_t TotalSamples = 0;
		for(const uint32_t InputSampleCount : aInputSampleCounts)
			TotalSamples += InputSampleCount;
		InputSamplesPayloadBytes = (int64_t)TotalSamples * (int64_t)sizeof(SMacroInputSample);
		if(ReadOk && (TotalSamples > (uint64_t)MACRO_MAX_FILE_INPUT_SAMPLES * NUM_DUMMIES ||
				     FileLength < BasePayloadBytes + (int64_t)sizeof(aInputSampleCounts) + InputSamplesPayloadBytes))
			ReadOk = false;
		for(int Connection = 0; Connection < NUM_DUMMIES && ReadOk; ++Connection)
		{
			if(aInputSampleCounts[Connection] > MACRO_MAX_FILE_INPUT_SAMPLES)
			{
				ReadOk = false;
				break;
			}
			vLoadedInputSamples[Connection].resize(aInputSampleCounts[Connection]);
			const int64_t SampleBytes = (int64_t)aInputSampleCounts[Connection] * sizeof(SMacroInputSample);
			if(SampleBytes > 0)
				ReadOk = io_read(File, vLoadedInputSamples[Connection].data(), SampleBytes) == SampleBytes;
		}
	}
	if(ReadOk && Version >= 16)
	{
		uint32_t EventCount = 0;
		ReadOk = io_read(File, &EventCount, sizeof(EventCount)) == sizeof(EventCount);
		const int64_t EventBytes = (int64_t)EventCount * sizeof(SMacroEventSample);
		const int64_t ExpectedSamplesLength =
			BasePayloadBytes + (int64_t)sizeof(uint32_t) * NUM_DUMMIES + InputSamplesPayloadBytes;
		const int64_t ExpectedFileLength = ExpectedSamplesLength + sizeof(EventCount) + EventBytes;
		if(ReadOk && (EventCount > MACRO_MAX_FILE_EVENTS || FileLength != ExpectedFileLength))
			ReadOk = false;
		if(ReadOk)
		{
			vLoadedEvents.resize(EventCount);
			if(EventCount > 0)
				ReadOk = io_read(File, vLoadedEvents.data(), EventBytes) == EventBytes;
		}
	}
	else if(ReadOk && Version == 15 &&
		FileLength != BasePayloadBytes + (int64_t)sizeof(uint32_t) * NUM_DUMMIES + InputSamplesPayloadBytes)
	{
		ReadOk = false;
	}
	io_close(File);

	// Versions 9-16 stored absolute timestamps as milliseconds. Convert them
	// once using the original file rate; version 17 stores integer ticks.
	if(ReadOk && Version < MACRO_FILE_VERSION)
	{
		const uint64_t SourceRate = std::max<uint32_t>(1, RecordedRate);
		auto LegacyMillisecondsToTicks = [&](uint32_t TimeMs) -> uint32_t {
			const uint64_t Ticks = ((uint64_t)TimeMs * SourceRate + 500u) / 1000u;
			return (uint32_t)std::min<uint64_t>(Ticks, std::numeric_limits<uint32_t>::max());
		};
		if(Version >= 13 && Version < 17)
			for(uint32_t &Tick : vLoadedFrameTicks)
				Tick = LegacyMillisecondsToTicks(Tick);
		if(Version >= 15 && Version < 17)
			for(auto &vSamples : vLoadedInputSamples)
				for(SMacroInputSample &Sample : vSamples)
					Sample.m_Tick = LegacyMillisecondsToTicks(Sample.m_Tick);
		if(Version >= 16)
		{
			for(SMacroEventSample &Event : vLoadedEvents)
			{
				if(Version < 17)
				{
					Event.m_Tick = LegacyMillisecondsToTicks(Event.m_Tick);
					const uint64_t DurationTicks = ((uint64_t)std::max(0, Event.m_DurationTicks) * SourceRate + 999u) / 1000u;
					Event.m_DurationTicks = (int)std::min<uint64_t>(DurationTicks, std::numeric_limits<int>::max());
				}
				else if(Version == 17)
				{
					const uint64_t DurationTicks = ((uint64_t)std::max(0, Event.m_DurationTicks) * SourceRate + SERVER_TICK_SPEED - 1u) / SERVER_TICK_SPEED;
					Event.m_DurationTicks = (int)std::min<uint64_t>(DurationTicks, std::numeric_limits<int>::max());
				}
			}
		}
	}
	if(ReadOk)
		m_MacroRecordingRate = (int)std::clamp<uint32_t>(RecordedRate, 1, SERVER_TICK_SPEED);

	if(!ReadOk || vLoadedFrames.empty())
	{
		ArchiveBrokenMacroFile(aName, aPath);
		GameClient()->Echo("Макрос повреждён или использует неподдерживаемый формат. Файл перенесён в папку «Ошибки».");
		return false;
	}
	for(int Connection = 0; Connection < NUM_DUMMIES; ++Connection)
	{
		if(!vLoadedInputSamples[Connection].empty())
			continue;
		for(uint32_t i = 0; i < Count; ++i)
		{
			const SMacroFrame &Frame = vLoadedFrames[i];
			const int Primary = MacroConnectionFromStoredClientId(Frame.m_ClientId);
			const int Secondary = MacroConnectionFromStoredClientId(Frame.m_SecondaryClientId);
			SMacroInputSample Sample{};
			Sample.m_Tick = vLoadedFrameTicks[i];
			if(Primary == Connection || (Primary < 0 && Connection == 0))
			{
				Sample.m_Input = Frame.m_Input;
				Sample.m_ShowHookColl = Frame.m_ShowHookColl;
				vLoadedInputSamples[Connection].push_back(Sample);
			}
			else if(Frame.m_SecondaryHasState &&
				(Secondary == Connection || (Secondary < 0 && Connection == 1)))
			{
				Sample.m_Input = Frame.m_SecondaryInput;
				vLoadedInputSamples[Connection].push_back(Sample);
			}
		}
	}

	const char *pCurrentMap = GameClient()->Map()->BaseName();
	if(aStoredMapName[0] && pCurrentMap && str_comp_nocase(aStoredMapName, pCurrentMap) != 0)
	{
		char aMessage[220];
		str_format(aMessage, sizeof(aMessage),
			"Макрос записан на карте «%s», сейчас открыта «%s». Запуск разрешён, но физика и тайминги карты могут отличаться.",
			aStoredMapName, pCurrentMap);
		GameClient()->Echo(aMessage);

		// TP routes remain active on other maps: the route detector resolves
		// the saved TP number against this map's actual teleport input/output tiles.
		if(m_MacroRouteActive && !IsMacroRouteSwitch)
			GameClient()->Echo("TP-маршрут ищет телепорты по текущей карте, а не по старым координатам.");
	}

	// Start on the currently selected tee when possible. Remap the recorded role,
	// so a one-tee macro can also be replayed on the other connected tee.
	int PlaybackDummy = std::clamp(g_Config.m_ClDummy, 0, NUM_DUMMIES - 1);
	const int FirstFrameConnection = MacroConnectionFromStoredClientId(vLoadedFrames.front().m_ClientId);
	if(GameClient()->m_aLocalIds[PlaybackDummy] < 0)
		PlaybackDummy = 1 - PlaybackDummy;
	bool NeedsOtherConnection = false;
	for(const SMacroFrame &Frame : vLoadedFrames)
	{
		const int Connection = MacroConnectionFromStoredClientId(Frame.m_ClientId);
		if(FirstFrameConnection >= 0 && Connection >= 0 && Connection != FirstFrameConnection)
			NeedsOtherConnection = true;
		if(Frame.m_SecondaryHasState)
			NeedsOtherConnection = true;
	}
	if(NeedsOtherConnection && GameClient()->m_aLocalIds[1 - PlaybackDummy] < 0)
		GameClient()->Echo("Dummy не подключён: кадры его роли будут проиграны на текущем тии.");
	const int PlaybackLocalId = GameClient()->m_aLocalIds[PlaybackDummy];
	if(PlaybackLocalId < 0 || PlaybackLocalId >= MAX_CLIENTS ||
		!GameClient()->m_PredictedWorld.GetCharacterById(PlaybackLocalId))
	{
		GameClient()->Echo("Для воспроизведения нужен доступный персонаж: основной тии или дамми.");
		return false;
	}

	m_vMacroFrames = std::move(vLoadedFrames);
	m_vMacroFrameTicks = std::move(vLoadedFrameTicks);
	for(int Connection = 0; Connection < NUM_DUMMIES; ++Connection)
		m_avMacroInputSamples[Connection] = std::move(vLoadedInputSamples[Connection]);
	m_vMacroEvents = std::move(vLoadedEvents);
	// The same imported controls are used for manual overrides during playback.
	ImportMacroBinds();
	str_copy(m_aMacroMapName, aStoredMapName[0] ? aStoredMapName : pCurrentMap);
	m_MacroRecordingRate = std::clamp((int)RecordedRate, 1, (int)SERVER_TICK_SPEED);
	// Replay consumes one recorded physics tick for every server tick. No
	// sub-tick or playback-rate scaling is applied to movement or aim input.
	m_MacroPlaybackRate = SERVER_TICK_SPEED;
	if(m_MacroPracticeActive)
		m_MacroPracticeWorld.SetGameTickSpeed(SERVER_TICK_SPEED);

	if(!IsMacroRouteSwitch)
	{
		m_MacroPlaybackOriginalDummy = g_Config.m_ClDummy;
		for(int Dummy = 0; Dummy < NUM_DUMMIES; ++Dummy)
		{
			m_aMacroPlaybackSavedMousePos[Dummy] = m_aMousePos[Dummy];
			m_aMacroPlaybackSavedShowHookColl[Dummy] = m_aShowHookColl[Dummy];
		}
		m_MacroPlaybackSavedMousePosValid = true;
		m_MacroPlaybackSavedShowHookCollValid = true;
	}
	m_MacroPlaybackManualDummyOverride = false;
	m_MacroPlaybackDummySwapOffset = 0;
	g_Config.m_ClDummy = PlaybackDummy;
	m_MacroPlaybackDummy = PlaybackDummy;

	if(IsMacroRouteSwitch)
		std::copy(std::begin(aRouteConnectionsUsed), std::end(aRouteConnectionsUsed), std::begin(m_aMacroPlaybackConnectionUsed));
	else
		std::fill(std::begin(m_aMacroPlaybackConnectionUsed), std::end(m_aMacroPlaybackConnectionUsed), false);
	m_aMacroPlaybackConnectionUsed[PlaybackDummy] = true;
	std::fill(std::begin(m_aMacroPlaybackWeaponOverride), std::end(m_aMacroPlaybackWeaponOverride), -1);
	std::fill(std::begin(m_aMacroPickupWeaponOverride), std::end(m_aMacroPickupWeaponOverride), -1);
	std::fill(std::begin(m_aMacroLiveFireOffset), std::end(m_aMacroLiveFireOffset), 0);
	std::fill(std::begin(m_aMacroLiveNextWeaponOffset), std::end(m_aMacroLiveNextWeaponOffset), 0);
	std::fill(std::begin(m_aMacroLivePrevWeaponOffset), std::end(m_aMacroLivePrevWeaponOffset), 0);
	std::fill(std::begin(m_aMacroManualDirectionActive), std::end(m_aMacroManualDirectionActive), false);
	std::fill(std::begin(m_aMacroManualJumpActive), std::end(m_aMacroManualJumpActive), false);
	std::fill(std::begin(m_aMacroManualHookActive), std::end(m_aMacroManualHookActive), false);
	std::fill(std::begin(m_aMacroManualAimActive), std::end(m_aMacroManualAimActive), false);

	for(int Connection = 0; Connection < NUM_DUMMIES; ++Connection)
	{
		CNetObj_PlayerInput Neutral = m_aLastData[Connection];
		Neutral.m_Direction = 0;
		Neutral.m_Jump = 0;
		Neutral.m_Hook = 0;
		Neutral.m_WantedWeapon = 0;
		Neutral.m_PlayerFlags = PLAYERFLAG_PLAYING;
		Neutral.m_TargetX = 1;
		Neutral.m_TargetY = 0;
		if(Neutral.m_Fire & 1)
			++Neutral.m_Fire;
		if(Neutral.m_NextWeapon & 1)
			++Neutral.m_NextWeapon;
		if(Neutral.m_PrevWeapon & 1)
			++Neutral.m_PrevWeapon;
		Neutral.m_Fire &= INPUT_STATE_MASK;
		Neutral.m_NextWeapon &= INPUT_STATE_MASK;
		Neutral.m_PrevWeapon &= INPUT_STATE_MASK;
		m_aInputData[Connection] = Neutral;
		m_aInputDirectionLeft[Connection] = false;
		m_aInputDirectionRight[Connection] = false;
		m_aManualHook[Connection] = false;
		m_aShotAimPreviousFire[Connection] = false;
	}

	m_MacroPlaybackIndex = 0;
	m_MacroStartFrameIndex = 0;
	m_MacroDisplayedTick = 1;
	SeekMacroEventsToTick(0);
	m_MacroCurrentFrame = {};
	m_MacroHasCurrentFrame = false;
	m_MacroHoldCurrentFrame = false;
	m_MacroPlaybackSeekTargetIndex = -1;
	m_MacroStopAtTickArmed = false;
	m_MacroPlaybackPaused = false;
	m_MacroPlaybackManualDummyOverride = FirstFrameConnection >= 0 && FirstFrameConnection != PlaybackDummy;
	m_MacroPlaybackDummySwapOffset = m_MacroPlaybackManualDummyOverride ? (FirstFrameConnection ^ PlaybackDummy) : 0;
	m_MacroPlaybackOwnsDummy = false;
	m_MacroPlaybackOwnsPractice = false;
	m_MacroPlaybackHistoryAvailable = true;
	m_MacroPlaybackObserverReleasePending = false;
	m_MacroPlaybackStartPending = true;
	m_MacroPlaybackLastTick = Client()->PredGameTick(PlaybackDummy);
	m_MacroPlaybackLastInputSendTick = m_MacroPlaybackLastTick;
	m_MacroPlaybackSendAccumulator = 0;
	m_MacroPracticeAccumulator = 0;
	m_MacroPracticePhysicsRemainder = 0;
	m_MacroPracticeLastServerTick = Client()->PredGameTick(PlaybackDummy);
	m_MacroPracticeWaiting = false;
	m_MacroRecording = false;
	m_MacroRecordingPaused = false;
	m_MacroPlaying = true;
	m_MacroPlaybackLive = true;
	str_copy(m_aMacroPlaybackName, aName);
	m_aRecordingMacroName[0] = '\0';
	if(m_MacroRouteActive && !IsMacroRouteSwitch)
	{
		const int RouteClientId = GameClient()->m_aLocalIds[m_MacroPlaybackDummy];
		CCharacter *pRouteCharacter = GameClient()->m_PredictedWorld.GetCharacterById(RouteClientId);
		if(pRouteCharacter)
		{
			m_MacroRoutePreviousPos = pRouteCharacter->Core()->m_Pos;
			m_MacroRoutePreviousPosValid = true;
			m_MacroRoutePreviousConnection = m_MacroPlaybackDummy;
		}
		else
		{
			m_MacroRoutePreviousPosValid = false;
			m_MacroRoutePreviousConnection = -1;
		}
	}

	char aMessage[160];
	str_format(aMessage, sizeof(aMessage), "Запущен макрос «%s»: %d тиков, скорость %d тик/с.",
		aName, (int)m_vMacroFrames.size(), m_MacroPlaybackRate);
	GameClient()->Echo(aMessage);
	return true;
}
bool CControls::DeleteMacro(const char *pName)
{
	char aPath[160], aRoutePath[160];
	if(!MacroFilePath(pName, aPath, sizeof(aPath)) || IsMacroPinned(pName))
		return false;
	if(!Storage()->RemoveFile(aPath, IStorage::TYPE_SAVE))
		return false;
	if(MacroRoutePath(pName, aRoutePath, sizeof(aRoutePath)) &&
		Storage()->FileExists(aRoutePath, IStorage::TYPE_SAVE))
		Storage()->RemoveFile(aRoutePath, IStorage::TYPE_SAVE);
	return true;
}

bool CControls::RenameMacro(const char *pOldName, const char *pNewName)
{
	char aOldPath[160];
	char aNewPath[160];
	char aOldPinPath[180];
	char aNewPinPath[180];
	char aOldRoutePath[160], aNewRoutePath[160];
	const bool HasRoutePath = MacroRoutePath(pOldName, aOldRoutePath, sizeof(aOldRoutePath));
	if(!MacroFilePath(pOldName, aOldPath, sizeof(aOldPath)) ||
		!MacroFilePath(pNewName, aNewPath, sizeof(aNewPath)) ||
		!MacroPinPath(pOldName, aOldPinPath, sizeof(aOldPinPath)) ||
		!MacroPinPath(pNewName, aNewPinPath, sizeof(aNewPinPath)))
		return false;
	if(str_comp(pOldName, pNewName) == 0)
		return true;

	IOHANDLE Existing = Storage()->OpenFile(aNewPath, IOFLAG_READ, IStorage::TYPE_SAVE);
	if(Existing || Storage()->FileExists(aNewPinPath, IStorage::TYPE_SAVE))
	{
		if(Existing)
			io_close(Existing);
		GameClient()->Echo("Макрос с таким названием уже существует.");
		return false;
	}

	const bool WasPinned = Storage()->FileExists(aOldPinPath, IStorage::TYPE_SAVE);
	if(!Storage()->RenameFile(aOldPath, aNewPath, IStorage::TYPE_SAVE))
	{
		GameClient()->Echo("Не удалось переименовать макрос.");
		return false;
	}
	if(WasPinned && !Storage()->RenameFile(aOldPinPath, aNewPinPath, IStorage::TYPE_SAVE))
	{
		Storage()->RenameFile(aNewPath, aOldPath, IStorage::TYPE_SAVE);
		GameClient()->Echo("Не удалось сохранить закрепление макроса при переименовании.");
		return false;
	}
	if(HasRoutePath && Storage()->FileExists(aOldRoutePath, IStorage::TYPE_SAVE))
	{
		if(!MacroRoutePath(pNewName, aNewRoutePath, sizeof(aNewRoutePath)) ||
			Storage()->FileExists(aNewRoutePath, IStorage::TYPE_SAVE) ||
			!Storage()->RenameFile(aOldRoutePath, aNewRoutePath, IStorage::TYPE_SAVE))
		{
			if(WasPinned && Storage()->FileExists(aNewPinPath, IStorage::TYPE_SAVE))
				Storage()->RenameFile(aNewPinPath, aOldPinPath, IStorage::TYPE_SAVE);
			Storage()->RenameFile(aNewPath, aOldPath, IStorage::TYPE_SAVE);
			return false;
		}
	}
	return true;
}

void CControls::ConMacroPractice(IConsole::IResult *pResult, void *pUserData)
{
	CControls *pSelf = (CControls *)pUserData;
	if(pSelf->m_MacroRecording)
	{
		pSelf->GameClient()->Echo("Сначала останови запись макроса.");
		return;
	}

	if(pSelf->m_MacroPracticeActive)
	{
		pSelf->StopMacroPractice();
		pSelf->GameClient()->Echo("FP-практика выключена.");
	}
	else
	{
		pSelf->StartMacroPractice();
	}
}

void CControls::SetMacroFlyButton(bool Pressed)
{
	// Match DDNet's native hold bind: +toggle cl_dummy_hammer 1 0.
	g_Config.m_ClDummyHammer = Pressed ? 1 : 0;
}

void CControls::ConMacroPracticeFlyInput(IConsole::IResult *pResult, void *pUserData)
{
	CControls *pSelf = static_cast<CControls *>(pUserData);
	const bool Pressed = pResult->GetInteger(0) != 0;
	pSelf->SetMacroFlyButton(Pressed);
	if(!pSelf->m_MacroPracticeActive)
	{
		pSelf->m_MacroLiveFlyHeld = Pressed;
		return; // Live mode uses the native DDNet dummy-hammer packet path.
	}
	if(pSelf->m_MacroPracticeFlyHeld == Pressed)
		return;

	pSelf->m_MacroPracticeFlyHeld = Pressed;
	pSelf->m_MacroPracticeDummyInput.m_PlayerFlags = PLAYERFLAG_PLAYING;
	pSelf->m_MacroPracticeDummyInput.m_Direction = 0;
	pSelf->m_MacroPracticeDummyInput.m_Jump = 0;
	pSelf->m_MacroPracticeDummyInput.m_Hook = 0;
	pSelf->m_MacroPracticeDummyInput.m_WantedWeapon = Pressed ? WEAPON_HAMMER + 1 : 0;
	if(pSelf->m_MacroPracticeDummyInput.m_TargetX == 0 && pSelf->m_MacroPracticeDummyInput.m_TargetY == 0)
		pSelf->m_MacroPracticeDummyInput.m_TargetX = 1;

	int &Fire = pSelf->m_MacroPracticeDummyInput.m_Fire;
	if((Fire & 1) != (Pressed ? 1 : 0))
		++Fire;
	Fire &= INPUT_STATE_MASK;
	pSelf->m_MacroPracticeFlyReleasePending = !Pressed;
}

void CControls::ConMacroRecord(IConsole::IResult *pResult, void *pUserData)
{
	((CControls *)pUserData)->StartMacroRecording();
}

void CControls::ConMacroStop(IConsole::IResult *pResult, void *pUserData)
{
	((CControls *)pUserData)->StopMacroRecording();
}

void CControls::ConMacroSave(IConsole::IResult *pResult, void *pUserData)
{
	CControls *pSelf = (CControls *)pUserData;
	if(!pSelf->SaveMacro(pResult->GetString(0)))
		pSelf->GameClient()->Echo("Не удалось сохранить макрос. Сначала остановите запись и введите допустимое название.");
	else
		pSelf->GameClient()->Echo("Макрос сохранён");
}

void CControls::ConMacroPlay(IConsole::IResult *pResult, void *pUserData)
{
	CControls *pSelf = (CControls *)pUserData;
	if(!pSelf->PlayMacro(pResult->GetString(0)))
		pSelf->GameClient()->Echo("Не удалось запустить макрос. Проверьте название и файл.");
}

void CControls::ConMacroPlayFirst(IConsole::IResult *pResult, void *pUserData)
{
	(void)pResult;
	CControls *pSelf = (CControls *)pUserData;
	if(!pSelf->PlayMacro(nullptr))
		pSelf->GameClient()->Echo("Не удалось запустить первый сохранённый макрос. Проверьте, что макрос сохранён.");
}

void CControls::ConMacroDelete(IConsole::IResult *pResult, void *pUserData)
{
	CControls *pSelf = (CControls *)pUserData;
	if(!pSelf->DeleteMacro(pResult->GetString(0)))
		pSelf->GameClient()->Echo("Не удалось удалить макрос. Проверьте название.");
	else
		pSelf->GameClient()->Echo("Макрос удалён");
}

void CControls::ConMacroRewind(IConsole::IResult *pResult, void *pUserData)
{
	CControls *pSelf = (CControls *)pUserData;
	const bool Pressed = pResult->GetInteger(0) != 0;
	if(Pressed)
	{
		if(!pSelf->m_MacroRewindHeld)
		{
			pSelf->m_MacroRewindHeld = true;
			pSelf->m_MacroRewindHeldSince = time_get();
			pSelf->m_MacroRewindNextRepeat = pSelf->m_MacroRewindHeldSince + time_freq() * 3 / 10;
			pSelf->SeekMacro(-pSelf->MacroSeekStep(), true, true);
		}
	}
	else
	{
		pSelf->m_MacroRewindHeld = false;
		pSelf->m_MacroRewindHeldSince = 0;
		pSelf->m_MacroRewindNextRepeat = 0;
	}
}

void CControls::ConMacroSeek(IConsole::IResult *pResult, void *pUserData)
{
	if(pResult->GetInteger(0) == 0)
		return;

	CControls *pSelf = (CControls *)pUserData;
	if(pSelf->GameClient()->m_Chat.IsActive() || pSelf->GameClient()->m_Menus.IsActive())
		return;

	pSelf->SeekMacro(pSelf->MacroSeekStep(), true, true);
}

void CControls::ConMacroRewindStep(IConsole::IResult *pResult, void *pUserData)
{
	(void)pResult;
	CControls *pSelf = (CControls *)pUserData;
	if(pSelf->GameClient()->m_Chat.IsActive() || pSelf->GameClient()->m_Menus.IsActive())
		return;
	pSelf->SeekMacro(-pSelf->MacroSeekStep(), true, true);
}

void CControls::ConMacroForwardStep(IConsole::IResult *pResult, void *pUserData)
{
	(void)pResult;
	CControls *pSelf = (CControls *)pUserData;
	if(pSelf->GameClient()->m_Chat.IsActive() || pSelf->GameClient()->m_Menus.IsActive())
		return;
	pSelf->SeekMacro(pSelf->MacroSeekStep(), true, true);
}

bool CControls::RewindMacroRecording()
{
	if(!m_MacroRecording || !m_MacroPracticeActive)
	{
		GameClient()->Echo("Отмотка доступна только во время записи макроса.");
		return false;
	}
	if(!SeekMacro(-MacroSeekStep(), true, false))
	{
		GameClient()->Echo("Не удалось отмотать запись. Убедись, что уже записан хотя бы один тик.");
		return false;
	}
	return true;
}

void CControls::ConMacroRecordRewind(IConsole::IResult *pResult, void *pUserData)
{
	(void)pResult;
	CControls *pSelf = (CControls *)pUserData;
	if(pSelf->GameClient()->m_Chat.IsActive() || pSelf->GameClient()->m_Menus.IsActive())
		return;
	pSelf->RewindMacroRecording();
}

void CControls::ConMacroGoto(IConsole::IResult *pResult, void *pUserData)
{
	CControls *pSelf = (CControls *)pUserData;
	if(pSelf->GameClient()->m_Chat.IsActive() || pSelf->GameClient()->m_Menus.IsActive())
		return;

	const int TargetTick = pResult->GetInteger(0);
	if(TargetTick < 1)
	{
		pSelf->GameClient()->Echo("Укажи номер тика от 1 до длины макроса.");
		return;
	}
	const int CurrentTick = pSelf->m_MacroRecording ? pSelf->MacroFrameCount() :
							  (pSelf->m_MacroDisplayedTick > 0 ? pSelf->m_MacroDisplayedTick : (int)pSelf->m_MacroPlaybackIndex + 1);
	pSelf->SeekMacro(TargetTick - CurrentTick, true, true);
}

void CControls::ConMacroStopAtTick(IConsole::IResult *pResult, void *pUserData)
{
	(void)pResult;
	CControls *pSelf = (CControls *)pUserData;
	if((!pSelf->m_MacroPracticeActive && !pSelf->m_MacroPlaybackLive) || !pSelf->m_MacroPlaying)
	{
		pSelf->GameClient()->Echo("Сначала запусти сохранённый макрос.");
		return;
	}

	const int StopTick = g_Config.m_ClMacroStopTick;
	if(StopTick < 1 || StopTick > (int)pSelf->m_vMacroFrames.size())
	{
		pSelf->GameClient()->Echo("Укажи тик остановки от 1 до длины макроса в разделе «Кнопки».");
		return;
	}

	// Stop locally after the selected FP frame has completed its physics tick.
	pSelf->m_MacroStopAtTickArmed = true;
	char aMessage[128];
	str_format(aMessage, sizeof(aMessage), "Макрос остановится на тике %d.", StopTick);
	pSelf->GameClient()->Echo(aMessage);
}

void CControls::ConMacroGotoConfigured(IConsole::IResult *pResult, void *pUserData)
{
	(void)pResult;
	CControls *pSelf = (CControls *)pUserData;
	if(pSelf->GameClient()->m_Chat.IsActive() || pSelf->GameClient()->m_Menus.IsActive())
		return;
	if((!pSelf->m_MacroPracticeActive && !pSelf->m_MacroPlaybackLive && !pSelf->m_MacroPlaybackHistoryAvailable) || pSelf->m_vMacroFrames.empty())
	{
		pSelf->GameClient()->Echo("Сначала начни запись или запусти сохранённый макрос.");
		return;
	}

	const int TargetTick = g_Config.m_ClMacroGotoTick;
	if(TargetTick < 1 || TargetTick > (int)pSelf->m_vMacroFrames.size())
	{
		pSelf->GameClient()->Echo("Укажи тик перехода в пределах длины макроса.");
		return;
	}
	const int CurrentTick = pSelf->m_MacroRecording ? pSelf->MacroFrameCount() :
							  (pSelf->m_MacroDisplayedTick > 0 ? pSelf->m_MacroDisplayedTick : (int)pSelf->m_MacroPlaybackIndex + 1);
	if(!pSelf->SeekMacro(TargetTick - CurrentTick, true, true))
		pSelf->GameClient()->Echo("Не удалось восстановить выбранный тик. Проверь, что макрос содержит данные состояния.");
}

int CControls::ImportMacroBinds()
{
	if(m_MacroBindsImported)
		return 0;

	struct SImportEntry
	{
		const char *m_pOriginal;
		const char *m_pMacro;
	};
	static constexpr SImportEntry s_aEntries[] = {
		{"+left", "+macro_left"},
		{"+right", "+macro_right"},
		{"+jump", "+macro_jump"},
		{"+hook", "+macro_hook"},
		{"+showhookcoll", "+macro_showhookcoll"},
		{"+fire", "+macro_fire"},
		{"+weapon1", "+macro_weapon1"},
		{"+weapon2", "+macro_weapon2"},
		{"+weapon3", "+macro_weapon3"},
		{"+weapon4", "+macro_weapon4"},
		{"+weapon5", "+macro_weapon5"},
		{"+nextweapon", "+macro_nextweapon"},
		{"+prevweapon", "+macro_prevweapon"},
		{"+fly", "+macro_fly"},
	};

	auto ConvertBind = [&](const char *pCommand, bool ToMacro) {
		const std::string Original = pCommand ? pCommand : "";
		std::string Converted;
		size_t SegmentStart = 0;
		bool InQuotes = false;
		bool Escaped = false;
		auto AppendSegment = [&](size_t SegmentEnd) {
			size_t TokenStart = SegmentStart;
			while(TokenStart < SegmentEnd && std::isspace((unsigned char)Original[TokenStart]))
				++TokenStart;
			size_t TokenEnd = TokenStart;
			while(TokenEnd < SegmentEnd && !std::isspace((unsigned char)Original[TokenEnd]))
				++TokenEnd;
			const std::string CommandName = Original.substr(TokenStart, TokenEnd - TokenStart);
			const SImportEntry *pMatched = nullptr;
			for(const SImportEntry &Entry : s_aEntries)
			{
				const char *pFrom = ToMacro ? Entry.m_pOriginal : Entry.m_pMacro;
				if(str_comp_nocase(CommandName.c_str(), pFrom) == 0)
				{
					pMatched = &Entry;
					break;
				}
			}
			if(pMatched)
			{
				Converted.append(Original, SegmentStart, TokenStart - SegmentStart);
				Converted += ToMacro ? pMatched->m_pMacro : pMatched->m_pOriginal;
				Converted.append(Original, TokenEnd, SegmentEnd - TokenEnd);
			}
			else
				Converted.append(Original, SegmentStart, SegmentEnd - SegmentStart);
		};
		for(size_t i = 0; i <= Original.size(); ++i)
		{
			const bool AtEnd = i == Original.size();
			const char Ch = AtEnd ? ';' : Original[i];
			if(!AtEnd && Escaped)
			{
				Escaped = false;
				continue;
			}
			if(!AtEnd && Ch == '\\')
			{
				Escaped = true;
				continue;
			}
			if(!AtEnd && Ch == '"')
				InQuotes = !InQuotes;
			if(AtEnd || (Ch == ';' && !InQuotes))
			{
				AppendSegment(i);
				if(!AtEnd)
					Converted.push_back(';');
				SegmentStart = i + 1;
			}
		}
		return Converted;
	};

	int Imported = 0;
	m_vMacroSavedBinds.clear();
	for(int Modifier = KeyModifier::NONE; Modifier < KeyModifier::COMBINATION_COUNT; ++Modifier)
	{
		for(int KeyId = KEY_FIRST; KeyId < KEY_LAST; ++KeyId)
		{
			const CBindSlot Slot(KeyId, Modifier);
			const char *pCurrentCommand = GameClient()->m_Binds.Get(Slot);
			const std::string Current = pCurrentCommand ? pCurrentCommand : "";
			const std::string Converted = ConvertBind(Current.c_str(), true);
			if(Converted != Current)
			{
				m_vMacroSavedBinds.push_back({KeyId, Modifier, Current});
				GameClient()->m_Binds.Bind(KeyId, Converted.c_str(), false, Modifier);
				++Imported;
			}
			else
			{
				// Some older client builds already left +macro_* commands in
				// config.cfg. Reconstruct their original command so this session
				// can still restore the user's normal movement binds on exit.
				const std::string Restored = ConvertBind(Current.c_str(), false);
				if(Restored != Current)
					m_vMacroSavedBinds.push_back({KeyId, Modifier, Restored});
			}
		}
	}

	m_MacroBindsImported = !m_vMacroSavedBinds.empty();
	if(Imported > 0)
	{
		char aMessage[160];
		str_format(aMessage, sizeof(aMessage),
			"Временно подключено игровых биндов для макроса: %d. Исходные бинды вернутся после остановки.",
			Imported);
		GameClient()->Echo(aMessage);
	}
	else if(m_MacroBindsImported)
		GameClient()->Echo("Макро-управление включено. Исходные бинды будут восстановлены при выходе.");
	else
		GameClient()->Echo("Игровые бинды для макроса не найдены.");
	return Imported;
}

void CControls::RestoreMacroBinds()
{
	if(!m_MacroBindsImported && m_vMacroSavedBinds.empty())
		return;

	for(const SMacroSavedBind &Bind : m_vMacroSavedBinds)
		GameClient()->m_Binds.Bind(Bind.m_Key, Bind.m_Command.c_str(), false, Bind.m_Modifier);
	m_vMacroSavedBinds.clear();
	m_MacroBindsImported = false;
}

void CControls::ToggleMacroPause()
{
	if(!m_MacroPracticeActive && !m_MacroPlaybackLive)
		return;

	if(m_MacroRecording)
	{
		m_MacroRecordingPaused = !m_MacroRecordingPaused;
		m_MacroPracticeAccumulator = 0;
		m_MacroPracticePhysicsRemainder = 0;
		m_MacroPracticeLastServerTick = Client()->PredGameTick(g_Config.m_ClDummy);
		GameClient()->Echo(m_MacroRecordingPaused ? "Запись макроса на паузе." : "Запись макроса продолжена.");
		return;
	}

	if(!m_MacroPlaying)
		return;

	m_MacroPlaybackPaused = !m_MacroPlaybackPaused;
	m_MacroPracticeAccumulator = 0;
	m_MacroPracticePhysicsRemainder = 0;
	if(m_MacroPlaybackLive)
	{
		m_MacroPlaybackLastTick = Client()->PredGameTick(m_MacroPlaybackDummy);
		m_MacroPlaybackLastInputSendTick = m_MacroPlaybackLastTick;
		m_MacroPlaybackSendAccumulator = 0;
	}
	if(m_MacroPlaybackPaused)
	{
		GameClient()->Echo("Макрос на паузе.");
	}
	else
	{
		m_MacroPracticeLastServerTick = Client()->PredGameTick(g_Config.m_ClDummy);
		GameClient()->Echo("Воспроизведение макроса продолжено.");
	}
}

void CControls::ConMacroPause(IConsole::IResult *pResult, void *pUserData)
{
	(void)pResult;
	((CControls *)pUserData)->ToggleMacroPause();
}

int CControls::MacroSeekStep() const
{
	return std::clamp(g_Config.m_ClMacroRewindStep, 1, 250);
}

void CControls::SetMacroSeekStep(int Step)
{
	g_Config.m_ClMacroRewindStep = std::clamp(Step, 1, 250);
}

void CControls::OnMacroPracticeDummySwap()
{
	if(m_MacroPlaybackLive && m_MacroPlaying)
	{
		const int RequestedDummy = g_Config.m_ClDummy;
		if(RequestedDummy >= 0 && RequestedDummy < NUM_DUMMIES &&
			GameClient()->m_aLocalIds[RequestedDummy] >= 0)
		{
			int CurrentRecordedConnection = -1;
			if(m_MacroHasCurrentFrame)
				CurrentRecordedConnection = MacroConnectionFromStoredClientId(m_MacroCurrentFrame.m_ClientId);
			else if(!m_vMacroFrames.empty())
			{
				const int NextFrameIndex = std::clamp((int)m_MacroPlaybackIndex, 0, (int)m_vMacroFrames.size() - 1);
				CurrentRecordedConnection = MacroConnectionFromStoredClientId(m_vMacroFrames[NextFrameIndex].m_ClientId);
			}
			if(CurrentRecordedConnection < 0)
				CurrentRecordedConnection = m_MacroPlaybackDummy;
			m_MacroPlaybackDummySwapOffset = RequestedDummy ^ CurrentRecordedConnection;
			m_MacroPlaybackDummy = RequestedDummy;
			m_aMacroPlaybackConnectionUsed[RequestedDummy] = true;
			m_aMacroPlaybackConnectionUsed[1 - RequestedDummy] = true;
			m_MacroPlaybackManualDummyOverride = true;
			m_MacroPlaybackOriginalDummy = RequestedDummy;
			// Re-anchor to the selected connection without dropping fractional
			// playback time, so a tee swap cannot skip or duplicate a macro tick.
			m_MacroPlaybackLastTick = Client()->PredGameTick(RequestedDummy);
			m_MacroPlaybackLastInputSendTick = m_MacroPlaybackLastTick;
			m_MacroPlaybackSendAccumulator = 0;
			if(m_MacroHasCurrentFrame)
			{
				const int PreviousFrameIndex = m_MacroDisplayedTick - 1;
				RebaseMacroPlaybackCounters(RequestedDummy, PreviousFrameIndex);
				RebaseMacroPlaybackCounters(1 - RequestedDummy, PreviousFrameIndex);

				// Immediately put the displayed frame on the newly selected tee.
				// Otherwise the first packet after a manual swap may use stale input.
				CNetObj_PlayerInput ActiveInput = m_MacroCurrentFrame.m_Input;
				int RecordedSecondaryConnection = -1;
				if(m_MacroCurrentFrame.m_SecondaryHasState)
					RecordedSecondaryConnection = MacroConnectionFromStoredClientId(m_MacroCurrentFrame.m_SecondaryClientId);
				int MappedSecondaryConnection = -1;
				if(RecordedSecondaryConnection >= 0)
					MappedSecondaryConnection = RecordedSecondaryConnection ^ m_MacroPlaybackDummySwapOffset;
				if(m_MacroCurrentFrame.m_SecondaryHasState && MappedSecondaryConnection == RequestedDummy)
					ActiveInput = m_MacroCurrentFrame.m_SecondaryInput;
				ActiveInput.m_Fire = (ActiveInput.m_Fire + m_aMacroLiveFireOffset[RequestedDummy]) & INPUT_STATE_MASK;
				ActiveInput.m_NextWeapon = (ActiveInput.m_NextWeapon + m_aMacroLiveNextWeaponOffset[RequestedDummy]) & INPUT_STATE_MASK;
				ActiveInput.m_PrevWeapon = (ActiveInput.m_PrevWeapon + m_aMacroLivePrevWeaponOffset[RequestedDummy]) & INPUT_STATE_MASK;
				ActiveInput.m_PlayerFlags = m_aInputData[RequestedDummy].m_PlayerFlags;
				if(m_aMacroPlaybackWeaponOverride[RequestedDummy] > 0)
					ActiveInput.m_WantedWeapon = m_aMacroPlaybackWeaponOverride[RequestedDummy];
				if(m_aMacroManualDirectionActive[RequestedDummy])
					ActiveInput.m_Direction = m_aInputDirectionLeft[RequestedDummy] == m_aInputDirectionRight[RequestedDummy] ? 0 :
																		    (m_aInputDirectionLeft[RequestedDummy] ? -1 : 1);
				if(m_aMacroManualJumpActive[RequestedDummy])
					ActiveInput.m_Jump = m_aInputData[RequestedDummy].m_Jump;
				if(m_aMacroManualHookActive[RequestedDummy])
					ActiveInput.m_Hook = m_aInputData[RequestedDummy].m_Hook;
				if(m_aMacroManualAimActive[RequestedDummy])
				{
					ActiveInput.m_TargetX = (int)m_aMousePos[RequestedDummy].x;
					ActiveInput.m_TargetY = (int)m_aMousePos[RequestedDummy].y;
				}
				m_aInputData[RequestedDummy] = ActiveInput;
				m_aMousePos[RequestedDummy] = vec2(ActiveInput.m_TargetX, ActiveInput.m_TargetY);
				m_aShowHookColl[RequestedDummy] = m_MacroCurrentFrame.m_ShowHookColl;
			}
			else
			{
				RebaseMacroPlaybackCounters(RequestedDummy, m_MacroStartFrameIndex - 1);
				RebaseMacroPlaybackCounters(1 - RequestedDummy, m_MacroStartFrameIndex - 1);
			}
			m_MacroRoutePreviousPosValid = false;
			m_MacroRoutePreviousConnection = -1;
			GameClient()->Echo("Макрос продолжает воспроизведение на выбранном тии.");
		}
		return;
	}

	if(!m_MacroPracticeActive)
		return;

	const int RequestedDummy = std::clamp(g_Config.m_ClDummy, 0, NUM_DUMMIES - 1);
	const int RequestedLocalId = GameClient()->m_aLocalIds[RequestedDummy];
	if(RequestedLocalId < 0 || RequestedLocalId >= MAX_CLIENTS)
	{
		m_MacroPracticeDummySwapPending = false;
		return;
	}
	if(m_MacroPlaying)
	{
		const int NextFrameIndex = std::clamp((int)m_MacroPlaybackIndex, 0, (int)m_vMacroFrames.size() - 1);
		const int RecordedConnection = !m_vMacroFrames.empty() ?
						       MacroConnectionFromStoredClientId(m_vMacroFrames[NextFrameIndex].m_ClientId) :
						       -1;
		m_MacroPlaybackDummySwapOffset = RecordedConnection >= 0 ?
							 (RequestedDummy ^ RecordedConnection) :
							 0;
		m_MacroPlaybackManualDummyOverride = true;
	}

	// OnUpdate refreshes the new connection's private clone before switching.
	// This avoids stale snapshot coordinates and preserves both tees' physics.
	m_MacroPracticeDummySwapPending = true;
}

void CControls::OnMacroObserverInputSent(const CNetObj_PlayerInput &Input)
{
	const int ObserverDummy = 1 - g_Config.m_ClDummy;
	if(ObserverDummy >= 0 && ObserverDummy < NUM_DUMMIES)
		m_aLastData[ObserverDummy] = Input;
}

vec2 CControls::MacroPracticePosition()
{
	if(m_MacroPracticeActive)
	{
		const CCharacter *pCharacter = m_MacroPracticeWorld.GetCharacterById(m_MacroPracticeLocalId);
		if(pCharacter)
			return pCharacter->Core()->m_Pos;
	}
	return GameClient()->m_LocalCharacterPos;
}

int CControls::MacroPracticeRate() const
{
	return std::clamp(g_Config.m_ClMacroPracticeRate, 1, (int)SERVER_TICK_SPEED);
}

bool CControls::RebuildMacroWorldToPosition(int Position)
{
	if(!m_MacroPracticeActive || !m_MacroPracticeBaselineValid ||
		Position < 0 || Position > (int)m_vMacroFrames.size())
	{
		return false;
	}

	const bool WasRecording = m_MacroRecording;
	const bool WasRecordingPaused = m_MacroRecordingPaused;
	const bool WasPlaying = m_MacroPlaying;
	const bool WasPlaybackPaused = m_MacroPlaybackPaused;
	const bool WasPlaybackOwnsPractice = m_MacroPlaybackOwnsPractice;

	// Replace the complete practice world, not just the active tee. This
	// restores the second tee, all moving entities, pickups and switchers.
	CopyMacroPracticeWorldDetached(m_MacroPracticeWorld, m_MacroPracticeStartWorld);
	m_MacroPracticeLocalId = m_MacroPracticeStartLocalId;
	m_MacroPracticeWorld.m_LocalClientId = m_MacroPracticeLocalId;
	for(const int LocalId : GameClient()->m_aLocalIds)
	{
		if(CCharacter *pLocalCopy = m_MacroPracticeWorld.GetCharacterById(LocalId))
		{
			CNetObj_PlayerInput Input = pLocalCopy->GetInput();
			Input.m_Direction = 0;
			Input.m_Jump = 0;
			Input.m_WantedWeapon = 0;
			if(Input.m_Fire & 1)
				++Input.m_Fire;
			if(Input.m_NextWeapon & 1)
				++Input.m_NextWeapon;
			if(Input.m_PrevWeapon & 1)
				++Input.m_PrevWeapon;
			Input.m_Fire &= INPUT_STATE_MASK;
			Input.m_NextWeapon &= INPUT_STATE_MASK;
			Input.m_PrevWeapon &= INPUT_STATE_MASK;
			if(Input.m_TargetX == 0 && Input.m_TargetY == 0)
				Input.m_TargetX = 1;
			pLocalCopy->ResetInputState(&Input);
		}
	}
	std::copy(std::begin(m_aMacroPracticeStartSnapshotInitialized),
		std::end(m_aMacroPracticeStartSnapshotInitialized),
		std::begin(m_aMacroPracticeSnapshotInitialized));
	m_MacroPracticeTick = m_MacroPracticeWorld.GameTick();

	std::fill(std::begin(m_aMacroPlaybackWeaponOverride), std::end(m_aMacroPlaybackWeaponOverride), -1);
	std::fill(std::begin(m_aMacroPickupWeaponOverride), std::end(m_aMacroPickupWeaponOverride), -1);
	std::fill(std::begin(m_aMacroLiveFireOffset), std::end(m_aMacroLiveFireOffset), 0);
	std::fill(std::begin(m_aMacroLiveNextWeaponOffset), std::end(m_aMacroLiveNextWeaponOffset), 0);
	std::fill(std::begin(m_aMacroLivePrevWeaponOffset), std::end(m_aMacroLivePrevWeaponOffset), 0);
	std::fill(std::begin(m_aMacroManualDirectionActive), std::end(m_aMacroManualDirectionActive), false);
	std::fill(std::begin(m_aMacroManualJumpActive), std::end(m_aMacroManualJumpActive), false);
	std::fill(std::begin(m_aMacroManualHookActive), std::end(m_aMacroManualHookActive), false);
	std::fill(std::begin(m_aMacroManualAimActive), std::end(m_aMacroManualAimActive), false);
	m_MacroPracticePendingFireTransitions = 0;
	m_MacroPracticePendingNextWeaponTransitions = 0;
	m_MacroPracticePendingPrevWeaponTransitions = 0;
	m_MacroPracticePendingWantedWeapon = 0;
	m_MacroPracticePendingJump = false;
	m_MacroPracticePendingHook = false;
	m_MacroPracticePendingDirectionLeft = false;
	m_MacroPracticePendingDirectionRight = false;
	m_MacroPracticeDirectionLeft = false;
	m_MacroPracticeDirectionRight = false;
	m_MacroPracticeFireCounter = 0;
	m_MacroPracticeFirePressed = false;
	m_MacroPracticeInput = {};
	m_MacroPracticeInput.m_PlayerFlags = PLAYERFLAG_PLAYING;
	m_MacroPracticeInput.m_TargetX = 1;
	m_MacroPracticeAccumulator = 0;
	m_MacroPracticePhysicsRemainder = 0;
	m_MacroPracticeWaiting = false;

	// Replay the timeline from its original full-world snapshot. SimulateMacro
	// applies the saved inputs to the cloned CGameWorld and advances every
	// entity in it, so seeking backward restores the dummy and the rest of the
	// practice scene to that exact point instead of leaving them in the future.
	m_MacroRecording = false;
	m_MacroPlaying = true;
	m_MacroPlaybackPaused = false;
	m_MacroPlaybackIndex = 0;
	m_MacroDisplayedTick = 0;
	CNetObj_PlayerInput IdleInput{};
	IdleInput.m_PlayerFlags = PLAYERFLAG_PLAYING;
	IdleInput.m_TargetX = 1;
	for(int i = 0; i < Position; ++i)
	{
		SimulateMacroPracticeTick(IdleInput, IdleInput);
		if(!m_MacroPracticeActive)
			return false;

		const SMacroFrame &Frame = m_vMacroFrames[i];
		if(!Frame.m_HasCoordinates)
			continue;

		int PrimaryConnection = MacroConnectionFromStoredClientId(Frame.m_ClientId);
		if(PrimaryConnection < 0)
			PrimaryConnection = g_Config.m_ClDummy;
		PrimaryConnection = std::clamp(PrimaryConnection, 0, NUM_DUMMIES - 1);
		int PrimaryClientId = GameClient()->m_aLocalIds[PrimaryConnection];
		if(PrimaryClientId < 0 || PrimaryClientId >= MAX_CLIENTS ||
			!m_MacroPracticeWorld.GetCharacterById(PrimaryClientId))
			PrimaryClientId = m_MacroPracticeLocalId;
		CCharacter *pPrimary = m_MacroPracticeWorld.GetCharacterById(PrimaryClientId);
		if(!pPrimary)
			return false;

		CCharacterCore PrimaryCore = pPrimary->GetCore();
		PrimaryCore.Read(&Frame.m_Core);
		if(Frame.m_HasWeaponInventoryState)
		{
			for(int Weapon = 0; Weapon < NUM_WEAPONS; ++Weapon)
			{
				PrimaryCore.m_aWeapons[Weapon].m_Got = Frame.m_aWeaponGot[Weapon] != 0;
				PrimaryCore.m_aWeapons[Weapon].m_Ammo = Frame.m_aWeaponAmmo[Weapon];
			}
		}
		else if(Frame.m_HasDDNetState)
		{
			for(int Weapon = 0; Weapon < NUM_WEAPONS; ++Weapon)
				PrimaryCore.m_aWeapons[Weapon].m_Ammo = Frame.m_aWeaponAmmo[Weapon];
		}
		pPrimary->SetCore(PrimaryCore);
		pPrimary->m_Pos = PrimaryCore.m_Pos;
		pPrimary->m_PrevPos = pPrimary->m_Pos;
		pPrimary->m_PrevPrevPos = pPrimary->m_Pos;
		pPrimary->SetActiveWeapon(Frame.m_Weapon);
		pPrimary->SetAttackTick(Frame.m_AttackTick);
		pPrimary->m_FreezeTime = Frame.m_FreezeTime;
		pPrimary->m_FrozenLastTick = Frame.m_FrozenLastTick != 0;
		pPrimary->SetInput(&Frame.m_Input);
		pPrimary->m_IsLocal = PrimaryClientId == m_MacroPracticeLocalId;

		if(Frame.m_SecondaryHasState)
		{
			int SecondaryConnection = MacroConnectionFromStoredClientId(Frame.m_SecondaryClientId);
			if(SecondaryConnection < 0 || SecondaryConnection == PrimaryConnection)
				SecondaryConnection = 1 - PrimaryConnection;
			const int SecondaryClientId = GameClient()->m_aLocalIds[SecondaryConnection];
			CCharacter *pSecondary = SecondaryClientId >= 0 ?
							 m_MacroPracticeWorld.GetCharacterById(SecondaryClientId) :
							 nullptr;
			if(!pSecondary || SecondaryClientId == PrimaryClientId)
			{
				// A saved two-tee macro remains usable without a connected dummy.
				continue;
			}

			CCharacterCore SecondaryCore = pSecondary->GetCore();
			SecondaryCore.Read(&Frame.m_SecondaryCore);
			for(int Weapon = 0; Weapon < NUM_WEAPONS; ++Weapon)
			{
				SecondaryCore.m_aWeapons[Weapon].m_Got = Frame.m_aSecondaryWeaponGot[Weapon] != 0;
				SecondaryCore.m_aWeapons[Weapon].m_Ammo = Frame.m_aSecondaryWeaponAmmo[Weapon];
			}
			pSecondary->SetCore(SecondaryCore);
			pSecondary->m_Pos = SecondaryCore.m_Pos;
			pSecondary->m_PrevPos = pSecondary->m_Pos;
			pSecondary->m_PrevPrevPos = pSecondary->m_Pos;
			pSecondary->SetActiveWeapon(Frame.m_SecondaryWeapon);
			pSecondary->SetAttackTick(Frame.m_SecondaryAttackTick);
			pSecondary->m_FreezeTime = Frame.m_SecondaryFreezeTime;
			pSecondary->m_FrozenLastTick = Frame.m_SecondaryFrozenLastTick != 0;
			pSecondary->SetInput(&Frame.m_SecondaryInput);
			pSecondary->m_IsLocal = SecondaryClientId == m_MacroPracticeLocalId;
			pSecondary->m_IsMacroPracticeParked = false;
		}
		m_MacroPracticeTick = Frame.m_Tick;
	}

	m_MacroRecording = WasRecording;
	m_MacroRecordingPaused = WasRecording ? true : WasRecordingPaused;
	m_MacroPlaying = WasPlaying;
	m_MacroPlaybackPaused = WasPlaybackPaused;
	m_MacroPlaybackOwnsPractice = WasPlaybackOwnsPractice;
	m_MacroPlaybackIndex = (std::size_t)Position;
	m_MacroDisplayedTick = Position;
	m_MacroPracticeWaiting = false;
	m_MacroPracticeAccumulator = 0;
	m_MacroPracticePhysicsRemainder = 0;
	m_MacroPracticeLastServerTick = Client()->PredGameTick(g_Config.m_ClDummy);
	m_MacroPlaybackLastTick = -1;
	UpdateMacroPracticeGhost(m_MacroPracticeWorld.GetCharacterById(m_MacroPracticeLocalId));
	return true;
}

bool CControls::SeekMacro(int Offset, bool ShowMessage, bool TeleportLive)
{
	(void)TeleportLive;
	if((!m_MacroPracticeActive && !m_MacroPlaybackLive && !m_MacroPlaybackHistoryAvailable) || m_vMacroFrames.empty())
		return false;

	if(m_MacroRecording)
	{
		// Recording rewind moves the whole practice world backward and truncates
		// the future. Recording remains paused until the user resumes it.
		const int CurrentPosition = (int)m_vMacroFrames.size();
		const int TargetPosition = std::clamp(CurrentPosition + Offset, 0, CurrentPosition);
		if(TargetPosition == CurrentPosition)
		{
			if(ShowMessage)
			{
				char aMessage[96];
				str_format(aMessage, sizeof(aMessage), "Запись уже находится на тике %d.", TargetPosition);
				GameClient()->Echo(aMessage);
			}
			return true;
		}
		const bool ResumeRecordingAfterSeek = !m_MacroRecordingPaused;
		m_MacroRecordingPaused = true;
		if(!RebuildMacroWorldToPosition(TargetPosition))
			return false;
		m_vMacroFrames.resize(TargetPosition);
		if(m_vMacroFrameTicks.size() > m_vMacroFrames.size())
			m_vMacroFrameTicks.resize(m_vMacroFrames.size());
		const uint32_t KeepInputTime = TargetPosition > 0 && (size_t)TargetPosition <= m_vMacroFrameTicks.size() ?
						       m_vMacroFrameTicks[TargetPosition - 1] :
						       0;
		for(auto &vSamples : m_avMacroInputSamples)
		{
			const auto InputEnd = std::upper_bound(vSamples.begin(), vSamples.end(), KeepInputTime,
				[](uint32_t Time, const SMacroInputSample &Sample) { return Time < Sample.m_Tick; });
			vSamples.erase(InputEnd, vSamples.end());
		}
		const auto EventEnd = std::upper_bound(m_vMacroEvents.begin(), m_vMacroEvents.end(), KeepInputTime,
			[](uint32_t Time, const SMacroEventSample &Event) { return Time < Event.m_Tick; });
		m_vMacroEvents.erase(EventEnd, m_vMacroEvents.end());
		m_MacroRecordingPaused = !ResumeRecordingAfterSeek;
		m_MacroPracticeLastServerTick = Client()->PredGameTick(g_Config.m_ClDummy);
		m_MacroPlaybackIndex = (std::size_t)TargetPosition;
		m_MacroDisplayedTick = TargetPosition;
		if(ShowMessage)
		{
			char aMessage[128];
			str_format(aMessage, sizeof(aMessage), "Запись отмотана: тик %d / %d. Будущее будет перезаписано.",
				TargetPosition, (int)m_vMacroFrames.size());
			GameClient()->Echo(aMessage);
		}
		return true;
	}

	const int CurrentIndex = m_MacroPlaybackLive && m_MacroPlaybackSeekTargetIndex >= 0 ?
					 m_MacroPlaybackSeekTargetIndex :
					 (m_MacroDisplayedTick > 0 ? m_MacroDisplayedTick - 1 :
								     (m_MacroHasCurrentFrame ? (int)m_MacroPlaybackIndex - 1 : (int)m_MacroPlaybackIndex));
	const int Current = std::clamp(CurrentIndex, 0, (int)m_vMacroFrames.size() - 1);
	const int Target = std::clamp(Current + Offset, 0, (int)m_vMacroFrames.size() - 1);
	if(Target == Current)
	{
		if(ShowMessage)
		{
			char aMessage[96];
			str_format(aMessage, sizeof(aMessage), "Макрос уже находится на тике %d.", Target + 1);
			GameClient()->Echo(aMessage);
		}
		return true;
	}

	if(m_MacroPlaybackLive || (m_MacroPlaybackHistoryAvailable && !m_MacroPracticeActive))
	{
		// The server cannot be rewound by a client. Switch to FP practice and
		// preserve whether playback was paused or running.
		const bool WasPlaybackPaused = m_MacroPlaybackPaused;
		const int RecordedConnection = MacroConnectionFromStoredClientId(m_vMacroFrames[Target].m_ClientId);
		if(RecordedConnection >= 0)
			g_Config.m_ClDummy = RecordedConnection;

		if(m_MacroPlaybackLive)
			StopMacroRecording(false);
		if(!StartMacroPractice())
			return false;
		if(!RestoreMacroPracticeFrame(Target))
		{
			StopMacroPractice();
			GameClient()->Echo("Не удалось восстановить сохранённое состояние тии на выбранном тике.");
			return false;
		}
		m_MacroPlaybackLive = false;
		m_MacroPlaying = true;
		m_MacroPlaybackPaused = WasPlaybackPaused;
		m_MacroPlaybackOwnsPractice = true;
		m_MacroPlaybackIndex = (std::size_t)Target + 1;
		m_MacroDisplayedTick = Target + 1;
		SeekMacroEventsToTick(MacroFrameTick(Target));
		m_MacroPracticeAccumulator = 0;
		m_MacroPracticePhysicsRemainder = 0;
		m_MacroPracticeLastServerTick = Client()->PredGameTick(g_Config.m_ClDummy);
	}
	else
	{
		const bool WasPlaybackPaused = m_MacroPlaybackPaused;
		// A macro converted from live server playback has no original full-world
		// baseline. Restore the saved tee snapshots directly instead of replaying
		// from the moment the FP world was created.
		if(m_MacroPracticeBaselineValid && !m_MacroPlaybackOwnsPractice)
		{
			if(!RebuildMacroWorldToPosition(Target + 1))
				return false;
		}
		else if(!RestoreMacroPracticeFrame(Target))
			return false;

		m_MacroPlaybackIndex = (std::size_t)Target + 1;
		m_MacroDisplayedTick = Target + 1;
		SeekMacroEventsToTick(MacroFrameTick(Target));
		m_MacroPlaying = true;
		m_MacroPlaybackPaused = WasPlaybackPaused;
		m_MacroPracticeLastServerTick = Client()->PredGameTick(g_Config.m_ClDummy);
	}

	if(ShowMessage)
	{
		char aMessage[128];
		str_format(aMessage, sizeof(aMessage), "Позиция макроса: тик %d / %d (шаг %d тиков)",
			Target + 1, (int)m_vMacroFrames.size(), MacroSeekStep());
		GameClient()->Echo(aMessage);
	}
	return true;
}

void CControls::CommitVortDrawStroke()
{
	// OnCursorMove already stored the freehand segments; never close the path.
	m_vVortDrawCirclePreviewSegments.clear();
	m_VortDrawCircleRadius = 0.0f;
}

void CControls::StopVortDrawStroke()
{
	if(m_VortDrawStrokeActive)
		CommitVortDrawStroke();
	const int64_t Now = time_get();
	for(SVortDrawSegment &Segment : m_vVortDrawSegments)
	{
		if(Segment.m_CreatedTime == 0)
			Segment.m_CreatedTime = Now;
	}
	m_VortDrawStrokeActive = false;
	m_VortDrawActiveKey = 0;
	m_VortDrawCircleRadius = 0.0f;
	m_vVortDrawCirclePreviewSegments.clear();
}

vec2 CControls::VortDrawCursorWorld(int Dummy)
{
	Dummy = std::clamp(Dummy, 0, NUM_DUMMIES - 1);
	const char *pMapName = GameClient()->Map() ? GameClient()->Map()->BaseName() : "";
	if(str_comp_nocase(m_aVortDrawMapName, pMapName) != 0)
	{
		m_vVortDrawSegments.clear();
		m_vVortDrawCirclePreviewSegments.clear();
		m_vAutoPassGuideWaypoints.clear();
		m_AutoPassGuideWaypointIndex = 0;
		m_VortDrawStrokeActive = false;
		m_VortDrawCircleRadius = 0.0f;
		str_copy(m_aVortDrawMapName, pMapName);
		str_copy(m_aAutoPassGuideMapName, pMapName);
	}

	// Use the same camera/zoom transform as DDNet's normal cursor-to-world
	// conversion. This covers both free spectator and followed spectator modes.
	const vec2 CameraCenter = GameClient()->m_Camera.m_Center;
	const vec2 TargetPosition = m_aTargetPos[Dummy];
	return CameraCenter + (TargetPosition - CameraCenter) * GameClient()->m_Camera.m_Zoom;
}

bool CControls::OnInput(const IInput::CEvent &Event)
{
	// The auto-pass target is chosen directly on the current map.
	if(m_AutoPassTargetPicking && Event.m_Key == KEY_MOUSE_1 &&
		(Event.m_Flags & IInput::FLAG_PRESS) &&
		!GameClient()->m_Chat.IsActive() && !GameClient()->m_Menus.IsActive())
	{
		CCollision *pCollision = GameClient()->Collision();
		const vec2 Target = CursorWorldPos();
		const int Index = pCollision ? pCollision->GetPureMapIndex(Target) : -1;
		if(Index < 0 || !pCollision || pCollision->GetWidth() <= 0)
		{
			GameClient()->Echo("Fentbot: нажми на точку внутри карты.");
			return true;
		}
		const int Width = pCollision->GetWidth();
		m_AutoPassTarget = vec2((Index % Width) * 32.0f + 16.0f,
			(Index / Width) * 32.0f + 16.0f);
		m_AutoPassHasTarget = true;
		m_AutoPassTargetPicking = false;
		str_copy(m_aAutoPassTargetMapName, GameClient()->Map() ? GameClient()->Map()->BaseName() : "");
		ResetAutoPassPath();
		GameClient()->Echo("Fentbot: точка назначения выбрана.");
		return true;
	}

	// A user-selected key starts and ends the stroke. Store the pressed key
	// separately so changing the setting during a stroke cannot leave it stuck.
	if(m_VortDrawStrokeActive && Event.m_Key == m_VortDrawActiveKey &&
		(Event.m_Flags & IInput::FLAG_RELEASE))
	{
		StopVortDrawStroke();
		return true;
	}

	const int DrawKey = g_Config.m_ClVortDrawKey;
	if(DrawKey > 0 && Event.m_Key == DrawKey)
	{
		if(Event.m_Flags & IInput::FLAG_RELEASE)
		{
			if(m_VortDrawStrokeActive)
			{
				StopVortDrawStroke();
				return true;
			}
		}
		else if((Event.m_Flags & IInput::FLAG_PRESS) && !(Event.m_Flags & IInput::FLAG_REPEAT))
		{
			if((g_Config.m_ClVortDraw || g_Config.m_ClAutoPassGuidePath) &&
				!GameClient()->m_Chat.IsActive() && !GameClient()->m_Menus.IsActive() && !m_MacroPlaying)
			{
				const int Dummy = m_MacroPlaybackLive ? m_MacroPlaybackDummy : g_Config.m_ClDummy;
				m_VortDrawLastPosition = VortDrawCursorWorld(Dummy);
				m_VortDrawCircleCenter = m_VortDrawLastPosition;
				m_VortDrawCircleRadius = 0.0f;
				m_vVortDrawCirclePreviewSegments.clear();
				m_VortDrawStrokeActive = true;
				m_VortDrawActiveKey = DrawKey;
				if(g_Config.m_ClAutoPassGuidePath)
				{
					m_vAutoPassGuideWaypoints.clear();
					m_vAutoPassGuideWaypoints.push_back(m_VortDrawLastPosition);
					m_AutoPassGuideWaypointIndex = 0;
					str_copy(m_aAutoPassGuideMapName, GameClient()->Map() ? GameClient()->Map()->BaseName() : "");
					GameClient()->Echo("FentBot Guide Path: рисуй линию круглой кистью и отпусти клавишу для завершения.");
				}
			}
			// Consume only the configured drawing key while either drawing mode is enabled.
			return (g_Config.m_ClVortDraw || g_Config.m_ClAutoPassGuidePath) != 0;
		}
	}
	// Never consume normal gameplay keys. Macro seek/rewind is handled by
	// explicit bindable commands so movement binds keep working in practice.
	return false;
}
bool CControls::SeekMacroBy(int Offset)
{
	return SeekMacro(Offset, true, true);
}

void CControls::OnMessage(int Msg, void *pRawMsg)
{
	if(Msg == NETMSGTYPE_SV_WEAPONPICKUP)
	{
		CNetMsg_Sv_WeaponPickup *pMsg = (CNetMsg_Sv_WeaponPickup *)pRawMsg;
		if(g_Config.m_ClAutoswitchWeapons && m_MacroPlaybackLive)
		{
			m_aMacroPickupWeaponOverride[m_MacroPlaybackDummy] = pMsg->m_Weapon + 1;
		}
		else if(g_Config.m_ClAutoswitchWeapons && m_MacroPracticeActive)
		{
			const int WantedWeapon = pMsg->m_Weapon + 1;
			if(MacroPracticeRate() < SERVER_TICK_SPEED)
				m_MacroPracticePendingWantedWeapon = WantedWeapon;
			else
				m_MacroPracticeInput.m_WantedWeapon = WantedWeapon;
		}
		else if(g_Config.m_ClAutoswitchWeapons)
		{
			m_aInputData[g_Config.m_ClDummy].m_WantedWeapon = pMsg->m_Weapon + 1;
		}
		// The exact ammo count is known once we switch to the weapon, but
		// a non-zero value is enough here for the regular autoswitch logic.
		m_aAmmoCount[std::max(0, pMsg->m_Weapon % NUM_WEAPONS)] = 10;
	}
}

void CControls::ApplyHookAutomation(int Dummy)
{
	const CNetObj_Character *pLocal = GameClient()->m_Snap.m_pLocalCharacter;
	const CCharacter *pPracticeLocal = m_MacroPracticeActive ? m_MacroPracticeWorld.GetCharacterById(m_MacroPracticeLocalId) : nullptr;
	const bool ManualHook = m_aManualHook[Dummy];
	m_aAutoHookCandidateVisible[Dummy] = false;
	m_aAutoHookCandidateClientId[Dummy] = -1;
	if(!pLocal && !pPracticeLocal)
	{
		m_aInputData[Dummy].m_Hook = ManualHook ? 1 : 0;
		m_aAutoHookActive[Dummy] = false;
		m_aAutoAvoidActive[Dummy] = false;
		m_aAutoHookFireActive[Dummy] = false;
		m_aAutoHookTargetClientId[Dummy] = -1;
		m_aAutoHookSmoothAimValid[Dummy] = false;
		m_aAutoHookSmoothStartTick[Dummy] = -1;
		if(m_AutoTripleflyBindActive)
		{
			m_TripleflyFlightActive = false;
			m_TripleflyNextHookTick = -1;
			m_TripleflyHookStartTick = -1;
			m_TripleflyHookEndTick = -1;
			m_aTripleflyTargetFound[Dummy] = false;
			m_aTripleflyTargetClientId[Dummy] = -1;
		}
		return;
	}

	const CCharacterCore &LocalCore = pPracticeLocal ? *pPracticeLocal->Core() : GameClient()->m_PredictedChar;
	// Use the same predicted core for flight detection and hook target scoring.
	// Snapshot velocity can lag behind the driver's real direction by a tick.
	const vec2 LocalPos = LocalCore.m_Pos;
	const vec2 LocalVel = LocalCore.m_Vel;
	const bool PracticeActive = pPracticeLocal != nullptr;
	const int LocalId = PracticeActive ? m_MacroPracticeLocalId : GameClient()->m_Snap.m_LocalClientId;
	const int DummyId = GameClient()->m_aLocalIds[!g_Config.m_ClDummy];

	// In the isolated macro world the fly bind is a direct dummy-hammer assist:
	// the dummy aims at the currently controlled tee and does not need a third tee.
	if(m_AutoTripleflyBindActive && PracticeActive)
	{
		const CCharacter *pPracticeDummy = m_MacroPracticeWorld.GetCharacterById(DummyId);
		if(pPracticeDummy)
		{
			vec2 Aim = LocalPos - pPracticeDummy->Core()->m_Pos;
			if(length(Aim) < 1.0f)
				Aim = vec2(1.0f, 0.0f);
			m_aTripleflyTargetFound[Dummy] = true;
			m_aTripleflyTargetClientId[Dummy] = m_MacroPracticeLocalId;
			m_aTripleflyAimX[Dummy] = round_to_int(Aim.x);
			m_aTripleflyAimY[Dummy] = round_to_int(Aim.y);
			m_TripleflyFlightActive = true;
		}
		m_aAutoHookActive[Dummy] = false;
		m_aAutoHookFireActive[Dummy] = false;
		m_aAutoAvoidActive[Dummy] = false;
		return;
	}

	if(m_AutoTripleflyBindActive)
	{
		const int PreviousTargetClientId = m_aTripleflyTargetClientId[Dummy];
		m_aTripleflyTargetFound[Dummy] = false;
		m_aTripleflyTargetClientId[Dummy] = -1;
		m_aTripleflyAimX[Dummy] = 1;
		m_aTripleflyAimY[Dummy] = 0;

		const float SpeedX = std::abs(LocalVel.x);
		const float SpeedY = std::abs(LocalVel.y);
		const float FlightSpeed = length(LocalVel);

		// Keep the hook engaged for most of the cycle. Downward and sideways
		// flights need a longer window because the tees separate more quickly.
		if(LocalVel.y < -std::max(2.0f, SpeedX * 0.65f))
			m_TripleflyHookDuration = 9; // upward
		else if(LocalVel.y > std::max(2.0f, SpeedX * 0.65f))
			m_TripleflyHookDuration = 8; // downward
		else if(SpeedX > std::max(2.0f, SpeedY * 1.25f))
			m_TripleflyHookDuration = 7; // sideways
		else
			m_TripleflyHookDuration = 6; // diagonal / transitioning

		const int HookerTick = PracticeActive ? m_MacroPracticeWorld.GameTick() : Client()->GameTick(!Dummy);
		if(!m_TripleflyFlightActive && FlightSpeed >= 5.0f && !Collision()->IsOnGround(LocalPos, 14.0f))
		{
			// Send one dummy hammer hit before the first third-tee hook.
			m_TripleflyFlightActive = true;
			m_TripleflyHammerBeforeHook = true;
			if(PracticeActive)
			{
				if(m_MacroPracticeDummyInput.m_Fire & 1)
					++m_MacroPracticeDummyInput.m_Fire;
				m_MacroPracticeDummyInput.m_Fire &= INPUT_STATE_MASK;
			}
			else
				GameClient()->m_DummyFire = 0;
			m_TripleflyNextHookTick = HookerTick;
			m_TripleflyHookStartTick = -1;
			m_TripleflyHookEndTick = -1;
		}
		else if(m_TripleflyFlightActive && FlightSpeed <= 1.5f)
		{
			// A clear stop ends the hook cycle; the next flight starts fresh.
			m_TripleflyFlightActive = false;
			m_TripleflyHammerBeforeHook = false;
			m_TripleflyNextHookTick = -1;
			m_TripleflyHookStartTick = -1;
			m_TripleflyHookEndTick = -1;
		}

		const bool HookerAvailable = DummyId >= 0 && DummyId < MAX_CLIENTS &&
					     (PracticeActive || GameClient()->m_Snap.m_aCharacters[DummyId].m_Active);
		const CCharacter *pPracticeHooker = PracticeActive ? m_MacroPracticeWorld.GetCharacterById(DummyId) : nullptr;
		if(!HookerAvailable || (PracticeActive && !pPracticeHooker))
		{
			m_aTripleflyTargetFound[Dummy] = false;
			m_aTripleflyTargetClientId[Dummy] = -1;
			m_TripleflyHookStartTick = -1;
			m_TripleflyHookEndTick = -1;
			m_aAutoHookActive[Dummy] = false;
			m_aAutoHookFireActive[Dummy] = false;
			m_aAutoAvoidActive[Dummy] = false;
			return;
		}

		const CCharacterCore &HookerCore = pPracticeHooker ? *pPracticeHooker->Core() :
								     GameClient()->m_aClients[DummyId].m_Predicted;
		const vec2 HookerPos = HookerCore.m_Pos;
		const vec2 HookerVel = HookerCore.m_Vel;
		const float Range = std::max(1.0f, (float)HookerCore.m_Tuning.m_HookLength);
		const float RangeSquared = Range * Range;
		float BestScore = RangeSquared * 2.0f;
		int BestClientId = -1;
		vec2 BestAim(1.0f, 0.0f);

		for(int ClientId = 0; ClientId < MAX_CLIENTS; ++ClientId)
		{
			// The third tee is separate from both locally controlled tees.
			if(ClientId == LocalId || ClientId == DummyId ||
				!GameClient()->m_Snap.m_aCharacters[ClientId].m_Active)
				continue;
			if(GameClient()->IsOtherTeam(ClientId) || GameClient()->m_aClients[ClientId].m_Solo ||
				GameClient()->m_aClients[ClientId].m_HookHitDisabled)
				continue;

			const CCharacter *pPracticeTarget = PracticeActive ? m_MacroPracticeWorld.GetCharacterById(ClientId) : nullptr;
			if(PracticeActive && !pPracticeTarget)
				continue;

			const CCharacterCore &TargetCore = pPracticeTarget ? *pPracticeTarget->Core() :
									     GameClient()->m_aClients[ClientId].m_Predicted;
			const vec2 TargetPos = TargetCore.m_Pos;
			const vec2 Delta = TargetPos - HookerPos;
			const float DistanceSquared = dot(Delta, Delta);
			if(DistanceSquared < 1.0f || DistanceSquared > RangeSquared)
				continue;

			// Do not pick a target if the controlled tee is physically
			// between the dummy hooker and the third tee: the hook would grab
			// the driver instead of the intended teammate.
			const vec2 DriverDelta = LocalPos - HookerPos;
			const float DriverProjection = dot(DriverDelta, Delta) / DistanceSquared;
			if(DriverProjection > 0.0f && DriverProjection < 1.0f)
			{
				const vec2 ClosestPoint = HookerPos + Delta * DriverProjection;
				if(length(ClosestPoint - LocalPos) < 48.0f)
					continue;
			}

			vec2 CollisionPos;
			vec2 BeforeCollision;
			if(Collision()->IntersectLineTeleHook(HookerPos, TargetPos, &CollisionPos, &BeforeCollision) != 0)
				continue;

			// Prefer the third tee about 4–5 tiles from the dummy (32 units/tile).
			// This keeps the tether useful without rejecting a farther valid target.
			const float DistanceError = std::sqrt(DistanceSquared) - 144.0f;
			float Score = DistanceError * DistanceError;
			if(FlightSpeed > 2.0f)
			{
				const float AlongFlight = dot(normalize(Delta), normalize(LocalVel));
				Score *= 1.0f - 0.20f * AlongFlight;
			}
			if(ClientId == PreviousTargetClientId)
				Score *= 0.8f;
			if(Score >= BestScore)
				continue;

			const float HookSpeed = std::max(1.0f, (float)HookerCore.m_Tuning.m_HookFireSpeed);
			const float FlightTicks = std::clamp(std::sqrt(DistanceSquared) / HookSpeed, 1.0f, 6.0f);
			vec2 Lead = (TargetCore.m_Vel - HookerVel) * FlightTicks;
			const float LeadLength = length(Lead);
			if(LeadLength > 96.0f)
				Lead *= 96.0f / LeadLength;

			BestScore = Score;
			BestClientId = ClientId;
			BestAim = Delta + Lead;
		}

		m_aTripleflyTargetFound[Dummy] = BestClientId >= 0;
		m_aTripleflyTargetClientId[Dummy] = BestClientId;
		m_aTripleflyAimX[Dummy] = round_to_int(BestAim.x);
		m_aTripleflyAimY[Dummy] = round_to_int(BestAim.y);

		if(!m_aTripleflyTargetFound[Dummy])
		{
			m_TripleflyHookStartTick = -1;
			m_TripleflyHookEndTick = -1;
			m_TripleflyNextHookTick = HookerTick + 2;
		}
		else if(m_TripleflyFlightActive && m_TripleflyNextHookTick >= 0 &&
			HookerTick >= m_TripleflyNextHookTick &&
			(HookerTick >= m_TripleflyHookEndTick || m_TripleflyHookStartTick < 0))
		{
			m_TripleflyHookStartTick = HookerTick + 1;
			m_TripleflyHookEndTick = m_TripleflyHookStartTick + m_TripleflyHookDuration;
			m_TripleflyNextHookTick = HookerTick + m_TripleflyHookDuration + 3;
		}
		else if(m_TripleflyHookStartTick >= 0 && HookerTick >= m_TripleflyHookStartTick &&
			HookerTick < m_TripleflyHookEndTick)
		{
			// Re-evaluate duration as the flight direction changes. A turn down
			// or sideways can shorten the current hook immediately.
			m_TripleflyHookEndTick = m_TripleflyHookStartTick + m_TripleflyHookDuration;
		}

		m_aAutoHookActive[Dummy] = false;
		m_aAutoHookFireActive[Dummy] = false;
		m_aAutoAvoidActive[Dummy] = false;
		return;
	}
	bool FoundTarget = false;
	vec2 BestTarget(0.0f, 0.0f);
	int BestTargetId = -1;
	if((m_MacroPlaying || m_MacroPlaybackLive) && !m_AutoTripleflyBindActive)
	{
		m_aAutoHookActive[Dummy] = false;
		m_aAutoHookFireActive[Dummy] = false;
		m_aAutoHookFollowing[Dummy] = false;
		return;
	}
	const bool AutoHookEnabled = g_Config.m_ClAutoHook || g_Config.m_ClAutoHookLegit || m_AutoHookBindActive;
	auto SetLegitAimOffset = [&](int TargetId, int StartTick) {
		const uint32_t Seed = (uint32_t)(TargetId + 1) * 1664525u + (uint32_t)(LocalId + 7) * 1013904223u + (uint32_t)(StartTick + 1) * 2246822519u;
		m_aAutoHookHumanAimOffset[Dummy] = vec2(
			((int)((Seed >> 8) % 9u) - 4) * 1.2f,
			((int)((Seed >> 16) % 7u) - 3) * 3.0f);
	};
	auto AddLegitAimOffset = [&](vec2 DesiredAim, int TargetId) {
		if(length(DesiredAim) < 1.0f)
			return DesiredAim;

		// Aim a few units behind the target's movement, not at its centre.
		// The trailing point stays inside the tee's hook hit radius. A stationary
		// target uses its facing direction. Validate both hook range and the
		// shifted line; if the offset would enter a wall/NoHook tile, keep centre.
		vec2 Aim = DesiredAim;
		const CCharacter *pTarget = nullptr;
		if(TargetId >= 0 && TargetId < MAX_CLIENTS)
		{
			pTarget = PracticeActive ?
				m_MacroPracticeWorld.GetCharacterById(TargetId) :
				GameClient()->m_PredictedWorld.GetCharacterById(TargetId);
		}
		if(pTarget)
		{
			vec2 Motion = pTarget->Core()->m_Vel;
			if(length(Motion) < 1.0f)
				Motion = vec2((float)pTarget->Core()->m_Direction, 0.0f);
			if(length(Motion) >= 1.0f)
			{
				const vec2 TrailingAim = DesiredAim - normalize(Motion) * 10.0f;
				const float HookRange = std::max(1.0f, (float)LocalCore.m_Tuning.m_HookLength);
				vec2 CollisionPos;
				vec2 BeforeCollision;
				if(length(TrailingAim) >= 1.0f && length(TrailingAim) <= HookRange &&
					Collision()->IntersectLineTeleHook(LocalPos, LocalPos + TrailingAim,
						&CollisionPos, &BeforeCollision) == 0)
					Aim = TrailingAim;
			}
		}

		// Preserve the existing acquisition-specific human offset, but validate
		// the final point too so its cosmetic variation cannot push it through a wall.
		if(!g_Config.m_ClAutoHookLegit)
			return Aim;
		const vec2 Direction = normalize(Aim);
		const vec2 Perpendicular(-Direction.y, Direction.x);
		const vec2 Offset = m_aAutoHookHumanAimOffset[Dummy];
		const vec2 Candidate = Aim + Perpendicular * Offset.x - Direction * Offset.y;
		const float HookRange = std::max(1.0f, (float)LocalCore.m_Tuning.m_HookLength);
		vec2 CollisionPos;
		vec2 BeforeCollision;
		if(length(Candidate) >= 1.0f && length(Candidate) <= HookRange &&
			Collision()->IntersectLineTeleHook(LocalPos, LocalPos + Candidate,
				&CollisionPos, &BeforeCollision) == 0)
			return Candidate;
		return Aim;
	};
	auto SmoothAimTowards = [&](vec2 DesiredAim) {
		if(length(DesiredAim) < 1.0f)
			DesiredAim = vec2(1.0f, 0.0f);
		const int Smoothness = g_Config.m_ClAutoHookLegit ? std::clamp(g_Config.m_ClAutoHookSmooth, 0, 10) : 0;
		const int SmoothTick = PracticeActive ? m_MacroPracticeWorld.GameTick() : Client()->PredGameTick(Dummy);
		if(!m_aAutoHookSmoothAimValid[Dummy])
		{
			vec2 InitialAim = m_aMousePos[Dummy];
			if(length(InitialAim) < 1.0f)
				InitialAim = vec2((float)m_aInputData[Dummy].m_TargetX, (float)m_aInputData[Dummy].m_TargetY);
			if(length(InitialAim) < 1.0f)
				InitialAim = DesiredAim;
			m_aAutoHookSmoothedAim[Dummy] = normalize(InitialAim);
			m_aAutoHookSmoothStartAim[Dummy] = m_aAutoHookSmoothedAim[Dummy];
			m_aAutoHookSmoothStartTick[Dummy] = PracticeActive ? m_MacroPracticeWorld.GameTick() : Client()->PredGameTick(Dummy);
			m_aAutoHookLastSmoothTime[Dummy] = 0;
			m_aAutoHookSmoothAimValid[Dummy] = true;
			m_aAutoHookLastSmoothTick[Dummy] = SmoothTick;
		}

		float TargetAngle = std::atan2(DesiredAim.y, DesiredAim.x);
		float CurrentAngle = std::atan2(m_aAutoHookSmoothedAim[Dummy].y,
			m_aAutoHookSmoothedAim[Dummy].x);
		if(Smoothness == 0)
		{
			CurrentAngle = TargetAngle;
		}
		else
		{
			// Angular velocity is derived from predicted physics ticks, not wall time.
			const int PreviousTick = m_aAutoHookLastSmoothTick[Dummy];
			const int TickDelta = PreviousTick >= 0 && SmoothTick >= PreviousTick ? SmoothTick - PreviousTick : 0;
			const float DegreesPerSecond = 1800.0f / (float)Smoothness;
			const float MaxAngleStep = DegreesPerSecond * (pi / 180.0f) * (float)TickDelta / (float)SERVER_TICK_SPEED;
			float AngleDelta = std::remainder(TargetAngle - CurrentAngle, 2.0f * pi);
			// Ignore sub-pixel target oscillation; it otherwise makes a slow turn
			// alternate direction around the target every prediction tick.
			if(std::abs(AngleDelta) < 0.25f * pi / 180.0f)
				AngleDelta = 0.0f;
			CurrentAngle += std::clamp(AngleDelta, -MaxAngleStep, MaxAngleStep);
		}
		m_aAutoHookSmoothedAim[Dummy] = vec2(std::cos(CurrentAngle), std::sin(CurrentAngle));
		m_aAutoHookLastSmoothTime[Dummy] = 0;
		m_aAutoHookLastSmoothTick[Dummy] = SmoothTick;

		const float SmoothedAngle = std::atan2(m_aAutoHookSmoothedAim[Dummy].y, m_aAutoHookSmoothedAim[Dummy].x);
		const float RemainingAngle = std::abs(std::remainder(TargetAngle - SmoothedAngle, 2.0f * pi));
		const float AimLength = std::max(96.0f, length(DesiredAim));
		m_aInputData[Dummy].m_TargetX = round_to_int(m_aAutoHookSmoothedAim[Dummy].x * AimLength);
		m_aInputData[Dummy].m_TargetY = round_to_int(m_aAutoHookSmoothedAim[Dummy].y * AimLength);
		if(g_Config.m_ClAutoHookLegit)
			m_aMousePos[Dummy] = m_aAutoHookSmoothedAim[Dummy] * AimLength;
		return Smoothness == 0 || RemainingAngle <= 5.0f * pi / 180.0f;
	};

	if(!ManualHook)
	{
		// Keep the visual candidate live while a hook is available, but reacquire
		// the nearest tee every update until the user actually holds the hook.
		m_aAutoHookTargetClientId[Dummy] = -1;
		m_aAutoHookSmoothAimValid[Dummy] = false;
		m_aAutoHookSmoothStartTick[Dummy] = -1;
		m_aAutoHookFollowing[Dummy] = false;
		m_aAutoHookLastSmoothTick[Dummy] = -1;
	}
	if(!AutoHookEnabled)
		m_aAutoHookTargetClientId[Dummy] = -1;

	if(AutoHookEnabled && ManualHook && LocalCore.m_HookState == HOOK_GRABBED)
	{
		// Track the actual tee attached to the hook. The previous implementation
		// returned the aim to the mouse cursor after a grab, which cancelled the
		// requested smooth follow behaviour.
		const int HookedPlayerId = LocalCore.HookedPlayer();
		const CCharacter *pPracticeHooked = PracticeActive && HookedPlayerId >= 0 && HookedPlayerId < MAX_CLIENTS ? m_MacroPracticeWorld.GetCharacterById(HookedPlayerId) : nullptr;
		const CCharacterCore *pHookedCore = nullptr;
		if(PracticeActive)
		{
			if(pPracticeHooked)
				pHookedCore = pPracticeHooked->Core();
		}
		else if(HookedPlayerId >= 0 && HookedPlayerId < MAX_CLIENTS &&
			GameClient()->m_Snap.m_aCharacters[HookedPlayerId].m_Active)
		{
			pHookedCore = &GameClient()->m_aClients[HookedPlayerId].m_Predicted;
		}

		if(pHookedCore)
		{
			m_aAutoHookCandidateVisible[Dummy] = true;
			m_aAutoHookCandidateClientId[Dummy] = HookedPlayerId;
			m_aAutoHookCandidatePosition[Dummy] = pHookedCore->m_Pos;
			const bool NewFollowTarget = !m_aAutoHookFollowing[Dummy] || m_aAutoHookTargetClientId[Dummy] != HookedPlayerId;
			if(NewFollowTarget)
			{
				vec2 StartAim = m_aAutoHookSmoothAimValid[Dummy] ? m_aAutoHookSmoothedAim[Dummy] : vec2((float)m_aInputData[Dummy].m_TargetX, (float)m_aInputData[Dummy].m_TargetY);
				if(length(StartAim) < 1.0f)
					StartAim = pHookedCore->m_Pos - LocalPos;
				m_aAutoHookSmoothStartAim[Dummy] = normalize(StartAim);
				m_aAutoHookSmoothedAim[Dummy] = m_aAutoHookSmoothStartAim[Dummy];
				const int FollowStartTick = PracticeActive ? m_MacroPracticeWorld.GameTick() : Client()->PredGameTick(Dummy);
				if(g_Config.m_ClAutoHookLegit)
					SetLegitAimOffset(HookedPlayerId, FollowStartTick);
				m_aAutoHookSmoothStartTick[Dummy] = FollowStartTick;
				m_aAutoHookLastSmoothTime[Dummy] = time_get();
				m_aAutoHookSmoothAimValid[Dummy] = true;
				m_aAutoHookLastSmoothTick[Dummy] = -1;
			}

			m_aAutoHookFollowing[Dummy] = true;
			m_aAutoHookTargetClientId[Dummy] = HookedPlayerId;
			const vec2 FollowAim = AddLegitAimOffset(pHookedCore->m_Pos - LocalPos, HookedPlayerId);
			if(length(FollowAim) > 1.0f)
			{
				m_aAutoHookTargetPosition[Dummy] = pHookedCore->m_Pos;
				// Keep updating the target position while the hook is attached.
				// The configured 5/10 values therefore mean a 1/2 second turn,
				// after which the aim continues to follow the moving tee.
				SmoothAimTowards(FollowAim);
			}
			m_aAutoHookActive[Dummy] = true;
		}
		else
		{
			// A hook attached to a tile has no player to follow. Keep the hook
			// held, but don't invent a player target or turn back to the cursor.
			m_aAutoHookFollowing[Dummy] = false;
			m_aAutoHookTargetClientId[Dummy] = -1;
			m_aAutoHookActive[Dummy] = false;
		}
		m_aInputData[Dummy].m_Hook = 1;
	}
	else if(AutoHookEnabled && ManualHook && LocalCore.m_HookState == HOOK_FLYING)
	{
		// Do not retarget while the current hook is travelling.
		m_aInputData[Dummy].m_Hook = 1;
		m_aAutoHookActive[Dummy] = m_aAutoHookTargetClientId[Dummy] >= 0;
	}
	else if(AutoHookEnabled)
	{
		const float Range = std::max(1.0f, (float)LocalCore.m_Tuning.m_HookLength);
		const float RangeSquared = Range * Range;
		vec2 RequestedAim = m_aMousePos[Dummy];
		if(length(RequestedAim) < 1.0f)
			RequestedAim = vec2((float)m_aInputData[Dummy].m_TargetX, (float)m_aInputData[Dummy].m_TargetY);
		const float RequestedAimLengthSquared = dot(RequestedAim, RequestedAim);
		const int HookAngle = g_Config.m_ClAutoHookLegit ? std::clamp(g_Config.m_ClLegitAimFov, 0, 360) : std::clamp(g_Config.m_ClAutoHookAngle, 0, 360);
		const float MinAimDot = std::cos(HookAngle * pi / 360.0f);
		float BestDistanceSquared = RangeSquared + 1.0f;
		float CandidateDistanceSquared = RangeSquared + 1.0f;
		int CandidateTargetId = -1;
		vec2 CandidateTargetPosition{};
		vec2 BestTargetPosition{};
		// Keep the first valid target locked while the configured smooth turn
		// completes. Otherwise a slightly closer tee can restart the timer every
		// tick and the hook never gets launched.
		const int LockedTargetId = m_aAutoHookTargetClientId[Dummy];

		for(int ClientId = 0; ClientId < MAX_CLIENTS; ++ClientId)
		{
			if(ClientId == LocalId ||
				(!g_Config.m_ClAutoHookDummyTarget && ClientId == DummyId) ||
				!GameClient()->m_Snap.m_aCharacters[ClientId].m_Active)
				continue;
			if(GameClient()->IsOtherTeam(ClientId) || GameClient()->m_aClients[ClientId].m_Solo ||
				GameClient()->m_aClients[ClientId].m_HookHitDisabled)
				continue;

			const CCharacter *pPracticeTarget = PracticeActive ? m_MacroPracticeWorld.GetCharacterById(ClientId) : nullptr;
			if(PracticeActive && !pPracticeTarget)
				continue;
			const CCharacterCore &TargetCore = pPracticeTarget ? *pPracticeTarget->Core() : GameClient()->m_aClients[ClientId].m_Predicted;
			const vec2 CurrentTargetPos = TargetCore.m_Pos;
			const vec2 CurrentDelta = CurrentTargetPos - LocalPos;
			const float CurrentDistanceSquared = dot(CurrentDelta, CurrentDelta);
			if(CurrentDistanceSquared < 1.0f || CurrentDistanceSquared > RangeSquared)
				continue;
			// The mouse cone is only an acquisition filter. Once a tee is
			// selected, keep tracking it even if it moves outside that cone.
			if(LockedTargetId < 0 && HookAngle < 360 && RequestedAimLengthSquared > 1.0f)
			{
				const float AimDot = dot(CurrentDelta, RequestedAim) / std::sqrt(CurrentDistanceSquared * RequestedAimLengthSquared);
				if(AimDot < MinAimDot)
					continue;
			}

			// Lead moving targets, but never predict a hook through a wall.
			const float HookSpeed = std::max(1.0f, (float)LocalCore.m_Tuning.m_HookFireSpeed);
			const float FlightTicks = std::clamp(std::sqrt(CurrentDistanceSquared) / HookSpeed, 1.0f, 6.0f);
			vec2 Lead = TargetCore.m_Vel * FlightTicks;
			const float LeadLength = length(Lead);
			if(LeadLength > 96.0f)
				Lead *= 96.0f / LeadLength;
			vec2 TargetPos = CurrentTargetPos + Lead;
			vec2 CollisionPos;
			vec2 BeforeCollision;
			if(Collision()->IntersectLineTeleHook(LocalPos, TargetPos, &CollisionPos, &BeforeCollision) != 0)
			{
				TargetPos = CurrentTargetPos;
				if(Collision()->IntersectLineTeleHook(LocalPos, TargetPos, &CollisionPos, &BeforeCollision) != 0)
					continue;
			}
			if(CurrentDistanceSquared < CandidateDistanceSquared)
			{
				vec2 CandidateCollision;
				if(Collision()->IntersectLineTeleHook(LocalPos, CurrentTargetPos, &CandidateCollision, nullptr) == 0)
				{
					CandidateDistanceSquared = CurrentDistanceSquared;
					CandidateTargetId = ClientId;
					CandidateTargetPosition = CurrentTargetPos;
				}
			}
			if(LockedTargetId >= 0 && ClientId != LockedTargetId)
				continue;

			const vec2 Delta = TargetPos - LocalPos;
			const float DistanceSquared = dot(Delta, Delta);
			if(DistanceSquared < 1.0f || DistanceSquared > RangeSquared ||
				CurrentDistanceSquared >= BestDistanceSquared)
				continue;
			// Rank by the tee's current distance, not its lead position. The
			// lead is used only for the aim ray and the launch prediction.
			BestDistanceSquared = CurrentDistanceSquared;
			BestTarget = Delta;
			BestTargetPosition = CurrentTargetPos;
			BestTargetId = ClientId;
		}

		m_aAutoHookCandidateVisible[Dummy] = CandidateTargetId >= 0;
		m_aAutoHookCandidateClientId[Dummy] = CandidateTargetId;
		if(CandidateTargetId >= 0)
			m_aAutoHookCandidatePosition[Dummy] = CandidateTargetPosition;

		if(BestTargetId >= 0)
		{
			const bool NewTarget = m_aAutoHookTargetClientId[Dummy] != BestTargetId;
			m_aAutoHookTargetClientId[Dummy] = BestTargetId;
			if(ManualHook)
			{
				FoundTarget = true;
				if(NewTarget)
				{
					m_aAutoHookSmoothAimValid[Dummy] = false;
					m_aAutoHookSmoothStartTick[Dummy] = -1;
					m_aAutoHookLastSmoothTick[Dummy] = -1;
					const int AimStartTick = PracticeActive ? m_MacroPracticeWorld.GameTick() : Client()->PredGameTick(Dummy);
					if(g_Config.m_ClAutoHookLegit)
						SetLegitAimOffset(BestTargetId, AimStartTick);
				}
				const vec2 LegitTargetAim = AddLegitAimOffset(BestTarget, BestTargetId);
				const bool AimReady = SmoothAimTowards(LegitTargetAim);
				m_aInputData[Dummy].m_Hook = AimReady ? 1 : 0;
				m_aAutoHookActive[Dummy] = true;
				m_aAutoHookFollowing[Dummy] = false;
			}
			else
			{
				m_aInputData[Dummy].m_Hook = 0;
				m_aAutoHookActive[Dummy] = false;
				m_aAutoHookFollowing[Dummy] = false;
			}
		}
		else
		{
			m_aAutoHookTargetClientId[Dummy] = -1;
			m_aAutoHookSmoothAimValid[Dummy] = false;
			m_aAutoHookSmoothStartTick[Dummy] = -1;
			m_aAutoHookFollowing[Dummy] = false;
			m_aAutoHookLastSmoothTick[Dummy] = -1;
			m_aInputData[Dummy].m_Hook = ManualHook ? 1 : 0;
			m_aAutoHookActive[Dummy] = false;
		}
	}
	else
	{
		m_aAutoHookTargetClientId[Dummy] = -1;
		m_aAutoHookSmoothAimValid[Dummy] = false;
		m_aAutoHookSmoothStartTick[Dummy] = -1;
		m_aAutoHookFollowing[Dummy] = false;
		m_aAutoHookLastSmoothTick[Dummy] = -1;
		m_aInputData[Dummy].m_Hook = ManualHook ? 1 : 0;
		m_aAutoHookActive[Dummy] = false;
	}

	int AutoWeapon = -1;
	// Optional weapon fire is aimed at the same selected tee. Use the private
	// tee's weapon state while practicing, never the stationary server tee.
	if(AutoWeapon < 0 && FoundTarget && !ManualHook)
	{
		const int aWeapons[] = {WEAPON_LASER, WEAPON_SHOTGUN, WEAPON_GRENADE, WEAPON_GUN};
		const bool aEnabled[] = {
			g_Config.m_ClAutoHookWeaponLaser != 0,
			g_Config.m_ClAutoHookWeaponShotgun != 0,
			g_Config.m_ClAutoHookWeaponGrenade != 0,
			g_Config.m_ClAutoHookWeaponGun != 0};
		for(int i = 0; i < 4; ++i)
		{
			const int Weapon = aWeapons[i];
			if(aEnabled[i] && LocalCore.m_aWeapons[Weapon].m_Got &&
				(GameClient()->m_GameInfo.m_UnlimitedAmmo || LocalCore.m_aWeapons[Weapon].m_Ammo != 0))
			{
				AutoWeapon = Weapon;
				break;
			}
		}
	}
	if(AutoWeapon >= 0)
	{
		m_aInputData[Dummy].m_WantedWeapon = AutoWeapon + 1;
		if(!(m_aInputData[Dummy].m_Fire & 1))
			m_aInputData[Dummy].m_Fire++;
		m_aAutoHookFireActive[Dummy] = true;
	}
	else if(m_aAutoHookFireActive[Dummy])
	{
		if(m_aInputData[Dummy].m_Fire & 1)
			m_aInputData[Dummy].m_Fire++;
		m_aInputData[Dummy].m_WantedWeapon = 0;
		m_aAutoHookFireActive[Dummy] = false;
	}

	if(m_aAutoAvoidActive[Dummy])
	{
		if(!m_aAutoHookActive[Dummy])
			m_aInputData[Dummy].m_Hook = ManualHook ? 1 : 0;
		m_aAutoAvoidActive[Dummy] = false;
	}
	if(!FoundTarget && !ManualHook && g_Config.m_ClAutoAvoid)
	{
		const float VelX = LocalVel.x;
		const float VelY = LocalVel.y;
		vec2 Candidates[2];
		int NumCandidates = 0;
		if(VelY < -2.0f)
			Candidates[NumCandidates++] = vec2(0.0f, 1.0f);
		else if(VelY > 2.0f)
		{
			const float Side = VelX >= 0.0f ? -1.0f : 1.0f;
			Candidates[NumCandidates++] = normalize(vec2(Side, -0.30f));
			Candidates[NumCandidates++] = normalize(vec2(-Side, -0.30f));
		}

		float BestLength = 1000000.0f;
		vec2 BestDirection(0.0f, 0.0f);
		for(int i = 0; i < NumCandidates; ++i)
		{
			vec2 CollisionPos;
			vec2 BeforeCollision;
			const int Hit = Collision()->IntersectLineTeleHook(LocalPos, LocalPos + Candidates[i] * 260.0f, &CollisionPos, &BeforeCollision);
			if(Hit == 0 || Hit == TILE_NOHOOK)
				continue;
			const vec2 Aim = BeforeCollision - LocalPos;
			const float AimLength = length(Aim);
			if(AimLength < 32.0f || AimLength >= BestLength)
				continue;
			BestLength = AimLength;
			BestDirection = Aim;
		}

		if(BestLength < 1000000.0f)
		{
			m_aInputData[Dummy].m_TargetX = round_to_int(BestDirection.x);
			m_aInputData[Dummy].m_TargetY = round_to_int(BestDirection.y);
			m_aInputData[Dummy].m_Hook = 1;
			m_aAutoAvoidActive[Dummy] = true;
		}
	}
}

bool CControls::ApplyAutoHammerInput(int Connection, CNetObj_PlayerInput &Input)
{
	if(Connection < 0 || Connection >= NUM_DUMMIES)
		return false;

	const bool WasOwned = m_aAutoHammerOwned[Connection];
	auto ReleaseOwnedInput = [&]() {
		if(!WasOwned)
			return false;

		const int PreviousFire = m_aAutoHammerPreviousFire[Connection] ? 1 : 0;
		if((Input.m_Fire & 1) != PreviousFire)
			Input.m_Fire = (Input.m_Fire + 1) & INPUT_STATE_MASK;

		if(m_aAutoHammerForcedWeapon[Connection] &&
			(Input.m_WantedWeapon == WEAPON_HAMMER + 1 || Input.m_WantedWeapon == 0))
		{
			const int PreviousWeapon = m_aAutoHammerPreviousWeapon[Connection];
			const bool HasPreviousWeapon = PreviousWeapon >= 0 && PreviousWeapon < NUM_WEAPONS && PreviousWeapon != WEAPON_HAMMER;
			Input.m_WantedWeapon = 0;
			if(HasPreviousWeapon)
				Input.m_WantedWeapon = PreviousWeapon + 1;
		}

		if(Input.m_TargetX == round_to_int(m_aAutoHammerLastAim[Connection].x) &&
			Input.m_TargetY == round_to_int(m_aAutoHammerLastAim[Connection].y))
		{
			Input.m_TargetX = round_to_int(m_aAutoHammerPreviousAim[Connection].x);
			Input.m_TargetY = round_to_int(m_aAutoHammerPreviousAim[Connection].y);
			if(Input.m_TargetX == 0 && Input.m_TargetY == 0)
				Input.m_TargetX = 1;
		}

		m_aAutoHammerOwned[Connection] = false;
		m_aAutoHammerForcedWeapon[Connection] = false;
		m_aAutoHammerPreviousWeapon[Connection] = -1;
		return true;
	};

	if((!g_Config.m_ClAutoHammer && !g_Config.m_ClAutoHammerLegit && !m_AutoHammerBindActive) ||
		m_MacroPlaying || m_MacroPlaybackLive || m_MacroPracticeActive ||
		Client()->State() != IClient::STATE_ONLINE)
		return ReleaseOwnedInput();

	const int ClientId = GameClient()->m_aLocalIds[Connection];
	if(ClientId < 0 || ClientId >= MAX_CLIENTS)
		return ReleaseOwnedInput();

	CGameWorld &World = GameClient()->m_PredictedWorld;
	CCharacter *pShooter = World.GetCharacterById(ClientId);
	if(!pShooter || !pShooter->GetWeaponGot(WEAPON_HAMMER) ||
		pShooter->Core()->m_HammerHitDisabled)
		return ReleaseOwnedInput();

	// The server's hammer search reaches roughly 1.25 tee radii from the tee center.
	const float MaxDistance = pShooter->GetProximityRadius() * 2.25f + 2.0f;
	const vec2 ShooterPosition = pShooter->Core()->m_Pos;
	const bool LegitHammer = g_Config.m_ClAutoHammerLegit != 0;
	vec2 ViewAim((float)Input.m_TargetX, (float)Input.m_TargetY);
	if(length(ViewAim) < 1.0f)
		ViewAim = m_aMousePos[Connection];
	if(length(ViewAim) < 1.0f)
		ViewAim = vec2(1.0f, 0.0f);
	const float MinHammerAimDot = std::cos(std::clamp(g_Config.m_ClLegitAimFov, 1, 180) * pi / 360.0f);
	auto IsInLegitHammerFov = [&](const CCharacter *pCandidate) {
		if(!LegitHammer)
			return true;
		if(!pCandidate)
			return false;
		const vec2 Delta = pCandidate->Core()->m_Pos - ShooterPosition;
		const float DeltaLength = length(Delta);
		const float ViewLength = length(ViewAim);
		return DeltaLength > 1.0f && dot(Delta, ViewAim) >= MinHammerAimDot * DeltaLength * ViewLength;
	};
	CCharacter *pTarget = nullptr;
	float BestDistance = MaxDistance;
	if(g_Config.m_ClAutoHammerDummyTarget)
	{
		// Prefer the other local tee when the dummy-target option is enabled.
		const int DummyTargetId = GameClient()->m_aLocalIds[1 - Connection];
		if(DummyTargetId >= 0 && DummyTargetId < MAX_CLIENTS &&
			DummyTargetId != ClientId && pShooter->CanCollide(DummyTargetId))
		{
			CCharacter *pDummyTarget = World.GetCharacterById(DummyTargetId);
			if(pDummyTarget && distance(ShooterPosition, pDummyTarget->Core()->m_Pos) <= MaxDistance &&
				IsInLegitHammerFov(pDummyTarget))
				pTarget = pDummyTarget;
		}
	}

	// If the dummy is out of range, or dummy-only preference is disabled,
	// continue searching real players instead of giving up immediately.
	if(!pTarget)
	{
		for(int TargetId = 0; TargetId < MAX_CLIENTS; ++TargetId)
		{
			if(TargetId == ClientId || TargetId == GameClient()->m_aLocalIds[0] ||
				TargetId == GameClient()->m_aLocalIds[1] || !pShooter->CanCollide(TargetId))
				continue;
			CCharacter *pCandidate = World.GetCharacterById(TargetId);
			if(!pCandidate)
				continue;
			if(!IsInLegitHammerFov(pCandidate))
				continue;
			const float TargetDistance = distance(ShooterPosition, pCandidate->Core()->m_Pos);
			if(TargetDistance < BestDistance)
			{
				BestDistance = TargetDistance;
				pTarget = pCandidate;
			}
		}
	}
	if(!pTarget)
		return ReleaseOwnedInput();

	if(!WasOwned)
	{
		m_aAutoHammerPreviousFire[Connection] = (Input.m_Fire & 1) != 0;
		m_aAutoHammerPreviousWeapon[Connection] = pShooter->GetActiveWeapon();
		m_aAutoHammerPreviousAim[Connection] = vec2((float)Input.m_TargetX, (float)Input.m_TargetY);
		m_aAutoHammerForcedWeapon[Connection] = false;
	}

	m_aAutoHammerOwned[Connection] = true;
	const vec2 Aim = pTarget->Core()->m_Pos - ShooterPosition;
	Input.m_TargetX = round_to_int(Aim.x);
	Input.m_TargetY = round_to_int(Aim.y);
	if(Input.m_TargetX == 0 && Input.m_TargetY == 0)
		Input.m_TargetX = 1;
	m_aAutoHammerLastAim[Connection] = vec2((float)Input.m_TargetX, (float)Input.m_TargetY);

	if(pShooter->GetActiveWeapon() != WEAPON_HAMMER)
	{
		if(m_aAutoHammerPreviousWeapon[Connection] != WEAPON_HAMMER)
			m_aAutoHammerForcedWeapon[Connection] = true;
		Input.m_WantedWeapon = WEAPON_HAMMER + 1;
		if(!m_aAutoHammerPreviousFire[Connection] && (Input.m_Fire & 1))
			Input.m_Fire = (Input.m_Fire + 1) & INPUT_STATE_MASK;
	}
	else
	{
		const bool ShouldFire = pShooter->GetReloadTimer() <= 0;
		if(ShouldFire && !(Input.m_Fire & 1))
			Input.m_Fire = (Input.m_Fire + 1) & INPUT_STATE_MASK;
		else if(!ShouldFire && (Input.m_Fire & 1))
			Input.m_Fire = (Input.m_Fire + 1) & INPUT_STATE_MASK;
	}

	return true;
}

bool CControls::ShouldSuppressDummyHammerHit() const
{
	if(m_MacroPlaying || m_MacroPlaybackLive || m_MacroPracticeActive || m_AutoTripleflyBindActive)
		return false;
	// When dummy-target mode is selected, the secondary tee must remain a
	// target even after the main auto-hammer toggle is switched off.
	if(g_Config.m_ClAutoHammerDummyTarget)
		return true;
	const int ActiveId = GameClient()->m_aLocalIds[g_Config.m_ClDummy];
	const int PassiveId = GameClient()->m_aLocalIds[1 - g_Config.m_ClDummy];
	if(ActiveId < 0 || ActiveId >= MAX_CLIENTS || PassiveId < 0 || PassiveId >= MAX_CLIENTS)
		return false;
	CCharacter *pActive = GameClient()->m_PredictedWorld.GetCharacterById(ActiveId);
	CCharacter *pPassive = GameClient()->m_PredictedWorld.GetCharacterById(PassiveId);
	if(!pActive || !pPassive || !pPassive->CanCollide(ActiveId))
		return false;
	const bool PassiveHasHammer =
		g_Config.m_ClDummyHammer ||
		pPassive->GetActiveWeapon() == WEAPON_HAMMER ||
		GameClient()->m_DummyInput.m_WantedWeapon == WEAPON_HAMMER + 1;
	if(!PassiveHasHammer)
		return false;
	const float HitRange = pPassive->GetProximityRadius() * 2.25f + 2.0f;
	const vec2 RelativePosition = pPassive->Core()->m_Pos - pActive->Core()->m_Pos;
	const vec2 RelativeVelocity = pPassive->Core()->m_Vel - pActive->Core()->m_Vel;
	const float SafetyMargin = std::clamp(length(RelativeVelocity) * 2.0f + 8.0f, 8.0f, 40.0f);
	const float SafeHitRange = HitRange + SafetyMargin;
	for(int Tick = 0; Tick <= 3; ++Tick)
	{
		if(length(RelativePosition + RelativeVelocity * (float)Tick) <= SafeHitRange)
			return true;
	}
	return false;
}

bool CControls::ApplyLaserUnfreezeInput(int Connection, CNetObj_PlayerInput &Input, bool PracticeWorld, const CNetObj_PlayerInput *pOtherInput)
{
	(void)pOtherInput;
	if(Connection < 0 || Connection >= NUM_DUMMIES)
		return false;
	// Auto-pass may cross ordinary timed-freeze tiles when a usable laser is
	// available; use the same verified self-unfreeze shot planner.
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
	SLaserUnfreezeSearchState &TileHazardState = m_aLaserUnfreezeSearchState[Connection];
	LaserUnfreezeSwitchStateHash(World, pShooter->Team(), &TileHazardState);
	auto &FreezeTileCache = TileHazardState.m_mTileHazards;
	if(FreezeTileCache.bucket_count() < 64)
		FreezeTileCache.reserve(64);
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
	// Keep the last verified beam visible while the next scheduled angle scan
	// runs. The failure branch below expires it after a short grace period.

	// A normal timed freeze blocks weapon firing, so plan the self-hit before
	// the freeze begins. Deep/live freeze cannot be removed by a normal laser.
	if(pShooter->m_FreezeTime > 0 || pShooter->Core()->m_DeepFrozen ||
		pShooter->Core()->m_LiveFrozen || pShooter->LaserHitDisabled() ||
		!pShooter->GetWeaponGot(WEAPON_LASER))
		return ReleaseOwnedInput();
	if(!World.m_WorldConfig.m_InfiniteAmmo && pShooter->GetWeaponAmmo(WEAPON_LASER) == 0)
		return ReleaseOwnedInput();
	if(World.GameTick() < m_aLaserUnfreezeCooldownUntil[Connection])
		return ReleaseOwnedInput();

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
		vPredictedDraggers.push_back({pDragger, pDragger->GetTargetId(),
			pDragger->GetPosition(), pDragger->GetMoverCore()});
	}
	if(vPredictedDraggerHistory.size() < (size_t)ForecastTicks + 1)
		vPredictedDraggerHistory.resize(ForecastTicks + 1);
	vPredictedDraggerHistory[0].assign(vPredictedDraggers.begin(), vPredictedDraggers.end());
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
		for(auto &Dragger : vPredictedDraggers)
			Dragger.m_pDragger->ApplyPredictedForce(Dragger.m_TargetId, pShooter,
				PredictedCore, Dragger.m_Position, PredictedCore.m_Pos, PredictedMoveRestrictions);
		PredictedCore.m_Input = FreezeInTicks < 0 ? Input : FrozenInput;
		PredictedCore.Tick(true, DoDeferredTick);
		if(!DoDeferredTick)
			PredictedCore.TickDeferred();
		const vec2 PreviousPosition = PredictedCore.m_Pos;
		PredictedCore.Move();
		PredictedCore.Quantize();
		pShooter->ApplyPredictedMovementTiles(PredictedCore, PreviousPosition,
			PredictedMoveRestrictions, PredictedTuneZone, true);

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
		// Otherwise AutoPass can keep seeing an old "freeze <= 12 ticks" value
		// after the tee has already changed trajectory or moved away from it.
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
	const bool QuickScan = FreezeInTicks > 4;
	const int AimRefreshInterval = FreezeInTicks <= 2 ? 1 : (FreezeInTicks <= 5 ? 2 : 3);
	const bool RefreshAim = m_aLaserUnfreezeLastAimTick[Connection] < 0 ||
				World.GameTick() - m_aLaserUnfreezeLastAimTick[Connection] >= AimRefreshInterval ||
				MovementInputChanged || PredictionDrifted;
	bool FoundAim = false, RanFullScan = false, SearchComplete = false;
	CNetObj_PlayerInput EscapeInput = vPredictedTeeCores.front().m_Input;
	const bool ZenBlockPrecision = GameClient()->Map() && str_comp_nocase(GameClient()->Map()->BaseName(), "ZenBlock") == 0;
	if(RefreshAim)
	{
		if(!AllowFullScan && m_aLaserUnfreezeCachedResult[Connection])
			FoundAim = FindLaserSelfUnfreezeAim(World, pShooter, vPredictedTeeCores,
				vPredictedDraggerHistory, vPredictedMoveRestrictions, vPredictedTuneZones, FreezeInTicks,
				&m_aLaserUnfreezeCachedAim[Connection], false, QuickScan,
				&Aim, &Path, &BounceCount, &HitDelayTicks, &EscapeInput, ZenBlockPrecision,
				&m_aLaserUnfreezeSearchState[Connection]);
		// A cached direction can miss briefly as the tee swings. Keep it until
		// the scheduled full scan or the final three-tick fire window.
		if(AllowFullScan)
		{
			FoundAim = FindLaserSelfUnfreezeAim(World, pShooter, vPredictedTeeCores,
				vPredictedDraggerHistory, vPredictedMoveRestrictions, vPredictedTuneZones, FreezeInTicks, nullptr, true, QuickScan,
				&Aim, &Path, &BounceCount, &HitDelayTicks, &EscapeInput, ZenBlockPrecision,
				&m_aLaserUnfreezeSearchState[Connection], &SearchComplete);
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

void CControls::ApplyEdgeAssist(int Dummy)
{
	if(!g_Config.m_ClAutoEdge || !m_aManualHook[Dummy] || m_aAutoHookActive[Dummy] || m_aAutoAvoidActive[Dummy])
		return;

	const CNetObj_Character *pLocal = GameClient()->m_Snap.m_pLocalCharacter;
	const CCharacter *pPracticeLocal = m_MacroPracticeActive ? m_MacroPracticeWorld.GetCharacterById(m_MacroPracticeLocalId) : nullptr;
	if(!pLocal && !pPracticeLocal)
		return;

	const vec2 LocalPos = pPracticeLocal ? pPracticeLocal->Core()->m_Pos :
					       vec2((float)pLocal->m_X, (float)pLocal->m_Y);
	const vec2 ManualAim((float)m_aInputData[Dummy].m_TargetX, (float)m_aInputData[Dummy].m_TargetY);
	if(length(ManualAim) < 1.0f)
		return;

	const float BaseAngle = std::atan2(ManualAim.y, ManualAim.x);
	float BestScore = 1000000.0f;
	vec2 BestAim(0.0f, 0.0f);
	bool Found = false;

	// Scan a narrow fan around the requested angle. The point immediately
	// before the first hookable collision gives a stable edge/corner pixel.
	for(int Offset = -8; Offset <= 8; ++Offset)
	{
		const float Angle = BaseAngle + Offset * (pi / 180.0f);
		const vec2 Direction(std::cos(Angle), std::sin(Angle));
		vec2 CollisionPos;
		vec2 BeforeCollision;
		const int Hit = Collision()->IntersectLineTeleHook(LocalPos, LocalPos + Direction * 360.0f, &CollisionPos, &BeforeCollision);
		if(Hit == 0 || Hit == TILE_NOHOOK)
			continue;

		const vec2 Candidate = BeforeCollision - LocalPos;
		const float CandidateLength = length(Candidate);
		if(CandidateLength < 12.0f || CandidateLength > 360.0f)
			continue;
		const float Score = std::abs((float)Offset) * 1000.0f + CandidateLength;
		if(Score < BestScore)
		{
			BestScore = Score;
			BestAim = Candidate;
			Found = true;
		}
	}

	if(Found)
	{
		m_aInputData[Dummy].m_TargetX = round_to_int(BestAim.x);
		m_aInputData[Dummy].m_TargetY = round_to_int(BestAim.y);
	}
}

void CControls::ApplyEdgeHook(int Dummy)
{
	// Release last tick's automatic edge hook before deciding whether the
	// current movement still needs it. This prevents a stale hook from sticking.
	if(m_aAutoEdgeHookActive[Dummy])
	{
		if(!m_aManualHook[Dummy] && !m_aAutoHookActive[Dummy] && !m_aAutoAvoidActive[Dummy])
			m_aInputData[Dummy].m_Hook = 0;
		m_aAutoEdgeHookActive[Dummy] = false;
	}

	const CNetObj_Character *pLocal = GameClient()->m_Snap.m_pLocalCharacter;
	const CCharacter *pPracticeLocal = m_MacroPracticeActive ? m_MacroPracticeWorld.GetCharacterById(m_MacroPracticeLocalId) : nullptr;
	if(!g_Config.m_ClAutoEdgeHook || (!pLocal && !pPracticeLocal) ||
		m_aManualHook[Dummy] || m_aAutoHookActive[Dummy] || m_aAutoAvoidActive[Dummy])
		return;

	const int Direction = m_aInputData[Dummy].m_Direction;
	if(Direction == 0)
	{
		m_aAutoEdgeHookActive[Dummy] = false;
		return;
	}

	const vec2 LocalPos = pPracticeLocal ? pPracticeLocal->Core()->m_Pos :
					       vec2((float)pLocal->m_X, (float)pLocal->m_Y);
	const bool Grounded = Collision()->IsOnGround(LocalPos, 14.0f);
	const bool GroundAhead = Collision()->CheckPoint(LocalPos.x + Direction * 20.0f, LocalPos.y + 18.0f);
	if(!Grounded || GroundAhead)
	{
		m_aAutoEdgeHookActive[Dummy] = false;
		return;
	}

	// Search from straight ahead to the lower side of the ledge. This is a
	// hook-only rescue: it never presses jump and never changes movement input.
	float BestScore = 1000000.0f;
	vec2 BestAim(0.0f, 0.0f);
	bool Found = false;
	for(int Degrees = -15; Degrees <= 85; Degrees += 5)
	{
		const float Angle = Degrees * pi / 180.0f;
		const vec2 DirectionVector(Direction * std::cos(Angle), std::sin(Angle));
		vec2 CollisionPos;
		vec2 BeforeCollision;
		const int Hit = Collision()->IntersectLineTeleHook(
			LocalPos, LocalPos + DirectionVector * 300.0f, &CollisionPos, &BeforeCollision);
		if(Hit == 0 || Hit == TILE_NOHOOK)
			continue;

		const vec2 Candidate = BeforeCollision - LocalPos;
		const float CandidateLength = length(Candidate);
		if(CandidateLength < 20.0f || CandidateLength > 300.0f)
			continue;

		const float Score = CandidateLength + std::abs((float)Degrees - 35.0f) * 0.8f;
		if(Score < BestScore)
		{
			BestScore = Score;
			BestAim = Candidate;
			Found = true;
		}
	}

	if(Found)
	{
		m_aInputData[Dummy].m_TargetX = round_to_int(BestAim.x);
		m_aInputData[Dummy].m_TargetY = round_to_int(BestAim.y);
		m_aInputData[Dummy].m_Hook = 1;
		m_aAutoEdgeHookActive[Dummy] = true;
	}
	else
	{
		m_aAutoEdgeHookActive[Dummy] = false;
	}
}
void CControls::OnUpdate()
{
	// A key-up callback can be swallowed while the menu or chat captures input.
	if(GameClient()->m_Chat.IsActive() || GameClient()->m_Menus.IsActive())
	{
		m_AutoHookBindActive = false;
		m_AutoHammerBindActive = false;
		m_AutoUnfreezeBindActive = false;
	}
	if(g_Config.m_ClAutoPass && !m_FentBotPlanningOnly && !m_FentBotRouteReady &&
		!m_FentBotActive && !m_AutoPassAutoStartPlanning && !m_MacroPracticeActive &&
		!m_MacroRecording && !m_MacroPlaying && !m_MacroPlaybackLive)
	{
		// Do not drive the live tee from a short, repeatedly rebuilt local route.
		// Plan and certify the full route first, then start using that immutable
		// command sequence.
		ResetAutoPassPath();
		m_FentBotPlanningOnly = true;
		m_AutoPassAutoStartPlanning = true;
		m_AutoPassAutoStartPlanningStartTick = Client()->PredGameTick(
			std::clamp(g_Config.m_ClDummy, 0, NUM_DUMMIES - 1));
		m_AutoPassReplanPending = true;
		m_AutoPassRetryAfter = 0;
		GameClient()->Echo("Автопрохождение: сначала проверяю полный маршрут, персонаж пока не двигается.");
	}
	if(m_AutoPassAutoStartPlanning && !g_Config.m_ClAutoPass && m_FentBotPlanningOnly)
	{
		// The planner is armed from input/config callbacks, while OnUpdate may
		// observe the old config value in the same predicted tick. Require a
		// later server tick before interpreting config-off as user cancellation.
		const int Dummy = std::clamp(g_Config.m_ClDummy, 0, NUM_DUMMIES - 1);
		const int CurrentTick = Client()->PredGameTick(Dummy);
		if(m_AutoPassAutoStartPlanningStartTick < 0)
			m_AutoPassAutoStartPlanningStartTick = CurrentTick;
		else if(CurrentTick > m_AutoPassAutoStartPlanningStartTick)
		{
			m_FentBotPlanningOnly = false;
			ResetAutoPassPath();
			GameClient()->Echo("Автопрохождение: расчёт отменён.");
		}
	}
	if(g_Config.m_ClAutoPass && m_AutoPassPreviewOnly)
	{
		const CGameClient::CSnapState &Snap = GameClient()->m_Snap;
		bool PreviewTargetInvalid = !Snap.m_SpecInfo.m_Active || m_AutoPassPreviewClientId < 0 || m_AutoPassPreviewClientId >= MAX_CLIENTS;
		if(!PreviewTargetInvalid && Snap.m_SpecInfo.m_SpectatorId >= 0)
			PreviewTargetInvalid = Snap.m_SpecInfo.m_SpectatorId != m_AutoPassPreviewClientId;
		if(!PreviewTargetInvalid && Snap.m_SpecInfo.m_SpectatorId < 0)
			PreviewTargetInvalid = !Snap.m_aCharacters[m_AutoPassPreviewClientId].m_Active;
		if(PreviewTargetInvalid)
		{
			ResetAutoPassPath();
			m_AutoPassReplanPending = true;
		}
		else if(!m_AutoPassReplanPending && time_get() >= m_AutoPassRetryAfter)
		{
			CCharacter *pPreviewCharacter = GameClient()->m_PredictedWorld.GetCharacterById(m_AutoPassPreviewClientId);
			// Incomplete previews are retried with a larger search budget even if the tee stands still.
			if(!m_AutoPassPreviewComplete || !pPreviewCharacter ||
				distance(pPreviewCharacter->Core()->m_Pos, m_AutoPassLastProgressPosition) > 32.0f)
				m_AutoPassReplanPending = true;
		}
	}
	const bool FentBotNeedsRoute = m_FentBotPlanningOnly || m_FentBotActive;
	const bool AutoPassRouteEnabled = g_Config.m_ClAutoPass || FentBotNeedsRoute;
	if(AutoPassRouteEnabled && m_AutoPassGrenadePhase == 0 && m_vAutoPassCommands.empty() && !m_AutoPassReplanPending &&
		time_get() >= m_AutoPassRetryAfter)
		m_AutoPassReplanPending = true;
	if(AutoPassRouteEnabled && m_AutoPassGrenadePhase == 0 && m_AutoPassReplanPending &&
		time_get() >= m_AutoPassRetryAfter && Client()->State() == IClient::STATE_ONLINE &&
		!GameClient()->m_Chat.IsActive() && !GameClient()->m_Menus.IsActive() &&
		!m_MacroPlaying && !m_MacroPlaybackLive && !m_MacroRecording && (!m_MacroPracticeActive || m_FentBotPlanningOnly))
	{
		m_AutoPassReplanPending = false;
		if(!BuildAutoPassPath(g_Config.m_ClDummy))
		{
			if(m_AutoPassNavPending)
			{
				// The map-wide distance field is still being expanded. Continue it
				// in small slices; never repeat the expensive whole-map scan at 60 Hz.
				m_AutoPassReplanPending = true;
				m_AutoPassRetryAfter = 0;
			}
			else if(m_FentBotPlanningOnly)
			{
				if(m_FentBotPlanningRetryCount < std::numeric_limits<int>::max())
					++m_FentBotPlanningRetryCount;
				if(!m_vFentBotPlanningCheckpoints.empty())
				{
					// On repeated stalls, discard more than the immediately failed segment.
					// This revisits earlier decisions instead of replaying the same
					// short dead-end from the most recent checkpoint forever.
					size_t BacktrackDepth = 1 + (size_t)std::min(3,
						std::max(0, (m_FentBotPlanningRetryCount - 1) / 2));
					while(m_vFentBotPlanningCheckpoints.size() > 1 && BacktrackDepth > 0)
					{
						m_vFentBotPlanningCheckpoints.pop_back();
						--BacktrackDepth;
					}
					const SFentBotPlanningCheckpoint Checkpoint = m_vFentBotPlanningCheckpoints.back();
					m_FentBotPlanningCore = Checkpoint.m_Core;
					m_FentBotPlanningCoreValid = true;
					m_FentBotPlanningTeleCheckpoint = Checkpoint.m_TeleCheckpoint;
					m_FentBotPlanningMoveRestrictions = Checkpoint.m_MoveRestrictions;
					m_FentBotPlanningTuneZone = Checkpoint.m_TuneZone;
					m_vFentBotPlanningCommands.resize(std::min(Checkpoint.m_CommandCount, m_vFentBotPlanningCommands.size()));
					m_vFentBotPlanningWaypoints.resize(std::min(Checkpoint.m_WaypointCount, m_vFentBotPlanningWaypoints.size()));
				}
				else if(m_FentBotPlanningRetryCount == 1)
				{
					// Initial segment failed before a checkpoint could be saved.
					// Keep the live position as the next root and widen the beam.
					m_FentBotPlanningCoreValid = false;
					m_vFentBotPlanningCommands.clear();
					m_vFentBotPlanningWaypoints.clear();
				}

				m_FentBotPlanningComplete = false;
				m_FentBotPlanningStallCount = 0;
				m_vAutoPassCommands.clear();
				m_vAutoPassWaypoints.clear();
				m_AutoPassCommandIndex = 0;
				m_AutoPassWaypointIndex = 0;
				m_AutoPassCommandTicksRemaining = 0;
				m_AutoPassReplanPending = true;
				m_AutoPassRetryAfter = 0;
			}
			else
			{
				const bool KeepSpectatorPreview = m_AutoPassPreviewOnly && !m_vAutoPassWaypoints.empty();
				const bool WasFailureNotified = m_AutoPassFailureNotified;
				if(KeepSpectatorPreview)
				{
					// Keep the last safe drawing and deepen the next search attempt.
					m_AutoPassPreviewSearchLevel = std::min(m_AutoPassPreviewSearchLevel + 1, 3);
					m_AutoPassReplanPending = false;
					m_AutoPassRetryAfter = time_get() + time_freq() * (m_AutoPassPreviewSearchLevel >= 3 ? 3 : 1);
				}
				else
				{
					const int NextPreviewSearchLevel = std::min(m_AutoPassPreviewSearchLevel + 1, 3);
					ResetAutoPassPath();
					if(GameClient()->m_Snap.m_SpecInfo.m_Active)
						m_AutoPassPreviewSearchLevel = NextPreviewSearchLevel;
					m_AutoPassRetryAfter = time_get() + time_freq() / 10;
				}
				if(!WasFailureNotified)
				{
					if(KeepSpectatorPreview)
						GameClient()->Echo("Fentbot: полный маршрут ещё не готов. Последний безопасный участок оставлен на карте, повторяю поиск.");
					else
						GameClient()->Echo("Fentbot: маршрут пока не найден. Продолжаю поиск.");
				}
				m_AutoPassFailureNotified = true;
			}
		}
		else if(m_FentBotPlanningOnly && !m_AutoPassNavPending &&
			m_FentBotPlanningComplete && !m_vFentBotPlanningCommands.empty() &&
			!m_vAutoPassCommands.empty())
		{
			m_FentBotPlanningOnly = false;
			if(m_AutoPassAutoStartPlanning)
			{
				const int Dummy = std::clamp(g_Config.m_ClDummy, 0, NUM_DUMMIES - 1);
				const int ClientId = m_MacroPracticeActive ? m_MacroPracticeLocalId : GameClient()->m_aLocalIds[Dummy];
				CCharacter *pLiveCharacter = m_MacroPracticeActive ?
					m_MacroPracticeWorld.GetCharacterById(ClientId) :
					GameClient()->m_PredictedWorld.GetCharacterById(ClientId);
				if(!pLiveCharacter ||
					distance(pLiveCharacter->Core()->m_Pos, m_AutoPassLastProgressPosition) > 32.0f)
				{
					// The live tee drifted while the offline planner was working.
					// Never launch a route from stale coordinates.
					m_FentBotPlanningOnly = false;
					ResetAutoPassPath();
					m_FentBotPlanningOnly = true;
					m_AutoPassAutoStartPlanning = true;
					g_Config.m_ClAutoPass = 1;
					m_AutoPassReplanPending = true;
					m_AutoPassRetryAfter = 0;
					GameClient()->Echo("Автопрохождение: игрок сместился во время расчёта — обновляю маршрут от текущей позиции.");
				}
				else
				{
					m_FentBotRouteReady = false;
					m_FentBotActive = true;
					g_Config.m_ClAutoPass = 1;
					m_AutoPassLastProcessedTick = m_MacroPracticeActive ?
						m_MacroPracticeWorld.GameTick() : Client()->PredGameTick(Dummy);
					GameClient()->Echo("Автопрохождение: полный маршрут проверен — начинаю движение.");
				}
			}
			else
			{
				m_FentBotRouteReady = true;
				m_FentBotActive = false;
				GameClient()->Echo("Fentbot: полный маршрут до цели рассчитан. Игрок не двигался — нажми «Запустить Fentbot».");
			}
			m_FentBotPlanningRetryCount = 0;
			m_vFentBotPlanningCheckpoints.clear();
		}
		else if(m_FentBotPlanningOnly && !m_AutoPassNavPending)
		{
			// Continue bounded beam-search slices until a complete route (or a
			// verified grenade boost) is available; don't execute partial paths.
			m_AutoPassReplanPending = true;
			m_AutoPassRetryAfter = 0;
		}
	}
	if(AutoPassRouteEnabled && m_AutoPassNavPending && !m_vAutoPassCommands.empty() &&
		m_AutoPassGrenadePhase == 0 && !m_AutoPassReplanPending && time_get() >= m_AutoPassNavRetryAfter &&
		Client()->State() == IClient::STATE_ONLINE && !GameClient()->m_Chat.IsActive() &&
		!GameClient()->m_Menus.IsActive() && !m_MacroPlaying && !m_MacroPlaybackLive && !m_MacroRecording && (!m_MacroPracticeActive || m_FentBotPlanningOnly))
	{
		m_AutoPassNavOnly = true;
		BuildAutoPassPath(g_Config.m_ClDummy);
		m_AutoPassNavOnly = false;
		m_AutoPassNavRetryAfter = time_get() + time_freq() / 30;
	}
	auto ShotResultCallback = [](void *pUser, int OwnerId, int Weapon, int StartTick, bool Hit, vec2 Position) {
		static_cast<CControls *>(pUser)->OnMacroTrajectoryShotResolved(OwnerId, Weapon, StartTick, Hit, Position);
	};
	GameClient()->m_PredictedWorld.SetMacroTrajectoryShotCallback(this, ShotResultCallback);
	m_MacroPracticeWorld.SetMacroTrajectoryShotCallback(this, ShotResultCallback);

	// A dummy swap can briefly arrive before the selected local id is restored
	// by a fresh snapshot. Retry it here instead of leaving playback on the old tee.
	const int RequestedDummy = std::clamp(g_Config.m_ClDummy, 0, NUM_DUMMIES - 1);
	if(m_MacroPlaybackLive && m_MacroPlaying &&
		RequestedDummy != m_MacroPlaybackDummy &&
		GameClient()->m_aLocalIds[RequestedDummy] >= 0)
		OnMacroPracticeDummySwap();

	if(!m_MacroPracticeActive)
	{
		if(m_MacroLiveFlyHeld && (GameClient()->m_Chat.IsActive() || GameClient()->m_Menus.IsActive()))
		{
			m_MacroLiveFlyHeld = false;
			SetMacroFlyButton(false);
			CNetObj_PlayerInput &DummyInput = GameClient()->m_DummyInput;
			DummyInput.m_PlayerFlags = PLAYERFLAG_PLAYING;
			DummyInput.m_WantedWeapon = 0;
			if(DummyInput.m_Fire & 1)
				++DummyInput.m_Fire;
			DummyInput.m_Fire &= INPUT_STATE_MASK;
			m_aInputData[1 - g_Config.m_ClDummy] = DummyInput;
		}
		return;
	}

	// The live prediction buffers are intentionally never read or modified here.
	// Standard binds populate m_MacroPracticeInput through the isolated handlers.
	PopulateMacroPracticeWorld();

	if(m_MacroPracticeDummySwapPending)
	{
		const int RequestedLocalId = GameClient()->m_aLocalIds[g_Config.m_ClDummy];
		if(RequestedLocalId >= 0 && RequestedLocalId < MAX_CLIENTS &&
			SwitchMacroPracticeCharacter(RequestedLocalId))
		{
			m_MacroPracticeDummySwapPending = false;
		}
		else
		{
			// Keep both the live server tee and the previous practice tee untouched
			// until the requested tee has a clone in the isolated world.
			m_MacroPracticeLastServerTick = Client()->PredGameTick(g_Config.m_ClDummy);
			return;
		}
	}

	const int Dummy = g_Config.m_ClDummy;
	CNetObj_PlayerInput PracticeInput = m_MacroPracticeInput;
	PracticeInput.m_PlayerFlags = PLAYERFLAG_PLAYING;

	vec2 PracticeAim = m_aMousePos[Dummy];
	if(g_Config.m_ClSubTickAiming && m_aMousePosOnAction[Dummy] != vec2(0.0f, 0.0f))
	{
		PracticeAim = m_aMousePosOnAction[Dummy];
		m_aMousePosOnAction[Dummy] = vec2(0.0f, 0.0f);
	}
	PracticeInput.m_TargetX = (int)PracticeAim.x;
	PracticeInput.m_TargetY = (int)PracticeAim.y;
	if(PracticeInput.m_TargetX == 0 && PracticeInput.m_TargetY == 0)
		PracticeInput.m_TargetX = 1;
	PracticeInput.m_Direction = m_MacroPracticeDirectionLeft == m_MacroPracticeDirectionRight ? 0 :
												    (m_MacroPracticeDirectionLeft ? -1 : 1);

	const bool SlowPracticeInput = !m_MacroRecording && !m_MacroPlaying &&
				       MacroPracticeRate() < SERVER_TICK_SPEED;
	if(SlowPracticeInput)
	{
		if(PracticeInput.m_WantedWeapon > 0)
		{
			m_MacroPracticePendingWantedWeapon = PracticeInput.m_WantedWeapon;
			m_MacroPracticeInput.m_WantedWeapon = 0;
		}
		PracticeInput.m_WantedWeapon = 0;
	}

	// The second local tee is deliberately AFK: it gets no copied movement,
	// cursor, weapon or fire input. It still participates in world physics and
	// can be moved by hooks, hammer hits, projectiles and map interactions.
	CNetObj_PlayerInput PracticeDummyInput{};
	PracticeDummyInput.m_PlayerFlags = PLAYERFLAG_PLAYING;
	PracticeDummyInput.m_TargetX = 1;

	// Drive the private world from the predicted server tick clock. Render
	// frequency and wall-clock jitter cannot change how many physics ticks pass.
	const int CurrentServerTick = Client()->PredGameTick(Dummy);
	int TickDelta = 0;
	if(m_MacroPracticeLastServerTick < 0 || CurrentServerTick < m_MacroPracticeLastServerTick)
	{
		m_MacroPracticeLastServerTick = CurrentServerTick;
		m_MacroPracticeAccumulator = 0;
	}
	else
	{
		TickDelta = CurrentServerTick - m_MacroPracticeLastServerTick;
		m_MacroPracticeLastServerTick = CurrentServerTick;
	}

	// Do not simulate while the player is typing or viewing a menu. Paused
	// recording and paused playback both keep an exact, stationary world.
	const bool UiCapturesInput = GameClient()->m_Chat.IsActive() || GameClient()->m_Menus.IsActive();
	const bool MacroPaused = (m_MacroRecording && m_MacroRecordingPaused) ||
				 (m_MacroPlaying && m_MacroPlaybackPaused);
	if(UiCapturesInput)
	{
		m_MacroPracticeAccumulator = 0;
		m_MacroPracticeLastServerTick = CurrentServerTick;
		// DDNet intentionally suppresses bind release callbacks while a menu,
		// chat or console is open. Clear the private held-input state here so
		// a movement/hook/fire bind cannot remain stuck after closing the UI.
		m_MacroPracticeDirectionLeft = false;
		m_MacroPracticeDirectionRight = false;
		m_MacroPracticePendingDirectionLeft = false;
		m_MacroPracticePendingDirectionRight = false;
		m_MacroPracticePendingJump = false;
		m_MacroPracticePendingHook = false;
		m_MacroPracticePendingWantedWeapon = 0;
		m_MacroPracticeInput.m_Jump = 0;
		m_MacroPracticeInput.m_Hook = 0;
		m_MacroPracticeInput.m_WantedWeapon = 0;
		if(m_MacroPracticeInput.m_Fire & 1)
			++m_MacroPracticeInput.m_Fire;
		m_MacroPracticeInput.m_Fire &= INPUT_STATE_MASK;
		m_MacroPracticePendingFireTransitions = 0;
		m_MacroPracticeFireCounter = m_MacroPracticeInput.m_Fire & INPUT_STATE_MASK;

		// A +bind release callback can be suppressed while a menu or chat is
		// active. Explicitly release the private FP fly helper as well, otherwise
		// its hammer-fire state can remain held after the interface is closed.
		if(m_MacroPracticeFlyHeld || m_MacroPracticeFlyReleasePending)
		{
			SetMacroFlyButton(false);
			if(m_MacroPracticeDummyInput.m_Fire & 1)
				++m_MacroPracticeDummyInput.m_Fire;
			m_MacroPracticeDummyInput.m_Fire &= INPUT_STATE_MASK;
			m_MacroPracticeDummyInput.m_WantedWeapon = 0;
			m_MacroPracticeFlyHeld = false;
			// Keep one release step pending so the private copy receives the
			// button-up state when simulation resumes after the UI closes.
			m_MacroPracticeFlyReleasePending = true;
		}
		if(m_MacroPracticeInput.m_NextWeapon & 1)
			++m_MacroPracticeInput.m_NextWeapon;
		if(m_MacroPracticeInput.m_PrevWeapon & 1)
			++m_MacroPracticeInput.m_PrevWeapon;
		m_aManualHook[Dummy] = false;
		return;
	}
	if(MacroPaused)
	{
		m_MacroPracticeAccumulator = 0;
		m_MacroPracticeLastServerTick = CurrentServerTick;
		return;
	}

	// Reuse DDNet's existing hook/edge/fly assist logic against a temporary
	// copy of the practice input. During recorded playback only the explicit
	// triplefly helper may add secondary-tee input; ordinary assists must not
	// overwrite the actions saved in the macro.
	if((!m_MacroPlaying && !m_FentBotActive) || m_AutoTripleflyBindActive)
	{
		const CNetObj_PlayerInput SavedServerInput = m_aInputData[Dummy];
		m_aInputData[Dummy] = PracticeInput;
		ApplyHookAutomation(Dummy);
		if(!m_MacroPlaying)
		{
			ApplyEdgeAssist(Dummy);
			ApplyEdgeHook(Dummy);
		}
		PracticeInput = m_aInputData[Dummy];
		m_aInputData[Dummy] = SavedServerInput;
	}
	// Rate controls how many source frames are simulated per predicted server
	// tick. Each source frame still runs full DDNet physics at 50 Hz.
	const int PracticeRate = std::clamp(
		m_MacroPlaying ? m_MacroPlaybackRate :
		(m_MacroRecording ? m_MacroRecordingRate : MacroPracticeRate()),
		1, (int)SERVER_TICK_SPEED);
	m_MacroPracticeWorld.SetGameTickSpeed(SERVER_TICK_SPEED);
	m_MacroPracticeAccumulator += (int64_t)TickDelta * PracticeRate;

	int Steps = 0;
	const int MaxStepsPerUpdate = SERVER_TICK_SPEED;
	bool ConsumeWantedWeapon = PracticeInput.m_WantedWeapon > 0;
	while(m_MacroPracticeAccumulator >= SERVER_TICK_SPEED && Steps < MaxStepsPerUpdate)
	{
		m_MacroPracticeAccumulator -= SERVER_TICK_SPEED;
		const bool WasPlaying = m_MacroPlaying;
		CNetObj_PlayerInput StepDummyInput = PracticeDummyInput;
		if(!m_MacroPlaying && m_MacroPracticeDummyEnabled)
		{
			StepDummyInput = m_MacroPracticeDummyInput;
			StepDummyInput.m_Direction = m_MacroPracticeDummyLeft == m_MacroPracticeDummyRight ? 0 :
													     (m_MacroPracticeDummyLeft ? -1 : 1);
		}
		if(m_MacroPracticeFlyHeld || m_MacroPracticeFlyReleasePending)
		{
			StepDummyInput = m_MacroPracticeDummyInput;
			if(m_MacroPracticeFlyHeld && !(StepDummyInput.m_Fire & 1))
				++StepDummyInput.m_Fire;
			else if(!m_MacroPracticeFlyHeld && (StepDummyInput.m_Fire & 1))
				++StepDummyInput.m_Fire;
			StepDummyInput.m_Fire &= INPUT_STATE_MASK;
			StepDummyInput.m_PlayerFlags = PLAYERFLAG_PLAYING;
			const int PracticeDummyId = GameClient()->m_aLocalIds[!Dummy];
			CCharacter *pPracticeDriver = m_MacroPracticeWorld.GetCharacterById(m_MacroPracticeLocalId);
			CCharacter *pPracticeDummy = m_MacroPracticeWorld.GetCharacterById(PracticeDummyId);
			if(m_MacroPracticeFlyHeld && pPracticeDriver && pPracticeDummy)
			{
				vec2 Aim = pPracticeDriver->Core()->m_Pos - pPracticeDummy->Core()->m_Pos;
				if(length(Aim) < 1.0f)
					Aim = vec2(1.0f, 0.0f);
				StepDummyInput.m_TargetX = round_to_int(Aim.x);
				StepDummyInput.m_TargetY = round_to_int(Aim.y);
				StepDummyInput.m_WantedWeapon =
					pPracticeDummy->GetActiveWeapon() == WEAPON_HAMMER ? 0 : WEAPON_HAMMER + 1;
			}
		}
		if(m_AutoTripleflyBindActive && m_MacroPracticeActive)
		{
			CCharacter *pPracticeDriver = m_MacroPracticeWorld.GetCharacterById(m_MacroPracticeLocalId);
			const int PracticeDummyId = GameClient()->m_aLocalIds[!Dummy];
			CCharacter *pPracticeDummy = m_MacroPracticeWorld.GetCharacterById(PracticeDummyId);
			if(pPracticeDriver && pPracticeDummy)
			{
				vec2 Aim = pPracticeDriver->Core()->m_Pos - pPracticeDummy->Core()->m_Pos;
				if(length(Aim) < 1.0f)
					Aim = vec2(1.0f, 0.0f);

				StepDummyInput.m_PlayerFlags = PLAYERFLAG_PLAYING;
				StepDummyInput.m_TargetX = round_to_int(Aim.x);
				StepDummyInput.m_TargetY = round_to_int(Aim.y);
				StepDummyInput.m_Direction = 0;
				StepDummyInput.m_Hook = 0;
				StepDummyInput.m_WantedWeapon =
					pPracticeDummy->GetActiveWeapon() == WEAPON_HAMMER ? 0 : WEAPON_HAMMER + 1;

				// A short hammer press every eight private-world ticks leaves
				// time for the hammer cooldown and makes the hit repeatable.
				const int PracticeTick = m_MacroPracticeWorld.GameTick();
				if(m_TripleflyNextHookTick < 0 || PracticeTick >= m_TripleflyNextHookTick)
				{
					if(!(m_MacroPracticeDummyInput.m_Fire & 1))
						++m_MacroPracticeDummyInput.m_Fire;
					m_TripleflyNextHookTick = PracticeTick + 8;
				}
				else if(m_MacroPracticeDummyInput.m_Fire & 1)
				{
					++m_MacroPracticeDummyInput.m_Fire;
				}
				m_MacroPracticeDummyInput.m_Fire &= INPUT_STATE_MASK;
				StepDummyInput.m_Fire = m_MacroPracticeDummyInput.m_Fire;
			}
		}
		else if(m_AutoTripleflyBindActive)
		{
			StepDummyInput.m_PlayerFlags = PLAYERFLAG_PLAYING;
			StepDummyInput.m_TargetX = m_aTripleflyAimX[Dummy] == 0 && m_aTripleflyAimY[Dummy] == 0 ? 1 : m_aTripleflyAimX[Dummy];
			StepDummyInput.m_TargetY = m_aTripleflyAimY[Dummy];
			StepDummyInput.m_Direction = 0;
			if(m_TripleflyHammerBeforeHook)
			{
				if(!(m_MacroPracticeDummyInput.m_Fire & 1))
					++m_MacroPracticeDummyInput.m_Fire;
				m_MacroPracticeDummyInput.m_Fire &= INPUT_STATE_MASK;
				StepDummyInput.m_Fire = m_MacroPracticeDummyInput.m_Fire;
				StepDummyInput.m_WantedWeapon = WEAPON_HAMMER + 1;
				StepDummyInput.m_Hook = 0;
			}
			else
			{
				if(m_MacroPracticeDummyInput.m_Fire & 1)
					++m_MacroPracticeDummyInput.m_Fire;
				m_MacroPracticeDummyInput.m_Fire &= INPUT_STATE_MASK;
				StepDummyInput.m_Fire = m_MacroPracticeDummyInput.m_Fire;
				StepDummyInput.m_WantedWeapon = 0;
				StepDummyInput.m_Hook = m_aTripleflyTargetFound[Dummy] && TripleflyHookActive();
			}
		}
		ApplyLaserUnfreezeInput(Dummy, PracticeInput, true, &StepDummyInput);
		ApplyLaserUnfreezeInput(1 - Dummy, StepDummyInput, true, &PracticeInput);
		if(m_FentBotActive)
		{
			ApplyAutoPassInput(Dummy, &PracticeInput);
			m_MacroPracticeInput = PracticeInput;
		}
		// Record the final input once per scheduled physics step, after auto-
		// unfreeze has selected any verified laser aim. Key callbacks between
		// steps use the same logical current-tick timestamp.
		if(m_MacroRecording)
			RecordMacroInputSample(PracticeInput);
		const bool AdvancePrivateMacroClock = m_MacroPlaying && !m_MacroPlaybackLive;
		if(AdvancePrivateMacroClock)
			AdvanceMacroEvents(false);

		SimulateMacroPracticeTick(PracticeInput, StepDummyInput);
		if(AdvancePrivateMacroClock && m_MacroPlaying)
			++m_MacroPlaybackElapsedTicks;
		++Steps;
		if(ConsumeWantedWeapon)
		{
			// Direct weapon selection is a one-tick event, not a held input.
			PracticeInput.m_WantedWeapon = 0;
			m_MacroPracticeInput.m_WantedWeapon = 0;
			ConsumeWantedWeapon = false;
		}
		if(!m_MacroPracticeActive || (WasPlaying && !m_MacroPlaying))
		{
			m_MacroPracticeAccumulator = 0;
			m_MacroPracticePhysicsRemainder = 0;
			break;
		}
	}
}

void CControls::BeginAutoPassTargetPick()
{
	m_FentBotPlanningOnly = false;
	m_FentBotRouteReady = false;
	m_FentBotActive = false;
	g_Config.m_ClAutoPass = 0;
	m_AutoPassTargetPicking = true;
	StopVortDrawStroke();
	GameClient()->Echo("Fentbot: закрой меню и нажми ЛКМ по точке назначения. Без своей точки можно идти к TILE_FINISH.");
}

void CControls::ClearAutoPassTarget()
{
	m_AutoPassTargetPicking = false;
	m_AutoPassHasTarget = false;
	m_aAutoPassTargetMapName[0] = '\0';
	m_FentBotPlanningOnly = false;
	m_FentBotRouteReady = false;
	m_FentBotActive = false;
	g_Config.m_ClAutoPass = 0;
	ResetAutoPassPath();
	GameClient()->Echo("Fentbot: пользовательская цель очищена.");
}

void CControls::PlanFentBotRoute()
{
	if(m_MacroRecording || m_MacroPlaying || m_MacroPlaybackLive)
	{
		GameClient()->Echo("Fentbot: останови запись или воспроизведение макроса перед планированием.");
		return;
	}
	if(Client()->State() != IClient::STATE_ONLINE ||
		(!m_MacroPracticeActive && GameClient()->m_Snap.m_SpecInfo.m_Active))
	{
		GameClient()->Echo("Fentbot: для расчёта пути нужен подключённый игрок, не режим наблюдателя.");
		return;
	}
	if(m_AutoPassTargetPicking)
	{
		GameClient()->Echo("Fentbot: сначала выбери точку на карте.");
		return;
	}

	g_Config.m_ClAutoPass = 0;
	m_AutoPassAutoStartPlanning = false;
	m_AutoPassAutoStartPlanningStartTick = -1;
	m_FentBotPlanningOnly = true;
	m_FentBotRouteReady = false;
	m_FentBotActive = false;
	m_AutoPassNavOnly = false;
	ResetAutoPassPath();
	m_FentBotPlanningOnly = true;
	m_AutoPassReplanPending = true;
	m_AutoPassRetryAfter = 0;
	GameClient()->Echo("Fentbot: строю маршрут в фоне. Персонаж останется на месте до готовности пути.");
}

void CControls::StartFentBot()
{
	if(!m_FentBotRouteReady || !m_FentBotPlanningComplete || m_vAutoPassCommands.empty())
	{
		GameClient()->Echo(m_FentBotPlanningOnly ? "Fentbot: маршрут ещё строится." : "Fentbot: сначала построй маршрут.");
		return;
	}
	if(Client()->State() != IClient::STATE_ONLINE ||
		(!m_MacroPracticeActive && GameClient()->m_Snap.m_SpecInfo.m_Active))
	{
		GameClient()->Echo("Fentbot: запуск доступен в обычной игре или в FP-мире.");
		return;
	}
	const int Dummy = std::clamp(g_Config.m_ClDummy, 0, NUM_DUMMIES - 1);
	const int ClientId = m_MacroPracticeActive ? m_MacroPracticeLocalId : GameClient()->m_aLocalIds[Dummy];
	CCharacter *pCharacter = m_MacroPracticeActive ?
		m_MacroPracticeWorld.GetCharacterById(ClientId) :
		GameClient()->m_PredictedWorld.GetCharacterById(ClientId);
	const char *pCurrentMap = GameClient()->Map() ? GameClient()->Map()->BaseName() : "";
	if(!pCharacter || !pCurrentMap[0] || str_comp_nocase(m_aAutoPassMapName, pCurrentMap) != 0)
	{
		StopFentBot();
		GameClient()->Echo("Fentbot: карта или персонаж изменились. Построй маршрут заново.");
		return;
	}
	if(distance(pCharacter->Core()->m_Pos, m_AutoPassLastProgressPosition) > 32.0f)
	{
		PlanFentBotRoute();
		GameClient()->Echo("Fentbot: стартовая позиция изменилась. Перестраиваю маршрут от текущей позиции.");
		return;
	}

	m_FentBotRouteReady = false;
	m_FentBotPlanningOnly = false;
	m_FentBotActive = true;
	m_AutoPassAutoStartPlanning = false;
	m_AutoPassAutoStartPlanningStartTick = -1;
	g_Config.m_ClAutoPass = 1;
	m_AutoPassLastProcessedTick = m_MacroPracticeActive ?
		m_MacroPracticeWorld.GameTick() : Client()->PredGameTick(Dummy);
	GameClient()->Echo(m_MacroPracticeActive ?
		"Fentbot: маршрут запущен в изолированном FP-мире." : "Fentbot: маршрут запущен.");
}

bool CControls::SaveFentBotRouteAsMacro()
{
	if(!m_FentBotRouteReady || !m_FentBotPlanningComplete || m_vAutoPassCommands.empty())
	{
		GameClient()->Echo("Fentbot: сначала построй полный маршрут.");
		return false;
	}
	if(m_MacroRecording || m_MacroPlaying || m_MacroPlaybackLive)
	{
		GameClient()->Echo("Fentbot: останови текущую запись или воспроизведение перед экспортом.");
		return false;
	}
	if(m_AutoPassGrenadePhase != 0)
	{
		GameClient()->Echo("Fentbot: маршрут ещё содержит незавершённый гранатный этап. Экспорт пока недоступен.");
		return false;
	}

	const int Dummy = std::clamp(g_Config.m_ClDummy, 0, NUM_DUMMIES - 1);
	CGameWorld &RouteWorld = m_MacroPracticeActive ? m_MacroPracticeWorld : GameClient()->m_PredictedWorld;
	const int ClientId = m_MacroPracticeActive ? m_MacroPracticeLocalId : GameClient()->m_aLocalIds[Dummy];
	CCharacter *pCharacter = RouteWorld.GetCharacterById(ClientId);
	const char *pCurrentMap = GameClient()->Map() ? GameClient()->Map()->BaseName() : "";
	if(!pCharacter || !pCurrentMap[0] || str_comp_nocase(m_aAutoPassMapName, pCurrentMap) != 0 ||
		distance(pCharacter->Core()->m_Pos, m_AutoPassLastProgressPosition) > 32.0f)
	{
		GameClient()->Echo("Fentbot: стартовая позиция или карта изменилась. Перестрой маршрут перед экспортом.");
		return false;
	}

	uint64_t TotalTicks = 0;
	for(const SAutoPassCommand &Command : m_vAutoPassCommands)
	{
		if(Command.m_DurationTicks <= 0)
		{
			GameClient()->Echo("Fentbot: маршрут содержит некорректную длительность действия.");
			return false;
		}
		TotalTicks += (uint64_t)Command.m_DurationTicks;
		if(TotalTicks > (uint64_t)MACRO_MAX_FILE_FRAMES)
		{
			GameClient()->Echo("Fentbot: маршрут длиннее предельной длительности макроса при 50 Гц.");
			return false;
		}
	}
	if(TotalTicks == 0)
		return false;

	// One saved frame is one simulated source tick. Never downsample a route:
	// that would change hook/fire press and release boundaries.
	const int RouteRecordRate = SERVER_TICK_SPEED;
	const int SourceTicksPerFrame = 1;
	const uint64_t FrameCount64 = TotalTicks;
	if(FrameCount64 == 0 || FrameCount64 > MACRO_MAX_FILE_FRAMES)
	{
		GameClient()->Echo("Fentbot: маршрут превышает лимит кадров макроса.");
		return false;
	}
	const uint32_t FrameCount = (uint32_t)FrameCount64;

	char aMacroName[96];
	bool FoundName = false;
	for(int Suffix = 1; Suffix < 100000; ++Suffix)
	{
		str_format(aMacroName, sizeof(aMacroName), "FentBot_%03d", Suffix);
		char aPath[160];
		if(MacroFilePath(aMacroName, aPath, sizeof(aPath)) &&
			!Storage()->FileExists(aPath, IStorage::TYPE_SAVE))
		{
			FoundName = true;
			break;
		}
	}
	if(!FoundName)
	{
		GameClient()->Echo("Fentbot: не удалось подобрать свободное имя макроса.");
		return false;
	}

	// SaveMacro writes the standard .dmacro format. Temporarily stage an
	// input-only timeline, then restore every in-memory macro buffer so an
	// already loaded recording or playback is never overwritten by export.
	std::vector<SMacroFrame> SavedFrames = std::move(m_vMacroFrames);
	std::vector<uint32_t> SavedFrameTimes = std::move(m_vMacroFrameTicks);
	std::vector<SMacroEventSample> SavedEvents = std::move(m_vMacroEvents);
	std::vector<SMacroInputSample> SavedInputSamples[NUM_DUMMIES];
	for(int Connection = 0; Connection < NUM_DUMMIES; ++Connection)
		SavedInputSamples[Connection] = std::move(m_avMacroInputSamples[Connection]);
	char aSavedMapName[sizeof(m_aMacroMapName)];
	str_copy(aSavedMapName, m_aMacroMapName, sizeof(aSavedMapName));
	const int SavedRecordingRate = m_MacroRecordingRate;

	m_vMacroFrames.clear();
	m_vMacroFrames.reserve(FrameCount);
	m_vMacroFrameTicks.clear();
	m_vMacroFrameTicks.reserve(FrameCount);
	m_vMacroEvents.clear();
	for(auto &vSamples : m_avMacroInputSamples)
		vSamples.clear();
	str_copy(m_aMacroMapName, pCurrentMap);
	m_MacroRecordingRate = RouteRecordRate;

	CNetObj_CharacterCore StartCore{};
	pCharacter->Core()->Write(&StartCore);
	const int StartWeapon = pCharacter->GetActiveWeapon();
	const int StartAttackTick = pCharacter->GetAttackTick();
	const int StartFreezeTime = pCharacter->m_FreezeTime;
	const int StartFrozenLastTick = pCharacter->m_FrozenLastTick ? 1 : 0;

	uint32_t FrameIndex = 0;
	int CommandIndex = 0;
	uint64_t CommandEndTick = (uint64_t)m_vAutoPassCommands.front().m_DurationTicks;
	for(; FrameIndex < FrameCount; ++FrameIndex)
	{
		const uint64_t SourceTick = (uint64_t)FrameIndex * SourceTicksPerFrame;
		while(CommandIndex + 1 < (int)m_vAutoPassCommands.size() && SourceTick >= CommandEndTick)
		{
			++CommandIndex;
			CommandEndTick += (uint64_t)m_vAutoPassCommands[CommandIndex].m_DurationTicks;
		}
		const SAutoPassCommand &Command = m_vAutoPassCommands[CommandIndex];

		CNetObj_PlayerInput Input{};
		Input.m_PlayerFlags = PLAYERFLAG_PLAYING;
		Input.m_Direction = std::clamp(Command.m_Direction, -1, 1);
		Input.m_Jump = Command.m_Jump ? 1 : 0;
		Input.m_Hook = Command.m_Hook ? 1 : 0;
		Input.m_TargetX = Command.m_TargetX;
		Input.m_TargetY = Command.m_TargetY;
		if(Input.m_TargetX == 0 && Input.m_TargetY == 0)
			Input.m_TargetX = 1;

		SMacroFrame Frame{};
		Frame.m_Input = Input;
		Frame.m_ClientId = -2 - Dummy;
		Frame.m_Tick = (int)FrameIndex + 1;
		Frame.m_ShowHookColl = m_aShowHookColl[Dummy] != 0;
		Frame.m_HasCoordinates = 0;
		if(FrameIndex == 0)
		{
			// Preserve the exact starting snapshot for macro preview and restore.
			Frame.m_HasCoordinates = 1;
			Frame.m_PreCore = StartCore;
			Frame.m_Core = StartCore;
			Frame.m_PreWeapon = StartWeapon;
			Frame.m_Weapon = StartWeapon;
			Frame.m_PreAttackTick = StartAttackTick;
			Frame.m_AttackTick = StartAttackTick;
			Frame.m_PreFreezeTime = StartFreezeTime;
			Frame.m_FreezeTime = StartFreezeTime;
			Frame.m_PreFrozenLastTick = StartFrozenLastTick;
			Frame.m_FrozenLastTick = StartFrozenLastTick;
			Frame.m_HasWeaponInventoryState = 1;
			for(int Weapon = 0; Weapon < NUM_WEAPONS; ++Weapon)
			{
				Frame.m_aPreWeaponAmmo[Weapon] = pCharacter->Core()->m_aWeapons[Weapon].m_Ammo;
				Frame.m_aWeaponAmmo[Weapon] = pCharacter->Core()->m_aWeapons[Weapon].m_Ammo;
				Frame.m_aWeaponGot[Weapon] = pCharacter->Core()->m_aWeapons[Weapon].m_Got ? 1 : 0;
			}
			static_cast<CNetObj_CharacterCore &>(Frame.m_Character) = Frame.m_Core;
			Frame.m_Character.m_Weapon = Frame.m_Weapon;
			Frame.m_Character.m_AttackTick = Frame.m_AttackTick;
			Frame.m_Character.m_Tick = Frame.m_Tick;
		}
		m_vMacroFrames.push_back(Frame);
		m_vMacroFrameTicks.push_back(FrameIndex);
	}

	const bool Saved = SaveMacro(aMacroName);
	m_vMacroFrames = std::move(SavedFrames);
	m_vMacroFrameTicks = std::move(SavedFrameTimes);
	m_vMacroEvents = std::move(SavedEvents);
	for(int Connection = 0; Connection < NUM_DUMMIES; ++Connection)
		m_avMacroInputSamples[Connection] = std::move(SavedInputSamples[Connection]);
	str_copy(m_aMacroMapName, aSavedMapName, sizeof(m_aMacroMapName));
	m_MacroRecordingRate = SavedRecordingRate;

	if(Saved)
	{
		char aMessage[160];
		str_format(aMessage, sizeof(aMessage), "Fentbot: маршрут сохранён как «%s»: %u кадров, %llu исходных тиков, %d кадров/с.", aMacroName, FrameIndex, (unsigned long long)TotalTicks, RouteRecordRate);
		GameClient()->Echo(aMessage);
	}
	else
		GameClient()->Echo("Fentbot: не удалось записать файл макроса.");
	return Saved;
}

void CControls::StopFentBot()
{
	g_Config.m_ClAutoPass = 0;
	m_FentBotPlanningOnly = false;
	m_FentBotRouteReady = false;
	m_FentBotActive = false;
	ResetAutoPassPath();

	// Stop takes effect in the same UI/input event: don't wait for the next
	// route segment and don't leave a held movement or hook state behind.
	const int Dummy = std::clamp(g_Config.m_ClDummy, 0, NUM_DUMMIES - 1);
	if(m_MacroPracticeActive)
	{
		m_MacroPracticeInput.m_Direction = 0;
		m_MacroPracticeInput.m_Jump = 0;
		m_MacroPracticeInput.m_Hook = 0;
		m_MacroPracticeDirectionLeft = false;
		m_MacroPracticeDirectionRight = false;
	}
	else
	{
		m_aInputData[Dummy].m_Direction = 0;
		m_aInputData[Dummy].m_Jump = 0;
		m_aInputData[Dummy].m_Hook = 0;
		m_aInputDirectionLeft[Dummy] = 0;
		m_aInputDirectionRight[Dummy] = 0;
		m_aManualHook[Dummy] = false;
	}
	GameClient()->Echo("Fentbot остановлен.");
}

void CControls::LoadFentBotHints(const char *pMapName, int Width, int Height)
{
	const int64_t Count64 = (int64_t)Width * Height;
	if(!pMapName || Width <= 0 || Height <= 0 || Count64 <= 0 || Count64 > 500000)
		return;
	if(str_comp_nocase(m_aFentBotHintsMapName, pMapName) == 0 &&
		m_vFentBotHintTiles.size() == (size_t)Count64)
		return;
	m_vFentBotHintTiles.assign((size_t)Count64, 0);
	str_copy(m_aFentBotHintsMapName, pMapName, sizeof(m_aFentBotHintsMapName));
	char aPath[128];
	str_format(aPath, sizeof(aPath), "fentbot_hints/%s.bin", pMapName);
	IOHANDLE File = Storage()->OpenFile(aPath, IOFLAG_READ, IStorage::TYPE_SAVE);
	if(!File)
		return;
	constexpr uint32_t HINT_MAGIC = 0x544E4546;
	uint32_t Magic = 0;
	int StoredWidth = 0;
	int StoredHeight = 0;
	const bool HeaderOk = io_read(File, &Magic, sizeof(Magic)) == sizeof(Magic) &&
		io_read(File, &StoredWidth, sizeof(StoredWidth)) == sizeof(StoredWidth) &&
		io_read(File, &StoredHeight, sizeof(StoredHeight)) == sizeof(StoredHeight);
	const bool DimensionsOk = HeaderOk && Magic == HINT_MAGIC && StoredWidth == Width && StoredHeight == Height;
	if(DimensionsOk)
		io_read(File, m_vFentBotHintTiles.data(), (int64_t)m_vFentBotHintTiles.size());
	io_close(File);
}

bool CControls::SaveFentBotHints()
{
	CCollision *pCollision = m_MacroPracticeActive ? &m_MacroPracticeCollision : GameClient()->Collision();
	if(!pCollision || m_aFentBotHintsMapName[0] == '\0' ||
		m_vFentBotHintTiles.size() != (size_t)pCollision->GetWidth() * (size_t)pCollision->GetHeight())
		return false;
	Storage()->CreateFolder("fentbot_hints", IStorage::TYPE_SAVE);
	char aPath[128];
	str_format(aPath, sizeof(aPath), "fentbot_hints/%s.bin", m_aFentBotHintsMapName);
	IOHANDLE File = Storage()->OpenFile(aPath, IOFLAG_WRITE, IStorage::TYPE_SAVE);
	if(!File)
		return false;
	constexpr uint32_t HINT_MAGIC = 0x544E4546;
	const int Width = pCollision->GetWidth();
	const int Height = pCollision->GetHeight();
	const bool Written = io_write(File, &HINT_MAGIC, sizeof(HINT_MAGIC)) == sizeof(HINT_MAGIC) &&
		io_write(File, &Width, sizeof(Width)) == sizeof(Width) &&
		io_write(File, &Height, sizeof(Height)) == sizeof(Height) &&
		io_write(File, m_vFentBotHintTiles.data(), (int64_t)m_vFentBotHintTiles.size()) == (int64_t)m_vFentBotHintTiles.size();
	io_close(File);
	return Written;
}

bool CControls::BuildAutoPassPath(int Dummy)
{
	Dummy = std::clamp(Dummy, 0, NUM_DUMMIES - 1);
	CCollision *pCollision = m_MacroPracticeActive ? &m_MacroPracticeCollision : GameClient()->Collision();
	CGameWorld &PlanningWorld = m_MacroPracticeActive ? m_MacroPracticeWorld : GameClient()->m_PredictedWorld;
	int ClientId = m_MacroPracticeActive ? m_MacroPracticeLocalId : GameClient()->m_aLocalIds[Dummy];
	bool PreviewOnly = false;
	if(GameClient()->m_Snap.m_SpecInfo.m_Active)
	{
		PreviewOnly = true;
		const int SpectatorId = GameClient()->m_Snap.m_SpecInfo.m_SpectatorId;
		if(SpectatorId >= 0 && SpectatorId < MAX_CLIENTS)
			ClientId = SpectatorId;
		else
		{
			// Freeview has no followed ID. Use the active tee nearest the camera center.
			const CGameClient::CSnapState &Snap = GameClient()->m_Snap;
			const vec2 CameraCenter = GameClient()->m_Camera.m_Center;
			float BestDistance = std::numeric_limits<float>::max();
			ClientId = -1;
			for(int CandidateId = 0; CandidateId < MAX_CLIENTS; ++CandidateId)
			{
				if(!Snap.m_aCharacters[CandidateId].m_Active || !Snap.m_apPlayerInfos[CandidateId] ||
					Snap.m_apPlayerInfos[CandidateId]->m_Team == TEAM_SPECTATORS)
					continue;
				CCharacter *pCandidate = PlanningWorld.GetCharacterById(CandidateId);
				if(!pCandidate)
					continue;
				const CNetObj_Character &SnappedCharacter = Snap.m_aCharacters[CandidateId].m_Cur;
				const float CandidateDistance = distance(CameraCenter, vec2(SnappedCharacter.m_X, SnappedCharacter.m_Y));
				if(CandidateDistance < BestDistance)
				{
					BestDistance = CandidateDistance;
					ClientId = CandidateId;
				}
			}
		}
	}
	CCharacter *pCharacter = nullptr;
	if(ClientId >= 0 && ClientId < MAX_CLIENTS)
		pCharacter = PlanningWorld.GetCharacterById(ClientId);
	if(!pCollision || !pCharacter || ClientId < 0 || ClientId >= MAX_CLIENTS)
		return false;

	const int Width = pCollision->GetWidth();
	const int Height = pCollision->GetHeight();
	const int64_t NodeCount64 = (int64_t)Width * Height;
	if(Width <= 0 || Height <= 0 || NodeCount64 <= 0 || NodeCount64 > 500000)
		return false;
	const int NodeCount = (int)NodeCount64;
	const bool ResumeFentBotPlan = m_FentBotPlanningOnly && m_FentBotPlanningCoreValid;
	const vec2 StartPos = ResumeFentBotPlan ? m_FentBotPlanningCore.m_Pos : pCharacter->Core()->m_Pos;
	if(pCollision->GetPureMapIndex(StartPos) < 0)
		return false;
	const int StartTileIndex = pCollision->GetPureMapIndex(StartPos);
	const char *pCurrentMap = GameClient()->Map() ? GameClient()->Map()->BaseName() : "";
	LoadFentBotHints(pCurrentMap, Width, Height);
	const bool UseCustomTarget = m_AutoPassHasTarget &&
		str_comp_nocase(m_aAutoPassTargetMapName, pCurrentMap) == 0;
	// Both live and spectator searches use bounded slices. Live mode executes
	// only locally simulated safe segments and replans at the end of each one.
	const bool GuidePathMapMatches = g_Config.m_ClAutoPassGuidePath &&
		m_vAutoPassGuideWaypoints.size() >= 2 &&
		str_comp_nocase(m_aAutoPassGuideMapName, pCurrentMap) == 0;
	vec2 GuideProjection = StartPos;
	int GuideSegmentIndex = 0;
	if(GuidePathMapMatches)
	{
		const int LastSegment = (int)m_vAutoPassGuideWaypoints.size() - 2;
		m_AutoPassGuideWaypointIndex = std::clamp(m_AutoPassGuideWaypointIndex, 0, LastSegment);
		float BestDistanceSquared = std::numeric_limits<float>::max();
		const int FirstProbe = std::max(0, m_AutoPassGuideWaypointIndex - 1);
		const int LastProbe = std::min(LastSegment, m_AutoPassGuideWaypointIndex + 4);
		for(int Segment = FirstProbe; Segment <= LastProbe; ++Segment)
		{
			const vec2 A = m_vAutoPassGuideWaypoints[Segment];
			const vec2 Delta = m_vAutoPassGuideWaypoints[Segment + 1] - A;
			const float LengthSquared = dot(Delta, Delta);
			if(LengthSquared < 1.0f)
				continue;
			const float Amount = std::clamp(dot(StartPos - A, Delta) / LengthSquared, 0.0f, 1.0f);
			const vec2 Projection = A + Delta * Amount;
			const float DistanceSquared = dot(StartPos - Projection, StartPos - Projection);
			if(DistanceSquared < BestDistanceSquared)
			{
				BestDistanceSquared = DistanceSquared;
				GuideProjection = Projection;
				GuideSegmentIndex = Segment;
			}
		}
		if(BestDistanceSquared > 72.0f * 72.0f)
		{
			GuideSegmentIndex = m_AutoPassGuideWaypointIndex;
			GuideProjection = m_vAutoPassGuideWaypoints[GuideSegmentIndex];
		}
		m_AutoPassGuideWaypointIndex = std::max(m_AutoPassGuideWaypointIndex, GuideSegmentIndex);
		while(m_AutoPassGuideWaypointIndex < LastSegment &&
			distance(StartPos, m_vAutoPassGuideWaypoints[m_AutoPassGuideWaypointIndex + 1]) <= 48.0f)
			++m_AutoPassGuideWaypointIndex;
		GuideSegmentIndex = m_AutoPassGuideWaypointIndex;
		const vec2 A = m_vAutoPassGuideWaypoints[GuideSegmentIndex];
		const vec2 Delta = m_vAutoPassGuideWaypoints[GuideSegmentIndex + 1] - A;
		const float LengthSquared = dot(Delta, Delta);
		if(LengthSquared > 1.0f)
		{
			const float Amount = std::clamp(dot(GuideProjection - A, Delta) / LengthSquared, 0.0f, 1.0f);
			GuideProjection = A + Delta * Amount;
		}
	}
	else
		m_AutoPassGuideWaypointIndex = 0;

	const bool GuidePathIsFinalGoal = GuidePathMapMatches && !UseCustomTarget;
	const vec2 GuidePathGoal = GuidePathIsFinalGoal ? m_vAutoPassGuideWaypoints.back() : vec2(0.0f, 0.0f);
	vec2 GuideWaypoint(0.0f, 0.0f);
	bool GuideWaypointIsEnd = false;
	if(GuidePathMapMatches)
	{
		float LookAheadRemaining = 96.0f;
		vec2 Cursor = GuideProjection;
		int Segment = std::clamp(GuideSegmentIndex, 0, (int)m_vAutoPassGuideWaypoints.size() - 2);
		for(; Segment + 1 < (int)m_vAutoPassGuideWaypoints.size(); ++Segment)
		{
			const vec2 End = m_vAutoPassGuideWaypoints[Segment + 1];
			const float SegmentLength = distance(Cursor, End);
			if(SegmentLength >= LookAheadRemaining && SegmentLength > 0.01f)
			{
				GuideWaypoint = Cursor + (End - Cursor) * (LookAheadRemaining / SegmentLength);
				LookAheadRemaining = 0.0f;
				break;
			}
			GuideWaypoint = End;
			LookAheadRemaining -= SegmentLength;
			Cursor = End;
			if(LookAheadRemaining <= 0.0f)
				break;
		}
		GuideWaypointIsEnd = distance(GuideWaypoint, m_vAutoPassGuideWaypoints.back()) <= 48.0f;
	}
	const bool HasGuideWaypoint = GuidePathMapMatches && (!GuideWaypointIsEnd || GuidePathIsFinalGoal);
	const int PreviewSearchLevel = PreviewOnly ? std::clamp(m_AutoPassPreviewSearchLevel, 0, 3) : 0;
	// Fentbot spends a slightly larger but still bounded slice while planning;
	// execution remains limited to the original small live-search budget.
	// Keep each synchronous beam-search slice short; planning may take more
	// slices, but should not freeze the input/render thread for 6 ms at a time.
	// Run FentBot planning in short slices. Route/nav/hook caches persist between them.
	const int SearchBudgetMilliseconds = PreviewOnly ? 8 + PreviewSearchLevel * 2 : (m_FentBotPlanningOnly ? 2 : 1);
	const int64_t SearchDeadline = time_get() + time_freq() * SearchBudgetMilliseconds / 1000;
	auto SearchBudgetExpired = [&]() { return time_get() >= SearchDeadline; };

	const int Team = PlanningWorld.Teams()->Team(ClientId);
	// Never certify a route that touches freeze or death tiles. Jumping over
	// them remains possible when the simulated character body clears the tile.
	auto IsSwitchHazardActive = [&](int Number) {
		if(Number <= 0)
			return true;
		const auto &vSwitchers = PlanningWorld.Switchers();
		const bool InvalidTeam = Team < 0 || Team >= NUM_DDRACE_TEAMS;
		const bool InvalidSwitch = Number >= (int)vSwitchers.size();
		return InvalidTeam || InvalidSwitch || vSwitchers[Number].m_aStatus[Team];
	};
	// Fentbot may plan across an ordinary timed-freeze tile only when
	// the existing verified self-laser-unfreeze helper can actually fire.
	// Deep/live freeze and death remain hard hazards.
	const bool AutoUnfreezeAvailable = (g_Config.m_ClLaserUnfreezeFp || m_AutoUnfreezeBindActive) && pCharacter->GetWeaponGot(WEAPON_LASER) && (GameClient()->m_GameInfo.m_UnlimitedAmmo || pCharacter->GetWeaponAmmo(WEAPON_LASER) != 0) && pCharacter->m_FreezeTime <= 0 && !pCharacter->Core()->m_DeepFrozen && !pCharacter->Core()->m_LiveFrozen && !pCharacter->LaserHitDisabled();
	auto IsHardHazardTile = [&](int Tile) {
		return Tile == TILE_DEATH || Tile == TILE_DFREEZE || Tile == TILE_LFREEZE || (Tile == TILE_FREEZE && !AutoUnfreezeAvailable);
	};
	auto IsHardHazardIndex = [&](int Index) {
		if(Index < 0)
			return false;
		if(IsHardHazardTile(pCollision->GetTileIndex(Index)) ||
			IsHardHazardTile(pCollision->GetFrontTileIndex(Index)))
			return true;
		if(!pCollision->SwitchLayer() ||
			!IsSwitchHazardActive(pCollision->GetSwitchNumber(Index)))
			return false;
		return IsHardHazardTile(pCollision->GetSwitchType(Index));
	};

	const float Extent = CCharacterCore::PhysicalSize() * 0.5f - 0.5f;
	const float Inner = Extent * 0.70710678f;
	const vec2 aOffsets[] = {
		vec2(0.0f, 0.0f),
		vec2(-Extent, 0.0f),
		vec2(Extent, 0.0f),
		vec2(0.0f, -Extent),
		vec2(0.0f, Extent),
		vec2(-Extent, -Extent),
		vec2(Extent, -Extent),
		vec2(-Extent, Extent),
		vec2(Extent, Extent),
		vec2(-Inner, -Inner),
		vec2(Inner, -Inner),
		vec2(-Inner, Inner),
		vec2(Inner, Inner),
	};
	auto IsHardHazardAt = [&](vec2 Pos) {
		return std::ranges::any_of(aOffsets, [&](const vec2 &Offset) {
			return IsHardHazardIndex(pCollision->GetPureMapIndex(Pos + Offset));
		});
	};

	auto IsUnsafePosition = [&](vec2 Pos) {
		if(pCollision->TestBox(Pos, CCharacterCore::PhysicalSizeVec2()))
			return true;
		return IsHardHazardAt(Pos);
	};
	auto CrossesHazard = [&](vec2 From, vec2 To) {
		const float Distance = distance(From, To);
		const int Steps = std::max(1, round_to_int(std::ceil(Distance / 5.0f)));
		for(int Step = 0; Step <= Steps; ++Step)
		{
			const float Amount = (float)Step / (float)Steps;
			if(IsHardHazardAt(From + (To - From) * Amount))
				return true;
		}
		return false;
	};

	auto IsFinish = [&](vec2 Pos) {
		const int MapIndex = pCollision->GetPureMapIndex(Pos);
		return MapIndex >= 0 && (pCollision->GetTileIndex(MapIndex) == TILE_FINISH || pCollision->GetFrontTileIndex(MapIndex) == TILE_FINISH);
	};
	auto TilePosition = [](int X, int Y) {
		return vec2(X * 32.0f + 16.0f, Y * 32.0f + 16.0f);
	};

	const int CustomTargetIndex = UseCustomTarget ? pCollision->GetPureMapIndex(m_AutoPassTarget) : -1;
	if(UseCustomTarget && CustomTargetIndex < 0)
		return false;

	// Keep a map-wide reverse distance field between route replans. This
	// prevents rescanning the entire map when a local physics segment ends.
	uint64_t SwitchStateHash = 1469598103934665603ULL;
	const auto &vSwitchers = PlanningWorld.Switchers();
	if(Team >= 0 && Team < NUM_DDRACE_TEAMS)
	{
		for(const auto &Switcher : vSwitchers)
		{
			SwitchStateHash ^= Switcher.m_aStatus[Team] ? 1ULL : 0ULL;
			SwitchStateHash *= 1099511628211ULL;
		}
	}
	const int NavGoalKey = UseCustomTarget ? CustomTargetIndex : -1;
	const int NavInfinity = std::numeric_limits<int>::max() / 4;
	const bool NavCacheMismatch =
		!m_AutoPassNavInitialized || str_comp_nocase(m_aAutoPassNavMapName, pCurrentMap) != 0 ||
		m_AutoPassNavWidth != Width || m_AutoPassNavHeight != Height || m_AutoPassNavTeam != Team ||
		m_AutoPassNavGoalKey != NavGoalKey || m_AutoPassNavSwitchHash != SwitchStateHash;
	if(NavCacheMismatch)
	{
		if(m_FentBotPlanningOnly && m_FentBotPlanningCoreValid)
		{
			m_FentBotPlanningCoreValid = false;
			m_FentBotPlanningComplete = false;
			m_FentBotPlanningStallCount = 0;
			m_vFentBotPlanningCommands.clear();
			m_vFentBotPlanningWaypoints.clear();
			m_FentBotPlanningStartPosition = pCharacter->Core()->m_Pos;
		}
		m_vAutoPassFailures.clear();
		m_vFentBotPlanningCheckpoints.clear();
		m_FentBotPlanningRetryCount = 0;
		str_copy(m_aAutoPassNavMapName, pCurrentMap);
		m_AutoPassNavWidth = Width;
		m_AutoPassNavHeight = Height;
		m_AutoPassNavTeam = Team;
		m_AutoPassNavGoalKey = NavGoalKey;
		m_AutoPassNavGoalScanIndex = 0;
		m_AutoPassNavTeleportScanIndex = 0;
		m_AutoPassNavTeleportsInitialized = false;
		m_mAutoPassTeleportPredecessors.clear();
		m_mAutoPassTeleportOutputs.clear();
		m_AutoPassNavSwitchHash = SwitchStateHash;
		m_AutoPassNavInitialized = true;
		m_AutoPassNavGoalsInitialized = false;
		m_AutoPassNavSeeded = false;
		m_AutoPassNavComplete = false;
		m_AutoPassNavPending = false;
		m_vAutoPassNavNavigable.assign(NodeCount, 0);
		m_vAutoPassNavSettled.assign(NodeCount, 0);
		m_vAutoPassNavDistance.assign(NodeCount, NavInfinity);
		m_vAutoPassNavGoalTiles.clear();
		m_vAutoPassNavOpen.clear();
		m_vAutoPassGlobalWaypoints.clear();
		m_vAutoPassGlobalSmoothScratch.clear();
		m_AutoPassGlobalRouteSmoothed = false;
		m_AutoPassGlobalRouteStartTile = -1;
		m_AutoPassGlobalRouteBuilt = false;
		m_AutoPassGlobalRouteSmoothed = false;
		m_AutoPassGlobalRouteComplete = false;
		m_AutoPassGlobalRouteTracing = false;
		m_AutoPassGlobalRouteTraceTile = -1;
		m_AutoPassGlobalRouteTraceStep = 0;
		m_AutoPassGlobalRouteTracePreviousDirection = -1;
	}

	auto &vNavigable = m_vAutoPassNavNavigable;
	auto &vNavSettled = m_vAutoPassNavSettled;
	auto &vNavDistance = m_vAutoPassNavDistance;
	auto &vNavOpen = m_vAutoPassNavOpen;
	auto IsNavigableIndex = [&](int Index) {
		if(Index < 0 || Index >= NodeCount)
			return false;
		if(vNavigable[Index] == 0)
		{
			const vec2 Pos = TilePosition(Index % Width, Index / Width);
			vNavigable[Index] = IsUnsafePosition(Pos) ? 2 : 1;
		}
		return vNavigable[Index] == 1;
	};

	if(!m_AutoPassNavTeleportsInitialized)
	{
		const bool ModernTeleport = !g_Config.m_SvOldTeleportHook && !g_Config.m_SvOldTeleportWeapons;
		const int64_t TeleportScanDeadline = time_get() + time_freq() / 1000;
		int ScannedTeleporterCells = 0;
		while(m_AutoPassNavTeleportScanIndex < NodeCount && ScannedTeleporterCells < 20000 &&
			time_get() < TeleportScanDeadline)
		{
			const int SourceIndex = m_AutoPassNavTeleportScanIndex++;
			++ScannedTeleporterCells;
			int Number = 0;
			if(ModernTeleport)
				Number = pCollision->IsTeleport(SourceIndex);
			if(Number == 0)
				Number = pCollision->IsEvilTeleport(SourceIndex);
			if(Number <= 0)
				continue;
			const std::vector<vec2> &vOutputs = pCollision->TeleOuts(Number - 1);
			// Multiple outputs are chosen randomly by the server. Never guess
			// their destination; only deterministic single-exit edges are cached.
			if(vOutputs.size() != 1)
				continue;
			const int DestinationIndex = pCollision->GetPureMapIndex(vOutputs.front());
			if(DestinationIndex < 0 || DestinationIndex >= NodeCount || DestinationIndex == SourceIndex)
				continue;
			m_mAutoPassTeleportOutputs[SourceIndex].push_back(DestinationIndex);
			m_mAutoPassTeleportPredecessors[DestinationIndex].push_back(SourceIndex);
		}
		if(m_AutoPassNavTeleportScanIndex < NodeCount)
		{
			m_AutoPassNavPending = true;
			return false;
		}
		m_AutoPassNavTeleportsInitialized = true;
	}

	vec2 CustomGoal{};
	if(!m_AutoPassNavGoalsInitialized)
	{
		m_vAutoPassNavGoalTiles.clear();
		if(UseCustomTarget)
		{
			const int TargetX = CustomTargetIndex % Width;
			const int TargetY = CustomTargetIndex / Width;
			bool FoundSafeGoal = false;
			float BestTargetDistance = std::numeric_limits<float>::max();
			// A click on a hazard resolves to the closest safe cell nearby.
			for(int Radius = 0; Radius <= 5 && !FoundSafeGoal; ++Radius)
			{
				BestTargetDistance = std::numeric_limits<float>::max();
				for(int OffsetY = -Radius; OffsetY <= Radius; ++OffsetY)
				{
					for(int OffsetX = -Radius; OffsetX <= Radius; ++OffsetX)
					{
						if(std::max(std::abs(OffsetX), std::abs(OffsetY)) != Radius)
							continue;
						const int X = TargetX + OffsetX;
						const int Y = TargetY + OffsetY;
						if(X < 0 || Y < 0 || X >= Width || Y >= Height)
							continue;
						const int Index = Y * Width + X;
						if(!IsNavigableIndex(Index))
							continue;
						const vec2 Candidate = TilePosition(X, Y);
						const float CandidateDistance = distance(Candidate, m_AutoPassTarget);
						if(CandidateDistance < BestTargetDistance)
						{
							BestTargetDistance = CandidateDistance;
							m_vAutoPassNavGoalTiles.assign(1, Index);
							CustomGoal = Candidate;
						}
					}
				}
				FoundSafeGoal = !m_vAutoPassNavGoalTiles.empty();
			}
			if(!FoundSafeGoal)
			{
				m_AutoPassNavGoalsInitialized = true;
				return false;
			}
		}
		else
		{
			// Scan the full map in short slices. A 500k-cell map must not stall
			// the render/input thread just to find its finish tiles.
			const int64_t GoalScanDeadline = time_get() + time_freq() * 2 / 1000;
			int ScannedCells = 0;
			while(m_AutoPassNavGoalScanIndex < NodeCount && ScannedCells < 50000 &&
				time_get() < GoalScanDeadline)
			{
				const int Index = m_AutoPassNavGoalScanIndex++;
				++ScannedCells;
				if(pCollision->GetTileIndex(Index) == TILE_FINISH ||
					pCollision->GetFrontTileIndex(Index) == TILE_FINISH)
					m_vAutoPassNavGoalTiles.push_back(Index);
			}
			if(m_AutoPassNavGoalScanIndex < NodeCount)
			{
				m_AutoPassNavPending = true;
				return false;
			}
		}
		m_AutoPassNavPending = false;
		m_AutoPassNavGoalsInitialized = true;
	}
	if(m_vAutoPassNavGoalTiles.empty())
		return false;

	std::vector<vec2> vFinishes;
	vFinishes.reserve(m_vAutoPassNavGoalTiles.size());
	for(const int GoalIndex : m_vAutoPassNavGoalTiles)
	{
		vFinishes.push_back(TilePosition(GoalIndex % Width, GoalIndex / Width));
		if(UseCustomTarget)
			CustomGoal = vFinishes.back();
	}
	if(!IsUnsafePosition(StartPos))
		vNavigable[StartTileIndex] = 1;

	auto IsTimedFreezeIndex = [&](int Index) {
		if(Index < 0)
			return false;
		if(pCollision->GetTileIndex(Index) == TILE_FREEZE ||
			pCollision->GetFrontTileIndex(Index) == TILE_FREEZE)
			return true;
		if(pCollision->SwitchLayer() && pCollision->GetSwitchType(Index) == TILE_FREEZE)
			return IsSwitchHazardActive(pCollision->GetSwitchNumber(Index));
		return false;
	};
	const int aDx[] = {-1, 0, 1, -1, 1, -1, 0, 1};
	const int aDy[] = {-1, -1, -1, 0, 0, 1, 1, 1};
	auto NavCompare = [](const SAutoPassNavEntry &A, const SAutoPassNavEntry &B) {
		return A.m_Distance > B.m_Distance;
	};
	auto PushNav = [&](int Distance, int Index) {
		vNavOpen.push_back({Distance, Index});
		std::push_heap(vNavOpen.begin(), vNavOpen.end(), NavCompare);
	};
	if(!m_AutoPassNavSeeded)
	{
		for(const int GoalIndex : m_vAutoPassNavGoalTiles)
		{
			if(IsNavigableIndex(GoalIndex))
			{
				vNavDistance[GoalIndex] = 0;
				PushNav(0, GoalIndex);
			}
		}
		m_AutoPassNavSeeded = true;
	}
	// Expand the cached map field in a small slice; the queue and settled
	// distances survive this function and every subsequent route replan.
	int NavExpansions = 0;
	constexpr int MaxNavExpansions = 2500;
	const int64_t NavSliceDeadline = time_get() + time_freq() / 1000;
	while(!vNavOpen.empty() && NavExpansions < MaxNavExpansions && time_get() < NavSliceDeadline)
	{
		std::pop_heap(vNavOpen.begin(), vNavOpen.end(), NavCompare);
		const SAutoPassNavEntry Entry = vNavOpen.back();
		vNavOpen.pop_back();
		const int Index = Entry.m_Index;
		if(Entry.m_Distance != vNavDistance[Index] || vNavSettled[Index])
			continue;
		vNavSettled[Index] = 1;
		++NavExpansions;
		const int X = Index % Width;
		const int Y = Index / Width;
		for(int Direction = 0; Direction < 8; ++Direction)
		{
			const int NextX = X + aDx[Direction];
			const int NextY = Y + aDy[Direction];
			if(NextX < 0 || NextY < 0 || NextX >= Width || NextY >= Height)
				continue;
			const int NextIndex = NextY * Width + NextX;
			if(!IsNavigableIndex(NextIndex))
				continue;
			if(aDx[Direction] != 0 && aDy[Direction] != 0)
			{
				const int SideX = Y * Width + NextX;
				const int SideY = NextY * Width + X;
				if(!IsNavigableIndex(SideX) || !IsNavigableIndex(SideY))
					continue;
			}
			const int StepCost = aDx[Direction] != 0 && aDy[Direction] != 0 ? 14 : 10;
			const int FreezePenalty = IsTimedFreezeIndex(NextIndex) ? 30 : 0;
			const int NextDistance = Entry.m_Distance + StepCost + FreezePenalty;
			if(NextDistance < vNavDistance[NextIndex])
			{
				vNavDistance[NextIndex] = NextDistance;
				PushNav(NextDistance, NextIndex);
			}
		}
		auto TeleportIt = m_mAutoPassTeleportPredecessors.find(Index);
		if(TeleportIt != m_mAutoPassTeleportPredecessors.end())
		{
			for(const int PreviousIndex : TeleportIt->second)
			{
				if(!IsNavigableIndex(PreviousIndex))
					continue;
				constexpr int TeleportCost = 18;
				const int NextDistance = Entry.m_Distance + TeleportCost;
				if(NextDistance < vNavDistance[PreviousIndex])
				{
					vNavDistance[PreviousIndex] = NextDistance;
					PushNav(NextDistance, PreviousIndex);
				}
			}
		}
	}
	m_AutoPassNavComplete = vNavOpen.empty();
	m_AutoPassNavPending = !m_AutoPassNavComplete;

	// Build a complete tile-level path from the current tee to a finish using
	// the reverse distance field. This remains available even when the finish
	// is outside the camera and is drawn separately from the verified physics segment.
	// Keep tracing from the original route start while the tee advances through
	// local segments. Only a map/target/switch-state cache reset starts it over.
	if(m_AutoPassGlobalRouteStartTile < 0)
	{
		m_AutoPassGlobalRouteStartTile = StartTileIndex;
		m_AutoPassGlobalRouteBuilt = false;
		m_AutoPassGlobalRouteSmoothed = false;
		m_AutoPassGlobalRouteComplete = false;
		m_AutoPassGlobalRouteTracing = false;
		m_AutoPassGlobalRouteTraceTile = -1;
		m_AutoPassGlobalRouteTraceStep = 0;
		m_AutoPassGlobalRouteTracePreviousDirection = -1;
		m_vAutoPassGlobalWaypoints.clear();
	}
	if(!m_AutoPassGlobalRouteBuilt && !m_AutoPassGlobalRouteTracing &&
		(vNavSettled[StartTileIndex] || m_AutoPassNavComplete))
	{
		m_vAutoPassGlobalWaypoints.clear();
		m_AutoPassGlobalRouteSmoothed = false;
		m_AutoPassGlobalRouteComplete = false;
		if(vNavSettled[StartTileIndex] && vNavDistance[StartTileIndex] != NavInfinity)
		{
			m_AutoPassGlobalRouteTracing = true;
			m_AutoPassGlobalRouteTraceTile = StartTileIndex;
			m_AutoPassGlobalRouteTraceStep = 0;
			m_AutoPassGlobalRouteTracePreviousDirection = -1;
			m_vAutoPassGlobalWaypoints.push_back(StartPos);
		}
		else
		{
			m_AutoPassGlobalRouteBuilt = true;
		}
	}
	// Follow the reverse distance field in a bounded slice. A long route may
	// cross hundreds of thousands of tiles; never reconstruct it in one frame.
	if(m_AutoPassGlobalRouteTracing)
	{
		constexpr int MaxGlobalTraceStepsPerSlice = 192;
		for(int SliceStep = 0; SliceStep < MaxGlobalTraceStepsPerSlice; ++SliceStep)
		{
			const int CurrentIndex = m_AutoPassGlobalRouteTraceTile;
			if(CurrentIndex < 0 || CurrentIndex >= NodeCount || vNavDistance[CurrentIndex] == NavInfinity)
			{
				m_AutoPassGlobalRouteTracing = false;
				m_AutoPassGlobalRouteBuilt = true;
				break;
			}
			if(vNavDistance[CurrentIndex] == 0)
			{
				const vec2 FinishPosition = TilePosition(CurrentIndex % Width, CurrentIndex / Width);
				if(distance(m_vAutoPassGlobalWaypoints.back(), FinishPosition) > 2.0f)
					m_vAutoPassGlobalWaypoints.push_back(FinishPosition);
				m_AutoPassGlobalRouteComplete = true;
				m_AutoPassGlobalRouteTracing = false;
				m_AutoPassGlobalRouteBuilt = true;
				break;
			}
			const int X = CurrentIndex % Width;
			const int Y = CurrentIndex / Width;
			int NextIndex = -1;
			int NextDirection = -1;
			int BestDistance = vNavDistance[CurrentIndex];
			for(int Direction = 0; Direction < 8; ++Direction)
			{
				const int NextX = X + aDx[Direction];
				const int NextY = Y + aDy[Direction];
				if(NextX < 0 || NextY < 0 || NextX >= Width || NextY >= Height)
					continue;
				const int CandidateIndex = NextY * Width + NextX;
				if(!vNavSettled[CandidateIndex] || vNavDistance[CandidateIndex] >= BestDistance)
					continue;
				BestDistance = vNavDistance[CandidateIndex];
				NextIndex = CandidateIndex;
				NextDirection = Direction;
			}
			auto TeleportOutIt = m_mAutoPassTeleportOutputs.find(CurrentIndex);
			if(TeleportOutIt != m_mAutoPassTeleportOutputs.end())
			{
				for(const int DestinationIndex : TeleportOutIt->second)
				{
					if(vNavSettled[DestinationIndex] && vNavDistance[DestinationIndex] < BestDistance)
					{
						BestDistance = vNavDistance[DestinationIndex];
						NextIndex = DestinationIndex;
						NextDirection = 8;
					}
				}
			}
			if(NextIndex < 0)
			{
				const vec2 Frontier = TilePosition(X, Y);
				if(distance(m_vAutoPassGlobalWaypoints.back(), Frontier) > 4.0f)
					m_vAutoPassGlobalWaypoints.push_back(Frontier);
				m_AutoPassGlobalRouteTracing = false;
				m_AutoPassGlobalRouteBuilt = true;
				break;
			}
			if(NextDirection != m_AutoPassGlobalRouteTracePreviousDirection ||
				m_AutoPassGlobalRouteTraceStep % 4 == 3)
			{
				const vec2 Corner = TilePosition(X, Y);
				if(distance(m_vAutoPassGlobalWaypoints.back(), Corner) > 4.0f)
					m_vAutoPassGlobalWaypoints.push_back(Corner);
			}
			m_AutoPassGlobalRouteTracePreviousDirection = NextDirection;
			m_AutoPassGlobalRouteTraceTile = NextIndex;
			++m_AutoPassGlobalRouteTraceStep;
		}
	}
	m_AutoPassNavPending = !m_AutoPassNavComplete || m_AutoPassGlobalRouteTracing;

	auto EuclideanHeuristic = [&](vec2 Pos) {
		float Best = 1000000.0f;
		for(const vec2 &Finish : vFinishes)
			Best = std::min(Best, distance(Pos, Finish) / 32.0f);
		return Best;
	};
	auto Heuristic = [&](vec2 Pos) {
		if(HasGuideWaypoint)
		{
			if(GuideWaypointIsEnd)
				return distance(Pos, GuideWaypoint) / 48.0f;
			return distance(Pos, GuideWaypoint) / 48.0f + EuclideanHeuristic(GuideWaypoint) * 0.20f;
		}
		if(GuidePathIsFinalGoal)
			return distance(Pos, GuidePathGoal) / 48.0f;
		const int CenterX = (int)std::floor(Pos.x / 32.0f);
		const int CenterY = (int)std::floor(Pos.y / 32.0f);
		float Best = 1000000.0f;
		for(int OffsetY = -2; OffsetY <= 2; ++OffsetY)
		{
			for(int OffsetX = -2; OffsetX <= 2; ++OffsetX)
			{
				const int X = CenterX + OffsetX;
				const int Y = CenterY + OffsetY;
				if(X < 0 || Y < 0 || X >= Width || Y >= Height)
					continue;
				const int Index = Y * Width + X;
				if(vNavDistance[Index] == NavInfinity)
					continue;
				const float Score = vNavDistance[Index] / 10.0f +
						    distance(Pos, TilePosition(X, Y)) / 32.0f;
				Best = std::min(Best, Score);
			}
		}
		// Some maps require a jump or a hook over a gap that has no direct
		// walkable grid connection. Keep those routes searchable as a fallback.
		return Best < 999999.0f ? Best : EuclideanHeuristic(Pos) + 6.0f;
	};
	auto ClosestFinish = [&](vec2 Pos) {
		vec2 Best = vFinishes.front();
		float BestDistance = distance(Pos, Best);
		for(const vec2 &Finish : vFinishes)
		{
			const float CurrentDistance = distance(Pos, Finish);
			if(CurrentDistance < BestDistance)
			{
				BestDistance = CurrentDistance;
				Best = Finish;
			}
		}
		return Best;
	};
	auto NavigationAimPoint = [&](vec2 Pos) {
		if(HasGuideWaypoint)
			return GuideWaypoint;
		if(GuidePathIsFinalGoal)
			return GuidePathGoal;
		const int CenterX = (int)std::floor(Pos.x / 32.0f);
		const int CenterY = (int)std::floor(Pos.y / 32.0f);
		int CurrentIndex = -1;
		float BestScore = 1000000.0f;
		for(int OffsetY = -2; OffsetY <= 2; ++OffsetY)
		{
			for(int OffsetX = -2; OffsetX <= 2; ++OffsetX)
			{
				const int X = CenterX + OffsetX;
				const int Y = CenterY + OffsetY;
				if(X < 0 || Y < 0 || X >= Width || Y >= Height)
					continue;
				const int Index = Y * Width + X;
				if(vNavDistance[Index] == NavInfinity)
					continue;
				const float Score = vNavDistance[Index] / 10.0f +
						    distance(Pos, TilePosition(X, Y)) / 32.0f;
				if(Score < BestScore)
				{
					BestScore = Score;
					CurrentIndex = Index;
				}
			}
		}
		if(CurrentIndex < 0)
			return ClosestFinish(Pos);

		// Follow several descending cells so the hook aim bends around walls
		// rather than pointing straight through the nearest obstacle.
		for(int Step = 0; Step < 12; ++Step)
		{
			const int X = CurrentIndex % Width;
			const int Y = CurrentIndex / Width;
			int NextIndex = CurrentIndex;
			int BestDistance = vNavDistance[CurrentIndex];
			for(int Direction = 0; Direction < 8; ++Direction)
			{
				const int NextX = X + aDx[Direction];
				const int NextY = Y + aDy[Direction];
				if(NextX < 0 || NextY < 0 || NextX >= Width || NextY >= Height)
					continue;
				const int CandidateIndex = NextY * Width + NextX;
				if(vNavDistance[CandidateIndex] < BestDistance)
				{
					BestDistance = vNavDistance[CandidateIndex];
					NextIndex = CandidateIndex;
				}
			}
			auto TeleportOutIt = m_mAutoPassTeleportOutputs.find(CurrentIndex);
			if(TeleportOutIt != m_mAutoPassTeleportOutputs.end())
			{
				for(const int DestinationIndex : TeleportOutIt->second)
				{
					if(vNavDistance[DestinationIndex] < BestDistance)
					{
						BestDistance = vNavDistance[DestinationIndex];
						NextIndex = DestinationIndex;
					}
				}
			}
			if(NextIndex == CurrentIndex)
				break;
			CurrentIndex = NextIndex;
		}
		return TilePosition(CurrentIndex % Width, CurrentIndex / Width);
	};
	if(!vNavSettled[StartTileIndex] && !m_AutoPassNavComplete)
	{
		m_AutoPassNavPending = true;
		return false;
	}
	if(m_AutoPassNavOnly)
		return true;
	// Finish the whole-map route sketch before running local physics search or moving the tee.
	if(!PreviewOnly && m_AutoPassNavPending)
		return false;
	const vec2 NavigationWaypoint = NavigationAimPoint(StartPos);
	const bool GuideWaypointIsFinalGoal = HasGuideWaypoint &&
		((GuidePathIsFinalGoal && distance(GuideWaypoint, GuidePathGoal) <= 48.0f) ||
			(UseCustomTarget && distance(GuideWaypoint, CustomGoal) <= 48.0f) ||
			IsFinish(GuideWaypoint));
	const bool HasIntermediateNavigationGoal =
		(HasGuideWaypoint && !GuideWaypointIsFinalGoal) ||
		(!HasGuideWaypoint && vNavSettled[StartTileIndex] && distance(NavigationWaypoint, StartPos) > 24.0f &&
			(GuidePathIsFinalGoal ? distance(NavigationWaypoint, GuidePathGoal) > 24.0f :
				(UseCustomTarget ? distance(NavigationWaypoint, CustomGoal) > 24.0f : !IsFinish(NavigationWaypoint))));
	auto IsGoal = [&](vec2 Pos) {
		if(HasIntermediateNavigationGoal && distance(Pos, NavigationWaypoint) <= (HasGuideWaypoint ? 48.0f : 24.0f))
			return true;
		if(GuidePathIsFinalGoal)
			return distance(Pos, GuidePathGoal) <= 40.0f;
		return UseCustomTarget ? distance(Pos, CustomGoal) <= 24.0f : IsFinish(Pos);
	};

	// All candidate simulations operate on detached core copies. No explored
	// branch can mutate the live predicted character or advance its PRNG.
	CWorldCore SearchWorldCore = PlanningWorld.m_Core;
	CTeamsCore SearchTeams = *PlanningWorld.Teams();
	std::array<CCharacterCore, MAX_CLIENTS> aSearchCores;
	for(int Id = 0; Id < MAX_CLIENTS; ++Id)
	{
		CCharacterCore *pSourceCore = SearchWorldCore.m_apCharacters[Id];
		if(!pSourceCore)
			continue;
		aSearchCores[Id] = *pSourceCore;
		aSearchCores[Id].SetCoreWorld(&SearchWorldCore, pCollision, &SearchTeams);
		SearchWorldCore.m_apCharacters[Id] = &aSearchCores[Id];
	}
	SearchWorldCore.m_pPrng = nullptr;

	struct SAction
	{
		int m_Direction;
		int m_Jump;
		int m_Hook;
		int m_TargetX;
		int m_TargetY;
		int m_Duration;
	};
	auto AimSector = [](int TargetX, int TargetY) {
		const float Angle = std::atan2((float)TargetY, (float)TargetX);
		return std::clamp((int)std::floor((Angle + pi) * 36.0f / (2.0f * pi)), 0, 35);
	};
	auto LearnedFailurePenalty = [&](vec2 Pos, const SAction &Action) {
		const int TileIndex = pCollision->GetPureMapIndex(Pos);
		if(TileIndex < 0)
			return 0.0f;
		const int Sector = AimSector(Action.m_TargetX, Action.m_TargetY);
		float Penalty = 0.0f;
		for(const SAutoPassFailure &Failure : m_vAutoPassFailures)
		{
			if(Failure.m_TileIndex != TileIndex ||
				Failure.m_Direction != Action.m_Direction ||
				Failure.m_Jump != Action.m_Jump ||
				Failure.m_Hook != Action.m_Hook ||
				Failure.m_AimSector != Sector)
				continue;
			Penalty = std::max(Penalty, 8.0f + std::min(Failure.m_FailureCount, 4) * 5.0f);
		}
		return Penalty;
	};

	// Hook-target sampling adapted from Kinetix-Client's Pathfinder
	// (https://github.com/lothiann/Kinetix-Client). Use real collision hits
	// rather than fixed compass guesses, then revalidate each target.
	struct SHookTarget
	{
		bool m_Valid = false;
		vec2 m_SurfacePos{};
		vec2 m_AimPos{};
		int m_TileX = 0;
		int m_TileY = 0;
		float m_Distance = 0.0f;
	};
	struct SHookTargetCache
	{
		std::array<SHookTarget, 36> m_aSegments{};
		vec2 m_Origin{};
		float m_HookLength = 380.0f;
		bool m_Built = false;
	};
	static std::unordered_map<uint64_t, SHookTargetCache> HookTargetCache;
	static const CCollision *s_pHookCacheCollision = nullptr;
	static std::string s_HookCacheMapName;
	static uint64_t s_HookCacheSwitchHash = 0;
	if(s_pHookCacheCollision != pCollision || s_HookCacheMapName != pCurrentMap ||
		s_HookCacheSwitchHash != SwitchStateHash)
	{
		HookTargetCache.clear();
		s_pHookCacheCollision = pCollision;
		s_HookCacheMapName = pCurrentMap;
		s_HookCacheSwitchHash = SwitchStateHash;
	}
	auto IsHookableHit = [](int Hit) {
		return Hit == TILE_SOLID || Hit == TILE_TELEINHOOK || (Hit > 0 && Hit != TILE_NOHOOK && Hit != TILE_DEATH);
	};
	auto CastHookRay = [&](vec2 Origin, float Angle, float HookLength, SHookTarget &Out) {
		const vec2 Direction(std::cos(Angle), std::sin(Angle));
		vec2 HitPos;
		const int Hit = pCollision->IntersectLineTeleHook(Origin, Origin + Direction * HookLength, &HitPos, nullptr);
		if(!IsHookableHit(Hit) || distance(Origin, HitPos) < 24.0f)
			return false;
		Out.m_Valid = true;
		Out.m_SurfacePos = HitPos;
		Out.m_AimPos = HitPos + Direction * 0.75f;
		Out.m_TileX = (int)std::floor(Out.m_AimPos.x / 32.0f);
		Out.m_TileY = (int)std::floor(Out.m_AimPos.y / 32.0f);
		Out.m_Distance = distance(Origin, HitPos);
		return true;
	};
	auto RescanHookSegment = [&](vec2 Origin, float HookLength, int Segment, SHookTarget &Out) {
		Out = SHookTarget{};
		static constexpr float aFractions[] = {1.0f / 6.0f, 0.5f, 5.0f / 6.0f};
		const float SegmentArc = 2.0f * pi / 36.0f;
		for(float Fraction : aFractions)
		{
			const float Angle = -pi + ((float)Segment + Fraction) * SegmentArc;
			SHookTarget Ray;
			if(CastHookRay(Origin, Angle, HookLength, Ray) && (!Out.m_Valid || Ray.m_Distance < Out.m_Distance))
				Out = Ray;
		}
	};
	auto BuildHookTargets = [&](vec2 Origin, float HookLength, SHookTargetCache &Cache) {
		Cache = SHookTargetCache{};
		Cache.m_Built = true;
		Cache.m_Origin = Origin;
		Cache.m_HookLength = HookLength;
		// 90 rays at 4-degree spacing fill 36 ten-degree sectors.
		for(int RayIndex = 0; RayIndex < 90; ++RayIndex)
		{
			if((RayIndex & 7) == 0 && SearchBudgetExpired())
				break;
			const float Angle = -pi + ((float)RayIndex + 0.5f) * (2.0f * pi / 90.0f);
			SHookTarget Ray;
			if(!CastHookRay(Origin, Angle, HookLength, Ray))
				continue;
			int Segment = (int)std::floor((Angle + pi) / (2.0f * pi) * 36.0f);
			Segment = (Segment % 36 + 36) % 36;
			SHookTarget &Slot = Cache.m_aSegments[Segment];
			if(!Slot.m_Valid || Ray.m_Distance < Slot.m_Distance)
				Slot = Ray;
		}
	};
	auto HookTargetAlive = [&](vec2 Origin, float HookLength, SHookTarget &Target) {
		if(!Target.m_Valid)
			return false;
		const vec2 Aim = Target.m_AimPos - Origin;
		const float AimLength = length(Aim);
		if(AimLength < 1.0f || AimLength > HookLength + 1.0f)
			return false;
		vec2 HitPos;
		const int Hit = pCollision->IntersectLineTeleHook(Origin, Target.m_AimPos, &HitPos, nullptr);
		if(!IsHookableHit(Hit) || distance(Origin, HitPos) < 24.0f)
			return false;
		const vec2 Direction = Aim / AimLength;
		const vec2 NewAim = HitPos + Direction * 0.75f;
		if((int)std::floor(NewAim.x / 32.0f) != Target.m_TileX ||
			(int)std::floor(NewAim.y / 32.0f) != Target.m_TileY)
			return false;
		Target.m_SurfacePos = HitPos;
		Target.m_AimPos = NewAim;
		Target.m_Distance = distance(Origin, HitPos);
		return true;
	};
	auto GetHookTargets = [&](vec2 Origin, float HookLength) -> SHookTargetCache & {
		const int CellX = (int)std::floor(Origin.x / 64.0f);
		const int CellY = (int)std::floor(Origin.y / 64.0f);
		const uint64_t Key = ((uint64_t)(uint32_t)CellX << 32) | (uint32_t)CellY;
		auto It = HookTargetCache.find(Key);
		if(It == HookTargetCache.end())
		{
			if(HookTargetCache.size() >= 2048)
				HookTargetCache.clear();
			It = HookTargetCache.emplace(Key, SHookTargetCache{}).first;
			BuildHookTargets(Origin, HookLength, It->second);
			return It->second;
		}
		SHookTargetCache &Cache = It->second;
		if(!Cache.m_Built || std::abs(Cache.m_HookLength - HookLength) > 1.0f)
		{
			BuildHookTargets(Origin, HookLength, Cache);
			return Cache;
		}
		const bool RescanEmpty = distance(Cache.m_Origin, Origin) > 8.0f;
		for(int Segment = 0; Segment < 36; ++Segment)
		{
			if((Segment & 3) == 0 && SearchBudgetExpired())
				break;
			SHookTarget &Target = Cache.m_aSegments[Segment];
			if(Target.m_Valid)
			{
				if(!HookTargetAlive(Origin, HookLength, Target))
					RescanHookSegment(Origin, HookLength, Segment, Target);
			}
			else if(RescanEmpty)
				RescanHookSegment(Origin, HookLength, Segment, Target);
		}
		Cache.m_Origin = Origin;
		return Cache;
	};

	struct SSearchNode
	{
		CCharacterCore m_Core;
		int m_TeleCheckpoint = 0;
		int m_MoveRestrictions = 0;
		int m_TuneZone = 0;
		int m_Parent = -1;
		SAutoPassCommand m_Command;
		float m_Cost = 0.0f;
		float m_Heuristic = 0.0f;
	};
	// Keep route planning bounded so large maps do not stall the client.
	// A deeper search can still return a useful partial path to re-plan from.
	const int RetryLevel = m_FentBotPlanningOnly ? std::clamp(m_FentBotPlanningRetryCount, 0, 12) : 0;
	// FentBot planning runs in bounded 2 ms slices. A wider beam and longer
	// horizon deepen the search without making any single render/input update
	// consume the full search budget.
	const int BeamWidth = PreviewOnly ? 40 + PreviewSearchLevel * 8 : (m_FentBotPlanningOnly ? 56 + RetryLevel * 3 : 52);
	const int MaxDepth = PreviewOnly ? 144 + PreviewSearchLevel * 24 : (m_FentBotPlanningOnly ? 240 + RetryLevel * 12 : 180);
	const int MaxSimulatedTicks = PreviewOnly ? 48000 + PreviewSearchLevel * 12000 : (m_FentBotPlanningOnly ? 64000 + RetryLevel * 4000 : 48000);
	int SimulatedTicks = 0;
	bool SearchBudgetExhausted = SearchBudgetExpired();
	auto StateKey = [](const CCharacterCore &Core, int TeleCheckpoint, int MoveRestrictions, int TuneZone) {
		uint64_t Hash = 1469598103934665603ULL;
		auto Mix = [&](int Value) {
			Hash ^= (uint32_t)Value;
			Hash *= 1099511628211ULL;
		};
		Mix(round_to_int(Core.m_Pos.x / 4.0f));
		Mix(round_to_int(Core.m_Pos.y / 4.0f));
		Mix(round_to_int(Core.m_Vel.x / 0.5f));
		Mix(round_to_int(Core.m_Vel.y / 0.5f));
		Mix(Core.m_HookState);
		Mix(Core.HookedPlayer());
		Mix(round_to_int(Core.m_HookPos.x / 8.0f));
		Mix(round_to_int(Core.m_HookPos.y / 8.0f));
		Mix(round_to_int(Core.m_HookDir.x * 16.0f));
		Mix(round_to_int(Core.m_HookDir.y * 16.0f));
		Mix(Core.m_Jumped);
		Mix(TeleCheckpoint);
		Mix(MoveRestrictions);
		Mix(TuneZone);
		return Hash;
	};

	CCharacterCore StartCore = ResumeFentBotPlan ? m_FentBotPlanningCore : *pCharacter->Core();
	StartCore.SetCoreWorld(&SearchWorldCore, pCollision, &SearchTeams);
	aSearchCores[ClientId] = StartCore;
	SearchWorldCore.m_apCharacters[ClientId] = &aSearchCores[ClientId];
	const int StartTeleCheckpoint = ResumeFentBotPlan ? m_FentBotPlanningTeleCheckpoint : pCharacter->m_TeleCheckpoint;
	const int StartMoveRestrictions = ResumeFentBotPlan ? m_FentBotPlanningMoveRestrictions : pCharacter->GetMoveRestrictions();
	const int StartTuneZone = ResumeFentBotPlan ? m_FentBotPlanningTuneZone : pCharacter->GetPureTuneZone();
	if(m_FentBotPlanningOnly && !m_FentBotPlanningCoreValid)
	{
		// The root checkpoint always carries the initial waypoint. Otherwise a
		// rollback to the very first segment could leave the route with no points.
		m_FentBotPlanningStartPosition = StartPos;
		m_vFentBotPlanningWaypoints.clear();
		m_vFentBotPlanningWaypoints.push_back(StartPos);
	}
	if(m_FentBotPlanningOnly)
	{
		const bool SameCheckpoint = !m_vFentBotPlanningCheckpoints.empty() && m_vFentBotPlanningCheckpoints.back().m_CommandCount == m_vFentBotPlanningCommands.size() && m_vFentBotPlanningCheckpoints.back().m_WaypointCount == m_vFentBotPlanningWaypoints.size() && distance(m_vFentBotPlanningCheckpoints.back().m_Core.m_Pos, StartCore.m_Pos) <= 1.0f && distance(m_vFentBotPlanningCheckpoints.back().m_Core.m_Vel, StartCore.m_Vel) <= 0.5f && m_vFentBotPlanningCheckpoints.back().m_TeleCheckpoint == StartTeleCheckpoint && m_vFentBotPlanningCheckpoints.back().m_MoveRestrictions == StartMoveRestrictions && m_vFentBotPlanningCheckpoints.back().m_TuneZone == StartTuneZone;
		if(!SameCheckpoint)
		{
			SFentBotPlanningCheckpoint Checkpoint;
			Checkpoint.m_Core = StartCore;
			Checkpoint.m_CommandCount = m_vFentBotPlanningCommands.size();
			Checkpoint.m_WaypointCount = m_vFentBotPlanningWaypoints.size();
			Checkpoint.m_TeleCheckpoint = StartTeleCheckpoint;
			Checkpoint.m_MoveRestrictions = StartMoveRestrictions;
			Checkpoint.m_TuneZone = StartTuneZone;
			m_vFentBotPlanningCheckpoints.push_back(Checkpoint);
			if(m_vFentBotPlanningCheckpoints.size() > 32)
				m_vFentBotPlanningCheckpoints.erase(m_vFentBotPlanningCheckpoints.begin());
		}
	}

	std::vector<SSearchNode> vNodes;
	vNodes.reserve((size_t)BeamWidth * (MaxDepth + 1));
	SSearchNode Root;
	Root.m_Core = StartCore;
	Root.m_TeleCheckpoint = StartTeleCheckpoint;
	Root.m_MoveRestrictions = StartMoveRestrictions;
	Root.m_TuneZone = StartTuneZone;
	Root.m_Heuristic = Heuristic(StartPos);
	vNodes.push_back(Root);
	std::vector<int> vBeam = {0};
	int GoalIndex = -1;
	bool HasGoal = false;
	SSearchNode BestGoalNode{};
	float BestGoalCost = std::numeric_limits<float>::max();
	int BestPartialNodeIndex = 0;
	float BestPartialScore = Root.m_Cost + Root.m_Heuristic * 5.0f;

	for(int Depth = 0; Depth < MaxDepth && !vBeam.empty() && !SearchBudgetExhausted && !SearchBudgetExpired(); ++Depth)
	{
		std::vector<SSearchNode> vCandidates;
		vCandidates.reserve((size_t)vBeam.size() * 128);

		for(int ParentIndex : vBeam)
		{
			if(SearchBudgetExpired())
			{
				SearchBudgetExhausted = true;
				break;
			}
			const SSearchNode &Parent = vNodes[ParentIndex];
			const vec2 ParentPos = Parent.m_Core.m_Pos;
			const vec2 AimPoint = NavigationAimPoint(ParentPos);
			const vec2 AimToFinish = AimPoint - ParentPos;
			const vec2 NormalizedFinishAim = length(AimToFinish) > 0.001f ? normalize(AimToFinish) : vec2(1.0f, 0.0f);

			SAction aActions[224];
			int NumActions = 0;
			auto AddAction = [&](int Direction, int Jump, int Hook, vec2 Aim, int Duration) {
				if(NumActions >= (int)std::size(aActions))
					return;
				if(length(Aim) < 0.001f)
					Aim = vec2(1.0f, 0.0f);
				const int TargetX = round_to_int(Aim.x * 1000.0f);
				const int TargetY = round_to_int(Aim.y * 1000.0f);
				aActions[NumActions++] = {
					Direction, Jump, Hook,
					TargetX == 0 && TargetY == 0 ? 1 : TargetX,
					TargetX == 0 && TargetY == 0 ? 0 : TargetY,
					Duration};
			};

			const int WalkDirection = AimToFinish.x > 4.0f ? 1 : (AimToFinish.x < -4.0f ? -1 : 0);
			for(int Direction : {-1, 0, 1})
			{
				AddAction(Direction, 0, 0, NormalizedFinishAim, 1);
				AddAction(Direction, 0, 0, NormalizedFinishAim, 8);
				AddAction(Direction, 0, 0, NormalizedFinishAim, 16);
				AddAction(Direction, 1, 0, NormalizedFinishAim, 1);
				AddAction(Direction, 1, 0, NormalizedFinishAim, 8);
			}
			AddAction(WalkDirection, 0, 1, NormalizedFinishAim, 8);
			AddAction(WalkDirection, 0, 1, NormalizedFinishAim, 12);
			AddAction(WalkDirection, 0, 1, NormalizedFinishAim, 20);
			AddAction(WalkDirection, 1, 1, NormalizedFinishAim, 4);

			const int HookState = Parent.m_Core.m_HookState;
			if(HookState == HOOK_FLYING || HookState == HOOK_GRABBED)
			{
				// Keep steering a hook that is already flying or attached.
				const vec2 HookAim = Parent.m_Core.m_HookPos - ParentPos;
				for(int Direction : {-1, 0, 1})
				{
					AddAction(Direction, 0, 1, HookAim, 8);
					AddAction(Direction, 1, 1, HookAim, 4);
				}
			}
			else
			{
				float HookLength = Parent.m_Core.m_Tuning.m_HookLength;
				if(HookLength < 1.0f || HookLength > 10000.0f)
					HookLength = 380.0f;
				SHookTargetCache &Targets = GetHookTargets(ParentPos, HookLength);
				for(const SHookTarget &Target : Targets.m_aSegments)
				{
					if(!Target.m_Valid)
						continue;
					const vec2 Aim = Target.m_AimPos - ParentPos;
					const float AimLength = length(Aim);
					if(AimLength < 24.0f || AimLength > HookLength)
						continue;
					const int HookJump = Aim.y < -0.65f * AimLength ? 1 : 0;
					for(int Direction : {-1, 0, 1})
						AddAction(Direction, HookJump, 1, Aim, 10);

					// Short sideways + upward-hook candidates produce smoother
					// arcs; their score comes from the actual simulated tee physics.
					if(Aim.y < -0.25f * AimLength)
					{
						const int TravelDirection = WalkDirection != 0 ? WalkDirection :
							(Parent.m_Core.m_Vel.x >= 0.0f ? 1 : -1);
						if(Aim.x * TravelDirection > -0.20f * AimLength)
						{
							AddAction(TravelDirection, 0, 1, Aim, 4);
							AddAction(TravelDirection, 0, 1, Aim, 7);
						}
					}
				}
			}
			for(int ActionIndex = 0; ActionIndex < NumActions && !SearchBudgetExhausted && !SearchBudgetExpired(); ++ActionIndex)
			{
				const SAction &Action = aActions[ActionIndex];
				CCharacterCore SimCore = Parent.m_Core;
				SimCore.SetCoreWorld(&SearchWorldCore, pCollision, &SearchTeams);
				SearchWorldCore.m_apCharacters[ClientId] = &SimCore;

				bool Valid = true;
				bool ReachedGoal = false;
				int ExecutedTicks = 0;
				std::vector<vec2> vActionPositions;
				vActionPositions.reserve(Action.m_Duration);
				int SimTeleCheckpoint = Parent.m_TeleCheckpoint;
				int SimMoveRestrictions = Parent.m_MoveRestrictions;
				int SimTuneZone = Parent.m_TuneZone;
				const bool DoDeferredTick = !PlanningWorld.m_WorldConfig.m_NoWeakHookAndBounce;
				for(int Tick = 0; Tick < Action.m_Duration; ++Tick)
				{
					if(SearchBudgetExpired())
					{
						SearchBudgetExhausted = true;
						Valid = false;
						break;
					}
					if(SimulatedTicks >= MaxSimulatedTicks)
					{
						SearchBudgetExhausted = true;
						Valid = false;
						break;
					}
					++SimulatedTicks;
					++ExecutedTicks;
					const vec2 PreviousPosition = SimCore.m_Pos;
					CNetObj_PlayerInput Input{};
					Input.m_PlayerFlags = PLAYERFLAG_PLAYING;
					Input.m_Direction = Action.m_Direction;
					Input.m_Jump = Action.m_Jump;
					Input.m_Hook = Action.m_Hook;
					Input.m_TargetX = Action.m_TargetX;
					Input.m_TargetY = Action.m_TargetY;
					SimCore.m_Input = Input;
					SimCore.Tick(true, DoDeferredTick);
					if(!DoDeferredTick)
						SimCore.TickDeferred();
					SimCore.Move();
					SimCore.Quantize();
					pCharacter->ApplyPredictedMovementTiles(SimCore, PreviousPosition,
						SimMoveRestrictions, SimTuneZone, true);

					bool Teleported = false;
					const int MapIndex = pCollision->GetPureMapIndex(SimCore.m_Pos);
					int TeleportSourceIndex = MapIndex;
					int NormalTeleNumber = MapIndex >= 0 ? pCollision->IsTeleport(MapIndex) : 0;
					int EvilTeleNumber = MapIndex >= 0 ? pCollision->IsEvilTeleport(MapIndex) : 0;
					bool CheckTeleport = MapIndex >= 0 && pCollision->IsCheckTeleport(MapIndex);
					bool CheckEvilTeleport = MapIndex >= 0 && pCollision->IsCheckEvilTeleport(MapIndex);
					if(MapIndex >= 0)
					{
						const int Checkpoint = pCollision->IsTeleCheckpoint(MapIndex);
						if(Checkpoint > 0)
							SimTeleCheckpoint = Checkpoint;
					}

					if(MapIndex >= 0 && NormalTeleNumber == 0 && EvilTeleNumber == 0 &&
						!CheckTeleport && !CheckEvilTeleport &&
						distance(PreviousPosition, SimCore.m_Pos) > 16.0f)
					{
						const float TeleportSegmentLength = distance(PreviousPosition, SimCore.m_Pos);
						const int TeleportSamples = std::max(1, (int)std::ceil(TeleportSegmentLength / 4.0f));
						for(int Sample = 1; Sample <= TeleportSamples; ++Sample)
						{
							const vec2 SamplePosition = PreviousPosition +
								(SimCore.m_Pos - PreviousPosition) * ((float)Sample / (float)TeleportSamples);
							const int CrossedIndex = pCollision->GetPureMapIndex(SamplePosition);
							if(CrossedIndex < 0)
								continue;
							const int Checkpoint = pCollision->IsTeleCheckpoint(CrossedIndex);
							if(Checkpoint > 0)
								SimTeleCheckpoint = Checkpoint;
							if(NormalTeleNumber == 0)
								NormalTeleNumber = pCollision->IsTeleport(CrossedIndex);
							if(EvilTeleNumber == 0)
								EvilTeleNumber = pCollision->IsEvilTeleport(CrossedIndex);
							CheckTeleport |= pCollision->IsCheckTeleport(CrossedIndex);
							CheckEvilTeleport |= pCollision->IsCheckEvilTeleport(CrossedIndex);
							if(NormalTeleNumber > 0 || EvilTeleNumber > 0 || CheckTeleport || CheckEvilTeleport)
							{
								TeleportSourceIndex = CrossedIndex;
								break;
							}
						}
					}

					const bool ModernTeleport = !g_Config.m_SvOldTeleportHook && !g_Config.m_SvOldTeleportWeapons;
					const std::vector<vec2> *pTeleportOutputs = nullptr;
					bool StopVelocityOnTeleport = false;
					bool ResetHookOnTeleport = false;
					if(ModernTeleport && NormalTeleNumber > 0)
					{
						pTeleportOutputs = &pCollision->TeleOuts(NormalTeleNumber - 1);
						ResetHookOnTeleport = !g_Config.m_SvTeleportHoldHook;
					}
					else if(EvilTeleNumber > 0)
					{
						pTeleportOutputs = &pCollision->TeleOuts(EvilTeleNumber - 1);
						StopVelocityOnTeleport = ModernTeleport;
						ResetHookOnTeleport = ModernTeleport && !g_Config.m_SvTeleportHoldHook;
					}
					else if(CheckEvilTeleport || CheckTeleport)
					{
						const int CheckpointIndex = SimTeleCheckpoint - 1;
						if(CheckpointIndex >= 0)
							pTeleportOutputs = &pCollision->TeleCheckOuts(CheckpointIndex);
						StopVelocityOnTeleport = CheckEvilTeleport;
						ResetHookOnTeleport = !g_Config.m_SvTeleportHoldHook;
					}

					if(pTeleportOutputs && !pTeleportOutputs->empty())
					{
						// Multiple outputs are selected randomly by the server. Do not
						// invent a destination and certify a route around that guess.
						if(pTeleportOutputs->size() != 1)
						{
							Valid = false;
							break;
						}
						const vec2 TeleportOutput = pTeleportOutputs->front();
						const int TeleportDestinationIndex = pCollision->GetPureMapIndex(TeleportOutput);
						// A deterministic exit is still rejected unless it strictly
						// reduces the reverse distance-to-goal field. This excludes
						// reverse teleports and deterministic cycles before certification.
						if(TeleportSourceIndex < 0 || TeleportSourceIndex >= NodeCount ||
							TeleportDestinationIndex < 0 || TeleportDestinationIndex >= NodeCount ||
							!vNavSettled[TeleportSourceIndex] ||
							vNavDistance[TeleportDestinationIndex] == NavInfinity ||
							vNavDistance[TeleportDestinationIndex] >= vNavDistance[TeleportSourceIndex] ||
							IsUnsafePosition(TeleportOutput))
						{
							Valid = false;
							break;
						}
						SimCore.m_Pos = TeleportOutput;
						if(StopVelocityOnTeleport)
							SimCore.m_Vel = vec2(0.0f, 0.0f);
						if(ResetHookOnTeleport)
						{
							SimCore.SetHookedPlayer(-1);
							SimCore.m_HookState = HOOK_RETRACTED;
							SimCore.m_HookPos = TeleportOutput;
							SimCore.m_HookTick = 0;
						}
						pCharacter->ApplyPredictedMovementTiles(SimCore, TeleportOutput,
							SimMoveRestrictions, SimTuneZone, true);
						Teleported = true;
					}

					// Sample the complete movement segment. A single end-of-tick
					// check can miss a thin hazard crossed at high velocity.
					if((!Teleported && CrossesHazard(PreviousPosition, SimCore.m_Pos)) ||
						IsUnsafePosition(SimCore.m_Pos) || SimCore.m_DeepFrozen || SimCore.m_LiveFrozen ||
						(SimCore.m_IsInFreeze && !AutoUnfreezeAvailable))
					{
						Valid = false;
						break;
					}
					vActionPositions.push_back(SimCore.m_Pos);
					if(IsGoal(SimCore.m_Pos))
					{
						ReachedGoal = true;
						break;
					}
				}

				SearchWorldCore.m_apCharacters[ClientId] = &aSearchCores[ClientId];
				if(!Valid)
					continue;

				SSearchNode Candidate;
				Candidate.m_Core = SimCore;
				Candidate.m_TeleCheckpoint = SimTeleCheckpoint;
				Candidate.m_MoveRestrictions = SimMoveRestrictions;
				Candidate.m_TuneZone = SimTuneZone;
				Candidate.m_Parent = ParentIndex;
				Candidate.m_Command.m_Direction = Action.m_Direction;
				Candidate.m_Command.m_Jump = Action.m_Jump;
				Candidate.m_Command.m_Hook = Action.m_Hook;
				Candidate.m_Command.m_TargetX = Action.m_TargetX;
				Candidate.m_Command.m_TargetY = Action.m_TargetY;
				Candidate.m_Command.m_DurationTicks = ExecutedTicks;
				Candidate.m_Command.m_EndPosition = SimCore.m_Pos;
				Candidate.m_Command.m_vPathPositions = std::move(vActionPositions);
				const vec2 GoalDelta = NavigationAimPoint(SimCore.m_Pos) - SimCore.m_Pos;
				const float GoalDistance = length(GoalDelta);
				const vec2 GoalDirection = GoalDistance > 0.001f ? GoalDelta / GoalDistance : vec2(0.0f, 0.0f);

				// Measure room on both sides of the tee relative to the direction
				// of travel. A large imbalance means the tee is hugging one wall.
				float CorridorCenterPenalty = 0.0f;
				if(GoalDistance > 0.001f)
				{
					const vec2 Side(-GoalDirection.y, GoalDirection.x);
					float LeftClearance = 64.0f;
					float RightClearance = 64.0f;
					for(const float ProbeDistance : {24.0f, 40.0f, 56.0f})
					{
						if(LeftClearance == 64.0f && pCollision->CheckPoint(SimCore.m_Pos + Side * ProbeDistance))
							LeftClearance = ProbeDistance;
						if(RightClearance == 64.0f && pCollision->CheckPoint(SimCore.m_Pos - Side * ProbeDistance))
							RightClearance = ProbeDistance;
					}
					const float NarrowSide = std::min(LeftClearance, RightClearance);
					const bool CenteredNarrowPassage = NarrowSide <= 24.0f &&
						std::abs(LeftClearance - RightClearance) <= 8.0f;
					CorridorCenterPenalty = std::abs(LeftClearance - RightClearance) * 0.015f +
						(CenteredNarrowPassage ? 0.0f : std::max(0.0f, 40.0f - NarrowSide) * 0.025f);
				}

				// KOG/freeze maps need a little more clearance than a body-width
				// collision test. Penalize routes that skim an active freeze tile.
				float FreezeClearancePenalty = 0.0f;
				const vec2 aFreezeProbeDirections[] = {
					vec2(1.0f, 0.0f), vec2(-1.0f, 0.0f),
					vec2(0.0f, 1.0f), vec2(0.0f, -1.0f),
					vec2(0.70710678f, 0.70710678f), vec2(-0.70710678f, 0.70710678f),
					vec2(0.70710678f, -0.70710678f), vec2(-0.70710678f, -0.70710678f)};
			for(const vec2 &ProbeDirection : aFreezeProbeDirections)
			{
				const int ProbeIndex = pCollision->GetPureMapIndex(SimCore.m_Pos + ProbeDirection * 48.0f);
				if(IsTimedFreezeIndex(ProbeIndex))
					FreezeClearancePenalty += 0.025f;
			}

				// Hook physics has already run in CCharacterCore::Tick/Move above.
				// Penalize only the resulting velocity that points away from the
				// next waypoint; a down/up hook that stabilizes flight wins naturally.
				const float AwaySpeed = GoalDistance > 0.001f ?
					std::max(0.0f, -dot(SimCore.m_Vel, GoalDirection)) : 0.0f;
				const float HookStabilizationPenalty = AwaySpeed * 0.12f;
				const float ActionPenalty = (Action.m_Hook ? 0.55f : 0.0f) + (Action.m_Jump ? 0.25f : 0.0f);
				const int PreviousDirection = Parent.m_Parent >= 0 ? Parent.m_Command.m_Direction : 0;
				const bool ReversesDirection = PreviousDirection * Action.m_Direction < 0;
				const float DirectionPenalty = ReversesDirection ? 1.5f : 0.0f;
				const float LearnedPenalty = LearnedFailurePenalty(ParentPos, Action);
				float HintReward = 0.0f;
				auto ApplyHintToPosition = [&](vec2 HintPos) {
					const int HintTileIndex = pCollision->GetPureMapIndex(HintPos);
					if(HintTileIndex < 0 || HintTileIndex >= (int)m_vFentBotHintTiles.size())
						return true;
					const unsigned char HintRule = m_vFentBotHintTiles[HintTileIndex];
					if(HintRule == 2)
						return false;
					if(HintRule == 1)
						HintReward = std::max(HintReward, 2.5f);
					else if(HintRule == 3)
						HintReward = std::max(HintReward, 0.75f);
					return true;
				};
				if(!ApplyHintToPosition(SimCore.m_Pos))
					continue;
				bool AvoidHintedPath = false;
				for(const vec2 &PathPos : Candidate.m_Command.m_vPathPositions)
				{
					if(!ApplyHintToPosition(PathPos))
					{
						AvoidHintedPath = true;
						break;
					}
				}
				if(AvoidHintedPath)
					continue;
				Candidate.m_Cost = Parent.m_Cost + ExecutedTicks + 0.35f + ActionPenalty +
					DirectionPenalty + LearnedPenalty + CorridorCenterPenalty +
					FreezeClearancePenalty + HookStabilizationPenalty - HintReward;
				Candidate.m_Heuristic = Heuristic(SimCore.m_Pos);

				if(ReachedGoal)
				{
					if(Candidate.m_Cost < BestGoalCost)
					{
						BestGoalCost = Candidate.m_Cost;
						BestGoalNode = std::move(Candidate);
						HasGoal = true;
					}
					continue;
				}
				vCandidates.push_back(std::move(Candidate));
			}
			if(SearchBudgetExhausted)
				break;
		}

		std::sort(vCandidates.begin(), vCandidates.end(), [](const SSearchNode &A, const SSearchNode &B) {
			// Prefer routes with fewer special actions. Hook and jump remain
			// available, but straight movement wins when it reaches the same goal.
			const float ScoreA = A.m_Cost + A.m_Heuristic * 5.0f;
			const float ScoreB = B.m_Cost + B.m_Heuristic * 5.0f;
			return ScoreA < ScoreB;
		});

		std::unordered_set<uint64_t> Seen;
		Seen.reserve(vCandidates.size());
		std::vector<int> vNextBeam;
		vNextBeam.reserve(BeamWidth);
		std::array<int, 10> aFamilyCounts{};
		std::vector<unsigned char> vCandidateHandled(vCandidates.size(), 0);
		auto ActionFamily = [&](const SSearchNode &Candidate) {
			const SAutoPassCommand &Command = Candidate.m_Command;
			if(!Command.m_Hook)
				return Command.m_Jump ? 1 : 0;
			const int Sector = AimSector(Command.m_TargetX, Command.m_TargetY);
			return 2 + std::clamp(Sector * 8 / 36, 0, 7);
		};
		auto AddCandidateToBeam = [&](size_t CandidateIndex) {
			SSearchNode &Candidate = vCandidates[CandidateIndex];
			const uint64_t Key = StateKey(Candidate.m_Core, Candidate.m_TeleCheckpoint,
				Candidate.m_MoveRestrictions, Candidate.m_TuneZone);
			if(!Seen.insert(Key).second)
				return false;
			vNodes.push_back(std::move(Candidate));
			const int NewIndex = (int)vNodes.size() - 1;
			const SSearchNode &AddedNode = vNodes[NewIndex];
			const float PartialScore = AddedNode.m_Cost + AddedNode.m_Heuristic * 5.0f;
			if(PartialScore < BestPartialScore)
			{
				BestPartialScore = PartialScore;
				BestPartialNodeIndex = NewIndex;
			}
			vNextBeam.push_back(NewIndex);
			return true;
		};

		// First keep one strong candidate from each broad family: walk, jump,
		// and eight hook directions. Reserving 36 separate hook sectors let
		// speculative hooks crowd out the cleaner walk/jump branches.
		for(size_t CandidateIndex = 0; CandidateIndex < vCandidates.size() && (size_t)vNextBeam.size() < (size_t)BeamWidth; ++CandidateIndex)
		{
			const int Family = ActionFamily(vCandidates[CandidateIndex]);
			if(aFamilyCounts[Family] >= 1)
				continue;
			vCandidateHandled[CandidateIndex] = 1;
			if(AddCandidateToBeam(CandidateIndex))
				++aFamilyCounts[Family];
		}

		// Fill the rest with the best remaining candidates regardless of family.
		for(size_t CandidateIndex = 0; CandidateIndex < vCandidates.size() && (size_t)vNextBeam.size() < (size_t)BeamWidth; ++CandidateIndex)
		{
			if(vCandidateHandled[CandidateIndex])
				continue;
			vCandidateHandled[CandidateIndex] = 1;
			AddCandidateToBeam(CandidateIndex);
		}
		vBeam = std::move(vNextBeam);
		if(HasGoal)
		{
			float CheapestFrontierCost = std::numeric_limits<float>::max();
			for(const int NodeIndex : vBeam)
				CheapestFrontierCost = std::min(CheapestFrontierCost, vNodes[NodeIndex].m_Cost);
			if(CheapestFrontierCost >= BestGoalCost)
				break;
		}
	}

	if(HasGoal)
	{
		vNodes.push_back(std::move(BestGoalNode));
		GoalIndex = (int)vNodes.size() - 1;
	}
	const bool CompleteRoute = GoalIndex >= 0;
	m_AutoPassLocalRouteComplete = CompleteRoute;
	// If ordinary movement cannot produce a certified route, test self-grenade
	// boosts in detached copies of the predicted world. A grenade is only used
	// when the simulated blast moves the tee substantially closer to the goal
	// and the following movement remains outside freeze/death tiles.
	if((!CompleteRoute || m_FentBotActive || m_FentBotPlanningOnly) && !PreviewOnly && g_Config.m_ClAutoPassGrenadeAssist &&
		(!m_FentBotPlanningOnly || m_FentBotPlanningGrenadeBoostCount < 3) &&
		pCharacter->GetWeaponGot(WEAPON_GRENADE) &&
		(GameClient()->m_GameInfo.m_UnlimitedAmmo || pCharacter->GetWeaponAmmo(WEAPON_GRENADE) != 0) &&
		pCharacter->GetReloadTimer() == 0 && time_get() - m_AutoPassGrenadeLastSearchTime >= time_freq() / 10)
	{
		m_AutoPassGrenadeLastSearchTime = time_get();
		const int GrenadeStartDirection = std::clamp(m_AutoPassGrenadeDirectionCursor, 0, 15);
		const float StartHeuristic = Heuristic(StartPos);
		float BestGrenadeScore = std::numeric_limits<float>::max();
		vec2 BestGrenadeAim(0.0f, 0.0f);
		int BestGrenadeWaitTicks = 0;
		CCharacterCore BestGrenadeCore{};
		int BestGrenadeTeleCheckpoint = StartTeleCheckpoint;
		int BestGrenadeMoveRestrictions = StartMoveRestrictions;
		int BestGrenadeTuneZone = StartTuneZone;
		const int64_t GrenadeSearchDeadline = time_get() + time_freq() * 3 / 1000;
		const int GrenadeTickSpeed = std::max(1, PlanningWorld.GameTickSpeed());
		const CTuningParams *pStartTuning = pCharacter->GetTuning(StartTuneZone);
		const int GrenadeLifetime = std::clamp(round_to_int(pStartTuning->m_GrenadeLifetime * GrenadeTickSpeed), 1, 128);

		const vec2 ToRouteGoal = NavigationAimPoint(StartPos) - StartPos;
		const float BaseGrenadeAngle = length(ToRouteGoal) > 1.0f ?
			std::atan2(ToRouteGoal.y, ToRouteGoal.x) : 0.0f;
		static constexpr float aGrenadeAngleOffsets[16] = {
			0.0f, pi / 8.0f, -pi / 8.0f, pi / 4.0f, -pi / 4.0f,
			3.0f * pi / 8.0f, -3.0f * pi / 8.0f, pi / 2.0f, -pi / 2.0f,
			5.0f * pi / 8.0f, -5.0f * pi / 8.0f, 3.0f * pi / 4.0f,
			-3.0f * pi / 4.0f, 7.0f * pi / 8.0f, -7.0f * pi / 8.0f, pi};
		for(int Probe = 0; Probe < 16 && time_get() < GrenadeSearchDeadline; ++Probe)
		{
			const int DirectionIndex = (GrenadeStartDirection + Probe) % 16;
			m_AutoPassGrenadeDirectionCursor = (DirectionIndex + 1) % 16;
			const float Angle = BaseGrenadeAngle + aGrenadeAngleOffsets[DirectionIndex];
			const vec2 Direction(std::cos(Angle), std::sin(Angle));
			CGameWorld GrenadeWorld;
			CopyMacroPracticeWorldDetached(GrenadeWorld, PlanningWorld);
			CCharacter *pSimCharacter = GrenadeWorld.GetCharacterById(ClientId);
			if(!pSimCharacter)
				continue;

			CCharacterCore SimStartCore = StartCore;
			SimStartCore.m_Pos = StartPos;
			pSimCharacter->SetCore(SimStartCore);
			pSimCharacter->SetCoreWorld(&GrenadeWorld);
			pSimCharacter->m_Pos = StartPos;
			pSimCharacter->m_PrevPos = StartPos;
			pSimCharacter->m_PrevPrevPos = StartPos;
			pSimCharacter->m_TeleCheckpoint = StartTeleCheckpoint;
			pSimCharacter->SetMoveRestrictions(StartMoveRestrictions);
			pSimCharacter->SetTuneZone(StartTuneZone);
			CNetObj_PlayerInput NeutralInput = pSimCharacter->GetInput();
			NeutralInput.m_Direction = 0;
			NeutralInput.m_Jump = 0;
			NeutralInput.m_Hook = 0;
			NeutralInput.m_TargetX = round_to_int(Direction.x * 1000.0f);
			NeutralInput.m_TargetY = round_to_int(Direction.y * 1000.0f);
			pSimCharacter->ResetInputState(&NeutralInput);

			const vec2 ProjectileStart = StartPos + Direction * (pSimCharacter->GetProximityRadius() * 0.75f);
			CProjectile *pTestGrenade = new CProjectile(&GrenadeWorld, WEAPON_GRENADE, ClientId, ProjectileStart,
				Direction, GrenadeLifetime, false, true, SOUND_GRENADE_EXPLODE);
			auto TestGrenadeIsAlive = [&]() {
				for(CEntity *pEntity = GrenadeWorld.FindFirst(CGameWorld::ENTTYPE_PROJECTILE); pEntity; pEntity = pEntity->TypeNext())
				{
					if(pEntity == pTestGrenade)
						return true;
				}
				return false;
			};

			bool SawNewProjectile = TestGrenadeIsAlive();
			bool GrenadeExploded = false;
			bool SafeSimulation = true;
			int GrenadeSimulatedTicks = 0;
			int GrenadeExplosionTick = 0;
			const int MaxGrenadeTicks = std::min(GrenadeLifetime + 2, 72);
			for(int Tick = 0; Tick < MaxGrenadeTicks && time_get() < GrenadeSearchDeadline; ++Tick)
			{
				const vec2 PreviousPosition = pSimCharacter->Core()->m_Pos;
				GrenadeWorld.Tick();
				++GrenadeWorld.m_GameTick;
				++GrenadeSimulatedTicks;
				pSimCharacter = GrenadeWorld.GetCharacterById(ClientId);
				if(!pSimCharacter)
				{
					SafeSimulation = false;
					break;
				}
				const vec2 CurrentPosition = pSimCharacter->Core()->m_Pos;
				if(IsUnsafePosition(CurrentPosition) || CrossesHazard(PreviousPosition, CurrentPosition))
				{
					SafeSimulation = false;
					break;
				}
				if(TestGrenadeIsAlive())
					SawNewProjectile = true;
				else if(SawNewProjectile)
				{
					GrenadeExploded = true;
					GrenadeExplosionTick = GrenadeSimulatedTicks;
					break;
				}
			}
			if(!SafeSimulation || !GrenadeExploded)
				continue;

			// Let the tee travel a few more ticks after the blast. This rejects
			// boosts that look useful at the explosion frame but immediately enter freeze.
			for(int CalmTick = 0; CalmTick < 4; ++CalmTick)
			{
				const vec2 PreviousPosition = pSimCharacter->Core()->m_Pos;
				GrenadeWorld.Tick();
				++GrenadeWorld.m_GameTick;
				++GrenadeSimulatedTicks;
				pSimCharacter = GrenadeWorld.GetCharacterById(ClientId);
				if(!pSimCharacter || IsUnsafePosition(pSimCharacter->Core()->m_Pos) ||
					CrossesHazard(PreviousPosition, pSimCharacter->Core()->m_Pos))
				{
					SafeSimulation = false;
					break;
				}
			}
			if(!SafeSimulation || !pSimCharacter)
				continue;

			const vec2 ResultPosition = pSimCharacter->Core()->m_Pos;
			const float ResultHeuristic = Heuristic(ResultPosition);
			const float Score = ResultHeuristic + GrenadeSimulatedTicks * 0.01f;
			const float MinimumHeuristicGain = CompleteRoute ? 2.5f : 1.5f;
			if(ResultHeuristic < StartHeuristic - MinimumHeuristicGain &&
				distance(ResultPosition, StartPos) > 32.0f && Score < BestGrenadeScore)
			{
				BestGrenadeScore = Score;
				BestGrenadeAim = Direction;
				BestGrenadeWaitTicks = std::max(1, GrenadeExplosionTick);
				BestGrenadeCore = *pSimCharacter->Core();
				BestGrenadeTeleCheckpoint = pSimCharacter->m_TeleCheckpoint;
				BestGrenadeMoveRestrictions = pSimCharacter->GetMoveRestrictions();
				BestGrenadeTuneZone = pSimCharacter->GetPureTuneZone();
			}
		}

		if(BestGrenadeWaitTicks > 0)
		{
			if(m_FentBotPlanningOnly)
			{
				SAutoPassCommand GrenadeCommand;
				GrenadeCommand.m_TargetX = round_to_int(BestGrenadeAim.x * 1000.0f);
				GrenadeCommand.m_TargetY = round_to_int(BestGrenadeAim.y * 1000.0f);
				GrenadeCommand.m_DurationTicks = 1;
				GrenadeCommand.m_EndPosition = BestGrenadeCore.m_Pos;
				GrenadeCommand.m_GrenadeBoost = true;
				GrenadeCommand.m_GrenadeAim = BestGrenadeAim;
				GrenadeCommand.m_GrenadeWaitTicks = BestGrenadeWaitTicks + 4;
				GrenadeCommand.m_vPathPositions.push_back(BestGrenadeCore.m_Pos);
				m_vFentBotPlanningCommands.push_back(std::move(GrenadeCommand));
				if(m_vFentBotPlanningWaypoints.empty())
					m_vFentBotPlanningWaypoints.push_back(StartPos);
				if(distance(m_vFentBotPlanningWaypoints.back(), BestGrenadeCore.m_Pos) > 2.0f)
					m_vFentBotPlanningWaypoints.push_back(BestGrenadeCore.m_Pos);
				m_FentBotPlanningCore = BestGrenadeCore;
				m_FentBotPlanningTeleCheckpoint = BestGrenadeTeleCheckpoint;
				m_FentBotPlanningMoveRestrictions = BestGrenadeMoveRestrictions;
				m_FentBotPlanningTuneZone = BestGrenadeTuneZone;
				m_FentBotPlanningCoreValid = true;
				++m_FentBotPlanningGrenadeBoostCount;
				m_AutoPassReplanPending = true;
				m_AutoPassNavPending = false;
				m_AutoPassRetryAfter = 0;
				return true;
			}
			m_AutoPassGrenadePhase = 1;
			m_AutoPassGrenadeAim = BestGrenadeAim;
			m_AutoPassGrenadeWaitTicks = BestGrenadeWaitTicks;
			m_AutoPassGrenadeStartTick = -1;
			m_AutoPassGrenadeReleaseNextTick = false;
			m_AutoPassGrenadePreviousWeapon = pCharacter->GetActiveWeapon();
			m_AutoPassGrenadeDummy = Dummy;
			m_AutoPassLastProgressPosition = StartPos;
			m_AutoPassReplanPending = false;
			m_AutoPassRetryAfter = time_get() + time_freq() * 3;
			str_copy(m_aAutoPassMapName, GameClient()->Map() ? GameClient()->Map()->BaseName() : "");
			if(m_FentBotPlanningOnly)
				GameClient()->Echo("Fentbot: гранатный буст сохранён в плане.");
			else
				GameClient()->Echo("Fentbot: выполняю безопасный гранатный буст.");
			return true;
		}
	}

	// Live control still requires a complete certified route. Spectator preview
	// can display the best safe simulated segment while the full route is searched.
	if(!CompleteRoute && BestPartialNodeIndex <= 0)
	{
		if(m_FentBotPlanningOnly && vNodes.size() > 1)
		{
			int BestRootActionNode = -1;
			float BestRootActionScore = std::numeric_limits<float>::max();
			for(size_t NodeIndex = 1; NodeIndex < vNodes.size(); ++NodeIndex)
			{
				int RootActionNode = (int)NodeIndex;
				while(vNodes[RootActionNode].m_Parent > 0)
					RootActionNode = vNodes[RootActionNode].m_Parent;
				if(vNodes[RootActionNode].m_Parent != 0)
					continue;
				const float Score = vNodes[NodeIndex].m_Cost + vNodes[NodeIndex].m_Heuristic * 5.0f;
				if(Score < BestRootActionScore)
				{
					BestRootActionScore = Score;
					BestRootActionNode = RootActionNode;
				}
			}
			if(BestRootActionNode >= 0)
			{
				const SAutoPassCommand &FailedCommand = vNodes[BestRootActionNode].m_Command;
				const float AimAngle = std::atan2((float)FailedCommand.m_TargetY, (float)FailedCommand.m_TargetX);
				const int AimSectorValue = std::clamp((int)std::floor((AimAngle + pi) * 36.0f / (2.0f * pi)), 0, 35);
				auto It = std::find_if(m_vAutoPassFailures.begin(), m_vAutoPassFailures.end(),
					[&](const SAutoPassFailure &Failure) {
						return Failure.m_TileIndex == StartTileIndex && Failure.m_Direction == FailedCommand.m_Direction && Failure.m_Jump == FailedCommand.m_Jump && Failure.m_Hook == FailedCommand.m_Hook && Failure.m_AimSector == AimSectorValue;
					});
				if(It != m_vAutoPassFailures.end())
					It->m_FailureCount = std::min(It->m_FailureCount + 1, 8);
				else
				{
					if(m_vAutoPassFailures.size() >= 512)
						m_vAutoPassFailures.erase(m_vAutoPassFailures.begin());
					SAutoPassFailure Failure;
					Failure.m_TileIndex = StartTileIndex;
					Failure.m_Direction = FailedCommand.m_Direction;
					Failure.m_Jump = FailedCommand.m_Jump;
					Failure.m_Hook = FailedCommand.m_Hook;
					Failure.m_AimSector = AimSectorValue;
					m_vAutoPassFailures.push_back(Failure);
				}
			}
		}
		m_AutoPassNavPending = !m_AutoPassNavComplete || m_AutoPassGlobalRouteTracing;
	m_AutoPassNavPending = !m_AutoPassNavComplete || m_AutoPassGlobalRouteTracing;
	if(m_AutoPassGlobalRouteBuilt && !m_AutoPassGlobalRouteTracing &&
		!m_AutoPassGlobalRouteSmoothed && m_vAutoPassGlobalWaypoints.size() > 2)
	{
		auto &Smoothed = m_vAutoPassGlobalSmoothScratch;
		Smoothed.clear();
		Smoothed.reserve(m_vAutoPassGlobalWaypoints.size());
		size_t Anchor = 0;
		Smoothed.push_back(m_vAutoPassGlobalWaypoints.front());
		while(Anchor + 1 < m_vAutoPassGlobalWaypoints.size())
		{
			size_t Best = Anchor + 1;
			const size_t LastCandidate = std::min(m_vAutoPassGlobalWaypoints.size() - 1, Anchor + 12);
			for(size_t Candidate = LastCandidate; Candidate > Anchor + 1; --Candidate)
			{
				const vec2 From = m_vAutoPassGlobalWaypoints[Anchor];
				const vec2 To = m_vAutoPassGlobalWaypoints[Candidate];
				const int Samples = std::max(1, (int)std::ceil(distance(From, To) / 8.0f));
				bool Safe = true;
				for(int Sample = 1; Sample < Samples; ++Sample)
				{
					const vec2 Position = From + (To - From) * ((float)Sample / (float)Samples);
					if(IsUnsafePosition(Position))
					{
						Safe = false;
						break;
					}
				}
				if(Safe && !CrossesHazard(From, To))
				{
					Best = Candidate;
					break;
				}
			}
			Anchor = Best;
			Smoothed.push_back(m_vAutoPassGlobalWaypoints[Anchor]);
		}
		m_vAutoPassGlobalWaypoints.swap(Smoothed);
		Smoothed.clear();
		m_AutoPassGlobalRouteSmoothed = true;
	}
		return false;
	}
	m_AutoPassNavPending = !CompleteRoute && !vNavSettled[StartTileIndex] && !m_AutoPassNavComplete;
	const int TargetNodeIndex = CompleteRoute ? GoalIndex : BestPartialNodeIndex;

	std::vector<SAutoPassCommand> vReverseCommands;
	for(int Index = TargetNodeIndex; Index >= 0 && vNodes[Index].m_Parent >= 0; Index = vNodes[Index].m_Parent)
	{
		vReverseCommands.push_back(vNodes[Index].m_Command);
		if(vReverseCommands.size() > static_cast<size_t>(MaxDepth))
			return false;
	}
	if(vReverseCommands.empty())
	{
		m_AutoPassNavPending = true;
		return false;
	}

	m_vAutoPassCommands.assign(vReverseCommands.rbegin(), vReverseCommands.rend());
	// Merge consecutive identical controls so a straight corridor remains one
	// stable action instead of toggling direction on every tiny search segment.
	std::vector<SAutoPassCommand> vMergedCommands;
	vMergedCommands.reserve(m_vAutoPassCommands.size());
	for(const SAutoPassCommand &Command : m_vAutoPassCommands)
	{
		if(!vMergedCommands.empty())
		{
			SAutoPassCommand &Previous = vMergedCommands.back();
			const bool SameAction = !Previous.m_GrenadeBoost && !Command.m_GrenadeBoost &&
			Previous.m_Direction == Command.m_Direction && Previous.m_Jump == Command.m_Jump && Previous.m_Hook == Command.m_Hook && Previous.m_TargetX == Command.m_TargetX && Previous.m_TargetY == Command.m_TargetY;
			if(SameAction)
			{
				Previous.m_DurationTicks += Command.m_DurationTicks;
				Previous.m_EndPosition = Command.m_EndPosition;
				Previous.m_vPathPositions.insert(Previous.m_vPathPositions.end(), Command.m_vPathPositions.begin(), Command.m_vPathPositions.end());
				continue;
			}
		}
		vMergedCommands.push_back(Command);
	}
	m_vAutoPassCommands = std::move(vMergedCommands);
	m_vAutoPassWaypoints.clear();
	m_vAutoPassWaypoints.push_back(StartPos);
	for(const SAutoPassCommand &Command : m_vAutoPassCommands)
	{
		if(!Command.m_vPathPositions.empty())
			m_vAutoPassWaypoints.insert(m_vAutoPassWaypoints.end(),
				Command.m_vPathPositions.begin(), Command.m_vPathPositions.end());
		else
			m_vAutoPassWaypoints.push_back(Command.m_EndPosition);
	}

	m_AutoPassWaypointIndex = 0;
	m_AutoPassCommandIndex = 0;
	m_AutoPassCommandTicksRemaining = m_vAutoPassCommands.front().m_DurationTicks;
	m_AutoPassLastProcessedTick = m_MacroPracticeActive ?
		PlanningWorld.GameTick() : Client()->PredGameTick(Dummy);
	m_AutoPassDriftTicks = 0;
	m_AutoPassStuckTicks = 0;
	m_AutoPassLastProgressPosition = StartPos;
	m_AutoPassUsingCustomTarget = UseCustomTarget;
	m_AutoPassGoal = UseCustomTarget ? CustomGoal : vec2(0.0f, 0.0f);
	m_AutoPassReplanPending = false;
	m_AutoPassRetryAfter = 0;
	m_AutoPassFailureNotified = false;
	const bool PreviewRouteComplete = CompleteRoute && (!HasIntermediateNavigationGoal || m_AutoPassGlobalRouteComplete);
	m_AutoPassPreviewOnly = PreviewOnly;
	m_AutoPassPreviewComplete = PreviewOnly ? PreviewRouteComplete : false;
	if(PreviewOnly && !PreviewRouteComplete)
	{
		m_AutoPassPreviewSearchLevel = std::min(PreviewSearchLevel + 1, 3);
		m_AutoPassRetryAfter = time_get() + time_freq() * (m_AutoPassPreviewSearchLevel >= 3 ? 3 : 1);
	}
	else
	{
		m_AutoPassPreviewSearchLevel = 0;
		m_AutoPassRetryAfter = 0;
	}
	m_AutoPassPreviewClientId = PreviewOnly ? ClientId : -1;
	str_copy(m_aAutoPassMapName, GameClient()->Map() ? GameClient()->Map()->BaseName() : "");

	if(m_FentBotPlanningOnly)
	{
		const SSearchNode &EndNode = vNodes[TargetNodeIndex];
		const vec2 EndPos = EndNode.m_Core.m_Pos;
		const vec2 StartGoalDelta = NavigationAimPoint(StartPos) - StartPos;
		const vec2 StartGoalDirection = length(StartGoalDelta) > 0.001f ?
			normalize(StartGoalDelta) : vec2(0.0f, 0.0f);
		const float ForwardVelocityGain = dot(EndNode.m_Core.m_Vel - StartCore.m_Vel, StartGoalDirection);
		const bool HookStateChanged = EndNode.m_Core.m_HookState != StartCore.m_HookState ||
			EndNode.m_Core.HookedPlayer() != StartCore.HookedPlayer();
		const bool MadePhysicalProgress = distance(StartPos, EndPos) >= 8.0f ||
			ForwardVelocityGain >= 1.5f || HookStateChanged;
		if(!CompleteRoute && !MadePhysicalProgress)
		{
			// Penalize the first input of this dead-end prefix at the current
			// root tile so the next rollback explores a different action family.
			if(!m_vAutoPassCommands.empty())
			{
				const SAutoPassCommand &FailedCommand = m_vAutoPassCommands.front();
				const float AimAngle = std::atan2((float)FailedCommand.m_TargetY, (float)FailedCommand.m_TargetX);
				const int AimSectorValue = std::clamp((int)std::floor((AimAngle + pi) * 36.0f / (2.0f * pi)), 0, 35);
				auto It = std::find_if(m_vAutoPassFailures.begin(), m_vAutoPassFailures.end(),
					[&](const SAutoPassFailure &Failure) {
						return Failure.m_TileIndex == StartTileIndex && Failure.m_Direction == FailedCommand.m_Direction && Failure.m_Jump == FailedCommand.m_Jump && Failure.m_Hook == FailedCommand.m_Hook && Failure.m_AimSector == AimSectorValue;
					});
				if(It != m_vAutoPassFailures.end())
					It->m_FailureCount = std::min(It->m_FailureCount + 1, 8);
				else
				{
					if(m_vAutoPassFailures.size() >= 512)
						m_vAutoPassFailures.erase(m_vAutoPassFailures.begin());
					SAutoPassFailure Failure;
					Failure.m_TileIndex = StartTileIndex;
					Failure.m_Direction = FailedCommand.m_Direction;
					Failure.m_Jump = FailedCommand.m_Jump;
					Failure.m_Hook = FailedCommand.m_Hook;
					Failure.m_AimSector = AimSectorValue;
					m_vAutoPassFailures.push_back(Failure);
				}
			}
			++m_FentBotPlanningStallCount;
			m_AutoPassNavPending = false;
			return false;
		}
		m_FentBotPlanningStallCount = 0;

		if(!m_FentBotPlanningCoreValid)
		{
			m_FentBotPlanningStartPosition = pCharacter->Core()->m_Pos;
			m_vFentBotPlanningCommands.clear();
			m_vFentBotPlanningWaypoints.clear();
			m_vFentBotPlanningWaypoints.push_back(m_FentBotPlanningStartPosition);
		}

		for(const SAutoPassCommand &Command : m_vAutoPassCommands)
		{
			if(!m_vFentBotPlanningCommands.empty())
			{
				SAutoPassCommand &Previous = m_vFentBotPlanningCommands.back();
				const bool SameAction = !Previous.m_GrenadeBoost && !Command.m_GrenadeBoost &&
			Previous.m_Direction == Command.m_Direction && Previous.m_Jump == Command.m_Jump && Previous.m_Hook == Command.m_Hook && Previous.m_TargetX == Command.m_TargetX && Previous.m_TargetY == Command.m_TargetY;
				if(SameAction)
				{
					Previous.m_DurationTicks += Command.m_DurationTicks;
					Previous.m_EndPosition = Command.m_EndPosition;
					Previous.m_vPathPositions.insert(Previous.m_vPathPositions.end(),
						Command.m_vPathPositions.begin(), Command.m_vPathPositions.end());
					continue;
				}
			}
			m_vFentBotPlanningCommands.push_back(Command);
			if(m_vFentBotPlanningCommands.size() > 16384)
			{
				m_AutoPassNavPending = false;
				return false;
			}
		}

		for(const vec2 &Waypoint : m_vAutoPassWaypoints)
		{
			if(m_vFentBotPlanningWaypoints.empty() ||
				distance(m_vFentBotPlanningWaypoints.back(), Waypoint) > 2.0f)
				m_vFentBotPlanningWaypoints.push_back(Waypoint);
		}

		m_FentBotPlanningCore = EndNode.m_Core;
		m_FentBotPlanningTeleCheckpoint = EndNode.m_TeleCheckpoint;
		m_FentBotPlanningMoveRestrictions = EndNode.m_MoveRestrictions;
		m_FentBotPlanningTuneZone = EndNode.m_TuneZone;
		m_FentBotPlanningCoreValid = true;

		const bool ReachedFinalGoal = CompleteRoute && !HasIntermediateNavigationGoal;
		if(ReachedFinalGoal)
		{
			m_FentBotPlanningComplete = true;
			m_vAutoPassCommands = m_vFentBotPlanningCommands;
			m_vAutoPassWaypoints = m_vFentBotPlanningWaypoints;
			m_AutoPassWaypointIndex = 0;
			m_AutoPassCommandIndex = 0;
			m_AutoPassCommandTicksRemaining = m_vAutoPassCommands.front().m_DurationTicks;
			m_AutoPassLastProcessedTick = m_MacroPracticeActive ?
				m_MacroPracticeWorld.GameTick() : Client()->PredGameTick(Dummy);
			m_AutoPassDriftTicks = 0;
			m_AutoPassStuckTicks = 0;
			m_AutoPassLastProgressPosition = m_FentBotPlanningStartPosition;
			m_AutoPassUsingCustomTarget = UseCustomTarget;
			m_AutoPassGoal = UseCustomTarget ? CustomGoal : vec2(0.0f, 0.0f);
			m_AutoPassReplanPending = false;
			m_AutoPassRetryAfter = 0;
			m_AutoPassFailureNotified = false;
			return true;
		}

		// Keep the tee still and chain another physically checked segment from
		// the virtual endpoint. A local segment is never advertised as a ready
		// full route.
		m_AutoPassReplanPending = true;
		m_AutoPassRetryAfter = 0;
		m_AutoPassNavPending = false;
		return true;
	}
	return true;
}

void CControls::ApplyAutoPassInput(int Dummy, CNetObj_PlayerInput *pPracticeInput)
{
	Dummy = std::clamp(Dummy, 0, NUM_DUMMIES - 1);
	const bool PracticeRoute = pPracticeInput != nullptr;
	if(PracticeRoute != m_MacroPracticeActive)
		return;
	CNetObj_PlayerInput &Input = PracticeRoute ? *pPracticeInput : m_aInputData[Dummy];
	CGameWorld &PassWorld = PracticeRoute ? m_MacroPracticeWorld : GameClient()->m_PredictedWorld;
	CCollision *pPassCollision = PracticeRoute ? &m_MacroPracticeCollision : GameClient()->Collision();
	const int PassClientId = PracticeRoute ? m_MacroPracticeLocalId : GameClient()->m_aLocalIds[Dummy];
	if(m_AutoPassGrenadePhase == 3)
	{
		// A route reset or toggle-off may happen between the grenade press and
		// its release packet. Release only a fire press issued by this helper.
		if(m_AutoPassGrenadeStartTick >= 0 && (Input.m_Fire & 1))
			Input.m_Fire = (Input.m_Fire + 1) & INPUT_STATE_MASK;
		if(m_AutoPassGrenadePreviousWeapon >= 0 && m_AutoPassGrenadePreviousWeapon < NUM_WEAPONS &&
			m_AutoPassGrenadePreviousWeapon != WEAPON_GRENADE)
			Input.m_WantedWeapon = m_AutoPassGrenadePreviousWeapon + 1;
		else
			Input.m_WantedWeapon = 0;
		m_AutoPassGrenadePhase = 0;
		m_AutoPassGrenadeStartTick = -1;
		m_AutoPassGrenadeReleaseNextTick = false;
		m_AutoPassGrenadePreviousWeapon = -1;
		m_AutoPassGrenadeDummy = -1;
		return;
	}
	if(m_FentBotPlanningOnly)
		return;
	if(!g_Config.m_ClAutoPass)
	{
		m_AutoPassGrenadePhase = 0;
		m_AutoPassGrenadeReleaseNextTick = false;
		return;
	}
	if(m_AutoPassPreviewOnly || m_MacroPlaying || m_MacroPlaybackLive ||
		GameClient()->m_Chat.IsActive() || GameClient()->m_Menus.IsActive())
		return;

	CCharacter *pCharacter = PassWorld.GetCharacterById(PassClientId);
	CCollision *pCollision = pPassCollision;
	if(!pCharacter || !pCollision)
		return;
	const int CurrentTick = PracticeRoute ? PassWorld.GameTick() : Client()->PredGameTick(Dummy);
	auto RestartFullPlanFromCurrent = [&](const char *pMessage) {
		const bool WasAutoRoute = m_FentBotActive || m_AutoPassAutoStartPlanning || g_Config.m_ClAutoPass;
		if(WasAutoRoute)
		{
			g_Config.m_ClAutoPass = WasAutoRoute ? 1 : 0;
			m_FentBotPlanningOnly = false;
			m_FentBotRouteReady = false;
			m_FentBotActive = false;
			ResetAutoPassPath();
			m_FentBotPlanningOnly = true;
			m_AutoPassAutoStartPlanning = WasAutoRoute;
			m_AutoPassAutoStartPlanningStartTick = WasAutoRoute ? CurrentTick : -1;
		}
		else
			ResetAutoPassPath();
		m_AutoPassReplanPending = true;
		m_AutoPassRetryAfter = 0;
		Input.m_Direction = 0;
		Input.m_Jump = 0;
		Input.m_Hook = 0;
		if(PracticeRoute)
		{
			m_MacroPracticeDirectionLeft = false;
			m_MacroPracticeDirectionRight = false;
		}
		if(pMessage)
			GameClient()->Echo(pMessage);
	};

	// Laser unfreeze owns movement during weapon selection, a pending shot, and
	// the verified escape window. Do not consume route ticks while it steers out.
	if(m_aLaserUnfreezeOwned[Dummy] || m_aLaserUnfreezeShotStartTick[Dummy] >= 0 ||
		m_aLaserUnfreezeExitInputActive[Dummy])
	{
		m_AutoPassLastProcessedTick = CurrentTick;
		return;
	}

	// A self-grenade is launched only after the detached-world simulation has
	// proved that its blast improves the route and the tee remains in a safe area.
	if(m_AutoPassGrenadePhase != 0)
	{
		Input.m_Direction = 0;
		Input.m_Jump = 0;
		Input.m_Hook = 0;
		Input.m_TargetX = round_to_int(m_AutoPassGrenadeAim.x * 1000.0f);
		Input.m_TargetY = round_to_int(m_AutoPassGrenadeAim.y * 1000.0f);
		if(Input.m_TargetX == 0 && Input.m_TargetY == 0)
			Input.m_TargetX = 1;

		if(m_AutoPassGrenadePhase == 1)
		{
			if(!pCharacter->GetWeaponGot(WEAPON_GRENADE) ||
				(!GameClient()->m_GameInfo.m_UnlimitedAmmo && pCharacter->GetWeaponAmmo(WEAPON_GRENADE) == 0))
			{
				m_AutoPassGrenadePhase = 0;
				m_AutoPassGrenadeDummy = -1;
				if(m_AutoPassGrenadePreviousWeapon >= 0 && m_AutoPassGrenadePreviousWeapon < NUM_WEAPONS &&
					m_AutoPassGrenadePreviousWeapon != WEAPON_GRENADE)
					Input.m_WantedWeapon = m_AutoPassGrenadePreviousWeapon + 1;
				m_AutoPassGrenadePreviousWeapon = -1;
				m_AutoPassReplanPending = true;
				m_AutoPassRetryAfter = 0;
				return;
			}
			// Release any pre-existing fire hold before issuing exactly one grenade tap.
			if(Input.m_Fire & 1)
			{
				Input.m_Fire = (Input.m_Fire + 1) & INPUT_STATE_MASK;
				return;
			}
			if(pCharacter->GetActiveWeapon() != WEAPON_GRENADE)
			{
				Input.m_WantedWeapon = WEAPON_GRENADE + 1;
				return;
			}
			Input.m_WantedWeapon = 0;
			if(pCharacter->GetReloadTimer() > 0)
				return;

			Input.m_Fire = (Input.m_Fire + 1) & INPUT_STATE_MASK;
			m_AutoPassGrenadeStartTick = CurrentTick;
			m_AutoPassGrenadeReleaseNextTick = true;
			m_AutoPassGrenadePhase = 2;
			return;
		}

		if(m_AutoPassGrenadePhase == 2)
		{
			if(m_AutoPassGrenadeReleaseNextTick)
			{
				if(Input.m_Fire & 1)
					Input.m_Fire = (Input.m_Fire + 1) & INPUT_STATE_MASK;
				m_AutoPassGrenadeReleaseNextTick = false;
				return;
			}
			if(CurrentTick - m_AutoPassGrenadeStartTick >= m_AutoPassGrenadeWaitTicks)
			{
				const bool PlannedRouteBoost = m_FentBotActive && m_FentBotPlanningComplete &&
					m_AutoPassCommandIndex >= 0 && m_AutoPassCommandIndex < (int)m_vAutoPassCommands.size() &&
					m_vAutoPassCommands[m_AutoPassCommandIndex].m_GrenadeBoost;
				m_AutoPassGrenadePhase = 0;
				m_AutoPassGrenadeStartTick = -1;
				if(m_AutoPassGrenadePreviousWeapon >= 0 && m_AutoPassGrenadePreviousWeapon < NUM_WEAPONS &&
					m_AutoPassGrenadePreviousWeapon != WEAPON_GRENADE)
					Input.m_WantedWeapon = m_AutoPassGrenadePreviousWeapon + 1;
				else
					Input.m_WantedWeapon = 0;
				m_AutoPassGrenadePreviousWeapon = -1;
				m_AutoPassGrenadeDummy = -1;
				if(PlannedRouteBoost)
				{
					m_AutoPassWaypointIndex = std::min((int)m_vAutoPassWaypoints.size() - 1,
						m_AutoPassWaypointIndex + m_vAutoPassCommands[m_AutoPassCommandIndex].m_DurationTicks);
					++m_AutoPassCommandIndex;
					if(m_AutoPassCommandIndex < (int)m_vAutoPassCommands.size())
						m_AutoPassCommandTicksRemaining = m_vAutoPassCommands[m_AutoPassCommandIndex].m_DurationTicks;
					m_AutoPassLastProgressPosition = pCharacter->Core()->m_Pos;
					m_AutoPassLastProcessedTick = CurrentTick;
					m_AutoPassStuckTicks = 0;
				}
				else
				{
					m_AutoPassReplanPending = true;
					m_AutoPassRetryAfter = 0;
				}
			}
			return;
		}
	}

	const vec2 Position = pCharacter->Core()->m_Pos;
	const int CurrentMapIndex = pCollision->GetPureMapIndex(Position);
	const bool AtFinish = CurrentMapIndex >= 0 && (pCollision->GetTileIndex(CurrentMapIndex) == TILE_FINISH || pCollision->GetFrontTileIndex(CurrentMapIndex) == TILE_FINISH);
	const char *pCurrentMap = GameClient()->Map() ? GameClient()->Map()->BaseName() : "";
	const bool AtCustomGoal = m_AutoPassUsingCustomTarget && str_comp_nocase(m_aAutoPassMapName, pCurrentMap) == 0 && distance(Position, m_AutoPassGoal) <= 24.0f;
	if(AtFinish || AtCustomGoal)
	{
		Input.m_Direction = 0;
		Input.m_Jump = 0;
		Input.m_Hook = 0;
		g_Config.m_ClAutoPass = 0;
		m_FentBotPlanningOnly = false;
		m_FentBotRouteReady = false;
		m_FentBotActive = false;
		ResetAutoPassPath();
		GameClient()->Echo(AtCustomGoal ? "Fentbot: точка назначения достигнута." : "Fentbot: финиш достигнут.");
		return;
	}

	// Route search is driven by predicted server ticks. SnapInput may run more
	// than once per game tick, so actions must not advance on every packet.
	if(m_AutoPassReplanPending || m_vAutoPassCommands.empty())
	{
		if(!m_AutoPassReplanPending)
			ResetAutoPassPath();
		return;
	}

	const bool WrongMap = str_comp_nocase(m_aAutoPassMapName, pCurrentMap) != 0;
	if(WrongMap)
	{
		g_Config.m_ClAutoPass = 0;
		m_FentBotPlanningOnly = false;
		m_FentBotActive = false;
		m_FentBotRouteReady = false;
		ResetAutoPassPath();
		GameClient()->Echo("Fentbot: карта изменилась, старый маршрут остановлен.");
		return;
	}
	if(m_AutoPassLastProcessedTick < 0)
		m_AutoPassLastProcessedTick = CurrentTick;
	int TicksElapsed = CurrentTick - m_AutoPassLastProcessedTick;
	const bool AdvancedTick = TicksElapsed > 0;
	if(TicksElapsed < 0 || TicksElapsed > SERVER_TICK_SPEED)
	{
		RestartFullPlanFromCurrent("Автопрохождение: обнаружен разрыв часов симуляции — перестраиваю маршрут.");
		return;
	}
	m_AutoPassLastProcessedTick = CurrentTick;

	auto FinishCompletedRoute = [&]() {
		const bool CustomTargetReached = m_AutoPassUsingCustomTarget;
		Input.m_Direction = 0;
		Input.m_Jump = 0;
		Input.m_Hook = 0;
		g_Config.m_ClAutoPass = 0;
		m_FentBotPlanningOnly = false;
		m_FentBotRouteReady = false;
		m_FentBotActive = false;
		m_AutoPassAutoStartPlanning = false;
		ResetAutoPassPath();
		GameClient()->Echo(CustomTargetReached ?
			"FentBot: точка назначения достигнута, маршрут штатно завершён." :
			"FentBot: конец нарисованного маршрута достигнут, прохождение завершено.");
	};

	if(TicksElapsed > 0)
	{
		m_AutoPassStuckTicks += TicksElapsed;
		while(TicksElapsed > 0 && m_AutoPassCommandIndex < (int)m_vAutoPassCommands.size())
		{
			++m_AutoPassWaypointIndex;
			--m_AutoPassCommandTicksRemaining;
			--TicksElapsed;
			if(m_AutoPassCommandTicksRemaining <= 0)
			{
				++m_AutoPassCommandIndex;
				if(m_AutoPassCommandIndex >= (int)m_vAutoPassCommands.size())
				{
					if(m_FentBotPlanningComplete)
					{
						FinishCompletedRoute();
						return;
					}
					RestartFullPlanFromCurrent("Автопрохождение: сегмент завершён раньше финиша — пересчитываю маршрут от текущей позиции.");
					return;
				}
				m_AutoPassCommandTicksRemaining = m_vAutoPassCommands[m_AutoPassCommandIndex].m_DurationTicks;
				m_AutoPassLastProgressPosition = Position;
			}
		}
	}

	if(m_AutoPassWaypointIndex < 0 || m_AutoPassWaypointIndex >= (int)m_vAutoPassWaypoints.size() ||
		m_AutoPassCommandIndex < 0 || m_AutoPassCommandIndex >= (int)m_vAutoPassCommands.size())
	{
		if(m_FentBotPlanningComplete)
		{
			FinishCompletedRoute();
			return;
		}
		ResetAutoPassPath();
		m_AutoPassReplanPending = true;
		return;
	}
	auto RememberFailedAction = [&]() {
		const SAutoPassCommand &FailedCommand = m_vAutoPassCommands[m_AutoPassCommandIndex];
		const int FailureTileIndex = pCollision->GetPureMapIndex(m_AutoPassLastProgressPosition);
		if(FailureTileIndex < 0)
			return;
		const float AimAngle = std::atan2((float)FailedCommand.m_TargetY, (float)FailedCommand.m_TargetX);
		const int AimSectorValue = std::clamp((int)std::floor((AimAngle + pi) * 36.0f / (2.0f * pi)), 0, 35);
		auto It = std::find_if(m_vAutoPassFailures.begin(), m_vAutoPassFailures.end(),
			[&](const SAutoPassFailure &Failure) { return Failure.m_TileIndex == FailureTileIndex && Failure.m_Direction == FailedCommand.m_Direction && Failure.m_Jump == FailedCommand.m_Jump && Failure.m_Hook == FailedCommand.m_Hook && Failure.m_AimSector == AimSectorValue; });
		if(It != m_vAutoPassFailures.end())
			It->m_FailureCount = std::min(It->m_FailureCount + 1, 8);
		else
		{
			if(m_vAutoPassFailures.size() >= 512)
				m_vAutoPassFailures.erase(m_vAutoPassFailures.begin());
			SAutoPassFailure Failure;
			Failure.m_TileIndex = FailureTileIndex;
			Failure.m_Direction = FailedCommand.m_Direction;
			Failure.m_Jump = FailedCommand.m_Jump;
			Failure.m_Hook = FailedCommand.m_Hook;
			Failure.m_AimSector = AimSectorValue;
			m_vAutoPassFailures.push_back(Failure);
		}
	};
	// Do not trust weapon inventory alone as proof that an unfreeze is possible.
	// If an imminent timed freeze has no verified self-hit angle, stop the route
	// before the tee enters it and rebuild a safe plan from the current position.
	const bool UnverifiedImminentFreeze =
		m_aLaserUnfreezeCachedFreezeTicks[Dummy] >= 0 &&
		m_aLaserUnfreezeCachedFreezeTicks[Dummy] <= 12 &&
		!m_aLaserUnfreezeCachedResult[Dummy] &&
		m_aLaserUnfreezeShotStartTick[Dummy] < 0 &&
		!m_aLaserUnfreezeExitInputActive[Dummy] &&
		!m_aLaserUnfreezeOwned[Dummy];
	const bool AlreadyInTimedFreeze =
		IsActiveTimedFreezeAt(PassWorld, Position, pCharacter->Team()) &&
		!m_aLaserUnfreezeExitInputActive[Dummy];
	if(UnverifiedImminentFreeze || AlreadyInTimedFreeze)
	{
		RememberFailedAction();
		RestartFullPlanFromCurrent("Автопрохождение: лазер не подтвердил анфриз. Останавливаюсь у фриза и перестраиваю маршрут.");
		return;
	}

	bool UseGuideCorrection = false;
	vec2 CorrectionTarget{};
	const vec2 ExpectedPosition = m_vAutoPassWaypoints[m_AutoPassWaypointIndex];
	const float ExpectedDrift = distance(Position, ExpectedPosition);
	if(ExpectedDrift > 20.0f)
	{
		// Small deviations are corrected by rejoining the already certified path.
		// Replanning is reserved for positions genuinely far away from that path.
		float NearestDistance = std::numeric_limits<float>::max();
		int NearestWaypoint = -1;
		// Route progress is monotonic: never snap back to an earlier waypoint after
		// a small collision bump. Search only the current and upcoming route points.
		const int SearchBegin = std::max(0, m_AutoPassWaypointIndex);
		const int SearchEnd = std::min((int)m_vAutoPassWaypoints.size() - 1, m_AutoPassWaypointIndex + 128);
		for(int WaypointIndex = SearchBegin; WaypointIndex <= SearchEnd; ++WaypointIndex)
		{
			const float CandidateDistance = distance(Position, m_vAutoPassWaypoints[WaypointIndex]);
			if(CandidateDistance < NearestDistance)
			{
				NearestDistance = CandidateDistance;
				NearestWaypoint = WaypointIndex;
			}
		}
		if(NearestWaypoint >= 0 && NearestDistance <= 64.0f)
		{
			m_AutoPassWaypointIndex = NearestWaypoint;
			int RemainingTicks = NearestWaypoint;
			int ResyncedCommand = 0;
			while(ResyncedCommand < (int)m_vAutoPassCommands.size() &&
				RemainingTicks >= m_vAutoPassCommands[ResyncedCommand].m_DurationTicks)
			{
				RemainingTicks -= m_vAutoPassCommands[ResyncedCommand].m_DurationTicks;
				++ResyncedCommand;
			}
			if(ResyncedCommand < (int)m_vAutoPassCommands.size())
			{
				m_AutoPassCommandIndex = ResyncedCommand;
				m_AutoPassCommandTicksRemaining = std::max(1,
					m_vAutoPassCommands[ResyncedCommand].m_DurationTicks - RemainingTicks);
			}
			CorrectionTarget = m_vAutoPassWaypoints[std::min(NearestWaypoint + 1,
				(int)m_vAutoPassWaypoints.size() - 1)];
			UseGuideCorrection = true;
			m_AutoPassLastProgressPosition = Position;
			m_AutoPassStuckTicks = 0;
			m_AutoPassDriftTicks = 0;
		}
		else if(AdvancedTick && ++m_AutoPassDriftTicks >= 8)
		{
			RememberFailedAction();
			RestartFullPlanFromCurrent("Автопрохождение: персонаж далеко от проверенной траектории — перестраиваю маршрут.");
			return;
		}
	}
	else if(AdvancedTick)
	{
		m_AutoPassDriftTicks = 0;
	}
	const SAutoPassCommand &CurrentCommand = m_vAutoPassCommands[m_AutoPassCommandIndex];
	const vec2 CurrentWaypoint = CurrentCommand.m_EndPosition;
	const int StuckTimeoutTicks = CurrentCommand.m_GrenadeBoost ? 72 :
		(CurrentCommand.m_Hook ? std::clamp(CurrentCommand.m_DurationTicks + 40, 48, 96) :
			std::clamp(CurrentCommand.m_DurationTicks + 20, 32, 64));
	const float PreviousWaypointDistance = distance(m_AutoPassLastProgressPosition, CurrentWaypoint);
	const float CurrentWaypointDistance = distance(Position, CurrentWaypoint);
	if(CurrentWaypointDistance + 1.5f < PreviousWaypointDistance)
	{
		m_AutoPassLastProgressPosition = Position;
		m_AutoPassStuckTicks = 0;
	}
	else if(m_AutoPassStuckTicks >= StuckTimeoutTicks)
	{
		RememberFailedAction();
		RestartFullPlanFromCurrent("Автопрохождение: нет прогресса — останавливаюсь и ищу другой маршрут.");
		return;
	}

	const SAutoPassCommand &Command = CurrentCommand;
	if(Command.m_GrenadeBoost && m_AutoPassGrenadePhase == 0)
	{
		if(!pCharacter->GetWeaponGot(WEAPON_GRENADE) ||
			(!GameClient()->m_GameInfo.m_UnlimitedAmmo && pCharacter->GetWeaponAmmo(WEAPON_GRENADE) == 0))
		{
			RestartFullPlanFromCurrent("FentBot: для рассчитанного гранатного импульса нет боезапаса — перестраиваю маршрут.");
			return;
		}
		m_AutoPassGrenadeAim = Command.m_GrenadeAim;
		m_AutoPassGrenadeWaitTicks = std::max(1, Command.m_GrenadeWaitTicks);
		m_AutoPassGrenadePreviousWeapon = pCharacter->GetActiveWeapon();
		m_AutoPassGrenadeDummy = Dummy;
		m_AutoPassGrenadeStartTick = -1;
		m_AutoPassGrenadeReleaseNextTick = false;
		m_AutoPassGrenadePhase = 1;
		Input.m_Direction = 0;
		Input.m_Jump = 0;
		Input.m_Hook = 0;
		Input.m_TargetX = round_to_int(m_AutoPassGrenadeAim.x * 1000.0f);
		Input.m_TargetY = round_to_int(m_AutoPassGrenadeAim.y * 1000.0f);
		m_AutoPassLastProcessedTick = CurrentTick;
		return;
	}
	Input.m_Direction = Command.m_Direction;
	Input.m_Jump = Command.m_Jump;
	Input.m_Hook = Command.m_Hook;
	Input.m_TargetX = Command.m_TargetX;
	Input.m_TargetY = Command.m_TargetY;
	if(UseGuideCorrection)
	{
		const vec2 CorrectionAim = CorrectionTarget - Position;
		if(std::abs(CorrectionAim.x) > 6.0f)
			Input.m_Direction = CorrectionAim.x > 0.0f ? 1 : -1;
		if(CorrectionAim.y < -18.0f)
			Input.m_Jump = 1;
		if(Command.m_Hook && length(CorrectionAim) > 1.0f)
		{
			Input.m_TargetX = round_to_int(CorrectionAim.x * 1000.0f);
			Input.m_TargetY = round_to_int(CorrectionAim.y * 1000.0f);
		}
	}
	if(Input.m_TargetX == 0 && Input.m_TargetY == 0)
		Input.m_TargetX = 1;
}

void CControls::ApplyTeeAlignment(int Connection, CNetObj_PlayerInput &Input)
{
	Connection = std::clamp(Connection, 0, NUM_DUMMIES - 1);
	if(!g_Config.m_ClTeeAlignment || m_MacroPlaying || m_MacroPlaybackLive ||
		m_MacroRecording || m_FentBotActive || m_FentBotPlanningOnly)
		return;
	CGameWorld &World = m_MacroPracticeActive ? m_MacroPracticeWorld : GameClient()->m_PredictedWorld;
	const int LocalId = m_MacroPracticeActive ? m_MacroPracticeLocalId : GameClient()->m_aLocalIds[Connection];
	CCharacter *pLocal = World.GetCharacterById(LocalId);
	if(!pLocal || pLocal->m_FreezeTime > 0 || pLocal->Core()->m_DeepFrozen || pLocal->Core()->m_LiveFrozen)
		return;
	CCharacter *pTarget = nullptr;
	float BestDistance = 1100.0f;
	for(int ClientId = 0; ClientId < MAX_CLIENTS; ++ClientId)
	{
		if(ClientId == LocalId)
			continue;
		CCharacter *pCandidate = World.GetCharacterById(ClientId);
		if(!pCandidate || pCandidate->Core()->m_Super)
			continue;
		const float CandidateDistance = distance(pLocal->Core()->m_Pos, pCandidate->Core()->m_Pos);
		if(CandidateDistance < BestDistance)
		{
			BestDistance = CandidateDistance;
			pTarget = pCandidate;
		}
	}
	if(!pTarget)
		return;

	const CCharacterCore *pLocalCore = pLocal->Core();
	const CCharacterCore *pTargetCore = pTarget->Core();
	const float TickSpeed = (float)std::max(1, World.GameTickSpeed());
	const float HorizontalSpeed = std::max(1.0f, std::abs(pTargetCore->m_Vel.x) + 7.0f);
	const int Horizon = std::clamp(round_to_int(BestDistance / HorizontalSpeed / TickSpeed * 50.0f), 1, 8);
	const float Gravity = pTarget->GetTuning(pTarget->GetOverriddenTuneZone())->m_Gravity;
	const float Ticks = (float)Horizon;
	const vec2 PredictedTarget = pTargetCore->m_Pos + pTargetCore->m_Vel * Ticks +
		vec2(0.0f, Gravity * Ticks * (Ticks + 1.0f) * 0.5f);
	const float StandOff = pLocal->GetProximityRadius() + pTarget->GetProximityRadius() + 2.0f;
	vec2 Goal = PredictedTarget;
	if(g_Config.m_ClTeeAlignmentMode == 1)
		Goal.y += StandOff;
	else
	{
		const bool FallingFromAbove = pTargetCore->m_Pos.y < pLocalCore->m_Pos.y && pTargetCore->m_Vel.y > 0.1f;
		Goal.y += FallingFromAbove ? StandOff : -StandOff;
	}
	const vec2 Delta = Goal - pLocalCore->m_Pos;
	if(std::abs(Delta.x) > 12.0f)
		Input.m_Direction = Delta.x > 0.0f ? 1 : -1;
	else
		Input.m_Direction = 0;

	if(Delta.y < -18.0f && !(pLocalCore->m_Jumped & 1))
	{
		CCollision *pCollision = World.Collision();
		const vec2 JumpCheck = pLocalCore->m_Pos + vec2(0.0f, -CCharacterCore::PhysicalSize());
		if(!pCollision || !pCollision->TestBox(JumpCheck, CCharacterCore::PhysicalSizeVec2()))
			Input.m_Jump = 1;
	}
}

void CControls::ApplyPlayerShotAim(int Connection, CNetObj_PlayerInput &Input)
{
	Connection = std::clamp(Connection, 0, NUM_DUMMIES - 1);
	const bool FireHeld = (Input.m_Fire & 1) != 0;
	const bool FirePressed = FireHeld && !m_aShotAimPreviousFire[Connection];
	m_aShotAimPreviousFire[Connection] = FireHeld;
	if(!g_Config.m_ClAimPlayersOnFire || !FirePressed)
		return;

	CGameWorld &World = m_MacroPracticeActive ? m_MacroPracticeWorld : GameClient()->m_PredictedWorld;
	const int LocalId = m_MacroPracticeActive ? m_MacroPracticeLocalId : GameClient()->m_aLocalIds[Connection];
	CCharacter *pLocal = World.GetCharacterById(LocalId);
	if(!pLocal || pLocal->GetActiveWeapon() == WEAPON_HAMMER ||
		pLocal->GetActiveWeapon() == WEAPON_NINJA)
		return;
	const int Weapon = pLocal->GetActiveWeapon();
	if(Weapon < WEAPON_GUN || Weapon >= NUM_WEAPONS ||
		!pLocal->GetWeaponGot(Weapon) ||
		(!GameClient()->m_GameInfo.m_UnlimitedAmmo && pLocal->GetWeaponAmmo(Weapon) == 0))
		return;

	CCharacter *pBestTarget = nullptr;
	float BestScore = std::numeric_limits<float>::max();
	const int FreezeFilter = std::clamp(g_Config.m_ClAimPlayersFreezeFilter, 0, 2);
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
		const float Score = distance(pLocal->Core()->m_Pos, pCandidate->Core()->m_Pos);
		if(Score < BestScore)
		{
			BestScore = Score;
			pBestTarget = pCandidate;
		}
	}
	if(!pBestTarget)
		return;

	const float Distance = BestScore;
	const CTuningParams *pTuning = pLocal->GetTuning(pLocal->GetOverriddenTuneZone());
	float ProjectileSpeed = 0.0f;
	switch(Weapon)
	{
	case WEAPON_GUN: ProjectileSpeed = pTuning->m_GunSpeed; break;
	case WEAPON_SHOTGUN: ProjectileSpeed = pTuning->m_ShotgunSpeed; break;
	case WEAPON_GRENADE: ProjectileSpeed = pTuning->m_GrenadeSpeed; break;
	case WEAPON_LASER: ProjectileSpeed = std::numeric_limits<float>::max(); break;
	default: return;
	}
	const float FlightTicks = Weapon == WEAPON_LASER ? 0.0f :
		std::clamp(Distance / std::max(1.0f, ProjectileSpeed) * World.GameTickSpeed(), 0.0f, 12.0f);
	const CTuningParams *pTargetTuning = pBestTarget->GetTuning(pBestTarget->GetOverriddenTuneZone());
	const vec2 PredictedTarget = pBestTarget->Core()->m_Pos +
		pBestTarget->Core()->m_Vel * FlightTicks +
		vec2(0.0f, pTargetTuning->m_Gravity * FlightTicks * (FlightTicks + 1.0f) * 0.5f);
	const vec2 Aim = PredictedTarget - pLocal->Core()->m_Pos;
	Input.m_TargetX = round_to_int(Aim.x);
	Input.m_TargetY = round_to_int(Aim.y);
	if(Input.m_TargetX == 0 && Input.m_TargetY == 0)
		Input.m_TargetX = 1;
	m_aMousePos[Connection] = vec2((float)Input.m_TargetX, (float)Input.m_TargetY);
}

int CControls::SnapInput(int *pData)
{
	// update player state
	if(GameClient()->m_Chat.IsActive())
		m_aInputData[g_Config.m_ClDummy].m_PlayerFlags = PLAYERFLAG_CHATTING;
	else if(GameClient()->m_Menus.IsActive())
		m_aInputData[g_Config.m_ClDummy].m_PlayerFlags = PLAYERFLAG_IN_MENU;
	else
		m_aInputData[g_Config.m_ClDummy].m_PlayerFlags = PLAYERFLAG_PLAYING;

	// When the window is inactive, a looped macro must bypass the foreground
	// menu/chat freeze gate and keep sending its recorded inputs.
	if(m_MacroPlaybackLive && m_MacroPlaying && g_Config.m_ClMacroBackgroundPlayback &&
		!Kernel()->RequestInterface<IEngineGraphics>()->WindowActive())
		m_aInputData[g_Config.m_ClDummy].m_PlayerFlags = PLAYERFLAG_PLAYING;

	if(GameClient()->m_Scoreboard.IsActive())
		m_aInputData[g_Config.m_ClDummy].m_PlayerFlags |= PLAYERFLAG_SCOREBOARD;

	if(Client()->ServerCapAnyPlayerFlag() && GameClient()->m_Controls.m_aShowHookColl[g_Config.m_ClDummy])
		m_aInputData[g_Config.m_ClDummy].m_PlayerFlags |= PLAYERFLAG_AIM;

	if(Client()->ServerCapAnyPlayerFlag() && GameClient()->m_Camera.CamType() == CCamera::CAMTYPE_SPEC)
		m_aInputData[g_Config.m_ClDummy].m_PlayerFlags |= PLAYERFLAG_SPEC_CAM;

	switch(m_aMouseInputType[g_Config.m_ClDummy])
	{
	case CControls::EMouseInputType::AUTOMATED:
		m_aInputData[g_Config.m_ClDummy].m_PlayerFlags |= PLAYERFLAG_INPUT_ABSOLUTE;
		break;
	case CControls::EMouseInputType::ABSOLUTE:
		m_aInputData[g_Config.m_ClDummy].m_PlayerFlags |= PLAYERFLAG_INPUT_ABSOLUTE | PLAYERFLAG_INPUT_MANUAL;
		break;
	case CControls::EMouseInputType::RELATIVE:
		m_aInputData[g_Config.m_ClDummy].m_PlayerFlags |= PLAYERFLAG_INPUT_MANUAL;
		break;
	}

	// Isolated macro practice: inputs are consumed by a cloned prediction world.
	// Only neutral input is ever sent to the real server character.
	if(m_MacroPracticeActive)
	{
		// The private world advances from the normal client update loop.
		// SnapInput only sends neutral packets to both real server connections.
		const int Dummy = g_Config.m_ClDummy;
		CNetObj_PlayerInput ServerInput{};
		ServerInput.m_PlayerFlags = PLAYERFLAG_PLAYING;
		ServerInput.m_TargetX = 1;
		const bool SendNeutral = ServerInput.m_PlayerFlags != m_aLastData[Dummy].m_PlayerFlags ||
					 ServerInput.m_TargetX != m_aLastData[Dummy].m_TargetX ||
					 ServerInput.m_TargetY != m_aLastData[Dummy].m_TargetY ||
					 ServerInput.m_Fire != m_aLastData[Dummy].m_Fire ||
					 time_get() > m_LastSendTime + time_freq() / 25;
		m_aLastData[Dummy] = ServerInput;
		if(!SendNeutral)
			return 0;
		m_LastSendTime = time_get();
		mem_copy(pData, &ServerInput, sizeof(ServerInput));
		return sizeof(ServerInput);
	}

	CNetObj_PlayerInput InputToSend = m_aInputData[g_Config.m_ClDummy];
	bool Send = m_aLastData[g_Config.m_ClDummy].m_PlayerFlags != m_aInputData[g_Config.m_ClDummy].m_PlayerFlags;

	m_aLastData[g_Config.m_ClDummy].m_PlayerFlags = m_aInputData[g_Config.m_ClDummy].m_PlayerFlags;

	// we freeze the input if chat or menu is activated
	if(!(m_aInputData[g_Config.m_ClDummy].m_PlayerFlags & PLAYERFLAG_PLAYING))
	{
		if(!GameClient()->m_GameInfo.m_BugDDRaceInput)
			ResetInput(g_Config.m_ClDummy);

		mem_copy(pData, &m_aInputData[g_Config.m_ClDummy], sizeof(m_aInputData[0]));

		// set the target anyway though so that we can keep seeing our surroundings,
		// even if chat or menu are activated
		m_aInputData[g_Config.m_ClDummy].m_TargetX = (int)m_aMousePos[g_Config.m_ClDummy].x;
		m_aInputData[g_Config.m_ClDummy].m_TargetY = (int)m_aMousePos[g_Config.m_ClDummy].y;
		InputToSend = m_aInputData[g_Config.m_ClDummy];

		// send once a second just to be sure
		Send = Send || time_get() > m_LastSendTime + time_freq();
	}
	else
	{
		m_aInputData[g_Config.m_ClDummy].m_TargetX = (int)m_aMousePos[g_Config.m_ClDummy].x;
		m_aInputData[g_Config.m_ClDummy].m_TargetY = (int)m_aMousePos[g_Config.m_ClDummy].y;

		if(g_Config.m_ClSubTickAiming && m_aMousePosOnAction[g_Config.m_ClDummy] != vec2(0.0f, 0.0f))
		{
			m_aInputData[g_Config.m_ClDummy].m_TargetX = (int)m_aMousePosOnAction[g_Config.m_ClDummy].x;
			m_aInputData[g_Config.m_ClDummy].m_TargetY = (int)m_aMousePosOnAction[g_Config.m_ClDummy].y;
			m_aMousePosOnAction[g_Config.m_ClDummy] = vec2(0.0f, 0.0f);
		}

		if(!m_aInputData[g_Config.m_ClDummy].m_TargetX && !m_aInputData[g_Config.m_ClDummy].m_TargetY)
		{
			m_aInputData[g_Config.m_ClDummy].m_TargetX = 1;
			m_aMousePos[g_Config.m_ClDummy].x = 1;
		}

		// set direction
		m_aInputData[g_Config.m_ClDummy].m_Direction = 0;
		if(m_aInputDirectionLeft[g_Config.m_ClDummy] && !m_aInputDirectionRight[g_Config.m_ClDummy])
			m_aInputData[g_Config.m_ClDummy].m_Direction = -1;
		if(!m_aInputDirectionLeft[g_Config.m_ClDummy] && m_aInputDirectionRight[g_Config.m_ClDummy])
			m_aInputData[g_Config.m_ClDummy].m_Direction = 1;

		if(!m_MacroPlaybackLive)
		{
			ApplyHookAutomation(g_Config.m_ClDummy);
			ApplyEdgeAssist(g_Config.m_ClDummy);
			ApplyEdgeHook(g_Config.m_ClDummy);
		}

		const bool ProtectDummyTarget = ShouldSuppressDummyHammerHit();
		// dummy copy moves
		if(g_Config.m_ClDummyCopyMoves && !m_MacroPlaybackLive)
		{
			CNetObj_PlayerInput *pDummyInput = &GameClient()->m_DummyInput;

			// Don't copy any input to dummy when spectating others
			if(!GameClient()->m_Snap.m_SpecInfo.m_Active || GameClient()->m_Snap.m_SpecInfo.m_SpectatorId < 0)
			{
				pDummyInput->m_Direction = m_aInputData[g_Config.m_ClDummy].m_Direction;
				pDummyInput->m_Hook = m_aInputData[g_Config.m_ClDummy].m_Hook;
				pDummyInput->m_Jump = m_aInputData[g_Config.m_ClDummy].m_Jump;
				pDummyInput->m_PlayerFlags = m_aInputData[g_Config.m_ClDummy].m_PlayerFlags;
				pDummyInput->m_TargetX = m_aInputData[g_Config.m_ClDummy].m_TargetX;
				pDummyInput->m_TargetY = m_aInputData[g_Config.m_ClDummy].m_TargetY;
				pDummyInput->m_WantedWeapon = m_aInputData[g_Config.m_ClDummy].m_WantedWeapon;

				if(ProtectDummyTarget)
				{
					if(pDummyInput->m_Fire & 1)
						++pDummyInput->m_Fire;
					pDummyInput->m_Fire &= INPUT_STATE_MASK;
				}
				else if(!g_Config.m_ClDummyControl)
					pDummyInput->m_Fire += m_aInputData[g_Config.m_ClDummy].m_Fire - m_aLastData[g_Config.m_ClDummy].m_Fire;

				pDummyInput->m_NextWeapon += m_aInputData[g_Config.m_ClDummy].m_NextWeapon - m_aLastData[g_Config.m_ClDummy].m_NextWeapon;
				pDummyInput->m_PrevWeapon += m_aInputData[g_Config.m_ClDummy].m_PrevWeapon - m_aLastData[g_Config.m_ClDummy].m_PrevWeapon;
			}

			m_aInputData[!g_Config.m_ClDummy] = *pDummyInput;
		}

		if(g_Config.m_ClDummyControl && !m_MacroPlaybackLive)
		{
			CNetObj_PlayerInput *pDummyInput = &GameClient()->m_DummyInput;
			pDummyInput->m_Jump = g_Config.m_ClDummyJump;

			if(ProtectDummyTarget)
			{
				if(pDummyInput->m_Fire & 1)
					++pDummyInput->m_Fire;
				pDummyInput->m_Fire &= INPUT_STATE_MASK;
			}
			else if(g_Config.m_ClDummyFire)
				pDummyInput->m_Fire = g_Config.m_ClDummyFire;
			else if((pDummyInput->m_Fire & 1) != 0)
				pDummyInput->m_Fire++;

			pDummyInput->m_Hook = g_Config.m_ClDummyHook;
			m_aInputData[!g_Config.m_ClDummy] = *pDummyInput;
		}
		if(m_AutoTripleflyBindActive)
		{
			CNetObj_PlayerInput *pDummyInput = &GameClient()->m_DummyInput;
			if(m_aTripleflyTargetFound[g_Config.m_ClDummy])
			{
				pDummyInput->m_TargetX = m_aTripleflyAimX[g_Config.m_ClDummy];
				pDummyInput->m_TargetY = m_aTripleflyAimY[g_Config.m_ClDummy];
			}
			pDummyInput->m_Hook = (m_aTripleflyTargetFound[g_Config.m_ClDummy] && TripleflyHookActive()) ? 1 : 0;
			m_aInputData[!g_Config.m_ClDummy] = *pDummyInput;
		}
		// Check again after dummy-copy/control has produced this packet. This
		// catches a same-packet switch to hammer followed by a fire press.
		CNetObj_PlayerInput *pDummyInput = &GameClient()->m_DummyInput;
		const bool SuppressDummyHammer = ProtectDummyTarget || ShouldSuppressDummyHammerHit();
		// In dummy-target mode the player is the hammer user; the dummy is only the target.
		if(SuppressDummyHammer)
		{
			if(pDummyInput->m_Fire & 1)
				++pDummyInput->m_Fire;
			pDummyInput->m_Fire &= INPUT_STATE_MASK;
			GameClient()->m_DummyFire = 0;
			m_aInputData[!g_Config.m_ClDummy].m_Fire = pDummyInput->m_Fire;
		}

		// stress testing
		if(g_Config.m_DbgStress)
		{
			float t = Client()->LocalTime();
			mem_zero(&m_aInputData[g_Config.m_ClDummy], sizeof(m_aInputData[0]));

			m_aInputData[g_Config.m_ClDummy].m_Direction = ((int)t / 2) & 1;
			m_aInputData[g_Config.m_ClDummy].m_Jump = ((int)t);
			m_aInputData[g_Config.m_ClDummy].m_Fire = ((int)(t * 10));
			m_aInputData[g_Config.m_ClDummy].m_Hook = ((int)(t * 2)) & 1;
			m_aInputData[g_Config.m_ClDummy].m_WantedWeapon = ((int)t) % NUM_WEAPONS;
			m_aInputData[g_Config.m_ClDummy].m_TargetX = (int)(std::sin(t * 3) * 100.0f);
			m_aInputData[g_Config.m_ClDummy].m_TargetY = (int)(std::cos(t * 3) * 100.0f);
		}

		// Live playback is deliberately input-only: the server simulates its
		// own tee, weapons, pickups, freeze and map collisions as usual.
		const int MacroDummy = g_Config.m_ClDummy;
		if(m_MacroPlaybackLive && m_MacroPlaying && !m_MacroPlaybackStartPending &&
			!m_MacroPlaybackPaused && m_MacroHasCurrentFrame && MacroDummy == m_MacroPlaybackDummy)
		{
			ApplyMacroInputSampleAtTick(std::clamp((int)m_MacroPlaybackIndex - 1, 0, (int)m_vMacroFrames.size() - 1),
				m_MacroPlaybackElapsedTicks);
			CNetObj_PlayerInput MacroInput = m_MacroCurrentFrame.m_Input;
			MacroInput.m_PlayerFlags = m_aInputData[MacroDummy].m_PlayerFlags;
			const int RecordedWeapon = m_MacroCurrentFrame.m_Weapon;
			const int LocalClientId = GameClient()->m_aLocalIds[MacroDummy];
			// Rebase recorded transition counters before comparing them with the
			// last live packet. Comparing raw recorded counters against rebased
			// counters can make a real weapon change look like no change (or vice versa).
			MacroInput.m_Fire = (MacroInput.m_Fire + m_aMacroLiveFireOffset[MacroDummy]) & INPUT_STATE_MASK;
			MacroInput.m_NextWeapon = (MacroInput.m_NextWeapon + m_aMacroLiveNextWeaponOffset[MacroDummy]) & INPUT_STATE_MASK;
			MacroInput.m_PrevWeapon = (MacroInput.m_PrevWeapon + m_aMacroLivePrevWeaponOffset[MacroDummy]) & INPUT_STATE_MASK;
			const bool HasExplicitWeaponChange =
				MacroInput.m_WantedWeapon != 0 ||
				MacroInput.m_NextWeapon != m_aLastData[MacroDummy].m_NextWeapon ||
				MacroInput.m_PrevWeapon != m_aLastData[MacroDummy].m_PrevWeapon;
			const bool ValidRecordedWeapon = RecordedWeapon >= 0 && RecordedWeapon < NUM_WEAPONS;
			const bool RecordedWeaponHasAmmo = ValidRecordedWeapon && (!m_MacroCurrentFrame.m_HasWeaponInventoryState || m_MacroCurrentFrame.m_aWeaponAmmo[RecordedWeapon] != 0);
			if(ValidRecordedWeapon && LocalClientId >= 0 && LocalClientId < MAX_CLIENTS &&
				(!m_MacroCurrentFrame.m_HasWeaponInventoryState || m_MacroCurrentFrame.m_aWeaponGot[RecordedWeapon]) &&
				RecordedWeaponHasAmmo && !HasExplicitWeaponChange &&
				GameClient()->m_aClients[LocalClientId].m_Predicted.m_ActiveWeapon != RecordedWeapon)
			{
				// Recover a missed automatic weapon-state change only when this frame
				// has no explicit weapon command. Never override grenade/rocket switches.
				MacroInput.m_WantedWeapon = RecordedWeapon + 1;
			}

			if(m_aMacroManualDirectionActive[MacroDummy])
				MacroInput.m_Direction = m_aInputDirectionLeft[MacroDummy] == m_aInputDirectionRight[MacroDummy] ? 0 :
																   (m_aInputDirectionLeft[MacroDummy] ? -1 : 1);
			if(m_aMacroManualJumpActive[MacroDummy])
				MacroInput.m_Jump = m_aInputData[MacroDummy].m_Jump;
			if(m_aMacroManualHookActive[MacroDummy])
				MacroInput.m_Hook = m_aInputData[MacroDummy].m_Hook;
			if(m_aMacroManualAimActive[MacroDummy])
			{
				MacroInput.m_TargetX = (int)m_aMousePos[MacroDummy].x;
				MacroInput.m_TargetY = (int)m_aMousePos[MacroDummy].y;
			}
			// Automatic weapon pickup is only a fallback. Never let it overwrite
			// a weapon explicitly selected by the recorded macro frame.
			if(m_aMacroPickupWeaponOverride[MacroDummy] > 0)
			{
				if(MacroInput.m_WantedWeapon <= 0)
					MacroInput.m_WantedWeapon = m_aMacroPickupWeaponOverride[MacroDummy];
				m_aMacroPickupWeaponOverride[MacroDummy] = -1;
			}
			// A direct user override has the highest priority while the macro runs.
			if(m_aMacroPlaybackWeaponOverride[MacroDummy] > 0)
				MacroInput.m_WantedWeapon = m_aMacroPlaybackWeaponOverride[MacroDummy];

			m_aInputData[MacroDummy] = MacroInput;
		}

		// A live macro owns its complete recorded input stream. Other automation
		// must not replace a frame's movement, aim, weapon or fire packet.
		const bool LiveMacroOwnsInput = m_MacroPlaybackLive && m_MacroPlaying;
		if(!LiveMacroOwnsInput)
		{
			ApplyTeeAlignment(g_Config.m_ClDummy, m_aInputData[g_Config.m_ClDummy]);
			ApplyPlayerShotAim(g_Config.m_ClDummy, m_aInputData[g_Config.m_ClDummy]);
			ApplyAutoPassInput(g_Config.m_ClDummy);
		}
		else
			m_aShotAimPreviousFire[g_Config.m_ClDummy] = (InputToSend.m_Fire & 1) != 0;

		InputToSend = m_aInputData[g_Config.m_ClDummy];
		if(!LiveMacroOwnsInput)
		{
			// Automatic helpers remain available during normal play and practice,
			// but cannot hijack a live macro's recorded weapon or shot timing.
			const bool LaserUnfreezeOwnsInput = ApplyLaserUnfreezeInput(g_Config.m_ClDummy, InputToSend, false, &GameClient()->m_DummyInput);
			if(!LaserUnfreezeOwnsInput)
				ApplyAutoHammerInput(g_Config.m_ClDummy, InputToSend);
			m_aInputData[g_Config.m_ClDummy].m_Fire = InputToSend.m_Fire;
			m_aInputData[g_Config.m_ClDummy].m_WantedWeapon = InputToSend.m_WantedWeapon;
		}

		// Check the exact packet, including the one-tick automated laser aim.
		Send = Send || InputToSend.m_Direction != m_aLastData[g_Config.m_ClDummy].m_Direction;
		Send = Send || InputToSend.m_TargetX != m_aLastData[g_Config.m_ClDummy].m_TargetX;
		Send = Send || InputToSend.m_TargetY != m_aLastData[g_Config.m_ClDummy].m_TargetY;
		Send = Send || InputToSend.m_Jump != m_aLastData[g_Config.m_ClDummy].m_Jump;
		Send = Send || InputToSend.m_Fire != m_aLastData[g_Config.m_ClDummy].m_Fire;
		Send = Send || InputToSend.m_Hook != m_aLastData[g_Config.m_ClDummy].m_Hook;
		Send = Send || InputToSend.m_WantedWeapon != m_aLastData[g_Config.m_ClDummy].m_WantedWeapon;
		Send = Send || InputToSend.m_NextWeapon != m_aLastData[g_Config.m_ClDummy].m_NextWeapon;
		Send = Send || InputToSend.m_PrevWeapon != m_aLastData[g_Config.m_ClDummy].m_PrevWeapon;
		// Macro packet cadence is driven only by predicted server ticks.
		// The integer phase accumulator represents rate/50 of one packet per
		// server tick: 25 Hz sends every two ticks, 15 Hz uses a 3/3/4 pattern,
		// and every rate from 1 through 50 keeps its exact long-term frequency.
		// Input transitions still force an immediate packet below, so short
		// fire/hook/weapon edges are never delayed until the next keepalive.
		if(m_MacroPlaybackLive && m_MacroPlaying)
		{
			const int CurrentMacroTick = Client()->PredGameTick(g_Config.m_ClDummy);
			if(m_MacroPlaybackLastInputSendTick < 0 || CurrentMacroTick < m_MacroPlaybackLastInputSendTick)
			{
				// First use or a prediction-clock rebase: establish a new epoch
				// instead of interpreting a backwards tick as elapsed time.
				m_MacroPlaybackLastInputSendTick = CurrentMacroTick;
				m_MacroPlaybackSendAccumulator = 0;
			}
			else
			{
				const int TickDelta = CurrentMacroTick - m_MacroPlaybackLastInputSendTick;
				if(TickDelta > 0)
				{
					m_MacroPlaybackLastInputSendTick = CurrentMacroTick;
					const int MacroSendRate = std::clamp(m_MacroPlaybackRate, 1, (int)SERVER_TICK_SPEED);
					m_MacroPlaybackSendAccumulator += (int64_t)TickDelta * MacroSendRate;
					if(m_MacroPlaybackSendAccumulator >= SERVER_TICK_SPEED)
					{
						m_MacroPlaybackSendAccumulator -= SERVER_TICK_SPEED;
						Send = true;
					}
				}
			}
		}
		else
		{
			// Normal DDNet input keeps its original 25 Hz idle packet cadence.
			Send = Send || time_get() > m_LastSendTime + time_freq() / 25;
		}
		Send = Send || (GameClient()->m_Snap.m_pLocalCharacter && GameClient()->m_Snap.m_pLocalCharacter->m_Weapon == WEAPON_NINJA && (m_aInputData[g_Config.m_ClDummy].m_Direction || m_aInputData[g_Config.m_ClDummy].m_Jump || m_aInputData[g_Config.m_ClDummy].m_Hook));
	}

	// Keep the prediction marker at the point shown when the user fired.
	if((InputToSend.m_Fire & 1) &&
		!(m_aLastData[g_Config.m_ClDummy].m_Fire & 1))
	{
		CGameWorld &ShotWorld = m_MacroPracticeActive ? m_MacroPracticeWorld : GameClient()->m_PredictedWorld;
		const int ShooterId = GameClient()->m_aLocalIds[g_Config.m_ClDummy];
		if(CCharacter *pShooter = ShotWorld.GetCharacterById(ShooterId))
			RegisterMacroTrajectoryShot(ShotWorld, pShooter, InputToSend);
	}

	// Copy the current frame to the outgoing packet before preparing the next
	// macro frame. AdvanceMacroPlaybackAfterInput runs on every predicted server
	// tick, not once per rendered frame, so low FPS cannot desynchronize replay.
	m_aLastData[g_Config.m_ClDummy] = InputToSend;
	if(Send)
	{
		m_LastSendTime = time_get();
		mem_copy(pData, &InputToSend, sizeof(InputToSend));
	}
	AdvanceMacroPlaybackAfterInput();
	return Send ? sizeof(m_aInputData[0]) : 0;
}

bool CControls::MacroPlaybackUsesObserver() const
{
	if(!m_MacroPlaybackLive || !m_MacroPlaying)
		return false;
	if(m_MacroLiveFlyHeld || (m_MacroHasCurrentFrame && m_MacroCurrentFrame.m_SecondaryHasState))
		return true;
	if(m_vMacroFrames.empty())
		return false;
	const int NextFrameIndex = std::clamp((int)m_MacroPlaybackIndex, 0, (int)m_vMacroFrames.size() - 1);
	return m_vMacroFrames[NextFrameIndex].m_SecondaryHasState;
}

int CControls::SnapInputObserver(int *pData)
{
	CNetObj_PlayerInput ObserverInput{};
	ObserverInput.m_PlayerFlags = PLAYERFLAG_PLAYING;
	ObserverInput.m_TargetX = 1;
	const int ActiveConnection = std::clamp(m_MacroPlaybackDummy, 0, NUM_DUMMIES - 1);
	const int ObserverConnection = 1 - ActiveConnection;
	bool HasRecordedObserverInput = false;

	if(m_MacroPlaybackLive && m_MacroPlaying)
	{
		if(m_MacroLiveFlyHeld)
		{
			ObserverInput = m_aInputData[ObserverConnection];
		}
		else if(m_MacroHasCurrentFrame && m_MacroCurrentFrame.m_SecondaryHasState)
		{
			const int SecondaryConnection = MacroConnectionFromStoredClientId(m_MacroCurrentFrame.m_SecondaryClientId) ^
							(m_MacroPlaybackManualDummyOverride ? m_MacroPlaybackDummySwapOffset : 0);
			if(SecondaryConnection == ObserverConnection)
			{
				ObserverInput = m_MacroCurrentFrame.m_SecondaryInput;
				ObserverInput.m_Fire = (ObserverInput.m_Fire + m_aMacroLiveFireOffset[ObserverConnection]) & INPUT_STATE_MASK;
				ObserverInput.m_NextWeapon = (ObserverInput.m_NextWeapon + m_aMacroLiveNextWeaponOffset[ObserverConnection]) & INPUT_STATE_MASK;
				ObserverInput.m_PrevWeapon = (ObserverInput.m_PrevWeapon + m_aMacroLivePrevWeaponOffset[ObserverConnection]) & INPUT_STATE_MASK;
				HasRecordedObserverInput = true;
			}
		}

		if(!m_MacroLiveFlyHeld && !HasRecordedObserverInput)
		{
			ObserverInput = m_aLastData[ObserverConnection];
			ObserverInput.m_Direction = 0;
			ObserverInput.m_Jump = 0;
			ObserverInput.m_Hook = 0;
			ObserverInput.m_WantedWeapon = 0;
			if(ObserverInput.m_Fire & 1)
				++ObserverInput.m_Fire;
			if(ObserverInput.m_NextWeapon & 1)
				++ObserverInput.m_NextWeapon;
			if(ObserverInput.m_PrevWeapon & 1)
				++ObserverInput.m_PrevWeapon;
			ObserverInput.m_Fire &= INPUT_STATE_MASK;
			ObserverInput.m_NextWeapon &= INPUT_STATE_MASK;
			ObserverInput.m_PrevWeapon &= INPUT_STATE_MASK;
		}
	}
	else if(m_MacroPlaybackObserverReleasePending)
	{
		ObserverInput = m_aLastData[ObserverConnection];
		ObserverInput.m_PlayerFlags = PLAYERFLAG_PLAYING;
		ObserverInput.m_Direction = 0;
		ObserverInput.m_Jump = 0;
		ObserverInput.m_Hook = 0;
		ObserverInput.m_WantedWeapon = 0;
		if(ObserverInput.m_Fire & 1)
			++ObserverInput.m_Fire;
		if(ObserverInput.m_NextWeapon & 1)
			++ObserverInput.m_NextWeapon;
		if(ObserverInput.m_PrevWeapon & 1)
			++ObserverInput.m_PrevWeapon;
		ObserverInput.m_Fire &= INPUT_STATE_MASK;
		ObserverInput.m_NextWeapon &= INPUT_STATE_MASK;
		ObserverInput.m_PrevWeapon &= INPUT_STATE_MASK;
		m_MacroPlaybackObserverReleasePending = false;
	}

	ObserverInput.m_PlayerFlags = PLAYERFLAG_PLAYING;
	if(ObserverInput.m_TargetX == 0 && ObserverInput.m_TargetY == 0)
		ObserverInput.m_TargetX = 1;
	m_aLastData[ObserverConnection] = ObserverInput;
	m_aInputData[ObserverConnection] = ObserverInput;
	m_aMacroPlaybackConnectionUsed[ObserverConnection] = true;
	GameClient()->m_DummyInput = ObserverInput;
	mem_copy(pData, &ObserverInput, sizeof(ObserverInput));
	return sizeof(ObserverInput);
}

void CControls::AdvanceMacroPlaybackAfterInput()
{
	if(!m_MacroPlaybackLive || !m_MacroPlaying || Client()->State() != IClient::STATE_ONLINE)
		return;

	// Send a neutral release packet before the first frame of every run.
	if(m_MacroPlaybackLive && m_MacroPlaying && m_MacroPlaybackStartPending &&
		Client()->State() == IClient::STATE_ONLINE &&
		((!GameClient()->m_Chat.IsActive() && !GameClient()->m_Menus.IsActive()) ||
			(g_Config.m_ClMacroBackgroundPlayback && !Kernel()->RequestInterface<IEngineGraphics>()->WindowActive())))
	{
		const int ServerTick = Client()->PredGameTick(m_MacroPlaybackDummy);
		if(ServerTick > m_MacroPlaybackLastTick)
		{
			m_MacroPlaybackLastTick = ServerTick;
			m_MacroPlaybackStartPending = false;
			RebaseMacroPlaybackCounters(m_MacroPlaybackDummy, m_MacroStartFrameIndex - 1);
			RebaseMacroPlaybackCounters(1 - m_MacroPlaybackDummy, m_MacroStartFrameIndex - 1);
			m_aMacroPlaybackConnectionUsed[1 - m_MacroPlaybackDummy] = true;
			SendMacroFrame(m_MacroStartFrameIndex, EMacroFrameMode::STEP);
			m_MacroPlaybackIndex = (std::size_t)m_MacroStartFrameIndex + 1;
			m_MacroDisplayedTick = m_MacroStartFrameIndex + 1;
			m_MacroPracticeAccumulator = 0;
			m_MacroPracticePhysicsRemainder = 0;
		}
	}

	// Pace live input playback on the same local predicted clock used by the
	// 50 Hz game simulation, not on the slower snapshot-arrival clock.
	if(m_MacroPlaybackLive && m_MacroPlaying && !m_MacroPlaybackStartPending &&
		Client()->State() == IClient::STATE_ONLINE)
	{
		const int ServerTick = Client()->PredGameTick(m_MacroPlaybackDummy);
		if((GameClient()->m_Chat.IsActive() || GameClient()->m_Menus.IsActive()) &&
			!(g_Config.m_ClMacroBackgroundPlayback && !Kernel()->RequestInterface<IEngineGraphics>()->WindowActive()))
		{
			m_MacroPlaybackLastTick = ServerTick;
			m_MacroPracticeAccumulator = 0;
			m_MacroPracticePhysicsRemainder = 0;
		}
		else
		{
			if(m_MacroPlaybackLastTick < 0)
				m_MacroPlaybackLastTick = ServerTick;
			const int TickDelta = std::max(0, ServerTick - m_MacroPlaybackLastTick);
			if(TickDelta > 1)
				RecordMacroDiagnostic(3, TickDelta); // Carry timing debt; don't discard frames.
			if(TickDelta > 0)
			{
				m_MacroPlaybackLastTick = ServerTick;

				if(m_MacroStopAtTickArmed && m_MacroDisplayedTick >= g_Config.m_ClMacroStopTick)
				{
					GameClient()->Echo("Макрос остановлен на выбранном тике; управление возвращено обычному DDNet.");
					StopMacroRecording();
				}
				else if(m_MacroPlaybackSeekTargetIndex >= 0)
				{
					const int TargetIndex = std::clamp(m_MacroPlaybackSeekTargetIndex, 0, (int)m_vMacroFrames.size() - 1);
					m_MacroPlaybackSeekTargetIndex = -1;
					RebaseMacroPlaybackCounters(m_MacroPlaybackDummy, TargetIndex - 1);
					RebaseMacroPlaybackCounters(1 - m_MacroPlaybackDummy, TargetIndex - 1);
					SendMacroFrame(TargetIndex, m_MacroPlaybackPaused ? EMacroFrameMode::RESTORE_PAUSED : EMacroFrameMode::STEP);
					m_MacroPlaybackIndex = (std::size_t)TargetIndex + 1;
					m_MacroDisplayedTick = TargetIndex + 1;
					SeekMacroEventsToTick(MacroFrameTick(TargetIndex));
					m_MacroPracticeAccumulator = 0;
					m_MacroPracticePhysicsRemainder = 0;
				}
				else if(!m_MacroPlaybackPaused)
				{
					if(m_MacroRouteActive)
					{
						const int RouteClientId = GameClient()->m_aLocalIds[m_MacroPlaybackDummy];
						CCharacter *pRouteCharacter = GameClient()->m_PredictedWorld.GetCharacterById(RouteClientId);
						if(pRouteCharacter && CheckMacroRouteTeleport(pRouteCharacter->Core()->m_Pos))
							return;
					}
					m_MacroPracticeAccumulator +=
						(int64_t)TickDelta * std::clamp(m_MacroPlaybackRate, 1, (int)SERVER_TICK_SPEED);

					while(m_MacroPracticeAccumulator >= SERVER_TICK_SPEED && m_MacroPlaying && m_MacroPlaybackLive)
					{
						// Consume every elapsed source frame. Leaving one frame per
						// callback made a delayed SnapInput accumulate permanent lag.
						m_MacroPracticeAccumulator -= SERVER_TICK_SPEED;
						if(m_MacroPlaybackIndex >= m_vMacroFrames.size())
						{
							if(m_MacroRouteActive &&
								str_comp(m_aMacroRouteCurrent, m_aMacroRouteRoot) != 0 &&
								g_Config.m_ClMacroLoop)
							{
								char aRootMacro[96];
								str_copy(aRootMacro, m_aMacroRouteRoot);
								m_MacroRouteNextBranchIndex = 0;
								m_MacroRoutePreviousPosValid = false;
								m_MacroRoutePreviousConnection = -1;
								m_MacroRouteSwitching = true;
								if(!PlayMacro(aRootMacro))
								{
									m_MacroRouteSwitching = false;
									GameClient()->Echo("Не удалось вернуться к главному макросу маршрута.");
									StopMacroRecording();
								}
								return;
							}
							if(g_Config.m_ClMacroLoop && !m_vMacroFrames.empty())
							{
								if(m_MacroRouteActive && str_comp(m_aMacroRouteCurrent, m_aMacroRouteRoot) == 0)
								{
									m_MacroRouteNextBranchIndex = 0;
									m_MacroRoutePreviousPosValid = false;
									m_MacroRoutePreviousConnection = -1;
								}
								m_MacroPlaybackIndex = (std::size_t)std::clamp(m_MacroStartFrameIndex, 0, (int)m_vMacroFrames.size() - 1);
								SeekMacroEventsToTick(MacroFrameTick(m_MacroStartFrameIndex));
								RebaseMacroPlaybackCounters(m_MacroPlaybackDummy, (int)m_vMacroFrames.size() - 1);
								RebaseMacroPlaybackCounters(1 - m_MacroPlaybackDummy, (int)m_vMacroFrames.size() - 1);
							}
							else
							{
								// Finish through the same cleanup path as a manual stop.
								m_MacroPlaying = false;
								GameClient()->Echo("Макрос завершён. Управление возвращено в обычный DDNet.");
								StopMacroRecording();
							}
						}

						if(m_MacroPlaying && m_MacroPlaybackLive && m_MacroPlaybackIndex < m_vMacroFrames.size())
						{
							const int FrameIndex = (int)m_MacroPlaybackIndex;
							SendMacroFrame(FrameIndex, EMacroFrameMode::STEP);
							++m_MacroPlaybackIndex;
							m_MacroDisplayedTick = FrameIndex + 1;
						}
					}
				}
			}
		}
	}

	AdvanceMacroEvents(true);
}

void CControls::OnRender()
{
	if(Client()->State() != IClient::STATE_ONLINE && Client()->State() != IClient::STATE_DEMOPLAYBACK)
		return;

	if(m_MacroRewindHeld && !m_vMacroFrames.empty() &&
		(m_MacroPracticeActive || m_MacroPlaybackLive || m_MacroPlaybackHistoryAvailable) &&
		!GameClient()->m_Chat.IsActive() && !GameClient()->m_Menus.IsActive())
	{
		const int64_t Now = time_get();
		if(Now >= m_MacroRewindNextRepeat)
		{
			SeekMacro(-MacroSeekStep(), false, true);
			const int64_t HeldFor = Now - m_MacroRewindHeldSince;
			const int64_t RepeatDelay = HeldFor >= time_freq()     ? time_freq() / 16 :
						    HeldFor >= time_freq() / 2 ? time_freq() / 8 :
										 time_freq() / 4;
			m_MacroRewindNextRepeat = Now + RepeatDelay;
		}
	}

	if(g_Config.m_ClAutoswitchWeaponsOutOfAmmo && !GameClient()->m_GameInfo.m_UnlimitedAmmo && GameClient()->m_Snap.m_pLocalCharacter)
	{
		// Keep track of ammo count, we know weapon ammo only when we switch to that weapon, this is tracked on server and protocol does not track that
		m_aAmmoCount[std::max(0, GameClient()->m_Snap.m_pLocalCharacter->m_Weapon % NUM_WEAPONS)] = GameClient()->m_Snap.m_pLocalCharacter->m_AmmoCount;
		// Autoswitch weapon if we're out of ammo
		if(m_aInputData[g_Config.m_ClDummy].m_Fire % 2 != 0 &&
			GameClient()->m_Snap.m_pLocalCharacter->m_AmmoCount == 0 &&
			GameClient()->m_Snap.m_pLocalCharacter->m_Weapon != WEAPON_HAMMER &&
			GameClient()->m_Snap.m_pLocalCharacter->m_Weapon != WEAPON_NINJA)
		{
			int Weapon;
			for(Weapon = WEAPON_LASER; Weapon > WEAPON_GUN; Weapon--)
			{
				if(Weapon == GameClient()->m_Snap.m_pLocalCharacter->m_Weapon)
					continue;
				if(m_aAmmoCount[Weapon] > 0)
					break;
			}
			if(Weapon != GameClient()->m_Snap.m_pLocalCharacter->m_Weapon)
				m_aInputData[g_Config.m_ClDummy].m_WantedWeapon = Weapon + 1;
		}
	}

	// The camera and cursor follow the practice tee while the real server tee
	// remains translucent at its original position.
	const vec2 LocalCharacterPos = m_MacroPracticeActive ? MacroPracticePosition() : GameClient()->m_LocalCharacterPos;
	if(GameClient()->m_Snap.m_pGameInfoObj && !GameClient()->m_Snap.m_SpecInfo.m_Active)
	{
		// make sure to compensate for smooth dyncam to ensure the cursor stays still in world space if zoomed
		vec2 DyncamOffsetDelta = GameClient()->m_Camera.m_DyncamTargetCameraOffset - GameClient()->m_Camera.m_aDyncamCurrentCameraOffset[g_Config.m_ClDummy];
		float Zoom = GameClient()->m_Camera.m_Zoom;
		m_aTargetPos[g_Config.m_ClDummy] = LocalCharacterPos + m_aMousePos[g_Config.m_ClDummy] - DyncamOffsetDelta + DyncamOffsetDelta / Zoom;
	}
	else if(GameClient()->m_Snap.m_SpecInfo.m_Active && GameClient()->m_Snap.m_SpecInfo.m_UsePosition)
	{
		m_aTargetPos[g_Config.m_ClDummy] = GameClient()->m_Snap.m_SpecInfo.m_Position + m_aMousePos[g_Config.m_ClDummy];
	}
	else
	{
		m_aTargetPos[g_Config.m_ClDummy] = m_aMousePos[g_Config.m_ClDummy];
	}
}

void CControls::OnRenderBehindPlayers()
{
	if(Client()->State() != IClient::STATE_ONLINE && Client()->State() != IClient::STATE_DEMOPLAYBACK)
		return;
	// Projectile paths stay behind tee sprites; target highlighting is drawn in
	// OnRenderOverlay so the selected tee remains visible through its red frame.
	RenderMacroTrajectory();
}

void CControls::OnRenderHookRadius()
{
	if(Client()->State() != IClient::STATE_ONLINE && Client()->State() != IClient::STATE_DEMOPLAYBACK)
		return;
	if(g_Config.m_ClAutoHookShowRadius && Collision())
	{
		const int Dummy = std::clamp(g_Config.m_ClDummy, 0, NUM_DUMMIES - 1);
		const CCharacter *pPracticeLocal = nullptr;
		if(m_MacroPracticeActive)
			pPracticeLocal = m_MacroPracticeWorld.GetCharacterById(m_MacroPracticeLocalId);
		const CCharacter *pPredictedLocal = GameClient()->m_PredictedWorld.GetCharacterById(GameClient()->m_aLocalIds[Dummy]);
		if(pPracticeLocal || pPredictedLocal)
		{
			const CCharacterCore &LocalCore = pPracticeLocal ? *pPracticeLocal->Core() : *pPredictedLocal->Core();
			const vec2 Center = LocalCore.m_Pos;
			const float Radius = std::max(1.0f, static_cast<float>(LocalCore.m_Tuning.m_HookLength));
			const int SectorWidth = g_Config.m_ClAutoHookLegit ? 360 : std::clamp(g_Config.m_ClAutoHookAngle, 1, 360);
			const float HalfSector = SectorWidth * 0.5f;
			vec2 CurrentAim = m_aMousePos[Dummy];
			if(m_aAutoHookActive[Dummy] || m_aAutoHookFollowing[Dummy])
				CurrentAim = vec2((float)m_aInputData[Dummy].m_TargetX, (float)m_aInputData[Dummy].m_TargetY);
			if(length(CurrentAim) <= 1.0f)
				CurrentAim = vec2((float)m_aInputData[Dummy].m_TargetX, (float)m_aInputData[Dummy].m_TargetY);
			const float BaseAngle = length(CurrentAim) > 1.0f ? std::atan2(CurrentAim.y, CurrentAim.x) : 0.0f;
			std::vector<vec2> vArcPoints;
			vArcPoints.reserve(static_cast<size_t>(SectorWidth) + 1);
			for(int Step = 0; Step <= SectorWidth; ++Step)
			{
				const float OffsetDegrees = -HalfSector + Step;
				const float Angle = BaseAngle + OffsetDegrees * pi / 180.0f;
				const vec2 Direction(std::cos(Angle), std::sin(Angle));
				vArcPoints.push_back(Center + Direction * Radius);
			}

			std::vector<IGraphics::CFreeformItem> vSectorQuads;
			vSectorQuads.reserve(vArcPoints.size());
			for(size_t i = 1; i < vArcPoints.size(); ++i)
				vSectorQuads.emplace_back(Center, vArcPoints[i - 1], vArcPoints[i], Center);

			std::vector<IGraphics::CFreeformItem> vArcQuads;
			std::vector<IGraphics::CFreeformItem> vArcOutlineQuads;
			vArcQuads.reserve(vArcPoints.size() + 2);
			vArcOutlineQuads.reserve(vArcPoints.size() + 2);
			auto AddThickSegment = [&](vec2 From, vec2 To, float Width) {
				const vec2 Delta = To - From;
				const float Length = length(Delta);
				if(Length < 0.1f)
					return;
				const vec2 Normal(-Delta.y / Length, Delta.x / Length);
				const vec2 Offset = Normal * (Width * 0.5f);
				const vec2 OutlineOffset = Normal * ((Width + 3.2f) * 0.5f);
				vArcOutlineQuads.emplace_back(From + OutlineOffset, To + OutlineOffset,
					From - OutlineOffset, To - OutlineOffset);
				vArcQuads.emplace_back(From + Offset, To + Offset, From - Offset, To - Offset);
			};
			for(size_t i = 1; i < vArcPoints.size(); ++i)
				AddThickSegment(vArcPoints[i - 1], vArcPoints[i], 2.8f);
			if(!vArcPoints.empty())
			{
				AddThickSegment(Center, vArcPoints.front(), 1.8f);
				AddThickSegment(Center, vArcPoints.back(), 1.8f);
			}

			std::vector<IGraphics::CFreeformItem> vRoundCaps;
			auto AddRoundCap = [&](vec2 CapCenter) {
				constexpr int CapSegments = 10;
				constexpr float CapRadius = 2.8f;
				for(int Segment = 0; Segment < CapSegments; ++Segment)
				{
					const float Angle0 = 2.0f * pi * Segment / CapSegments;
					const float Angle1 = 2.0f * pi * (Segment + 1) / CapSegments;
					const vec2 Point0 = CapCenter + vec2(std::cos(Angle0), std::sin(Angle0)) * CapRadius;
					const vec2 Point1 = CapCenter + vec2(std::cos(Angle1), std::sin(Angle1)) * CapRadius;
					vRoundCaps.emplace_back(CapCenter, Point0, Point1, CapCenter);
				}
			};
			if(!vArcPoints.empty())
			{
				AddRoundCap(vArcPoints.front());
				AddRoundCap(vArcPoints.back());
			}

			Graphics()->TextureClear();
			Graphics()->QuadsBegin();
			Graphics()->SetColor(0.22f, 0.72f, 0.95f, 0.12f);
			if(!vSectorQuads.empty())
				Graphics()->QuadsDrawFreeform(vSectorQuads.data(), (int)vSectorQuads.size());
			Graphics()->SetColor(0.025f, 0.10f, 0.18f, 0.92f);
			if(!vArcOutlineQuads.empty())
				Graphics()->QuadsDrawFreeform(vArcOutlineQuads.data(), (int)vArcOutlineQuads.size());
			Graphics()->SetColor(0.40f, 0.86f, 1.0f, 0.92f);
			if(!vArcQuads.empty())
				Graphics()->QuadsDrawFreeform(vArcQuads.data(), (int)vArcQuads.size());
			Graphics()->SetColor(0.75f, 0.96f, 1.0f, 0.95f);
			if(!vRoundCaps.empty())
				Graphics()->QuadsDrawFreeform(vRoundCaps.data(), (int)vRoundCaps.size());
			Graphics()->QuadsEnd();
			Graphics()->SetColor(1.0f, 1.0f, 1.0f, 1.0f);
		}
	}
}

void CControls::OnRenderOverlay()
{
	if(Client()->State() != IClient::STATE_ONLINE && Client()->State() != IClient::STATE_DEMOPLAYBACK)
		return;

	// Show the nearest range-valid hook target whenever an auto-hook mode is
	// enabled. The passive preview never steers or fires; that only happens
	// while the physical hook input is held.
	if(g_Config.m_ClAutoHookTargetGlow)
	{
		std::vector<IGraphics::CFreeformItem> vGuide;
		std::vector<IGraphics::CFreeformItem> vOutline;
		auto AddThickSegment = [](std::vector<IGraphics::CFreeformItem> &vItems, vec2 From, vec2 To, float Width) {
			const vec2 Delta = To - From;
			const float SegmentLength = length(Delta);
			if(SegmentLength < 0.1f)
				return;
			const vec2 Normal(-Delta.y / SegmentLength, Delta.x / SegmentLength);
			const vec2 Offset = Normal * (Width * 0.5f);
			vItems.emplace_back(From + Offset, To + Offset, From - Offset, To - Offset);
		};
		auto AddRoundCorner = [&](vec2 Center, float Radius, float StartAngle, float EndAngle) {
			constexpr int Segments = 4;
			vec2 Previous = Center + vec2(std::cos(StartAngle), std::sin(StartAngle)) * Radius;
			for(int Segment = 1; Segment <= Segments; ++Segment)
			{
				const float Amount = (float)Segment / (float)Segments;
				const float Angle = StartAngle + (EndAngle - StartAngle) * Amount;
				const vec2 Next = Center + vec2(std::cos(Angle), std::sin(Angle)) * Radius;
				AddThickSegment(vOutline, Previous, Next, 2.2f);
				Previous = Next;
			}
		};
		for(int Dummy = 0; Dummy < NUM_DUMMIES; ++Dummy)
		{
			if(!m_aAutoHookCandidateVisible[Dummy] ||
				!(g_Config.m_ClAutoHook || g_Config.m_ClAutoHookLegit || m_AutoHookBindActive))
				continue;
			const int TargetId = m_aAutoHookCandidateClientId[Dummy];
			if(TargetId < 0 || TargetId >= MAX_CLIENTS)
				continue;
			CCharacter *pHooker = m_MacroPracticeActive ? m_MacroPracticeWorld.GetCharacterById(m_MacroPracticeLocalId) : GameClient()->m_PredictedWorld.GetCharacterById(GameClient()->m_aLocalIds[Dummy]);
			if(!pHooker || pHooker->Core()->m_HookState == HOOK_FLYING)
				continue;

			const vec2 From = pHooker->Core()->m_Pos;
			const vec2 Target = m_aAutoHookCandidatePosition[Dummy];
			const float HalfSize = 24.0f;
			const float CornerRadius = 5.0f;
			const vec2 TopLeft(Target.x - HalfSize, Target.y - HalfSize);
			const vec2 TopRight(Target.x + HalfSize, Target.y - HalfSize);
			const vec2 BottomRight(Target.x + HalfSize, Target.y + HalfSize);
			const vec2 BottomLeft(Target.x - HalfSize, Target.y + HalfSize);

			AddThickSegment(vGuide, From, Target, 1.6f);
			AddThickSegment(vOutline, TopLeft + vec2(CornerRadius, 0.0f), TopRight - vec2(CornerRadius, 0.0f), 2.2f);
			AddThickSegment(vOutline, TopRight + vec2(0.0f, CornerRadius), BottomRight - vec2(0.0f, CornerRadius), 2.2f);
			AddThickSegment(vOutline, BottomRight - vec2(CornerRadius, 0.0f), BottomLeft + vec2(CornerRadius, 0.0f), 2.2f);
			AddThickSegment(vOutline, BottomLeft - vec2(0.0f, CornerRadius), TopLeft + vec2(0.0f, CornerRadius), 2.2f);
			AddRoundCorner(TopLeft + vec2(CornerRadius, CornerRadius), CornerRadius, pi, 1.5f * pi);
			AddRoundCorner(TopRight + vec2(-CornerRadius, CornerRadius), CornerRadius, 1.5f * pi, 2.0f * pi);
			AddRoundCorner(BottomRight - vec2(CornerRadius, CornerRadius), CornerRadius, 0.0f, 0.5f * pi);
			AddRoundCorner(BottomLeft + vec2(CornerRadius, -CornerRadius), CornerRadius, 0.5f * pi, pi);
		}
		if(!vGuide.empty() || !vOutline.empty())
		{
			Graphics()->TextureClear();
			Graphics()->QuadsBegin();
			Graphics()->SetColor(1.0f, 0.025f, 0.045f, 0.72f);
			if(!vGuide.empty())
				Graphics()->QuadsDrawFreeform(vGuide.data(), (int)vGuide.size());
			Graphics()->SetColor(1.0f, 0.015f, 0.035f, 0.98f);
			if(!vOutline.empty())
				Graphics()->QuadsDrawFreeform(vOutline.data(), (int)vOutline.size());
			Graphics()->QuadsEnd();
			Graphics()->SetColor(1.0f, 1.0f, 1.0f, 1.0f);
		}
	}

	// Red glow marks the auto-pass destination under the cursor while picking,
	// and remains visible at the selected point after the click.
	if(m_AutoPassTargetPicking || m_AutoPassHasTarget)
	{
		const vec2 Target = m_AutoPassTargetPicking ? CursorWorldPos() : m_AutoPassTarget;
		const IGraphics::CQuadItem Glow(Target.x - 18.0f, Target.y - 18.0f, 36.0f, 36.0f);
		const IGraphics::CQuadItem Mid(Target.x - 10.0f, Target.y - 10.0f, 20.0f, 20.0f);
		const IGraphics::CQuadItem Core(Target.x - 3.0f, Target.y - 3.0f, 6.0f, 6.0f);
		const IGraphics::CQuadItem H(Target.x - 16.0f, Target.y - 1.0f, 32.0f, 2.0f);
		const IGraphics::CQuadItem V(Target.x - 1.0f, Target.y - 16.0f, 2.0f, 32.0f);
		Graphics()->TextureClear();
		Graphics()->QuadsBegin();
		Graphics()->SetColor(1.0f, 0.015f, 0.035f, 0.12f);
		Graphics()->QuadsDrawTL(&Glow, 1);
		Graphics()->SetColor(1.0f, 0.015f, 0.035f, 0.30f);
		Graphics()->QuadsDrawTL(&Mid, 1);
		Graphics()->SetColor(1.0f, 0.02f, 0.04f, 0.95f);
		Graphics()->QuadsDrawTL(&H, 1);
		Graphics()->QuadsDrawTL(&V, 1);
		Graphics()->QuadsDrawTL(&Core, 1);
		Graphics()->QuadsEnd();
		Graphics()->SetColor(1.0f, 1.0f, 1.0f, 1.0f);
	}

	// Optional auto-unfreeze preview. Lines are continuous; there are no
	// decorative green rings that obscure the target.
	if(g_Config.m_ClLaserUnfreezePreview)
	{
		for(int Connection = 0; Connection < NUM_DUMMIES; ++Connection)
		{
			if(!m_aLaserUnfreezePreviewActive[Connection])
				continue;

			const std::vector<vec2> &vPath = m_avLaserUnfreezePreviewPath[Connection];
			std::vector<IGraphics::CLineItem> vLaserLines;
			for(size_t i = 1; i < vPath.size(); ++i)
				vLaserLines.emplace_back(vPath[i - 1], vPath[i]);

			auto DrawThickSegments = [&](const std::vector<IGraphics::CLineItem> &vLines, const ColorRGBA &Color, float Width) {
				std::vector<IGraphics::CFreeformItem> vQuads;
				vQuads.reserve(vLines.size());
				for(const IGraphics::CLineItem &Line : vLines)
				{
					const vec2 From(Line.m_X0, Line.m_Y0);
					const vec2 To(Line.m_X1, Line.m_Y1);
					const vec2 Delta = To - From;
					const float Length = length(Delta);
					if(Length < 0.1f)
						continue;
					const vec2 Normal(-Delta.y / Length, Delta.x / Length);
					const vec2 Offset = Normal * (Width * 0.5f);
					vQuads.emplace_back(From + Offset, To + Offset, From - Offset, To - Offset);
				}
				if(vQuads.empty())
					return;
				Graphics()->TextureClear();
				Graphics()->QuadsBegin();
				Graphics()->SetColor(Color.r, Color.g, Color.b, Color.a);
				Graphics()->QuadsDrawFreeform(vQuads.data(), (int)vQuads.size());
				Graphics()->QuadsEnd();
				Graphics()->SetColor(1.0f, 1.0f, 1.0f, 1.0f);
			};
			// Green is the simulated laser route, including its bank shots.
			if(!vLaserLines.empty())
			{
				DrawThickSegments(vLaserLines, ColorRGBA(0.02f, 0.12f, 0.01f, 0.90f), 8.0f);
				DrawThickSegments(vLaserLines, ColorRGBA(0.28f, 1.0f, 0.12f, 0.96f), 4.6f);
				DrawThickSegments(vLaserLines, ColorRGBA(0.78f, 1.0f, 0.62f, 0.88f), 1.3f);
			}

			auto DrawMarker = [&](vec2 Center, const ColorRGBA &Color, float Size) {
				IGraphics::CQuadItem Outline[5] = {
					{Center.x - Size - 2.0f, Center.y - 1.0f, Size * 2.0f + 4.0f, 2.0f},
					{Center.x - 1.0f, Center.y - Size - 2.0f, 2.0f, Size * 2.0f + 4.0f},
					{Center.x - 3.0f, Center.y - 3.0f, 6.0f, 6.0f},
					{Center.x - Size - 2.0f, Center.y - Size - 2.0f, 4.0f, 4.0f},
					{Center.x + Size - 2.0f, Center.y + Size - 2.0f, 4.0f, 4.0f}};
				IGraphics::CQuadItem Mark[5] = {
					{Center.x - Size, Center.y - 0.65f, Size * 2.0f, 1.3f},
					{Center.x - 0.65f, Center.y - Size, 1.3f, Size * 2.0f},
					{Center.x - 2.0f, Center.y - 2.0f, 4.0f, 4.0f},
					{Center.x - Size, Center.y - Size, 2.0f, 2.0f},
					{Center.x + Size - 2.0f, Center.y + Size - 2.0f, 2.0f, 2.0f}};
				Graphics()->TextureClear();
				Graphics()->QuadsBegin();
				Graphics()->SetColor(0.015f, 0.025f, 0.04f, 0.95f);
				Graphics()->QuadsDrawTL(Outline, 5);
				Graphics()->SetColor(Color.r, Color.g, Color.b, Color.a);
				Graphics()->QuadsDrawTL(Mark, 5);
				Graphics()->QuadsEnd();
				Graphics()->SetColor(1.0f, 1.0f, 1.0f, 1.0f);
			};

			// Blue: exact laser muzzle origin. Yellow: predicted tee position
			// where the laser unfreezes it. Pink: current hook attachment point.
			if(vPath.size() > 1)
				DrawMarker(vPath.front(), ColorRGBA(0.10f, 0.70f, 1.0f, 0.98f), 7.0f);
			if(length(m_aLaserUnfreezePreviewEnd[Connection]) > 1.0f)
			{
				DrawMarker(m_aLaserUnfreezePreviewEnd[Connection],
					ColorRGBA(1.0f, 0.88f, 0.08f, 0.98f), 8.0f);
			}

			CCharacter *pShooter = nullptr;
			if(m_MacroPracticeActive)
				pShooter = m_MacroPracticeWorld.GetCharacterById(m_MacroPracticeLocalId);
			else
				pShooter = GameClient()->m_PredictedWorld.GetCharacterById(GameClient()->m_aLocalIds[Connection]);
			if(pShooter && pShooter->Core()->m_HookState == HOOK_GRABBED)
				DrawMarker(pShooter->Core()->m_HookPos, ColorRGBA(1.0f, 0.20f, 0.72f, 0.98f), 6.0f);
		}
	}

	// Draw the red tractor beam for every dragger that is currently pulling
	// either local tee. The line disappears when a wall or laser stopper blocks it.
	CGameWorld &DraggerWorld = m_MacroPracticeActive ? m_MacroPracticeWorld : GameClient()->m_PredictedWorld;
	if(DraggerWorld.Collision())
	{
		const int LocalId0 = GameClient()->m_aLocalIds[0];
		const int LocalId1 = GameClient()->m_aLocalIds[1];
		for(CEntity *pEntity = DraggerWorld.FindFirst(CGameWorld::ENTTYPE_DRAGGER);
			pEntity; pEntity = pEntity->TypeNext())
		{
			CDragger *pDragger = static_cast<CDragger *>(pEntity);
			const int TargetId = pDragger->GetTargetId();
			if(TargetId != LocalId0 && TargetId != LocalId1)
				continue;
			CCharacter *pTarget = DraggerWorld.GetCharacterById(TargetId);
			if(!pTarget || !pDragger->IsActiveForTeam(pTarget->Team()))
				continue;

			const vec2 DraggerPosition = pDragger->GetPosition();
			const vec2 TeePosition = pTarget->Core()->m_Pos;
			const vec2 PullVector = DraggerPosition - TeePosition;
			const float PullDistance = length(PullVector);
			if(PullDistance <= 28.0f)
				continue;
			const bool Blocked = pDragger->IgnoresWalls() ?
						     DraggerWorld.Collision()->IntersectNoLaserNoWalls(DraggerPosition, TeePosition, nullptr, nullptr) :
						     DraggerWorld.Collision()->IntersectNoLaser(DraggerPosition, TeePosition, nullptr, nullptr);
			if(Blocked)
				continue;

			const vec2 PullDirection = PullVector / PullDistance;
			const vec2 Side(-PullDirection.y, PullDirection.x);
			Graphics()->TextureClear();
			Graphics()->QuadsBegin();
			Graphics()->SetColor(1.0f, 0.025f, 0.025f, 0.95f);
			const int DotCount = std::clamp(round_to_int(PullDistance / 7.0f), 6, 120);
			for(int Dot = 0; Dot <= DotCount; ++Dot)
			{
				const vec2 Position = TeePosition + PullDirection * (PullDistance * Dot / DotCount);
				const float DotSize = (Dot == 0 || Dot == DotCount) ? 4.0f : 3.0f;
				IGraphics::CQuadItem BeamDot(Position.x - DotSize * 0.5f, Position.y - DotSize * 0.5f, DotSize, DotSize);
				Graphics()->QuadsDrawTL(&BeamDot, 1);
			}

			// Arrow at the tee points in the direction of the pull.
			const vec2 ArrowTip = TeePosition + PullDirection * 25.0f;
			for(int Arm = -1; Arm <= 1; Arm += 2)
			{
				const vec2 ArrowEnd = ArrowTip - PullDirection * 13.0f + Side * (Arm * 8.0f);
				const vec2 ArrowVector = ArrowEnd - ArrowTip;
				const float ArrowLength = length(ArrowVector);
				const vec2 ArrowDirection = ArrowVector / std::max(ArrowLength, 1.0f);
				for(int Dot = 0; Dot <= 5; ++Dot)
				{
					const vec2 Position = ArrowTip + ArrowDirection * (ArrowLength * Dot / 5.0f);
					IGraphics::CQuadItem ArrowDot(Position.x - 1.6f, Position.y - 1.6f, 3.2f, 3.2f);
					Graphics()->QuadsDrawTL(&ArrowDot, 1);
				}
			}
			Graphics()->QuadsEnd();
			Graphics()->SetColor(1.0f, 1.0f, 1.0f, 1.0f);
		}
	}

	const char *pDrawMapName = GameClient()->Map() ? GameClient()->Map()->BaseName() : "";
	if(str_comp_nocase(m_aVortDrawMapName, pDrawMapName) != 0)
	{
		m_vVortDrawSegments.clear();
		m_VortDrawStrokeActive = false;
		str_copy(m_aVortDrawMapName, pDrawMapName);
	}
	const int64_t DrawLifetimeSeconds = std::clamp(g_Config.m_ClVortDrawDuration, 1, 300);
	const int64_t ExpireBefore = time_get() - DrawLifetimeSeconds * time_freq();
	auto IsExpired = [ExpireBefore](const SVortDrawSegment &Segment) {
		return Segment.m_CreatedTime > 0 && Segment.m_CreatedTime <= ExpireBefore;
	};
	m_vVortDrawSegments.erase(std::remove_if(m_vVortDrawSegments.begin(), m_vVortDrawSegments.end(), IsExpired), m_vVortDrawSegments.end());
	if(!m_vVortDrawSegments.empty() || !m_vVortDrawCirclePreviewSegments.empty())
	{
		std::vector<IGraphics::CFreeformItem> vDrawQuads;
		std::vector<IGraphics::CFreeformItem> vDrawJoins;
		vDrawQuads.reserve(m_vVortDrawSegments.size() + m_vVortDrawCirclePreviewSegments.size());
		vDrawJoins.reserve((vDrawQuads.capacity() + 1) * 12);
		const float Width = std::clamp((float)g_Config.m_ClVortDrawWidth, 1.0f, 10.0f);
		const float HalfWidth = Width * 0.5f;
		const auto AddRoundJoin = [&](const vec2 &Center) {
			constexpr int BrushCircleSegments = 12;
			for(int Step = 0; Step < BrushCircleSegments; ++Step)
			{
				const float Angle0 = 2.0f * pi * Step / BrushCircleSegments;
				const float Angle1 = 2.0f * pi * (Step + 1) / BrushCircleSegments;
				const vec2 Point0 = Center + vec2(std::cos(Angle0), std::sin(Angle0)) * HalfWidth;
				const vec2 Point1 = Center + vec2(std::cos(Angle1), std::sin(Angle1)) * HalfWidth;
				// A degenerate fourth vertex turns the freeform quad into one
				// triangle, building a filled round cap without texture assets.
				vDrawJoins.emplace_back(Center, Point0, Point1, Point1);
			}
		};
		const auto AddStrokeSegments = [&](const std::vector<SVortDrawSegment> &vSegments) {
			for(size_t Index = 0; Index < vSegments.size(); ++Index)
			{
				const SVortDrawSegment &Segment = vSegments[Index];
				const vec2 Delta = Segment.m_To - Segment.m_From;
				const float SegmentLength = length(Delta);
				if(SegmentLength < 0.1f)
					continue;
				const vec2 Direction = Delta / SegmentLength;
				const vec2 Normal(-Direction.y, Direction.x);
				const vec2 Offset = Normal * HalfWidth;
				// Overlap adjacent segments so turns have no tiny triangular pinholes.
				const vec2 From = Segment.m_From - Direction * HalfWidth;
				const vec2 To = Segment.m_To + Direction * HalfWidth;
				vDrawQuads.emplace_back(From + Offset, To + Offset,
					From - Offset, To - Offset);
				AddRoundJoin(Segment.m_From);
				if(Index + 1 == vSegments.size())
					AddRoundJoin(Segment.m_To);
			}
		};
		AddStrokeSegments(m_vVortDrawSegments);
		AddStrokeSegments(m_vVortDrawCirclePreviewSegments);
		if(!vDrawQuads.empty())
		{
			const ColorRGBA DrawColor = color_cast<ColorRGBA>(ColorHSLA(g_Config.m_ClVortDrawColor, true));
			Graphics()->TextureClear();
			Graphics()->QuadsBegin();
			Graphics()->SetColor(DrawColor.r, DrawColor.g, DrawColor.b, DrawColor.a);
			Graphics()->QuadsDrawFreeform(vDrawQuads.data(), (int)vDrawQuads.size());
			if(!vDrawJoins.empty())
				Graphics()->QuadsDrawFreeform(vDrawJoins.data(), (int)vDrawJoins.size());
			Graphics()->QuadsEnd();
			Graphics()->SetColor(1.0f, 1.0f, 1.0f, 1.0f);
		}
	}

	if(m_FentBotPlanningOnly && m_vFentBotPlanningWaypoints.size() > 1)
	{
		static std::vector<IGraphics::CFreeformItem> vPlanningQuads;
		vPlanningQuads.clear();
		const size_t Count = m_vFentBotPlanningWaypoints.size();
		const size_t Stride = std::max<size_t>(1, (Count - 1 + 2047) / 2048);
		const size_t Required = std::min<size_t>(Count - 1, 2048);
		if(vPlanningQuads.capacity() < Required)
			vPlanningQuads.reserve(Required);
		for(size_t Index = Stride; Index < Count; Index += Stride)
		{
			const vec2 From = m_vFentBotPlanningWaypoints[Index - Stride];
			const vec2 To = m_vFentBotPlanningWaypoints[Index];
			const vec2 Delta = To - From;
			const float Length = length(Delta);
			if(Length < 0.1f)
				continue;
			const vec2 Offset(-Delta.y / Length, Delta.x / Length);
			const vec2 HalfWidth = Offset * 1.0f;
			vPlanningQuads.emplace_back(From + HalfWidth, To + HalfWidth, From - HalfWidth, To - HalfWidth);
		}
		if(!vPlanningQuads.empty())
		{
			Graphics()->TextureClear();
			Graphics()->QuadsBegin();
			Graphics()->SetColor(0.12f, 0.88f, 1.0f, 0.92f);
			Graphics()->QuadsDrawFreeform(vPlanningQuads.data(), (int)vPlanningQuads.size());
			Graphics()->QuadsEnd();
			Graphics()->SetColor(1.0f, 1.0f, 1.0f, 1.0f);
		}
	}

	if((g_Config.m_ClAutoPass || m_FentBotPlanningOnly || m_FentBotRouteReady) && m_vAutoPassGlobalWaypoints.size() > 1)
	{
		const size_t PointCount = m_vAutoPassGlobalWaypoints.size();
		if(PointCount < 2)
			return;
		const size_t Stride = std::max<size_t>(1, (PointCount - 1 + 1999) / 2000);
		std::vector<IGraphics::CLineItem> vGlobalLines;
		vGlobalLines.reserve(std::min<size_t>(PointCount, 2001));
		size_t PreviousIndex = 0;
		for(size_t Index = Stride; Index < PointCount; Index += Stride)
		{
			vGlobalLines.emplace_back(m_vAutoPassGlobalWaypoints[PreviousIndex],
				m_vAutoPassGlobalWaypoints[Index]);
			PreviousIndex = Index;
		}
		if(PreviousIndex != PointCount - 1)
			vGlobalLines.emplace_back(m_vAutoPassGlobalWaypoints[PreviousIndex],
				m_vAutoPassGlobalWaypoints.back());

		std::vector<IGraphics::CFreeformItem> vGlobalQuads;
		vGlobalQuads.reserve(vGlobalLines.size());
		for(const IGraphics::CLineItem &Line : vGlobalLines)
		{
			const vec2 From(Line.m_X0, Line.m_Y0);
			const vec2 To(Line.m_X1, Line.m_Y1);
			const vec2 Delta = To - From;
			const float SegmentLength = length(Delta);
			if(SegmentLength < 0.1f)
				continue;
			const vec2 Offset(-Delta.y / SegmentLength * 0.9f, Delta.x / SegmentLength * 0.9f);
			vGlobalQuads.emplace_back(From + Offset, To + Offset, From - Offset, To - Offset);
		}
		if(!vGlobalQuads.empty())
		{
			Graphics()->TextureClear();
			Graphics()->QuadsBegin();
			if(m_AutoPassNavPending || !m_AutoPassGlobalRouteComplete)
				Graphics()->SetColor(1.0f, 0.62f, 0.12f, 0.74f);
			else
				Graphics()->SetColor(0.18f, 0.74f, 1.0f, 0.52f);
			Graphics()->QuadsDrawFreeform(vGlobalQuads.data(), (int)vGlobalQuads.size());
			Graphics()->QuadsEnd();
			Graphics()->SetColor(1.0f, 1.0f, 1.0f, 1.0f);
		}
	}

	// The coarse global route is a planning guide. The shorter cyan path is the
	// locally simulated control segment that is currently ready to execute. It remains
	// visible while the tee follows the commands and is rebuilt after each
	// short segment when the actual position differs from the prediction.
	if((g_Config.m_ClAutoPass || m_FentBotPlanningOnly || m_FentBotRouteReady) && m_vAutoPassWaypoints.size() > 1)
	{
		std::vector<IGraphics::CLineItem> vRouteLines;
		vRouteLines.reserve(m_vAutoPassWaypoints.size() - 1);
		for(size_t i = 1; i < m_vAutoPassWaypoints.size(); ++i)
			vRouteLines.emplace_back(m_vAutoPassWaypoints[i - 1], m_vAutoPassWaypoints[i]);
		std::vector<IGraphics::CFreeformItem> vRouteQuads;
		vRouteQuads.reserve(vRouteLines.size());
		for(const IGraphics::CLineItem &Line : vRouteLines)
		{
			const vec2 From(Line.m_X0, Line.m_Y0);
			const vec2 To(Line.m_X1, Line.m_Y1);
			const vec2 Delta = To - From;
			const float Length = length(Delta);
			if(Length < 0.1f)
				continue;
			const vec2 Normal(-Delta.y / Length, Delta.x / Length);
			const vec2 Offset = Normal * 2.5f;
			vRouteQuads.emplace_back(From + Offset, To + Offset, From - Offset, To - Offset);
		}
		if(!vRouteQuads.empty())
		{
			Graphics()->TextureClear();
			Graphics()->QuadsBegin();
			if(m_AutoPassPreviewOnly && !m_AutoPassPreviewComplete)
				Graphics()->SetColor(1.0f, 0.62f, 0.12f, 0.88f);
			else
				Graphics()->SetColor(0.12f, 0.88f, 1.0f, 0.78f);
			Graphics()->QuadsDrawFreeform(vRouteQuads.data(), (int)vRouteQuads.size());
			Graphics()->QuadsEnd();
			Graphics()->SetColor(1.0f, 1.0f, 1.0f, 1.0f);
		}
	}
	RenderMacroHud();
}

void CControls::RenderMacroHud()
{
	if(!m_MacroPracticeActive && !m_MacroPlaybackLive)
		return;

	const CScreenRect PreviousScreen = Graphics()->GetScreen();
	const float ScreenWidth = Graphics()->ScreenWidth();
	const float ScreenHeight = Graphics()->ScreenHeight();
	Graphics()->MapScreenToSize(ScreenWidth, ScreenHeight);

	char aTickLabel[128];
	if(m_MacroRecording)
		str_format(aTickLabel, sizeof(aTickLabel), "%s  |  ТИК %d  |  %d ТИК/С",
			m_MacroRecordingPaused ? "ЗАПИСЬ ПАУЗА" : "ЗАПИСЬ",
			(int)m_vMacroFrames.size(), m_MacroRecordingRate);
	else if(m_MacroPlaying)
		str_format(aTickLabel, sizeof(aTickLabel), "%s  |  ТИК %d / %d  |  %d ТИК/С",
			m_MacroPlaybackPaused ? "МАКРОС ПАУЗА" : "МАКРОС",
			std::clamp(m_MacroDisplayedTick, 1, (int)m_vMacroFrames.size()),
			(int)m_vMacroFrames.size(), m_MacroPlaybackRate);
	else if(m_MacroPlaybackLive)
		str_format(aTickLabel, sizeof(aTickLabel), "МАКРОС ЗАВЕРШЁН  |  ТИК %d / %d  |  %d ТИК/С",
			std::clamp(m_MacroDisplayedTick, 1, (int)m_vMacroFrames.size()),
			(int)m_vMacroFrames.size(), m_MacroPlaybackRate);
	else
		str_format(aTickLabel, sizeof(aTickLabel), "FP-ТРЕНИРОВКА  |  ТИК %d  |  %d ТИК/С",
			m_MacroPracticeTick, MacroPracticeRate());

	const float BoxY = 76.0f;

	const char *pClientName = "VORT CLIENT";
	const float ClientFontSize = 15.0f;
	const float ClientWidth = TextRender()->TextWidth(ClientFontSize, pClientName);
	TextRender()->TextColor(0.55f, 0.9f, 1.0f, 1.0f);
	TextRender()->Text((ScreenWidth - ClientWidth) * 0.5f, BoxY + 7.0f, ClientFontSize, pClientName);

	const CCharacter *pCurrentPracticeCharacter = m_MacroPracticeActive ? m_MacroPracticeWorld.GetCharacterById(m_MacroPracticeLocalId) : nullptr;
	SMacroFrame DisplayFrame{};
	const SMacroFrame *pDisplayFrame = nullptr;
	if(m_MacroRecording && !m_vMacroFrames.empty())
		pDisplayFrame = &m_vMacroFrames.back();
	else if(m_MacroPlaying && !m_vMacroFrames.empty())
	{
		const int FrameIndex = std::clamp(m_MacroDisplayedTick - 1, 0, (int)m_vMacroFrames.size() - 1);
		pDisplayFrame = &m_vMacroFrames[FrameIndex];
	}
	else if(m_MacroHasCurrentFrame)
		pDisplayFrame = &m_MacroCurrentFrame;
	else if(m_MacroPracticeActive)
	{
		DisplayFrame.m_Input = m_MacroPracticeInput;
		if(pCurrentPracticeCharacter)
			DisplayFrame.m_Weapon = pCurrentPracticeCharacter->GetActiveWeapon();
		pDisplayFrame = &DisplayFrame;
	}

	// Use DDNet's normal weapon and jump icons, sourced from the current practice tee.
	if(pCurrentPracticeCharacter)
		GameClient()->m_Hud.RenderMacroPracticePlayerState(pCurrentPracticeCharacter);

	char aActionLabel[192];
	str_copy(aActionLabel, "ДЕЙСТВИЕ: ОЖИДАНИЕ");
	if(pDisplayFrame)
	{
		const CNetObj_PlayerInput &Input = pDisplayFrame->m_Input;
		const char *pDirection = "СТОЮ";
		if(Input.m_Direction < 0)
			pDirection = "ВЛЕВО";
		else if(Input.m_Direction > 0)
			pDirection = "ВПРАВО";
		const int Weapon = std::clamp(pDisplayFrame->m_Weapon, (int)WEAPON_HAMMER, (int)WEAPON_NINJA);
		const char *pWeapon = "ОРУЖИЕ";
		switch(Weapon)
		{
		case WEAPON_HAMMER: pWeapon = "МОЛОТ"; break;
		case WEAPON_GUN: pWeapon = "ПИСТОЛЕТ"; break;
		case WEAPON_SHOTGUN: pWeapon = "ДРОБОВИК"; break;
		case WEAPON_GRENADE: pWeapon = "ГРАНАТА"; break;
		case WEAPON_LASER: pWeapon = "ЛАЗЕР"; break;
		case WEAPON_NINJA: pWeapon = "НИНДЗЯ"; break;
		}
		str_format(aActionLabel, sizeof(aActionLabel), "ДЕЙСТВИЕ: %s | %s", pDirection, pWeapon);
		if(Input.m_Jump)
		{
			char aTemp[sizeof(aActionLabel)];
			str_copy(aTemp, aActionLabel);
			str_format(aActionLabel, sizeof(aActionLabel), "%s | ПРЫЖОК", aTemp);
		}
		if(Input.m_Hook)
		{
			char aTemp[sizeof(aActionLabel)];
			str_copy(aTemp, aActionLabel);
			str_format(aActionLabel, sizeof(aActionLabel), "%s | ХУК", aTemp);
		}
		if(Input.m_Fire & 1)
		{
			char aTemp[sizeof(aActionLabel)];
			str_copy(aTemp, aActionLabel);
			str_format(aActionLabel, sizeof(aActionLabel), "%s | ОГОНЬ", aTemp);
		}
	}

	char aTargetLabel[160];
	str_format(aTargetLabel, sizeof(aTargetLabel), "ПРИЦЕЛ: X %d  Y %d",
		pDisplayFrame ? pDisplayFrame->m_Input.m_TargetX : 0,
		pDisplayFrame ? pDisplayFrame->m_Input.m_TargetY : 0);
	if(pDisplayFrame && pDisplayFrame->m_Input.m_Hook)
	{
		if(pDisplayFrame->m_Core.m_HookedPlayer >= 0)
		{
			char aTemp[sizeof(aTargetLabel)];
			str_copy(aTemp, aTargetLabel);
			str_format(aTargetLabel, sizeof(aTargetLabel), "%s  |  ХУК: ТИИ %d",
				aTemp, pDisplayFrame->m_Core.m_HookedPlayer);
		}
		else
		{
			char aTemp[sizeof(aTargetLabel)];
			str_copy(aTemp, aTargetLabel);
			str_format(aTargetLabel, sizeof(aTargetLabel), "%s  |  ХУК: ЛЕТИТ / ПОВЕРХНОСТЬ", aTemp);
		}
	}

	const float FontSize = ScreenWidth < 700.0f ? 22.0f : 30.0f;
	const float Width = TextRender()->TextWidth(FontSize, aTickLabel);
	TextRender()->TextColor(1.0f, 1.0f, 1.0f, 1.0f);
	TextRender()->Text((ScreenWidth - Width) * 0.5f, BoxY + 34.0f, FontSize, aTickLabel);
	const float ActionFontSize = ScreenWidth < 700.0f ? 12.0f : 16.0f;
	const float ActionWidth = TextRender()->TextWidth(ActionFontSize, aActionLabel);
	TextRender()->TextColor(0.9f, 0.9f, 0.9f, 1.0f);
	TextRender()->Text((ScreenWidth - ActionWidth) * 0.5f, BoxY + 78.0f, ActionFontSize, aActionLabel);
	const float TargetFontSize = ScreenWidth < 700.0f ? 10.0f : 13.0f;
	const float TargetWidth = TextRender()->TextWidth(TargetFontSize, aTargetLabel);
	TextRender()->Text((ScreenWidth - TargetWidth) * 0.5f, BoxY + 108.0f, TargetFontSize, aTargetLabel);
	TextRender()->TextColor(TextRender()->DefaultTextColor());
	Graphics()->MapScreen(PreviousScreen);
}

void CControls::RegisterMacroTrajectoryShot(CGameWorld &World, CCharacter *pShooter, const CNetObj_PlayerInput &ShotInput)
{
	if(!pShooter)
		return;
	bool TrackSelfUnfreeze = false;
	for(int Connection = 0; Connection < NUM_DUMMIES; ++Connection)
		TrackSelfUnfreeze |= pShooter->GetActiveWeapon() == WEAPON_LASER && m_aLaserUnfreezeShotStartTick[Connection] == World.GameTick() && m_aLaserUnfreezeShotOwner[Connection] == pShooter->GetCid();
	const bool TrackTrajectoryVisuals = g_Config.m_ClMacroTrajectory || g_Config.m_ClMacroTrajectoryLine || g_Config.m_ClMacroTrajectoryTrickshots;
	if(!TrackSelfUnfreeze && !TrackTrajectoryVisuals)
		return;
	SMacroTrajectoryShot Shot;
	Shot.m_OwnerId = pShooter->GetCid();
	Shot.m_Weapon = pShooter->GetActiveWeapon();
	Shot.m_StartTick = World.GameTick();
	Shot.m_CreatedTime = time_get();
	Shot.m_ExpectedPosition = pShooter->Core()->m_Pos;
	for(const SMacroTrajectoryShot &Existing : m_vMacroTrajectoryShots)
	{
		if(!Existing.m_HasResult && Existing.m_OwnerId == Shot.m_OwnerId &&
			Existing.m_Weapon == Shot.m_Weapon && Existing.m_StartTick == Shot.m_StartTick)
			return;
	}

	const vec2 Aim(ShotInput.m_TargetX, ShotInput.m_TargetY);
	const float AimLength = length(Aim);
	const int64_t PreviewAge = Shot.m_CreatedTime - m_MacroTrajectoryLastUpdate;
	if(AimLength > 0.001f && m_vMacroTrajectory.size() >= 2 &&
		m_MacroTrajectoryClientId == pShooter->GetCid() &&
		m_MacroTrajectoryWeapon == pShooter->GetActiveWeapon() &&
		distance(pShooter->Core()->m_Pos, m_MacroTrajectoryLastOrigin) <= 6.0f &&
		dot(normalize(Aim), m_MacroTrajectoryLastAim) >= 0.995f &&
		PreviewAge >= 0 && PreviewAge <= time_freq() / 5)
	{
		Shot.m_ExpectedPosition = m_vMacroTrajectory.back();
		Shot.m_HasExpectedPosition = true;
	}
	m_vMacroTrajectoryShots.push_back(Shot);
	while(m_vMacroTrajectoryShots.size() > 12)
		m_vMacroTrajectoryShots.erase(m_vMacroTrajectoryShots.begin());
}

void CControls::OnMacroTrajectoryShotResolved(int OwnerId, int Weapon, int StartTick, bool Hit, vec2 Position)
{
	for(int Connection = 0; Connection < NUM_DUMMIES; ++Connection)
	{
		if(Weapon == WEAPON_LASER && m_aLaserUnfreezeShotStartTick[Connection] == StartTick &&
			m_aLaserUnfreezeShotOwner[Connection] == OwnerId)
		{
			// A laser can hit another tee and still report Hit=true. Count it as
			// an unfreeze only when the resolved impact is near the predicted self
			// position used by the verified copied-world probe.
			const bool HitSelf = Hit && distance(Position, m_aLaserUnfreezePreviewEnd[Connection]) <= 56.0f;
			m_aLaserUnfreezeShotStartTick[Connection] = -1;
			m_aLaserUnfreezeShotOwner[Connection] = -1;
			m_aLaserUnfreezeExitInputActive[Connection] = HitSelf;
			m_aLaserUnfreezeExitInputSafeTicks[Connection] = 0;
			m_aLaserUnfreezeExitLastSafeTick[Connection] = -1;
			m_aLaserUnfreezePreviewExpireTick[Connection] = 0;
			m_aLaserUnfreezePreviewActive[Connection] = false;
			m_aLaserUnfreezePreviewReady[Connection] = false;
			m_avLaserUnfreezePreviewPath[Connection].clear();
			m_avLaserUnfreezePredictedFallPath[Connection].clear();
			if(!HitSelf)
			{
				// Do not reuse an angle after a real miss or a hit on somebody else.
				m_aLaserUnfreezeCachedResult[Connection] = false;
				m_aLaserUnfreezeLastAimTick[Connection] = -1;
				m_aLaserUnfreezeLastFullSearchTick[Connection] = -1;
				m_aLaserUnfreezeCooldownUntil[Connection] = 0;
			}
		}
	}
	const int64_t Now = time_get();
	auto BestIt = m_vMacroTrajectoryShots.end();
	// Prediction and outgoing input may be a few ticks apart during server hitches.
	int BestTickDistance = 4;
	for(auto It = m_vMacroTrajectoryShots.begin(); It != m_vMacroTrajectoryShots.end(); ++It)
	{
		if(It->m_HasResult || It->m_OwnerId != OwnerId || It->m_Weapon != Weapon)
			continue;
		const int TickDistance = absolute(StartTick - It->m_StartTick);
		if(TickDistance <= BestTickDistance)
		{
			BestIt = It;
			BestTickDistance = TickDistance;
		}
	}
	if(BestIt != m_vMacroTrajectoryShots.end())
	{
		BestIt->m_HasResult = true;
		BestIt->m_Hit = Hit;
		BestIt->m_ActualPosition = Position;
		BestIt->m_ResolvedTime = Now;
	}
}

void CControls::RenderMacroTrajectory()
{
	if(!g_Config.m_ClMacroTrajectory && !g_Config.m_ClMacroTrajectoryLine && !g_Config.m_ClMacroTrajectoryTrickshots)
	{
		m_vMacroTrajectory.clear();
		m_vMacroTrajectoryTrickshotPoints.clear();
		m_vMacroTrajectoryDots.clear();
		m_vMacroTrajectoryDotsOutline.clear();
		m_vMacroTrajectoryShots.clear();
		m_MacroTrajectoryWeapon = -1;
		return;
	}

	const int Dummy = std::clamp(m_MacroPlaybackLive ? m_MacroPlaybackDummy : g_Config.m_ClDummy, 0, NUM_DUMMIES - 1);
	const int ClientId = GameClient()->m_aLocalIds[Dummy];
	CCharacter *pCharacter = m_MacroPracticeActive ?
					 m_MacroPracticeWorld.GetCharacterById(m_MacroPracticeLocalId) :
					 GameClient()->m_PredictedWorld.GetCharacterById(ClientId);

	const int64_t Now = time_get();
	const auto ShouldRemoveTrajectoryShot = [Now](const SMacroTrajectoryShot &Shot) {
		if(Shot.m_HasResult)
			return Shot.m_ResolvedTime <= 0 || Now - Shot.m_ResolvedTime > time_freq() / 2;
		return Shot.m_CreatedTime <= 0 || Now - Shot.m_CreatedTime > time_freq() * 15;
	};
	m_vMacroTrajectoryShots.erase(std::remove_if(m_vMacroTrajectoryShots.begin(), m_vMacroTrajectoryShots.end(), ShouldRemoveTrajectoryShot), m_vMacroTrajectoryShots.end());

	const int Weapon = pCharacter ? pCharacter->GetActiveWeapon() : -1;
	const bool IsBounceLaser = Weapon == WEAPON_LASER ||
				   (Weapon == WEAPON_SHOTGUN &&
					   (m_MacroPracticeActive ? m_MacroPracticeWorld.m_WorldConfig.m_IsDDRace : GameClient()->m_PredictedWorld.m_WorldConfig.m_IsDDRace));
	const bool IsProjectile = Weapon == WEAPON_GRENADE || Weapon == WEAPON_GUN ||
				  (Weapon == WEAPON_SHOTGUN && !IsBounceLaser);

	if(!pCharacter || (!IsProjectile && !IsBounceLaser))
	{
		// Keep and draw shot-result markers even when the active weapon cannot
		// produce a trajectory preview.
		m_vMacroTrajectory.clear();
		m_vMacroTrajectoryTrickshotPoints.clear();
		m_vMacroTrajectoryDots.clear();
		m_vMacroTrajectoryDotsOutline.clear();
		m_MacroTrajectoryWeapon = -1;
		m_MacroTrajectoryClientId = -1;
	}
	else
	{
		vec2 Aim = m_aMousePos[Dummy];
		if(m_MacroPlaying || m_MacroPlaybackLive)
		{
			const CNetObj_PlayerInput *pAimInput = &m_aInputData[Dummy];
			if(m_MacroPracticeActive && m_MacroHasCurrentFrame)
				pAimInput = &m_MacroCurrentFrame.m_Input;
			Aim = vec2(pAimInput->m_TargetX, pAimInput->m_TargetY);
		}
		if(length(Aim) < 0.001f)
			Aim = vec2(0.0f, -1.0f);
		const vec2 Direction = normalize(Aim);
		const vec2 Origin = pCharacter->Core()->m_Pos;
		const int TrajectoryClientId = pCharacter->GetCid();
		const bool NeedUpdate = Weapon != m_MacroTrajectoryWeapon ||
					TrajectoryClientId != m_MacroTrajectoryClientId ||
					distance(Origin, m_MacroTrajectoryLastOrigin) > 4.0f ||
					distance(Direction, m_MacroTrajectoryLastAim) > 0.02f ||
					Now - m_MacroTrajectoryLastUpdate >= time_freq() * 3 / SERVER_TICK_SPEED;
		if(NeedUpdate)
		{
			m_vMacroTrajectory.clear();
			m_vMacroTrajectoryTrickshotPoints.clear();
			m_vMacroTrajectoryDots.clear();
			m_vMacroTrajectoryDotsOutline.clear();
			m_MacroTrajectoryWeapon = Weapon;
			m_MacroTrajectoryClientId = TrajectoryClientId;
			m_MacroTrajectoryLastOrigin = Origin;
			m_MacroTrajectoryLastAim = Direction;
			m_MacroTrajectoryLastUpdate = Now;

			CGameWorld PreviewWorld;
			CGameWorld *pSourceWorld = m_MacroPracticeActive ? &m_MacroPracticeWorld : &GameClient()->m_PredictedWorld;
			std::vector<std::pair<CEntity *, CEntity *>> vOriginalEntityChildren;
			for(int Type = 0; Type < CGameWorld::NUM_ENTTYPES; ++Type)
				for(CEntity *pEntity = pSourceWorld->FindFirst(Type); pEntity; pEntity = pEntity->TypeNext())
					vOriginalEntityChildren.emplace_back(pEntity, pEntity->m_pChild);
			CGameWorld *pOriginalSourceChild = pSourceWorld->m_pChild;
			pSourceWorld->m_pChild = nullptr;
			PreviewWorld.CopyWorld(pSourceWorld);
			PreviewWorld.SetMacroTrajectoryShotCallback(nullptr, nullptr);
			pSourceWorld->m_pChild = pOriginalSourceChild;
			for(const auto &Entry : vOriginalEntityChildren)
				Entry.first->m_pChild = Entry.second;
			PreviewWorld.m_pParent = nullptr;
			PreviewWorld.m_pChild = nullptr;
			for(int Type = 0; Type < CGameWorld::NUM_ENTTYPES; ++Type)
				for(CEntity *pEntity = PreviewWorld.FindFirst(Type); pEntity; pEntity = pEntity->TypeNext())
				{
					pEntity->m_pParent = nullptr;
					pEntity->m_pChild = nullptr;
				}

			CCharacter *pPreviewCharacter = PreviewWorld.GetCharacterById(pCharacter->GetCid());
			if(pPreviewCharacter)
			{
				const vec2 SpawnPos = IsProjectile ? Origin + Direction * pPreviewCharacter->GetProximityRadius() * 0.75f : Origin;
				const int TuneZone = pPreviewCharacter->GetPureTuneZone();
				if(IsProjectile)
				{
					float ProjectileLifetime = PreviewWorld.GetTuning(TuneZone)->m_GunLifetime;
					if(Weapon == WEAPON_GRENADE)
						ProjectileLifetime = PreviewWorld.GetTuning(TuneZone)->m_GrenadeLifetime;
					else if(Weapon == WEAPON_SHOTGUN)
						ProjectileLifetime = PreviewWorld.GetTuning(TuneZone)->m_ShotgunLifetime;
					const int Lifetime = std::clamp((int)(ProjectileLifetime * (float)SERVER_TICK_SPEED), 1, 250);
					CProjectile *pProjectile = new CProjectile(
						&PreviewWorld, Weapon, pPreviewCharacter->GetCid(), SpawnPos, Direction, Lifetime,
						false, Weapon == WEAPON_GRENADE, Weapon == WEAPON_GRENADE ? SOUND_GRENADE_EXPLODE : -1);
					m_vMacroTrajectory.push_back(SpawnPos);
					if(pProjectile)
					{
						int LastProjectileStartTick = pProjectile->GetStartTick();
						for(int Tick = 0; Tick < Lifetime; ++Tick)
						{
							++PreviewWorld.m_GameTick;
							pProjectile->Tick();
							const float Time = (PreviewWorld.GameTick() - pProjectile->GetStartTick()) / (float)SERVER_TICK_SPEED;
							const vec2 ProjectilePosition = pProjectile->GetPos(Time);
							m_vMacroTrajectory.push_back(ProjectilePosition);
							if(pProjectile->GetStartTick() != LastProjectileStartTick)
							{
								// Mark each projectile ricochet independently from the final hit marker.
								m_vMacroTrajectoryTrickshotPoints.push_back(ProjectilePosition);
								LastProjectileStartTick = pProjectile->GetStartTick();
							}
							if(!pProjectile->IsActive())
								break;
						}
					}
				}
				else if(IsBounceLaser)
				{
					const float LaserReach = PreviewWorld.GetTuning(TuneZone)->m_LaserReach;
					CLaser *pLaser = new CLaser(&PreviewWorld, SpawnPos, Direction, LaserReach, pPreviewCharacter->GetCid(), Weapon);
					if(pLaser)
					{
						m_vMacroTrajectory.push_back(pLaser->GetFrom());
						m_vMacroTrajectory.push_back(pLaser->m_Pos);
						if(pLaser->IsActive() && distance(pLaser->GetFrom(), pLaser->m_Pos) > 0.1f)
							m_vMacroTrajectoryTrickshotPoints.push_back(pLaser->m_Pos);
						int LastEvalTick = pLaser->GetEvalTick();
						for(int Tick = 0; Tick < 500 && pLaser->IsActive(); ++Tick)
						{
							++PreviewWorld.m_GameTick;
							pLaser->Tick();
							if(pLaser->GetEvalTick() != LastEvalTick)
							{
								m_vMacroTrajectory.push_back(pLaser->GetFrom());
								m_vMacroTrajectory.push_back(pLaser->m_Pos);
								if(pLaser->IsActive())
									m_vMacroTrajectoryTrickshotPoints.push_back(pLaser->m_Pos);
								LastEvalTick = pLaser->GetEvalTick();
							}
						}
					}
				}
			}
		}
	}

	auto AddCrosshair = [](auto &vMarks, const vec2 &Center, float Size, float Thickness, float Gap) {
		const float HalfThickness = Thickness * 0.5f;
		vMarks.emplace_back(Center.x - Size, Center.y - HalfThickness, Size - Gap, Thickness);
		vMarks.emplace_back(Center.x + Gap, Center.y - HalfThickness, Size - Gap, Thickness);
		vMarks.emplace_back(Center.x - HalfThickness, Center.y - Size, Thickness, Size - Gap);
		vMarks.emplace_back(Center.x - HalfThickness, Center.y + Gap, Thickness, Size - Gap);
		vMarks.emplace_back(Center.x - 1.5f, Center.y - 1.5f, 3.0f, 3.0f);
	};

	// Draw a narrow cyan ribbon with a dark outline for contrast at every zoom.
	if(g_Config.m_ClMacroTrajectoryLine && m_vMacroTrajectory.size() >= 2)
	{
		std::vector<IGraphics::CFreeformItem> vTrajectoryGlow;
		std::vector<IGraphics::CFreeformItem> vTrajectoryOutline;
		std::vector<IGraphics::CFreeformItem> vTrajectoryQuads;
		std::vector<IGraphics::CFreeformItem> vTrajectoryCore;
		vTrajectoryGlow.reserve(m_vMacroTrajectory.size() - 1);
		vTrajectoryOutline.reserve(m_vMacroTrajectory.size() - 1);
		vTrajectoryQuads.reserve(m_vMacroTrajectory.size() - 1);
		vTrajectoryCore.reserve(m_vMacroTrajectory.size() - 1);
		constexpr float TrajectoryGlowWidth = 13.0f;
		constexpr float TrajectoryOutlineWidth = 8.2f;
		constexpr float TrajectoryWidth = 4.8f;
		constexpr float TrajectoryCoreWidth = 1.35f;
		const float HalfWidth = TrajectoryWidth * 0.5f;
		for(size_t i = 1; i < m_vMacroTrajectory.size(); ++i)
		{
			const vec2 From = m_vMacroTrajectory[i - 1];
			const vec2 To = m_vMacroTrajectory[i];
			const vec2 Delta = To - From;
			const float SegmentLength = length(Delta);
			if(SegmentLength < 0.1f)
				continue;
			const vec2 Normal(-Delta.y / SegmentLength, Delta.x / SegmentLength);
			const vec2 Offset = Normal * HalfWidth;
			const vec2 OutlineOffset = Normal * (TrajectoryOutlineWidth * 0.5f);
			const vec2 GlowOffset = Normal * (TrajectoryGlowWidth * 0.5f);
			const vec2 CoreOffset = Normal * (TrajectoryCoreWidth * 0.5f);
			vTrajectoryQuads.emplace_back(From + Offset, To + Offset, From - Offset, To - Offset);
			vTrajectoryOutline.emplace_back(From + OutlineOffset, To + OutlineOffset, From - OutlineOffset, To - OutlineOffset);
			vTrajectoryGlow.emplace_back(From + GlowOffset, To + GlowOffset, From - GlowOffset, To - GlowOffset);
			vTrajectoryCore.emplace_back(From + CoreOffset, To + CoreOffset, From - CoreOffset, To - CoreOffset);
		}
		if(!vTrajectoryQuads.empty())
		{
			Graphics()->TextureClear();
			Graphics()->QuadsBegin();
			Graphics()->SetColor(0.0f, 0.32f, 0.95f, 0.22f);
			Graphics()->QuadsDrawFreeform(vTrajectoryGlow.data(), (int)vTrajectoryGlow.size());
			Graphics()->SetColor(0.015f, 0.055f, 0.18f, 0.94f);
			Graphics()->QuadsDrawFreeform(vTrajectoryOutline.data(), (int)vTrajectoryOutline.size());
			Graphics()->SetColor(0.015f, 0.70f, 1.0f, 0.98f);
			Graphics()->QuadsDrawFreeform(vTrajectoryQuads.data(), (int)vTrajectoryQuads.size());
			Graphics()->SetColor(0.78f, 0.98f, 1.0f, 0.82f);
			Graphics()->QuadsDrawFreeform(vTrajectoryCore.data(), (int)vTrajectoryCore.size());
			Graphics()->QuadsEnd();
		}
	}

	// Small crosshairs mark real ricochet points without decorative rings.
	if(g_Config.m_ClMacroTrajectoryTrickshots && !m_vMacroTrajectoryTrickshotPoints.empty())
	{
		std::vector<IGraphics::CQuadItem> vBounceOutline;
		std::vector<IGraphics::CQuadItem> vBounceMarks;
		for(const vec2 &Point : m_vMacroTrajectoryTrickshotPoints)
		{
			AddCrosshair(vBounceOutline, Point, 7.0f, 4.0f, 2.5f);
			AddCrosshair(vBounceMarks, Point, 6.0f, 1.8f, 2.5f);
		}
		Graphics()->TextureClear();
		Graphics()->QuadsBegin();
		if(!vBounceOutline.empty())
		{
			Graphics()->SetColor(0.005f, 0.006f, 0.012f, 1.0f);
			Graphics()->QuadsDrawTL(vBounceOutline.data(), vBounceOutline.size());
		}
		if(!vBounceMarks.empty())
		{
			Graphics()->SetColor(0.78f, 0.62f, 1.0f, 1.0f);
			Graphics()->QuadsDrawTL(vBounceMarks.data(), vBounceMarks.size());
		}
		Graphics()->QuadsEnd();
	}

	// Show only a simulated endpoint or a confirmed game-world collision position.
	if(g_Config.m_ClMacroTrajectory && !m_vMacroTrajectoryShots.empty())
	{
		std::vector<IGraphics::CQuadItem> vMarkerOutline;
		std::vector<IGraphics::CQuadItem> vHitMarkers;
		std::vector<IGraphics::CQuadItem> vMissMarkers;
		std::vector<IGraphics::CQuadItem> vPendingMarkers;
		for(const SMacroTrajectoryShot &Shot : m_vMacroTrajectoryShots)
		{
			if(!Shot.m_HasResult && !Shot.m_HasExpectedPosition)
				continue;
			const vec2 Position = Shot.m_HasResult ? Shot.m_ActualPosition : Shot.m_ExpectedPosition;
			AddCrosshair(vMarkerOutline, Position, 9.0f, 4.0f, 3.0f);
			if(Shot.m_HasResult && Shot.m_Hit)
				AddCrosshair(vHitMarkers, Position, 8.0f, 2.0f, 3.0f);
			else if(Shot.m_HasResult)
				AddCrosshair(vMissMarkers, Position, 8.0f, 2.0f, 3.0f);
			else
				AddCrosshair(vPendingMarkers, Position, 6.0f, 1.7f, 2.5f);
		}
		Graphics()->TextureClear();
		Graphics()->QuadsBegin();
		if(!vMarkerOutline.empty())
		{
			Graphics()->SetColor(0.004f, 0.006f, 0.012f, 0.95f);
			Graphics()->QuadsDrawTL(vMarkerOutline.data(), vMarkerOutline.size());
		}
		if(!vHitMarkers.empty())
		{
			Graphics()->SetColor(0.14f, 0.88f, 0.36f, 1.0f);
			Graphics()->QuadsDrawTL(vHitMarkers.data(), vHitMarkers.size());
		}
		if(!vMissMarkers.empty())
		{
			Graphics()->SetColor(0.94f, 0.16f, 0.18f, 1.0f);
			Graphics()->QuadsDrawTL(vMissMarkers.data(), vMissMarkers.size());
		}
		if(!vPendingMarkers.empty())
		{
			Graphics()->SetColor(1.0f, 0.72f, 0.14f, 1.0f);
			Graphics()->QuadsDrawTL(vPendingMarkers.data(), vPendingMarkers.size());
		}
		Graphics()->QuadsEnd();
	}

	Graphics()->SetColor(1.0f, 1.0f, 1.0f, 1.0f);
}

bool CControls::OnCursorMove(float x, float y, IInput::ECursorType CursorType)
{
	if(GameClient()->IsWorldPaused())
		return false;

	const int Dummy = m_MacroPlaybackLive ? m_MacroPlaybackDummy : g_Config.m_ClDummy;

	// During active playback the recorded per-tick target owns the cursor.
	// Pausing restores manual mouse movement until playback resumes.
	if(m_MacroPlaying && !m_MacroPlaybackPaused)
		return true;

	if(CursorType == IInput::CURSOR_JOYSTICK && g_Config.m_InpControllerAbsolute && GameClient()->m_Snap.m_pGameInfoObj && !GameClient()->m_Snap.m_SpecInfo.m_Active)
	{
		vec2 AbsoluteDirection;
		if(Input()->GetActiveJoystick()->Absolute(&AbsoluteDirection.x, &AbsoluteDirection.y))
		{
			m_aMousePos[Dummy] = AbsoluteDirection * GetMaxMouseDistance();
			GameClient()->m_Controls.m_aMouseInputType[Dummy] = CControls::EMouseInputType::ABSOLUTE;
		}
		return true;
	}

	float Factor = 1.0f;
	if(m_MacroPracticeActive && m_MacroRecording && CursorType == IInput::CURSOR_MOUSE)
		Factor = g_Config.m_ClMacroMouseSens / 100.0f;
	else if(g_Config.m_ClDyncam && g_Config.m_ClDyncamMousesens)
	{
		Factor = g_Config.m_ClDyncamMousesens / 100.0f;
	}
	else
	{
		switch(CursorType)
		{
		case IInput::CURSOR_MOUSE:
			Factor = g_Config.m_InpMousesens / 100.0f;
			break;
		case IInput::CURSOR_JOYSTICK:
			Factor = g_Config.m_InpControllerSens / 100.0f;
			break;
		default:
			dbg_assert_failed("CControls::OnCursorMove CursorType %d", (int)CursorType);
		}
	}

	if(GameClient()->m_Snap.m_SpecInfo.m_Active && GameClient()->m_Snap.m_SpecInfo.m_SpectatorId < 0)
		Factor *= GameClient()->m_Camera.m_Zoom;

	m_aMousePos[Dummy] += vec2(x, y) * Factor;
	GameClient()->m_Controls.m_aMouseInputType[Dummy] = CControls::EMouseInputType::RELATIVE;
	ClampMousePos();
	if(m_VortDrawStrokeActive && (g_Config.m_ClVortDraw || g_Config.m_ClAutoPassGuidePath))
	{
		const vec2 DrawPosition = VortDrawCursorWorld(Dummy);
		const vec2 Delta = DrawPosition - m_VortDrawLastPosition;
		const float SegmentLength = length(Delta);
		if(SegmentLength >= 0.5f)
		{
			const int64_t CreatedTime = g_Config.m_ClVortDrawFadeAfterRelease ? 0 : time_get();
			const float BrushSpacing = std::clamp((float)g_Config.m_ClVortDrawWidth * 0.45f, 1.5f, 4.0f);
			const int Intervals = std::max(1, (int)std::ceil(SegmentLength / BrushSpacing));
			vec2 PreviousPosition = m_VortDrawLastPosition;
			for(int Step = 1; Step <= Intervals; ++Step)
			{
				const vec2 Current = m_VortDrawLastPosition + Delta * ((float)Step / (float)Intervals);
				m_vVortDrawSegments.push_back({PreviousPosition, Current, CreatedTime});
				PreviousPosition = Current;
			}
			if(g_Config.m_ClAutoPassGuidePath &&
				str_comp_nocase(m_aAutoPassGuideMapName, GameClient()->Map() ? GameClient()->Map()->BaseName() : "") == 0)
			{
				const int GuideIntervals = std::max(1, (int)std::ceil(SegmentLength / 24.0f));
				for(int Step = 1; Step <= GuideIntervals; ++Step)
				{
					const vec2 Candidate = m_VortDrawLastPosition + Delta * ((float)Step / (float)GuideIntervals);
					const size_t Count = m_vAutoPassGuideWaypoints.size();
					if(Count >= 2)
					{
						const vec2 A = m_vAutoPassGuideWaypoints[Count - 2];
						const vec2 B = m_vAutoPassGuideWaypoints[Count - 1];
						const vec2 AB = B - A;
						const float LengthSquared = dot(AB, AB);
						if(LengthSquared > 1.0f)
						{
							const float Amount = std::clamp(dot(Candidate - A, AB) / LengthSquared, 0.0f, 1.0f);
							const vec2 Projection = A + AB * Amount;
							if(distance(Projection, B) < 12.0f && distance(Candidate, Projection) < 14.0f)
							{
								m_vAutoPassGuideWaypoints.back() = Candidate;
								continue;
							}
						}
					}
					if(m_vAutoPassGuideWaypoints.empty() ||
						distance(Candidate, m_vAutoPassGuideWaypoints.back()) >= 20.0f)
						m_vAutoPassGuideWaypoints.push_back(Candidate);
					if(m_vAutoPassGuideWaypoints.size() > 2048)
						m_vAutoPassGuideWaypoints.erase(m_vAutoPassGuideWaypoints.begin() + 1,
							m_vAutoPassGuideWaypoints.begin() + 257);
				}
			}
			m_VortDrawLastPosition = DrawPosition;
			if(m_vVortDrawSegments.size() > 8192)
				m_vVortDrawSegments.erase(m_vVortDrawSegments.begin(),
					m_vVortDrawSegments.begin() + 1024);
		}
	}
	if(m_MacroPracticeActive && m_MacroRecording)
		RecordMacroInputSample(m_MacroPracticeInput);
	return true;
}

void CControls::ClampMousePos()
{
	if(GameClient()->m_Snap.m_SpecInfo.m_Active && GameClient()->m_Snap.m_SpecInfo.m_SpectatorId < 0)
	{
		m_aMousePos[g_Config.m_ClDummy].x = std::clamp(m_aMousePos[g_Config.m_ClDummy].x, -201.0f * 32, (Collision()->GetWidth() + 201.0f) * 32.0f);
		m_aMousePos[g_Config.m_ClDummy].y = std::clamp(m_aMousePos[g_Config.m_ClDummy].y, -201.0f * 32, (Collision()->GetHeight() + 201.0f) * 32.0f);
	}
	else
	{
		const float MouseMin = GetMinMouseDistance();
		const float MouseMax = GetMaxMouseDistance();

		float MouseDistance = length(m_aMousePos[g_Config.m_ClDummy]);
		if(MouseDistance < 0.001f)
		{
			m_aMousePos[g_Config.m_ClDummy].x = 0.001f;
			m_aMousePos[g_Config.m_ClDummy].y = 0;
			MouseDistance = 0.001f;
		}
		if(MouseDistance < MouseMin)
			m_aMousePos[g_Config.m_ClDummy] = normalize_pre_length(m_aMousePos[g_Config.m_ClDummy], MouseDistance) * MouseMin;
		MouseDistance = length(m_aMousePos[g_Config.m_ClDummy]);
		if(MouseDistance > MouseMax)
			m_aMousePos[g_Config.m_ClDummy] = normalize_pre_length(m_aMousePos[g_Config.m_ClDummy], MouseDistance) * MouseMax;
	}
}

float CControls::GetMinMouseDistance() const
{
	return g_Config.m_ClDyncam ? g_Config.m_ClDyncamMinDistance : g_Config.m_ClMouseMinDistance;
}

float CControls::GetMaxMouseDistance() const
{
	float CameraMaxDistance = 200.0f;
	float FollowFactor = (g_Config.m_ClDyncam ? g_Config.m_ClDyncamFollowFactor : g_Config.m_ClMouseFollowfactor) / 100.0f;
	float DeadZone = g_Config.m_ClDyncam ? g_Config.m_ClDyncamDeadzone : g_Config.m_ClMouseDeadzone;
	float MaxDistance = g_Config.m_ClDyncam ? g_Config.m_ClDyncamMaxDistance : g_Config.m_ClMouseMaxDistance;
	return std::min(FollowFactor != 0.0f ? CameraMaxDistance / FollowFactor + DeadZone : MaxDistance, MaxDistance);
}
