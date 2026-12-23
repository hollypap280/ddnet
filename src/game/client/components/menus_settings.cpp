/* (c) Magnus Auvinen. See licence.txt in the root of the distribution for more information. */
/* If you are missing that file, acquire a complete release at teeworlds.com.                */
#include "menus.h"

#include <base/dbg.h>
#include <base/math.h>
#include <base/str.h>
#include <base/time.h>

#include <engine/graphics.h>
#include <engine/input.h>
#include <engine/shared/config.h>

#include <game/client/components/binds.h>
#include <game/client/components/key_binder.h>
#include <game/client/components/menu_background.h>
#include <game/client/gameclient.h>
#include <game/client/ui.h>
#include <game/client/ui_scrollregion.h>
#include <game/localization.h>

#include <algorithm>
#include <cctype>
#include <iterator>
#include <string>
#include <vector>

void CMenus::SetNeedSendInfo()
{
	if(m_Dummy)
		m_NeedSendDummyinfo = true;
	else
		m_NeedSendinfo = true;
}

void CMenus::RenderSettings(CUIRect MainView)
{
	// render background
	CUIRect Button, TabBar, RestartBar;
	MainView.VSplitRight(120.0f, &MainView, &TabBar);
	MainView.Draw(ms_ColorTabbarActive, IGraphics::CORNER_B, 10.0f);
	MainView.Margin(20.0f, &MainView);

	const bool NeedRestart = m_NeedRestartGraphics || m_NeedRestartSound || m_NeedRestartUpdate;
	if(NeedRestart)
	{
		MainView.HSplitBottom(20.0f, &MainView, &RestartBar);
		MainView.HSplitBottom(10.0f, &MainView, nullptr);
	}

	TabBar.HSplitTop(50.0f, &Button, &TabBar);
	Button.Draw(ms_ColorTabbarActive, IGraphics::CORNER_BR, 10.0f);

	const char *apTabs[SETTINGS_LENGTH] = {
		Localize("Language"),
		Localize("General"),
		Localize("Player"),
		Client()->IsSixup() ? "Tee 0.7" : Localize("Tee"),
		Localize("Appearance"),
		Localize("Controls"),
		Localize("Graphics"),
		Localize("Sound"),
		Localize("DDNet"),
		Localize("Assets"),
		Localize("Credits"),
		Localize("Игровые функции"),
		Localize("Макросы"),
		Localize("Кнопки")};
	static CButtonContainer s_aTabButtons[SETTINGS_LENGTH];

	for(int i = 0; i < SETTINGS_LENGTH; i++)
	{
		TabBar.HSplitTop(10.0f, nullptr, &TabBar);
		TabBar.HSplitTop(26.0f, &Button, &TabBar);
		if(DoButton_MenuTab(&s_aTabButtons[i], apTabs[i], g_Config.m_UiSettingsPage == i, &Button, IGraphics::CORNER_R, &m_aAnimatorsSettingsTab[i]))
			g_Config.m_UiSettingsPage = i;
	}

	if(g_Config.m_UiSettingsPage == SETTINGS_LANGUAGE)
	{
		GameClient()->m_MenuBackground.ChangePosition(CMenuBackground::POS_SETTINGS_LANGUAGE);
		RenderLanguageSettings(MainView);
	}
	else if(g_Config.m_UiSettingsPage == SETTINGS_GENERAL)
	{
		GameClient()->m_MenuBackground.ChangePosition(CMenuBackground::POS_SETTINGS_GENERAL);
		RenderSettingsGeneral(MainView);
	}
	else if(g_Config.m_UiSettingsPage == SETTINGS_PLAYER)
	{
		GameClient()->m_MenuBackground.ChangePosition(CMenuBackground::POS_SETTINGS_PLAYER);
		RenderSettingsPlayer(MainView);
	}
	else if(g_Config.m_UiSettingsPage == SETTINGS_TEE)
	{
		GameClient()->m_MenuBackground.ChangePosition(CMenuBackground::POS_SETTINGS_TEE);
		if(Client()->IsSixup())
			RenderSettingsTee7(MainView);
		else
			RenderSettingsTee(MainView);
	}
	else if(g_Config.m_UiSettingsPage == SETTINGS_APPEARANCE)
	{
		GameClient()->m_MenuBackground.ChangePosition(CMenuBackground::POS_SETTINGS_APPEARANCE);
		RenderSettingsAppearance(MainView);
	}
	else if(g_Config.m_UiSettingsPage == SETTINGS_CONTROLS)
	{
		GameClient()->m_MenuBackground.ChangePosition(CMenuBackground::POS_SETTINGS_CONTROLS);
		m_MenusSettingsControls.Render(MainView);
	}
	else if(g_Config.m_UiSettingsPage == SETTINGS_GRAPHICS)
	{
		GameClient()->m_MenuBackground.ChangePosition(CMenuBackground::POS_SETTINGS_GRAPHICS);
		RenderSettingsGraphics(MainView);
	}
	else if(g_Config.m_UiSettingsPage == SETTINGS_SOUND)
	{
		GameClient()->m_MenuBackground.ChangePosition(CMenuBackground::POS_SETTINGS_SOUND);
		RenderSettingsSound(MainView);
	}
	else if(g_Config.m_UiSettingsPage == SETTINGS_DDNET)
	{
		GameClient()->m_MenuBackground.ChangePosition(CMenuBackground::POS_SETTINGS_DDNET);
		RenderSettingsDDNet(MainView);
	}
	else if(g_Config.m_UiSettingsPage == SETTINGS_ASSETS)
	{
		GameClient()->m_MenuBackground.ChangePosition(CMenuBackground::POS_SETTINGS_ASSETS);
		RenderSettingsAssets(MainView);
	}
	else if(g_Config.m_UiSettingsPage == SETTINGS_CREDITS)
	{
		GameClient()->m_MenuBackground.ChangePosition(CMenuBackground::POS_SETTINGS_CREDITS);
		RenderSettingsCredits(MainView);
	}
	else if(g_Config.m_UiSettingsPage == SETTINGS_GAME)
	{
		GameClient()->m_MenuBackground.ChangePosition(CMenuBackground::POS_SETTINGS_DDNET);
		RenderSettingsGame(MainView);
	}
	else if(g_Config.m_UiSettingsPage == SETTINGS_MACROS)
	{
		GameClient()->m_MenuBackground.ChangePosition(CMenuBackground::POS_SETTINGS_DDNET);
		RenderSettingsMacros(MainView);
	}
	else if(g_Config.m_UiSettingsPage == SETTINGS_BUTTONS)
	{
		GameClient()->m_MenuBackground.ChangePosition(CMenuBackground::POS_SETTINGS_DDNET);
		RenderSettingsButtons(MainView);
	}
	else
	{
		dbg_assert_failed("ui_settings_page invalid");
	}

	if(NeedRestart)
	{
		CUIRect RestartWarning, RestartButton;
		RestartBar.VSplitRight(125.0f, &RestartWarning, &RestartButton);
		RestartWarning.VSplitRight(10.0f, &RestartWarning, nullptr);
		if(m_NeedRestartUpdate)
		{
			TextRender()->TextColor(1.0f, 0.4f, 0.4f, 1.0f);
			Ui()->DoLabel(&RestartWarning, Localize("DDNet Client needs to be restarted to complete update!"), 14.0f, TEXTALIGN_ML);
			TextRender()->TextColor(1.0f, 1.0f, 1.0f, 1.0f);
		}
		else
		{
			Ui()->DoLabel(&RestartWarning, Localize("You must restart the game for all settings to take effect."), 14.0f, TEXTALIGN_ML);
		}

		static CButtonContainer s_RestartButton;
		if(DoButton_Menu(&s_RestartButton, Localize("Restart"), 0, &RestartButton))
		{
			if(Client()->State() == IClient::STATE_ONLINE || GameClient()->Editor()->HasUnsavedData())
			{
				m_Popup = POPUP_RESTART;
			}
			else
			{
				Client()->Restart();
			}
		}
	}
}

bool CMenus::RenderHslaScrollbars(CUIRect *pRect, unsigned int *pColor, bool Alpha, float DarkestLight)
{
	const unsigned PrevPackedColor = *pColor;
	ColorHSLA Color(*pColor, Alpha);
	const ColorHSLA OriginalColor = Color;
	const char *apLabels[] = {Localize("Hue"), Localize("Sat."), Localize("Lht."), Localize("Alpha")};
	const float SizePerEntry = 20.0f;
	const float MarginPerEntry = 5.0f;
	const float PreviewMargin = 2.5f;
	const float PreviewHeight = 40.0f + 2 * PreviewMargin;
	const float OffY = (SizePerEntry + MarginPerEntry) * (3 + (Alpha ? 1 : 0)) - PreviewHeight;

	CUIRect Preview;
	pRect->VSplitLeft(PreviewHeight, &Preview, pRect);
	Preview.HSplitTop(OffY / 2.0f, nullptr, &Preview);
	Preview.HSplitTop(PreviewHeight, &Preview, nullptr);

	Preview.Draw(ColorRGBA(0.15f, 0.15f, 0.15f, 1.0f), IGraphics::CORNER_ALL, 4.0f + PreviewMargin);
	Preview.Margin(PreviewMargin, &Preview);
	Preview.Draw(color_cast<ColorRGBA>(Color.UnclampLighting(DarkestLight)), IGraphics::CORNER_ALL, 4.0f + PreviewMargin);

	auto &&RenderHueRect = [&](CUIRect *pColorRect) {
		float CurXOff = pColorRect->x;
		const float SizeColor = pColorRect->w / 6;

		// red to yellow
		{
			Graphics()->SetColor4(
				ColorRGBA(1, 0, 0, 1),
				ColorRGBA(1, 1, 0, 1),
				ColorRGBA(1, 1, 0, 1),
				ColorRGBA(1, 0, 0, 1));

			IGraphics::CFreeformItem Freeform(
				CurXOff, pColorRect->y,
				CurXOff + SizeColor, pColorRect->y,
				CurXOff, pColorRect->y + pColorRect->h,
				CurXOff + SizeColor, pColorRect->y + pColorRect->h);
			Graphics()->QuadsDrawFreeform(&Freeform, 1);
		}

		// yellow to green
		CurXOff += SizeColor;
		{
			Graphics()->SetColor4(
				ColorRGBA(1, 1, 0, 1),
				ColorRGBA(0, 1, 0, 1),
				ColorRGBA(0, 1, 0, 1),
				ColorRGBA(1, 1, 0, 1));

			IGraphics::CFreeformItem Freeform(
				CurXOff, pColorRect->y,
				CurXOff + SizeColor, pColorRect->y,
				CurXOff, pColorRect->y + pColorRect->h,
				CurXOff + SizeColor, pColorRect->y + pColorRect->h);
			Graphics()->QuadsDrawFreeform(&Freeform, 1);
		}

		CurXOff += SizeColor;
		// green to turquoise
		{
			Graphics()->SetColor4(
				ColorRGBA(0, 1, 0, 1),
				ColorRGBA(0, 1, 1, 1),
				ColorRGBA(0, 1, 1, 1),
				ColorRGBA(0, 1, 0, 1));

			IGraphics::CFreeformItem Freeform(
				CurXOff, pColorRect->y,
				CurXOff + SizeColor, pColorRect->y,
				CurXOff, pColorRect->y + pColorRect->h,
				CurXOff + SizeColor, pColorRect->y + pColorRect->h);
			Graphics()->QuadsDrawFreeform(&Freeform, 1);
		}

		CurXOff += SizeColor;
		// turquoise to blue
		{
			Graphics()->SetColor4(
				ColorRGBA(0, 1, 1, 1),
				ColorRGBA(0, 0, 1, 1),
				ColorRGBA(0, 0, 1, 1),
				ColorRGBA(0, 1, 1, 1));

			IGraphics::CFreeformItem Freeform(
				CurXOff, pColorRect->y,
				CurXOff + SizeColor, pColorRect->y,
				CurXOff, pColorRect->y + pColorRect->h,
				CurXOff + SizeColor, pColorRect->y + pColorRect->h);
			Graphics()->QuadsDrawFreeform(&Freeform, 1);
		}

		CurXOff += SizeColor;
		// blue to purple
		{
			Graphics()->SetColor4(
				ColorRGBA(0, 0, 1, 1),
				ColorRGBA(1, 0, 1, 1),
				ColorRGBA(1, 0, 1, 1),
				ColorRGBA(0, 0, 1, 1));

			IGraphics::CFreeformItem Freeform(
				CurXOff, pColorRect->y,
				CurXOff + SizeColor, pColorRect->y,
				CurXOff, pColorRect->y + pColorRect->h,
				CurXOff + SizeColor, pColorRect->y + pColorRect->h);
			Graphics()->QuadsDrawFreeform(&Freeform, 1);
		}

		CurXOff += SizeColor;
		// purple to red
		{
			Graphics()->SetColor4(
				ColorRGBA(1, 0, 1, 1),
				ColorRGBA(1, 0, 0, 1),
				ColorRGBA(1, 0, 0, 1),
				ColorRGBA(1, 0, 1, 1));

			IGraphics::CFreeformItem Freeform(
				CurXOff, pColorRect->y,
				CurXOff + SizeColor, pColorRect->y,
				CurXOff, pColorRect->y + pColorRect->h,
				CurXOff + SizeColor, pColorRect->y + pColorRect->h);
			Graphics()->QuadsDrawFreeform(&Freeform, 1);
		}
	};

	auto &&RenderSaturationRect = [&](CUIRect *pColorRect, const ColorRGBA &CurColor) {
		ColorHSLA LeftColor = color_cast<ColorHSLA>(CurColor);
		ColorHSLA RightColor = color_cast<ColorHSLA>(CurColor);

		LeftColor.s = 0.0f;
		RightColor.s = 1.0f;

		const ColorRGBA LeftColorRGBA = color_cast<ColorRGBA>(LeftColor);
		const ColorRGBA RightColorRGBA = color_cast<ColorRGBA>(RightColor);

		Graphics()->SetColor4(LeftColorRGBA, RightColorRGBA, RightColorRGBA, LeftColorRGBA);

		IGraphics::CFreeformItem Freeform(
			pColorRect->x, pColorRect->y,
			pColorRect->x + pColorRect->w, pColorRect->y,
			pColorRect->x, pColorRect->y + pColorRect->h,
			pColorRect->x + pColorRect->w, pColorRect->y + pColorRect->h);
		Graphics()->QuadsDrawFreeform(&Freeform, 1);
	};

	auto &&RenderLightingRect = [&](CUIRect *pColorRect, const ColorRGBA &CurColor) {
		ColorHSLA LeftColor = color_cast<ColorHSLA>(CurColor);
		ColorHSLA RightColor = color_cast<ColorHSLA>(CurColor);

		LeftColor.l = DarkestLight;
		RightColor.l = 1.0f;

		const ColorRGBA LeftColorRGBA = color_cast<ColorRGBA>(LeftColor);
		const ColorRGBA RightColorRGBA = color_cast<ColorRGBA>(RightColor);

		Graphics()->SetColor4(LeftColorRGBA, RightColorRGBA, RightColorRGBA, LeftColorRGBA);

		IGraphics::CFreeformItem Freeform(
			pColorRect->x, pColorRect->y,
			pColorRect->x + pColorRect->w, pColorRect->y,
			pColorRect->x, pColorRect->y + pColorRect->h,
			pColorRect->x + pColorRect->w, pColorRect->y + pColorRect->h);
		Graphics()->QuadsDrawFreeform(&Freeform, 1);
	};

	auto &&RenderAlphaRect = [&](CUIRect *pColorRect, const ColorRGBA &CurColorFull) {
		const ColorRGBA LeftColorRGBA = color_cast<ColorRGBA>(color_cast<ColorHSLA>(CurColorFull).WithAlpha(0.0f));
		const ColorRGBA RightColorRGBA = color_cast<ColorRGBA>(color_cast<ColorHSLA>(CurColorFull).WithAlpha(1.0f));

		Graphics()->SetColor4(LeftColorRGBA, RightColorRGBA, RightColorRGBA, LeftColorRGBA);

		IGraphics::CFreeformItem Freeform(
			pColorRect->x, pColorRect->y,
			pColorRect->x + pColorRect->w, pColorRect->y,
			pColorRect->x, pColorRect->y + pColorRect->h,
			pColorRect->x + pColorRect->w, pColorRect->y + pColorRect->h);
		Graphics()->QuadsDrawFreeform(&Freeform, 1);
	};

	for(int i = 0; i < 3 + Alpha; i++)
	{
		CUIRect Button, Label;
		pRect->HSplitTop(SizePerEntry, &Button, pRect);
		pRect->HSplitTop(MarginPerEntry, nullptr, pRect);
		Button.VSplitLeft(140.0f, &Label, &Button);
		Label.VMargin(10.0f, &Label);

		Button.Draw(ColorRGBA(0.15f, 0.15f, 0.15f, 1.0f), IGraphics::CORNER_ALL, 1.0f);

		CUIRect Rail;
		Button.Margin(2.0f, &Rail);

		char aBuf[32];

		// Hue
		if(i == 0)
			str_format(aBuf, sizeof(aBuf), "%s: %.1f° (%03d)", apLabels[i], Color[i] * 360.0f, round_to_int(Color[i] * 255.0f));
		// Lht
		else if(i == 2)
		{
			// handle internal light clamping, see `UnclampLighting`
			float Lht = DarkestLight + Color[i] * (1.0f - DarkestLight);
			str_format(aBuf, sizeof(aBuf), "%s: %.1f%% (%03d)", apLabels[i], Lht * 100.0f, round_to_int(Color[i] * 255.0f));
		}
		// Sat and Alpha
		else
			str_format(aBuf, sizeof(aBuf), "%s: %.1f%% (%03d)", apLabels[i], Color[i] * 100.0f, round_to_int(Color[i] * 255.0f));
		Ui()->DoLabel(&Label, aBuf, 12.0f, TEXTALIGN_ML);

		ColorRGBA HandleColor;
		Graphics()->TextureClear();
		Graphics()->TrianglesBegin();
		if(i == 0)
		{
			RenderHueRect(&Rail);
			HandleColor = color_cast<ColorRGBA>(ColorHSLA(Color.h, 1.0f, 0.5f, 1.0f));
		}
		else if(i == 1)
		{
			RenderSaturationRect(&Rail, color_cast<ColorRGBA>(ColorHSLA(Color.h, 1.0f, 0.5f, 1.0f)));
			HandleColor = color_cast<ColorRGBA>(ColorHSLA(Color.h, Color.s, 0.5f, 1.0f));
		}
		else if(i == 2)
		{
			RenderLightingRect(&Rail, color_cast<ColorRGBA>(ColorHSLA(Color.h, Color.s, 0.5f, 1.0f)));
			HandleColor = color_cast<ColorRGBA>(ColorHSLA(Color.h, Color.s, Color.l, 1.0f).UnclampLighting(DarkestLight));
		}
		else if(i == 3)
		{
			RenderAlphaRect(&Rail, color_cast<ColorRGBA>(ColorHSLA(Color.h, Color.s, Color.l, 1.0f).UnclampLighting(DarkestLight)));
			HandleColor = color_cast<ColorRGBA>(Color.UnclampLighting(DarkestLight));
		}
		Graphics()->TrianglesEnd();

		Color[i] = Ui()->DoScrollbarH(&((char *)pColor)[i], &Button, Color[i], &HandleColor);
	}

	if(OriginalColor != Color)
	{
		*pColor = Color.Pack(Alpha);
	}
	return PrevPackedColor != *pColor;
}

void CMenus::RenderSettingsGame(CUIRect MainView)
{
	static CButtonContainer s_LaserUnfreezeSelfButton;
	static CButtonContainer s_FenbotStartButton, s_FenbotStopButton, s_FenbotPauseButton;
	static CButtonContainer s_FenbotDrawModeButton;
	static CButtonContainer s_FenbotFinishModeButton;
	static CButtonContainer s_FenbotPointModeButton;
	static CButtonContainer s_FenbotMainButton, s_FenbotChallengeButton;
	static CButtonContainer s_FenbotSaveButton, s_FenbotPlayButton;
	static CButtonContainer s_FenbotAutoStartButton, s_FenbotSaveProgressButton;
	static CButtonContainer s_FenbotCheckpointPrevButton, s_FenbotCheckpointNextButton;
	static CButtonContainer s_FenbotCheckpointAddButton, s_FenbotCheckpointMoveButton;
	static CButtonContainer s_FenbotCheckpointDeleteButton, s_FenbotDrawRouteButton;
	static CButtonContainer s_aFenbotCheckpointListButtons[CControls::MAX_FENBOT_CHECKPOINTS];
	static CButtonContainer s_AutoHammerButton, s_AutoHammerDummyToggle, s_AutoHammerLegitButton;
	static CButtonContainer s_AutoHookButton, s_AutoHookDummyTargetButton, s_AutoHookLegitButton;
	static CButtonContainer s_AutoHookShowRadiusButton, s_AutoHookTargetGlowButton;

	static CButtonContainer s_VortDrawFadeAfterReleaseButton;
	static CButtonContainer s_VortDrawButton;
	static CButtonContainer s_VortDrawKeyReader, s_VortDrawKeyClear;
	static CButtonContainer s_VortDrawClearButton;
	static CButtonContainer s_FenbotGreenLayerButton, s_FenbotRedLayerButton;
	static CButtonContainer s_FenbotGrenadeButton;

	static CButtonContainer s_CatchUnderFallToggle;
	static CButtonContainer s_AimTrackshotToggle, s_AimTrackshotAll, s_AimTrackshotFrozen, s_AimTrackshotUnfrozen;

	static CScrollRegion s_GameFunctionsScrollRegion;
	static CScrollRegionParams s_GameFunctionsScrollParams;
	CUIRect Row;

	s_GameFunctionsScrollParams = CScrollRegionParams();
	s_GameFunctionsScrollParams.m_ScrollUnit = 30.0f;
	s_GameFunctionsScrollParams.m_ScrollbarThickness = 20.0f;
	s_GameFunctionsScrollParams.m_SliderMinSize = 38.0f;
	s_GameFunctionsScrollParams.m_ForceShowScrollbar = true;
	s_GameFunctionsScrollRegion.Begin(&MainView, &s_GameFunctionsScrollParams);
	CUIRect Content = MainView;
	auto NextRow = [&](float Height, CUIRect &Out) {
		Content.HSplitTop(Height, &Out, &Content);
		return s_GameFunctionsScrollRegion.AddRect(Out);
	};

	CControls &FenbotControls = GameClient()->m_Controls;
	if(FenbotControls.FenbotPlaybackActive())
	{
		CUIRect FenbotPanel;
		FenbotPanel.x = Content.x;
		FenbotPanel.y = Content.y;
		FenbotPanel.w = Content.w;
		FenbotPanel.h = 196.0f;
		if(s_GameFunctionsScrollRegion.AddRect(FenbotPanel))
		{
			FenbotPanel.Draw(ColorRGBA(0.035f, 0.075f, 0.11f, 0.92f), IGraphics::CORNER_ALL, 8.0f);
			CUIRect Accent;
			FenbotPanel.HSplitTop(2.0f, &Accent, nullptr);
			Accent.Draw(ColorRGBA(0.16f, 0.72f, 0.96f, 0.95f), IGraphics::CORNER_ALL, 1.0f);
		}
		if(NextRow(22.0f, Row))
			Ui()->DoLabel(&Row, Localize("Fenbot — режим автопрохождения"), 14.0f, TEXTALIGN_ML);
		if(NextRow(24.0f, Row))
		{
			char aStatus[160];
			const char *pRouteStatus = FenbotControls.FenbotSolved() ?
						   "Полный маршрут" :
						   "Лучший частичный сегмент";
			const char *pPlaybackStatus = FenbotControls.MacroPaused() ? "Пауза" : pRouteStatus;
			str_format(aStatus, sizeof(aStatus), "%s · тик %d / %d", pPlaybackStatus,
				FenbotControls.FenbotPlaybackTick(), FenbotControls.FenbotPlaybackFrameCount());
			Ui()->DoLabel(&Row, aStatus, 11.0f, TEXTALIGN_ML);
		}
		if(NextRow(24.0f, Row))
		{
			if(FenbotControls.FenbotHasGoal())
			{
				const vec2 Goal = FenbotControls.FenbotGoal();
				const float Remaining = distance(GameClient()->m_LocalCharacterPos, Goal);
				char aGoal[160];
				str_format(aGoal, sizeof(aGoal), "Цель: %.0f, %.0f · дистанция: %.0f",
					Goal.x, Goal.y, Remaining);
				Ui()->DoLabel(&Row, aGoal, 10.5f, TEXTALIGN_ML);
			}
			else
			{
				Ui()->DoLabel(&Row, Localize("Цель маршрута не задана."), 10.5f, TEXTALIGN_ML);
			}
		}
		if(NextRow(30.0f, Row))
		{
			const char *pPauseLabel = FenbotControls.MacroPaused() ? "Продолжить" : "Пауза";
			if(DoButton_Menu(&s_FenbotPauseButton, Localize(pPauseLabel), 0, &Row))
				FenbotControls.ToggleMacroPause();
		}
		if(NextRow(30.0f, Row))
		{
			const char *pDrawLabel = FenbotControls.FenbotShowRoute() ?
						 "Маршрут на экране: ВКЛ" :
						 "Маршрут на экране: ВЫКЛ";
			if(DoButton_Menu(&s_FenbotDrawRouteButton, Localize(pDrawLabel),
				   FenbotControls.FenbotShowRoute(), &Row))
				FenbotControls.ToggleFenbotRouteDrawing();
		}
		if(NextRow(32.0f, Row))
		{
			CUIRect StopButton, SaveButton;
			Row.VSplitMid(&StopButton, &SaveButton);
			if(DoButton_Menu(&s_FenbotStopButton, Localize("Остановить"), 0, &StopButton))
			{
				FenbotControls.StopFenbot();
			}
			const bool CanSaveProgress = FenbotControls.FenbotPlaybackActive() &&
					     (FenbotControls.MacroPlaying() || FenbotControls.MacroPlaybackLive());
			if(CanSaveProgress)
			{
				if(DoButton_Menu(&s_FenbotSaveProgressButton, Localize("Сохранить как есть"), 0, &SaveButton))
				{
					const char *pMessage = FenbotControls.SaveFenbotProgress() ?
							       "Fenbot: текущий прогресс сохранён." :
							       "Fenbot: не удалось сохранить текущий прогресс."; 
					GameClient()->Echo(pMessage);
				}
			}
			else
			{
				DoButton_Menu(&s_FenbotSaveProgressButton, Localize("Сохранить как есть"), 1, &SaveButton, BUTTONFLAG_NONE);
			}
		}
		s_GameFunctionsScrollRegion.End();
		return;
	}


	if(NextRow(22.0f, Row))
		Ui()->DoLabel(&Row, Localize("Анфриз"), 14.0f, TEXTALIGN_ML);
	if(NextRow(30.0f, Row))
	{
		const char *pLaserUnfreezeLabel = Localize("Автоанфриз: ВКЛ / ВЫКЛ");
		if(DoButton_Menu(&s_LaserUnfreezeSelfButton, pLaserUnfreezeLabel, g_Config.m_ClLaserUnfreezeFp, &Row))
			g_Config.m_ClLaserUnfreezeFp = !g_Config.m_ClLaserUnfreezeFp;
	}
	if(NextRow(22.0f, Row))
		Ui()->DoLabel(&Row, Localize("Сам выбирает лучший безопасный выстрел и рикошеты, в том числе при падении во фриз."), 10.5f, TEXTALIGN_ML);
	if(NextRow(22.0f, Row))
		Ui()->DoLabel(&Row, Localize("Автоанфриз использует быстрый ограниченный поиск с бюджетом 1 мс на тик."), 10.5f, TEXTALIGN_ML);
	if(NextRow(22.0f, Row))
		Ui()->DoLabel(&Row, Localize("Автоматический удар молотком"), 14.0f, TEXTALIGN_ML);
	if(NextRow(30.0f, Row))
	{
		if(DoButton_Menu(&s_AutoHammerButton, Localize(g_Config.m_ClAutoHammer ? "Автоудар молотком: ВКЛ" : "Автоудар молотком: ВЫКЛ"), g_Config.m_ClAutoHammer, &Row))
			g_Config.m_ClAutoHammer = !g_Config.m_ClAutoHammer;
	}
	if(NextRow(30.0f, Row))
	{
		if(DoButton_CheckBox(&s_AutoHammerDummyToggle, Localize("Автоудар: бить дамми"), g_Config.m_ClAutoHammerDummyTarget, &Row))
			g_Config.m_ClAutoHammerDummyTarget = !g_Config.m_ClAutoHammerDummyTarget;
	}
	if(NextRow(30.0f, Row))
	{
		if(DoButton_CheckBox(&s_AutoHammerLegitButton, Localize("Легит автоудар (только перед собой)"), g_Config.m_ClAutoHammerLegit, &Row))
			g_Config.m_ClAutoHammerLegit = !g_Config.m_ClAutoHammerLegit;
	}
	if(NextRow(20.0f, Row))
		Ui()->DoLabel(&Row, Localize("В режиме дамми-контакта бьёт только активный тии; копирование огня на цель блокируется."), 10.0f, TEXTALIGN_ML);

	if(NextRow(22.0f, Row))
		Ui()->DoLabel(&Row, Localize("Автохук"), 14.0f, TEXTALIGN_ML);
	if(NextRow(30.0f, Row))
	{
		if(DoButton_Menu(&s_AutoHookButton, Localize(g_Config.m_ClAutoHook ? "Автохук: ВКЛ" : "Автохук: ВЫКЛ"), g_Config.m_ClAutoHook, &Row))
			g_Config.m_ClAutoHook = !g_Config.m_ClAutoHook;
	}
	if(NextRow(30.0f, Row))
	{
		if(DoButton_CheckBox(&s_AutoHookDummyTargetButton, Localize("Разрешить цепляться за дамми"), g_Config.m_ClAutoHookDummyTarget, &Row))
			g_Config.m_ClAutoHookDummyTarget = !g_Config.m_ClAutoHookDummyTarget;
	}
	if(NextRow(30.0f, Row))
	{
		if(DoButton_CheckBox(&s_AutoHookLegitButton, Localize("Легит автохук"), g_Config.m_ClAutoHookLegit, &Row))
			g_Config.m_ClAutoHookLegit = !g_Config.m_ClAutoHookLegit;
	}
	if(NextRow(34.0f, Row))
		Ui()->DoScrollbarOption(&g_Config.m_ClAutoHookAngle, &g_Config.m_ClAutoHookAngle, &Row,
			Localize("Ширина сектора захвата автохука (0°–360°)"), 0, 360, &CUi::ms_LinearScrollbarScale, 0);
	if(NextRow(34.0f, Row))
		Ui()->DoScrollbarOption(&g_Config.m_ClLegitAimFov, &g_Config.m_ClLegitAimFov, &Row,
			Localize("FOV легитного хука/удара (0°–360°)"), 0, 360, &CUi::ms_LinearScrollbarScale, 0);
	if(NextRow(34.0f, Row))
		Ui()->DoScrollbarOption(&g_Config.m_ClAutoHookSmooth, &g_Config.m_ClAutoHookSmooth, &Row,
			Localize("Плавность легит автохука (5 — 1 секунда на 360°, 10 — 2 секунды)"), 0, 10, &CUi::ms_LinearScrollbarScale, 0);
	if(NextRow(30.0f, Row))
	{
		if(DoButton_CheckBox(&s_AutoHookShowRadiusButton, Localize("Показывать сектор фактической дальности крюка"), g_Config.m_ClAutoHookShowRadius, &Row))
			g_Config.m_ClAutoHookShowRadius = !g_Config.m_ClAutoHookShowRadius;
	}
	if(NextRow(30.0f, Row))
	{
		if(DoButton_CheckBox(&s_AutoHookTargetGlowButton, Localize("Красный контур ближайшей доступной цели (без свечения)"), g_Config.m_ClAutoHookTargetGlow, &Row))
			g_Config.m_ClAutoHookTargetGlow = !g_Config.m_ClAutoHookTargetGlow;
	}
	if(NextRow(22.0f, Row))
		Ui()->DoLabel(&Row, Localize("Легит автохук плавно поворачивает взгляд к ближайшему доступному тии, даже если он позади. Крюк запускается после доведения прицела."), 10.5f, TEXTALIGN_ML);

	if(NextRow(22.0f, Row))
		Ui()->DoLabel(&Row, Localize("Рисование на карте"), 14.0f, TEXTALIGN_ML);
	if(NextRow(30.0f, Row))
	{
		if(DoButton_Menu(&s_VortDrawButton, Localize(g_Config.m_ClVortDraw ? "Рисование: ВКЛ" : "Рисование: ВЫКЛ"), g_Config.m_ClVortDraw, &Row))
		{
			g_Config.m_ClVortDraw = !g_Config.m_ClVortDraw;
			if(!g_Config.m_ClVortDraw)
				GameClient()->m_Controls.StopVortDrawStroke();
		}
	}
	if(NextRow(34.0f, Row))
	{
		CUIRect DrawKeyLabel, DrawKeyReaderRect;
		Row.VSplitLeft(220.0f, &DrawKeyLabel, &DrawKeyReaderRect);
		Ui()->DoLabel(&DrawKeyLabel, Localize("Клавиша рисования"), 13.0f, TEXTALIGN_ML);
		CBindSlot CurrentDrawBind = EMPTY_BIND_SLOT;
		if(g_Config.m_ClVortDrawKey > 0)
			CurrentDrawBind = CBindSlot(g_Config.m_ClVortDrawKey, KeyModifier::NONE);
		const CKeyBinder::CKeyReaderResult DrawKeyResult = GameClient()->m_KeyBinder.DoKeyReader(
			&s_VortDrawKeyReader, &s_VortDrawKeyClear, &DrawKeyReaderRect, CurrentDrawBind, false);
		if(!DrawKeyResult.m_Aborted && DrawKeyResult.m_Bind != CurrentDrawBind)
		{
			g_Config.m_ClVortDrawKey = DrawKeyResult.m_Bind.m_Key;
			GameClient()->m_Controls.StopVortDrawStroke();
		}
	}
	if(NextRow(20.0f, Row))
		Ui()->DoLabel(&Row, Localize("Зажми клавишу и веди линию мышью: кисть с круглыми краями и плавным следом."), 10.5f, TEXTALIGN_ML);
	if(NextRow(34.0f, Row))
		Ui()->DoScrollbarOption(&g_Config.m_ClVortDrawWidth, &g_Config.m_ClVortDrawWidth, &Row,
			Localize("Толщина линии рисования"), 1, 10, &CUi::ms_LogarithmicScrollbarScale,
			CUi::SCROLLBAR_OPTION_NOCLAMPVALUE);
	if(NextRow(30.0f, Row))
	{
		if(DoButton_CheckBox(&s_VortDrawFadeAfterReleaseButton, Localize("Не стирать, пока держу рисование"), g_Config.m_ClVortDrawFadeAfterRelease, &Row))
			g_Config.m_ClVortDrawFadeAfterRelease = !g_Config.m_ClVortDrawFadeAfterRelease;
	}
	if(NextRow(30.0f, Row))
	{
		if(DoButton_Menu(&s_VortDrawClearButton, Localize("Очистить рисунок"), 0, &Row))
		{
			GameClient()->m_Controls.ClearVortDrawings();
			GameClient()->m_Controls.StopVortDrawStroke();
		}
	}
	if(NextRow(20.0f, Row))
		Ui()->DoLabel(&Row, Localize("Слой рисования Fenbot"), 13.0f, TEXTALIGN_ML);
	if(NextRow(30.0f, Row))
	{
		CUIRect GreenButton, RedButton;
		Row.VSplitMid(&GreenButton, &RedButton);
		if(DoButton_Menu(&s_FenbotGreenLayerButton, Localize("Зелёный — основной путь"),
			   g_Config.m_ClFenbotDrawLayer == 0, &GreenButton))
			g_Config.m_ClFenbotDrawLayer = 0;
		if(DoButton_Menu(&s_FenbotRedLayerButton, Localize("Красный — сложный участок"),
			   g_Config.m_ClFenbotDrawLayer == 1, &RedButton))
			g_Config.m_ClFenbotDrawLayer = 1;
	}
	if(NextRow(30.0f, Row))
	{
		if(DoButton_CheckBox(&s_FenbotGrenadeButton,
			   Localize("Юзать гранатку для разгона"), g_Config.m_ClFenbotUseGrenade, &Row))
			g_Config.m_ClFenbotUseGrenade = !g_Config.m_ClFenbotUseGrenade;
	}
	if(NextRow(20.0f, Row))
		Ui()->DoLabel(&Row, Localize("Режим маршрута"), 13.0f, TEXTALIGN_ML);
	if(NextRow(30.0f, Row))
	{
		CUIRect PointButton, DrawButton, FinishButton, Right;
		Row.VSplitLeft(Row.w / 3.0f, &PointButton, &Right);
		Right.VSplitLeft(Right.w / 2.0f, &DrawButton, &FinishButton);
		const int RouteMode = std::clamp(g_Config.m_ClFenbotRouteMode, 0, 2);
		if(DoButton_Menu(&s_FenbotPointModeButton, Localize("До точки"), RouteMode == 0, &PointButton))
			g_Config.m_ClFenbotRouteMode = 0;
		if(DoButton_Menu(&s_FenbotDrawModeButton, Localize("Путь по рисованию"), RouteMode == 1, &DrawButton))
			g_Config.m_ClFenbotRouteMode = 1;
		if(DoButton_Menu(&s_FenbotFinishModeButton, Localize("До финиша"), RouteMode == 2, &FinishButton))
			g_Config.m_ClFenbotRouteMode = 2;
	}
	if(NextRow(20.0f, Row))
		Ui()->DoLabel(&Row, Localize("В режиме точки: ПКМ ставит цель; Shift+ПКМ перемещает выбранную точку."), 10.5f, TEXTALIGN_ML);

	if(NextRow(22.0f, Row))
		Ui()->DoLabel(&Row, Localize("Catch-under-fall — пассивная подстройка"), 14.0f, TEXTALIGN_ML);
	if(NextRow(30.0f, Row))
	{
		if(DoButton_Menu(&s_CatchUnderFallToggle,
			   Localize(g_Config.m_ClCatchUnderFall ? "Catch-under-fall: ВКЛ" : "Catch-under-fall: ВЫКЛ"),
			   g_Config.m_ClCatchUnderFall, &Row))
			g_Config.m_ClCatchUnderFall = !g_Config.m_ClCatchUnderFall;
	}
	if(NextRow(20.0f, Row))
		Ui()->DoLabel(&Row, Localize("Не начинает ходьбу: корректирует только уже заданное движение в воздухе и только рядом с целью."), 10.0f, TEXTALIGN_ML);

	if(NextRow(22.0f, Row))
		Ui()->DoLabel(&Row, Localize("Aim-trackshot — наведение при удержании выстрела"), 14.0f, TEXTALIGN_ML);
	if(NextRow(30.0f, Row))
	{
		if(DoButton_Menu(&s_AimTrackshotToggle,
			   Localize(g_Config.m_ClAimTrackshot ? "Aim-trackshot: ВКЛ" : "Aim-trackshot: ВЫКЛ"),
			   g_Config.m_ClAimTrackshot, &Row))
			g_Config.m_ClAimTrackshot = !g_Config.m_ClAimTrackshot;
	}
	if(NextRow(30.0f, Row))
	{
		CUIRect AllTargets, Gap1, FrozenTargets, Gap2, UnfrozenTargets;
		Row.VSplitLeft(Row.w / 3.0f - 3.0f, &AllTargets, &Gap1);
		Gap1.VSplitLeft(6.0f, nullptr, &Gap2);
		Gap2.VSplitLeft(Row.w / 3.0f - 3.0f, &FrozenTargets, &UnfrozenTargets);
		if(DoButton_Menu(&s_AimTrackshotAll, Localize("Все"),
			   g_Config.m_ClAimTrackshotFreezeFilter == 0, &AllTargets))
			g_Config.m_ClAimTrackshotFreezeFilter = 0;
		if(DoButton_Menu(&s_AimTrackshotFrozen, Localize("Во фризе"),
			   g_Config.m_ClAimTrackshotFreezeFilter == 1, &FrozenTargets))
			g_Config.m_ClAimTrackshotFreezeFilter = 1;
		if(DoButton_Menu(&s_AimTrackshotUnfrozen, Localize("Не во фризе"),
			   g_Config.m_ClAimTrackshotFreezeFilter == 2, &UnfrozenTargets))
			g_Config.m_ClAimTrackshotFreezeFilter = 2;
	}
	if(NextRow(20.0f, Row))
		Ui()->DoLabel(&Row,
			Localize("Оружие должно быть в активном слоте; функция не нажимает выстрел."),
			10.0f, TEXTALIGN_ML);

	CUIRect FenbotPanel;
	FenbotPanel.x = Content.x;
	FenbotPanel.y = Content.y;
	FenbotPanel.w = Content.w;
	FenbotPanel.h = 342.0f;
	if(s_GameFunctionsScrollRegion.AddRect(FenbotPanel))
	{
		FenbotPanel.Draw(ColorRGBA(0.035f, 0.075f, 0.11f, 0.92f), IGraphics::CORNER_ALL, 8.0f);
		CUIRect Accent;
		FenbotPanel.HSplitTop(2.0f, &Accent, nullptr);
		Accent.Draw(ColorRGBA(0.16f, 0.72f, 0.96f, 0.95f), IGraphics::CORNER_ALL, 1.0f);
	}
	if(NextRow(22.0f, Row))
		Ui()->DoLabel(&Row, Localize("Fenbot — автопрохождение на отдельной копии физики"), 14.0f, TEXTALIGN_ML);
	if(NextRow(30.0f, Row))
	{
		CUIRect StartButton, StopButton, SaveButton, Right;
		Row.VSplitLeft(Row.w / 3.0f, &StartButton, &Right);
		Right.VSplitLeft(Right.w / 2.0f, &StopButton, &SaveButton);
		if(DoButton_Menu(&s_FenbotStartButton, Localize("Построить маршрут"), 0, &StartButton))
		{
			if(FenbotControls.StartFenbot())
				GameClient()->Echo("Fenbot: поиск начат. Рисунок карты используется как ориентир.");
			else
				GameClient()->Echo("Fenbot: не удалось начать поиск. Проверь карту, цель и состояние тии.");
		}
		const bool CanCancelFenbot =
			FenbotControls.FenbotSearching() ||
			(FenbotControls.FenbotPlaybackActive() &&
				(FenbotControls.MacroPlaying() || FenbotControls.MacroPlaybackLive()));
		if(CanCancelFenbot)
		{
			if(DoButton_Menu(&s_FenbotStopButton, Localize("Отменить"), 0, &StopButton))
				FenbotControls.StopFenbot();
		}
		else
		{
			DoButton_Menu(&s_FenbotStopButton, Localize("Отменить"), 1, &StopButton, BUTTONFLAG_NONE);
		}
		const bool CanSaveFenbot =
			FenbotControls.FenbotSelectedRouteHasPath() ||
			(FenbotControls.FenbotPlaybackActive() &&
				(FenbotControls.MacroPlaying() || FenbotControls.MacroPlaybackLive()));
		if(CanSaveFenbot)
		{
			if(DoButton_Menu(&s_FenbotSaveProgressButton, Localize("Сохранить как есть"), 0, &SaveButton))
			{
				const bool Saved = FenbotControls.SaveFenbotProgress();
				if(Saved)
					GameClient()->Echo("Fenbot: текущий участок сохранён как fenbot/Partial.");
				else
					GameClient()->Echo("Fenbot: нет готового участка для сохранения.");
			}
		}
		else
		{
			DoButton_Menu(&s_FenbotSaveProgressButton, Localize("Сохранить как есть"), 1, &SaveButton, BUTTONFLAG_NONE);
		}
	}
	if(NextRow(32.0f, Row))
		Ui()->DoScrollbarOption(&g_Config.m_ClFenbotSearchMode, &g_Config.m_ClFenbotSearchMode, &Row,
			Localize("Поиск: быстрый / средний / медленный"), 0, 2,
			&CUi::ms_LinearScrollbarScale, 0);
	if(NextRow(20.0f, Row))
		Ui()->DoLabel(&Row,
			Localize("Режим меняет фиксированный объём поиска на каждый игровой тик и глубину; скорость физики не меняется."),
			10.0f, TEXTALIGN_ML);
	if(g_Config.m_ClFenbotRouteMode == 0)
	{
		if(NextRow(22.0f, Row))
		{
			char aCheckpointStatus[128];
			const int CheckpointCount = FenbotControls.FenbotCheckpointCount();
			if(CheckpointCount > 0)
			{
				const vec2 Position = FenbotControls.FenbotCheckpointAt(
					FenbotControls.FenbotSelectedCheckpoint());
				str_format(aCheckpointStatus, sizeof(aCheckpointStatus),
					"Точек: %d / %d · #%d (%.0f, %.0f)", CheckpointCount,
					CControls::MAX_FENBOT_CHECKPOINTS, FenbotControls.FenbotSelectedCheckpoint() + 1,
					Position.x, Position.y);
			}
			else
			{
				str_copy(aCheckpointStatus, "Точки маршрута не добавлены.");
			}
			Ui()->DoLabel(&Row, aCheckpointStatus, 10.5f, TEXTALIGN_ML);
		}
		if(NextRow(22.0f, Row))
			Ui()->DoLabel(&Row, Localize("Список контрольных точек"), 11.0f, TEXTALIGN_ML);
		const int CheckpointCount = FenbotControls.FenbotCheckpointCount();
		for(int Index = 0; Index < CheckpointCount; ++Index)
		{
			if(!NextRow(22.0f, Row))
				continue;
			const vec2 Position = FenbotControls.FenbotCheckpointAt(Index);
			char aCheckpointLabel[96];
			str_format(aCheckpointLabel, sizeof(aCheckpointLabel), "#%d   X %.0f   Y %.0f",
				Index + 1, Position.x, Position.y);
			if(DoButton_Menu(&s_aFenbotCheckpointListButtons[Index], aCheckpointLabel,
				   FenbotControls.FenbotSelectedCheckpoint() == Index, &Row))
			{
				FenbotControls.SelectFenbotCheckpoint(Index);
			}
		}
		if(NextRow(28.0f, Row))
		{
			CUIRect PrevButton, NextButton;
			Row.VSplitMid(&PrevButton, &NextButton);
			const int Count = FenbotControls.FenbotCheckpointCount();
			const int Selected = FenbotControls.FenbotSelectedCheckpoint();
			if(Count > 0)
			{
				if(DoButton_Menu(&s_FenbotCheckpointPrevButton, Localize("Предыдущая"), 0, &PrevButton))
					FenbotControls.SelectFenbotCheckpoint(std::max(0, Selected - 1));
				if(DoButton_Menu(&s_FenbotCheckpointNextButton, Localize("Следующая"), 0, &NextButton))
					FenbotControls.SelectFenbotCheckpoint(std::min(Count - 1, Selected + 1));
			}
			else
			{
				DoButton_Menu(&s_FenbotCheckpointPrevButton, Localize("Предыдущая"), 1, &PrevButton, BUTTONFLAG_NONE);
				DoButton_Menu(&s_FenbotCheckpointNextButton, Localize("Следующая"), 1, &NextButton, BUTTONFLAG_NONE);
			}
		}
		if(NextRow(28.0f, Row))
		{
			CUIRect AddButton, MoveButton, DeleteButton, Right;
			Row.VSplitLeft(Row.w / 3.0f, &AddButton, &Right);
			Right.VSplitLeft(Right.w / 2.0f, &MoveButton, &DeleteButton);
			if(DoButton_Menu(&s_FenbotCheckpointAddButton, Localize("Добавить курсор"), 0, &AddButton))
				FenbotControls.AddFenbotCheckpointFromCursor();
			const bool HasSelected = FenbotControls.FenbotCheckpointCount() > 0;
			if(HasSelected)
			{
				if(DoButton_Menu(&s_FenbotCheckpointMoveButton, Localize("Переместить"), 0, &MoveButton))
					FenbotControls.MoveFenbotCheckpointToCursor();
				if(DoButton_Menu(&s_FenbotCheckpointDeleteButton, Localize("Удалить"), 0, &DeleteButton))
					FenbotControls.DeleteFenbotCheckpoint();
			}
			else
			{
				DoButton_Menu(&s_FenbotCheckpointMoveButton, Localize("Переместить"), 1, &MoveButton, BUTTONFLAG_NONE);
				DoButton_Menu(&s_FenbotCheckpointDeleteButton, Localize("Удалить"), 1, &DeleteButton, BUTTONFLAG_NONE);
			}
		}
	}
	if(NextRow(30.0f, Row))
	{
		const char *pDrawLabel = FenbotControls.FenbotShowRoute() ?
					 "Зелёная линия маршрута: ВКЛ" :
					 "Зелёная линия маршрута: ВЫКЛ";
		if(DoButton_Menu(&s_FenbotDrawRouteButton, Localize(pDrawLabel),
			   FenbotControls.FenbotShowRoute(), &Row))
			FenbotControls.ToggleFenbotRouteDrawing();
	}
	if(NextRow(36.0f, Row))
	{
		char aStatus[224];
		const vec2 Position = GameClient()->m_LocalCharacterPos;
		const vec2 ToGoal = FenbotControls.FenbotGoal() - Position;
		const float GoalDistance = distance(Position, FenbotControls.FenbotGoal());
		if(FenbotControls.FenbotPlaybackActive())
		{
			const int Segment = FenbotControls.FenbotActiveSegment();
			const int Segments = FenbotControls.FenbotCheckpointCount();
			if(FenbotControls.FenbotFinishModeActive())
				str_format(aStatus, sizeof(aStatus),
					"Fenbot: %s · сегмент #%d · тик %d/%d · позиция %.0f, %.0f · до цели %.0f · вектор %.0f, %.0f",
					FenbotControls.MacroPaused() ? "пауза" : "воспроизведение",
					Segment, FenbotControls.FenbotPlaybackTick(),
					FenbotControls.FenbotPlaybackFrameCount(), Position.x, Position.y,
					GoalDistance, ToGoal.x, ToGoal.y);
			else
				str_format(aStatus, sizeof(aStatus),
					"Fenbot: %s · сегмент %d/%d · тик %d/%d · позиция %.0f, %.0f · до цели %.0f · вектор %.0f, %.0f",
					FenbotControls.MacroPaused() ? "пауза" : "воспроизведение",
					Segment, Segments, FenbotControls.FenbotPlaybackTick(),
				FenbotControls.FenbotPlaybackFrameCount(), Position.x, Position.y,
				GoalDistance, ToGoal.x, ToGoal.y);
		}
		else if(FenbotControls.FenbotSearching())
		{
			str_format(aStatus, sizeof(aStatus),
				"Fenbot: поиск · позиция %.0f, %.0f · до цели %.0f · вектор %.0f, %.0f",
				Position.x, Position.y, GoalDistance, ToGoal.x, ToGoal.y);
		}
		else if(FenbotControls.FenbotSolved())
			str_copy(aStatus, "Fenbot: полный путь найден.");
		else if(FenbotControls.FenbotHasRoutes())
			str_copy(aStatus, "Fenbot: готов лучший частичный сегмент — его можно запустить.");
		else
			str_copy(aStatus, "Fenbot: выбери маршрут или точку.");
		Ui()->DoLabel(&Row, aStatus, 10.0f, TEXTALIGN_ML);
	}
	if(NextRow(28.0f, Row))
	{
		CUIRect MainButton, ChallengeButton;
		Row.VSplitMid(&MainButton, &ChallengeButton);
		const bool MainSelected = FenbotControls.FenbotSelectedRoute() == 0;
		const bool ChallengeSelected = FenbotControls.FenbotSelectedRoute() == 1;
		const bool MainClicked = DoButton_Menu(
			&s_FenbotMainButton,
			Localize("Зелёный маршрут"),
			MainSelected,
			&MainButton);
		if(MainClicked && FenbotControls.SelectFenbotRoute(0))
		{
			GameClient()->Echo("Fenbot: выбран зелёный маршрут.");
		}
		const bool ChallengeClicked = DoButton_Menu(
			&s_FenbotChallengeButton,
			Localize("Красный сложный участок"),
			ChallengeSelected,
			&ChallengeButton);
		if(ChallengeClicked && FenbotControls.SelectFenbotRoute(1))
		{
			GameClient()->Echo("Fenbot: выбран красный вариант.");
		}
	}
	if(NextRow(28.0f, Row))
	{
		CUIRect SaveButton, PlayButton;
		Row.VSplitMid(&SaveButton, &PlayButton);
		if(DoButton_Menu(&s_FenbotSaveButton, Localize("Сохранить как макрос"), 0, &SaveButton))
		{
			const char *pMacroName = "fenbot/Main";
			if(FenbotControls.FenbotSelectedRoute() != 0)
				pMacroName = "fenbot/Alternative";
			const bool Saved = FenbotControls.SaveFenbotMacro(pMacroName);
			GameClient()->Echo(Saved ?
						   "Fenbot: маршрут сохранён отдельным макросом." :
						   "Fenbot: не удалось сохранить маршрут.");
		}
		const char *pPlayLabel = "Запустить лучший сегмент";
		if(FenbotControls.FenbotSolved())
			pPlayLabel = "Запустить маршрут";
		if(DoButton_Menu(&s_FenbotPlayButton, Localize(pPlayLabel), 0, &PlayButton))
		{
			const bool Started = FenbotControls.PlayFenbotRoute();
			GameClient()->Echo(Started ?
						   "Fenbot: воспроизведение начато." :
						   "Fenbot: сначала нужен проверенный путь хотя бы из двух точек.");
		}
	}
	if(NextRow(30.0f, Row))
	{
		if(DoButton_Menu(&s_FenbotAutoStartButton, Localize("Запустить маршрут"), 0, &Row))
		{
			const bool Started = FenbotControls.PlayFenbotRoute();
			GameClient()->Echo(Started ?
						   "Fenbot: автопрохождение начато." :
						   "Fenbot: сначала построй и проверь маршрут.");
		}
	}
	s_GameFunctionsScrollRegion.End();
}

void CMenus::RenderSettingsMacros(CUIRect MainView)
{
	static int s_MacroSubPage = 0;
	static CButtonContainer s_MacroTab, s_MacroSettingsTab, s_RouteTab;
	static CButtonContainer s_RouteBuildButton, s_RouteMainMacroButton;
	static CButtonContainer s_ImportBindsButton;
	static CButtonContainer s_RecordButton, s_PlayButton, s_ContinueButton, s_RenameButton, s_DeleteButton;
	static CButtonContainer s_CreateFolderButton, s_BackToRootButton, s_FolderDropdownButton;
	static bool s_FoldersExpanded = false;
	static float s_FolderPanelProgress = 0.0f;
	static int64_t s_FolderPanelLastUpdate = 0;
	static CButtonContainer s_PinButton, s_MoveButton;
	static CButtonContainer s_LoopToggle, s_BackgroundPlaybackToggle, s_TrajectoryToggle;
	static CButtonContainer s_TrajectoryLineToggle, s_TrajectoryTrickshotsToggle;
	static CButtonContainer s_PracticeFreezeOthersToggle, s_PracticeSwitchModeButton;
	static CButtonContainer s_aMacroButtons[1024];
	static CButtonContainer s_aFolderButtons[256];
	static CButtonContainer s_aFolderPinButtons[256];
	static CButtonContainer s_aFolderDeleteButtons[256];
	static CButtonContainer s_aRouteMacroButtons[1024];
	static CButtonContainer s_aRouteAddTpButtons[1024];
	static CButtonContainer s_aRouteClearButtons[64];
	static CButtonContainer s_RouteAddBranchButton;
	static bool s_RouteSelectingRoot = false;
	static char s_aRouteTarget[96] = "";
	static char s_aSelectedMacro[96] = "";
	static char s_aRenameInputFor[96] = "";
	static char s_aMacroFolder[48] = "";
	static char s_aConfirmDeleteFolder[48] = "";
	static char s_aDraggingMacro[96] = "";
	static char s_aRouteRoot[96] = "";
	static std::vector<std::string> s_vSelectedMacros;
	static CLineInputBuffered<64> s_RenameInput;
	static CLineInputBuffered<64> s_NewMacroName;
	static CLineInputBuffered<48> s_NewFolderName;
	static CLineInputBuffered<80> s_MacroSearch;
	static CLineInputBuffered<80> s_RouteSearch;
	static CScrollRegion s_MacroListScrollRegion;
	static CScrollRegion s_MacroFolderScrollRegion;
	static CScrollRegion s_RouteMacroScrollRegion;
	static CScrollRegion s_RouteBranchScrollRegion;
	static CScrollRegionParams s_ScrollParams;
	static CButtonContainer s_aFolderConfirmButtons[256];

	if(s_MacroSubPage > 2)
		s_MacroSubPage = 0;
	CUIRect TabRow, TabA, TabB, TabC, Rest;
	MainView.HSplitTop(28.0f, &TabRow, &MainView);
	const float TabWidth = (TabRow.w - 8.0f) / 3.0f;
	TabRow.VSplitLeft(TabWidth, &TabA, &Rest);
	Rest.VSplitLeft(4.0f, nullptr, &Rest);
	Rest.VSplitLeft(TabWidth, &TabB, &Rest);
	Rest.VSplitLeft(4.0f, nullptr, &TabC);
	if(DoButton_Menu(&s_MacroTab, Localize("Макросы"), s_MacroSubPage == 0, &TabA))
		s_MacroSubPage = 0;
	if(DoButton_Menu(&s_MacroSettingsTab, Localize("Настройки"), s_MacroSubPage == 1, &TabB))
		s_MacroSubPage = 1;
	if(DoButton_Menu(&s_RouteTab, Localize("Маршруты"), s_MacroSubPage == 2, &TabC))
		s_MacroSubPage = 2;

	CControls &Controls = GameClient()->m_Controls;
	CUIRect Row;
	bool DropRequested = false;
	char aDropFolder[48] = "";
	if(s_MacroSubPage == 0)
	{
		std::vector<CControls::SMacroInfo> vMacros;
		std::vector<std::string> vFolders;
		Controls.GetMacroList(vMacros, s_aMacroFolder);
		Controls.GetMacroFolders(vFolders);

		if(Controls.MacroRecording())
			str_copy(s_aSelectedMacro, Controls.MacroRecordingName());
		if(str_comp(s_aRenameInputFor, s_aSelectedMacro) != 0)
		{
			const char *pBaseName = strrchr(s_aSelectedMacro, '/');
			s_RenameInput.Set(pBaseName ? pBaseName + 1 : s_aSelectedMacro);
			str_copy(s_aRenameInputFor, s_aSelectedMacro);
		}
		if(!s_aSelectedMacro[0] && !vMacros.empty())
			str_copy(s_aSelectedMacro, vMacros.front().m_aName);

		MainView.HSplitTop(30.0f, &Row, &MainView);
		if(!Controls.MacroRecording() && !Controls.MacroPlaying())
		{
			CUIRect NameLabel, NameInput;
			Row.VSplitLeft(96.0f, &NameLabel, &NameInput);
			Ui()->DoLabel(&NameLabel, Localize("Имя:"), 12.0f, TEXTALIGN_ML);
			Ui()->DoClearableEditBox(&s_NewMacroName, &NameInput, 12.0f);
		}

		MainView.HSplitTop(34.0f, &Row, &MainView);
		CUIRect RecordButton, PlayButton, Tail;
		const float ActionButtonWidth = (Row.w - 4.0f) / 2.0f;
		Row.VSplitLeft(ActionButtonWidth, &RecordButton, &Tail);
		Tail.VSplitLeft(4.0f, nullptr, &PlayButton);
		if(Controls.MacroRecording())
		{
			if(DoButton_Menu(&s_RecordButton, Localize("Остановить и сохранить"), 0, &RecordButton))
				Controls.StopMacroRecording();
		}
		else if(Controls.MacroPlaying())
		{
			if(DoButton_Menu(&s_RecordButton, Localize("Остановить"), 0, &RecordButton))
				Controls.StopMacroRecording();
		}
		else if(DoButton_Menu(&s_RecordButton, Localize("Начать запись"), 0, &RecordButton))
		{
			char aMacroName[96];
			if(s_aMacroFolder[0])
				str_format(aMacroName, sizeof(aMacroName), "%s/%s", s_aMacroFolder, s_NewMacroName.GetString());
			else
				str_copy(aMacroName, s_NewMacroName.GetString());
			if(Controls.StartMacroRecording(aMacroName))
			{
				str_copy(s_aSelectedMacro, Controls.MacroRecordingName());
				s_vSelectedMacros.clear();
				str_copy(s_aRenameInputFor, "");
			}
		}
		const bool CanPlay = !Controls.MacroRecording() && !Controls.MacroPlaying() && s_aSelectedMacro[0];
		if(CanPlay && DoButton_Menu(&s_PlayButton, Localize("Запустить"), 0, &PlayButton))
			Controls.PlayMacro(s_aSelectedMacro);
		else if(!CanPlay)
			DoButton_Menu(&s_PlayButton, Localize("Запустить"), 0, &PlayButton);

		MainView.HSplitTop(22.0f, &Row, &MainView);
		char aStatus[160];
		if(Controls.MacroRecording())
			str_format(aStatus, sizeof(aStatus), "Запись: %s | %d тиков", Controls.MacroRecordingName(), Controls.MacroFrameCount());
		else if(Controls.MacroPlaying())
			str_format(aStatus, sizeof(aStatus), "Воспроизведение: %d / %d", Controls.MacroPosition(), Controls.MacroFrameCount());
		else
			str_copy(aStatus, Localize("Выбери макрос, чтобы запустить или продолжить редактирование."));
		Ui()->DoLabel(&Row, aStatus, 11.0f, TEXTALIGN_ML);

		MainView.HSplitTop(27.0f, &Row, &MainView);
		CUIRect SearchLabel, SearchInput;
		Row.VSplitLeft(58.0f, &SearchLabel, &SearchInput);
		Ui()->DoLabel(&SearchLabel, Localize("Поиск"), 12.0f, TEXTALIGN_ML);
		Ui()->DoClearableEditBox(&s_MacroSearch, &SearchInput, 12.0f);

		MainView.HSplitTop(26.0f, &Row, &MainView);
		if(DoButton_Menu(&s_FolderDropdownButton,
			   s_aMacroFolder[0] ? s_aMacroFolder : Localize("Макросы в корне"),
			   s_FoldersExpanded, &Row))
			s_FoldersExpanded = !s_FoldersExpanded;

		const int64_t FolderNow = time_get();
		if(s_FolderPanelLastUpdate == 0)
			s_FolderPanelLastUpdate = FolderNow;
		const float FolderElapsed = std::clamp(
			(float)(FolderNow - s_FolderPanelLastUpdate) / (float)time_freq(), 0.0f, 0.1f);
		s_FolderPanelLastUpdate = FolderNow;
		const float FolderTarget = s_FoldersExpanded ? 1.0f : 0.0f;
		s_FolderPanelProgress += (FolderTarget - s_FolderPanelProgress) * std::min(1.0f, FolderElapsed * 12.0f);
		const float FolderPanelHeight = 118.0f * s_FolderPanelProgress;
		if(FolderPanelHeight > 1.0f)
		{
			CUIRect FolderPanel;
			MainView.HSplitTop(FolderPanelHeight, &FolderPanel, &MainView);
			if(FolderPanel.h >= 26.0f)
			{
				CUIRect CreateFolderRow, FolderInput, CreateButton;
				FolderPanel.HSplitTop(26.0f, &CreateFolderRow, &FolderPanel);
				CreateFolderRow.VSplitRight(112.0f, &FolderInput, &CreateButton);
				Ui()->DoEditBox(&s_NewFolderName, &FolderInput, 12.0f);
				if(DoButton_Menu(&s_CreateFolderButton, Localize("Создать папку"), 0, &CreateButton))
				{
					const std::string NewFolder = s_NewFolderName.GetString();
					if(Controls.CreateMacroFolder(NewFolder.c_str()))
					{
						str_copy(s_aMacroFolder, NewFolder.c_str());
						s_NewFolderName.Set("");
						s_vSelectedMacros.clear();
						s_aSelectedMacro[0] = '\0';
						GameClient()->Echo("Папка создана.");
					}
					else
						GameClient()->Echo("Не удалось создать папку. Проверь название.");
				}
			}

			if(FolderPanel.h >= 26.0f)
			{
				CUIRect RootRow;
				FolderPanel.HSplitTop(26.0f, &RootRow, &FolderPanel);
				if(s_aDraggingMacro[0] && !Ui()->MouseButton(0) && Ui()->MouseHovered(&RootRow))
				{
					DropRequested = true;
					aDropFolder[0] = '\0';
				}
				else if(DoButton_Menu(&s_BackToRootButton, Localize("Макросы в корне"), !s_aMacroFolder[0], &RootRow))
				{
					s_aMacroFolder[0] = '\0';
					s_FoldersExpanded = false;
					s_aConfirmDeleteFolder[0] = '\0';
					s_vSelectedMacros.clear();
					s_aSelectedMacro[0] = '\0';
				}
			}

			if(FolderPanel.h > 2.0f)
			{
				CUIRect FolderListArea = FolderPanel;
				s_ScrollParams.m_ScrollUnit = 27.0f;
				s_MacroFolderScrollRegion.Begin(&FolderListArea, &s_ScrollParams);
				CUIRect FolderContent = FolderListArea;
				for(size_t i = 0; i < vFolders.size() && i < std::size(s_aFolderButtons); ++i)
				{
					CUIRect FolderRow, NameCell, PinCell, DeleteCell;
					FolderContent.HSplitTop(27.0f, &FolderRow, &FolderContent);
					if(!s_MacroFolderScrollRegion.AddRect(FolderRow))
						continue;
					FolderRow.VSplitRight(160.0f, &NameCell, &PinCell);
					PinCell.VSplitLeft(48.0f, &PinCell, &DeleteCell);
					if(s_aDraggingMacro[0] && !Ui()->MouseButton(0) && Ui()->MouseHovered(&NameCell))
					{
						DropRequested = true;
						str_copy(aDropFolder, vFolders[i].c_str());
					}
					else if(DoButton_Menu(&s_aFolderButtons[i], vFolders[i].c_str(),
							str_comp(s_aMacroFolder, vFolders[i].c_str()) == 0, &NameCell))
					{
						str_copy(s_aMacroFolder, vFolders[i].c_str());
						s_FoldersExpanded = false;
						s_aConfirmDeleteFolder[0] = '\0';
						s_vSelectedMacros.clear();
						s_aSelectedMacro[0] = '\0';
					}

					const bool Pinned = Controls.IsMacroFolderPinned(vFolders[i].c_str());
					if(DoButton_Menu(&s_aFolderPinButtons[i], Pinned ? "★" : "Закрепить", Pinned, &PinCell))
						Controls.ToggleMacroFolderPin(vFolders[i].c_str());

					const bool Confirming = str_comp(s_aConfirmDeleteFolder, vFolders[i].c_str()) == 0;
					CUIRect CancelCell, ConfirmCell;
					if(Confirming)
					{
						DeleteCell.VSplitLeft(DeleteCell.w * 0.5f, &CancelCell, &ConfirmCell);
						if(DoButton_Menu(&s_aFolderDeleteButtons[i], Localize("Отмена"), 0, &CancelCell))
							s_aConfirmDeleteFolder[0] = '\0';
						if(DoButton_Menu(&s_aFolderConfirmButtons[i], Localize("Точно удалить"), 0, &ConfirmCell))
						{
							if(Controls.DeleteMacroFolder(vFolders[i].c_str()))
							{
								const std::string FolderPrefix = vFolders[i] + "/";
								if(str_startswith(s_aSelectedMacro, FolderPrefix.c_str()))
									s_aSelectedMacro[0] = '\0';
								if(str_comp(s_aMacroFolder, vFolders[i].c_str()) == 0)
									s_aMacroFolder[0] = '\0';
								s_aConfirmDeleteFolder[0] = '\0';
								GameClient()->Echo("Папка удалена вместе с содержимым.");
							}
							else
								GameClient()->Echo(Pinned ? "Сначала сними закрепление с папки." : "Не удалось удалить папку.");
						}
					}
					else if(DoButton_Menu(&s_aFolderDeleteButtons[i], Localize("Удалить"), 0, &DeleteCell))
						str_copy(s_aConfirmDeleteFolder, vFolders[i].c_str());
				}
				s_MacroFolderScrollRegion.End();
			}
		}

		// Search filter applies only to the current folder's files.
		if(!s_MacroSearch.IsEmpty())
		{
			const std::string Query = s_MacroSearch.GetString();
			vMacros.erase(std::remove_if(vMacros.begin(), vMacros.end(), [&](const CControls::SMacroInfo &Info) {
				const std::string Name = Info.m_aName;
				const std::string MapName = Info.m_aMapName;
				return Name.find(Query) == std::string::npos && MapName.find(Query) == std::string::npos;
			}),
				vMacros.end());
		}

		CUIRect MacroListDropArea;
		MainView.HSplitTop(156.0f, &MacroListDropArea, &MainView);
		s_ScrollParams.m_ScrollUnit = 34.0f;
		s_ScrollParams.m_ScrollbarThickness = 26.0f;
		s_ScrollParams.m_SliderMinSize = 48.0f;
		s_ScrollParams.m_ForceShowScrollbar = true;
		s_MacroListScrollRegion.Begin(&MacroListDropArea, &s_ScrollParams);
		CUIRect Content = MacroListDropArea;
		for(size_t i = 0; i < vMacros.size() && i < std::size(s_aMacroButtons); ++i)
		{
			CUIRect MacroRow;
			Content.HSplitTop(27.0f, &MacroRow, &Content);
			const bool Selected = str_comp(s_aSelectedMacro, vMacros[i].m_aName) == 0;
			const bool MultiSelected = std::find(s_vSelectedMacros.begin(), s_vSelectedMacros.end(), vMacros[i].m_aName) != s_vSelectedMacros.end();
			if(!s_MacroListScrollRegion.AddRect(MacroRow))
				continue;

			const bool ShiftClick = Input()->ShiftIsPressed() && Ui()->MouseButtonClicked(0) && Ui()->MouseHovered(&MacroRow);
			if(ShiftClick)
			{
				auto It = std::find(s_vSelectedMacros.begin(), s_vSelectedMacros.end(), vMacros[i].m_aName);
				if(It == s_vSelectedMacros.end())
					s_vSelectedMacros.emplace_back(vMacros[i].m_aName);
				else
					s_vSelectedMacros.erase(It);
				str_copy(s_aDraggingMacro, vMacros[i].m_aName);
				str_copy(s_aSelectedMacro, vMacros[i].m_aName);
				str_copy(s_aRenameInputFor, "");
			}
			char aLabel[180];
			char aDuration[32];
			const int TotalSeconds = std::max(0, vMacros[i].m_DurationMs / 1000);
			const int Minutes = TotalSeconds / 60;
			const int Seconds = TotalSeconds % 60;
			if(Minutes > 0 && Seconds == 0)
			{
				const int LastTwo = Minutes % 100;
				const int LastOne = Minutes % 10;
				const char *pMinuteWord = "минут";
				if(LastTwo < 11 || LastTwo > 14)
				{
					if(LastOne == 1)
						pMinuteWord = "минута";
					else if(LastOne >= 2 && LastOne <= 4)
						pMinuteWord = "минуты";
				}
				str_format(aDuration, sizeof(aDuration), "%d %s", Minutes, pMinuteWord);
			}
			else if(Minutes > 0)
				str_format(aDuration, sizeof(aDuration), "%dм. %dс.", Minutes, Seconds);
			else
				str_format(aDuration, sizeof(aDuration), "%dс.", Seconds);
			str_format(aLabel, sizeof(aLabel), "%s%s | %s | %d тиков | %s",
				vMacros[i].m_Pinned ? "★ " : "",
				strrchr(vMacros[i].m_aName, '/') ? strrchr(vMacros[i].m_aName, '/') + 1 : vMacros[i].m_aName,
				aDuration, vMacros[i].m_TickCount, vMacros[i].m_aMapName);
			if(!ShiftClick && DoButton_Menu(&s_aMacroButtons[i], aLabel, Selected || MultiSelected, &MacroRow))
			{
				if(!Input()->ShiftIsPressed())
				{
					s_vSelectedMacros.clear();
					s_vSelectedMacros.emplace_back(vMacros[i].m_aName);
				}
				str_copy(s_aSelectedMacro, vMacros[i].m_aName);
				const char *pBaseName = strrchr(s_aSelectedMacro, '/');
				s_RenameInput.Set(pBaseName ? pBaseName + 1 : s_aSelectedMacro);
				s_NewMacroName.Set(pBaseName ? pBaseName + 1 : s_aSelectedMacro);
				str_copy(s_aRenameInputFor, s_aSelectedMacro);
			}
		}
		s_MacroListScrollRegion.End();

		if(s_aSelectedMacro[0] && !Controls.MacroRecording() && !Controls.MacroPlaying())
		{
			MainView.HSplitTop(28.0f, &Row, &MainView);
			if(DoButton_Menu(&s_ContinueButton, Localize("Продолжить с конца"), 0, &Row))
				Controls.ContinueMacroRecording(s_aSelectedMacro);

			MainView.HSplitTop(28.0f, &Row, &MainView);
			CUIRect NameLabel, NameInput;
			Row.VSplitLeft(72.0f, &NameLabel, &NameInput);
			Ui()->DoLabel(&NameLabel, Localize("Название:"), 12.0f, TEXTALIGN_ML);
			Ui()->DoClearableEditBox(&s_RenameInput, &NameInput, 12.0f);

			MainView.HSplitTop(28.0f, &Row, &MainView);
			CUIRect RenameButton, PinButton, DeleteButton, Half;
			Row.VSplitLeft(Row.w / 3.0f, &RenameButton, &Half);
			Half.VSplitLeft(Row.w / 3.0f, &PinButton, &DeleteButton);
			if(DoButton_Menu(&s_RenameButton, Localize("Переименовать"), 0, &RenameButton))
			{
				if(!s_RenameInput.IsEmpty())
				{
					const char *pSlash = strrchr(s_aSelectedMacro, '/');
					char aNewName[96];
					if(pSlash)
					{
						char aFolder[48];
						const size_t FolderLength = (size_t)(pSlash - s_aSelectedMacro);
						str_copy(aFolder, s_aSelectedMacro, (int)FolderLength + 1);
						str_format(aNewName, sizeof(aNewName), "%s/%s", aFolder, s_RenameInput.GetString());
					}
					else
						str_copy(aNewName, s_RenameInput.GetString());
					if(Controls.RenameMacro(s_aSelectedMacro, aNewName))
					{
						str_copy(s_aSelectedMacro, aNewName);
						s_aRenameInputFor[0] = '\0';
						GameClient()->Echo("Макрос переименован.");
					}
				}
			}
			const bool Pinned = Controls.IsMacroPinned(s_aSelectedMacro);
			if(DoButton_Menu(&s_PinButton, Pinned ? "Снять ★" : "Закрепить ★", Pinned, &PinButton))
				Controls.ToggleMacroPin(s_aSelectedMacro);
			if(DoButton_Menu(&s_DeleteButton, Localize("Удалить"), 0, &DeleteButton))
			{
				if(Controls.DeleteMacro(s_aSelectedMacro))
				{
					s_aSelectedMacro[0] = '\0';
					s_aRenameInputFor[0] = '\0';
					GameClient()->Echo("Макрос удалён.");
				}
				else
					GameClient()->Echo(Pinned ? "Сначала сними закрепление." : "Не удалось удалить макрос.");
			}
			const char *pSelectedSlash = strrchr(s_aSelectedMacro, '/');
			const std::string SelectedFolder = pSelectedSlash ? std::string(s_aSelectedMacro, pSelectedSlash - s_aSelectedMacro) : std::string();
			if(SelectedFolder != s_aMacroFolder)
			{
				MainView.HSplitTop(28.0f, &Row, &MainView);
				if(DoButton_Menu(&s_MoveButton, s_aMacroFolder[0] ? "Переместить в эту папку" : "Переместить в корень", 0, &Row))
				{
					const char *pBase = pSelectedSlash ? pSelectedSlash + 1 : s_aSelectedMacro;
					char aBase[96];
					str_copy(aBase, pBase);
					if(Controls.MoveMacroToFolder(s_aSelectedMacro, s_aMacroFolder))
					{
						if(s_aMacroFolder[0])
							str_format(s_aSelectedMacro, sizeof(s_aSelectedMacro), "%s/%s", s_aMacroFolder, aBase);
						else
							str_copy(s_aSelectedMacro, aBase);
						GameClient()->Echo("Макрос перемещён.");
					}
				}
			}
		}

		if(s_aDraggingMacro[0] && !Ui()->MouseButton(0))
		{
			if(Ui()->MouseHovered(&MacroListDropArea))
			{
				DropRequested = true;
				str_copy(aDropFolder, s_aMacroFolder);
			}
			if(DropRequested)
			{
				std::vector<std::string> vMove = s_vSelectedMacros;
				if(vMove.empty())
					vMove.emplace_back(s_aDraggingMacro);
				const int Moved = Controls.MoveMacrosToFolder(vMove, aDropFolder);
				if(Moved > 0)
				{
					str_copy(s_aMacroFolder, aDropFolder);
					GameClient()->Echo("Выбранные макросы перемещены в выбранную папку.");
				}
				else
					GameClient()->Echo("Не удалось переместить выбранные макросы. Проверь закрепление и совпадения имён.");
				s_vSelectedMacros.clear();
			}
			s_aDraggingMacro[0] = '\0';
		}
	}
	else if(s_MacroSubPage == 1)
	{
		MainView.HSplitTop(24.0f, &Row, &MainView);
		Ui()->DoLabel(&Row, Localize("Поведение макроса"), 14.0f, TEXTALIGN_ML);
		MainView.HSplitTop(30.0f, &Row, &MainView);
		if(DoButton_CheckBox(&s_LoopToggle, Localize("Повторять по кругу"), g_Config.m_ClMacroLoop, &Row))
			g_Config.m_ClMacroLoop = !g_Config.m_ClMacroLoop;
		MainView.HSplitTop(30.0f, &Row, &MainView);
		if(DoButton_CheckBox(&s_BackgroundPlaybackToggle, Localize("Продолжать макрос в фоне / после Alt+Tab"), g_Config.m_ClMacroBackgroundPlayback, &Row))
			g_Config.m_ClMacroBackgroundPlayback = !g_Config.m_ClMacroBackgroundPlayback;
		MainView.HSplitTop(30.0f, &Row, &MainView);
		if(DoButton_CheckBox(&s_TrajectoryToggle, Localize("Показывать точку попадания"), g_Config.m_ClMacroTrajectory, &Row))
			g_Config.m_ClMacroTrajectory = !g_Config.m_ClMacroTrajectory;
		MainView.HSplitTop(30.0f, &Row, &MainView);
		if(DoButton_CheckBox(&s_TrajectoryLineToggle, Localize("Показывать линию траектории"), g_Config.m_ClMacroTrajectoryLine, &Row))
			g_Config.m_ClMacroTrajectoryLine = !g_Config.m_ClMacroTrajectoryLine;
		MainView.HSplitTop(30.0f, &Row, &MainView);
		if(DoButton_CheckBox(&s_TrajectoryTrickshotsToggle, Localize("Показывать точки рикошетов / трекшотов"), g_Config.m_ClMacroTrajectoryTrickshots, &Row))
			g_Config.m_ClMacroTrajectoryTrickshots = !g_Config.m_ClMacroTrajectoryTrickshots;
		MainView.HSplitTop(30.0f, &Row, &MainView);
		if(DoButton_CheckBox(&s_PracticeFreezeOthersToggle, Localize("Фиксировать других игроков в FP"), g_Config.m_ClMacroPracticeFreezeOthers, &Row))
			g_Config.m_ClMacroPracticeFreezeOthers = !g_Config.m_ClMacroPracticeFreezeOthers;
		MainView.HSplitTop(30.0f, &Row, &MainView);
		const char *pSwitchMode = g_Config.m_ClMacroPracticeSwitchMode == 1 ?
						  "Переключатели FP: только дамми" :
					  g_Config.m_ClMacroPracticeSwitchMode == 2 ? "Переключатели FP: отключены" :
										      "Переключатели FP: все тии";
		if(DoButton_Menu(&s_PracticeSwitchModeButton, Localize(pSwitchMode), 0, &Row))
			g_Config.m_ClMacroPracticeSwitchMode = (g_Config.m_ClMacroPracticeSwitchMode + 1) % 3;
		MainView.HSplitTop(22.0f, &Row, &MainView);
		Ui()->DoLabel(&Row, Localize("Эти переключатели меняют только локальный FP-мир; реальные серверные двери и switcher контролирует сервер."), 10.5f, TEXTALIGN_ML);

		MainView.HSplitTop(22.0f, &Row, &MainView);
		Ui()->DoLabel(&Row, Localize("Чувствительность и скорость FP"), 14.0f, TEXTALIGN_ML);
		MainView.HSplitTop(34.0f, &Row, &MainView);
		Ui()->DoScrollbarOption(&g_Config.m_ClMacroMouseSens, &g_Config.m_ClMacroMouseSens, &Row,
			Localize("Чувствительность записи"), 1, 500, &CUi::ms_LogarithmicScrollbarScale,
			CUi::SCROLLBAR_OPTION_NOCLAMPVALUE);
		MainView.HSplitTop(34.0f, &Row, &MainView);
		Ui()->DoScrollbarOption(&g_Config.m_ClMacroPracticeRate, &g_Config.m_ClMacroPracticeRate, &Row,
			Localize("Скорость FP и записи (тиков/с); воспроизведение запускается на 50"), 1, 50, &CUi::ms_LogarithmicScrollbarScale,
			CUi::SCROLLBAR_OPTION_NOCLAMPVALUE);
		MainView.HSplitTop(34.0f, &Row, &MainView);
		if(DoButton_Menu(&s_ImportBindsButton, Localize("Импортировать бинды"), 0, &Row))
			Controls.ImportMacroBinds();
	}
	else if(s_MacroSubPage == 2)
	{
		std::vector<CControls::SMacroInfo> vMacros;
		std::vector<CControls::SMacroRouteBranch> vBranches;
		std::vector<std::string> vFolders;
		Controls.GetMacroList(vMacros);
		Controls.GetMacroFolders(vFolders);
		for(const std::string &Folder : vFolders)
		{
			std::vector<CControls::SMacroInfo> vFolderMacros;
			Controls.GetMacroList(vFolderMacros, Folder.c_str());
			vMacros.insert(vMacros.end(), vFolderMacros.begin(), vFolderMacros.end());
		}
		std::sort(vMacros.begin(), vMacros.end(), [](const CControls::SMacroInfo &A, const CControls::SMacroInfo &B) {
			return str_comp_nocase(A.m_aName, B.m_aName) < 0;
		});
		auto HasMacro = [&](const char *pName) {
			return std::any_of(vMacros.begin(), vMacros.end(), [&](const CControls::SMacroInfo &Macro) {
				return str_comp(Macro.m_aName, pName) == 0;
			});
		};
		if(s_aRouteRoot[0] && !HasMacro(s_aRouteRoot))
		{
			s_aRouteRoot[0] = 0;
			s_aRouteTarget[0] = 0;
			s_RouteSelectingRoot = true;
		}
		if(s_aRouteTarget[0] && (!HasMacro(s_aRouteTarget) || str_comp(s_aRouteRoot, s_aRouteTarget) == 0))
			s_aRouteTarget[0] = 0;
		if(!s_aRouteRoot[0])
			s_RouteSelectingRoot = true;
		Controls.GetMacroRouteBranches(s_aRouteRoot, vBranches);

		int NextOption = 1;
		while(NextOption <= 64 && std::any_of(vBranches.begin(), vBranches.end(), [&](const CControls::SMacroRouteBranch &Branch) {
			return Branch.m_Option == NextOption;
		}))
			++NextOption;

		// Top row: choose the root macro and add the selected macro as its next TP.
		MainView.HSplitTop(34.0f, &Row, &MainView);
		CUIRect RootButton, AddTpButton;
		Row.VSplitRight(154.0f, &RootButton, &AddTpButton);
		char aRootLabel[180];
		if(s_RouteSelectingRoot)
			str_copy(aRootLabel, "Выбери главный макрос ниже");
		else
			str_format(aRootLabel, sizeof(aRootLabel), "Главный макрос: %s", s_aRouteRoot[0] ? s_aRouteRoot : "не выбран");
		if(DoButton_Menu(&s_RouteMainMacroButton, aRootLabel, s_RouteSelectingRoot, &RootButton))
		{
			s_RouteSelectingRoot = !s_RouteSelectingRoot;
			s_aRouteTarget[0] = 0;
		}
		char aAddTpLabel[96];
		if(s_aRouteTarget[0])
			str_format(aAddTpLabel, sizeof(aAddTpLabel), "Добавить TP %d", NextOption);
		else
			str_copy(aAddTpLabel, "Выбери макрос для TP");
		if(DoButton_Menu(&s_RouteAddBranchButton, Localize(aAddTpLabel), 0, &AddTpButton))
		{
			if(!s_aRouteRoot[0])
				GameClient()->Echo("TP: сначала выбери главный макрос.");
			else if(!s_aRouteTarget[0])
				GameClient()->Echo("TP: выбери макрос в списке поиска.");
			else if(Controls.AddMacroRouteBranch(s_aRouteRoot, s_aRouteTarget, 0))
			{
				Controls.GetMacroRouteBranches(s_aRouteRoot, vBranches);
				s_aRouteTarget[0] = 0;
				GameClient()->Echo("TP добавлен в маршрут.");
			}
			else
				GameClient()->Echo("Не удалось добавить TP. Проверь имя и порядок макросов.");
		}

		// Show which branch is currently armed before the user clicks Add.
		MainView.HSplitTop(20.0f, &Row, &MainView);
		if(s_aRouteTarget[0])
		{
			char aTargetLabel[160];
			str_format(aTargetLabel, sizeof(aTargetLabel), "Следующий TP %d: %s", NextOption, s_aRouteTarget);
			Ui()->DoLabel(&Row, aTargetLabel, 10.5f, TEXTALIGN_ML);
		}
		else
			Ui()->DoLabel(&Row, Localize("Выбери главный макрос, затем просто кликни по макросу — он добавится как следующий TP."), 10.5f, TEXTALIGN_ML);

		// Search and select the next macro.
		MainView.HSplitTop(27.0f, &Row, &MainView);
		CUIRect SearchLabel, SearchInput;
		Row.VSplitLeft(116.0f, &SearchLabel, &SearchInput);
		Ui()->DoLabel(&SearchLabel, Localize("Поиск макросов"), 11.0f, TEXTALIGN_ML);
		Ui()->DoClearableEditBox(&s_RouteSearch, &SearchInput, 12.0f);

		CUIRect MacroList;
		MainView.HSplitTop(126.0f, &MacroList, &MainView);
		MacroList.Draw(ColorRGBA(0.04f, 0.12f, 0.08f, 0.30f), IGraphics::CORNER_ALL, 5.0f);
		MacroList.Margin(4.0f, &MacroList);
		s_ScrollParams = CScrollRegionParams();
		s_ScrollParams.m_ScrollUnit = 26.0f;
		s_ScrollParams.m_ScrollbarThickness = 18.0f;
		s_ScrollParams.m_SliderMinSize = 34.0f;
		s_ScrollParams.m_ForceShowScrollbar = true;
		s_RouteMacroScrollRegion.Begin(&MacroList, &s_ScrollParams);
		CUIRect MacroContent = MacroList;
		const std::string Query = s_RouteSearch.GetString();
		bool FoundMacro = false;
		for(size_t i = 0; i < vMacros.size() && i < std::size(s_aRouteMacroButtons); ++i)
		{
			const char *pName = vMacros[i].m_aName;
			if(!Query.empty() && !str_find_nocase(pName, Query.c_str()))
				continue;

			CUIRect MacroRow, SelectMacroRow, AddTpCell;
			MacroContent.HSplitTop(25.0f, &MacroRow, &MacroContent);
			if(!s_RouteMacroScrollRegion.AddRect(MacroRow))
				continue;
			const bool IsRoot = str_comp(s_aRouteRoot, pName) == 0;
			const bool IsTarget = str_comp(s_aRouteTarget, pName) == 0;
			MacroRow.VSplitRight(54.0f, &SelectMacroRow, &AddTpCell);
			char aLabel[180];
			if(IsRoot)
				str_format(aLabel, sizeof(aLabel), "◆  Главный: %s", pName);
			else if(IsTarget)
				str_format(aLabel, sizeof(aLabel), "✓  Выбран: %s", pName);
			else
				str_format(aLabel, sizeof(aLabel), "%s", pName);

			if(DoButton_Menu(&s_aRouteMacroButtons[i], aLabel, IsRoot || IsTarget, &SelectMacroRow))
			{
				if(s_RouteSelectingRoot || !s_aRouteRoot[0])
				{
					str_copy(s_aRouteRoot, pName);
					s_aRouteTarget[0] = 0;
					s_RouteSelectingRoot = false;
					Controls.GetMacroRouteBranches(s_aRouteRoot, vBranches);
				}
				else if(!IsRoot)
				{
					str_copy(s_aRouteTarget, pName);
					GameClient()->Echo("Выбран макрос назначения. Нажми «TP +» справа или общую кнопку сверху.");
				}
			}
			if(s_aRouteRoot[0] && !IsRoot &&
				DoButton_Menu(&s_aRouteAddTpButtons[i], Localize("TP +"), 0, &AddTpCell))
			{
				if(Controls.AddMacroRouteBranch(s_aRouteRoot, pName, 0))
				{
					Controls.GetMacroRouteBranches(s_aRouteRoot, vBranches);
					s_aRouteTarget[0] = 0;
				}
				else
					GameClient()->Echo("Не удалось добавить TP: проверь, что оба макроса сохранены и имеют разные имена.");
			}
			FoundMacro = true;
		}
		if(!FoundMacro)
		{
			CUIRect EmptyRow;
			MacroContent.HSplitTop(26.0f, &EmptyRow, nullptr);
			Ui()->DoLabel(&EmptyRow, Localize("Макросы не найдены"), 11.0f, TEXTALIGN_MC);
			s_RouteMacroScrollRegion.AddRect(EmptyRow);
		}
		s_RouteMacroScrollRegion.End();

		// Blue preview area: the main macro followed by its ordered TP macros.
		MainView.HSplitTop(24.0f, &Row, &MainView);
		Ui()->DoLabel(&Row, Localize("Собранный маршрут"), 12.0f, TEXTALIGN_ML);
		CUIRect RouteList;
		MainView.HSplitTop(112.0f, &RouteList, &MainView);
		RouteList.Draw(ColorRGBA(0.05f, 0.09f, 0.16f, 0.32f), IGraphics::CORNER_ALL, 5.0f);
		RouteList.Margin(4.0f, &RouteList);
		s_ScrollParams = CScrollRegionParams();
		s_ScrollParams.m_ScrollUnit = 26.0f;
		s_ScrollParams.m_ScrollbarThickness = 18.0f;
		s_ScrollParams.m_SliderMinSize = 34.0f;
		s_ScrollParams.m_ForceShowScrollbar = true;
		s_RouteBranchScrollRegion.Begin(&RouteList, &s_ScrollParams);
		CUIRect RouteContent = RouteList;
		bool HasRouteRow = false;
		if(s_aRouteRoot[0])
		{
			CUIRect RootRow;
			RouteContent.HSplitTop(25.0f, &RootRow, &RouteContent);
			if(s_RouteBranchScrollRegion.AddRect(RootRow))
			{
				char aLabel[180];
				str_format(aLabel, sizeof(aLabel), "СТАРТ  →  %s", s_aRouteRoot);
				Ui()->DoLabel(&RootRow, aLabel, 10.5f, TEXTALIGN_ML);
			}
			HasRouteRow = true;
		}
		for(size_t i = 0; i < vBranches.size() && i < std::size(s_aRouteClearButtons); ++i)
		{
			CUIRect BranchRow, BranchLabel, RemoveButton;
			RouteContent.HSplitTop(25.0f, &BranchRow, &RouteContent);
			if(!s_RouteBranchScrollRegion.AddRect(BranchRow))
				continue;
			BranchRow.VSplitRight(72.0f, &BranchLabel, &RemoveButton);
			char aBranchLabel[180];
			str_format(aBranchLabel, sizeof(aBranchLabel), "TP %d  →  %s",
				vBranches[i].m_Option, vBranches[i].m_aName);
			Ui()->DoLabel(&BranchLabel, aBranchLabel, 10.5f, TEXTALIGN_ML);
			HasRouteRow = true;
			if(DoButton_Menu(&s_aRouteClearButtons[i], Localize("Убрать"), 0, &RemoveButton))
			{
				if(Controls.RemoveMacroRouteBranch(s_aRouteRoot, vBranches[i].m_aName))
				{
					Controls.GetMacroRouteBranches(s_aRouteRoot, vBranches);
					GameClient()->Echo("TP удалён из маршрута.");
					break;
				}
			}
		}
		if(!HasRouteRow)
		{
			CUIRect EmptyRow;
			RouteContent.HSplitTop(26.0f, &EmptyRow, nullptr);
			Ui()->DoLabel(&EmptyRow, Localize("Выбери главный макрос и добавь к нему TP"), 10.5f, TEXTALIGN_MC);
			s_RouteBranchScrollRegion.AddRect(EmptyRow);
		}
		s_RouteBranchScrollRegion.End();

		// The final action creates one route from the root and its TP sequence.
		MainView.HSplitTop(36.0f, &Row, &MainView);
		if(DoButton_Menu(&s_RouteBuildButton, Localize("Создать и запустить маршрут"), 0, &Row))
		{
			if(!s_aRouteRoot[0] || vBranches.empty())
				GameClient()->Echo("Сначала выбери главный макрос и добавь хотя бы один TP.");
			else if(!Controls.PlayMacro(s_aRouteRoot))
				GameClient()->Echo("Не удалось запустить собранный маршрут.");
		}
		MainView.HSplitTop(20.0f, &Row, &MainView);
		Ui()->DoLabel(&Row, Localize("Следующий макрос запускается после телепорта на текущей карте. Координаты записи не обязательны."), 9.5f, TEXTALIGN_ML);
	}
}

void CMenus::RenderSettingsButtons(CUIRect MainView)
{
	static CButtonContainer s_MacroRewindKeyReader, s_MacroRewindKeyClear, s_MacroRewindNow, s_MacroRewindStepDown, s_MacroRewindStepUp;
	static CButtonContainer s_MacroGotoKeyReader, s_MacroGotoKeyClear;
	static CButtonContainer s_MacroFlyKeyReader, s_MacroFlyKeyClear;
	static CButtonContainer s_GameFunctionsTab, s_MacroButtonsTab;
	static CButtonContainer s_AutoHammerBindReader, s_AutoHammerBindClear;
	static CButtonContainer s_AutoUnfreezeBindReader, s_AutoUnfreezeBindClear;
	static CButtonContainer s_AutoHookBindReader, s_AutoHookBindClear;
	static CLineInputBuffered<16> s_MacroGotoTickInput;
	static bool s_DefaultMacroRewindBindInitialized = false;
	static bool s_DefaultMacroGotoBindInitialized = false;
	static bool s_MacroGotoTickInputInitialized = false;
	static int s_ButtonsSubPage = 0;
	CUIRect Row, Label, KeyReader;

	CUIRect Tabs, GameFunctionsTab, MacroButtonsTab;
	MainView.HSplitTop(32.0f, &Tabs, &MainView);
	Tabs.VSplitMid(&GameFunctionsTab, &MacroButtonsTab);
	if(DoButton_Menu(&s_GameFunctionsTab, Localize("Игровые функции"), s_ButtonsSubPage == 0, &GameFunctionsTab))
		s_ButtonsSubPage = 0;
	if(DoButton_Menu(&s_MacroButtonsTab, Localize("Макросы"), s_ButtonsSubPage == 1, &MacroButtonsTab))
		s_ButtonsSubPage = 1;
	MainView.HSplitTop(10.0f, nullptr, &MainView);

	if(s_ButtonsSubPage == 0)
	{
		auto DrawToggleBind = [&](const char *pLabel, const char *pCommand, CButtonContainer *pReader, CButtonContainer *pClear) {
			MainView.HSplitTop(34.0f, &Row, &MainView);
			Row.VSplitLeft(220.0f, &Label, &KeyReader);
			Ui()->DoLabel(&Label, Localize(pLabel), 13.0f, TEXTALIGN_ML);

			CBindSlot CurrentBind = EMPTY_BIND_SLOT;
			for(int Modifier = KeyModifier::NONE; Modifier < KeyModifier::COMBINATION_COUNT && CurrentBind.m_Key == KEY_UNKNOWN; ++Modifier)
			{
				for(int Key = KEY_FIRST; Key < KEY_LAST; ++Key)
				{
					if(str_comp(GameClient()->m_Binds.Get(Key, Modifier), pCommand) == 0)
					{
						CurrentBind = CBindSlot(Key, Modifier);
						break;
					}
				}
			}
			const CKeyBinder::CKeyReaderResult KeyResult = GameClient()->m_KeyBinder.DoKeyReader(
				pReader, pClear, &KeyReader, CurrentBind, false);
			if(!KeyResult.m_Aborted && KeyResult.m_Bind != CurrentBind)
			{
				for(int Modifier = KeyModifier::NONE; Modifier < KeyModifier::COMBINATION_COUNT; ++Modifier)
				{
					for(int Key = KEY_FIRST; Key < KEY_LAST; ++Key)
					{
						if(str_comp(GameClient()->m_Binds.Get(Key, Modifier), pCommand) == 0)
							GameClient()->m_Binds.Bind(Key, "", false, Modifier);
					}
				}
				if(KeyResult.m_Bind.m_Key != KEY_UNKNOWN)
				{
					GameClient()->m_Binds.Bind(KeyResult.m_Bind.m_Key, pCommand, false,
						KeyResult.m_Bind.m_ModifierMask);
					GameClient()->Echo("Клавиша игровой функции назначена.");
				}
			}
		};

		DrawToggleBind("Переключить автоанфриз", "toggle_auto_unfreeze", &s_AutoUnfreezeBindReader, &s_AutoUnfreezeBindClear);
		DrawToggleBind("Переключить автоудар молотком", "toggle_auto_hammer", &s_AutoHammerBindReader, &s_AutoHammerBindClear);
		DrawToggleBind("Переключить автохук", "toggle_auto_hook", &s_AutoHookBindReader, &s_AutoHookBindClear);
		MainView.HSplitTop(24.0f, &Row, &MainView);
		Ui()->DoLabel(&Row, Localize("Режимы и цели функций настраиваются во вкладке «Игровые функции»."), 10.5f, TEXTALIGN_ML);
		return;
	}

	MainView.HSplitTop(14.0f, nullptr, &MainView);
	MainView.HSplitTop(34.0f, &Row, &MainView);
	Row.VSplitLeft(220.0f, &Label, &KeyReader);
	Ui()->DoLabel(&Label, Localize("Отмотать запись макроса"), 13.0f, TEXTALIGN_ML);

	CBindSlot CurrentBind = EMPTY_BIND_SLOT;
	for(int Modifier = KeyModifier::NONE; Modifier < KeyModifier::COMBINATION_COUNT && CurrentBind.m_Key == KEY_UNKNOWN; ++Modifier)
	{
		for(int Key = KEY_FIRST; Key < KEY_LAST; ++Key)
		{
			if(str_comp(GameClient()->m_Binds.Get(Key, Modifier), "macro_record_rewind") == 0)
			{
				CurrentBind = CBindSlot(Key, Modifier);
				break;
			}
		}
	}

	if(!s_DefaultMacroRewindBindInitialized)
	{
		s_DefaultMacroRewindBindInitialized = true;
		if(CurrentBind.m_Key == KEY_UNKNOWN)
		{
			for(int Key = KEY_F6; Key <= KEY_F24; ++Key)
			{
				if(!GameClient()->m_Binds.Get(Key, KeyModifier::NONE)[0])
				{
					GameClient()->m_Binds.Bind(Key, "macro_record_rewind", false, KeyModifier::NONE);
					CurrentBind = CBindSlot(Key, KeyModifier::NONE);
					break;
				}
			}
		}
	}

	const CKeyBinder::CKeyReaderResult KeyResult = GameClient()->m_KeyBinder.DoKeyReader(
		&s_MacroRewindKeyReader, &s_MacroRewindKeyClear, &KeyReader, CurrentBind, false);
	if(!KeyResult.m_Aborted && KeyResult.m_Bind != CurrentBind)
	{
		// Keep one clear, user-selected key for the recording-only action.
		for(int Modifier = KeyModifier::NONE; Modifier < KeyModifier::COMBINATION_COUNT; ++Modifier)
		{
			for(int Key = KEY_FIRST; Key < KEY_LAST; ++Key)
			{
				if(str_comp(GameClient()->m_Binds.Get(Key, Modifier), "macro_record_rewind") == 0)
					GameClient()->m_Binds.Bind(Key, "", false, Modifier);
			}
		}
		if(KeyResult.m_Bind.m_Key != KEY_UNKNOWN)
		{
			GameClient()->m_Binds.Bind(KeyResult.m_Bind.m_Key, "macro_record_rewind", false, KeyResult.m_Bind.m_ModifierMask);
			GameClient()->Echo("Клавиша отмотки записи назначена.");
		}
		else
		{
			GameClient()->Echo("Клавиша отмотки записи удалена.");
		}
	}

	MainView.HSplitTop(24.0f, &Row, &MainView);
	Ui()->DoLabel(&Row, Localize("Нажми на поле справа и выбери клавишу для отмотки записи."), 11.0f, TEXTALIGN_ML);
	MainView.HSplitTop(12.0f, nullptr, &MainView);
	MainView.HSplitTop(34.0f, &Row, &MainView);
	{
		CUIRect MinusButton, StepSlider, PlusButton;
		Row.VSplitLeft(34.0f, &MinusButton, &StepSlider);
		StepSlider.VSplitRight(34.0f, &StepSlider, &PlusButton);
		if(DoButton_Menu(&s_MacroRewindStepDown, "-", 0, &MinusButton))
			GameClient()->m_Controls.SetMacroSeekStep(GameClient()->m_Controls.MacroSeekStep() - 1);
		Ui()->DoScrollbarOption(&g_Config.m_ClMacroRewindStep, &g_Config.m_ClMacroRewindStep, &StepSlider,
			Localize("Шаг отмотки (тиков)"), 1, 250, &CUi::ms_LogarithmicScrollbarScale,
			CUi::SCROLLBAR_OPTION_NOCLAMPVALUE);
		if(DoButton_Menu(&s_MacroRewindStepUp, "+", 0, &PlusButton))
			GameClient()->m_Controls.SetMacroSeekStep(GameClient()->m_Controls.MacroSeekStep() + 1);
	}
	MainView.HSplitTop(24.0f, &Row, &MainView);
	Ui()->DoLabel(&Row, Localize("Работает только во время записи. Будущее после отмотки удаляется."), 11.0f, TEXTALIGN_ML);
	MainView.HSplitTop(12.0f, nullptr, &MainView);
	MainView.HSplitTop(34.0f, &Row, &MainView);
	const bool CanRewind = GameClient()->m_Controls.MacroRecording();
	if(DoButton_Menu(&s_MacroRewindNow, Localize("Отмотать сейчас"), 0, &Row) && CanRewind)
		GameClient()->m_Controls.RewindMacroRecording();

	MainView.HSplitTop(16.0f, nullptr, &MainView);
	MainView.HSplitTop(34.0f, &Row, &MainView);
	Row.VSplitLeft(220.0f, &Label, &KeyReader);
	Ui()->DoLabel(&Label, Localize("Перейти к тику макроса"), 13.0f, TEXTALIGN_ML);

	CBindSlot CurrentGotoBind = EMPTY_BIND_SLOT;
	for(int Modifier = KeyModifier::NONE; Modifier < KeyModifier::COMBINATION_COUNT && CurrentGotoBind.m_Key == KEY_UNKNOWN; ++Modifier)
	{
		for(int Key = KEY_FIRST; Key < KEY_LAST; ++Key)
		{
			if(str_comp(GameClient()->m_Binds.Get(Key, Modifier), "macro_goto_configured") == 0)
			{
				CurrentGotoBind = CBindSlot(Key, Modifier);
				break;
			}
		}
	}
	if(!s_DefaultMacroGotoBindInitialized)
	{
		s_DefaultMacroGotoBindInitialized = true;
		if(CurrentGotoBind.m_Key == KEY_UNKNOWN)
		{
			for(int Key = KEY_F6; Key <= KEY_F24; ++Key)
			{
				if(!GameClient()->m_Binds.Get(Key, KeyModifier::NONE)[0])
				{
					GameClient()->m_Binds.Bind(Key, "macro_goto_configured", false, KeyModifier::NONE);
					CurrentGotoBind = CBindSlot(Key, KeyModifier::NONE);
					break;
				}
			}
		}
	}
	const CKeyBinder::CKeyReaderResult GotoKeyResult = GameClient()->m_KeyBinder.DoKeyReader(
		&s_MacroGotoKeyReader, &s_MacroGotoKeyClear, &KeyReader, CurrentGotoBind, false);
	if(!GotoKeyResult.m_Aborted && GotoKeyResult.m_Bind != CurrentGotoBind)
	{
		for(int Modifier = KeyModifier::NONE; Modifier < KeyModifier::COMBINATION_COUNT; ++Modifier)
		{
			for(int Key = KEY_FIRST; Key < KEY_LAST; ++Key)
			{
				if(str_comp(GameClient()->m_Binds.Get(Key, Modifier), "macro_goto_configured") == 0)
					GameClient()->m_Binds.Bind(Key, "", false, Modifier);
			}
		}
		if(GotoKeyResult.m_Bind.m_Key != KEY_UNKNOWN)
		{
			GameClient()->m_Binds.Bind(GotoKeyResult.m_Bind.m_Key, "macro_goto_configured", false,
				GotoKeyResult.m_Bind.m_ModifierMask);
			GameClient()->Echo("Клавиша перехода к тику назначена.");
		}
		else
			GameClient()->Echo("Клавиша перехода к тику удалена.");
	}

	MainView.HSplitTop(34.0f, &Row, &MainView);
	Row.VSplitLeft(220.0f, &Label, &KeyReader);
	Ui()->DoLabel(&Label, Localize("Номер тика (1–18000)"), 13.0f, TEXTALIGN_ML);
	if(!s_MacroGotoTickInputInitialized)
	{
		char aTickInput[16];
		str_format(aTickInput, sizeof(aTickInput), "%d", g_Config.m_ClMacroGotoTick);
		s_MacroGotoTickInput.Set(aTickInput);
		s_MacroGotoTickInputInitialized = true;
	}
	Ui()->DoEditBox(&s_MacroGotoTickInput, &KeyReader, 12.0f);
	int RequestedTick = 0;
	if(str_toint(s_MacroGotoTickInput.GetString(), &RequestedTick) &&
		RequestedTick >= 1 && RequestedTick <= 18000)
		g_Config.m_ClMacroGotoTick = RequestedTick;

	MainView.HSplitTop(36.0f, &Row, &MainView);
	Ui()->DoLabel(&Row, Localize("Клавиша переносит тренировочного тии в сохранённое состояние выбранного тика; серверный персонаж не телепортируется."), 11.0f, TEXTALIGN_ML);

	MainView.HSplitTop(16.0f, nullptr, &MainView);
	MainView.HSplitTop(34.0f, &Row, &MainView);
	Row.VSplitLeft(220.0f, &Label, &KeyReader);
	Ui()->DoLabel(&Label, Localize("Флай дамми (FP и обычный мир, удерживать)"), 13.0f, TEXTALIGN_ML);
	CBindSlot CurrentFlyBind = EMPTY_BIND_SLOT;
	for(int Modifier = KeyModifier::NONE; Modifier < KeyModifier::COMBINATION_COUNT && CurrentFlyBind.m_Key == KEY_UNKNOWN; ++Modifier)
	{
		for(int Key = KEY_FIRST; Key < KEY_LAST; ++Key)
		{
			if(str_comp(GameClient()->m_Binds.Get(Key, Modifier), "+macro_practice_fly") == 0)
			{
				CurrentFlyBind = CBindSlot(Key, Modifier);
				break;
			}
		}
	}
	const CKeyBinder::CKeyReaderResult FlyKeyResult = GameClient()->m_KeyBinder.DoKeyReader(
		&s_MacroFlyKeyReader, &s_MacroFlyKeyClear, &KeyReader, CurrentFlyBind, false);
	if(!FlyKeyResult.m_Aborted && FlyKeyResult.m_Bind != CurrentFlyBind)
	{
		for(int Modifier = KeyModifier::NONE; Modifier < KeyModifier::COMBINATION_COUNT; ++Modifier)
		{
			for(int Key = KEY_FIRST; Key < KEY_LAST; ++Key)
			{
				if(str_comp(GameClient()->m_Binds.Get(Key, Modifier), "+macro_practice_fly") == 0)
					GameClient()->m_Binds.Bind(Key, "", false, Modifier);
			}
		}
		if(FlyKeyResult.m_Bind.m_Key != KEY_UNKNOWN)
		{
			GameClient()->m_Binds.Bind(FlyKeyResult.m_Bind.m_Key, "+macro_practice_fly", false,
				FlyKeyResult.m_Bind.m_ModifierMask);
			GameClient()->Echo("Клавиша FP-флая назначена.");
		}
		else
			GameClient()->Echo("Клавиша FP-флая удалена.");
	}
	MainView.HSplitTop(28.0f, &Row, &MainView);
	Ui()->DoLabel(&Row, Localize("Удерживай клавишу: дамми целится в активного тии и бьёт молотком. Работает в FP и обычном мире; нужен подключённый дамми."), 11.0f, TEXTALIGN_ML);
}
