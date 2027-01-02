/* (c) Magnus Auvinen. See licence.txt in the root of the distribution for more information. */
/* If you are missing that file, acquire a complete release at teeworlds.com.                */
#ifndef GAME_CLIENT_COMPONENTS_CONTROLS_H
#define GAME_CLIENT_COMPONENTS_CONTROLS_H

#include "fenbot/fenbot_planner.h"

#include <engine/client.h>
#include <engine/console.h>
#include <engine/graphics.h>

#include <generated/protocol.h>

#include <game/client/component.h>
#include <game/client/prediction/gameworld.h>
#include <game/collision.h>
#include <game/gamecore.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

class CCharacter;
class IHttpRequest;

struct SLaserUnfreezeSearchCandidate
{
	float m_Score = 0.0f;
	float m_Angle = 0.0f;
};

struct SLaserUnfreezeSearchState
{
	bool m_Active = false;
	int m_Phase = 0;
	int m_CoarseIndex = 0;
	int m_RefineCandidate = 0;
	int m_RefineOffset = 0;
	int m_FineCandidate = 0;
	int m_FineOffset = 0;
	int m_ProbeCandidate = 0;
	int m_ProbeTimeouts = 0;
	int m_AngleTimeouts = 0;
	// At most one bounded cached or full angle-search slice per connection and server tick.
	int m_LastBudgetTick = -1;
	int m_Team = -1;
	uint64_t m_SwitchStateHash = 0;
	int m_SwitchStateHashTick = -1;
	const CCollision *m_pCollision = nullptr;
	bool m_QuickScan = false;
	std::unordered_map<int, unsigned char> m_MTileHazards;
	std::vector<SLaserUnfreezeSearchCandidate> m_vCandidates;
	std::vector<SLaserUnfreezeSearchCandidate> m_vCoarseCandidates;
	std::vector<SLaserUnfreezeSearchCandidate> m_vFineCandidates;
	std::vector<float> m_vProbeAngles;
	std::vector<float> m_vEscapeQuality;
	std::vector<CNetObj_PlayerInput> m_vEscapeInputs;
	std::vector<vec2> m_vBestPath;
	std::vector<vec2> m_vResultPath;
	std::vector<SLaserUnfreezeSearchCandidate> m_vQuickCandidates;
	void ResetSearch()
	{
		m_Active = false;
		m_Phase = 0;
		m_CoarseIndex = 0;
		m_RefineCandidate = 0;
		m_RefineOffset = 0;
		m_FineCandidate = 0;
		m_FineOffset = 0;
		m_ProbeCandidate = 0;
		m_ProbeTimeouts = 0;
		m_AngleTimeouts = 0;
		// Keep m_LastBudgetTick: completing or resetting a scan must not allow
		// a second search slice during the same server tick.
		m_vCandidates.clear();
		m_vCoarseCandidates.clear();
		m_vFineCandidates.clear();
		m_vProbeAngles.clear();
		m_vEscapeQuality.clear();
		m_vEscapeInputs.clear();
		m_vBestPath.clear();
		m_vResultPath.clear();
		m_vQuickCandidates.clear();
	}
	void Reset()
	{
		ResetSearch();
		m_Team = -1;
		m_SwitchStateHash = 0;
		m_SwitchStateHashTick = -1;
		m_pCollision = nullptr;
		m_LastBudgetTick = -1;
		m_MTileHazards.clear();
	}
};

class CControls : public CComponent
{
public:
	float GetMinMouseDistance() const;
	float GetMaxMouseDistance() const;

	enum class EMouseInputType
	{
		ABSOLUTE,
		RELATIVE,
		AUTOMATED,
	};

	bool m_aMouseOnAction[NUM_DUMMIES];
	vec2 m_aMousePos[NUM_DUMMIES];
	vec2 m_aMousePosOnAction[NUM_DUMMIES];
	vec2 m_aTargetPos[NUM_DUMMIES];

	EMouseInputType m_aMouseInputType[NUM_DUMMIES];

	int m_aAmmoCount[NUM_WEAPONS];
	// True only when the server has exposed an exact count for this weapon.
	bool m_aAmmoCountKnown[NUM_WEAPONS]{};

	int64_t m_LastSendTime;
	CNetObj_PlayerInput m_aInputData[NUM_DUMMIES];
	CNetObj_PlayerInput m_aLastData[NUM_DUMMIES];
	int m_aInputDirectionLeft[NUM_DUMMIES];
	int m_aInputDirectionRight[NUM_DUMMIES];
	int m_aShowHookColl[NUM_DUMMIES];

	CControls();
	int Sizeof() const override { return sizeof(*this); }

	void OnReset() override;
	void OnShutdown() override;
	void OnRender() override;
	void OnRenderHookRadius();
	void OnRenderOverlay();
	void RenderMapRouteDrawing();
	void RenderFenbotRoutes();
	bool StartFenbot(bool FreshRun = true);
	void StopFenbot();
	bool BeginFenbotTargetPick();
	void CancelFenbotTargetPick();
	bool ClearFenbotTarget();
	bool SetFenbotGoalMode(int Mode);
	bool FenbotTargetPicking() const { return m_FenbotTargetPicking; }
	bool FenbotHasTarget() const { return m_FenbotRequestedGoalValid; }
	vec2 FenbotTarget() const { return m_FenbotRequestedGoal; }
	bool FenbotCameraTarget(vec2 &Target) const;
	int FenbotExpandedNodes() const { return m_FenbotPlanner.ExpandedNodes(); }
	int FenbotCheckpoints() const { return m_FenbotPlanner.CheckpointCount(); }
	int FenbotBacktracks() const { return m_FenbotPlanner.BacktrackCount(); }
	int FenbotRouteTicks() const { return (int)m_FenbotPlanner.MainRoute().size(); }
	int FenbotSearchElapsedMilliseconds() const { return m_FenbotPlanner.SearchElapsedMilliseconds(); }
	bool FenbotPlaying() const { return m_FenbotPlaybackActive; }
	bool FenbotWaitingRecovery() const { return m_FenbotRecoveryPending; }
	bool FenbotPlaybackPending() const { return m_FenbotPlaybackPending; }
	bool FenbotSearchStartPending() const { return m_FenbotSearchStartPending; }
	bool FenbotGoalCompleted() const { return m_FenbotGoalCompleted; }
	bool SaveFenbotMacro(const char *pName, char *pSavedName = nullptr, unsigned SavedNameSize = 0);
	bool SaveFenbotProgress();
	bool PlayFenbotRoute();
	bool ValidateFenbotPlaybackFrame(int FrameIndex);
	bool FenbotHasRoutes() const { return m_FenbotPlanner.HasRoutes(); }
	bool FenbotSolved() const { return m_FenbotPlanner.Solved(); }
	bool FenbotSearching() const { return m_FenbotPlanner.Searching(); }
	bool FenbotActive() const { return m_FenbotPlanner.Searching() || m_FenbotPlaybackActive || m_FenbotRecoveryPending || m_FenbotAutoContinue || m_FenbotPlaybackPending || m_FenbotSearchStartPending; }
	bool SelectFenbotRoute(int Index) { return m_FenbotPlanner.SelectRoute(Index); }
	int FenbotRouteCount() const { return m_FenbotPlanner.RouteCount(); }
	int FenbotSelectedRoute() const { return m_FenbotPlanner.SelectedRoute(); }
	void UpdateFenbotSearch();
	void OnRenderBehindPlayers();
	void OnUpdate() override;
	void OnMessage(int MsgType, void *pRawMsg) override;
	bool OnCursorMove(float x, float y, IInput::ECursorType CursorType) override;
	void OnConsoleInit() override;
	bool OnInput(const IInput::CEvent &Event) override;
	virtual void OnPlayerDeath();

	int SnapInput(int *pData);
	int SnapInputObserver(int *pData);
	bool ApplyLaserUnfreezeInput(int Connection, CNetObj_PlayerInput &Input, bool PracticeWorld = false, const CNetObj_PlayerInput *pOtherInput = nullptr);
	void ResetLaserUnfreezeCache(int Connection);
	bool ApplyAutoHammerInput(int Connection, CNetObj_PlayerInput &Input);
	void ApplyCatchUnderFall(int Connection, CNetObj_PlayerInput &Input);
	void ApplyAimTrackshot(int Connection, CNetObj_PlayerInput &Input);
	void ClampMousePos();
	void ResetInput(int Dummy);

	bool MacroRecording() const { return m_MacroRecording; }
	bool MacroPlaying() const { return m_MacroPlaying; }
	bool MacroPlaybackLive() const { return m_MacroPlaybackLive; }
	bool MacroPlaybackObserverReleasePending() const { return m_MacroPlaybackObserverReleasePending; }
	bool MacroPlaybackUsesObserver() const;
	bool MacroPaused() const { return m_MacroRecording ? m_MacroRecordingPaused : m_MacroPlaybackPaused; }
	int MacroPosition() const { return m_MacroRecording ? (int)m_vMacroFrames.size() : m_MacroPlaying ? m_MacroDisplayedTick :
													    (int)m_MacroPlaybackIndex; }
	bool SeekMacroBy(int Offset);
	bool RewindMacroRecording();
	void ToggleMacroPause();
	int ImportMacroBinds();
	int MacroFrameCount() const { return (int)m_vMacroFrames.size(); }
	const char *MacroRecordingName() const { return m_aRecordingMacroName; }
	struct SMacroInfo
	{
		char m_aName[96]{};
		char m_aMapName[64]{};
		int m_TickCount = 0;
		int m_DurationMs = 0;
		bool m_Pinned = false;
	};
	struct SMacroRouteBranch
	{
		char m_aName[96]{};
		vec2 m_StartPos{};
		int m_Option = 0;
	};
	void GetMacroList(std::vector<SMacroInfo> &vMacros, const char *pFolder = nullptr);
	bool StartMacroDownload(const char *pName);
	bool MacroDownloadPending() const { return m_pMacroDownloadRequest != nullptr; }
	void GetMacroDownloadFiles(std::vector<std::string> &vFiles);
	bool ImportMacroFromDownloads(const char *pFileName, const char *pMacroName);
	void GetMacroFolders(std::vector<std::string> &vFolders);
	bool CreateMacroFolder(const char *pFolder);
	bool DeleteMacroFolder(const char *pFolder);
	bool IsMacroFolderPinned(const char *pFolder);
	bool ToggleMacroFolderPin(const char *pFolder);
	bool MoveMacroToFolder(const char *pName, const char *pFolder);
	int MoveMacrosToFolder(const std::vector<std::string> &vNames, const char *pFolder);
	bool ToggleMacroPin(const char *pName);
	bool IsMacroPinned(const char *pName);
	void GetMacroRouteBranches(const char *pRootMacro, std::vector<SMacroRouteBranch> &vBranches) const;
	bool AddMacroRouteBranch(const char *pRootMacro, const char *pBranchMacro, int Option);
	bool RemoveMacroRouteBranch(const char *pRootMacro, const char *pBranchMacro);
	bool ContinueMacroRecording(const char *pName);
	bool BeginMacroRangeEdit(const char *pName, int StartTick, int EndTick);
	int MacroSeekStep() const;
	void SetMacroSeekStep(int Step);
	int MacroPlaybackRate() const { return m_MacroPlaybackRate; }
	int MacroPracticeRate() const;
	bool MacroPracticeActive() const { return m_MacroPracticeActive; }
	int MacroPracticeLocalId() const { return m_MacroPracticeLocalId; }
	void SetMacroPracticeEmoticon(int Emoticon)
	{
		if(m_MacroPracticeActive && Emoticon >= 0 && Emoticon < NUM_EMOTICONS)
		{
			m_MacroPracticeEmoticon = Emoticon;
			m_MacroPracticeEmoticonStartTick = m_MacroPracticeTick;
			RecordMacroEvent(0, Emoticon, 0);
		}
	}
	int MacroPracticeEmoticon() const
	{
		if(!m_MacroPracticeActive || m_MacroPracticeEmoticon < 0 || m_MacroPracticeEmoticonStartTick < 0)
			return -1;
		const int Age = m_MacroPracticeTick - m_MacroPracticeEmoticonStartTick;
		const int TickRate = std::clamp(m_MacroPlaying ? m_MacroRecordingRate : MacroPracticeRate(), 1, (int)SERVER_TICK_SPEED);
		return Age >= 0 && Age < 2 * TickRate ? m_MacroPracticeEmoticon : -1;
	}
	int MacroPracticeEmoticonStartTick() const { return m_MacroPracticeEmoticonStartTick; }
	void SetMacroPracticeEyeEmote(int Emote, int DurationSeconds)
	{
		if(!m_MacroPracticeActive || Emote < 0 || Emote > EMOTE_BLINK)
			return;
		m_MacroPracticeEyeEmote = Emote;
		const int SafeDuration = DurationSeconds > 0 ? DurationSeconds : 1;
		const int TickRate = std::clamp(m_MacroRecording ? m_MacroRecordingRate : MacroPracticeRate(), 1, (int)SERVER_TICK_SPEED);
		m_MacroPracticeEyeEmoteEndTick = m_MacroPracticeTick + SafeDuration * TickRate;
		RecordMacroEvent(1, Emote, SafeDuration * 1000);
	}
	int MacroPracticeEyeEmote() const
	{
		return m_MacroPracticeActive && m_MacroPracticeEyeEmote >= 0 &&
				       m_MacroPracticeTick < m_MacroPracticeEyeEmoteEndTick ?
			       m_MacroPracticeEyeEmote :
			       -1;
	}
	vec2 MacroPracticeMarkerAim(int Connection) const
	{
		return Connection >= 0 && Connection < NUM_DUMMIES ? m_aMacroPracticeMarkerAim[Connection] : vec2(1.0f, 0.0f);
	}
	int MacroPracticeTick() const { return m_MacroPracticeTick; }
	vec2 MacroPracticePosition();
	void OnMacroPracticeDummySwap();
	void OnMacroObserverInputSent(const CNetObj_PlayerInput &Input);
	bool TripleflyAssistActive() const { return m_AutoTripleflyBindActive; }
	bool FlyBindActive() const { return m_FlyBindActive; }
	bool FlyTripleflyHookPhaseActive() const { return (m_FlyBindActive || m_AutoTripleflyBindActive) && m_FlyTripleflyHitConfirmed; }
	bool TripleflyAssistToggleActive() const { return m_AutoTripleflyToggleActive; }
	// Menu state persists independently from the momentary keyboard bind.
	void SetTripleflyAssist(bool Enable)
	{
		m_AutoTripleflyToggleActive = Enable;
		SetAutoTriplefly(m_AutoTripleflyToggleActive || m_AutoTripleflyBindHeld);
		if(Enable && !m_AutoTripleflyBindActive && !m_AutoTripleflyBindHeld)
			m_AutoTripleflyToggleActive = false;
	}
	bool TripleflyHookActive() const;
	bool TripleflyHookReleasePending() const { return m_TripleflyHookSent && !TripleflyHookActive(); }
	bool ShouldSuppressDummyHammerHit() const;
	void OnTripleflyHookPacketSent(bool Hooking) { m_TripleflyHookSent = Hooking; }
	CGameWorld *MacroPracticeWorld() { return m_MacroPracticeActive ? &m_MacroPracticeWorld : nullptr; }
	float MacroPracticeTickFraction() const
	{
		return std::clamp((float)m_MacroPracticeAccumulator / (float)SERVER_TICK_SPEED, 0.0f, 1.0f);
	}
	float MacroPracticeRenderIntra() const
	{
		return std::clamp((float)m_MacroPracticeAccumulator / (float)SERVER_TICK_SPEED, 0.0f, 1.0f);
	}
	bool MacroPracticeWaiting() const { return m_MacroPracticeWaiting; }
	void RenderMacroHud();
	void RenderMacroTrajectory();
	void RenderMacroRoute();
	void StopVortDrawStroke();
	void CommitVortDrawStroke();
	void ClearVortDrawings()
	{
		m_vVortDrawSegments.clear();
		m_VortDrawStrokeActive = false;
		m_VortDrawCircleStrokeActive = false;
		m_VortDrawActiveKey = 0;
		m_VortDrawCircleRadius = 0.0f;
		m_vVortDrawCirclePreviewSegments.clear();
	}
	void OnMacroTrajectoryShotResolved(int OwnerId, int Weapon, int StartTick, bool Hit, vec2 Position);
	void OnPredictedHammerHit(int OwnerId, int TargetId, int Tick);
	bool StartMacroPractice();
	void StopMacroPractice();
	void ResetMacroPracticeCharacter();
	bool StartMacroRecording(const char *pName = nullptr);
	void StopMacroRecording(bool RestorePlaybackView = true);
	bool SaveMacro(const char *pName);
	bool ImportMacroFile(const char *pSourcePath, const char *pMacroName);
	bool ExportMacroFile(const char *pMacroName, const char *pDestinationPath) const;
	bool ExportMacroToDownloads(const char *pMacroName) const;
	bool CreateUniqueFenbotMacroName(const char *pBaseName, char *pName, unsigned NameSize) const;
	bool PlayMacro(const char *pName);
	bool DeleteMacro(const char *pName);
	bool RenameMacro(const char *pOldName, const char *pNewName);

private:
	static constexpr uint32_t MACRO_MAX_FILE_FRAMES = 18000;
	static constexpr size_t MAX_VORT_DRAW_SEGMENTS = 8192;
	static constexpr int MAX_VORT_DRAW_SEGMENTS_PER_EVENT = 2048;
	static constexpr size_t MAX_VORT_DRAW_JOIN_TRIANGLES = 16384;

	enum class EMacroFrameMode
	{
		PAUSE = 0,
		STEP = 1,
		RESTORE_PAUSED = 2,
		STOP = 3
	};
	static void ConKeyInputState(IConsole::IResult *pResult, void *pUserData);
	static void ConKeyInputCounter(IConsole::IResult *pResult, void *pUserData);
	static void ConFenbotStart(IConsole::IResult *pResult, void *pUserData);
	static void ConFenbotStop(IConsole::IResult *pResult, void *pUserData);
	static void ConFenbotSave(IConsole::IResult *pResult, void *pUserData);
	static void ConFenbotPlay(IConsole::IResult *pResult, void *pUserData);
	static void ConFenbotChoose(IConsole::IResult *pResult, void *pUserData);
	static void ConFenbotCancel(IConsole::IResult *pResult, void *pUserData);
	static void ConAutoTriplefly(IConsole::IResult *pResult, void *pUserData);
	static void ConAutoTripleflyEnable(IConsole::IResult *pResult, void *pUserData);
	static void ConAutoTripleflyDisable(IConsole::IResult *pResult, void *pUserData);
	static void ConTripleflyEnable(IConsole::IResult *pResult, void *pUserData);
	static void ConTripleflyDisable(IConsole::IResult *pResult, void *pUserData);
	static void ConFlyEnable(IConsole::IResult *pResult, void *pUserData);
	static void ConFlyDisable(IConsole::IResult *pResult, void *pUserData);
	static void ConAutoHammerEnable(IConsole::IResult *pResult, void *pUserData);
	static void ConAutoHammerDisable(IConsole::IResult *pResult, void *pUserData);
	static void ConAutoUnfreezeEnable(IConsole::IResult *pResult, void *pUserData);
	static void ConAutoUnfreezeDisable(IConsole::IResult *pResult, void *pUserData);
	static void ConAutoHookEnable(IConsole::IResult *pResult, void *pUserData);
	static void ConAutoHookDisable(IConsole::IResult *pResult, void *pUserData);
	static void ConToggleAutoHammer(IConsole::IResult *pResult, void *pUserData);
	static void ConToggleAutoUnfreeze(IConsole::IResult *pResult, void *pUserData);
	static void ConToggleAutoHook(IConsole::IResult *pResult, void *pUserData);
	void SetAutoTriplefly(bool Enable);
	static void ConKeyInputSet(IConsole::IResult *pResult, void *pUserData);
	static void ConKeyInputNextPrevWeapon(IConsole::IResult *pResult, void *pUserData);
	static void ConTpToCursor(IConsole::IResult *pResult, void *pUserData);
	static void ConTpDummyToCursor(IConsole::IResult *pResult, void *pUserData);
	vec2 CursorWorldPos() const;
	void TeleportMacroPracticeCharacter(int ClientId, vec2 Pos);

	struct SMacroFrame
	{
		CNetObj_PlayerInput m_Input{};
		CNetObj_CharacterCore m_PreCore{};
		CNetObj_CharacterCore m_Core{};
		CNetObj_Character m_Character{};
		int m_PreWeapon = WEAPON_HAMMER;
		int m_Weapon = WEAPON_HAMMER;
		int m_AttackTick = 0;
		int m_Tick = 0;
		int m_HasCoordinates = 1;
		// Tee controlled in this private-world frame, or -1 in older macros.
		int m_ClientId = -1;
		// Freeze state is separate from CCharacterCore and must be replayed too.
		int m_PreFreezeTime = 0;
		int m_FreezeTime = 0;
		int m_PreFrozenLastTick = 0;
		int m_FrozenLastTick = 0;
		int m_PreAttackTick = 0;
		int m_HasDDNetState = 0;
		CNetObj_DDNetCharacter m_PreDDNetCharacter{};
		int m_aPreWeaponAmmo[NUM_WEAPONS]{};
		int m_aWeaponAmmo[NUM_WEAPONS]{};
		// The second local tee is saved separately so a seek restores both
		// positions, velocities, weapon inventory and freeze state.
		int m_SecondaryHasState = 0;
		int m_SecondaryClientId = -1;
		CNetObj_CharacterCore m_SecondaryCore{};
		int m_SecondaryWeapon = WEAPON_HAMMER;
		int m_SecondaryAttackTick = 0;
		int m_SecondaryFreezeTime = 0;
		int m_SecondaryFrozenLastTick = 0;
		int m_aSecondaryWeaponAmmo[NUM_WEAPONS]{};
		int m_HasWeaponInventoryState = 0;
		int m_aWeaponGot[NUM_WEAPONS]{};
		int m_aSecondaryWeaponGot[NUM_WEAPONS]{};
		// Client-side hook-collision overlay state (the +showhookcoll bind).
		int m_ShowHookColl = 0;
		// Input for the other local tee, needed to restore hook and fly state on rewind.
		CNetObj_PlayerInput m_SecondaryInput{};
		int m_ReservedV14 = 0; // Legacy-reserved slot; new frames store packed secondary Ninja lifetime/move ticks.
		// Exact sub-pixel physics state avoids quantization drift at platform edges.
		int m_HasPrecisePhysicsState = 0;
		vec2 m_PrePosition{};
		vec2 m_PreVelocity{};
		vec2 m_Position{};
		vec2 m_Velocity{};
		int m_PreSecondaryHasState = 0;
		vec2 m_PreSecondaryPosition{};
		vec2 m_PreSecondaryVelocity{};
		vec2 m_SecondaryPosition{};
		vec2 m_SecondaryVelocity{};
		// Full pre-tick snapshot of the second local tee (macro file v20).
		int m_HasPreSecondaryCore = 0;
		int m_PreSecondaryHasDDNetState = 0;
		CNetObj_CharacterCore m_PreSecondaryCore{};
		CNetObj_DDNetCharacter m_PreSecondaryDDNetCharacter{};
		int m_PreSecondaryWeapon = WEAPON_HAMMER;
		int m_PreSecondaryAttackTick = 0;
		int m_PreSecondaryFreezeTime = 0;
		int m_PreSecondaryFrozenLastTick = 0;
		int m_aPreSecondaryWeaponAmmo[NUM_WEAPONS]{};
		// Preserve exact weapon cooldown state across playback and rewind.
		int m_PreReloadTimer = 0;
		int m_ReloadTimer = 0;
		int m_PreSecondaryReloadTimer = 0;
		int m_SecondaryReloadTimer = 0;
		// Indicates that the frame has an exact pre/post weapon cooldown snapshot.
		// Legacy V20 and older frames deliberately keep the previous playback behavior.
		int m_HasReloadTimerState = 0;
	};

	// Version 21 layout: cooldown timers were added, but no per-frame availability flag.
	struct SMacroFrameV21
	{
		CNetObj_PlayerInput m_Input{};
		CNetObj_CharacterCore m_PreCore{};
		CNetObj_CharacterCore m_Core{};
		CNetObj_Character m_Character{};
		int m_PreWeapon = WEAPON_HAMMER;
		int m_Weapon = WEAPON_HAMMER;
		int m_AttackTick = 0;
		int m_Tick = 0;
		int m_HasCoordinates = 1;
		// Tee controlled in this private-world frame, or -1 in older macros.
		int m_ClientId = -1;
		// Freeze state is separate from CCharacterCore and must be replayed too.
		int m_PreFreezeTime = 0;
		int m_FreezeTime = 0;
		int m_PreFrozenLastTick = 0;
		int m_FrozenLastTick = 0;
		int m_PreAttackTick = 0;
		int m_HasDDNetState = 0;
		CNetObj_DDNetCharacter m_PreDDNetCharacter{};
		int m_aPreWeaponAmmo[NUM_WEAPONS]{};
		int m_aWeaponAmmo[NUM_WEAPONS]{};
		// The second local tee is saved separately so a seek restores both
		// positions, velocities, weapon inventory and freeze state.
		int m_SecondaryHasState = 0;
		int m_SecondaryClientId = -1;
		CNetObj_CharacterCore m_SecondaryCore{};
		int m_SecondaryWeapon = WEAPON_HAMMER;
		int m_SecondaryAttackTick = 0;
		int m_SecondaryFreezeTime = 0;
		int m_SecondaryFrozenLastTick = 0;
		int m_aSecondaryWeaponAmmo[NUM_WEAPONS]{};
		int m_HasWeaponInventoryState = 0;
		int m_aWeaponGot[NUM_WEAPONS]{};
		int m_aSecondaryWeaponGot[NUM_WEAPONS]{};
		// Client-side hook-collision overlay state (the +showhookcoll bind).
		int m_ShowHookColl = 0;
		// Input for the other local tee, needed to restore hook and fly state on rewind.
		CNetObj_PlayerInput m_SecondaryInput{};
		int m_ReservedV14 = 0; // Reserved legacy slot; preserve macro file layout.
		// Exact sub-pixel physics state avoids quantization drift at platform edges.
		int m_HasPrecisePhysicsState = 0;
		vec2 m_PrePosition{};
		vec2 m_PreVelocity{};
		vec2 m_Position{};
		vec2 m_Velocity{};
		int m_PreSecondaryHasState = 0;
		vec2 m_PreSecondaryPosition{};
		vec2 m_PreSecondaryVelocity{};
		vec2 m_SecondaryPosition{};
		vec2 m_SecondaryVelocity{};
		// Full pre-tick snapshot of the second local tee (macro file v20).
		int m_HasPreSecondaryCore = 0;
		int m_PreSecondaryHasDDNetState = 0;
		CNetObj_CharacterCore m_PreSecondaryCore{};
		CNetObj_DDNetCharacter m_PreSecondaryDDNetCharacter{};
		int m_PreSecondaryWeapon = WEAPON_HAMMER;
		int m_PreSecondaryAttackTick = 0;
		int m_PreSecondaryFreezeTime = 0;
		int m_PreSecondaryFrozenLastTick = 0;
		int m_aPreSecondaryWeaponAmmo[NUM_WEAPONS]{};
		// Preserve exact weapon cooldown state across playback and rewind.
		int m_PreReloadTimer = 0;
		int m_ReloadTimer = 0;
		int m_PreSecondaryReloadTimer = 0;
		int m_SecondaryReloadTimer = 0;
	};

	// Version 20 layout, preserved byte-for-byte for existing recordings.
	struct SMacroFrameV20
	{
		CNetObj_PlayerInput m_Input{};
		CNetObj_CharacterCore m_PreCore{};
		CNetObj_CharacterCore m_Core{};
		CNetObj_Character m_Character{};
		int m_PreWeapon = WEAPON_HAMMER;
		int m_Weapon = WEAPON_HAMMER;
		int m_AttackTick = 0;
		int m_Tick = 0;
		int m_HasCoordinates = 1;
		// Tee controlled in this private-world frame, or -1 in older macros.
		int m_ClientId = -1;
		// Freeze state is separate from CCharacterCore and must be replayed too.
		int m_PreFreezeTime = 0;
		int m_FreezeTime = 0;
		int m_PreFrozenLastTick = 0;
		int m_FrozenLastTick = 0;
		int m_PreAttackTick = 0;
		int m_HasDDNetState = 0;
		CNetObj_DDNetCharacter m_PreDDNetCharacter{};
		int m_aPreWeaponAmmo[NUM_WEAPONS]{};
		int m_aWeaponAmmo[NUM_WEAPONS]{};
		// The second local tee is saved separately so a seek restores both
		// positions, velocities, weapon inventory and freeze state.
		int m_SecondaryHasState = 0;
		int m_SecondaryClientId = -1;
		CNetObj_CharacterCore m_SecondaryCore{};
		int m_SecondaryWeapon = WEAPON_HAMMER;
		int m_SecondaryAttackTick = 0;
		int m_SecondaryFreezeTime = 0;
		int m_SecondaryFrozenLastTick = 0;
		int m_aSecondaryWeaponAmmo[NUM_WEAPONS]{};
		int m_HasWeaponInventoryState = 0;
		int m_aWeaponGot[NUM_WEAPONS]{};
		int m_aSecondaryWeaponGot[NUM_WEAPONS]{};
		// Client-side hook-collision overlay state (the +showhookcoll bind).
		int m_ShowHookColl = 0;
		// Input for the other local tee, needed to restore hook and fly state on rewind.
		CNetObj_PlayerInput m_SecondaryInput{};
		int m_ReservedV14 = 0; // Reserved legacy slot; preserve macro file layout.
		// Exact sub-pixel physics state avoids quantization drift at platform edges.
		int m_HasPrecisePhysicsState = 0;
		vec2 m_PrePosition{};
		vec2 m_PreVelocity{};
		vec2 m_Position{};
		vec2 m_Velocity{};
		int m_PreSecondaryHasState = 0;
		vec2 m_PreSecondaryPosition{};
		vec2 m_PreSecondaryVelocity{};
		vec2 m_SecondaryPosition{};
		vec2 m_SecondaryVelocity{};
		// Full pre-tick snapshot of the second local tee (macro file v20).
		int m_HasPreSecondaryCore = 0;
		int m_PreSecondaryHasDDNetState = 0;
		CNetObj_CharacterCore m_PreSecondaryCore{};
		CNetObj_DDNetCharacter m_PreSecondaryDDNetCharacter{};
		int m_PreSecondaryWeapon = WEAPON_HAMMER;
		int m_PreSecondaryAttackTick = 0;
		int m_PreSecondaryFreezeTime = 0;
		int m_PreSecondaryFrozenLastTick = 0;
		int m_aPreSecondaryWeaponAmmo[NUM_WEAPONS]{};
	};

	// Version 19 layout. Keep this byte-for-byte stable for existing .dmacro files.
	struct SMacroFrameV19
	{
		CNetObj_PlayerInput m_Input{};
		CNetObj_CharacterCore m_PreCore{};
		CNetObj_CharacterCore m_Core{};
		CNetObj_Character m_Character{};
		int m_PreWeapon = WEAPON_HAMMER;
		int m_Weapon = WEAPON_HAMMER;
		int m_AttackTick = 0;
		int m_Tick = 0;
		int m_HasCoordinates = 1;
		// Tee controlled in this private-world frame, or -1 in older macros.
		int m_ClientId = -1;
		// Freeze state is separate from CCharacterCore and must be replayed too.
		int m_PreFreezeTime = 0;
		int m_FreezeTime = 0;
		int m_PreFrozenLastTick = 0;
		int m_FrozenLastTick = 0;
		int m_PreAttackTick = 0;
		int m_HasDDNetState = 0;
		CNetObj_DDNetCharacter m_PreDDNetCharacter{};
		int m_aPreWeaponAmmo[NUM_WEAPONS]{};
		int m_aWeaponAmmo[NUM_WEAPONS]{};
		// The second local tee is saved separately so a seek restores both
		// positions, velocities, weapon inventory and freeze state.
		int m_SecondaryHasState = 0;
		int m_SecondaryClientId = -1;
		CNetObj_CharacterCore m_SecondaryCore{};
		int m_SecondaryWeapon = WEAPON_HAMMER;
		int m_SecondaryAttackTick = 0;
		int m_SecondaryFreezeTime = 0;
		int m_SecondaryFrozenLastTick = 0;
		int m_aSecondaryWeaponAmmo[NUM_WEAPONS]{};
		int m_HasWeaponInventoryState = 0;
		int m_aWeaponGot[NUM_WEAPONS]{};
		int m_aSecondaryWeaponGot[NUM_WEAPONS]{};
		// Client-side hook-collision overlay state (the +showhookcoll bind).
		int m_ShowHookColl = 0;
		// Input for the other local tee, needed to restore hook and fly state on rewind.
		CNetObj_PlayerInput m_SecondaryInput{};
		int m_ReservedV14 = 0; // Reserved legacy field; retained for version-14 macro file compatibility.
		// Exact sub-pixel physics state avoids quantization drift at platform edges.
		int m_HasPrecisePhysicsState = 0;
		vec2 m_PrePosition{};
		vec2 m_PreVelocity{};
		vec2 m_Position{};
		vec2 m_Velocity{};
		int m_PreSecondaryHasState = 0;
		vec2 m_PreSecondaryPosition{};
		vec2 m_PreSecondaryVelocity{};
		vec2 m_SecondaryPosition{};
		vec2 m_SecondaryVelocity{};
	};

	// Version 18 layout for loading existing .dmacro files.
	struct SMacroFrameV18
	{
		CNetObj_PlayerInput m_Input{};
		CNetObj_CharacterCore m_PreCore{};
		CNetObj_CharacterCore m_Core{};
		CNetObj_Character m_Character{};
		int m_PreWeapon = WEAPON_HAMMER;
		int m_Weapon = WEAPON_HAMMER;
		int m_AttackTick = 0;
		int m_Tick = 0;
		int m_HasCoordinates = 1;
		// Tee controlled in this private-world frame, or -1 in older macros.
		int m_ClientId = -1;
		// Freeze state is separate from CCharacterCore and must be replayed too.
		int m_PreFreezeTime = 0;
		int m_FreezeTime = 0;
		int m_PreFrozenLastTick = 0;
		int m_FrozenLastTick = 0;
		int m_PreAttackTick = 0;
		int m_HasDDNetState = 0;
		CNetObj_DDNetCharacter m_PreDDNetCharacter{};
		int m_aPreWeaponAmmo[NUM_WEAPONS]{};
		int m_aWeaponAmmo[NUM_WEAPONS]{};
		// The second local tee is saved separately so a seek restores both
		// positions, velocities, weapon inventory and freeze state.
		int m_SecondaryHasState = 0;
		int m_SecondaryClientId = -1;
		CNetObj_CharacterCore m_SecondaryCore{};
		int m_SecondaryWeapon = WEAPON_HAMMER;
		int m_SecondaryAttackTick = 0;
		int m_SecondaryFreezeTime = 0;
		int m_SecondaryFrozenLastTick = 0;
		int m_aSecondaryWeaponAmmo[NUM_WEAPONS]{};
		int m_HasWeaponInventoryState = 0;
		int m_aWeaponGot[NUM_WEAPONS]{};
		int m_aSecondaryWeaponGot[NUM_WEAPONS]{};
		// Client-side hook-collision overlay state (the +showhookcoll bind).
		int m_ShowHookColl = 0;
		// Input for the other local tee, needed to restore hook and fly state on rewind.
		CNetObj_PlayerInput m_SecondaryInput{};
		int m_ReservedV14 = 0; // Reserved legacy field; retained for version-14 macro file compatibility.
	};
	// Version 13 frame layout, retained for loading existing macro files.
	struct SMacroFrameV13
	{
		CNetObj_PlayerInput m_Input{};
		CNetObj_CharacterCore m_PreCore{};
		CNetObj_CharacterCore m_Core{};
		CNetObj_Character m_Character{};
		int m_PreWeapon = WEAPON_HAMMER;
		int m_Weapon = WEAPON_HAMMER;
		int m_AttackTick = 0;
		int m_Tick = 0;
		int m_HasCoordinates = 1;
		// Tee controlled in this private-world frame, or -1 in older macros.
		int m_ClientId = -1;
		// Freeze state is separate from CCharacterCore and must be replayed too.
		int m_PreFreezeTime = 0;
		int m_FreezeTime = 0;
		int m_PreFrozenLastTick = 0;
		int m_FrozenLastTick = 0;
		int m_PreAttackTick = 0;
		int m_HasDDNetState = 0;
		CNetObj_DDNetCharacter m_PreDDNetCharacter{};
		int m_aPreWeaponAmmo[NUM_WEAPONS]{};
		int m_aWeaponAmmo[NUM_WEAPONS]{};
		// The second local tee is saved separately so a seek restores both
		// positions, velocities, weapon inventory and freeze state.
		int m_SecondaryHasState = 0;
		int m_SecondaryClientId = -1;
		CNetObj_CharacterCore m_SecondaryCore{};
		int m_SecondaryWeapon = WEAPON_HAMMER;
		int m_SecondaryAttackTick = 0;
		int m_SecondaryFreezeTime = 0;
		int m_SecondaryFrozenLastTick = 0;
		int m_aSecondaryWeaponAmmo[NUM_WEAPONS]{};
		int m_HasWeaponInventoryState = 0;
		int m_aWeaponGot[NUM_WEAPONS]{};
		int m_aSecondaryWeaponGot[NUM_WEAPONS]{};
		// Client-side hook-collision overlay state (the +showhookcoll bind).
		int m_ShowHookColl = 0;
		// Input for the other local tee, needed to restore hook and fly state on rewind.
		CNetObj_PlayerInput m_SecondaryInput{};
	};
	// Version 11 frame layout is kept for loading existing .dmacro files.
	struct SMacroFrameV11
	{
		CNetObj_PlayerInput m_Input{};
		CNetObj_CharacterCore m_PreCore{};
		CNetObj_CharacterCore m_Core{};
		CNetObj_Character m_Character{};
		int m_PreWeapon = WEAPON_HAMMER;
		int m_Weapon = WEAPON_HAMMER;
		int m_AttackTick = 0;
		int m_Tick = 0;
		int m_HasCoordinates = 1;
		// Tee controlled in this private-world frame, or -1 in older macros.
		int m_ClientId = -1;
		// Freeze state is separate from CCharacterCore and must be replayed too.
		int m_PreFreezeTime = 0;
		int m_FreezeTime = 0;
		int m_PreFrozenLastTick = 0;
		int m_FrozenLastTick = 0;
		int m_PreAttackTick = 0;
		int m_HasDDNetState = 0;
		CNetObj_DDNetCharacter m_PreDDNetCharacter{};
		int m_aPreWeaponAmmo[NUM_WEAPONS]{};
		int m_aWeaponAmmo[NUM_WEAPONS]{};
		// The second local tee is saved separately so a seek restores both
		// positions, velocities, weapon inventory and freeze state.
		int m_SecondaryHasState = 0;
		int m_SecondaryClientId = -1;
		CNetObj_CharacterCore m_SecondaryCore{};
		int m_SecondaryWeapon = WEAPON_HAMMER;
		int m_SecondaryAttackTick = 0;
		int m_SecondaryFreezeTime = 0;
		int m_SecondaryFrozenLastTick = 0;
		int m_aSecondaryWeaponAmmo[NUM_WEAPONS]{};
		int m_HasWeaponInventoryState = 0;
		int m_aWeaponGot[NUM_WEAPONS]{};
		int m_aSecondaryWeaponGot[NUM_WEAPONS]{};
		// Client-side hook-collision overlay state (the +showhookcoll bind).
		int m_ShowHookColl = 0;
	};
	// Input samples use the same integer source-tick clock as physics frames.
	struct SMacroInputSample
	{
		uint32_t m_Tick = 0;
		CNetObj_PlayerInput m_Input{};
		int m_ShowHookColl = 0;
	};
	// Event types: 0 = emoticon, 1 = eye emote. Unknown legacy event types are ignored.
	struct SMacroEventSample
	{
		uint32_t m_Tick = 0;
		int m_Connection = 0;
		int m_Type = 0; // 0 = emoticon, 1 = eye emote.
		int m_Value = -1;
		int m_DurationTicks = 0;
	};
	struct SMacroDiagnostic
	{
		uint32_t m_Tick = 0;
		int m_Code = 0; // 1 = input sample cap, 2 = event cap, 3 = playback tick gap.
		int m_Detail = 0;
	};
	// Version 10 frame layout is kept for loading existing .dmacro files.
	struct SMacroFrameV10
	{
		CNetObj_PlayerInput m_Input{};
		CNetObj_CharacterCore m_PreCore{};
		CNetObj_CharacterCore m_Core{};
		CNetObj_Character m_Character{};
		int m_PreWeapon = WEAPON_HAMMER;
		int m_Weapon = WEAPON_HAMMER;
		int m_AttackTick = 0;
		int m_Tick = 0;
		int m_HasCoordinates = 1;
		int m_ClientId = -1;
		int m_PreFreezeTime = 0;
		int m_FreezeTime = 0;
		int m_PreFrozenLastTick = 0;
		int m_FrozenLastTick = 0;
		int m_PreAttackTick = 0;
		int m_HasDDNetState = 0;
		CNetObj_DDNetCharacter m_PreDDNetCharacter{};
		int m_aPreWeaponAmmo[NUM_WEAPONS]{};
		int m_aWeaponAmmo[NUM_WEAPONS]{};
		int m_SecondaryHasState = 0;
		int m_SecondaryClientId = -1;
		CNetObj_CharacterCore m_SecondaryCore{};
		int m_SecondaryWeapon = WEAPON_HAMMER;
		int m_SecondaryAttackTick = 0;
		int m_SecondaryFreezeTime = 0;
		int m_SecondaryFrozenLastTick = 0;
		int m_aSecondaryWeaponAmmo[NUM_WEAPONS]{};
		int m_HasWeaponInventoryState = 0;
		int m_aWeaponGot[NUM_WEAPONS]{};
		int m_aSecondaryWeaponGot[NUM_WEAPONS]{};
	};
	// Version 9 frame layout is kept for loading existing .dmacro files.
	struct SMacroFrameV9
	{
		CNetObj_PlayerInput m_Input{};
		CNetObj_CharacterCore m_PreCore{};
		CNetObj_CharacterCore m_Core{};
		CNetObj_Character m_Character{};
		int m_PreWeapon = WEAPON_HAMMER;
		int m_Weapon = WEAPON_HAMMER;
		int m_AttackTick = 0;
		int m_Tick = 0;
		int m_HasCoordinates = 1;
		int m_ClientId = -1;
		int m_PreFreezeTime = 0;
		int m_FreezeTime = 0;
		int m_PreFrozenLastTick = 0;
		int m_FrozenLastTick = 0;
		int m_PreAttackTick = 0;
		int m_HasDDNetState = 0;
		CNetObj_DDNetCharacter m_PreDDNetCharacter{};
		int m_aPreWeaponAmmo[NUM_WEAPONS]{};
		int m_aWeaponAmmo[NUM_WEAPONS]{};
	};
	struct SMacroFrameV7
	{
		CNetObj_PlayerInput m_Input{};
		CNetObj_CharacterCore m_PreCore{};
		CNetObj_CharacterCore m_Core{};
		CNetObj_Character m_Character{};
		int m_PreWeapon = WEAPON_HAMMER;
		int m_Weapon = WEAPON_HAMMER;
		int m_AttackTick = 0;
		int m_Tick = 0;
		int m_HasCoordinates = 1;
		int m_ClientId = -1;
		int m_PreFreezeTime = 0;
		int m_FreezeTime = 0;
		int m_PreFrozenLastTick = 0;
		int m_FrozenLastTick = 0;
		int m_PreAttackTick = 0;
		int m_HasDDNetState = 0;
		CNetObj_DDNetCharacter m_PreDDNetCharacter{};
	};
	struct SMacroFrameV6
	{
		CNetObj_PlayerInput m_Input{};
		CNetObj_CharacterCore m_PreCore{};
		CNetObj_CharacterCore m_Core{};
		CNetObj_Character m_Character{};
		int m_PreWeapon = WEAPON_HAMMER;
		int m_Weapon = WEAPON_HAMMER;
		int m_AttackTick = 0;
		int m_Tick = 0;
		int m_HasCoordinates = 1;
		int m_ClientId = -1;
		int m_PreFreezeTime = 0;
		int m_FreezeTime = 0;
		int m_PreFrozenLastTick = 0;
		int m_FrozenLastTick = 0;
	};
	struct SMacroFrameV4
	{
		CNetObj_PlayerInput m_Input{};
		CNetObj_CharacterCore m_PreCore{};
		CNetObj_CharacterCore m_Core{};
		CNetObj_Character m_Character{};
		int m_PreWeapon = WEAPON_HAMMER;
		int m_Weapon = WEAPON_HAMMER;
		int m_AttackTick = 0;
		int m_Tick = 0;
		int m_HasCoordinates = 1;
		int m_ClientId = -1;
	};
	struct SMacroFrameV3
	{
		CNetObj_PlayerInput m_Input{};
		CNetObj_CharacterCore m_PreCore{};
		CNetObj_CharacterCore m_Core{};
		CNetObj_Character m_Character{};
		int m_PreWeapon = WEAPON_HAMMER;
		int m_Weapon = WEAPON_HAMMER;
		int m_AttackTick = 0;
		int m_Tick = 0;
		int m_HasCoordinates = 1;
	};
	struct SMacroFrameV1
	{
		int m_Direction;
		int m_Jump;
		int m_Fire;
		int m_Hook;
		int m_WantedWeapon;
		int m_NextWeapon;
		int m_PrevWeapon;
		int m_TargetX;
		int m_TargetY;
	};
	std::vector<SMacroFrame> m_vMacroFrames;
	// Async HTTP request is polled from OnUpdate; never block the game thread.
	std::shared_ptr<IHttpRequest> m_pMacroDownloadRequest;
	char m_aMacroDownloadName[96] = "";
	bool m_MacroRangeEditActive = false;
	bool m_MacroRangeEditSkipStopSample = false;
	int m_MacroRangeEditStartIndex = -1;
	int m_MacroRangeEditEndIndex = -1;
	std::vector<SMacroFrame> m_vMacroRangeEditOriginalFrames;
	std::vector<uint32_t> m_vMacroRangeEditOriginalFrameTicks;
	std::vector<SMacroInputSample> m_avMacroRangeEditOriginalInputSamples[NUM_DUMMIES];
	std::vector<SMacroEventSample> m_vMacroRangeEditOriginalEvents;
	// Timestamps for physics frames and all distinct input-state transitions.
	std::vector<uint32_t> m_vMacroFrameTicks;
	std::vector<SMacroInputSample> m_avMacroInputSamples[NUM_DUMMIES];
	std::vector<SMacroEventSample> m_vMacroEvents;
	std::vector<SMacroDiagnostic> m_vMacroDiagnostics;
	int64_t m_MacroRecordingStartTime = 0;
	// Logical macro time is counted in private-world physics ticks, never wall-clock time.
	uint64_t m_MacroRecordingElapsedTicks = 0;
	uint32_t m_MacroRecordingTimeBaseTick = 0;
	std::size_t m_MacroPlaybackIndex = 0;
	int m_MacroStartFrameIndex = 0;
	int m_MacroDisplayedTick = 0;
	SMacroFrame m_MacroCurrentFrame{};
	bool m_MacroHasCurrentFrame = false;
	bool m_MacroHoldCurrentFrame = false;
	bool m_MacroRecording = false;
	bool m_MacroRecordingPaused = false;
	bool m_MacroPlaying = false;
	bool m_MacroPlaybackLive = false;
	CFenbotPlanner m_FenbotPlanner;
	bool m_FenbotCameraFollowRequested = false;
	std::vector<vec2> m_vFenbotRenderPath;
	float m_FenbotRouteVisibleLength = 0.0f;
	bool m_FenbotRouteRenderInitialized = false;
	bool m_FenbotPlaybackActive = false;
	vec2 m_FenbotPlaybackPositionOffset{};
	bool m_FenbotPlaybackPositionOffsetValid = false;
	int m_FenbotPlaybackFreezeTicks = 0;
	bool m_FenbotPlaybackPending = false;
	bool m_FenbotSearchStartPending = false;
	bool m_FenbotAutoContinue = false;
	bool m_FenbotRecoveryPending = false;
	bool m_FenbotGoalCompleted = false;
	int m_FenbotConnection = 0;
	int m_FenbotNoProgressSegments = 0;
	int m_FenbotWaypointTiles = 6;
	size_t m_FenbotSegmentStartPathSize = 0;
	CNetObj_PlayerInput m_FenbotPendingRejectedInput{};
	bool m_FenbotPendingRejectedInputValid = false;
	vec2 m_FenbotSegmentStartPosition{};
	float m_FenbotSegmentStartGoalDistance = 0.0f;
	int m_FenbotRetryAfterTick = 0;
	std::vector<vec2> m_vFenbotObservedPath;
	bool m_FenbotTargetPicking = false;
	vec2 m_FenbotRequestedGoal{};
	bool m_FenbotRequestedGoalValid = false;
	bool m_MacroPlaybackStartPending = false;
	bool m_MacroPlaybackObserverReleasePending = false;
	bool m_MacroPlaybackManualDummyOverride = false;
	bool m_MacroPlaybackApplyingRecordedSwap = false;
	int m_MacroPlaybackDummySwapOffset = 0;
	bool m_MacroPlaybackPaused = false;
	bool m_MacroPlaybackHistoryAvailable = false;
	bool m_MacroPlaybackSavedMousePosValid = false;
	int m_MacroPlaybackOriginalDummy = 0;
	vec2 m_aMacroPlaybackSavedMousePos[NUM_DUMMIES]{};
	int m_aMacroPlaybackSavedShowHookColl[NUM_DUMMIES]{};
	bool m_MacroPlaybackSavedShowHookCollValid = false;
	bool m_MacroStopAtTickArmed = false;
	int m_MacroPlaybackSeekTargetIndex = -1;
	int m_aMacroPlaybackWeaponOverride[NUM_DUMMIES] = {-1, -1};
	int m_MacroRecordingRate = 50;
	int m_MacroPlaybackRate = 50;
	int m_MacroPlaybackDummy = 0;
	bool m_aMacroPlaybackConnectionUsed[NUM_DUMMIES]{};

	std::vector<SMacroRouteBranch> m_vMacroRouteBranches;
	int m_MacroRouteNextBranchIndex = 0;
	char m_aMacroRouteRoot[96] = "";
	char m_aMacroRouteCurrent[96] = "";
	char m_aMacroRouteMapName[64] = "";
	vec2 m_MacroRouteRootPos{};
	vec2 m_MacroRoutePreviousPos{};
	bool m_MacroRouteActive = false;
	bool m_MacroRoutePreviousPosValid = false;
	int m_MacroRoutePreviousConnection = -1;
	bool m_MacroRouteSwitching = false;
	bool m_MacroPlaybackOwnsDummy = false;
	bool m_MacroPlaybackOwnsPractice = false;
	int m_MacroPlaybackLastTick = -1;
	// Tick-domain phase accumulator keeps live macro packets at the selected 1..50 Hz rate.
	int m_MacroPlaybackLastInputSendTick = -1;
	int64_t m_MacroPlaybackSendAccumulator = 0;
	uint64_t m_MacroPlaybackElapsedTicks = 0;
	std::size_t m_MacroPlaybackEventIndex = 0;
	bool m_MacroRewindHeld = false;
	int64_t m_MacroRewindHeldSince = 0;
	int64_t m_MacroRewindNextRepeat = 0;
	int m_aMacroLiveFireOffset[NUM_DUMMIES]{};
	int m_aMacroLiveNextWeaponOffset[NUM_DUMMIES]{};
	int m_aMacroLivePrevWeaponOffset[NUM_DUMMIES]{};
	bool m_aMacroManualDirectionActive[NUM_DUMMIES]{};
	bool m_aMacroManualJumpActive[NUM_DUMMIES]{};
	bool m_aMacroManualHookActive[NUM_DUMMIES]{};
	bool m_aMacroManualAimActive[NUM_DUMMIES]{};
	bool m_MacroPracticeActive = false;
	int64_t m_MacroPracticeLastUpdateTime = 0;
	bool m_MacroPracticeDummySwapPending = false;
	vec2 m_aMacroPracticeMarkerAim[NUM_DUMMIES]{};
	bool m_MacroPracticeWaiting = false;
	// Integer phase accumulator: 50 units equal one private/source macro tick.
	int64_t m_MacroPracticeAccumulator = 0;
	int m_MacroPracticePhysicsRemainder = 0;
	int m_MacroPracticePhysicsInputRate = 0;
	int m_MacroPracticeLastServerTick = -1;
	int m_MacroPracticeTick = 0;
	int m_MacroPracticeLocalId = -1;
	int m_MacroPracticeEmoticon = -1;
	int m_MacroPracticeEmoticonStartTick = -1;
	int m_MacroPracticeEyeEmote = -1;
	int m_MacroPracticeEyeEmoteEndTick = -1;
	int m_MacroPracticeStartTick = 0;
	CNetObj_CharacterCore m_MacroPracticeStartCore{};
	int m_MacroPracticeStartWeapon = WEAPON_HAMMER;
	int m_MacroPracticeStartFreezeTime = 0;
	bool m_MacroPracticeStartFrozenLastTick = false;
	CNetObj_PlayerInput m_MacroPracticeInput{};
	CNetObj_PlayerInput m_MacroPracticeDummyInput{};
	bool m_MacroPracticeDummyEnabled = false;
	bool m_MacroPracticeFlyHeld = false;
	bool m_MacroPracticeFlyReleasePending = false;
	bool m_MacroLiveFlyHeld = false;
	bool m_MacroPracticeDummyLeft = false;
	bool m_MacroPracticeDummyRight = false;
	int m_MacroPracticePendingFireTransitions = 0;
	int m_MacroPracticePendingNextWeaponTransitions = 0;
	int m_MacroPracticePendingPrevWeaponTransitions = 0;
	int m_MacroPracticePendingWantedWeapon = 0;
	int m_MacroPracticeFireCounter = 0;
	bool m_MacroPracticePendingJump = false;
	bool m_MacroPracticePendingHook = false;
	bool m_MacroPracticePendingDirectionLeft = false;
	bool m_MacroPracticePendingDirectionRight = false;
	bool m_MacroPracticeDirectionLeft = false;
	bool m_MacroPracticeDirectionRight = false;
	bool m_MacroPracticeFirePressed = false;
	bool m_MacroPracticeNextWeaponPressed = false;
	bool m_MacroPracticePrevWeaponPressed = false;
	// A one-tick input edge carried across a tee swap must be released after
	// that tee has received its first private-world physics step.
	bool m_aMacroPracticeReleaseJump[NUM_DUMMIES]{};
	bool m_aMacroPracticeReleaseHook[NUM_DUMMIES]{};
	bool m_aMacroPracticeReleaseDirection[NUM_DUMMIES]{};
	CCollision m_MacroPracticeCollision;
	CGameWorld m_MacroPracticeWorld;
	// Exact starting snapshot used to rebuild the entire practice world when
	// rewinding during recording or seeking into a saved macro.
	CGameWorld m_MacroPracticeStartWorld;
	int m_MacroPracticeStartLocalId = -1;
	bool m_aMacroPracticeStartSnapshotInitialized[MAX_CLIENTS]{};
	bool m_MacroPracticeBaselineValid = false;
	char m_aMacroPracticeBaselineName[64] = "";
	bool m_MacroPracticeHasRenderChar = false;
	// Tracks one-time import from the live snapshot independently from whether
	// a local dummy is currently allowed to move in the private practice world.
	bool m_aMacroPracticeSnapshotInitialized[MAX_CLIENTS]{};
	char m_aMacroMapName[64] = "Неизвестная карта";
	char m_aRecordingMacroName[96] = "";
	char m_aMacroPlaybackName[96] = "";
	bool m_aManualHook[NUM_DUMMIES]{};
	bool m_aAutoHookActive[NUM_DUMMIES]{};
	bool m_aAutoHookFireActive[NUM_DUMMIES]{};
	bool m_aAutoHookCandidateVisible[NUM_DUMMIES]{};
	int m_aAutoHookCandidateClientId[NUM_DUMMIES] = {-1, -1};
	vec2 m_aAutoHookCandidatePosition[NUM_DUMMIES]{};
	int m_aAutoHookTargetClientId[NUM_DUMMIES] = {-1, -1};
	vec2 m_aAutoHookTargetPosition[NUM_DUMMIES]{};
	vec2 m_aAutoHookHumanAimOffset[NUM_DUMMIES]{};
	vec2 m_aAutoHookSmoothedAim[NUM_DUMMIES]{};
	vec2 m_aAutoHookSmoothStartAim[NUM_DUMMIES]{};
	bool m_aAutoHookSmoothAimValid[NUM_DUMMIES]{};
	int m_aAutoHookSmoothStartTick[NUM_DUMMIES] = {-1, -1};
	int64_t m_aAutoHookLastSmoothTime[NUM_DUMMIES]{};
	bool m_aAutoHookFollowing[NUM_DUMMIES]{};
	int m_aAutoHookLastSmoothTick[NUM_DUMMIES] = {-1, -1};
	bool m_aAutoAvoidActive[NUM_DUMMIES]{};
	bool m_aAutoEdgeHookActive[NUM_DUMMIES]{};
	bool m_aAutoHammerOwned[NUM_DUMMIES]{};
	bool m_aAutoHammerFlyOwned[NUM_DUMMIES]{};
	bool m_AutoHammerBindActive = false;
	bool m_AutoUnfreezeBindActive = false;
	bool m_AutoHookBindActive = false;
	bool m_FlyBindActive = false;
	bool m_FlyTripleflyHitConfirmed = false;
	int m_FlyTripleflyLastHammerAttackTick = -1;
	int m_FlyTripleflyHitCheckUntilTick = -1;
	vec2 m_FlyTripleflyLastDriverVelocity{};
	bool m_FlyTripleflyLastDriverVelocityValid = false;
	bool m_aAutoHammerPreviousFire[NUM_DUMMIES]{};
	bool m_aShotAimPreviousFire[NUM_DUMMIES]{};
	bool m_aAutoHammerForcedWeapon[NUM_DUMMIES]{};
	int m_aAutoHammerPreviousWeapon[NUM_DUMMIES] = {-1, -1};
	vec2 m_aAutoHammerPreviousAim[NUM_DUMMIES]{};
	vec2 m_aAutoHammerLastAim[NUM_DUMMIES]{};
	bool m_aLaserUnfreezeOwned[NUM_DUMMIES]{};
	bool m_aLaserUnfreezePreviousFire[NUM_DUMMIES]{};
	bool m_aLaserUnfreezeForcedWeapon[NUM_DUMMIES]{};
	bool m_aLaserUnfreezeReleaseNextTick[NUM_DUMMIES]{};
	int m_aLaserUnfreezeCooldownUntil[NUM_DUMMIES]{};
	int m_aLaserUnfreezeLastAimTick[NUM_DUMMIES] = {-1, -1};
	int m_aLaserUnfreezeLastFullSearchTick[NUM_DUMMIES] = {-1, -1};
	vec2 m_aLaserUnfreezeLastAimOrigin[NUM_DUMMIES]{};
	vec2 m_aLaserUnfreezeLastAimTarget[NUM_DUMMIES]{};
	vec2 m_aLaserUnfreezeCachedAim[NUM_DUMMIES]{};
	CNetObj_PlayerInput m_aLaserUnfreezeCachedInput[NUM_DUMMIES]{};
	CNetObj_PlayerInput m_aLaserUnfreezeCachedExitInput[NUM_DUMMIES]{};
	CNetObj_PlayerInput m_aLaserUnfreezeExitInput[NUM_DUMMIES]{};
	bool m_aLaserUnfreezeExitInputActive[NUM_DUMMIES]{};
	int m_aLaserUnfreezeExitInputSafeTicks[NUM_DUMMIES]{};
	int m_aLaserUnfreezeExitLastSafeTick[NUM_DUMMIES] = {-1, -1};
	int m_aLaserUnfreezeExitInputUntil[NUM_DUMMIES]{};
	bool m_aLaserUnfreezeCachedResult[NUM_DUMMIES]{};
	int m_aLaserUnfreezeCachedFireTicks[NUM_DUMMIES]{};
	int m_aLaserUnfreezeCachedFreezeTicks[NUM_DUMMIES]{};
	int m_aLaserUnfreezeCachedBounceCount[NUM_DUMMIES]{};
	int m_aLaserUnfreezeCachedHitDelayTicks[NUM_DUMMIES]{};
	std::vector<vec2> m_avLaserUnfreezeCachedPath[NUM_DUMMIES];
	bool m_aLaserUnfreezePreviewActive[NUM_DUMMIES]{};
	bool m_aLaserUnfreezePreviewReady[NUM_DUMMIES]{};
	SLaserUnfreezeSearchState m_aLaserUnfreezeSearchState[NUM_DUMMIES];
	int m_aLaserUnfreezeShotStartTick[NUM_DUMMIES] = {-1, -1};
	int m_aLaserUnfreezeShotOwner[NUM_DUMMIES] = {-1, -1};
	int m_aLaserUnfreezePreviewExpireTick[NUM_DUMMIES]{};
	int m_aLaserUnfreezePreviewLastValidTick[NUM_DUMMIES] = {-1, -1};
	std::vector<vec2> m_avLaserUnfreezePreviewPath[NUM_DUMMIES];
	std::vector<vec2> m_avLaserUnfreezePredictedFallPath[NUM_DUMMIES];
	vec2 m_aLaserUnfreezePreviewEnd[NUM_DUMMIES]{};

	// Triplefly assist keeps the dummy copying movement and hooks the third
	// tee in short, direction-sensitive windows while the driver is flying.
	bool m_AutoTripleflyBindActive = false;
	bool m_AutoTripleflyToggleActive = false;
	bool m_AutoTripleflyBindHeld = false;
	int m_AutoTripleflyPreviousAuto = 0;
	int m_AutoTripleflyPreviousDummyCopyMoves = 0;
	int m_AutoTripleflyPreviousDummyHook = 0;
	int m_AutoTripleflyPreviousDummyHammer = 0;
	int m_AutoTripleflyPreviousDummyFire = 0;
	bool m_AutoTripleflyEnabledCopyMoves = false;
	bool m_TripleflyFlightActive = false;
	int m_TripleflyNextHookTick = -1;
	int m_TripleflyHookStartTick = -1;
	int m_TripleflyHookEndTick = -1;
	int m_TripleflyHookDuration = 4;
	int m_TripleflyHookGap = 5;
	bool m_TripleflyHookSent = false;
	int m_aTripleflyTargetClientId[NUM_DUMMIES] = {-1, -1};
	int m_aTripleflyAimX[NUM_DUMMIES]{};
	int m_aTripleflyAimY[NUM_DUMMIES]{};
	bool m_aTripleflyTargetFound[NUM_DUMMIES]{};
	int m_aTripleflyTargetLastSeenTick[NUM_DUMMIES] = {-1, -1};

	int m_aMacroPickupWeaponOverride[NUM_DUMMIES] = {-1, -1};
	struct SMacroSavedBind
	{
		int m_Key = 0;
		int m_Modifier = 0;
		std::string m_Command;
	};
	std::vector<SMacroSavedBind> m_vMacroSavedBinds;
	bool m_MacroBindsImported = false;

	struct SMacroTrajectoryShot
	{
		vec2 m_ExpectedPosition{};
		vec2 m_ActualPosition{};
		int m_OwnerId = -1;
		int m_Weapon = -1;
		int m_StartTick = -1;
		int64_t m_CreatedTime = 0;
		int64_t m_ResolvedTime = 0;
		bool m_HasExpectedPosition = false;
		bool m_HasResult = false;
		bool m_Hit = false;
	};
	std::vector<SMacroTrajectoryShot> m_vMacroTrajectoryShots;
	struct SVortDrawSegment
	{
		vec2 m_From;
		vec2 m_To;
		int64_t m_CreatedTime = 0;
	};
	std::vector<SVortDrawSegment> m_vVortDrawSegments;
	int m_VortDrawActiveKey = 0;
	char m_aVortDrawMapName[64] = "";
	bool m_VortDrawStrokeActive = false;
	bool m_VortDrawCircleStrokeActive = false;
	vec2 m_VortDrawLastPosition{};
	vec2 m_VortDrawCircleCenter{};
	float m_VortDrawCircleRadius = 0.0f;
	std::vector<SVortDrawSegment> m_vVortDrawCirclePreviewSegments;
	std::vector<vec2> m_vMacroTrajectory;
	std::vector<vec2> m_vMacroTrajectoryRendered;
	std::vector<vec2> m_vMacroTrajectoryBlendFrom;
	int64_t m_MacroTrajectoryBlendStart = 0;
	std::vector<IGraphics::CQuadItem> m_vMacroTrajectoryDots;
	std::vector<IGraphics::CQuadItem> m_vMacroTrajectoryDotsOutline;
	std::vector<vec2> m_vMacroTrajectoryTrickshotPoints;
	static constexpr int LANDING_PREDICTION_POINTS = 64;
	vec2 m_aLandingNeutralPath[LANDING_PREDICTION_POINTS]{};
	vec2 m_aLandingDirectionalPath[LANDING_PREDICTION_POINTS]{};
	int m_LandingNeutralPathCount = 0;
	int m_LandingDirectionalPathCount = 0;
	int m_LandingPredictionTick = -1;
	int m_LandingPredictionDirection = 0;
	int m_LandingPredictionHook = 0;
	vec2 m_LandingPredictionOrigin{};
	vec2 m_LandingPredictionVelocity{};
	vec2 m_LandingPredictionAim{};
	int m_MacroTrajectoryWeapon = -1;
	int m_MacroTrajectoryClientId = -1;
	int m_MacroTrajectoryPreviewEntityCount = 0;
	int64_t m_MacroTrajectoryLastUpdate = 0;
	vec2 m_MacroTrajectoryLastOrigin{};
	vec2 m_MacroTrajectoryLastAim{};
	void RegisterMacroTrajectoryShot(CGameWorld &World, CCharacter *pShooter, const CNetObj_PlayerInput &ShotInput);
	void UpdateLandingPrediction();
	void RenderLandingPrediction();
	vec2 VortDrawCursorWorld(int Dummy);
	void ApplyHookAutomation(int Dummy);
	void ApplyEdgeAssist(int Dummy);
	void ApplyEdgeHook(int Dummy);
	int MacroConnectionFromStoredClientId(int StoredClientId) const;
	void RecordMacroDiagnostic(int Code, int Detail = 0);
	void RecordMacroInputSample(const CNetObj_PlayerInput &Input);
	void RecordMacroEvent(int Type, int Value, int DurationMs);
	void AdvanceMacroEvents(bool LivePlayback);
	void SeekMacroEventsToTick(uint32_t Tick);
	uint32_t MacroFrameTick(int Index) const;
	uint32_t MacroRecordingTick(uint64_t ElapsedTicks) const;
	void ApplyMacroInputSampleAtTick(int Index, uint32_t Tick);
	void RestoreMacroMouseAimAtFrame(int Index);
	void FinishMacroRangeEdit();
	bool MacroFilePath(const char *pName, char *pBuffer, unsigned BufferSize) const;
	bool MacroFolderPath(const char *pFolder, char *pBuffer, unsigned BufferSize) const;
	bool MacroPinPath(const char *pName, char *pBuffer, unsigned BufferSize) const;
	bool MacroFolderPinPath(const char *pFolder, char *pBuffer, unsigned BufferSize) const;
	bool MacroRoutePath(const char *pName, char *pBuffer, unsigned BufferSize) const;
	bool SaveMacroRouteBranches(const char *pRootMacro, const std::vector<SMacroRouteBranch> &vBranches) const;
	void ArchiveBrokenMacroFile(const char *pName, const char *pPath);
	bool ReadMacroStartPosition(const char *pName, vec2 &Position, char *pMapName, unsigned MapNameSize) const;
	bool CheckMacroRouteTeleport(vec2 Position);
	static int MacroListCallback(const char *pName, int IsDir, int DirType, void *pUser);
	static int MacroFolderListCallback(const char *pName, int IsDir, int DirType, void *pUser);
	void RestoreMacroBinds();
	bool SeekMacro(int Offset, bool ShowMessage = true, bool TeleportLive = false);
	bool RebuildMacroWorldToPosition(int Position);
	void RebaseMacroPlaybackCounters(int Dummy, int PreviousFrameIndex);
	void SetMacroFlyButton(bool Pressed);
	void SimulateMacroPracticeTick(const CNetObj_PlayerInput &Input, const CNetObj_PlayerInput &DummyInput, bool ScaleMacroNinja = false);
	bool RestoreMacroPracticeFrame(int Index);
	void UpdateMacroPracticeGhost(CCharacter *pCharacter);
	void RebuildMacroPracticeHookLinks();
	void PopulateMacroPracticeMapDraggers();
	void PopulateMacroPracticeMapDoors();
	void PopulateMacroPracticeMapPickups();
	void PopulateMacroPracticeWorld();
	bool EnsureMacroPracticeCharacter(int ClientId);
	bool SwitchMacroPracticeCharacter(int ClientId);
	static void ConMacroPractice(IConsole::IResult *pResult, void *pUserData);
	static void ConMacroPracticeFlyInput(IConsole::IResult *pResult, void *pUserData);
	static void ConMacroPause(IConsole::IResult *pResult, void *pUserData);
	static void ConMacroRecord(IConsole::IResult *pResult, void *pUserData);
	static void ConMacroStop(IConsole::IResult *pResult, void *pUserData);
	static void ConMacroSave(IConsole::IResult *pResult, void *pUserData);
	static void ConMacroPlay(IConsole::IResult *pResult, void *pUserData);
	static void ConMacroDelete(IConsole::IResult *pResult, void *pUserData);
	static void ConMacroImport(IConsole::IResult *pResult, void *pUserData);
	static void ConMacroExport(IConsole::IResult *pResult, void *pUserData);
	static void ConMacroMove(IConsole::IResult *pResult, void *pUserData);
	static void ConMacroPlayFirst(IConsole::IResult *pResult, void *pUserData);
	static void ConMacroRewind(IConsole::IResult *pResult, void *pUserData);
	static void ConMacroSeek(IConsole::IResult *pResult, void *pUserData);
	static void ConMacroRewindStep(IConsole::IResult *pResult, void *pUserData);
	static void ConMacroForwardStep(IConsole::IResult *pResult, void *pUserData);
	static void ConMacroRecordRewind(IConsole::IResult *pResult, void *pUserData);
	static void ConMacroGoto(IConsole::IResult *pResult, void *pUserData);
	static void ConMacroStopAtTick(IConsole::IResult *pResult, void *pUserData);
	static void ConMacroGotoConfigured(IConsole::IResult *pResult, void *pUserData);
	enum class EMacroPracticeDummyAction
	{
		LEFT,
		RIGHT,
		JUMP,
		HOOK,
		FIRE,
		SHOW_HOOK_COLL,
		WEAPON_HAMMER,
		WEAPON_GUN,
		WEAPON_SHOTGUN,
		WEAPON_GRENADE,
		WEAPON_LASER,
		NEXT_WEAPON,
		PREV_WEAPON,
	};
	struct SMacroPracticeDummyBind
	{
		CControls *m_pControls;
		EMacroPracticeDummyAction m_Action;
	};
	static void ConMacroPracticeDummyInput(IConsole::IResult *pResult, void *pUserData);
	static void ConMacroPracticeInput(IConsole::IResult *pResult, void *pUserData);
	void SendMacroFrame(int Index, EMacroFrameMode Mode);
	void AdvanceMacroPlaybackAfterInput();
	void SendPracticeTeleport(vec2 Pos, int Conn);
	void SendPracticeTeleportToCursor(int Conn);
};
#endif
