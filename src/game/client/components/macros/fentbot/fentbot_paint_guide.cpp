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

// [FENBOT / PAINT-GUIDE] independent map-space brush rendering.

void CControls::CommitVortDrawStroke()
{
	if(m_VortDrawCircleStrokeActive && !m_vVortDrawCirclePreviewSegments.empty())
	{
		const size_t IncomingSegments = std::min(m_vVortDrawCirclePreviewSegments.size(), MAX_VORT_DRAW_SEGMENTS);
		if(m_vVortDrawSegments.size() + IncomingSegments > MAX_VORT_DRAW_SEGMENTS)
		{
			const size_t RemoveCount = std::min(m_vVortDrawSegments.size(),
				m_vVortDrawSegments.size() + IncomingSegments - MAX_VORT_DRAW_SEGMENTS);
			m_vVortDrawSegments.erase(m_vVortDrawSegments.begin(),
				m_vVortDrawSegments.begin() + RemoveCount);
		}
		m_vVortDrawSegments.insert(m_vVortDrawSegments.end(),
			m_vVortDrawCirclePreviewSegments.begin(), m_vVortDrawCirclePreviewSegments.begin() + IncomingSegments);
	}
	m_vVortDrawCirclePreviewSegments.clear();
	m_VortDrawCircleRadius = 0.0f;
	m_VortDrawCircleStrokeActive = false;
}

void CControls::StopVortDrawStroke()
{
	if(m_VortDrawStrokeActive)
		CommitVortDrawStroke();
	const int64_t Now = time_get();
	for(SVortDrawSegment &Segment : m_vVortDrawSegments)
	{
		if(Segment.m_CreatedTime == 0)
			Segment.m_CreatedTime = Now;
	}
	m_VortDrawStrokeActive = false;
	m_VortDrawActiveKey = 0;
	m_VortDrawCircleRadius = 0.0f;
	m_vVortDrawCirclePreviewSegments.clear();
}

vec2 CControls::VortDrawCursorWorld(int Dummy)
{
	Dummy = std::clamp(Dummy, 0, NUM_DUMMIES - 1);
	const char *pMapName = GameClient()->Map() ? GameClient()->Map()->BaseName() : "";
	if(str_comp_nocase(m_aVortDrawMapName, pMapName) != 0)
	{
		m_vVortDrawSegments.clear();
		m_vVortDrawCirclePreviewSegments.clear();
		m_vAutoPassGuideWaypoints.clear();
		m_AutoPassGuideWaypointIndex = 0;
		m_VortDrawStrokeActive = false;
		m_VortDrawCircleStrokeActive = false;
		m_VortDrawCircleRadius = 0.0f;
		str_copy(m_aVortDrawMapName, pMapName);
		str_copy(m_aAutoPassGuideMapName, pMapName);
	}

	// Use the same camera/zoom transform as DDNet's normal cursor-to-world
	// conversion. This covers both free spectator and followed spectator modes.
	const vec2 CameraCenter = GameClient()->m_Camera.m_Center;
	const vec2 TargetPosition = m_aTargetPos[Dummy];
	return CameraCenter + (TargetPosition - CameraCenter) * GameClient()->m_Camera.m_Zoom;
}

void CControls::RenderFentBotPaintGuide()
{
	const char *pDrawMapName = GameClient()->Map() ? GameClient()->Map()->BaseName() : "";
	if(str_comp_nocase(m_aVortDrawMapName, pDrawMapName) != 0)
	{
		m_vVortDrawSegments.clear();
		m_VortDrawStrokeActive = false;
		str_copy(m_aVortDrawMapName, pDrawMapName);
	}
	const int64_t DrawLifetimeSeconds = std::clamp(g_Config.m_ClVortDrawDuration, 1, 300);
	const int64_t ExpireBefore = time_get() - DrawLifetimeSeconds * time_freq();
	auto IsExpired = [ExpireBefore](const SVortDrawSegment &Segment) {
		return Segment.m_CreatedTime > 0 && Segment.m_CreatedTime <= ExpireBefore;
	};
	m_vVortDrawSegments.erase(std::remove_if(m_vVortDrawSegments.begin(), m_vVortDrawSegments.end(), IsExpired), m_vVortDrawSegments.end());
	if(!m_vVortDrawSegments.empty() || !m_vVortDrawCirclePreviewSegments.empty())
	{
		std::vector<IGraphics::CFreeformItem> vDrawQuads;
		std::vector<IGraphics::CFreeformItem> vDrawJoins;
		vDrawQuads.reserve(m_vVortDrawSegments.size() + m_vVortDrawCirclePreviewSegments.size());
		vDrawJoins.reserve(std::min((vDrawQuads.capacity() + 1) * 24, MAX_VORT_DRAW_JOIN_TRIANGLES));
		const float Width = std::clamp((float)g_Config.m_ClVortDrawWidth, 1.0f, 10.0f);
		const float HalfWidth = Width * 0.5f;
		const auto AddRoundJoin = [&](const vec2 &Center) {
			constexpr int BrushCircleSegments = 12;
			if(vDrawJoins.size() + BrushCircleSegments > MAX_VORT_DRAW_JOIN_TRIANGLES)
				return;
			for(int Step = 0; Step < BrushCircleSegments; ++Step)
			{
				const float Angle0 = 2.0f * pi * Step / BrushCircleSegments;
				const float Angle1 = 2.0f * pi * (Step + 1) / BrushCircleSegments;
				const vec2 Point0 = Center + vec2(std::cos(Angle0), std::sin(Angle0)) * HalfWidth;
				const vec2 Point1 = Center + vec2(std::cos(Angle1), std::sin(Angle1)) * HalfWidth;
				// A degenerate fourth vertex turns the freeform quad into one
				// triangle, building a filled round cap without texture assets.
				vDrawJoins.emplace_back(Center, Point0, Point1, Point1);
			}
		};
		const auto AddStrokeSegments = [&](const std::vector<SVortDrawSegment> &vSegments) {
			const size_t SegmentCount = std::min(vSegments.size(), MAX_VORT_DRAW_SEGMENTS);
			for(size_t Index = 0; Index < SegmentCount; ++Index)
			{
				const SVortDrawSegment &Segment = vSegments[Index];
				const vec2 Delta = Segment.m_To - Segment.m_From;
				const float SegmentLength = length(Delta);
				if(SegmentLength < 0.1f)
					continue;
				const vec2 Direction = Delta / SegmentLength;
				const vec2 Normal(-Direction.y, Direction.x);
				const vec2 Offset = Normal * HalfWidth;
				// Overlap adjacent segments so turns have no tiny triangular pinholes.
				const vec2 From = Segment.m_From - Direction * HalfWidth;
				const vec2 To = Segment.m_To + Direction * HalfWidth;
				vDrawQuads.emplace_back(From + Offset, To + Offset,
					From - Offset, To - Offset);
				bool StartOfStroke = Index == 0;
				if(!StartOfStroke)
					StartOfStroke = distance(vSegments[Index - 1].m_To, Segment.m_From) > 0.5f;
				bool EndOfStroke = Index + 1 == SegmentCount;
				if(!EndOfStroke)
					EndOfStroke = distance(Segment.m_To, vSegments[Index + 1].m_From) > 0.5f;
				if(StartOfStroke)
					AddRoundJoin(Segment.m_From);
				if(EndOfStroke)
					AddRoundJoin(Segment.m_To);
			}
		};
		AddStrokeSegments(m_vVortDrawSegments);
		AddStrokeSegments(m_vVortDrawCirclePreviewSegments);
		if(!vDrawQuads.empty())
		{
			const ColorRGBA DrawColor = color_cast<ColorRGBA>(ColorHSLA(g_Config.m_ClVortDrawColor, true));
			Graphics()->TextureClear();
			Graphics()->QuadsBegin();
			Graphics()->SetColor(DrawColor.r, DrawColor.g, DrawColor.b, DrawColor.a);
			Graphics()->QuadsDrawFreeform(vDrawQuads.data(), (int)vDrawQuads.size());
			if(!vDrawJoins.empty())
				Graphics()->QuadsDrawFreeform(vDrawJoins.data(), (int)vDrawJoins.size());
			Graphics()->QuadsEnd();
			Graphics()->SetColor(1.0f, 1.0f, 1.0f, 1.0f);
		}
	}
}
