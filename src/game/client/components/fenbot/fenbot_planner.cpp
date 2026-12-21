#include "fenbot_planner.h"

#include "../controls.h"
#include "../macros/macro_world.h"

#include <base/time.h>
#include <base/vmath.h>

#include <game/client/prediction/entities/character.h>
#include <game/collision.h>
#include <game/mapitems.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <limits>
#include <set>
#include <utility>

namespace
{
struct SFenbotAction
{
	int m_Direction;
	int m_Jump;
	int m_Hook;
	int m_Weapon;
	bool m_Fire;
};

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
	{
		Frame.m_aPreWeaponAmmo[Weapon] = Before.m_aWeapons[Weapon].m_Ammo;
	}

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
	if(m_GoalMode == 2)
		return distance(Position, m_Goal) <= 20.0f;
	return distance(Position, m_Goal) <= 28.0f;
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
	const int Index = pCollision->GetPureMapIndex(pCore->m_Pos);
	return !IsDangerTile(*pCollision, Index);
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
	m_SelectedRoute = 0;
	m_ExpandedNodes = 0;
	m_Solved = false;
	m_GoalMode = 0;
	m_Goal = vec2(0.0f, 0.0f);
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

bool CFenbotPlanner::Search(CGameWorld &Source, int ClientId, int GoalMode, vec2 RequestedGoal, int SearchMode)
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
	const int BeamWidth = Mode == 0 ? 4 : Mode == 1 ? 7 : 10;
	const int Horizon = Mode == 0 ? 28 : Mode == 1 ? 56 : 88;
	const int BudgetMs = Mode == 0 ? 3 : Mode == 1 ? 8 : 18;
	const int64_t Deadline = time_get() + std::max<int64_t>(1, time_freq() * BudgetMs / 1000);

	SNode Root;
	Root.m_pWorld = std::make_unique<CGameWorld>();
	MacroPractice::CopyWorldDetached(*Root.m_pWorld, Source);
	Root.m_pWorld->m_LocalClientId = ClientId;
	if(!IsSafe(*Root.m_pWorld, ClientId))
		return false;
	Root.m_Score = Score(*Root.m_pWorld, ClientId, 0);
	std::vector<SNode> Beam;
	Beam.push_back(std::move(Root));
	std::vector<SNode> Solutions;
	std::vector<SNode> BestPartial;
	BestPartial.push_back(SNode{});

	std::vector<SFenbotAction> Actions;
	Actions.reserve(16);
	Actions.push_back({0, 0, 0, -1, false});
	Actions.push_back({-1, 0, 0, -1, false});
	Actions.push_back({1, 0, 0, -1, false});
	Actions.push_back({-1, 1, 0, -1, false});
	Actions.push_back({1, 1, 0, -1, false});
	Actions.push_back({-1, 0, 1, -1, false});
	Actions.push_back({1, 0, 1, -1, false});
	Actions.push_back({0, 1, 0, -1, false});
	Actions.push_back({0, 0, 1, -1, false});

	for(int Depth = 0; Depth < Horizon && !Beam.empty() && time_get() < Deadline; ++Depth)
	{
		std::vector<SNode> Next;
		Next.reserve((size_t)BeamWidth * Actions.size());
		for(const SNode &Parent : Beam)
		{
			if(time_get() >= Deadline)
				break;
			CCharacter *pParentCharacter = Parent.m_pWorld->GetCharacterById(ClientId);
			if(!pParentCharacter)
				continue;

			std::vector<SFenbotAction> NodeActions = Actions;
			const CCharacterCore ParentCore = pParentCharacter->GetCore();
			for(int Weapon = WEAPON_GUN; Weapon < NUM_WEAPONS; ++Weapon)
			{
				if(ParentCore.m_aWeapons[Weapon].m_Got && ParentCore.m_aWeapons[Weapon].m_Ammo != 0)
				{
					const int WeaponChoice = Weapon == pParentCharacter->GetActiveWeapon() ? -1 : Weapon;
					NodeActions.push_back({(ParentCore.m_Pos.x < m_Goal.x ? 1 : ParentCore.m_Pos.x > m_Goal.x ? -1 : 0),
						0, 0, WeaponChoice, true});
				}
			}

			for(size_t ActionIndex = 0; ActionIndex < NodeActions.size(); ++ActionIndex)
			{
				if(time_get() >= Deadline)
					break;
				const SFenbotAction &Action = NodeActions[ActionIndex];
				SNode Child;
				Child.m_pWorld = std::make_unique<CGameWorld>();
				MacroPractice::CopyWorldDetached(*Child.m_pWorld, *Parent.m_pWorld);
				Child.m_pWorld->m_LocalClientId = ClientId;
				CCharacter *pCharacter = Child.m_pWorld->GetCharacterById(ClientId);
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
				pCharacter = Child.m_pWorld->GetCharacterById(ClientId);
				if(!pCharacter || !IsSafe(*Child.m_pWorld, ClientId))
					continue;

				SFenbotFrame Frame;
				CaptureFrame(Frame, *pCharacter, Input, Child.m_pWorld->m_GameTick, Before, BeforeWeapon, BeforeAttackTick, BeforeFreezeTime, BeforeFrozen);
				Child.m_vFrames = Parent.m_vFrames;
				Child.m_vFrames.push_back(Frame);
				Child.m_FirstAction = Depth == 0 ? (int)ActionIndex : Parent.m_FirstAction;
				Child.m_GoalDistance = distance(pCharacter->Core()->m_Pos, m_Goal);
				Child.m_Score = Score(*Child.m_pWorld, ClientId, Depth + 1);
				if(IsGoal(*Child.m_pWorld, ClientId))
				{
					Solutions.push_back(std::move(Child));
					continue;
				}
				Next.push_back(std::move(Child));
			}
		}

		if(!Next.empty())
		{
			std::stable_sort(Next.begin(), Next.end(), [](const SNode &A, const SNode &B) {
				return A.m_Score < B.m_Score;
			});
			std::set<int> UsedFirstActions;
			std::vector<SNode> Trimmed;
			Trimmed.reserve(BeamWidth);
			for(SNode &Candidate : Next)
			{
				if(Trimmed.size() >= (size_t)BeamWidth)
					break;
				if(!UsedFirstActions.insert(Candidate.m_FirstAction).second)
					continue;
				Trimmed.push_back(std::move(Candidate));
			}
			if(!Trimmed.empty() && (BestPartial.empty() || Trimmed.front().m_Score < BestPartial.front().m_Score))
			{
				BestPartial.clear();
				SNode Snapshot;
				Snapshot.m_Score = Trimmed.front().m_Score;
				Snapshot.m_vFrames = Trimmed.front().m_vFrames;
				BestPartial.push_back(std::move(Snapshot));
			}
			Beam = std::move(Trimmed);
		}
		else
			break;
	}

	std::stable_sort(Solutions.begin(), Solutions.end(), [](const SNode &A, const SNode &B) {
		if(A.m_vFrames.size() != B.m_vFrames.size())
			return A.m_vFrames.size() < B.m_vFrames.size();
		return A.m_Score < B.m_Score;
	});
	if(!Solutions.empty())
	{
		m_Solved = true;
		for(SNode &Solution : Solutions)
		{
			if(m_vRoutes.size() >= 2)
				break;
			if(!m_vRoutes.empty() && !Solution.m_vFrames.empty() &&
				!m_vRoutes.front().empty() &&
				Solution.m_vFrames.front().m_Input.m_Direction == m_vRoutes.front().front().m_Input.m_Direction &&
				Solution.m_vFrames.front().m_Input.m_Jump == m_vRoutes.front().front().m_Input.m_Jump &&
				Solution.m_vFrames.front().m_Input.m_Hook == m_vRoutes.front().front().m_Input.m_Hook)
				continue;
			m_vRoutes.push_back(std::move(Solution.m_vFrames));
		}
	}
	if(m_vRoutes.empty() && !BestPartial.empty() && !BestPartial.front().m_vFrames.empty())
		m_vRoutes.push_back(std::move(BestPartial.front().m_vFrames));

	if(m_vRoutes.size() < 2 && !Beam.empty())
	{
		std::stable_sort(Beam.begin(), Beam.end(), [](const SNode &A, const SNode &B) {
			return A.m_Score < B.m_Score;
		});
		for(SNode &Candidate : Beam)
		{
			if(m_vRoutes.size() >= 2)
				break;
			if(Candidate.m_vFrames.empty())
				continue;
			if(!m_vRoutes.empty() &&
				Candidate.m_vFrames.front().m_Input.m_Direction == m_vRoutes.front().front().m_Input.m_Direction &&
				Candidate.m_vFrames.front().m_Input.m_Jump == m_vRoutes.front().front().m_Input.m_Jump &&
				Candidate.m_vFrames.front().m_Input.m_Hook == m_vRoutes.front().front().m_Input.m_Hook)
				continue;
			m_vRoutes.push_back(std::move(Candidate.m_vFrames));
		}
	}
	return !m_vRoutes.empty();
}
