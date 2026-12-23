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
	m_FenbotPlanner.Clear();
	m_FenbotChallengePlanner.Clear();
	m_FenbotSelectedRoute = 0;
	m_FenbotLastSearchTick = -1;
	m_FenbotPlaybackActive = false;
	m_FenbotRouteModeActive = false;
	m_FenbotAutoChainActive = false;
	m_FenbotFinishModeActive = false;
	m_FenbotFinishDistanceAtStart = 0.0f;
	m_FenbotFinishNoProgressCount = 0;
	m_FenbotFinishSegmentIndex = 0;
	m_FenbotSegmentFinished = false;
	m_FenbotCheckpointRetries = 0;
	m_FenbotGoalLocked = false;
	m_FenbotRequestedGoal = {};
	m_FenbotRequestedGoalValid = false;
	m_vVortDrawSegments.clear();
	m_vFenbotChallengeDrawSegments.clear();
	m_vVortDrawCirclePreviewSegments.clear();
	m_VortDrawActiveChallengeLayer = false;
	m_aVortDrawMapName[0] = 0;
	m_VortDrawStrokeActive = false;
	m_VortDrawCircleStrokeActive = false;
	m_VortDrawActiveKey = 0;
	m_VortDrawCircleRadius = 0.0f;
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
	std::fill(std::begin(m_aMacroUnfreezeOverrideTick), std::end(m_aMacroUnfreezeOverrideTick), false);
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

	// FenBot owns the active input stream. Manual movement/hook/jump binds
	// cannot replace a planned frame while the contextual playback panel is open.
	if(pSelf->m_FenbotPlaybackActive)
		return;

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

	if(pSelf->m_FenbotPlaybackActive)
		return;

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
	if(pSelf->m_FenbotPlaybackActive)
		return;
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
	if(pSelf->m_FenbotPlaybackActive)
		return;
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
	Console()->Register("fenbot_start", "", CFGFLAG_CLIENT, ConFenbotStart, this, "Plan a route with Fenbot from the current tee position");
	Console()->Register("fenbot_stop", "", CFGFLAG_CLIENT, ConFenbotStop, this, "Stop Fenbot playback and clear route overlays");
	Console()->Register("fenbot_save", "s[name]", CFGFLAG_CLIENT, ConFenbotSave, this, "Save selected Fenbot route, including an unfinished segment");
	Console()->Register("fenbot_play", "", CFGFLAG_CLIENT, ConFenbotPlay, this, "Play the selected solved Fenbot route");
	Console()->Register("fenbot_choose", "i[route]", CFGFLAG_CLIENT, ConFenbotChoose, this, "Choose Fenbot route 1 or 2");
	Console()->Register("fenbot_cancel", "", CFGFLAG_CLIENT, ConFenbotCancel, this, "Cancel current Fenbot plan");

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
	constexpr uint32_t MACRO_FILE_VERSION = 20;
	constexpr uint32_t MACRO_MAX_FILE_INPUT_SAMPLES = 500000;
	constexpr uint32_t MACRO_MAX_FILE_EVENTS = 180000;
	constexpr uint32_t MACRO_MAX_RECORDING_FRAMES = 180000;

}

void CControls::RecordMacroDiagnostic(int Code, int Detail)
{
	SMacroDiagnostic Diagnostic;
	Diagnostic.m_Tick = (uint32_t)std::min<uint64_t>(
		m_MacroRecordingElapsedTicks, std::numeric_limits<uint32_t>::max());
	Diagnostic.m_Code = Code;
	Diagnostic.m_Detail = Detail;
	constexpr size_t MaxMacroDiagnostics = 128;
	if(m_vMacroDiagnostics.size() >= MaxMacroDiagnostics)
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
	const uint64_t DurationTicks = ((uint64_t)std::max(0, DurationMs) * SERVER_TICK_SPEED + 999u) / 1000u;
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
			      Version == 13 || Version == 14 || Version == 15 || Version == 16 || Version == 17 || Version == 18 || Version == 19 || Version == MACRO_FILE_VERSION);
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
		// Retained for legacy timestamp conversion; every stored physics frame is one server tick.
		if(HeaderValid && Version >= 9)
			HeaderValid = io_read(File, &RecordedRate, sizeof(RecordedRate)) == sizeof(RecordedRate) &&
				      RecordedRate >= 1 && RecordedRate <= SERVER_TICK_SPEED;
		if(HeaderValid)
		{
			const uint64_t DurationMs = ((uint64_t)Count * 1000u + SERVER_TICK_SPEED / 2u) / SERVER_TICK_SPEED;
			Info.m_DurationMs = (int)std::min<uint64_t>(DurationMs, (uint64_t)std::numeric_limits<int>::max());

			if(Version >= 13 && Count > 0)
			{
				int64_t FrameSize = (int64_t)sizeof(SMacroFrameV9);
				if(Version >= 20)
					FrameSize = (int64_t)sizeof(SMacroFrame);
				else if(Version == 19)
					FrameSize = (int64_t)sizeof(SMacroFrameV19);
				else if(Version >= 14)
					FrameSize = (int64_t)sizeof(SMacroFrameV18);
				else if(Version >= 12)
					FrameSize = (int64_t)sizeof(SMacroFrameV13);
				else if(Version == 11)
					FrameSize = (int64_t)sizeof(SMacroFrameV11);
				else if(Version == 10)
					FrameSize = (int64_t)sizeof(SMacroFrameV10);
				int64_t FrameSize = (int64_t)sizeof(SMacroFrameV9);
	if(Version >= 19)
		FrameSize = (int64_t)sizeof(SMacroFrame);
	else if(Version >= 14)
		FrameSize = (int64_t)sizeof(SMacroFrameV18);
	else if(Version >= 12)
		FrameSize = (int64_t)sizeof(SMacroFrameV13);
	else if(Version == 11)
		FrameSize = (int64_t)sizeof(SMacroFrameV11);
	else if(Version == 10)
		FrameSize = (int64_t)sizeof(SMacroFrameV10);
	const int64_t FrameBytes = (int64_t)Count * FrameSize;
	const int64_t TimestampBytes =	const int64_t TimestampBytes = Version >= 13 ? (int64_t)Count * (int64_t)sizeof(uint32_t) : 0;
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
		if(Version >= 20)
		{
			ReadOk = io_read(File, vLoadedFrames.data(), FrameBytes) == FrameBytes;
		}
		else if(Version == 19)
		{
			std::vector<SMacroFrameV19> vLegacyFrames(Count);
			ReadOk = io_read(File, vLegacyFrames.data(), FrameBytes) == FrameBytes;
			if(ReadOk)
			{
				for(uint32_t i = 0; i < Count; ++i)
					mem_copy(&vLoadedFrames[i], &vLegacyFrames[i], sizeof(SMacroFrameV19));
			}
		}
		else if(Version >= 14)
		{
			std::vector<SMacroFrameV18> vLegacyFrames(Count);
			ReadOk = io_read(File, vLegacyFrames.data(), FrameBytes) == FrameBytes;
			if(ReadOk)
			{
				for(uint32_t i = 0; i < Count; ++i)
					mem_copy(&vLoadedFrames[i], &vLegacyFrames[i], sizeof(SMacroFrameV18));
			}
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
	if(ReadOk && Version < 19)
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
		pSelf->GameClient()->Echo("Не удалось сохранить макрос. Проверьте имя, путь и доступность файла.");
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
	const int CacheDummy = std::clamp(g_Config.m_ClDummy, 0, NUM_DUMMIES - 1);
	ResetLaserUnfreezeCache(CacheDummy);
	ResetLaserUnfreezeCache(1 - CacheDummy);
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
	MacroPractice::CopyWorldDetached(m_MacroPracticeWorld, m_MacroPracticeStartWorld);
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
		if(Frame.m_HasPrecisePhysicsState)
		{
			PrimaryCore.m_Pos = Frame.m_Position;
			PrimaryCore.m_Vel = Frame.m_Velocity;
		}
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
			if(Frame.m_HasPrecisePhysicsState)
			{
				SecondaryCore.m_Pos = Frame.m_SecondaryPosition;
				SecondaryCore.m_Vel = Frame.m_SecondaryVelocity;
			}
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
	auto RebaseAutomationAfterSeek = [&]() {
		ResetLaserUnfreezeCache(std::clamp(g_Config.m_ClDummy, 0, NUM_DUMMIES - 1));
	};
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
		RebaseAutomationAfterSeek();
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
		m_MacroPracticeAccumulator = 0;
		m_MacroPracticePhysicsRemainder = 0;
		m_MacroPracticeLastServerTick = Client()->PredGameTick(g_Config.m_ClDummy);
	}
	RebaseAutomationAfterSeek();

	if(ShowMessage)
	{
		char aMessage[128];
		str_format(aMessage, sizeof(aMessage), "Позиция макроса: тик %d / %d (шаг %d тиков)",
			Target + 1, (int)m_vMacroFrames.size(), MacroSeekStep());
		GameClient()->Echo(aMessage);
	}
	return true;
}

bool CControls::OnInput(const IInput::CEvent &Event)
{
	// Set the Fenbot target at the exact world-space cursor position on right click.
	// Shift+right-click moves the selected checkpoint when checkpoint mode is active.
	if(Event.m_Key == KEY_MOUSE_2 && (Event.m_Flags & IInput::FLAG_PRESS) &&
		!(Event.m_Flags & IInput::FLAG_REPEAT) && g_Config.m_ClFenbotRouteMode == 0 &&
		Client()->State() == IClient::STATE_ONLINE &&
		!GameClient()->m_Menus.IsActive() && !GameClient()->m_Chat.IsActive() && Collision())
	{
		const vec2 Goal = CursorWorldPos();
		if(Collision()->GetPureMapIndex(Goal) >= 0)
		{
			bool Updated = false;
			if(Input()->ShiftIsPressed())
			{
				Updated = MoveFenbotCheckpoint(Goal);
				if(!Updated)
					Updated = AddFenbotCheckpoint(Goal);
			}
			else
			{
				Updated = AddFenbotCheckpoint(Goal);
			}
			if(Updated)
			{
				m_FenbotRequestedGoal = Goal;
				m_FenbotRequestedGoalValid = true;
				m_FenbotGoalLocked = true;
			}
		}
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
			if(g_Config.m_ClVortDraw &&
				!GameClient()->m_Chat.IsActive() && !GameClient()->m_Menus.IsActive() && !m_MacroPlaying)
			{
				const int Dummy = m_MacroPlaybackLive ? m_MacroPlaybackDummy : g_Config.m_ClDummy;
				m_VortDrawLastPosition = VortDrawCursorWorld(Dummy);
				m_VortDrawActiveChallengeLayer = g_Config.m_ClFenbotDrawLayer != 0;
				m_VortDrawCircleCenter = m_VortDrawLastPosition;
				m_VortDrawCircleRadius = 0.0f;
				m_VortDrawCircleStrokeActive = g_Config.m_ClVortDrawCircle != 0;
				m_vVortDrawCirclePreviewSegments.clear();
				m_VortDrawStrokeActive = true;
				m_VortDrawActiveKey = DrawKey;
			}
			// Consume only the configured drawing key while route drawing is enabled.
			return g_Config.m_ClVortDraw != 0;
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
		else if(g_Config.m_ClAutoswitchWeapons && m_MacroPracticeActive && !m_MacroPlaying)
		{
			// Queue the pickup for exactly the next private physics tick at every
			// playback rate. Do not leave a stale switch request waiting through
			// several slow-motion intervals or let a replay frame inherit it.
			m_MacroPracticePendingWantedWeapon = pMsg->m_Weapon + 1;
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
			if(std::abs(AngleDelta) < 0.75f * pi / 180.0f)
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
		// Keep the attached tee identity and marker, but do not steer the
		// cursor after the hook has latched onto its target.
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
			m_aAutoHookFollowing[Dummy] = false;
			m_aAutoHookTargetClientId[Dummy] = HookedPlayerId;
			m_aAutoHookTargetPosition[Dummy] = pHookedCore->m_Pos;
			// The hook is attached: hold it, but leave cursor movement to the user.
			m_aAutoHookSmoothAimValid[Dummy] = false;
			m_aAutoHookLastSmoothTick[Dummy] = -1;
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

	auto ShotResultCallback = [](void *pUser, int OwnerId, int Weapon, int StartTick, bool Hit, vec2 Position) {
		static_cast<CControls *>(pUser)->OnMacroTrajectoryShotResolved(OwnerId, Weapon, StartTick, Hit, Position);
	};
	GameClient()->m_PredictedWorld.SetMacroTrajectoryShotCallback(this, ShotResultCallback);
	m_MacroPracticeWorld.SetMacroTrajectoryShotCallback(this, ShotResultCallback);

	PrepareLaserUnfreezeCache();
	UpdateFenbotSearch();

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

int CControls::SnapInput(int *pData)
{
	// update player state
	if(GameClient()->m_Chat.IsActive())
		m_aInputData[g_Config.m_ClDummy].m_PlayerFlags = PLAYERFLAG_CHATTING;
	else if(GameClient()->m_Menus.IsActive() && !m_FenbotPlaybackActive)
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
		m_aMacroUnfreezeOverrideTick[MacroDummy] = false;
		if(!LiveMacroOwnsInput)
		{
			ApplyCatchUnderFall(g_Config.m_ClDummy, m_aInputData[g_Config.m_ClDummy]);
			ApplyAimTrackshot(g_Config.m_ClDummy, m_aInputData[g_Config.m_ClDummy]);
		}
		else
			m_aShotAimPreviousFire[g_Config.m_ClDummy] = (InputToSend.m_Fire & 1) != 0;

		InputToSend = m_aInputData[g_Config.m_ClDummy];
		const bool AllowMacroEmergencyOverride = LiveMacroOwnsInput &&
							 !m_MacroPlaybackStartPending && MacroDummy == m_MacroPlaybackDummy;
		const bool LaserUnfreezeOwnsInput = ApplyLaserUnfreezeInput(
			g_Config.m_ClDummy, InputToSend, false, &GameClient()->m_DummyInput,
			AllowMacroEmergencyOverride);
		if(!LiveMacroOwnsInput)
		{
			// Other automatic helpers cannot hijack a live macro's recorded inputs.
			if(!LaserUnfreezeOwnsInput)
				ApplyAutoHammerInput(g_Config.m_ClDummy, InputToSend);
			m_aInputData[g_Config.m_ClDummy].m_Fire = InputToSend.m_Fire;
			m_aInputData[g_Config.m_ClDummy].m_WantedWeapon = InputToSend.m_WantedWeapon;
		}
		else if(LaserUnfreezeOwnsInput)
		{
			// Pause the macro phase for this predicted tick. The override changes
			// only the outgoing packet; the recorded frame index remains untouched.
			m_aMacroUnfreezeOverrideTick[MacroDummy] = true;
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
			if(m_aMacroUnfreezeOverrideTick[MacroDummy])
			{
				// Emergency rescue owns this packet, not a recorded macro sample.
				// Rebase the send epoch so rescue ticks do not build timing debt.
				m_MacroPlaybackLastInputSendTick = CurrentMacroTick;
				m_MacroPlaybackSendAccumulator = 0;
			}
			else if(m_MacroPlaybackLastInputSendTick < 0 || CurrentMacroTick < m_MacroPlaybackLastInputSendTick)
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

	const int OverrideConnection = std::clamp(m_MacroPlaybackDummy, 0, NUM_DUMMIES - 1);
	if(m_aMacroUnfreezeOverrideTick[OverrideConnection])
	{
		m_aMacroUnfreezeOverrideTick[OverrideConnection] = false;
		m_MacroPlaybackLastTick = Client()->PredGameTick(m_MacroPlaybackDummy);
		m_MacroPracticeAccumulator = 0;
		m_MacroPracticePhysicsRemainder = 0;
		AdvanceMacroEvents(true);
		return;
	}

	// Send a neutral release packet before the first frame of every run.
	if(m_MacroPlaybackLive && m_MacroPlaying && m_MacroPlaybackStartPending &&
		Client()->State() == IClient::STATE_ONLINE &&
		((!GameClient()->m_Chat.IsActive() && (!GameClient()->m_Menus.IsActive() || m_FenbotPlaybackActive)) ||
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
		if((GameClient()->m_Chat.IsActive() || (GameClient()->m_Menus.IsActive() && !m_FenbotPlaybackActive)) &&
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
							if(g_Config.m_ClMacroLoop && !m_FenbotPlaybackActive && !m_vMacroFrames.empty())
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
								// Preserve FenBot route state across shared macro cleanup so
								// OnUpdate can verify the checkpoint and start the next segment.
								const bool FenbotSegmentComplete = m_FenbotPlaybackActive && m_FenbotAutoChainActive;
								if(FenbotSegmentComplete)
									m_FenbotSegmentFinished = true;
								m_MacroPlaying = false;
								GameClient()->Echo("Макрос завершён. Управление возвращено в обычный DDNet.");
								StopMacroRecording();
								if(FenbotSegmentComplete)
									m_FenbotPlaybackActive = true;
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
	RenderFenbotRoutes();
}

void CControls::OnRenderBehindPlayers()
{
	if(Client()->State() != IClient::STATE_ONLINE && Client()->State() != IClient::STATE_DEMOPLAYBACK)
		return;
	RenderMacroRoute();
	// Projectile paths stay behind tee sprites; target highlighting is drawn in
	// OnRenderOverlay so the selected tee remains visible through its red frame.
	RenderMacroTrajectory();
}

void CControls::RenderMacroRoute()
{
	if((!m_MacroRecording && !m_MacroPlaying && !m_MacroPlaybackLive) || m_vMacroFrames.size() < 2)
		return;

	std::vector<IGraphics::CLineItem> vCompleted;
	std::vector<IGraphics::CLineItem> vRemaining;
	const size_t LastPoint = m_MacroRecording ? m_vMacroFrames.size() - 1 :
						    std::min(m_vMacroFrames.size() - 1, (size_t)std::max(0, m_MacroDisplayedTick - 1));
	vCompleted.reserve(LastPoint);
	vRemaining.reserve(m_vMacroFrames.size() - 1 - LastPoint);
	for(size_t Index = 1; Index < m_vMacroFrames.size(); ++Index)
	{
		const SMacroFrame &Previous = m_vMacroFrames[Index - 1];
		const SMacroFrame &Current = m_vMacroFrames[Index];
		if(!Previous.m_HasCoordinates || !Current.m_HasCoordinates)
			continue;
		vec2 From = Previous.m_Position;
		if(!Previous.m_HasPrecisePhysicsState)
			From = vec2((float)Previous.m_Core.m_X, (float)Previous.m_Core.m_Y);
		vec2 To = Current.m_Position;
		if(!Current.m_HasPrecisePhysicsState)
			To = vec2((float)Current.m_Core.m_X, (float)Current.m_Core.m_Y);
		if(Index <= LastPoint)		if(Index <= LastPoint)
			vCompleted.emplace_back(From, To);
		else
			vRemaining.emplace_back(From, To);
	}
	if(vCompleted.empty() && vRemaining.empty())
		return;
	Graphics()->LinesBegin();
	if(!vRemaining.empty())
	{
		Graphics()->SetColor(0.18f, 0.58f, 0.86f, 0.35f);
		Graphics()->LinesDraw(vRemaining.data(), vRemaining.size());
	}
	if(!vCompleted.empty())
	{
		Graphics()->SetColor(0.16f, 1.0f, 0.42f, 0.96f);
		Graphics()->LinesDraw(vCompleted.data(), vCompleted.size());
	}
	Graphics()->LinesEnd();
	Graphics()->SetColor(1.0f, 1.0f, 1.0f, 1.0f);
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

	RenderMapRouteDrawing();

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
	if(m_VortDrawStrokeActive && g_Config.m_ClVortDraw)
	{
		const vec2 DrawPosition = VortDrawCursorWorld(Dummy);
		const float BrushSpacing = std::clamp((float)g_Config.m_ClVortDrawWidth * 0.45f, 1.5f, 4.0f);
		const int64_t CreatedTime = g_Config.m_ClVortDrawFadeAfterRelease ? 0 : time_get();

		if(m_VortDrawCircleStrokeActive)
		{
			const float Radius = distance(m_VortDrawCircleCenter, DrawPosition);
			m_VortDrawCircleRadius = Radius;
			m_vVortDrawCirclePreviewSegments.clear();
			if(Radius >= 0.5f)
			{
				const int SegmentCount = std::clamp(
					(int)std::ceil(2.0f * pi * Radius / BrushSpacing), 24, 2048);
				vec2 PreviousPosition = m_VortDrawCircleCenter + vec2(Radius, 0.0f);
				for(int Step = 1; Step <= SegmentCount; ++Step)
				{
					const float Angle = 2.0f * pi * (float)Step / (float)SegmentCount;
					const vec2 Current = m_VortDrawCircleCenter + vec2(std::cos(Angle), std::sin(Angle)) * Radius;
					m_vVortDrawCirclePreviewSegments.push_back({PreviousPosition, Current, CreatedTime});
					PreviousPosition = Current;
				}
			}
		}
		else
		{
			const vec2 Delta = DrawPosition - m_VortDrawLastPosition;
			const float SegmentLength = length(Delta);
			if(SegmentLength >= 0.5f)
			{
				const int Intervals = std::clamp((int)std::ceil(SegmentLength / BrushSpacing), 1, MAX_VORT_DRAW_SEGMENTS_PER_EVENT);
				const size_t IncomingSegments = (size_t)Intervals;
				if(m_vVortDrawSegments.size() + IncomingSegments > MAX_VORT_DRAW_SEGMENTS)
				{
					const size_t RemoveCount = std::min(m_vVortDrawSegments.size(),
						m_vVortDrawSegments.size() + IncomingSegments - MAX_VORT_DRAW_SEGMENTS);
					m_vVortDrawSegments.erase(m_vVortDrawSegments.begin(),
						m_vVortDrawSegments.begin() + RemoveCount);
				}
				vec2 PreviousPosition = m_VortDrawLastPosition;
				for(int Step = 1; Step <= Intervals; ++Step)
				{
					const vec2 Current = m_VortDrawLastPosition + Delta * ((float)Step / (float)Intervals);
					m_vVortDrawSegments.push_back({PreviousPosition, Current, CreatedTime});
					PreviousPosition = Current;
				}
				m_VortDrawLastPosition = DrawPosition;
			}
		}
		m_VortDrawLastPosition = DrawPosition;
		if(m_vVortDrawSegments.size() > MAX_VORT_DRAW_SEGMENTS)
			m_vVortDrawSegments.erase(m_vVortDrawSegments.begin(),
				m_vVortDrawSegments.begin() + (m_vVortDrawSegments.size() - MAX_VORT_DRAW_SEGMENTS));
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
