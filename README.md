# Trinity — Crimson Desert (PE 1.0.0.3850 port)

Trinity is an in-game DirectX 12 mod menu for **Crimson Desert**, originally created by **XeTrinityz**, with vTweak maintenance by **ReXooGen / Lian**. This repository is a community port of Lian's [Trinity v1.4.3](https://github.com/ReXooGen/Trinity) to the current game build, **PE 1.0.0.3850**, with a few extra features. All credit for the original mod and the earlier work goes to the authors listed under [Credits](#credits--acknowledgments).

Only the current game build is supported. Ports to earlier builds are kept as git tags (`pe3576`, `pe3663`, `pe3663-2`, `pe3840`); upstream releases are tagged `v1.x`.

> **Single-player use only.** Do not use this project in online or anti-cheat-protected modes. This community project is not affiliated with or endorsed by Pearl Abyss.

---

## PE 1.0.0.3850 update

The source in this repository targets **PE 1.0.0.3850**; the menu shows **Game PE 3850 (Supported)**.

> **Download:** get the 3850 binaries from the [`v1.4.3-pe3850` release](https://github.com/Minhpd87/cd-mod-update-check/releases/tag/v1.4.3-pe3850).

All 92 signatures still matched on 3850; the data-table globals moved by `-0x80`. The rest of this update is fixes and new inventory options.

### Fixes and changes

| Area | Problem | Fix |
| :--- | :--- | :--- |
| **Slot Size** | Turning it off could cut a storage (bag, housing chests) below the items it holds; the game then refuses new items there, so quest pick-ups such as food or fish could vanish | Off returns each storage to its normal size (default + bought expansions) but never below its contents, rounded up to 10 (349 items -> 350). While Slot Size is off, any storage loaded over-full is lifted to fit automatically |
| **Slot Size** | 700 could shrink a storage the game itself makes larger (a fully upgraded Private Storage holds 1000) | On: every storage gets the larger of the Slot Size value, its own game size and its contents |
| **Slot Size** | After a reload the raised limits were read back as "normal", and expansions from one character leaked into another | The game's vanilla limits are stored once in `Trinity_SlotExpand.ini`; expansions are read from the loaded save; values Trinity set itself are never recorded |
| **Bag rows** | Add Item, Free Crafting and Tidy stopped at the bag's allocated rows (300) even with a 700 cap | They grow the row list with the game's own routine, in steps of 100, exactly as a pick-up does |
| **Add Item / Free Crafting** | Large adds made one oversized stack, which the inventory screen counts as many slots | Adds are split into normal-size stacks (partial stacks are filled first) |
| **Infinite Spirit** | Spirit drained on skill use | Covers the spirit stat used on 3850 (type 26) |
| **No Bounty** | Wanted table name read wrongly | Fixed name lookup |
| **Add Item** | The old fallback add path reported success without anything reaching the bag | Disabled; a failed add now says so |

### New options (Inventory tab)

- **Tidy Oversized Stacks** — splits stacks above the game's normal size into normal stacks, with progress, the item list in the description and a red warning when it cannot finish.
- **Money In One Slot** — copper stays in one slot of any size; does not conflict with Max Stack Size.

### Tested in game on 3850

God Mode, Infinite Stamina, Infinite Spirit, Add Item (stack split, bag row growth), No Bounty, Slot Size on / off, Tidy Oversized Stacks. The other features use the same code and signatures as the 3840 build but have not been re-checked on 3850.

---

## PE 1.0.0.3840 port (carried forward)

### What the game update changed

| Change in the game | What Trinity does now |
| :--- | :--- |
| Data-table lookups are inlined, each table has its own getter, and tables can stream their records | Tables are indexed through the getters and the loader's table names. Layout: row count `+0x20`, rows `+0x18`, stride `0x30`, row key `+0x08`, record pointer `+0x20` |
| Record fields moved in several tables | Offsets re-derived (for example, bag table default slots `+0x0E`, maximum `+0x12`; crafting-requirement vectors moved by `-8`) |
| Per-thread "realm" bytes moved from `0x1EB` / `0x1FE` to `0x1FB` / `0x20E` | Updated |
| Many functions recompiled | Signatures and struct offsets re-derived for player, inventory, crafting, travel, dye, weather and frame timing |

### Fixes

| Problem on 3840 | Cause | Fix |
| :--- | :--- | :--- |
| **Fast travel** list and travel broke | The scene record and its lookup changed | New lookup and record layout |
| **No Fall Damage** did nothing | A fall is now reported with different damage-source arguments | New rule for fall hits; enemy hits are not affected |
| **Add Item** was refused | The game now commits items per storage bucket | Ported to the per-bucket commit |
| **Trust Multiplier** did nothing | One of the two trust setters now keeps its values in different registers | Second hook layout added for that setter; gains survive save and reload |
| **Edit Equipment** stayed on "waiting for your equipment" | The character key is no longer at the start of the character record | Read the key from the table row |
| **Free Crafting** did not top up materials | Crafting-requirement offsets moved | Updated offsets |
| **Slot Size** showed 240 after a game restart until the save was reloaded | The limit was raised only after your character existed, which is after the save had already built the bag. It was also put back to 240 whenever no character was loaded | A background task raises the bag table as soon as it is loaded, before the world loads; it is restored only when you turn Slot Size off |

### Tested in game on 3840

God Mode, Easy Parry / Evade, Infinite Stamina, No Fall Damage, One-Hit Kill, fast travel, Game Speed and weather, Instant Greet, Trust Multiplier, No Bounty, Add Item, Free Crafting, Infinite Items, Infinite Quick-Use, Infinite Ammo, Slot Size 700, money with the top-right HUD, Edit Equipment (kept after reload) and dye.

Features not in this list have not been checked on 3840.

### Known limitations

- **A gem removed with Trinity's editor keeps its ability** (for example an Abyss Gear sword skill) until you **reload the save**. Extracting the gem with the **game's own menu** removes the ability immediately. Why: the game takes the old item's effects off the character before applying the new ones, while Trinity only rewrites the socket data. Calling the game's routine for this from Trinity's thread faults, because it needs data that exists only on the game's server threads, so it is not included.
- **Slot Size:** do not load a save in the first 20 seconds or so after starting the game, or the bag may show the old limit until you reload.
- **Slot Size:** bag expansions appear to be shared between saves by the game, so turning Slot Size off on one save and loading another can show the first save's size until Slot Size is switched on and off once there.
- Some item icons in the menu are missing.
- Money: the top-right HUD total updates after one buy or sell (also after a game start or a core reload).
- Free Crafting: the Kuku Pot tree's "+" badge does not refresh (cosmetic only).

---

## Port features (added for PE 1.0.0.3663, carried forward)

**Game update support**
- Re-derived signatures and struct layouts for PE 1.0.0.3576 and then PE 1.0.0.3663 (ItemDef layout shift, holder validation, dye-clear signature, storage tables).
- Fixed an overlay freeze at UI scale 1.2: the font atlas exceeded the 16384 px texture limit.

**Hot-reload loader**
- Trinity is now split into a small permanent loader (`Trinity.asi`) and the mod itself (`Trinity_core.dll`). If `Trinity_core.dll` is replaced while the game is running, the loader unloads the old core and loads the new one within about 30 seconds, so the game doesn't need a restart. Save before replacing it.

**New and reworked features**
- **Free Crafting**: crafting at stations and in the Kuku Pot upgrade tree no longer needs owned materials. Missing materials are lent for at least **10 crafts** and reclaimed when you leave the station. The Kuku tree's "+" badge does not refresh (cosmetic only).
- **Infinite Quick-Use Items**: items used from the quick-use bar are not used up. Other copies in the inventory are unaffected.
- **Infinite Items**: using or discarding a stackable item never lowers its count. Money and non-stackable gear are excluded.
- **Infinite Ammo**: whatever is in the equipped ammo slot (normal, poison or explosive arrows, bullets) is not used up.
- **Infinite underwater breath**: part of **Infinite Stamina**.
- **Trust Multiplier**: the multiplier is persistent and applies to the client and server copies, so it survives save and reload. **Instant Greet** is included.
- **Add Item**: items now also reach the crafting copy of the inventory, so they can be used as materials right away.
- **Money**: menu presets. The top-right HUD total follows changes after one buy or sell in a shop (the HUD keeps its own total).
- **Slot Size**: sizes up to 700, applied from game start. Turning it off restores the bag expansions you bought.
- **Teleport to waypoint**: accounts for the floating world origin.

---

## Screenshots & In-Game Previews

| Player Menu | Travel & Destination Teleport |
| :---: | :---: |
| ![Player Menu](images/image.png) | ![Travel Menu](images/image2.png) |

| Inventory & Max Stack Size | World & Game Speed Control |
| :---: | :---: |
| ![Inventory Menu](images/image3.png) | ![World Menu](images/image4.png) |

| System Settings & Themes | Equipment Enhancer & Sockets |
| :---: | :---: |
| ![System Menu](images/image5.png) | ![Edit Equipment](images/image6.png) |

| Unlimited Custom Bookmarks | Storage Filters & Item Editor |
| :---: | :---: |
| ![Saved Locations](images/image7.png) | ![Storage Editor](images/image8.png) |

---

## Upstream release notes (ReXooGen / Lian)

The notes below are from the upstream project and describe the builds they target.

### v1.4.3 — November 1, 2026

TU 2.04.02 (PE 1.0.0.3446) compatibility, built on **lucasfelipe24**'s PR #2 re-derivations and validated live in game (sessions of Oct 31, game EXE 3446):

- **Fixed: equipment dye not rendering** — the render-component validator required a part map at `resource+0x78`, which the update turned into a float pair in the very client replica the editor resolves. The context chain is now the discriminator; dye applies instantly on equipment and mounts again.
- **Fixed: equipment edits reporting "incomplete"** despite visibly applying — the sync now accepts the edit once both realm components verify (the holder-scan requirement could never complete on 3446 because transaction epochs churn constantly).
- **Fixed: Slot Size showing the old denominator** — the storage UI renders `used / _defaultSlotCount`; the default column is now raised together with the max column and the bucket caps (all 18 buckets verified at 700 in memory).
- **Fixed: Game Speed silently inert** — the engine moved its frame-time struct (`appMgr+0x68`, delta `+0x6C`, scaled `+0x68`); offsets re-derived from the engine's own body behind the installed hook.
- **Fixed: crash when changing graphics options** (frame generation toggle, resolution) — the overlay now releases its swapchain references before the game recreates the chain (ported from patoangolano's fork; commit `6d81c98`).
- **Fixed: Trust Multiplier** — the first trust gain of every relationship passed unscaled through the seeding branch, and the menu wrongly claimed the feature was unavailable on 2.04 (the SetNpc/SetPet hooks are gone, but the component poll works). Baselines now snapshot on enable and the poll runs at 120 ms.
- **Fixed: a silent tick kill** — all inventory upkeep shared one SEH frame, so a recurring fault in the tracker/repair stages stopped Stack Size and Slot Size application entirely. Each feature now runs in its own frame.
- **Known limitation**: Add Item creates the item client-side, but the server-realm write is still skipped on 3446, so the item is wiped by the next server reconcile (character switch, save/load). The native create path is identified and queued as the next work item.

*Charting the Unknown* note: the DLC's ship health and diving-breath gauges are moddable through the same stat-array machinery already in place (breath is a stat entry like stamina/spirit; ships follow the mount-actor precedent). Both are planned features, not yet shipped.

Latest verified local build: **`Oct 31 2026 23:54:41`** (also 23:37/23:32 line), live-validated in game. The release zip is regenerated by `Build_Trinity.ps1` on every build.

### v1.4.1 — September 16, 2026

- **Material and condition controls now apply**: changing either control queues a dye retouch after a **350 ms debounce**. Single-zone and **All zones** edits preserve each dyed zone's own color; changing material leaves its condition intact, and vice versa. Material **0** uses the natural-material sentinel (`0xFFFF`) instead of template 1.
- **Named Dye Profiles**: save, preview, apply, rename, overwrite, and delete appearances, including all 12 zones, material, condition, and natural zones. Profiles are compatible with the same equipment type, game revision, and player/mount mode.
- **Equipment edit scheduling**: refinement and Abyss Gear edits use identity-stamped requests. Holder scans resume in bounded slices, unchanged readbacks no longer force repeated UI rebuilds, and equipment-profile disk writes run on a value-only worker.
- **Reload-aware stats**: player/mount stat discovery follows the current native array and count, including distinct client copies, rather than assuming a fixed 64-entry array.
- **Mount dye visuals**: resolve the mount's own client equipment and apply one channel per visit. Status distinguishes a requested visual refresh from a data-only result.
- **Optional performance diagnostics**: **SYSTEM → Performance Diagnostics**, default **OFF** (`perfLogging=0`).
- **Overlay synchronization**: four submission slots fence allocator/upload reuse independently of the swapchain's back-buffer index.

Latest verified local build: **`Sep 16 2026 22:27:27`**, SHA-256 `54D518FB2C26C1ACCCFF3421DC20C123E27049B90F8D98B545E9513B29A92772`, MD5 `4BB83BE9C2E1594B0B565E706E7209E2`. All **10 CTest suites** passed for that build — adds `TrinityDyeEditorTests` and `TrinityCharacterIdentityTests` for the Dye Equipment NPC-misidentification fix (native character identity via `owner+68 → sub+20 → status+30 → characterinfo` exact-key lookup, snapshot-item locking, `SlotInfo::SameTarget`). These are local checks; in-game retest for the new artifact is still pending. See the [material fix report](2026-09-16_fix-dye-material-report.md).

### Earlier upstream releases

#### v1.3.2

- **New Combat Feature: Easy Parry (Just Guard)**:
   - Added guard-timing assistance; the current build uses the native just-window evaluator and damage-assist branches.
- **New Combat Feature: Easy Evade (Just Evade)**:
   - Added evade-timing assistance while the matching input is active/recent.
- **New Feature: No Bounty (Crime & Bounty Neutralizer)**:
   - Added wanted-state and bounty-price overrides. Current No Bounty uses the wanted-state evaluator and `WantedInfo` handling; the misidentified register-crime-event hook is disabled.
  - Preserves full vanilla combat behavior and mortality so NPCs and enemies can still be fought and defeated normally.

- **Universal Table Resolver for TU 2.00.01 (PE rev >= 2625)**:
  - Modernized scanner to detect `sub rsp, 50h` table prologue structures and opcode-relative table globals (`WantedInfo`, `tribeinfo`, `iteminfo`, etc.).
  - Added continuous per-frame upkeep so mod overrides seamlessly persist across fast travel and zone transitions.

---

#### v1.3.1

- **Critical CTD Fixes & Engine Hardening**:
  - **Fixed NPC Greeting / Interaction Crash (`Trinity.asi+0x19160`)**: Completely replaced inline code patches with SEH-guarded MinHook trampolines and robust pointer validation for quest and transient NPC records.
  - **Weapon Swapping Race Investigation (`CrimsonDesert.exe+0x121F192`)**: Separated gameplay mutation from rendering work. Current refinement/socket writes are queued, while UI reads use owned snapshots and fresh target validation at enqueue/apply.
  - **Character Switching Stability**: Improved character routing and guarded access; current reload handling additionally verifies native ownership and current-world membership.
- **Smart Equipped Gear Protection**:
  - Equipping weapons, armor, or accessories no longer falsely registers them as "Sold / Discarded" in the *Restore Lost & Sold Items* menu.
  - Automatically filters actively equipped gear on Kliff, Damiane, and Oongka from the buyback list.
- **Live Self-Healing Item Icons & Side-Panel Tooltips**:
  - Automatically queries the engine's live item definition tables (`IconForTypeId`) to heal corrupted or truncated icon strings from disk history, restoring full high-resolution artwork for all equipment and quest items.
  - Side-panel tooltip preview cards now render reliably for every selected item.
- **Proportional Trust Multiplier Scaling**:
  - Added gain scaling for gifting/feeding. The current UI offers 1.0x–25.0x and the setter implementation clamps the resulting trust value to 0–100.
- **Native Engine Game Speed Scaling (`hkFrameTimerUpdate`)**:
  - Replaced legacy fixed-timestep overrides with native engine frame timer scaling.

---

#### v1.3.0

- **Crimson Desert TU 2.00.00 – 2.00.01 Full Support**:
  - Updated memory offsets, structures, and function signatures matching the major Title Update 2.00 overhaul.
  - Re-anchored item reflection tables (`iteminfo`, `ItemGroupInfo`, `stringinfo`, `Inventory`, and `TrItemValue` constructor) for seamless Add Item spawning.
- **Expanded Multi-Language Support**:
  - Added full native translations for: **English**, **German (Deutsch)**, **Spanish (Español)**, **French (Français)**, **Indonesian (Bahasa Indonesia)**, **Japanese (日本語)**, **Korean (한국어)**, **Portuguese - Brazil (Português - Brasil)**, **Russian (Русский)**, and **Simplified Chinese (简体中文)**.
- **Enhanced Character Resolution**:
  - Introduced multi-anchor character-manager verification; the current source uses nine anchors plus runtime ownership checks.

---

#### v1.2.4

- **Smart Lost & Sold Items Tracker (Buyback & Recycle Bin)**:
   - Added differential quantity tracking with equipped-item checks; detected losses are labeled Sold / Discarded, without capturing the exact native transaction cause.
  - One-click restoration per item or bulk `>> Restore All Lost & Sold Items <<`.
  - Persistent disk storage (`Trinity_LostItems.txt`) so your buyback history persists across game sessions.
- **Quest & Special Item Catalog Archive**:
  - Dedicated searchable archive for 50+ Bounty Notices, Lore Documents, Recipes, Quest Keys, Relics, and Unique Gear.
- **Legacy Layout Support**: Added version-dependent inventory slot strides. Current TU 2.02 equipment tables use a separate, validated `0xD0` layout.
- **Runtime Binary Fingerprinting**: Live in-memory machine code scanner to accurately identify and display active Title Updates (e.g. `TU 1.18.02 (Active)`).
- **Cross-Slot Controller Free Flight**: Polling across controller slots 0 through 3 for robust multi-controller and PS5 pad support.
- **Dedicated Submenus**: Integrated **Money & Currency**, **Abyss Items & Artifacts**, and **Restore Items** submenus.
- **Memory Access Hardening**: Added guarded reads/writes. Current validation also checks native class identity, owner backlinks, allocation layout, and transaction state; SEH alone cannot establish that a pointer is the right target.

---

#### v1.2.3

- **Infinite Mount Stamina TU 1.18+ Fix**: Restored full infinite stamina support for horses, mounts, and dragons while galloping and sprinting.
- **Continuous Stamina & Spirit Auto-Refresh**: Refined stat commit interception so any consumed player or mount stamina and spirit instantly refreshes back to 100% full capacity in real-time.
- **Elemental Gauge Handling**: Separated heat/frost accumulation from vitals. Current code treats **48/49 as heat/frost**, not stamina; older ID lists must not be used as universal stat mappings.
- **Native Weather & Environment Controls**: Added time of day and weather modifiers under the **WORLD** tab.
- **Protagonist Scanning Stability**: Hardened `TickResolveSelf` vital chain validation to eliminate access violation crashes in crowded NPC areas.

---

## Features

- **Player & Combat**: God Mode, Infinite Stamina, Infinite Spirit, Easy Parry (Just Guard), Easy Evade (Just Evade), Super Jump, Super Run, Free Flight, One-Hit Kill, No Fall Damage, Damage Multipliers, and Trust Multipliers.
- **Travel**: 
  - One-Click **Teleport to Map Marker**.
  - Fast Travel database grouped by region and POI type (fast-travel nodes, chests, ores, shops, dungeons).
- **Inventory & Bounty**:
   - **No Bounty**: Wanted-state and bounty-price overrides.
  - Live Inventory Editor with storage & category filters, full-text search, and Set All quantities.
   - Searchable Add Item catalog for equipment, consumables, and special items. Catalog visibility does not establish that every spawned item supports every native game operation.
  - Smart Lost & Sold Items Tracker (Recycle Bin / Buyback) with one-click restore.
  - Max Bag Space & Max Stack Size overrides.
- **Equipment & Customization**:
   - RGB dye, material/condition retouch, player/mount targets, and named Dye Profiles.
   - Queued Abyss Gear socket edits and refinement changes, with client/server synchronization results.
- **World & System**:
  - Time of day, weather, and game speed scaling.
   - Keyboard and controller navigation, including XInput and native supported PlayStation controllers, with custom keybinds. Mouse-look remains available to the game.
  - Clean DirectX 12 Dear ImGui overlay with decoded `.paz` item icons.
   - DX12 swapchain wrapping intended to composite before Frame Generation, with fenced submission/upload reuse. Compatibility depends on the rendering setup.

---

## Installation

1. Install a compatible **ASI Loader** for Crimson Desert (e.g. `dinput8.dll` or `winmm.dll`).
2. Copy **both** `Trinity.asi` (the loader) and `Trinity_core.dll` (the mod) into the game's `bin64` directory, where `CrimsonDesert.exe` is located.
3. Launch the game and load your save.
4. Press **Insert** (Keyboard) or **LB + D-pad Down** (Controller) to open the Trinity menu.

Close the game before replacing `Trinity.asi`. `Trinity_core.dll` can be replaced while the game runs (save first); the loader reloads it, and its log is `Trinity_loader.log`. After a reload the money HUD resyncs after one buy or sell. Keep one active copy in the loader's search paths. Runtime settings are written to `Trinity.ini`; the example file is [config/Trinity.ini.example](config/Trinity.ini.example).

## Dye equipment, material, and profiles

1. Open **Dye Equipment** for a character, or the mount dye menu, and select a piece.
2. Choose a **Dye Zone** or **All zones**, then select a color swatch. Custom RGB is available under **Custom Color**.
3. Change **Material** (0 = natural, 1–10 = template IDs) or **Condition %** (100 = pristine, 0 = worn). After about 350 ms without another adjustment, the selected **already-dyed** zones are retouched while retaining their individual colors.
4. For an undyed/cleared zone, choose a color first. The selected material/condition accompanies that next color. A busy queue or changed equipment produces a retry message rather than silently applying to another piece.

Appearance varies by mesh and available native material definitions; a completed native call does not prove every material looks different on every piece.

**Dye Profiles** is inside the selected piece's dye menu. Enter a name and choose **Save Current Dye**. Select a saved profile to preview zones, apply, rename, overwrite, or delete it. Up to **64 profiles** are stored in `Trinity_DyeProfiles.dat` beside the ASI; names are 1–63 bytes. Applying restores all 12 zones, including clearing zones saved as natural. Compatibility requires the same game revision, equipment type, and player/mount mode; the profile can be used on another instance of that type. Actions still validate the currently selected native item before writing.

`Trinity_DyeCache.dat` is the separate dye-replay cache. Historical `Trinity_EquipmentProfile.ini` stores equipment edit snapshots; automatic equipment-profile replay is disabled. These files are distinct from the game's own save acknowledgement.

## Equipment edits and diagnostics

Refinement and Abyss Gear controls enqueue work. Wait for the result:

- **Client/server copies updated**: both native component realms were verified and both holder traversals completed. This is **not a game-save acknowledgement**.
- **Sync incomplete / data-only**: some data may already have changed; a source, replica, holder, or transaction prevented full verification.
- `edit incomplete` now includes `op`, `value`, `reason`, `ageMs`, `attempts`, `lastClient`, `lastServer`, `scans`, `cursor`, and `restarts`. In older socket logs, `level=0` did not mean refinement was reset to +0; `holders=0` meant no handled item matches, not zero inventories.

For frame drops, enable **SYSTEM → Performance Diagnostics** temporarily. `perfLogging=0` is the default. A `game-tick max/10s` column is the longest measured invocation of that subsystem during the interval, not an average or the cost of every frame. Column maxima may come from different frames and must not be added together. Reports are emitted when a measured maximum reaches 2 ms.

For spawned items that cannot be retrieved from the Kuku Pot, include the trainer/game version, item name or ID, quantity, exact failure, and a comparison with the same naturally obtained item. The current spawner has direct-placement and partial-realm success fallbacks; an **Added** message alone does not verify the subsequent native retrieval operation. The pot-specific failure is still unconfirmed.

---

## Controls

| Action | Keyboard | Controller |
| :--- | :--- | :--- |
| **Open / Close Menu** | `Insert` | `LB` + `D-pad Down` |
| **Navigate** | `Arrow Keys` | `D-pad` |
| **Select / Toggle** | `Enter` | `A` |
| **Back / Parent Menu** | `Backspace` | `B` |
| **Adjust Value / Amount** | `Left` / `Right` (hold to accelerate) | `D-pad Left` / `Right` |
| **Reset Value / Clear Field** | `Delete` | `X` |
| **Tab Switching** | `Q` / `E` or `Tab` | `LB` / `RB` |

Keybindings can be customized under **SYSTEM > Keybinds**.

`Esc` leaves text capture first, then backs out; at a tab root, Back closes the menu. Text fields are edited after activating their row.

---

## Building from Source

### Requirements:
- Windows 10 / 11 (64-bit)
- Visual Studio with **Desktop development with C++** (the build script locates installed x64 tools through `vswhere`)
- Windows 10/11 SDK
- CMake 3.20 or newer

### Build Command:

This port is built with `build.cmd` (VS 2019 Build Tools + Ninja; edit the `VS` path at the top for your install). It produces `build-clean/Trinity_core.dll` and the loader `build-clean/Trinity.asi`.

```bat
build.cmd
```

The upstream script still works for the build-only step:
```powershell
# Run from the repository directory. Build without packaging or deployment.
powershell.exe -ExecutionPolicy Bypass -File "Build_Trinity.ps1" -Configuration Release -BuildOnly
```
The compiled normal variant is `build-clean/Trinity.asi`; its build stamp is regenerated in `src/core/build_timestamp.h`. The normal build has `ENABLE_EXTENDED_HOOKS=OFF`. An explicitly selected `-WithDLC -BuildOnly` build uses `build-dlc/`.

Omitting `-BuildOnly` also packages releases and attempts deployment to configured Steam/mod folders. It copies a release ASI to `build/Release/Trinity.asi`; that is not the build-only output path.

With CTest on PATH:

```powershell
ctest --test-dir "build-clean" --output-on-failure
```

The suites cover native-layout fixtures, bounded inventory traversal, dye payloads/profiles, damage policy, overlay fences, and source-level lifecycle guards. They do not run a full gameplay scenario. ImGui is pinned to `v1.91.5-docking`; MinHook currently tracks `master`, so record its resolved commit when comparing builds.

## Technical documentation

- [TU 2.02 offset and data reference](README_TU200_OFFSETS.md)
- [Architecture and reverse-engineering guide](REVERSE_ENGINEERING_GUIDE.md)
- [TU 2.02 investigation notes and verification boundaries](TU200_RE_NOTES.md)
- [Material-control fix and test report](2026-09-16_fix-dye-material-report.md)

---

## Credits & Acknowledgments

Trinity is fully open-source under the MIT license. We gratefully acknowledge all contributors whose research and code made this project possible:

- **XeTrinityz** — Original Trinity creator and maintainer ([https://github.com/XeTrinityz/Trinity](https://github.com/XeTrinityz/Trinity))
- **Orcax1399** — Research insights credited by the original project
- **Gugi96** — Working ASI / reference research that helped guide compatibility repairs
- **slingblade2047** — Crimson Desert 1.17/1.18 compatibility work ([https://github.com/slingblade2047/Trinity](https://github.com/slingblade2047/Trinity))
- **lucasfelipe24** — TU 2.04.02 compatibility (PR #2): re-derived signatures, ItemDef/table re-layouts, the native add-item recipe, the trust component poll, pak manifest parsing, and the 2.04 revision gate ([PR #2](https://github.com/ReXooGen/Trinity/pull/2))
- **patoangolano** — TU 2.03.02 fork research ([trinity-crimson-desert-mounts](https://github.com/patoangolano/trinity-crimson-desert-mounts)); the swapchain-recreation crash fix in `6d81c98` is ported from their overlay work
- **ReXooGen / Lian** — Additional vTweak features, localization, maintenance, and the 3446 live-validation + repair pass on top of PR #2 ([https://github.com/ReXooGen/Trinity](https://github.com/ReXooGen/Trinity))
- **Minhpd87** — PE 1.0.0.3576 / 3663 / 3840 / 3850 port, hot-reload loader, Free Crafting, Infinite Quick-Use / Items / Ammo, underwater breath (this repository)

---
*Crimson Desert is a trademark of Pearl Abyss. This project is open-source under the MIT license and intended solely for single-player modding and educational purposes.*
