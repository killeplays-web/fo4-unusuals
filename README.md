# FO4 Unusuals 0.3.0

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

## Rolling behavior

- Each NPC gets exactly one roll the first time an eligible vanity hat is detected after this version is installed. An NPC's saved roll is tied to that actor FormID, not to a particular hat, so changing hats or reloading cells does not reroll them. Failed rolls are saved too.
- NPC results, including a failed chance roll, are written through F4SE serialization into the save. The selected effect follows that NPC to later hats.
- At new game/save load, the plugin scans actors currently present in Fallout 4's process lists. Other NPCs are processed when they load, equip an item, or receive/lose inventory items. NPCs in unloaded cells are processed the next time they load or equip something.
- The player character is excluded: the plugin never scans, rolls, renames, or applies particle effects to the player's worn hats or inventory. Ordinary containers, including player-owned containers, are ignored. An item that was rolled while it was vendor stock keeps that item-instance name if purchased, but the plugin still does not process or apply a worn effect to the player.
- Game/plugin-placed world hat references receive their own one-time chance roll. Both successful and failed rolls are marked on the reference and survive save/load. Runtime-generated references (`FFxxxxxx`), including hats dropped by the player, are ignored completely and never roll or receive an effect.
- Vendor stock is processed only through merchant-container references linked from vendor factions (`VENC`). The plugin scans these stock containers when a barter menu opens, when a stock container loads or changes, and after loading/new game. Each eligible stock stack receives one chance roll, with successful and failed results marked on that stack so existing stock does not reroll. Ordinary containers and player-owned storage are not included.
- `chance` controls NPC wear and placed-world rolls. `vendor_stock_chance` controls vendor stock separately; `-1` (the default) inherits `chance`. `max_armor_rating` filters eligible headgear in all three paths.

## First test

Use a separate save. Set `chance=1` and `vendor_stock_chance=1` in `Data\F4SE\Plugins\fo4-unusuals\settings.ini`. Verify a qualifying hat on an NPC, a placed hat in the world, and a hat in vendor stock. Player-dropped hats and player-owned containers should remain untouched. Set the chance values back afterward.

Log: `Documents\My Games\Fallout4\F4SE\fo4-unusuals.log`.

## Not included

The source archive is not a compiled Windows DLL. The GitHub Actions workflow builds the plugin on Windows. The separate effects-pack archive is data-only and requires the updated 0.2.1 DLL for NPC, world, and vendor-stock rolls plus loose-NIF auto-discovery. The vanilla particle meshes and textures are not redistributed.

### Build compatibility correction (0.2.1)

The source uses `std::uint32_t` for Fallout 4 form IDs. The pinned CommonLibF4 revision does not expose the Skyrim-style `RE::FormID` alias. Armor display names are read through the `RE::TESFullName` component, which is the CommonLibF4 API for item names. These corrections preserve the serialized NPC-roll record layout and the existing `LHAT` serialization ID.
