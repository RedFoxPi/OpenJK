# AI mode (single player)

AI mode lets the game play your character. It fights, heals, picks things up, uses
switches and looks for the way on. You can switch it on and off at any time.

| | |
|---|---|
| Key | `B` by default, change it under Controls > Other > "AI Mode". If you already use `B` for something else, no key is set |
| Command | `playerbot` toggles, `playerbot on` and `playerbot off` set it |
| State | cvar `g_playerBot`, survives level changes and loading, off when the game starts |

While it is on, "AI mode" is shown above the health display. "AI mode: your turn" means it
is on but leaves the controls to you: on vehicles, at emplaced guns, while looking through
a scope, and when you are dead. It also waits during cutscenes.

## What it does

* **Lightsaber fights** are left to the AI the game's own Jedi use. It blocks, uses Force
  powers and jump attacks. Near drops it stays on its feet, because leaps can't be stopped.
* **Guns** are used without a lightsaber, or if an enemy hasn't been hurt for 5 seconds,
  usually because it can't be reached.
* **Healing** uses the Force, or bacta when it gets serious.
* **Finding the way:** it goes to the closest of these, by walking distance: triggers that
  haven't fired yet, switches, objects to push, pull or break, items it needs, places it
  hasn't seen. A known level exit comes last. It also remembers where you have been.

## Limits

* It explores, but doesn't know the mission. Puzzles, keys, lifts and events that have to
  happen in a certain order can stop it. Take over for that part and switch it on again.
* It can't drive or fly. Levels played on vehicles need you.
* It can lose fights. Save as usual.

## How it works

`code/game/g_playerbot.cpp`. `ClientThink` calls `G_PlayerBotThink`, which replaces the
player's `usercmd_t`. Everything after that runs as if a person had pressed the keys.

* The bot decides every 50 ms, like NPCs. In between it repeats its keys and turns the
  view smoothly. The turning goes into `ps.delta_angles`, so the view doesn't jump when the
  bot is switched off.
* The NPC code needs an `ent->NPC`, which the player must not have (saved games and much
  of the game code rely on that). The player borrows one for the duration of a decision.
* The way is found on the level's NPC navigation graph. `NAV::CostsToAllNodes` gives the
  distance to everything that can be reached. The graph often ends where NPCs don't go,
  there the bot tests walking, crawling, jumping and dropping with traces, using the
  player's own Force jump level.
* NPCs are kept from falling by clip brushes the player walks through, so
  `Bot_KeepOffLedges` checks the ground ahead of every step.

The menu row for the key isn't in the game's menu files. `Item_AddPlayerBotKey`
(`code/ui/ui_shared.cpp`) adds it when a controls menu is loaded, as a copy of the row for
the 3rd person view.

With `developer 1` the bot prints every goal it chooses.
