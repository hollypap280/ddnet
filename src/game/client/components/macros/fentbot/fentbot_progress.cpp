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
	constexpr uint32_t ProgressVersion = 2;
	constexpr uint32_t MaxCommands = 200000;
	constexpr uint32_t MaxWaypoints = 2000000;
	constexpr uint32_t MaxPathPoints = 2000000;
	constexpr uint32_t MaxFailures = 512;

	if((!m_FentBotActive && !m_FentBotRouteReady) || m_vAutoPassCommands.empty() || m_vAutoPassWaypoints.empty() ||
		m_AutoPassCommandIndex < 0 || m_AutoPassCommandIndex >= (int)m_vAutoPassCommands.size() ||
		m_AutoPassWaypointIndex < 0 || m_AutoPassWaypointIndex >= (int)m_vAutoPassWaypoints.size() ||
		m_AutoPassCommandTicksRemaining <= 0)
		return false;
	if(m_vAutoPassCommands.size() > MaxCommands || m_vAutoPassWaypoints.size() > MaxWaypoints ||
		m_vFentBotHistoryCommands.size() > MaxCommands || m_vFentBotHistoryWaypoints.size() > MaxWaypoints ||
		m_vAutoPassFailures.size() > MaxFailures)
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

	uint64_t TotalPathPoints = 0;
	for(const SAutoPassCommand &Command : m_vAutoPassCommands)
	{
		if(Command.m_DurationTicks <= 0 || Command.m_vPathPositions.size() > MaxPathPoints)
			return false;
		TotalPathPoints += Command.m_vPathPositions.size();
		if(TotalPathPoints > MaxPathPoints)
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
	if(Written)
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
		GameClient()->Echo("Fentbot: прогресс маршрута сохранён в fentbot/progress.bin.");
	return true;
}

bool CControls::LoadFentBotProgress()
{
	constexpr uint32_t ProgressMagic = 0x544E4546;
	constexpr uint32_t ProgressVersion = 2;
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

	aStoredMapName[sizeof(aStoredMapName) - 1] = '\0';
	auto IsFinitePosition = [](vec2 Position) {
		return std::isfinite(Position.x) && std::isfinite(Position.y);
	};
	ReadOk =
		ReadOk && Magic == ProgressMagic && Version == ProgressVersion &&
		CommandCount > 0 && CommandCount <= MaxCommands &&
		WaypointCount > 0 && WaypointCount <= MaxWaypoints &&
		FailureCount <= MaxFailures && CommandIndex >= 0 &&
		(uint32_t)CommandIndex < CommandCount && CommandTicksRemaining > 0 &&
		WaypointIndex >= 0 && (uint32_t)WaypointIndex < WaypointCount &&
		UsingCustomTarget <= 1 && aStoredMapName[0] != '\0' &&
		IsFinitePosition(SavedProgressPosition) && IsFinitePosition(SavedCurrentPosition) &&
		IsFinitePosition(SavedGoal);

	std::vector<SAutoPassCommand> vCommands;
	std::vector<vec2> vWaypoints;
	std::vector<SAutoPassFailure> vFailures;
	if(ReadOk)
	{
		vWaypoints.resize(WaypointCount);
		ReadOk = Read(vWaypoints.data(), vWaypoints.size() * sizeof(vec2));
		ReadOk = ReadOk && std::all_of(vWaypoints.begin(), vWaypoints.end(), IsFinitePosition);
	}
	uint64_t TotalPathPoints = 0;
	if(ReadOk)
	{
		vCommands.reserve(CommandCount);
		for(uint32_t Index = 0; Index < CommandCount && ReadOk; ++Index)
		{
			SAutoPassCommand Command;
			int32_t Direction = 0;
			int32_t Jump = 0;
			int32_t Hook = 0;
			int32_t TargetX = 1;
			int32_t TargetY = 0;
			int32_t DurationTicks = 0;
			uint8_t GrenadeBoost = 0;
			int32_t GrenadeWaitTicks = 0;
			uint32_t PathPointCount = 0;
			ReadOk =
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
				break;
			TotalPathPoints += PathPointCount;
			if(Direction < -1 || Direction > 1 || (Jump != 0 && Jump != 1) ||
				(Hook != 0 && Hook != 1) || DurationTicks <= 0 ||
				GrenadeBoost > 1 || GrenadeWaitTicks < 0 || GrenadeWaitTicks > 500 ||
				TotalPathPoints > MaxPathPoints || !IsFinitePosition(Command.m_EndPosition) ||
				!IsFinitePosition(Command.m_GrenadeAim))
			{
				ReadOk = false;
				break;
			}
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
				ReadOk = Read(Command.m_vPathPositions.data(), (size_t)PathPointCount * sizeof(vec2));
				ReadOk = ReadOk && std::all_of(Command.m_vPathPositions.begin(), Command.m_vPathPositions.end(), IsFinitePosition);
			}
			if(ReadOk)
				vCommands.push_back(std::move(Command));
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
	if(!ReadOk || vCommands.size() != CommandCount)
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
	m_vAutoPassFailures = std::move(vFailures);
	m_AutoPassCommandIndex = CommandIndex;
	m_AutoPassCommandTicksRemaining = std::min(CommandTicksRemaining,
		m_vAutoPassCommands[CommandIndex].m_DurationTicks);
	m_AutoPassWaypointIndex = WaypointIndex;
	m_AutoPassDriftTicks = std::clamp(DriftTicks, 0, SERVER_TICK_SPEED * 10);
	m_AutoPassStuckTicks = std::clamp(StuckTicks, 0, SERVER_TICK_SPEED * 10);
	m_AutoPassLastProgressPosition = SavedCurrentPosition;
	m_AutoPassGoal = SavedGoal;
	m_AutoPassUsingCustomTarget = UsingCustomTarget != 0;
	str_copy(m_aAutoPassMapName, aStoredMapName, sizeof(m_aAutoPassMapName));
	m_AutoPassReplanPending = false;
	m_AutoPassRetryAfter = 0;
	m_AutoPassGrenadePhase = 0;
	m_AutoPassLastProcessedTick = Client()->PredGameTick(Dummy);
	m_FentBotPlanningComplete = true;
	m_FentBotPlanningOnly = false;
	m_FentBotRouteReady = true;
	m_FentBotActive = false;
	m_FentBotLastProgressSaveTime = 0;
	StartFentBot();
	if(m_FentBotActive)
		GameClient()->Echo("Fentbot: сохранённый прогресс восстановлен, продолжаю с сохранённого тика.");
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
