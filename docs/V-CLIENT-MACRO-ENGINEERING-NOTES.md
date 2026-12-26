# V-Client 173 engineering notes

These notes record the code ownership and call paths introduced or adjusted in V173. Read them before continuing work on macros, client prediction, or the game-functions UI.

## Module map and call paths

- `src/game/client/components/controls.h/.cpp`: owns the local `Macros` root, migration from legacy `macros`, macro downloads/import, integer-tick recording/playback, coin arm/cancel events and landing-prediction cache.
- `src/game/client/prediction/gameworld.h/.cpp`: stores the private-world coin's armed/active state, owner, physics and copy semantics.
- `src/game/client/prediction/entities/character.cpp`: launches the armed coin only after a successful limited-ammo shot; retains per-weapon finite-ammo accounting.
- `src/game/client/prediction/entities/projectile.cpp`: only the owner's grenade can detonate the thrown coin. Tee contact is ignored.
- `src/game/client/gameclient.cpp` + `src/game/client/components/effects.cpp/.h`: detect spawn events matching an active client with clan `Zombie` and reduce only that spawn burst from 32 particles to 4.
- `src/game/client/components/menus_settings.cpp`: toggles for landing prediction and reduced zombie transformation particles under **Игровые функции**.
- `src/game/client/components/menus.cpp`: smaller button height, quieter active state and slightly lighter menu-button type scale.
- `data/languages/index.txt`: Russian is the only downloadable translation; English remains the built-in default. Other `data/languages/*.txt` resources were removed from the package.
- `.github/workflows/build.yml` and `.github/workflows/codeql-analysis.yml`: V173 Windows x64/x86 artifact labels and CodeQL branch coverage.

## Local macro library

All local macro data now lives under the save-storage root `Macros`. The default folder remains `Macros/Мои макросы`; root macros, named subfolders, pin metadata, route metadata and broken-file archives are all stored below `Macros`.

On the first client update, `CControls::EnsureMacroStorage` creates the new root and migrates the legacy lowercase `macros` tree on case-sensitive file systems. It moves files without changing their names, so `.dmacro`, `.pin`, `.route` and folder metadata are retained. Windows filesystems are case-insensitive, so the two spellings already identify the same directory; the migration deliberately skips a recursive self-move there. Macro list/folder operations and Save/Import also call the migration guard.

The public download URL points to this V173 branch. Downloads still go to Windows `Downloads`; **Всунуть макрос** imports the downloaded binary or validated `VORT-MACRO-TEXT 1` sample into the selected `Macros` folder. The sample `Demo_Controls` is a generic input-only check, not a map-specific speedrun.

## Per-weapon ammo

The server snapshot contains exact ammo for the selected weapon. At FP startup the cache reads both the current and previous local character snapshots, keeping the count for a weapon that was just switched away from. A pickup message supplies a provisional finite reserve; the next exact snapshot supersedes it.

The detached world receives no server ammo snapshots. FP pickup initializes a finite weapon to the normal reserve rather than a `-1` infinite sentinel. Each weapon retains its own amount. In `CCharacter::FireWeapon`, only successfully created gun/shotgun/grenade/laser shots consume one finite FP round; hammer and ninja are excluded and infinite-ammo worlds remain unlimited. V20 macro serialization is unchanged.

## Delayed coin throw

The coin key no longer spawns a coin immediately. Press once to arm the next weapon shot; press again while armed or while a coin is active to cancel/remove it. Both actions are recorded on the macro integer-tick event clock.

When the owning FP tee successfully fires a limited-ammo projectile or laser, `CCharacter::FireWeapon` launches the coin from just outside the tee radius along the shot's normalized aim direction, adding a small amount of tee velocity. The coin is not a tee-collidable entity. It uses the private world's gravity and map collision/bounce. The launch tick sets a five-physics-tick grace period before any grenade can detonate it, preventing the grenade that launched the coin from immediately hitting it. After that, the existing swept grenade/coin test remains owner-only; only the owner's grenade consumes it and causes the blast.

## Landing prediction

`CControls::OnUpdate` calls `UpdateLandingPrediction`. Results are cached by world tick, horizontal input, origin and velocity. A copied `CCharacterCore` is simulated for up to 80 physics ticks in the current predicted world (or detached FP world), with the real world-core character pointer temporarily replaced and restored after each forecast. The neutral prediction always runs; a second forecast runs only when left/right is currently held. Paths store at most 64 points, sampled every other physics tick. A directional path is drawn only after the simulated tee has actually left the ground; a tee remaining on a long platform does not get a fake future landing point. The forecast horizon is 120 physics ticks, and the predicted endpoint is shown only if the copied character actually lands within that horizon. Rendering happens behind the players and does not simulate physics.

The calculation deliberately leaves the actual character, world entities and macro data untouched. It uses the current tune/core snapshot and static positions for other players; it is an estimate, not a server guarantee. It is cached per tick to avoid a per-render-frame physics loop.

## Zombie transformation effect optimization

F-DDrace marks transformed players with the clan `Zombie` and emits a standard spawn event. In the client spawn-event handler, V173 matches the event position to the snapped position of an active player whose clan is exactly `Zombie`. When `cl_zombie_low_effects` is enabled, only that matched spawn effect is reduced to four particles; the sound and normal spawn effects remain. Ordinary player spawns are unchanged. The F-DDrace self-kill/world message used as a zombie transformation marker also skips the ordinary full prediction-reset and hook-release path; real death messages retain the native reset.

This only optimizes a client-side particle burst. A server-side freeze applied by the game mode, or lag caused by server/plugin processing, is outside the client's control and is not removed by this visual setting.

## UI

Menu buttons are slightly shorter and their active background is softer. The default font family and localization layout remain unchanged; only the menu button text scale is reduced a little. New controls are placed on the existing **Игровые функции** page rather than creating a separate settings tab.
