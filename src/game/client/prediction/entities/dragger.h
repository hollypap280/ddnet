/* (c) Shereef Marzouk. See "licence DDRace.txt" and the readme.txt in the root of the distribution for more information. */
#ifndef GAME_CLIENT_PREDICTION_ENTITIES_DRAGGER_H
#define GAME_CLIENT_PREDICTION_ENTITIES_DRAGGER_H

#include <game/client/prediction/entity.h>

class CLaserData;
class CCharacter;
class CCharacterCore;

class CDragger : public CEntity
{
	vec2 m_Core;
	float m_Strength;
	bool m_IgnoreWalls;
	bool m_SwitchCanBeToggled = false;
	int m_TargetId;

	void LookForPlayersToDrag();
	void DraggerBeamTick();
	void DraggerBeamReset();

public:
	CDragger(CGameWorld *pGameWorld, int Id, const CLaserData *pData);
	bool Match(CDragger *pDragger);
	void Read(const CLaserData *pData);
	float GetStrength() const { return m_Strength; }
	vec2 GetPosition() const { return m_Pos; }
	vec2 GetMoverCore() const { return m_Core; }
	int GetTargetId() const { return m_TargetId; }
	bool IgnoresWalls() const { return m_IgnoreWalls; }
	bool IsActiveForTeam(int Team);
	void AdvancePredictionPosition(vec2 &Position, vec2 &Core) const;
	int FindPredictionTarget(int CurrentTargetId, int PredictedClientId, vec2 PredictedPosition,
		vec2 DraggerPosition);
	void ApplyPredictedForce(int TargetId, CCharacter *pTarget, CCharacterCore &Core,
		vec2 DraggerPosition, vec2 TeePosition, int MoveRestrictions);

	void Tick() override;
};

#endif // GAME_CLIENT_PREDICTION_ENTITIES_DRAGGER_H
