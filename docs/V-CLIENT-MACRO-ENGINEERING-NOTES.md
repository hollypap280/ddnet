# V-Client macro, coin, ammo and unfreeze engineering notes

These notes preserve the module map, input ownership and tick call chains so future changes can continue from verified code rather than guessing.

## Module map and call chains

- `src/game/client/components/controls.h`: macro frame/event layouts, recording/playback clocks, ammo observation cache, private FP world state and helper declarations.
- `src/game/client/components/controls.cpp`: `StartMacroPractice` -> `StartMacroRecording` / `PlayMacro` -> `OnUpdate` -> `SimulateMacroPracticeTick`; macro input samples/events; ammo snapshot cache; coin toggle; public macro download and import.
- `src/game/client/components/menus_settings.cpp`: Macro page, default local folder `Мои макросы`, quick download for `Demo_Controls`, Downloads list and import into the selected folder.
- `src/game/client/prediction/gameworld.h/.cpp`: private-world coin owner/state, map movement, per-tick world update and copy semantics.
- `src/game/client/prediction/entities/projectile.cpp`: grenade-only swept collision with an active FP coin.
- `src/game/client/prediction/entities/character.cpp`: FP-only finite-ammo pickup initialization and shot consumption.
- `src/game/client/components/game_assists/laser_auto_unfreeze.cpp`: freeze forecast -> shared per-tick deadline -> dep-freeze escape preflight -> cached/full laser angle search -> verified shot/exit handling.
- `.github/workflows/build.yml`: Windows x64 and x86 V173 artifact labels.
- `.github/workflows/codeql-analysis.yml`: CodeQL analysis enabled for V173.

## Macro clock and continuation

1. `StartMacroRecording` validates the file name and starts a detached FP world through `StartMacroPractice`.
2. `OnUpdate` accumulates source-rate time in integer units and calls `SimulateMacroPracticeTick` once for every due FP physics step. Each step still executes normal DDNet character/world physics at 50 Hz.
3. `RecordMacroInputSample` timestamps input transitions; `RecordMacroEvent` timestamps one-shot actions on the same integer source-tick clock.
4. `AdvanceMacroEvents` replays event types before the corresponding FP simulation step. Coin value 1 means throw; value 0 means remove.
5. `ContinueMacroRecording` loads and reconstructs the original macro, then adopts `MacroPracticeRate()` for the newly appended segment. Existing frames and file format V20 are left intact.

## Per-weapon ammunition

Server character snapshots expose the exact ammo count for the weapon selected in that snapshot. The cache therefore records both the current and previous local character snapshots so a weapon that was just switched away from keeps its own exact count. A pickup message is only a provisional hint (standard finite reserve 10); the next snapshot for that weapon supersedes it.

The detached FP world has no authoritative server snapshot. `CCharacter::GiveWeapon` therefore initializes a newly picked-up finite-ammo weapon to 10 in FP instead of leaving prediction's `-1` infinite-ammo sentinel. The pickup message also updates the FP copy immediately. Each weapon keeps its own count: shotgun ammo is never copied from laser ammo or vice versa. Infinite-ammo worlds and a jetpack gun retain the native `-1` behavior.

During firing, `CCharacter::FireWeapon` marks a limited-ammo shot only after it creates its projectile/laser and decrements exactly one round in the detached FP world. Hammer and Ninja are excluded; the ordinary zero-ammo guard prevents another shot. Existing frame inventory arrays serialize pre/post ammo without changing V20.

## Coin: grenade-triggered FP target

The coin is not a `CEntity` and is not written to `CCollision`. Its owner ID, position, velocity and expiry are stored on `CGameWorld` and copied by `CGameWorld::CopyWorld`. A coin event throws it beside the current FP tee with a small sideways/upward impulse. Pressing the same bind again disables it; both actions are stored as tick-stamped macro events.

Only an FP `WEAPON_GRENADE` whose owner ID matches the coin owner runs the swept relative-motion collision test. On a hit, the coin is consumed and a grenade-style explosion is created at the impact point; the grenade is consumed too. The tee, hook, laser, shotgun, pickups and standing physics do not collide with the coin. In particular, tee contact never detonates it, and a grenade from another local tee cannot trigger it.

The coin expires after four seconds of FP world time or when FP stops. It can be cleared with the same coin bind before expiry.

## Public macro downloads

The public catalog now contains `public-macros/Demo_Controls.dmacro`, a short input-only sample in the readable `VORT-MACRO-TEXT 1` source format. The format starts with a rate and map header; each following frame has seven bounded integer fields: direction, jump, hook, fire, target X, target Y and wanted weapon.

The download button saves the catalog file under Windows `Downloads`. The **Всунуть макрос** importer recognizes this text format, validates its fields and converts it with the same canonical V20 `SaveMacro` writer used by native binary recordings. Existing binary `.dmacro` versions 9–20 remain supported. The sample has no map coordinates and is a basic playback/import check, not a ZenBlock route or speedrun.

## Auto-unfreeze and dep-freeze

V167's known-good laser search profile remains: extended route verification on ZenBlock, faster baseline profile on other maps. The hard guards for DFREEZE/LFREEZE, deep freeze, live freeze and unavailable laser behavior remain separate from ordinary timed freeze planning.

The dep-freeze shortcut uses a bounded 17x17 tile window and the real 28x28 tee collision box. It checks passable tile centers and sweeps the full box between candidate neighboring centers; diagonal corner cuts are rejected. If the tee is too far from the center of its current cell or its actual box does not fit, the probe fails open and lets the regular solver decide. The cache key includes the collision object plus its layer-data pointers, highest switch number, tile, sub-tile start offset, team, map dimensions and switch-state hash. This prevents a dep-freeze result from a previous map being reused after the same collision object is populated with a different map.

The flood fill and edge sweeps share the laser solver's per-tick CPU deadline. When the deadline is reached, the preflight returns "potentially open" rather than blocking the game tick or falsely declaring dep-freeze; the main solver then follows its normal budget/defer path. This keeps the quick test bounded and conservative.

## Windows UTF-8 paths and Downloads

The macro Downloads path must not be assembled from `getenv("USERPROFILE")` on Windows. The Windows environment can return account-path bytes in the active ANSI code page, while the DDNet filesystem API treats every `char *` path as UTF-8. Passing that string to `fs_makedir` reaches the strict `MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, ...)` conversion in `windows_utf8_to_wide` and triggers the Windows assertion on profiles with non-ASCII characters.

V173 adds `fs_downloads_path` to the base filesystem API. On Windows it resolves `FOLDERID_Downloads` with `SHGetKnownFolderPath` and then explicitly converts UTF-16 to UTF-8 through `windows_wide_to_utf8`. The client macro downloader calls that API instead of reading environment variables. On Unix it uses the UTF-8-validated `HOME` path. The assertion remains enabled; invalid UTF-8 is not silently accepted.

## Trajectory preview and landing forecast

Weapon path preview still uses the normal DDNet projectile and laser entities inside a detached world, but V173 adapts full-world preview rate to the entity count from the last clone: at most 5 Hz normally, 3 Hz above 120 entities and 2 Hz above 300 entities. Idle heartbeats are reduced to 2 Hz, 1 Hz and 0.5 Hz respectively. The entity-child bookkeeping vector and drawing buffers retain capacity between frames to reduce allocation churn on dense maps.

The separate fall forecast uses a copied `CCharacterCore` with the map collision and tuning only. It clears the copied hook before simulation and never reads other live characters, dragger entities or player-attachment state. Input is restricted to direction/jump and it predicts up to 180 game ticks. A green ribbon shows the predicted path and the final marker shows the predicted landing; if the 180-tick horizon ends before a landing, the endpoint is shown as provisional. The forecast refreshes at a bounded cadence, and stops while frozen, hooked or already on the ground. Tune-zone parameters are refreshed as the predicted tee crosses tile boundaries, respecting `m_UseTuneZones` and any explicit per-character tune-zone override. Teleporters, switch triggers and other players are intentionally not simulated by this lightweight overlay, so it is a fall guide rather than a replacement for the full world simulator.

The main Macro page now uses outlined rows for actions, folders, macro files and downloaded files. The Macro Settings page groups playback, weapon/fall forecast, FP behavior, sensitivity and coin binds into outlined rounded panels matching the Controls tab. Game Functions rows now use the same translucent outline language.
