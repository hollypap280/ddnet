#ifndef GAME_CLIENT_COMPONENTS_FENBOT_FENBOT_PLANNER_H
#define GAME_CLIENT_COMPONENTS_FENBOT_FENBOT_PLANNER_H

#include <generated/protocol.h>
#include <game/client/prediction/gameworld.h>

#include <memory>
#include <vector>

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
	bool BeginSearch(CGameWorld &Source, int ClientId, int GoalMode, vec2 RequestedGoal, int SearchMode);
	bool ContinueSearch(int BudgetMs);
	void Clear();
	bool Searching() const { return m_SearchActive; }
	bool HasRoutes() const { return !m_vRoutes.empty(); }
	bool Solved() const { return m_Solved; }
	int ExpandedNodes() const { return m_ExpandedNodes; }
	int RouteCount() const { return (int)m_vRoutes.size(); }
	int SelectedRoute() const { return m_SelectedRoute; }
	bool SelectRoute(int Index);
	const std::vector<SFenbotFrame> &MainRoute() const;
	const std::vector<SFenbotFrame> &ChallengeRoute() const;
	const std::vector<SFenbotFrame> &Route(int Index) const;

private:
	struct SAction
	{
		int m_Direction = 0;
		int m_Jump = 0;
		int m_Hook = 0;
		int m_Weapon = -1;
		bool m_Fire = false;
	};

	struct SNode
	{
		std::unique_ptr<CGameWorld> m_pWorld;
		std::vector<SFenbotFrame> m_vFrames;
		float m_Score = 0.0f;
		float m_GoalDistance = 0.0f;
		int m_FirstAction = -1;
	};

	std::vector<std::vector<SFenbotFrame>> m_vRoutes;
	std::vector<SNode> m_vBeam;
	std::vector<SNode> m_vNext;
	std::vector<SNode> m_vSolutions;
	std::vector<SAction> m_vCurrentActions;
	int m_SelectedRoute = 0;
	int m_ExpandedNodes = 0;
	int m_Depth = 0;
	int m_Horizon = 0;
	int m_BeamWidth = 0;
	int m_ClientId = -1;
	int m_ParentIndex = 0;
	int m_ActionIndex = 0;
	bool m_SearchActive = false;
	bool m_Solved = false;
	int m_GoalMode = 0;
	vec2 m_Goal{};

	void BuildActions(const SNode &Parent);
	bool FinishLayer();
	void PublishPartialRoutes(const std::vector<SNode> &Nodes);
	bool FindFinish(CGameWorld &World, int ClientId, vec2 &Goal) const;
	bool IsGoal(CGameWorld &World, int ClientId) const;
	bool IsSafe(CGameWorld &World, int ClientId) const;
	float Score(CGameWorld &World, int ClientId, int Depth) const;
};

#endif
