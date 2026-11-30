/* (c) Magnus Auvinen. See licence.txt in the root of the distribution for more information. */
/* If you are missing that file, acquire a complete release at teeworlds.com.                */
#include "controls.h"

#include <base/color.h>
#include <base/dbg.h>
#include <base/io.h>
#include <base/str.h>
#include <base/mem.h>
#include <base/time.h>
#include <base/vmath.h>

#include <engine/client.h>
#include <engine/http.h>
#include <engine/keys.h>
#include <engine/shared/config.h>
#include <engine/shared/json.h>
#include <engine/storage.h>

#include <generated/protocol.h>
#include <generated/client_data.h>
#include <generated/client_data.h>

#include <game/client/components/camera.h>
#include <game/client/components/chat.h>
#include <game/client/components/menus.h>
#include <game/client/components/scoreboard.h>
#include <game/client/gameclient.h>
#include <game/client/prediction/entities/character.h>
#include <game/client/prediction/entities/laser.h>
#include <game/client/prediction/entities/pickup.h>
#include <game/client/prediction/entities/projectile.h>
#include <game/client/pickup_data.h>
#include <game/collision.h>
#include <game/mapitems.h>
#include <game/localization.h>

#include <algorithm>
#include <cctype>
#include <cmath>
#include <functional>
#include <cstdint>
#include <limits>
#include <memory>
#include <string>
#include <utility>
#include <vector>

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
	if(m_pMacroShareRequest)
	{
		m_pMacroShareRequest->Abort();
		m_pMacroShareRequest.reset();
	}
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
	m_vMacroFrameTimesMs.clear();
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
	const int CurrentFire = pSelf->m_MacroPracticeActive ? pSelf->m_MacroPracticeInput.m_Fire :
		*pState->m_apVariables[Dummy];
	const bool NewFirePress = pState->m_IsFireAction && Stroke != 0 && (CurrentFire & 1) == 0;
	if(NewFirePress && !pSelf->m_MacroPracticeActive && pSelf->m_MacroLiveCoinAssist &&
		pSelf->Client()->State() == IClient::STATE_ONLINE)
	{
		pSelf->GameClient()->m_Chat.Echo("/money drop 1");
	}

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

void CControls::ConAutoHitInput(IConsole::IResult *pResult, void *pUserData)
{
	CControls *pSelf = static_cast<CControls *>(pUserData);
	pSelf->m_AutoHitBindActive = pResult->GetInteger(0) != 0;
	if(!pSelf->m_AutoHitBindActive)
		pSelf->UpdateAutoHit(g_Config.m_ClDummy);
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
				&pSelf->m_aMacroLiveNextWeaponOffset[Dummy] : &pSelf->m_aMacroLivePrevWeaponOffset[Dummy];
		}
		else if(pSelf->m_MacroPracticeActive)
		{
			pCounter = pBind->m_Action == EMacroPracticeDummyAction::NEXT_WEAPON ?
				&pSelf->m_MacroPracticeInput.m_NextWeapon : &pSelf->m_MacroPracticeInput.m_PrevWeapon;
		}
		else
		{
			pCounter = pBind->m_Action == EMacroPracticeDummyAction::NEXT_WEAPON ?
				&pSelf->m_aInputData[Dummy].m_NextWeapon : &pSelf->m_aInputData[Dummy].m_PrevWeapon;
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

	Console()->Register("+auto_triplefly", "", CFGFLAG_CLIENT, ConAutoTripleflyEnable, this, "Hold to assist Triplefly with dummy copy and timed third-tee hook");
	Console()->Register("-auto_triplefly", "", CFGFLAG_CLIENT, ConAutoTripleflyDisable, this, "Release to stop Triplefly assist");
	Console()->Register("+fly", "", CFGFLAG_CLIENT, ConAutoTripleflyEnable, this, "Hold to run the macro fly helper");
	Console()->Register("-fly", "", CFGFLAG_CLIENT, ConAutoTripleflyDisable, this, "Release the macro fly helper");
	Console()->Register("+macro_fly", "", CFGFLAG_CLIENT, ConAutoTripleflyEnable, this, "Hold to run the macro fly helper");
	Console()->Register("-macro_fly", "", CFGFLAG_CLIENT, ConAutoTripleflyDisable, this, "Release the macro fly helper");
	Console()->Register("toggle_auto_triplefly", "", CFGFLAG_CLIENT, ConAutoTriplefly, this, "Toggle Triplefly assist on or off");

	Console()->Register("+auto_hit", "", CFGFLAG_CLIENT, ConAutoHitInput, this, "Hold to automatically hammer the nearest tee in range");
	Console()->Register("-auto_hit", "", CFGFLAG_CLIENT, ConAutoHitInput, this, "Release automatic hammer hit");
	Console()->Register("+macro_practice_fly", "", CFGFLAG_CLIENT, ConMacroPracticeFlyInput, this, "Hold to make the practice dummy face and hammer the active tee");
	Console()->Register("macro_coin_fp_enable", "", CFGFLAG_CLIENT, [](IConsole::IResult *pResult, void *pUserData) {
		(void)pResult;
		CControls *pSelf = static_cast<CControls *>(pUserData);
		pSelf->m_MacroPracticeCoinAssist = true;
		pSelf->GameClient()->Echo("FP-помощник монетки включён. Для создания монеты внутри изолированной FP-копии нужен серверный мод /money.");
	}, this, "Enable the FP money helper");
	Console()->Register("macro_coin_fp_disable", "", CFGFLAG_CLIENT, [](IConsole::IResult *pResult, void *pUserData) {
		(void)pResult;
		CControls *pSelf = static_cast<CControls *>(pUserData);
		pSelf->m_MacroPracticeCoinAssist = false;
		pSelf->GameClient()->Echo("FP-помощник монетки выключён.");
	}, this, "Disable the FP money helper");
	Console()->Register("macro_coin_live_enable", "", CFGFLAG_CLIENT, [](IConsole::IResult *pResult, void *pUserData) {
		(void)pResult;
		CControls *pSelf = static_cast<CControls *>(pUserData);
		pSelf->m_MacroLiveCoinAssist = true;
		pSelf->GameClient()->Echo("Помощник монетки в обычном мире включён: при выстреле отправляется /money drop 1.");
	}, this, "Enable the live-world money helper");
	Console()->Register("macro_coin_live_disable", "", CFGFLAG_CLIENT, [](IConsole::IResult *pResult, void *pUserData) {
		(void)pResult;
		CControls *pSelf = static_cast<CControls *>(pUserData);
		pSelf->m_MacroLiveCoinAssist = false;
		pSelf->GameClient()->Echo("Помощник монетки в обычном мире выключён.");
	}, this, "Disable the live-world money helper");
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
		((CControls *)pUserData)->ImportMacroBinds();
	}, this, "Import current game input binds into macro practice");
	Console()->Register("macro_goto", "i[tick]", CFGFLAG_CLIENT, ConMacroGoto, this, "Jump to an exact macro tick");
	Console()->Register("macro_stop_at_tick", "", CFGFLAG_CLIENT, ConMacroStopAtTick, this, "Stop macro at the configured tick");
	Console()->Register("macro_goto_configured", "", CFGFLAG_CLIENT, ConMacroGotoConfigured, this, "Jump to the configured macro tick");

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
	if(PreviousFrameIndex >= 0 && PreviousFrameIndex < (int)m_vMacroFrames.size())
		PreviousRecordedInput = m_vMacroFrames[PreviousFrameIndex].m_Input;

	// DDNet fire/weapon fields are transition counters, not booleans. Map
	// the recorded timeline onto the live connection's last sent counters so
	// replaying the same file again cannot reuse stale counter values.
	m_aMacroLiveFireOffset[Dummy] =
		(m_aLastData[Dummy].m_Fire - PreviousRecordedInput.m_Fire) & INPUT_STATE_MASK;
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

	// A recording can switch between the main tee and dummy. Select the
	// matching normal DDNet connection, then let SnapInput send only actions.
	{
		int RequestedDummy = MacroConnectionFromStoredClientId(Frame.m_ClientId);
		if(m_MacroPlaybackManualDummyOverride && RequestedDummy >= 0)
			RequestedDummy ^= m_MacroPlaybackDummySwapOffset;
		if(RequestedDummy >= 0 && RequestedDummy != m_MacroPlaybackDummy)
		{
			m_MacroPlaybackDummy = RequestedDummy;
			m_aMacroPlaybackConnectionUsed[RequestedDummy] = true;
			g_Config.m_ClDummy = RequestedDummy;
			// When the macro itself changes tees, keep that final selection
			// after playback instead of restoring an old camera/tee connection.
			m_MacroPlaybackOriginalDummy = RequestedDummy;
			RebaseMacroPlaybackCounters(RequestedDummy, Index - 1);
			m_MacroPlaybackLastTick = Client()->PredGameTick(m_MacroPlaybackDummy);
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
	if(Frame.m_MoneyDropEvent)
		GameClient()->m_Chat.Echo("/money drop 1");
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
	// Version 12 stores the other local tee's input so rewind/playback can restore its hook state.
	// Versions 11, 10 and 9 remain readable through their legacy layouts.
	constexpr uint32_t MACRO_FILE_VERSION = 14;
	constexpr uint32_t MACRO_MAX_FILE_FRAMES = 18000;
	constexpr uint32_t MACRO_MAX_RECORDING_FRAMES = 5000;
	constexpr const char *MACRO_CATALOG_TITLE_PREFIX = "Sparki Macro | ";
	constexpr const char *MACRO_CATALOG_CONTENT_PREFIX = "SPARKI_MACRO_CATALOG_V1";
	constexpr const char *MACRO_CATALOG_RAW_PREFIX = "https://pste.us/raw/";

	static const char *MacroCatalogJsonString(const json_value *pObject, const char *pKey)
	{
		const json_value *pValue = json_object_get(pObject, pKey);
		return pValue && pValue->type == json_string ? json_string_get(pValue) : "";
	}

	static bool IsMacroCatalogRawUrl(const char *pUrl)
	{
		if(!pUrl || !str_startswith(pUrl, MACRO_CATALOG_RAW_PREFIX))
			return false;
		const char *pId = pUrl + str_length(MACRO_CATALOG_RAW_PREFIX);
		if(!pId[0])
			return false;
		for(; *pId; ++pId)
		{
			const unsigned char Ch = (unsigned char)*pId;
			if(!((Ch >= 'a' && Ch <= 'z') || (Ch >= 'A' && Ch <= 'Z') ||
				(Ch >= '0' && Ch <= '9') || Ch == '-' || Ch == '_'))
				return false;
		}
		return true;
	}

	static bool MacroCatalogReadLine(const char *pContent, const char *pKey, char *pBuffer, int BufferSize)
	{
		const char *pValue = str_find(pContent, pKey);
		if(!pValue || (pValue != pContent && pValue[-1] != '\n'))
			return false;
		pValue += str_length(pKey);
		const char *pEnd = str_find(pValue, "\n");
		const int Length = pEnd ? (int)(pEnd - pValue) : str_length(pValue);
		if(Length < 0 || Length >= BufferSize)
			return false;
		mem_copy(pBuffer, pValue, Length);
		pBuffer[Length] = '\0';
		return true;
	}

	static void SanitizeMacroCatalogName(const char *pInput, char *pOutput, int OutputSize)
	{
		int Out = 0;
		for(int i = 0; pInput[i] && Out < OutputSize - 1; ++i)
		{
			const unsigned char Ch = (unsigned char)pInput[i];
			const bool Allowed = (Ch >= 'a' && Ch <= 'z') || (Ch >= 'A' && Ch <= 'Z') ||
				(Ch >= '0' && Ch <= '9') || Ch == '_' || Ch == '-' || Ch == ' ' || Ch >= 0x80;
			pOutput[Out++] = Allowed ? (char)Ch : '_';
		}
		while(Out > 0 && pOutput[Out - 1] == ' ')
			--Out;
		pOutput[Out] = '\0';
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
	const bool HeaderValid = io_read(File, &Magic, sizeof(Magic)) == sizeof(Magic) &&
		io_read(File, &Version, sizeof(Version)) == sizeof(Version) &&
		io_read(File, &Count, sizeof(Count)) == sizeof(Count) &&
		Magic == MACRO_FILE_MAGIC && Version >= 1 && Version <= MACRO_FILE_VERSION &&
		Count <= MACRO_MAX_FILE_FRAMES;
	if(HeaderValid)
	{
		Info.m_TickCount = (int)Count;
		if(Version >= 3)
		{
			char aMapName[64]{};
			if(io_read(File, aMapName, sizeof(aMapName)) == sizeof(aMapName))
				str_copy(Info.m_aMapName, aMapName);
		}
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

bool CControls::DeleteMacroFolder(const char *pFolder)
{
	char aFolderPath[80];
	if(!pFolder || !pFolder[0] || !MacroFolderPath(pFolder, aFolderPath, sizeof(aFolderPath)) ||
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
			const std::string FilePath = DirectoryPath + "/" + FileName;
			if(!Storage()->RemoveFile(FilePath.c_str(), IStorage::TYPE_SAVE))
				return false;
		}
		for(const std::string &DirectoryName : Context.m_vDirectories)
		{
			if(!IsValidMacroFolderName(DirectoryName.c_str()))
				return false;
			if(!RemoveDirectory(DirectoryPath + "/" + DirectoryName))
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
	return true;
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
		!GameClient()->m_GameWorld.GetCharacterById(LocalId))
	{
		GameClient()->Echo("Не найден активный персонаж в подтверждённом игровом мире.");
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

	// Start from the last confirmed server state, not the already-predicted
	// future. Each saved frame now advances one local 50 Hz simulation step.
	m_MacroPracticeWorld.CopyWorld(&GameClient()->m_GameWorld);
	m_MacroPracticeWorld.m_IsMacroPracticeWorld = true;
	if(m_MacroPracticeWorld.m_pParent && m_MacroPracticeWorld.m_pParent->m_pChild == &m_MacroPracticeWorld)
		m_MacroPracticeWorld.m_pParent->m_pChild = nullptr;
	m_MacroPracticeWorld.m_pParent = nullptr;
	m_MacroPracticeWorld.m_pChild = nullptr;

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
	m_MacroPracticeWorld.m_GameTick = Client()->GameTick(Dummy);

	CCharacter *pCharacter = m_MacroPracticeWorld.GetCharacterById(LocalId);
	if(!pCharacter)
	{
		m_MacroPracticeWorld.Clear();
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
	m_MacroPracticeAccumulator = 0.0;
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
				GameClient()->m_aClients[OtherLocalId].m_Team : m_MacroPracticeWorld.Teams()->Team(LocalId);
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
				GameClient()->m_aClients[OtherLocalId].m_Team : m_MacroPracticeWorld.Teams()->Team(LocalId);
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
	m_MacroPracticeStartWorld.CopyWorld(&m_MacroPracticeWorld);
	if(m_MacroPracticeStartWorld.m_pParent &&
		m_MacroPracticeStartWorld.m_pParent->m_pChild == &m_MacroPracticeStartWorld)
		m_MacroPracticeStartWorld.m_pParent->m_pChild = nullptr;
	m_MacroPracticeStartWorld.m_pParent = nullptr;
	m_MacroPracticeStartWorld.m_pChild = nullptr;
	m_MacroPracticeWorld.m_pParent = nullptr;
	m_MacroPracticeWorld.m_pChild = nullptr;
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
	m_MacroPracticeAccumulator = 0.0f;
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
					&GameClient()->m_Snap.m_aCharacters[ClientId].m_ExtendedData : nullptr;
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
				&GameClient()->m_Snap.m_aCharacters[ClientId].m_ExtendedData : nullptr;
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

	CCollision *pCollision = GameClient()->Collision();
	CGameWorld &World = m_MacroPracticeWorld;
	const int Width = pCollision->GetWidth();
	const int Height = pCollision->GetHeight();

	for(int Y = 0; Y < Height; ++Y)
	{
		for(int X = 0; X < Width; ++X)
		{
			const int Entity = pCollision->Entity(X, Y, LAYER_GAME);
			CPickupData Data{};
			Data.m_Subtype = 0;
			switch(Entity)
			{
			case ENTITY_ARMOR_1: Data.m_Type = POWERUP_ARMOR; break;
			case ENTITY_HEALTH_1: Data.m_Type = POWERUP_HEALTH; break;
			case ENTITY_WEAPON_SHOTGUN: Data.m_Type = POWERUP_WEAPON; Data.m_Subtype = WEAPON_SHOTGUN; break;
			case ENTITY_WEAPON_GRENADE: Data.m_Type = POWERUP_WEAPON; Data.m_Subtype = WEAPON_GRENADE; break;
			case ENTITY_WEAPON_LASER: Data.m_Type = POWERUP_WEAPON; Data.m_Subtype = WEAPON_LASER; break;
			case ENTITY_POWERUP_NINJA: Data.m_Type = POWERUP_NINJA; break;
			case ENTITY_ARMOR_SHOTGUN: Data.m_Type = POWERUP_ARMOR_SHOTGUN; break;
			case ENTITY_ARMOR_GRENADE: Data.m_Type = POWERUP_ARMOR_GRENADE; break;
			case ENTITY_ARMOR_NINJA: Data.m_Type = POWERUP_ARMOR_NINJA; break;
			case ENTITY_ARMOR_LASER: Data.m_Type = POWERUP_ARMOR_LASER; break;
			default: continue;
			}

			Data.m_Pos = vec2(X * 32.0f + 16.0f, Y * 32.0f + 16.0f);
			Data.m_SwitchNumber = 0;

			bool Exists = false;
			for(CPickup *pExisting = static_cast<CPickup *>(World.FindFirst(CGameWorld::ENTTYPE_PICKUP));
				pExisting; pExisting = static_cast<CPickup *>(pExisting->TypeNext()))
			{
				if(distance(pExisting->m_Pos, Data.m_Pos) < 1.0f)
				{
					Exists = true;
					break;
				}
			}
			if(Exists)
				continue;

			const int PickupId = 0x40000000 + Y * Width + X;
			if(World.GetEntity(PickupId, CGameWorld::ENTTYPE_PICKUP))
				continue;

			auto *pPickup = new CPickup(&World, PickupId, &Data);
			if(pPickup)
				World.InsertEntity(pPickup);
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
	const int PrimaryClientId = GameClient()->m_aLocalIds[PrimaryConnection];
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

	// Restore the second local tee from the same historical frame. It must not
	// remain at its present-day position when the macro is rewound or sought.
	if(Frame.m_SecondaryHasState)
	{
		int SecondaryConnection = MacroConnectionFromStoredClientId(Frame.m_SecondaryClientId);
		if(SecondaryConnection < 0 || SecondaryConnection == PrimaryConnection)
			SecondaryConnection = 1 - PrimaryConnection;
		const int SecondaryClientId = GameClient()->m_aLocalIds[SecondaryConnection];
		if(SecondaryClientId < 0 || SecondaryClientId >= MAX_CLIENTS || SecondaryClientId == PrimaryClientId)
			return false;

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
		pSecondary->m_IsMacroPracticeParked = false;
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
	m_MacroPracticeAccumulator = 0.0;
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
			(SecondaryFrameConnection ^ (m_MacroPlaybackManualDummyOverride ? m_MacroPlaybackDummySwapOffset : 0)) : -1;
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
	const bool IsReplayCoinDrop = ReplayRecordedFrame && pReplayFrame && pReplayFrame->m_MoneyDropEvent;
	const bool IsNewCoinDrop = m_MacroPracticeCoinAssist && !ReplayRecordedFrame &&
		pCharacter->GetActiveWeapon() == WEAPON_GUN && (TickInput.m_Fire & 1) &&
		!(pCharacter->GetInput().m_Fire & 1) && !Collision()->IsOnGround(pCharacter->Core()->m_Pos, 14.0f);
	if(IsNewCoinDrop && m_MacroRecording)
		NewFrame.m_MoneyDropEvent = 1;
	if(IsNewCoinDrop || IsReplayCoinDrop)
	{
		// The private FP world has no Zenblock money entity. Recreate the boost
		// locally and show the command as text; never send it to the live server.
		pCharacter->AddVelocity(vec2(0.0f, -14.0f));
		GameClient()->m_Chat.Echo("/money drop 1");
	}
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
		if(PreCore.m_Solo) DDNet.m_Flags |= CHARACTERFLAG_SOLO;
		if(PreCore.m_Jetpack) DDNet.m_Flags |= CHARACTERFLAG_JETPACK;
		if(PreCore.m_CollisionDisabled) DDNet.m_Flags |= CHARACTERFLAG_COLLISION_DISABLED;
		if(PreCore.m_EndlessHook) DDNet.m_Flags |= CHARACTERFLAG_ENDLESS_HOOK;
		if(PreCore.m_EndlessJump) DDNet.m_Flags |= CHARACTERFLAG_ENDLESS_JUMP;
		if(PreCore.m_Super) DDNet.m_Flags |= CHARACTERFLAG_SUPER;
		if(PreCore.m_Invincible) DDNet.m_Flags |= CHARACTERFLAG_INVINCIBLE;
		if(PreCore.m_HammerHitDisabled) DDNet.m_Flags |= CHARACTERFLAG_HAMMER_HIT_DISABLED;
		if(PreCore.m_ShotgunHitDisabled) DDNet.m_Flags |= CHARACTERFLAG_SHOTGUN_HIT_DISABLED;
		if(PreCore.m_GrenadeHitDisabled) DDNet.m_Flags |= CHARACTERFLAG_GRENADE_HIT_DISABLED;
		if(PreCore.m_LaserHitDisabled) DDNet.m_Flags |= CHARACTERFLAG_LASER_HIT_DISABLED;
		if(PreCore.m_HookHitDisabled) DDNet.m_Flags |= CHARACTERFLAG_HOOK_HIT_DISABLED;
		if(PreCore.m_HasTelegunGun) DDNet.m_Flags |= CHARACTERFLAG_TELEGUN_GUN;
		if(PreCore.m_HasTelegunGrenade) DDNet.m_Flags |= CHARACTERFLAG_TELEGUN_GRENADE;
		if(PreCore.m_HasTelegunLaser) DDNet.m_Flags |= CHARACTERFLAG_TELEGUN_LASER;
		if(PreCore.m_LiveFrozen) DDNet.m_Flags |= CHARACTERFLAG_MOVEMENTS_DISABLED;
		if(PreCore.m_IsInFreeze) DDNet.m_Flags |= CHARACTERFLAG_IN_FREEZE;
		if(PreCore.m_aWeapons[WEAPON_HAMMER].m_Got) DDNet.m_Flags |= CHARACTERFLAG_WEAPON_HAMMER;
		if(PreCore.m_aWeapons[WEAPON_GUN].m_Got) DDNet.m_Flags |= CHARACTERFLAG_WEAPON_GUN;
		if(PreCore.m_aWeapons[WEAPON_SHOTGUN].m_Got) DDNet.m_Flags |= CHARACTERFLAG_WEAPON_SHOTGUN;
		if(PreCore.m_aWeapons[WEAPON_GRENADE].m_Got) DDNet.m_Flags |= CHARACTERFLAG_WEAPON_GRENADE;
		if(PreCore.m_aWeapons[WEAPON_LASER].m_Got) DDNet.m_Flags |= CHARACTERFLAG_WEAPON_LASER;
		if(PreCore.m_aWeapons[WEAPON_NINJA].m_Got) DDNet.m_Flags |= CHARACTERFLAG_WEAPON_NINJA;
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
			const bool HasSecondaryAction = OtherInput.m_Direction != 0 || OtherInput.m_Jump != 0 ||
				OtherInput.m_Hook != 0 || (OtherInput.m_Fire & 1) != 0 ||
				OtherInput.m_WantedWeapon != 0 || (OtherInput.m_NextWeapon & 1) != 0 ||
				(OtherInput.m_PrevWeapon & 1) != 0;
			if(HasSecondaryAction)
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

	++m_MacroPracticeWorld.m_GameTick;
	m_MacroPracticeWorld.Tick();
	if(PracticeTripleflyHammer)
		OnTripleflyHammerPacketSent();
	if(m_MacroPracticeFlyReleasePending)
		m_MacroPracticeFlyReleasePending = false;
	++m_MacroPracticeTick;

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
		const int64_t ElapsedCounter = std::max<int64_t>(0, time_get() - m_MacroRecordingStartTime);
		const int64_t ElapsedMilliseconds = ElapsedCounter * 1000 / time_freq();
		m_vMacroFrameTimesMs.push_back((uint32_t)std::min<int64_t>(ElapsedMilliseconds, std::numeric_limits<uint32_t>::max()));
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
	m_vMacroFrameTimesMs.clear();
	m_MacroRecordingStartTime = time_get();
	str_copy(m_aRecordingMacroName, aName);
	// Capture every 50 Hz physics/input frame so short presses are not lost.
	// The selected rate controls FP practice and subsequent playback speed.
	m_MacroRecordingRate = SERVER_TICK_SPEED;
	m_MacroPlaybackRate = MacroPracticeRate();
	m_MacroRecording = true;
	m_MacroRecordingPaused = false;
	m_MacroPlaying = false;
	m_MacroPlaybackLive = false;
	m_MacroPlaybackStartPending = false;
	m_MacroPlaybackPaused = false;
	if(ReplacingExistingMacro)
		GameClient()->Echo("Макрос с таким именем будет заменён после сохранения новой записи.");
	m_MacroPlaybackIndex = 0;
	m_MacroDisplayedTick = 0;
	m_MacroPracticeAccumulator = 0.0;
	m_MacroPracticeLastServerTick = Client()->PredGameTick(g_Config.m_ClDummy);
	m_MacroPracticeLastUpdateTime = time_get();
	GameClient()->Echo(Localize("Запись началась."));
	return true;
}

void CControls::StopMacroRecording(bool RestorePlaybackView)
{
	const bool WasRecording = m_MacroRecording;
	const bool WasPlaying = m_MacroPlaying;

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
	const uint32_t RecordedRate = (uint32_t)std::clamp(m_MacroRecordingRate, 1, (int)SERVER_TICK_SPEED);
	std::vector<uint32_t> vFrameTimesMs = m_vMacroFrameTimesMs;
	if(vFrameTimesMs.size() != Count)
	{
		vFrameTimesMs.resize(Count);
		for(uint32_t i = 0; i < Count; ++i)
			vFrameTimesMs[i] = (uint32_t)((uint64_t)i * 1000 / RecordedRate);
	}
	const bool Written = io_write(File, &Magic, sizeof(Magic)) == sizeof(Magic) &&
		io_write(File, &Version, sizeof(Version)) == sizeof(Version) &&
		io_write(File, &Count, sizeof(Count)) == sizeof(Count) &&
		io_write(File, m_aMacroMapName, sizeof(m_aMacroMapName)) == sizeof(m_aMacroMapName) &&
		io_write(File, &RecordedRate, sizeof(RecordedRate)) == sizeof(RecordedRate) &&
		io_write(File, m_vMacroFrames.data(), Count * sizeof(SMacroFrame)) == Count * sizeof(SMacroFrame) &&
		io_write(File, vFrameTimesMs.data(), Count * sizeof(uint32_t)) == Count * sizeof(uint32_t);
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
	if(m_MacroPlaying || m_MacroPlaybackLive)
		StopMacroRecording();
	if(m_MacroPracticeActive)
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
		(Version == 9 || Version == 10 || Version == 11 || Version == 12 || Version == 13 || Version == MACRO_FILE_VERSION);

	if(ReadOk)
		ReadOk = io_read(File, aStoredMapName, sizeof(aStoredMapName)) == sizeof(aStoredMapName);
	if(ReadOk)
		ReadOk = io_read(File, &RecordedRate, sizeof(RecordedRate)) == sizeof(RecordedRate) &&
			RecordedRate >= 1 && RecordedRate <= SERVER_TICK_SPEED;
	aStoredMapName[sizeof(aStoredMapName) - 1] = '\0';

	const int64_t HeaderBytes = (int64_t)sizeof(Magic) + sizeof(Version) + sizeof(Count) +
		(int64_t)sizeof(aStoredMapName) + (int64_t)sizeof(RecordedRate);
	const int64_t FrameBytes = (int64_t)Count *
		(Version >= 14 ? (int64_t)sizeof(SMacroFrame) : Version >= 12 ? (int64_t)sizeof(SMacroFrameV13) : Version == 11 ? (int64_t)sizeof(SMacroFrameV11) : Version == 10 ? (int64_t)sizeof(SMacroFrameV10) : (int64_t)sizeof(SMacroFrameV9));
	const int64_t TimestampBytes = Version >= 13 ? (int64_t)Count * (int64_t)sizeof(uint32_t) : 0;
	if(ReadOk && FileLength != HeaderBytes + FrameBytes + TimestampBytes)
		ReadOk = false;

	std::vector<SMacroFrame> vLoadedFrames;
	std::vector<uint32_t> vLoadedFrameTimesMs;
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
		vLoadedFrameTimesMs.resize(Count);
		if(Version >= 13)
			ReadOk = io_read(File, vLoadedFrameTimesMs.data(), TimestampBytes) == TimestampBytes;
		else
		{
			for(uint32_t i = 0; i < Count; ++i)
				vLoadedFrameTimesMs[i] = (uint32_t)((uint64_t)i * 1000 / RecordedRate);
		}
	}
	io_close(File);

	if(!ReadOk || vLoadedFrames.empty())
	{
		GameClient()->Echo("Макрос повреждён или использует неподдерживаемый формат.");
		return false;
	}

	const char *pCurrentMap = GameClient()->Map()->BaseName();
	if(aStoredMapName[0] && pCurrentMap && str_comp_nocase(aStoredMapName, pCurrentMap) != 0)
	{
		char aMessage[220];
		str_format(aMessage, sizeof(aMessage),
			"Макрос записан на карте «%s», сейчас открыта «%s». Запуск разрешён, но физика и тайминги карты могут отличаться.",
			aStoredMapName, pCurrentMap);
		GameClient()->Echo(aMessage);
	}

	for(const SMacroFrame &Frame : vLoadedFrames)
	{
		const int Connection = MacroConnectionFromStoredClientId(Frame.m_ClientId);
		if(Connection == 1 && GameClient()->m_aLocalIds[1] < 0)
		{
			GameClient()->Echo("Этот макрос использует дамми. Подключи дамми перед запуском.");
			return false;
		}
	}

	// Start on the same connection that performed the first recorded tick.
	// Replay is input-only: the server owns movement, physics, hooks and weapons.
	int PlaybackDummy = std::clamp(g_Config.m_ClDummy, 0, NUM_DUMMIES - 1);
	const int FirstFrameConnection = MacroConnectionFromStoredClientId(vLoadedFrames.front().m_ClientId);
	if(FirstFrameConnection >= 0)
		PlaybackDummy = FirstFrameConnection;
	const int PlaybackLocalId = GameClient()->m_aLocalIds[PlaybackDummy];
	if(PlaybackLocalId < 0 || PlaybackLocalId >= MAX_CLIENTS ||
		!GameClient()->m_PredictedWorld.GetCharacterById(PlaybackLocalId))
	{
		GameClient()->Echo("Для воспроизведения нужен доступный персонаж: основной тии или дамми.");
		return false;
	}

	m_vMacroFrames = std::move(vLoadedFrames);
	m_vMacroFrameTimesMs = std::move(vLoadedFrameTimesMs);
	// The same imported controls are used for manual overrides during playback.
	ImportMacroBinds();
	str_copy(m_aMacroMapName, aStoredMapName[0] ? aStoredMapName : pCurrentMap);
	m_MacroRecordingRate = std::clamp((int)RecordedRate, 1, (int)SERVER_TICK_SPEED);
	m_MacroPlaybackRate = Version >= 14 ? MacroPracticeRate() : m_MacroRecordingRate;

	m_MacroPlaybackOriginalDummy = g_Config.m_ClDummy;
	m_MacroPlaybackManualDummyOverride = false;
	m_MacroPlaybackDummySwapOffset = 0;
	for(int Dummy = 0; Dummy < NUM_DUMMIES; ++Dummy)
	{
		m_aMacroPlaybackSavedMousePos[Dummy] = m_aMousePos[Dummy];
		m_aMacroPlaybackSavedShowHookColl[Dummy] = m_aShowHookColl[Dummy];
	}
	m_MacroPlaybackSavedMousePosValid = true;
	m_MacroPlaybackSavedShowHookCollValid = true;
	g_Config.m_ClDummy = PlaybackDummy;
	m_MacroPlaybackDummy = PlaybackDummy;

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

	CNetObj_PlayerInput Neutral = m_aLastData[PlaybackDummy];
	Neutral.m_Direction = 0;
	Neutral.m_Jump = 0;
	Neutral.m_Hook = 0;
	Neutral.m_WantedWeapon = 0;
	Neutral.m_PlayerFlags = PLAYERFLAG_PLAYING;
	Neutral.m_TargetX = 1;
	Neutral.m_TargetY = 0;
	if(Neutral.m_Fire & 1) ++Neutral.m_Fire;
	if(Neutral.m_NextWeapon & 1) ++Neutral.m_NextWeapon;
	if(Neutral.m_PrevWeapon & 1) ++Neutral.m_PrevWeapon;
	Neutral.m_Fire &= INPUT_STATE_MASK;
	Neutral.m_NextWeapon &= INPUT_STATE_MASK;
	Neutral.m_PrevWeapon &= INPUT_STATE_MASK;
	m_aInputData[PlaybackDummy] = Neutral;
	m_aInputDirectionLeft[PlaybackDummy] = false;
	m_aInputDirectionRight[PlaybackDummy] = false;
	m_aManualHook[PlaybackDummy] = false;

	m_MacroPlaybackIndex = 0;
	m_MacroStartFrameIndex = 0;
	m_MacroDisplayedTick = 1;
	m_MacroCurrentFrame = {};
	m_MacroHasCurrentFrame = false;
	m_MacroHoldCurrentFrame = false;
	m_MacroPlaybackSeekTargetIndex = -1;
	m_MacroStopAtTickArmed = false;
	m_MacroPlaybackPaused = false;
	m_MacroPlaybackManualDummyOverride = false;
	m_MacroPlaybackOwnsDummy = false;
	m_MacroPlaybackOwnsPractice = false;
	m_MacroPlaybackHistoryAvailable = true;
	m_MacroPlaybackStartPending = true;
	m_MacroPlaybackLastTick = Client()->PredGameTick(PlaybackDummy);
	m_MacroPracticeAccumulator = 0.0;
	m_MacroPracticeLastServerTick = Client()->PredGameTick(PlaybackDummy);
	m_MacroPracticeWaiting = false;
	m_MacroRecording = false;
	m_MacroRecordingPaused = false;
	m_MacroPlaying = true;
	m_MacroPlaybackLive = true;
	m_aRecordingMacroName[0] = '\0';

	char aMessage[160];
	str_format(aMessage, sizeof(aMessage), "Запущен макрос «%s»: %d тиков, скорость %d тик/с.",
		aName, (int)m_vMacroFrames.size(), m_MacroPlaybackRate);
	GameClient()->Echo(aMessage);
	return true;
}
bool CControls::DeleteMacro(const char *pName)
{
	char aPath[160];
	if(!MacroFilePath(pName, aPath, sizeof(aPath)) || IsMacroPinned(pName))
		return false;
	return Storage()->RemoveFile(aPath, IStorage::TYPE_SAVE);
}

bool CControls::SearchMacroCatalog(const char *pQuery)
{
	if(m_pMacroShareRequest || !pQuery)
		return false;

	str_copy(m_aMacroCatalogSearch, pQuery);
	std::unique_ptr<IHttpRequest> pRequest = CreateHttpRequest("https://pste.us/api/v1/pastes?page=1&limit=250&scope=public");
	pRequest->Timeout(CTimeout{5000, 30000, 500, 10});
	pRequest->MaxResponseSize(4 * 1024 * 1024);
	pRequest->Header("Accept: application/json");
	pRequest->WriteToMemory();

	m_vMacroOnline.clear();
	m_pMacroShareRequest = std::shared_ptr<IHttpRequest>(std::move(pRequest));
	m_MacroShareOperation = EMacroShareOperation::CATALOG_SEARCH;
	str_copy(m_aMacroShareStatus, "Поиск в общем каталоге макросов…");
	Http()->Run(m_pMacroShareRequest);
	return true;
}

bool CControls::DownloadMacroFromCatalog(int Index, const char *pFolder)
{
	if(m_pMacroShareRequest || Index < 0 || Index >= (int)m_vMacroOnline.size() ||
		m_MacroRecording || m_MacroPlaying || m_MacroPlaybackLive)
		return false;

	const SMacroOnlineInfo &Info = m_vMacroOnline[Index];
	if(!IsMacroCatalogRawUrl(Info.m_aRawUrl))
	{
		str_copy(m_aMacroShareStatus, "Ссылка на макрос в каталоге недействительна.");
		return false;
	}

	const char *pFolderName = pFolder && pFolder[0] ? pFolder : nullptr;
	if(pFolderName && !CreateMacroFolder(pFolderName))
	{
		str_copy(m_aMacroShareStatus, "Не удалось открыть папку для скачанного макроса.");
		return false;
	}

	char aName[96];
	char aPath[160];
	bool FoundName = false;
	for(int Suffix = 1; Suffix <= 500; ++Suffix)
	{
		char aBaseName[80];
		if(Suffix == 1)
			str_copy(aBaseName, Info.m_aName);
		else
			str_format(aBaseName, sizeof(aBaseName), "%s_%d", Info.m_aName, Suffix);
		if(pFolderName)
			str_format(aName, sizeof(aName), "%s/%s", pFolderName, aBaseName);
		else
			str_copy(aName, aBaseName);
		if(!MacroFilePath(aName, aPath, sizeof(aPath)))
			continue;
		if(!Storage()->FileExists(aPath, IStorage::TYPE_SAVE) && !IsMacroPinned(aName))
		{
			FoundName = true;
			break;
		}
	}
	if(!FoundName)
	{
		str_copy(m_aMacroShareStatus, "Не удалось подобрать свободное имя для макроса.");
		return false;
	}

	std::unique_ptr<IHttpRequest> pRequest = CreateHttpRequest(Info.m_aRawUrl);
	pRequest->Timeout(CTimeout{5000, 30000, 500, 10});
	pRequest->MaxResponseSize(12 * 1024 * 1024);
	pRequest->WriteToMemory();
	str_copy(m_aMacroDownloadName, aName);
	m_pMacroShareRequest = std::shared_ptr<IHttpRequest>(std::move(pRequest));
	m_MacroShareOperation = EMacroShareOperation::CATALOG_DOWNLOAD;
	str_format(m_aMacroShareStatus, sizeof(m_aMacroShareStatus), "Скачивание «%s» из каталога…", Info.m_aName);
	Http()->Run(m_pMacroShareRequest);
	return true;
}

bool CControls::UploadMacro(const char *pName)
{
	if(m_pMacroShareRequest || m_MacroRecording || m_MacroPlaying || m_MacroPlaybackLive)
		return false;

	char aPath[160];
	if(!MacroFilePath(pName, aPath, sizeof(aPath)))
		return false;

	IOHANDLE File = Storage()->OpenFile(aPath, IOFLAG_READ, IStorage::TYPE_SAVE);
	if(!File)
		return false;
	const int64_t FileLength = io_length(File);
	if(FileLength <= 0 || FileLength > 8 * 1024 * 1024)
	{
		io_close(File);
		str_copy(m_aMacroShareStatus, "Файл макроса слишком большой или пустой.");
		return false;
	}

	std::vector<unsigned char> vMacro((size_t)FileLength);
	const bool ReadOk = io_read(File, vMacro.data(), (unsigned)FileLength) == (unsigned)FileLength;
	io_close(File);
	if(!ReadOk || vMacro.size() < sizeof(uint32_t) * 3 + 64 + sizeof(uint32_t))
	{
		str_copy(m_aMacroShareStatus, "Не удалось прочитать файл макроса.");
		return false;
	}

	uint32_t Magic = 0;
	uint32_t Version = 0;
	uint32_t Count = 0;
	uint32_t RecordedRate = 0;
	char aMapName[64]{};
	size_t HeaderOffset = 0;
	mem_copy(&Magic, vMacro.data() + HeaderOffset, sizeof(Magic));
	HeaderOffset += sizeof(Magic);
	mem_copy(&Version, vMacro.data() + HeaderOffset, sizeof(Version));
	HeaderOffset += sizeof(Version);
	mem_copy(&Count, vMacro.data() + HeaderOffset, sizeof(Count));
	HeaderOffset += sizeof(Count);
	mem_copy(aMapName, vMacro.data() + HeaderOffset, sizeof(aMapName));
	HeaderOffset += sizeof(aMapName);
	mem_copy(&RecordedRate, vMacro.data() + HeaderOffset, sizeof(RecordedRate));
	aMapName[sizeof(aMapName) - 1] = '\0';
	if(Magic != MACRO_FILE_MAGIC || Count == 0 || Count > MACRO_MAX_FILE_FRAMES ||
		(Version != 9 && Version != 10 && Version != 11 && Version != 12 && Version != 13 && Version != MACRO_FILE_VERSION) ||
		RecordedRate < 1 || RecordedRate > SERVER_TICK_SPEED)
	{
		str_copy(m_aMacroShareStatus, "Файл не является поддерживаемым макросом Sparki.");
		return false;
	}

	const char *pBaseName = strrchr(pName, '/');
	SanitizeMacroCatalogName(pBaseName ? pBaseName + 1 : pName,
		m_aMacroPendingUploadName, sizeof(m_aMacroPendingUploadName));
	if(!m_aMacroPendingUploadName[0])
	{
		str_copy(m_aMacroShareStatus, "Не удалось определить название макроса.");
		return false;
	}
	str_copy(m_aMacroPendingUploadMap, aMapName);
	m_MacroPendingUploadTicks = (int)Count;
	m_aMacroPendingRawUrl[0] = '\0';

	static constexpr char BOUNDARY[] = "----SparkiMacroCatalog-8c41e7b2";
	std::string Body;
	Body.reserve(vMacro.size() + 512);
	Body += "--";
	Body += BOUNDARY;
	Body += "\r\n";
	Body += "Content-Disposition: form-data; name=\"file\"; filename=\"macro.dmacro\"\r\n";
	Body += "Content-Type: application/octet-stream\r\n\r\n";
	Body.append(reinterpret_cast<const char *>(vMacro.data()), vMacro.size());
	Body += "\r\n--";
	Body += BOUNDARY;
	Body += "--\r\n";

	std::unique_ptr<IHttpRequest> pRequest = CreateHttpRequest("https://pste.us/?json");
	pRequest->Post(reinterpret_cast<const unsigned char *>(Body.data()), Body.size());
	char aContentType[128];
	str_format(aContentType, sizeof(aContentType), "multipart/form-data; boundary=%s", BOUNDARY);
	pRequest->HeaderString("Content-Type", aContentType);
	pRequest->Header("Accept: application/json");
	pRequest->Timeout(CTimeout{5000, 60000, 500, 10});
	pRequest->MaxResponseSize(64 * 1024);
	pRequest->WriteToMemory();

	m_pMacroShareRequest = std::shared_ptr<IHttpRequest>(std::move(pRequest));
	m_MacroShareOperation = EMacroShareOperation::CATALOG_UPLOAD_FILE;
	str_format(m_aMacroShareStatus, sizeof(m_aMacroShareStatus), "Публикую «%s» в общий каталог…", m_aMacroPendingUploadName);
	Http()->Run(m_pMacroShareRequest);
	return true;
}

bool CControls::DownloadSharedMacro(const char *pUrl, const char *pName)
{
	if(m_pMacroShareRequest || !pUrl || !pUrl[0] || !pName || !pName[0] ||
		m_MacroRecording || m_MacroPlaying || m_MacroPlaybackLive)
		return false;

	// Only accept direct Catbox links; no arbitrary URLs are fetched.
	const std::string Url(pUrl);
	const std::string HostPrefix = "https://files.catbox.moe/";
	if(Url.compare(0, HostPrefix.size(), HostPrefix) != 0 ||
		Url.find_first_of("?#") != std::string::npos ||
		Url.size() <= HostPrefix.size())
	{
		str_copy(m_aMacroShareStatus, "Вставь прямую ссылку files.catbox.moe.");
		return false;
	}

	char aPath[160];
	if(!MacroFilePath(pName, aPath, sizeof(aPath)))
	{
		str_copy(m_aMacroShareStatus, "Недопустимое имя для скачанного макроса.");
		return false;
	}
	if(Storage()->FileExists(aPath, IStorage::TYPE_SAVE) || IsMacroPinned(pName))
	{
		str_copy(m_aMacroShareStatus, "Макрос с таким именем уже существует.");
		return false;
	}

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
		{
			str_copy(m_aMacroShareStatus, "Не удалось создать папку для макроса.");
			return false;
		}
	}
	else
		Storage()->CreateFolder("macros", IStorage::TYPE_SAVE);

	std::unique_ptr<IHttpRequest> pRequest = CreateHttpRequest(pUrl);
	pRequest->Timeout(CTimeout{5000, 30000, 500, 10});
	pRequest->MaxResponseSize(12 * 1024 * 1024);
	pRequest->WriteToMemory();

	str_copy(m_aMacroDownloadName, pName);
	m_pMacroShareRequest = std::shared_ptr<IHttpRequest>(std::move(pRequest));
	m_MacroShareOperation = EMacroShareOperation::DOWNLOAD;
	str_format(m_aMacroShareStatus, sizeof(m_aMacroShareStatus), "Скачивание макроса «%s»…", pName);
	Http()->Run(m_pMacroShareRequest);
	return true;
}

bool CControls::SaveDownloadedMacro(const unsigned char *pData, size_t DataLength, const char *pName)
{
	if(!pData || DataLength < sizeof(uint32_t) * 3 + 64 + sizeof(uint32_t))
		return false;

	size_t Offset = 0;
	uint32_t Magic = 0;
	uint32_t Version = 0;
	uint32_t Count = 0;
	uint32_t RecordedRate = 0;
	char aMapName[64]{};
	auto ReadField = [&](void *pOut, size_t Size) {
		if(Offset + Size > DataLength)
			return false;
		mem_copy(pOut, pData + Offset, Size);
		Offset += Size;
		return true;
	};
	if(!ReadField(&Magic, sizeof(Magic)) || !ReadField(&Version, sizeof(Version)) ||
		!ReadField(&Count, sizeof(Count)) || !ReadField(aMapName, sizeof(aMapName)) ||
		!ReadField(&RecordedRate, sizeof(RecordedRate)))
		return false;
	if(Magic != MACRO_FILE_MAGIC || Count == 0 || Count > MACRO_MAX_FILE_FRAMES ||
		(Version != 9 && Version != 10 && Version != 11 && Version != 12 && Version != 13 && Version != MACRO_FILE_VERSION) ||
		RecordedRate < 1 || RecordedRate > SERVER_TICK_SPEED)
		return false;

	const size_t FrameSize = Version >= 14 ? sizeof(SMacroFrame) :
		Version >= 12 ? sizeof(SMacroFrameV13) :
		Version == 11 ? sizeof(SMacroFrameV11) :
		Version == 10 ? sizeof(SMacroFrameV10) : sizeof(SMacroFrameV9);
	const size_t TimestampSize = Version >= 13 ? (size_t)Count * sizeof(uint32_t) : 0;
	if(Count > (DataLength - Offset) / FrameSize || Offset + (size_t)Count * FrameSize + TimestampSize != DataLength)
		return false;

	char aPath[160];
	if(!MacroFilePath(pName, aPath, sizeof(aPath)) ||
		Storage()->FileExists(aPath, IStorage::TYPE_SAVE) || IsMacroPinned(pName))
		return false;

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
	else
		Storage()->CreateFolder("macros", IStorage::TYPE_SAVE);

	IOHANDLE File = Storage()->OpenFile(aPath, IOFLAG_WRITE, IStorage::TYPE_SAVE);
	if(!File)
		return false;
	const bool Written = io_write(File, pData, (unsigned)DataLength) == DataLength;
	io_close(File);
	if(!Written)
	{
		Storage()->RemoveFile(aPath, IStorage::TYPE_SAVE);
		return false;
	}
	return true;
}

void CControls::ProcessMacroShareRequest()
{
	if(!m_pMacroShareRequest || !m_pMacroShareRequest->Done())
		return;

	const EMacroShareOperation Operation = m_MacroShareOperation;
	if(m_pMacroShareRequest->State() != EHttpState::DONE)
	{
		str_copy(m_aMacroShareStatus, "Не удалось выполнить онлайн-операцию. Проверь подключение и попробуй ещё раз.");
		m_pMacroShareRequest.reset();
		m_aMacroDownloadName[0] = '\0';
		GameClient()->Echo(m_aMacroShareStatus);
		return;
	}

	unsigned char *pData = nullptr;
	size_t DataLength = 0;
	m_pMacroShareRequest->Result(&pData, &DataLength);

	if(Operation == EMacroShareOperation::CATALOG_UPLOAD_FILE)
	{
		json_value *pJson = pData && DataLength ? JsonParse(reinterpret_cast<const char *>(pData), DataLength) : nullptr;
		const json_value *pDataObject = pJson ? json_object_get(pJson, "data") : nullptr;
		const char *pRawUrl = pJson ? MacroCatalogJsonString(pJson, "url") : "";
		if(!pRawUrl[0] && pDataObject && pDataObject->type == json_object)
			pRawUrl = MacroCatalogJsonString(pDataObject, "url");
		if((!pRawUrl[0] || !IsMacroCatalogRawUrl(pRawUrl)) && pData && DataLength)
		{
			std::string Plain(reinterpret_cast<const char *>(pData), DataLength);
			while(!Plain.empty() && (Plain.back() == '\r' || Plain.back() == '\n' || Plain.back() == ' ' || Plain.back() == '\t'))
				Plain.pop_back();
			if(IsMacroCatalogRawUrl(Plain.c_str()))
				str_copy(m_aMacroPendingRawUrl, Plain.c_str());
		}
		else if(pRawUrl[0] && IsMacroCatalogRawUrl(pRawUrl))
			str_copy(m_aMacroPendingRawUrl, pRawUrl);
		if(pJson)
			json_value_free(pJson);

		if(!IsMacroCatalogRawUrl(m_aMacroPendingRawUrl))
		{
			str_copy(m_aMacroShareStatus, "Файл загружен, но сервер не вернул корректную ссылку на него.");
			m_pMacroShareRequest.reset();
			GameClient()->Echo(m_aMacroShareStatus);
			return;
		}

		char aTitle[192];
		char aContent[512];
		char aEscapedTitle[384];
		char aEscapedContent[1024];
		char aBody[1600];
		str_format(aTitle, sizeof(aTitle), "%s%s", MACRO_CATALOG_TITLE_PREFIX, m_aMacroPendingUploadName);
		str_format(aContent, sizeof(aContent), "%s\nRAW=%s\nMAP=%s\nTICKS=%d\n",
			MACRO_CATALOG_CONTENT_PREFIX, m_aMacroPendingRawUrl, m_aMacroPendingUploadMap, m_MacroPendingUploadTicks);
		EscapeJson(aEscapedTitle, sizeof(aEscapedTitle), aTitle);
		EscapeJson(aEscapedContent, sizeof(aEscapedContent), aContent);
		str_format(aBody, sizeof(aBody),
			"{\"title\":\"%s\",\"content\":\"%s\",\"expires_in\":\"never\",\"is_public\":true,\"language\":\"text\"}",
			aEscapedTitle, aEscapedContent);

		std::unique_ptr<IHttpRequest> pRequest = CreateHttpRequest("https://pste.us/api/v1/pastes");
		pRequest->Post(reinterpret_cast<const unsigned char *>(aBody), str_length(aBody));
		pRequest->HeaderString("Content-Type", "application/json");
		pRequest->Header("Accept: application/json");
		pRequest->Timeout(CTimeout{5000, 30000, 500, 10});
		pRequest->MaxResponseSize(64 * 1024);
		pRequest->WriteToMemory();
		m_pMacroShareRequest = std::shared_ptr<IHttpRequest>(std::move(pRequest));
		m_MacroShareOperation = EMacroShareOperation::CATALOG_PUBLISH_ENTRY;
		str_copy(m_aMacroShareStatus, "Файл загружен. Добавляю запись в общий каталог…");
		Http()->Run(m_pMacroShareRequest);
		return;
	}

	if(Operation == EMacroShareOperation::CATALOG_PUBLISH_ENTRY)
	{
		json_value *pJson = pData && DataLength ? JsonParse(reinterpret_cast<const char *>(pData), DataLength) : nullptr;
		const json_value *pOk = pJson && pJson->type == json_object ? json_object_get(pJson, "ok") : nullptr;
		const json_value *pDataObject = pJson && pJson->type == json_object ? json_object_get(pJson, "data") : nullptr;
		const json_value *pId = pJson && pJson->type == json_object ? json_object_get(pJson, "id") : nullptr;
		if(!pId && pDataObject && pDataObject->type == json_object)
			pId = json_object_get(pDataObject, "id");
		char aError[128];
		str_copy(aError, pJson && pJson->type == json_object ? MacroCatalogJsonString(pJson, "message") : "", sizeof(aError));
		if(!aError[0] && pJson && pJson->type == json_object)
			str_copy(aError, MacroCatalogJsonString(pJson, "error"), sizeof(aError));
		const bool Published = (pOk && pOk->type == json_boolean && json_boolean_get(pOk) != 0) ||
			(pId && pId->type != json_null);
		if(pJson)
			json_value_free(pJson);

		m_pMacroShareRequest.reset();
		m_aMacroShareLink[0] = '\0';
		if(Published)
		{
			str_format(m_aMacroShareStatus, sizeof(m_aMacroShareStatus),
				"Публикация «%s» принята. Проверяю появление в общем каталоге…",
				m_aMacroPendingUploadName);
			GameClient()->Echo(m_aMacroShareStatus);
			// Verify visibility with a fresh GET instead of claiming success
			// based only on the create response.
			SearchMacroCatalog("");
		}
		else
		{
			str_format(m_aMacroShareStatus, sizeof(m_aMacroShareStatus),
				"Сервис не подтвердил публикацию: %s",
				aError[0] ? aError : "ошибка ответа API");
			GameClient()->Echo(m_aMacroShareStatus);
		}
		return;
	}

	if(Operation == EMacroShareOperation::CATALOG_SEARCH)
	{
		json_value *pJson = pData && DataLength ? JsonParse(reinterpret_cast<const char *>(pData), DataLength) : nullptr;
		if(!pJson)
		{
			m_vMacroOnline.clear();
			str_copy(m_aMacroShareStatus, "Каталог вернул некорректный ответ.");
		}
		else
		{
			const json_value *pDataObject = pJson->type == json_object ? json_object_get(pJson, "data") : nullptr;
			const json_value *pPastes = nullptr;
			if(pDataObject && pDataObject->type == json_array)
				pPastes = pDataObject;
			else if(pDataObject && pDataObject->type == json_object)
			{
				pPastes = json_object_get(pDataObject, "pastes");
				if(!pPastes)
					pPastes = json_object_get(pDataObject, "items");
				if(!pPastes)
				{
					const json_value *pNestedData = json_object_get(pDataObject, "data");
					if(pNestedData && pNestedData->type == json_array)
						pPastes = pNestedData;
				}
			}
			if(!pPastes && pJson->type == json_object)
				pPastes = json_object_get(pJson, "pastes");
			if(!pPastes && pJson->type == json_array)
				pPastes = pJson;

			std::vector<SMacroOnlineInfo> vResults;
			const char *pQuery = m_aMacroCatalogSearch;
			if(pPastes && pPastes->type == json_array)
			{
				for(int i = 0; i < json_array_length(pPastes); ++i)
				{
					const json_value *pItem = json_array_get(pPastes, i);
					if(!pItem || pItem->type != json_object)
						continue;
					const char *pTitle = MacroCatalogJsonString(pItem, "title");
					const char *pContent = MacroCatalogJsonString(pItem, "content");
					const json_value *pIsPublic = json_object_get(pItem, "is_public");
					const json_value *pIsLink = json_object_get(pItem, "is_link");
					if((pIsPublic && pIsPublic->type == json_boolean && !json_boolean_get(pIsPublic)) ||
						(pIsLink && pIsLink->type == json_boolean && json_boolean_get(pIsLink)) ||
						!str_startswith(pTitle, MACRO_CATALOG_TITLE_PREFIX) ||
						!str_startswith(pContent, MACRO_CATALOG_CONTENT_PREFIX))
						continue;

					SMacroOnlineInfo Info;
					SanitizeMacroCatalogName(pTitle + str_length(MACRO_CATALOG_TITLE_PREFIX), Info.m_aName, sizeof(Info.m_aName));
					if(!Info.m_aName[0])
						continue;
					char aRawUrl[192] = "";
					char aMapName[64] = "";
					char aTickCount[32] = "";
					if(!MacroCatalogReadLine(pContent, "RAW=", aRawUrl, sizeof(aRawUrl)) ||
						!IsMacroCatalogRawUrl(aRawUrl))
						continue;
					MacroCatalogReadLine(pContent, "MAP=", aMapName, sizeof(aMapName));
					MacroCatalogReadLine(pContent, "TICKS=", aTickCount, sizeof(aTickCount));
					str_copy(Info.m_aRawUrl, aRawUrl);
					str_copy(Info.m_aMapName, aMapName[0] ? aMapName : "Карта не указана");
					str_toint(aTickCount, &Info.m_TickCount);
					if(pQuery[0] && !str_find_nocase(Info.m_aName, pQuery) &&
						!str_find_nocase(Info.m_aMapName, pQuery))
						continue;
					vResults.push_back(Info);
				}
			}
			m_vMacroOnline = std::move(vResults);
			if(!pPastes || pPastes->type != json_array)
			{
				const char *pMessage = pJson->type == json_object ? MacroCatalogJsonString(pJson, "message") : "";
				const char *pError = pJson->type == json_object ? MacroCatalogJsonString(pJson, "error") : "";
				char aMessage[192];
				str_format(aMessage, sizeof(aMessage), "Каталог не вернул список: %s",
					pMessage[0] ? pMessage : pError[0] ? pError : "неизвестный формат ответа");
				str_copy(m_aMacroShareStatus, aMessage);
			}
			else if(m_vMacroOnline.empty())
				str_copy(m_aMacroShareStatus, "Публичный каталог обновлён. В последних 250 записях Sparki-макросов не найдено.");
			else
			{
				char aMessage[160];
				str_format(aMessage, sizeof(aMessage), "Найдено макросов: %d. Проверены последние 250 публичных записей.",
					(int)m_vMacroOnline.size());
				str_copy(m_aMacroShareStatus, aMessage);
			}
			json_value_free(pJson);
		}
		m_pMacroShareRequest.reset();
		GameClient()->Echo(m_aMacroShareStatus);
		return;
	}

	if(Operation == EMacroShareOperation::DOWNLOAD ||
		Operation == EMacroShareOperation::CATALOG_DOWNLOAD)
	{
		if(SaveDownloadedMacro(pData, DataLength, m_aMacroDownloadName))
			str_format(m_aMacroShareStatus, sizeof(m_aMacroShareStatus),
				"Макрос «%s» скачан и добавлен в библиотеку.", m_aMacroDownloadName);
		else
			str_copy(m_aMacroShareStatus, "Файл не похож на поддерживаемый макрос или имя уже занято.");
		m_pMacroShareRequest.reset();
		m_aMacroDownloadName[0] = '\0';
		GameClient()->Echo(m_aMacroShareStatus);
		return;
	}

	// Compatibility with older Catbox uploads created by older UI versions.
	if(Operation == EMacroShareOperation::UPLOAD)
	{
		std::string Link;
		if(pData && DataLength > 0)
			Link.assign(reinterpret_cast<const char *>(pData), DataLength);
		while(!Link.empty() && (Link.back() == '\r' || Link.back() == '\n' || Link.back() == ' ' || Link.back() == '\t'))
			Link.pop_back();
		if(str_startswith(Link.c_str(), "https://files.catbox.moe/"))
		{
			str_copy(m_aMacroShareLink, Link.c_str());
			str_copy(m_aMacroShareStatus, "Старая ссылка Catbox готова.");
		}
		else
			str_copy(m_aMacroShareStatus, "Неизвестный ответ сервера публикации.");
		m_pMacroShareRequest.reset();
		GameClient()->Echo(m_aMacroShareStatus);
		return;
	}

	m_pMacroShareRequest.reset();
}
bool CControls::RenameMacro(const char *pOldName, const char *pNewName)
{
	char aOldPath[160];
	char aNewPath[160];
	char aOldPinPath[180];
	char aNewPinPath[180];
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

void CControls::ConMacroPracticeFlyInput(IConsole::IResult *pResult, void *pUserData)
{
	CControls *pSelf = static_cast<CControls *>(pUserData);
	const bool Pressed = pResult->GetInteger(0) != 0;
	if(!pSelf->m_MacroPracticeActive)
	{
		if(pSelf->m_MacroLiveFlyHeld == Pressed)
			return;
		pSelf->m_MacroLiveFlyHeld = Pressed;
		CNetObj_PlayerInput &DummyInput = pSelf->GameClient()->m_DummyInput;
		DummyInput.m_PlayerFlags = PLAYERFLAG_PLAYING;
		DummyInput.m_Direction = 0;
		DummyInput.m_Jump = 0;
		DummyInput.m_Hook = 0;
		DummyInput.m_WantedWeapon = Pressed ? WEAPON_HAMMER + 1 : 0;
		int &LiveFire = DummyInput.m_Fire;
		if((LiveFire & 1) != (Pressed ? 1 : 0))
			++LiveFire;
		LiveFire &= INPUT_STATE_MASK;
		// Propagate the release too; otherwise the secondary tee can retain a
		// pressed hammer-fire state after the bind key is released.
		pSelf->m_aInputData[!g_Config.m_ClDummy] = DummyInput;
		return;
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
		m_MacroPracticeAccumulator = 0.0;
		m_MacroPracticeLastServerTick = Client()->PredGameTick(g_Config.m_ClDummy);
		GameClient()->Echo(m_MacroRecordingPaused ? "Запись макроса на паузе." : "Запись макроса продолжена.");
		return;
	}

	if(!m_MacroPlaying)
		return;

	m_MacroPlaybackPaused = !m_MacroPlaybackPaused;
	m_MacroPracticeAccumulator = 0.0;
	if(m_MacroPlaybackLive)
		m_MacroPlaybackLastTick = Client()->PredGameTick(m_MacroPlaybackDummy);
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
			const int CurrentRecordedConnection = m_MacroHasCurrentFrame ?
				MacroConnectionFromStoredClientId(m_MacroCurrentFrame.m_ClientId) : m_MacroPlaybackDummy;
			m_MacroPlaybackDummySwapOffset = CurrentRecordedConnection >= 0 ?
				(RequestedDummy ^ CurrentRecordedConnection) : 0;
			m_MacroPlaybackDummy = RequestedDummy;
			m_MacroPlaybackManualDummyOverride = true;
			m_MacroPlaybackOriginalDummy = RequestedDummy;
			// Re-anchor to the selected connection without dropping fractional
			// playback time, so a tee swap cannot skip or duplicate a macro tick.
			m_MacroPlaybackLastTick = Client()->PredGameTick(RequestedDummy);
			if(m_MacroHasCurrentFrame)
				RebaseMacroPlaybackCounters(RequestedDummy, m_MacroDisplayedTick - 1);
			else
				RebaseMacroPlaybackCounters(RequestedDummy, m_MacroStartFrameIndex - 1);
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
			MacroConnectionFromStoredClientId(m_vMacroFrames[NextFrameIndex].m_ClientId) : -1;
		m_MacroPlaybackDummySwapOffset = RecordedConnection >= 0 ?
			(RequestedDummy ^ RecordedConnection) : 0;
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
	return std::clamp(g_Config.m_ClMacroPracticeRate, 1, 50);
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
	m_MacroPracticeWorld.CopyWorld(&m_MacroPracticeStartWorld);
	m_MacroPracticeWorld.m_pParent = nullptr;
	m_MacroPracticeWorld.m_pChild = nullptr;
	m_MacroPracticeStartWorld.m_pParent = nullptr;
	m_MacroPracticeStartWorld.m_pChild = nullptr;
	m_MacroPracticeLocalId = m_MacroPracticeStartLocalId;
	m_MacroPracticeWorld.m_LocalClientId = m_MacroPracticeLocalId;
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
	m_MacroPracticeAccumulator = 0.0;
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
		const int PrimaryClientId = GameClient()->m_aLocalIds[PrimaryConnection];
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
			CCharacter *pSecondary = m_MacroPracticeWorld.GetCharacterById(SecondaryClientId);
			if(!pSecondary)
				return false;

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
	m_MacroPracticeAccumulator = 0.0;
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
		if(m_vMacroFrameTimesMs.size() > m_vMacroFrames.size())
			m_vMacroFrameTimesMs.resize(m_vMacroFrames.size());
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
		m_MacroPracticeAccumulator = 0.0;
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

bool CControls::OnInput(const IInput::CEvent &)
{
	// Never consume gameplay keys here. Macro seek/rewind is handled by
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

void CControls::UpdateAutoHit(int Dummy)
{
	Dummy = std::clamp(Dummy, 0, NUM_DUMMIES - 1);
	const bool Practice = m_MacroPracticeActive;
	const bool MacroOverride = m_MacroPlaybackLive || (Practice && m_MacroPlaying);
	const int LocalId = Practice ? m_MacroPracticeLocalId : GameClient()->m_aLocalIds[Dummy];
	CGameWorld *pWorld = Practice ? &m_MacroPracticeWorld : &GameClient()->m_PredictedWorld;
	CCharacter *pLocal = pWorld->GetCharacterById(LocalId);
	CCharacter *pTarget = nullptr;
	vec2 BestAim(1.0f, 0.0f);
	float BestDistanceSquared = 72.0f * 72.0f;
	if(m_AutoHitBindActive && pLocal)
	{
		CEntity *apEntities[MAX_CLIENTS];
		const vec2 LocalPos = pLocal->Core()->m_Pos;
		const int Num = pWorld->FindEntities(LocalPos, 72.0f, apEntities, MAX_CLIENTS, CGameWorld::ENTTYPE_CHARACTER);
		const int PrimaryId = GameClient()->m_aLocalIds[0];
		const int SecondaryId = GameClient()->m_aLocalIds[1];
		for(int i = 0; i < Num; ++i)
		{
			CCharacter *pCandidate = static_cast<CCharacter *>(apEntities[i]);
			if(!pCandidate || pCandidate == pLocal)
				continue;
			const int CandidateId = pCandidate->GetCid();
			if(CandidateId == PrimaryId || CandidateId == SecondaryId ||
				CandidateId < 0 || CandidateId >= MAX_CLIENTS)
				continue;
			if(!GameClient()->m_Snap.m_aCharacters[CandidateId].m_Active ||
				GameClient()->IsOtherTeam(CandidateId) ||
				GameClient()->m_aClients[CandidateId].m_Solo ||
				pCandidate->HammerHitDisabled())
				continue;
			const vec2 Delta = pCandidate->Core()->m_Pos - LocalPos;
			const float DistanceSquared = dot(Delta, Delta);
			if(DistanceSquared < 1.0f || DistanceSquared > BestDistanceSquared)
				continue;
			vec2 CollisionPos;
			vec2 BeforeCollision;
			if(Collision()->IntersectLineTeleHook(LocalPos, pCandidate->Core()->m_Pos, &CollisionPos, &BeforeCollision) != 0)
				continue;
			BestDistanceSquared = DistanceSquared;
			pTarget = pCandidate;
			BestAim = Delta;
		}
	}
	const bool WantFire = m_AutoHitBindActive && pTarget != nullptr;
	const bool WasAiming = m_AutoHitAimActive;
	if(WantFire)
	{
		if(Practice && !m_MacroPlaying)
		{
			m_MacroPracticeInput.m_TargetX = round_to_int(BestAim.x);
			m_MacroPracticeInput.m_TargetY = round_to_int(BestAim.y);
			m_MacroPracticePendingWantedWeapon = WEAPON_HAMMER + 1;
			m_aMousePos[Dummy] = BestAim;
		}
		else if(MacroOverride)
		{
			m_aMacroManualAimActive[Dummy] = true;
			m_aMousePos[Dummy] = BestAim;
			m_aMacroPlaybackWeaponOverride[Dummy] = WEAPON_HAMMER + 1;
		}
		else
		{
			m_aInputData[Dummy].m_TargetX = round_to_int(BestAim.x);
			m_aInputData[Dummy].m_TargetY = round_to_int(BestAim.y);
			m_aInputData[Dummy].m_WantedWeapon = WEAPON_HAMMER + 1;
		}
	}
	else if(WasAiming)
	{
		if(MacroOverride)
		{
			m_aMacroManualAimActive[Dummy] = false;
			if(m_aMacroPlaybackWeaponOverride[Dummy] == WEAPON_HAMMER + 1)
				m_aMacroPlaybackWeaponOverride[Dummy] = -1;
		}
		else if(Practice)
			m_MacroPracticeInput.m_WantedWeapon = 0;
		else
			m_aInputData[Dummy].m_WantedWeapon = 0;
	}
	if(WantFire != m_AutoHitFireActive)
	{
		if(MacroOverride)
			++m_aMacroLiveFireOffset[Dummy];
		else if(Practice)
		{
			if(((m_MacroPracticeInput.m_Fire & 1) != 0) != WantFire)
			{
				++m_MacroPracticeInput.m_Fire;
				m_MacroPracticeInput.m_Fire &= INPUT_STATE_MASK;
				++m_MacroPracticePendingFireTransitions;
			}
		}
		else
		{
			int &Fire = m_aInputData[Dummy].m_Fire;
			if(((Fire & 1) != 0) != WantFire)
				Fire = (Fire + 1) & INPUT_STATE_MASK;
		}
		m_AutoHitFireActive = WantFire;
	}
	m_AutoHitAimActive = WantFire;
}

void CControls::ApplyHookAutomation(int Dummy)
{
	const CNetObj_Character *pLocal = GameClient()->m_Snap.m_pLocalCharacter;
	const CCharacter *pPracticeLocal = m_MacroPracticeActive ? m_MacroPracticeWorld.GetCharacterById(m_MacroPracticeLocalId) : nullptr;
	const bool ManualHook = m_aManualHook[Dummy];
	if(!pLocal && !pPracticeLocal)
	{
		m_aInputData[Dummy].m_Hook = ManualHook ? 1 : 0;
		m_aAutoHookActive[Dummy] = false;
		m_aAutoAvoidActive[Dummy] = false;
		m_aAutoHookFireActive[Dummy] = false;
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
		const float Range = std::clamp((float)g_Config.m_ClAutoHookRange, 64.0f, 360.0f);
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

	// Manual hook always has priority. During macro practice the same
	// automation works from the private tee's position and mirrored teammates.
	if(g_Config.m_ClAutoHook && !ManualHook)
	{
		const float Range = std::clamp((float)g_Config.m_ClAutoHookRange, 32.0f, 360.0f);
		const float RangeSquared = Range * Range;
		float aBestDistances[3] = {RangeSquared + 1.0f, RangeSquared + 1.0f, RangeSquared + 1.0f};
		vec2 aBestTargets[3] = {};
		const vec2 ManualAim = m_aMousePos[Dummy];
		const float AimLength = length(ManualAim);
		const float AimAngle = std::clamp((float)g_Config.m_ClAutoHookAngle, 10.0f, 360.0f);

		for(int ClientId = 0; ClientId < MAX_CLIENTS; ++ClientId)
		{
			// Triplefly is a three-tee setup: controlled tee, local dummy,
			// then the third tee. Do not accidentally hook the dummy instead.
			if(ClientId == LocalId || !GameClient()->m_Snap.m_aCharacters[ClientId].m_Active)
				continue;
			if(GameClient()->IsOtherTeam(ClientId) || GameClient()->m_aClients[ClientId].m_Solo ||
				GameClient()->m_aClients[ClientId].m_HookHitDisabled)
				continue;

			const CCharacter *pPracticeTarget = PracticeActive ? m_MacroPracticeWorld.GetCharacterById(ClientId) : nullptr;
			if(PracticeActive && !pPracticeTarget)
				continue;

			const vec2 TargetPos = pPracticeTarget ? pPracticeTarget->Core()->m_Pos :
				vec2((float)GameClient()->m_Snap.m_aCharacters[ClientId].m_Cur.m_X, (float)GameClient()->m_Snap.m_aCharacters[ClientId].m_Cur.m_Y);
			const vec2 Delta = TargetPos - LocalPos;
			const float DistanceSquared = dot(Delta, Delta);
			if(DistanceSquared < 1.0f || DistanceSquared > RangeSquared)
				continue;

			if(AimLength > 1.0f && AimAngle < 359.9f)
			{
				const float AimDot = dot(ManualAim, Delta) / (AimLength * std::sqrt(DistanceSquared));
				const float MinimumAimDot = std::cos(AimAngle * 0.5f * pi / 180.0f);
				if(AimDot < MinimumAimDot)
					continue;
			}

			vec2 CollisionPos;
			vec2 BeforeCollision;
			if(Collision()->IntersectLineTeleHook(LocalPos, TargetPos, &CollisionPos, &BeforeCollision) != 0)
				continue;

			for(int Rank = 0; Rank < 3; ++Rank)
			{
				if(DistanceSquared < aBestDistances[Rank])
				{
					for(int Shift = 2; Shift > Rank; --Shift)
					{
						aBestDistances[Shift] = aBestDistances[Shift - 1];
						aBestTargets[Shift] = aBestTargets[Shift - 1];
					}
					aBestDistances[Rank] = DistanceSquared;
					aBestTargets[Rank] = Delta;
					break;
				}
			}
		}

		if(aBestDistances[0] <= RangeSquared)
		{
			BestTarget = aBestTargets[0];
			FoundTarget = true;
			m_aInputData[Dummy].m_TargetX = round_to_int(BestTarget.x);
			m_aInputData[Dummy].m_TargetY = round_to_int(BestTarget.y);
			m_aInputData[Dummy].m_Hook = 1;
			m_aAutoHookActive[Dummy] = true;
		}
		else
		{
			m_aInputData[Dummy].m_Hook = ManualHook ? 1 : 0;
			m_aAutoHookActive[Dummy] = false;
		}
	}
	else
	{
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
	ProcessMacroShareRequest();
	if(!m_MacroPracticeActive)
		return;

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
	UpdateAutoHit(Dummy);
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

	// The private FP world has its own clock. Use the high-resolution local
	// timer instead of server snapshots, so delayed packets cannot stretch or
	// bunch the recorded timeline.
	const int64_t CurrentUpdateTime = time_get();
	if(m_MacroPracticeLastUpdateTime <= 0 || CurrentUpdateTime < m_MacroPracticeLastUpdateTime)
		m_MacroPracticeLastUpdateTime = CurrentUpdateTime;
	const int64_t ElapsedCounter = CurrentUpdateTime - m_MacroPracticeLastUpdateTime;
	m_MacroPracticeLastUpdateTime = CurrentUpdateTime;
	const double ElapsedSeconds = (double)ElapsedCounter / (double)time_freq();

	// Do not simulate while the player is typing or viewing a menu. Paused
	// recording and paused playback both keep an exact, stationary world.
	const bool UiCapturesInput = GameClient()->m_Chat.IsActive() || GameClient()->m_Menus.IsActive();
	const bool MacroPaused = (m_MacroRecording && m_MacroRecordingPaused) ||
		(m_MacroPlaying && m_MacroPlaybackPaused);
	if(UiCapturesInput)
	{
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
		return;

	// Reuse DDNet's existing hook/edge/fly assist logic against a temporary
	// copy of the practice input. During recorded playback only the explicit
	// triplefly helper may add secondary-tee input; ordinary assists must not
	// overwrite the actions saved in the macro.
	if(!m_MacroPlaying || m_AutoTripleflyBindActive)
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

	// The selected rate determines how many private-world physics ticks run
	// per second. Fractional time carries across rendered frames and tee swaps.
	const int PracticeRate = m_MacroPlaying ? m_MacroPlaybackRate :
		(m_MacroRecording ? m_MacroRecordingRate : MacroPracticeRate());
	m_MacroPracticeAccumulator += ElapsedSeconds * (double)PracticeRate;

	int Steps = 0;
	const int MaxStepsPerUpdate = std::max<int>(SERVER_TICK_SPEED, PracticeRate);
	bool ConsumeWantedWeapon = PracticeInput.m_WantedWeapon > 0;
	while(m_MacroPracticeAccumulator >= 1.0 && Steps < MaxStepsPerUpdate)
	{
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
		SimulateMacroPracticeTick(PracticeInput, StepDummyInput);
		m_MacroPracticeAccumulator = std::max(0.0, m_MacroPracticeAccumulator - 1.0);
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
			m_MacroPracticeAccumulator = 0.0;
			break;
		}
	}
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

				if(!g_Config.m_ClDummyControl)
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

			if(g_Config.m_ClDummyFire)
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

		// The configured +macro_practice_fly bind also works in the original world.
		// Aim the secondary tee at the active tee and keep its hammer pressed.
		if(m_MacroLiveFlyHeld && !m_MacroPracticeActive)
		{
			const int ActiveClientId = GameClient()->m_aLocalIds[g_Config.m_ClDummy];
			const int DummyClientId = GameClient()->m_aLocalIds[!g_Config.m_ClDummy];
			CCharacter *pActive = GameClient()->m_PredictedWorld.GetCharacterById(ActiveClientId);
			CCharacter *pFlyDummy = GameClient()->m_PredictedWorld.GetCharacterById(DummyClientId);
			CNetObj_PlayerInput &DummyInput = GameClient()->m_DummyInput;
			if(pActive && pFlyDummy)
			{
				vec2 Aim = pActive->Core()->m_Pos - pFlyDummy->Core()->m_Pos;
				if(length(Aim) < 1.0f)
					Aim = vec2(1.0f, 0.0f);
				DummyInput.m_PlayerFlags = PLAYERFLAG_PLAYING;
				DummyInput.m_Direction = 0;
				DummyInput.m_Jump = 0;
				DummyInput.m_Hook = 0;
				DummyInput.m_TargetX = round_to_int(Aim.x);
				DummyInput.m_TargetY = round_to_int(Aim.y);
				DummyInput.m_WantedWeapon = pFlyDummy->GetActiveWeapon() == WEAPON_HAMMER ? 0 : WEAPON_HAMMER + 1;
				m_aInputData[!g_Config.m_ClDummy] = DummyInput;
			}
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
			CNetObj_PlayerInput MacroInput = m_MacroCurrentFrame.m_Input;
			MacroInput.m_PlayerFlags = m_aInputData[MacroDummy].m_PlayerFlags;
			const int RecordedWeapon = m_MacroCurrentFrame.m_Weapon;
			const int LocalClientId = GameClient()->m_aLocalIds[MacroDummy];
			if(RecordedWeapon >= 0 && RecordedWeapon < NUM_WEAPONS &&
				LocalClientId >= 0 && LocalClientId < MAX_CLIENTS &&
				(!m_MacroCurrentFrame.m_HasWeaponInventoryState || m_MacroCurrentFrame.m_aWeaponGot[RecordedWeapon]) &&
				GameClient()->m_aClients[LocalClientId].m_Predicted.m_ActiveWeapon != RecordedWeapon)
			{
				// Keep requesting the recorded weapon until the server-side
				// prediction confirms the switch. This covers pickups and key
				// presses even when one input packet is delayed or missed.
				MacroInput.m_WantedWeapon = RecordedWeapon + 1;
			}
			MacroInput.m_Fire = (MacroInput.m_Fire + m_aMacroLiveFireOffset[MacroDummy]) & INPUT_STATE_MASK;
			MacroInput.m_NextWeapon = (MacroInput.m_NextWeapon + m_aMacroLiveNextWeaponOffset[MacroDummy]) & INPUT_STATE_MASK;
			MacroInput.m_PrevWeapon = (MacroInput.m_PrevWeapon + m_aMacroLivePrevWeaponOffset[MacroDummy]) & INPUT_STATE_MASK;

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
			if(m_aMacroPlaybackWeaponOverride[MacroDummy] > 0)
				MacroInput.m_WantedWeapon = m_aMacroPlaybackWeaponOverride[MacroDummy];
			if(m_aMacroPickupWeaponOverride[MacroDummy] > 0)
			{
				MacroInput.m_WantedWeapon = m_aMacroPickupWeaponOverride[MacroDummy];
				m_aMacroPickupWeaponOverride[MacroDummy] = -1;
			}

			m_aInputData[MacroDummy] = MacroInput;
		}

		UpdateAutoHit(g_Config.m_ClDummy);

		// check if we need to send input
		Send = Send || m_aInputData[g_Config.m_ClDummy].m_Direction != m_aLastData[g_Config.m_ClDummy].m_Direction;
		Send = Send || m_aInputData[g_Config.m_ClDummy].m_TargetX != m_aLastData[g_Config.m_ClDummy].m_TargetX;
		Send = Send || m_aInputData[g_Config.m_ClDummy].m_TargetY != m_aLastData[g_Config.m_ClDummy].m_TargetY;
		Send = Send || m_aInputData[g_Config.m_ClDummy].m_Jump != m_aLastData[g_Config.m_ClDummy].m_Jump;
		Send = Send || m_aInputData[g_Config.m_ClDummy].m_Fire != m_aLastData[g_Config.m_ClDummy].m_Fire;
		Send = Send || m_aInputData[g_Config.m_ClDummy].m_Hook != m_aLastData[g_Config.m_ClDummy].m_Hook;
		Send = Send || m_aInputData[g_Config.m_ClDummy].m_WantedWeapon != m_aLastData[g_Config.m_ClDummy].m_WantedWeapon;
		Send = Send || m_aInputData[g_Config.m_ClDummy].m_NextWeapon != m_aLastData[g_Config.m_ClDummy].m_NextWeapon;
		Send = Send || m_aInputData[g_Config.m_ClDummy].m_PrevWeapon != m_aLastData[g_Config.m_ClDummy].m_PrevWeapon;
		Send = Send || time_get() > m_LastSendTime + time_freq() / 25; // send at least 25 Hz
		Send = Send || (GameClient()->m_Snap.m_pLocalCharacter && GameClient()->m_Snap.m_pLocalCharacter->m_Weapon == WEAPON_NINJA && (m_aInputData[g_Config.m_ClDummy].m_Direction || m_aInputData[g_Config.m_ClDummy].m_Jump || m_aInputData[g_Config.m_ClDummy].m_Hook));
	}

	// Copy the current frame to the outgoing packet before preparing the next
	// macro frame. AdvanceMacroPlaybackAfterInput runs on every predicted server
	// tick, not once per rendered frame, so low FPS cannot desynchronize replay.
	m_aLastData[g_Config.m_ClDummy] = m_aInputData[g_Config.m_ClDummy];
	if(Send)
	{
		m_LastSendTime = time_get();
		mem_copy(pData, &m_aInputData[g_Config.m_ClDummy], sizeof(m_aInputData[0]));
	}
	AdvanceMacroPlaybackAfterInput();
	return Send ? sizeof(m_aInputData[0]) : 0;
}

int CControls::SnapInputObserver(int *pData)
{
	CNetObj_PlayerInput ObserverInput{};
	ObserverInput.m_PlayerFlags = PLAYERFLAG_PLAYING;
	ObserverInput.m_TargetX = 1;
	if(m_MacroPlaybackLive && m_MacroPlaying)
	{
		const int ActiveConnection = std::clamp(m_MacroPlaybackDummy, 0, NUM_DUMMIES - 1);
		const int ObserverConnection = 1 - ActiveConnection;
		if(m_MacroLiveFlyHeld)
		{
			// The manual fly bind takes priority over the recorded dummy input.
			ObserverInput = m_aInputData[ObserverConnection];
		}
		else if(m_MacroHasCurrentFrame && m_MacroCurrentFrame.m_SecondaryHasState)
		{
			int PrimaryConnection = MacroConnectionFromStoredClientId(m_MacroCurrentFrame.m_ClientId);
			int SecondaryConnection = MacroConnectionFromStoredClientId(m_MacroCurrentFrame.m_SecondaryClientId);
			if(PrimaryConnection >= 0 && SecondaryConnection >= 0 && m_MacroPlaybackManualDummyOverride)
			{
				PrimaryConnection ^= m_MacroPlaybackDummySwapOffset;
				SecondaryConnection ^= m_MacroPlaybackDummySwapOffset;
			}
			if(SecondaryConnection == ObserverConnection)
				ObserverInput = m_MacroCurrentFrame.m_SecondaryInput;
		}
	}
	ObserverInput.m_PlayerFlags = PLAYERFLAG_PLAYING;
	if(ObserverInput.m_TargetX == 0 && ObserverInput.m_TargetY == 0)
		ObserverInput.m_TargetX = 1;
	const int ObserverConnection = 1 - std::clamp(m_MacroPlaybackDummy, 0, NUM_DUMMIES - 1);
	m_aLastData[ObserverConnection] = ObserverInput;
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
		!GameClient()->m_Chat.IsActive() && !GameClient()->m_Menus.IsActive())
	{
		const int ServerTick = Client()->PredGameTick(m_MacroPlaybackDummy);
		if(ServerTick > m_MacroPlaybackLastTick)
		{
			m_MacroPlaybackLastTick = ServerTick;
			m_MacroPlaybackStartPending = false;
			RebaseMacroPlaybackCounters(m_MacroPlaybackDummy, m_MacroStartFrameIndex - 1);
			SendMacroFrame(m_MacroStartFrameIndex, EMacroFrameMode::STEP);
			m_MacroPlaybackIndex = (std::size_t)m_MacroStartFrameIndex + 1;
			m_MacroDisplayedTick = m_MacroStartFrameIndex + 1;
			m_MacroPracticeAccumulator = 0.0;
		}
	}

	// Pace live input playback on the same local predicted clock used by the
	// 50 Hz game simulation, not on the slower snapshot-arrival clock.
	if(m_MacroPlaybackLive && m_MacroPlaying && !m_MacroPlaybackStartPending &&
		Client()->State() == IClient::STATE_ONLINE)
	{
		const int ServerTick = Client()->PredGameTick(m_MacroPlaybackDummy);
		if(GameClient()->m_Chat.IsActive() || GameClient()->m_Menus.IsActive())
		{
			m_MacroPlaybackLastTick = ServerTick;
			m_MacroPracticeAccumulator = 0.0;
		}
		else
		{
			if(m_MacroPlaybackLastTick < 0)
				m_MacroPlaybackLastTick = ServerTick;
			const int TickDelta = std::max(0, ServerTick - m_MacroPlaybackLastTick);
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
					SendMacroFrame(TargetIndex, m_MacroPlaybackPaused ? EMacroFrameMode::RESTORE_PAUSED : EMacroFrameMode::STEP);
					m_MacroPlaybackIndex = (std::size_t)TargetIndex + 1;
					m_MacroDisplayedTick = TargetIndex + 1;
					m_MacroPracticeAccumulator = 0.0;
				}
				else if(!m_MacroPlaybackPaused)
				{
					m_MacroPracticeAccumulator +=
						(double)TickDelta * (double)m_MacroPlaybackRate / (double)SERVER_TICK_SPEED;

					if(m_MacroPracticeAccumulator >= 1.0 && m_MacroPlaying && m_MacroPlaybackLive)
					{
						// Queue at most one input frame per confirmed server tick.
						// Timing debt is carried forward instead of collapsing multiple
						// Fire/Hook/weapon transitions into one packet after a hitch.
						m_MacroPracticeAccumulator -= 1.0;
						if(m_MacroPlaybackIndex >= m_vMacroFrames.size())
						{
							if(g_Config.m_ClMacroLoop && !m_vMacroFrames.empty())
							{
								m_MacroPlaybackIndex = (std::size_t)std::clamp(m_MacroStartFrameIndex, 0, (int)m_vMacroFrames.size() - 1);
								RebaseMacroPlaybackCounters(m_MacroPlaybackDummy, (int)m_vMacroFrames.size() - 1);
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
			const int64_t RepeatDelay = HeldFor >= time_freq() ? time_freq() / 16 :
				HeldFor >= time_freq() / 2 ? time_freq() / 8 : time_freq() / 4;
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

	if(g_Config.m_ClAutoHookShowRadius && (GameClient()->m_Snap.m_pLocalCharacter || m_MacroPracticeActive))
	{
		const float Radius = std::clamp((float)g_Config.m_ClAutoHookRange, 32.0f, 360.0f);
		const float ConeAngle = std::clamp((float)g_Config.m_ClAutoHookAngle, 10.0f, 360.0f);
		const float AimAngle = std::atan2(m_aMousePos[g_Config.m_ClDummy].y, m_aMousePos[g_Config.m_ClDummy].x);
		const float HalfAngle = ConeAngle * 0.5f * pi / 180.0f;
		const int DotCount = std::max(2, round_to_int(72.0f * ConeAngle / 360.0f));
		const vec2 Center = m_MacroPracticeActive ? MacroPracticePosition() :
			vec2((float)GameClient()->m_Snap.m_pLocalCharacter->m_X, (float)GameClient()->m_Snap.m_pLocalCharacter->m_Y);
		Graphics()->TextureClear();
		Graphics()->QuadsBegin();
		Graphics()->SetColor(0.25f, 0.80f, 1.0f, 0.65f);
		for(int i = 0; i < 72; ++i)
		{
			const float Angle = (2.0f * pi * i) / 72.0f;
			IGraphics::CQuadItem Dot(Center.x + std::cos(Angle) * Radius - 1.5f,
				Center.y + std::sin(Angle) * Radius - 1.5f, 3.0f, 3.0f);
			Graphics()->QuadsDrawTL(&Dot, 1);
		}
		// Draw a second, thinner arc for the current search cone.
		if(ConeAngle < 359.9f)
		{
			for(int i = 0; i < DotCount; ++i)
			{
				const float Angle = AimAngle - HalfAngle + (2.0f * HalfAngle * i) / (DotCount - 1);
				IGraphics::CQuadItem Dot(Center.x + std::cos(Angle) * Radius - 0.8f,
					Center.y + std::sin(Angle) * Radius - 0.8f, 1.6f, 1.6f);
				Graphics()->QuadsDrawTL(&Dot, 1);
			}
		}

		// Draw the two edges of the circular aiming sector, making the
		// independent radius and angle limits visible at the same time.
		if(ConeAngle < 359.9f)
		{
			for(int Edge = 0; Edge < 2; ++Edge)
			{
				const float Angle = AimAngle + (Edge == 0 ? -HalfAngle : HalfAngle);
				for(int Step = 1; Step < 12; ++Step)
				{
					const float Distance = Radius * Step / 12.0f;
					IGraphics::CQuadItem Dot(Center.x + std::cos(Angle) * Distance - 1.0f,
						Center.y + std::sin(Angle) * Distance - 1.0f, 2.0f, 2.0f);
					Graphics()->QuadsDrawTL(&Dot, 1);
				}
			}
		}
		Graphics()->QuadsEnd();
		Graphics()->SetColor(1.0f, 1.0f, 1.0f, 1.0f);
	}

	RenderMacroTrajectory();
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

	const char *pClientName = "SPARKI CLIENT";
	const float ClientFontSize = 15.0f;
	const float ClientWidth = TextRender()->TextWidth(ClientFontSize, pClientName);
	TextRender()->TextColor(0.55f, 0.9f, 1.0f, 1.0f);
	TextRender()->Text((ScreenWidth - ClientWidth) * 0.5f, BoxY + 7.0f, ClientFontSize, pClientName);

	const CCharacter *pCurrentPracticeCharacter = m_MacroPracticeActive ?
		m_MacroPracticeWorld.GetCharacterById(m_MacroPracticeLocalId) : nullptr;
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
		const char *pDirection = Input.m_Direction < 0 ? "ВЛЕВО" : Input.m_Direction > 0 ? "ВПРАВО" : "СТОЮ";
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


void CControls::RenderMacroTrajectory()
{
	if(!g_Config.m_ClMacroTrajectory)
	{
		m_vMacroTrajectory.clear();
		m_MacroTrajectoryWeapon = -1;
		return;
	}

	const int Dummy = std::clamp(g_Config.m_ClDummy, 0, NUM_DUMMIES - 1);
	const int ClientId = GameClient()->m_aLocalIds[Dummy];
	CCharacter *pCharacter = m_MacroPracticeActive ?
		m_MacroPracticeWorld.GetCharacterById(m_MacroPracticeLocalId) :
		GameClient()->m_PredictedWorld.GetCharacterById(ClientId);
	if(!pCharacter)
	{
		m_vMacroTrajectory.clear();
		m_MacroTrajectoryWeapon = -1;
		return;
	}

	const int Weapon = pCharacter->GetActiveWeapon();
	const bool IsBounceLaser = Weapon == WEAPON_LASER ||
		(Weapon == WEAPON_SHOTGUN && (m_MacroPracticeActive ?
			m_MacroPracticeWorld.m_WorldConfig.m_IsDDRace : GameClient()->m_PredictedWorld.m_WorldConfig.m_IsDDRace));
	const bool IsProjectile = Weapon == WEAPON_GRENADE || Weapon == WEAPON_GUN ||
		(Weapon == WEAPON_SHOTGUN && !IsBounceLaser);
	if(!IsProjectile && !IsBounceLaser)
	{
		m_vMacroTrajectory.clear();
		m_MacroTrajectoryWeapon = -1;
		return;
	}

	vec2 Aim = m_aMousePos[Dummy];
	if(length(Aim) < 0.001f)
		Aim = vec2(0.0f, -1.0f);
	const vec2 Direction = normalize(Aim);
	const vec2 Origin = pCharacter->Core()->m_Pos;
	const int64_t Now = time_get();
	const int TrajectoryClientId = pCharacter->GetCid();
	const bool NeedUpdate = Weapon != m_MacroTrajectoryWeapon ||
		TrajectoryClientId != m_MacroTrajectoryClientId ||
		distance(Origin, m_MacroTrajectoryLastOrigin) > 4.0f ||
		distance(Direction, m_MacroTrajectoryLastAim) > 0.02f ||
		Now - m_MacroTrajectoryLastUpdate >= time_freq() / 10;
	if(!NeedUpdate && !m_vMacroTrajectory.empty())
		return;

	m_MacroTrajectoryWeapon = Weapon;
	m_MacroTrajectoryClientId = TrajectoryClientId;
	m_MacroTrajectoryLastOrigin = Origin;
	m_MacroTrajectoryLastAim = Direction;
	m_MacroTrajectoryLastUpdate = Now;
	m_vMacroTrajectory.clear();

	CGameWorld PreviewWorld;
	CGameWorld *pSourceWorld = m_MacroPracticeActive ? &m_MacroPracticeWorld : &GameClient()->m_PredictedWorld;
	// CGameWorld::CopyWorld normally invalidates an existing child copy and
	// overwrites each source entity's child pointer. Preserve both links because
	// the FP recording world relies on its baseline copy for rewind.
	std::vector<std::pair<CEntity *, CEntity *>> vOriginalEntityChildren;
	for(int Type = 0; Type < CGameWorld::NUM_ENTTYPES; ++Type)
	{
		for(CEntity *pEntity = pSourceWorld->FindFirst(Type); pEntity; pEntity = pEntity->TypeNext())
			vOriginalEntityChildren.emplace_back(pEntity, pEntity->m_pChild);
	}
	CGameWorld *pOriginalSourceChild = pSourceWorld->m_pChild;
	pSourceWorld->m_pChild = nullptr;
	PreviewWorld.CopyWorld(pSourceWorld);
	pSourceWorld->m_pChild = pOriginalSourceChild;
	for(const auto &Entry : vOriginalEntityChildren)
		Entry.first->m_pChild = Entry.second;
	PreviewWorld.m_pParent = nullptr;
	PreviewWorld.m_pChild = nullptr;
	for(int Type = 0; Type < CGameWorld::NUM_ENTTYPES; ++Type)
	{
		for(CEntity *pEntity = PreviewWorld.FindFirst(Type); pEntity; pEntity = pEntity->TypeNext())
		{
			pEntity->m_pParent = nullptr;
			pEntity->m_pChild = nullptr;
		}
	}

	CCharacter *pPreviewCharacter = PreviewWorld.GetCharacterById(pCharacter->GetCid());
	if(!pPreviewCharacter)
		return;

	const vec2 SpawnPos = IsProjectile ?
		Origin + Direction * pPreviewCharacter->GetProximityRadius() * 0.75f : Origin;
	const int TuneZone = pPreviewCharacter->GetPureTuneZone();
	if(IsProjectile)
	{
		const float ProjectileLifetime = Weapon == WEAPON_GRENADE ? PreviewWorld.GetTuning(TuneZone)->m_GrenadeLifetime :
			Weapon == WEAPON_SHOTGUN ? PreviewWorld.GetTuning(TuneZone)->m_ShotgunLifetime : PreviewWorld.GetTuning(TuneZone)->m_GunLifetime;
		const int Lifetime = std::clamp((int)(ProjectileLifetime * (float)SERVER_TICK_SPEED), 1, 250);
		CProjectile *pProjectile = new CProjectile(
			&PreviewWorld, Weapon, pPreviewCharacter->GetCid(), SpawnPos,
			Direction, Lifetime, false, Weapon == WEAPON_GRENADE,
			Weapon == WEAPON_GRENADE ? SOUND_GRENADE_EXPLODE : -1);
		if(!pProjectile)
			return;
		// Normal grenades explode on the first map or character impact.
		m_vMacroTrajectory.push_back(SpawnPos);
		for(int Tick = 0; Tick < Lifetime; ++Tick)
		{
			++PreviewWorld.m_GameTick;
			pProjectile->Tick();
			const float ProjectileTime = (PreviewWorld.GameTick() - pProjectile->GetStartTick()) / (float)SERVER_TICK_SPEED;
			const vec2 Pos = pProjectile->GetPos(ProjectileTime);
			m_vMacroTrajectory.push_back(Pos);
			if(!pProjectile->IsActive())
				break;
		}
	}
	else if(IsBounceLaser)
	{
		const float LaserReach = PreviewWorld.GetTuning(TuneZone)->m_LaserReach;
		CLaser *pLaser = new CLaser(&PreviewWorld, SpawnPos, Direction, LaserReach,
			pPreviewCharacter->GetCid(), Weapon);
		if(!pLaser)
			return;
		m_vMacroTrajectory.push_back(pLaser->GetFrom());
		m_vMacroTrajectory.push_back(pLaser->m_Pos);
		int LastEvalTick = pLaser->GetEvalTick();
		for(int Tick = 0; Tick < 500 && pLaser->IsActive(); ++Tick)
		{
			++PreviewWorld.m_GameTick;
			pLaser->Tick();
			if(pLaser->GetEvalTick() != LastEvalTick)
			{
				m_vMacroTrajectory.push_back(pLaser->GetFrom());
				m_vMacroTrajectory.push_back(pLaser->m_Pos);
				LastEvalTick = pLaser->GetEvalTick();
			}
		}
	}

	if(m_vMacroTrajectory.size() < 2)
		return;

	Graphics()->TextureClear();
	Graphics()->QuadsBegin();
	Graphics()->SetColor(0.20f, 0.90f, 1.0f, 0.95f);
	for(size_t i = 1; i < m_vMacroTrajectory.size(); ++i)
	{
		const vec2 From = m_vMacroTrajectory[i - 1];
		const vec2 To = m_vMacroTrajectory[i];
		const float Distance = distance(From, To);
		if(Distance < 0.01f)
			continue;
		const int Dots = std::clamp((int)(Distance / 4.0f), 1, 320);
		for(int Dot = 0; Dot <= Dots; ++Dot)
		{
			const vec2 Pos = mix(From, To, Dot / (float)Dots);
			IGraphics::CQuadItem Item(Pos.x - 2.5f, Pos.y - 2.5f, 5.0f, 5.0f);
			Graphics()->QuadsDrawTL(&Item, 1);
		}
	}
	Graphics()->QuadsEnd();

	const vec2 EndPos = m_vMacroTrajectory.back();
	Graphics()->QuadsBegin();
	Graphics()->SetColor(1.0f, 0.65f, 0.12f, 1.0f);
	IGraphics::CQuadItem EndMarker(EndPos.x - 3.5f, EndPos.y - 3.5f, 7.0f, 7.0f);
	Graphics()->QuadsDrawTL(&EndMarker, 1);
	Graphics()->QuadsEnd();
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
