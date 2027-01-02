#ifndef GAME_CLIENT_COMPONENTS_FENBOT_FENBOT_PLANNER_H
#define GAME_CLIENT_COMPONENTS_FENBOT_FENBOT_PLANNER_H

#include <generated/protocol.h>

#include <game/client/prediction/gameworld.h>

#include <cstdint>
#include <memory>
#include <set>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

struct SFenbotMapGuideScratch
{
	const CCollision *m_pCollision = nullptr;
	int m_Width = 0;
	int m_Height = 0;
	std::unordered_map<int, unsigned char> m_Walkable;
	std::unordered_map<int, unsigned char> m_HazardPenalty;
	std::unordered_map<int, float> m_Cost;
	std::unordered_map<int, int> m_Parent;
	std::unordered_set<int> m_Closed;
	std::vector<std::pair<float, int>> m_vOpenEntries;
	std::vector<int> m_vReversePath;
};

struct SFenbotFrame
{
	CNetObj_PlayerInput m_Input{};
	CNetObj_CharacterCore m_PreCore{};
	CNetObj_CharacterCore m_Core{};
	CNetObj_Character m_Character{};
	vec2 m_PrePosition{};
	vec2 m_PreVelocity{};
	vec2 m_Position{};
	vec2 m_Velocity{};
	int m_Tick = 0;
	int m_ActionDurationTicks = 1;
	int m_PreWeapon = WEAPON_HAMMER;
	int m_Weapon = WEAPON_HAMMER;
	int m_PreAttackTick = 0;
	int m_AttackTick = 0;
	int m_PreFreezeTime = 0;
	int m_FreezeTime = 0;
	int m_PreFrozenLastTick = 0;
	int m_FrozenLastTick = 0;
	int m_aPreWeaponAmmo[NUM_WEAPONS]{};
	int m_aWeaponAmmo[NUM_WEAPONS]{};
	int m_aWeaponGot[NUM_WEAPONS]{};
};

class CFenbotPlanner
{
public:
	bool BeginSearch(CGameWorld &Source, int ClientId, int GoalMode, vec2 RequestedGoal, int SearchMode,
		int WaypointTiles, bool AllowWeapons, const std::vector<std::pair<vec2, vec2>> &GuideSegments, bool AvoidFreezes = false);
	bool AdvanceSearch();
	void CancelSearch();
	void Clear();
	void ClearRejectedInitialInputs();
	void RejectInitialInput(CGameWorld &World, int ClientId, const CNetObj_PlayerInput &Input,
		size_t GuideCursor = 0, bool InitialFreezeEgressActive = false, int FrozenStuckTicks = 0,
		int ActionDurationTicks = 1);
	bool TakeFinished();

	bool Searching() const { return m_Searching; }
	bool HasRoutes() const { return !m_vMainRoute.empty(); }
	bool Solved() const { return m_Solved; }
	void TruncateMainRoute(size_t FrameCount);
	int ExpandedNodes() const { return m_ExpandedNodes; }
	int CheckpointCount() const { return m_Searching ? (m_vCheckpoints.empty() ? 0 : (int)m_vCheckpoints.size() - 1) : m_CompletedCheckpointCount; }
	int BacktrackCount() const { return m_BacktrackCount; }
	int SearchElapsedMilliseconds() const { return m_SearchElapsedMilliseconds; }
	int RouteCount() const { return m_vMainRoute.empty() ? 0 : (m_vChallengeRoute.empty() ? 1 : 2); }
	int SelectedRoute() const { return m_SelectedRoute; }
	bool SelectRoute(int Index);
	const std::vector<SFenbotFrame> &MainRoute() const { return m_vMainRoute; }
	const std::vector<SFenbotFrame> &ChallengeRoute() const { return m_vChallengeRoute; }
	const std::vector<SFenbotFrame> &Route(int Index) const;
	const std::vector<std::pair<vec2, vec2>> &GuideRenderSegments() const { return m_vGuideRenderSegments; }
	vec2 Goal() const { return m_Goal; }
	vec2 CurrentSearchPosition() const;
	int GoalMode() const { return m_GoalMode; }
	bool HasGoal() const { return m_GoalValid; }
	bool GoalReached(CGameWorld &World, int ClientId) const { return m_GoalValid && IsFinalGoal(World, ClientId); }

private:
	struct SAction
	{
		int m_Direction = 0;
		int m_Jump = 0;
		int m_Hook = 0;
		int m_AimDirection = 0;
		int m_WeaponMode = 0;
		int m_Weapon = WEAPON_GUN;
		int m_WeaponDirection = 0;
		int m_DurationTicks = 1;
	};

	struct SPathLink
	{
		std::shared_ptr<const SPathLink> m_pPrevious;
		SFenbotFrame m_Frame;
	};

	struct SNode
	{
		std::unique_ptr<CGameWorld> m_pWorld;
		std::shared_ptr<const SPathLink> m_pPath;
		float m_Cost = 0.0f;
		float m_Heuristic = 0.0f;
		int m_Depth = 0;
		int m_FrozenStuckTicks = 0;
		bool m_StartingFreezeEgress = false;
		size_t m_SafeMapGuideCursor = 0;
		int m_FirstAction = -1;
		uint64_t m_StateHash = 0;
	};

	struct SCheckpoint
	{
		// The checkpoint reuses its already-detached search node world.
		// Holding the node keeps this non-owning world pointer valid.
		std::shared_ptr<SNode> m_pOwnerNode;
		CGameWorld *m_pWorld = nullptr;
		size_t m_RouteFrameCount = 0;
		CNetObj_PlayerInput m_IncomingInput{};
		int m_IncomingActionDurationTicks = 1;
		bool m_HasIncomingInput = false;
		size_t m_SafeMapGuideCursor = 0;
		bool m_StartingFreezeEgress = false;
		int m_FrozenStuckTicks = 0;
	};

	struct SNodePriority
	{
		bool operator()(const std::shared_ptr<SNode> &Left, const std::shared_ptr<SNode> &Right) const
		{
			const float LeftTotal = Left->m_Cost + Left->m_Heuristic;
			const float RightTotal = Right->m_Cost + Right->m_Heuristic;
			if(LeftTotal != RightTotal)
				return LeftTotal < RightTotal;
			if(Left->m_Heuristic != Right->m_Heuristic)
				return Left->m_Heuristic < Right->m_Heuristic;
			if(Left->m_StateHash != Right->m_StateHash)
				return Left->m_StateHash < Right->m_StateHash;
			return false;
		}
	};

	std::multiset<std::shared_ptr<SNode>, SNodePriority> m_OpenSet;
	std::unordered_map<uint64_t, float> m_BestCosts;
	std::unordered_map<int, float> m_HazardClearanceCache;
	std::shared_ptr<SNode> m_pExpandingNode;
	std::unique_ptr<CGameWorld> m_pWorkingWorld;
	SFenbotMapGuideScratch m_MapGuideScratch;
	CGameWorld *m_pInitialWorld = nullptr;
	std::unique_ptr<CGameWorld> m_pInitialWorldSnapshot;
	int m_InitializationPhase = 0;
	int m_FinishScanIndex = 0;
	int m_FinishScanCellCount = 0;
	float m_FinishScanBestDistance = 0.0f;
	vec2 m_FinishScanBestGoal{};
	bool m_InitializationPending = false;
	int64_t m_LastPreviewRefreshAt = 0;
	std::vector<SAction> m_vCurrentActions;
	std::vector<SFenbotFrame> m_vMainRoute;
	std::vector<SFenbotFrame> m_vChallengeRoute;
	std::vector<std::pair<vec2, vec2>> m_vGuideSegments;
	std::vector<std::pair<vec2, vec2>> m_vGuideRenderSegments;
	std::vector<vec2> m_vSafeMapGuidePoints;
	bool m_SafeMapGuideReachedGoal = false;
	size_t m_SafeMapGuideCursor = 0;
	std::vector<std::pair<vec2, vec2>> m_vRequestedGuideSegments;
	size_t m_AccumulatedRouteFrames = 0;
	std::vector<std::pair<uint64_t, uint64_t>> m_vRejectedInitialInputs;
	std::vector<SCheckpoint> m_vCheckpoints;
	std::shared_ptr<const SPathLink> m_pBestPartial;
	std::shared_ptr<const SPathLink> m_pSolutionPath;
	std::shared_ptr<const SPathLink> m_pPendingPreviewPath;
	std::shared_ptr<SNode> m_pSegmentRoot;
	std::shared_ptr<SNode> m_pBestPartialNode;
	std::shared_ptr<SNode> m_pSolutionNode;

	size_t m_ActionIndex = 0;
	int m_SearchMode = 1;
	int m_BudgetEscalation = 0;
	int m_ExpandedNodes = 0;
	int64_t m_SearchStartedAt = 0;
	int64_t m_LastAdvanceAt = 0;
	int m_SearchElapsedMilliseconds = 0;
	int m_GoalMode = 0;
	int m_SelectedRoute = 0;
	int m_ClientId = -1;
	int m_WaypointTiles = 13;
	int m_SegmentRetryCount = 0;
	int m_BacktrackCount = 0;
	int m_CompletedCheckpointCount = 0;
	int m_LastAttemptedInitialActionDurationTicks = 1;
	float m_BestHeuristic = 0.0f;
	float m_BestPartialScore = 0.0f;
	float m_BestSolutionScore = 0.0f;
	vec2 m_StartPosition{};
	vec2 m_Goal{};
	vec2 m_SearchGoal{};
	int m_StartMapTile = -1;
	bool m_GoalValid = false;
	bool m_UsingIntermediateGoal = false;
	bool m_AllowStartFreezeEgress = false;
	bool m_Searching = false;
	bool m_Solved = false;
	bool m_FinishedSignal = false;
	bool m_AllowWeapons = false;
	bool m_AvoidFreezes = false;
	bool m_HasLastAttemptedInitialInput = false;
	CNetObj_PlayerInput m_LastAttemptedInitialInput{};

	bool IsGoal(CGameWorld &World, int ClientId) const;
	bool IsFinalGoal(CGameWorld &World, int ClientId) const;
	bool IsInitialInputRejected(uint64_t StartHash, const CNetObj_PlayerInput &Input,
		int ActionDurationTicks) const;
	bool IsSafe(CGameWorld &World, int ClientId, bool InitialFreezeEgressActive) const;
	size_t FindSafeMapGuideCursor(vec2 Position, size_t MinimumIndex) const;
	float EstimateRemainingTicks(CGameWorld &World, int ClientId) const;
	uint64_t StateHash(CGameWorld &World, int ClientId) const;
	uint64_t SearchStateHash(CGameWorld &World, int ClientId, size_t GuideCursor,
		bool InitialFreezeEgressActive, int FrozenStuckTicks) const;
	void ResetSegmentBudget();
	void PushCheckpoint(SCheckpoint &&Checkpoint);
	void BuildActions(CGameWorld &World, int ClientId);
	bool StartSegmentSearch(CGameWorld &Source, int ClientId, bool ContinueInitialFreezeEgress = false,
		int InitialFrozenStuckTicks = 0);
	bool FinishCurrentSegment();
	bool BacktrackToPreviousCheckpoint();
	void RefreshRoutePreview(const std::shared_ptr<const SPathLink> &pPath);
	void FinishSearch(bool Solved);
	void BuildChallengeRoute(const std::vector<SFenbotFrame> *pAlternative);
	std::vector<SFenbotFrame> RebuildPath(const std::shared_ptr<const SPathLink> &pPath) const;
	static int ActionSignature(const SAction &Action);
	static uint64_t InputSignature(const CNetObj_PlayerInput &Input, int ActionDurationTicks);
};

#endif
