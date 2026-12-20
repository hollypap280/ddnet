/* (c) Magnus Auvinen. See licence.txt in the root of the distribution for more information. */
/* If you are missing that file, acquire a complete release at teeworlds.com.                */
#include "../../controls.h"

#include <base/io.h>
#include <base/str.h>
#include <base/time.h>
#include <base/vmath.h>

#include <engine/client.h>
#include <engine/shared/config.h>
#include <engine/storage.h>

#include <game/client/gameclient.h>
#include <game/client/prediction/entities/character.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <utility>
#include <vector>

// [FENBOT / SAVE-PROGRESS] versioned route serialization and safe resume.

bool CControls::SaveFentBotProgress(bool Force)
{
	constexpr uint32_t ProgressMagic = 0x544E4546;
	constexpr uint32_t ProgressVersion = 3;
	constexpr uint32_t MaxCommands = 200000;
	constexpr uint32_t MaxWaypoints = 2000000;
	constexpr uint32_t MaxPathPoints = 2000000;
	constexpr uint32_t MaxFailures = 512;

	const bool RecoverySave = m_FentBotRecoveryPhase != EFentBotRecoveryPhase::NONE && m_FentBotRecovery.m_Valid;
	if(!m_FentBotActive && !m_FentBotRouteReady && !RecoverySave)
		return false;
	const bool InvalidLiveRoute = !RecoverySave && (m_vAutoPassCommands.empty() || m_vAutoPassWaypoints.empty() || m_AutoPassCommandIndex < 0 || m_AutoPassCommandIndex >= (int)m_vAutoPassCommands.size() || m_AutoPassWaypointIndex < 0 || m_AutoPassWaypointIndex >= (int)m_vAutoPassWaypoints.size() || m_AutoPassCommandTicksRemaining <= 0);
	const bool OversizedProgress = m_vAutoPassCommands.size() > MaxCommands || m_vAutoPassWaypoints.size() > MaxWaypoints || m_vFentBotHistoryCommands.size() > MaxCommands || m_vFentBotHistoryWaypoints.size() > MaxWaypoints || m_vAutoPassFailures.size() > MaxFailures;
	if(InvalidLiveRoute || OversizedProgress)
		return false;

	const int64_t Now = time_get();
	if(!Force && m_FentBotLastProgressSaveTime > 0 &&
		Now - m_FentBotLastProgressSaveTime < time_freq() / 2)
		return true;

	const int Dummy = std::clamp(g_Config.m_ClDummy, 0, NUM_DUMMIES - 1);
	CGameWorld &World = m_MacroPracticeActive ? m_MacroPracticeWorld : GameClient()->m_PredictedWorld;
	const int ClientId = m_MacroPracticeActive ? m_MacroPracticeLocalId : GameClient()->m_aLocalIds[Dummy];
	CCharacter *pCharacter = World.GetCharacterById(ClientId);
	if(!pCharacter)
		return false;

	const char *pCurrentMap = GameClient()->Map() ? GameClient()->Map()->BaseName() : "";
	if(!pCurrentMap[0] || str_comp_nocase(m_aAutoPassMapName, pCurrentMap) != 0)
		return false;

	auto ValidPosition = [](vec2 Position) {
		return std::isfinite(Position.x) && std::isfinite(Position.y);
	};
	if(!ValidPosition(m_AutoPassLastProgressPosition) || !ValidPosition(pCharacter->Core()->m_Pos) ||
		!ValidPosition(m_AutoPassGoal) || !ValidPosition(m_AutoPassTarget))
		return false;

	uint64_t TotalPathPoints = 0;
	uint64_t ExpectedWaypointCount = 1;
	for(const SAutoPassCommand &Command : m_vAutoPassCommands)
	{
		if(Command.m_DurationTicks <= 0 || !ValidPosition(Command.m_EndPosition) ||
			!ValidPosition(Command.m_GrenadeAim) ||
			Command.m_vPathPositions.size() != (size_t)Command.m_DurationTicks)
			return false;
		TotalPathPoints += Command.m_vPathPositions.size();
		ExpectedWaypointCount += (uint32_t)Command.m_DurationTicks;
		if(TotalPathPoints > MaxPathPoints || ExpectedWaypointCount > MaxWaypoints)
			return false;
	}
	if(!RecoverySave && ExpectedWaypointCount != m_vAutoPassWaypoints.size())
		return false;
	uint64_t HistoryPathPoints = 0;
	for(const SAutoPassCommand &Command : m_vFentBotHistoryCommands)
	{
		if(Command.m_DurationTicks <= 0 || !ValidPosition(Command.m_EndPosition) ||
			!ValidPosition(Command.m_GrenadeAim))
			return false;
		HistoryPathPoints += Command.m_vPathPositions.size();
		if(HistoryPathPoints > MaxPathPoints)
			return false;
	}

	Storage()->CreateFolder("fentbot", IStorage::TYPE_SAVE);
	const char *pPath = "fentbot/progress.bin";
	const char *pTempPath = "fentbot/progress.tmp";
	const char *pBackupPath = "fentbot/progress.bak";
	Storage()->RemoveFile(pTempPath, IStorage::TYPE_SAVE);

	IOHANDLE File = Storage()->OpenFile(pTempPath, IOFLAG_WRITE, IStorage::TYPE_SAVE);
	if(!File)
		return false;

	auto Write = [&](const void *pData, size_t Size) {
		return io_write(File, pData, (int64_t)Size) == (int64_t)Size;
	};
	auto WriteCommand = [&](const SAutoPassCommand &Command) {
		const int32_t Direction = Command.m_Direction;
		const int32_t Jump = Command.m_Jump;
		const int32_t Hook = Command.m_Hook;
		const int32_t TargetX = Command.m_TargetX;
		const int32_t TargetY = Command.m_TargetY;
		const int32_t DurationTicks = Command.m_DurationTicks;
		const uint8_t GrenadeBoost = Command.m_GrenadeBoost ? 1 : 0;
		const int32_t GrenadeWaitTicks = Command.m_GrenadeWaitTicks;
		const uint32_t PathPointCount = (uint32_t)Command.m_vPathPositions.size();
		bool CommandWritten =
			Write(&Direction, sizeof(Direction)) &&
			Write(&Jump, sizeof(Jump)) &&
			Write(&Hook, sizeof(Hook)) &&
			Write(&TargetX, sizeof(TargetX)) &&
			Write(&TargetY, sizeof(TargetY)) &&
			Write(&DurationTicks, sizeof(DurationTicks)) &&
			Write(&Command.m_EndPosition, sizeof(Command.m_EndPosition)) &&
			Write(&GrenadeBoost, sizeof(GrenadeBoost)) &&
			Write(&Command.m_GrenadeAim, sizeof(Command.m_GrenadeAim)) &&
			Write(&GrenadeWaitTicks, sizeof(GrenadeWaitTicks)) &&
			Write(&PathPointCount, sizeof(PathPointCount));
		if(CommandWritten && PathPointCount > 0)
			CommandWritten = Write(Command.m_vPathPositions.data(), (size_t)PathPointCount * sizeof(vec2));
		return CommandWritten;
	};

	const uint32_t CommandCount = (uint32_t)m_vAutoPassCommands.size();
	const uint32_t WaypointCount = (uint32_t)m_vAutoPassWaypoints.size();
	const uint32_t FailureCount = (uint32_t)m_vAutoPassFailures.size();
	const uint32_t HistoryCommandCount = (uint32_t)m_vFentBotHistoryCommands.size();
	const uint32_t HistoryWaypointCount = (uint32_t)m_vFentBotHistoryWaypoints.size();
	const int32_t CommandIndex = RecoverySave ? 0 : m_AutoPassCommandIndex;
	const int32_t CommandTicksRemaining = RecoverySave ? 0 : m_AutoPassCommandTicksRemaining;
	const int32_t WaypointIndex = RecoverySave ? 0 : m_AutoPassWaypointIndex;
	const int32_t DriftTicks = m_AutoPassDriftTicks;
	const int32_t StuckTicks = m_AutoPassStuckTicks;
	const uint8_t UsingCustomTarget = m_AutoPassUsingCustomTarget ? 1 : 0;
	const uint8_t CurrentHasTarget = m_AutoPassHasTarget ? 1 : 0;
	const uint8_t SavedPracticeActive = m_MacroPracticeActive ? 1 : 0;
	const int32_t SavedDummy = Dummy;
	const int32_t SavedPracticeLocalId = m_MacroPracticeActive ? m_MacroPracticeLocalId : -1;
	const int32_t RecoveryPhase = (int32_t)m_FentBotRecoveryPhase;
	const uint8_t RecoveryValid = m_FentBotRecovery.m_Valid ? 1 : 0;
	const uint8_t RecoveryOriginalHasTarget = m_FentBotRecovery.m_OriginalHasTarget ? 1 : 0;
	const uint8_t RecoveryOriginalUsingCustomTarget = m_FentBotRecovery.m_OriginalUsingCustomTarget ? 1 : 0;
	const vec2 SavedProgressPosition = m_AutoPassLastProgressPosition;
	const vec2 SavedCurrentPosition = pCharacter->Core()->m_Pos;
	const vec2 SavedGoal = m_AutoPassGoal;
	const vec2 CurrentTarget = m_AutoPassTarget;
	const vec2 RecoveryCheckpointPosition = m_FentBotRecovery.m_Checkpoint.m_Position;
	const uint64_t RecoveryCheckpointCommandCount = m_FentBotRecovery.m_Checkpoint.m_CommandCount;
	const uint64_t RecoveryCheckpointWaypointCount = m_FentBotRecovery.m_Checkpoint.m_WaypointCount;
	const int32_t RecoveryCheckpointTeleCheckpoint = m_FentBotRecovery.m_Checkpoint.m_TeleCheckpoint;
	const int32_t RecoveryCheckpointMoveRestrictions = m_FentBotRecovery.m_Checkpoint.m_MoveRestrictions;
	const int32_t RecoveryCheckpointTuneZone = m_FentBotRecovery.m_Checkpoint.m_TuneZone;
	const vec2 RecoveryOriginalTarget = m_FentBotRecovery.m_OriginalTarget;
	const vec2 RecoveryOriginalGoal = m_FentBotRecovery.m_OriginalGoal;
	char aStoredMapName[sizeof(m_aAutoPassMapName)];
	char aStoredTargetMapName[sizeof(m_aAutoPassTargetMapName)];
	char aRecoveryTargetMapName[sizeof(m_FentBotRecovery.m_aOriginalTargetMapName)];
	char aRecoveryRouteMapName[sizeof(m_FentBotRecovery.m_aOriginalRouteMapName)];
	str_copy(aStoredMapName, m_aAutoPassMapName, sizeof(aStoredMapName));
	str_copy(aStoredTargetMapName, m_aAutoPassTargetMapName, sizeof(aStoredTargetMapName));
	str_copy(aRecoveryTargetMapName, m_FentBotRecovery.m_aOriginalTargetMapName, sizeof(aRecoveryTargetMapName));
	str_copy(aRecoveryRouteMapName, m_FentBotRecovery.m_aOriginalRouteMapName, sizeof(aRecoveryRouteMapName));

	bool Written =
		Write(&ProgressMagic, sizeof(ProgressMagic)) &&
		Write(&ProgressVersion, sizeof(ProgressVersion)) &&
		Write(&CommandCount, sizeof(CommandCount)) &&
		Write(&WaypointCount, sizeof(WaypointCount)) &&
		Write(&FailureCount, sizeof(FailureCount)) &&
		Write(&CommandIndex, sizeof(CommandIndex)) &&
		Write(&CommandTicksRemaining, sizeof(CommandTicksRemaining)) &&
		Write(&WaypointIndex, sizeof(WaypointIndex)) &&
		Write(&DriftTicks, sizeof(DriftTicks)) &&
		Write(&StuckTicks, sizeof(StuckTicks)) &&
		Write(&UsingCustomTarget, sizeof(UsingCustomTarget)) &&
		Write(&SavedProgressPosition, sizeof(SavedProgressPosition)) &&
		Write(&SavedCurrentPosition, sizeof(SavedCurrentPosition)) &&
		Write(&SavedGoal, sizeof(SavedGoal)) &&
		Write(aStoredMapName, sizeof(aStoredMapName)) &&
		Write(&SavedDummy, sizeof(SavedDummy)) &&
		Write(&SavedPracticeActive, sizeof(SavedPracticeActive)) &&
		Write(&SavedPracticeLocalId, sizeof(SavedPracticeLocalId)) &&
		Write(&CurrentHasTarget, sizeof(CurrentHasTarget)) &&
		Write(&CurrentTarget, sizeof(CurrentTarget)) &&
		Write(aStoredTargetMapName, sizeof(aStoredTargetMapName)) &&
		Write(&HistoryCommandCount, sizeof(HistoryCommandCount)) &&
		Write(&HistoryWaypointCount, sizeof(HistoryWaypointCount)) &&
		Write(&RecoveryPhase, sizeof(RecoveryPhase)) &&
		Write(&RecoveryValid, sizeof(RecoveryValid)) &&
		Write(&RecoveryOriginalHasTarget, sizeof(RecoveryOriginalHasTarget)) &&
		Write(&RecoveryOriginalUsingCustomTarget, sizeof(RecoveryOriginalUsingCustomTarget)) &&
		Write(&RecoveryCheckpointPosition, sizeof(RecoveryCheckpointPosition)) &&
		Write(&RecoveryCheckpointCommandCount, sizeof(RecoveryCheckpointCommandCount)) &&
		Write(&RecoveryCheckpointWaypointCount, sizeof(RecoveryCheckpointWaypointCount)) &&
		Write(&RecoveryCheckpointTeleCheckpoint, sizeof(RecoveryCheckpointTeleCheckpoint)) &&
		Write(&RecoveryCheckpointMoveRestrictions, sizeof(RecoveryCheckpointMoveRestrictions)) &&
		Write(&RecoveryCheckpointTuneZone, sizeof(RecoveryCheckpointTuneZone)) &&
		Write(&RecoveryOriginalTarget, sizeof(RecoveryOriginalTarget)) &&
		Write(&RecoveryOriginalGoal, sizeof(RecoveryOriginalGoal)) &&
		Write(aRecoveryTargetMapName, sizeof(aRecoveryTargetMapName)) &&
		Write(aRecoveryRouteMapName, sizeof(aRecoveryRouteMapName));

	if(Written && HistoryWaypointCount > 0)
		Written = Write(m_vFentBotHistoryWaypoints.data(), m_vFentBotHistoryWaypoints.size() * sizeof(vec2));
	if(Written)
	{
		for(const SAutoPassCommand &Command : m_vFentBotHistoryCommands)
		{
			if(!WriteCommand(Command))
			{
				Written = false;
				break;
			}
		}
	}
	if(Written && WaypointCount > 0)
		Written = Write(m_vAutoPassWaypoints.data(), m_vAutoPassWaypoints.size() * sizeof(vec2));
	if(Written)
	{
		for(const SAutoPassCommand &Command : m_vAutoPassCommands)
		{
			if(!WriteCommand(Command))
			{
				Written = false;
				break;
			}
		}
	}
	if(Written)
	{
		for(const SAutoPassFailure &Failure : m_vAutoPassFailures)
		{
			const int32_t aFailure[] = {
				Failure.m_TileIndex, Failure.m_Direction, Failure.m_Jump,
				Failure.m_Hook, Failure.m_AimSector, Failure.m_FailureCount};
			if(!Write(aFailure, sizeof(aFailure)))
			{
				Written = false;
				break;
			}
		}
	}
	io_close(File);
	if(!Written)
	{
		Storage()->RemoveFile(pTempPath, IStorage::TYPE_SAVE);
		return false;
	}

	const bool HadPrevious = Storage()->FileExists(pPath, IStorage::TYPE_SAVE);
	Storage()->RemoveFile(pBackupPath, IStorage::TYPE_SAVE);
	if(HadPrevious && !Storage()->RenameFile(pPath, pBackupPath, IStorage::TYPE_SAVE))
	{
		Storage()->RemoveFile(pTempPath, IStorage::TYPE_SAVE);
		return false;
	}
	if(!Storage()->RenameFile(pTempPath, pPath, IStorage::TYPE_SAVE))
	{
		if(HadPrevious)
			Storage()->RenameFile(pBackupPath, pPath, IStorage::TYPE_SAVE);
		Storage()->RemoveFile(pTempPath, IStorage::TYPE_SAVE);
		return false;
	}
	if(HadPrevious)
		Storage()->RemoveFile(pBackupPath, IStorage::TYPE_SAVE);

	m_FentBotLastProgressSaveTime = Now;
	if(Force)
		GameClient()->Echo("Fentbot: прогресс и история маршрута сохранены в fentbot/progress.bin.");
	return true;
}

bool CControls::LoadFentBotProgress()
{
	constexpr uint32_t ProgressMagic = 0x544E4546;
	constexpr uint32_t MaxCommands = 200000;
	constexpr uint32_t MaxWaypoints = 2000000;
	constexpr uint32_t MaxPathPoints = 2000000;
	constexpr uint32_t MaxFailures = 512;

	if(m_MacroRecording || m_MacroPlaying || m_MacroPlaybackLive)
	{
		GameClient()->Echo("Fentbot: сначала останови запись или воспроизведение макроса.");
		return false;
	}
	if(Client()->State() != IClient::STATE_ONLINE || !GameClient()->Map())
	{
		GameClient()->Echo("Fentbot: загрузка прогресса доступна только на подключённой карте.");
		return false;
	}

	IOHANDLE File = Storage()->OpenFile("fentbot/progress.bin", IOFLAG_READ, IStorage::TYPE_SAVE);
	if(!File)
		File = Storage()->OpenFile("fentbot/progress.bak", IOFLAG_READ, IStorage::TYPE_SAVE);
	if(!File)
	{
		GameClient()->Echo("Fentbot: файл сохранённого прогресса не найден.");
		return false;
	}

	auto Read = [&](void *pData, size_t Size) {
		return io_read(File, pData, (int64_t)Size) == (int64_t)Size;
	};
	auto IsFinitePosition = [](vec2 Position) {
		return std::isfinite(Position.x) && std::isfinite(Position.y);
	};
	auto ReadCommand = [&](SAutoPassCommand &Command, uint64_t &TotalPathPoints) {
		int32_t Direction = 0;
		int32_t Jump = 0;
		int32_t Hook = 0;
		int32_t TargetX = 1;
		int32_t TargetY = 0;
		int32_t DurationTicks = 0;
		uint8_t GrenadeBoost = 0;
		int32_t GrenadeWaitTicks = 0;
		uint32_t PathPointCount = 0;
		bool ReadOk =
			Read(&Direction, sizeof(Direction)) &&
			Read(&Jump, sizeof(Jump)) &&
			Read(&Hook, sizeof(Hook)) &&
			Read(&TargetX, sizeof(TargetX)) &&
			Read(&TargetY, sizeof(TargetY)) &&
			Read(&DurationTicks, sizeof(DurationTicks)) &&
			Read(&Command.m_EndPosition, sizeof(Command.m_EndPosition)) &&
			Read(&GrenadeBoost, sizeof(GrenadeBoost)) &&
			Read(&Command.m_GrenadeAim, sizeof(Command.m_GrenadeAim)) &&
			Read(&GrenadeWaitTicks, sizeof(GrenadeWaitTicks)) &&
			Read(&PathPointCount, sizeof(PathPointCount));
		if(!ReadOk)
			return false;
		TotalPathPoints += PathPointCount;
		if(Direction < -1 || Direction > 1 || (Jump != 0 && Jump != 1) ||
			(Hook != 0 && Hook != 1) || DurationTicks <= 0 || GrenadeBoost > 1 ||
			GrenadeWaitTicks < 0 || GrenadeWaitTicks > 500 || TotalPathPoints > MaxPathPoints ||
			!IsFinitePosition(Command.m_EndPosition) || !IsFinitePosition(Command.m_GrenadeAim))
			return false;
		Command.m_Direction = Direction;
		Command.m_Jump = Jump;
		Command.m_Hook = Hook;
		Command.m_TargetX = TargetX;
		Command.m_TargetY = TargetY;
		Command.m_DurationTicks = DurationTicks;
		Command.m_GrenadeBoost = GrenadeBoost != 0;
		Command.m_GrenadeWaitTicks = GrenadeWaitTicks;
		if(PathPointCount > 0)
		{
			Command.m_vPathPositions.resize(PathPointCount);
			if(!Read(Command.m_vPathPositions.data(), (size_t)PathPointCount * sizeof(vec2)) ||
				!std::all_of(Command.m_vPathPositions.begin(), Command.m_vPathPositions.end(), IsFinitePosition))
				return false;
		}
		return true;
	};

	uint32_t Magic = 0;
	uint32_t Version = 0;
	uint32_t CommandCount = 0;
	uint32_t WaypointCount = 0;
	uint32_t FailureCount = 0;
	int32_t CommandIndex = -1;
	int32_t CommandTicksRemaining = 0;
	int32_t WaypointIndex = -1;
	int32_t DriftTicks = 0;
	int32_t StuckTicks = 0;
	uint8_t UsingCustomTarget = 0;
	vec2 SavedProgressPosition{};
	vec2 SavedCurrentPosition{};
	vec2 SavedGoal{};
	char aStoredMapName[sizeof(m_aAutoPassMapName)]{};

	int32_t SavedDummy = -1;
	uint8_t SavedPracticeActive = 0;
	int32_t SavedPracticeLocalId = -1;
	uint8_t CurrentHasTarget = 0;
	vec2 CurrentTarget{};
	char aStoredTargetMapName[sizeof(m_aAutoPassTargetMapName)]{};
	uint32_t HistoryCommandCount = 0;
	uint32_t HistoryWaypointCount = 0;
	int32_t RecoveryPhase = 0;
	uint8_t RecoveryValid = 0;
	uint8_t RecoveryOriginalHasTarget = 0;
	uint8_t RecoveryOriginalUsingCustomTarget = 0;
	vec2 RecoveryCheckpointPosition{};
	uint64_t RecoveryCheckpointCommandCount = 0;
	uint64_t RecoveryCheckpointWaypointCount = 0;
	int32_t RecoveryCheckpointTeleCheckpoint = 0;
	int32_t RecoveryCheckpointMoveRestrictions = 0;
	int32_t RecoveryCheckpointTuneZone = 0;
	vec2 RecoveryOriginalTarget{};
	vec2 RecoveryOriginalGoal{};
	char aRecoveryTargetMapName[sizeof(m_FentBotRecovery.m_aOriginalTargetMapName)]{};
	char aRecoveryRouteMapName[sizeof(m_FentBotRecovery.m_aOriginalRouteMapName)]{};

	bool ReadOk =
		Read(&Magic, sizeof(Magic)) &&
		Read(&Version, sizeof(Version)) &&
		Read(&CommandCount, sizeof(CommandCount)) &&
		Read(&WaypointCount, sizeof(WaypointCount)) &&
		Read(&FailureCount, sizeof(FailureCount)) &&
		Read(&CommandIndex, sizeof(CommandIndex)) &&
		Read(&CommandTicksRemaining, sizeof(CommandTicksRemaining)) &&
		Read(&WaypointIndex, sizeof(WaypointIndex)) &&
		Read(&DriftTicks, sizeof(DriftTicks)) &&
		Read(&StuckTicks, sizeof(StuckTicks)) &&
		Read(&UsingCustomTarget, sizeof(UsingCustomTarget)) &&
		Read(&SavedProgressPosition, sizeof(SavedProgressPosition)) &&
		Read(&SavedCurrentPosition, sizeof(SavedCurrentPosition)) &&
		Read(&SavedGoal, sizeof(SavedGoal)) &&
		Read(aStoredMapName, sizeof(aStoredMapName));

	if(ReadOk && (Version == 2 || Version == 3))
	{
		ReadOk =
			Read(&SavedDummy, sizeof(SavedDummy)) &&
			Read(&SavedPracticeActive, sizeof(SavedPracticeActive)) &&
			Read(&SavedPracticeLocalId, sizeof(SavedPracticeLocalId)) &&
			Read(&CurrentHasTarget, sizeof(CurrentHasTarget)) &&
			Read(&CurrentTarget, sizeof(CurrentTarget)) &&
			Read(aStoredTargetMapName, sizeof(aStoredTargetMapName)) &&
			Read(&HistoryCommandCount, sizeof(HistoryCommandCount)) &&
			Read(&HistoryWaypointCount, sizeof(HistoryWaypointCount)) &&
			Read(&RecoveryPhase, sizeof(RecoveryPhase)) &&
			Read(&RecoveryValid, sizeof(RecoveryValid)) &&
			Read(&RecoveryOriginalHasTarget, sizeof(RecoveryOriginalHasTarget)) &&
			Read(&RecoveryOriginalUsingCustomTarget, sizeof(RecoveryOriginalUsingCustomTarget)) &&
			Read(&RecoveryCheckpointPosition, sizeof(RecoveryCheckpointPosition)) &&
			Read(&RecoveryCheckpointCommandCount, sizeof(RecoveryCheckpointCommandCount)) &&
			Read(&RecoveryCheckpointWaypointCount, sizeof(RecoveryCheckpointWaypointCount)) &&
			Read(&RecoveryCheckpointTeleCheckpoint, sizeof(RecoveryCheckpointTeleCheckpoint)) &&
			Read(&RecoveryCheckpointMoveRestrictions, sizeof(RecoveryCheckpointMoveRestrictions)) &&
			Read(&RecoveryCheckpointTuneZone, sizeof(RecoveryCheckpointTuneZone)) &&
			Read(&RecoveryOriginalTarget, sizeof(RecoveryOriginalTarget)) &&
			Read(&RecoveryOriginalGoal, sizeof(RecoveryOriginalGoal)) &&
			Read(aRecoveryTargetMapName, sizeof(aRecoveryTargetMapName)) &&
			Read(aRecoveryRouteMapName, sizeof(aRecoveryRouteMapName));
	}
	else if(ReadOk && Version == 1)
	{
		SavedDummy = std::clamp(g_Config.m_ClDummy, 0, NUM_DUMMIES - 1);
		SavedPracticeActive = m_MacroPracticeActive ? 1 : 0;
		SavedPracticeLocalId = m_MacroPracticeActive ? m_MacroPracticeLocalId : -1;
	}
	else
		ReadOk = false;

	aStoredMapName[sizeof(aStoredMapName) - 1] = '\0';
	aStoredTargetMapName[sizeof(aStoredTargetMapName) - 1] = '\0';
	aRecoveryTargetMapName[sizeof(aRecoveryTargetMapName) - 1] = '\0';
	aRecoveryRouteMapName[sizeof(aRecoveryRouteMapName) - 1] = '\0';

	const bool RecoveryOnlySave = RecoveryPhase != (int32_t)EFentBotRecoveryPhase::NONE && RecoveryValid != 0 && CommandCount == 0 && WaypointCount == 0;
	const bool RecoveryOnlyIndicesValid = RecoveryOnlySave ? (CommandIndex == 0 && CommandTicksRemaining == 0 && WaypointIndex == 0) : (CommandCount > 0 && WaypointCount > 0 && CommandIndex >= 0 && (uint32_t)CommandIndex < CommandCount && CommandTicksRemaining > 0 && WaypointIndex >= 0 && (uint32_t)WaypointIndex < WaypointCount);
	const bool RecoveryMetadataValid = RecoveryPhase >= 0 && RecoveryPhase <= (int32_t)EFentBotRecoveryPhase::REPLAN_FROM_CHECKPOINT && RecoveryValid <= 1 && RecoveryOriginalHasTarget <= 1 && RecoveryOriginalUsingCustomTarget <= 1 && (RecoveryPhase == (int32_t)EFentBotRecoveryPhase::NONE || RecoveryValid != 0);
	const bool PositionsValid = IsFinitePosition(SavedProgressPosition) && IsFinitePosition(SavedCurrentPosition) && IsFinitePosition(SavedGoal) && IsFinitePosition(CurrentTarget) && IsFinitePosition(RecoveryCheckpointPosition) && IsFinitePosition(RecoveryOriginalTarget) && IsFinitePosition(RecoveryOriginalGoal);
	ReadOk = ReadOk && Magic == ProgressMagic && (Version == 1 || Version == 2 || Version == 3) && CommandCount <= MaxCommands && WaypointCount <= MaxWaypoints && FailureCount <= MaxFailures && RecoveryOnlyIndicesValid && UsingCustomTarget <= 1 && aStoredMapName[0] != '\0' && SavedDummy >= 0 && SavedDummy < NUM_DUMMIES && SavedPracticeActive <= 1 && CurrentHasTarget <= 1 && RecoveryMetadataValid && PositionsValid && (Version == 1 || (HistoryCommandCount <= MaxCommands && HistoryWaypointCount <= MaxWaypoints));

	std::vector<SAutoPassCommand> vHistoryCommands;
	std::vector<vec2> vHistoryWaypoints;
	std::vector<SAutoPassCommand> vCommands;
	std::vector<vec2> vWaypoints;
	std::vector<SAutoPassFailure> vFailures;
	uint64_t HistoryPathPoints = 0;
	uint64_t TotalPathPoints = 0;
	if(ReadOk && HistoryWaypointCount > 0)
	{
		vHistoryWaypoints.resize(HistoryWaypointCount);
		ReadOk = Read(vHistoryWaypoints.data(), vHistoryWaypoints.size() * sizeof(vec2)) && std::all_of(vHistoryWaypoints.begin(), vHistoryWaypoints.end(), IsFinitePosition);
	}
	if(ReadOk && HistoryCommandCount > 0)
	{
		vHistoryCommands.reserve(HistoryCommandCount);
		for(uint32_t Index = 0; Index < HistoryCommandCount && ReadOk; ++Index)
		{
			SAutoPassCommand Command;
			ReadOk = ReadCommand(Command, HistoryPathPoints);
			if(ReadOk)
				vHistoryCommands.push_back(std::move(Command));
		}
	}
	if(ReadOk && WaypointCount > 0)
	{
		vWaypoints.resize(WaypointCount);
		ReadOk = Read(vWaypoints.data(), vWaypoints.size() * sizeof(vec2)) && std::all_of(vWaypoints.begin(), vWaypoints.end(), IsFinitePosition);
	}
	if(ReadOk)
	{
		vCommands.reserve(CommandCount);
		for(uint32_t Index = 0; Index < CommandCount && ReadOk; ++Index)
		{
			SAutoPassCommand Command;
			ReadOk = ReadCommand(Command, TotalPathPoints);
			if(ReadOk)
				vCommands.push_back(std::move(Command));
		}
	}
	if(ReadOk && !RecoveryOnlySave)
	{
		uint64_t ExpectedWaypointCount = 1;
		bool HaveCompleteCommandSamples = true;
		for(const SAutoPassCommand &Command : vCommands)
		{
			if(Command.m_DurationTicks <= 0)
			{
				HaveCompleteCommandSamples = false;
				break;
			}
			ExpectedWaypointCount += (uint32_t)Command.m_DurationTicks;
			if(ExpectedWaypointCount > MaxWaypoints)
			{
				HaveCompleteCommandSamples = false;
				break;
			}
			HaveCompleteCommandSamples &= Command.m_vPathPositions.size() == (size_t)Command.m_DurationTicks;
		}
		if(ExpectedWaypointCount != vWaypoints.size())
		{
			// Older progress files stored a distance-deduplicated waypoint list.
			// Rebuild it from the per-tick path samples embedded in each command.
			if(!HaveCompleteCommandSamples || vWaypoints.empty())
			{
				io_close(File);
				GameClient()->Echo("Fentbot: старый прогресс не содержит покадровых точек для безопасного восстановления. Построй маршрут заново.");
				return false;
			}
			std::vector<vec2> vTickWaypoints;
			vTickWaypoints.reserve((size_t)ExpectedWaypointCount);
			vTickWaypoints.push_back(vWaypoints.front());
			for(const SAutoPassCommand &Command : vCommands)
				vTickWaypoints.insert(vTickWaypoints.end(),
					Command.m_vPathPositions.begin(), Command.m_vPathPositions.end());
			vWaypoints = std::move(vTickWaypoints);

			// The old waypoint cursor indexed the spatially deduplicated list.
			// Rebase it from the authoritative command/tick cursor before resume.
			if(CommandIndex < 0 || CommandIndex >= (int32_t)vCommands.size() ||
				CommandTicksRemaining <= 0 ||
				CommandTicksRemaining > vCommands[CommandIndex].m_DurationTicks)
			{
				io_close(File);
				GameClient()->Echo("Fentbot: позиция тика в старом сохранении некорректна. Построй маршрут заново.");
				return false;
			}
			uint64_t RebasedWaypointIndex = 1;
			for(int32_t Index = 0; Index < CommandIndex; ++Index)
				RebasedWaypointIndex += (uint32_t)vCommands[Index].m_DurationTicks;
			RebasedWaypointIndex += (uint32_t)(vCommands[CommandIndex].m_DurationTicks - CommandTicksRemaining);
			if(RebasedWaypointIndex >= vWaypoints.size())
			{
				io_close(File);
				GameClient()->Echo("Fentbot: не удалось восстановить индекс тика старого маршрута. Построй маршрут заново.");
				return false;
			}
			WaypointIndex = (int32_t)RebasedWaypointIndex;
		}
		else if(!HaveCompleteCommandSamples)
		{
			// If the saved waypoint array is already tick-aligned, it is the
			// authoritative source for rebuilding missing command path samples.
			size_t WaypointOffset = 1;
			for(SAutoPassCommand &Command : vCommands)
			{
				const size_t TickCount = (size_t)Command.m_DurationTicks;
				Command.m_vPathPositions.assign(
					vWaypoints.begin() + WaypointOffset,
					vWaypoints.begin() + WaypointOffset + TickCount);
				WaypointOffset += TickCount;
			}
		}
	}
	if(ReadOk)
	{
		vFailures.reserve(FailureCount);
		for(uint32_t Index = 0; Index < FailureCount; ++Index)
		{
			int32_t aFailure[6]{};
			if(!Read(aFailure, sizeof(aFailure)))
			{
				ReadOk = false;
				break;
			}
			SAutoPassFailure Failure;
			Failure.m_TileIndex = aFailure[0];
			Failure.m_Direction = aFailure[1];
			Failure.m_Jump = aFailure[2];
			Failure.m_Hook = aFailure[3];
			Failure.m_AimSector = aFailure[4];
			if(Failure.m_TileIndex < 0 || Failure.m_Direction < -1 || Failure.m_Direction > 1 ||
				(Failure.m_Jump != 0 && Failure.m_Jump != 1) ||
				(Failure.m_Hook != 0 && Failure.m_Hook != 1) ||
				Failure.m_AimSector < 0 || Failure.m_AimSector >= 36 ||
				aFailure[5] < 1 || aFailure[5] > 8)
			{
				ReadOk = false;
				break;
			}
			Failure.m_FailureCount = aFailure[5];
			vFailures.push_back(Failure);
		}
	}
	io_close(File);
	if(!ReadOk || vCommands.size() != CommandCount || vHistoryCommands.size() != HistoryCommandCount)
	{
		GameClient()->Echo("Fentbot: файл прогресса повреждён или имеет неподдерживаемый формат.");
		return false;
	}

	const char *pCurrentMap = GameClient()->Map()->BaseName();
	if(str_comp_nocase(aStoredMapName, pCurrentMap) != 0)
	{
		GameClient()->Echo("Fentbot: сохранённый маршрут относится к другой карте.");
		return false;
	}
	const int Dummy = std::clamp(g_Config.m_ClDummy, 0, NUM_DUMMIES - 1);
	if(Dummy != SavedDummy)
	{
		if(SavedDummy == 0)
			GameClient()->Echo("Fentbot: сохранение привязано к основному ти. Переключись на основной слот и повтори.");
		else
			GameClient()->Echo("Fentbot: сохранение привязано к дамми. Переключись на слот дамми и повтори.");
		return false;
	}
	if((SavedPracticeActive != 0) != m_MacroPracticeActive ||
		(m_MacroPracticeActive && SavedPracticeLocalId != m_MacroPracticeLocalId))
	{
		GameClient()->Echo("Fentbot: сохранение относится к другому FP-контексту. Восстанови тот же локальный мир.");
		return false;
	}

	const int ClientId = m_MacroPracticeActive ? m_MacroPracticeLocalId : GameClient()->m_aLocalIds[Dummy];
	CGameWorld &ResumeWorld = m_MacroPracticeActive ? m_MacroPracticeWorld : GameClient()->m_PredictedWorld;
	CCharacter *pCharacter = ResumeWorld.GetCharacterById(ClientId);
	if(!pCharacter || distance(pCharacter->Core()->m_Pos, SavedCurrentPosition) > 32.0f)
	{
		GameClient()->Echo("Fentbot: позиция не совпадает с последней сохранённой точкой. Сначала верни тии к точке сохранения.");
		return false;
	}

	m_vAutoPassCommands = std::move(vCommands);
	m_vAutoPassWaypoints = std::move(vWaypoints);
	m_vFentBotHistoryCommands = std::move(vHistoryCommands);
	m_vFentBotHistoryWaypoints = std::move(vHistoryWaypoints);
	m_vAutoPassFailures = std::move(vFailures);
	m_AutoPassCommandIndex = RecoveryOnlySave ? 0 : CommandIndex;
	m_AutoPassCommandTicksRemaining = 0;
	if(!RecoveryOnlySave)
		m_AutoPassCommandTicksRemaining = std::min(CommandTicksRemaining, m_vAutoPassCommands[CommandIndex].m_DurationTicks);
	m_AutoPassWaypointIndex = RecoveryOnlySave ? 0 : WaypointIndex;
	m_AutoPassDriftTicks = std::clamp(DriftTicks, 0, SERVER_TICK_SPEED * 10);
	m_AutoPassStuckTicks = std::clamp(StuckTicks, 0, SERVER_TICK_SPEED * 10);
	m_AutoPassLastProgressPosition = SavedCurrentPosition;
	m_AutoPassGoal = SavedGoal;
	m_AutoPassUsingCustomTarget = UsingCustomTarget != 0;
	m_AutoPassHasTarget = CurrentHasTarget != 0;
	m_AutoPassTarget = CurrentTarget;
	str_copy(m_aAutoPassTargetMapName, aStoredTargetMapName, sizeof(m_aAutoPassTargetMapName));
	str_copy(m_aAutoPassMapName, aStoredMapName, sizeof(m_aAutoPassMapName));
	m_AutoPassReplanPending = false;
	m_AutoPassRetryAfter = 0;
	m_AutoPassGrenadePhase = 0;
	m_AutoPassLastProcessedTick = Client()->PredGameTick(Dummy);
	if(m_MacroPracticeActive)
		m_AutoPassLastProcessedTick = m_MacroPracticeWorld.GameTick();
	m_FentBotRecoveryPhase = (EFentBotRecoveryPhase)RecoveryPhase;
	m_FentBotRecovery = {};
	m_FentBotRecovery.m_Valid = RecoveryValid != 0;
	m_FentBotRecovery.m_OriginalHasTarget = RecoveryOriginalHasTarget != 0;
	m_FentBotRecovery.m_OriginalUsingCustomTarget = RecoveryOriginalUsingCustomTarget != 0;
	m_FentBotRecovery.m_Checkpoint.m_Position = RecoveryCheckpointPosition;
	m_FentBotRecovery.m_Checkpoint.m_CommandCount = (size_t)RecoveryCheckpointCommandCount;
	m_FentBotRecovery.m_Checkpoint.m_WaypointCount = (size_t)RecoveryCheckpointWaypointCount;
	m_FentBotRecovery.m_Checkpoint.m_TeleCheckpoint = RecoveryCheckpointTeleCheckpoint;
	m_FentBotRecovery.m_Checkpoint.m_MoveRestrictions = RecoveryCheckpointMoveRestrictions;
	m_FentBotRecovery.m_Checkpoint.m_TuneZone = RecoveryCheckpointTuneZone;
	m_FentBotRecovery.m_OriginalTarget = RecoveryOriginalTarget;
	m_FentBotRecovery.m_OriginalGoal = RecoveryOriginalGoal;
	str_copy(m_FentBotRecovery.m_aOriginalTargetMapName, aRecoveryTargetMapName,
		sizeof(m_FentBotRecovery.m_aOriginalTargetMapName));
	str_copy(m_FentBotRecovery.m_aOriginalRouteMapName, aRecoveryRouteMapName,
		sizeof(m_FentBotRecovery.m_aOriginalRouteMapName));
	m_FentBotLastProgressSaveTime = 0;
	if(RecoveryOnlySave)
	{
		m_AutoPassHasTarget = RecoveryOriginalHasTarget != 0;
		m_AutoPassTarget = RecoveryOriginalTarget;
		if(RecoveryPhase == (int32_t)EFentBotRecoveryPhase::RETURN_TO_CHECKPOINT)
		{
			m_AutoPassHasTarget = true;
			m_AutoPassTarget = RecoveryCheckpointPosition;
		}
		if(RecoveryPhase == (int32_t)EFentBotRecoveryPhase::RETURN_TO_CHECKPOINT)
			str_copy(m_aAutoPassTargetMapName, aStoredMapName, sizeof(m_aAutoPassTargetMapName));
		else
			str_copy(m_aAutoPassTargetMapName, aRecoveryTargetMapName, sizeof(m_aAutoPassTargetMapName));
		m_AutoPassUsingCustomTarget = RecoveryOriginalUsingCustomTarget != 0;
		m_AutoPassGoal = RecoveryOriginalGoal;
		m_FentBotPlanningCoreValid = false;
		m_FentBotPlanningComplete = false;
		m_FentBotPlanningOnly = true;
		m_FentBotRouteReady = false;
		m_FentBotActive = true;
		m_AutoPassReplanPending = true;
		m_AutoPassRetryAfter = 0;
		m_AutoPassAutoStartPlanning = true;
		m_AutoPassAutoStartPlanningStartTick = Client()->PredGameTick(Dummy);
		if(m_MacroPracticeActive)
			m_AutoPassAutoStartPlanningStartTick = m_MacroPracticeWorld.GameTick();
		m_AutoPassLastProcessedTick = m_AutoPassAutoStartPlanningStartTick;
		g_Config.m_ClAutoPass = 1;
		GameClient()->Echo("Fentbot: сохранённая фаза отката восстановлена; продолжаю с контрольной точки.");
		return true;
	}
	m_FentBotPlanningComplete = true;
	m_FentBotPlanningOnly = false;
	m_FentBotRouteReady = true;
	m_FentBotActive = false;
	StartFentBot();
	if(m_FentBotActive)
		GameClient()->Echo("Fentbot: прогресс, история и слот восстановлены; продолжаю с сохранённого тика.");
	return m_FentBotActive;
}

void CControls::ConFentBotSaveProgress(IConsole::IResult *pResult, void *pUserData)
{
	(void)pResult;
	CControls *pSelf = static_cast<CControls *>(pUserData);
	if(!pSelf->SaveFentBotProgress(true))
		pSelf->GameClient()->Echo("Fentbot: нет активного маршрута для сохранения или запись файла не удалась.");
}

void CControls::ConFentBotResumeProgress(IConsole::IResult *pResult, void *pUserData)
{
	(void)pResult;
	static_cast<CControls *>(pUserData)->LoadFentBotProgress();
}
