#include "controls.h"

#include <base/color.h>
#include <base/str.h>
#include <base/time.h>
#include <base/vmath.h>

#include <engine/graphics.h>
#include <engine/shared/config.h>

#include <game/client/gameclient.h>

#include <algorithm>
#include <cmath>
#include <vector>

namespace
{
	constexpr int DRAW_CAP_STEPS = 16;

	void AddBrushCap(std::vector<IGraphics::CFreeformItem> &Quads, const vec2 &Center, float Radius)
	{
		const float StepAngle = 2.0f * pi / DRAW_CAP_STEPS;
		for(int Step = 0; Step < DRAW_CAP_STEPS; ++Step)
		{
			const float AngleA = Step * StepAngle;
			const float AngleB = (Step + 1) * StepAngle;
			const vec2 A = Center + vec2(std::cos(AngleA), std::sin(AngleA)) * Radius;
			const vec2 B = Center + vec2(std::cos(AngleB), std::sin(AngleB)) * Radius;
			Quads.emplace_back(Center, A, B, B);
		}
	}
}

void CControls::CommitVortDrawStroke()
{
	std::vector<SVortDrawSegment> &Segments = m_VortDrawActiveChallengeLayer ?
								      m_vFenbotChallengeDrawSegments :
								      m_vVortDrawSegments;
	const size_t Count = std::min(m_vVortDrawCirclePreviewSegments.size(), MAX_VORT_DRAW_SEGMENTS);
	if(Count > 0)
	{
		const size_t Overflow = Segments.size() + Count > MAX_VORT_DRAW_SEGMENTS ?
						Segments.size() + Count - MAX_VORT_DRAW_SEGMENTS :
						0;
		if(Overflow > 0)
			Segments.erase(Segments.begin(), Segments.begin() + Overflow);
		Segments.insert(Segments.end(),
			m_vVortDrawCirclePreviewSegments.begin(), m_vVortDrawCirclePreviewSegments.begin() + Count);
	}
	m_vVortDrawCirclePreviewSegments.clear();
	m_VortDrawCircleRadius = 0.0f;
	m_VortDrawCircleStrokeActive = false;
}

void CControls::StopVortDrawStroke()
{
	if(m_VortDrawStrokeActive)
		CommitVortDrawStroke();
	const int64_t ReleasedAt = time_get();
	std::vector<SVortDrawSegment> &Segments = m_VortDrawActiveChallengeLayer ?
								      m_vFenbotChallengeDrawSegments :
								      m_vVortDrawSegments;
	for(SVortDrawSegment &Segment : Segments)
		if(Segment.m_CreatedTime == 0)
			Segment.m_CreatedTime = ReleasedAt;
	m_VortDrawStrokeActive = false;
	m_VortDrawActiveChallengeLayer = false;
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
		m_vFenbotChallengeDrawSegments.clear();
		m_vVortDrawCirclePreviewSegments.clear();
		m_VortDrawStrokeActive = false;
		m_VortDrawCircleStrokeActive = false;
		m_VortDrawActiveChallengeLayer = false;
		m_VortDrawActiveKey = 0;
		m_VortDrawCircleRadius = 0.0f;
		str_copy(m_aVortDrawMapName, pMapName);
	}
	const vec2 CameraOrigin = GameClient()->m_Camera.m_Center;
	return CameraOrigin + (m_aTargetPos[Dummy] - CameraOrigin) * GameClient()->m_Camera.m_Zoom;
}

void CControls::RenderMapRouteDrawing()
{
	const char *pMapName = GameClient()->Map() ? GameClient()->Map()->BaseName() : "";
	if(str_comp_nocase(m_aVortDrawMapName, pMapName) != 0)
	{
		m_vVortDrawSegments.clear();
		m_vFenbotChallengeDrawSegments.clear();
		m_vVortDrawCirclePreviewSegments.clear();
		m_VortDrawStrokeActive = false;
		m_VortDrawCircleStrokeActive = false;
		m_VortDrawActiveChallengeLayer = false;
		m_VortDrawActiveKey = 0;
		m_VortDrawCircleRadius = 0.0f;
		str_copy(m_aVortDrawMapName, pMapName);
	}

	if(m_vVortDrawSegments.empty() && m_vFenbotChallengeDrawSegments.empty() &&
		m_vVortDrawCirclePreviewSegments.empty())
		return;

	static std::vector<IGraphics::CFreeformItem> s_vStrokeQuads;
	static std::vector<IGraphics::CFreeformItem> s_vRoundCaps;
	const float Radius = std::clamp((float)g_Config.m_ClVortDrawWidth, 1.0f, 10.0f) * 0.5f;
	constexpr size_t MAX_SEGMENTS = MAX_VORT_DRAW_SEGMENTS;

	auto RenderLayer = [&](const std::vector<SVortDrawSegment> &Segments, bool IncludePreview,
					   ColorRGBA DrawColor) {
		const size_t PreviewCount = IncludePreview ? m_vVortDrawCirclePreviewSegments.size() : 0;
		const size_t SegmentTotal = std::min(Segments.size() + PreviewCount, MAX_SEGMENTS);
		if(SegmentTotal == 0)
			return;

		s_vStrokeQuads.clear();
		s_vRoundCaps.clear();
		if(s_vStrokeQuads.capacity() < SegmentTotal)
			s_vStrokeQuads.reserve(SegmentTotal);
		const size_t CapReserve = std::min(SegmentTotal * (size_t)DRAW_CAP_STEPS, MAX_VORT_DRAW_JOIN_TRIANGLES);
		if(s_vRoundCaps.capacity() < CapReserve)
			s_vRoundCaps.reserve(CapReserve);

		size_t RemainingSegments = SegmentTotal;
		auto DrawStroke = [&](const std::vector<SVortDrawSegment> &Stroke) {
			const size_t Count = std::min(Stroke.size(), RemainingSegments);
			RemainingSegments -= Count;
			for(size_t Index = 0; Index < Count; ++Index)
			{
				const SVortDrawSegment &Segment = Stroke[Index];
				const vec2 Delta = Segment.m_To - Segment.m_From;
				const float SegmentLength = length(Delta);
				if(SegmentLength < 0.1f)
					continue;

				const vec2 Direction = Delta / SegmentLength;
				const vec2 Normal(-Direction.y, Direction.x);
				const vec2 Side = Normal * Radius;
				const vec2 Start = Segment.m_From - Direction * Radius;
				const vec2 End = Segment.m_To + Direction * Radius;
				s_vStrokeQuads.emplace_back(Start + Side, End + Side, Start - Side, End - Side);

				const bool NewRun = Index == 0 || distance(Stroke[Index - 1].m_To, Segment.m_From) > 0.5f;
				const bool EndRun = Index + 1 == Count || distance(Segment.m_To, Stroke[Index + 1].m_From) > 0.5f;
				if(s_vRoundCaps.size() + (NewRun + EndRun) * DRAW_CAP_STEPS <= MAX_VORT_DRAW_JOIN_TRIANGLES)
				{
					if(NewRun)
						AddBrushCap(s_vRoundCaps, Segment.m_From, Radius);
					if(EndRun)
						AddBrushCap(s_vRoundCaps, Segment.m_To, Radius);
				}
			}
		};

		DrawStroke(Segments);
		if(IncludePreview)
			DrawStroke(m_vVortDrawCirclePreviewSegments);
		if(s_vStrokeQuads.empty())
			return;

		Graphics()->TextureClear();
		Graphics()->QuadsBegin();
		Graphics()->SetColor(DrawColor.r, DrawColor.g, DrawColor.b, DrawColor.a);
		Graphics()->QuadsDrawFreeform(s_vStrokeQuads.data(), (int)s_vStrokeQuads.size());
		if(!s_vRoundCaps.empty())
			Graphics()->QuadsDrawFreeform(s_vRoundCaps.data(), (int)s_vRoundCaps.size());
		Graphics()->QuadsEnd();
		Graphics()->SetColor(1.0f, 1.0f, 1.0f, 1.0f);
	};

	const ColorRGBA GreenColor(0.18f, 0.88f, 0.28f, 1.0f);
	const ColorRGBA RedColor(0.92f, 0.12f, 0.12f, 1.0f);
	RenderLayer(m_vVortDrawSegments, !m_VortDrawActiveChallengeLayer, GreenColor);
	RenderLayer(m_vFenbotChallengeDrawSegments, m_VortDrawActiveChallengeLayer, RedColor);
}
