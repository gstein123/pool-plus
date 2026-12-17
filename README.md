# Pool+ (VODKA fix)

![Pool+](docs/cover.png)

A fork of [Pool+ by jayem1427](https://github.com/jayem1427/pool-plus) for the pool minigame in GTA VI, fixed to run
under VODKA and expanded with real 8-ball rules, a scoreboard, an in-game settings menu, aim line options, ball in hand
anywhere and more.

**Based on [Pool+ by jayem1427](https://github.com/jayem1427/pool-plus).** The overhead camera, 9-ball, the computer
opponent and the reverse engineering of the game's pool script are his work. I made all of the changes in this fork with
Claude (Anthropic's AI): the VODKA fixes, the new features and the extra reverse engineering of the game's code.

**This is a work in progress.** Some features are still being tested (see [Known issues](#known-issues)) and the mod
still writes research lines to `vise.log`. Every build is listed in [CHANGELOG.md](CHANGELOG.md).

Feel free to make improvements. If you do, open an issue or a pull request and let me know.

## Install

Needs VODKA 0.7.5 with VISE 0.6.2 or newer, game build 1.0.2.1.

1. Download [release/PoolPlus-3.0.0-vodkafix.9.zip](release/PoolPlus-3.0.0-vodkafix.9.zip) (click it, then the
   download button).
2. Close the game. Copy the zip's `plugins` and `scripts` folders into your `vodka-win64` folder, so you end up with
   `plugins\PoolPlus.asi`, `plugins\PoolPlus.ini` and `scripts\poolplus_hud.luau`.
3. Start the game and walk up to a pool table. `vise.log` shows `Pool+ 3.0.0-vodkafix.9 loaded`.

Already have a `PoolPlus.ini` you like? Keep yours. Keys it doesn't have yet get their defaults. If you had the old
`PoolOverhead.asi` or `NineBall.asi`, remove them: Pool+ replaces both.

## What it does

### The basics (from the original)

- **Overhead camera.** Look straight down on the table, squared to the rails, so you can see every ball and pocket.
- **9-ball against the computer.** Pick 8-ball or 9-ball before the break. 9-ball gets a proper diamond rack, WPA rules,
  shot calls on screen and the win on the 9.
- **Computer opponent** that plays the right ball at a difficulty you choose.

### Added in this fork

**Fixes**
- Works under VODKA 0.7.5 / VISE 0.6.2.
- 9-ball games now end properly, and the computer hits the ball it's supposed to.
- **Computer skill works in both 8-ball and 9-ball.** Set it to 100 and it pots nearly everything, set it low and it
  misses and scratches.

**8-ball rules** (each one can be turned off)
- **Open table after the break.** Groups are decided by the first legal pot after the break, not on the break.
- **Cushion after contact.** After the cue ball hits a ball, some ball has to go in or touch a cushion, or it's a foul.
  No more free safeties.
- **Potting the other player's ball is legal.** The game called it a foul. It isn't, as long as you hit your own ball
  first.
- **Group notice** tells you whether you're solids or stripes.

**Scoreboard**
- Shown over the overhead view: balls left for each side and whose turn it is. G hides or shows it.

**Aim help, your call**
- Hide the **object ball's path** and the **cue ball's path after contact**, each on its own.
- **Lit ball, direct hits only:** the ball only lights up when the cue ball will hit it first in a straight line, not
  after a bank. (Still being worked on, see Known issues.)

**Ball in hand**
- **Anywhere on the table**, not just behind the head string, using the game's own "move cue ball".
- In the overhead view, the stick moves the ball by the screen (up is up), not by where your character is standing,
  and it stays on the cloth and off other balls.

**Camera**
- **Watch the computer's shots:** a wide view of the table instead of the close-up of the opponent's face.
- Overhead view button can be **R3, L3 or off** (R3 clashes with the game's own camera button), or just use the
  keyboard key.
- Overhead height is adjustable in game (numpad + / -) and never goes above the ceiling.
- Option to keep the overhead view up through your shots.

**Settings and control**
- **F2 settings menu** in game. Every option above can be switched there and saves to `PoolPlus.ini`.
- **Master switch: Ctrl+F2** turns the whole mod off (the game plays like it isn't installed) and back on. It remembers
  where you left it.

## Controls

| | Pad | Keyboard |
|---|---|---|
| Settings menu | | F2 |
| Mod on / off (master switch) | | Ctrl+F2 |
| Overhead view on / off | R3 or L3 (set in the F2 menu) | B |
| Overhead height | | numpad + / - (or ] / [) |
| Hide / show the scoreboard | | G |
| Pick 9-ball before the break | in the list: down, then A | 9 |
| Pick 8-ball before the break | in the list: A, or just wait | 8 |
| Ball in hand | the game's own "move cue ball" (A) | |

## Settings (`PoolPlus.ini`)

Almost everything can be changed in the F2 menu. The file has comments on every key; the main ones:

| Section | Key | Default | What it does |
|---|---|---|---|
| `general` | `enabled` | `1` | The master switch (Ctrl+F2 flips it) |
| `camera` | `button` | `r3` | Controller button for the overhead view: `r3`, `l3` or `off` |
| `camera` | `height` | `2.25` | Overhead height in metres |
| `camera` | `stay_on` | `1` | Keep the overhead view up through your shots |
| `camera` | `key` | `0x42` | Keyboard key for the overhead view (B) |
| `ai` | `difficulty` | `35` | Computer skill, 0 to 100 |
| `vodkafix` | `menu_key` | `0x71` | Opens the settings menu (F2) |
| `vodkafix` | `scoreboard` | `1` | Scoreboard over the overhead view |
| `vodkafix` | `group_indicator` | `1` | Solids / stripes notice |
| `vodkafix` | `open_table_8ball` | `1` | Open table after the break |
| `vodkafix` | `rail_rule_8ball` | `1` | Cushion after contact |
| `vodkafix` | `legal_opponent_pot_8ball` | `1` | Potting their ball is legal |
| `vodkafix` | `ball_in_hand_anywhere` | `1` | Ball in hand anywhere on the table |
| `vodkafix` | `ball_in_hand_speed` | `0.4` | Ball in hand stick speed in the overhead view |
| `vodkafix` | `hide_object_path` | `0` | Hide the object ball's path |
| `vodkafix` | `hide_cue_path` | `0` | Hide the cue ball's path after contact |
| `vodkafix` | `direct_highlight_only` | `1` | Only light the ball hit first, straight |
| `vodkafix` | `watch_computer` | `1` | Wide view of the computer's shots |

The original's settings (9-ball rack, shot calls, rules takeover, research mode and so on) are still there and work the
same. They're described in [docs/nineball.md](docs/nineball.md).

## Screenshots

These are from the original Pool+.

![The 9-ball rack from the overhead camera](docs/screenshots/rack.jpg)

| | |
|---|---|
| ![The overhead camera in a 9-ball game](docs/screenshots/overhead.jpg) | ![Lining up the 9 from overhead](docs/screenshots/overhead-9.jpg) |
| ![A 9-ball shot call](docs/screenshots/shot-call.jpg) | ![The win on the 9](docs/screenshots/win.jpg) |

## Known issues

- **Lit ball on bank shots:** a ball can still light up when the aim reaches it after a cushion. Being worked on.
- **Ball in hand in the overhead view:** the latest build keeps it on the cloth and off other balls; still being tested.
- **"Move cue ball" only shows up when you're near the cue ball.** The game decides that; not changed yet.
- **Right / left stick camera** in the game's pool view is choppy. Not touched yet.
- Under VODKA the computer's shot is replaced right after it hits (the original's "before it hits" way doesn't work
  there). You may see a split-second of the computer's own shot before the mod's.
- **Game build 1.0.2.1 only.** On any other build the mod says so in `vise.log` and leaves the game alone.

## How it works (the short version)

The mod reads the game's pool simulation from memory and moves balls and hits shots through the game's own pool
natives, like the original. Unlike the original, this fork also changes a few bytes of the game's code in memory
(never on disk) for the aim line options, the lit ball and ball in hand anywhere. Every change is checked against the
expected bytes first, logged in `vise.log`, and put back when you leave the table, turn the option off or use the
master switch.

## Build

Needs the Visual Studio 2022 Build Tools (C++ workload) and VISE's Developer SDK. Set `VISE_SDK` to the SDK folder (the
one with `include\vise.h`), or put it next to `build.cmd` as `vise-sdk\`, then run `build.cmd`. You get
`bin\PoolPlus.asi` and `bin\PoolPlus.ini`.

The source: `src\PoolPlus.cpp` wires VISE's callbacks and the master switch, `src\camera\` is the overhead view,
`src\nineball\` is the rules, computer, ball in hand, aim lines and menu, `src\common\board.hpp` draws the scoreboard
and menu.

## History and credits

- **Original:** [Pool+ by jayem1427](https://github.com/jayem1427/pool-plus) (PoolOverhead 1.0 to 2.1, NineBall 1.0.0
  to 1.8.0, Pool+ 3.0.0). His full git history is kept here, and his notes are in
  [docs/nineball.md](docs/nineball.md) and [docs/game-notes.md](docs/game-notes.md).
- **This fork:** 3.0.0-vodkafix.2 to .9, made with Claude. See [CHANGELOG.md](CHANGELOG.md).

Thanks to [VISE](https://github.com/letilav0/VISE) and VODKA. No game code or assets are included. MIT licence, see
[LICENSE](LICENSE).
