# HANDOFF 2026-12-26: companions that fight, larger crowds

Code: `LSWTCSRuntime/source/gameplay_companions.cpp` (Switch build: listed in `switch/CMakeLists.txt`). Build on the SD: `lswtcs_ally`.

## What it does
- `LSWTCS_ALLYDMG` (default 1): a computer-controlled party member's hit on an enemy counts like a player's. The game's hit
  function `sub_82185DA8` (PC `0x438230`) zeroes the damage when flag 2 (computer attacker) is set and the target is no player;
  the hook swaps flag 2 for 4. Bosses (`SetBoss`) are left out: every boss script sets it.
- `LSWTCS_ENEMYMUL` (default 1.5, 1 = off): per armed, non-droid companion, multiplied together (3 companions = 3.4x).
  Extras are created with `sub_8218FF78` when a crowd enemy becomes active; they are in no AI set and do not respawn.
  Limits: 16 extras alive, 14 of the 64 character slots kept free (3 companions reach the limit quickly).
- Off in: scenes not in `kScenes`, mission mode, challenge mode, network games.

## How the scene list was made
All `.scp` scripts of both archives (plain text inside game.DAT / game1.DAT) were read. Left out: scenes with
`NumInSetAlive/IsSetAlive/NumBaddies` compared with "none left" or an exact number, `IsAlive "name"`, messages set in a
`BeenKilled` state, kill / round / wave counters, and boss, vehicle, bonus and arena scenes. "Fewer than N" top-up spawners are allowed.
33 of 170 scenes remain. Level trigger graphs (`.git`) have no enemy-death trigger type.

## Tested (emulator, 0 bad lines each)
negotiations_b (TC-14 + Obi-Wan: 1 companion counted, 2 extras), endorbattle_c (3 companions, 16 extras, limit reached),
hothescape_b (Princess Leia killed a snowtrooper), deathstarescape_a (no fight). **Not tested:** a full scene played to its
end with extras, frame rate with 16 extras, lightsaber companion kills.

## Tools
- `LSWTCS_GOTOLEVEL=<scene>`: from the hub straight to a scene (the game's GoToNewLevel). `LSWTCS_ENEMYSCENES=all`: ignore the list.
- `ghidra_scripts/DumpAllDecomp.java` (whole PC program as C, 100 s) and `DumpMem.java`; PC and 360 layouts match: the script
  command tables pair the functions by name, object size 0x10D8 (PC) / 0x1110 (360).
- `[ALLY]` log lines: scene changes, extras, companion kills.
