#ifndef GAME_CLIENT_COMPONENTS_FENBOT_FENBOT_PLANNER_H
#define GAME_CLIENT_COMPONENTS_FENBOT_FENBOT_PLANNER_H

#include <generated/protocol.h>

#include <game/gamecore.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <utility>
#include <vector>

class CGameWorld;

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
	static constexpr std::size_t MAX_SEARCH_NODES = 20000;
	static constexpr int MAX_GUIDE_SEGMENTS = 64;

	bool BeginSearch(CGameWorld &Source, int ClientId, int GoalMode, vec2 RequestedGoal, int SearchMode,
		const std::vector<std::pair<vec2, vec2>> &GuideSegments);
	bool AdvanceSearch();
	void CancelSearch();
	void Clear();
	bool TakeFinished();

	bool Searching() const { return m_Searching; }
	bool HasRoutes() const { return !m_vMainRoute.empty(); }
	bool Solved() const { return m_Solved; }
	int ExpandedNodes() const { return m_ExpandedNodes; }
	int RouteCount() const { return m_vMainRoute.empty() ? 0 : (m_vChallengeRoute.empty() ? 1 : 2); }
	int SelectedRoute() const { return m_SelectedRoute; }
	bool SelectRoute(int Index);
	const std::vector<SFenbotFrame> &MainRoute() const { return m_vMainRoute; }
	const std::vector<SFenbotFrame> &ChallengeRoute() const { return m_vChallengeRoute; }
	const std::vector<SFenbotFrame> &Route(int Index) const;
	vec2 Goal() const { return m_Goal; }
	int GoalMode() const { return m_GoalMode; }
	bool HasGoal() const { return m_GoalValid; }

private:
	static constexpr std::uint32_t INVALID_NODE = UINT32_MAX;
	static constexpr std::size_t HASH_CAPACITY = 65536;
	static constexpr std::size_t MAX_ROUTE_FRAMES = 4096;

	struct SAction
	{
		int m_Direction = 0;
		int m_Jump = 0;
		int m_Hook = 0;
	};

	struct SGuideSegment
	{
		vec2 m_From{};
		vec2 m_To{};
	};

	struct SCoreState
	{
		CNetObj_CharacterCore m_Core{};
		CNetObj_PlayerInput m_Input{};
		vec2 m_Position{};
		vec2 m_Velocity{};
		vec2 m_HookPosition{};
		vec2 m_HookDirection{};
		vec2 m_HookTeleBase{};
		int m_Jumps = 2;
		int m_JumpedTotal = 0;
		int m_ActiveWeapon = WEAPON_HAMMER;
		int m_aWeaponAmmo[NUM_WEAPONS]{};
		int m_aWeaponGot[NUM_WEAPONS]{};
		int m_FreezeStart = 0;
		int m_FreezeEnd = 0;
		int m_TriggeredEvents = 0;
		int m_Colliding = 0;
		std::uint32_t m_Flags = 0;
		bool m_NewHook = false;
		bool m_LeftWall = true;
	};

	struct SNode
	{
		SCoreState m_State{};
		CNetObj_PlayerInput m_Input{};
		std::uint64_t m_Hash = 0;
		float m_Cost = 0.0f;
		float m_Heuristic = 0.0f;
		std::uint32_t m_Parent = INVALID_NODE;
		std::uint16_t m_Depth = 0;
		std::uint8_t m_FirstAction = 0;
	};

	struct SHashEntry
	{
		std::uint64_t m_Hash = 0;
		std::uint32_t m_Node = INVALID_NODE;
		std::uint32_t m_Generation = 0;
	};

	std::array<SNode, MAX_SEARCH_NODES> m_aNodes{};
	std::array<std::uint32_t, MAX_SEARCH_NODES> m_aOpenHeap{};
	std::array<SHashEntry, HASH_CAPACITY> m_aVisited{};
	std::array<SAction, 12> m_aActions{};
	std::array<SGuideSegment, MAX_GUIDE_SEGMENTS> m_aGuideSegments{};
	std::vector<SSwitchers> m_vInitialSwitchers;
	std::vector<std::uint8_t> m_vHazardTiles;
	std::vector<SFenbotFrame> m_vMainRoute;
	std::vector<SFenbotFrame> m_vChallengeRoute;
	std::vector<SFenbotFrame> m_vRebuildScratch;

	CWorldCore m_SimWorld;
	CTeamsCore m_SimTeams;
	CCharacterCore m_SimCore{};
	CTuningParams m_SimTuning;

	CCollision *m_pCollision = nullptr;
	std::uint32_t m_NodeCount = 0;
	std::uint32_t m_OpenSize = 0;
	std::uint32_t m_ExpandingNode = INVALID_NODE;
	std::uint32_t m_BestPartialNode = INVALID_NODE;
	std::uint32_t m_SolutionNode = INVALID_NODE;
	std::uint32_t m_SearchGeneration = 0;
	std::uint32_t m_SearchStartTick = 0;
	std::uint32_t m_NodeLimit = 0;
	std::uint32_t m_OperationsPerTick = 128;
	std::uint32_t m_ExpandedNodes = 0;
	std::uint32_t m_ActionIndex = 0;
	std::uint32_t m_GuideSegmentCount = 0;
	int m_ClientId = -1;
	int m_SearchMode = 1;
	int m_Horizon = 128;
	int m_GoalMode = 0;
	int m_SelectedRoute = 0;
	float m_BestHeuristic = 0.0f;
	vec2 m_Goal{};
	bool m_NoWeakHookAndBounce = false;
	bool m_PredictDDRace = false;
	bool m_Searching = false;
	bool m_Solved = false;
	bool m_FinishedSignal = false;
	bool m_GoalValid = false;

	void BuildActions();
	void CaptureState(SCoreState &State) const;
	void RestoreState(const SCoreState &State);
	void RestoreSwitchers(std::uint32_t Depth);
	void SimulateAction(const SNode &Parent, const SAction &Action, CNetObj_PlayerInput &Input);
	bool IsSafe() const;
	bool IsHazardAt(vec2 Position) const;
	bool IsGoal() const;
	float EstimateRemainingTicks() const;
	std::uint64_t StateHash(const SCoreState &State, int FirstAction, std::uint32_t Depth) const;
	int FindHashSlot(std::uint64_t Hash) const;
	bool IsBetterNode(std::uint32_t Left, std::uint32_t Right) const;
	void HeapPush(std::uint32_t Node);
	std::uint32_t HeapPop();
	void BuildRoute(std::uint32_t EndNode);
	void BuildChallengeRoute();
	void FinishSearch(bool Solved);
	int SearchTick(std::uint32_t Depth) const;
	static std::uint32_t FirstActionSignature(const SAction &Action);
};

#endif
