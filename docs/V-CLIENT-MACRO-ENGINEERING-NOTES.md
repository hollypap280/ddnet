# V-Client macro engineering notes

These notes describe the current client implementation and are kept beside the code so future maintenance starts from the real call chains rather than assumptions.

## Main files and responsibilities

- `src/game/client/components/controls.h`: macro frame/event structures, playback/recording state, ammo cache, download request lifetime, public macro APIs.
- `src/game/client/components/controls.cpp`: macro file I/O, input sampling, FP-world simulation, live packet playback, coin command events, asynchronous Downloads handling, route rendering.
- `src/game/client/components/menus_settings.cpp`: Macro / Settings UI, local Downloads picker, route-line option and key-reader for `money_drop`.
- `src/game/client/components/game_assists/laser_auto_unfreeze.cpp`: timed-freeze forecast, hard-freeze rejection, bounded search and collision-space preflight.
- `src/engine/http.h`: asynchronous HTTP request contract used by the name-based macro downloader.
- `src/engine/shared/config_variables.h`: persisted client-side macro display settings.

## Recording and playback call chains

1. The ordinary key bind enters the registered `+left`, `+right`, `+jump`, `+hook`, `+fire`, weapon-selection or `money_drop` command in `CControls::OnConsoleInit`.
2. Macro input handlers update the isolated practice input buffer and call `RecordMacroInputSample` for state transitions.
3. `CControls::OnUpdate` refreshes the detached FP world; `SimulateMacroPracticeTick` captures the pre-tick core/ammo/input, applies the input, advances one private DDNet physics tick, and stores the post-tick core/ammo.
4. `SaveMacro` serializes frames and tick-stamped input/event samples. The current frame layout is macro file version 20; do not reorder or append fields to the existing frame structure without a deliberate versioned migration.
5. Live playback calls `SendMacroFrame` and `ApplyMacroInputSampleAtTick`; the outgoing packet is composed later by `SnapInput`. FP playback restores the saved pre-tick state, applies the frame input, then lets the FP world run native physics.
6. `AdvanceMacroEvents` dispatches event types: 0 emoticon, 1 eye emote, 2 `/money drop 1`. Events use the same recorded simulation tick clock as macro input.

## Ammo state

The regular snapshot exposes exact ammunition for the currently active weapon only. `m_aAmmoCountKnown` distinguishes exact observations from pickup hints. At FP-world start the client copies known ammo values into the detached character; every macro frame then records the per-weapon inventory for deterministic replay. Never treat a pickup hint as an exact count.

## Visual settings

`RenderMacroRoute` draws the macro's completed/remaining path and is controlled by `cl_macro_route_line`. `RenderMacroTrajectory` is a separate projectile/laser preview controlled by the `cl_macro_trajectory*` options; do not couple the two toggles.

## Download and local insertion

The online source is `public-macros/<name>.dmacro` on the V-169 branch. `StartMacroDownload` starts an asynchronous `IHttpRequest`; `OnUpdate` validates the macro header and writes it into the user's Downloads directory. The UI then lists `.dmacro` files from `%USERPROFILE%/Downloads` and imports the selected file through the existing macro file validator. The public folder is initially empty; publish a macro file there before expecting a name-based download to succeed.

## Auto-unfreeze guard

The auto-unfreeze forecast rejects DFREEZE/LFREEZE and live/deep-freeze states before expensive candidate search. A normal timed-freeze forecast also checks eight nearby collision probes. If every probe is solid, it drops the pending search and clears the preview rather than spending more search budget on a sealed position.
