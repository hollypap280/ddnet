/* (c) Magnus Auvinen. See licence.txt in the root of the distribution for more information. */
/* If you are missing that file, acquire a complete release at teeworlds.com.                */
#include "controls.h"

#include <base/color.h>
#include <base/dbg.h>
#include <base/fs.h>
#include <base/io.h>
#include <base/mem.h>
#include <base/str.h>
#include <base/time.h>
#include <base/vmath.h>

#include <engine/client.h>
#include <engine/graphics.h>
#include <engine/http.h>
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
#include <cctype>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <limits>
#include <memory>
#include <queue>
#include <ranges>
#include <sstream>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

static int ResolveMacroActiveWeapon(const CCharacterCore &Core, int RequestedWeapon)
{
	if(RequestedWeapon >= WEAPON_HAMMER && RequestedWeapon < NUM_WEAPONS && Core.m_aWeapons[RequestedWeapon].m_Got)
		return RequestedWeapon;
	if(Core.m_aWeapons[WEAPON_HAMMER].m_Got)
		return WEAPON_HAMMER;
	for(int Weapon = WEAPON_HAMMER + 1; Weapon < NUM_WEAPONS; ++Weapon)
	{
		if(Core.m_aWeapons[Weapon].m_Got)
			return Weapon;
	}
	return -1;
}

static void NeutralizeMacroSeekWeaponEdges(CNetObj_PlayerInput &Input)
{
	if(Input.m_Fire & 1)
		++Input.m_Fire;
	if(Input.m_NextWeapon & 1)
		++Input.m_NextWeapon;
	if(Input.m_PrevWeapon & 1)
		++Input.m_PrevWeapon;
	Input.m_Fire &= INPUT_STATE_MASK;
	Input.m_NextWeapon &= INPUT_STATE_MASK;
	Input.m_PrevWeapon &= INPUT_STATE_MASK;
}

// Negative values mark an exact Ninja timer snapshot in legacy Ninja-only
// fields: remaining lifetime ticks and remaining dash ticks.
static int PackMacroNinjaTickState(int RemainingLifetimeTicks, int RemainingMoveTicks)
{
	const int Lifetime = std::clamp(RemainingLifetimeTicks, 0, 0x7fff);
	const int Move = std::clamp(RemainingMoveTicks, 0, 0xffff);
	return -1 - ((Lifetime << 16) | Move);
}

static bool UnpackMacroNinjaTickState(int Encoded, int &RemainingLifetimeTicks, int &RemainingMoveTicks)
{
	if(Encoded >= 0)
		return false;
	const int Packed = -1 - Encoded;
	RemainingLifetimeTicks = (Packed >> 16) & 0x7fff;
	RemainingMoveTicks = Packed & 0xffff;
	return true;
}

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
	if(m_pMacroDownloadRequest)
	{
		m_pMacroDownloadRequest->Abort();
		m_pMacroDownloadRequest.reset();
	}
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
	m_FlyBindActive = false;
	m_MacroPlaybackApplyingRecordedSwap = false;
	m_AutoTripleflyEnabledCopyMoves = false;
	m_FlyTripleflyHitConfirmed = false;
	m_FlyTripleflyLastHammerAttackTick = -1;
	m_FlyTripleflyHitCheckUntilTick = -1;
	m_FlyTripleflyLastDriverVelocity = {};
	m_FlyTripleflyLastDriverVelocityValid = false;
	m_AutoTripleflyToggleActive = false;
	m_AutoTripleflyBindHeld = false;
	m_LandingNeutralPathCount = 0;
	m_LandingDirectionalPathCount = 0;
	m_LandingPredictionTick = -1;
	m_LandingPredictionDirection = 0;
	m_LandingPredictionOrigin = {};
	m_LandingPredictionVelocity = {};
	// Never reuse a landing forecast from the previous map/session.
	m_MacroTrajectoryPreviewEntityCount = 0;
	m_FenbotPlanner.Clear();
	m_FenbotCameraFollowRequested = false;
	m_vFenbotRenderPath.clear();
	m_FenbotRouteVisibleLength = 0.0f;
	m_FenbotRouteRenderInitialized = false;
	m_FenbotPlaybackActive = false;
	m_FenbotPlaybackFreezeTicks = 0;
	m_FenbotPlaybackPending = false;
	m_FenbotSearchStartPending = false;
	m_FenbotAutoContinue = false;
	m_FenbotRecoveryPending = false;
	m_FenbotGoalCompleted = false;
	m_FenbotConnection = std::clamp(g_Config.m_ClDummy, 0, NUM_DUMMIES - 1);
	m_FenbotNoProgressSegments = 0;
	m_FenbotWaypointTiles = 6;
	m_FenbotSegmentStartPathSize = 0;
	m_FenbotPendingRejectedInput = {};
	m_FenbotPendingRejectedInputValid = false;
	m_FenbotSegmentStartPosition = {};
	m_FenbotSegmentStartGoalDistance = 0.0f;
	m_FenbotRetryAfterTick = 0;
	m_vFenbotObservedPath.clear();
	m_FenbotTargetPicking = false;
	m_FenbotRequestedGoal = {};
	m_FenbotRequestedGoalValid = false;
	m_vVortDrawSegments.clear();
	m_vVortDrawCirclePreviewSegments.clear();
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
m_AutoTripleflyToggleActive = false;
m_AutoTripleflyBindHeld = false;
m_TripleflyHookSent = false;
	StopMacroPractice();
	ResetInput(0);
	ResetInput(1);

	std::fill(std::begin(m_aAmmoCount), std::end(m_aAmmoCount), 0);
	std::fill(std::begin(m_aAmmoCountKnown), std::end(m_aAmmoCountKnown), false);

	m_LastSendTime = 0;
	m_MacroRecording = false;
	m_MacroPlaying = false;
	m_MacroPlaybackLive = false;
	m_MacroPlaybackStartPending = false;
	m_MacroPlaybackManualDummyOverride = false;
	m_MacroPlaybackDummySwapOffset = 0;
	m_MacroPlaybackLastTick = -1;
	m_MacroPlaybackLastInputSendTick = -1;
	m_MacroPlaybackSendAccumulator = 0;
	m_MacroRouteNextBranchIndex = 0;
	m_MacroRoutePreviousConnection = -1;
	std::fill(std::begin(m_aAutoHammerOwned), std::end(m_aAutoHammerOwned), false);
	std::fill(std::begin(m_aAutoHammerFlyOwned), std::end(m_aAutoHammerFlyOwned), false);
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
	m_vMacroTrajectoryRendered.clear();
	m_vMacroTrajectoryBlendFrom.clear();
	m_MacroTrajectoryBlendStart = 0;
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
	std::fill(std::begin(m_aAmmoCountKnown), std::end(m_aAmmoCountKnown), false);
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
	CControls *pSelf = static_cast<CControls *>(pUserData);
	pSelf->SetTripleflyAssist(!pSelf->m_AutoTripleflyToggleActive);
}

void CControls::ConAutoTripleflyEnable(IConsole::IResult *pResult, void *pUserData)
{
	(void)pResult;
	CControls *pSelf = static_cast<CControls *>(pUserData);
	pSelf->m_AutoTripleflyBindHeld = true;
	pSelf->SetAutoTriplefly(true);
}

void CControls::ConAutoTripleflyDisable(IConsole::IResult *pResult, void *pUserData)
{
	(void)pResult;
	CControls *pSelf = static_cast<CControls *>(pUserData);
	pSelf->m_AutoTripleflyBindHeld = false;
	pSelf->SetAutoTriplefly(pSelf->m_AutoTripleflyToggleActive);
}

void CControls::ConTripleflyEnable(IConsole::IResult *pResult, void *pUserData)
{
	ConAutoTripleflyEnable(pResult, pUserData);
}

void CControls::ConTripleflyDisable(IConsole::IResult *pResult, void *pUserData)
{
	ConAutoTripleflyDisable(pResult, pUserData);
}

void CControls::ConFlyEnable(IConsole::IResult *pResult, void *pUserData)
{
	(void)pResult;
	CControls *pSelf = static_cast<CControls *>(pUserData);
	if(pSelf->m_FlyBindActive)
		return;
	if(pSelf->Client()->State() != IClient::STATE_ONLINE ||
		!pSelf->Client()->DummyConnected() ||
		pSelf->GameClient()->m_aLocalIds[0] < 0 ||
		pSelf->GameClient()->m_aLocalIds[1] < 0)
	{
		pSelf->GameClient()->Echo("Для флая подключи основной тии и дамми.");
		return;
	}

	// Drop any copied/manual fire edge before the fly helper takes ownership.
	// The hammer helper must generate its own fresh press when the primary tee
	// actually enters hit range.
	CNetObj_PlayerInput &DummyInput = pSelf->GameClient()->m_DummyInput;
	if(DummyInput.m_Fire & 1)
		++DummyInput.m_Fire;
	DummyInput.m_Fire &= INPUT_STATE_MASK;
	pSelf->GameClient()->m_DummyFire = 0;
	// Fly owns the passive tee's movement through SnapInput while held.
	// Do not overwrite the user's global dummy-copy preference: Triplefly and
	// Fly may overlap, and each mode must release only its own input ownership.
	pSelf->m_FlyBindActive = true;
	pSelf->m_FlyTripleflyHitConfirmed = false;
	pSelf->m_FlyTripleflyHitCheckUntilTick = -1;
	pSelf->m_FlyTripleflyLastDriverVelocity = pSelf->GameClient()->m_PredictedChar.m_Vel;
	pSelf->m_FlyTripleflyLastDriverVelocityValid = true;
	const int PassiveId = pSelf->GameClient()->m_aLocalIds[1 - g_Config.m_ClDummy];
	const CCharacter *pPassive = PassiveId >= 0 && PassiveId < MAX_CLIENTS ?
		pSelf->GameClient()->m_PredictedWorld.GetCharacterById(PassiveId) : nullptr;
	pSelf->m_FlyTripleflyLastHammerAttackTick = pPassive ? pPassive->GetAttackTick() : -1;
	pSelf->m_TripleflyFlightActive = false;
	pSelf->m_TripleflyNextHookTick = -1;
	pSelf->m_TripleflyHookStartTick = -1;
	pSelf->m_TripleflyHookEndTick = -1;
	pSelf->m_TripleflyHookSent = false;
	pSelf->GameClient()->Echo("Флай активен: дамми ударит основной тии, затем перейдёт на хук третьего тии.");
}

void CControls::ConFlyDisable(IConsole::IResult *pResult, void *pUserData)
{
	(void)pResult;
	CControls *pSelf = static_cast<CControls *>(pUserData);
	if(!pSelf->m_FlyBindActive)
		return;
	pSelf->m_FlyBindActive = false;
	pSelf->m_FlyTripleflyHitConfirmed = false;
	pSelf->m_FlyTripleflyLastHammerAttackTick = -1;
	pSelf->m_FlyTripleflyHitCheckUntilTick = -1;
	pSelf->m_FlyTripleflyLastDriverVelocityValid = false;
	pSelf->m_TripleflyFlightActive = false;
	pSelf->m_TripleflyNextHookTick = -1;
	pSelf->m_TripleflyHookStartTick = -1;
	pSelf->m_TripleflyHookEndTick = -1;
	pSelf->GameClient()->m_DummyInput.m_Hook = 0;
	pSelf->m_aInputData[1 - g_Config.m_ClDummy].m_Hook = 0;
	std::fill(std::begin(pSelf->m_aTripleflyTargetFound), std::end(pSelf->m_aTripleflyTargetFound), false);
	std::fill(std::begin(pSelf->m_aTripleflyTargetClientId), std::end(pSelf->m_aTripleflyTargetClientId), -1);
	std::fill(std::begin(pSelf->m_aTripleflyTargetLastSeenTick), std::end(pSelf->m_aTripleflyTargetLastSeenTick), -1);
	pSelf->GameClient()->Echo("Флай остановлен.");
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
		m_AutoTripleflyPreviousDummyHammer = g_Config.m_ClDummyHammer;
		m_AutoTripleflyPreviousDummyFire = g_Config.m_ClDummyFire;
		m_AutoTripleflyEnabledCopyMoves = g_Config.m_ClAutoTripleflyCopyMoves != 0;

		m_AutoTripleflyBindActive = true;
		m_FlyTripleflyHitConfirmed = false;
		m_FlyTripleflyLastDriverVelocityValid = false;
		m_FlyTripleflyHitCheckUntilTick = -1;
		g_Config.m_ClAutoTriplefly = 1;
		if(m_MacroPracticeActive && !m_MacroPracticeDummyEnabled)
		{
			m_MacroPracticeDummyInput = {};
			m_MacroPracticeDummyInput.m_PlayerFlags = PLAYERFLAG_PLAYING;
			m_MacroPracticeDummyInput.m_TargetX = 1;
		}
		if(m_AutoTripleflyEnabledCopyMoves)
			g_Config.m_ClDummyCopyMoves = 1;
		g_Config.m_ClDummyHook = 0;
		g_Config.m_ClDummyHammer = 0;
		g_Config.m_ClDummyFire = 0;
		// Suspend all dummy attack paths while this bind is held; restore the
		// user's previous settings when it is released.
		m_TripleflyFlightActive = false;
		m_TripleflyNextHookTick = -1;
		m_TripleflyHookStartTick = -1;
		m_TripleflyHookEndTick = -1;
		m_TripleflyHookDuration = 25;
		m_TripleflyHookGap = 2;
		m_TripleflyHookSent = false;
		std::fill(std::begin(m_aTripleflyTargetFound), std::end(m_aTripleflyTargetFound), false);
		std::fill(std::begin(m_aTripleflyTargetClientId), std::end(m_aTripleflyTargetClientId), -1);
		std::fill(std::begin(m_aTripleflyTargetLastSeenTick), std::end(m_aTripleflyTargetLastSeenTick), -1);
		GameClient()->Echo(m_MacroPracticeActive ?
					   "FP-флай активен: дамми не бьёт тебя, а хукает третьего тии." :
					   "Triplefly активен, пока удерживается бинд. Начни флайт — дамми сам ищет третьего тии.");
	}
	else
	{
		m_AutoTripleflyBindActive = false;
		m_FlyTripleflyHitConfirmed = false;
		m_FlyTripleflyLastDriverVelocityValid = false;
		m_FlyTripleflyHitCheckUntilTick = -1;
		g_Config.m_ClAutoTriplefly = m_AutoTripleflyPreviousAuto;
		if(m_AutoTripleflyEnabledCopyMoves)
			g_Config.m_ClDummyCopyMoves = m_AutoTripleflyPreviousDummyCopyMoves;
		m_AutoTripleflyEnabledCopyMoves = false;
		g_Config.m_ClDummyHook = m_AutoTripleflyPreviousDummyHook;
		g_Config.m_ClDummyHammer = m_AutoTripleflyPreviousDummyHammer;
		g_Config.m_ClDummyFire = m_AutoTripleflyPreviousDummyFire;
		m_TripleflyFlightActive = false;
		m_TripleflyNextHookTick = -1;
		m_TripleflyHookStartTick = -1;
		m_TripleflyHookEndTick = -1;
		m_TripleflyHookGap = 5;
		std::fill(std::begin(m_aTripleflyTargetFound), std::end(m_aTripleflyTargetFound), false);
		std::fill(std::begin(m_aTripleflyTargetClientId), std::end(m_aTripleflyTargetClientId), -1);
		std::fill(std::begin(m_aTripleflyTargetLastSeenTick), std::end(m_aTripleflyTargetLastSeenTick), -1);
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
	if(!(m_AutoTripleflyBindActive || FlyTripleflyHookPhaseActive()) || !m_TripleflyFlightActive ||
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
			// Keep this connection's physical state available when the player
			// swaps tees before the queued weapon change is simulated.
			pSelf->m_aInputData[Dummy].m_WantedWeapon = WantedWeapon;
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
			bool &WasPressed = pBind->m_Action == EMacroPracticeDummyAction::NEXT_WEAPON ?
						   pSelf->m_MacroPracticeNextWeaponPressed :
						   pSelf->m_MacroPracticePrevWeaponPressed;
			int &PendingTransitions = pBind->m_Action == EMacroPracticeDummyAction::NEXT_WEAPON ?
						  pSelf->m_MacroPracticePendingNextWeaponTransitions :
						  pSelf->m_MacroPracticePendingPrevWeaponTransitions;
			if(WasPressed != Pressed)
			{
				WasPressed = Pressed;
				if(PendingTransitions < std::numeric_limits<int>::max())
					++PendingTransitions;
			}
			int &MirrorCounter = pBind->m_Action == EMacroPracticeDummyAction::NEXT_WEAPON ?
				pSelf->m_aInputData[Dummy].m_NextWeapon : pSelf->m_aInputData[Dummy].m_PrevWeapon;
			if((MirrorCounter & 1) != (Pressed ? 1 : 0))
			{
				++MirrorCounter;
				MirrorCounter &= INPUT_STATE_MASK;
			}
			return;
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
		pSelf->m_aInputDirectionLeft[Dummy] = Pressed;
		if(Pressed)
			pSelf->m_MacroPracticePendingDirectionLeft = true;
		break;
	case EMacroPracticeDummyAction::RIGHT:
		pSelf->m_MacroPracticeDirectionRight = Pressed;
		pSelf->m_aInputDirectionRight[Dummy] = Pressed;
		if(Pressed)
			pSelf->m_MacroPracticePendingDirectionRight = true;
		break;
	case EMacroPracticeDummyAction::JUMP:
		pSelf->m_MacroPracticeInput.m_Jump = Pressed ? 1 : 0;
		pSelf->m_aInputData[Dummy].m_Jump = Pressed ? 1 : 0;
		if(Pressed)
			pSelf->m_MacroPracticePendingJump = true;
		break;
	case EMacroPracticeDummyAction::HOOK:
		pSelf->m_MacroPracticeInput.m_Hook = Pressed ? 1 : 0;
		pSelf->m_aInputData[Dummy].m_Hook = Pressed ? 1 : 0;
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
		int &MirrorFire = pSelf->m_aInputData[Dummy].m_Fire;
		if((MirrorFire & 1) != (Pressed ? 1 : 0))
		{
			++MirrorFire;
			MirrorFire &= INPUT_STATE_MASK;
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
		const bool IsNextWeapon = pSet->m_apVariables[0] == &pSelf->m_aInputData[0].m_NextWeapon;
		bool &WasPressed = IsNextWeapon ? pSelf->m_MacroPracticeNextWeaponPressed : pSelf->m_MacroPracticePrevWeaponPressed;
		int &PendingTransitions = IsNextWeapon ? pSelf->m_MacroPracticePendingNextWeaponTransitions :
								    pSelf->m_MacroPracticePendingPrevWeaponTransitions;
		const bool Pressed = Stroke != 0;
		if(WasPressed != Pressed)
		{
			WasPressed = Pressed;
			if(PendingTransitions < std::numeric_limits<int>::max())
				++PendingTransitions;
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
	Console()->Register("+triplefly", "", CFGFLAG_CLIENT, ConTripleflyEnable, this, "Hold Triplefly assist");
	Console()->Register("-triplefly", "", CFGFLAG_CLIENT, ConTripleflyDisable, this, "Release Triplefly assist");
	Console()->Register("+fly", "", CFGFLAG_CLIENT, ConFlyEnable, this, "Hold to make the dummy copy movement and hammer the active tee");
	Console()->Register("-fly", "", CFGFLAG_CLIENT, ConFlyDisable, this, "Release the dummy fly helper");
	Console()->Register("+macro_fly", "", CFGFLAG_CLIENT, ConFlyEnable, this, "Hold to make the dummy copy movement and hammer the active tee");
	Console()->Register("-macro_fly", "", CFGFLAG_CLIENT, ConFlyDisable, this, "Release the dummy fly helper");
	Console()->Register("toggle_auto_triplefly", "", CFGFLAG_CLIENT, ConAutoTriplefly, this, "Toggle Triplefly assist on or off");
	Console()->Register("toggle_triplefly", "", CFGFLAG_CLIENT, ConAutoTriplefly, this, "Toggle Triplefly assist on or off");

	Console()->Register("+macro_practice_fly", "", CFGFLAG_CLIENT, ConMacroPracticeFlyInput, this, "Hold to make the practice dummy face and hammer the active tee");
	Console()->Register("macro_practice", "", CFGFLAG_CLIENT, ConMacroPractice, this, "Toggle isolated FP practice");
	Console()->Register("macro_pause", "", CFGFLAG_CLIENT, ConMacroPause, this, "Pause or resume live macro playback");
	Console()->Register("macro_record", "", CFGFLAG_CLIENT, ConMacroRecord, this, "Start recording a player input macro");
	Console()->Register("macro_stop", "", CFGFLAG_CLIENT, ConMacroStop, this, "Stop recording or playback of a player input macro");
	Console()->Register("macro_save", "s[name]", CFGFLAG_CLIENT, ConMacroSave, this, "Save the recorded player input macro");
	Console()->Register("macro_play", "s[name]", CFGFLAG_CLIENT, ConMacroPlay, this, "Play a saved player input macro");
	Console()->Register("macro_play_first", "", CFGFLAG_CLIENT, ConMacroPlayFirst, this, "Play the first saved player input macro");
	Console()->Register("macro_delete", "s[name]", CFGFLAG_CLIENT, ConMacroDelete, this, "Delete a saved player input macro");
	Console()->Register("macro_import", "s[path] s[name]", CFGFLAG_CLIENT, ConMacroImport, this, "Import a .dmacro file into the client's macro folder");
	Console()->Register("macro_export", "s[name] s[path]", CFGFLAG_CLIENT, ConMacroExport, this, "Export a saved .dmacro file to a chosen path");
	Console()->Register("macro_move", "s[name] s[folder]", CFGFLAG_CLIENT, ConMacroMove, this, "Move a saved macro into another macro folder");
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
	Console()->Register("fenbot_play", "", CFGFLAG_CLIENT, ConFenbotPlay, this, "Play the selected Fenbot route");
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
			// This connection change is part of the recorded frame, not a
			// user override. Mark it before the config callback runs so it
			// cannot invert the recorded main/dummy role mapping.
			m_MacroPlaybackApplyingRecordedSwap = true;
			g_Config.m_ClDummy = RequestedDummy;
			// When the macro itself changes tees, keep that final selection
			// after playback instead of restoring an old camera/tee connection.
			m_MacroPlaybackOriginalDummy = RequestedDummy;
			RebaseMacroPlaybackCounters(RequestedDummy, Index - 1);
			RebaseMacroPlaybackCounters(1 - RequestedDummy, Index - 1);
			m_MacroPlaybackLastTick = Client()->PredGameTick(m_MacroPlaybackDummy);
			m_MacroPlaybackLastInputSendTick = m_MacroPlaybackLastTick;
			m_MacroPlaybackSendAccumulator = 0;
			// The next tee may have a different predicted tick clock. Do not
			// carry timing debt from the previous connection across a recorded swap.
			m_MacroPracticeAccumulator = 0;
			m_MacroPracticePhysicsRemainder = 0;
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
	constexpr uint32_t MACRO_FILE_VERSION = 22;
	constexpr uint32_t MACRO_MAX_FILE_INPUT_SAMPLES = 500000;
	constexpr uint32_t MACRO_MAX_FILE_EVENTS = 50000;
	constexpr uint32_t MACRO_MAX_RECORDING_FRAMES = 5000;

	bool GetMacroDownloadsDirectory(char *pBuffer, unsigned BufferSize)
	{
		// On Windows, resolve the shell's Downloads known folder. getenv() is
		// not a UTF-8 API there and can return ANSI bytes for Cyrillic profiles.
		if(BufferSize > (unsigned)std::numeric_limits<int>::max() ||
			fs_downloads_path(pBuffer, (int)BufferSize) != 0 || !pBuffer[0])
			return false;
		// The Downloads directory normally exists; create it on clean profiles.
		if(fs_makedir(pBuffer) != 0 && !fs_is_dir(pBuffer))
			return false;
		return true;
	}

	int MacroDownloadsListCallback(const char *pName, int IsDir, int DirType, void *pUser)
	{
		(void)DirType;
		if(IsDir || !pName)
			return 0;
		const size_t Length = str_length(pName);
		if(Length > 7 && str_comp(pName + Length - 7, ".dmacro") == 0)
			static_cast<std::vector<std::string> *>(pUser)->emplace_back(pName);
		return 0;
	}

	bool IsSafeMacroDownloadName(const char *pName)
	{
		if(!pName || !pName[0])
			return false;
		for(const unsigned char *p = reinterpret_cast<const unsigned char *>(pName); *p; ++p)
		{
			if(!std::isalnum(*p) && *p != '_' && *p != '-' && *p != ' ')
				return false;
		}
		return true;
	}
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
		m_MacroRecordingStartTime <= 0 || (Type != 0 && Type != 1 && Type != 2))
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

		// The per-physics-tick frame is the authoritative gameplay input. It
		// contains the exact button edges consumed by the private DDNet world.
		// Input samples may contain multiple transitions at the same source tick
		// (for example a hook press and release between physics steps). Replacing
		// the full frame with the last sample would erase the press or synthesize
		// a weapon command at the wrong tick. Samples only refine the sub-tick aim.
		pFrameInput->m_TargetX = It->m_Input.m_TargetX;
		pFrameInput->m_TargetY = It->m_Input.m_TargetY;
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
	char m_aFolder[96]{};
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

static bool IsValidMacroFolderPath(const char *pPath)
{
	if(!pPath || !pPath[0] || str_length(pPath) >= 96)
		return false;

	char aSegment[48];
	size_t SegmentLength = 0;
	for(size_t i = 0;; ++i)
	{
		const unsigned char Ch = (unsigned char)pPath[i];
		if(Ch == '/' || Ch == '\0')
		{
			if(SegmentLength == 0)
				return false;
			aSegment[SegmentLength] = '\0';
			if(!IsValidMacroFolderName(aSegment))
				return false;
			SegmentLength = 0;
			if(Ch == '\0')
				break;
			continue;
		}
		if(Ch == '\\' || SegmentLength + 1 >= sizeof(aSegment))
			return false;
		aSegment[SegmentLength++] = (char)Ch;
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
	if(!IsValidMacroFolderPath(pFolder))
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
	int SegmentStart = 0;
	for(int i = 0; pName[i]; ++i)
	{
		const unsigned char Ch = (unsigned char)pName[i];
		if(Ch == '/')
		{
			const size_t SegmentLength = (size_t)(Out - SegmentStart);
			if(SegmentLength == 0 || SegmentLength >= 48)
				return false;
			char aFolderSegment[48];
			mem_copy(aFolderSegment, aSafeName + SegmentStart, SegmentLength);
			aFolderSegment[SegmentLength] = '\0';
			if(!IsValidMacroFolderName(aFolderSegment))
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
	char aFolderPath[160];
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
		      (Version >= 9 && Version <= MACRO_FILE_VERSION);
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
		if(Version >= 22)
			ReadOk = ReadFramesUntilPosition(SMacroFrame{});
		else if(Version == 21)
			ReadOk = ReadFramesUntilPosition(SMacroFrameV21{});
		else if(Version == 20)
			ReadOk = ReadFramesUntilPosition(SMacroFrameV20{});
		else if(Version == 19)
			ReadOk = ReadFramesUntilPosition(SMacroFrameV19{});
		else if(Version >= 14)
			ReadOk = ReadFramesUntilPosition(SMacroFrameV18{});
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
	if(pContext->m_aFolder[0] &&
		str_length(pContext->m_aFolder) + 1 + BaseNameLength >= sizeof(Info.m_aName))
		return 0;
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

	const int64_t FileLength = io_length(File);
	uint32_t Magic = 0;
	uint32_t Version = 0;
	uint32_t Count = 0;
	bool HeaderValid = FileLength >= 0 && FileLength <= 64LL * 1024 * 1024 &&
		io_read(File, &Magic, sizeof(Magic)) == sizeof(Magic) &&
		io_read(File, &Version, sizeof(Version)) == sizeof(Version) &&
		io_read(File, &Count, sizeof(Count)) == sizeof(Count) &&
		Magic == MACRO_FILE_MAGIC && Version >= 9 && Version <= MACRO_FILE_VERSION &&
		Count > 0 && Count <= MACRO_MAX_FILE_FRAMES;
	uint32_t RecordedRate = SERVER_TICK_SPEED;
	char aMapName[64]{};
	if(HeaderValid)
	{
		Info.m_TickCount = (int)Count;
		HeaderValid = io_read(File, aMapName, sizeof(aMapName)) == sizeof(aMapName);
		if(HeaderValid)
			str_copy(Info.m_aMapName, aMapName);
	}
	// Current macro files store the recording rate after the map name.
	if(HeaderValid)
		HeaderValid = io_read(File, &RecordedRate, sizeof(RecordedRate)) == sizeof(RecordedRate) &&
			RecordedRate >= 1 && RecordedRate <= SERVER_TICK_SPEED;

	if(HeaderValid)
	{
		const uint64_t DurationMs = ((uint64_t)Count * 1000u + SERVER_TICK_SPEED / 2u) / SERVER_TICK_SPEED;
		Info.m_DurationMs = (int)std::min<uint64_t>(DurationMs, (uint64_t)std::numeric_limits<int>::max());
		const int64_t FrameBytes = (int64_t)Count *
			(Version >= 22 ? (int64_t)sizeof(SMacroFrame) : Version == 21 ? (int64_t)sizeof(SMacroFrameV21) :
				Version == 20 ? (int64_t)sizeof(SMacroFrameV20) : Version == 19 ? (int64_t)sizeof(SMacroFrameV19) : Version >= 14 ? (int64_t)sizeof(SMacroFrameV18) :
				Version >= 12 ? (int64_t)sizeof(SMacroFrameV13) :
				Version == 11 ? (int64_t)sizeof(SMacroFrameV11) :
				Version == 10 ? (int64_t)sizeof(SMacroFrameV10) : (int64_t)sizeof(SMacroFrameV9));
		const int64_t TimestampBytes = Version >= 13 ? (int64_t)Count * sizeof(uint32_t) : 0;
		const int64_t HeaderBytes = sizeof(Magic) + sizeof(Version) + sizeof(Count) + sizeof(aMapName) + sizeof(RecordedRate);
		const int64_t BasePayloadBytes = HeaderBytes + FrameBytes + TimestampBytes;
		HeaderValid = FileLength >= BasePayloadBytes && io_skip(File, FrameBytes) == 0;
		if(HeaderValid && Version >= 13)
		{
			uint32_t FirstFrameTime = 0;
			uint32_t LastFrameTime = 0;
			HeaderValid = io_read(File, &FirstFrameTime, sizeof(FirstFrameTime)) == sizeof(FirstFrameTime);
			if(HeaderValid && Count > 1)
			{
				// The first timestamp has already been consumed. Skip only the
				// timestamps between the first and last, then read the actual last
				// value. Skipping Count - 1 here and reading again consumed the
				// next payload field, hiding every otherwise-valid V13+ macro.
				HeaderValid = io_skip(File, (int64_t)(Count - 2) * sizeof(uint32_t)) == 0 &&
					io_read(File, &LastFrameTime, sizeof(LastFrameTime)) == sizeof(LastFrameTime);
			}
			else
				LastFrameTime = FirstFrameTime;
			HeaderValid = HeaderValid && LastFrameTime >= FirstFrameTime;
		}
		if(HeaderValid && Version < 15)
			HeaderValid = FileLength == BasePayloadBytes;
		if(HeaderValid && Version >= 15)
		{
			uint32_t aInputSampleCounts[NUM_DUMMIES]{};
			HeaderValid = io_read(File, aInputSampleCounts, sizeof(aInputSampleCounts)) == sizeof(aInputSampleCounts);
			uint64_t TotalSamples = 0;
			for(const uint32_t SampleCount : aInputSampleCounts)
			{
				if(SampleCount > MACRO_MAX_FILE_INPUT_SAMPLES)
					HeaderValid = false;
				TotalSamples += SampleCount;
			}
			const int64_t SampleBytes = (int64_t)TotalSamples * sizeof(SMacroInputSample);
			const int64_t SamplesEnd = BasePayloadBytes + (int64_t)sizeof(aInputSampleCounts) + SampleBytes;
			if(TotalSamples > (uint64_t)MACRO_MAX_FILE_INPUT_SAMPLES * NUM_DUMMIES ||
				FileLength < SamplesEnd || io_skip(File, SampleBytes) != 0)
				HeaderValid = false;
			if(HeaderValid && Version == 15)
				HeaderValid = FileLength == SamplesEnd;
			else if(HeaderValid && Version >= 16)
			{
				uint32_t EventCount = 0;
				HeaderValid = io_read(File, &EventCount, sizeof(EventCount)) == sizeof(EventCount) &&
					EventCount <= MACRO_MAX_FILE_EVENTS;
				const int64_t EventBytes = (int64_t)EventCount * sizeof(SMacroEventSample);
				HeaderValid = HeaderValid && FileLength == SamplesEnd + (int64_t)sizeof(EventCount) + EventBytes &&
					io_skip(File, EventBytes) == 0;
			}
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
	auto AddFolder = [&](const char *pRelativeFolder) {
		char aFolderPath[160];
		if(!MacroFolderPath(pRelativeFolder, aFolderPath, sizeof(aFolderPath)))
			return;
		SMacroListContext Context{this, &vMacros, {}};
		if(pRelativeFolder && pRelativeFolder[0])
			str_copy(Context.m_aFolder, pRelativeFolder);
		Storage()->ListDirectory(IStorage::TYPE_SAVE, aFolderPath, MacroListCallback, &Context);
	};

	// nullptr means the entire library, including every nested legacy folder.
	// An explicit folder name retains the old one-folder query behavior.
	if(pFolder)
		AddFolder(pFolder);
	else
	{
		AddFolder("");
		std::vector<std::string> vFolders;
		GetMacroFolders(vFolders);
		for(const std::string &Folder : vFolders)
			AddFolder(Folder.c_str());
	}

	std::sort(vMacros.begin(), vMacros.end(), [](const SMacroInfo &Left, const SMacroInfo &Right) {
		if(Left.m_Pinned != Right.m_Pinned)
			return Left.m_Pinned > Right.m_Pinned;
		return str_comp_nocase(Left.m_aName, Right.m_aName) < 0;
	});
}

void CControls::GetMacroFolders(std::vector<std::string> &vFolders)
{
	vFolders.clear();
	std::function<void(const std::string &, const std::string &)> ScanFolders;
	ScanFolders = [&](const std::string &DirectoryPath, const std::string &RelativePath) {
		std::vector<std::string> vChildren;
		SMacroFolderListContext Context{&vChildren};
		Storage()->ListDirectory(IStorage::TYPE_SAVE, DirectoryPath.c_str(), MacroFolderListCallback, &Context);
		for(const std::string &Child : vChildren)
		{
			const std::string FullName = RelativePath.empty() ? Child : RelativePath + "/" + Child;
			if(FullName.size() >= 96)
				continue;
			vFolders.emplace_back(FullName);
			ScanFolders(DirectoryPath + "/" + Child, FullName);
		}
	};
	ScanFolders("macros", "");
	std::sort(vFolders.begin(), vFolders.end(), [](const std::string &Left, const std::string &Right) {
		return str_comp_nocase(Left.c_str(), Right.c_str()) < 0;
	});
}

bool CControls::CreateMacroFolder(const char *pFolder)
{
	if(!IsValidMacroFolderPath(pFolder))
		return false;
	if(!Storage()->CreateFolder("macros", IStorage::TYPE_SAVE) &&
		!Storage()->FolderExists("macros", IStorage::TYPE_SAVE))
		return false;

	std::string CurrentPath = "macros";
	std::string Segment;
	for(size_t i = 0;; ++i)
	{
		const char Ch = pFolder[i];
		if(Ch == '/' || Ch == '\0')
		{
			CurrentPath += "/";
			CurrentPath += Segment;
			if(!Storage()->CreateFolder(CurrentPath.c_str(), IStorage::TYPE_SAVE) &&
				!Storage()->FolderExists(CurrentPath.c_str(), IStorage::TYPE_SAVE))
				return false;
			Segment.clear();
			if(Ch == '\0')
				break;
		}
		else
			Segment += Ch;
	}
	return true;
}

bool CControls::IsMacroFolderPinned(const char *pFolder)
{
	char aPath[160];
	return MacroFolderPinPath(pFolder, aPath, sizeof(aPath)) &&
	       Storage()->FileExists(aPath, IStorage::TYPE_SAVE);
}

bool CControls::ToggleMacroFolderPin(const char *pFolder)
{
	char aPath[160], aFolderPath[160];
	if(!MacroFolderPinPath(pFolder, aPath, sizeof(aPath)) ||
		!MacroFolderPath(pFolder, aFolderPath, sizeof(aFolderPath)) ||
		!Storage()->FolderExists(aFolderPath, IStorage::TYPE_SAVE))
		return false;
	if(IsMacroFolderPinned(pFolder))
		return Storage()->RemoveFile(aPath, IStorage::TYPE_SAVE);
	IOHANDLE File = Storage()->OpenFile(aPath, IOFLAG_WRITE, IStorage::TYPE_SAVE);
	if(!File)
		return false;
	io_close(File);
	return true;
}

bool CControls::DeleteMacroFolder(const char *pFolder)
{
	char aFolderPath[160];
	if(!pFolder || !pFolder[0] || IsMacroFolderPinned(pFolder) || !MacroFolderPath(pFolder, aFolderPath, sizeof(aFolderPath)) ||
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
			std::string FilePath = DirectoryPath;
			FilePath += "/";
			FilePath += FileName;
			if(!Storage()->RemoveFile(FilePath.c_str(), IStorage::TYPE_SAVE))
				return false;
		}
		for(const std::string &DirectoryName : Context.m_vDirectories)
		{
			if(!IsValidMacroFolderName(DirectoryName.c_str()))
				return false;
			std::string ChildDirectoryPath = DirectoryPath;
			ChildDirectoryPath += "/";
			ChildDirectoryPath += DirectoryName;
			if(!RemoveDirectory(ChildDirectoryPath))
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
	char aOldRoutePath[160], aNewRoutePath[160];
	const bool HasRoutePath = MacroRoutePath(pName, aOldRoutePath, sizeof(aOldRoutePath));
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

	if(pFolder && pFolder[0] && !CreateMacroFolder(pFolder))
		return false;
	if(!Storage()->RenameFile(aOldPath, aNewPath, IStorage::TYPE_SAVE))
		return false;

	if(Storage()->FileExists(aOldPinPath, IStorage::TYPE_SAVE) &&
		!Storage()->RenameFile(aOldPinPath, aNewPinPath, IStorage::TYPE_SAVE))
	{
		Storage()->RenameFile(aNewPath, aOldPath, IStorage::TYPE_SAVE);
		return false;
	}
	if(HasRoutePath && Storage()->FileExists(aOldRoutePath, IStorage::TYPE_SAVE))
	{
		if(!MacroRoutePath(aNewName, aNewRoutePath, sizeof(aNewRoutePath)) ||
			Storage()->FileExists(aNewRoutePath, IStorage::TYPE_SAVE) ||
			!Storage()->RenameFile(aOldRoutePath, aNewRoutePath, IStorage::TYPE_SAVE))
		{
			Storage()->RenameFile(aNewPath, aOldPath, IStorage::TYPE_SAVE);
			if(Storage()->FileExists(aNewPinPath, IStorage::TYPE_SAVE))
				Storage()->RenameFile(aNewPinPath, aOldPinPath, IStorage::TYPE_SAVE);
			return false;
		}
	}
	return true;
}

int CControls::MoveMacrosToFolder(const std::vector<std::string> &vNames, const char *pFolder)
{
	int Moved = 0;
	for(const std::string &Name : vNames)
		if(MoveMacroToFolder(Name.c_str(), pFolder))
			++Moved;
	return Moved;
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
		!GameClient()->m_PredictedWorld.GetCharacterById(LocalId))
	{
		GameClient()->Echo("Не найден активный персонаж в предсказанном игровом мире.");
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

	// Clone one coherent predicted snapshot for both local tees and every
	// interactive entity. Mixing a confirmed primary tee with a predicted
	// dummy gives the private world mismatched positions/velocities at startup.
	MacroPractice::CopyWorldDetached(m_MacroPracticeWorld, GameClient()->m_PredictedWorld);
	// Copy every team's current open/closed and timed switch status from prediction.
	m_MacroPracticeWorld.Switchers() = GameClient()->m_PredictedWorld.Switchers();
	// Use a separate collision grid: CDoor::ResetCollision and CDoor::Destroy
	// write generated door tiles, and FP must never alter the live game world.
	m_MacroPracticeCollision.Init(GameClient()->Layers());
	const int HighestSwitchNumber = m_MacroPracticeCollision.m_HighestSwitchNumber;
	if((int)m_MacroPracticeWorld.Switchers().size() <= HighestSwitchNumber)
	{
		const auto ExistingSwitchers = m_MacroPracticeWorld.Switchers();
		m_MacroPracticeWorld.m_Core.InitSwitchers(HighestSwitchNumber);
		std::copy(ExistingSwitchers.begin(), ExistingSwitchers.end(),
			m_MacroPracticeWorld.Switchers().begin());
	}
	m_MacroPracticeWorld.SetCollision(&m_MacroPracticeCollision);
	m_MacroPracticeWorld.m_IsMacroPracticeWorld = true;
	m_MacroPracticeWorld.ResetDoorCollision();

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
	m_MacroPracticeWorld.m_GameTick = Client()->PredGameTick(Dummy);

	CCharacter *pCharacter = m_MacroPracticeWorld.GetCharacterById(LocalId);
	if(!pCharacter)
	{
		m_MacroPracticeWorld.Clear();
		m_MacroPracticeWorld.SetCollision(nullptr);
		m_MacroPracticeCollision.Unload();
		m_MacroPracticeLocalId = -1;
		GameClient()->Echo("Не удалось скопировать персонажа в тренировочный мир.");
		RestoreMacroBinds();
		return false;
	}

	// Ammo is attached to the selected weapon in each network snapshot. The
	// previous snapshot can therefore supply the exact reserve for the weapon
	// we just switched away from; the current snapshot is applied afterwards
	// and wins whenever it reports that same weapon.
	if(const CNetObj_Character *pPreviousCharacter = GameClient()->m_Snap.m_pLocalPrevCharacter)
	{
		const int PreviousWeapon = pPreviousCharacter->m_Weapon;
		if(PreviousWeapon >= WEAPON_GUN && PreviousWeapon < WEAPON_NINJA)
		{
			m_aAmmoCount[PreviousWeapon] = pPreviousCharacter->m_AmmoCount;
			m_aAmmoCountKnown[PreviousWeapon] = true;
		}
	}
	if(const CNetObj_Character *pLocalCharacter = GameClient()->m_Snap.m_pLocalCharacter)
	{
		const int SnapshotWeapon = pLocalCharacter->m_Weapon;
		if(SnapshotWeapon >= 0 && SnapshotWeapon < NUM_WEAPONS)
		{
			m_aAmmoCount[SnapshotWeapon] = pLocalCharacter->m_AmmoCount;
			m_aAmmoCountKnown[SnapshotWeapon] = true;
		}
	}
	CCharacterCore InitialPracticeCore = pCharacter->GetCore();
	for(int Weapon = WEAPON_GUN; Weapon < WEAPON_NINJA; ++Weapon)
	{
		if(!InitialPracticeCore.m_aWeapons[Weapon].m_Got)
			continue;
		if(m_MacroPracticeWorld.m_WorldConfig.m_InfiniteAmmo ||
			(Weapon == WEAPON_GUN && InitialPracticeCore.m_Jetpack))
		{
			InitialPracticeCore.m_aWeapons[Weapon].m_Ammo = -1;
		}
		else if(m_aAmmoCountKnown[Weapon])
		{
			// A real snapshot count always wins over stale prediction state.
			InitialPracticeCore.m_aWeapons[Weapon].m_Ammo = m_aAmmoCount[Weapon];
		}
		else if(m_aAmmoCount[Weapon] > 0)
		{
			// Sv_WeaponPickup invalidates an older exact count and supplies a
			// provisional reserve (normally 10), which must beat stale prediction.
			InitialPracticeCore.m_aWeapons[Weapon].m_Ammo = m_aAmmoCount[Weapon];
		}
		else if(InitialPracticeCore.m_aWeapons[Weapon].m_Ammo >= 0)
		{
			// Prediction can retain the last exact count for an owned weapon even
			// after the live tee switches away from it. Keep that count when no
			// newer pickup hint or exact snapshot is available.
			m_aAmmoCount[Weapon] = InitialPracticeCore.m_aWeapons[Weapon].m_Ammo;
			m_aAmmoCountKnown[Weapon] = true;
		}
		else
		{
			// The server sends exact ammo only for the selected weapon. If neither
			// prediction nor a pickup hint has a value, avoid a false -1 infinite
			// reserve and start this unknown finite weapon empty.
			InitialPracticeCore.m_aWeapons[Weapon].m_Ammo = 0;
		}
	}
	pCharacter->SetCore(InitialPracticeCore);

	pCharacter->m_IsLocal = true;
	m_MacroPracticeActive = true;
	m_MacroPracticeDummySwapPending = false;
	m_MacroPracticeWaiting = false;
	m_MacroPracticeFlyHeld = false;
	m_MacroPracticeFlyReleasePending = false;
	m_MacroPracticeAccumulator = 0;
	m_MacroPracticePhysicsRemainder = 0;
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
						GameClient()->m_aClients[OtherLocalId].m_Team :
						m_MacroPracticeWorld.Teams()->Team(LocalId);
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
						GameClient()->m_aClients[OtherLocalId].m_Team :
						m_MacroPracticeWorld.Teams()->Team(LocalId);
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

			// The second local tee is recorded too. Do not replace its actual
			// held movement, jump, hook, fire or weapon counters with idle input.
			CNetObj_PlayerInput OtherInput = pSourceOther ?
				pSourceOther->GetInput() : pPracticeOther->GetInput();
			OtherInput.m_PlayerFlags = PLAYERFLAG_PLAYING;
			pPracticeOther->ResetInputState(&OtherInput);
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
	PopulateMacroPracticeMapDraggers();
	PopulateMacroPracticeMapDoors();
	m_MacroPracticeWorld.ResetDoorCollision();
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
	MacroPractice::CopyWorldDetached(m_MacroPracticeStartWorld, m_MacroPracticeWorld);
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
	m_MacroPracticeNextWeaponPressed = false;
	m_MacroPracticePrevWeaponPressed = false;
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
	std::fill(std::begin(m_aMacroPracticeReleaseJump), std::end(m_aMacroPracticeReleaseJump), false);
	std::fill(std::begin(m_aMacroPracticeReleaseHook), std::end(m_aMacroPracticeReleaseHook), false);
	std::fill(std::begin(m_aMacroPracticeReleaseDirection), std::end(m_aMacroPracticeReleaseDirection), false);

	pCharacter->ResetInputState(&m_MacroPracticeInput);
	if(CCharacter *pPracticeOther = m_MacroPracticeWorld.GetCharacterById(GameClient()->m_aLocalIds[1 - Dummy]))
	{
		// Keep the dummy's complete starting input. This tee is recorded and
		// simulated alongside the active tee, not frozen into an idle state.
		CNetObj_PlayerInput OtherInput = pPracticeOther->GetInput();
		OtherInput.m_PlayerFlags = PLAYERFLAG_PLAYING;
		pPracticeOther->ResetInputState(&OtherInput);
	}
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
	m_MacroPracticeNextWeaponPressed = false;
	m_MacroPracticePrevWeaponPressed = false;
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
	SetMacroFlyButton(false);
	m_MacroPracticeFlyHeld = false;
	m_MacroPracticeFlyReleasePending = false;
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
	m_MacroPlaybackApplyingRecordedSwap = false;
	m_MacroPracticeWaiting = false;
	std::fill(std::begin(m_aMacroPracticeReleaseJump), std::end(m_aMacroPracticeReleaseJump), false);
	std::fill(std::begin(m_aMacroPracticeReleaseHook), std::end(m_aMacroPracticeReleaseHook), false);
	std::fill(std::begin(m_aMacroPracticeReleaseDirection), std::end(m_aMacroPracticeReleaseDirection), false);
	m_MacroPracticeAccumulator = 0;
	m_MacroPracticePhysicsRemainder = 0;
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
	m_MacroPlaybackLastInputSendTick = -1;
	m_MacroPlaybackSendAccumulator = 0;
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
	m_MacroPracticeNextWeaponPressed = false;
	m_MacroPracticePrevWeaponPressed = false;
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
	m_MacroPracticeWorld.SetCollision(nullptr);
	m_MacroPracticeStartWorld.SetCollision(nullptr);
	m_MacroPracticeCollision.Unload();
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
	m_MacroPracticeWorld.m_MacroPracticeSwitchesEnabled = g_Config.m_ClMacroPracticeSwitchMode != 2;
	m_MacroPracticeWorld.m_MacroPracticeSwitchesDummyOnly = g_Config.m_ClMacroPracticeSwitchMode == 1;
	m_MacroPracticeWorld.m_MacroPracticeSwitchAllowedClientId = GameClient()->m_aLocalIds[1];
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

				// Both local tees belong to the macro timeline. Preserve the second
				// tee's actual input from the live prediction instead of replacing
				// it with idle input when the private world is initialized.
				CNetObj_PlayerInput LocalInput = pLiveCharacter->GetInput();
				LocalInput.m_PlayerFlags = PLAYERFLAG_PLAYING;
				pPracticeCharacter->ResetInputState(&LocalInput);
				pPracticeCharacter->m_IsLocal = false;
				m_aMacroPracticeSnapshotInitialized[ClientId] = true;
			}
			else if(!pPracticeCharacter && Info.m_Active)
			{
				// Snapshot fallback only when no predicted local tee is available.
				CNetObj_DDNetCharacter *pExtended = Info.m_HasExtendedData ?
									    &GameClient()->m_Snap.m_aCharacters[ClientId].m_ExtendedData :
									    nullptr;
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
					CNetObj_PlayerInput LocalInput = pPracticeCharacter->GetInput();
					LocalInput.m_PlayerFlags = PLAYERFLAG_PLAYING;
					pPracticeCharacter->ResetInputState(&LocalInput);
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
								    &GameClient()->m_Snap.m_aCharacters[ClientId].m_ExtendedData :
								    nullptr;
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
		if(g_Config.m_ClMacroPracticeFreezeOthers)
		{
			const bool IsHookedInPractice = pPracticeCharacter->Core()->HookedPlayer() >= 0 ||
							!pPracticeCharacter->Core()->m_AttachedPlayers.empty();
			pPracticeCharacter->m_IsMacroPracticeParked = !IsHookedInPractice;
		}
		else
			pPracticeCharacter->m_IsMacroPracticeParked = false;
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

	CCollision *pCollision = m_MacroPracticeWorld.Collision();
	if(!pCollision)
		return;

	CGameWorld &World = m_MacroPracticeWorld;
	const int Width = pCollision->GetWidth();
	const int Height = pCollision->GetHeight();
	const int aLayers[] = {LAYER_GAME, LAYER_FRONT, LAYER_SWITCH};

	for(int LayerIndex = 0; LayerIndex < (int)std::size(aLayers); ++LayerIndex)
	{
		const int Layer = aLayers[LayerIndex];
		if((Layer == LAYER_FRONT && !pCollision->FrontLayer()) ||
			(Layer == LAYER_SWITCH && !pCollision->SwitchLayer()))
			continue;

		for(int Y = 0; Y < Height; ++Y)
		{
			for(int X = 0; X < Width; ++X)
			{
				const int Entity = pCollision->Entity(X, Y, Layer);
				CPickupData Data{};
				Data.m_Subtype = 0;
				switch(Entity)
				{
				case ENTITY_ARMOR_1: Data.m_Type = POWERUP_ARMOR; break;
				case ENTITY_HEALTH_1: Data.m_Type = POWERUP_HEALTH; break;
				case ENTITY_WEAPON_SHOTGUN:
					Data.m_Type = POWERUP_WEAPON;
					Data.m_Subtype = WEAPON_SHOTGUN;
					break;
				case ENTITY_WEAPON_GRENADE:
					Data.m_Type = POWERUP_WEAPON;
					Data.m_Subtype = WEAPON_GRENADE;
					break;
				case ENTITY_WEAPON_LASER:
					Data.m_Type = POWERUP_WEAPON;
					Data.m_Subtype = WEAPON_LASER;
					break;
				case ENTITY_POWERUP_NINJA: Data.m_Type = POWERUP_NINJA; break;
				case ENTITY_ARMOR_SHOTGUN: Data.m_Type = POWERUP_ARMOR_SHOTGUN; break;
				case ENTITY_ARMOR_GRENADE: Data.m_Type = POWERUP_ARMOR_GRENADE; break;
				case ENTITY_ARMOR_NINJA: Data.m_Type = POWERUP_ARMOR_NINJA; break;
				case ENTITY_ARMOR_LASER: Data.m_Type = POWERUP_ARMOR_LASER; break;
				default: continue;
				}

				Data.m_Pos = vec2(X * 32.0f + 16.0f, Y * 32.0f + 16.0f);
				const int MapIndex = pCollision->GetPureMapIndex(Data.m_Pos);
				Data.m_SwitchNumber = Layer == LAYER_SWITCH ? pCollision->GetSwitchNumber(MapIndex) : 0;

				bool Exists = false;
				for(CPickup *pExisting = static_cast<CPickup *>(World.FindFirst(CGameWorld::ENTTYPE_PICKUP));
					pExisting; pExisting = static_cast<CPickup *>(pExisting->TypeNext()))
				{
					if(distance(pExisting->m_Pos, Data.m_Pos) < 1.0f &&
						pExisting->Type() == Data.m_Type && pExisting->Subtype() == Data.m_Subtype &&
						pExisting->m_Number == Data.m_SwitchNumber)
					{
						Exists = true;
						break;
					}
				}
				if(Exists)
					continue;

				const int PickupId = 0x40000000 + ((Y * Width + X) * 3) + LayerIndex;
				if(World.GetEntity(PickupId, CGameWorld::ENTTYPE_PICKUP))
					continue;

				auto *pPickup = new CPickup(&World, PickupId, &Data);
				World.InsertEntity(pPickup);
			}
		}
	}
}

void CControls::PopulateMacroPracticeMapDraggers()
{
	if(!m_MacroPracticeActive)
		return;

	CCollision *pCollision = m_MacroPracticeWorld.Collision();
	if(!pCollision)
		return;

	CGameWorld &World = m_MacroPracticeWorld;
	const int Width = pCollision->GetWidth();
	const int Height = pCollision->GetHeight();
	const int aLayers[] = {LAYER_GAME, LAYER_FRONT, LAYER_SWITCH};

	for(int LayerIndex = 0; LayerIndex < (int)std::size(aLayers); ++LayerIndex)
	{
		const int Layer = aLayers[LayerIndex];
		if((Layer == LAYER_FRONT && !pCollision->FrontLayer()) ||
			(Layer == LAYER_SWITCH && !pCollision->SwitchLayer()))
			continue;

		for(int Y = 0; Y < Height; ++Y)
		{
			for(int X = 0; X < Width; ++X)
			{
				const int Entity = pCollision->Entity(X, Y, Layer);
				const bool IgnoreWalls = Entity >= ENTITY_DRAGGER_WEAK_NW && Entity <= ENTITY_DRAGGER_STRONG_NW;
				const bool IsDragger = (Entity >= ENTITY_DRAGGER_WEAK && Entity <= ENTITY_DRAGGER_STRONG) || IgnoreWalls;
				if(!IsDragger)
					continue;

				const int Strength = Entity - (IgnoreWalls ? ENTITY_DRAGGER_WEAK_NW : ENTITY_DRAGGER_WEAK) + 1;
				const vec2 Position(X * 32.0f + 16.0f, Y * 32.0f + 16.0f);
				const int MapIndex = pCollision->GetPureMapIndex(Position);
				int SwitchNumber = 0;
				if(Layer == LAYER_SWITCH)
					SwitchNumber = pCollision->GetSwitchNumber(MapIndex);

				bool Exists = false;
				for(CEntity *pEntity = World.FindFirst(CGameWorld::ENTTYPE_DRAGGER);
					pEntity; pEntity = pEntity->TypeNext())
				{
					const CDragger *pExisting = static_cast<const CDragger *>(pEntity);
					if(distance(pExisting->GetPosition(), Position) < 1.0f &&
						pExisting->GetStrength() == Strength &&
						pExisting->m_Number == SwitchNumber &&
						pExisting->IgnoresWalls() == IgnoreWalls)
					{
						Exists = true;
						break;
					}
				}
				if(Exists)
					continue;

				const int DraggerId = 0x10000000 + ((Y * Width + X) * 3) + LayerIndex;
				if(World.GetEntity(DraggerId, CGameWorld::ENTTYPE_DRAGGER))
					continue;

				CLaserData Data{};
				Data.m_From = Position;
				Data.m_To = Position;
				Data.m_Type = LASERTYPE_DRAGGER;
				Data.m_Owner = -1;
				Data.m_Subtype = ((Strength - 1) << 1) | (IgnoreWalls ? 1 : 0);
				Data.m_SwitchNumber = SwitchNumber;
				World.InsertEntity(new CDragger(&World, DraggerId, &Data));
			}
		}
	}
}
void CControls::PopulateMacroPracticeMapDoors()
{
	if(!m_MacroPracticeActive)
		return;

	CCollision *pCollision = m_MacroPracticeWorld.Collision();
	if(!pCollision)
		return;

	CGameWorld &World = m_MacroPracticeWorld;
	const int Width = pCollision->GetWidth();
	const int Height = pCollision->GetHeight();
	const int aLayers[] = {LAYER_GAME, LAYER_FRONT, LAYER_SWITCH};
	const int aSideOffsetX[] = {0, 1, 1, 1, 0, -1, -1, -1};
	const int aSideOffsetY[] = {1, 1, 0, -1, -1, -1, 0, 1};

	for(int LayerIndex = 0; LayerIndex < (int)std::size(aLayers); ++LayerIndex)
	{
		const int Layer = aLayers[LayerIndex];
		if((Layer == LAYER_FRONT && !pCollision->FrontLayer()) ||
			(Layer == LAYER_SWITCH && !pCollision->SwitchLayer()))
			continue;

		for(int Y = 0; Y < Height; ++Y)
		{
			for(int X = 0; X < Width; ++X)
			{
				if(pCollision->Entity(X, Y, Layer) != ENTITY_DOOR)
					continue;

				const vec2 DoorPos(X * 32.0f + 16.0f, Y * 32.0f + 16.0f);
				const int MapIndex = pCollision->GetPureMapIndex(DoorPos);
				const int SwitchNumber = Layer == LAYER_SWITCH ? pCollision->GetSwitchNumber(MapIndex) : 0;

				for(int Side = 0; Side < 8; ++Side)
				{
					const int SideEntity = pCollision->Entity(
						X + aSideOffsetX[Side], Y + aSideOffsetY[Side], Layer);
					if(SideEntity < ENTITY_LASER_SHORT || SideEntity > ENTITY_LASER_LONG)
						continue;

					const int DoorLength = 32 * 3 + 32 * (SideEntity - ENTITY_LASER_SHORT) * 3;
					const vec2 Direction(aSideOffsetX[Side], aSideOffsetY[Side]);
					vec2 DoorEnd;
					pCollision->IntersectNoLaser(DoorPos, DoorPos + normalize(Direction) * DoorLength, &DoorEnd, nullptr);

					CLaserData Data{};
					Data.m_From = DoorEnd;
					Data.m_To = DoorPos;
					Data.m_Type = LASERTYPE_DOOR;
					Data.m_SwitchNumber = SwitchNumber;

					const int DoorId = 0x20000000 + ((Y * Width + X) * 24) + LayerIndex * 8 + Side;
					CDoor Candidate(&World, DoorId, &Data);
					bool Exists = false;
					for(CDoor *pExisting = static_cast<CDoor *>(World.FindFirst(CGameWorld::ENTTYPE_DOOR));
						pExisting; pExisting = static_cast<CDoor *>(pExisting->TypeNext()))
					{
						if(Candidate.Match(pExisting))
						{
							Exists = true;
							break;
						}
					}
					if(Exists || World.GetEntity(DoorId, CGameWorld::ENTTYPE_DOOR))
						continue;

					World.InsertEntity(new CDoor(&World, DoorId, &Data), true);
				}
			}
		}
	}
}


bool CControls::EnsureMacroPracticeCharacter(int ClientId)
{
	if(!m_MacroPracticeActive || ClientId < 0 || ClientId >= MAX_CLIENTS)
		return false;

	if(CCharacter *pExisting = m_MacroPracticeWorld.GetCharacterById(ClientId))
	{
		pExisting->SetCoreWorld(&m_MacroPracticeWorld);
		return true;
	}

	CCharacter *pSource = nullptr;
	if(m_MacroRecording && !m_MacroPlaying)
	{
		// While recording, reattach only to the real tee's current live state.
		// Never restore a vanished tee at the macro's original start position.
		pSource = GameClient()->m_PredictedWorld.GetCharacterById(ClientId);
		if(!pSource)
			pSource = GameClient()->m_GameWorld.GetCharacterById(ClientId);
	}
	else
	{
		pSource = m_MacroPracticeStartWorld.GetCharacterById(ClientId);
		if(!pSource)
			pSource = GameClient()->m_PredictedWorld.GetCharacterById(ClientId);
		if(!pSource)
			pSource = GameClient()->m_GameWorld.GetCharacterById(ClientId);
	}
	if(!pSource)
		return false;

	m_MacroPracticeWorld.RemoveMarkedEntities();

	CNetObj_Character Snapshot{};
	pSource->Core()->Write(&Snapshot);
	Snapshot.m_Tick = m_MacroPracticeWorld.GameTick();
	Snapshot.m_Weapon = pSource->GetActiveWeapon();
	Snapshot.m_AttackTick = pSource->GetAttackTick();
	CCharacter *pRestored = new CCharacter(&m_MacroPracticeWorld, ClientId, &Snapshot, nullptr);
	if(!pRestored)
		return false;
	m_MacroPracticeWorld.InsertEntity(pRestored);

	CCharacterCore RestoredCore = pSource->GetCore();
	pRestored->SetCore(RestoredCore);
	pRestored->SetCoreWorld(&m_MacroPracticeWorld);
	pRestored->m_Pos = RestoredCore.m_Pos;
	pRestored->m_PrevPos = RestoredCore.m_Pos;
	pRestored->m_PrevPrevPos = RestoredCore.m_Pos;
	pRestored->SetActiveWeapon(pSource->GetActiveWeapon());
	pRestored->SetAttackTick(pSource->GetAttackTick());
	pRestored->SetReloadTimer(pSource->GetReloadTimer());
	pRestored->m_FreezeTime = pSource->m_FreezeTime;
	pRestored->m_FrozenLastTick = pSource->m_FrozenLastTick;
	pRestored->m_TeleCheckpoint = pSource->m_TeleCheckpoint;
	pRestored->SetTuneZone(pSource->GetPureTuneZone());
	pRestored->SetTuneZoneOverride(pSource->GetTuneZoneOverride());

	const int PracticeTeam = m_MacroPracticeStartWorld.GetCharacterById(ClientId) ?
		m_MacroPracticeStartWorld.Teams()->Team(ClientId) :
		(GameClient()->IsTeamPlay() ? GameClient()->m_aClients[ClientId].m_Team :
			m_MacroPracticeWorld.Teams()->Team(m_MacroPracticeLocalId));
	m_MacroPracticeWorld.Teams()->Team(ClientId, PracticeTeam);
	pRestored->m_GameTeam = PracticeTeam;

	CNetObj_PlayerInput RestoredInput = pSource->GetInput();
	RestoredInput.m_PlayerFlags = PLAYERFLAG_PLAYING;
	// Preserve every held action and transition counter from the tee's own
	// input stream. Reset only the input history so restoration cannot invent
	// a fresh press or silently drop the dummy's movement/fire state.
	RestoredInput.m_Hook = RestoredInput.m_Hook ||
		(RestoredCore.m_HookState != HOOK_IDLE && RestoredCore.m_HookState != HOOK_RETRACTED);
	if(RestoredInput.m_TargetX == 0 && RestoredInput.m_TargetY == 0)
		RestoredInput.m_TargetX = 1;
	pRestored->ResetInputState(&RestoredInput);
	pRestored->m_IsLocal = ClientId == m_MacroPracticeLocalId;
	pRestored->m_IsMacroPracticeParked = false;
	m_aMacroPracticeSnapshotInitialized[ClientId] = true;
	return true;
}

bool CControls::SwitchMacroPracticeCharacter(int ClientId)
{
	if(!m_MacroPracticeActive || ClientId < 0 || ClientId >= MAX_CLIENTS)
		return false;

	CCharacter *pNewCharacter = m_MacroPracticeWorld.GetCharacterById(ClientId);
	if(!pNewCharacter && EnsureMacroPracticeCharacter(ClientId))
		pNewCharacter = m_MacroPracticeWorld.GetCharacterById(ClientId);
	if(!pNewCharacter)
		return false;

	if(ClientId == m_MacroPracticeLocalId)
	{
		pNewCharacter->SetCoreWorld(&m_MacroPracticeWorld);
		pNewCharacter->m_IsLocal = true;
		pNewCharacter->m_IsMacroPracticeParked = false;
		m_aMacroPracticeSnapshotInitialized[ClientId] = true;
		m_MacroPracticeWorld.m_LocalClientId = ClientId;
		m_MacroPracticeDummySwapPending = false;
		UpdateMacroPracticeGhost(pNewCharacter);
		return true;
	}

	CCharacter *pOldCharacter = m_MacroPracticeWorld.GetCharacterById(m_MacroPracticeLocalId);
	CNetObj_PlayerInput NewDummyInput = m_MacroPracticeDummyInput;
	const int PreviousConnection = m_MacroPracticeLocalId == GameClient()->m_aLocalIds[1] ? 1 : 0;
	if(pOldCharacter)
	{
		// Commit the currently selected tee's input to its own private character
		// before changing roles. The live server buffers are neutral during FP.
		CNetObj_PlayerInput PreviousInput = m_MacroPracticeInput;
		PreviousInput.m_PlayerFlags = PLAYERFLAG_PLAYING;
		PreviousInput.m_Direction = m_MacroPracticeDirectionLeft == m_MacroPracticeDirectionRight ? 0 :
			(m_MacroPracticeDirectionLeft ? -1 : 1);
		if(m_MacroPracticePendingWantedWeapon > 0)
			PreviousInput.m_WantedWeapon = m_MacroPracticePendingWantedWeapon;
		auto ApplyTransitions = [](int &Counter, int Count) {
			while(Count-- > 0)
			{
				++Counter;
				Counter &= INPUT_STATE_MASK;
			}
		};
		ApplyTransitions(PreviousInput.m_NextWeapon, m_MacroPracticePendingNextWeaponTransitions);
		ApplyTransitions(PreviousInput.m_PrevWeapon, m_MacroPracticePendingPrevWeaponTransitions);
		if(m_aMousePos[PreviousConnection] != vec2(0.0f, 0.0f))
		{
			PreviousInput.m_TargetX = round_to_int(m_aMousePos[PreviousConnection].x);
			PreviousInput.m_TargetY = round_to_int(m_aMousePos[PreviousConnection].y);
		}
		if(PreviousInput.m_TargetX == 0 && PreviousInput.m_TargetY == 0)
			PreviousInput.m_TargetX = 1;
		if(!m_MacroPlaying)
		{
			if(!PreviousInput.m_Jump && m_MacroPracticePendingJump)
			{
				PreviousInput.m_Jump = 1;
				m_aMacroPracticeReleaseJump[PreviousConnection] = true;
			}
			if(!PreviousInput.m_Hook && m_MacroPracticePendingHook)
			{
				PreviousInput.m_Hook = 1;
				m_aMacroPracticeReleaseHook[PreviousConnection] = true;
			}
			if(PreviousInput.m_Direction == 0 &&
				m_MacroPracticePendingDirectionLeft != m_MacroPracticePendingDirectionRight)
			{
				PreviousInput.m_Direction = m_MacroPracticePendingDirectionLeft ? -1 : 1;
				m_aMacroPracticeReleaseDirection[PreviousConnection] = true;
			}
		}
		pOldCharacter->OnPredictedInput(&PreviousInput);
		pOldCharacter->OnDirectInput(&PreviousInput);
		pOldCharacter->SetInput(&PreviousInput);
		NewDummyInput = PreviousInput;
		pOldCharacter->m_IsLocal = false;
		pOldCharacter->m_IsMacroPracticeParked = false;
		m_aMacroPracticeSnapshotInitialized[m_MacroPracticeLocalId] = true;
	}

	// Pending edges belong to the tee that was just committed above. They must
	// not leak into the newly selected tee after the connection swap.
	m_MacroPracticePendingDirectionLeft = false;
	m_MacroPracticePendingDirectionRight = false;
	m_MacroPracticePendingJump = false;
	m_MacroPracticePendingHook = false;
	m_MacroPracticePendingFireTransitions = 0;
	m_MacroPracticePendingNextWeaponTransitions = 0;
	m_MacroPracticePendingPrevWeaponTransitions = 0;
	m_MacroPracticePendingWantedWeapon = 0;

	// Resume the selected tee from its own saved private-world input state.
	// The real server buffers are neutral while macro practice owns the tees.
	pNewCharacter->SetCoreWorld(&m_MacroPracticeWorld);
	const int SelectedConnection = ClientId == GameClient()->m_aLocalIds[1] ? 1 : 0;
	CNetObj_PlayerInput SelectedInput = pNewCharacter->GetInput();
	SelectedInput.m_PlayerFlags = PLAYERFLAG_PLAYING;
	if(m_aMousePos[SelectedConnection] != vec2(0.0f, 0.0f))
	{
		SelectedInput.m_TargetX = round_to_int(m_aMousePos[SelectedConnection].x);
		SelectedInput.m_TargetY = round_to_int(m_aMousePos[SelectedConnection].y);
	}
	const int SelectedHookState = pNewCharacter->Core()->m_HookState;
	SelectedInput.m_Hook = (SelectedHookState != HOOK_IDLE && SelectedHookState != HOOK_RETRACTED) ||
			       SelectedInput.m_Hook;
	if(SelectedInput.m_TargetX == 0 && SelectedInput.m_TargetY == 0)
		SelectedInput.m_TargetX = 1;
	pNewCharacter->m_IsLocal = true;
	pNewCharacter->m_IsMacroPracticeParked = false;
	m_aMacroPracticeSnapshotInitialized[ClientId] = true;
	m_aInputData[SelectedConnection] = SelectedInput;
	pNewCharacter->OnPredictedInput(&SelectedInput);
	pNewCharacter->OnDirectInput(&SelectedInput);
	pNewCharacter->SetInput(&SelectedInput);

	if(ClientId == GameClient()->m_aLocalIds[0])
		g_Config.m_ClDummy = 0;
	else if(ClientId == GameClient()->m_aLocalIds[1])
		g_Config.m_ClDummy = 1;
	const int InactiveConnection = 1 - SelectedConnection;
	m_aMousePos[SelectedConnection] = vec2((float)SelectedInput.m_TargetX, (float)SelectedInput.m_TargetY);
	m_aMousePos[InactiveConnection] = vec2((float)NewDummyInput.m_TargetX, (float)NewDummyInput.m_TargetY);
	m_aMousePosOnAction[SelectedConnection] = vec2(0.0f, 0.0f);
	m_aMousePosOnAction[InactiveConnection] = vec2(0.0f, 0.0f);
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
	const SMacroFrame &PrimaryPostState = Index + 1 < (int)m_vMacroFrames.size() ? m_vMacroFrames[Index + 1] : Frame;
	CNetObj_PlayerInput RestoredPrimaryInput = Frame.m_Input;
	NeutralizeMacroSeekWeaponEdges(RestoredPrimaryInput);
	CNetObj_PlayerInput RestoredSecondaryInput{};
	RestoredSecondaryInput.m_PlayerFlags = PLAYERFLAG_PLAYING;
	RestoredSecondaryInput.m_TargetX = 1;
	if(!Frame.m_HasCoordinates)
		return false;

	// Saved files identify the main/dummy connection, not a temporary server id.
	int PrimaryConnection = MacroConnectionFromStoredClientId(Frame.m_ClientId);
	if(PrimaryConnection < 0)
		PrimaryConnection = g_Config.m_ClDummy;
	PrimaryConnection = std::clamp(PrimaryConnection, 0, NUM_DUMMIES - 1);
	int PrimaryClientId = GameClient()->m_aLocalIds[PrimaryConnection];
	if(PrimaryClientId < 0 || PrimaryClientId >= MAX_CLIENTS)
		PrimaryClientId = m_MacroPracticeLocalId;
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
	m_aMacroPracticeSnapshotInitialized[PrimaryClientId] = true;
	CCharacterCore Core = pPrimary->GetCore();
	Core.Read(&Frame.m_Core);
	if(Frame.m_HasPrecisePhysicsState)
	{
		Core.m_Pos = Frame.m_Position;
		Core.m_Vel = Frame.m_Velocity;
	}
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
	if(Core.m_aWeapons[WEAPON_NINJA].m_Got)
	{
		const int NinjaDurationTicks = g_pData->m_Weapons.m_Ninja.m_Duration * SERVER_TICK_SPEED / 1000;
		int RemainingLifetimeTicks = 0;
		int RemainingMoveTicks = 0;
		if(UnpackMacroNinjaTickState(Frame.m_Character.m_AmmoCount, RemainingLifetimeTicks, RemainingMoveTicks))
		{
			Core.m_Ninja.m_ActivationTick = Frame.m_Tick - (NinjaDurationTicks - RemainingLifetimeTicks);
			Core.m_Ninja.m_CurrentMoveTime = RemainingMoveTicks;
		}
		else if(Frame.m_Character.m_AmmoCount > 0)
			Core.m_Ninja.m_ActivationTick = Frame.m_Character.m_AmmoCount - NinjaDurationTicks;
		else if(PrimaryPostState.m_HasDDNetState)
			Core.m_Ninja.m_ActivationTick = PrimaryPostState.m_PreDDNetCharacter.m_NinjaActivationTick;
	}
	pPrimary->SetNinjaDurationOverrideTicks(0);
	pPrimary->SetCore(Core);
	pPrimary->m_Pos = Core.m_Pos;
	pPrimary->m_PrevPos = Core.m_Pos;
	pPrimary->m_PrevPrevPos = Core.m_Pos;
	const int PrimaryTuneZone = m_MacroPracticeWorld.m_WorldConfig.m_UseTuneZones ?
		pPrimary->Collision()->IsTune(pPrimary->Collision()->GetMapIndex(Core.m_Pos)) : 0;
	pPrimary->SetTuneZone(PrimaryTuneZone);
	if(PrimaryPostState.m_HasDDNetState)
		pPrimary->SetTuneZoneOverride(PrimaryPostState.m_PreDDNetCharacter.m_TuneZoneOverride);
	pPrimary->SetActiveWeapon(Frame.m_HasWeaponInventoryState ? ResolveMacroActiveWeapon(Core, Frame.m_Weapon) : Frame.m_Weapon);
	pPrimary->SetAttackTick(Frame.m_AttackTick);
	if(Frame.m_HasReloadTimerState)
		pPrimary->SetReloadTimer(Frame.m_ReloadTimer);
	pPrimary->m_FreezeTime = Frame.m_FreezeTime;
	pPrimary->m_FrozenLastTick = Frame.m_FrozenLastTick != 0;
	pPrimary->SetInput(&RestoredPrimaryInput);
	pPrimary->ResetInputState(&RestoredPrimaryInput);

	// Do not trust the presence bit alone: an empty post-tick core would
	// recreate the dummy at map origin. Prefer a valid pre-tick snapshot.
	const bool HasSecondaryPostSnapshot = Frame.m_SecondaryHasState &&
		(Frame.m_SecondaryCore.m_X != 0 || Frame.m_SecondaryCore.m_Y != 0 ||
		 (Frame.m_HasPrecisePhysicsState &&
		  (Frame.m_SecondaryPosition.x != 0.0f || Frame.m_SecondaryPosition.y != 0.0f)));
	if(Frame.m_SecondaryHasState && !HasSecondaryPostSnapshot && !Frame.m_PreSecondaryHasState)
	{
		const int MissingSecondaryId = GameClient()->m_aLocalIds[1 - PrimaryConnection];
		if(!EnsureMacroPracticeCharacter(MissingSecondaryId))
		{
			GameClient()->Echo("Второй тии не найден ни в кадре, ни в исходном состоянии; перемотка отменена.");
			return false;
		}
		GameClient()->Echo("Позиция второго тии в этом кадре отсутствует; восстановлена исходная копия.");
	}
	// Restore the second local tee from the same historical frame. It must not
	// remain at its present-day position when the macro is rewound or sought.
	if(HasSecondaryPostSnapshot)
	{
		int SecondaryConnection = MacroConnectionFromStoredClientId(Frame.m_SecondaryClientId);
		if(SecondaryConnection < 0 || SecondaryConnection == PrimaryConnection)
			SecondaryConnection = 1 - PrimaryConnection;
		const int SecondaryClientId = GameClient()->m_aLocalIds[SecondaryConnection];
		if(SecondaryClientId >= 0 && SecondaryClientId < MAX_CLIENTS && SecondaryClientId != PrimaryClientId)
		{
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
			const bool HasSecondaryPrecisePosition = Frame.m_HasPrecisePhysicsState &&
				(Frame.m_SecondaryPosition.x != 0.0f || Frame.m_SecondaryPosition.y != 0.0f);
			if(HasSecondaryPrecisePosition)
			{
				SecondaryCore.m_Pos = Frame.m_SecondaryPosition;
				SecondaryCore.m_Vel = Frame.m_SecondaryVelocity;
			}
			for(int Weapon = 0; Weapon < NUM_WEAPONS; ++Weapon)
			{
				SecondaryCore.m_aWeapons[Weapon].m_Got = Frame.m_aSecondaryWeaponGot[Weapon] != 0;
				SecondaryCore.m_aWeapons[Weapon].m_Ammo = Frame.m_aSecondaryWeaponAmmo[Weapon];
			}
			if(SecondaryCore.m_aWeapons[WEAPON_NINJA].m_Got)
			{
				const int NinjaDurationTicks = g_pData->m_Weapons.m_Ninja.m_Duration * SERVER_TICK_SPEED / 1000;
				int RemainingLifetimeTicks = 0;
				int RemainingMoveTicks = 0;
				if(UnpackMacroNinjaTickState(Frame.m_ReservedV14, RemainingLifetimeTicks, RemainingMoveTicks))
				{
					SecondaryCore.m_Ninja.m_ActivationTick = Frame.m_Tick - (NinjaDurationTicks - RemainingLifetimeTicks);
					SecondaryCore.m_Ninja.m_CurrentMoveTime = RemainingMoveTicks;
				}
				else if(Frame.m_ReservedV14 > 0)
					SecondaryCore.m_Ninja.m_ActivationTick = Frame.m_ReservedV14 - 1;
				else if(PrimaryPostState.m_PreSecondaryHasDDNetState)
					SecondaryCore.m_Ninja.m_ActivationTick = PrimaryPostState.m_PreSecondaryDDNetCharacter.m_NinjaActivationTick;
			}
			pSecondary->SetNinjaDurationOverrideTicks(0);
			pSecondary->SetCore(SecondaryCore);
			pSecondary->m_Pos = SecondaryCore.m_Pos;
			pSecondary->m_PrevPos = SecondaryCore.m_Pos;
			pSecondary->m_PrevPrevPos = SecondaryCore.m_Pos;
			const int SecondaryTuneZone = m_MacroPracticeWorld.m_WorldConfig.m_UseTuneZones ?
				pSecondary->Collision()->IsTune(pSecondary->Collision()->GetMapIndex(SecondaryCore.m_Pos)) : 0;
			pSecondary->SetTuneZone(SecondaryTuneZone);
			if(PrimaryPostState.m_PreSecondaryHasDDNetState)
				pSecondary->SetTuneZoneOverride(PrimaryPostState.m_PreSecondaryDDNetCharacter.m_TuneZoneOverride);
			pSecondary->SetActiveWeapon(Frame.m_HasWeaponInventoryState ? ResolveMacroActiveWeapon(SecondaryCore, Frame.m_SecondaryWeapon) : Frame.m_SecondaryWeapon);
			pSecondary->SetAttackTick(Frame.m_SecondaryAttackTick);
			if(Frame.m_HasReloadTimerState)
				pSecondary->SetReloadTimer(Frame.m_SecondaryReloadTimer);
			pSecondary->m_FreezeTime = Frame.m_SecondaryFreezeTime;
			pSecondary->m_FrozenLastTick = Frame.m_SecondaryFrozenLastTick != 0;
			pSecondary->m_IsLocal = false;
			RestoredSecondaryInput = Frame.m_SecondaryInput;
			NeutralizeMacroSeekWeaponEdges(RestoredSecondaryInput);
			pSecondary->SetInput(&RestoredSecondaryInput);
			pSecondary->ResetInputState(&RestoredSecondaryInput);
			pSecondary->m_IsMacroPracticeParked = false;
			m_aMacroPracticeSnapshotInitialized[SecondaryClientId] = true;
		}
	}

	if(!HasSecondaryPostSnapshot && Frame.m_PreSecondaryHasState &&
		((Frame.m_HasPreSecondaryCore &&
			(Frame.m_PreSecondaryCore.m_X != 0 || Frame.m_PreSecondaryCore.m_Y != 0)) ||
		 (Frame.m_HasPrecisePhysicsState &&
			(Frame.m_PreSecondaryPosition.x != 0.0f || Frame.m_PreSecondaryPosition.y != 0.0f))))
	{
		// A missing post-tick tee may only be recreated from a real pre-tick
		// snapshot. A default-initialized CNetObj_Character puts it at map (0, 0).
		const bool HasNonzeroPreCorePosition = Frame.m_HasPreSecondaryCore &&
			(Frame.m_PreSecondaryCore.m_X != 0 || Frame.m_PreSecondaryCore.m_Y != 0);
		const bool HasNonzeroPrecisePosition = Frame.m_HasPrecisePhysicsState &&
			(Frame.m_PreSecondaryPosition.x != 0.0f || Frame.m_PreSecondaryPosition.y != 0.0f);
		if(!HasNonzeroPreCorePosition && !HasNonzeroPrecisePosition)
		{
			GameClient()->Echo("В кадре нет корректной позиции второго тии; восстановлена исходная копия.");
			if(!EnsureMacroPracticeCharacter(GameClient()->m_aLocalIds[1 - PrimaryConnection]))
				return false;
		}
		// The second tee can be removed by the recorded tick. Recreate it from
		// the last valid pre-tick snapshot, never from an empty object at (0, 0).
		const int SecondaryClientId = GameClient()->m_aLocalIds[1 - PrimaryConnection];
		if(SecondaryClientId >= 0 && SecondaryClientId < MAX_CLIENTS && SecondaryClientId != PrimaryClientId)
		{
			CNetObj_Character SavedSecondary{};
			if(Frame.m_HasPreSecondaryCore)
				static_cast<CNetObj_CharacterCore &>(SavedSecondary) = Frame.m_PreSecondaryCore;
			else
			{
				SavedSecondary.m_X = round_to_int(Frame.m_PreSecondaryPosition.x);
				SavedSecondary.m_Y = round_to_int(Frame.m_PreSecondaryPosition.y);
				SavedSecondary.m_VelX = round_to_int(Frame.m_PreSecondaryVelocity.x);
				SavedSecondary.m_VelY = round_to_int(Frame.m_PreSecondaryVelocity.y);
			}
			SavedSecondary.m_Weapon = Frame.m_PreSecondaryWeapon;
			SavedSecondary.m_AttackTick = Frame.m_PreSecondaryAttackTick;
			SavedSecondary.m_Tick = Frame.m_Tick;
			CNetObj_DDNetCharacter SavedExtended{};
			CNetObj_DDNetCharacter *pExtended = nullptr;
			if(Frame.m_PreSecondaryHasDDNetState)
			{
				SavedExtended = Frame.m_PreSecondaryDDNetCharacter;
				pExtended = &SavedExtended;
			}
			if(Frame.m_PreSecondaryWeapon >= WEAPON_HAMMER && Frame.m_PreSecondaryWeapon < NUM_WEAPONS)
				SavedSecondary.m_AmmoCount = Frame.m_aPreSecondaryWeaponAmmo[Frame.m_PreSecondaryWeapon];
			CCharacter *pSecondary = m_MacroPracticeWorld.GetCharacterById(SecondaryClientId);
			if(!pSecondary)
			{
				pSecondary = new CCharacter(&m_MacroPracticeWorld, SecondaryClientId, &SavedSecondary, pExtended);
				if(!pSecondary)
					return false;
				m_MacroPracticeWorld.InsertEntity(pSecondary);
			}
			else
				pSecondary->Read(&SavedSecondary, pExtended, false);
			pSecondary->SetCoreWorld(&m_MacroPracticeWorld);
			CCharacterCore SecondaryCore = pSecondary->GetCore();
			if(Frame.m_HasPreSecondaryCore)
				SecondaryCore.Read(&Frame.m_PreSecondaryCore);
			SecondaryCore.m_Pos = Frame.m_PreSecondaryPosition;
			SecondaryCore.m_Vel = Frame.m_PreSecondaryVelocity;
			if(Frame.m_PreSecondaryHasDDNetState)
				for(int Weapon = 0; Weapon < NUM_WEAPONS; ++Weapon)
					SecondaryCore.m_aWeapons[Weapon].m_Ammo = Frame.m_aPreSecondaryWeaponAmmo[Weapon];
			pSecondary->SetNinjaDurationOverrideTicks(0);
			pSecondary->SetCore(SecondaryCore);
			pSecondary->m_Pos = SecondaryCore.m_Pos;
			pSecondary->m_PrevPos = SecondaryCore.m_Pos;
			pSecondary->m_PrevPrevPos = SecondaryCore.m_Pos;
			pSecondary->SetActiveWeapon(ResolveMacroActiveWeapon(SecondaryCore, Frame.m_PreSecondaryWeapon));
			pSecondary->SetAttackTick(Frame.m_PreSecondaryAttackTick);
			if(Frame.m_HasReloadTimerState)
				pSecondary->SetReloadTimer(Frame.m_PreSecondaryReloadTimer);
			pSecondary->m_FreezeTime = Frame.m_PreSecondaryFreezeTime;
			pSecondary->m_FrozenLastTick = Frame.m_PreSecondaryFrozenLastTick != 0;
			const int SecondaryTuneZone = m_MacroPracticeWorld.m_WorldConfig.m_UseTuneZones ?
				pSecondary->Collision()->IsTune(pSecondary->Collision()->GetMapIndex(SecondaryCore.m_Pos)) : 0;
			pSecondary->SetTuneZone(SecondaryTuneZone);
			if(pExtended)
				pSecondary->SetTuneZoneOverride(pExtended->m_TuneZoneOverride);
			const int PracticeTeam = m_MacroPracticeWorld.Teams()->Team(PrimaryClientId);
			m_MacroPracticeWorld.Teams()->Team(SecondaryClientId, PracticeTeam);
			pSecondary->m_GameTeam = PracticeTeam;
			CNetObj_PlayerInput SecondaryInput{};
			SecondaryInput.m_PlayerFlags = PLAYERFLAG_PLAYING;
			SecondaryInput.m_TargetX = pExtended && pExtended->m_TargetX != 0 ? pExtended->m_TargetX : 1;
			SecondaryInput.m_TargetY = pExtended ? pExtended->m_TargetY : 0;
			SecondaryInput.m_Hook = SecondaryCore.m_HookState != HOOK_IDLE &&
				SecondaryCore.m_HookState != HOOK_RETRACTED;
			NeutralizeMacroSeekWeaponEdges(SecondaryInput);
			pSecondary->SetInput(&SecondaryInput);
			pSecondary->ResetInputState(&SecondaryInput);
			pSecondary->m_IsLocal = false;
			pSecondary->m_IsMacroPracticeParked = false;
			m_aMacroPracticeSnapshotInitialized[SecondaryClientId] = true;
			RestoredSecondaryInput = SecondaryInput;
		}
	}

	m_MacroPracticeWorld.m_GameTick = Frame.m_Tick;
	m_MacroPracticeTick = Frame.m_Tick;
	m_MacroPracticeInput = RestoredPrimaryInput;
	m_MacroPracticeDummyInput = RestoredSecondaryInput;
	m_MacroPracticeDirectionLeft = RestoredPrimaryInput.m_Direction < 0;
	m_MacroPracticeDirectionRight = RestoredPrimaryInput.m_Direction > 0;
	m_MacroPracticeFireCounter = RestoredPrimaryInput.m_Fire & INPUT_STATE_MASK;
	m_MacroPracticeFirePressed = false;
	m_MacroPracticeNextWeaponPressed = false;
	m_MacroPracticePrevWeaponPressed = false;
	m_MacroPracticePendingFireTransitions = 0;
	m_MacroPracticePendingNextWeaponTransitions = 0;
	m_MacroPracticePendingPrevWeaponTransitions = 0;
	m_MacroPracticeNextWeaponPressed = false;
	m_MacroPracticePrevWeaponPressed = false;
	m_MacroPracticePendingWantedWeapon = 0;
	m_MacroPracticePendingJump = false;
	m_MacroPracticePendingHook = false;
	m_MacroPracticePendingDirectionLeft = false;
	m_MacroPracticePendingDirectionRight = false;

	m_MacroPlaybackIndex = (std::size_t)Index + 1;
	m_MacroDisplayedTick = Index + 1;
	m_MacroPracticeLastUpdateTime = time_get();
	m_MacroPracticeAccumulator = 0;
	m_MacroPracticePhysicsRemainder = 0;
	m_MacroPracticeWaiting = false;
	const int FinalSecondaryLocalId = GameClient()->m_aLocalIds[PrimaryConnection ^ 1];
	if(FinalSecondaryLocalId >= 0 && FinalSecondaryLocalId != PrimaryClientId &&
		!m_MacroPracticeWorld.GetCharacterById(FinalSecondaryLocalId))
		EnsureMacroPracticeCharacter(FinalSecondaryLocalId);
	RebuildMacroPracticeHookLinks();
	UpdateMacroPracticeGhost(pPrimary);
	return true;
}

void CControls::SimulateMacroPracticeTick(const CNetObj_PlayerInput &LiveInput, const CNetObj_PlayerInput &DummyInput, bool ScaleMacroNinja)
{
	if(!m_MacroPracticeActive)
		return;

	CCharacter *pCharacter = m_MacroPracticeWorld.GetCharacterById(m_MacroPracticeLocalId);
	if(!pCharacter && EnsureMacroPracticeCharacter(m_MacroPracticeLocalId))
		pCharacter = m_MacroPracticeWorld.GetCharacterById(m_MacroPracticeLocalId);
	if(!pCharacter)
	{
		if(m_MacroPlaying || m_MacroRecording)
		{
			if(!m_MacroPracticeWaiting)
				GameClient()->Echo(m_MacroPlaying ?
					"Восстанавливаю тренировочного тии; воспроизведение макроса сохранено." :
					"Восстанавливаю тренировочного тии; запись макроса сохранена.");
			m_MacroPracticeWaiting = true;
			m_MacroPracticeAccumulator = 0;
			return;
		}
		GameClient()->Echo("Тренировочный тии потерян. Тренировка остановлена.");
		StopMacroPractice();
		return;
	}
	m_MacroPracticeWaiting = false;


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
		if(PlaybackConnection >= 0 && PlaybackConnection < NUM_DUMMIES &&
			PlaybackConnection != m_MacroPlaybackDummy)
		{
			m_MacroPlaybackDummy = PlaybackConnection;
			m_aMacroPlaybackConnectionUsed[PlaybackConnection] = true;
			m_aMacroPlaybackConnectionUsed[1 - PlaybackConnection] = true;
			if(g_Config.m_ClDummy != PlaybackConnection)
			{
				m_MacroPlaybackApplyingRecordedSwap = true;
				g_Config.m_ClDummy = PlaybackConnection;
			}
		}
		const int MappedSecondaryConnection = SecondaryFrameConnection >= 0 ?
							      (SecondaryFrameConnection ^ (m_MacroPlaybackManualDummyOverride ? m_MacroPlaybackDummySwapOffset : 0)) :
							      -1;
		ReplayInputSwap = MappedSecondaryConnection >= 0 && PlaybackConnection == MappedSecondaryConnection;
		const int FrameClientId = PlaybackConnection >= 0 ? GameClient()->m_aLocalIds[PlaybackConnection] : m_MacroPracticeLocalId;
		if(FrameClientId >= 0 && FrameClientId != m_MacroPracticeLocalId &&
			!SwitchMacroPracticeCharacter(FrameClientId))
		{
			GameClient()->Echo("Ожидаю восстановления второго тии; макрос не остановлен.");
			m_MacroPracticeWaiting = true;
			m_MacroPracticeAccumulator = 0;
			return;
		}
		pCharacter = m_MacroPracticeWorld.GetCharacterById(m_MacroPracticeLocalId);
		if(!pCharacter)
		{
			GameClient()->Echo("Ожидаю восстановления тренировочного тии; макрос не остановлен.");
			m_MacroPracticeWaiting = true;
			m_MacroPracticeAccumulator = 0;
			return;
		}

		// Each frame is input only. The next local DDNet physics tick
		// calculates position, velocity and collisions without coordinate teleports.
		m_MacroPracticeWaiting = false;
		TickInput = ReplayInputSwap ? Frame.m_SecondaryInput : Frame.m_Input;
		TickInput.m_PlayerFlags = PLAYERFLAG_PLAYING;

		// Re-anchor both local tees to their exact recorded pre-tick physics state.
		// Hook, weapon inventory, freeze and DDRace flags are part of the physics state.
		auto RestorePreTickState = [&](CCharacter *pTarget, const CNetObj_CharacterCore &CoreSnapshot,
						   const CNetObj_DDNetCharacter *pDDNetSnapshot, const int *pWeaponAmmo,
						   int ActiveWeapon, int AttackTick, int ReloadTimer, int HasReloadTimerState, int FreezeTime, int FrozenLastTick,
						   vec2 Position, vec2 Velocity) {
			if(!pTarget)
				return;
			CCharacterCore StartCore = pTarget->GetCore();
			StartCore.Read(&CoreSnapshot);
			if(pWeaponAmmo)
				for(int Weapon = 0; Weapon < NUM_WEAPONS; ++Weapon)
					StartCore.m_aWeapons[Weapon].m_Ammo = pWeaponAmmo[Weapon];
			if(pDDNetSnapshot)
			{
				const int Flags = pDDNetSnapshot->m_Flags;
				StartCore.m_Solo = (Flags & CHARACTERFLAG_SOLO) != 0;
				StartCore.m_Jetpack = (Flags & CHARACTERFLAG_JETPACK) != 0;
				StartCore.m_CollisionDisabled = (Flags & CHARACTERFLAG_COLLISION_DISABLED) != 0;
				StartCore.m_EndlessHook = (Flags & CHARACTERFLAG_ENDLESS_HOOK) != 0;
				StartCore.m_EndlessJump = (Flags & CHARACTERFLAG_ENDLESS_JUMP) != 0;
				StartCore.m_Super = (Flags & CHARACTERFLAG_SUPER) != 0;
				StartCore.m_Invincible = (Flags & CHARACTERFLAG_INVINCIBLE) != 0;
				StartCore.m_HammerHitDisabled = (Flags & CHARACTERFLAG_HAMMER_HIT_DISABLED) != 0;
				StartCore.m_ShotgunHitDisabled = (Flags & CHARACTERFLAG_SHOTGUN_HIT_DISABLED) != 0;
				StartCore.m_GrenadeHitDisabled = (Flags & CHARACTERFLAG_GRENADE_HIT_DISABLED) != 0;
				StartCore.m_LaserHitDisabled = (Flags & CHARACTERFLAG_LASER_HIT_DISABLED) != 0;
				StartCore.m_HookHitDisabled = (Flags & CHARACTERFLAG_HOOK_HIT_DISABLED) != 0;
				StartCore.m_HasTelegunGun = (Flags & CHARACTERFLAG_TELEGUN_GUN) != 0;
				StartCore.m_HasTelegunGrenade = (Flags & CHARACTERFLAG_TELEGUN_GRENADE) != 0;
				StartCore.m_HasTelegunLaser = (Flags & CHARACTERFLAG_TELEGUN_LASER) != 0;
				StartCore.m_LiveFrozen = (Flags & CHARACTERFLAG_MOVEMENTS_DISABLED) != 0;
				StartCore.m_IsInFreeze = (Flags & CHARACTERFLAG_IN_FREEZE) != 0;
				StartCore.m_DeepFrozen = pDDNetSnapshot->m_FreezeEnd < 0;
				StartCore.m_FreezeEnd = pDDNetSnapshot->m_FreezeEnd;
				StartCore.m_FreezeStart = pDDNetSnapshot->m_FreezeStart;
				StartCore.m_Jumps = pDDNetSnapshot->m_Jumps;
				StartCore.m_JumpedTotal = pDDNetSnapshot->m_JumpedTotal;
				StartCore.m_Ninja.m_ActivationTick = pDDNetSnapshot->m_NinjaActivationTick;
				static const int s_aWeaponFlags[NUM_WEAPONS] = {
					CHARACTERFLAG_WEAPON_HAMMER, CHARACTERFLAG_WEAPON_GUN,
					CHARACTERFLAG_WEAPON_SHOTGUN, CHARACTERFLAG_WEAPON_GRENADE,
					CHARACTERFLAG_WEAPON_LASER, CHARACTERFLAG_WEAPON_NINJA};
				for(int Weapon = 0; Weapon < NUM_WEAPONS; ++Weapon)
					StartCore.m_aWeapons[Weapon].m_Got = (Flags & s_aWeaponFlags[Weapon]) != 0;
				pTarget->m_TeleCheckpoint = pDDNetSnapshot->m_TeleCheckpoint;
			}
			StartCore.m_Pos = Position;
			StartCore.m_Vel = Velocity;
			pTarget->SetCore(StartCore);
			pTarget->m_Pos = Position;
			pTarget->m_PrevPos = Position;
			pTarget->m_PrevPrevPos = Position;

			// Restore the map's actual tune zone from the saved position. The
			// DDNet snapshot field is an override, not the map tune-zone index.
			const int MapTuneZone = pTarget->GameWorld()->m_WorldConfig.m_UseTuneZones ?
				pTarget->Collision()->IsTune(pTarget->Collision()->GetMapIndex(Position)) : 0;
			pTarget->SetTuneZone(MapTuneZone);
			if(pDDNetSnapshot)
				pTarget->SetTuneZoneOverride(pDDNetSnapshot->m_TuneZoneOverride);

			pTarget->SetActiveWeapon(ResolveMacroActiveWeapon(StartCore, ActiveWeapon));
			pTarget->SetAttackTick(AttackTick);
			if(HasReloadTimerState)
				pTarget->SetReloadTimer(ReloadTimer);
			pTarget->m_FreezeTime = FreezeTime;
			pTarget->m_FrozenLastTick = FrozenLastTick != 0;
		};

		if(Frame.m_HasPrecisePhysicsState)
		{
			if(!ReplayInputSwap)
			{
				RestorePreTickState(pCharacter, Frame.m_PreCore,
					Frame.m_HasDDNetState ? &Frame.m_PreDDNetCharacter : nullptr,
					Frame.m_aPreWeaponAmmo, Frame.m_PreWeapon, Frame.m_PreAttackTick,
					Frame.m_PreReloadTimer, Frame.m_HasReloadTimerState, Frame.m_PreFreezeTime, Frame.m_PreFrozenLastTick,
					Frame.m_PrePosition, Frame.m_PreVelocity);
			}
			else if(Frame.m_HasPreSecondaryCore)
			{
				RestorePreTickState(pCharacter, Frame.m_PreSecondaryCore,
					Frame.m_PreSecondaryHasDDNetState ? &Frame.m_PreSecondaryDDNetCharacter : nullptr,
					Frame.m_aPreSecondaryWeaponAmmo, Frame.m_PreSecondaryWeapon, Frame.m_PreSecondaryAttackTick,
					Frame.m_PreSecondaryReloadTimer, Frame.m_HasReloadTimerState, Frame.m_PreSecondaryFreezeTime, Frame.m_PreSecondaryFrozenLastTick,
					Frame.m_PreSecondaryPosition, Frame.m_PreSecondaryVelocity);
			}
			else if(Frame.m_PreSecondaryHasState)
			{
				CCharacterCore StartCore = pCharacter->GetCore();
				StartCore.m_Pos = Frame.m_PreSecondaryPosition;
				StartCore.m_Vel = Frame.m_PreSecondaryVelocity;
				pCharacter->SetCore(StartCore);
				pCharacter->m_Pos = Frame.m_PreSecondaryPosition;
				pCharacter->m_PrevPos = Frame.m_PreSecondaryPosition;
				pCharacter->m_PrevPrevPos = Frame.m_PreSecondaryPosition;
			}
		}

		if(Frame.m_HasPrecisePhysicsState && Frame.m_PreSecondaryHasState)
		{
			const int OtherClientId = GameClient()->m_aLocalIds[0] == m_MacroPracticeLocalId ?
							  GameClient()->m_aLocalIds[1] :
							  GameClient()->m_aLocalIds[0];
			if(m_MacroPlaying && OtherClientId >= 0 &&
				!m_MacroPracticeWorld.GetCharacterById(OtherClientId))
				EnsureMacroPracticeCharacter(OtherClientId);
			if(CCharacter *pOther = m_MacroPracticeWorld.GetCharacterById(OtherClientId))
			{
				if(ReplayInputSwap)
				{
					RestorePreTickState(pOther, Frame.m_PreCore,
						Frame.m_HasDDNetState ? &Frame.m_PreDDNetCharacter : nullptr,
						Frame.m_aPreWeaponAmmo, Frame.m_PreWeapon, Frame.m_PreAttackTick,
						Frame.m_PreReloadTimer, Frame.m_HasReloadTimerState, Frame.m_PreFreezeTime, Frame.m_PreFrozenLastTick,
						Frame.m_PrePosition, Frame.m_PreVelocity);
				}
				else if(Frame.m_HasPreSecondaryCore)
				{
					RestorePreTickState(pOther, Frame.m_PreSecondaryCore,
						Frame.m_PreSecondaryHasDDNetState ? &Frame.m_PreSecondaryDDNetCharacter : nullptr,
						Frame.m_aPreSecondaryWeaponAmmo, Frame.m_PreSecondaryWeapon, Frame.m_PreSecondaryAttackTick,
						Frame.m_PreSecondaryReloadTimer, Frame.m_HasReloadTimerState, Frame.m_PreSecondaryFreezeTime, Frame.m_PreSecondaryFrozenLastTick,
						Frame.m_PreSecondaryPosition, Frame.m_PreSecondaryVelocity);
				}
				else
				{
					CCharacterCore OtherStartCore = pOther->GetCore();
					OtherStartCore.m_Pos = Frame.m_PreSecondaryPosition;
					OtherStartCore.m_Vel = Frame.m_PreSecondaryVelocity;
					pOther->SetCore(OtherStartCore);
					pOther->m_Pos = Frame.m_PreSecondaryPosition;
					pOther->m_PrevPos = Frame.m_PreSecondaryPosition;
					pOther->m_PrevPrevPos = Frame.m_PreSecondaryPosition;
				}
			}
		}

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
		{
			const int OverrideWeapon = m_aMacroPlaybackWeaponOverride[MacroDummy] - 1;
			if(OverrideWeapon >= WEAPON_HAMMER && OverrideWeapon < NUM_WEAPONS &&
				pCharacter->Core()->m_aWeapons[OverrideWeapon].m_Got)
				TickInput.m_WantedWeapon = m_aMacroPlaybackWeaponOverride[MacroDummy];
		}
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
			const int Weapon = m_MacroPracticePendingWantedWeapon - 1;
			if(Weapon >= 0 && Weapon < NUM_WEAPONS &&
				pCharacter->Core()->m_aWeapons[Weapon].m_Got &&
				(GameClient()->m_GameInfo.m_UnlimitedAmmo ||
					pCharacter->Core()->m_aWeapons[Weapon].m_Ammo != 0))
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

		auto ConsumeWeaponTransitions = [](int &Counter, int &PendingTransitions) {
			if(PendingTransitions > 0)
			{
				Counter = (Counter + 1) & INPUT_STATE_MASK;
				--PendingTransitions;
			}
			return Counter;
		};
		TickInput.m_NextWeapon = ConsumeWeaponTransitions(
			m_MacroPracticeInput.m_NextWeapon, m_MacroPracticePendingNextWeaponTransitions);
		TickInput.m_PrevWeapon = ConsumeWeaponTransitions(
			m_MacroPracticeInput.m_PrevWeapon, m_MacroPracticePendingPrevWeaponTransitions);
	}

	const int RecordedConnection = m_MacroPracticeLocalId == GameClient()->m_aLocalIds[1] ? 1 : 0;
	SMacroFrame NewFrame;
	NewFrame.m_HasReloadTimerState = m_MacroRecording ? 1 : 0;

	if(m_MacroRecording)
	{
		NewFrame.m_Input = TickInput;
		NewFrame.m_ShowHookColl = m_aShowHookColl[RecordedConnection] != 0;
		pCharacter->Core()->Write(&NewFrame.m_PreCore);
		NewFrame.m_HasPrecisePhysicsState = 1;
		NewFrame.m_PrePosition = pCharacter->Core()->m_Pos;
		NewFrame.m_PreVelocity = pCharacter->Core()->m_Vel;
		const int OtherRecordedLocalId = GameClient()->m_aLocalIds[0] == m_MacroPracticeLocalId ?
							 GameClient()->m_aLocalIds[1] :
							 GameClient()->m_aLocalIds[0];
		if(CCharacter *pPreSecondary = m_MacroPracticeWorld.GetCharacterById(OtherRecordedLocalId))
		{
			NewFrame.m_PreSecondaryHasState = 1;
			NewFrame.m_HasPreSecondaryCore = 1;
			NewFrame.m_PreSecondaryPosition = pPreSecondary->Core()->m_Pos;
			NewFrame.m_PreSecondaryVelocity = pPreSecondary->Core()->m_Vel;
			pPreSecondary->Core()->Write(&NewFrame.m_PreSecondaryCore);
			NewFrame.m_PreSecondaryWeapon = pPreSecondary->GetActiveWeapon();
			NewFrame.m_PreSecondaryAttackTick = pPreSecondary->GetAttackTick();
			NewFrame.m_PreSecondaryReloadTimer = pPreSecondary->GetReloadTimer();
			NewFrame.m_PreSecondaryFreezeTime = pPreSecondary->m_FreezeTime;
			NewFrame.m_PreSecondaryFrozenLastTick = pPreSecondary->m_FrozenLastTick ? 1 : 0;
			for(int Weapon = 0; Weapon < NUM_WEAPONS; ++Weapon)
				NewFrame.m_aPreSecondaryWeaponAmmo[Weapon] = pPreSecondary->Core()->m_aWeapons[Weapon].m_Ammo;

			NewFrame.m_PreSecondaryHasDDNetState = 1;
			const CCharacterCore &PreSecondaryCore = *pPreSecondary->Core();
			CNetObj_DDNetCharacter &SecondaryDDNet = NewFrame.m_PreSecondaryDDNetCharacter;
			SecondaryDDNet = {};
			if(PreSecondaryCore.m_Solo)
				SecondaryDDNet.m_Flags |= CHARACTERFLAG_SOLO;
			if(PreSecondaryCore.m_Jetpack)
				SecondaryDDNet.m_Flags |= CHARACTERFLAG_JETPACK;
			if(PreSecondaryCore.m_CollisionDisabled)
				SecondaryDDNet.m_Flags |= CHARACTERFLAG_COLLISION_DISABLED;
			if(PreSecondaryCore.m_EndlessHook)
				SecondaryDDNet.m_Flags |= CHARACTERFLAG_ENDLESS_HOOK;
			if(PreSecondaryCore.m_EndlessJump)
				SecondaryDDNet.m_Flags |= CHARACTERFLAG_ENDLESS_JUMP;
			if(PreSecondaryCore.m_Super)
				SecondaryDDNet.m_Flags |= CHARACTERFLAG_SUPER;
			if(PreSecondaryCore.m_Invincible)
				SecondaryDDNet.m_Flags |= CHARACTERFLAG_INVINCIBLE;
			if(PreSecondaryCore.m_HammerHitDisabled)
				SecondaryDDNet.m_Flags |= CHARACTERFLAG_HAMMER_HIT_DISABLED;
			if(PreSecondaryCore.m_ShotgunHitDisabled)
				SecondaryDDNet.m_Flags |= CHARACTERFLAG_SHOTGUN_HIT_DISABLED;
			if(PreSecondaryCore.m_GrenadeHitDisabled)
				SecondaryDDNet.m_Flags |= CHARACTERFLAG_GRENADE_HIT_DISABLED;
			if(PreSecondaryCore.m_LaserHitDisabled)
				SecondaryDDNet.m_Flags |= CHARACTERFLAG_LASER_HIT_DISABLED;
			if(PreSecondaryCore.m_HookHitDisabled)
				SecondaryDDNet.m_Flags |= CHARACTERFLAG_HOOK_HIT_DISABLED;
			if(PreSecondaryCore.m_HasTelegunGun)
				SecondaryDDNet.m_Flags |= CHARACTERFLAG_TELEGUN_GUN;
			if(PreSecondaryCore.m_HasTelegunGrenade)
				SecondaryDDNet.m_Flags |= CHARACTERFLAG_TELEGUN_GRENADE;
			if(PreSecondaryCore.m_HasTelegunLaser)
				SecondaryDDNet.m_Flags |= CHARACTERFLAG_TELEGUN_LASER;
			if(PreSecondaryCore.m_LiveFrozen)
				SecondaryDDNet.m_Flags |= CHARACTERFLAG_MOVEMENTS_DISABLED;
			if(PreSecondaryCore.m_IsInFreeze)
				SecondaryDDNet.m_Flags |= CHARACTERFLAG_IN_FREEZE;
			if(PreSecondaryCore.m_aWeapons[WEAPON_HAMMER].m_Got)
				SecondaryDDNet.m_Flags |= CHARACTERFLAG_WEAPON_HAMMER;
			if(PreSecondaryCore.m_aWeapons[WEAPON_GUN].m_Got)
				SecondaryDDNet.m_Flags |= CHARACTERFLAG_WEAPON_GUN;
			if(PreSecondaryCore.m_aWeapons[WEAPON_SHOTGUN].m_Got)
				SecondaryDDNet.m_Flags |= CHARACTERFLAG_WEAPON_SHOTGUN;
			if(PreSecondaryCore.m_aWeapons[WEAPON_GRENADE].m_Got)
				SecondaryDDNet.m_Flags |= CHARACTERFLAG_WEAPON_GRENADE;
			if(PreSecondaryCore.m_aWeapons[WEAPON_LASER].m_Got)
				SecondaryDDNet.m_Flags |= CHARACTERFLAG_WEAPON_LASER;
			if(PreSecondaryCore.m_aWeapons[WEAPON_NINJA].m_Got)
				SecondaryDDNet.m_Flags |= CHARACTERFLAG_WEAPON_NINJA;
			SecondaryDDNet.m_FreezeEnd = PreSecondaryCore.m_DeepFrozen ? -1 : PreSecondaryCore.m_FreezeEnd;
			SecondaryDDNet.m_Jumps = PreSecondaryCore.m_Jumps;
			SecondaryDDNet.m_TeleCheckpoint = pPreSecondary->m_TeleCheckpoint;
			SecondaryDDNet.m_StrongWeakId = pPreSecondary->GetStrongWeakId();
			SecondaryDDNet.m_JumpedTotal = PreSecondaryCore.m_JumpedTotal;
			SecondaryDDNet.m_NinjaActivationTick = PreSecondaryCore.m_Ninja.m_ActivationTick;
			SecondaryDDNet.m_FreezeStart = PreSecondaryCore.m_FreezeStart;
			SecondaryDDNet.m_TargetX = PreSecondaryCore.m_Input.m_TargetX;
			SecondaryDDNet.m_TargetY = PreSecondaryCore.m_Input.m_TargetY;
			SecondaryDDNet.m_TuneZoneOverride = pPreSecondary->GetTuneZoneOverride();
		}
		NewFrame.m_PreWeapon = pCharacter->GetActiveWeapon();
		for(int Weapon = 0; Weapon < NUM_WEAPONS; ++Weapon)
			NewFrame.m_aPreWeaponAmmo[Weapon] = pCharacter->Core()->m_aWeapons[Weapon].m_Ammo;
		NewFrame.m_PreFreezeTime = pCharacter->m_FreezeTime;
		NewFrame.m_PreFrozenLastTick = pCharacter->m_FrozenLastTick ? 1 : 0;
		NewFrame.m_PreAttackTick = pCharacter->GetAttackTick();
		NewFrame.m_PreReloadTimer = pCharacter->GetReloadTimer();
		NewFrame.m_HasDDNetState = 1;
		const CCharacterCore &PreCore = *pCharacter->Core();
		CNetObj_DDNetCharacter &DDNet = NewFrame.m_PreDDNetCharacter;
		DDNet = {};
		if(PreCore.m_Solo)
			DDNet.m_Flags |= CHARACTERFLAG_SOLO;
		if(PreCore.m_Jetpack)
			DDNet.m_Flags |= CHARACTERFLAG_JETPACK;
		if(PreCore.m_CollisionDisabled)
			DDNet.m_Flags |= CHARACTERFLAG_COLLISION_DISABLED;
		if(PreCore.m_EndlessHook)
			DDNet.m_Flags |= CHARACTERFLAG_ENDLESS_HOOK;
		if(PreCore.m_EndlessJump)
			DDNet.m_Flags |= CHARACTERFLAG_ENDLESS_JUMP;
		if(PreCore.m_Super)
			DDNet.m_Flags |= CHARACTERFLAG_SUPER;
		if(PreCore.m_Invincible)
			DDNet.m_Flags |= CHARACTERFLAG_INVINCIBLE;
		if(PreCore.m_HammerHitDisabled)
			DDNet.m_Flags |= CHARACTERFLAG_HAMMER_HIT_DISABLED;
		if(PreCore.m_ShotgunHitDisabled)
			DDNet.m_Flags |= CHARACTERFLAG_SHOTGUN_HIT_DISABLED;
		if(PreCore.m_GrenadeHitDisabled)
			DDNet.m_Flags |= CHARACTERFLAG_GRENADE_HIT_DISABLED;
		if(PreCore.m_LaserHitDisabled)
			DDNet.m_Flags |= CHARACTERFLAG_LASER_HIT_DISABLED;
		if(PreCore.m_HookHitDisabled)
			DDNet.m_Flags |= CHARACTERFLAG_HOOK_HIT_DISABLED;
		if(PreCore.m_HasTelegunGun)
			DDNet.m_Flags |= CHARACTERFLAG_TELEGUN_GUN;
		if(PreCore.m_HasTelegunGrenade)
			DDNet.m_Flags |= CHARACTERFLAG_TELEGUN_GRENADE;
		if(PreCore.m_HasTelegunLaser)
			DDNet.m_Flags |= CHARACTERFLAG_TELEGUN_LASER;
		if(PreCore.m_LiveFrozen)
			DDNet.m_Flags |= CHARACTERFLAG_MOVEMENTS_DISABLED;
		if(PreCore.m_IsInFreeze)
			DDNet.m_Flags |= CHARACTERFLAG_IN_FREEZE;
		if(PreCore.m_aWeapons[WEAPON_HAMMER].m_Got)
			DDNet.m_Flags |= CHARACTERFLAG_WEAPON_HAMMER;
		if(PreCore.m_aWeapons[WEAPON_GUN].m_Got)
			DDNet.m_Flags |= CHARACTERFLAG_WEAPON_GUN;
		if(PreCore.m_aWeapons[WEAPON_SHOTGUN].m_Got)
			DDNet.m_Flags |= CHARACTERFLAG_WEAPON_SHOTGUN;
		if(PreCore.m_aWeapons[WEAPON_GRENADE].m_Got)
			DDNet.m_Flags |= CHARACTERFLAG_WEAPON_GRENADE;
		if(PreCore.m_aWeapons[WEAPON_LASER].m_Got)
			DDNet.m_Flags |= CHARACTERFLAG_WEAPON_LASER;
		if(PreCore.m_aWeapons[WEAPON_NINJA].m_Got)
			DDNet.m_Flags |= CHARACTERFLAG_WEAPON_NINJA;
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

	// Keep a fixed copy of the preview endpoint for each FP shot.
	if((TickInput.m_Fire & 1) && !(pCharacter->GetInput().m_Fire & 1))
		RegisterMacroTrajectoryShot(m_MacroPracticeWorld, pCharacter, TickInput);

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

	// Ninja lifetime follows the original recorded frame, not the activation
	// tick modified by the previous playback step. This avoids compounding the
	// rate conversion and also follows the tee-role swap in duo recordings.
	if(ScaleMacroNinja)
	{
		const int NativeDurationTicks = std::max(1,
			g_pData->m_Weapons.m_Ninja.m_Duration * SERVER_TICK_SPEED / 1000);
		const int SourceRate = std::clamp(m_MacroRecordingRate, 1, (int)SERVER_TICK_SPEED);
		const int PrimaryNinjaSnapshot = pReplayFrame ?
			(ReplayInputSwap ? pReplayFrame->m_ReservedV14 : pReplayFrame->m_Character.m_AmmoCount) : 0;
		const int SecondaryNinjaSnapshot = pReplayFrame ?
			(ReplayInputSwap ? pReplayFrame->m_Character.m_AmmoCount : pReplayFrame->m_ReservedV14) : 0;
		auto ScaleNinjaLifetime = [&](CCharacter *pTarget, int RecordedSnapshot) {
			if(!pTarget)
				return;
			if(!m_MacroPlaying || !ReplayRecordedFrame ||
				!pTarget->Core()->m_aWeapons[WEAPON_NINJA].m_Got || SourceRate == SERVER_TICK_SPEED)
			{
				pTarget->SetNinjaDurationOverrideTicks(0);
				return;
			}
			// Initialize once per Ninja pickup, then let the normal 50 Hz game
			// tick countdown run. Reapplying the recorded snapshot every frame
			// would make the duration depend on macro frame count, not elapsed time.
			if(pTarget->NinjaDurationOverrideTicks() > 0)
				return;
			int RemainingTicks = 0;
			int RemainingMoveTicks = 0;
			const bool HasExactNinjaSnapshot =
				UnpackMacroNinjaTickState(RecordedSnapshot, RemainingTicks, RemainingMoveTicks);
			if(!HasExactNinjaSnapshot)
			{
				// Compatibility with older files that stored activation ticks
				// rather than an exact remaining-lifetime snapshot.
				RemainingTicks = std::clamp(
					pTarget->Core()->m_Ninja.m_ActivationTick + NativeDurationTicks -
						m_MacroPracticeWorld.GameTick(),
					0, NativeDurationTicks);
			}
			const int ScaledDurationTicks =
				(NativeDurationTicks * SERVER_TICK_SPEED + SourceRate - 1) / SourceRate;
			const int ScaledRemainingTicks = std::min(ScaledDurationTicks,
				(int)(((int64_t)RemainingTicks * SERVER_TICK_SPEED + SourceRate - 1) / SourceRate));
			pTarget->SetNinjaDurationOverrideTicks(ScaledDurationTicks);
			pTarget->SetNinjaActivationTick(m_MacroPracticeWorld.GameTick() -
				(ScaledDurationTicks - ScaledRemainingTicks));
			if(HasExactNinjaSnapshot)
				pTarget->SetNinjaCurrentMoveTime(
					(int)(((int64_t)RemainingMoveTicks * SERVER_TICK_SPEED + SourceRate - 1) / SourceRate));
		};
		ScaleNinjaLifetime(pCharacter, PrimaryNinjaSnapshot);
		ScaleNinjaLifetime(pPracticeOther, SecondaryNinjaSnapshot);
	}
	if(pPracticeOther && pPracticeOther != pCharacter)
	{
		if(ReplayRecordedFrame && pReplayFrame && pReplayFrame->m_SecondaryHasState &&
			!m_MacroPracticeFlyHeld && !m_MacroPracticeFlyReleasePending)
		{
			CNetObj_PlayerInput OtherInput = ReplayInputSwap ? pReplayFrame->m_Input : pReplayFrame->m_SecondaryInput;
			OtherInput.m_PlayerFlags = PLAYERFLAG_PLAYING;
			if(OtherInput.m_TargetX == 0 && OtherInput.m_TargetY == 0)
				OtherInput.m_TargetX = 1;
			// Recorded dual-tee frames include the second tee's physics even with
			// neutral input: gravity, momentum, hooks and map interactions continue.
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

	// Every recorded frame is one DDNet server physics tick. Keep the private
	// simulation at exactly 50 Hz; render-frame timing never changes its clock.
	const int SimulationRate = SERVER_TICK_SPEED;
	m_MacroPracticePhysicsInputRate = SimulationRate;
	m_MacroPracticePhysicsRemainder = 0;
	++m_MacroPracticeWorld.m_GameTick;
	m_MacroPracticeWorld.Tick();
	++m_MacroPracticeTick;

	// The private physics step can remove a local tee. Keep the second tee
	// available so the next frame can restore its exact recorded pre-tick state.
	if(m_MacroPlaying && OtherLocalId >= 0 &&
		!m_MacroPracticeWorld.GetCharacterById(OtherLocalId))
		EnsureMacroPracticeCharacter(OtherLocalId);
	if(m_MacroPracticeFlyReleasePending)
		m_MacroPracticeFlyReleasePending = false;

	pCharacter = m_MacroPracticeWorld.GetCharacterById(m_MacroPracticeLocalId);
	if(!pCharacter && m_MacroPlaying && EnsureMacroPracticeCharacter(m_MacroPracticeLocalId))
		pCharacter = m_MacroPracticeWorld.GetCharacterById(m_MacroPracticeLocalId);
	if(!pCharacter)
	{
		if(m_MacroPlaying || m_MacroRecording)
		{
			if(!m_MacroPracticeWaiting)
				GameClient()->Echo(m_MacroPlaying ?
					"Восстанавливаю активного тии; воспроизведение макроса сохранено." :
					"Восстанавливаю активного тии; запись макроса сохранена.");
			m_MacroPracticeAccumulator = 0;
			m_MacroPracticeWaiting = true;
			return;
		}
		GameClient()->Echo("Тренировочный тии исчез");
		StopMacroPractice();
		return;
	}

	// The cloned CGameWorld owns the post-tick result; do not teleport to saved endpoints.

	if(m_MacroRecording)
	{
		NewFrame.m_Position = pCharacter->Core()->m_Pos;
		NewFrame.m_Velocity = pCharacter->Core()->m_Vel;
		pCharacter->Core()->Write(&NewFrame.m_Core);
		NewFrame.m_Weapon = pCharacter->GetActiveWeapon();
		NewFrame.m_AttackTick = pCharacter->GetAttackTick();
		NewFrame.m_ReloadTimer = pCharacter->GetReloadTimer();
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
		if(pCharacter->Core()->m_aWeapons[WEAPON_NINJA].m_Got)
		{
			const int NinjaDurationTicks = g_pData->m_Weapons.m_Ninja.m_Duration * SERVER_TICK_SPEED / 1000;
			const int RemainingLifetimeTicks = std::clamp(
				pCharacter->Core()->m_Ninja.m_ActivationTick + NinjaDurationTicks - m_MacroPracticeWorld.GameTick(),
				0, NinjaDurationTicks);
			NewFrame.m_Character.m_AmmoCount = PackMacroNinjaTickState(
				RemainingLifetimeTicks, pCharacter->Core()->m_Ninja.m_CurrentMoveTime);
		}
		else
			NewFrame.m_Character.m_AmmoCount = 0;

		if(CCharacter *pSecondary = m_MacroPracticeWorld.GetCharacterById(OtherLocalId))
		{
			NewFrame.m_SecondaryHasState = 1;
			NewFrame.m_SecondaryClientId = -2 - (1 - RecordedConnection);
			// The post-tick tee position/velocity must be stored alongside the
			// precise-physics flag. Rewind applies these exact values; leaving
			// them zero silently teleports the second tee to the map origin.
			NewFrame.m_SecondaryPosition = pSecondary->Core()->m_Pos;
			NewFrame.m_SecondaryVelocity = pSecondary->Core()->m_Vel;
			pSecondary->Core()->Write(&NewFrame.m_SecondaryCore);
			NewFrame.m_SecondaryInput = pSecondary->GetInput();
			NewFrame.m_SecondaryWeapon = pSecondary->GetActiveWeapon();
			NewFrame.m_SecondaryAttackTick = pSecondary->GetAttackTick();
			NewFrame.m_SecondaryReloadTimer = pSecondary->GetReloadTimer();
			if(pSecondary->Core()->m_aWeapons[WEAPON_NINJA].m_Got)
			{
				const int NinjaDurationTicks = g_pData->m_Weapons.m_Ninja.m_Duration * SERVER_TICK_SPEED / 1000;
				const int RemainingLifetimeTicks = std::clamp(
					pSecondary->Core()->m_Ninja.m_ActivationTick + NinjaDurationTicks - m_MacroPracticeWorld.GameTick(),
					0, NinjaDurationTicks);
				NewFrame.m_ReservedV14 = PackMacroNinjaTickState(
					RemainingLifetimeTicks, pSecondary->Core()->m_Ninja.m_CurrentMoveTime);
			}
			else
				NewFrame.m_ReservedV14 = 0;
			NewFrame.m_SecondaryFreezeTime = pSecondary->m_FreezeTime;
			NewFrame.m_SecondaryFrozenLastTick = pSecondary->m_FrozenLastTick ? 1 : 0;
			for(int Weapon = 0; Weapon < NUM_WEAPONS; ++Weapon)
			{
				NewFrame.m_aSecondaryWeaponGot[Weapon] = pSecondary->Core()->m_aWeapons[Weapon].m_Got ? 1 : 0;
				NewFrame.m_aSecondaryWeaponAmmo[Weapon] = pSecondary->Core()->m_aWeapons[Weapon].m_Ammo;
			}
		}
		m_vMacroFrames.push_back(NewFrame);
		// Each completed private-world physics step contributes exactly one
		// logical macro tick, irrespective of render-frame timing.
		++m_MacroRecordingElapsedTicks;
		// The input sample for this frame was captured at the preceding completed
		// simulation boundary. Keep frame and input timestamps on that same tick.
		m_vMacroFrameTicks.push_back(MacroRecordingTick(m_MacroRecordingElapsedTicks - 1));
		const size_t AutosaveInterval = (size_t)SERVER_TICK_SPEED * 5;
		if(m_aRecordingMacroName[0] && m_vMacroFrames.size() % AutosaveInterval == 0)
			SaveMacro(m_aRecordingMacroName);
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
	// Release a carried short press after the complete primary and secondary
	// inputs for this physics tick have been stored in the macro frame.
	// Release one-shot inputs carried across a tee swap only after the
	// corresponding tee has received one complete physics tick.
	if(!m_MacroPlaying)
	{
		for(int Connection = 0; Connection < NUM_DUMMIES; ++Connection)
		{
			const int LocalId = GameClient()->m_aLocalIds[Connection];
			CCharacter *pLocalTee = LocalId >= 0 ? m_MacroPracticeWorld.GetCharacterById(LocalId) : nullptr;
			if(!pLocalTee)
				continue;
			if(!m_aMacroPracticeReleaseJump[Connection] &&
				!m_aMacroPracticeReleaseHook[Connection] &&
				!m_aMacroPracticeReleaseDirection[Connection])
				continue;
			CNetObj_PlayerInput ReleasedInput = pLocalTee->GetInput();
			if(m_aMacroPracticeReleaseJump[Connection])
				ReleasedInput.m_Jump = 0;
			if(m_aMacroPracticeReleaseHook[Connection])
				ReleasedInput.m_Hook = 0;
			if(m_aMacroPracticeReleaseDirection[Connection])
				ReleasedInput.m_Direction = 0;
			pLocalTee->OnPredictedInput(&ReleasedInput);
			pLocalTee->OnDirectInput(&ReleasedInput);
			pLocalTee->SetInput(&ReleasedInput);
			m_aMacroPracticeReleaseJump[Connection] = false;
			m_aMacroPracticeReleaseHook[Connection] = false;
			m_aMacroPracticeReleaseDirection[Connection] = false;
		}
	}
	UpdateMacroPracticeGhost(pCharacter);
	if(m_MacroRangeEditActive && (int)m_vMacroFrames.size() >= m_MacroRangeEditEndIndex)
	{
		FinishMacroRangeEdit();
		return;
	}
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
	if(const char *pSlash = strrchr(aName, '/'))
	{
		char aFolder[96];
		const size_t FolderLength = (size_t)(pSlash - aName);
		if(FolderLength == 0 || FolderLength >= sizeof(aFolder))
			return false;
		str_copy(aFolder, aName, (int)FolderLength + 1);
		if(!CreateMacroFolder(aFolder))
		{
			GameClient()->Echo("Не удалось открыть папку макросов.");
			return false;
		}
	}
	if(!StartMacroPractice())
		return false;

	m_vMacroFrames.clear();
	m_vMacroFrameTicks.clear();
	m_vMacroEvents.clear();
	for(auto &vSamples : m_avMacroInputSamples)
	{
		vSamples.clear();
		vSamples.reserve(1024);
	}
	m_vMacroFrames.reserve(MACRO_MAX_RECORDING_FRAMES);
	m_vMacroFrameTicks.reserve(MACRO_MAX_RECORDING_FRAMES);
	m_MacroRecordingStartTime = time_get();
	m_MacroRecordingElapsedTicks = 0;
	m_MacroRecordingTimeBaseTick = 0;
	str_copy(m_aRecordingMacroName, aName);
	// Recording follows the selected source rate; playback starts at 50 Hz.
	m_MacroRecordingRate = MacroPracticeRate();
	m_MacroPlaybackRate = SERVER_TICK_SPEED;
	m_MacroPracticeWorld.SetGameTickSpeed(SERVER_TICK_SPEED);
	m_MacroRecording = true;
	m_MacroRecordingPaused = false;
	m_MacroPlaying = false;
	RecordMacroInputSample(m_MacroPracticeInput);
	m_MacroPlaybackLive = false;
	m_MacroPlaybackStartPending = false;
	m_MacroPlaybackPaused = false;
	if(ReplacingExistingMacro)
		GameClient()->Echo("Макрос с таким именем будет заменён после сохранения новой записи.");
	m_MacroPlaybackIndex = 0;
	m_MacroDisplayedTick = 0;
	m_MacroPracticeAccumulator = 0;
	m_MacroPracticePhysicsRemainder = 0;
	m_MacroPracticeLastServerTick = Client()->PredGameTick(g_Config.m_ClDummy);
	m_MacroPracticeLastUpdateTime = time_get();
	GameClient()->Echo(Localize("Запись началась."));
	return true;
}

bool CControls::ContinueMacroRecording(const char *pName)
{
	if(!pName || !pName[0] || m_MacroRecording || m_MacroPlaying || m_MacroPlaybackLive)
		return false;
	if(IsMacroPinned(pName))
	{
		GameClient()->Echo("Этот макрос закреплён. Сними звезду, чтобы продолжить запись.");
		return false;
	}
	if(!PlayMacro(pName))
		return false;

	// PlayMacro loads and validates the complete file. Stop live playback but
	// keep the loaded frames and timestamp/input streams in memory.
	StopMacroRecording();
	if(m_vMacroFrames.empty() || !StartMacroPractice())
		return false;

	const SMacroFrame &FirstFrame = m_vMacroFrames.front();
	if(!FirstFrame.m_HasCoordinates)
	{
		StopMacroPractice();
		GameClient()->Echo("Нельзя продолжить: у первого тика макроса нет координат.");
		return false;
	}

	CCharacter *pCharacter = m_MacroPracticeWorld.GetCharacterById(m_MacroPracticeLocalId);
	if(!pCharacter)
	{
		StopMacroPractice();
		GameClient()->Echo("Не найден персонаж для продолжения макроса.");
		return false;
	}

	CCharacterCore StartCore = pCharacter->GetCore();
	StartCore.Read(&FirstFrame.m_PreCore);
	for(int Weapon = 0; Weapon < NUM_WEAPONS; ++Weapon)
		StartCore.m_aWeapons[Weapon].m_Ammo = FirstFrame.m_aPreWeaponAmmo[Weapon];
	pCharacter->SetCore(StartCore);
	pCharacter->SetCoreWorld(&m_MacroPracticeWorld);
	pCharacter->m_Pos = StartCore.m_Pos;
	pCharacter->m_PrevPos = StartCore.m_Pos;
	pCharacter->m_PrevPrevPos = StartCore.m_Pos;
	pCharacter->SetActiveWeapon(FirstFrame.m_PreWeapon);
	pCharacter->SetAttackTick(FirstFrame.m_PreAttackTick);
	pCharacter->m_FreezeTime = FirstFrame.m_PreFreezeTime;
	pCharacter->m_FrozenLastTick = FirstFrame.m_PreFrozenLastTick != 0;

	CNetObj_PlayerInput StartInput{};
	StartInput.m_PlayerFlags = PLAYERFLAG_PLAYING;
	StartInput.m_TargetX = 1;
	pCharacter->SetInput(&StartInput);
	pCharacter->ResetInputState(&StartInput);

	// The stored first frame is the first simulation step after this baseline.
	m_MacroPracticeWorld.m_GameTick = std::max(0, FirstFrame.m_Tick - 1);
	m_MacroPracticeTick = m_MacroPracticeWorld.GameTick();
	m_MacroPracticeStartTick = m_MacroPracticeTick;
	pCharacter->Core()->Write(&m_MacroPracticeStartCore);
	m_MacroPracticeStartWeapon = FirstFrame.m_PreWeapon;
	m_MacroPracticeStartFreezeTime = FirstFrame.m_PreFreezeTime;
	m_MacroPracticeStartFrozenLastTick = FirstFrame.m_PreFrozenLastTick != 0;
	m_MacroPracticeStartLocalId = m_MacroPracticeLocalId;
	MacroPractice::CopyWorldDetached(m_MacroPracticeStartWorld, m_MacroPracticeWorld);
	std::copy(std::begin(m_aMacroPracticeSnapshotInitialized),
		std::end(m_aMacroPracticeSnapshotInitialized),
		std::begin(m_aMacroPracticeStartSnapshotInitialized));
	m_MacroPracticeBaselineValid = true;

	if(!RebuildMacroWorldToPosition((int)m_vMacroFrames.size()))
	{
		StopMacroPractice();
		GameClient()->Echo("Не удалось восстановить состояние макроса. Продолжение отменено.");
		return false;
	}

	// PlayMacro restores the rate stored in the file. Continuing is a new
	// recording session, so adopt the rate currently selected in Settings
	// before any appended FP tick is simulated.
	m_MacroRecordingRate = MacroPracticeRate();
	m_MacroRecording = true;
	m_MacroRecordingPaused = false;
	m_MacroPlaying = false;
	m_MacroPlaybackLive = false;
	m_MacroPlaybackStartPending = false;
	m_MacroPlaybackPaused = false;
	str_copy(m_aRecordingMacroName, pName);
	m_MacroPracticeInput = m_vMacroFrames.back().m_Input;
	m_MacroPracticeInput.m_PlayerFlags = PLAYERFLAG_PLAYING;
	m_MacroPracticeDirectionLeft = m_MacroPracticeInput.m_Direction < 0;
	m_MacroPracticeDirectionRight = m_MacroPracticeInput.m_Direction > 0;
	m_MacroPracticeFireCounter = m_MacroPracticeInput.m_Fire & INPUT_STATE_MASK;
	m_MacroPlaybackIndex = m_vMacroFrames.size();
	m_MacroDisplayedTick = (int)m_vMacroFrames.size();
	// Activity sentinel only; macro time continuity is stored in the tick vectors below.
	m_MacroRecordingStartTime = time_get();
	m_MacroRecordingElapsedTicks = m_vMacroFrames.size();
	const uint32_t LastRecordedTick = m_vMacroFrameTicks.empty() ? 0 : m_vMacroFrameTicks.back();
	const uint64_t NextRecordedTick = (uint64_t)LastRecordedTick + 1;
	m_MacroRecordingTimeBaseTick = NextRecordedTick > m_MacroRecordingElapsedTicks ?
					       (uint32_t)(NextRecordedTick - m_MacroRecordingElapsedTicks) :
					       0;
	RestoreMacroMouseAimAtFrame((int)m_vMacroFrames.size() - 1);
	const int ActiveAimConnection = std::clamp(g_Config.m_ClDummy, 0, NUM_DUMMIES - 1);
	m_MacroPracticeInput.m_TargetX = round_to_int(m_aMousePos[ActiveAimConnection].x);
	m_MacroPracticeInput.m_TargetY = round_to_int(m_aMousePos[ActiveAimConnection].y);
	if(m_MacroPracticeInput.m_TargetX == 0 && m_MacroPracticeInput.m_TargetY == 0)
		m_MacroPracticeInput.m_TargetX = 1;
	m_MacroPracticeLastUpdateTime = time_get();
	m_MacroPracticeLastServerTick = Client()->PredGameTick(g_Config.m_ClDummy);
	m_MacroPracticeAccumulator = 0;
	m_MacroPracticePhysicsRemainder = 0;
	RecordMacroInputSample(m_MacroPracticeInput);
	GameClient()->Echo("Продолжение записи: макрос восстановлен на последнем тике. Можно отмотать назад и исправить участок.");
	return true;
}

bool CControls::BeginMacroRangeEdit(const char *pName, int StartTick, int EndTick)
{
	if(!pName || !pName[0] || StartTick < 1 || EndTick < StartTick ||
		m_MacroRecording || m_MacroPlaying || m_MacroPlaybackLive)
		return false;
	if(!ContinueMacroRecording(pName))
		return false;
	const int OriginalCount = (int)m_vMacroFrames.size();
	if(EndTick > OriginalCount)
	{
		GameClient()->Echo("Неверный диапазон: конечный тик больше длины макроса.");
		StopMacroRecording();
		return false;
	}

	const int StartIndex = StartTick - 1;
	const SMacroFrame &StartFrame = m_vMacroFrames[StartIndex];
	// Capture the chosen frame's timestamped cursor before SeekMacro truncates
	// samples after the selected starting tick.
	RestoreMacroMouseAimAtFrame(StartIndex);
	const int ActiveConnection = std::clamp(g_Config.m_ClDummy, 0, NUM_DUMMIES - 1);
	const int LiveClientId = GameClient()->m_aLocalIds[ActiveConnection];
	CCharacter *pLiveCharacter = LiveClientId >= 0 ?
					     GameClient()->m_PredictedWorld.GetCharacterById(LiveClientId) :
					     nullptr;
	CCharacterCore ExpectedStartCore;
	ExpectedStartCore.Read(&StartFrame.m_PreCore);
	const bool ExpectedFrozen = StartFrame.m_PreFreezeTime > 0 ||
				    StartFrame.m_PreFrozenLastTick != 0 || ExpectedStartCore.m_DeepFrozen;
	const bool LiveFrozen = pLiveCharacter &&
				(pLiveCharacter->m_FreezeTime > 0 || pLiveCharacter->m_FrozenLastTick ||
					pLiveCharacter->Core()->m_DeepFrozen);
	if(!pLiveCharacter ||
		distance(pLiveCharacter->Core()->m_Pos, ExpectedStartCore.m_Pos) > 28.0f ||
		distance(pLiveCharacter->Core()->m_Vel, ExpectedStartCore.m_Vel) > 4.0f ||
		LiveFrozen != ExpectedFrozen ||
		pLiveCharacter->Core()->m_DeepFrozen != ExpectedStartCore.m_DeepFrozen)
	{
		GameClient()->Echo("Не совпадает стартовая позиция или состояние фриза. Встань в точку выбранного тика и повтори.");
		StopMacroRecording();
		return false;
	}

	m_vMacroRangeEditOriginalFrames = m_vMacroFrames;
	m_vMacroRangeEditOriginalFrameTicks = m_vMacroFrameTicks;
	for(int Connection = 0; Connection < NUM_DUMMIES; ++Connection)
		m_avMacroRangeEditOriginalInputSamples[Connection] = m_avMacroInputSamples[Connection];
	m_vMacroRangeEditOriginalEvents = m_vMacroEvents;

	if(!SeekMacro(StartIndex - OriginalCount, false))
	{
		m_vMacroFrames = m_vMacroRangeEditOriginalFrames;
		m_vMacroFrameTicks = m_vMacroRangeEditOriginalFrameTicks;
		for(int Connection = 0; Connection < NUM_DUMMIES; ++Connection)
			m_avMacroInputSamples[Connection] = m_avMacroRangeEditOriginalInputSamples[Connection];
		m_vMacroEvents = m_vMacroRangeEditOriginalEvents;
		m_vMacroRangeEditOriginalEvents.clear();
		m_vMacroRangeEditOriginalFrames.clear();
		m_vMacroRangeEditOriginalFrameTicks.clear();
		for(auto &vSamples : m_avMacroRangeEditOriginalInputSamples)
			vSamples.clear();
		GameClient()->Echo("Не удалось восстановить старт выбранного участка.");
		StopMacroRecording();
		return false;
	}

	const int RangeActiveConnection = std::clamp(g_Config.m_ClDummy, 0, NUM_DUMMIES - 1);
	m_MacroPracticeInput.m_TargetX = round_to_int(m_aMousePos[RangeActiveConnection].x);
	m_MacroPracticeInput.m_TargetY = round_to_int(m_aMousePos[RangeActiveConnection].y);
	if(m_MacroPracticeInput.m_TargetX == 0 && m_MacroPracticeInput.m_TargetY == 0)
		m_MacroPracticeInput.m_TargetX = 1;
	const uint32_t LastFrameTick = m_vMacroFrameTicks.empty() ? 0 : m_vMacroFrameTicks.back();
	// The timeline is held in frame ticks; this timestamp only marks recording as active.
	m_MacroRecordingStartTime = time_get();
	m_MacroRecordingElapsedTicks = m_vMacroFrames.size();
	const uint64_t NextRecordedTick = (uint64_t)LastFrameTick + 1;
	m_MacroRecordingTimeBaseTick = NextRecordedTick > m_MacroRecordingElapsedTicks ?
					       (uint32_t)(NextRecordedTick - m_MacroRecordingElapsedTicks) :
					       0;
	m_MacroRangeEditActive = true;
	m_MacroRangeEditSkipStopSample = false;
	m_MacroRangeEditStartIndex = StartIndex;
	m_MacroRangeEditEndIndex = EndTick;
	m_MacroRecordingPaused = false;
	m_MacroPlaybackIndex = (std::size_t)StartIndex;
	m_MacroDisplayedTick = StartIndex;
	GameClient()->Echo("Редактирование участка началось. Запись автоматически завершится на выбранном конечном тике.");
	return true;
}

void CControls::FinishMacroRangeEdit()
{
	if(!m_MacroRangeEditActive || !m_MacroRecording)
		return;

	const int OriginalCount = (int)m_vMacroRangeEditOriginalFrames.size();
	const int TailStartIndex = m_MacroRangeEditEndIndex;
	bool ConnectedToTail = true;
	if(TailStartIndex >= 0 && TailStartIndex < OriginalCount)
	{
		CCharacter *pCharacter = m_MacroPracticeWorld.GetCharacterById(m_MacroPracticeLocalId);
		CCharacterCore ExpectedEndCore;
		ExpectedEndCore.Read(&m_vMacroRangeEditOriginalFrames[TailStartIndex].m_PreCore);
		const bool ExpectedFrozen = m_vMacroRangeEditOriginalFrames[TailStartIndex].m_PreFreezeTime > 0 ||
					    m_vMacroRangeEditOriginalFrames[TailStartIndex].m_PreFrozenLastTick != 0 ||
					    ExpectedEndCore.m_DeepFrozen;
		const bool CurrentFrozen = pCharacter &&
					   (pCharacter->m_FreezeTime > 0 || pCharacter->m_FrozenLastTick ||
						   pCharacter->Core()->m_DeepFrozen);
		ConnectedToTail = pCharacter &&
				  distance(pCharacter->Core()->m_Pos, ExpectedEndCore.m_Pos) <= 28.0f &&
				  distance(pCharacter->Core()->m_Vel, ExpectedEndCore.m_Vel) <= 4.0f &&
				  CurrentFrozen == ExpectedFrozen &&
				  pCharacter->Core()->m_DeepFrozen == ExpectedEndCore.m_DeepFrozen;
	}

	if(!ConnectedToTail)
	{
		m_vMacroFrames = m_vMacroRangeEditOriginalFrames;
		m_vMacroFrameTicks = m_vMacroRangeEditOriginalFrameTicks;
		for(int Connection = 0; Connection < NUM_DUMMIES; ++Connection)
			m_avMacroInputSamples[Connection] = m_avMacroRangeEditOriginalInputSamples[Connection];
		m_vMacroEvents = m_vMacroRangeEditOriginalEvents;
		m_MacroRangeEditActive = false;
		RebuildMacroWorldToPosition(OriginalCount);
		m_MacroRecordingStartTime = time_get();
		GameClient()->Echo("Конец участка не совпал с исходным состоянием. Исходный макрос восстановлен.");
	}
	else
	{
		RecordMacroInputSample(m_MacroPracticeInput);
		const uint32_t OldTailStartTick = TailStartIndex < (int)m_vMacroRangeEditOriginalFrameTicks.size() ?
							  m_vMacroRangeEditOriginalFrameTicks[TailStartIndex] :
							  std::numeric_limits<uint32_t>::max();
		const uint32_t NewLastTick = m_vMacroFrameTicks.empty() ? 0 : m_vMacroFrameTicks.back();
		const int64_t TickShift = (int64_t)NewLastTick + 1 - OldTailStartTick;
		for(int i = TailStartIndex; i < OriginalCount; ++i)
		{
			m_vMacroFrames.push_back(m_vMacroRangeEditOriginalFrames[i]);
			const uint32_t OldTick = i < (int)m_vMacroRangeEditOriginalFrameTicks.size() ?
							 m_vMacroRangeEditOriginalFrameTicks[i] :
							 (uint32_t)i;
			m_vMacroFrameTicks.push_back((uint32_t)std::clamp<int64_t>((int64_t)OldTick + TickShift, 0,
				std::numeric_limits<uint32_t>::max()));
		}
		for(int Connection = 0; Connection < NUM_DUMMIES; ++Connection)
		{
			auto &vCurrentSamples = m_avMacroInputSamples[Connection];
			const auto &vOriginalSamples = m_avMacroRangeEditOriginalInputSamples[Connection];
			for(const SMacroInputSample &Sample : vOriginalSamples)
			{
				if(Sample.m_Tick < OldTailStartTick)
					continue;
				SMacroInputSample ShiftedSample = Sample;
				ShiftedSample.m_Tick = (uint32_t)std::clamp<int64_t>(
					(int64_t)Sample.m_Tick + TickShift, 0, std::numeric_limits<uint32_t>::max());
				if(vCurrentSamples.size() < MACRO_MAX_FILE_INPUT_SAMPLES)
					vCurrentSamples.push_back(ShiftedSample);
			}
			std::stable_sort(vCurrentSamples.begin(), vCurrentSamples.end(),
				[](const SMacroInputSample &A, const SMacroInputSample &B) { return A.m_Tick < B.m_Tick; });
		}
		for(const SMacroEventSample &Event : m_vMacroRangeEditOriginalEvents)
		{
			if(Event.m_Tick < OldTailStartTick || m_vMacroEvents.size() >= MACRO_MAX_FILE_EVENTS)
				continue;
			SMacroEventSample ShiftedEvent = Event;
			ShiftedEvent.m_Tick = (uint32_t)std::clamp<int64_t>(
				(int64_t)Event.m_Tick + TickShift, 0, std::numeric_limits<uint32_t>::max());
			m_vMacroEvents.push_back(ShiftedEvent);
		}
		std::stable_sort(m_vMacroEvents.begin(), m_vMacroEvents.end(),
			[](const SMacroEventSample &A, const SMacroEventSample &B) { return A.m_Tick < B.m_Tick; });
		m_MacroRangeEditSkipStopSample = true;
		GameClient()->Echo("Участок заменён. Остальная часть макроса сохранена.");
	}

	m_MacroRangeEditActive = false;
	m_MacroRangeEditStartIndex = -1;
	m_MacroRangeEditEndIndex = -1;
	m_vMacroRangeEditOriginalFrames.clear();
	m_vMacroRangeEditOriginalFrameTicks.clear();
	for(auto &vSamples : m_avMacroRangeEditOriginalInputSamples)
		vSamples.clear();
	m_vMacroRangeEditOriginalEvents.clear();
	StopMacroRecording();
}

void CControls::StopMacroRecording(bool RestorePlaybackView)
{
	if(m_MacroRangeEditActive)
	{
		const int OriginalCount = (int)m_vMacroRangeEditOriginalFrames.size();
		m_vMacroFrames = m_vMacroRangeEditOriginalFrames;
		m_vMacroFrameTicks = m_vMacroRangeEditOriginalFrameTicks;
		for(int Connection = 0; Connection < NUM_DUMMIES; ++Connection)
			m_avMacroInputSamples[Connection] = m_avMacroRangeEditOriginalInputSamples[Connection];
		m_MacroRangeEditActive = false;
		m_MacroRangeEditSkipStopSample = false;
		m_MacroRangeEditStartIndex = -1;
		m_MacroRangeEditEndIndex = -1;
		if(m_MacroPracticeActive)
			RebuildMacroWorldToPosition(OriginalCount);
		m_MacroRecordingStartTime = time_get();
		m_vMacroRangeEditOriginalFrames.clear();
		m_vMacroRangeEditOriginalFrameTicks.clear();
		for(auto &vSamples : m_avMacroRangeEditOriginalInputSamples)
			vSamples.clear();
		m_vMacroEvents = m_vMacroRangeEditOriginalEvents;
		m_vMacroRangeEditOriginalEvents.clear();
		GameClient()->Echo("Изменение участка отменено: исходный макрос восстановлен.");
	}
	if(m_MacroRecording && !m_MacroRangeEditSkipStopSample)
		RecordMacroInputSample(m_MacroPracticeInput);
	m_MacroRangeEditSkipStopSample = false;
	const bool WasRecording = m_MacroRecording;
	const bool WasPlaying = m_MacroPlaying;
	const bool WasLivePlayback = m_MacroPlaybackLive;
	const bool WasFenbotPlayback = m_FenbotPlaybackActive && (WasPlaying || WasLivePlayback);
	if(WasLivePlayback && !g_Config.m_ClDummyHammer)
		m_MacroPlaybackObserverReleasePending = true;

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
	m_FenbotPlaybackActive = false;
	m_aMacroPlaybackName[0] = '\0';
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
	m_MacroPlaybackLastInputSendTick = -1;
	m_MacroPlaybackSendAccumulator = 0;
	m_MacroPlaybackElapsedTicks = 0;
	m_MacroPlaybackEventIndex = 0;
	m_MacroRouteActive = false;
	m_MacroRoutePreviousPosValid = false;
	m_MacroRoutePreviousConnection = -1;
	m_MacroRouteNextBranchIndex = 0;
	m_vMacroRouteBranches.clear();
	m_aMacroRouteRoot[0] = '\0';
	m_aMacroRouteCurrent[0] = '\0';
	m_aMacroRouteMapName[0] = '\0';
	m_MacroRouteSwitching = false;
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

	if(WasFenbotPlayback)
	{
		m_FenbotAutoContinue = false;
		m_FenbotRecoveryPending = false;
		m_FenbotPlaybackPending = false;
		const int Connection = std::clamp(m_FenbotConnection, 0, NUM_DUMMIES - 1);
		const int ClientId = GameClient()->m_aLocalIds[Connection];
		CCharacter *pCharacter = ClientId >= 0 ? GameClient()->m_PredictedWorld.GetCharacterById(ClientId) : nullptr;
		m_FenbotGoalCompleted = pCharacter && m_FenbotPlanner.GoalReached(GameClient()->m_PredictedWorld, ClientId);
		// Once the live tee reaches the requested goal, stop the temporary
		// camera-follow request. Keep the generated route visible, but return
		// camera control to the player's normal settings.
		if(m_FenbotGoalCompleted)
			m_FenbotCameraFollowRequested = false;
	}
}

bool CControls::SaveMacro(const char *pName)
{
	char aPath[160];
	if(m_vMacroFrames.empty() || !MacroFilePath(pName, aPath, sizeof(aPath)) || IsMacroPinned(pName))
		return false;
	Storage()->CreateFolder("macros", IStorage::TYPE_SAVE);
	const char *pSlash = strrchr(pName, '/');
	if(pSlash)
	{
		char aFolder[96];
		const size_t FolderLength = (size_t)(pSlash - pName);
		if(FolderLength == 0 || FolderLength >= sizeof(aFolder))
			return false;
		str_copy(aFolder, pName, (int)FolderLength + 1);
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
	if(m_vMacroEvents.size() > MACRO_MAX_FILE_EVENTS)
	{
		io_close(File);
		Storage()->RemoveFile(aTempPath, IStorage::TYPE_SAVE);
		return false;
	}
	const uint32_t EventCount = (uint32_t)m_vMacroEvents.size();
	const uint32_t RecordedRate = (uint32_t)std::clamp(m_MacroRecordingRate, 1, (int)SERVER_TICK_SPEED);
	std::vector<uint32_t> vFrameTicks = m_vMacroFrameTicks;
	if(vFrameTicks.size() != Count)
	{
		vFrameTicks.resize(Count);
		for(uint32_t i = 0; i < Count; ++i)
			vFrameTicks[i] = i;
	}
	std::vector<SMacroInputSample> vInputSamples[NUM_DUMMIES];
	uint32_t aInputSampleCounts[NUM_DUMMIES]{};
	for(int Connection = 0; Connection < NUM_DUMMIES; ++Connection)
	{
		vInputSamples[Connection] = m_avMacroInputSamples[Connection];
		if(vInputSamples[Connection].empty())
		{
			for(uint32_t i = 0; i < Count; ++i)
			{
				const SMacroFrame &Frame = m_vMacroFrames[i];
				const int Primary = MacroConnectionFromStoredClientId(Frame.m_ClientId);
				const int Secondary = MacroConnectionFromStoredClientId(Frame.m_SecondaryClientId);
				SMacroInputSample Sample{};
				Sample.m_Tick = vFrameTicks[i];
				if(Primary == Connection || (Primary < 0 && Connection == 0))
				{
					Sample.m_Input = Frame.m_Input;
					Sample.m_ShowHookColl = Frame.m_ShowHookColl;
					vInputSamples[Connection].push_back(Sample);
				}
				else if(Frame.m_SecondaryHasState &&
					(Secondary == Connection || (Secondary < 0 && Connection == 1)))
				{
					Sample.m_Input = Frame.m_SecondaryInput;
					vInputSamples[Connection].push_back(Sample);
				}
			}
		}
		if(vInputSamples[Connection].size() > MACRO_MAX_FILE_INPUT_SAMPLES)
		{
			io_close(File);
			Storage()->RemoveFile(aTempPath, IStorage::TYPE_SAVE);
			return false;
		}
		aInputSampleCounts[Connection] = (uint32_t)vInputSamples[Connection].size();
	}
	const bool Written = io_write(File, &Magic, sizeof(Magic)) == sizeof(Magic) &&
			     io_write(File, &Version, sizeof(Version)) == sizeof(Version) &&
			     io_write(File, &Count, sizeof(Count)) == sizeof(Count) &&
			     io_write(File, m_aMacroMapName, sizeof(m_aMacroMapName)) == sizeof(m_aMacroMapName) &&
			     io_write(File, &RecordedRate, sizeof(RecordedRate)) == sizeof(RecordedRate) &&
			     io_write(File, m_vMacroFrames.data(), Count * sizeof(SMacroFrame)) == Count * sizeof(SMacroFrame) &&
			     io_write(File, vFrameTicks.data(), Count * sizeof(uint32_t)) == Count * sizeof(uint32_t) &&
			     io_write(File, aInputSampleCounts, sizeof(aInputSampleCounts)) == sizeof(aInputSampleCounts) &&
			     (aInputSampleCounts[0] == 0 || io_write(File, vInputSamples[0].data(), (int64_t)aInputSampleCounts[0] * sizeof(SMacroInputSample)) == (int64_t)aInputSampleCounts[0] * sizeof(SMacroInputSample)) &&
			     (aInputSampleCounts[1] == 0 || io_write(File, vInputSamples[1].data(), (int64_t)aInputSampleCounts[1] * sizeof(SMacroInputSample)) == (int64_t)aInputSampleCounts[1] * sizeof(SMacroInputSample)) &&
			     io_write(File, &EventCount, sizeof(EventCount)) == sizeof(EventCount) &&
			     (EventCount == 0 || io_write(File, m_vMacroEvents.data(), (int64_t)EventCount * sizeof(SMacroEventSample)) == (int64_t)EventCount * sizeof(SMacroEventSample));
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

bool CControls::ImportMacroFile(const char *pSourcePath, const char *pMacroName)
{
	char aDestinationPath[160];
	if(!pSourcePath || !pSourcePath[0] || !MacroFilePath(pMacroName, aDestinationPath, sizeof(aDestinationPath)) ||
		Storage()->FileExists(aDestinationPath, IStorage::TYPE_SAVE))
		return false;

	IOHANDLE Source = Storage()->OpenFile(pSourcePath, IOFLAG_READ, IStorage::TYPE_SAVE_OR_ABSOLUTE);
	if(!Source)
		return false;
	const int64_t FileLength = io_length(Source);
	if(FileLength < 20 || FileLength > 64 * 1024 * 1024)
	{
		io_close(Source);
		return false;
	}

	// The public catalog can ship a readable, reviewable Vort text macro. It
	// is converted here to the normal V20 binary format before entering the
	// local folder, so playback uses exactly the same validated frame engine.
	static constexpr char MACRO_TEXT_MAGIC[] = "VORT-MACRO-TEXT 1\n";
	if(FileLength <= 1024 * 1024)
	{
		std::string TextData((size_t)FileLength, '\0');
		if(io_seek(Source, 0, EIoSeekOrigin::START) == 0 &&
			io_read(Source, TextData.data(), FileLength) == FileLength &&
			TextData.compare(0, sizeof(MACRO_TEXT_MAGIC) - 1, MACRO_TEXT_MAGIC) == 0)
		{
			io_close(Source);
			std::istringstream TextStream(TextData);
			std::string Line;
			if(!std::getline(TextStream, Line) || Line != "VORT-MACRO-TEXT 1")
				return false;

			int RecordedRate = SERVER_TICK_SPEED;
			std::string MapName;
			std::vector<SMacroFrame> vTextFrames;
			while(std::getline(TextStream, Line))
			{
				if(!Line.empty() && Line.back() == '\r')
					Line.pop_back();
				if(Line.empty() || Line[0] == '#')
					continue;

				std::istringstream LineStream(Line);
				if(Line.compare(0, 5, "rate ") == 0)
				{
					std::string Key;
					if(!(LineStream >> Key >> RecordedRate) || Key != "rate" ||
						RecordedRate < 1 || RecordedRate > SERVER_TICK_SPEED)
						return false;
					continue;
				}
				if(Line.compare(0, 4, "map ") == 0)
				{
					std::string Key;
					if(!(LineStream >> Key >> MapName) || Key != "map" ||
						MapName.size() >= sizeof(m_aMacroMapName))
						return false;
					if(MapName == "*")
						MapName.clear();
					continue;
				}

				int Direction = 0, Jump = 0, Hook = 0, Fire = 0;
				int TargetX = 1, TargetY = 0, WantedWeapon = 0;
				std::string Extra;
				if(!(LineStream >> Direction >> Jump >> Hook >> Fire >> TargetX >> TargetY >> WantedWeapon) ||
					(LineStream >> Extra) ||
					Direction < -1 || Direction > 1 ||
					Jump < 0 || Jump > INPUT_STATE_MASK ||
					Hook < 0 || Hook > INPUT_STATE_MASK ||
					Fire < 0 || Fire > INPUT_STATE_MASK ||
					absolute(TargetX) > 10000 || absolute(TargetY) > 10000 ||
					WantedWeapon < 0 || WantedWeapon > NUM_WEAPONS ||
					vTextFrames.size() >= MACRO_MAX_FILE_FRAMES)
					return false;

				SMacroFrame Frame{};
				Frame.m_Input.m_PlayerFlags = PLAYERFLAG_PLAYING;
				Frame.m_Input.m_Direction = Direction;
				Frame.m_Input.m_Jump = Jump;
				Frame.m_Input.m_Hook = Hook;
				Frame.m_Input.m_Fire = Fire;
				Frame.m_Input.m_TargetX = TargetX == 0 && TargetY == 0 ? 1 : TargetX;
				Frame.m_Input.m_TargetY = TargetY;
				Frame.m_Input.m_WantedWeapon = WantedWeapon;
				Frame.m_HasCoordinates = 0;
				Frame.m_ClientId = -2; // Main-role sample; playback remaps it to the selected tee.
				Frame.m_Tick = (int)vTextFrames.size() + 1;
				vTextFrames.push_back(Frame);
			}

			if(vTextFrames.empty())
				return false;

			// SaveMacro owns the canonical V20 writer. Swap in only the parsed
			// sample and restore every live editing/playback buffer immediately.
			auto vPreviousFrames = std::move(m_vMacroFrames);
			auto vPreviousFrameTicks = std::move(m_vMacroFrameTicks);
			auto vPreviousEvents = std::move(m_vMacroEvents);
			std::vector<SMacroInputSample> aPreviousInputSamples[NUM_DUMMIES];
			for(int Connection = 0; Connection < NUM_DUMMIES; ++Connection)
				aPreviousInputSamples[Connection] = std::move(m_avMacroInputSamples[Connection]);
			char aPreviousMapName[sizeof(m_aMacroMapName)];
			str_copy(aPreviousMapName, m_aMacroMapName, sizeof(aPreviousMapName));
			const int PreviousRate = m_MacroRecordingRate;

			m_vMacroFrames = std::move(vTextFrames);
			m_vMacroFrameTicks.resize(m_vMacroFrames.size());
			for(size_t i = 0; i < m_vMacroFrameTicks.size(); ++i)
				m_vMacroFrameTicks[i] = (uint32_t)i;
			m_vMacroEvents.clear();
			for(auto &vSamples : m_avMacroInputSamples)
				vSamples.clear();
			str_copy(m_aMacroMapName, MapName.c_str(), sizeof(m_aMacroMapName));
			m_MacroRecordingRate = RecordedRate;
			const bool SavedTextMacro = SaveMacro(pMacroName);

			m_vMacroFrames = std::move(vPreviousFrames);
			m_vMacroFrameTicks = std::move(vPreviousFrameTicks);
			m_vMacroEvents = std::move(vPreviousEvents);
			for(int Connection = 0; Connection < NUM_DUMMIES; ++Connection)
				m_avMacroInputSamples[Connection] = std::move(aPreviousInputSamples[Connection]);
			str_copy(m_aMacroMapName, aPreviousMapName, sizeof(m_aMacroMapName));
			m_MacroRecordingRate = PreviousRate;
			return SavedTextMacro;
		}
		io_seek(Source, 0, EIoSeekOrigin::START);
	}

	uint32_t Magic = 0, Version = 0, Count = 0;
	const bool HeaderRead = io_read(Source, &Magic, sizeof(Magic)) == sizeof(Magic) &&
		io_read(Source, &Version, sizeof(Version)) == sizeof(Version) &&
		io_read(Source, &Count, sizeof(Count)) == sizeof(Count);
	const bool SupportedVersion = Version >= 9 && Version <= MACRO_FILE_VERSION;
	if(!HeaderRead || Magic != MACRO_FILE_MAGIC || !SupportedVersion || Count == 0 || Count > MACRO_MAX_FILE_FRAMES ||
		io_seek(Source, 0, EIoSeekOrigin::START) != 0)
	{
		io_close(Source);
		return false;
	}

	const char *pSlash = strrchr(pMacroName, '/');
	if(pSlash)
	{
		char aFolder[96];
		const size_t FolderLength = (size_t)(pSlash - pMacroName);
		if(FolderLength == 0 || FolderLength >= sizeof(aFolder))
		{
			io_close(Source);
			return false;
		}
		str_copy(aFolder, pMacroName, (int)FolderLength + 1);
		if(!CreateMacroFolder(aFolder))
		{
			io_close(Source);
			return false;
		}
	}
	Storage()->CreateFolder("macros", IStorage::TYPE_SAVE);

	char aTempPath[180];
	str_format(aTempPath, sizeof(aTempPath), "%s.import.tmp", aDestinationPath);
	IOHANDLE Destination = Storage()->OpenFile(aTempPath, IOFLAG_WRITE, IStorage::TYPE_SAVE);
	if(!Destination)
	{
		io_close(Source);
		return false;
	}

	std::array<unsigned char, 16384> aBuffer{};
	int64_t Remaining = FileLength;
	bool Copied = true;
	while(Remaining > 0)
	{
		const unsigned Chunk = (unsigned)std::min<int64_t>((int64_t)aBuffer.size(), Remaining);
		if(io_read(Source, aBuffer.data(), Chunk) != Chunk || io_write(Destination, aBuffer.data(), Chunk) != Chunk)
		{
			Copied = false;
			break;
		}
		Remaining -= Chunk;
	}
	io_close(Source);
	io_close(Destination);
	if(!Copied || Remaining != 0)
	{
		Storage()->RemoveFile(aTempPath, IStorage::TYPE_SAVE);
		return false;
	}
	if(!Storage()->RenameFile(aTempPath, aDestinationPath, IStorage::TYPE_SAVE))
	{
		Storage()->RemoveFile(aTempPath, IStorage::TYPE_SAVE);
		return false;
	}
	return true;
}

bool CControls::StartMacroDownload(const char *pName)
{
	if(!pName || !pName[0] || (m_pMacroDownloadRequest && !m_pMacroDownloadRequest->Done()))
		return false;
	m_pMacroDownloadRequest.reset();

	std::string Name = pName;
	if(Name.size() > 7 && Name.compare(Name.size() - 7, 7, ".dmacro") == 0)
		Name.resize(Name.size() - 7);
	if(!IsSafeMacroDownloadName(Name.c_str()))
		return false;

	char aEscapedName[192];
	EscapeUrl(aEscapedName, Name.c_str());
	char aUrl[256];
	str_format(aUrl, sizeof(aUrl),
		"https://raw.githubusercontent.com/hollypap280/ddnet/v-client-version-186-fly-hit-hook-transition-20261230/public-macros/%s.dmacro",
		aEscapedName);
	std::unique_ptr<IHttpRequest> pRequest = HttpGet(aUrl);
	pRequest->WriteToMemory();
	pRequest->MaxResponseSize(64LL * 1024 * 1024);
	pRequest->Timeout(CTimeout{4000, 20000, 500, 5});
	m_pMacroDownloadRequest = std::shared_ptr<IHttpRequest>(pRequest.release());
	str_copy(m_aMacroDownloadName, Name.c_str());
	Kernel()->RequestInterface<IHttp>()->Run(m_pMacroDownloadRequest);
	GameClient()->Echo("Началась загрузка макроса из публичной библиотеки...");
	return true;
}

void CControls::GetMacroDownloadFiles(std::vector<std::string> &vFiles)
{
	vFiles.clear();
	char aDownloadsDirectory[IO_MAX_PATH_LENGTH];
	if(!GetMacroDownloadsDirectory(aDownloadsDirectory, sizeof(aDownloadsDirectory)))
		return;
	fs_listdir(aDownloadsDirectory, MacroDownloadsListCallback, IStorage::TYPE_SAVE, &vFiles);
	std::sort(vFiles.begin(), vFiles.end());
}

bool CControls::ImportMacroFromDownloads(const char *pFileName, const char *pMacroName)
{
	if(!pFileName || !pFileName[0] || !pMacroName || !pMacroName[0])
		return false;
	for(const char *p = pFileName; *p; ++p)
	{
		if(*p == '/' || *p == '\\' || *p == ':')
			return false;
	}
	const size_t Length = str_length(pFileName);
	if(Length <= 7 || str_comp(pFileName + Length - 7, ".dmacro") != 0)
		return false;
	char aDownloadsDirectory[IO_MAX_PATH_LENGTH];
	char aSourcePath[IO_MAX_PATH_LENGTH];
	if(!GetMacroDownloadsDirectory(aDownloadsDirectory, sizeof(aDownloadsDirectory)))
		return false;
	str_format(aSourcePath, sizeof(aSourcePath), "%s/%s", aDownloadsDirectory, pFileName);
	return ImportMacroFile(aSourcePath, pMacroName);
}

bool CControls::ExportMacroFile(const char *pMacroName, const char *pDestinationPath) const
{
	char aSourcePath[160];
	if(!pDestinationPath || !pDestinationPath[0] || !MacroFilePath(pMacroName, aSourcePath, sizeof(aSourcePath)) ||
		!Storage()->FileExists(aSourcePath, IStorage::TYPE_SAVE) ||
		Storage()->FileExists(pDestinationPath, IStorage::TYPE_SAVE_OR_ABSOLUTE))
		return false;

	IOHANDLE Source = Storage()->OpenFile(aSourcePath, IOFLAG_READ, IStorage::TYPE_SAVE);
	if(!Source)
		return false;
	const int64_t FileLength = io_length(Source);
	if(FileLength <= 0 || FileLength > 64 * 1024 * 1024)
	{
		io_close(Source);
		return false;
	}
	IOHANDLE Destination = Storage()->OpenFile(pDestinationPath, IOFLAG_WRITE, IStorage::TYPE_SAVE_OR_ABSOLUTE);
	if(!Destination)
	{
		io_close(Source);
		return false;
	}

	std::array<unsigned char, 16384> aBuffer{};
	int64_t Remaining = FileLength;
	bool Copied = true;
	while(Remaining > 0)
	{
		const unsigned Chunk = (unsigned)std::min<int64_t>((int64_t)aBuffer.size(), Remaining);
		if(io_read(Source, aBuffer.data(), Chunk) != Chunk || io_write(Destination, aBuffer.data(), Chunk) != Chunk)
		{
			Copied = false;
			break;
		}
		Remaining -= Chunk;
	}
	io_close(Source);
	io_close(Destination);
	return Copied && Remaining == 0;
}

bool CControls::ExportMacroToDownloads(const char *pMacroName) const
{
	if(!pMacroName || !pMacroName[0])
		return false;
	const char *pBaseName = strrchr(pMacroName, '/');
	pBaseName = pBaseName ? pBaseName + 1 : pMacroName;
	char aDownloadsDirectory[IO_MAX_PATH_LENGTH];
	if(!GetMacroDownloadsDirectory(aDownloadsDirectory, sizeof(aDownloadsDirectory)))
		return false;

	char aDestination[IO_MAX_PATH_LENGTH];
	for(int Attempt = 0; Attempt < 1000; ++Attempt)
	{
		char aFileName[128];
		if(Attempt == 0)
			str_format(aFileName, sizeof(aFileName), "%s.dmacro", pBaseName);
		else
			str_format(aFileName, sizeof(aFileName), "%s_%03d.dmacro", pBaseName, Attempt);
		str_format(aDestination, sizeof(aDestination), "%s/%s", aDownloadsDirectory, aFileName);
		if(Storage()->FileExists(aDestination, IStorage::TYPE_SAVE_OR_ABSOLUTE))
			continue;
		if(!ExportMacroFile(pMacroName, aDestination))
			return false;
		// Reveal the saved macro immediately instead of silently copying it.
		Client()->ViewFile(aDownloadsDirectory);
		return true;
	}
	return false;
}

bool CControls::PlayMacro(const char *pName)
{
	const bool IsMacroRouteSwitch = m_MacroRouteSwitching;
	bool aRouteConnectionsUsed[NUM_DUMMIES]{};
	if(IsMacroRouteSwitch)
		std::copy(std::begin(m_aMacroPlaybackConnectionUsed), std::end(m_aMacroPlaybackConnectionUsed), std::begin(aRouteConnectionsUsed));
	m_MacroRouteSwitching = false;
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
	if((m_MacroPlaying || m_MacroPlaybackLive) && !IsMacroRouteSwitch)
		StopMacroRecording();
	if(m_MacroPracticeActive && !IsMacroRouteSwitch)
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

	if(!IsMacroRouteSwitch)
	{
		m_MacroRouteActive = false;
		m_MacroRoutePreviousPosValid = false;
		m_MacroRoutePreviousConnection = -1;
		m_MacroRouteNextBranchIndex = 0;
		m_vMacroRouteBranches.clear();
		m_aMacroRouteRoot[0] = '\0';
		m_aMacroRouteCurrent[0] = '\0';

		// Load route metadata even if this macro has no usable start coordinate.
		m_aMacroRouteMapName[0] = '\0';
		ReadMacroStartPosition(aName, m_MacroRouteRootPos,
			m_aMacroRouteMapName, sizeof(m_aMacroRouteMapName));
		GetMacroRouteBranches(aName, m_vMacroRouteBranches);
		m_MacroRouteActive = !m_vMacroRouteBranches.empty();
		if(m_MacroRouteActive)
		{
			str_copy(m_aMacroRouteRoot, aName);
			str_copy(m_aMacroRouteCurrent, aName);
		}
	}
	else
	{
		str_copy(m_aMacroRouteCurrent, aName);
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
		      (Version >= 9 && Version <= MACRO_FILE_VERSION);

	if(ReadOk)
		ReadOk = io_read(File, aStoredMapName, sizeof(aStoredMapName)) == sizeof(aStoredMapName);
	if(ReadOk)
		ReadOk = io_read(File, &RecordedRate, sizeof(RecordedRate)) == sizeof(RecordedRate) &&
			 RecordedRate >= 1 && RecordedRate <= SERVER_TICK_SPEED;
	aStoredMapName[sizeof(aStoredMapName) - 1] = '\0';

	const int64_t HeaderBytes = (int64_t)sizeof(Magic) + sizeof(Version) + sizeof(Count) +
				    (int64_t)sizeof(aStoredMapName) + (int64_t)sizeof(RecordedRate);
	const int64_t FrameBytes = (int64_t)Count *
				   (Version >= 22 ? (int64_t)sizeof(SMacroFrame) : Version == 21 ? (int64_t)sizeof(SMacroFrameV21) : Version == 20 ? (int64_t)sizeof(SMacroFrameV20) :
					   Version == 19 ? (int64_t)sizeof(SMacroFrameV19) : Version >= 14 ? (int64_t)sizeof(SMacroFrameV18) :
									   Version >= 12         ? (int64_t)sizeof(SMacroFrameV13) :
									   Version == 11         ? (int64_t)sizeof(SMacroFrameV11) :
									   Version == 10         ? (int64_t)sizeof(SMacroFrameV10) :
												   (int64_t)sizeof(SMacroFrameV9));
	const int64_t TimestampBytes = Version >= 13 ? (int64_t)Count * (int64_t)sizeof(uint32_t) : 0;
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
		if(Version >= 22)
		{
			ReadOk = io_read(File, vLoadedFrames.data(), FrameBytes) == FrameBytes;
		}
		else if(Version == 21)
		{
			std::vector<SMacroFrameV21> vLegacyFrames(Count);
			ReadOk = io_read(File, vLegacyFrames.data(), FrameBytes) == FrameBytes;
			if(ReadOk)
			{
				for(uint32_t i = 0; i < Count; ++i)
				{
					mem_copy(&vLoadedFrames[i], &vLegacyFrames[i], sizeof(SMacroFrameV21));
					vLoadedFrames[i].m_HasReloadTimerState = 1;
				}
			}
		}
		else if(Version == 20)
		{
			std::vector<SMacroFrameV20> vLegacyFrames(Count);
			ReadOk = io_read(File, vLegacyFrames.data(), FrameBytes) == FrameBytes;
			if(ReadOk)
			{
				for(uint32_t i = 0; i < Count; ++i)
					mem_copy(&vLoadedFrames[i], &vLegacyFrames[i], sizeof(SMacroFrameV20));
			}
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
	m_MacroPlaybackApplyingRecordedSwap = false;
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
	CControls *pSelf = (CControls *)pUserData;
	if(pSelf->FenbotPlaying())
		pSelf->StopFenbot();
	else
		pSelf->StopMacroRecording();
}

void CControls::ConMacroImport(IConsole::IResult *pResult, void *pUserData)
{
	CControls *pSelf = static_cast<CControls *>(pUserData);
	if(pSelf->ImportMacroFile(pResult->GetString(0), pResult->GetString(1)))
		pSelf->GameClient()->Echo("Макрос импортирован в папку macros.");
	else
		pSelf->GameClient()->Echo("Импорт не выполнен: проверьте путь, имя, формат .dmacro и отсутствие дубликата.");
}

void CControls::ConMacroExport(IConsole::IResult *pResult, void *pUserData)
{
	CControls *pSelf = static_cast<CControls *>(pUserData);
	if(pSelf->ExportMacroFile(pResult->GetString(0), pResult->GetString(1)))
		pSelf->GameClient()->Echo("Макрос экспортирован.");
	else
		pSelf->GameClient()->Echo("Экспорт не выполнен: проверьте имя макроса и путь к файлу.");
}

void CControls::ConMacroMove(IConsole::IResult *pResult, void *pUserData)
{
	CControls *pSelf = static_cast<CControls *>(pUserData);
	if(pSelf->MoveMacroToFolder(pResult->GetString(0), pResult->GetString(1)))
		pSelf->GameClient()->Echo("Макрос перемещён в указанную папку.");
	else
		pSelf->GameClient()->Echo("Не удалось переместить макрос: проверьте папку и отсутствие файла с таким именем.");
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
	if(m_MacroPlaybackApplyingRecordedSwap && m_MacroPlaying &&
		(m_MacroPracticeActive || m_MacroPlaybackLive))
	{
		// Both private-world replay and live packet replay change tees from
		// inside the recorded timeline. Do not treat either as a manual swap.
		m_MacroPlaybackApplyingRecordedSwap = false;
		m_MacroPlaybackDummy = CacheDummy;
		return;
	}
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
			m_MacroPracticeAccumulator = 0;
			m_MacroPracticePhysicsRemainder = 0;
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
	m_MacroPracticeNextWeaponPressed = false;
	m_MacroPracticePrevWeaponPressed = false;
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
		const SMacroFrame &PrimaryPostState = i + 1 < (int)m_vMacroFrames.size() ? m_vMacroFrames[i + 1] : Frame;

		int PrimaryConnection = MacroConnectionFromStoredClientId(Frame.m_ClientId);
		if(PrimaryConnection < 0)
			PrimaryConnection = g_Config.m_ClDummy;
		PrimaryConnection = std::clamp(PrimaryConnection, 0, NUM_DUMMIES - 1);
		int PrimaryClientId = GameClient()->m_aLocalIds[PrimaryConnection];
		if(PrimaryClientId < 0 || PrimaryClientId >= MAX_CLIENTS)
			PrimaryClientId = m_MacroPracticeLocalId;
		if(PrimaryClientId < 0 || PrimaryClientId >= MAX_CLIENTS)
			return false;
		CCharacter *pPrimary = m_MacroPracticeWorld.GetCharacterById(PrimaryClientId);
		if(!pPrimary)
		{
			// The active role can change while the world is replayed. Recreate a
			// missing primary tee from this frame instead of applying its state to
			// whichever local tee happens to be active now.
			CNetObj_Character SavedCharacter = Frame.m_Character;
			pPrimary = new CCharacter(&m_MacroPracticeWorld, PrimaryClientId, &SavedCharacter, nullptr);
			if(!pPrimary)
				return false;
			const int PracticeTeam = m_MacroPracticeWorld.Teams()->Team(m_MacroPracticeLocalId);
			m_MacroPracticeWorld.Teams()->Team(PrimaryClientId, PracticeTeam);
			pPrimary->m_GameTeam = PracticeTeam;
			pPrimary->m_IsLocal = false;
			pPrimary->m_IsMacroPracticeParked = false;
			m_MacroPracticeWorld.InsertEntity(pPrimary);
		}
		if(PrimaryClientId != m_MacroPracticeLocalId && !SwitchMacroPracticeCharacter(PrimaryClientId))
			return false;
		pPrimary = m_MacroPracticeWorld.GetCharacterById(PrimaryClientId);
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
		if(PrimaryCore.m_aWeapons[WEAPON_NINJA].m_Got)
		{
			const int NinjaDurationTicks = g_pData->m_Weapons.m_Ninja.m_Duration * SERVER_TICK_SPEED / 1000;
			int RemainingLifetimeTicks = 0;
			int RemainingMoveTicks = 0;
			if(UnpackMacroNinjaTickState(Frame.m_Character.m_AmmoCount, RemainingLifetimeTicks, RemainingMoveTicks))
			{
				PrimaryCore.m_Ninja.m_ActivationTick = Frame.m_Tick - (NinjaDurationTicks - RemainingLifetimeTicks);
				PrimaryCore.m_Ninja.m_CurrentMoveTime = RemainingMoveTicks;
			}
			else if(Frame.m_Character.m_AmmoCount > 0)
				PrimaryCore.m_Ninja.m_ActivationTick = Frame.m_Character.m_AmmoCount - NinjaDurationTicks;
			else if(PrimaryPostState.m_HasDDNetState)
				PrimaryCore.m_Ninja.m_ActivationTick = PrimaryPostState.m_PreDDNetCharacter.m_NinjaActivationTick;
		}
		pPrimary->SetNinjaDurationOverrideTicks(0);
		pPrimary->SetCore(PrimaryCore);
		pPrimary->m_Pos = PrimaryCore.m_Pos;
		pPrimary->m_PrevPos = pPrimary->m_Pos;
		pPrimary->m_PrevPrevPos = pPrimary->m_Pos;
		pPrimary->SetActiveWeapon(Frame.m_HasWeaponInventoryState ? ResolveMacroActiveWeapon(PrimaryCore, Frame.m_Weapon) : Frame.m_Weapon);
		pPrimary->SetAttackTick(Frame.m_AttackTick);
		if(Frame.m_HasReloadTimerState)
			pPrimary->SetReloadTimer(Frame.m_ReloadTimer);
		pPrimary->m_FreezeTime = Frame.m_FreezeTime;
		pPrimary->m_FrozenLastTick = Frame.m_FrozenLastTick != 0;
		pPrimary->SetInput(&Frame.m_Input);
		pPrimary->m_IsLocal = PrimaryClientId == m_MacroPracticeLocalId;
		m_aMacroPracticeSnapshotInitialized[PrimaryClientId] = true;

		const bool HasSecondaryPostSnapshot = Frame.m_SecondaryHasState &&
			(Frame.m_SecondaryCore.m_X != 0 || Frame.m_SecondaryCore.m_Y != 0 ||
			 (Frame.m_HasPrecisePhysicsState &&
			  (Frame.m_SecondaryPosition.x != 0.0f || Frame.m_SecondaryPosition.y != 0.0f)));
		if(Frame.m_SecondaryHasState && !HasSecondaryPostSnapshot && !Frame.m_PreSecondaryHasState)
		{
			const int MissingSecondaryId = GameClient()->m_aLocalIds[1 - PrimaryConnection];
			if(!EnsureMacroPracticeCharacter(MissingSecondaryId))
			{
				GameClient()->Echo("Второй тии не найден ни в кадре, ни в исходном состоянии; перемотка отменена.");
				return false;
			}
			GameClient()->Echo("Позиция второго тии в этом кадре повреждена; восстановлена исходная копия.");
		}
		if(HasSecondaryPostSnapshot)
		{
			int SecondaryConnection = MacroConnectionFromStoredClientId(Frame.m_SecondaryClientId);
			if(SecondaryConnection < 0 || SecondaryConnection == PrimaryConnection)
				SecondaryConnection = 1 - PrimaryConnection;
			const int SecondaryClientId = GameClient()->m_aLocalIds[SecondaryConnection];
			CCharacter *pSecondary = SecondaryClientId >= 0 && SecondaryClientId < MAX_CLIENTS ?
							 m_MacroPracticeWorld.GetCharacterById(SecondaryClientId) :
							 nullptr;
			if(SecondaryClientId < 0 || SecondaryClientId >= MAX_CLIENTS || SecondaryClientId == PrimaryClientId)
				continue;
			if(!pSecondary)
			{
				// Seeking can remove a tee when the recorded role changes. Recreate
				// the second local tee from its own saved frame instead of dropping it.
				CNetObj_Character SavedSecondary{};
				static_cast<CNetObj_CharacterCore &>(SavedSecondary) = Frame.m_SecondaryCore;
				SavedSecondary.m_Weapon = Frame.m_SecondaryWeapon;
				SavedSecondary.m_AttackTick = Frame.m_SecondaryAttackTick;
				SavedSecondary.m_Tick = Frame.m_Tick;
				if(Frame.m_SecondaryWeapon >= WEAPON_HAMMER && Frame.m_SecondaryWeapon < NUM_WEAPONS)
					SavedSecondary.m_AmmoCount = Frame.m_aSecondaryWeaponAmmo[Frame.m_SecondaryWeapon];
				CNetObj_DDNetCharacter SavedSecondaryExtended{};
				CNetObj_DDNetCharacter *pSecondaryExtended = nullptr;
				if(PrimaryPostState.m_PreSecondaryHasDDNetState)
				{
					SavedSecondaryExtended = PrimaryPostState.m_PreSecondaryDDNetCharacter;
					pSecondaryExtended = &SavedSecondaryExtended;
				}
				pSecondary = new CCharacter(&m_MacroPracticeWorld, SecondaryClientId, &SavedSecondary, pSecondaryExtended);
				if(!pSecondary)
					return false;
				pSecondary->m_IsLocal = false;
				m_MacroPracticeWorld.Teams()->Team(SecondaryClientId, m_MacroPracticeWorld.Teams()->Team(PrimaryClientId));
				m_MacroPracticeWorld.InsertEntity(pSecondary);
			}

			CCharacterCore SecondaryCore = pSecondary->GetCore();
			SecondaryCore.Read(&Frame.m_SecondaryCore);
			const bool HasSecondaryPrecisePosition = Frame.m_HasPrecisePhysicsState &&
				(Frame.m_SecondaryPosition.x != 0.0f || Frame.m_SecondaryPosition.y != 0.0f);
			if(HasSecondaryPrecisePosition)
			{
				SecondaryCore.m_Pos = Frame.m_SecondaryPosition;
				SecondaryCore.m_Vel = Frame.m_SecondaryVelocity;
			}
			for(int Weapon = 0; Weapon < NUM_WEAPONS; ++Weapon)
			{
				SecondaryCore.m_aWeapons[Weapon].m_Got = Frame.m_aSecondaryWeaponGot[Weapon] != 0;
				SecondaryCore.m_aWeapons[Weapon].m_Ammo = Frame.m_aSecondaryWeaponAmmo[Weapon];
			}
			if(SecondaryCore.m_aWeapons[WEAPON_NINJA].m_Got)
			{
				const int NinjaDurationTicks = g_pData->m_Weapons.m_Ninja.m_Duration * SERVER_TICK_SPEED / 1000;
				int RemainingLifetimeTicks = 0;
				int RemainingMoveTicks = 0;
				if(UnpackMacroNinjaTickState(Frame.m_ReservedV14, RemainingLifetimeTicks, RemainingMoveTicks))
				{
					SecondaryCore.m_Ninja.m_ActivationTick = Frame.m_Tick - (NinjaDurationTicks - RemainingLifetimeTicks);
					SecondaryCore.m_Ninja.m_CurrentMoveTime = RemainingMoveTicks;
				}
				else if(Frame.m_ReservedV14 > 0)
					SecondaryCore.m_Ninja.m_ActivationTick = Frame.m_ReservedV14 - 1;
				else if(PrimaryPostState.m_PreSecondaryHasDDNetState)
					SecondaryCore.m_Ninja.m_ActivationTick = PrimaryPostState.m_PreSecondaryDDNetCharacter.m_NinjaActivationTick;
			}
			pSecondary->SetNinjaDurationOverrideTicks(0);
			pSecondary->SetCore(SecondaryCore);
			pSecondary->m_Pos = SecondaryCore.m_Pos;
			pSecondary->m_PrevPos = pSecondary->m_Pos;
			pSecondary->m_PrevPrevPos = pSecondary->m_Pos;
			pSecondary->SetActiveWeapon(Frame.m_HasWeaponInventoryState ? ResolveMacroActiveWeapon(SecondaryCore, Frame.m_SecondaryWeapon) : Frame.m_SecondaryWeapon);
			pSecondary->SetAttackTick(Frame.m_SecondaryAttackTick);
			if(Frame.m_HasReloadTimerState)
				pSecondary->SetReloadTimer(Frame.m_SecondaryReloadTimer);
			pSecondary->m_FreezeTime = Frame.m_SecondaryFreezeTime;
			pSecondary->m_FrozenLastTick = Frame.m_SecondaryFrozenLastTick != 0;
			pSecondary->SetInput(&Frame.m_SecondaryInput);
			pSecondary->m_IsLocal = SecondaryClientId == m_MacroPracticeLocalId;
			pSecondary->m_IsMacroPracticeParked = false;
			m_aMacroPracticeSnapshotInitialized[SecondaryClientId] = true;
		}
		if(!HasSecondaryPostSnapshot && Frame.m_PreSecondaryHasState &&
		((Frame.m_HasPreSecondaryCore &&
			(Frame.m_PreSecondaryCore.m_X != 0 || Frame.m_PreSecondaryCore.m_Y != 0)) ||
		 (Frame.m_HasPrecisePhysicsState &&
			(Frame.m_PreSecondaryPosition.x != 0.0f || Frame.m_PreSecondaryPosition.y != 0.0f))))
		{
			// A missing post-tick tee may only be recreated from a real pre-tick
			// snapshot. A default-initialized CNetObj_Character puts it at map (0, 0).
			const bool HasNonzeroPreCorePosition = Frame.m_HasPreSecondaryCore &&
				(Frame.m_PreSecondaryCore.m_X != 0 || Frame.m_PreSecondaryCore.m_Y != 0);
			const bool HasNonzeroPrecisePosition = Frame.m_HasPrecisePhysicsState &&
				(Frame.m_PreSecondaryPosition.x != 0.0f || Frame.m_PreSecondaryPosition.y != 0.0f);
			if(!HasNonzeroPreCorePosition && !HasNonzeroPrecisePosition)
			{
				GameClient()->Echo("Перемотка остановлена: в этом кадре нет корректной позиции второго тии.");
				return false;
			}
			// The second tee can be removed by the recorded tick. Recreate it from
			// the last valid pre-tick snapshot, never from an empty object at (0, 0).
			const int SecondaryClientId = GameClient()->m_aLocalIds[1 - PrimaryConnection];
			if(SecondaryClientId >= 0 && SecondaryClientId < MAX_CLIENTS && SecondaryClientId != PrimaryClientId)
			{
				CNetObj_Character SavedSecondary{};
				if(Frame.m_HasPreSecondaryCore)
					static_cast<CNetObj_CharacterCore &>(SavedSecondary) = Frame.m_PreSecondaryCore;
				else
				{
					SavedSecondary.m_X = round_to_int(Frame.m_PreSecondaryPosition.x);
					SavedSecondary.m_Y = round_to_int(Frame.m_PreSecondaryPosition.y);
					SavedSecondary.m_VelX = round_to_int(Frame.m_PreSecondaryVelocity.x);
					SavedSecondary.m_VelY = round_to_int(Frame.m_PreSecondaryVelocity.y);
				}
				SavedSecondary.m_Weapon = Frame.m_PreSecondaryWeapon;
				SavedSecondary.m_AttackTick = Frame.m_PreSecondaryAttackTick;
				SavedSecondary.m_Tick = Frame.m_Tick;
				CNetObj_DDNetCharacter SavedExtended{};
				CNetObj_DDNetCharacter *pExtended = nullptr;
				if(Frame.m_PreSecondaryHasDDNetState)
				{
					SavedExtended = Frame.m_PreSecondaryDDNetCharacter;
					pExtended = &SavedExtended;
				}
				if(Frame.m_PreSecondaryWeapon >= WEAPON_HAMMER && Frame.m_PreSecondaryWeapon < NUM_WEAPONS)
					SavedSecondary.m_AmmoCount = Frame.m_aPreSecondaryWeaponAmmo[Frame.m_PreSecondaryWeapon];
				CCharacter *pSecondary = m_MacroPracticeWorld.GetCharacterById(SecondaryClientId);
				if(!pSecondary)
				{
					pSecondary = new CCharacter(&m_MacroPracticeWorld, SecondaryClientId, &SavedSecondary, pExtended);
					if(!pSecondary)
						return false;
					m_MacroPracticeWorld.InsertEntity(pSecondary);
				}
				else
					pSecondary->Read(&SavedSecondary, pExtended, false);
				pSecondary->SetCoreWorld(&m_MacroPracticeWorld);
				CCharacterCore SecondaryCore = pSecondary->GetCore();
				if(Frame.m_HasPreSecondaryCore)
					SecondaryCore.Read(&Frame.m_PreSecondaryCore);
				SecondaryCore.m_Pos = Frame.m_PreSecondaryPosition;
				SecondaryCore.m_Vel = Frame.m_PreSecondaryVelocity;
				if(Frame.m_PreSecondaryHasDDNetState)
					for(int Weapon = 0; Weapon < NUM_WEAPONS; ++Weapon)
						SecondaryCore.m_aWeapons[Weapon].m_Ammo = Frame.m_aPreSecondaryWeaponAmmo[Weapon];
				pSecondary->SetNinjaDurationOverrideTicks(0);
				pSecondary->SetCore(SecondaryCore);
				pSecondary->m_Pos = SecondaryCore.m_Pos;
				pSecondary->m_PrevPos = SecondaryCore.m_Pos;
				pSecondary->m_PrevPrevPos = SecondaryCore.m_Pos;
				pSecondary->SetActiveWeapon(ResolveMacroActiveWeapon(SecondaryCore, Frame.m_PreSecondaryWeapon));
				pSecondary->SetAttackTick(Frame.m_PreSecondaryAttackTick);
				if(Frame.m_HasReloadTimerState)
					pSecondary->SetReloadTimer(Frame.m_PreSecondaryReloadTimer);
				pSecondary->m_FreezeTime = Frame.m_PreSecondaryFreezeTime;
				pSecondary->m_FrozenLastTick = Frame.m_PreSecondaryFrozenLastTick != 0;
				const int SecondaryTuneZone = m_MacroPracticeWorld.m_WorldConfig.m_UseTuneZones ?
					pSecondary->Collision()->IsTune(pSecondary->Collision()->GetMapIndex(SecondaryCore.m_Pos)) : 0;
				pSecondary->SetTuneZone(SecondaryTuneZone);
				if(pExtended)
					pSecondary->SetTuneZoneOverride(pExtended->m_TuneZoneOverride);
				const int PracticeTeam = m_MacroPracticeWorld.Teams()->Team(PrimaryClientId);
				m_MacroPracticeWorld.Teams()->Team(SecondaryClientId, PracticeTeam);
				pSecondary->m_GameTeam = PracticeTeam;
				CNetObj_PlayerInput SecondaryInput{};
				SecondaryInput.m_PlayerFlags = PLAYERFLAG_PLAYING;
				SecondaryInput.m_TargetX = pExtended && pExtended->m_TargetX != 0 ? pExtended->m_TargetX : 1;
				SecondaryInput.m_TargetY = pExtended ? pExtended->m_TargetY : 0;
				SecondaryInput.m_Hook = SecondaryCore.m_HookState != HOOK_IDLE &&
					SecondaryCore.m_HookState != HOOK_RETRACTED;
				pSecondary->SetInput(&SecondaryInput);
				pSecondary->m_IsLocal = false;
				pSecondary->m_IsMacroPracticeParked = false;
				m_aMacroPracticeSnapshotInitialized[SecondaryClientId] = true;
			}
		}

		m_MacroPracticeTick = Frame.m_Tick;
	}

	const int RebuiltOtherLocalId = GameClient()->m_aLocalIds[0] == m_MacroPracticeLocalId ?
		GameClient()->m_aLocalIds[1] : GameClient()->m_aLocalIds[0];
	if(RebuiltOtherLocalId >= 0 && RebuiltOtherLocalId != m_MacroPracticeLocalId &&
		!m_MacroPracticeWorld.GetCharacterById(RebuiltOtherLocalId))
		EnsureMacroPracticeCharacter(RebuiltOtherLocalId);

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
	// Seeking restores a timeline, not a held physical key. Release fire and
	// weapon-switch edges on both local tees so a rewound shot cannot repeat.
	CNetObj_PlayerInput RestoredPrimaryInput{};
	CNetObj_PlayerInput RestoredSecondaryInput{};
	RestoredPrimaryInput.m_PlayerFlags = PLAYERFLAG_PLAYING;
	RestoredPrimaryInput.m_TargetX = 1;
	RestoredSecondaryInput.m_PlayerFlags = PLAYERFLAG_PLAYING;
	RestoredSecondaryInput.m_TargetX = 1;
	if(CCharacter *pPrimary = m_MacroPracticeWorld.GetCharacterById(m_MacroPracticeLocalId))
	{
		RestoredPrimaryInput = pPrimary->GetInput();
		NeutralizeMacroSeekWeaponEdges(RestoredPrimaryInput);
		pPrimary->SetInput(&RestoredPrimaryInput);
		pPrimary->ResetInputState(&RestoredPrimaryInput);
	}
	const int OtherLocalId = GameClient()->m_aLocalIds[0] == m_MacroPracticeLocalId ?
		GameClient()->m_aLocalIds[1] : GameClient()->m_aLocalIds[0];
	if(CCharacter *pSecondary = m_MacroPracticeWorld.GetCharacterById(OtherLocalId))
	{
		RestoredSecondaryInput = pSecondary->GetInput();
		NeutralizeMacroSeekWeaponEdges(RestoredSecondaryInput);
		pSecondary->SetInput(&RestoredSecondaryInput);
		pSecondary->ResetInputState(&RestoredSecondaryInput);
		pSecondary->m_IsLocal = false;
		pSecondary->m_IsMacroPracticeParked = false;
	}
	m_MacroPracticeInput = RestoredPrimaryInput;
	m_MacroPracticeDummyInput = RestoredSecondaryInput;
	m_MacroPracticeFireCounter = RestoredPrimaryInput.m_Fire & INPUT_STATE_MASK;
	m_MacroPracticeFirePressed = false;
	m_MacroPracticeNextWeaponPressed = false;
	m_MacroPracticePrevWeaponPressed = false;
	m_MacroPracticeDirectionLeft = RestoredPrimaryInput.m_Direction < 0;
	m_MacroPracticeDirectionRight = RestoredPrimaryInput.m_Direction > 0;
	m_MacroPracticePendingFireTransitions = 0;
	m_MacroPracticePendingNextWeaponTransitions = 0;
	m_MacroPracticePendingPrevWeaponTransitions = 0;
	RebuildMacroPracticeHookLinks();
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
	// A target is selected only after the user explicitly starts the picker.
	// Consume the click so it cannot also fire or trigger another gameplay action.
	if(m_FenbotTargetPicking && Event.m_Key == KEY_MOUSE_1 &&
		(Event.m_Flags & IInput::FLAG_PRESS) && !(Event.m_Flags & IInput::FLAG_REPEAT))
	{
		if(Client()->State() != IClient::STATE_ONLINE ||
			GameClient()->m_Menus.IsActive() || GameClient()->m_Chat.IsActive())
			return false;

		CCollision *pCollision = Collision();
		const vec2 Cursor = CursorWorldPos();
		const int Index = pCollision ? pCollision->GetPureMapIndex(Cursor) : -1;
		if(!pCollision || pCollision->GetWidth() <= 0 || pCollision->GetHeight() <= 0 || Index < 0)
		{
			GameClient()->Echo("Fenbot: нажми на точку внутри карты.");
			return true;
		}

		const int Width = pCollision->GetWidth();
		m_FenbotRequestedGoal = vec2(
			(Index % Width) * 32.0f + 16.0f,
			(Index / Width) * 32.0f + 16.0f);
		m_FenbotRequestedGoalValid = true;
		m_FenbotTargetPicking = false;
		m_FenbotPlanner.Clear();
		GameClient()->Echo("Fenbot: точка назначения выбрана. Теперь построй маршрут.");
		return true;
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
		// The pickup message does not contain an exact count. Its normal
		// finite-ammo pickup reserve is 10 until a snapshot for this weapon
		// replaces the hint with the authoritative amount.
		const int PickupWeapon = std::clamp(pMsg->m_Weapon, 0, NUM_WEAPONS - 1);
		m_aAmmoCount[PickupWeapon] = 10;
		m_aAmmoCountKnown[PickupWeapon] = false;

		// The detached FP tee does not receive the server's weapon-pickup
		// snapshot. Apply the pickup reserve to its own inventory immediately,
		// otherwise GiveWeapon's normal -1 sentinel would look like infinite ammo.
		if(m_MacroPracticeActive && !m_MacroPlaying &&
			PickupWeapon >= WEAPON_GUN && PickupWeapon < WEAPON_NINJA &&
			!m_MacroPracticeWorld.m_WorldConfig.m_InfiniteAmmo)
		{
			if(CCharacter *pPracticeCharacter = m_MacroPracticeWorld.GetCharacterById(m_MacroPracticeLocalId))
			{
				CCharacterCore PracticeCore = pPracticeCharacter->GetCore();
				PracticeCore.m_aWeapons[PickupWeapon].m_Got = true;
				PracticeCore.m_aWeapons[PickupWeapon].m_Ammo = 10;
				pPracticeCharacter->SetCore(PracticeCore);
			}
		}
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
		if(m_AutoTripleflyBindActive || FlyTripleflyHookPhaseActive())
		{
			m_TripleflyFlightActive = false;
			m_TripleflyNextHookTick = -1;
			m_TripleflyHookStartTick = -1;
			m_TripleflyHookEndTick = -1;
			m_aTripleflyTargetFound[Dummy] = false;
			m_aTripleflyTargetClientId[Dummy] = -1;
			m_aTripleflyTargetLastSeenTick[Dummy] = -1;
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
	const int HookerTick = PracticeActive ? m_MacroPracticeWorld.GameTick() : Client()->GameTick(!Dummy);

	const bool TripleflyMode = m_AutoTripleflyBindActive || FlyTripleflyHookPhaseActive();

	if(TripleflyMode)
	{
		const int PreviousTargetClientId = m_aTripleflyTargetClientId[Dummy];
		const vec2 PreviousTargetAim((float)m_aTripleflyAimX[Dummy], (float)m_aTripleflyAimY[Dummy]);
		m_aTripleflyTargetFound[Dummy] = false;
		m_aTripleflyTargetClientId[Dummy] = -1;
		m_aTripleflyAimX[Dummy] = 1;
		m_aTripleflyAimY[Dummy] = 0;

		const float SpeedX = std::abs(LocalVel.x);
		const float SpeedY = std::abs(LocalVel.y);
		const float FlightSpeed = length(LocalVel);

		// Use the direction of the manually-started flight to set exact tick windows.
		// 25 ticks at 50 Hz is the requested half-second upward hook.
		const bool MovingUp = LocalVel.y < -std::max(2.0f, SpeedX * 0.65f);
		const bool MovingDown = LocalVel.y > std::max(2.0f, SpeedX * 0.65f);
		const bool MovingSideways = !MovingUp && !MovingDown &&
			SpeedX > std::max(2.0f, SpeedY * 1.25f);
		float PreferredTargetDistance = 144.0f;
		if(FlyTripleflyHookPhaseActive())
		{
			m_TripleflyHookDuration = SERVER_TICK_SPEED / 2;
			m_TripleflyHookGap = 5;
		}
		else if(MovingUp)
		{
			m_TripleflyHookDuration = 25;
			m_TripleflyHookGap = 2;
		}
		else if(MovingSideways)
		{
			// Short corrections keep the third tee in a narrow, lower height band.
			m_TripleflyHookDuration = 10;
			m_TripleflyHookGap = 5;
			PreferredTargetDistance = 152.0f;
		}
		else if(MovingDown)
		{
			// While descending, hook briefly and less often to preserve separation.
			m_TripleflyHookDuration = 5;
			m_TripleflyHookGap = 10;
			PreferredTargetDistance = 176.0f;
		}
		else
		{
			m_TripleflyHookDuration = 8;
			m_TripleflyHookGap = 5;
			PreferredTargetDistance = 152.0f;
		}

		const int ThreatTick = PracticeActive ? HookerTick : Client()->GameTick(Dummy);
		// Detect the tee that is actually striking the driver: it must be below
		// the driver, close enough to hammer, holding hammer, recently attacking,
		// and facing the driver. The attacking tee is never selected as hook target.
		int AttackerId = -1;
		vec2 AttackerPosition{};
		float BestAttackerScore = std::numeric_limits<float>::max();
		for(int CandidateId = 0; CandidateId < MAX_CLIENTS; ++CandidateId)
		{
			if(CandidateId == LocalId || CandidateId == DummyId ||
				!GameClient()->m_Snap.m_aCharacters[CandidateId].m_Active ||
				GameClient()->IsOtherTeam(CandidateId) ||
				GameClient()->m_aClients[CandidateId].m_Solo)
				continue;

			const CCharacter *pPracticeCandidate = PracticeActive ?
				m_MacroPracticeWorld.GetCharacterById(CandidateId) : nullptr;
			if(PracticeActive && !pPracticeCandidate)
				continue;
			const CCharacterCore &CandidateCore = pPracticeCandidate ? *pPracticeCandidate->Core() :
				GameClient()->m_aClients[CandidateId].m_Predicted;
			const int CandidateWeapon = pPracticeCandidate ? pPracticeCandidate->GetActiveWeapon() :
				GameClient()->m_Snap.m_aCharacters[CandidateId].m_Cur.m_Weapon;
			const int CandidateAttackTick = pPracticeCandidate ? pPracticeCandidate->GetAttackTick() :
				GameClient()->m_Snap.m_aCharacters[CandidateId].m_Cur.m_AttackTick;
			const int AttackAge = ThreatTick - CandidateAttackTick;
			const vec2 CandidateToDriver = LocalPos - CandidateCore.m_Pos;
			const float ThreatDistance = length(CandidateToDriver);
			// Network character angle is stored in 1/256 radians. Reading it
			// from the predicted core also works for remote tees whose private
			// input target vector is not available to the client.
			const float CandidateAimAngle = CandidateCore.m_Angle / 256.0f;
			const vec2 CandidateAim(std::cos(CandidateAimAngle), std::sin(CandidateAimAngle));
			if(CandidateWeapon != WEAPON_HAMMER || AttackAge < 0 || AttackAge > 3 ||
				ThreatDistance > 68.0f || CandidateCore.m_Pos.y < LocalPos.y - 8.0f ||
				length(CandidateAim) < 1.0f)
				continue;
			const float FacingDriver = dot(normalize(CandidateAim), normalize(CandidateToDriver));
			if(FacingDriver < 0.55f)
				continue;
			const float ThreatScore = ThreatDistance + AttackAge * 18.0f + (1.0f - FacingDriver) * 24.0f;
			if(ThreatScore < BestAttackerScore)
			{
				BestAttackerScore = ThreatScore;
				AttackerId = CandidateId;
				AttackerPosition = CandidateCore.m_Pos;
			}
		}

		if(!m_TripleflyFlightActive && FlightSpeed >= 5.0f && !Collision()->IsOnGround(LocalPos, 14.0f))
		{
			// Start hook-only assistance after the player manually begins flight.
			m_TripleflyFlightActive = true;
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
		const float HookRange = std::max(1.0f, (float)HookerCore.m_Tuning.m_HookLength);
		const float Range = HookRange + CCharacterCore::PhysicalSize();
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
			const float RelativeHeight = TargetPos.y - LocalPos.y; // positive is below
			// Never hook the hammering tee itself. Height is a preference, not a
			// hard filter: on uneven maps the third tee may be level with the driver.
			if(ClientId == AttackerId)
				continue;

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
				if(length(ClosestPoint - LocalPos) < CCharacterCore::PhysicalSize() + 4.0f)
					continue;
			}

			vec2 CollisionPos;
			vec2 BeforeCollision;
			if(Collision()->IntersectLineTeleHook(HookerPos, TargetPos, &CollisionPos, &BeforeCollision) != 0)
				continue;

			// Prefer the target distance and height appropriate for the current flight direction.
			const float DistanceError = std::sqrt(DistanceSquared) - PreferredTargetDistance;
			float Score = DistanceError * DistanceError;
			const float PreferredLowerY = AttackerId >= 0 ? AttackerPosition.y + 24.0f :
				std::max(LocalPos.y, HookerPos.y) + 12.0f;
			if(TargetPos.y < PreferredLowerY)
			{
				const float HeightShortfall = PreferredLowerY - TargetPos.y;
				Score += HeightShortfall * HeightShortfall * 0.55f;
			}
			if(MovingUp && RelativeHeight < 24.0f)
			{
				const float HeightShortfall = 24.0f - RelativeHeight;
				Score += HeightShortfall * HeightShortfall * 0.35f;
			}
			if(MovingUp)
			{
				Score *= 0.55f;
				if(RelativeHeight > 256.0f)
				{
					const float TooFarBelow = RelativeHeight - 256.0f;
					Score += TooFarBelow * TooFarBelow * 0.5f;
				}
			}
			else if(MovingSideways)
			{
				const float HeightError = RelativeHeight - 24.0f;
				Score += HeightError * HeightError * 0.65f;
				if(RelativeHeight < -64.0f)
					Score += 12000.0f + (-64.0f - RelativeHeight) * 160.0f;
				else if(RelativeHeight > 144.0f)
					Score += 12000.0f + (RelativeHeight - 144.0f) * 120.0f;
			}
			else if(MovingDown)
			{
				const float HeightError = RelativeHeight - 24.0f;
				Score += HeightError * HeightError * 0.15f;
			}
			if(AttackerId >= 0)
			{
				const float HorizontalOffset = std::abs(TargetPos.x - AttackerPosition.x);
				const float BelowDistance = TargetPos.y - AttackerPosition.y;
				Score += HorizontalOffset * HorizontalOffset * 0.18f;
				Score += std::abs(BelowDistance - 112.0f) * 1.5f;
			}
			if(FlightSpeed > 2.0f)
			{
				const float AlongFlight = dot(normalize(Delta), normalize(LocalVel));
				Score *= 1.0f - 0.20f * AlongFlight;
			}
			if(ClientId == PreviousTargetClientId)
				Score *= 0.78f;
			if(Score >= BestScore)
				continue;

			const float HookSpeed = std::max(1.0f, (float)HookerCore.m_Tuning.m_HookFireSpeed);
			const float FlightTicks = std::clamp(std::sqrt(DistanceSquared) / HookSpeed, 1.0f, 6.0f);
			vec2 Lead = (TargetCore.m_Vel - HookerVel) * FlightTicks;
			if(MovingUp)
				Lead.y = std::clamp(Lead.y, -16.0f, 48.0f);
			else if(MovingSideways)
				Lead.y = std::clamp(Lead.y, -20.0f, 20.0f);
			else if(MovingDown)
				Lead.y = std::clamp(Lead.y, -12.0f, 12.0f);
			const float LeadLength = length(Lead);
			if(LeadLength > 96.0f)
				Lead *= 96.0f / LeadLength;

			vec2 FinalAim = Delta + Lead;
			const float FinalAimLength = length(FinalAim);
			if(FinalAimLength > HookRange)
				FinalAim *= HookRange / FinalAimLength;
			// Validate the velocity lead, not only the current target position.
			// A moving tee may lead around a wall even when its current position
			// is visible; fall back to the exact unobstructed target in that case.
			if(length(FinalAim) < 1.0f ||
				Collision()->IntersectLineTeleHook(HookerPos, HookerPos + FinalAim, &CollisionPos, &BeforeCollision) != 0)
				FinalAim = Delta;

			BestScore = Score;
			BestClientId = ClientId;
			BestAim = FinalAim;
		}

		const bool FreshTargetFound = BestClientId >= 0;
		if(!FreshTargetFound && PreviousTargetClientId >= 0 && PreviousTargetClientId < MAX_CLIENTS &&
			m_aTripleflyTargetLastSeenTick[Dummy] >= 0 && HookerTick >= m_aTripleflyTargetLastSeenTick[Dummy] &&
			HookerTick - m_aTripleflyTargetLastSeenTick[Dummy] <= 4)
		{
			const CCharacter *pPreviousPracticeTarget = PracticeActive ?
				m_MacroPracticeWorld.GetCharacterById(PreviousTargetClientId) : nullptr;
			const bool PreviousTargetAvailable = PracticeActive ? pPreviousPracticeTarget != nullptr :
				GameClient()->m_Snap.m_aCharacters[PreviousTargetClientId].m_Active;
			if(PreviousTargetAvailable && !GameClient()->IsOtherTeam(PreviousTargetClientId) &&
				!GameClient()->m_aClients[PreviousTargetClientId].m_Solo &&
				!GameClient()->m_aClients[PreviousTargetClientId].m_HookHitDisabled)
			{
				BestClientId = PreviousTargetClientId;
				BestAim = PreviousTargetAim;
				const CCharacterCore *pPreviousCore = pPreviousPracticeTarget ? pPreviousPracticeTarget->Core() :
					&GameClient()->m_aClients[PreviousTargetClientId].m_Predicted;
				const vec2 CurrentDelta = pPreviousCore->m_Pos - HookerPos;
				if(length(CurrentDelta) >= 1.0f)
					BestAim = CurrentDelta;
				const float AimLength = length(BestAim);
				if(AimLength > HookRange)
					BestAim *= HookRange / AimLength;
			}
		}

		m_aTripleflyTargetFound[Dummy] = BestClientId >= 0;
		m_aTripleflyTargetClientId[Dummy] = BestClientId;
		m_aTripleflyAimX[Dummy] = round_to_int(BestAim.x);
		m_aTripleflyAimY[Dummy] = round_to_int(BestAim.y);
		if(FreshTargetFound)
			m_aTripleflyTargetLastSeenTick[Dummy] = HookerTick;

		if(!m_aTripleflyTargetFound[Dummy])
		{
			m_aTripleflyTargetLastSeenTick[Dummy] = -1;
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
			m_TripleflyNextHookTick = HookerTick + m_TripleflyHookDuration + m_TripleflyHookGap;
		}
		else if(m_TripleflyHookStartTick >= 0 && HookerTick >= m_TripleflyHookStartTick &&
			HookerTick < m_TripleflyHookEndTick)
		{
			// Re-evaluate both the active window and its next retry while the tee
			// changes direction. A turn down can end the current hook earlier and
			// defer the next one immediately instead of waiting for the old timer.
			m_TripleflyHookEndTick = m_TripleflyHookStartTick + m_TripleflyHookDuration;
			m_TripleflyNextHookTick = m_TripleflyHookStartTick +
				m_TripleflyHookDuration + m_TripleflyHookGap;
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

	const bool FlyOwnsPassive = m_FlyBindActive && Connection != g_Config.m_ClDummy;
	const bool FlyTargetsDriver = FlyOwnsPassive && !m_FlyTripleflyHitConfirmed;
	if(FlyTargetsDriver)
		m_aAutoHammerFlyOwned[Connection] = true;
	const bool WasOwned = m_aAutoHammerOwned[Connection];
	auto ReleaseOwnedInput = [&]() {
		if(!WasOwned)
		{
			if(FlyTargetsDriver)
			{
				const CNetObj_PlayerInput &DriverInput = m_aInputData[1 - Connection];
				Input.m_TargetX = DriverInput.m_TargetX;
				Input.m_TargetY = DriverInput.m_TargetY;
				if(Input.m_TargetX == 0 && Input.m_TargetY == 0)
					Input.m_TargetX = 1;
				if(Input.m_Fire & 1)
					++Input.m_Fire;
				Input.m_Fire &= INPUT_STATE_MASK;
				GameClient()->m_DummyFire = 0;
			}
			m_aAutoHammerOwned[Connection] = false;
			m_aAutoHammerForcedWeapon[Connection] = false;
			m_aAutoHammerPreviousWeapon[Connection] = -1;
			m_aAutoHammerFlyOwned[Connection] = false;
			return FlyTargetsDriver;
		}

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

		if(m_aAutoHammerFlyOwned[Connection])
		{
			// When Fly temporarily loses the driver tee, never leave its last
			// hammer target frozen in the dummy packet. Track the driver's current
			// cursor again while releasing the helper's fire/weapon ownership.
			const CNetObj_PlayerInput &DriverInput = m_aInputData[1 - Connection];
			Input.m_TargetX = DriverInput.m_TargetX;
			Input.m_TargetY = DriverInput.m_TargetY;
			if(Input.m_TargetX == 0 && Input.m_TargetY == 0)
				Input.m_TargetX = 1;
		}
		else if(Input.m_TargetX == round_to_int(m_aAutoHammerLastAim[Connection].x) &&
			Input.m_TargetY == round_to_int(m_aAutoHammerLastAim[Connection].y))
		{
			Input.m_TargetX = round_to_int(m_aAutoHammerPreviousAim[Connection].x);
			Input.m_TargetY = round_to_int(m_aAutoHammerPreviousAim[Connection].y);
			if(Input.m_TargetX == 0 && Input.m_TargetY == 0)
				Input.m_TargetX = 1;
		}

		m_aAutoHammerOwned[Connection] = false;
		m_aAutoHammerFlyOwned[Connection] = false;
		m_aAutoHammerForcedWeapon[Connection] = false;
		m_aAutoHammerPreviousWeapon[Connection] = -1;
		return true;
	};

	// Triplefly is hook-only. Never let any AutoHammer path attack either local tee.
	if(m_AutoTripleflyBindActive)
		return ReleaseOwnedInput();

	if(FlyOwnsPassive && m_FlyTripleflyHitConfirmed)
		return ReleaseOwnedInput();

	// +fly owns only the passive tee. Leave the controlled primary tee's
	// weapon, target and fire input untouched while the bind is held.
	if(m_FlyBindActive && Connection == g_Config.m_ClDummy)
		return ReleaseOwnedInput();

	if((!g_Config.m_ClAutoHammer && !g_Config.m_ClAutoHammerLegit && !m_AutoHammerBindActive && !m_FlyBindActive) ||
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
	const bool LegitHammer = !m_FlyBindActive && g_Config.m_ClAutoHammerLegit != 0;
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
	if(g_Config.m_ClAutoHammerDummyTarget || FlyTargetsDriver)
	{
		// Prefer the other local tee when the dummy-target option is enabled.
		const int DummyTargetId = GameClient()->m_aLocalIds[1 - Connection];
		if(DummyTargetId >= 0 && DummyTargetId < MAX_CLIENTS &&
			DummyTargetId != ClientId && (FlyTargetsDriver || pShooter->CanCollide(DummyTargetId)))
		{
			CCharacter *pDummyTarget = World.GetCharacterById(DummyTargetId);
			if(pDummyTarget && (FlyTargetsDriver || distance(ShooterPosition, pDummyTarget->Core()->m_Pos) <= MaxDistance) &&
				IsInLegitHammerFov(pDummyTarget))
				pTarget = pDummyTarget;
		}
	}

	// In fly mode the active local tee is the only valid target. Normal
	// auto-hammer keeps its existing fallback to eligible remote characters.
	if(!pTarget && !FlyTargetsDriver)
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

	// DDNet searches for hammer targets around the forward-shifted hit origin,
	// not in a symmetric circle around the tee. Match FindEntities exactly:
	// |target - (tee + aim * radius * 0.75)| < radius * 0.5 + targetRadius.
	const vec2 AimDirection = normalize(vec2((float)Input.m_TargetX, (float)Input.m_TargetY));
	const float ShooterRadius = pShooter->GetProximityRadius();
	const vec2 HammerSearchOrigin = ShooterPosition + AimDirection * ShooterRadius * 0.75f;
	const float HammerSearchRadius = ShooterRadius * 0.5f + pTarget->GetProximityRadius();
	const bool TargetInHammerRange = distance(HammerSearchOrigin, pTarget->Core()->m_Pos) < HammerSearchRadius;
	const bool TargetCanBeHit = pShooter->CanCollide(pTarget->GetCid());

	if(FlyTargetsDriver && (!TargetInHammerRange || !TargetCanBeHit))
	{
		// Do not switch weapons or keep the last target aim while the tees are
		// outside the server's real hammer search circle. Release the previous
		// helper-owned fire/weapon state, then restore the live driver cursor.
		const bool Released = ReleaseOwnedInput();
		const CNetObj_PlayerInput &DriverInput = m_aInputData[1 - Connection];
		Input.m_TargetX = DriverInput.m_TargetX;
		Input.m_TargetY = DriverInput.m_TargetY;
		if(Input.m_TargetX == 0 && Input.m_TargetY == 0)
			Input.m_TargetX = 1;
		return Released;
	}

	if(pShooter->GetActiveWeapon() != WEAPON_HAMMER)
	{
		if(m_aAutoHammerPreviousWeapon[Connection] != WEAPON_HAMMER)
			m_aAutoHammerForcedWeapon[Connection] = true;
		Input.m_WantedWeapon = WEAPON_HAMMER + 1;
		// Do not carry a copied fire edge through the weapon switch. Fly must
		// create a fresh press only after the server's real hit-area check passes.
		if((FlyTargetsDriver || !m_aAutoHammerPreviousFire[Connection]) && (Input.m_Fire & 1))
			Input.m_Fire = (Input.m_Fire + 1) & INPUT_STATE_MASK;
	}
	else
	{
		const bool ShouldFire = pShooter->GetReloadTimer() <= 0 &&
			(!FlyTargetsDriver || (TargetInHammerRange && TargetCanBeHit));
		if(ShouldFire && !(Input.m_Fire & 1))
			Input.m_Fire = (Input.m_Fire + 1) & INPUT_STATE_MASK;
		else if(!ShouldFire && (Input.m_Fire & 1))
			Input.m_Fire = (Input.m_Fire + 1) & INPUT_STATE_MASK;
	}

	return true;
}

bool CControls::ShouldSuppressDummyHammerHit() const
{
	if(m_MacroPlaying || m_MacroPlaybackLive || m_MacroPracticeActive || m_AutoTripleflyBindActive || m_FlyBindActive)
		return false;
	// The native DDNet dummy-hammer bind has priority when enabled. Do not
	// let the proximity guard clear its fire counter, even if the optional
	// auto-hammer-to-dummy mode is also configured.
	if(g_Config.m_ClDummyHammer)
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
	UpdateLandingPrediction();
	if(m_pMacroDownloadRequest && m_pMacroDownloadRequest->Done())
	{
		std::shared_ptr<IHttpRequest> pRequest = std::move(m_pMacroDownloadRequest);
		bool Saved = false;
		if(pRequest->State() == EHttpState::DONE && pRequest->StatusCode() == 200)
		{
			unsigned char *pData = nullptr;
			size_t DataLength = 0;
			pRequest->Result(&pData, &DataLength);
			if(pData && DataLength >= 20 && DataLength <= 64ULL * 1024 * 1024)
			{
				static constexpr char MACRO_TEXT_MAGIC[] = "VORT-MACRO-TEXT 1\n";
				const bool IsTextMacro = DataLength >= sizeof(MACRO_TEXT_MAGIC) - 1 &&
					DataLength <= 1024 * 1024 &&
					mem_comp(pData, MACRO_TEXT_MAGIC, sizeof(MACRO_TEXT_MAGIC) - 1) == 0;
				uint32_t Magic = 0, Version = 0, Count = 0;
				mem_copy(&Magic, pData, sizeof(Magic));
				mem_copy(&Version, pData + sizeof(Magic), sizeof(Version));
				mem_copy(&Count, pData + sizeof(Magic) + sizeof(Version), sizeof(Count));
				const bool IsBinaryMacro = Magic == MACRO_FILE_MAGIC && Version >= 9 &&
					Version <= MACRO_FILE_VERSION && Count > 0 && Count <= 500000;
				if(IsTextMacro || IsBinaryMacro)
				{
					char aDownloadsDirectory[IO_MAX_PATH_LENGTH];
					char aDestination[IO_MAX_PATH_LENGTH];
					if(GetMacroDownloadsDirectory(aDownloadsDirectory, sizeof(aDownloadsDirectory)))
					{
						str_format(aDestination, sizeof(aDestination), "%s/%s.dmacro", aDownloadsDirectory, m_aMacroDownloadName);
						IOHANDLE File = io_open(aDestination, IOFLAG_WRITE);
						if(File)
						{
							Saved = io_write(File, pData, DataLength) == DataLength;
							io_close(File);
							if(!Saved)
								(void)fs_remove(aDestination);
						}
					}
				}
			}
		}
		m_aMacroDownloadName[0] = '\0';
		if(Saved)
			GameClient()->Echo("Макрос скачан в папку Downloads. Нажми «Всунуть макрос» и выбери его в списке.");
		else
			GameClient()->Echo("Не удалось скачать макрос: проверь название и наличие файла в public-macros на GitHub.");
	}

	// A key-up callback can be swallowed while the menu or chat captures input.
	if(GameClient()->m_Chat.IsActive() || GameClient()->m_Menus.IsActive())
	{
		m_AutoHookBindActive = false;
		m_AutoHammerBindActive = false;
		m_AutoUnfreezeBindActive = false;
		// Focus can swallow the +fly key-up. Run the same ownership cleanup as
		// an ordinary bind release; do not rewrite the independent user setting.
		if(m_FlyBindActive)
			ConFlyDisable(nullptr, this);
		// UI focus may swallow the key-up event. A held bind is momentary;
		// the menu toggle remains active independently.
		if(m_AutoTripleflyBindHeld)
		{
			m_AutoTripleflyBindHeld = false;
			SetAutoTriplefly(m_AutoTripleflyToggleActive);
		}
	}

	auto ShotResultCallback = [](void *pUser, int OwnerId, int Weapon, int StartTick, bool Hit, vec2 Position) {
		static_cast<CControls *>(pUser)->OnMacroTrajectoryShotResolved(OwnerId, Weapon, StartTick, Hit, Position);
	};
	GameClient()->m_PredictedWorld.SetMacroTrajectoryShotCallback(this, ShotResultCallback);
	m_MacroPracticeWorld.SetMacroTrajectoryShotCallback(this, ShotResultCallback);
	auto PredictedHammerHitCallback = [](void *pUser, int OwnerId, int TargetId, int Tick) {
		static_cast<CControls *>(pUser)->OnPredictedHammerHit(OwnerId, TargetId, Tick);
	};
	GameClient()->m_PredictedWorld.SetPredictedHammerHitCallback(this, PredictedHammerHitCallback);
	m_MacroPracticeWorld.SetPredictedHammerHitCallback(this, PredictedHammerHitCallback);

	

	if(m_FenbotPlaybackActive && m_MacroPlaying && m_MacroPlaybackLive)
	{
		const int Connection = std::clamp(m_MacroPlaybackDummy, 0, NUM_DUMMIES - 1);
		const int ClientId = GameClient()->m_aLocalIds[Connection];
		CCharacter *pCharacter = ClientId >= 0 ? GameClient()->m_PredictedWorld.GetCharacterById(ClientId) : nullptr;
		const bool FreezeTimerActive = pCharacter && (pCharacter->m_FreezeTime > 0 || pCharacter->m_FrozenLastTick);
		const bool DeepOrLiveFrozen = pCharacter && (pCharacter->Core()->m_DeepFrozen || pCharacter->Core()->m_LiveFrozen);
		const SMacroFrame *pNextFenbotFrame = m_MacroPlaybackIndex < m_vMacroFrames.size() ?
			&m_vMacroFrames[m_MacroPlaybackIndex] : nullptr;
		const bool ExpectedFrozen = pNextFenbotFrame &&
			(pNextFenbotFrame->m_PreFreezeTime > 0 || pNextFenbotFrame->m_PreFrozenLastTick);
		const bool Frozen = DeepOrLiveFrozen || (FreezeTimerActive && !ExpectedFrozen);
		if(!pCharacter || Frozen)
		{
			const size_t SafeFrameCount = std::min(m_MacroPlaybackIndex, m_FenbotPlanner.MainRoute().size());
			m_FenbotPlanner.TruncateMainRoute(SafeFrameCount);
			m_MacroDisplayedTick = (int)SafeFrameCount;
			// Keep the observed, safely reached prefix. Recovery will build a new
			// route from the live position instead of snapping the line to a segment
			// checkpoint that may be only a few pixels behind.
			m_FenbotAutoContinue = false;
			m_FenbotRecoveryPending = false;
			StopMacroRecording();
			m_FenbotPlaybackActive = false;
			m_FenbotRecoveryPending = Frozen && pCharacter && !DeepOrLiveFrozen;
			if(Frozen)
				GameClient()->Echo("Fenbot: неожиданный фриз. Макро остановлено; строю безопасный выход с текущей позиции.");
			else
				GameClient()->Echo("Fenbot: персонаж недоступен. Линия оставлена до последнего безопасного тика.");
		}
	}

	UpdateFenbotSearch();

	// Record actual tee positions for the complete cyan route, not just during search.
	if(m_FenbotPlaybackActive || m_FenbotPlanner.Searching())
	{
		const int Connection = std::clamp(m_FenbotConnection, 0, NUM_DUMMIES - 1);
		const int ClientId = GameClient()->m_aLocalIds[Connection];
		CCharacter *pCharacter = ClientId >= 0 ? GameClient()->m_PredictedWorld.GetCharacterById(ClientId) : nullptr;
		if(pCharacter)
		{
			const bool Frozen = pCharacter->m_FreezeTime > 0 || pCharacter->m_FrozenLastTick || pCharacter->Core()->m_DeepFrozen || pCharacter->Core()->m_LiveFrozen;
			if(!Frozen)
			{
				const vec2 Position = pCharacter->Core()->m_Pos;
				if(m_vFenbotObservedPath.empty() || distance(m_vFenbotObservedPath.back(), Position) >= 2.0f)
				{
					m_vFenbotObservedPath.push_back(Position);
					if(m_vFenbotObservedPath.size() >= 16384)
					{
						std::vector<vec2> vCompactedPath;
						vCompactedPath.reserve((m_vFenbotObservedPath.size() + 1) / 2);
						for(size_t Index = 0; Index < m_vFenbotObservedPath.size(); Index += 2)
							vCompactedPath.push_back(m_vFenbotObservedPath[Index]);
						m_vFenbotObservedPath.swap(vCompactedPath);
						m_FenbotSegmentStartPathSize = (m_FenbotSegmentStartPathSize + 1) / 2;
					}
				}
			}
		}
	}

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
		m_MacroPracticePendingNextWeaponTransitions = 0;
		m_MacroPracticePendingPrevWeaponTransitions = 0;
		m_MacroPracticeNextWeaponPressed = false;
		m_MacroPracticePrevWeaponPressed = false;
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
		1, 3 * (int)SERVER_TICK_SPEED);
	m_MacroPracticeWorld.SetGameTickSpeed(SERVER_TICK_SPEED);
	m_MacroPracticeAccumulator += (int64_t)TickDelta * PracticeRate;

	int Steps = 0;
	const int MaxStepsPerUpdate = 3 * SERVER_TICK_SPEED;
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
				StepDummyInput.m_PlayerFlags = PLAYERFLAG_PLAYING;
				StepDummyInput.m_Direction = 0;
				StepDummyInput.m_Jump = 0;
				StepDummyInput.m_Hook = 0;

				vec2 Aim(m_aTripleflyAimX[Dummy], m_aTripleflyAimY[Dummy]);
				if(!m_aTripleflyTargetFound[Dummy] || length(Aim) < 1.0f)
					Aim = pPracticeDriver->Core()->m_Pos - pPracticeDummy->Core()->m_Pos;
				if(length(Aim) < 1.0f)
					Aim = vec2(1.0f, 0.0f);

				StepDummyInput.m_TargetX = round_to_int(Aim.x);
				StepDummyInput.m_TargetY = round_to_int(Aim.y);
				StepDummyInput.m_WantedWeapon = 0;
				StepDummyInput.m_Hook = m_aTripleflyTargetFound[Dummy] && TripleflyHookActive();
				if(StepDummyInput.m_Fire & 1)
					++StepDummyInput.m_Fire;
				StepDummyInput.m_Fire &= INPUT_STATE_MASK;
				m_MacroPracticeDummyInput.m_TargetX = StepDummyInput.m_TargetX;
				m_MacroPracticeDummyInput.m_TargetY = StepDummyInput.m_TargetY;
				m_MacroPracticeDummyInput.m_Hook = StepDummyInput.m_Hook;
				m_MacroPracticeDummyInput.m_Fire = StepDummyInput.m_Fire;
				m_MacroPracticeDummyInput.m_WantedWeapon = StepDummyInput.m_WantedWeapon;
			}
		}
		else if(m_AutoTripleflyBindActive)
		{
			StepDummyInput.m_PlayerFlags = PLAYERFLAG_PLAYING;
			StepDummyInput.m_TargetX = m_aTripleflyAimX[Dummy] == 0 && m_aTripleflyAimY[Dummy] == 0 ? 1 : m_aTripleflyAimX[Dummy];
			StepDummyInput.m_TargetY = m_aTripleflyAimY[Dummy];
			StepDummyInput.m_Direction = 0;
			if(m_MacroPracticeDummyInput.m_Fire & 1)
				++m_MacroPracticeDummyInput.m_Fire;
			m_MacroPracticeDummyInput.m_Fire &= INPUT_STATE_MASK;
			StepDummyInput.m_Fire = m_MacroPracticeDummyInput.m_Fire;
			StepDummyInput.m_WantedWeapon = 0;
			StepDummyInput.m_Hook = m_aTripleflyTargetFound[Dummy] && TripleflyHookActive();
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

		SimulateMacroPracticeTick(PracticeInput, StepDummyInput, true);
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
		// A recorded tee swap changes which server tick clock drives the next
		// input. Finish this physics tick, then let the next update re-anchor
		// timing and rebuild inputs for the newly selected connection.
		if(g_Config.m_ClDummy != Dummy)
			break;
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
		if((g_Config.m_ClDummyCopyMoves || m_FlyBindActive) && !m_MacroPlaybackLive)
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

				if(ProtectDummyTarget || m_FlyBindActive || m_AutoTripleflyBindActive)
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

			if(m_FlyBindActive && !m_FlyTripleflyHitConfirmed)
				pDummyInput->m_Hook = 0;
			m_aInputData[!g_Config.m_ClDummy] = *pDummyInput;
		}

		if(g_Config.m_ClDummyControl && !m_MacroPlaybackLive && !m_FlyBindActive && !m_AutoTripleflyBindActive)
		{
			CNetObj_PlayerInput *pDummyInput = &GameClient()->m_DummyInput;
			pDummyInput->m_Jump = g_Config.m_ClDummyJump;

			if(ProtectDummyTarget || m_FlyBindActive || m_AutoTripleflyBindActive)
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
		if(m_AutoTripleflyBindActive || FlyTripleflyHookPhaseActive())
		{
			CNetObj_PlayerInput *pDummyInput = &GameClient()->m_DummyInput;
			// AutoTriplefly is hook-only. It must not inherit the player's
			// fire edge or a pending weapon switch, even when copy moves is off.
			if(pDummyInput->m_Fire & 1)
				++pDummyInput->m_Fire;
			pDummyInput->m_Fire &= INPUT_STATE_MASK;
			pDummyInput->m_WantedWeapon = 0;
			GameClient()->m_DummyFire = 0;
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
		if(!LiveMacroOwnsInput)
		{
			ApplyCatchUnderFall(g_Config.m_ClDummy, m_aInputData[g_Config.m_ClDummy]);
			ApplyAimTrackshot(g_Config.m_ClDummy, m_aInputData[g_Config.m_ClDummy]);
		}
		else
			m_aShotAimPreviousFire[g_Config.m_ClDummy] = (InputToSend.m_Fire & 1) != 0;

		InputToSend = m_aInputData[g_Config.m_ClDummy];
		if(!LiveMacroOwnsInput)
		{
			// Automatic helpers remain available during normal play and practice,
			// but cannot hijack a live macro's recorded weapon or shot timing.
			const bool LaserUnfreezeOwnsInput = ApplyLaserUnfreezeInput(g_Config.m_ClDummy, InputToSend, false, &GameClient()->m_DummyInput);
			if(!LaserUnfreezeOwnsInput)
				ApplyAutoHammerInput(g_Config.m_ClDummy, InputToSend);
			m_aInputData[g_Config.m_ClDummy].m_Fire = InputToSend.m_Fire;
			m_aInputData[g_Config.m_ClDummy].m_WantedWeapon = InputToSend.m_WantedWeapon;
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
			if(m_MacroPlaybackLastInputSendTick < 0 || CurrentMacroTick < m_MacroPlaybackLastInputSendTick)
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
					const int MacroSendRate = std::clamp(m_MacroPlaybackRate, 1, (int)SERVER_TICK_SPEED); // Live server physics is limited to 50 ticks/s.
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

	// Send a neutral release packet before the first frame of every run.
	if(m_MacroPlaybackLive && m_MacroPlaying && m_MacroPlaybackStartPending &&
		Client()->State() == IClient::STATE_ONLINE &&
		((!GameClient()->m_Chat.IsActive() && !GameClient()->m_Menus.IsActive()) ||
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
			if(!ValidateFenbotPlaybackFrame(m_MacroStartFrameIndex))
				return;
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
		if((GameClient()->m_Chat.IsActive() || GameClient()->m_Menus.IsActive()) &&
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
					if(m_FenbotPlaybackActive)
						StopFenbot();
					else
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
						(int64_t)TickDelta * std::clamp(m_MacroPlaybackRate, 1, (int)SERVER_TICK_SPEED); // One authoritative server physics tick per predicted tick.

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
							if(g_Config.m_ClMacroLoop && !m_vMacroFrames.empty())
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
								// Finish through the same cleanup path as a manual stop.
								m_MacroPlaying = false;
								GameClient()->Echo("Макрос завершён. Управление возвращено в обычный DDNet.");
								StopMacroRecording();
							}
						}

						if(m_MacroPlaying && m_MacroPlaybackLive && m_MacroPlaybackIndex < m_vMacroFrames.size())
						{
							const int FrameIndex = (int)m_MacroPlaybackIndex;
							if(!ValidateFenbotPlaybackFrame(FrameIndex))
								break;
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

	if(GameClient()->m_Snap.m_pLocalCharacter)
	{
		// DDNet only sends the active weapon's exact ammo count in this snapshot.
		const int ActiveWeapon = GameClient()->m_Snap.m_pLocalCharacter->m_Weapon;
		if(ActiveWeapon >= 0 && ActiveWeapon < NUM_WEAPONS)
		{
			m_aAmmoCount[ActiveWeapon] = GameClient()->m_Snap.m_pLocalCharacter->m_AmmoCount;
			m_aAmmoCountKnown[ActiveWeapon] = true;
		}
	}

	if(g_Config.m_ClAutoswitchWeaponsOutOfAmmo && !GameClient()->m_GameInfo.m_UnlimitedAmmo && GameClient()->m_Snap.m_pLocalCharacter)
	{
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
	if(g_Config.m_ClFenbotGoalMode == 0)
		m_FenbotTargetPicking = false;
}

void CControls::UpdateLandingPrediction()
{
	if(!g_Config.m_ClLandingPrediction ||
		(Client()->State() != IClient::STATE_ONLINE && Client()->State() != IClient::STATE_DEMOPLAYBACK))
	{
		m_LandingNeutralPathCount = 0;
		m_LandingDirectionalPathCount = 0;
		m_LandingPredictionTick = -1;
		return;
	}

	const int Dummy = std::clamp(g_Config.m_ClDummy, 0, NUM_DUMMIES - 1);
	CGameWorld &SourceWorld = m_MacroPracticeActive ? m_MacroPracticeWorld : GameClient()->m_PredictedWorld;
	const int ClientId = m_MacroPracticeActive ? m_MacroPracticeLocalId : GameClient()->m_aLocalIds[Dummy];
	CCharacter *pCharacter = SourceWorld.GetCharacterById(ClientId);
	if(!pCharacter || !SourceWorld.Collision() || ClientId < 0 || ClientId >= MAX_CLIENTS)
	{
		m_LandingNeutralPathCount = 0;
		m_LandingDirectionalPathCount = 0;
		m_LandingPredictionTick = -1;
		return;
	}

	const CCharacterCore CurrentCore = *pCharacter->Core();
	const CNetObj_PlayerInput CurrentInput = m_MacroPracticeActive ? m_MacroPracticeInput : m_aInputData[Dummy];
	const int Direction = CurrentInput.m_Direction;
	const vec2 Aim((float)CurrentInput.m_TargetX, (float)CurrentInput.m_TargetY);
	const int CurrentTick = SourceWorld.GameTick();
	const bool InputChanged = m_LandingPredictionDirection != Direction ||
		m_LandingPredictionHook != CurrentInput.m_Hook ||
		distance(m_LandingPredictionAim, Aim) > 8.0f;
	const bool PhysicsDrifted = distance(m_LandingPredictionOrigin, CurrentCore.m_Pos) > 24.0f ||
		distance(m_LandingPredictionVelocity, CurrentCore.m_Vel) > 8.0f;
	const bool TickRefreshDue = m_LandingPredictionTick < 0 || CurrentTick < m_LandingPredictionTick ||
		CurrentTick - m_LandingPredictionTick >= 5;
	// Two switch-aware forecasts run at 10 Hz. Significant movement or input
	// changes refresh immediately; sub-pixel motion is interpolated by the game.
	if(!InputChanged && !PhysicsDrifted && !TickRefreshDue)
		return;

	m_LandingPredictionTick = CurrentTick;
	m_LandingPredictionDirection = Direction;
	m_LandingPredictionHook = CurrentInput.m_Hook;
	m_LandingPredictionAim = Aim;
	m_LandingPredictionOrigin = CurrentCore.m_Pos;
	m_LandingPredictionVelocity = CurrentCore.m_Vel;
	m_LandingNeutralPathCount = 0;
	m_LandingDirectionalPathCount = 0;

	const int Team = pCharacter->Team();
	const bool DoDeferredTick = !SourceWorld.m_WorldConfig.m_NoWeakHookAndBounce;

	auto SimulateLanding = [&](int HorizontalInput, vec2 *pPath, int *pPathCount) {
		// Isolate the tee and its dragger entities. This lets movement-tile
		// prediction mutate switch states without touching the live world.
		CGameWorld PredictionWorld;
		// CCollision owns the switch-door collision grid. Reuse a private grid
		// per thread so a forecast can open/close doors without mutating the
		// live map's collision data.
		static thread_local CCollision s_LandingCollision;
		static thread_local const CLayers *s_pLandingLayers = nullptr;
		static thread_local const CTile *s_pLandingGameLayer = nullptr;
		static thread_local const CTile *s_pLandingFrontLayer = nullptr;
		static thread_local const CSwitchTile *s_pLandingSwitchLayer = nullptr;
		const CLayers *pSourceLayers = SourceWorld.Collision()->Layers();
		if(s_pLandingLayers != pSourceLayers ||
			s_pLandingGameLayer != SourceWorld.Collision()->GameLayer() ||
			s_pLandingFrontLayer != SourceWorld.Collision()->FrontLayer() ||
			s_pLandingSwitchLayer != SourceWorld.Collision()->SwitchLayer())
		{
			s_LandingCollision.Init(const_cast<CLayers *>(pSourceLayers));
			s_pLandingLayers = pSourceLayers;
			s_pLandingGameLayer = SourceWorld.Collision()->GameLayer();
			s_pLandingFrontLayer = SourceWorld.Collision()->FrontLayer();
			s_pLandingSwitchLayer = SourceWorld.Collision()->SwitchLayer();
		}
		static thread_local std::vector<std::pair<CEntity *, CEntity *>> s_vSourceChildren;
		auto &vSourceChildren = s_vSourceChildren;
		vSourceChildren.clear();
		for(int Type = 0; Type < CGameWorld::NUM_ENTTYPES; ++Type)
			for(CEntity *pEntity = SourceWorld.FindFirst(Type); pEntity; pEntity = pEntity->TypeNext())
				vSourceChildren.emplace_back(pEntity, pEntity->m_pChild);
		CGameWorld *pOriginalSourceChild = SourceWorld.m_pChild;
		SourceWorld.m_pChild = nullptr;
		PredictionWorld.CopyWorld(&SourceWorld, ClientId, false, -1, ClientId, true);
		SourceWorld.m_pChild = pOriginalSourceChild;
		for(const auto &Entry : vSourceChildren)
			Entry.first->m_pChild = Entry.second;
		PredictionWorld.m_pParent = nullptr;
		PredictionWorld.m_pChild = nullptr;
		PredictionWorld.SetCollision(&s_LandingCollision);
		for(int Type = 0; Type < CGameWorld::NUM_ENTTYPES; ++Type)
			for(CEntity *pEntity = PredictionWorld.FindFirst(Type); pEntity; pEntity = pEntity->TypeNext())
			{
				pEntity->m_pParent = nullptr;
				pEntity->m_pChild = nullptr;
			}

		PredictionWorld.m_IsMacroPracticeWorld = true;
		PredictionWorld.m_WorldConfig.m_PredictTiles = true;
		PredictionWorld.m_MacroPracticeSwitchesEnabled = true;
		PredictionWorld.m_MacroPracticeSwitchesDummyOnly = false;
		PredictionWorld.m_MacroPracticeSwitchAllowedClientId = ClientId;
		PredictionWorld.ResetDoorCollision();
		CCharacter *pPredictionCharacter = PredictionWorld.GetCharacterById(ClientId);
		if(!pPredictionCharacter || !PredictionWorld.Collision())
		{
			*pPathCount = 0;
			return;
		}

		// CopyWorld initially binds character cores to the source collision.
		// Rebind after installing the private door grid so switches affect only
		// this forecast's physics.
		pPredictionCharacter->SetCoreWorld(&PredictionWorld);
		CCharacterCore PredictionCore = *pPredictionCharacter->Core();
		PredictionCore.SetCoreWorld(&PredictionWorld.m_Core, PredictionWorld.Collision(), PredictionWorld.Teams());
		PredictionWorld.m_Core.m_apCharacters[ClientId] = &PredictionCore;
		int MoveRestrictions = pPredictionCharacter->GetMoveRestrictions();
		int TuneZone = pPredictionCharacter->GetPureTuneZone();
		struct SLandingDragger
		{
			CDragger *m_pDragger;
			vec2 m_Position;
			vec2 m_Core;
		};
		static thread_local std::vector<SLandingDragger> s_vLandingDraggers;
		auto &vLandingDraggers = s_vLandingDraggers;
		vLandingDraggers.clear();
		for(CEntity *pEntity = PredictionWorld.FindFirst(CGameWorld::ENTTYPE_DRAGGER); pEntity; pEntity = pEntity->TypeNext())
		{
			CDragger *pDragger = static_cast<CDragger *>(pEntity);
			if(pDragger->GetTargetId() == ClientId)
				vLandingDraggers.push_back({pDragger, pDragger->GetPosition(), pDragger->GetMoverCore()});
		}
		const int DraggerUpdateInterval = std::max(1, (int)(PredictionWorld.GameTickSpeed() * 0.15f));

		CNetObj_PlayerInput PredictionInput = CurrentInput;
		PredictionInput.m_PlayerFlags = PLAYERFLAG_PLAYING;
		PredictionInput.m_Direction = HorizontalInput;
		// Predict the currently held hook direction, but do not create a new
		// hook press or jump which the player has not requested.
		PredictionInput.m_Jump = 0;
		PredictionCore.m_Input = PredictionInput;

		constexpr int MaxForecastTicks = 120;
		pPath[0] = PredictionCore.m_Pos;
		int Count = 1;
		const bool InitiallyGrounded = PredictionWorld.Collision()->IsOnGround(
			PredictionCore.m_Pos, CCharacterCore::PhysicalSize());
		bool LeftGround = !InitiallyGrounded;
		bool Landed = false;
		if(InitiallyGrounded)
		{
			*pPathCount = Count;
			return;
		}

		auto IsDeathAt = [&](vec2 Position) {
			const int Index = PredictionWorld.Collision()->GetPureMapIndex(Position);
			if(Index < 0)
				return false;
			if(PredictionWorld.Collision()->GetTileIndex(Index) == TILE_DEATH ||
				PredictionWorld.Collision()->GetFrontTileIndex(Index) == TILE_DEATH)
				return true;
			if(PredictionWorld.Collision()->GetSwitchType(Index) == TILE_DEATH)
			{
				const int Number = PredictionWorld.Collision()->GetSwitchNumber(Index);
				if(Number == 0)
					return true;
				if(Number > 0 && Number < (int)PredictionWorld.Switchers().size() &&
					Team >= 0 && Team < NUM_DDRACE_TEAMS &&
					PredictionWorld.Switchers()[Number].m_aStatus[Team])
					return true;
			}
			return false;
		};
		auto IsFrozenAt = [&](vec2 Position) {
			const int Index = PredictionWorld.Collision()->GetPureMapIndex(Position);
			if(Index < 0)
				return false;
			const int Tile = PredictionWorld.Collision()->GetTileIndex(Index);
			const int FrontTile = PredictionWorld.Collision()->GetFrontTileIndex(Index);
			const int SwitchTile = PredictionWorld.Collision()->GetSwitchType(Index);
			auto IsFreezeTile = [](int Type) {
				return Type == TILE_FREEZE || Type == TILE_DFREEZE || Type == TILE_LFREEZE;
			};
			if(IsFreezeTile(Tile) || IsFreezeTile(FrontTile))
				return true;
			if(IsFreezeTile(SwitchTile))
			{
				const int Number = PredictionWorld.Collision()->GetSwitchNumber(Index);
				return Number == 0 || (Number > 0 && Number < (int)PredictionWorld.Switchers().size() &&
					Team >= 0 && Team < NUM_DDRACE_TEAMS && PredictionWorld.Switchers()[Number].m_aStatus[Team]);
			}
			return false;
		};

		for(int Tick = 1; Tick <= MaxForecastTicks; ++Tick)
		{
			// Match the server order: character physics and movement tiles first,
			// then expire timed switch doors for the following game tick.
			++PredictionWorld.m_GameTick;
			if(PredictionWorld.GameTick() % DraggerUpdateInterval == 0)
			{
				for(auto &Dragger : vLandingDraggers)
					Dragger.m_pDragger->AdvancePredictionPosition(Dragger.m_Position, Dragger.m_Core);
			}
			for(auto &Dragger : vLandingDraggers)
				Dragger.m_pDragger->ApplyPredictedForce(ClientId, pPredictionCharacter,
					PredictionCore, Dragger.m_Position, PredictionCore.m_Pos, MoveRestrictions);
			PredictionCore.m_Input = PredictionInput;
			PredictionCore.Tick(true, DoDeferredTick);
			if(!DoDeferredTick)
				PredictionCore.TickDeferred();
			const vec2 PreviousPosition = PredictionCore.m_Pos;
			PredictionCore.Move();
			PredictionCore.Quantize();
			pPredictionCharacter->ApplyPredictedMovementTiles(
				PredictionCore, PreviousPosition, MoveRestrictions, TuneZone, false);

			bool SwitchDoorStateChanged = false;
			for(auto &Switcher : PredictionWorld.Switchers())
			{
				for(int SwitchTeam = 0; SwitchTeam < NUM_DDRACE_TEAMS; ++SwitchTeam)
				{
					if(Switcher.m_aEndTick[SwitchTeam] > PredictionWorld.GameTick())
						continue;
					if(Switcher.m_aType[SwitchTeam] == TILE_SWITCHTIMEDOPEN)
					{
						Switcher.m_aStatus[SwitchTeam] = false;
						Switcher.m_aEndTick[SwitchTeam] = 0;
						Switcher.m_aType[SwitchTeam] = TILE_SWITCHCLOSE;
						SwitchDoorStateChanged = true;
					}
					else if(Switcher.m_aType[SwitchTeam] == TILE_SWITCHTIMEDCLOSE)
					{
						Switcher.m_aStatus[SwitchTeam] = true;
						Switcher.m_aEndTick[SwitchTeam] = 0;
						Switcher.m_aType[SwitchTeam] = TILE_SWITCHOPEN;
						SwitchDoorStateChanged = true;
					}
				}
			}
			if(SwitchDoorStateChanged)
				PredictionWorld.ResetDoorCollision();

			const bool Grounded = PredictionWorld.Collision()->IsOnGround(
				PredictionCore.m_Pos, CCharacterCore::PhysicalSize());
			if(!Grounded)
				LeftGround = true;
			bool CrossedHazard = false;
			const float TravelDistance = distance(PreviousPosition, PredictionCore.m_Pos);
			const int HazardSamples = std::max(1, (int)std::ceil(TravelDistance / 4.0f));
			for(int Sample = 1; Sample <= HazardSamples && !CrossedHazard; ++Sample)
			{
				const vec2 SamplePosition = PreviousPosition +
					(PredictionCore.m_Pos - PreviousPosition) * ((float)Sample / (float)HazardSamples);
				CrossedHazard = IsDeathAt(SamplePosition) || IsFrozenAt(SamplePosition);
			}
			if(CrossedHazard || PredictionCore.m_DeepFrozen || PredictionCore.m_LiveFrozen ||
				pPredictionCharacter->m_FreezeTime > 0)
				break;

			if(LeftGround && (Tick % 2 == 0 || Grounded))
			{
				if(Count < LANDING_PREDICTION_POINTS)
					pPath[Count++] = PredictionCore.m_Pos;
			}
			if(Grounded && LeftGround)
			{
				Landed = true;
				break;
			}
			if(distance(PreviousPosition, PredictionCore.m_Pos) > 28.0f * 8.0f)
				break;
		}
		// Keep only a real landing. A switch-closed door is a valid ground
		// surface because collision was updated after each simulated switch.
		*pPathCount = Landed ? Count : 0;
	};

	SimulateLanding(0, m_aLandingNeutralPath, &m_LandingNeutralPathCount);
	if(Direction != 0)
		SimulateLanding(Direction, m_aLandingDirectionalPath, &m_LandingDirectionalPathCount);
	else
		m_LandingDirectionalPathCount = 0;
}

void CControls::RenderLandingPrediction()
{
	if(!g_Config.m_ClLandingPrediction)
		return;

	// Draw the complete fall forecast, then place its endpoint marker on the
	// top face of the landing block rather than clipping it into the tile.
	static thread_local std::vector<IGraphics::CFreeformItem> s_vLandingPathOutline;
	static thread_local std::vector<IGraphics::CFreeformItem> s_vLandingPathLine;
	static thread_local std::vector<IGraphics::CFreeformItem> s_vLandingOutline;
	static thread_local std::vector<IGraphics::CFreeformItem> s_vLandingRing;
	auto DrawLandingPath = [&](const vec2 *pPath, int PathCount, const ColorRGBA &Color) {
		if(!pPath || PathCount < 2)
			return;
		auto &vOutline = s_vLandingPathOutline;
		auto &vLine = s_vLandingPathLine;
		vOutline.clear();
		vLine.clear();
		vOutline.reserve(PathCount - 1);
		vLine.reserve(PathCount - 1);
		for(int i = 1; i < PathCount; ++i)
		{
			const vec2 From = pPath[i - 1];
			const vec2 To = pPath[i];
			const vec2 Delta = To - From;
			const float SegmentLength = length(Delta);
			if(SegmentLength < 0.1f)
				continue;
			const vec2 Normal(-Delta.y / SegmentLength, Delta.x / SegmentLength);
			const vec2 OuterOffset = Normal * 1.45f;
			const vec2 InnerOffset = Normal * 0.55f;
			vOutline.emplace_back(From + OuterOffset, To + OuterOffset, From - OuterOffset, To - OuterOffset);
			vLine.emplace_back(From + InnerOffset, To + InnerOffset, From - InnerOffset, To - InnerOffset);
		}
		if(vLine.empty())
			return;
		Graphics()->TextureClear();
		Graphics()->QuadsBegin();
		Graphics()->SetColor(0.008f, 0.045f, 0.035f, 0.78f);
		Graphics()->QuadsDrawFreeform(vOutline.data(), (int)vOutline.size());
		Graphics()->SetColor(Color.r, Color.g, Color.b, Color.a);
		Graphics()->QuadsDrawFreeform(vLine.data(), (int)vLine.size());
		Graphics()->QuadsEnd();
		Graphics()->SetColor(1.0f, 1.0f, 1.0f, 1.0f);
	};
	auto DrawLandingMarker = [&](const vec2 *pPath, int PathCount, float RadiusX, float RadiusY, const ColorRGBA &Color) {
		if(!pPath || PathCount <= 0)
			return;
		const vec2 LandingPosition = pPath[PathCount - 1];
		const float FeetY = LandingPosition.y + CCharacterCore::PhysicalSize();
		const float BlockTopY = round_to_int(FeetY / 32.0f) * 32.0f;
		// The ellipse's bottom edge sits one pixel above the actual tile face.
		const vec2 Center(LandingPosition.x, BlockTopY - RadiusY - 1.0f);
		constexpr int Segments = 24;
		auto &vOutline = s_vLandingOutline;
		auto &vRing = s_vLandingRing;
		vOutline.clear();
		vRing.clear();
		vOutline.reserve(Segments);
		vRing.reserve(Segments);

		vec2 Previous(Center.x + RadiusX, Center.y);
		for(int Segment = 1; Segment <= Segments; ++Segment)
		{
			const float Angle = 2.0f * pi * (float)Segment / (float)Segments;
			const vec2 Current = Center + vec2(std::cos(Angle) * RadiusX, std::sin(Angle) * RadiusY);
			const vec2 Delta = Current - Previous;
			const float SegmentLength = length(Delta);
			if(SegmentLength > 0.001f)
			{
				const vec2 Normal(-Delta.y / SegmentLength, Delta.x / SegmentLength);
				const vec2 OuterOffset = Normal * 1.6f;
				const vec2 InnerOffset = Normal * 0.65f;
				vOutline.emplace_back(Previous + OuterOffset, Current + OuterOffset, Previous - OuterOffset, Current - OuterOffset);
				vRing.emplace_back(Previous + InnerOffset, Current + InnerOffset, Previous - InnerOffset, Current - InnerOffset);
			}
			Previous = Current;
		}

		Graphics()->TextureClear();
		Graphics()->QuadsBegin();
		Graphics()->SetColor(0.008f, 0.045f, 0.035f, 0.88f);
		if(!vOutline.empty())
			Graphics()->QuadsDrawFreeform(vOutline.data(), (int)vOutline.size());
		Graphics()->SetColor(Color.r, Color.g, Color.b, Color.a);
		if(!vRing.empty())
			Graphics()->QuadsDrawFreeform(vRing.data(), (int)vRing.size());
		IGraphics::CQuadItem CenterDot(Center.x - 1.35f, Center.y - 1.35f, 2.7f, 2.7f);
		Graphics()->QuadsDrawTL(&CenterDot, 1);
		Graphics()->QuadsEnd();
		Graphics()->SetColor(1.0f, 1.0f, 1.0f, 1.0f);
	};

	// Neutral is drawn first so the brighter current-direction path remains readable.
	if(m_LandingNeutralPathCount > 0)
	{
		DrawLandingPath(m_aLandingNeutralPath, m_LandingNeutralPathCount, ColorRGBA(0.15f, 0.62f, 0.42f, 0.52f));
		DrawLandingMarker(m_aLandingNeutralPath, m_LandingNeutralPathCount, 8.5f, 2.8f, ColorRGBA(0.15f, 0.62f, 0.42f, 0.78f));
	}
	if(m_LandingDirectionalPathCount > 0)
	{
		DrawLandingPath(m_aLandingDirectionalPath, m_LandingDirectionalPathCount, ColorRGBA(0.34f, 0.98f, 0.68f, 0.92f));
		DrawLandingMarker(m_aLandingDirectionalPath, m_LandingDirectionalPathCount, 12.0f, 4.0f, ColorRGBA(0.34f, 0.98f, 0.68f, 0.98f));
	}
}

void CControls::OnRenderBehindPlayers()
{
	if(Client()->State() != IClient::STATE_ONLINE && Client()->State() != IClient::STATE_DEMOPLAYBACK)
		return;
	RenderMacroRoute();
	// Projectile paths stay behind tee sprites; target highlighting is drawn in
	// OnRenderOverlay so the selected tee remains visible through its red frame.
	RenderMacroTrajectory();
	RenderLandingPrediction();
}

void CControls::RenderMacroRoute()
{
	if(!g_Config.m_ClMacroRouteLine || (!m_MacroRecording && !m_MacroPlaying && !m_MacroPlaybackLive) || m_vMacroFrames.size() < 2)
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
		const vec2 From = Previous.m_HasPrecisePhysicsState ? Previous.m_Position :
								      vec2((float)Previous.m_Core.m_X, (float)Previous.m_Core.m_Y);
		const vec2 To = Current.m_HasPrecisePhysicsState ? Current.m_Position :
								   vec2((float)Current.m_Core.m_X, (float)Current.m_Core.m_Y);
		if(Index <= LastPoint)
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
	if(g_Config.m_ClLaserUnfreezePreview || g_Config.m_ClLaserUnfreezeFp || m_AutoUnfreezeBindActive)
	{
		for(int Connection = 0; Connection < NUM_DUMMIES; ++Connection)
		{
			if(!m_aLaserUnfreezePreviewActive[Connection])
				continue;

			const std::vector<vec2> &vPath = m_avLaserUnfreezePreviewPath[Connection];
			static thread_local std::vector<IGraphics::CLineItem> s_vLaserLines;
			auto &vLaserLines = s_vLaserLines;
			vLaserLines.clear();
			vLaserLines.reserve(vPath.size() > 0 ? vPath.size() - 1 : 0);
			for(size_t i = 1; i < vPath.size(); ++i)
				vLaserLines.emplace_back(vPath[i - 1], vPath[i]);

			auto DrawThickSegments = [&](const std::vector<IGraphics::CLineItem> &vLines, const ColorRGBA &Color, float Width) {
				static thread_local std::vector<IGraphics::CFreeformItem> s_vQuads;
				auto &vQuads = s_vQuads;
				vQuads.clear();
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
			// The green fall ribbon follows the same predicted tee path used
			// by the auto-unfreeze solver. This is separate from the saved macro
			// route texture: the original thin movement trail remains unchanged.
			const std::vector<vec2> &vPredictedTeePath = m_avLaserUnfreezePredictedFallPath[Connection];
			static thread_local std::vector<IGraphics::CLineItem> s_vPredictedTeeLines;
			auto &vPredictedTeeLines = s_vPredictedTeeLines;
			vPredictedTeeLines.clear();
			vPredictedTeeLines.reserve(vPredictedTeePath.size() > 0 ? vPredictedTeePath.size() - 1 : 0);
			for(size_t i = 1; i < vPredictedTeePath.size(); ++i)
				vPredictedTeeLines.emplace_back(vPredictedTeePath[i - 1], vPredictedTeePath[i]);
			if(!vPredictedTeeLines.empty())
			{
				DrawThickSegments(vPredictedTeeLines, ColorRGBA(0.012f, 0.075f, 0.060f, 0.86f), 3.2f);
				DrawThickSegments(vPredictedTeeLines, ColorRGBA(0.34f, 0.98f, 0.68f, 0.96f), 1.55f);
			}

			// Green is the simulated laser route, including its bank shots.
			if(!vLaserLines.empty())
			{
				DrawThickSegments(vLaserLines, ColorRGBA(0.012f, 0.075f, 0.060f, 0.86f), 3.2f);
				DrawThickSegments(vLaserLines, ColorRGBA(0.34f, 0.98f, 0.68f, 0.96f), 1.55f);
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

			auto DrawUnfreezePosition = [&](vec2 Center) {
				static thread_local std::vector<IGraphics::CFreeformItem> s_vCircleOutline;
				static thread_local std::vector<IGraphics::CFreeformItem> s_vCircleRing;
				auto &vCircleOutline = s_vCircleOutline;
				auto &vCircleRing = s_vCircleRing;
				constexpr int Segments = 32;
				constexpr float Radius = 9.0f;
				vCircleOutline.clear();
				vCircleRing.clear();
				vCircleOutline.reserve(Segments);
				vCircleRing.reserve(Segments);
				vec2 Previous = Center + vec2(Radius, 0.0f);
				for(int Segment = 1; Segment <= Segments; ++Segment)
				{
					const float Angle = 2.0f * pi * (float)Segment / (float)Segments;
					const vec2 Current = Center + vec2(std::cos(Angle) * Radius, std::sin(Angle) * Radius);
					const vec2 Delta = Current - Previous;
					const float SegmentLength = length(Delta);
					if(SegmentLength > 0.001f)
					{
						const vec2 Normal(-Delta.y / SegmentLength, Delta.x / SegmentLength);
						const vec2 OuterOffset = Normal * 1.65f;
						const vec2 InnerOffset = Normal * 0.65f;
						vCircleOutline.emplace_back(Previous + OuterOffset, Current + OuterOffset, Previous - OuterOffset, Current - OuterOffset);
						vCircleRing.emplace_back(Previous + InnerOffset, Current + InnerOffset, Previous - InnerOffset, Current - InnerOffset);
					}
					Previous = Current;
				}
				Graphics()->TextureClear();
				Graphics()->QuadsBegin();
				Graphics()->SetColor(0.006f, 0.035f, 0.075f, 0.96f);
				if(!vCircleOutline.empty())
					Graphics()->QuadsDrawFreeform(vCircleOutline.data(), (int)vCircleOutline.size());
				Graphics()->SetColor(0.18f, 0.72f, 1.0f, 0.98f);
				if(!vCircleRing.empty())
					Graphics()->QuadsDrawFreeform(vCircleRing.data(), (int)vCircleRing.size());
				IGraphics::CQuadItem CenterDot(Center.x - 1.5f, Center.y - 1.5f, 3.0f, 3.0f);
				Graphics()->QuadsDrawTL(&CenterDot, 1);
				Graphics()->QuadsEnd();
				Graphics()->SetColor(1.0f, 1.0f, 1.0f, 1.0f);
			};

			// Blue cross: laser muzzle. Cyan ring: tee position at the verified
			// unfreeze tick. Pink cross: current hook attachment point.
			if(vPath.size() > 1)
				DrawMarker(vPath.front(), ColorRGBA(0.10f, 0.70f, 1.0f, 0.98f), 7.0f);
			if(!vPath.empty())
				DrawUnfreezePosition(m_aLaserUnfreezePreviewEnd[Connection]);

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
	RenderFenbotRoutes();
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
	{
		const int EffectiveRate = m_MacroPlaybackLive ?
			std::min(m_MacroPlaybackRate, (int)SERVER_TICK_SPEED) : m_MacroPlaybackRate;
		str_format(aTickLabel, sizeof(aTickLabel), "%s  |  ТИК %d / %d  |  %d МАКРО/С  |  %d ФИЗИКА/С",
			m_MacroPlaybackPaused ? "МАКРОС ПАУЗА" : "МАКРОС",
			std::clamp(m_MacroDisplayedTick, 1, (int)m_vMacroFrames.size()),
			(int)m_vMacroFrames.size(), m_MacroPlaybackRate, EffectiveRate);
	}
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
	// The native weapon/ammo/ninja HUD is rendered by CHud from the active world.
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

	// Ammo and ninja duration are drawn by CHud using native DDNet HUD sprites and bars.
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

void CControls::OnPredictedHammerHit(int OwnerId, int TargetId, int Tick)
{
	if(!m_FlyBindActive || m_AutoTripleflyBindActive || m_FlyTripleflyHitConfirmed)
		return;

	const int DriverConnection = std::clamp(g_Config.m_ClDummy, 0, NUM_DUMMIES - 1);
	const int HammerConnection = 1 - DriverConnection;
	const int DriverId = GameClient()->m_aLocalIds[DriverConnection];
	const int HammerId = GameClient()->m_aLocalIds[HammerConnection];
	if(OwnerId != HammerId || TargetId != DriverId || DriverId < 0 || HammerId < 0)
		return;

	// The predicted hammer hit search has already checked its real server range
	// and CanCollide rules. No velocity threshold or guessed time window is
	// needed: this is the exact event that should switch Fly into hook phase.
	m_FlyTripleflyHitConfirmed = true;
	m_FlyTripleflyLastDriverVelocityValid = false;
	m_FlyTripleflyHitCheckUntilTick = -1;
	m_TripleflyFlightActive = false;
	m_TripleflyNextHookTick = Tick;
	m_TripleflyHookStartTick = -1;
	m_TripleflyHookEndTick = -1;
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
	if(!g_Config.m_ClMacroTrajectory && !g_Config.m_ClMacroTrajectoryLine &&
		!g_Config.m_ClMacroTrajectoryTrickshots)
	{
		m_vMacroTrajectory.clear();
		m_vMacroTrajectoryRendered.clear();
		m_vMacroTrajectoryBlendFrom.clear();
		m_MacroTrajectoryBlendStart = 0;
		m_vMacroTrajectoryTrickshotPoints.clear();
		m_vMacroTrajectoryDots.clear();
		m_vMacroTrajectoryDotsOutline.clear();
		m_vMacroTrajectoryShots.clear();
		m_MacroTrajectoryWeapon = -1;
		return;
	}

	const int Dummy = std::clamp(m_MacroPlaybackLive ? m_MacroPlaybackDummy : g_Config.m_ClDummy, 0, NUM_DUMMIES - 1);
	const int ClientId = GameClient()->m_aLocalIds[Dummy];
	CGameWorld *pSourceWorld = m_MacroPracticeActive ? &m_MacroPracticeWorld : &GameClient()->m_PredictedWorld;
	CCharacter *pCharacter = m_MacroPracticeActive ?
					 m_MacroPracticeWorld.GetCharacterById(m_MacroPracticeLocalId) :
					 pSourceWorld->GetCharacterById(ClientId);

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
		m_vMacroTrajectoryRendered.clear();
		m_vMacroTrajectoryBlendFrom.clear();
		m_MacroTrajectoryBlendStart = 0;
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
		const bool WeaponOrTeeChanged = Weapon != m_MacroTrajectoryWeapon ||
					TrajectoryClientId != m_MacroTrajectoryClientId;
		const bool AimOrOriginChanged = distance(Origin, m_MacroTrajectoryLastOrigin) > 1.0f ||
				distance(Direction, m_MacroTrajectoryLastAim) > 0.005f;
		// Refresh the full physics path near the server tick rate. Dense worlds
		// use a lower but still responsive cadence to keep frame time bounded.
		const bool VeryDensePreviewWorld = m_MacroTrajectoryPreviewEntityCount > 300;
		const bool DensePreviewWorld = m_MacroTrajectoryPreviewEntityCount > 120;
		const int64_t RefreshInterval = VeryDensePreviewWorld ? time_freq() / 15 :
			DensePreviewWorld ? time_freq() / 25 : time_freq() / 50;
		const int64_t HeartbeatInterval = VeryDensePreviewWorld ? time_freq() / 8 :
			DensePreviewWorld ? time_freq() / 12 : time_freq() / 20;
		const bool RefreshIntervalElapsed = m_MacroTrajectoryLastUpdate <= 0 ||
					Now - m_MacroTrajectoryLastUpdate >= RefreshInterval;
		const bool WorldHeartbeatElapsed = m_MacroTrajectoryLastUpdate <= 0 ||
					Now - m_MacroTrajectoryLastUpdate >= HeartbeatInterval;
		const bool NeedUpdate = WeaponOrTeeChanged || m_MacroTrajectoryLastUpdate <= 0 ||
					(RefreshIntervalElapsed && AimOrOriginChanged) || WorldHeartbeatElapsed;
		if(NeedUpdate)
		{
			m_vMacroTrajectory.clear();
			m_vMacroTrajectoryRendered.clear();
			m_vMacroTrajectoryBlendFrom.clear();
			m_MacroTrajectoryBlendStart = 0;
			m_vMacroTrajectoryTrickshotPoints.clear();
			m_vMacroTrajectoryDots.clear();
			m_vMacroTrajectoryDotsOutline.clear();
			m_MacroTrajectoryWeapon = Weapon;
			m_MacroTrajectoryClientId = TrajectoryClientId;
			m_MacroTrajectoryLastOrigin = Origin;
			m_MacroTrajectoryLastAim = Direction;
			m_MacroTrajectoryLastUpdate = Now;

			CGameWorld PreviewWorld;
			// Keep capacity between preview updates. On maps with many entities,
			// rebuilding this vector every render refresh used to cause avoidable
			// heap churn in addition to the full world snapshot.
			static thread_local std::vector<std::pair<CEntity *, CEntity *>> s_vOriginalEntityChildren;
			auto &vOriginalEntityChildren = s_vOriginalEntityChildren;
			vOriginalEntityChildren.clear();
			for(int Type = 0; Type < CGameWorld::NUM_ENTTYPES; ++Type)
				for(CEntity *pEntity = pSourceWorld->FindFirst(Type); pEntity; pEntity = pEntity->TypeNext())
					vOriginalEntityChildren.emplace_back(pEntity, pEntity->m_pChild);
			m_MacroTrajectoryPreviewEntityCount = (int)vOriginalEntityChildren.size();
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

	// A compact, flat trajectory ribbon: one quiet outline and one thin mint line.
	// Keep the complete simulated path so the endpoint still matches the predicted collision.
	if(g_Config.m_ClMacroTrajectoryLine && m_vMacroTrajectory.size() >= 2)
	{
		static thread_local std::vector<IGraphics::CFreeformItem> s_vTrajectoryOutline;
		static thread_local std::vector<IGraphics::CFreeformItem> s_vTrajectoryLine;
		auto &vOutline = s_vTrajectoryOutline;
		auto &vLine = s_vTrajectoryLine;
		vOutline.clear();
		vLine.clear();
		const size_t SegmentCount = m_vMacroTrajectory.size() - 1;
		vOutline.reserve(SegmentCount);
		vLine.reserve(SegmentCount);

		constexpr float OutlineWidth = 3.2f;
		constexpr float LineWidth = 1.55f;
		for(size_t i = 1; i < m_vMacroTrajectory.size(); ++i)
		{
			const vec2 From = m_vMacroTrajectory[i - 1];
			const vec2 To = m_vMacroTrajectory[i];
			const vec2 Delta = To - From;
			const float SegmentLength = length(Delta);
			if(SegmentLength < 0.1f)
				continue;

			const vec2 Normal(-Delta.y / SegmentLength, Delta.x / SegmentLength);
			const vec2 OutlineOffset = Normal * (OutlineWidth * 0.5f);
			const vec2 LineOffset = Normal * (LineWidth * 0.5f);
			vOutline.emplace_back(From + OutlineOffset, To + OutlineOffset, From - OutlineOffset, To - OutlineOffset);
			vLine.emplace_back(From + LineOffset, To + LineOffset, From - LineOffset, To - LineOffset);
		}

		if(!vLine.empty())
		{
			Graphics()->TextureClear();
			Graphics()->QuadsBegin();
			Graphics()->SetColor(0.012f, 0.075f, 0.060f, 0.78f);
			Graphics()->QuadsDrawFreeform(vOutline.data(), (int)vOutline.size());
			Graphics()->SetColor(0.34f, 0.98f, 0.68f, 0.96f);
			Graphics()->QuadsDrawFreeform(vLine.data(), (int)vLine.size());
			Graphics()->QuadsEnd();
		}
	}
	// Small crosshairs mark real ricochet points without decorative rings.
	if(g_Config.m_ClMacroTrajectoryTrickshots && !m_vMacroTrajectoryTrickshotPoints.empty())
	{
		static thread_local std::vector<IGraphics::CQuadItem> vBounceOutline;
		static thread_local std::vector<IGraphics::CQuadItem> vBounceMarks;
		vBounceOutline.clear();
		vBounceMarks.clear();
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
			Graphics()->SetColor(0.34f, 0.98f, 0.68f, 1.0f);
			Graphics()->QuadsDrawTL(vBounceMarks.data(), vBounceMarks.size());
		}
		Graphics()->QuadsEnd();
	}

	// Show only a simulated endpoint or a confirmed game-world collision position.
	if(g_Config.m_ClMacroTrajectory && !m_vMacroTrajectoryShots.empty())
	{
		static thread_local std::vector<IGraphics::CQuadItem> vMarkerOutline;
		static thread_local std::vector<IGraphics::CQuadItem> vHitMarkers;
		static thread_local std::vector<IGraphics::CQuadItem> vMissMarkers;
		static thread_local std::vector<IGraphics::CQuadItem> vPendingMarkers;
		vMarkerOutline.clear();
		vHitMarkers.clear();
		vMissMarkers.clear();
		vPendingMarkers.clear();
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
