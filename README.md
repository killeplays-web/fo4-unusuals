# FO4 Unusuals 0.3.2

## Value bonus

A hat with an effect is worth its normal value plus `bonus_min` to `bonus_max` caps (2500-5000 by default). Set `value_tier` (0-1) in an effect INI; dropped NIFs use 0.5. Renaming the hat so the effect prefix is gone removes the bonus. Barter prices also depend on your character's barter stats.

Licensed under GPL-3.0 (see `LICENSE`), as is CommonLibF4.

Fallout 4 Anniversary Edition runtime 1.11.240, F4SE 0.7.9, and Address Library.

## Build

1. Put the repository contents (including `.github`) in a GitHub repository.
2. Open Actions and run the `build` workflow.
3. Download the `fo4-unusuals` artifact and install it with your mod manager.
4. Start Fallout 4 through F4SE.

The source is provided with the plugin because the project links CommonLibF4. Keep the source with any distributed DLL. The internal F4SE serialization ID remains `LHAT` for save compatibility with the previous 0.2.1 build.

## Effect pack

The included presets reference four Fallout 4 particle NIFs. They are not copied into this mod:

| Effect name | Vanilla mesh reference | Intended look from the asset family/name |
|---|---|---|
| Swirling Wisp | `Meshes\Effects\mpsswirlingsmoke.nif` | Curling smoke |
| Windborne Bits | `Meshes\Effects\mpsbitsinwind01.nif` | Small motes/debris carried by wind |
| Ashen Drift | `Meshes\Effects\mpssmokedustdrift.nif` | Drifting smoke and dust |
| Frost Crown | `Meshes\Effects\ShaderParticles\frost01fxsp.nif` | Frost-like shader particles |

Public mesh listings flag these NIFs as animated particle emitters. The visual descriptions are informed guesses from their names and the game's particle families, not verified head-attached previews. Their scale, offset, looping behavior, and texture dependencies need an in-game check. The plugin references the game's asset paths; it does not redistribute Bethesda meshes or textures.

## Add an effect by dropping a file

Place one Fallout 4-compatible particle `.nif` directly in:

`Data\Meshes\fo4-unusuals\Effects\`

Restart the game. The file name automatically becomes the effect prefix; for example, `radioactive_orbit.nif` becomes `Radioactive Orbit`. No companion INI, manual mesh-path entry, or DLL rebuild is needed. The plugin scans this folder's top level only.

The NIF itself must already be installed at that path, and its material/texture dependencies must be present in Fallout 4 or another installed mod. Existing INI definitions remain available for bundled presets that point at vanilla or separately installed meshes.

## 0.3.2 — inventory deadlock fix

- Engine events only enqueue reference IDs and sale counts in a private, deduplicated queue. They no longer enter the F4SE task queue while holding an inventory lock.
- One permanent F4SE task drains a bounded batch, at most 24 references per 16 ms with a cooperative 2 ms budget. Busy form-map, inventory or effects-list locks defer work without spending a roll or clearing an effect.
- Player reads and NPC/vendor writes use native non-blocking locks. References are resolved and pinned per attempt; scene-graph changes occur outside inventory locks. Existing effect handles are compared without resolving references under the effects-list lock.
- The queue is paused/reset across save transitions and stale retries are rejected. Existing NPC, world and vendor serialization records and the `LHAT` ID are unchanged.
- Regression tests cover contention, release-after-success, deduplication, concurrent producers, credit preservation and stale work rejection.

## Rolling behavior

- Each NPC gets exactly one roll, the first time they are detected wearing an unnamed vanity hat. Only that hat can receive the effect. Changing hats or reloading cells does not reroll them.
- NPC results, including a failed chance roll, are written through F4SE serialization into the save. The visual follows the effect in the hat's name, whoever wears it.
- At new game/save load, the plugin scans actors currently present in Fallout 4's process lists. Other NPCs are processed when they load, equip an item, or receive/lose inventory items. NPCs in unloaded cells are processed the next time they load or equip something.
- The player never rolls or renames hats, but an effect hat shows its visual while the player wears it. Ordinary containers are not rolled.
- Game/plugin-placed world hat references receive their own one-time chance roll. Both successful and failed rolls are marked on the reference and survive save/load. Dropped hats (`FFxxxxxx`) show the effect they already have but never roll.
- Vendor stock is processed only through merchant-container references linked from vendor factions (`VENC`). The plugin scans these stock containers when a barter menu opens, when a stock container loads or changes, and after loading/new game. Each eligible stock stack receives one chance roll, with successful and failed results marked on that stack so existing stock does not reroll. Ordinary containers and player-owned storage are not included.
- `chance` controls NPC wear and placed-world rolls. `vendor_stock_chance` controls vendor stock separately; `-1` (the default) inherits `chance`. `max_armor_rating` filters eligible headgear in all three paths.

## First test

Use a separate save. Set `chance=1` and `vendor_stock_chance=1` in `Data\F4SE\Plugins\fo4-unusuals\settings.ini`. Verify a qualifying hat on an NPC, a placed hat in the world, and a hat in vendor stock. Then wear and drop an effect hat: the visual should show both times. Also give a companion two plain hats: at most one should gain an effect. Set the chance values back afterward.

Log: `Documents\My Games\Fallout4\F4SE\fo4-unusuals.log`.

## Not included

The source archive is not a compiled Windows DLL. The GitHub Actions workflow builds the plugin on Windows. The separate effects-pack archive is data-only and requires the updated 0.2.1 DLL for NPC, world, and vendor-stock rolls plus loose-NIF auto-discovery. The vanilla particle meshes and textures are not redistributed.

### Build compatibility correction (0.2.1)

The source uses `std::uint32_t` for Fallout 4 form IDs. The pinned CommonLibF4 revision does not expose the Skyrim-style `RE::FormID` alias. Armor display names are read through the `RE::TESFullName` component, which is the CommonLibF4 API for item names. These corrections preserve the serialized NPC-roll record layout and the existing `LHAT` serialization ID.

