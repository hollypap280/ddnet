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
		Localize("Game Functions"),
		Localize("Macros"),
		Localize("Binds")};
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
	// Keep the same soft outlined panel language as the Controls settings tab.
	MainView.Draw(ColorRGBA(0.22f, 0.74f, 0.48f, 0.22f), IGraphics::CORNER_ALL, 10.0f);
	MainView.Margin(8.0f, &MainView);
	static CButtonContainer s_LaserUnfreezeSelfButton, s_LaserUnfreezePreviewToggle;
	static CButtonContainer s_WeaponHitPredictionToggle, s_WeaponTrajectoryToggle;
	static CButtonContainer s_WeaponRicochetToggle, s_LandingPredictionToggle;
	static CButtonContainer s_FenbotStartButton, s_FenbotStopButton;
	static CButtonContainer s_FenbotControlTab, s_FenbotSettingsTab;
	static int s_FenbotSubPage = 0;
	static CButtonContainer s_FenbotGoalFinishButton, s_FenbotGoalPointButton, s_FenbotGoalTileButton;
	static CButtonContainer s_FenbotPickTargetButton, s_FenbotClearTargetButton;
	static CButtonContainer s_FenbotSearchFastButton, s_FenbotSearchNormalButton, s_FenbotSearchDeepButton;
	static CButtonContainer s_FenbotWeaponsToggleButton, s_FenbotCameraToggleButton;
	static CButtonContainer s_FenbotMainButton, s_FenbotChallengeButton;
	static CButtonContainer s_FenbotSaveButton, s_FenbotPlayButton;
	static CButtonContainer s_FenbotSaveProgressButton;
	static CButtonContainer s_AutoHammerButton, s_AutoHammerDummyToggle, s_AutoHammerLegitButton;
	static CButtonContainer s_AutoTripleflyButton, s_AutoTripleflyCopyMovesButton;
	static CButtonContainer s_AutoHookButton, s_AutoHookDummyTargetButton, s_AutoHookLegitButton, s_AutoHookShowRadiusButton, s_AutoHookTargetGlowButton;

	static CButtonContainer s_VortDrawFadeAfterReleaseButton;
	static CButtonContainer s_VortDrawButton;
	static CButtonContainer s_VortDrawKeyReader, s_VortDrawKeyClear;
	static CButtonContainer s_VortDrawClearButton, s_VortDrawColorReset;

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
		Content.HSplitTop(3.0f, nullptr, &Content);
		Content.HSplitTop(Height, &Out, &Content);
		if(!s_GameFunctionsScrollRegion.AddRect(Out))
			return false;
		// A compact border behind every option gives buttons and checkboxes
		// the same outlined rhythm as the bind rows on the Controls tab.
		Out.Draw(ColorRGBA(0.22f, 0.78f, 0.50f, 0.20f), IGraphics::CORNER_ALL, 6.0f);
		Out.Margin(3.0f, &Out);
		return true;
	};

	if(NextRow(22.0f, Row))
		Ui()->DoLabel(&Row, Localize("Auto Unfreeze"), 14.0f, TEXTALIGN_ML);
	if(NextRow(30.0f, Row))
	{
		const char *pLaserUnfreezeLabel = Localize(g_Config.m_ClLaserUnfreezeFp ? "Auto Unfreeze: ON" : "Auto Unfreeze: OFF");
		if(DoButton_Menu(&s_LaserUnfreezeSelfButton, pLaserUnfreezeLabel, g_Config.m_ClLaserUnfreezeFp, &Row))
			g_Config.m_ClLaserUnfreezeFp = !g_Config.m_ClLaserUnfreezeFp;
	}
	if(NextRow(28.0f, Row))
	{
		if(DoButton_CheckBox(&s_LaserUnfreezePreviewToggle, Localize("Show Auto Unfreeze Route"),
			g_Config.m_ClLaserUnfreezePreview, &Row))
			g_Config.m_ClLaserUnfreezePreview = !g_Config.m_ClLaserUnfreezePreview;
	}
	if(NextRow(22.0f, Row))
		Ui()->DoLabel(&Row, Localize("Automatically searches for a safe laser self-unfreeze shot and useful ricochets, including while falling toward freeze."), 10.5f, TEXTALIGN_ML);
	if(NextRow(22.0f, Row))
		Ui()->DoLabel(&Row, Localize("The helper verifies the simulated laser path before firing and releases movement inputs after success."), 10.5f, TEXTALIGN_ML);

	if(NextRow(22.0f, Row))
		Ui()->DoLabel(&Row, Localize("Траектория и приземление"), 14.0f, TEXTALIGN_ML);
	if(NextRow(30.0f, Row))
	{
		if(DoButton_CheckBox(&s_WeaponHitPredictionToggle, Localize("Показывать фактические попадания"), g_Config.m_ClMacroTrajectory, &Row))
			g_Config.m_ClMacroTrajectory = !g_Config.m_ClMacroTrajectory;
	}
	if(NextRow(30.0f, Row))
	{
		if(DoButton_CheckBox(&s_WeaponTrajectoryToggle, Localize("Плавная зелёная траектория оружия"), g_Config.m_ClMacroTrajectoryLine, &Row))
			g_Config.m_ClMacroTrajectoryLine = !g_Config.m_ClMacroTrajectoryLine;
	}
	if(NextRow(30.0f, Row))
	{
		if(DoButton_CheckBox(&s_WeaponRicochetToggle, Localize("Показывать рикошеты и трекшоты"), g_Config.m_ClMacroTrajectoryTrickshots, &Row))
			g_Config.m_ClMacroTrajectoryTrickshots = !g_Config.m_ClMacroTrajectoryTrickshots;
	}
	if(NextRow(30.0f, Row))
	{
		if(DoButton_CheckBox(&s_LandingPredictionToggle, Localize("Двойной прогноз приземления"), g_Config.m_ClLandingPrediction, &Row))
			g_Config.m_ClLandingPrediction = !g_Config.m_ClLandingPrediction;
	}
	if(NextRow(22.0f, Row))
		Ui()->DoLabel(&Row, Localize("Яркая метка — приземление с текущим направлением; тёмно-зелёная — если отпустить ходьбу."), 10.0f, TEXTALIGN_ML);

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
		Ui()->DoLabel(&Row, Localize("Автотрипла — помощь дамми во время флая"), 14.0f, TEXTALIGN_ML);
	if(NextRow(30.0f, Row))
	{
		CControls &AutoTriplefly = GameClient()->m_Controls;
		const bool Active = AutoTriplefly.TripleflyAssistToggleActive();
		if(DoButton_Menu(&s_AutoTripleflyButton,
			Localize(Active ? "Автотрипла: ВКЛ" : "Автотрипла: ВЫКЛ"), Active, &Row))
			AutoTriplefly.SetTripleflyAssist(!Active);
	}
	if(NextRow(30.0f, Row))
	{
		if(DoButton_CheckBox(&s_AutoTripleflyCopyMovesButton,
			Localize("Автоматически включать повтор движений"), g_Config.m_ClAutoTripleflyCopyMoves, &Row))
			g_Config.m_ClAutoTripleflyCopyMoves = !g_Config.m_ClAutoTripleflyCopyMoves;
	}
	if(NextRow(28.0f, Row))
		Ui()->DoLabel(&Row, Localize("Без этой настройки автотрипла работает без повтора: дамми выбирает цель и использует хук."), 9.5f, TEXTALIGN_ML);
	if(NextRow(22.0f, Row))
		Ui()->DoLabel(&Row, Localize("Бинд удержания: bind KEY +auto_triplefly. Переключатель: bind KEY toggle_auto_triplefly."), 9.5f, TEXTALIGN_ML);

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
	CUIRect ColorPickerArea;
	if(NextRow(62.0f, ColorPickerArea))
		DoLine_ColorPicker(&s_VortDrawColorReset, 25.0f, 13.0f, 2.0f, &ColorPickerArea,
			Localize("Цвет рисования"), &g_Config.m_ClVortDrawColor,
			ColorRGBA(0.25f, 0.63f, 1.0f, 1.0f), false, nullptr, true);
	if(NextRow(34.0f, Row))
		Ui()->DoScrollbarOption(&g_Config.m_ClVortDrawDuration, &g_Config.m_ClVortDrawDuration, &Row,
			Localize("Время жизни рисунка (сек.; максимум 300)"), 1, 300,
			&CUi::ms_LinearScrollbarScale, 0);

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
		Ui()->DoLabel(&Row, Localize("Оружие должно быть в активном слоте; функция не нажимает выстрел."), 10.0f, TEXTALIGN_ML);

	CControls &Fenbot = GameClient()->m_Controls;
	const bool FenbotSearching = Fenbot.FenbotSearching();
	const bool FenbotPlaying = Fenbot.FenbotPlaying();
	const bool FenbotPlaybackPending = Fenbot.FenbotPlaybackPending();
	const bool FenbotBusy = Fenbot.FenbotActive();
	const bool OtherMacroBusy = Fenbot.MacroRecording() || Fenbot.MacroPlaying() ||
				    Fenbot.MacroPlaybackLive() || Fenbot.MacroPracticeActive();
	const bool CanConfigureFenbot = !FenbotBusy && !OtherMacroBusy;
	const bool FenbotSolved = Fenbot.FenbotSolved();
	const bool FenbotHasTarget = Fenbot.FenbotHasTarget();
	const bool FenbotHasRoutes = Fenbot.FenbotHasRoutes();
	const bool CanStartFenbot = CanConfigureFenbot && !Fenbot.FenbotTargetPicking() &&
				    (g_Config.m_ClFenbotGoalMode == 0 || FenbotHasTarget);
	const bool CanUseRoute = FenbotHasRoutes && !FenbotBusy && !OtherMacroBusy;
	const int FenbotRouteTicks = Fenbot.FenbotRouteTicks();

	if(NextRow(24.0f, Row))
		Ui()->DoLabel(&Row, Localize("Fenbot — построение маршрута"), 14.0f, TEXTALIGN_ML);

	if(NextRow(30.0f, Row))
	{
		CUIRect ControlTab, SettingsTab;
		Row.VSplitMid(&ControlTab, &SettingsTab);
		if(DoButton_Menu(&s_FenbotControlTab, Localize("Прохождение"), s_FenbotSubPage == 0, &ControlTab))
			s_FenbotSubPage = 0;
		if(DoButton_Menu(&s_FenbotSettingsTab, Localize("Settings"), s_FenbotSubPage == 1, &SettingsTab))
			s_FenbotSubPage = 1;
	}

	if(s_FenbotSubPage == 0)
	{
		char aGoalText[144];
		if(Fenbot.FenbotTargetPicking())
			str_copy(aGoalText, "Цель: ожидаю выбор точки на карте.");
		else if(g_Config.m_ClFenbotGoalMode == 0)
			str_copy(aGoalText, "Цель: ближайшая клетка финиша на карте.");
		else if(FenbotHasTarget)
		{
			const vec2 Target = Fenbot.FenbotTarget();
			str_format(aGoalText, sizeof(aGoalText), "Цель: X %.0f, Y %.0f.", Target.x, Target.y);
		}
		else
			str_copy(aGoalText, "Цель не задана. Открой «Настройки» и выбери точку.");
		if(NextRow(22.0f, Row))
			Ui()->DoLabel(&Row, Localize(aGoalText), 10.5f, TEXTALIGN_ML);

		char aStatus[220];
		if(Fenbot.FenbotGoalCompleted())
			str_copy(aStatus, "Цель достигнута в игре. Полный голубой след сохранён.");
		else if(Fenbot.FenbotSearchStartPending())
			str_copy(aStatus, "Нажми и отпусти ESC — начну поиск и буду рисовать голубой маршрут.");
		else if(FenbotSearching)
			str_format(aStatus, sizeof(aStatus), "Строю: %d чекпойнтов, %d откатов; %d состояний, черновик %d тиков, %.1f с.",
				Fenbot.FenbotCheckpoints(), Fenbot.FenbotBacktracks(), Fenbot.FenbotExpandedNodes(), FenbotRouteTicks,
				Fenbot.FenbotSearchElapsedMilliseconds() / 1000.0f);
		else if(FenbotPlaybackPending)
			str_copy(aStatus, "Маршрут готов к ручному запуску. Автоматического старта нет.");
		else if(FenbotPlaying)
			str_format(aStatus, sizeof(aStatus), "Автопрохождение: %d / %d тиков сегмента. Цель проверяется в игре.",
				Fenbot.MacroPosition(), Fenbot.MacroFrameCount());
		else if(Fenbot.FenbotWaitingRecovery())
			str_copy(aStatus, "Перестраиваю безопасный участок. Автопрохождение не завершено.");
		else if(FenbotSolved)
			str_format(aStatus, sizeof(aStatus), "Маршрут готов: %d тиков (%.2f с), контрольных точек: %d, откатов: %d.",
				FenbotRouteTicks, FenbotRouteTicks / 50.0f, Fenbot.FenbotCheckpoints(), Fenbot.FenbotBacktracks());
		else if(FenbotHasRoutes)
			str_format(aStatus, sizeof(aStatus), "Найден безопасный участок: %d тиков. Его можно сохранить или запустить.",
				FenbotRouteTicks);
		else if(OtherMacroBusy)
			str_copy(aStatus, "Останови обычный макрос, чтобы использовать FenBot.");
		else
			str_copy(aStatus, "Маршрут ещё не строился.");
		if(NextRow(32.0f, Row))
			Ui()->DoLabel(&Row, Localize(aStatus), 10.5f, TEXTALIGN_ML);

		if(FenbotSearching)
		{
			if(NextRow(32.0f, Row) && DoButton_Menu(&s_FenbotStopButton, Localize("Отменить поиск"), 0, &Row))
				Fenbot.StopFenbot();

			if(NextRow(32.0f, Row) &&
				DoButton_Menu(&s_FenbotSaveProgressButton, Localize("Сохранить как есть"), 0, &Row))
				GameClient()->Echo(Fenbot.SaveFenbotProgress() ?
							   "Fenbot: безопасный участок сохранён как макрос Partial." :
							   "Fenbot: нечего сохранить.");
		}
		else if(FenbotPlaying || Fenbot.FenbotWaitingRecovery())
		{
			if(NextRow(34.0f, Row))
			{
				CUIRect CancelButton, SaveButton;
				Row.VSplitMid(&CancelButton, &SaveButton);
				if(DoButton_Menu(&s_FenbotStopButton, Localize("Отменить автопрохождение"), 0, &CancelButton))
					Fenbot.StopFenbot();
				if(DoButton_Menu(&s_FenbotSaveProgressButton, Localize("Сохранить как макрос"), 0, &SaveButton))
					GameClient()->Echo(Fenbot.SaveFenbotProgress() ?
								   "Fenbot: текущий участок сохранён как Partial." :
								   "Fenbot: нечего сохранить.");
			}
		}
		else if(CanStartFenbot)
		{
			if(NextRow(36.0f, Row) && DoButton_Menu(&s_FenbotStartButton, Localize("Построить маршрут"), 0, &Row))
			{
				if(Fenbot.StartFenbot())
				{
					if(Fenbot.FenbotSearchStartPending())
						GameClient()->Echo("Fenbot: нажми и отпусти ESC — начну постепенный поиск без движения тии.");
					else
						GameClient()->Echo("Fenbot: постепенно строю маршрут и показываю его голубой линией. Тии не двигаю.");
				}
				else
					GameClient()->Echo("Fenbot: поиск не запущен. Проверь персонажа, карту и цель.");
			}
		}
		else if(NextRow(26.0f, Row))
		{
			const char *pHint = Fenbot.FenbotTargetPicking() ?
						    "Заверши выбор точки на карте или отмени его в настройках." :
						    (g_Config.m_ClFenbotGoalMode != 0 && !FenbotHasTarget ?
								    "Сначала выбери цель во вкладке «Настройки»." :
								    "Сейчас запуск недоступен: проверь состояние макроса и подключения.");
			Ui()->DoLabel(&Row, Localize(pHint), 10.5f, TEXTALIGN_ML);
		}

		if(CanUseRoute)
		{
			if(Fenbot.FenbotRouteCount() > 1 && NextRow(30.0f, Row))
			{
				CUIRect MainButton, ChallengeButton;
				Row.VSplitMid(&MainButton, &ChallengeButton);
				if(DoButton_Menu(&s_FenbotMainButton, Localize("Основной маршрут"), Fenbot.FenbotSelectedRoute() == 0, &MainButton))
					Fenbot.SelectFenbotRoute(0);
				if(DoButton_Menu(&s_FenbotChallengeButton, Localize("Сложный участок"), Fenbot.FenbotSelectedRoute() == 1, &ChallengeButton))
					Fenbot.SelectFenbotRoute(1);
			}

			if(NextRow(34.0f, Row))
			{
				CUIRect SaveButton, PlayButton;
				Row.VSplitMid(&SaveButton, &PlayButton);
				if(DoButton_Menu(&s_FenbotSaveButton, Localize("Сохранить как макрос"), 0, &SaveButton))
				{
					const char *pMacroName = Fenbot.FenbotSelectedRoute() == 0 ? "Main" : "Alternative";
					char aSavedMacroName[96];
					if(Fenbot.SaveFenbotMacro(pMacroName, aSavedMacroName, sizeof(aSavedMacroName)))
					{
						char aMessage[160];
						str_format(aMessage, sizeof(aMessage), "Fenbot: сохранено как fenbot/%s.", aSavedMacroName);
						GameClient()->Echo(aMessage);
					}
					else
						GameClient()->Echo("Fenbot: не удалось сохранить готовый маршрут.");
				}
				if(DoButton_Menu(&s_FenbotPlayButton, Localize("Запустить вручную"), 0, &PlayButton))
					GameClient()->Echo(Fenbot.PlayFenbotRoute() ? "Fenbot: прохожу сегмент по тикам." : "Fenbot: не удалось запустить сегмент.");
			}
		}
	}
	else
	{
		if(!CanConfigureFenbot)
		{
			if(NextRow(36.0f, Row))
				Ui()->DoLabel(&Row, Localize("Настройки временно недоступны во время поиска или автопрохождения."), 10.5f, TEXTALIGN_ML);
		}
		else
		{
			if(NextRow(22.0f, Row))
				Ui()->DoLabel(&Row, Localize("Куда идти"), 13.0f, TEXTALIGN_ML);
			if(NextRow(32.0f, Row))
			{
				CUIRect FinishButton, Rest1, PointButton, Rest2, TileButton;
				const float ButtonWidth = (Row.w - 8.0f) / 3.0f;
				Row.VSplitLeft(ButtonWidth, &FinishButton, &Rest1);
				Rest1.VSplitLeft(4.0f, nullptr, &Rest2);
				Rest2.VSplitLeft(ButtonWidth, &PointButton, &Rest1);
				Rest1.VSplitLeft(4.0f, nullptr, &TileButton);
				if(DoButton_Menu(&s_FenbotGoalFinishButton, Localize("До финиша"), g_Config.m_ClFenbotGoalMode == 0, &FinishButton))
					Fenbot.SetFenbotGoalMode(0);
				if(DoButton_Menu(&s_FenbotGoalPointButton, Localize("До точки"), g_Config.m_ClFenbotGoalMode == 1, &PointButton))
				{
					if(Fenbot.SetFenbotGoalMode(1) && !Fenbot.FenbotHasTarget())
						Fenbot.BeginFenbotTargetPick();
				}
				if(DoButton_Menu(&s_FenbotGoalTileButton, Localize("До клетки"), g_Config.m_ClFenbotGoalMode == 2, &TileButton))
				{
					if(Fenbot.SetFenbotGoalMode(2) && !Fenbot.FenbotHasTarget())
						Fenbot.BeginFenbotTargetPick();
				}
			}

			if(g_Config.m_ClFenbotGoalMode != 0)
			{
				char aTargetText[128];
				if(Fenbot.FenbotTargetPicking())
					str_copy(aTargetText, "Выбор цели: закрой меню и нажми ЛКМ на карте.");
				else if(FenbotHasTarget)
				{
					const vec2 Target = Fenbot.FenbotTarget();
					str_format(aTargetText, sizeof(aTargetText), "Выбрано: X %.0f, Y %.0f.", Target.x, Target.y);
				}
				else
					str_copy(aTargetText, "Точка не выбрана.");
				if(NextRow(22.0f, Row))
					Ui()->DoLabel(&Row, Localize(aTargetText), 10.5f, TEXTALIGN_ML);

				if(Fenbot.FenbotTargetPicking())
				{
					if(NextRow(32.0f, Row) && DoButton_Menu(&s_FenbotPickTargetButton, Localize("Отменить выбор"), 0, &Row))
						Fenbot.CancelFenbotTargetPick();
				}
				else if(FenbotHasTarget)
				{
					if(NextRow(32.0f, Row))
					{
						CUIRect PickButton, ClearButton;
						Row.VSplitMid(&PickButton, &ClearButton);
						if(DoButton_Menu(&s_FenbotPickTargetButton, Localize("Изменить точку"), 0, &PickButton))
							Fenbot.BeginFenbotTargetPick();
						if(DoButton_Menu(&s_FenbotClearTargetButton, Localize("Очистить точку"), 0, &ClearButton))
							Fenbot.ClearFenbotTarget();
					}
				}
				else if(NextRow(32.0f, Row) && DoButton_Menu(&s_FenbotPickTargetButton, Localize("Выбрать точку на карте"), 0, &Row))
					Fenbot.BeginFenbotTargetPick();
			}

			if(NextRow(22.0f, Row))
				Ui()->DoLabel(&Row, Localize("Глубина поиска"), 13.0f, TEXTALIGN_ML);
			if(NextRow(32.0f, Row))
			{
				CUIRect FastButton, Rest1, NormalButton, Rest2, DeepButton;
				const float ButtonWidth = (Row.w - 8.0f) / 3.0f;
				Row.VSplitLeft(ButtonWidth, &FastButton, &Rest1);
				Rest1.VSplitLeft(4.0f, nullptr, &Rest2);
				Rest2.VSplitLeft(ButtonWidth, &NormalButton, &Rest1);
				Rest1.VSplitLeft(4.0f, nullptr, &DeepButton);
				if(DoButton_Menu(&s_FenbotSearchFastButton, Localize("Быстрый"), g_Config.m_ClFenbotSearchMode == 0, &FastButton))
					g_Config.m_ClFenbotSearchMode = 0;
				if(DoButton_Menu(&s_FenbotSearchNormalButton, Localize("Обычный"), g_Config.m_ClFenbotSearchMode == 1, &NormalButton))
					g_Config.m_ClFenbotSearchMode = 1;
				if(DoButton_Menu(&s_FenbotSearchDeepButton, Localize("Глубокий"), g_Config.m_ClFenbotSearchMode == 2, &DeepButton))
					g_Config.m_ClFenbotSearchMode = 2;
			}

			const char *pTickHelp = "Глубина влияет только на поиск. Скорость воспроизведения остаётся игровой — по тикам.";
			char aWeaponText[72];
			str_format(aWeaponText, sizeof(aWeaponText), "Оружие FenBot: %s",
				g_Config.m_ClFenbotAllowWeapons ? "разрешено" : "запрещено");
			if(NextRow(30.0f, Row) && DoButton_Menu(&s_FenbotWeaponsToggleButton, Localize(aWeaponText),
				g_Config.m_ClFenbotAllowWeapons != 0, &Row))
				g_Config.m_ClFenbotAllowWeapons = !g_Config.m_ClFenbotAllowWeapons;
			if(NextRow(20.0f, Row))
				Ui()->DoLabel(&Row, Localize("При включении поиск учитывает пистолет, дробовик, гранату и лазер. По умолчанию включено."), 9.5f, TEXTALIGN_ML);

			char aCameraFollowText[96];
			str_format(aCameraFollowText, sizeof(aCameraFollowText), "Камера за концом FenBot: %s",
				g_Config.m_ClFenbotCameraFollow ? "включена" : "выключена");
			if(NextRow(30.0f, Row) && DoButton_Menu(&s_FenbotCameraToggleButton,
				Localize(aCameraFollowText), g_Config.m_ClFenbotCameraFollow != 0, &Row))
				g_Config.m_ClFenbotCameraFollow = !g_Config.m_ClFenbotCameraFollow;
			if(NextRow(20.0f, Row))
				Ui()->DoLabel(&Row, Localize("Камера плавно следует за концом маршрута. Эту функцию можно отключить."), 9.5f, TEXTALIGN_ML);

			const char *pSearchHelp = g_Config.m_ClFenbotSearchMode == 0 ?
							  "Быстрый: быстрее находит приемлемое автопрохождение; скорость воспроизведения не меняется." :
							  (g_Config.m_ClFenbotSearchMode == 1 ?
									  "Обычный: исследует альтернативы и тратит больше усилий на исправление проблемных участков." :
									  "Глубокий: значительно дольше ищет и оптимизирует маршрут, чтобы он лучше проходился.");
			if(NextRow(24.0f, Row))
				Ui()->DoLabel(&Row, Localize(pSearchHelp), 10.5f, TEXTALIGN_ML);
			const char *pTickHelpLine = NextRow(22.0f, Row) ? pTickHelp : "";
			Ui()->DoLabel(&Row, Localize(pTickHelpLine), 10.0f, TEXTALIGN_ML);

		}
	}
	s_GameFunctionsScrollRegion.End();
}

void CMenus::RenderSettingsMacros(CUIRect MainView)
{
	// Match the rounded outline used by the Controls tab's settings blocks.
	MainView.Draw(ColorRGBA(0.22f, 0.74f, 0.48f, 0.22f), IGraphics::CORNER_ALL, 10.0f);
	MainView.Margin(8.0f, &MainView);
	static int s_MacroSubPage = 0;
	static CButtonContainer s_MacroTab, s_MacroSettingsTab, s_RouteTab;
	static CButtonContainer s_RouteBuildButton, s_RouteMainMacroButton;
	static CButtonContainer s_ImportBindsButton;
	static CButtonContainer s_RecordButton, s_PlayButton, s_ContinueButton, s_RenameButton, s_DeleteButton;
	static CButtonContainer s_MacroExportFileButton;
	static CButtonContainer s_MacroDownloadButton, s_InsertMacroButton, s_RefreshDownloadsButton;
	static CButtonContainer s_DownloadExampleMacroButton;
	static CButtonContainer s_aDownloadedMacroButtons[128];
	static CButtonContainer s_MacroRouteLineToggle;
	static CButtonContainer s_CreateFolderButton, s_FolderDropdownButton;
	static bool s_FoldersExpanded = true;
	static float s_FolderPanelProgress = 0.0f;
	static int64_t s_FolderPanelLastUpdate = 0;
	static CButtonContainer s_PinButton, s_MoveButton;
	static CButtonContainer s_DownloadOwnMacroButton;
	static CButtonContainer s_LoopToggle, s_BackgroundPlaybackToggle;
	static CButtonContainer s_PracticeFreezeOthersToggle, s_PracticeSwitchModeButton;
	static CButtonContainer s_aMacroButtons[1024];
	static CButtonContainer s_aFolderButtons[1024];
	static CButtonContainer s_aFolderPinButtons[1024];
	static CButtonContainer s_aFolderDeleteButtons[1024];
	static CButtonContainer s_aRouteMacroButtons[1024];
	static CButtonContainer s_aRouteAddTpButtons[1024];
	static CButtonContainer s_aRouteClearButtons[64];
	static CButtonContainer s_RouteAddBranchButton;
	static bool s_RouteSelectingRoot = false;
	static char s_aRouteTarget[96] = "";
	static char s_aSelectedMacro[96] = "";
	static char s_aRenameInputFor[96] = "";
	static char s_aMacroFolder[96] = "";
	static char s_aConfirmDeleteFolder[96] = "";
	static char s_aDraggingMacro[96] = "";
	static char s_aRouteRoot[96] = "";
	static std::vector<std::string> s_vSelectedMacros;
	static CLineInputBuffered<64> s_RenameInput;
	static CLineInputBuffered<64> s_NewMacroName;
	static CLineInputBuffered<96> s_NewFolderName;
	static CLineInputBuffered<80> s_MacroSearch;
	static CLineInputBuffered<256> s_MacroFilePath;
	static CLineInputBuffered<96> s_MacroDownloadName;
	static bool s_DownloadListExpanded = false;
	static CScrollRegion s_MacroPageScrollRegion;
	static CScrollRegionParams s_MacroPageScrollParams;
	static CScrollRegion s_MacroSettingsScrollRegion;
	static CScrollRegionParams s_MacroSettingsScrollParams;
	static CLineInputBuffered<80> s_RouteSearch;
	static CScrollRegion s_RouteMacroScrollRegion;
	static CScrollRegion s_RouteBranchScrollRegion;
	static CScrollRegionParams s_ScrollParams;
	static CButtonContainer s_aFolderConfirmButtons[1024];

	if(s_MacroSubPage > 2)
		s_MacroSubPage = 0;
	CUIRect TabRow, TabA, TabB, TabC, Rest;
	MainView.HSplitTop(28.0f, &TabRow, &MainView);
	const float TabWidth = (TabRow.w - 8.0f) / 3.0f;
	TabRow.VSplitLeft(TabWidth, &TabA, &Rest);
	Rest.VSplitLeft(4.0f, nullptr, &Rest);
	Rest.VSplitLeft(TabWidth, &TabB, &Rest);
	Rest.VSplitLeft(4.0f, nullptr, &TabC);
	if(DoButton_Menu(&s_MacroTab, Localize("Macros"), s_MacroSubPage == 0, &TabA))
		s_MacroSubPage = 0;
	if(DoButton_Menu(&s_MacroSettingsTab, Localize("Settings"), s_MacroSubPage == 1, &TabB))
		s_MacroSubPage = 1;
	if(DoButton_Menu(&s_RouteTab, Localize("TP Routes"), s_MacroSubPage == 2, &TabC))
		s_MacroSubPage = 2;

	CControls &Controls = GameClient()->m_Controls;
	CUIRect Row;
	bool DropRequested = false;
	bool OpenDownloadsRequested = false;
	char aDropFolder[96] = "";
	if(s_MacroSubPage == 0)
	{
		s_MacroPageScrollParams = CScrollRegionParams();
		s_MacroPageScrollParams.m_ScrollUnit = 34.0f;
		s_MacroPageScrollParams.m_ScrollbarThickness = 18.0f;
		s_MacroPageScrollParams.m_SliderMinSize = 42.0f;
		s_MacroPageScrollParams.m_ForceShowScrollbar = true;
		s_MacroPageScrollRegion.Begin(&MainView, &s_MacroPageScrollParams);
		CUIRect MacroPageContent = MainView;

		// The full Macro page scrolls as one surface, including the action
		// buttons and Downloads section at the very bottom.
		auto NextMacroRow = [&](float Height, CUIRect &Out) {
			MacroPageContent.HSplitTop(4.0f, nullptr, &MacroPageContent);
			MacroPageContent.HSplitTop(Height, &Out, &MacroPageContent);
			s_MacroPageScrollRegion.AddRect(Out);
			Out.Draw(ColorRGBA(0.18f, 0.62f, 0.40f, 0.42f), IGraphics::CORNER_ALL, 7.0f);
			Out.Margin(1.0f, &Out);
			Out.Draw(ColorRGBA(0.012f, 0.055f, 0.038f, 0.34f), IGraphics::CORNER_ALL, 6.0f);
			Out.Margin(2.0f, &Out);
		};

		std::vector<CControls::SMacroInfo> vMacros;
		std::vector<CControls::SMacroInfo> vAllMacros;
		std::vector<std::string> vFolders;
		Controls.GetMacroFolders(vFolders);
		bool HasSelectedFolder = false;
		for(const std::string &Folder : vFolders)
			HasSelectedFolder |= Folder == s_aMacroFolder;
		if(s_aMacroFolder[0] && !HasSelectedFolder && Controls.CreateMacroFolder(s_aMacroFolder))
			Controls.GetMacroFolders(vFolders);

		// "Мои макросы" is the library view. Entering a folder narrows the list
		// to files stored directly in that folder; its child folders are opened
		// one level at a time.
		Controls.GetMacroList(vAllMacros);
		if(s_aMacroFolder[0])
			Controls.GetMacroList(vMacros, s_aMacroFolder);
		else
			vMacros = vAllMacros;
		std::sort(vMacros.begin(), vMacros.end(), [](const CControls::SMacroInfo &Left, const CControls::SMacroInfo &Right) {
			if(Left.m_Pinned != Right.m_Pinned)
				return Left.m_Pinned > Right.m_Pinned;
			return str_comp_nocase(Left.m_aName, Right.m_aName) < 0;
		});

		// At the library root show root folders. Inside a folder show only its
		// direct child folders, as part of that folder's own contents.
		const std::string CurrentFolder = s_aMacroFolder;
		const size_t ParentSlash = CurrentFolder.find_last_of('/');
		const std::string ParentFolder = ParentSlash == std::string::npos ? "" : CurrentFolder.substr(0, ParentSlash);
		const std::string CurrentPrefix = CurrentFolder.empty() ? "" : CurrentFolder + "/";
		vFolders.erase(std::remove_if(vFolders.begin(), vFolders.end(), [&](const std::string &Folder) {
			const bool IsVisibleFolder = CurrentFolder.empty() ?
				Folder.find('/') == std::string::npos :
				Folder.compare(0, CurrentPrefix.size(), CurrentPrefix) == 0 &&
				Folder.find('/', CurrentPrefix.size()) == std::string::npos;
			return !IsVisibleFolder;
		}), vFolders.end());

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

		NextMacroRow(30.0f, Row);
		if(!Controls.MacroRecording() && !Controls.MacroPlaying())
		{
			CUIRect NameLabel, NameInput;
			Row.VSplitLeft(96.0f, &NameLabel, &NameInput);
			Ui()->DoLabel(&NameLabel, Localize("Name:"), 12.0f, TEXTALIGN_ML);
			Ui()->DoClearableEditBox(&s_NewMacroName, &NameInput, 12.0f);
		}

		NextMacroRow(34.0f, Row);
		CUIRect RecordButton, PlayButton, Tail;
		const float ActionButtonWidth = (Row.w - 4.0f) / 2.0f;
		Row.VSplitLeft(ActionButtonWidth, &RecordButton, &Tail);
		Tail.VSplitLeft(4.0f, nullptr, &PlayButton);
		if(Controls.MacroRecording())
		{
			if(DoButton_Menu(&s_RecordButton, Localize("Stop & Save"), 0, &RecordButton))
				Controls.StopMacroRecording();
		}
		else if(Controls.MacroPlaying())
		{
			if(DoButton_Menu(&s_RecordButton, Localize("Stop"), 0, &RecordButton))
			{
				Controls.StopMacroRecording();
			}
		}
		else if(DoButton_Menu(&s_RecordButton, Localize("Start Recording"), 0, &RecordButton))
		{
			char aMacroName[96];
			// Store a named recording in the folder currently selected in the
			// library. An empty name still lets the recorder generate its default.
			if(s_aMacroFolder[0] && !s_NewMacroName.IsEmpty())
				str_format(aMacroName, sizeof(aMacroName), "%s/%s",
					s_aMacroFolder, s_NewMacroName.GetString());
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
		if(CanPlay && DoButton_Menu(&s_PlayButton, Localize("Play"), 0, &PlayButton))
			Controls.PlayMacro(s_aSelectedMacro);
		else if(!CanPlay)
			DoButton_Menu(&s_PlayButton, Localize("Play"), 0, &PlayButton);

		// Keep export available, while download and local insertion live below the macro list.
		NextMacroRow(28.0f, Row);
		CUIRect FilePathLabel, FilePathInput, ExportFileButton;
		Row.VSplitLeft(84.0f, &FilePathLabel, &FilePathInput);
		FilePathInput.VSplitRight(150.0f, &FilePathInput, &ExportFileButton);
		Ui()->DoLabel(&FilePathLabel, Localize("Export:"), 11.0f, TEXTALIGN_ML);
		Ui()->DoClearableEditBox(&s_MacroFilePath, &FilePathInput, 11.0f);
		const bool CanExportMacroFile = s_aSelectedMacro[0] && !s_MacroFilePath.IsEmpty();
		if(CanExportMacroFile && DoButton_Menu(&s_MacroExportFileButton, Localize("Export Selected"), 0, &ExportFileButton))
		{
			if(Controls.ExportMacroFile(s_aSelectedMacro, s_MacroFilePath.GetString()))
				GameClient()->Echo(Localize("Macro exported to the selected path."));
			else
				GameClient()->Echo(Localize("Export failed. Check the path and make sure the file does not already exist."));
		}
		else if(!CanExportMacroFile)
			DoButton_Menu(&s_MacroExportFileButton, Localize("Export Selected"), 0, &ExportFileButton);

		NextMacroRow(22.0f, Row);
		char aStatus[160];
		if(Controls.MacroRecording())
			str_format(aStatus, sizeof(aStatus), Localize("Recording: %s | %d ticks"), Controls.MacroRecordingName(), Controls.MacroFrameCount());
		else if(Controls.MacroPlaying())
			str_format(aStatus, sizeof(aStatus), Localize("Playback: %d / %d"), Controls.MacroPosition(), Controls.MacroFrameCount());
		else
			str_copy(aStatus, Localize("Select a macro to play or continue editing."));
		Ui()->DoLabel(&Row, aStatus, 11.0f, TEXTALIGN_ML);

		NextMacroRow(27.0f, Row);
		CUIRect SearchLabel, SearchInput;
		Row.VSplitLeft(58.0f, &SearchLabel, &SearchInput);
		Ui()->DoLabel(&SearchLabel, Localize("Search"), 12.0f, TEXTALIGN_ML);
		Ui()->DoClearableEditBox(&s_MacroSearch, &SearchInput, 12.0f);

		NextMacroRow(28.0f, Row);
		if(s_aMacroFolder[0])
		{
			CUIRect BackCell, FolderCell;
			Row.VSplitLeft(104.0f, &BackCell, &FolderCell);
			if(DoButton_Menu(&s_FolderDropdownButton, Localize("← Back"), 0, &BackCell))
			{
				str_copy(s_aMacroFolder, ParentFolder.c_str());
				s_FoldersExpanded = false;
				s_FolderPanelProgress = 0.0f;
				s_aConfirmDeleteFolder[0] = '\0';
				s_vSelectedMacros.clear();
				s_aSelectedMacro[0] = '\0';
			}
			Ui()->DoLabel(&FolderCell, s_aMacroFolder, 11.0f, TEXTALIGN_ML);
		}
		else if(DoButton_Menu(&s_FolderDropdownButton, Localize("Folders: My Macros"),
			s_FoldersExpanded, &Row))
			s_FoldersExpanded = !s_FoldersExpanded;

		if(s_aDraggingMacro[0] && !Ui()->MouseButton(0) && Ui()->MouseHovered(&Row))
		{
			DropRequested = true;
			aDropFolder[0] = '\0';
		}
		const int64_t FolderNow = time_get();
		if(s_FolderPanelLastUpdate == 0)
			s_FolderPanelLastUpdate = FolderNow;
		const float FolderElapsed = std::clamp(
			(float)(FolderNow - s_FolderPanelLastUpdate) / (float)time_freq(), 0.0f, 0.1f);
		s_FolderPanelLastUpdate = FolderNow;
		const float FolderTarget = (!s_aMacroFolder[0] && s_FoldersExpanded) ? 1.0f : 0.0f;
		s_FolderPanelProgress += (FolderTarget - s_FolderPanelProgress) * std::min(1.0f, FolderElapsed * 12.0f);
		if(s_aMacroFolder[0])
			s_FolderPanelProgress = 0.0f;
		const float FolderPanelContentHeight = 26.0f + (float)vFolders.size() * 27.0f;
		const float FolderPanelHeight = FolderPanelContentHeight * s_FolderPanelProgress;
		if(!s_aMacroFolder[0] && FolderPanelHeight > 1.0f)
		{
			CUIRect FolderPanel;
			MacroPageContent.HSplitTop(FolderPanelHeight, &FolderPanel, &MacroPageContent);
			s_MacroPageScrollRegion.AddRect(FolderPanel);
			// The panel animates open. Clip its content separately so hidden
			// folder rows cannot catch clicks while the panel is still growing.
			Ui()->ClipEnable(&FolderPanel);
			if(FolderPanel.h >= 26.0f)
			{
				CUIRect CreateFolderRow, FolderInput, CreateButton;
				FolderPanel.HSplitTop(26.0f, &CreateFolderRow, &FolderPanel);
				CreateFolderRow.VSplitRight(112.0f, &FolderInput, &CreateButton);
				Ui()->DoEditBox(&s_NewFolderName, &FolderInput, 12.0f);
				if(DoButton_Menu(&s_CreateFolderButton, Localize("Create Folder"), 0, &CreateButton))
				{
					std::string NewFolder = s_NewFolderName.GetString();
					if(s_aMacroFolder[0])
						NewFolder = std::string(s_aMacroFolder) + "/" + NewFolder;
					if(Controls.CreateMacroFolder(NewFolder.c_str()))
					{
						str_copy(s_aMacroFolder, NewFolder.c_str());
						s_FoldersExpanded = false;
						s_FolderPanelProgress = 0.0f;
						s_NewFolderName.Set("");
						s_vSelectedMacros.clear();
						s_aSelectedMacro[0] = '\0';
						GameClient()->Echo(Localize("Folder created."));
					}
					else
						GameClient()->Echo(Localize("Could not create folder. Check its name."));
				}
			}

			if(FolderPanel.h > 2.0f)
			{
				CUIRect FolderContent = FolderPanel;
				for(size_t i = 0; i < vFolders.size() && i < std::size(s_aFolderButtons); ++i)
				{
					CUIRect FolderRow, NameCell, PinCell, DeleteCell;
					FolderContent.HSplitTop(27.0f, &FolderRow, &FolderContent);
					if(!s_MacroPageScrollRegion.AddRect(FolderRow))
						continue;
					FolderRow.Draw(ColorRGBA(0.18f, 0.62f, 0.40f, 0.40f), IGraphics::CORNER_ALL, 6.0f);
					FolderRow.Margin(1.0f, &FolderRow);
					FolderRow.Draw(ColorRGBA(0.012f, 0.055f, 0.038f, 0.34f), IGraphics::CORNER_ALL, 5.0f);
					FolderRow.Margin(2.0f, &FolderRow);
					FolderRow.VSplitRight(160.0f, &NameCell, &PinCell);
					PinCell.VSplitLeft(48.0f, &PinCell, &DeleteCell);
					const char *pFolderLabel = strrchr(vFolders[i].c_str(), '/') ?
						strrchr(vFolders[i].c_str(), '/') + 1 : vFolders[i].c_str();
					const bool IsChildFolder = !CurrentPrefix.empty() &&
						vFolders[i].compare(0, CurrentPrefix.size(), CurrentPrefix) == 0;
					const bool IsCurrentFolder = vFolders[i] == CurrentFolder;
					char aFolderLabel[112];
					if(IsCurrentFolder)
						str_format(aFolderLabel, sizeof(aFolderLabel), "  ← %s", pFolderLabel);
					else if(IsChildFolder)
						str_format(aFolderLabel, sizeof(aFolderLabel), "  > %s", pFolderLabel);
					else
						str_copy(aFolderLabel, pFolderLabel);
					if(s_aDraggingMacro[0] && !Ui()->MouseButton(0) && Ui()->MouseHovered(&NameCell))
					{
						DropRequested = true;
						str_copy(aDropFolder, vFolders[i].c_str());
					}
					else if(DoButton_Menu(&s_aFolderButtons[i], aFolderLabel, false, &NameCell))
					{
						str_copy(s_aMacroFolder, IsCurrentFolder ? ParentFolder.c_str() : vFolders[i].c_str());
						s_FoldersExpanded = false;
						s_FolderPanelProgress = 0.0f;
						s_aConfirmDeleteFolder[0] = '\0';
					}

					const bool Pinned = Controls.IsMacroFolderPinned(vFolders[i].c_str());
					if(DoButton_Menu(&s_aFolderPinButtons[i], Pinned ? "★" : Localize("Pin folder"), Pinned, &PinCell))
						Controls.ToggleMacroFolderPin(vFolders[i].c_str());

					const bool Confirming = str_comp(s_aConfirmDeleteFolder, vFolders[i].c_str()) == 0;
					CUIRect CancelCell, ConfirmCell;
					if(Confirming)
					{
						DeleteCell.VSplitLeft(DeleteCell.w * 0.5f, &CancelCell, &ConfirmCell);
						if(DoButton_Menu(&s_aFolderDeleteButtons[i], Localize("Cancel"), 0, &CancelCell))
							s_aConfirmDeleteFolder[0] = '\0';
						if(DoButton_Menu(&s_aFolderConfirmButtons[i], Localize("Confirm Delete"), 0, &ConfirmCell))
						{
							if(Controls.DeleteMacroFolder(vFolders[i].c_str()))
							{
								const std::string FolderPrefix = vFolders[i] + "/";
								if(str_startswith(s_aSelectedMacro, FolderPrefix.c_str()))
									s_aSelectedMacro[0] = '\0';
								if(str_comp(s_aMacroFolder, vFolders[i].c_str()) == 0 ||
									str_startswith(s_aMacroFolder, FolderPrefix.c_str()))
									s_aMacroFolder[0] = '\0';
								s_aConfirmDeleteFolder[0] = '\0';
								GameClient()->Echo(Localize("Folder and its contents deleted."));
							}
							else
								GameClient()->Echo(Pinned ? Localize("Unpin the folder first.") : Localize("Could not delete folder."));
						}
					}
					else if(DoButton_Menu(&s_aFolderDeleteButtons[i], Localize("Delete"), 0, &DeleteCell))
						str_copy(s_aConfirmDeleteFolder, vFolders[i].c_str());
				}
			}
			Ui()->ClipDisable();
		}

		// Search filter applies to the current folder or the complete My Macros view.
		if(!s_MacroSearch.IsEmpty())
		{
			const std::string Query = s_MacroSearch.GetString();
			vMacros.erase(std::remove_if(vMacros.begin(), vMacros.end(), [&](const CControls::SMacroInfo &Info) {
				const std::string Name = Info.m_aName;
				const std::string MapName = Info.m_aMapName;
				return !str_find_nocase(Name.c_str(), Query.c_str()) && !str_find_nocase(MapName.c_str(), Query.c_str());
			}),
				vMacros.end());
		}

		CUIRect MacroListDropArea;
		const size_t MacroRowCount = std::min(vMacros.size(), std::size(s_aMacroButtons));
		const size_t InlineFolderRowCount = s_aMacroFolder[0] ? std::min(vFolders.size(), std::size(s_aFolderButtons)) : 0;
		const size_t InlineFolderCreateRows = s_aMacroFolder[0] ? 1 : 0;
		const size_t ContentRowCount = MacroRowCount + InlineFolderRowCount + InlineFolderCreateRows;
		const float MacroListFramePadding = 5.0f;
		const float MacroListHeight = std::max(42.0f,
			(float)ContentRowCount * 34.0f + MacroListFramePadding * 2.0f +
			(ContentRowCount == 0 ? 30.0f : 0.0f));
		MacroPageContent.HSplitTop(MacroListHeight, &MacroListDropArea, &MacroPageContent);
		s_MacroPageScrollRegion.AddRect(MacroListDropArea);
		// A restrained green outline separates the macro list from the
		// surrounding controls; the interior stays dark instead of lime-filled.
		MacroListDropArea.Draw(ColorRGBA(0.18f, 0.55f, 0.40f, 0.78f), IGraphics::CORNER_ALL, 7.0f);
		CUIRect MacroListContent = MacroListDropArea;
		MacroListContent.Margin(2.0f, &MacroListContent);
		MacroListContent.Draw(ColorRGBA(0.025f, 0.065f, 0.055f, 0.78f), IGraphics::CORNER_ALL, 5.0f);
		MacroListContent.Margin(MacroListFramePadding - 2.0f, &MacroListContent);
		CUIRect Content = MacroListContent;
		if(InlineFolderCreateRows)
		{
			CUIRect CreateRow, NameInput, CreateButton;
			Content.HSplitTop(30.0f, &CreateRow, &Content);
			Content.HSplitTop(4.0f, nullptr, &Content);
			CreateRow.Draw(ColorRGBA(0.38f, 0.52f, 0.48f, 0.34f), IGraphics::CORNER_ALL, 6.0f);
			CreateRow.Margin(1.0f, &CreateRow);
			CreateRow.Draw(ColorRGBA(0.02f, 0.07f, 0.06f, 0.42f), IGraphics::CORNER_ALL, 5.0f);
			CreateRow.Margin(3.0f, &CreateRow);
			CreateRow.VSplitRight(104.0f, &NameInput, &CreateButton);
			Ui()->DoEditBox(&s_NewFolderName, &NameInput, 11.0f);
			if(DoButton_Menu(&s_CreateFolderButton, Localize("Create"), 0, &CreateButton))
			{
				const std::string NewFolder = std::string(s_aMacroFolder) + "/" + s_NewFolderName.GetString();
				if(Controls.CreateMacroFolder(NewFolder.c_str()))
				{
					s_NewFolderName.Set("");
					GameClient()->Echo(Localize("Subfolder created."));
				}
				else
					GameClient()->Echo(Localize("Could not create subfolder."));
			}
		}
		for(size_t i = 0; i < InlineFolderRowCount; ++i)
		{
			CUIRect FolderRow, NameCell, PinCell, DeleteCell;
			Content.HSplitTop(30.0f, &FolderRow, &Content);
			Content.HSplitTop(4.0f, nullptr, &Content);
			FolderRow.Draw(ColorRGBA(0.38f, 0.52f, 0.48f, 0.34f), IGraphics::CORNER_ALL, 6.0f);
			FolderRow.Margin(1.0f, &FolderRow);
			FolderRow.Draw(ColorRGBA(0.02f, 0.07f, 0.06f, 0.42f), IGraphics::CORNER_ALL, 5.0f);
			FolderRow.Margin(3.0f, &FolderRow);
			CUIRect PinDeleteCell;
			FolderRow.VSplitRight(88.0f, &NameCell, &PinDeleteCell);
			PinDeleteCell.VSplitLeft(44.0f, &PinCell, &DeleteCell);
			const char *pFolderLabel = strrchr(vFolders[i].c_str(), '/') ?
				strrchr(vFolders[i].c_str(), '/') + 1 : vFolders[i].c_str();
			char aFolderLabel[112];
			str_format(aFolderLabel, sizeof(aFolderLabel), "> %s", pFolderLabel);
			if(s_aDraggingMacro[0] && !Ui()->MouseButton(0) && Ui()->MouseHovered(&NameCell))
			{
				DropRequested = true;
				str_copy(aDropFolder, vFolders[i].c_str());
			}
			else if(DoButton_Menu(&s_aFolderButtons[i], aFolderLabel, false, &NameCell))
			{
				str_copy(s_aMacroFolder, vFolders[i].c_str());
				s_FoldersExpanded = false;
				s_FolderPanelProgress = 0.0f;
				s_aConfirmDeleteFolder[0] = '\0';
				s_vSelectedMacros.clear();
				s_aSelectedMacro[0] = '\0';
			}
			const bool Pinned = Controls.IsMacroFolderPinned(vFolders[i].c_str());
			if(DoButton_Menu(&s_aFolderPinButtons[i], Pinned ? "★" : "☆", Pinned, &PinCell))
				Controls.ToggleMacroFolderPin(vFolders[i].c_str());
			const bool Confirming = str_comp(s_aConfirmDeleteFolder, vFolders[i].c_str()) == 0;
			if(Confirming)
			{
				CUIRect CancelCell, ConfirmCell;
				DeleteCell.VSplitMid(&CancelCell, &ConfirmCell);
				if(DoButton_Menu(&s_aFolderDeleteButtons[i], Localize("No"), 0, &CancelCell))
					s_aConfirmDeleteFolder[0] = '\0';
				if(DoButton_Menu(&s_aFolderConfirmButtons[i], Localize("Yes"), 0, &ConfirmCell))
				{
					if(Controls.DeleteMacroFolder(vFolders[i].c_str()))
					{
						const std::string FolderPrefix = vFolders[i] + "/";
						if(str_startswith(s_aSelectedMacro, FolderPrefix.c_str()))
							s_aSelectedMacro[0] = '\0';
						s_aConfirmDeleteFolder[0] = '\0';
						GameClient()->Echo(Localize("Subfolder deleted."));
					}
					else
						GameClient()->Echo(Pinned ? Localize("Unpin the folder first.") : Localize("Could not delete folder."));
				}
			}
			else if(!Pinned && DoButton_Menu(&s_aFolderDeleteButtons[i], Localize("×"), 0, &DeleteCell))
				str_copy(s_aConfirmDeleteFolder, vFolders[i].c_str());
		}
		for(size_t i = 0; i < vMacros.size() && i < std::size(s_aMacroButtons); ++i)
		{
			CUIRect MacroRow;
			Content.HSplitTop(30.0f, &MacroRow, &Content);
			Content.HSplitTop(4.0f, nullptr, &Content);
			const bool Hovered = Ui()->MouseHovered(&MacroRow);
			MacroRow.Draw(ColorRGBA(0.18f, 0.62f, 0.40f, 0.46f), IGraphics::CORNER_ALL, 6.0f);
			MacroRow.Margin(1.0f, &MacroRow);
			MacroRow.Draw(Hovered ? ColorRGBA(0.035f, 0.15f, 0.09f, 0.96f) :
				ColorRGBA(0.012f, 0.055f, 0.038f, 0.40f), IGraphics::CORNER_ALL, 5.0f);
			MacroRow.Margin(2.0f, &MacroRow);
			if(!s_MacroPageScrollRegion.AddRect(MacroRow))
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
				const char *pMinuteWord = Localize("mins");
				if(LastTwo < 11 || LastTwo > 14)
				{
					if(LastOne == 1)
						pMinuteWord = Localize("min");
					else if(LastOne >= 2 && LastOne <= 4)
						pMinuteWord = Localize("mins");
				}
				str_format(aDuration, sizeof(aDuration), Localize("%d %s"), Minutes, pMinuteWord);
			}
			else if(Minutes > 0)
				str_format(aDuration, sizeof(aDuration), Localize("%d min %d sec"), Minutes, Seconds);
			else
				str_format(aDuration, sizeof(aDuration), Localize("%d sec"), Seconds);
			const char *pMacroDisplayName = vMacros[i].m_aName;
			if(s_aMacroFolder[0])
			{
				const char *pSlash = strrchr(pMacroDisplayName, '/');
				if(pSlash)
					pMacroDisplayName = pSlash + 1;
			}
			str_format(aLabel, sizeof(aLabel), Localize("%s%s | %s | %d ticks | %s"),
				vMacros[i].m_Pinned ? "★ " : "",
				pMacroDisplayName,
				aDuration, vMacros[i].m_TickCount, vMacros[i].m_aMapName);
			if(!ShiftClick && DoButton_Menu(&s_aMacroButtons[i], aLabel, false, &MacroRow))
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
		if(ContentRowCount == 0)
		{
			CUIRect EmptyRow;
			Content.HSplitTop(30.0f, &EmptyRow, nullptr);
			if(s_MacroPageScrollRegion.AddRect(EmptyRow))
				Ui()->DoLabel(&EmptyRow, Localize("No macros yet. Record one and press Stop & Save."), 11.0f, TEXTALIGN_MC);
		}
		if(s_aSelectedMacro[0] && !Controls.MacroRecording() && !Controls.MacroPlaying())
		{
			NextMacroRow(28.0f, Row);
			if(DoButton_Menu(&s_ContinueButton, Localize("Continue from End"), 0, &Row))
				Controls.ContinueMacroRecording(s_aSelectedMacro);

			NextMacroRow(28.0f, Row);
			CUIRect NameLabel, NameInput;
			Row.VSplitLeft(72.0f, &NameLabel, &NameInput);
			Ui()->DoLabel(&NameLabel, Localize("Name:"), 12.0f, TEXTALIGN_ML);
			Ui()->DoClearableEditBox(&s_RenameInput, &NameInput, 12.0f);

			NextMacroRow(28.0f, Row);
			CUIRect RenameButton, PinButton, DeleteButton, Half;
			Row.VSplitLeft(Row.w / 3.0f, &RenameButton, &Half);
			Half.VSplitLeft(Row.w / 3.0f, &PinButton, &DeleteButton);
			if(DoButton_Menu(&s_RenameButton, Localize("Rename"), 0, &RenameButton))
			{
				if(!s_RenameInput.IsEmpty())
				{
					const char *pSlash = strrchr(s_aSelectedMacro, '/');
					char aNewName[96];
					if(pSlash)
					{
						char aFolder[96];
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
						GameClient()->Echo(Localize("Macro renamed."));
					}
				}
			}
			const bool Pinned = Controls.IsMacroPinned(s_aSelectedMacro);
			if(DoButton_Menu(&s_PinButton, Pinned ? Localize("Unpin ★") : Localize("Pin ★"), Pinned, &PinButton))
				Controls.ToggleMacroPin(s_aSelectedMacro);
			if(DoButton_Menu(&s_DeleteButton, Localize("Delete"), 0, &DeleteButton))
			{
				if(Controls.DeleteMacro(s_aSelectedMacro))
				{
					s_aSelectedMacro[0] = '\0';
					s_aRenameInputFor[0] = '\0';
					GameClient()->Echo(Localize("Macro deleted."));
				}
				else
					GameClient()->Echo(Pinned ? Localize("Unpin it first.") : Localize("Could not delete macro."));
			}
			NextMacroRow(28.0f, Row);
			if(DoButton_Menu(&s_DownloadOwnMacroButton, Localize("Export Selected Macro to Downloads"), 0, &Row))
			{
				if(Controls.ExportMacroToDownloads(s_aSelectedMacro))
					GameClient()->Echo(Localize("A copy of the selected macro was saved to Downloads."));
				else
					GameClient()->Echo(Localize("Could not export the macro. Check the file and Downloads folder permissions."));
			}
			const char *pSelectedSlash = strrchr(s_aSelectedMacro, '/');
			const std::string SelectedFolder = pSelectedSlash ? std::string(s_aSelectedMacro, pSelectedSlash - s_aSelectedMacro) : std::string();
			if(SelectedFolder != s_aMacroFolder)
			{
				NextMacroRow(28.0f, Row);
				if(DoButton_Menu(&s_MoveButton, s_aMacroFolder[0] ? Localize("Move to this folder") : Localize("Move to root"), 0, &Row))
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
						GameClient()->Echo(Localize("Macro moved."));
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
					GameClient()->Echo(Localize("Selected macros moved to the selected folder."));
				}
				else
					GameClient()->Echo(Localize("Could not move selected macros. Check pins and duplicate names."));
				s_vSelectedMacros.clear();
			}
			s_aDraggingMacro[0] = '\0';
		}

		// Download/import is the final section of the Macro page. Keep one
		// verified catalog example one click away so the public library is usable
		// even before the user knows a macro filename.
		NextMacroRow(24.0f, Row);
		Ui()->DoLabel(&Row, Localize("Download and Import Macros"), 13.0f, TEXTALIGN_ML);
		NextMacroRow(27.0f, Row);
		if(!Controls.MacroDownloadPending())
		{
			if(DoButton_Menu(&s_DownloadExampleMacroButton, Localize("Download Demo_Controls Example"), 0, &Row))
			{
				s_DownloadListExpanded = true;
				OpenDownloadsRequested = true;
				if(!Controls.StartMacroDownload("Demo_Controls"))
					GameClient()->Echo(Localize("Could not start downloading the Demo_Controls example."));
			}
		}
		else
			DoButton_Menu(&s_DownloadExampleMacroButton, Localize("Downloading example..."), 0, &Row);
		NextMacroRow(29.0f, Row);
		CUIRect DownloadNameLabel, DownloadNameInput, DownloadButtonRect;
		Row.VSplitLeft(92.0f, &DownloadNameLabel, &DownloadNameInput);
		DownloadNameInput.VSplitRight(142.0f, &DownloadNameInput, &DownloadButtonRect);
		Ui()->DoLabel(&DownloadNameLabel, Localize("Name:"), 11.0f, TEXTALIGN_ML);
		Ui()->DoClearableEditBox(&s_MacroDownloadName, &DownloadNameInput, 11.0f);
		const bool DownloadReady = !Controls.MacroDownloadPending() && !s_MacroDownloadName.IsEmpty();
		if(DownloadReady && DoButton_Menu(&s_MacroDownloadButton, Localize("Download to Downloads"), 0, &DownloadButtonRect))
		{
			s_DownloadListExpanded = true;
			OpenDownloadsRequested = true;
			if(!Controls.StartMacroDownload(s_MacroDownloadName.GetString()))
				GameClient()->Echo(Localize("Could not start the download. Enter a filename without a path or extension."));
		}
		else if(!DownloadReady)
			DoButton_Menu(&s_MacroDownloadButton, Controls.MacroDownloadPending() ? Localize("Downloading...") : Localize("Download to Downloads"), 0, &DownloadButtonRect);

		NextMacroRow(28.0f, Row);
		CUIRect InsertButtonRect, RefreshDownloadsRect;
		Row.VSplitMid(&InsertButtonRect, &RefreshDownloadsRect, 4.0f);
		if(DoButton_Menu(&s_InsertMacroButton, Localize("Open Downloads"), s_DownloadListExpanded, &InsertButtonRect))
		{
			s_DownloadListExpanded = !s_DownloadListExpanded;
			OpenDownloadsRequested = s_DownloadListExpanded;
		}
		if(DoButton_Menu(&s_RefreshDownloadsButton, Localize("Refresh Downloads"), 0, &RefreshDownloadsRect))
		{
			s_DownloadListExpanded = true;
			OpenDownloadsRequested = true;
		}
		if(s_DownloadListExpanded)
		{
			std::vector<std::string> vDownloadedMacros;
			Controls.GetMacroDownloadFiles(vDownloadedMacros);
			CUIRect DownloadsListArea;
			const size_t DownloadRowCount = std::min(vDownloadedMacros.size(), std::size(s_aDownloadedMacroButtons));
			const float DownloadsListHeight = vDownloadedMacros.empty() ? 26.0f : (float)DownloadRowCount * 24.0f;
			MacroPageContent.HSplitTop(DownloadsListHeight, &DownloadsListArea, &MacroPageContent);
			s_MacroPageScrollRegion.AddRect(DownloadsListArea, OpenDownloadsRequested);
			CUIRect DownloadsContent = DownloadsListArea;
			for(size_t i = 0; i < vDownloadedMacros.size() && i < std::size(s_aDownloadedMacroButtons); ++i)
			{
				CUIRect DownloadedMacroRow;
				DownloadsContent.HSplitTop(24.0f, &DownloadedMacroRow, &DownloadsContent);
				DownloadedMacroRow.Draw(ColorRGBA(0.18f, 0.62f, 0.40f, 0.40f), IGraphics::CORNER_ALL, 6.0f);
				DownloadedMacroRow.Margin(1.0f, &DownloadedMacroRow);
				DownloadedMacroRow.Draw(ColorRGBA(0.012f, 0.055f, 0.038f, 0.34f), IGraphics::CORNER_ALL, 5.0f);
				DownloadedMacroRow.Margin(2.0f, &DownloadedMacroRow);
				if(!s_MacroPageScrollRegion.AddRect(DownloadedMacroRow))
					continue;
				char aInsertLabel[144];
				str_format(aInsertLabel, sizeof(aInsertLabel), "Import: %s", vDownloadedMacros[i].c_str());
				if(DoButton_Menu(&s_aDownloadedMacroButtons[i], aInsertLabel, 0, &DownloadedMacroRow))
				{
					const std::string BaseName = vDownloadedMacros[i].substr(0, vDownloadedMacros[i].size() - 7);
					char aImportName[96]{};
					bool HasDestinationName = false;
					for(int Suffix = 0; Suffix < 1000 && !HasDestinationName; ++Suffix)
					{
						std::string Candidate = BaseName;
						if(Suffix > 0)
							Candidate += "_" + std::to_string(Suffix);
						const std::string FullName = s_aMacroFolder[0] ?
							std::string(s_aMacroFolder) + "/" + Candidate : Candidate;
						if(FullName.size() >= sizeof(aImportName))
							continue;
						const bool Exists = std::any_of(vAllMacros.begin(), vAllMacros.end(), [&](const CControls::SMacroInfo &Info) {
							return str_comp(Info.m_aName, FullName.c_str()) == 0;
						});
						if(!Exists)
						{
							str_copy(aImportName, FullName.c_str());
							HasDestinationName = true;
						}
					}

					if(HasDestinationName && Controls.ImportMacroFromDownloads(vDownloadedMacros[i].c_str(), aImportName))
					{
						str_copy(s_aSelectedMacro, aImportName);
						str_copy(s_aRenameInputFor, "");
						s_DownloadListExpanded = false;
						char aImportMessage[192];
						str_format(aImportMessage, sizeof(aImportMessage), Localize("Macro imported into %s as %s."),
							s_aMacroFolder[0] ? s_aMacroFolder : Localize("My Macros"), aImportName);
						GameClient()->Echo(aImportMessage);
					}
					else
						GameClient()->Echo(Localize("Could not import the macro. Check the file format, folder path, and available name."));
				}
			}
			if(vDownloadedMacros.empty())
			{
				CUIRect EmptyDownloads;
				DownloadsListArea.HSplitTop(25.0f, &EmptyDownloads, nullptr);
				s_MacroPageScrollRegion.AddRect(EmptyDownloads);
				Ui()->DoLabel(&EmptyDownloads, Localize("No .dmacro files in Downloads yet."), 10.5f, TEXTALIGN_ML);
			}
		}

		s_MacroPageScrollRegion.End();
	}
	else if(s_MacroSubPage == 1)
	{
		s_MacroSettingsScrollParams = CScrollRegionParams();
		s_MacroSettingsScrollParams.m_ScrollUnit = 30.0f;
		s_MacroSettingsScrollParams.m_ScrollbarThickness = 18.0f;
		s_MacroSettingsScrollParams.m_SliderMinSize = 36.0f;
		s_MacroSettingsScrollParams.m_ForceShowScrollbar = true;
		s_MacroSettingsScrollRegion.Begin(&MainView, &s_MacroSettingsScrollParams);
		CUIRect SettingsContent = MainView;
		auto BeginSettingsCard = [&](float Height, CUIRect &Inner) {
			CUIRect Card;
			SettingsContent.HSplitTop(Height, &Card, &SettingsContent);
			SettingsContent.HSplitTop(8.0f, nullptr, &SettingsContent);
			if(!s_MacroSettingsScrollRegion.AddRect(Card))
				return false;
			Card.Draw(ColorRGBA(0.22f, 0.74f, 0.48f, 0.20f), IGraphics::CORNER_ALL, 10.0f);
			Card.Margin(10.0f, &Inner);
			return true;
		};

		// Playback behavior.
		CUIRect Inner;
		if(BeginSettingsCard(126.0f, Inner))
		{
			Inner.HSplitTop(21.0f, &Row, &Inner);
			Ui()->DoLabel(&Row, Localize("Macro Playback"), 14.0f, TEXTALIGN_ML);
			Inner.HSplitTop(4.0f, nullptr, &Inner);
			Inner.HSplitTop(26.0f, &Row, &Inner);
			if(DoButton_CheckBox(&s_LoopToggle, Localize("Loop Playback"), g_Config.m_ClMacroLoop, &Row))
				g_Config.m_ClMacroLoop = !g_Config.m_ClMacroLoop;
			Inner.HSplitTop(26.0f, &Row, &Inner);
			if(DoButton_CheckBox(&s_BackgroundPlaybackToggle, Localize("Continue Macro in Background / after Alt+Tab"), g_Config.m_ClMacroBackgroundPlayback, &Row))
				g_Config.m_ClMacroBackgroundPlayback = !g_Config.m_ClMacroBackgroundPlayback;
			Inner.HSplitTop(26.0f, &Row, &Inner);
			if(DoButton_CheckBox(&s_MacroRouteLineToggle, Localize("Show Macro Route Line"), g_Config.m_ClMacroRouteLine, &Row))
				g_Config.m_ClMacroRouteLine = !g_Config.m_ClMacroRouteLine;
		}

		// Detached FP behavior.
		if(BeginSettingsCard(128.0f, Inner))
		{
			Inner.HSplitTop(21.0f, &Row, &Inner);
			Ui()->DoLabel(&Row, Localize("FP Practice World"), 14.0f, TEXTALIGN_ML);
			Inner.HSplitTop(4.0f, nullptr, &Inner);
			Inner.HSplitTop(26.0f, &Row, &Inner);
			if(DoButton_CheckBox(&s_PracticeFreezeOthersToggle, Localize("Freeze Other Players in FP"), g_Config.m_ClMacroPracticeFreezeOthers, &Row))
				g_Config.m_ClMacroPracticeFreezeOthers = !g_Config.m_ClMacroPracticeFreezeOthers;
			Inner.HSplitTop(26.0f, &Row, &Inner);
			const char *pSwitchMode = g_Config.m_ClMacroPracticeSwitchMode == 1 ?
						  Localize("FP switchers: dummy only") :
					  g_Config.m_ClMacroPracticeSwitchMode == 2 ? Localize("FP switchers: disabled") :
										      Localize("FP switchers: all tees");
			if(DoButton_Menu(&s_PracticeSwitchModeButton, Localize(pSwitchMode), 0, &Row))
				g_Config.m_ClMacroPracticeSwitchMode = (g_Config.m_ClMacroPracticeSwitchMode + 1) % 3;
			Inner.HSplitTop(30.0f, &Row, &Inner);
			Ui()->DoLabel(&Row, Localize("Switchers affect only the local FP world; the server controls real doors and switchers."), 9.5f, TEXTALIGN_ML);
		}

		// Input sensitivity and practice simulation rate.
		if(BeginSettingsCard(112.0f, Inner))
		{
			Inner.HSplitTop(21.0f, &Row, &Inner);
			Ui()->DoLabel(&Row, Localize("FP Sensitivity and Speed"), 14.0f, TEXTALIGN_ML);
			Inner.HSplitTop(4.0f, nullptr, &Inner);
			Inner.HSplitTop(30.0f, &Row, &Inner);
			Ui()->DoScrollbarOption(&g_Config.m_ClMacroMouseSens, &g_Config.m_ClMacroMouseSens, &Row,
				Localize("Recording Sensitivity"), 1, 500, &CUi::ms_LogarithmicScrollbarScale,
				CUi::SCROLLBAR_OPTION_NOCLAMPVALUE);
			Inner.HSplitTop(30.0f, &Row, &Inner);
			Ui()->DoScrollbarOption(&g_Config.m_ClMacroPracticeRate, &g_Config.m_ClMacroPracticeRate, &Row,
				Localize("FP and Recording Rate (ticks/s); playback runs at 50"), 1, 50,
				&CUi::ms_LogarithmicScrollbarScale, CUi::SCROLLBAR_OPTION_NOCLAMPVALUE);
		}

		// Connect regular game keys to the isolated macro input handlers.
		if(BeginSettingsCard(72.0f, Inner))
		{
			Inner.HSplitTop(21.0f, &Row, &Inner);
			Ui()->DoLabel(&Row, Localize("Macro Controls"), 14.0f, TEXTALIGN_ML);
			Inner.HSplitTop(5.0f, nullptr, &Inner);
			Inner.HSplitTop(26.0f, &Row, &Inner);
			if(DoButton_Menu(&s_ImportBindsButton, Localize("Import Game Binds"), 0, &Row))
				Controls.ImportMacroBinds();
		}
		s_MacroSettingsScrollRegion.End();
	}
	else if(s_MacroSubPage == 2)
	{
		std::vector<CControls::SMacroInfo> vMacros;
		std::vector<CControls::SMacroRouteBranch> vBranches;
		Controls.GetMacroList(vMacros);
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
			str_copy(aRootLabel, Localize("Select the root macro below"));
		else
			str_format(aRootLabel, sizeof(aRootLabel), Localize("Main macro: %s"), s_aRouteRoot[0] ? s_aRouteRoot : Localize("not selected"));
		if(DoButton_Menu(&s_RouteMainMacroButton, aRootLabel, s_RouteSelectingRoot, &RootButton))
		{
			s_RouteSelectingRoot = !s_RouteSelectingRoot;
			s_aRouteTarget[0] = 0;
		}
		char aAddTpLabel[96];
		if(s_aRouteTarget[0])
			str_format(aAddTpLabel, sizeof(aAddTpLabel), Localize("Add TP %d"), NextOption);
		else
			str_copy(aAddTpLabel, Localize("Select a macro for TP"));
		if(DoButton_Menu(&s_RouteAddBranchButton, Localize(aAddTpLabel), 0, &AddTpButton))
		{
			if(!s_aRouteRoot[0])
				GameClient()->Echo(Localize("TP: select the root macro first."));
			else if(!s_aRouteTarget[0])
				GameClient()->Echo(Localize("TP: select a macro in the search list."));
			else if(Controls.AddMacroRouteBranch(s_aRouteRoot, s_aRouteTarget, 0))
			{
				Controls.GetMacroRouteBranches(s_aRouteRoot, vBranches);
				s_aRouteTarget[0] = 0;
				GameClient()->Echo(Localize("TP added to the route."));
			}
			else
				GameClient()->Echo(Localize("Could not add TP. Check the macro name and route order."));
		}

		// Show which branch is currently armed before the user clicks Add.
		MainView.HSplitTop(20.0f, &Row, &MainView);
		if(s_aRouteTarget[0])
		{
			char aTargetLabel[160];
			str_format(aTargetLabel, sizeof(aTargetLabel), Localize("Next TP %d: %s"), NextOption, s_aRouteTarget);
			Ui()->DoLabel(&Row, aTargetLabel, 10.5f, TEXTALIGN_ML);
		}
		else
			Ui()->DoLabel(&Row, Localize("Select the root macro, then click another macro to add it as the next TP."), 10.5f, TEXTALIGN_ML);

		// Search and select the next macro.
		MainView.HSplitTop(27.0f, &Row, &MainView);
		CUIRect SearchLabel, SearchInput;
		Row.VSplitLeft(116.0f, &SearchLabel, &SearchInput);
		Ui()->DoLabel(&SearchLabel, Localize("Search Macros"), 11.0f, TEXTALIGN_ML);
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
				str_format(aLabel, sizeof(aLabel), Localize("◆  Main: %s"), pName);
			else if(IsTarget)
				str_format(aLabel, sizeof(aLabel), Localize("✓  Selected: %s"), pName);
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
					GameClient()->Echo(Localize("Destination macro selected. Click TP + on the right or the top button."));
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
					GameClient()->Echo(Localize("Could not add TP: make sure both macros are saved and have different names."));
			}
			FoundMacro = true;
		}
		if(!FoundMacro)
		{
			CUIRect EmptyRow;
			MacroContent.HSplitTop(26.0f, &EmptyRow, nullptr);
			Ui()->DoLabel(&EmptyRow, Localize("No Macros Found"), 11.0f, TEXTALIGN_MC);
			s_RouteMacroScrollRegion.AddRect(EmptyRow);
		}
		s_RouteMacroScrollRegion.End();

		// Blue preview area: the main macro followed by its ordered TP macros.
		MainView.HSplitTop(24.0f, &Row, &MainView);
		Ui()->DoLabel(&Row, Localize("Built Route"), 12.0f, TEXTALIGN_ML);
		CUIRect RouteList;
		MainView.HSplitTop(112.0f, &RouteList, &MainView);
		RouteList.Draw(ColorRGBA(0.025f, 0.095f, 0.06f, 0.40f), IGraphics::CORNER_ALL, 5.0f);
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
				str_format(aLabel, sizeof(aLabel), Localize("START  →  %s"), s_aRouteRoot);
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
			if(DoButton_Menu(&s_aRouteClearButtons[i], Localize("Remove"), 0, &RemoveButton))
			{
				if(Controls.RemoveMacroRouteBranch(s_aRouteRoot, vBranches[i].m_aName))
				{
					Controls.GetMacroRouteBranches(s_aRouteRoot, vBranches);
					GameClient()->Echo(Localize("TP removed from the route."));
					break;
				}
			}
		}
		if(!HasRouteRow)
		{
			CUIRect EmptyRow;
			RouteContent.HSplitTop(26.0f, &EmptyRow, nullptr);
			Ui()->DoLabel(&EmptyRow, Localize("Select a root macro and add a TP to it."), 10.5f, TEXTALIGN_MC);
			s_RouteBranchScrollRegion.AddRect(EmptyRow);
		}
		s_RouteBranchScrollRegion.End();

		// The final action creates one route from the root and its TP sequence.
		MainView.HSplitTop(36.0f, &Row, &MainView);
		if(DoButton_Menu(&s_RouteBuildButton, Localize("Build and Start Route"), 0, &Row))
		{
			if(!s_aRouteRoot[0] || vBranches.empty())
				GameClient()->Echo(Localize("Select the root macro and add at least one TP first."));
			else if(!Controls.PlayMacro(s_aRouteRoot))
				GameClient()->Echo(Localize("Could not start the built route."));
		}
		MainView.HSplitTop(20.0f, &Row, &MainView);
		Ui()->DoLabel(&Row, Localize("The next macro starts after teleporting on the current map. Recorded coordinates are optional."), 9.5f, TEXTALIGN_ML);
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
	static CButtonContainer s_AutoUnfreezeHoldBindReader, s_AutoUnfreezeHoldBindClear;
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
	if(DoButton_Menu(&s_GameFunctionsTab, Localize("Game Functions"), s_ButtonsSubPage == 0, &GameFunctionsTab))
		s_ButtonsSubPage = 0;
	if(DoButton_Menu(&s_MacroButtonsTab, Localize("Macros"), s_ButtonsSubPage == 1, &MacroButtonsTab))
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

		DrawToggleBind("Toggle Auto Unfreeze", "toggle_auto_unfreeze", &s_AutoUnfreezeBindReader, &s_AutoUnfreezeBindClear);
		DrawToggleBind("Hold Auto Unfreeze", "+auto_unfreeze", &s_AutoUnfreezeHoldBindReader, &s_AutoUnfreezeHoldBindClear);
		DrawToggleBind("Переключить автоудар молотком", "toggle_auto_hammer", &s_AutoHammerBindReader, &s_AutoHammerBindClear);
		DrawToggleBind("Переключить автохук", "toggle_auto_hook", &s_AutoHookBindReader, &s_AutoHookBindClear);
		MainView.HSplitTop(24.0f, &Row, &MainView);
		Ui()->DoLabel(&Row, Localize("Режимы и цели функций настраиваются во вкладке «Игровые функции»."), 10.5f, TEXTALIGN_ML);
		return;
	}

	MainView.HSplitTop(14.0f, nullptr, &MainView);
	MainView.HSplitTop(34.0f, &Row, &MainView);
	Row.VSplitLeft(220.0f, &Label, &KeyReader);
	Ui()->DoLabel(&Label, Localize("Rewind Macro Recording"), 13.0f, TEXTALIGN_ML);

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
	Ui()->DoLabel(&Label, Localize("Jump to Macro Tick"), 13.0f, TEXTALIGN_ML);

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
