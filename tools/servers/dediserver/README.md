# dediserver — a headless dedicated server for the mp mod

A real multiplayer session with **no game window**. It accepts players, hands out
ids, relays car-state and chat, **broadcasts the roster** (so every client sees who
else is in the match, on the cadence a real host uses), answers `PING` with `PONG`,
and beacons on UDP so the in-game LAN browser lists it. Use it to leave a host up for
a while, or to give a client something to join on a machine that has no game build at
all — the server is pure Python and never loads the game.

    JERICHO\MODS\mp\tools\mp_dedi.bat                 # from a checkout, the quick way
    python JERICHO/MODS/mp/tools/servers/dediserver/dediserver.py

Then join it from anywhere:

    JERICHO_dev.exe -nointro -nofmv -join 127.0.0.1
    JERICHO_dev.exe -nointro -nofmv -join 127.0.0.1:1400

## The console

Run it in a shell and it has a command line; `help` lists what it takes. When stdin
is not a terminal (a service, a container without `-it`, a captured run) it says so
once and stays out of the way — `JER_CONSOLE=on` forces it on, which is how a
supervisor (or a test) can pipe commands in.

| command | what it does |
| --- | --- |
| `status` | name, session port, city and multiplayer map, gamemode, round, rules (readable), players, uptime, beacon, master |
| `list` | connected players: id, name, address, how long connected |
| `say <text>` | one line into every player's console, prefixed `SERVER:` |
| `kick <id> [reason]` | drop a player — they always see why: "Kicked by moderator" or "Kicked by moderator: <reason>" (cut to 63 bytes); chat is told |
| `beacon [on|off]` | the LAN beacon's state, or turn it off (a LAN you do not want to appear on) |
| `master` | discovery registration: the URL, whether registered, what last happened |
| `stop` | close the server (tells players "Server shutting down", unregisters from the master) |

## Options

```
--config FILE        JSON config (default: dediserver.json beside this script; created
                     from dediserver.example.json on the first start if missing)
--port N             TCP session port (default 1318)
--name "..."         name shown in the browser / registered with the master
--city N             GameLevel the clients should load (0..3)
--arena N            which of that city's multiplayer maps (0 or 1, Vegas 0..3; the game's
                     -mp 0 / -mp 1). Default 0
--gamemode MODE      the game mode, by id or name (default 0): 0 takearide,
                     1 foxnhounds, 2 carbombtag, 3 copsnrobbers (also ride / fox /
                     bomb / cnr). An unknown mode is refused and 0 is used.
--mode-time N        round time for modes 1-3 in minutes, 1..5 (default 3)
--max-players N      slots 1..N-1 are given to clients (0 belongs to the server)
--beacon / --no-beacon
--beacon-ms N        beacon cadence (default 1000)
--idle-drop S        seconds of real silence that drop a client (0 = never)
--cops / --no-cops   police cars spawn (default: on)
--cop-difficulty N   0..2 (default 1)
--cop-immunity       cops exist but never come after anyone
--invulnerable       cars take no damage
--allow-cheats / --no-cheats
                     players may use the pause menu's cheats (immunity, invulnerability,
                     respawn, super turbo, instant car change). Default: Take a Ride only
--intermission SEC   round modes: seconds between a round ending and the next (3..30,
                     default 8; config "intermission_s", console `intermission N`)
--log-level debug|info|warning|error
--log-file FILE      also append logs to FILE
--master URL         register with a master discovery service; http://host:8100, or a
                     bare host (the port defaults to the master's 8100)
--master-name "..."  name to register (default: --name)
--master-interval S  heartbeat cadence (default 20; keep well under the master's ttl)
--advertise-host H   the address PLAYERS reach us on, if that is not the address the
                     master sees. Behind NAT this is your public IP or hostname; the
                     listing is unusable without it
--advertise-port N   the public port players dial, when the router REMAPS ours
                     (0 = --port). Only needed when the forward is not 1:1
```

The session rules are readable keys in `dediserver.json`: `"cops": true`,
`"cop_difficulty": 1`, `"cop_immunity": false`, `"invulnerable": false` (the same
defaults as an in-game host). They are packed for the wire exactly like the game's
`MP_RULES_PACK`. An older config with only the packed `"rules"` int still works (the
server logs a deprecation line); note `"rules": 0` means cops OFF, so replace it with
the readable keys to get cops.

`"allow_cheats"` (mp 0.25) decides whether players may use the pause menu's own
cheats. `null` (the default) follows the current mode: on in Take a Ride, off in
every contest, re-decided whenever a vote changes the mode. `true` or `false` forces
it for every mode.

`"allow_exit_car"` (mp 0.25) decides whether players may get out of their car.
`null` (the default) follows the current mode: allowed in Take a Ride, locked in Fox
n Hounds, Car Bomb Tag and Cops n Robbers. `true` or `false` forces it. The rule rides
every round snapshot (JPMK flags `MP_MARK_F_EXIT_SET` / `MP_MARK_F_NO_EXIT`) and the
clients lock the get-out button from it; an on-foot row in a locked match is logged.
CLI: `--allow-exit-car` / `--no-exit-car`.

In Car Bomb Tag a wreck respawns the player as usual, unless they hold the bomb: then
the bomb goes off and the round ends exactly as when the fuse runs out
(`MP_CARSTATE_BOMB_WRECK` on the holder's row; the server checks they really hold it).

CLI flags override the config file. The config file is optional — with none, the
built-in defaults are used.

## `dediserver.json`

`dediserver.json` is **yours and not tracked by git**: the repo and the release
packages ship `dediserver.example.json`, and the server copies it to
`dediserver.json` the first time it starts without one (it never overwrites an
existing file). Updates and `git pull` therefore leave your settings alone.

> **Upgrading a git checkout from before this change:** pulling the commit that
> untracks the file deletes an *unmodified* tracked `dediserver.json`, and a
> modified one blocks the checkout. Back it up first:
> `cp dediserver.json ~/dediserver.json.bak && git checkout -- dediserver.json && git checkout GETRDUN-JERICHO && git pull && cp ~/dediserver.json.bak dediserver.json`
> (run in this folder; afterwards `git status` does not list it -- it is ignored).

```jsonc
{
  "port": 1318,
  "name": "Dedicated",
  "city": 0,
  "arena": 0,               // which of the city's multiplayer maps (0/1; Vegas also 2/3;
                            // the game's -mp 0 / -mp 1). The server hosts the
                            // multiplayer map, never the full single-player city
  "password": "",           // players must enter this to join ("" = open). In the
                            // game: Join Game > Manual Connect > Password. The same
                            // as a listen host's Host settings > Password. Plain
                            // text on the wire: it keeps strangers out, nothing more.
  "gamemode": 0,            // the game mode, MP_GAMEMODE_* (mp_proto.h), id or name. 0 =
                            // TAKE A RIDE, 1 = FOX N HOUNDS, 2 = CAR BOMB TAG,
                            // 3 = COPS N ROBBERS.
                            // Optional: a file without it runs mode 0. Sent in the
                            // welcome, the start, the beacon and the master advert;
                            // see ../../../docs/GAMEMODES.md
  // "mode_time_s": 90,     // OPTIONAL (mp 0.25): modes 1-3's time in SECONDS,
                            // 30..600. Missing = "mode_time" below if set, else
                            // the mode's own default: Car Bomb Tag 60, Fox n
                            // Hounds 90, Cops n Robbers 120. --mode-time-s too.
  // "mode_time": 3,        // OPTIONAL, older: the time in whole minutes,
                            // clamped 1..5; mode_time_s wins over it. The server
                            // referees them itself (tags from the carstates it
                            // keeps) and sends JPMK; never written into your file
  "max_players": 16,        // 16 is the protocol cap (MP_MAX_PLAYERS); slot 0 is the server
  "motd": "Welcome to JERICHO - drive safe, mind the traffic.",
                            // said to each joiner as a SERVER chat line. One line only:
                            // the chat field holds 95 characters (a longer greeting
                            // WRAPS on the client's console). "" sends nothing.
  "motd_color": "#7FE8FF",  // that line's colour, "#RRGGBB"
  "beacon": true,
  "beacon_ms": 1000,
  "idle_drop_s": 30.0,      // 0 = never drop a silent client
  "live": true,             // advertise as a live match (the level is always up)
  "mod_check": 0,           // 0 = admit anyone, 1 = the enabled mod IDS must match,
                            // 2 = ids AND versions (see "Mod lists" below)
  "mods": [],               // the ids a client must have enabled when mod_check is on
  "mod_versions": {},       // id -> version, only consulted by mod_check 2
  "log_level": "info",
  "log_file": "",
  "master": "http://jerichomp.animetiddi.es:8100",  // "" disables registration.
                            // A bare host works too ("jerichomp.animetiddi.es") and
                            // means the master's own port, 8100 -- not 80.
  "master_name": "",
  "advertise_host": "",
  "advertise_port": 0,
  "master_interval_s": 20.0,
  "master_timeout_s": 5.0
}
```

**In the server browser.** The server advertises itself as DEDI (a listen host shows as LSTN), with an amber `*` when a `"password"` is set. Both flags ride the high byte of the beacon/master `rules` field (`MP_ADV_DEDICATED`, `MP_ADV_PASSWORD`), so older clients just ignore them.

## Chat commands and admins

Players type commands in chat, starting with `!` (or `/`). A command is not shown to
the other players; the reply comes back privately. `!help` lists what *you* can run.

| command | who | what it does |
| --- | --- | --- |
| `!help [command]` | everyone | the commands you can use, or one command's details |
| `!whoami` | everyone | your slot, name and **player id** |
| `!who` | everyone | who is connected (admins also see player ids and addresses) |
| `!login <password>` / `!logout` | everyone | admin for this session, if `admin_password` is set |
| `!kick <slot\|name> [reason]` | admin | remove a player; they see "Kicked by moderator <you>" or "Kicked by moderator <you>: <reason>", announced in chat and logged |
| `!cops on\|off`, `!difficulty 0-2` | admin | session rules: apply from the next level load; the discovery listing updates at once |
| `!time dawn\|day\|dusk\|night`, `!weather clear\|rain\|wet` | admin | time of day / weather, from the next level load |
| `!admin add\|remove <slot\|name\|uuid>`, `!admin list` | admin | manage the admins list; **saved to dediserver.json** |
| `!motd [text\|save]` | admin | show or set the join greeting; `!motd save` writes it to the file |
| `!say <text>` | admin | a line from the server to everyone |
| `!map <city> [mp [0-3]] [save]`, `!map mp [0-3] [save]` | admin | switch map immediately (cancels any active vote; `save` writes `dediserver.json`) |
| `!mode [id\|name] [minutes] [save]`, `!modetime <1..5>` | everyone (view) / admin (change) | show or switch game mode (`takearide`, `fox`, `bomb`, `cnr`) and round time |
| `!endround`, `!restart` | admin | end the active timed round now, or restart the current round |
| `!vote city <city>`, `!vote city <city> mp [0\|1]`, `!vote mp [0\|1]`, `!vote` / `!vote cancel` / `!endvote` | everyone / admin to cancel | vote for the full city or its multiplayer map (see below) |
| `!vote time dawn\|day\|dusk\|night`, `!vote weather clear\|rain\|wet` | everyone | vote for the time of day or the weather (see below) |
| `promote <slot\|name> [save]`, `demote <slot\|name\|uuid>` | server console only | make a connected player an admin for this server run (`save` also lists their id), or drop it (see *Making yourself an admin*) |

`map`, `mode`, `modetime`, `endvote`, `endround`, `restart`, `vote`, `cops`, `difficulty`, `time`, `weather`, `motd` and `admin` also work at the server
console; `promote` and `demote` work only there. Every admin command is logged with who ran it. Joins and leaves are
announced in chat (`"announce_joins": false` turns that off). Saving rewrites
`dediserver.json` atomically and keeps your other keys, but not comments or layout.

### Voting for a city and its multiplayer map

`!vote <city>` starts a vote for the full single-player city map. Add `mp` to
target that city's multiplayer map; the optional `0` or `1` selects an explicit
arena: `!vote city <city> mp`, `!vote city <city> mp 0`, or
`!vote city <city> mp 1`. Use `!vote mp [0-3]` to change only the multiplayer
map in the current city. The legacy `!vote <city>` form selects the full city map.
One vote per player id. The vote passes when the configured threshold is met, or
fails after its duration; admins can use `!vote cancel`.

The session's `map_mode` setting is `"city"` or `"mp"`. The server publishes the
corresponding map shape in `WELCOME.mpLevel` and `MP_SESSION.spare`; the arena
index applies only to multiplayer maps. On a pass, city, map mode, and arena are
persisted and the discovery listing updates. Everyone is then disconnected with
the KICK rejoin flag so clients reconnect into the requested map.

**Runtime validation still matters for full-city sessions:** this path changes the
published map-shape bit to the full-city value, but the dedicated-server's game
lifecycle has historically been tested primarily with multiplayer arenas. Confirm
that the full city remains active and doesn't auto-end on the target game build
before deploying it publicly.

### Voting for the time of day and the weather

`!vote time dawn|day|dusk|night` and `!vote weather clear|rain|wet` work like a map
vote: one vote per player id, the same threshold, duration and cooldown, and one
vote of any kind at a time. On a pass the value is saved to `dediserver.json`
(`"time_of_day"` / `"weather"`), the discovery listing updates, and everyone is
reconnected with the rejoin flag so the level reloads with it (the game reads both
only at level load). The in-game host runs the same `!vote time` / `!vote weather`
and relaunches its level the way its map vote does.

Keys: `"vote"` (`false` turns `!vote` off), `"vote_duration"` (seconds, 30),
`"vote_threshold"` (fraction that must be exceeded, 0.5), `"vote_cooldown"` (15),
`"vote_time_weather"` (`false` keeps map votes but turns time/weather votes off).

### Map rotation

`"rounds_per_map"` (default `0`, off): after that many rounds end on one map,
the server announces the next stop, waits 4 s, switches and reconnects everyone
(the same rejoin as a vote). `"rotation"` is the ordered list of stops, each
`"chicago mp 0"`, `"havana mp 1"`, `"vegas city"`, or
`{"city": 1, "map_mode": "mp", "arena": 0, "area": -1}`. Without it the order is
every city's multiplayer maps, city by city (Vegas MP 2 and 3 included, but skipped
while any player lacks their files). `area` is reserved for stops
inside one map (arenas within the big city map) and must be `-1` for now. A
rotation step is never saved: `dediserver.json` is not rewritten, and neither key
is added to it (both default in code). A vote resets the round count. The
listen host's mp.ini `rounds_per_map` follows the same default order.

Session settings in `dediserver.json`: `"city"` (`0`-`3`) and `"arena"` (`0`/`1`,
the city's multiplayer maps; Vegas also 2/3), `"map_mode"` (`"city"` or `"mp"`), `"time_of_day"` (`dawn`, `day`, `dusk`, `night`)
and `"weather"` (`clear`, `rain`, `wet`), or `--city` / `--arena` /
`--time-of-day` / `--weather`. Players read them (and the cops rules) as they load a
level, so a change reaches a player the next time they join or load.

### Making yourself an admin

1. Get your player id, a UUID such as `0f8e2a4c-1d3b-4a5e-9c7d-112233445566`. Your
   game creates it at first launch and keeps it in `JERICHO/CONFIG/player.id`.
   Any of these shows it:
   - join any server and type `!whoami`;
   - the game log, line `[mp] player id ...` at launch;
   - `python JERICHO/MODS/mp/tools/player_id.py` in the game folder (or give it the
     path of a `player.id` copied from the player's PC).
2. Put it in `dediserver.json`: `"admins": ["0f8e2a4c-1d3b-4a5e-9c7d-112233445566"]`
   (dashed or plain hex, any case). Restart the server.
3. When you join it says *You are an admin on this server*. From then on you can
   add others in game with `!admin add <name>`.

Or set `"admin_password"` and use `!login <password>` (3 wrong tries in 60 s lock
`!login` for 5 minutes).

From the server console, `promote <slot|name>` makes a connected player an admin for
the rest of this server run, and `demote <slot|name|uuid>` takes it away (`list`
shows the slots). A promotion is remembered by player id, so it survives the
reconnect a map, time or weather change forces, and ends when the server stops;
`promote <slot|name> save` also lists the id in `"admins"`, like `!admin add`.
`demote` on a listed admin removes the id from `"admins"` and saves, so it sticks.
A player whose game sends no player id can be promoted for that connection only.
An in-game admin cannot run `promote`/`demote`. Admin is always decided by the
server from the connection a line arrives on; nothing a client sends can claim it.
`!login` is remembered the same way for the run; `!logout` ends it.

**Security:** there is no account server. The player id is a *bearer secret*:
anyone who copies your `CONFIG/player.id` is "you" to this server. Game traffic is not
encrypted, so the id and a `!login` password can be read by anyone on the network
path. The file is obfuscated and checksummed so it can't be casually read or
edited, but the key ships in the game, so that is not real protection. Fine for a hobby server; don't reuse the password anywhere else.

## Plugins

The server is a small core (`dedi/core.py`) plus plugins. Built-ins live in
`dedi/builtin/` (`commands`, `admin`); your own go in `plugins/` beside
`dediserver.py` (or the folder named by `"plugins_dir"`). Updates add files but do
not delete yours (keep your own names; `example_hello.py` is overwritten).

```json
"plugins": null,                 // null = every plugin found, built-ins first
"plugins_disabled": ["example"], // ... minus these
"plugins_dir": "plugins"
```

`modes` (on by default) names the session's mode and switches it like a listen
host's lobby. `!mode` shows it to anyone; an admin or the console runs
`!mode <id|name> [minutes] [save]` or `!modetime <1..5>`. A switch restarts the
round state and the referee at round 0 of the new mode and has every player
rejoin (as a map rotation does), since a dedicated server is always mid-match and
a listen host also only changes mode in its lobby. `save` writes `gamemode` and
`mode_time` back into the config file. Plugins can call
`server.set_gamemode(mode, minutes=None, rejoin=True)`.

### Example configs, one per game mode

`configs/` holds a ready-to-run file for each mode. Copy one and edit the name,
admins and password:

| file | mode | notes |
| --- | --- | --- |
| `configs/takearide.json` | 0 Take a Ride | free roam, 16 players, AI police on |
| `configs/foxnhounds.json` | 1 Fox n Hounds | 3 min, 8 players, AI police off, 3 rounds a map |
| `configs/carbombtag.json` | 2 Car Bomb Tag | 2 min fuse, 8 players, AI police off, 3 rounds a map |
| `configs/copsnrobbers.json` | 3 Cops n Robbers | 4 min getaway, 8 players, player cops only (set `"cops": true` for AI backup), 3 rounds a map |

    python dediserver.py --config configs/copsnrobbers.json

Each file's `_comment` key explains the mode; the server ignores keys it does not
know. Modes 1-3 need two players with cars before round 1 starts.

`"plugins": ["commands", "admin", "mine"]` loads exactly those, in that order. A
plugin that fails to import or raises is logged and disabled; the server keeps
running. The console's `plugins` command shows what loaded and what was disabled.

### Writing one

A plugin is a `.py` file; every hook is optional. `plugins/example_hello.py`
(disabled by default) is a working starting point:

```python
ENABLED_BY_DEFAULT = False      # only load when listed in "plugins"
_server = None

def on_load(server):            # server: dedi.plugins.ServerAPI
    global _server
    _server = server
    server.register_command("hello", lambda caller, args: "hello, %s!" % caller.name)

def on_player_join(player):     # player.id .name .addr .player_id .admin .state
    _server.send_private(player, "Welcome, %s!" % player.name)

def on_chat(player, text):      # return True to swallow the line
    return False
```

Hooks: `on_load(server)`, `on_unload()`, `on_player_join(player)`,
`on_player_leave(player)`, `on_chat(player, text)`, `on_tick()` (about once a
second). `server` offers `players()`, `find_player(slot|name)`,
`send_private(player, text, color)`, `broadcast(text, color)`, `kick(player, reason=None, by="admin", announce=True)` (a reason is shown to the player as "Kicked by <by>: <reason>"),
`config_get/config_set`, `set_rules(cops=, cop_difficulty=, cop_immunity=,
invulnerable=)`, `set_cops`, `set_difficulty`, `set_city(city)`,
`set_arena(arena)`, `set_session(time_of_day=, weather=)`, `save_config(*keys)`,
`readvertise()`, `log`, and
`register_command(name, handler, admin=False, help="", console=False)` where
`handler(caller, args)` returns the reply text. Hooks run on the server's threads:
keep them quick and don't block.

## Mod lists

The client sends its **mod manifest** in the handshake, and this server applies the
same policy the game's own host does:

| `mod_check` | what it does |
| --- | --- |
| `0` (default) | admit anyone. A mismatch is not an error; set the below if it is |
| `1` | every id in `core_mods` **must** be enabled; `mods`, when non-empty, is the exact enabled set |
| `2` | as 1, **and** the versions in `mod_versions` must match |

The shipped example sets `mod_check: 1` and
`core_mods: ["mp", "carhacks", "pedhacks"]` — the multiplayer suite every client
needs. `bake` (and the old id `d1cars`) is tooling and is ignored even if listed.
That is the *minimum*: optional modules such as crumple may be enabled
beside them, and the core suite is ordered first in the client's `modlist.ini`
(the game rewrites the order on join; see `jer_manager_normalize_core`). Leave
`mods` empty unless you want to forbid extras as well.

A server that names neither `core_mods` nor `mods` matches everyone.
A client that does not match is refused with `REJECT: MODS` and the text "mod list
does not match the server", which the game shows as a toast — and the refusal is
written so the reason actually arrives (the socket is half-closed before it is
closed; see TESTING.md F3).

**What it does not do:** there is no `modHash` in the registration, so a browser
cannot pre-warn about a mismatch — the check happens at join. The dedi logs what
each client declared (`declares mods: mp 0.1.0, carhacks 1.0.0`) and the verdict
(`modsMatched`), which is what to read when someone says they were refused.

**Text chat** is relayed: a client's `JPCX` line goes to every other client, and
`say <text>` in the console sends one from the server itself (`SERVER: ...`).

## Docker

On a server or VPS, [`../docker-compose.yml`](../docker-compose.yml) runs this and
the master together (`docker compose up -d --build`), with `--port`, `--name`,
`--master` and `--advertise-host` set from the environment. See
[`../README.md`](../README.md#running-it-on-a-server-docker).

## Ports

| Port | Protocol | Direction | Needed for |
| --- | --- | --- | --- |
| `port` (1318) | TCP | **inbound** | the session itself — every client connects here |
| `port` (1318) | UDP | inbound + outbound | the LAN discovery beacon, so the in-game browser lists the server |
| master port (8100) | TCP | **outbound** | only with `--master`: registering for the internet listing |

* **LAN play:** open nothing. The beacon and the session both work on the local
  network as-is.
* **Internet play (direct connect):** forward **TCP 1318** to the server. Add
  **UDP 1318** only if you also want LAN clients on the server's own network to
  find it in the browser; it is not needed for internet clients.
* **Internet listing:** with `--master`, the server makes an outbound TCP
  connection to the master, so no inbound port for that. Players reach it from
  the game's **Multiplayer -> Online** screen, which lists the master's servers
  once `master_url` is set in `mp.ini`.
  * **Behind NAT, set `--advertise-host`** (your public IP or hostname). The
    master records the address it sees the registration come FROM, which behind
    NAT is the server's private address -- the listing would name somewhere no
    player can reach. This does not affect LAN play: the beacon's address is
    taken from the packet, not from the listing.
  * Forward the **session port (TCP)** on the same address. `advertise_host` says
    WHERE to connect. The port in the listing is `--port`, unless the router hands
    out a different public port -- then `--advertise-port` says what players dial.

## Running it for a long time

* **It is self-contained.** No game, no assets, no display. Run it on any machine
  with Python 3.
* **Log to a file.** Set `log_file` (or `--log-file`) so a dropped client is
  still legible in the morning; the file is appended, never truncated.
* **`--idle-drop 0`** if you would rather never drop a quiet client than drop a
  client that is merely paused or loading. The default (30 s) matches the game's
  own idle timeout. A dropped player is told "Kicked for idling".
* **Restart on crash** with whatever your platform offers (a service unit, a
  `while true` loop, Task Scheduler). It is stateless: a restart is just a fresh
  session. If it registered with a master, it re-registers on start.
* **A clean stop unregisters.** `Ctrl-C`, `SIGTERM` or Windows `Ctrl-Break` closes
  the sockets and removes the server from the master's listing at once, instead of
  leaving it to lapse.

## Reading the log

Every line is timestamped and levelled. The ones that matter:

```
[INFO] listening on TCP/1318 (city 0, multiplayer map 0, up to 8 players); Ctrl-C to stop
[INFO] player 1 'Bob' joined from 192.168.1.44:53120 (mods=2, build 0x74cc)
[INFO] player 1 'Bob' left (0/8)
[WARNING] player 1 'Bob' timed out (30s silent)
[WARNING] refused 192.168.1.44:53122: server is full (8/8)
[INFO] registered with master http://master.example.com:8100 as 203.0.113.5:1318
[WARNING] master ... unreachable (...); retrying in 4s
```

A client that **never** appears has a transport problem (firewall, wrong address).
A client that joins and then leaves on its own has a client-side problem. That
distinction is the whole point of logging joins and leaves.

## The round state

The server referees the round (`dedi/roundstate.py`, the Python twin of the game's
`mp_round.c`). It is a match in progress from the moment it starts, so round 1 is
live from then. Each joiner gets the `JPRD` snapshot right after its WELCOME and
START, everyone gets it when a player joins or leaves, and it rides the roster's
2-second cadence. For Take a Ride every player is playing, on no team, with score 0,
and the round never ends. `status` shows the round. No config key controls it.

## Liveness

The server answers a client's `PING` with a `PONG` echoing the tick, and pings on
its own timer so a quiet client is never given up just for being quiet. A client
that gets nothing after the handshake drops itself at its idle timeout; the server
does the same after `idle_drop_s`.

## Testing

`../rigs/test_e2e.py` starts this server and the master together on loopback and
checks registration, heartbeat, a client handshake, re-registration after a
master restart, and unregister-on-shutdown — no game, no assets:

```sh
python JERICHO/MODS/mp/tools/servers/rigs/test_e2e.py
```

`test_modes.py` covers the game-mode scaffold: `gamemode` defaults to 0 (TAKE A
RIDE), a config without the key still loads, no mode keys were added to the
defaults, and the `modes` plugin stays off unless named:

```sh
python JERICHO/MODS/mp/tools/servers/dediserver/test_modes.py
```

`test_round.py` covers the round state (`JPRD`, proto 22; the wire is proto 24)
over a real socket: a joiner gets ROSTER, WELCOME, START and then round 1 live
with every player playing, no team and score 0; joins and leaves reach everyone
at once; a client's own `JPRD` is never forwarded; proto-21 and proto-22 HELLOs
are refused. `test_marks.py` covers Fox N Hounds and Car Bomb Tag (`JPMK`): two
players start a round, carstate contacts tag, a client's `JPMK` is never
forwarded, the clocks win and lose, and `mode_time` is optional:

```sh
python JERICHO/MODS/mp/tools/servers/dediserver/test_round.py
python JERICHO/MODS/mp/tools/servers/dediserver/test_marks.py
```

### Vegas MP 2 and 3

Vegas has two extra multiplayer maps (MP 2 and MP 3, the cut Ghost Town / North Las
Vegas regions). They are not in the retail mission list: each player's own
`BAKE_D1_CARS` builds them from their `DRIVER2/MISSIONS/MISSIONS.BLK`
(`tools/make_vegas_arenas.py`). The game reports whether it has them when it joins
(the hello's `JPAR` block), and the server only rotates or votes to them while every
player does. The server itself needs no game data for this.
