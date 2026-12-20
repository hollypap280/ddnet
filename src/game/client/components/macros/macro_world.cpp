#include "macro_world.h"

#include <game/client/prediction/entities/door.h>

#include <utility>
#include <vector>

namespace MacroPractice
{
	void CopyWorldDetached(CGameWorld &Destination, CGameWorld &Source)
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

		for(CEntity *pEntity = Source.FindFirst(CGameWorld::ENTTYPE_DOOR); pEntity; pEntity = pEntity->TypeNext())
			Destination.InsertEntity(new CDoor(*static_cast<CDoor *>(pEntity)), true);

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
}
