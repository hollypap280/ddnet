/* (c) Magnus Auvinen. See licence.txt in the root of the distribution for more information. */
/* If you are missing that file, acquire a complete release at teeworlds.com.                */
#include "../../controls.h"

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

// [FENBOT / NO-FREEZE-1TILE] local route search and geometric costs.
// [FENBOT / WEAPONS-TP] grenade candidate simulation and teleporter graph edges.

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
	// FenBot never certifies a path through freeze. Rewind is handled by the
	// runtime if an unexpected collision freezes the tee despite this check.
	auto IsHardHazardTile = [](int Tile) {
		return Tile == TILE_DEATH || Tile == TILE_FREEZE ||
			Tile == TILE_DFREEZE || Tile == TILE_LFREEZE;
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
	auto IsRecoverableFreezeIndex = [&](int Index) {
		if(Index < 0 || Index >= NodeCount)
			return false;
		bool HasRecoverableFreeze = false;
		auto CheckTile = [&](int Tile) {
			if(Tile == TILE_DEATH || Tile == TILE_DFREEZE)
				return false;
			HasRecoverableFreeze |= Tile == TILE_FREEZE || Tile == TILE_LFREEZE;
			return true;
		};
		if(!CheckTile(pCollision->GetTileIndex(Index)) ||
			!CheckTile(pCollision->GetFrontTileIndex(Index)))
			return false;
		if(pCollision->SwitchLayer() &&
			IsSwitchHazardActive(pCollision->GetSwitchNumber(Index)) &&
			!CheckTile(pCollision->GetSwitchType(Index)))
			return false;
		return HasRecoverableFreeze;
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
	const bool MapIdentityChanged =
		!m_AutoPassNavInitialized || str_comp_nocase(m_aAutoPassNavMapName, pCurrentMap) != 0;
	const bool NavCacheMismatch =
		MapIdentityChanged ||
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
		if(MapIdentityChanged)
			m_vAutoPassFailures.clear();
		if(m_FentBotRecoveryPhase == EFentBotRecoveryPhase::NONE)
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
		m_MAutoPassTeleportPredecessors.clear();
		m_MAutoPassTeleportOutputs.clear();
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
		m_vFentBotRecoveryEscapeTiles.clear();
		m_FentBotRecoveryEscapeStartTile = -1;
		m_FentBotRecoveryEscapeActive = false;
	}

	// Live freeze is escapable with a hook. Only deep freeze requires an
	// external unfreeze before a return route can be executed.
	const bool RecoveryEscapeRequested =
		m_FentBotRecoveryPhase == EFentBotRecoveryPhase::RETURN_TO_CHECKPOINT &&
		!pCharacter->Core()->m_DeepFrozen;
	if(!RecoveryEscapeRequested)
	{
		m_vFentBotRecoveryEscapeTiles.clear();
		m_FentBotRecoveryEscapeStartTile = -1;
		m_FentBotRecoveryEscapeActive = false;
	}
	else if(m_FentBotRecoveryEscapeStartTile != StartTileIndex ||
		m_vFentBotRecoveryEscapeTiles.size() != (size_t)NodeCount)
	{
		m_vFentBotRecoveryEscapeTiles.assign(NodeCount, 0);
		m_FentBotRecoveryEscapeActive = false;
		// Permit only freeze cells the tee's physical footprint occupies now.
		// The next adjacent freeze cell remains a hard hazard.
		for(const vec2 &Offset : aOffsets)
		{
			const int Index = pCollision->GetPureMapIndex(StartPos + Offset);
			if(IsRecoverableFreezeIndex(Index) && !m_vFentBotRecoveryEscapeTiles[Index])
			{
				m_vFentBotRecoveryEscapeTiles[Index] = 1;
				m_FentBotRecoveryEscapeActive = true;
			}
		}
		m_FentBotRecoveryEscapeStartTile = StartTileIndex;
	}
	const bool RecoveryEscapeActive = RecoveryEscapeRequested && m_FentBotRecoveryEscapeActive;
	auto IsRecoveryEscapeTile = [&](int Index) {
		return Index >= 0 && Index < (int)m_vFentBotRecoveryEscapeTiles.size() &&
			m_vFentBotRecoveryEscapeTiles[Index] != 0;
	};
	auto IsUnsafeRecoveryPosition = [&](vec2 Pos) {
		if(pCollision->TestBox(Pos, CCharacterCore::PhysicalSizeVec2()))
			return true;
		for(const vec2 &Offset : aOffsets)
		{
			const int Index = pCollision->GetPureMapIndex(Pos + Offset);
			if(IsHardHazardIndex(Index) && !IsRecoveryEscapeTile(Index))
				return true;
		}
		return false;
	};
	auto CrossesRecoveryHazard = [&](vec2 From, vec2 To) {
		const float Distance = distance(From, To);
		const int Steps = std::max(1, round_to_int(std::ceil(Distance / 5.0f)));
		for(int Step = 0; Step <= Steps; ++Step)
		{
			const vec2 Pos = From + (To - From) * ((float)Step / (float)Steps);
			for(const vec2 &Offset : aOffsets)
			{
				const int Index = pCollision->GetPureMapIndex(Pos + Offset);
				if(IsHardHazardIndex(Index) && !IsRecoveryEscapeTile(Index))
					return true;
			}
		}
		return false;
	};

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
			vNavigable[Index] = IsUnsafeRecoveryPosition(Pos) ? 2 : 1;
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
			m_MAutoPassTeleportOutputs[SourceIndex].push_back(DestinationIndex);
			m_MAutoPassTeleportPredecessors[DestinationIndex].push_back(SourceIndex);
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
	if(!IsUnsafeRecoveryPosition(StartPos))
		vNavigable[StartTileIndex] = 1;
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
			const int NextDistance = Entry.m_Distance + StepCost;
			if(NextDistance < vNavDistance[NextIndex])
			{
				vNavDistance[NextIndex] = NextDistance;
				PushNav(NextDistance, NextIndex);
			}
		}
		auto TeleportIt = m_MAutoPassTeleportPredecessors.find(Index);
		if(TeleportIt != m_MAutoPassTeleportPredecessors.end())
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
			auto TeleportOutIt = m_MAutoPassTeleportOutputs.find(CurrentIndex);
			if(TeleportOutIt != m_MAutoPassTeleportOutputs.end())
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
			auto TeleportOutIt = m_MAutoPassTeleportOutputs.find(CurrentIndex);
			if(TeleportOutIt != m_MAutoPassTeleportOutputs.end())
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
	const int Profile = std::clamp(g_Config.m_ClFentBotProfile, 0, 2);
	const int BaseBeam = Profile == 0 ? 64 : (Profile == 1 ? 56 : 80);
	const int BaseDepth = Profile == 0 ? 240 : (Profile == 1 ? 220 : 320);
	const int BaseSimulation = Profile == 0 ? 64000 : (Profile == 1 ? 56000 : 84000);
	const int BeamWidth = PreviewOnly ? 40 + PreviewSearchLevel * 8 : (m_FentBotPlanningOnly ? BaseBeam + RetryLevel * 3 : BaseBeam);
	const int MaxDepth = PreviewOnly ? 144 + PreviewSearchLevel * 24 : (m_FentBotPlanningOnly ? BaseDepth + RetryLevel * 12 : BaseDepth);
	const int MaxSimulatedTicks = PreviewOnly ? 48000 + PreviewSearchLevel * 12000 : (m_FentBotPlanningOnly ? BaseSimulation + RetryLevel * 4000 : BaseSimulation);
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
	if(RecoveryEscapeActive)
		StartCore.m_IsInFreeze = false;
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
			if(m_vFentBotPlanningCheckpoints.size() > 4096)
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
			const bool ParentLiveFrozenMovementBlocked = Parent.m_Core.m_LiveFrozen &&
				!pCharacter->m_CanMoveInFreeze && !Parent.m_Core.m_Super && !Parent.m_Core.m_Invincible;
			if(!ParentLiveFrozenMovementBlocked)
			{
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
			}

			const int HookState = Parent.m_Core.m_HookState;
			if(HookState == HOOK_FLYING || HookState == HOOK_GRABBED)
			{
				// Hook input remains available in live freeze; movement and jump do not.
				const vec2 HookAim = Parent.m_Core.m_HookPos - ParentPos;
				if(ParentLiveFrozenMovementBlocked)
				{
					// Let the planner release a bad/stale hook before choosing a new
					// anchor, while keeping every live-freeze action hook-only.
					AddAction(0, 0, 0, HookAim, 1);
					AddAction(0, 0, 1, HookAim, 8);
					AddAction(0, 0, 1, HookAim, 16);
				}
				else
				{
					// Keep steering a hook that is already flying or attached.
					for(int Direction : {-1, 0, 1})
					{
						AddAction(Direction, 0, 1, HookAim, 8);
						AddAction(Direction, 1, 1, HookAim, 4);
					}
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
					if(ParentLiveFrozenMovementBlocked)
					{
						AddAction(0, 0, 1, Aim, 4);
						AddAction(0, 0, 1, Aim, 8);
						AddAction(0, 0, 1, Aim, 12);
						AddAction(0, 0, 1, Aim, 20);
					}
					else
					{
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
					const bool LiveFrozenMovementBlocked = SimCore.m_LiveFrozen &&
						!pCharacter->m_CanMoveInFreeze && !SimCore.m_Super && !SimCore.m_Invincible;
					Input.m_Direction = LiveFrozenMovementBlocked ? 0 : Action.m_Direction;
					Input.m_Jump = LiveFrozenMovementBlocked ? 0 : Action.m_Jump;
					// DDNet accepts hook input while the tee is live-frozen.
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
					if((!Teleported && CrossesRecoveryHazard(PreviousPosition, SimCore.m_Pos)) ||
						IsUnsafeRecoveryPosition(SimCore.m_Pos) || SimCore.m_DeepFrozen || SimCore.m_LiveFrozen ||
						(SimCore.m_IsInFreeze && !RecoveryEscapeActive))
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

				// A one-tile gap beside freeze is valid when the simulated tee
				// footprint clears it. Do not add a proximity penalty on top of
				// the exact collision and timed-freeze checks above.
				// Hook physics has already run in CCharacterCore::Tick/Move above.
				// Penalize only the resulting velocity that points away from the
				// next waypoint; a down/up hook that stabilizes flight wins naturally.
				const float AwaySpeed = GoalDistance > 0.001f ?
								std::max(0.0f, -dot(SimCore.m_Vel, GoalDirection)) :
								0.0f;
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
						   HookStabilizationPenalty - HintReward;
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
						       std::atan2(ToRouteGoal.y, ToRouteGoal.x) :
						       0.0f;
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
			MacroPractice::CopyWorldDetached(GrenadeWorld, PlanningWorld);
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
				// This is the one waypoint for the one-tick grenade command.
				// Keep it even when the blast barely moves the tee: the executor
				// advances the waypoint cursor once for every command tick.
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
						if(IsUnsafeRecoveryPosition(Position))
						{
							Safe = false;
							break;
						}
					}
					if(Safe && !CrossesRecoveryHazard(From, To))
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
	uint64_t ExpectedWaypointCount = 1;
	for(const SAutoPassCommand &Command : m_vAutoPassCommands)
	{
		if(Command.m_DurationTicks <= 0 ||
			Command.m_vPathPositions.size() != (size_t)Command.m_DurationTicks)
		{
			// A command without exactly one predicted position per physics tick
			// cannot be safely executed or resumed from a tick-indexed cursor.
			m_AutoPassNavPending = false;
			return false;
		}
		ExpectedWaypointCount += (uint32_t)Command.m_DurationTicks;
		m_vAutoPassWaypoints.insert(m_vAutoPassWaypoints.end(),
			Command.m_vPathPositions.begin(), Command.m_vPathPositions.end());
	}
	if(ExpectedWaypointCount != m_vAutoPassWaypoints.size())
	{
		m_AutoPassNavPending = false;
		return false;
	}

	m_AutoPassWaypointIndex = 0;
	m_AutoPassCommandIndex = 0;
	m_AutoPassCommandTicksRemaining = m_vAutoPassCommands.front().m_DurationTicks;
	m_AutoPassLastProcessedTick = m_MacroPracticeActive ?
					      PlanningWorld.GameTick() :
					      Client()->PredGameTick(Dummy);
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
							normalize(StartGoalDelta) :
							vec2(0.0f, 0.0f);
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

		// The local route starts with StartPos, already represented by the
		// planning prefix's last waypoint. Append every subsequent simulation
		// tick verbatim; positional deduplication breaks the tick-indexed cursor.
		for(size_t WaypointIndex = 1; WaypointIndex < m_vAutoPassWaypoints.size(); ++WaypointIndex)
			m_vFentBotPlanningWaypoints.push_back(m_vAutoPassWaypoints[WaypointIndex]);

		uint64_t ExpectedPlanningWaypointCount = 1;
		for(const SAutoPassCommand &Command : m_vFentBotPlanningCommands)
		{
			if(Command.m_DurationTicks <= 0 ||
				Command.m_vPathPositions.size() != (size_t)Command.m_DurationTicks)
			{
				m_AutoPassNavPending = false;
				return false;
			}
			ExpectedPlanningWaypointCount += (uint32_t)Command.m_DurationTicks;
		}
		if(ExpectedPlanningWaypointCount != m_vFentBotPlanningWaypoints.size())
		{
			m_AutoPassNavPending = false;
			return false;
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
							      m_MacroPracticeWorld.GameTick() :
							      Client()->PredGameTick(Dummy);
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
