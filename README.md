# FO4 Unusuals 0.4.0

Each eligible NPC or merchant hat gets its own chance at a particle effect. A winning bowler can become `* Burning Flames Bowler Hat` when the Burning Flames effect is installed. Existing names without the star still work.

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

## How rolls work

- NPCs roll each eligible item in their inventory, including unworn hats. By default the chance is 10% per hat. Three copies can produce zero, one, two or three winners. Each winner receives an independent effect selection.
- The game splits a winning item into a single copy before naming it. The worn copy rolls first on a fresh equipped stack. A winning spare stays unequipped. Only the worn hat shows particles on an actor.
- Merchants use the same rules in their linked stock containers. The plugin checks faction reset dates so replacement stock can roll even when its total quantity stays the same. Player sales are credited against new stock. Ordinary storage and the player's own inventory do not roll.
- Hats must use the top or long hair slot, exclude the body slot and be within the configured base armor rating. Existing display-name data is protected. Placed world hats keep their separate one-time reference roll. Dropped hats display any existing effect.
- The F4SE co-save stores plain item counts by owner, armor and native unique ID where available. Anonymous copies of the same armor share a count. The game may make them indistinguishable after a transfer or a same-count replacement without an observed reset. Old vendor counts migrate on first scan. A legacy NPC miss protects one currently worn plain hat if present. Earlier saves did not identify that hat.
- New names start with an asterisk and a space. Both old and new names use the longest matching installed effect prefix for particles and value. Removing that prefix removes the effect on refresh.

## Visual checks and performance

Events enqueue IDs. A permanent F4SE task uses non-blocking inventory locks and processes at most 24 requests per pump with a cooperative 2 ms budget. Large inventories process up to 32 rolls per visit. After a successful inventory pass, particle checks read the current equipped item again. They do not roll or split items. Missing 3D, missing attachment nodes and deferred art loading trigger up to eight follow-up checks over about 4.7 seconds. A matching effect already loading is left alone. Save transitions discard queued checks.

## In-game check

On a separate save, set both chance settings to 1 and restart through F4SE. Give a new NPC three plain eligible hats, equip one and inspect the spares. All three should receive independent names with the total quantity unchanged. Change the worn hat, reopen barter and reload the save. Check the log for the number rolled and a model-ready message. Restore your preferred chance settings before continuing your usual save.

The log is in `Documents\My Games\Fallout4\F4SE\fo4-unusuals.log`.
