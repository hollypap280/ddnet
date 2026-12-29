# V-Client macro, coin, ammo and unfreeze engineering notes

These notes preserve the module map, input ownership and tick call chains so future changes can continue from verified code rather than guessing.

## Module map and call chains

- `src/game/client/components/controls.h`: macro frame/event layouts, recording/playback clocks, ammo observation cache, private FP world state and helper declarations.
- `src/game/client/components/controls.cpp`: `StartMacroPractice` -> `StartMacroRecording` / `PlayMacro` -> `OnUpdate` -> `SimulateMacroPracticeTick`; macro input samples/events; ammo snapshot cache; `ApplyHookAutomation`/AutoTriplefly; public macro download and import.
- `src/game/client/components/menus_settings.cpp`: Macro page, default local folder `Мои макросы`, quick download for `Demo_Controls`, Downloads list and import into the selected folder.
- `src/game/client/prediction/gameworld.h/.cpp`: private-world coin owner/state, `SpawnMacroPracticeCoin` direction-based spawn, map movement, per-tick world update and copy semantics.
- `src/game/client/prediction/entities/projectile.cpp`: grenade-only swept collision with an active FP coin.
- `src/game/client/prediction/entities/character.cpp`: FP-only finite-ammo pickup initialization and shot consumption; real grenade `FireWeapon` creates the aim-directed coin.
- `src/game/client/components/game_assists/laser_auto_unfreeze.cpp`: freeze forecast -> shared per-tick deadline -> dep-freeze escape preflight -> cached/full laser angle search -> verified shot/exit handling.
- `.github/workflows/build.yml`: Windows x64 and x86 V174 artifact labels.
- `.github/workflows/codeql-analysis.yml`: CodeQL analysis enabled for V174.

## Macro clock and continuation

1. `StartMacroRecording` validates the file name and starts a detached FP world through `StartMacroPractice`.
2. `OnUpdate` accumulates source-rate time in integer units and calls `SimulateMacroPracticeTick` once for every due FP physics step. Each step still executes normal DDNet character/world physics at 50 Hz.
3. `RecordMacroInputSample` timestamps input transitions; `RecordMacroEvent` timestamps one-shot actions on the same integer source-tick clock.
4. `AdvanceMacroEvents` replays legacy input-side macro events before the corresponding FP simulation step. Legacy V20 coin-toggle type 2 is ignored in V174; coin creation now follows the recorded grenade `FireWeapon` action and its recorded aim.
5. `ContinueMacroRecording` loads and reconstructs the original macro, then adopts `MacroPracticeRate()` for the newly appended segment. Existing frames and file format V20 are left intact.

## Per-weapon ammunition

Server character snapshots expose the exact ammo count for the weapon selected in that snapshot. The cache therefore records both the current and previous local character snapshots so a weapon that was just switched away from keeps its own exact count. A pickup message is only a provisional hint (standard finite reserve 10); the next snapshot for that weapon supersedes it.

The detached FP world has no authoritative server snapshot. `CCharacter::GiveWeapon` therefore initializes a newly picked-up finite-ammo weapon to 10 in FP instead of leaving prediction's `-1` infinite-ammo sentinel. The pickup message also updates the FP copy immediately. Each weapon keeps its own count: shotgun ammo is never copied from laser ammo or vice versa. Infinite-ammo worlds and a jetpack gun retain the native `-1` behavior.

During firing, `CCharacter::FireWeapon` marks a limited-ammo shot only after it creates its projectile/laser and decrements exactly one round in the detached FP world. Hammer and Ninja are excluded; the ordinary zero-ammo guard prevents another shot. Existing frame inventory arrays serialize pre/post ammo without changing V20.

## Coin: grenade-triggered FP target

The coin is not a `CEntity` and is not written to `CCollision`. Its owner ID, position, previous position, velocity and expiry are stored on `CGameWorld` and copied by `CGameWorld::CopyWorld`. In V174, `CCharacter::FireWeapon` calls `CGameWorld::SpawnMacroPracticeCoin` only after an actual FP grenade projectile is created. The spawn helper normalizes that grenade's aim direction and places the coin ahead of the tee, choosing a clear collision-free point. It does not use the macro's recording origin, movement direction, or a separate coin-toggle event.

Only an FP `WEAPON_GRENADE` whose owner ID matches the coin owner runs the swept relative-motion collision test. On a hit, the coin is consumed and a single standard grenade explosion/sound is emitted at the contact point; the grenade is consumed too. The tee, hook, laser, shotgun, pickups and standing physics do not collide with the coin. A grenade from another local tee cannot trigger it. The coin has a two-second FP-world timeout as a safety cleanup.

Legacy V20 coin-toggle event type 2 is still parsed for file compatibility but is ignored. New recordings need no extra coin event: the normal recorded weapon, fire edge and target vector replay the shot and recreate the coin at the same aim direction.
 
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

## V174: intent-aware laser unfreeze

The laser search keeps the V173 shared 1 ms per-tick deadline, cache, dep-freeze preflight, predicted tee cores, switch/tune-zone handling and real laser angle verification. The post-hit escape check now tests two bounded continuations: neutral input (momentum-only), and the exact currently held direction/jump/hook input with fire and weapon changes removed. The second path is evaluated only when a movement input is already held. Both paths simulate normal tee physics, dragger forces and the same freeze/death hazards; no new direction is invented. The solver only accepts an input variant that safely leaves the original freeze tile and remains safe through the rest of the exit horizon. A small tie-break favors preserving the user's route when both are safe.

The unfreeze preview now renders the same predicted tee path used by the solver as a separate green ribbon. The weapon's bank-shot path keeps its own color and marker; the saved macro movement route keeps its original thin texture and is not restyled by this change. The general landing preview uses the same ribbon width profile as the weapon trajectory, but remains green.

## V174: direction-aware AutoTriplefly

The existing `+auto_triplefly` helper now has a dedicated **Автотрипла** toggle in Game Functions. During flight, `ApplyHookAutomation` looks for a nearby same-team tee using hammer, a recent attack tick, proximity to the driver and the replicated predicted facing angle. If a likely hammer attacker is found, that tee is excluded from the hook target list; the selected third tee must be below the attacker. Without a clear attacker, the helper retains a lower-tee fallback relative to the driver and dummy hooker.

The target must be hookable, within hook length and unobstructed by map collision. The driver is excluded from the ray so the dummy does not deliberately hook the driver instead of the third tee. Hook window duration and recovery gap are continuously derived from the driver's predicted velocity: a downward trajectory shortens the hook window and lengthens the pause; upward motion increases the engagement window. Disabling the helper restores the dummy-copy settings captured when it was enabled.

The attacker heuristic uses public client-side state (hammer slot, recent attack tick, distance and replicated facing). It is a best-effort client prediction, not proof that the server registered a hammer hit; ping and snapshot cadence can affect detection.

## V174: interface and public macro downloads

Game Functions and Macro surfaces keep rounded outlines but use a muted green accent rather than the previous white border. The new AutoTriplefly control is grouped with the other game assists. The Macro Settings coin card explains automatic grenade-triggered spawning; the obsolete manual coin toggle key-reader has been removed. The public macro download URL now points at the V174 branch, and the known-folder UTF-8 Downloads helper from V173 remains in place.

## Zombie mode scope

The V173/V174 repository tree contains no zombie-named client module or source path. No zombie-specific optimization is claimed. If the lag comes from a custom server-side zombie entity, its AI and tick load are outside this client repository; client-only changes here cannot safely rewrite that server code.


## V175: trajectory styling and short FP coin cleanup

- The weapon trajectory ribbon now uses the same layered green/teal palette and dark outline as the tee fall-prediction ribbon. The fall-prediction palette and the saved macro movement-route texture are left unchanged.
- The FP coin is still created only by an actual grenade shot and only the owner's grenade can consume it and trigger the predicted explosion. If the shot does not reach it, its fallback lifetime is now one second, fading during the final quarter-second; the blast itself remains the ordinary short predicted grenade explosion at the collision point.
- Windows workflow artifact labels and client folders are incremented to V-Client version 175 for separate 32-bit and 64-bit builds. Public macro downloads point to the V175 branch.
- No zombie-named module, source file, or pickup exists in the client source tree checked for this version. This change does not claim a zombie-specific optimization; a server-side or custom-map zombie entity would need its own identifiable implementation.


## V184: absolute Downloads listing, nested folders, Fly-to-Triplefly and exact cooldown rewind

- The Windows Downloads directory is an absolute OS path. Its files are enumerated with the UTF-8 filesystem `fs_listdir` API; `IStorage::ListDirectory` is reserved for configured storage path indices and must not be called with `TYPE_ABSOLUTE` (that assertion aborts the client).
- Entering a folder now keeps the folder tree expanded so direct child folders remain visible. Folder navigation preserves the selected macro and multi-selection; the destination folder therefore exposes the move action instead of clearing the source selection before it can be moved. Folder, macro, action and Downloads rows use the rounded outlined panel treatment used by the Controls tab.
- Holding `+fly` first lets the dummy use the existing server-hitbox-aware hammer helper. The Fly phase tracks the dummy's hammer attack tick and confirms the driver's knockback impulse away from the dummy. Only after that confirmation does it stop hammer ownership and enter the existing direction-aware triplefly hook solver. Upward motion gets longer hook windows, sideways flight uses short corrections, and downward motion hooks briefly with a longer gap. Releasing Fly clears helper state and releases any hook packet already sent.
- Macro file version 22 stores the exact `CCharacter::m_ReloadTimer` for both local tees, before and after every physics tick, plus a per-frame validity flag. Rewind and playback restore this timer as well as attack tick, weapon inventory, freeze state and precise physics state. This prevents shots from replaying before weapon cooldown expires, including hammer-hit delays that cannot be reconstructed from attack tick alone. Version 21 files are read with their original frame layout and their recorded cooldowns are marked valid. Version 20 and older files keep their former playback behavior because they did not store cooldown snapshots. When an older macro is continued, the original frames keep that legacy behavior and newly recorded frames include exact cooldown snapshots.
