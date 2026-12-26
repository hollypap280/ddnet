# V-Client macro and FP engineering notes

These notes record the real ownership and call paths so future maintenance can start by tracing the tick pipeline rather than guessing.

## Module map

- `src/game/client/components/controls.h`: macro frame/event structures, recording/playback clocks, per-weapon ammo-observation cache, practice-world ownership and fixed recording-origin state.
- `src/game/client/components/controls.cpp`: macro import/export, input sampling, detached FP simulation, per-frame weapon inventory, tick-stamped coin events, HTTP downloads and Downloads-folder import.
- `src/game/client/components/menus_settings.cpp`: Macro/Settings tabs, default local folder `Мои макросы`, macro list, export and local Downloads picker.
- `src/game/client/prediction/gameworld.h/.cpp`: private-world state, copy semantics, FP tick and coin movement.
- `src/game/client/prediction/entities/character.cpp`: native weapon prediction with FP-only limited-ammo decrement.
- `src/game/client/prediction/entities/projectile.cpp`: grenade-only swept collision against the FP coin.
- `src/game/client/components/game_assists/laser_auto_unfreeze.cpp`: freeze forecast, DFREEZE/LFREEZE checks, bounded dep-freeze flood fill and laser candidate solver.
- `.github/workflows/build.yml`: Windows x64 and x86 V170 artifacts.
- `.github/workflows/codeql-analysis.yml`: CodeQL analysis for the V170 feature branch.

## Macro tick and input flow

1. `CControls::StartMacroRecording` validates the filename and calls `StartMacroPractice` to create the detached FP world.
2. Immediately before recording starts, it saves the FP tee's exact starting position and velocity. This is the origin for every coin event in that take.
3. Existing movement/jump/hook/fire/weapon binds write to the FP input buffer. `RecordMacroInputSample` stores state transitions; `RecordMacroEvent` stores one-shot events such as the coin on the same integer tick clock.
4. `CControls::OnUpdate` advances the integer phase accumulator and calls `SimulateMacroPracticeTick`. That function restores pre-tick state for playback, applies input, advances `CGameWorld::Tick`, then records post-tick core and weapon ammo.
5. `AdvanceMacroEvents` dispatches tick-stamped events. Event type 2 creates a local coin only inside private FP; it never sends a server `/money drop 1` command.
6. Macro format version 20 is unchanged. Coin position/velocity/expiry live on `CGameWorld`; the recorded type-2 event recreates the coin from the take's first position.

## Ammo inventory and consumption

The authoritative client snapshot exposes an exact ammunition count only for the selected weapon. `m_aAmmoCountKnown` retains exact per-weapon counts observed earlier. Therefore a previously observed shotgun count of 3 remains the FP value after the live tee switches to laser. `Sv_WeaponPickup` provides a provisional pickup hint; if neither an exact count nor a pickup hint is known, finite-ammo FP inventory starts at zero rather than inheriting `ResetPrediction()`'s `-1` infinite sentinel. Infinite-ammo worlds and a jetpack gun retain `-1`.

Ordinary prediction is reconciled by live server snapshots. The detached practice world has no such authoritative update, so `CCharacter::FireWeapon` marks only shots that really create a projectile/laser, then decrements one unit. This is gated by `m_IsMacroPracticeWorld`, finite-ammo mode and a positive reserve. Hammer/Ninja are excluded; the native zero-ammo guard prevents another shot. The existing frame pre/post ammo arrays already record the inventory, so no serialized layout or file version changes.

## Coin: separate grenade-only surface

The coin is not a `CEntity` and is not written to `CCollision`. Its position, velocity and expiry are stored on `CGameWorld` and copied by `CGameWorld::CopyWorld`. Only an FP-world tick advances its map-bounce motion. Character movement, standing, hook, laser, shotgun and pickup queries ignore it. Only an FP `WEAPON_GRENADE` runs a swept moving-circle test; a hit reflects the grenade direction at the contact normal and resumes its trajectory. The collision radius is independent of map tiles and character physics.

The coin always spawns at the take's original recording position even if the tee has moved by the time the event occurs. Loaded/continued takes recover that origin from the first frame's pre-tick state. The coin expires after four seconds of FP world time or when FP stops.

## Downloads and local macro folders

The Macro page creates/selects `macros/Мои макросы` by default. Inserted Downloads are imported into the currently selected local folder. The name-based online catalog resolves `public-macros/<name>.dmacro` against the V170 branch. The directory currently contains only a README; real, redistributable `.dmacro` files must be added before name-based downloads will succeed.

Downloads are saved under `%USERPROFILE%/Downloads` (or `$HOME/Downloads` outside Windows). The picker lists `.dmacro` files from that directory. `ImportMacroFromDownloads` opens the absolute path via `IStorage::TYPE_SAVE_OR_ABSOLUTE`, validates the macro header/version/frame count and imports through the existing macro validator. The Download/Insert panel is the final block at the bottom of the Macro page.

## Auto-unfreeze and dep-freeze

`ApplyLaserUnfreezeInput` forecasts the freeze position before invoking the angle/path solver. The old fixed eight-point ring at 48 pixels could incorrectly classify a partly open area as sealed. The replacement examines a bounded 17×17 tile window with `CCollision::TestBox` and the real 28×28 tee size, then flood-fills passable neighbours. Reaching the window edge means "potentially escapable"; ambiguous and out-of-map starts also stay open so the shortcut cannot falsely reject a viable route. Only a fully enclosed region is called dep-freeze and skips the expensive search.

The cached result is keyed by collision grid, start tile, team, map dimensions and switch-state hash. The preflight is bounded to 289 tile-box probes and reused while those inputs remain unchanged. DFREEZE/LFREEZE plus deep/live freeze checks remain separate hard guards. V167's map-specific precision profile is restored: extended verification is used on ZenBlock, while other maps retain the faster baseline.
