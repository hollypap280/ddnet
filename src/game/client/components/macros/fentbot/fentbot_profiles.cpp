/* (c) Magnus Auvinen. See licence.txt in the root of the distribution for more information. */
/* If you are missing that file, acquire a complete release at teeworlds.com.                */
#include "../../controls.h"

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

// [FENBOT / PROFILES] persisted per-map hint loading and named planner profiles.

void CControls::LoadFentBotHints(const char *pMapName, int Width, int Height)
{
	const int64_t Count64 = (int64_t)Width * Height;
	if(!pMapName || Width <= 0 || Height <= 0 || Count64 <= 0 || Count64 > 500000)
		return;
	if(str_comp_nocase(m_aFentBotHintsMapName, pMapName) == 0 &&
		m_vFentBotHintTiles.size() == (size_t)Count64)
		return;
	m_vFentBotHintTiles.assign((size_t)Count64, 0);
	str_copy(m_aFentBotHintsMapName, pMapName, sizeof(m_aFentBotHintsMapName));
	char aPath[128];
	str_format(aPath, sizeof(aPath), "fentbot_hints/%s.bin", pMapName);
	IOHANDLE File = Storage()->OpenFile(aPath, IOFLAG_READ, IStorage::TYPE_SAVE);
	if(!File)
		return;
	constexpr uint32_t HINT_MAGIC = 0x544E4546;
	uint32_t Magic = 0;
	int StoredWidth = 0;
	int StoredHeight = 0;
	const bool HeaderOk = io_read(File, &Magic, sizeof(Magic)) == sizeof(Magic) &&
			      io_read(File, &StoredWidth, sizeof(StoredWidth)) == sizeof(StoredWidth) &&
			      io_read(File, &StoredHeight, sizeof(StoredHeight)) == sizeof(StoredHeight);
	const bool DimensionsOk = HeaderOk && Magic == HINT_MAGIC && StoredWidth == Width && StoredHeight == Height;
	if(DimensionsOk)
		io_read(File, m_vFentBotHintTiles.data(), (int64_t)m_vFentBotHintTiles.size());
	io_close(File);
}

const char *CControls::FentBotProfileName() const
{
	switch(std::clamp(g_Config.m_ClFentBotProfile, 0, 2))
	{
	case 0: return "CORE-SPEED";
	case 1: return "BALANCED";
	default: return "PRECISION";
	}
}
