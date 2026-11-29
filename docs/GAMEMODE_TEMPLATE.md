# Gamemode templates: Last Car Standing and Hardcore Cruise

Two worked examples of JERICHO multiplayer game modes, both in one patch:
`docs/templates/last_car_standing.patch`. Every added line is tagged `TEMPLATE A`
(Last Car Standing) or `TEMPLATE B` (Hardcore Cruise). Run `grep -rn TEMPLATE`
to see each mode as a whole.

| | Last Car Standing (A) | Hardcore Cruise (B) |
| --- | --- | --- |
| The idea | A demolition round. Wreck and you're out, spectating until the next round. The last car still in wins. If time runs out first, it's a draw | Take a Ride with consequences. A wreck costs you 5 seconds on the spot, the car you picked is the car you keep, and cheats are off |
| What it shows you | A new **rule** in the referee | A mode made from **data only** |
| Code | A new timer kind, about 10 lines of rules, plus presentation | One descriptor row, with no rules code at all |

## 0. Why these two, and not another tag game

Every mode that ships today has the same structure underneath. **One player is
marked, and a bump moves the mark.** Fox N Hounds, Car Bomb Tag and the first
version of this template only differ in which clock runs and who wins at 0:00.
Making a new mode in that family just repaints Fox N Hounds.

Last Car Standing asks the referee something else entirely:

- **Nobody is marked.** `marked` stays `-1` all round, so bumps do nothing, and
  there's no arrow and no glow.
- **Players leave the round instead of a token moving between them.** A wreck
  benches the player (`OUT`) for the rest of the round.
- **The game ends because of how many are left, not because of a clock.** One
  car left means that car wins. The clock is only a time limit, and when it runs
  out the result is a draw.
- **It uses a framework feature that no mode has used yet.** The no-respawn
  policy (`MP_MODE_RESPAWN_NONE`) is already built all the way through: the
  wreck sets `OUT` on the listen host and on the dedicated server, the player
  spectates, and the next countdown puts them back in. Nothing ships with it
  turned on. This mode switches it on and adds the one rule that makes it a
  game.

Hardcore Cruise is the other end of the scale. It shows how much you get from a
descriptor row alone, which is the first thing to try with any idea.

---

## 1. How JERICHO thinks about a game mode

A game mode lives in the `mp` mod (`JERICHO/MODS/mp`) and has three layers:

| layer | what it is | where |
| --- | --- | --- |
| **Descriptor** | One row of plain data: teams, respawn, late join, the pre-game wait and countdown, spawn rule, music, car-change lock, and which *timer kind* (rule set) it uses | `kModes[]` in `mp_mode.c`, typed by `MP_MODE_DESC` in `mp_mode.h` |
| **Referee** | The rules. It decides who is in the round, who is marked, how the clocks run and who won. It runs on the host only and is pure C, with no engine calls, no clock of its own and no randomness of its own | `mp_mark.c`, plus its Python twin `dedi/markref.py` for the dedicated server |
| **Presentation** | What every machine shows: notices, the HUD clock and title, the arrow, the glow, music | `mp_mark_present.c` |

The ground rules:

- **The session never reads a descriptor field directly.** It asks a question at
  a fixed *decision point*, for example `MpModeRespawnPolicy(mode)` when a car
  wrecks, or `MpModeCarChangeRefusal(mode, running)` in Vehicle Options. A
  descriptor row is a list of answers.
- **Only the host referees.** Clients report what happened to them (a contact,
  or their own wreck through the `OUT` flag on their car state). The host decides
  and broadcasts a `JPMK` snapshot, and every client copies it whole. That is why
  the referee is pure: the same C runs headless in tests and is checked step by
  step against the Python server.
- **A new mode id, or a new end reason, is not a protocol change.** Both are new
  values of bytes that already exist. An older build names the mode `-` and plays
  it as Take a Ride. Bump `MP_PROTO_VERSION` only if you need new data on the
  wire.
- **A mode with `MP_MODE_TIMER_NONE` has no referee and no rounds.** The
  pre-game fields are ignored. Respawn, late join, car lock, car pool and music
  still apply, because the session asks for them directly.

## 2. The round lifecycle (every timer mode)

```
 map load / START
      │
      ▼
  WAITING ──(waitMinPlayers present, and everyone has a car if waitForCars)──┐
      ▲                                                                       │
      │ someone left / a car-less joiner                                      ▼
      └──────────────────────────────────────────────────────────────── COUNTDOWN  (everyone un-benched,
                                                                              │      repaired, placed)
                                                                              ▼
                                                                            LIVE ◄── MpMarkContact (tags)
                                                                              │  ◄── MpMarkOut     (wrecks)
                                                                              │  ◄── MpMarkSync    (joins/leaves)
                                                    your end conditions ──────┤
                                                    in MpMarkTick             ▼
                                                                            ENDED ── intermission ──► gate again
```

Last Car Standing doesn't write any of this. It gets the wait, the countdown, the
start cluster, late joiners sitting out, respawn held on the result screen,
benching on a wreck, spectating while out, un-benching at the next countdown,
the snapshot, and the HUD digits for free.

## 3. Mode A, piece by piece

### 3.1 Ids (`mp_proto.h`)

```c
MP_GAMEMODE_LASTCAR = 4,
MP_GAMEMODE_HARDCORE = 5,
MP_GAMEMODE_COUNT
...
MP_MARK_END_VOID = 5,
MP_MARK_END_LASTCAR = 6   /* one car left in the round; it won */
```

Always add before `COUNT`, and never renumber an existing value. Mode A also
gets its own **end reason** so every machine can say *why* the round ended ("X
is the last car standing!" rather than "time's up"). This is a new value of the
`endReason` byte that's already on the wire, so it isn't a protocol bump.

### 3.2 The rule kind (`mp_mode.h`)

```c
MP_MODE_TIMER_ELIMINATION  /* one clock as a time limit, NOBODY marked; the last one in wins */
```

The referee and presentation branch on `MpModeTimerKind(mode)`, never on the
mode id. A second elimination mode with different settings (say, a 5-minute
limit with chase spawns) would reuse this kind and need no new rules code.

### 3.3 The row (`mp_mode.c`)

```c
MP_GAMEMODE_LASTCAR, "Last Car Standing", 1,
0, { { "", 0, 0, 0 } }, 0,          /* no teams */
MP_MODE_RESPAWN_NONE, 0,            /* THE LEVER: a wreck in a live round = out */
MP_MODE_LATEJOIN_SPECTATE,          /* no fresh car joining mid-fight */
2, 1, 5, 3,                         /* wait for 2 + cars; 5 s first, 3 s later */
1,                                  /* carChangeLocked: no swapping to a fresh car */
MP_MODE_CARPOOL_ALL,
MP_MODE_SPAWN_CLUSTER,              /* everyone starts close together */
0,
MP_MODE_TIMER_ELIMINATION,          /* THE RULE */
MP_MODE_MUSIC_PURSUIT,
0, 0, { { NULL, 0 } }, 0, 0,
MP_MODE_RESPAWN_HOLD_BIT(MP_MARK_PHASE_ENDED) |
    MP_MODE_RESPAWN_HOLD_BIT(MP_MARK_PHASE_COUNTDOWN)
```

Most of this mode's behaviour is in the row. Each field below is a decision you
make for your own mode:

- `RESPAWN_NONE` turns a wreck into elimination. That path already exists
  (`mp_spawn.c` → `MpHostBenchOut` → `MpMarkOut`).
- `LATEJOIN_SPECTATE` and `carChangeLocked` stop people dodging elimination by
  rejoining or swapping cars.
- `respawnHold` must **not** include `LIVE`. A held respawn waits instead of
  going out, so nobody would ever be eliminated. The patch's test checks this.

### 3.4 The rule (`mp_mark.c`)

There are three edits, and only one of them is real logic:

```c
/* MpMarkOneClock: the time limit is the one round clock */
... || gMark.timer == MP_MODE_TIMER_ELIMINATION;

/* MpMarkBegin (GO): nobody is marked, so nothing can be tagged */
else if (gMark.timer == MP_MODE_TIMER_ELIMINATION)
    gMark.marked = -1;

/* MpMarkTick, LIVE: THE RULE. It must come BEFORE the generic "< 2 = void" check */
if (gMark.timer == MP_MODE_TIMER_ELIMINATION && MpMarkCountIn() == 1)
{
    MpMarkEnd(MpMarkPick(0), MP_MARK_END_LASTCAR);
    return MP_MARK_EV_END;
}
```

The last edit shows something about **where** rules go. A wreck (`MpMarkOut`) and
a leave (`MpMarkSync`) both just change who is "in". The winner check isn't
written in either of them. It's written once, in the tick, as a condition on the
state. That one line handles a wreck, a leave and a disconnect.

The order also matters. Every other mode wants "fewer than two left means void",
and this mode wants "exactly one left means that one wins". Putting this check
first is what turns an abandoned round into a victory. Running out of time needs
no code: the shared clock already ends with `winner = -1` (a draw) for any kind
that isn't Cops n Robbers.

The referee functions you can hook rules into:

| hook | when it runs | Last Car Standing uses it for |
| --- | --- | --- |
| `MpMarkBegin` | GO | marking nobody |
| `MpMarkCountdown` | the wait is satisfied | nothing (the framework un-benches everyone) |
| `MpMarkTick` (`LIVE`) | every host tick | the win condition |
| `MpMarkContact` | a bump the host accepted | nothing (with no marked player it is a no-op) |
| `MpMarkOut` | a wreck with no respawn | nothing (the framework benches the player) |
| `MpMarkSync` | joins and leaves | nothing |
| `MpMarkEnd(winner, reason)` | you call it | ending the round with `MP_MARK_END_LASTCAR` |

### 3.5 The Python twin (`dedi/markref.py`)

The dedicated server runs the same rules in Python, with a matching line for each
C edit:

```python
elif self.timer == m.MODE_TIMER_ELIMINATION:
    self.marked = -1

if self.timer == m.MODE_TIMER_ELIMINATION and len(self._in_round()) == 1:
    self._end(self._in_round()[0], m.MARK_END_LASTCAR)
    return EV_END
```

On the server, the elimination comes from the client's car-state `OUT` flag
(`core.py mark_carstate_round` → `markref.out`), which already existed.
`run_mode_check.py` plays scripted games through both referees and compares
the `JPMK` bytes after every step. The patch adds a Last Car Standing script
(two wrecks, a leaver, a draw) and adds the mode to the 40 random games.

### 3.6 The mirror tables (`tools/mp_test.py`, `proto_check.py`)

The Python tools keep their own copy of the mode table, and the check fails if
the two disagree. For each new id, update `GAMEMODE_NAMES`, `_TIMER`, `_MUSIC`,
`_WAIT_MIN`, `_WAIT_CARS`, `_FIRST_COUNTDOWN`, `_ROUND_COUNTDOWN`,
`_COUNTDOWN`, `_LATEJOIN` and `_RESPAWN`, and add the constants
(`GAMEMODE_LASTCAR`, `MODE_TIMER_ELIMINATION`, `MARK_END_LASTCAR`). Then add
the new enum names to `proto_check.py`.

### 3.7 Presentation (`mp_mark_present.c`)

With nobody marked, the usual "X has the bomb" lines never fire, so this mode
says its own things:

1. **At GO:** "Wreck them all! Last car standing wins".
2. **On each elimination:** "X is out! 3 cars left". This is the pattern to copy.
   **There is no "player eliminated" message on the wire.** The snapshot only
   says who is benched right now. Each machine remembers what it saw last frame
   (`gMpElimSeenOut[]`) and announces the difference. Presentation works out
   what changed from the state. It never decides anything itself.
3. **At the end:** "Last car standing - you won!", "X is the last car
   standing!", or "Time's up - it's a draw!". Which one appears depends on
   `MpMarkEndReason()`.
4. **The HUD title** over the clock shows the head count: "4 CARS LEFT", or
   "OUT - 2 CARS LEFT" while you're spectating.
5. The digit HUD is on for the kind, plus a plain-text "TIME m:ss" fallback.

Your own "You're out" line, and the spectator camera, come from the existing
no-respawn path in `mp_spawn.c`.

### 3.8 Names

`!mode derby`, `!mode lastcar` and `!mode lcs` (`mp_cmd.c`). The ini key
`[mp] round_seconds_lastcar` (`mp_config.c`). `"gamemode": "derby"` for the
dedicated server (`core.py`). The `!mode` help text lists both new modes.

### 3.9 Tests

- `test_mp_mark.cpp` `CheckLastCar()` checks that nobody goes out before GO,
  nobody is marked, a bump does nothing, the clock runs, a wreck benches a
  player, two wrecks leave the winner, the next countdown un-benches everyone, a
  time-out is a draw, and a leaver hands the win to the last player.
- `test_mp_mode.cpp` `CheckTemplateRows()` checks that each row answers the
  session's questions the way its comments say.
- Three existing tests that counted the modes are updated.

## 4. Mode B: Hardcore Cruise, the no-code mode

```c
MP_GAMEMODE_HARDCORE, "Hardcore Cruise", 1,
0, { { "", 0, 0, 0 } }, 0,
MP_MODE_RESPAWN_DELAY, 150,     /* 5 s at 30 fps, with "Respawn in N" on screen */
MP_MODE_LATEJOIN_LIVE,
0, 0, 0, 0,                     /* no rounds */
1,                              /* carChangeLocked */
MP_MODE_CARPOOL_ALL,
MP_MODE_SPAWN_SESSION,
0,
MP_MODE_TIMER_NONE,             /* no referee */
MP_MODE_MUSIC_AUTO
```

The steps are: the id (3.1), the row, the mirror tables (3.6), the names (3.8),
and a test that only checks the answers. There's no referee, no Python twin and
no presentation code. The delayed respawn and its countdown text, the
refusal in Vehicle Options, and cheats turning off (`MpModeAllowsCheats` is true
only for Take a Ride) all come from questions the session already asks.

**Try every idea as a B first.** If you can describe it as "Take a Ride, but…",
it may not need any code.

## 5. The design process

Start with your idea and ask these questions in order. Stop at the first one
that fits.

1. **Can the session's existing questions express it?** Respawn, late join, car
   lock, car pool, spawn and music: that makes it a **B** (a row only).
2. **Is it an existing rule set with different settings?** Reuse a timer kind:
   a row plus the mirrors. A 5-minute elimination mode with chase spawns would
   be this.
3. **Does it need a new rule over data the snapshot already carries?** That data
   is: who is present, who is in or benched, one marked player, one shared clock
   or per-player clocks, the winner and the end reason. If so, make an **A**: a
   new timer kind, the rule in `MpMarkTick` (or another hook), the Python twin,
   presentation, and a test.
4. **Does it need data the snapshot doesn't carry?** Several marked players,
   teams, scores per event, an object's position: that is a protocol change.
   Extend a message in `mp_proto.h`, bump `MP_PROTO_VERSION`, and update
   `mp_test.py` and `proto_check.py`.

To design the rule itself, answer these four questions on paper first. They map
directly onto the hooks in 3.4:

- **Who is in the round, and how do they leave?** (`MpMarkOut`, `MpMarkSync`)
- **Is anyone special, and how does that change hands?** (`MpMarkBegin`,
  `MpMarkContact`)
- **What does the clock mean?** A deadline, a score, or a time limit.
  (`MpMarkTick`)
- **What ends the round, and who won?** (`MpMarkEnd(winner, reason)`)

For Last Car Standing the answers were: everyone is in and a wreck takes you
out; nobody is special; the clock is a time limit; and the round ends with one
car left (that car wins) or on the clock (a draw).

Some ideas for practice:

- **Level 2:** "Quick Derby" (Last Car Standing with 1 minute and
  `SPAWN_CHASE`).
- **Level 3:** "Sudden Death" (Fox N Hounds where the fox's wreck costs the fox
  the round). "King of the Wreck" (elimination, but the clock decides between
  survivors by least damage, using the `totalDamage` already in car state).
- **Level 4:** Infection (every tagged player joins the hunters, which needs
  several marked players on the wire) and Capture the Flag.

## 6. Apply and run

From `JERICHO/MODS/mp`, on top of your current working tree:

```sh
git apply --check docs/templates/last_car_standing.patch   # dry run
git apply docs/templates/last_car_standing.patch

python tools/mode_check/run_mode_check.py   # C tests + C/Python lockstep
python tools/servers/proto_check.py
python tools/servers/dediserver/test_modes.py
python tools/servers/dediserver/test_marks.py
```

To undo it, run `git apply -R docs/templates/last_car_standing.patch`. To play
it, rebuild the mods and pick the mode on the Host page, or type `!mode derby` /
`!mode hardcore`.

## 7. Assumptions and limits

- **"Gamemode" means an mp game mode.** The only mode framework in JERICHO is the
  `mp` mod's `kModes[]` and referee.
- **I checked both modes headless, not in game.** On a Linux copy of the tree
  with the patch applied, all of these pass: the C referee and table tests, the
  command parser, the 61-script C/Python lockstep, `proto_check`,
  `test_modes.py` and `test_marks.py`. I couldn't compile `mp_mark_present.c`,
  `mp_config.c` or `mp_lobby.c` there because they need the engine headers. A
  Windows build is the first check of the presentation code, and playing it is
  the first real test of the no-respawn path, which no shipping mode has used.
- **"Out" means whatever the engine calls a death in a session:** a wreck, a
  drowning, or a fall. On foot (bailing out of the car) is not out.
- **The patch targets the current working tree** (including the uncommitted mp
  0.25 work), not the last commit.
- **I fixed one bug in the checker.** `run_mode_check.py` split the
  `MP_GAMEMODE_*` enum on commas *before* removing comments, so the comma in
  Cops n Robbers' comment hid any mode added after it. The patch strips comments
  first.
- **Not included:** a "last 2" announcement, a scoreboard of eliminations, and
  points for the player who caused a wreck. Each would be a good next exercise.
  The last one needs credit tracking, which Cops n Robbers already does with
  `lastCop` in `mp_mark.c`.

## Respawn and car-swap rules

Pick a shared preset instead of writing your own respawn or car-swap rules: see [RESPAWN_SWAP_FLAGS.md](RESPAWN_SWAP_FLAGS.md) (the last four fields of `MP_MODE_DESC`, mp.ini / dedi keys `respawn_preset` and `car_swap_preset`).
