#include "fenbot_planner.h"

#include "../macros/macro_world.h"

#include <base/time.h>
#include <base/vmath.h>

#include <game/client/prediction/entities/character.h>
#include <game/collision.h>
#include <game/mapitems.h>

#include <algorithm>
#include <cmath>
#include <limits>
#include <set>
#include <utility>

namespace
{
void CaptureFrame(SFenbotFrame &Frame, CCharacter &Character, const CNetObj_PlayerInput &Input, int GameTick,
	const CCharacterCore &Before, int BeforeWeapon, int BeforeAttackTick,
	int BeforeFreezeTime, bool BeforeFrozen)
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

	CCharacterCore After = Character.GetCore();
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

bool IsDangerTile(const CCollision &Collision, int MapIndex)
{
	if(MapIndex < 0)
		return true;
	const int GameTile = Collision.GetTileIndex(MapIndex);
	const int FrontTile = Collision.GetFrontTileIndex(MapIndex);
	auto IsDanger = [](int Tile) {
		return Tile == TILE_DEATH || Tile == TILE_FREEZE || Tile == TILE_DFREEZE || Tile == TILE_LFREEZE;
	};
	return IsDanger(GameTile) || IsDanger(FrontTile);
}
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
			const vec2 TileCenter(x * 32.0f + 16.0f, y * 32.0f + 16.0f);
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
	return distance(Position, m_Goal) <= (m_GoalMode == 2 ? 20.0f : 28.0f);
}

bool CFenbotPlanner::IsSafe(CGameWorld &World, int ClientId) const
{
	CCharacter *pCharacter = World.GetCharacterById(ClientId);
	CCollision *pCollision = World.Collision();
	if(!pCharacter || !pCollision)
		return false;
	const CCharacterCore *pCore = pCharacter->Core();
	if(pCharacter->m_FreezeTime > 0 || pCharacter->m_FrozenLastTick ||
		pCore->m_DeepFrozen || pCore->m_LiveFrozen)
		return false;
	return !IsDangerTile(*pCollision, pCollision->GetPureMapIndex(pCore->m_Pos));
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
	const int CurrentIndex = World.Collision() ? World.Collision()->GetPureMapIndex(pCore->m_Pos) : -1;
	const float HazardPenalty = World.Collision() && IsDangerTile(*World.Collision(), CurrentIndex) ? 100000.0f : 0.0f;
	return Distance - DirectionBonus * 0.32f + Depth * 0.025f + HazardPenalty;
}

void CFenbotPlanner::Clear()
{
	m_vRoutes.clear();
	m_vBeam.clear();
	m_vNext.clear();
	m_vSolutions.clear();
	m_vCurrentActions.clear();
	m_SelectedRoute = 0;
	m_ExpandedNodes = 0;
	m_Depth = 0;
	m_Horizon = 0;
	m_BeamWidth = 0;
	m_ClientId = -1;
	m_ParentIndex = 0;
	m_ActionIndex = 0;
	m_SearchActive = false;
	m_Solved = false;
	m_GoalMode = 0;
	m_Goal = vec2(0.0f, 0.0f);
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
		m_Goal.x = std::floor(m_Goal.x / 32.0f) * 32.0f + 16.0f;
		m_Goal.y = std::floor(m_Goal.y / 32.0f) * 32.0f + 16.0f;
	}

	const int Mode = std::clamp(SearchMode, 0, 2);
	m_BeamWidth = Mode == 0 ? 4 : Mode == 1 ? 12 : 24;
	m_Horizon = Mode == 0 ? 28 : Mode == 1 ? 64 : 120;
	m_ClientId = ClientId;

	SNode Root;
	Root.m_pWorld = std::make_unique<CGameWorld>();
	MacroPractice::CopyWorldDetached(*Root.m_pWorld, Source);
	Root.m_pWorld->m_LocalClientId = ClientId;
	if(!IsSafe(*Root.m_pWorld, ClientId))
		return false;
	Root.m_Score = Score(*Root.m_pWorld, ClientId, 0);
	m_vBeam.push_back(std::move(Root));
	m_SearchActive = true;
	return true;
}

void CFenbotPlanner::BuildActions(const SNode &Parent)
{
	m_vCurrentActions.clear();
	m_vCurrentActions.reserve(16);
	m_vCurrentActions.push_back({0, 0, 0, -1, false});
	m_vCurrentActions.push_back({-1, 0, 0, -1, false});
	m_vCurrentActions.push_back({1, 0, 0, -1, false});
	m_vCurrentActions.push_back({-1, 1, 0, -1, false});
	m_vCurrentActions.push_back({1, 1, 0, -1, false});
	m_vCurrentActions.push_back({-1, 0, 1, -1, false});
	m_vCurrentActions.push_back({1, 0, 1, -1, false});
	m_vCurrentActions.push_back({0, 1, 0, -1, false});
	m_vCurrentActions.push_back({0, 0, 1, -1, false});

	CCharacter *pCharacter = Parent.m_pWorld->GetCharacterById(m_ClientId);
	if(!pCharacter)
		return;
	const CCharacterCore Core = pCharacter->GetCore();
	const int Direction = Core.m_Pos.x < m_Goal.x ? 1 : Core.m_Pos.x > m_Goal.x ? -1 : 0;
	for(int Weapon = WEAPON_GUN; Weapon < NUM_WEAPONS; ++Weapon)
	{
		if(!Core.m_aWeapons[Weapon].m_Got || Core.m_aWeapons[Weapon].m_Ammo == 0)
			continue;
		const int WeaponChoice = Weapon == pCharacter->GetActiveWeapon() ? -1 : Weapon;
		m_vCurrentActions.push_back({Direction, 0, 0, WeaponChoice, true});
	}
}

void CFenbotPlanner::PublishPartialRoutes(const std::vector<SNode> &Nodes)
{
	m_vRoutes.clear();
	std::set<int> UsedFirstActions;
	for(const SNode &Candidate : Nodes)
	{
		if(m_vRoutes.size() >= 2)
			break;
		if(Candidate.m_vFrames.empty() || !UsedFirstActions.insert(Candidate.m_FirstAction).second)
			continue;
		m_vRoutes.push_back(Candidate.m_vFrames);
	}
	m_SelectedRoute = std::clamp(m_SelectedRoute, 0, std::max(0, (int)m_vRoutes.size() - 1));
}

bool CFenbotPlanner::FinishLayer()
{
	if(!m_vSolutions.empty())
	{
		std::stable_sort(m_vSolutions.begin(), m_vSolutions.end(), [](const SNode &A, const SNode &B) {
			return A.m_Score < B.m_Score;
		});
		PublishPartialRoutes(m_vSolutions);
		if(m_vRoutes.size() < 2)
		{
			std::stable_sort(m_vNext.begin(), m_vNext.end(), [](const SNode &A, const SNode &B) {
				return A.m_Score < B.m_Score;
			});
			for(const SNode &Candidate : m_vNext)
			{
				if(m_vRoutes.size() >= 2)
					break;
				if(Candidate.m_vFrames.empty())
					continue;
				if(!m_vRoutes.empty() &&
					Candidate.m_FirstAction == m_vSolutions.front().m_FirstAction)
					continue;
				m_vRoutes.push_back(Candidate.m_vFrames);
			}
		}
		m_Solved = true;
		m_SearchActive = false;
		m_vBeam.clear();
		m_vNext.clear();
		m_vSolutions.clear();
		m_vCurrentActions.clear();
		return false;
	}

	if(m_vNext.empty() || m_Depth + 1 >= m_Horizon)
	{
		std::stable_sort(m_vNext.begin(), m_vNext.end(), [](const SNode &A, const SNode &B) {
			return A.m_Score < B.m_Score;
		});
		PublishPartialRoutes(m_vNext);
		if(m_vRoutes.empty())
			PublishPartialRoutes(m_vBeam);
		m_SearchActive = false;
		m_vBeam.clear();
		m_vNext.clear();
		m_vCurrentActions.clear();
		return false;
	}

	std::stable_sort(m_vNext.begin(), m_vNext.end(), [](const SNode &A, const SNode &B) {
		return A.m_Score < B.m_Score;
	});
	std::set<int> UsedFirstActions;
	std::vector<SNode> Trimmed;
	Trimmed.reserve(m_BeamWidth);
	for(SNode &Candidate : m_vNext)
	{
		if(Trimmed.size() >= (size_t)m_BeamWidth)
			break;
		if(!UsedFirstActions.insert(Candidate.m_FirstAction).second)
			continue;
		Trimmed.push_back(std::move(Candidate));
	}
	m_vNext.clear();
	m_vBeam = std::move(Trimmed);
	++m_Depth;
	m_ParentIndex = 0;
	m_ActionIndex = 0;
	m_vCurrentActions.clear();
	PublishPartialRoutes(m_vBeam);
	if(m_vBeam.empty())
	{
		m_SearchActive = false;
		return false;
	}
	return true;
}

bool CFenbotPlanner::ContinueSearch(int BudgetMs)
{
	if(!m_SearchActive)
		return false;
	const int64_t Deadline = time_get() + std::max<int64_t>(1, time_freq() * std::clamp(BudgetMs, 1, 8) / 1000);
	bool DidExpand = false;
	while(m_SearchActive && (!DidExpand || time_get() < Deadline))
	{
		if(m_ParentIndex >= (int)m_vBeam.size())
		{
			if(!FinishLayer())
				break;
			continue;
		}

		const SNode &Parent = m_vBeam[m_ParentIndex];
		if(m_vCurrentActions.empty())
			BuildActions(Parent);
		if(m_ActionIndex >= (int)m_vCurrentActions.size())
		{
			++m_ParentIndex;
			m_ActionIndex = 0;
			m_vCurrentActions.clear();
			continue;
		}

		const SAction Action = m_vCurrentActions[m_ActionIndex++];
		DidExpand = true;
		if(!Parent.m_pWorld)
			continue;

		SNode Child;
		Child.m_pWorld = std::make_unique<CGameWorld>();
		MacroPractice::CopyWorldDetached(*Child.m_pWorld, *Parent.m_pWorld);
		Child.m_pWorld->m_LocalClientId = m_ClientId;
		CCharacter *pCharacter = Child.m_pWorld->GetCharacterById(m_ClientId);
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
		const vec2 Aim = m_Goal - Before.m_Pos;
		Input.m_TargetX = round_to_int(Aim.x);
		Input.m_TargetY = round_to_int(Aim.y);
		if(Input.m_TargetX == 0 && Input.m_TargetY == 0)
			Input.m_TargetX = 1;
		const int FireCount = Input.m_Fire & INPUT_STATE_MASK;
		if(Action.m_Fire && !(FireCount & 1))
			Input.m_Fire = (FireCount + 1) & INPUT_STATE_MASK;
		else if(!Action.m_Fire && (FireCount & 1))
			Input.m_Fire = (FireCount + 1) & INPUT_STATE_MASK;

		pCharacter->OnPredictedInput(&Input);
		pCharacter->OnDirectInput(&Input);
		++Child.m_pWorld->m_GameTick;
		Child.m_pWorld->Tick();
		++m_ExpandedNodes;
		pCharacter = Child.m_pWorld->GetCharacterById(m_ClientId);
		if(!pCharacter || !IsSafe(*Child.m_pWorld, m_ClientId))
			continue;

		SFenbotFrame Frame;
		CaptureFrame(Frame, *pCharacter, Input, Child.m_pWorld->m_GameTick,
			Before, BeforeWeapon, BeforeAttackTick, BeforeFreezeTime, BeforeFrozen);
		Child.m_vFrames = Parent.m_vFrames;
		Child.m_vFrames.push_back(Frame);
		Child.m_FirstAction = m_Depth == 0 ? m_ActionIndex - 1 : Parent.m_FirstAction;
		Child.m_GoalDistance = distance(pCharacter->Core()->m_Pos, m_Goal);
		Child.m_Score = Score(*Child.m_pWorld, m_ClientId, m_Depth + 1);
		if(IsGoal(*Child.m_pWorld, m_ClientId))
		{
			if(m_vSolutions.size() < (size_t)m_BeamWidth * 4)
				m_vSolutions.push_back(std::move(Child));
			continue;
		}
		m_vNext.push_back(std::move(Child));
	}
	return !m_SearchActive;
}

const std::vector<SFenbotFrame> &CFenbotPlanner::MainRoute() const
{
	static const std::vector<SFenbotFrame> s_vEmpty;
	return m_vRoutes.empty() ? s_vEmpty : m_vRoutes.front();
}

const std::vector<SFenbotFrame> &CFenbotPlanner::ChallengeRoute() const
{
	static const std::vector<SFenbotFrame> s_vEmpty;
	return m_vRoutes.size() < 2 ? s_vEmpty : m_vRoutes[1];
}

const std::vector<SFenbotFrame> &CFenbotPlanner::Route(int Index) const
{
	static const std::vector<SFenbotFrame> s_vEmpty;
	return Index < 0 || Index >= (int)m_vRoutes.size() ? s_vEmpty : m_vRoutes[Index];
}

bool CFenbotPlanner::SelectRoute(int Index)
{
	if(Index < 0 || Index >= (int)m_vRoutes.size())
		return false;
	m_SelectedRoute = Index;
	return true;
}
