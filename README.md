# Pool+ (VODKA fix)

A fork of [Pool+ by jayem1427](https://github.com/jayem1427/pool-plus), fixed to run under VODKA and expanded with
8-ball rules, a scoreboard, an in-game settings menu and more. All credit for the original mod (the overhead camera,
9-ball, the computer opponent and the reverse engineering behind them) goes to jayem1427. MIT license, same as the
original.

**Based on [Pool+ by jayem1427](https://github.com/jayem1427/pool-plus).** I made all of these changes with Claude
(Anthropic's AI): the fixes, the new features and the reverse engineering of the game's pool code.

**This is a work in progress.** Some features are still being tested and the code still writes research lines to
`vise.log`. See [CHANGELOG.md](CHANGELOG.md) for everything this fork changes.

Feel free to make improvements. If you do, open an issue or a pull request and let me know.

## Install (VODKA)

1. Download [release/PoolPlus-3.0.0-vodkafix.9.zip](release/PoolPlus-3.0.0-vodkafix.9.zip) (click it, then the download button).
2. Close the game. Copy the zip's `plugins` and `scripts` folders into your `vodka-win64` folder (next to the existing
   `plugins` and `scripts` folders), so you end up with `plugins\PoolPlus.asi`, `plugins\PoolPlus.ini` and
   `scripts\poolplus_hud.luau`. Needs VISE 0.6.2 or newer.
3. Start the game and walk up to a pool table. F2 opens the settings menu, Ctrl+F2 turns the whole mod off and on.

If you already have `PoolPlus.ini` set up, keep yours: the new keys get their defaults.

To build it yourself, see "Building" further down (Visual Studio 2022 Build Tools and the VISE Developer SDK).

## What this fork adds

- **Works under VODKA 0.7.5** (VISE 0.6.2). The original's 9-ball end-of-game bug and wrong-ball computer shots are fixed.
- **F2 settings menu** in game. Every option below can be switched on or off there, and it saves to `PoolPlus.ini`.
- **Master switch:** Ctrl+F2 turns the whole mod off (the game plays as if it isn't installed) and back on.
- **8-ball rules:** open table after the break, a cushion required after contact, potting the opponent's ball is not a foul.
- **Scoreboard** over the overhead view (balls left for each side, whose turn). G hides or shows it.
- **Aim lines:** hide the object ball's path and the cue ball's path after contact, each on its own.
- **Lit ball:** only lights the ball the cue ball will hit first, straight (no banks). In progress.
- **Ball in hand anywhere** on the table, not just behind the head string, with stick movement that follows the overhead view.
- **Watch the computer's shots:** a wide view of the table instead of the close-up of the opponent's face.
- **Computer skill** works in 8-ball too.
- **Overhead view:** controller button can be R3, L3 or off (R3 clashed with the game's own camera), adjustable height
  (numpad + / -), stays below the ceiling.

---

# Pool+

![Pool+](docs/cover.png)

Two things for the pool (billiards) minigame, in one [VISE](https://github.com/letilav0/VISE) plugin:

- **An overhead camera.** Press **R3** while lining up a shot and the view jumps straight above the table,
  squared to the rails with the long sides across the screen, so you see every ball, pocket and the aim
  line at once. It stays on through your shots until you press R3 again or walk away. It only moves the
  camera: the physics and the shot are untouched.
- **9-ball against the computer.** Before the break, pick 8-ball or 9-ball. In 9-ball the balls 1 to 9 are
  racked in a diamond, every shot is called by the WPA 9-ball rules, the game's own pool script is made to
  play by them (turns, fouls, ball in hand, the win on the 9), and the computer opponent plays the lowest
  ball at a **difficulty** you choose. On your turn a light briefly **highlights the ball to hit**. The
  difficulty, the highlight and the on-screen shot calls are set in `PoolPlus.ini`.

Pool+ 3.0 joins two plugins that were separate before: **PoolOverhead** (2.1, the camera) and **NineBall**
(1.8.0, 9-ball). Each feature works exactly as it did in its own plugin and can be switched off on its own.

It's built against VISE 0.3.2 (ABI 1.1) for game build 1.0.2.1 under LarpCity (Windows). The camera was
played on LarpCity v1.3.0 with a DualSense over Bluetooth; 9-ball 1.7.1 played a whole game correctly in
the game, and Pool+ 3.0.0 (with the difficulty and the ball highlight) played a full 9-ball game with every
shot ruled correctly.

## Screenshots

![The 9-ball rack from the overhead camera: the balls 1 to 9 in a diamond, the 1 at the front and the 9 in the middle](docs/screenshots/rack.jpg)

**The 9-ball rack**, from the overhead camera: the balls 1 to 9 in a diamond, the 1 at the front and the 9 in the middle, ready for the break.

| | |
|---|---|
| ![The overhead camera in a 9-ball game: only the balls 1 to 9 are on the table](docs/screenshots/overhead.jpg) | ![Lining up the 9 from overhead](docs/screenshots/overhead-9.jpg) |
| **Overhead camera** (R3), in a 9-ball game: only the balls 1 to 9 are on the table. | Lining up the 9 from above. |
| ![A 9-ball shot call: "You: legal, 2 down, shoots again. On: 3."](docs/screenshots/shot-call.jpg) | ![The win on the 9: "The 9 is down on a legal shot: you win the rack."](docs/screenshots/win.jpg) |
| **Shot calls** after every shot: who shot, what went down, and which ball is on next. | **The win on the 9.** The game's own end screen pays out. |

## Install

1. Install [VISE](https://github.com/letilav0/VISE/releases) beside your runner's exe (for larp, `bin\`),
   or let [Ignition](https://github.com/zro-zro-zro-zro/Ignition)'s Mods tab do it.
2. From the zip, put `plugins\PoolPlus.asi` and `plugins\PoolPlus.ini` in VISE's `plugins\` folder, and
   `scripts\poolplus_hud.luau` in VISE's `scripts\` folder (beside `plugins\`; VISE loads the scripts there
   by itself). The script shows the 9-ball shot calls as the game's notices; without it, set
   `hud_style = hint`.
3. Start the game. `vise.log` shows `Pool+ 3.0.0 loaded: camera on, 9-ball on`, then a `Pool+ camera:` and
   a `Pool+ 9-ball:` line, and `poolplus_hud: Pool+'s mailbox found at ...` once
   the script is in.

## Upgrading from PoolOverhead or NineBall

Remove the old plugins: Pool+ replaces both.

| Remove | Where |
|---|---|
| `003-PoolOverhead.asi` (Ignition's name) or `PoolOverhead.asi` | `plugins\` (or uninstall *PoolOverhead* in Ignition's Mods tab) |
| `NineBall.asi` | `plugins\` |
| `nineball_hud.luau` | `scripts\` |
| `PoolOverhead.ini`, `NineBall.ini` | `plugins\`, once Pool+ has its own settings (they do no harm) |

- **Two copies never run.** If `NineBall.asi` or `PoolOverhead.asi` (also as `NNN-PoolOverhead.asi`) is
  still loaded, Pool+ writes a `Pool+: WARNING:` line to `vise.log` and switches its own matching feature
  off for that session, so the old plugin keeps working alone until you remove it.
- **Settings carried over.** If `PoolPlus.ini` is not there when Pool+ first loads but `NineBall.ini` or
  `PoolOverhead.ini` is, Pool+ writes `PoolPlus.ini` from its defaults with every value of the old files
  on top, and logs each value it carried over (`Pool+: settings:` lines). The old files are left alone. To
  use this, install only `PoolPlus.asi` (and the script) first; an installer that also copies the zip's
  `PoolPlus.ini` brings the defaults instead.
- NineBall 1.8.0's vise-menu page is gone (F4 is taken by other mods): difficulty, the ball highlight and
  the shot calls are set in `PoolPlus.ini` only.

## The camera

- **Button.** R3 is read straight from the DualSense's HID reports (USB or Bluetooth), shared with the
  game, because the minigame doesn't hand that button to mods. An Xbox pad's right-stick click (XInput)
  works too; `button = l3` switches to the left stick, and `key` adds a keyboard key (`B` by default).
- **Toggle.** One press turns it on, the next turns it off. While on, it steps aside for the minigame's own
  shot camera and comes back when that ends, and it turns off by itself if you walk away.
- **Finding the table.** On the press, the plugin works out where the game camera's view meets the table
  surface and casts a ray straight down there. The object it hits gives the table's centre, surface height
  and heading; balls are skipped. The camera goes above the middle of the table's top, turned so the rails
  are parallel to the screen. It is always the same way round; `flip = 1` turns it end for end.
- **The game's own camera button.** In the pool game R3 is also the game's Change Camera button. For a
  moment after the press, the plugin keeps its view in front of the game's.
- **The lamp.** Tables have a lamp hanging over them, so the camera sits above it with a near clip plane
  that hides it.
- **Only at a pool table.** Anywhere else R3 does nothing. The first time you try it over a table, it
  measures the table's top with a few rays: about 2.5 x 1.4 m and twice as long as wide is a pool table,
  at any bar. `vise.log` says what it measured. `table_models` lists models taken without measuring. It
  only switches when you're standing still and the game camera is looking down at a surface near you, and
  never while the minigame's own shot camera is on.

## 9-ball

- **The choice.** A game of pool starts as 8-ball. Before the break you can pick 9-ball from the game's
  own small list menu (the one a fridge or a shop counter opens), which appears with *8-Ball* and *9-Ball*
  and closes by itself after `menu_seconds`, as 8-ball. Once the break is hit, the choice is over.
- **The rack.** The balls 1 to 9 in a diamond: the 1 in front on the foot spot, the 9 in the middle, the
  others in a random order. The balls 10 to 15 are taken off the table.
- **The referee.** After every shot the plugin reads the game's own record of it and calls it by the WPA
  9-ball rules, on screen (one of the game's small notices, through `poolplus_hud.luau`) and in full in
  `vise.log`: the lowest ball must be hit first; after that a ball must go down or touch a cushion; the cue
  ball must not go down; no object ball may leave the table; on the break a ball must go in or four object
  balls must touch a cushion. A foul is ball in hand for the other player, a ball down on a legal shot keeps
  the table, the 9 down on a legal shot wins (on the break or by a combination too), the 9 down on a foul
  is spotted.
- **The rules takeover** (`rules = 1`, the default) makes the game's pool script play those rules in 9-ball
  games: no groups, the 8 a normal ball, balls 10-15 off the table, turns, fouls and the win by the 9-ball
  ruling. It writes a handful of the script's own cells, never its code, each only after checking the
  pool program byte for byte, and logs every write (`rules:` lines). If a check fails it stands down for
  that game and the script plays 8-ball. 8-ball games are never touched.
- **The computer opponent** (`ai_nine = 1`) plays the lowest ball first: a pot, a straight hit, a kick off
  one or two cushions, or a last-resort safety, chosen with a shot simulation fitted to logged shots. With
  `ai_intercept = 1` its shot is replaced inside the game's own `MISC::_HIT_POOL_CUE_BALL` call, before any
  ball moves (a hardware breakpoint on the native; nothing is patched).
- **Difficulty** (`[ai] difficulty`, 0 to 100, default 35): below 100 the computer plays its planned shot as
  a person would, the aim and power off by a little, now and then a hard pot turned down for a safe hit. By
  the shot model: at 35 it makes about 56% of the pots it plans and fouls on about 1.4% of shots; at 70,
  78% and 0.2%; at 100, all of them. Each shot's error is an `ai: skill` line.
- **The ball to hit** (`ball_marker`): on your turn a warm light pulses over the lowest ball for
  `marker_seconds` when your turn starts and when that ball changes. Never on the computer's turn.
- **Changing them:** edit `PoolPlus.ini` (`[ai] difficulty`, `[nineball] ball_marker`, `hud`) with the game
  closed; it is read at the next start.

The details (the takeover's cells, the simulation's fit, research mode, the version history) are in
[docs/nineball.md](docs/nineball.md) and [docs/game-notes.md](docs/game-notes.md).

## Controls

| | Pad | Keyboard |
|---|---|---|
| Overhead view on / off | R3 (`button = l3`: L3) | `B` (`[camera] key`) |
| 9-ball, before the break | in the list: down, then A (`picker = dpad`: D-pad right) | `9` |
| 8-ball, before the break | in the list: A on the first row, B, or wait (`picker = dpad`: D-pad left) | `8` |

The two features use different buttons and keys: 9-ball never acts on R3, L3 or the `B` key, and refuses
`B` as one of its keys. If you give the camera's `key` the same code as `key_8ball` or `key_9ball`,
`vise.log` warns about it.

## Settings (`PoolPlus.ini`)

Read when the game starts. Pool+'s copy of the file has comments on every key.

**The camera**, section `[camera]`:

| Key | Default | What it does |
|---|---|---|
| `enabled` | `1` | `0` = the camera feature is off |
| `height` | `2.25` | Metres above the table surface |
| `table_fov` | `48` | Field of view over a table it found (lower = closer) |
| `near_clip` | `1.4` | Nothing nearer the camera than this is drawn (hides the lamp) |
| `table_drop` | `0.24` | How far the table surface is below the player's position |
| `key` | `0x42` | Extra keyboard key as a virtual-key code (`0x42` = B), `0` = none |
| `button` | `r3` | Which stick click toggles the view: `r3` or `l3` |
| `flip` | `0` | `1` turns the view round, end for end |
| `table_models` | `0x85D0327384C390FC` | Pool table models taken without measuring (64-bit model keys, comma-separated); `any` = any table |

**9-ball:**

| Section | Key | Default | What it does |
|---|---|---|---|
| `nineball` | `enabled` | `1` | `0` = the 9-ball feature is off: every game is the game's own 8-ball, untouched |
| `game` | `mode` | `choose` | `choose` = 8-ball unless you pick 9-ball, `8` = always 8-ball, `9` = always 9-ball |
| `game` | `picker` | `menu` | `menu` = the game's list menu, `dpad` = D-pad right/left with no list |
| `game` | `menu_seconds` | `10` | How long the list stays open if you do nothing (2 to 20) |
| `game` | `key_8ball`, `key_9ball` | `0x38`, `0x39` | Keys that choose (virtual-key codes), `0` = none |
| `game` | `table_distance` | `4.0` | A pool game is yours when its table is within this many metres |
| `nineball` | `random_rack` | `1` | `0` = the balls 2 to 8 always in the same places |
| `nineball` | `swap_8_and_9` | `0` | Workaround: the black 8-ball plays the 9, the striped 9 plays the 8 (turns the takeover off) |
| `nineball` | `hud` | `1` | `0` = no shot calls on screen, `vise.log` only |
| `nineball` | `hud_style` | `luau` | `luau` = the game's notices through `poolplus_hud.luau`; `hint` = the game's hint box; `bottom`, `prompt` = older try-outs; `log` = `vise.log` only |
| `nineball` | `hud_kind` | `toast` | With `luau`: `tip`, `toast`, `banner`, `big`, `card`, or `cycle` |
| `nineball` | `hud_seconds` | `3.5` | How long a call stays on screen (1.5 to 8) |
| `nineball` | `enforce` | `1` | After a legal shot, put the cue ball back where it stopped if the game moved it |
| `nineball` | `ai_nine` | `1` | The computer opponent aims at the lowest ball |
| `nineball` | `ai_intercept` | `1` | With `ai_nine`: replace the computer's shot inside the game's own call; `0` = replay it one tick later |
| `nineball` | `rest_ms` | `800` | A shot is over when nothing has moved for this long |
| `nineball` | `ball_marker` | `1` | On your turn a light pulses over the ball to hit |
| `nineball` | `marker_seconds` | `3` | How long it pulses (1 to 10) |
| `ai` | `difficulty` | `35` | How well the computer plays, 0 (a beginner) to 100 (near perfect) |
| `ai` | `seed` | `0` | The seed of the computer's errors; `0` = new each session (logged), else replayable |
| `rules` | `rules` | `1` | The rules takeover (above); `0` = the plugin calls 9-ball while the script rules 8-ball |
| `research` | `research`, `dumps`, `probe_cells`, `full_heap_every_snapshot`, `trap` | `0`, ... | Research mode, read-only logging and files (see [docs/nineball.md](docs/nineball.md#research-mode)) |
| `debug` | `log_8ball_shots`, `log_script_threads`, `verbose` | `1` | More lines in `vise.log` |

## Known issues

The camera:

- If the table isn't fully in the game camera's view when you press R3, the view can come out at an odd
  angle. Look at the table and press again.
- Tested on one table so far. If the view is off on another, `table_drop` and `height` are the settings to
  try first.

9-ball:

- **Not seen in the game yet:** the difficulty, the ball highlight (it uses
  `GRAPHICS::DRAW_LIGHT_WITH_RANGE`; if that fails three times in a row it switches itself off).
- **A refused notice** (the game refuses them while its camera shows the computer's shot) is shown a few
  seconds late, or, if the game keeps refusing for 6 s or a newer call comes, not at all (it is in
  `vise.log`).
- The 8 is "down" to the script all game: an 8 that drops after the script has ruled the turn comes too
  late for it (a `rules: LATE` line and a notice; the turn stays as the game gave it). The script's ball
  tracker may show the 8 as down, and its commentary may still name groups. A win needs the 9 to drop
  before the script sees the balls stop.
- The computer's aim strikes the cue ball's centre and does not play position; the simulation is a fit,
  about 0.1 m off after several cushions. A partial hit or a kick can still be a 9-ball foul.
- **Whose shot** is read from the game's "cue active" byte; if a turn of yours passed without it, the shot
  would be taken for the computer's (the log says which it took each shot to be).
- **Not implemented:** the push-out, three consecutive fouls.
- The list borrows two text labels (`INTERACT_DEFUSE`, `INTERACT_THREATEN`) while it is open; anything else
  showing those labels in those seconds shows "8-Ball" / "9-Ball".
- **Game build 1.0.2.1 only.** On any other build 9-ball says so in `vise.log`, leaves the game alone and
  the game plays 8-ball. The camera only uses script natives.

9-ball reads the game's memory (after checking the build), moves balls only through the game's own
`MISC::_SET_POOL_BALL_POSITION` and plays the computer's replaced shots through `MISC::_HIT_POOL_CUE_BALL`;
its writes are the rules takeover's cells and `ai_intercept`'s call arguments. With `rules`, `ai_intercept`
or `trap` on it sets the CPU's debug registers of the game's threads while a game is followed, and once
those were on the plugin stays loaded until the game exits. No code is patched, on disk or in memory.

## Build

Needs the Visual Studio 2022 Build Tools (C++ workload) and VISE's Developer SDK (header-only). Set
`VISE_SDK` to the SDK folder (the one with `include\vise.h`), or put it next to `build.cmd` as `vise-sdk\`:

```
build.cmd              -> bin\PoolPlus.asi, bin\PoolPlus.ini
tests\run.cmd          -> 9-ball's rack, rule, takeover and aim tests (no game needed)
tools\make-dist.cmd    -> dist\PoolPlus-<version>.zip (builds first)
```

VISE's offline host checks the plugin loads without the game:
`vise-sdk\bin\vise-sdk-host.exe <full path>\bin\PoolPlus.asi`.

The source: `src\PoolPlus.cpp` wires VISE's callbacks (load, tick, unload) to the two features, which keep
to their own files: `src\camera\` and `src\nineball\`. `src\common\setup.cpp` does the settings carry-over
and the check for old copies; `src\version.hpp` holds the version.

## History and credits

Made by jayem1427.

- **PoolOverhead** 1.0 (a ViceHook plugin: hold L3 for a top-down view), 2.0 (a VISE plugin, R3 toggles),
  2.1 (any pool-table-shaped table, centred on the measured table, `flip`).
- **NineBall** 1.0.0 to 1.8.0: the 8-ball / 9-ball choice and the 9-ball rack and referee, the computer
  opponent, the research and trap modes that decoded the pool script, the rules takeover, the simulated
  aim and difficulty. Its version notes are in [docs/nineball.md](docs/nineball.md).
- **Pool+** 3.0.0: both in one plugin, continuing PoolOverhead's version line. The git history of both is
  kept here.

Thanks to [VISE](https://github.com/letilav0/VISE) and [Ignition](https://github.com/zro-zro-zro-zro/Ignition).
No game code or assets are included. MIT licence, see [LICENSE](LICENSE).
