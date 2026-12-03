"""dedi.core -- the dedicated server itself: config, session loop, beacon, master
registration and the operator console. dediserver.py is the entry point.
"""
from __future__ import annotations

import argparse
import json
import math
import os
import random
import re
import socket
import struct
import sys
import threading
from urllib.parse import urlsplit
import time
import urllib.error
import urllib.request

HERE = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))   # .../servers/dediserver
sys.path.insert(0, os.path.dirname(HERE))                            # .../servers (serverkit)

from serverkit import (LEVELS, Console, Log, apply_overrides, upgrade_config,   # noqa: E402
                       duration, install_signals, load_config)

TOOLS = os.path.dirname(os.path.dirname(HERE))      # .../mp/tools
SERVERS = os.path.dirname(HERE)                      # .../mp/tools/servers
sys.path.insert(0, TOOLS)
sys.path.insert(0, SERVERS)
import mp_test as m            # noqa: E402  the single Python source of truth
from dedi import relay   # noqa: E402  hit / colour / channel routing
from dedi.roundstate import RoundState   # noqa: E402  the round state (MP_TAG_ROUND)
from dedi import markref                 # noqa: E402  Fox N Hounds / Car Bomb Tag (MP_TAG_MARK)
from dedi.plugins import CONSOLE, Player, PluginManager, tick_loop   # noqa: E402
import proto_check            # noqa: E402  the wire-mirror guard


# ------------------------------------------------------------------------ config
DEFAULTS = {
    "port": 1318,
    "name": "Dedicated",
    "city": 0,                 # GameLevel the clients should load (0..3)
    "arena": 0,                # multiplayer arena index 0..3 (the game's -mp N; proto 24)
    "map_mode": "mp",        # "city" for the full single-player city, "mp" for multiplayer
    "gamemode": 0,
    "max_players": 16,         # a client takes a slot 1..max_players-1 (0 is the server);
                               # 16 is the protocol's cap (MP_MAX_PLAYERS)
    "motd": "",                # said to each joiner as a SERVER chat line ("" = nothing).
                               # One line: the wire field holds 95 characters.
    "motd_color": "#7FE8FF",   # that line's colour, "#RRGGBB". It rides in the chat
                               # frame's reserved bytes, so an older client just
                               # prints the default colour instead of failing.
    "beacon": True,            # advertise on UDP so the LAN browser lists us
    "beacon_ms": 1000,
    "idle_drop_s": 30.0,       # real silence before a client is dropped (0 = never)
    "live": True,              # advertise as a live match (the level is always up)
    # Session rules, readable (packed for the wire with MP_RULES_PACK's layout,
    # mp_proto.h). Defaults match an in-game host (mp_config.c): cops on, difficulty 1.
    "cops": True,              # police cars spawn at all
    "cop_difficulty": 1,       # 0..2 (MP_COP_DIFF_MAX)
    "cop_immunity": False,     # cops exist but never come after anyone
    "invulnerable": False,     # cars take no damage
    "allow_cheats": None,      # the pause menu's cheats (immunity, invulnerability,
                               # respawn, super turbo, instant car change): null = the
                               # mode's default (on in Take a Ride only), true/false forces
    "allow_exit_car": None,    # may players get out of their car (mp 0.25): null = the
                               # mode's default (Take a Ride only; Fox n Hounds, Car Bomb
                               # Tag and Cops n Robbers keep everyone in), true/false forces.
                               # Sent on JPMK (MP_MARK_F_EXIT_SET / NO_EXIT); the clients
                               # lock the get-out button, and an on-foot row in a locked
                               # match is never counted (mark_carstate_round)
    "respawn_preset": None,    # shared respawn rule for the round modes (mp 0.25, mp_mode.h):
                               # "free" (anytime) | "round" (held between rounds: today's
                               # default) | "delay" (Respawn in 5) | "between" (out until the
                               # next round); null = the mode's own. Sent on JPMK flags.
    "car_swap_preset": None,   # shared car-swap rule: "round" (a pick is saved for the next
                               # respawn / round: today's default) | "free" | "locked"; null = the mode's own
    "intermission_s": 8,       # round modes: seconds between a round ending and the next
                               # one's countdown (3..30; the in-game host's lobby row too)
    # Plugins (dedi/plugins.py; README "Plugins"). null = every plugin found, minus
    # plugins_disabled and any marked ENABLED_BY_DEFAULT = False; a list = exactly
    # those, in order. plugins_dir is relative to this server's folder.
    # The session's time of day and weather, by name (the engine's own lists:
    # FEmain.c TimeOfDayNames / WeatherNames). Read by a client as it loads.
    "time_of_day": "day",      # dawn | day | dusk | night
    "weather": "clear",        # clear | rain | wet
    "announce_joins": True,    # announce plugin: "X joined/left" as server chat
    "plugins": None,
    "plugins_disabled": [],
    "plugins_dir": "plugins",
    # admin plugin: player ids (from !whoami) that are admins on join, and an
    # optional shared password for !login ("" = no password logins).
    "password": "",           # players must send it to join ("" = open). Plain text on
                               # the wire, like the listen host's [mp] host_password.
    "admins": [],
    "admin_password": "",
    "log_level": "info",
    "log_file": "",
    # master discovery (optional). master = "" disables registration.
    "master": "http://jerichomp.animetiddi.es:8100",   # "" disables registration
    "master_name": "",
    "advertise_host": "",     # public address players reach us on ("" = the address we register from); set this behind NAT
    "advertise_port": 0,      # public port players dial (0 = our session port); set this when the router REMAPS it
    "mod_check": 0,            # 0 = admit anyone, 1 = ids must match, 2 = ids AND versions
    "core_mods": [],           # ids every client MUST have enabled (the core suite)
    "mods": [],                # when non-empty, the exact enabled-id set (no extras)
    "mod_versions": {},        # id -> version, consulted only by mod_check 2
    "master_interval_s": 20.0, # heartbeat cadence; keep well under the master's ttl
    "master_timeout_s": 5.0,
}

# How often the roster is re-broadcast. mp_session.c sends it every 120 frames,
# which is ~2s at 60 fps -- the same cadence a real host uses, so a client sees
# peers appear and leave on the timing it was written against.
ROSTER_REFRESH_S = 2.0

# Map shape published in MP_WELCOME.mpLevel and bit 0 of MP_SESSION.spare:
# 0 = full city (single-player map), 1 = multiplayer map. Arena selects MP map 0/1.
MAP_MODE_CITY = "city"
MAP_MODE_MP = "mp"

# The timer modes (Fox N Hounds / Car Bomb Tag, proto 23). "mode_time" is an OPTIONAL
# key -- minutes, 1..5 -- deliberately NOT in DEFAULTS, so upgrade_config never writes
# it into an operator's file; missing or unreadable means 3 (mode_minutes).
MARK_TICK_S = 0.1          # how often the referee is stepped
REJOIN_QUIET_S = 55.0      # mp_session.c MP_REJOIN_QUIET_MS (52.5 s): a city-change rejoin is no join/leave
MARK_SEND_LIVE_S = 1.0     # JPMK cadence while a round is live (the host: 30 frames)
MARK_SEND_IDLE_S = 4.0     # ...and otherwise (the host: 120 frames)
TAG_RADIUS = 900           # mp_session.c MP_HIT_RADIUS: car body scale, world units
TAG_MIN_CLOSING = 4        # mp_session.c MP_HIT_MIN_CLOSING: whole units per frame
TAG_ARM_S = 4.0            # mp_session.c MP_HIT_ARM_FRAMES (120) at 30 Hz: a spawn bump is no tag
TAG_ROW_FRESH_S = 0.5      # the other car's row must be this recent to compare against
TAG_REPORT_RADIUS = 1200   # a client's JPHI claim: a car length plus the link lag (mp 0.25; was 1800)
# mp 0.25: Fox n Hounds / Car Bomb Tag tag only when the two car BODIES touch -- a
# box per car (half length x half width, turned by its heading) plus a small margin
# for the rows' age -- not when the centres are within TAG_RADIUS, which passed the
# mark on near misses alongside.
TAG_HALF_LEN = 560         # world units: about a Driver 2 car's colBox.vz
TAG_HALF_WIDTH = 240       # ...and colBox.vx
TAG_TOUCH_MARGIN = 80      # added to each box: two rows' worth of lag
FIXEDH = 4096              # the velocity fix point (1 world unit/frame << 12)
HIT_PUSH = 60              # mp_session.c MP_HIT_PUSH: per-cent of the closing speed
HIT_MAX_PUSH = 20          # mp_session.c MP_HIT_MAX_PUSH: whole units/frame


def mode_minutes(cfg):
    """The timer modes' time: cfg "mode_time" (minutes), missing/bad -> 3, clamped 1..5."""
    try:
        v = cfg.get("mode_time")
        return markref.clamp_minutes(int(v)) if v is not None else m.MARK_MINUTES_DEFAULT
    except (TypeError, ValueError):
        return m.MARK_MINUTES_DEFAULT


def mode_seconds(cfg, gamemode):
    """mp 0.25: a round mode's time in seconds. cfg "mode_time_s" (30..600) wins;
    else the old "mode_time" minutes; else the mode's own default (Car Bomb Tag 60,
    Fox n Hounds 90, Cops n Robbers 120)."""
    try:
        v = cfg.get("mode_time_s")
        if v is not None:
            return markref.clamp_seconds(int(v))
    except (TypeError, ValueError):
        pass
    if cfg.get("mode_time") is not None:
        return mode_minutes(cfg) * 60
    return markref.default_seconds(gamemode)


def car_pose(row):
    """(x, y, z, vx, vy, vz) from a kept MP_CARSTATE_ENTRY, or None when on foot."""
    f = m.CARSTATE_ENTRY.unpack(row)
    if f[3] == 0xFF:                 # model MP_CARSTATE_NO_CAR: on foot, no car to tag
        return None
    return f[9], f[10], f[11], f[16], f[17], f[18], f[12]   # ..., heading (hd.direction)


def boxes_touch(a, b, half_len=TAG_HALF_LEN, half_width=TAG_HALF_WIDTH, margin=TAG_TOUCH_MARGIN):
    """Do two car bodies touch? Each is a box on the ground (x, z) turned by its
    heading (0..4095 = a full turn; forward is (sin, cos)), half_len x half_width,
    each grown by `margin`. A separating-axis test over the four box axes."""
    if a is None or b is None:
        return False
    dx, dz = b[0] - a[0], b[2] - a[2]
    axes = []
    boxes = []
    for pose in (a, b):
        ang = (pose[6] if len(pose) > 6 else 0) * (2.0 * math.pi / 4096.0)
        fwd = (math.sin(ang), math.cos(ang))
        side = (math.cos(ang), -math.sin(ang))
        axes += [fwd, side]
        boxes.append((fwd, side))
    hl, hw = half_len + margin, half_width + margin
    for n in axes:
        dist = abs(dx * n[0] + dz * n[1])
        reach = 0.0
        for fwd, side in boxes:
            reach += hl * abs(fwd[0] * n[0] + fwd[1] * n[1]) + hw * abs(side[0] * n[0] + side[1] * n[1])
        if dist > reach:
            return False
    return True


def contact_between(a, b, radius=TAG_RADIUS, min_closing=TAG_MIN_CLOSING, boxes=False):
    """The carstate tag test: cars within `radius` and closing at >= `min_closing`
    whole units/frame (mp_session.c MpContactNormal's units). `min_closing` None
    skips the closing test (a client's report already passed its own)."""
    if a is None or b is None:
        return False
    dx, dy, dz = b[0] - a[0], b[1] - a[1], b[2] - a[2]
    d = math.sqrt(dx * dx + dy * dy + dz * dz)
    if d == 0 or d > radius:
        return False
    if boxes and not boxes_touch(a, b):
        return False
    if min_closing is None:
        return True
    closing = ((a[3] - b[3]) * dx + (a[4] - b[4]) * dy + (a[5] - b[5]) * dz) / d / FIXEDH
    return closing >= min_closing


def contact_strength(a, b):
    """Cops n Robbers' hit strength from two poses: mp_session.c MpContactPush's
    push (60% of the closing speed, whole units/frame, capped at 20); 0 = none."""
    if a is None or b is None:
        return 0
    dx, dy, dz = b[0] - a[0], b[1] - a[1], b[2] - a[2]
    d = math.sqrt(dx * dx + dy * dy + dz * dz)
    if d == 0:
        return 0
    closing = abs(((a[3] - b[3]) * dx + (a[4] - b[4]) * dy + (a[5] - b[5]) * dz) / d / FIXEDH)
    return min(HIT_MAX_PUSH, int(closing) * HIT_PUSH // 100)


def impulse_strength(impulse):
    """A JPHI's impulse (normal * push << 12) back to its push, capped."""
    v = math.sqrt(sum(float(c) * c for c in impulse)) / FIXEDH
    return max(0, min(HIT_MAX_PUSH, int(v)))


def flat_dist(a, b):
    return math.hypot(b[0] - a[0], b[2] - a[2])


CONFIG_NAME = "dediserver.json"
EXAMPLE_NAME = "dediserver.example.json"   # tracked; dediserver.json is the operator's, untracked


def ensure_config(path, example):
    """Create `path` from `example` when it does not exist yet; NEVER touches an
    existing file (O_EXCL: a file that appears meanwhile wins too). Returns a line
    to log, or None when nothing was done."""
    if os.path.exists(path) or not os.path.exists(example):
        return None
    with open(example, "rb") as f:
        data = f.read()
    try:
        fd = os.open(path, os.O_WRONLY | os.O_CREAT | os.O_EXCL, 0o644)
    except FileExistsError:
        return None
    with os.fdopen(fd, "wb") as f:
        f.write(data)
    return "created %s from %s -- edit it to configure this server" % (path, os.path.basename(example))


def parse_manifest(payload):
    """The MP_MOD_INFO rows that ride after an MP_HELLO, as [(id, version, enabled)].

    The manifest travels INSIDE the hello frame rather than as its own message, so a
    short payload is not an error -- it is a client with no mods to declare.
    """
    body = m.HELLO.size
    rows = []
    # modCount rows and no more: the optional JPID / JPVR blocks follow them, and
    # reading every whole row in the payload (as this once did) would take a long
    # enough trailer for a mod. Older servers still do, which is why the game keeps
    # the trailer under one row (mp_proto.h MP_HELLO_VER_MAX).
    count = (len(payload) - body) // m.MODI.size
    if len(payload) >= body:
        count = min(count, m.HELLO.unpack_from(payload, 0)[5])

    for i in range(0, count):
        chunk = payload[body + i * m.MODI.size:body + (i + 1) * m.MODI.size]

        try:
            mod_id, version, enabled, _res = m.MODI.unpack(chunk)
        except Exception:
            break

        rows.append((mod_id.split(b"\0")[0].decode("latin1", "replace"),
                     version.split(b"\0")[0].decode("latin1", "replace"),
                     enabled))

    return rows


def mods_match(declared, required, versions, level, core=None):
    """The mod-check policy, exactly as the real host applies it, plus CORE mods.

    level 0 admits anyone. Above it:
      * every id in `core` MUST be enabled (the multiplayer suite: mp, carhacks,
        pedhacks). Optional modules are allowed beside them;
      * `bake` and its old id `d1cars` are tooling, never a join requirement,
        even if a config still lists them in core_mods or mods;
      * if `required` is non-empty, the enabled set must equal it exactly;
      * level 2 also compares the versions named in `versions`.

    `core` is what makes a dedicated server's preconfiguration meaningful: the
    core suite is mandatory, and a team can add optional modules (crumple, ...)
    without having to name every one of them. A server that names neither core
    nor required modules still matches everyone.
    """
    tooling = ("bake", "d1cars")

    if int(level) <= 0:
        return True

    have = set(mod_id for mod_id, _ver, enabled in declared
               if enabled and mod_id not in tooling)
    need = set(core or ()) - set(tooling)

    if need and not need <= have:
        return False

    if required and have != (set(required) - set(tooling)):
        return False

    if int(level) >= 2:
        for mod_id, version, enabled in declared:
            if (enabled and mod_id not in tooling and mod_id in versions
                    and versions[mod_id] != version):
                return False

    return True


def _is_command(line):
    """A chat COMMAND: '!' or '/' then a non-space, non-'!'/'/' character (the
    commands plugin's test, and the C host's MpChatIsCommand)."""
    return len(line) >= 2 and line[0] in "!/" and line[1] not in " !/"


def _mask_command(line):
    """The command word only, with any arguments shown as ****: "!login ****"."""
    parts = line.split(None, 1)
    return parts[0] + (" ****" if len(parts) > 1 else "")


def _chat_chunks(text, limit=95):
    """Split a server line into MP_CHAT-sized pieces (95 bytes + NUL), at spaces
    where possible and never inside a UTF-8 sequence. A line longer than one frame
    used to be cut at byte 95; now it goes out as several chat lines, which the
    client stacks and wraps -- same frame, same protocol."""
    data = text.encode()
    out = []
    while data:
        if len(data) <= limit:
            out.append(data)
            break
        cut = data.rfind(b" ", limit // 2, limit + 1)
        if cut <= 0:
            cut = limit
            while cut > 0 and (data[cut] & 0xC0) == 0x80:   # not mid-character
                cut -= 1
        out.append(data[:cut].rstrip())
        data = data[cut:].lstrip(b" ")
    return out


def _ink_bytes(value):
    """A config colour ("#RRGGBB", or "RRGGBB") as the three bytes the chat frame carries.

    Anything unparsable becomes the near-white a chat line uses by default: a typo in
    a config file should cost a colour, not the motd. Black is never a fallback --
    it would be invisible against the console.
    """
    text = (value or "").strip().lstrip("#")

    try:
        if len(text) >= 6:
            v = int(text[:6], 16)
            return ((v >> 16) & 0xFF, (v >> 8) & 0xFF, v & 0xFF)
    except ValueError:
        pass

    return (240, 240, 240)


def normalise_host(value):
    """A registration host, cleaned: no scheme, no path, no port, no trailing dot.

    `advertise_host` is what players DIAL, and it is easy to fill in with the URL you
    have in your head -- "https://play.example.net/" -- which reads correctly and
    lists wrongly: the master stores what it is given, so the address in every
    client's browser becomes the scheme plus the name, and nothing can resolve it.
    Only what cannot be part of a host is removed; nothing is guessed.
    """
    host = (value or "").strip()

    if "://" in host:
        host = host.split("://", 1)[1]

    host = host.split("/", 1)[0].split("?", 1)[0].strip().rstrip(".")

    # a port here is a mistake the operator means well by -- the port has its own key
    if host.count(":") == 1:
        name, _, tail = host.partition(":")

        if tail.isdigit():
            host = name

    return host


def is_private_host(host):
    """Is this an address that only works on the machine that owns it?

    A dedicated server and a master on the SAME box is a good arrangement, and it
    has one trap: point `master` at 127.0.0.1 (the obvious choice, since it is right
    there) and the master honestly records the address it saw -- 127.0.0.1 -- and
    lists THAT to every internet client, none of whom can dial it.
    """
    host = (host or "").strip().lower()

    if host in ("localhost", "::1"):
        return True

    try:
        ip = socket.inet_aton(host)          # IPv4 only
    except OSError:
        return False                          # a name: the operator's business

    a, b = ip[0], ip[1]

    return (a == 0 or a == 127 or a == 10
            or (a == 172 and 16 <= b <= 31)
            or (a == 192 and b == 168))


def master_base(url):
    """The master's base URL, with the defaults filled in.

    A bare host used to become `http://host` and then connect to port 80, where
    nothing is listening -- so a config that looked right registered nowhere, and
    the failure was a connect error in a log nobody was reading. The scheme and the
    port are the master's defaults now; a URL that names either keeps it.
    """
    url = (url or "").strip().rstrip("/")

    if not url:
        return ""

    if "://" not in url:
        url = "http://" + url

    parts = urlsplit(url)
    host = parts.hostname or ""

    if not host:
        return ""

    return "%s://%s:%d" % (parts.scheme or "http", host, parts.port or 8100)


# ---------------------------------------------------------------------- the server
# Bytes on each client's link, both ways, for the scoreboard's rx / tx (MP_TAG_STATS):
# conn -> [rx, tx, since]. Every frame this server sends goes through _send.
_NET = {}


def _net(conn):
    st = _NET.get(conn)
    if st is None:
        st = _NET[conn] = [0, 0, time.monotonic()]
    return st


# The roster each connection was last SENT: (rows, previous rows, when it changed).
# A client cuts its traffic band from the last roster it got, not from who is
# connected right now, so the band check uses this (relay_peer_state).
_ROSTER_N = {}
_ROSTER_LOCK = threading.Lock()


def _send(conn, tag, payload=b""):
    m.send_frame(conn, tag, payload)
    _net(conn)[1] += m.ENV.size + len(payload)
    if tag == m.TAG["roster"] and payload:
        with _ROSTER_LOCK:
            cur = _ROSTER_N.get(conn)
            if cur is None or cur[0] != payload[0]:
                _ROSTER_N[conn] = (payload[0], cur[0] if cur else None, time.monotonic())


def _roster_counts(conn):
    """The roster sizes a client may be cutting its band from: the last one sent,
    and for ROSTER_REFRESH_S after a change the one before (frames already in
    flight when the new roster went out). None before any roster was sent."""
    with _ROSTER_LOCK:
        cur = _ROSTER_N.get(conn)
    if cur is None:
        return None
    if cur[1] is not None and time.monotonic() - cur[2] < ROSTER_REFRESH_S:
        return [cur[0], cur[1]]
    return [cur[0]]


def _ms32():
    """A millisecond clock in the PING tick's 32 bits (the host uses its own clock)."""
    return int(time.monotonic() * 1000) & 0xFFFFFFFF


class Dedicated:
    def __init__(self, cfg, log):
        self.cfg = cfg
        if "rules" not in cfg:
            resolve_rules(cfg, set(cfg))     # built from readable keys (tests, embedders)
        self.log = log
        self.lock = threading.Lock()
        self.clients = {}        # conn -> {"id", "name", "addr"}
        self.cars = {}           # playerId -> one MP_CARSTATE_ENTRY
        self.colors = {}         # playerId -> its MP_COLOR_ENTRY (8 bytes), the owner's word
        self.ped_models = {}     # playerId -> MP_PED_MODEL_* last reported by the owner
        self.stop = threading.Event()
        self.started = time.time()

        # The round state (proto 22). This server is a match in progress from the
        # start -- every joiner gets a START -- so round 1 is live from here.
        self.round = RoundState(int(cfg.get("gamemode", 0) or 0))
        # A timer mode (Fox N Hounds / Car Bomb Tag, proto 23) does not: its referee
        # starts round 1 once two players are in (mark_loop), and until then the round
        # state is round 0, idle, everyone waiting -- the in-game host's rule too.
        self.mark = markref.MarkReferee(self.round.gamemode, mode_minutes(cfg),
                                        markref.clamp_intermission_s(cfg.get("intermission_s", 8)),
                                        mode_seconds(cfg, self.round.gamemode))
        self.mark.set_exit_allowed(exit_allowed_for(cfg, self.round.gamemode))
        self.mark.set_rule_presets(*rule_presets_for(cfg))
        self.on_foot_warned = set()   # players told off for an on-foot row in a no-exit match
        if not self.mark.active:
            self.round.begin()
        self.round_sent = -1     # the revision last broadcast
        self.mark_sent = -1      # the JPMK revision last broadcast
        self.escape_ms = 0       # Cops n Robbers: how long the getaway has been clear
        self.mark_rng = random.Random()
        self.car_seen = {}       # playerId -> monotonic time its carstate row arrived
        self.joined_at = {}      # playerId -> monotonic time it joined (the tag arm)
        # name -> monotonic deadline: kicked to rejoin (a city change), so its leave
        # and its return are not announced (the game's MP_REJOIN_QUIET_MS, ~52 s)
        self.rejoin_quiet = {}

        # Reported by the console. The beacon can be turned off from there (a LAN
        # you do not want to appear on) without stopping anything else, so the
        # loop reads this rather than the config value directly.
        self.beacon_on = bool(self.cfg["beacon"])

        # What the master_loop last managed, for 'master' to print. Kept as its own
        # small dict so the loop's local `token` stays local.
        self.master_state = {"base": "", "registered": False, "last": ""}

        # Plugins. `home` is where plugins_dir is resolved from; readvertise_evt asks
        # the master loop to re-register now (rules changed) instead of next beat.
        self.home = HERE
        self.config_path = cfg.get("_config_path") or ""
        self.readvertise_evt = threading.Event()
        self.plugins = PluginManager(self)
        self.plugins.load()

        self.console = None
        self.started = time.time()

    # -- helpers
    @property
    def max_players(self):
        return int(self.cfg["max_players"])

    @property
    def port(self):
        return int(self.cfg["port"])

    @property
    def city(self):
        return int(self.cfg["city"])

    @property
    def arena(self):
        return int(self.cfg["arena"])

    @property
    def map_mode(self):
        return MAP_MODE_CITY if self.cfg.get("map_mode", MAP_MODE_MP) == MAP_MODE_CITY else MAP_MODE_MP

    @property
    def map_shape(self):
        return 1 if self.map_mode == MAP_MODE_MP else 0

    def session_spare(self):
        """MP_SESSION.spare: bit 0 is map shape, bits 1.. are rules, bits 8-9 are the
        arena (0..3, proto 24)."""
        arena = self.arena if self.map_shape else 0
        return ((self.map_shape & 1) | ((self.rules_now() & 0x7F) << 1)
                | ((arena & m.SESSION_ARENA_MASK) << m.SESSION_ARENA_SHIFT))

    # -- the plugin-facing surface (dedi/plugins.py ServerAPI calls these)
    def player_views(self):
        with self.lock:
            rows = list(self.clients.items())
        return sorted((Player(c, i) for c, i in rows), key=lambda p: p.id)

    def send_to(self, conn, tag, payload):
        _send(conn, tag, payload)

    def send_server_chat(self, text, color=None, conn=None, skip=None):
        """Chat line(s) in the server's own voice (player id 0xFF), to one
        connection or everyone. A colour rides in the frame's reserved bytes, as
        the motd's does. skip= omits a connection (the player we just kicked
        already has the KICK text)."""
        ink = _ink_bytes(color) if color else (0, 0, 0)
        for line in str(text).split("\n"):
            for piece in _chat_chunks(line) or [b" "]:
                frame = m.CHAT.pack(0xFF, ink[0], ink[1], ink[2], piece)
                if conn is None:
                    self.broadcast(frame, m.TAG["chat"], skip=skip)
                else:
                    try:
                        self.send_to(conn, m.TAG["chat"], frame)
                    except OSError:
                        pass

    def cheats_allowed(self):
        """mp 0.25 Allow cheats for the CURRENT mode: the config's allow_cheats when
        it is set, else the mode's own default (Take a Ride only)."""
        return cheats_for(self.cfg, int(self.cfg["gamemode"]))

    def rules_now(self):
        """The packed rules this server publishes right now: the config's rules plus
        the cheats bits for the current mode (mp_proto.h MP_RULES_WITH_CHEATS)."""
        return with_cheats(int(self.cfg["rules"]), self.cheats_allowed())

    def set_rules(self, **rules):
        for k, v in rules.items():
            if k not in RULE_KEYS and k != "allow_cheats":
                raise KeyError("unknown rule %r" % k)
            self.cfg[k] = v
        resolve_rules(self.cfg, set(RULE_KEYS))
        self.log.info("rules now: %s (from the next level load)" % rules_text(self.rules_now()))
        self.readvertise()
        return rules_text(self.rules_now())

    def readvertise(self):
        self.readvertise_evt.set()

    def set_session(self, time_of_day=None, weather=None):
        """Time of day / weather by name or number; from the next level load."""
        if time_of_day is not None:
            i = _named_index(time_of_day, TIMES_OF_DAY, -1)
            if i < 0:
                raise ValueError("time of day is one of %s" % "/".join(TIMES_OF_DAY))
            self.cfg["time_of_day"] = TIMES_OF_DAY[i]
        if weather is not None:
            i = _named_index(weather, WEATHERS, -1)
            if i < 0:
                raise ValueError("weather is one of %s" % "/".join(WEATHERS))
            self.cfg["weather"] = WEATHERS[i]
        self.log.info("session now: %s, %s (from the next level load)"
                      % (self.cfg["time_of_day"], self.cfg["weather"]))
        self.readvertise()
        return "%s, %s" % (self.cfg["time_of_day"], self.cfg["weather"])

    def set_gamemode(self, gamemode, minutes=None):
        """Switch the session's game mode (and, optionally, its round time).

        The in-game host does this from its lobby (MpSetSessionGamemode: a
        selectable mode only). This server is always mid-match, so the change
        resets the round state and the referee to round 0 of the new mode, exactly
        as a fresh level load does on a host; the CALLER then has every client
        rejoin (as a map rotation does) so each one reloads into it. Clients take
        the mode from the round state (mp_round_net.c), so a joiner never plays
        the old one. Raises ValueError for an unknown id or name."""
        gid = parse_gamemode(gamemode)
        if minutes is not None:
            self.cfg["mode_time"] = max(m.MARK_MINUTES_MIN, min(m.MARK_MINUTES_MAX, int(minutes)))
            self.cfg.pop("mode_time_s", None)   # an explicit minutes choice wins
        with self.lock:
            self.cfg["gamemode"] = gid
            self.round = RoundState(gid)
            self.mark = markref.MarkReferee(gid, mode_minutes(self.cfg),
                                            markref.clamp_intermission_s(self.cfg.get("intermission_s", 8)),
                                            mode_seconds(self.cfg, gid))
            self.mark.set_exit_allowed(exit_allowed_for(self.cfg, gid))
            self.mark.set_rule_presets(*rule_presets_for(self.cfg))
            self.on_foot_warned = set()
            if not self.mark.active:
                self.round.begin()
            self.round_sent = -1
            self.mark_sent = -1
            self.escape_ms = 0
        self.log.info("game mode now %d (%s)%s" % (
            gid, m.mode_name(gid),
            (", %d s" % self.mark.seconds) if self.mark.active else ""))
        self.readvertise()
        return gid

    def set_city(self, city):
        city = int(city)
        if not 0 <= city <= 3:
            raise ValueError("city is 0..3")
        self.cfg["city"] = city
        self.log.info("city now %d (new joiners load it)" % city)
        self.readvertise()
        return city

    def set_map_mode(self, mode):
        mode = str(mode).strip().lower()
        if mode not in (MAP_MODE_CITY, MAP_MODE_MP):
            raise ValueError("map mode is city or mp")
        self.cfg["map_mode"] = mode
        self.log.info("map mode now %s (new joiners load it)" % mode)
        self.readvertise()
        return mode

    def arena_ok(self, city, arena):
        """May the server send everyone to this multiplayer map? MP 0/1 always;
        Vegas MP 2/3 (mp 0.25) only when every player reported the files in their
        hello (JPAR). The server has no game data of its own to check."""
        city, arena = int(city), int(arena)
        if not 0 <= arena < m.arena_count(city):
            return False
        if arena < 2:
            return True
        with self.lock:
            infos = list(self.clients.values())
        return all(int(i.get("arenas", 0)) & m.HELLO_ARENA_VEGAS23 for i in infos)

    def set_arena(self, arena):
        arena = int(arena)
        if not 0 <= arena <= m.ARENA_MAX:
            raise ValueError("arena is 0..%d" % m.ARENA_MAX)
        self.cfg["arena"] = arena
        self.log.info("multiplayer map now %d (new joiners load it)" % arena)
        self.readvertise()
        return arena

    def end_round(self):
        """End the active timed round now (void, intermission follows). True if ended."""
        with self.lock:
            if not self.mark.active:
                return False
            ev = self.mark.force_end()
            if not (ev & markref.EV_END):
                return False
            self.escape_ms = 0
            self.round.end()
        self.broadcast_mark_if_due(force=True)
        self.broadcast_round_if_changed(force=True)
        return True

    def restart_round(self):
        """Restart the current round now (COUNTDOWN if startable, else WAITING)."""
        with self.lock:
            ids = [info["id"] for info in self.clients.values()]
            self.round.sync(ids)
            if not self.mark.active:
                self.round.begin()
                active = False
            else:
                active = True
                ready = [info["id"] for info in self.clients.values()
                         if info.get("car") is not None or self.cars.get(info["id"]) is not None]
                self.mark.sync(ids, self.mark_rng.randrange(1 << 15))
                self.mark.set_ready(ready)
                self.escape_ms = 0
                ev = self.mark.force_restart(self.mark_rng.randrange(1 << 15))
                if ev & markref.EV_BEGIN:
                    self.round.begin()
        if active:
            self.broadcast_mark_if_due(force=True)
        self.broadcast_round_if_changed(force=True)
        return True

    def save_config_keys(self, keys):
        """Write these cfg keys back into the config file, keeping every other key
        as the operator wrote it. Atomic (temp file + replace). Returns the path."""
        path = self.config_path or os.path.join(HERE, CONFIG_NAME)
        data = {}
        if os.path.exists(path):
            with open(path, "r", encoding="utf-8") as f:
                data = json.load(f)
        for k in keys:
            data[k] = self.cfg.get(k)
        tmp = path + ".tmp"
        with open(tmp, "w", encoding="utf-8") as f:
            json.dump(data, f, indent=2)
            f.write("\n")
        os.replace(tmp, path)
        self.log.info("saved %s to %s" % (", ".join(keys), path))
        return path

    def player_count(self):
        with self.lock:
            return len(self.clients)

    def free_id(self):
        for i in range(1, self.max_players):
            if all(c["id"] != i for c in self.clients.values()):
                return i
        return None

    def roster_bytes(self):
        """MP_ROSTER for the clients connected right now -- who is in the match.

        A client learns its PEERS ONLY from this. mp_session.c's MpHandleRoster
        adopts any player it does not already know and, when
        MP_ROSTER_FLAG_CAR_READY is set, builds that player's car; without a roster
        every client knows just the server's phantom player 0 and itself, which is
        the symptom this server had: "you can see yourself and the host, but not the
        other players".

        The server gets no row of its own. The clients invent their player 0 without
        being told, and naming it here would start changing what that phantom is.

        A player's car comes from the carstate rows the server already keeps (the
        same model/modelCity the peers are driving); 0xFF while we have not seen one
        yet, which is "on foot" -- so a client still loading is listed, named, and
        simply given no car until its first carstate lands.
        """
        with self.lock:
            rows = []
            for info in self.clients.values():
                car = self.cars.get(info["id"])
                model, model_city, ready = 0xFF, 0xFF, 0
                left_model, left_city = 0xFF, 0xFF
                palette = info.get("palette", 0)       # HELLO / JPCC until their carstate
                pick = info.get("car")
                if pick is not None and pick[0] != 0xFF:
                    # the car they PICKED (JPCC), before any carstate: the host lists
                    # it with CAR_READY (MpHandleCar -> carConfirmed) so peers build it
                    model, model_city = pick
                    ready = m.ROSTER_FLAG_CAR_READY
                if car is not None and len(car) == m.CARSTATE_ENTRY.size:
                    # the first five fields of the row: pid, flags, palette, model, modelCity
                    fields = m.CARSTATE_ENTRY.unpack_from(car, 0)
                    _pid, flags, palette, model, model_city = fields[:5]
                    ready = m.ROSTER_FLAG_CAR_READY
                    # on foot beside a parked car (MP_CARSTATE_LEFT_CAR): name it, as the
                    # in-game host's roster does, so a late joiner sees them on foot
                    if model == 0xFF and flags & m.CARSTATE_LEFT_CAR:
                        left_model, left_city = fields[-4], fields[-3]
                rows.append((info["id"], info["name"], model, model_city, palette, ready,
                             info.get("ping", 0),
                             self.ped_models.get(info["id"], m.PED_MODEL_TANNER),
                             left_model, left_city))
        rows.sort(key=lambda r: r[0])

        out = bytearray(m.ROSTER.pack(len(rows), 0, 0, 0))
        for pid, name, model, model_city, palette, ready, ping, ped_model, left_model, left_city in rows:
            out += m.ROSTER_ENTRY.pack(
                pid & 0xFF, 0, model & 0xFF, model_city & 0xFF, ready,
                ped_model & 0xFF,                     # MP_PED_MODEL_*: the late-join snapshot
                min(int(ping), 0xFFFF),               # ping: our PING -> their PONG round trip
                palette & 0xFFFF,
                left_model & 0xFF, left_city & 0xFF,  # leftModel/leftModelCity (proto 20): from the owner's carstate
                name.encode("latin1", "replace")[: m.ROSTER_NAME_MAX - 1])
        return bytes(out)

    def _send_roster_if_due(self, conn, last, pid):
        """(socket still alive, new timestamp) -- the roster when its cadence elapses.

        Called from BOTH ways round the receive loop on purpose. Putting it only in
        the timeout branch looked right and was wrong: a client that is DRIVING sends
        a carstate every frame, so its socket never times out and it would never be
        told a peer had joined. Only the joiner saw anyone, which is exactly the
        asymmetry that showed up here -- "added 2 remote player car(s)" on the second
        client and 1 on the first.
        """
        now = time.time()
        if now - last < ROSTER_REFRESH_S:
            return True, last
        try:
            _send(conn, m.TAG["roster"], self.roster_bytes())
            # ...and the colour table on the same cadence, as the host's
            # MpSendColors(1) every 120 frames: how a late joiner learns everyone
            table = relay.color_table(self)
            if table:
                _send(conn, m.TAG["color"], table)
            # ...and everyone's link stats, as the host sends MP_TAG_STATS with it
            _send(conn, m.TAG["stats"], self.stats_bytes())
            # ...and a PING, as the host's keepalive does: the client echoes the tick
            # in a PONG, and that round trip is the roster's `ping` (MpPingForPlayer)
            _send(conn, m.TAG["ping"], struct.pack("<I", _ms32()))
            # ...and the round state, on the host's same cadence (MpHostRoundTick), so
            # a lost one is repaired
            _send(conn, m.TAG["round"], self.round_bytes())
        except OSError:
            return False, now
        except Exception as e:
            # a roster we cannot build must not cost the player their connection
            self.log.debug("roster refresh failed for player %d: %s" % (pid, e))
        return True, now

    def stats_bytes(self):
        """MP_STATS: each client's link to this server -- rx = bytes/s we receive
        from them, tx = bytes/s we send them, ping = our measured round trip. Loss
        is the host's "frames with nothing from them", which a frameless server
        cannot measure, so it says unknown (the game then shows '--')."""
        now = time.monotonic()
        with self.lock:
            items = sorted((info["id"], info.get("ping", 0), _NET.get(c)) for c, info in self.clients.items())
        out = bytearray(m.STATS.pack(0))
        n = 0
        for pid, ping, st in items:
            if st is None:
                continue
            secs = max(now - st[2], 0.001)
            out += m.STATS_ENTRY.pack(pid & 0xFF, m.STATS_LOSS_UNKNOWN, min(int(ping), 0xFFFF),
                                      min(int(st[0] / secs), 0xFFFFFFFF), min(int(st[1] / secs), 0xFFFFFFFF))
            n += 1
        out[0] = n
        return bytes(out)

    def round_bytes(self):
        """MP_ROUND for the clients connected right now (mp_round.c MpRoundBuild).
        The present-set follows the clients, so a join or a leave is a change."""
        with self.lock:
            self.round.sync(info["id"] for info in self.clients.values())
            self.round.set_admins(info["id"] for info in self.clients.values() if info.get("admin"))
            return self.round.to_bytes()

    def broadcast_round_if_changed(self, force=False, skip=None):
        """The in-game host's MpHostRoundTick: everyone hears the round state when it
        changed (a join, a leave) -- or always, with force. `skip` is a connection
        that already has this snapshot (the joiner). True when sent."""
        payload = self.round_bytes()
        with self.lock:
            due = force or self.round.revision != self.round_sent
            if due:
                self.round_sent = self.round.revision
        if due:
            self.broadcast(payload, m.TAG["round"], skip=skip)
        return due

    # -- the timer modes (JPMK). The server referees exactly as an in-game host: the
    # referee is dedi/markref.py (mp_mark.c's twin), the clock is wall time, and a
    # tag is decided HERE from the carstates it already keeps -- a client never moves
    # the mark itself.
    def mark_bytes(self):
        with self.lock:
            return self.mark.to_bytes()

    def _mark_step(self, ms):
        """One referee step under the lock: sync, tick, drive the round. Returns
        True when the round state changed (begin / end)."""
        with self.lock:
            ids = [info["id"] for info in self.clients.values()]
            # the round-start gate: a player is ready once the server knows their
            # car -- from the JPCC they picked, or from the carstate rows every
            # client sends anyway. These are the same two sources roster_bytes()
            # uses for MP_ROSTER_FLAG_CAR_READY. Waiting for JPCC alone left the
            # gate shut on a dedicated session: a client that joins a server sends
            # carstates but never a pick, so the referee sat in WAITING and no
            # Fox N Hounds round ever started.
            ready = [info["id"] for info in self.clients.values()
                     if info.get("car") is not None or self.cars.get(info["id"]) is not None]
            self.round.sync(ids)
            ev = self.mark.sync(ids, self.mark_rng.randrange(1 << 15))
            self.mark.set_ready(ready)
            ev |= self.mark.tick(ms, self.mark_rng.randrange(1 << 15))
            if ev & markref.EV_BEGIN:
                self.round.begin()
                self.escape_ms = 0
            ev |= self._getaway_step(ms)
            if ev & markref.EV_END:
                self.round.end()
            marked, winner = self.mark.marked, self.mark.winner
        if ev & markref.EV_LOBBY:
            self.log.info("mark: a new map - the pre-game 5-4-3-2-1 (%d ms) before the first round"
                          % markref.LOBBY_MS)
        if ev & markref.EV_COUNTDOWN:
            self.log.info("mark: every car is in - countdown to round %d (%d ms); each game "
                          "puts its own car in the start cluster" % (self.round.number + 1, markref.COUNTDOWN_MS))
        if ev & markref.EV_BEGIN:
            self.log.info("mark: round %d live, player %d is marked (%d min)"
                          % (self.round.number, marked, self.mark.minutes))
        if ev & markref.EV_END:
            self.log.info("mark: round %d over - winner %d, marked %d"
                          % (self.round.number, winner, marked))
        if ev & markref.EV_MOVED:
            self.log.info("mark: the marked player left - player %d is marked now" % marked)
        return bool(ev & (markref.EV_BEGIN | markref.EV_END | markref.EV_COUNTDOWN | markref.EV_LOBBY))

    def _getaway_step(self, ms):
        """Cops n Robbers, under the lock: the getaway's drive points and the escape
        (clear of every cop by CNR_ESCAPE_DIST for CNR_ESCAPE_HOLD_MS). EV_* bits."""
        if self.mark.timer != m.MODE_TIMER_GETAWAY or self.mark.phase != m.MARK_PHASE_LIVE:
            return 0
        g = self.mark.marked
        mine = car_pose(self.cars[g]) if g in self.cars else None
        speed = math.hypot(mine[3], mine[5]) / FIXEDH if mine is not None else 0
        pts = self.mark.drive(ms, int(speed))
        if pts:
            self.round.add_score(g, pts)
        cops = [car_pose(self.cars[o]) for o in self.mark.present
                if o != g and o in self.cars and self.mark.in_round(o)]
        cops = [c for c in cops if c is not None]
        if mine is not None and cops and all(flat_dist(mine, c) >= markref.CNR_ESCAPE_DIST for c in cops):
            self.escape_ms += ms
        else:
            self.escape_ms = 0
        if self.escape_ms >= markref.CNR_ESCAPE_HOLD_MS:
            self.escape_ms = 0
            ev = self.mark.escape()
            if ev & markref.EV_END:
                self.log.info("mark: player %d got away - clear of every cop" % g)
            return ev
        return 0

    def _getaway_hit(self, a, b, strength, why):
        """Cops n Robbers, under the lock: a contact is a hit, scored for the cop."""
        pts, ev = self.mark.hit(a, b, strength)
        if not pts:
            return False
        cop = b if a == self.mark.marked else a
        self.round.add_score(cop, pts)
        self.log.info("mark: player %d hit the getaway for %d (%s), heat %d/%d"
                      % (cop, pts, why, self.mark.heat, markref.CNR_BUST_POINTS))
        if ev & markref.EV_END:
            self.round.end()
            self.log.info("mark: round %d over - busted" % self.round.number)
        return True

    def mark_carstate_round(self, pid):
        """Proto 24, from `pid`'s carstate row just kept: MP_CARSTATE_OUT (died with no
        respawn) benches them for the round; in Cops n Robbers the getaway's row carries
        its own totalDamage and wreck point, which the meter follows (markref.damage),
        the cop in contact within CNR_CREDIT_MS scoring the points (mp_session.c
        MpMarkHostCarRow)."""
        changed = False
        with self.lock:
            row = self.cars.get(pid)
            if row is None or len(row) != m.CARSTATE_ENTRY.size:
                return False
            f = m.CARSTATE_ENTRY.unpack(row)
            flags, model, damage, max_damage = f[1], f[3], f[23], f[24]
            if flags & m.CARSTATE_OUT and self.mark.in_round(pid):
                ev = self.mark.out(pid, self.mark_rng.randrange(1 << 15))
                if self.mark.bench.get(pid) == m.MARK_ENTRY_F_OUT:
                    self.round.set_state(pid, m.ROUND_PLAYER_SPECTATING)
                    self.log.info("mark: player %d is out until the next round (no respawn)" % pid)
                    changed = True
                if ev & markref.EV_END:
                    self.round.end()
                    self.log.info("mark: round %d over - the marked player is out" % self.round.number)
                elif ev & markref.EV_MOVED:
                    self.log.info("mark: the marked player is out - player %d is marked now" % self.mark.marked)
            # mp 0.25 Car Bomb Tag: the holder wrecked -- the bomb goes off now
            # (MpHostBombWreck). bomb_wreck ignores anyone but the live holder.
            if flags & m.CARSTATE_BOMB_WRECK and self.mark.bomb_wreck(pid) & markref.EV_END:
                self.round.end()
                self.log.info("mark: round %d over - player %d wrecked holding the bomb and it went off"
                              % (self.round.number, pid))
                changed = True
            # mp 0.25: nobody gets out of their car in a no-exit match. The client
            # locks the button; a row that says on foot anyway (an older client) is
            # logged once per player, and mark_carstate_round never scores it.
            if model == 0xFF and self.mark.exit_allowed is False and pid not in self.on_foot_warned:
                self.on_foot_warned.add(pid)
                self.log.warning("player %d is on foot in a match that does not allow getting out "
                              "(an older client?)" % pid)
        if changed:
            self.broadcast_mark_if_due()
            self.broadcast_round_if_changed()
        if model == 0xFF or not flags & 1 or max_damage <= 0:
            return changed          # on foot / no body: no damage to read
        return self.mark_damage(pid, damage, max_damage) or changed

    def mark_damage(self, pid, damage, max_damage):
        """Cops n Robbers: the getaway's own damage out of its wreck point."""
        with self.lock:
            if self.mark.timer != m.MODE_TIMER_GETAWAY or self.mark.phase != m.MARK_PHASE_LIVE:
                return False
            if pid != self.mark.marked:
                return False
            first = not self.mark.dmg_live
            pts, cop, ev = self.mark.damage(pid, damage, max_damage)
            if first and self.mark.dmg_live:
                self.log.info("mark: getaway %d reports its own damage (max %d) - the meter follows it"
                              % (pid, max_damage))
            if not pts:
                return False
            if cop >= 0:
                self.round.add_score(cop, pts)
            self.log.info("mark: getaway %d damage %d/%d -> meter +%d = %d/%d, %s"
                          % (pid, damage, max_damage, pts, self.mark.heat, markref.CNR_BUST_POINTS,
                             ("player %d scores" % cop) if cop >= 0 else "no cop in contact (no points)"))
            if ev & markref.EV_END:
                self.round.end()
                self.log.info("mark: round %d over - busted (wrecked)" % self.round.number)
        self.broadcast_mark_if_due()
        self.broadcast_round_if_changed()
        return True

    def broadcast_mark_if_due(self, force=False):
        with self.lock:
            due = force or self.mark.revision != self.mark_sent
            if due:
                self.mark_sent = self.mark.revision
            payload = self.mark.to_bytes()
        if due:
            self.broadcast(payload, m.TAG["mark"])
        return due

    def mark_loop(self):
        last = time.monotonic()
        last_send = 0.0
        last_round = 0.0
        last_err = None
        while not self.stop.wait(MARK_TICK_S):
            now = time.monotonic()
            ms = int((now - last) * 1000)
            last += ms / 1000.0
            try:
                # scores move every step in Cops n Robbers: JPRD at most once a second
                if self._mark_step(ms) or now - last_round >= 1.0:
                    if self.broadcast_round_if_changed():
                        last_round = now
                every = (MARK_SEND_LIVE_S if self.mark.phase in (m.MARK_PHASE_LIVE, m.MARK_PHASE_COUNTDOWN)
                         else MARK_SEND_IDLE_S)
                if self.broadcast_mark_if_due(force=now - last_send >= every):
                    last_send = now
            except Exception as e:
                # a referee step that keeps failing stalls every round, so it must
                # not hide at debug level: say it once per distinct error (the
                # next one is told again), the repeats stay at debug
                if str(e) != last_err:
                    last_err = str(e)
                    self.log.warning("mark step failed: %s: %s" % (type(e).__name__, e))
                else:
                    self.log.debug("mark step failed: %s" % e)

    def _armed(self, pid, now):
        t = self.joined_at.get(pid)
        return t is not None and now - t >= TAG_ARM_S

    def mark_carstate(self, pid):
        """A carstate row from `pid` just landed: a tag when its car is touching the
        marked car's (or, when it is marked, any other player's) -- the position path."""
        now = time.monotonic()
        moved = None
        with self.lock:
            if self.mark.phase != m.MARK_PHASE_LIVE or not self._armed(pid, now):
                return False
            marked = self.mark.marked
            if marked < 0:
                return False
            others = [marked] if pid != marked else [o for o in self.cars if o != pid]
            mine = car_pose(self.cars[pid]) if pid in self.cars else None
            for other in others:
                if other not in self.cars or not self._armed(other, now):
                    continue
                if now - self.car_seen.get(other, 0) > TAG_ROW_FRESH_S:
                    continue
                theirs = car_pose(self.cars[other])
                if self.mark.timer == m.MODE_TIMER_GETAWAY:
                    if contact_between(mine, theirs) and \
                            self._getaway_hit(pid, other, contact_strength(mine, theirs), "carstate contact"):
                        moved = -1
                        break
                    continue
                # Fox n Hounds / Car Bomb Tag: the bodies must touch (mp 0.25)
                if contact_between(mine, theirs, boxes=True) and self.mark.contact(pid, other):
                    moved = self.mark.marked
                    break
        if moved is None:
            return False
        if moved >= 0:
            self.log.info("mark: tag %d, player %d is marked (carstate contact)" % (pid, moved))
        self.broadcast_mark_if_due()
        self.broadcast_round_if_changed()
        return True

    def mark_hit_report(self, pid, payload):
        """A client's JPHI is a tag CLAIM (the fallback path): it counts only when the
        cars the server keeps are near each other too."""
        if len(payload) < m.HIT.size:
            return False
        f = m.HIT.unpack_from(payload, 0)
        target, flags, impulse = f[0], f[1], f[2:5]
        if flags & (m.HIT_F_TRAFFIC | m.HIT_F_PROBE):
            return False    # traffic, or the client's distance probe: a push, never a tag
        now = time.monotonic()
        with self.lock:
            if self.mark.phase != m.MARK_PHASE_LIVE:
                return False
            if not (self._armed(pid, now) and self._armed(target, now)):
                return False
            a = car_pose(self.cars[pid]) if pid in self.cars else None
            b = car_pose(self.cars[target]) if target in self.cars else None
            if self.mark.timer == m.MODE_TIMER_GETAWAY:
                if not contact_between(a, b, TAG_REPORT_RADIUS, None) or \
                        not self._getaway_hit(pid, target, impulse_strength(impulse), "reported contact"):
                    return False
                moved = -1
            elif not contact_between(a, b, TAG_REPORT_RADIUS, None) or not self.mark.contact(pid, target):
                return False
            else:
                moved = self.mark.marked
        if moved >= 0:
            self.log.info("mark: tag %d-%d, player %d is marked (reported contact)" % (pid, target, moved))
        self.broadcast_mark_if_due()
        self.broadcast_round_if_changed()
        return True

    def note_car_pick(self, conn, payload):
        """JPCC, the car a player picked: kept for the roster, which the caller
        then sends to everyone at once -- the host's MpHandleCar does the same
        (record, then MpHostSendRoster), so the car shows without waiting for the
        player's first carstate. Returns True when it was a valid pick."""
        if len(payload) < m.CAR_PICK.size:
            return False
        model, city = m.CAR_PICK.unpack_from(payload, 0)
        with self.lock:
            info = self.clients.get(conn)
            if info is None:
                return False
            # proto 21: 0..10 a stock city, 0x80..0xFE a runtime bank spelled by its NAME
            # code (carhacks decides; the server only relays it), 0xFF the session's own.
            info["car"] = (model, city if (city < m.CITY_COUNT or m.CITY_WIRE_CODE_FIRST <= city <= m.CITY_WIRE_CODE_LAST) else 0xFF)
            if len(payload) >= 4 and payload[3] == 1:
                info["palette"] = payload[2]           # MP_CAR reserved[0], flagged by [1]
        return True

    def note_pong(self, conn, payload):
        """A client's PONG to our PING: the round trip in ms, kept for the roster.
        Returns it, or None for a frame that is not an answer to us."""
        if len(payload) < 4:
            return None
        rtt = (_ms32() - struct.unpack_from("<I", payload, 0)[0]) & 0xFFFFFFFF
        if rtt > 60000:
            return None
        with self.lock:
            info = self.clients.get(conn)
            if info is not None:
                info["ping"] = rtt
        return rtt

    def broadcast(self, payload, tag, skip=None):
        with self.lock:
            conns = [c for c in self.clients if c is not skip]
        for c in conns:
            try:
                _send(c, tag, payload)
            except OSError:
                pass

    def relay_peer_state(self, conn, tag, payload, pid):
        """Forward an owner -> peers state frame, verbatim, to everyone else.

        On-foot poses (JPPD) and replicated traffic/police (JPTF) are sent by the
        machine that owns them to the HOST, and the in-game host relays them as-is
        to every other connection (mp_session.c MpHandlePedState / MpHandleTraffic
        -> MpHostRelay). This server dropped both, so on a dedicated server nobody
        saw a player on foot or another machine's traffic. The server keeps no copy:
        neither has a late-join snapshot in the game either.

        A pose may only describe its sender: a JPPD row naming another player id
        is a spoof (or a confused client) and the frame is dropped. Returns True
        when relayed."""
        if tag == m.TAG["ped"]:
            try:
                count = m.PEDSTATE.unpack_from(payload, 0)[0]
                rows = [payload[m.PEDSTATE.size + i * m.PEDSTATE_ENTRY.size]
                        for i in range(count)]
                if count < 1 or len(payload) < m.PEDSTATE.size + count * m.PEDSTATE_ENTRY.size \
                        or any(r != pid for r in rows):
                    raise ValueError
            except (ValueError, IndexError, struct.error):
                self.log.debug("player %d: dropping a malformed or foreign on-foot frame" % pid)
                return False
            # The pose carries the owner's character too (entry byte 2). Keep it for
            # the roster snapshot, so a joiner gets the model even while this player
            # is in a car and sending no poses. The frame itself still goes out
            # verbatim -- peers read the same field.
            with self.lock:
                self.ped_models[pid] = payload[m.PEDSTATE.size + 2]
        elif tag == m.TAG["traffic"]:
            # A client may only speak for the slots of its OWN band (mp_session.c
            # MpHandleTraffic): the band as the sender computes it, from its player
            # count (the rows of the last roster it was sent: no player 0 here) and
            # never below pid + 1.
            try:
                count = m.TRAFFIC.unpack_from(payload, 0)[1]
                count = min(count, m.MAX_CARS,
                            (len(payload) - m.TRAFFIC.size) // m.TRAFFIC_ENTRY.size)
                counts = _roster_counts(conn)
                if counts is None:
                    with self.lock:
                        counts = [len(self.clients)]
                slots = [payload[m.TRAFFIC.size + i * m.TRAFFIC_ENTRY.size] for i in range(count)]
                if not any(all(s < m.MAX_CARS and first >= 0 and first <= s <= last for s in slots)
                           for first, last in (relay.client_traffic_band(pid, n) for n in counts)):
                    raise ValueError
            except (ValueError, IndexError, struct.error):
                self.log.debug("player %d: dropping a traffic frame outside its band" % pid)
                return False
        self.broadcast(payload, tag, skip=conn)
        return True

    def _chat(self, conn, payload, pid, name):
        """Print one chat line to the operator console, then relay it.

        The id inside the frame is the SENDER'S CLAIM, and a claim is all it is:
        the connection is who is talking. It is stamped here BEFORE the relay, so
        the other seats see the real speaker too -- the same rule the C host
        applies on its own chat path.

        Control characters are stripped, because this line goes to a terminal: a
        peer that puts an escape sequence or a newline in a message could
        otherwise forge console rows (or paint the operator's terminal).
        """
        try:
            _claimed, _r0, _r1, _r2, text = m.CHAT.unpack_from(payload, 0)
        except struct.error:
            self.log.debug("player %d '%s': ignoring a malformed chat frame" % (pid, name))
            return

        line = text.split(b"\0")[0].decode("latin1", "replace")
        line = "".join(ch if ch.isprintable() else " " for ch in line).strip()

        if not line:
            return

        # Plugins first: a command ("!help") is consumed and never relayed.
        with self.lock:
            info = self.clients.get(conn)
        consumed = info is not None and self.plugins.chat(Player(conn, info), line)
        if consumed or _is_command(line):
            # Never relayed, never logged in full: "!login hunter2" is a password.
            # Even with the commands plugin missing or disabled, a command-shaped
            # line stays with its sender instead of reaching every seat.
            self.log.info("[cmd] %s: %s" % (name, _mask_command(line)))
            if not consumed and info is not None:
                self.send_server_chat("commands are not available on this server", conn=conn)
            return

        # An admin's line carries MP_CHAT_MARK_ADMIN (mp_proto.h) in the ink bytes:
        # the client draws "[Admin] name" from it (older clients ignore it).
        admin = info is not None and bool(info.get("admin"))
        self.log.info("[chat] %s%s: %s" % ("[Admin] " if admin else "", name, line))

        out = m.CHAT.pack(pid, 1 if admin else 0, 0, 0, line.encode("latin1", "replace")[:95])
        # To EVERYONE, the sender included. The client never prints its own line:
        # MpSendChat (mp_session.c) sends it to the host and waits for the host's
        # echo, exactly as a game host republishes "to everyone (including the
        # sender)". Skipping the sender here meant a player on a dedicated server
        # never saw anything they typed -- alone on the server, chat looked dead.
        self.broadcast(out, m.TAG["chat"])

    # -- one client
    def serve(self, conn, addr):
        who = "%s:%d" % (addr[0], addr[1])
        try:
            conn.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
        except OSError:
            pass
        conn.settimeout(self.cfg["idle_drop_s"] or 1.0)

        try:
            tag, payload = m.recv_frame(conn)
        except (OSError, socket.timeout):
            conn.close()
            return
        if tag != m.TAG["hello"]:
            # DEBUG, not a warning: a bare TCP connect is a health probe, a
            # reachability check (the master runs one every few seconds), or a port
            # scan -- none of which is an error, and warning about them buries the
            # lines that matter.
            self.log.debug("%s: connected without a HELLO (tag %r), dropping" % (who, tag))
            conn.close()
            return
        try:
            # the four tail bytes are (modCount, reserved[3]) -- reading them
            # shifted by one is why every join logged "mods=0"
            _proto, _sdk, build, _sp, name32, modc, _a, _b, _c = m.HELLO.unpack_from(payload, 0)
        except Exception:
            self.log.warning("%s: malformed HELLO, dropping" % who)
            conn.close()
            return

        name = name32.split(b"\0")[0].decode("latin1", "replace") or "Player"

        # The manifest rides after the hello header, modc rows of it.
        mods = parse_manifest(payload)

        # -- the wire has to agree before anything else means anything: a client on
        # a different protocol would misread every frame this server sends it, so it
        # is refused the way the real host refuses it, with the reason readable.
        if _proto != m.PROTO or _sdk != m.SDK:
            self.log.warning("%s: refused, version mismatch (proto %d/%d, sdk %d/%d)"
                             % (who, _proto, m.PROTO, _sdk, m.SDK))
            self._reject(conn, 2, "game/protocol version mismatch")
            return

        # -- and the mod list, if this server enforces one
        matched = mods_match(mods, self.cfg["mods"], self.cfg["mod_versions"],
                             self.cfg["mod_check"], self.cfg.get("core_mods", []))

        if not matched:
            self.log.warning("%s: refused, mod list does not match (declared: %s; "
                             "required core: %s; required exact: %s)"
                             % (who, ", ".join(sorted(x[0] for x in mods if x[2])) or "none",
                                ", ".join(sorted(self.cfg.get("core_mods", []))) or "none",
                                ", ".join(sorted(self.cfg["mods"])) or "any"))
            self._reject(conn, 3, "mod list does not match the server")
            return

        if mods:
            self.log.info("%s declares mods: %s"
                          % (who, ", ".join("%s %s" % (x[0], x[1]) for x in mods if x[2])))

        # A server password (the listen host's [mp] host_password): a hello with no
        # JPPW block, or a different one, is refused before it takes a slot.
        want_pw = str(self.cfg.get("password", "") or "")
        if want_pw:
            got_pw = m.parse_hello_password(payload)
            if got_pw != want_pw[:m.PASSWORD_MAX]:
                self.log.warning("refused %s: %s" % (who, "no password" if got_pw is None else "wrong password"))
                self._reject(conn, m.REJECT_PASSWORD,
                             "this server needs a password" if got_pw is None else "wrong password")
                return

        refused_full = False

        with self.lock:
            pid = self.free_id()
            if pid is None:
                # len(self.clients), not self.player_count(): we are INSIDE the
                # lock, and player_count() takes it too -> a non-reentrant Lock
                # would deadlock this thread with the lock held forever.
                refused_full = True
            else:
                self.clients[conn] = {"id": pid, "name": name, "addr": who,
                                      "player_id": m.parse_player_id(payload),
                                      "version": m.parse_hello_version(payload),
                                      "arenas": m.parse_hello_arenas(payload),
                                      "mods_digest": m.mods_digest(mods),
                                      "palette": _b}       # HELLO reserved[1]: their car palette

        if refused_full:
            # The real host answers a full server with a REJECT alone -- a WELCOME
            # here would tell the client it got in. _reject half-closes, which is
            # what lets the reason reach the client at all (TESTING.md, F3).
            self.log.warning("refused %s: server is full (%d/%d)"
                             % (who, self.player_count(), self.max_players))
            self._reject(conn, 1, "server is full")
            return

        self.log.info("player %d '%s' joined from %s (mods=%d, build %#06x, "
                      "modsMatched=%d)"
                      % (pid, name, who, modc, build, matched))

        seed = int(time.time()) & 0xFFFFFFFF

        # The roster goes BEFORE the welcome. mp_test.py records the order as
        # load-bearing: a live joiner has to know who else is in the match before it
        # spawns cars, because the spawn walks the player list.
        try:
            _send(conn, m.TAG["roster"], self.roster_bytes())
        except Exception as e:
            # A roster we cannot build must NOT cost the player their connection --
            # they simply arrive without a peer list, which is what this server did
            # before it had one at all.
            self.log.warning("could not send the roster to %s: %s" % (who, e))
        # spare carries the map shape (bit 0), the session rules (bits 1..: mp_proto.h,
        # MpHandleStart reads (spare >> 1) & 0xff) and which of the city's two maps
        # (bit 8). A 0 for the rules, and a 0 in the welcome's rules byte, meant every
        # client adopted "no rules": cops OFF, whatever this server's config said.
        sess = m.SESSION.pack(0, self.city, time_of_day_index(self.cfg), weather_index(self.cfg),
                              seed, max(2, self.player_count() + 1), 1, self.session_spare())
        try:
            # running=1: a dedicated server IS a match in progress. It said 0, and
            # the client takes its "the host has STARTed" branch only when this is
            # set -- so a joiner was never offered the CAR SELECT and went straight
            # into the session in whatever vehicle the module defaulted to. 0 is
            # right for a host still sitting in its lobby; it is never right here.
            _send(conn, m.TAG["welcome"],
                         self._welcome(pid, running=1 if self.cfg["live"] else 0,
                                       matched=matched, seed=seed))
            _send(conn, m.TAG["start"], sess)
            # The round state after the WELCOME (proto 22), as the in-game host's
            # MpSendWelcome does: the joiner has it before it plays...
            _send(conn, m.TAG["round"], self.round_bytes())
            # ...and in a timer mode the marked player and the clocks (proto 23)
            if self.mark.active:
                with self.lock:
                    self.joined_at[pid] = time.monotonic()
                    self.mark.sync([info["id"] for info in self.clients.values()],
                                   self.mark_rng.randrange(1 << 15))
                _send(conn, m.TAG["mark"], self.mark_bytes())
        except OSError:
            pass
        # ...and everyone else hears of the new row now, not at the next cadence.
        try:
            self.broadcast_round_if_changed(skip=conn)
        except Exception as e:
            self.log.debug("join round broadcast failed: %s" % e)

        # THE MOTD, and only to THIS connection: it is a greeting, not an
        # announcement. It goes down the chat channel because that is already the
        # client's own "SERVER:" voice (see cmd_say): player id 0xFF matches no
        # player, so the client prints the text with no name attached to it.
        # The text is the MESSAGE ONLY: the client labels a speaker with no player row
        # as "SERVER" itself, so a prefix here would read "SERVER: SERVER: ...".
        motd = (self.cfg.get("motd") or "").strip()

        if motd:
            ink = _ink_bytes(self.cfg.get("motd_color"))
            try:
                for piece in _chat_chunks(motd):
                    _send(conn, m.TAG["chat"],
                                 m.CHAT.pack(0xFF, ink[0], ink[1], ink[2], piece))
            except OSError:
                pass
            self.log.debug("sent the motd to %s" % who)

        with self.lock:
            joined = self.clients.get(conn)
        if joined is not None:
            self.plugins.call("on_player_join", Player(conn, joined))

        # Poll fast so we can keep the link fresh from OUR side too: a dedicated
        # server should not depend on the client to prove the link is alive.
        conn.settimeout(1.0)
        silent = 0
        idle_drop = float(self.cfg["idle_drop_s"])
        info = None
        last_roster = 0.0

        # The whole loop is wrapped so the cleanup below ALWAYS runs: a malformed
        # frame (a bad CARSTATE header) must not unwind the thread and strand the
        # socket open with its slot still taken.
        try:
            while not self.stop.is_set():
                try:
                    tag, payload = m.recv_frame(conn)
                    if tag is not None:
                        _net(conn)[0] += m.ENV.size + len(payload)
                except socket.timeout:
                    silent += 1
                    # Send our own keepalive PING and only give the client up after
                    # `idle_drop_s` of real silence. Without this a quiet client (a
                    # lobby, a load) would be dropped by our own timeout.
                    if idle_drop and silent >= idle_drop:
                        self.log.warning("player %d '%s' timed out (%.0fs silent)"
                                         % (pid, name, idle_drop))
                        try:
                            self.drop_idle(pid)
                        except Exception:
                            pass
                        break
                    try:
                        _send(conn, m.TAG["ping"],
                                     struct.pack("<I", int(time.time() * 1000) & 0xFFFFFFFF))
                    except OSError:
                        break
                    # The roster, on the host's own cadence (mp_session.c refreshes
                    # it every 120 frames = ~2s). This is how a client learns a peer
                    # joined or left, and how a peer's car appears once its first
                    # carstate has landed.
                    alive, last_roster = self._send_roster_if_due(conn, last_roster, pid)
                    if not alive:
                        break
                    continue
                except Exception:
                    break
                if tag is None:
                    break
                silent = 0

                # the running client's half of the cadence (see the helper): it is
                # never idle, so the timeout branch alone would never reach it
                alive, last_roster = self._send_roster_if_due(conn, last_roster, pid)
                if not alive:
                    break

                if tag == m.TAG["carstate"]:
                    try:
                        with self.lock:
                            _f, count, _a, _b, _c = m.CARSTATE.unpack_from(payload, 0)
                            # bound the loop by what actually arrived: a bogus count
                            # must not spin, and a short frame must not read past it
                            avail = (len(payload) - m.CARSTATE.size) // m.CARSTATE_ENTRY.size
                            rows = min(count, max(0, avail))
                            forged = 0
                            for i in range(rows):
                                off = m.CARSTATE.size + i * m.CARSTATE_ENTRY.size
                                e = payload[off:off + m.CARSTATE_ENTRY.size]
                                # a row may only describe its sender (as for JPPD)
                                if len(e) == m.CARSTATE_ENTRY.size and e[0] == pid:
                                    self.cars[e[0]] = e
                                    self.car_seen[pid] = time.monotonic()
                                else:
                                    forged += 1
                    except Exception:
                        # a malformed frame is this connection's problem, not the
                        # server's: skip it and keep serving
                        self.log.debug("player %d '%s': ignoring a malformed carstate frame"
                                       % (pid, name))
                        continue
                    # Relay the OWNER's frame as it came, like the in-game host
                    # (MpHandleCarState -> MpHostRelay). Its header frame is the
                    # owner's own sim frame, and the peers key everything on it: the
                    # interpolation timeline, and MP_HIT.targetFrame, which the owner
                    # checks against its own pose history. The old rebroadcast
                    # restamped every player's row with this server's clock, so every
                    # contact named a frame the target never had and was rejected as
                    # "stale" -- no car-to-car collisions on a dedicated server -- and
                    # rows re-sent under a newer stamp played old poses as new ones.
                    if rows and not forged:
                        end = m.CARSTATE.size + rows * m.CARSTATE_ENTRY.size
                        # Optional wheel_angle tail (count int16s after the 61-byte
                        # rows). Old clients ignore leftover bytes; dropping the
                        # tail here would leave remote cars with straight front
                        # wheels on a dedi.
                        if len(payload) >= end + rows * m.CARSTATE_WHEEL_SIZE:
                            end += rows * m.CARSTATE_WHEEL_SIZE
                        self.broadcast(bytes(payload[:end]),
                                       m.TAG["carstate"], skip=conn)
                    if self.mark.active:
                        self.mark_carstate(pid)
                        self.mark_carstate_round(pid)
                elif tag in (m.TAG["ped"], m.TAG["traffic"]):
                    self.relay_peer_state(conn, tag, payload, pid)
                elif tag == m.TAG["hit"]:
                    relay.hit(self, conn, pid, payload)
                    if self.mark.active:
                        self.mark_hit_report(pid, payload)
                elif tag == m.TAG["color"]:
                    relay.color(self, conn, pid, payload)
                elif tag == m.TAG["channel"]:
                    relay.channel(self, conn, pid, payload)
                elif tag == m.TAG["chat"]:
                    self._chat(conn, payload, pid, name)
                elif tag == m.TAG["ping"]:
                    # Liveness. Echo the tick; with no PONG the client's last-receive
                    # clock stops advancing and it drops itself at its idle timeout.
                    try:
                        _send(conn, m.TAG["pong"], payload or b"\x00\x00\x00\x00")
                    except OSError:
                        break
                elif tag == m.TAG["car"]:
                    if self.note_car_pick(conn, payload):
                        self.broadcast(self.roster_bytes(), m.TAG["roster"])
                elif tag == m.TAG["pong"]:
                    self.note_pong(conn, payload)
                elif tag == m.TAG["round"]:
                    relay.round_state(self, conn, pid, payload)
                elif tag == m.TAG["mark"]:
                    relay.mark_state(self, conn, pid, payload)
                elif tag == m.TAG["leave"]:
                    break
        finally:
            with self.lock:
                info = self.clients.pop(conn, None)
                if info:
                    self.cars.pop(info["id"], None)
                    self.car_seen.pop(info["id"], None)
                    self.joined_at.pop(info["id"], None)
                    self.colors.pop(info["id"], None)
                    self.ped_models.pop(info["id"], None)
                _NET.pop(conn, None)
                with _ROSTER_LOCK:
                    _ROSTER_N.pop(conn, None)
            if info:
                self.plugins.call("on_player_leave", Player(conn, info))
                self.log.info("player %d '%s' left (%d/%d)"
                              % (info["id"], info["name"], self.player_count(), self.max_players))
                # Tell the others NOW: a client takes the leaver's Tanner and car
                # out of the world when the roster stops naming them, and waiting
                # for the next cadence left both standing for seconds.
                try:
                    self.broadcast(self.roster_bytes(), m.TAG["roster"])
                except Exception as e:
                    self.log.debug("leave roster broadcast failed: %s" % e)
                # ...and the round state without their row
                try:
                    self.broadcast_round_if_changed()
                except Exception as e:
                    self.log.debug("leave round broadcast failed: %s" % e)
            try:
                conn.close()
            except OSError:
                pass

    def _reject(self, conn, reason, text):
        """Refuse, and let the client READ the reason.

        The old path sent the frame and closed the socket at once, so the peer often
        got 0 bytes back -- "a refused client is told nothing" (TESTING.md, F3). The
        real host half-closes, lets the peer drain, then closes; this does the same,
        and every refusal in this file goes through it.
        """
        try:
            _send(conn, m.TAG["reject"], m.REJECT.pack(reason, 0, 0, 0, text.encode()))
        except OSError:
            pass

        try:
            conn.shutdown(socket.SHUT_WR)     # half-close: our bytes still arrive
        except OSError:
            pass

        try:
            conn.settimeout(1.0)
            while conn.recv(4096):            # drain what the peer is still sending
                pass
        except OSError:
            pass

        try:
            conn.close()
        except OSError:
            pass

    def _welcome(self, pid, running, matched=1, seed=0):
        # 15 values: playerId, maxPlayers, modsEnforced, modsMatched, running,
        # subGame, mpLevel, arena, gamemode, city, timeOfDay, weather, seed,
        # hostCar, rules  (mp_proto.h MP_WELCOME, 18 bytes since v11).
        # mpLevel carries the requested map shape: 0 = full city, 1 = multiplayer.
        # Arena only applies to multiplayer maps.
        return m.WELCOME.pack(pid, self.max_players, int(self.cfg["mod_check"]),
                              1 if matched else 0, running, 0, self.map_shape,
                              self.arena if self.map_shape else 0,
                              int(self.cfg["gamemode"]), self.city,
                              time_of_day_index(self.cfg), weather_index(self.cfg),
                              seed, 0xFF, self.rules_now() & 0xFF)

    def advert_rules(self):
        """The rules as ADVERTISED to a browser (beacon + master): the packed rules
        plus the browser flags in the high byte -- always DEDICATED here, and the
        lock when this server wants a password. Never what the session enforces."""
        r = self.rules_now() & 0xFF
        r |= m.ADV_DEDICATED
        if str(self.cfg.get("password") or ""):
            r |= m.ADV_PASSWORD
        return r

    # -- UDP beacon (LAN discovery)
    def beacon_loop(self):
        s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        s.setsockopt(socket.SOL_SOCKET, socket.SO_BROADCAST, 1)
        host = self.cfg["name"].encode()[:31] + b"\0" * 32
        host = host[:32]
        while not self.stop.is_set():
            if not self.beacon_on:
                self.stop.wait(self.cfg["beacon_ms"] / 1000.0)
                continue

            pkt = m.BEACON.pack(m.UDP_MAGIC, m.PROTO, self.port, host,
                                self.player_count(), self.max_players,
                                int(self.cfg["gamemode"]), 0, self.city,
                                1 if self.cfg["live"] else 0, 0,
                                self.advert_rules())
            try:
                # to the DISCOVERY port, never to our own session port: the session port
                # travels INSIDE the beacon, and a browser listens on the fixed one
                s.sendto(pkt, ("255.255.255.255", m.DISCOVERY_PORT))
            except OSError:
                pass
            self.stop.wait(self.cfg["beacon_ms"] / 1000.0)
        s.close()

    # -- master discovery registration
    def master_loop(self):
        base = master_base(self.cfg["master"])
        token = None
        interval = float(self.cfg["master_interval_s"])
        timeout = float(self.cfg["master_timeout_s"])
        backoff = 2.0

        def post(path, body):
            req = urllib.request.Request(base + path, data=json.dumps(body).encode(),
                                         headers={"Content-Type": "application/json"})
            with urllib.request.urlopen(req, timeout=timeout) as r:
                return r.status, json.loads(r.read().decode())

        while not self.stop.is_set():
            try:
                if token is None:
                    # Where players actually reach us, when that is not where the master
                    # sees us. Both halves matter behind NAT: the address it would record
                    # is private, and a remapping router can hand out a public port that
                    # differs from our session port.
                    adv = {}
                    if self.cfg["advertise_host"]:
                        adv["advertiseHost"] = self.cfg["advertise_host"]
                    if int(self.cfg["advertise_port"]):
                        adv["advertisePort"] = int(self.cfg["advertise_port"])

                    st, body = post("/v1/register", {
                        "name": self.cfg["master_name"] or self.cfg["name"],
                        "port": self.port, "city": self.city,
                        "gamemode": int(self.cfg["gamemode"]),
                        # the same packed byte the beacon carries, so a browser
                        # can name the mode from either source
                        "rules": self.advert_rules(),
                        "players": self.player_count(), "maxPlayers": self.max_players,
                        "inProgress": 1 if self.cfg["live"] else 0,
                        # whether this server checks a client's mod manifest, so a
                        # browser can warn before anyone tries to join
                        "modsEnforced": int(self.cfg["mod_check"]),
                        "protoVersion": m.PROTO, "sdkVersion": m.SDK,
                        **adv,
                    })
                    if st not in (200, 201):
                        raise OSError("register returned %s" % st)
                    token = body["token"]
                    self.master_state.update(base=base, registered=True,
                                             last="registered at %s"
                                             % time.strftime("%H:%M:%S"))
                    listed = str(body.get("host") or "")

                    # The master lists whatever address it saw us from. Behind a
                    # co-hosted master that is loopback or a private address unless
                    # `master` names something public -- and then the listing is
                    # useless to the internet while looking perfectly healthy here.
                    if listed and not self.cfg["advertise_host"] and is_private_host(listed):
                        why = ("loopback" if listed.startswith("127.") or listed == "localhost"
                               else "a private address")
                        msg = ("listed as %s:%d, which is %s: internet clients cannot "
                               "reach that. Point master at a PUBLIC address (so the "
                               "peer address it records is the right one), or set "
                               "advertise_host to the public name"
                               % (listed, self.port, why))
                        self.log.warning(msg)

                        if self.console is not None:
                            self.console.say("WARNING: " + msg)

                    self.log.info("registered with master %s as %s:%d"
                                  % (base, body.get("host"), body.get("port")))
                    backoff = 2.0
                else:
                    try:
                        post("/v1/heartbeat", {"token": token, "players": self.player_count()})
                    except urllib.error.HTTPError as e:
                        if e.code == 404:      # expired / master restarted -> re-register
                            self.log.warning("master forgot us; re-registering")
                            token = None
                            continue
                        raise
                # sleep a beat -- or less, when the rules changed and the listing
                # must say so now (readvertise): re-registering replaces our entry
                if self.readvertise_evt.wait(interval) and not self.stop.is_set():
                    self.readvertise_evt.clear()
                    token = None
            except (OSError, ValueError, KeyError) as e:
                self.master_state.update(base=base, registered=False,
                                         last="unreachable: %s" % e)
                self.log.warning("master %s unreachable (%s); retrying in %.0fs"
                                 % (base, e, backoff))
                self.stop.wait(backoff)
                backoff = min(backoff * 2, 60.0)
                token = None

        if token is not None:
            try:
                post("/v1/unregister", {"token": token})
                self.master_state.update(registered=False, last="unregistered")
                self.log.info("unregistered from master")
            except OSError:
                pass

    # -- lifecycle
    # -- console ----------------------------------------------------------
    def console_commands(self):
        """The operator's command table.

        `help` is generated from this by the Console, so a command cannot exist
        without being listed -- and every handler takes the rest of the typed line
        as one string, so quoting is the operator's problem, not a parser's.
        """
        return [
            ("status", "name, port, city, mode, players, uptime, beacon, master", self.cmd_status),
            ("list", "connected players: id, name, address, how long", self.cmd_list),
            ("say", "broadcast a line into every player's console: say <text>", self.cmd_say),
            ("kick", "drop a player, telling them: kick <id> [reason]  ('list' shows ids)", self.cmd_kick),
            ("beacon", "LAN beacon: beacon [on|off], or its state", self.cmd_beacon),
            ("intermission", "seconds between rounds: intermission [3..30], or its value", self.cmd_intermission),
            ("master", "discovery-server registration state", self.cmd_master),
            ("stop", "close the server (unregisters from the master)", self.cmd_stop),
            ("help", "list these commands", self.cmd_help),
            ("plugins", "loaded and disabled plugins", self.cmd_plugins),
        ] + self.plugins.console_entries({"status", "list", "say", "kick", "beacon", "intermission",
                                          "master", "stop", "help", "plugins"})

    def cmd_plugins(self, _rest):
        rows = ["loaded:   %s" % (", ".join(n for n, _ in self.plugins.plugins) or "none")]
        for n, why in sorted(self.plugins.disabled.items()):
            rows.append("disabled: %s (%s)" % (n, why))
        return "\n".join(rows)

    def cmd_help(self, _rest):
        return self.console.help_text() if self.console is not None else ""

    def cmd_status(self, _rest):
        adv = ""
        if self.cfg["advertise_host"] or int(self.cfg["advertise_port"]):
            adv = " (advertised as %s:%d)" % (self.cfg["advertise_host"],
                                              int(self.cfg["advertise_port"]) or self.port)
        return "\n".join([
            "name:      %s" % self.cfg["name"],
            "session:   TCP/%d%s" % (self.port, adv),
            "city:      %d" % self.city,
            "map mode:  %s" % ("multiplayer" if self.map_shape else "single-player city"),
            "arena:     %d (multiplayer map 0..%d)" % (self.arena, m.ARENA_MAX),
            "gamemode:  %d" % int(self.cfg["gamemode"]),
            "round:     %d (%s)" % (self.round.number,
                                    {m.ROUND_PHASE_IDLE: "idle", m.ROUND_PHASE_LIVE: "live",
                                     m.ROUND_PHASE_ENDED: "ended"}.get(self.round.phase, "?")),
        ] + ([
            "mark:      %s, %d s, %s, marked %s" % (
                m.mode_name(self.mark.gamemode), self.mark.seconds,
                {m.MARK_PHASE_WAITING: "waiting", m.MARK_PHASE_LIVE: "live",
                 m.MARK_PHASE_ENDED: "ended",
                 m.MARK_PHASE_COUNTDOWN: "countdown"}.get(self.mark.phase, "?"),
                self.mark.marked if self.mark.marked >= 0 else "nobody")
        ] if self.mark.active else []) + [
            "rules:     %s" % rules_text(self.rules_now()),
            "time:      %s, %s" % (TIMES_OF_DAY[time_of_day_index(self.cfg)],
                                   WEATHERS[weather_index(self.cfg)]),
            "players:   %d/%d" % (self.player_count(), self.max_players),
            "uptime:    %s" % duration(time.time() - self.started),
            "beacon:    %s" % (("every %dms to UDP/%d"
                                % (int(self.cfg["beacon_ms"]), m.DISCOVERY_PORT))
                               if self.beacon_on else "off"),
            "master:    %s" % (self.master_state["last"] or "not configured"),
        ])

    def cmd_list(self, _rest):
        with self.lock:
            rows = sorted((c["id"], c["name"], c["addr"],
                           duration(time.time() - c.get("since", time.time())))
                          for c in self.clients.values())

        if not rows:
            return "no players connected"

        return "\n".join("%3d  %-20s %-21s %s" % r for r in rows)

    def cmd_say(self, rest):
        if not rest:
            return "say what?  (say <text>)"

        # 0xFF is not a player id, so the client's chat handler finds no name for it
        # and prints the text on its own -- which is what a server line wants. The
        # prefix is there because the text would otherwise read as a player's.
        # No "SERVER:" prefix: the client labels a speaker with no player row as
        # SERVER itself (0xFF matches no player), so a prefix would double it.
        for piece in _chat_chunks(rest):
            self.broadcast(m.CHAT.pack(0xFF, 0, 0, 0, piece), m.TAG["chat"])
        self.log.info("console: said %r" % rest)
        return "said to %d player(s)" % self.player_count()

    def cmd_kick(self, rest):
        parts = (rest or "").strip().split(None, 1)

        if not parts or not parts[0].isdigit():
            return "kick who?  (kick <id> [reason]; 'list' shows the ids)"

        return self.kick_player(int(parts[0]), parts[1] if len(parts) > 1 else None)

    @staticmethod
    def kick_text(by, reason):
        """The text a kicked player sees, cut to fit the KICK tail (NUL included)
        without splitting a UTF-8 character. A reason is optional: without one
        they still see "Kicked by <by>"."""
        by = " ".join(str(by).split()) if by else "moderator"
        reason = " ".join(str(reason).split()) if reason else ""
        text = ("Kicked by %s: %s" % (by, reason)) if reason else ("Kicked by %s" % by)
        raw = text.encode("utf-8")[:m.KICK_TEXT_LEN - 1]
        return raw.decode("utf-8", "ignore")

    @staticmethod
    def kick_message(text):
        """Cut an exact kick line to the tail (NUL included), safely."""
        raw = " ".join(str(text).split()).encode("utf-8")[:m.KICK_TEXT_LEN - 1]
        return raw.decode("utf-8", "ignore")

    def kick_player(self, pid, reason=None, by="moderator", announce=True, rejoin=False, text=None):
        with self.lock:
            target = [(conn, c) for conn, c in self.clients.items() if c["id"] == pid]

        if not target:
            return "no player %d connected  ('list')" % pid

        conn, c = target[0]
        reason = " ".join(str(reason).split()) if reason else ""
        if text:
            msg = self.kick_message(text)
        else:
            msg = self.kick_text(by, reason)

        # Always attach the optional text tail (old clients read only the
        # 4-byte head). The client shows it via jer_error, then leaves.
        # rejoin: KICK reserved[0] flag -- new clients reconnect on their own (and
        # keep their car); old ones just see the kick text.
        payload = m.KICK.pack(pid, m.KICK_FLAG_REJOIN if rejoin else 0, 0, 0)
        if rejoin:
            with self.lock:
                self.rejoin_quiet[c["name"]] = time.monotonic() + REJOIN_QUIET_S
        payload += msg.encode("utf-8").ljust(m.KICK_TEXT_LEN, b"\0")
        try:
            self.send_to(conn, m.TAG["kick"], payload)
        except OSError:
            pass

        if reason:
            why = " by %s: %s" % (by, reason)
        elif text:
            why = ": %s" % msg
        else:
            why = " by %s" % by
        self.log.info("kicked player %d '%s' (%s)%s" % (pid, c["name"], c["addr"], why))

        if announce and not rejoin:
            if reason:
                line = "%s was kicked by %s: %s" % (c["name"], by, reason)
            elif text:
                if text.lower().startswith("kicked "):
                    line = "%s was %s" % (c["name"], text[0].lower() + text[1:])
                else:
                    line = "%s was kicked: %s" % (c["name"], text)
            else:
                line = "%s was kicked by %s" % (c["name"], by)
            try:
                self.send_server_chat(line, skip=conn)
            except Exception:
                pass

        try:
            # HALF-CLOSE, not SHUT_RDWR. The KICK frame is already in the socket;
            # SHUT_RDWR at this point can discard it, which is exactly the
            # "server switched city, rejoin" case the client never hears -- it
            # drops to the frontend instead of arming its auto-rejoin. Closing
            # the write side sends FIN after the KICK, so the peer reads the
            # frame first and then EOF. Same rule as _reject above.
            conn.shutdown(socket.SHUT_WR)
        except OSError:
            pass

        return "kicked player %d '%s'%s" % (pid, c["name"], (": " + reason) if reason else ((": " + msg) if text else ""))

    def drop_idle(self, pid):
        """The auto-idle path: tell them why, then half-close (same as a kick)."""
        return self.kick_player(pid, text="Kicked for idling", by="auto-idle", announce=True)

    def kick_all(self, text, announce=False):
        """Kick every connected player with the same exact message."""
        with self.lock:
            pids = [c["id"] for c in self.clients.values()]
        results = []
        for pid in pids:
            results.append(self.kick_player(pid, text=text, announce=announce))
        return results

    def cmd_beacon(self, rest):
        arg = (rest or "").strip().lower()

        if arg in ("on", "off"):
            self.beacon_on = (arg == "on")
            self.log.info("console: beacon %s" % arg)
            return "beacon %s" % arg

        if arg:
            return "usage: beacon [on|off]"

        return "beacon is %s (every %dms to UDP/%d)" % (
            "on" if self.beacon_on else "off", int(self.cfg["beacon_ms"]), m.DISCOVERY_PORT)

    def cmd_intermission(self, rest):
        arg = (rest or "").strip()

        if arg:
            try:
                secs = int(arg)
            except ValueError:
                return "usage: intermission [%d..%d]" % (markref.INTERMISSION_S_MIN, markref.INTERMISSION_S_MAX)
            secs = markref.clamp_intermission_s(secs)
            with self.lock:
                self.cfg["intermission_s"] = secs
                self.mark.intermission_total_ms = secs * 1000
            self.log.info("console: intermission %ds" % secs)
            return "intermission %ds (from the next round's end)" % secs

        return "intermission is %ds" % (self.mark.intermission_total_ms // 1000)

    def cmd_master(self, rest):
        if (rest or "").strip():
            return "usage: master"

        st = self.master_state

        if not st["base"]:
            return "no discovery server configured  (config 'master' is empty)"

        return "\n".join([
            "discovery:  %s" % st["base"],
            "registered: %s" % ("yes" if st["registered"] else "no"),
            "last:       %s" % (st["last"] or "-"),
            "heartbeat:  every %ss" % self.cfg["master_interval_s"],
        ])

    def cmd_stop(self, _rest):
        self.log.info("console: stop requested")
        self.kick_all("Server shutting down")
        self.stop.set()
        self.readvertise_evt.set()       # wake the master loop so it unregisters now
        return "stopping (unregisters from the master, closes players)..."

    def run(self):
        srv = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
        srv.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        try:
            srv.bind(("0.0.0.0", self.port))
        except OSError as e:
            self.log.error("could not bind TCP/%d: %s" % (self.port, e))
            return 1
        srv.listen(self.max_players)
        srv.settimeout(0.5)
        self.log.info("listening on TCP/%d (city %d, multiplayer map %d, up to %d players); Ctrl-C to stop"
                      % (self.port, self.city, self.arena, self.max_players))

        threads = []
        if self.cfg["beacon"]:
            threads.append(threading.Thread(target=self.beacon_loop, daemon=True))
        if self.cfg["master"]:
            threads.append(threading.Thread(target=self.master_loop, daemon=True))
        threads.append(threading.Thread(target=tick_loop, args=(self.plugins, self.stop),
                                        daemon=True))
        if self.mark.active:
            threads.append(threading.Thread(target=self.mark_loop, daemon=True))
        for t in threads:
            t.start()

        try:
            while not self.stop.is_set():
                try:
                    conn, addr = srv.accept()
                except socket.timeout:
                    continue
                except OSError:
                    break
                threading.Thread(target=self.serve, args=(conn, addr), daemon=True).start()
        finally:
            # Tell anyone still connected why the session is ending, while their
            # serve threads can still deliver the KICK, then stop accepting.
            self.kick_all("Server shutting down")
            self.stop.set()
            self.readvertise_evt.set()
            srv.close()
            self.plugins.unload()
            self.log.info("shutting down (uptime %.0fs, %d player(s))"
                          % (time.time() - self.started, self.player_count()))
        for t in threads:
            t.join(timeout=3)
        return 0


# ------------------------------------------------------------------------- main
def parse_args(argv):
    ap = argparse.ArgumentParser(description="headless dedicated server for the JERICHO mp mod")
    ap.add_argument("--config", default=None,
                    help="JSON config file (default: dediserver.json beside this script)")
    ap.add_argument("--port", type=int)
    ap.add_argument("--name")
    ap.add_argument("--city", type=int, help="GameLevel the clients load (0..3)")
    ap.add_argument("--arena", type=int,
                    help="which multiplayer map clients load (0..3; the game's -mp N; "
                         "Driver 2 ships 0 and 1 per city)")
    ap.add_argument("--gamemode", metavar="MODE",
                    help="game mode by id or name: 0 takearide, 1 foxnhounds, "
                         "2 carbombtag, 3 copsnrobbers")
    ap.add_argument("--mode-time", type=int, dest="mode_time", metavar="MIN",
                    help="round time in minutes for modes 1-3, 1..5 (default: the mode's own)")
    ap.add_argument("--mode-time-s", type=int, dest="mode_time_s", metavar="SEC",
                    help="round time in seconds for modes 1-3, 30..600 (default: Car Bomb "
                         "Tag 60, Fox n Hounds 90, Cops n Robbers 120)")
    ap.add_argument("--intermission", type=int, dest="intermission_s", metavar="SEC",
                    help="seconds between a round ending and the next (3..30, default 8)")
    ap.add_argument("--max-players", type=int)
    ap.add_argument("--beacon", dest="beacon", action="store_true", default=None)
    ap.add_argument("--no-beacon", dest="beacon", action="store_false")
    ap.add_argument("--beacon-ms", type=int)
    ap.add_argument("--idle-drop", type=float, dest="idle_drop_s", help="seconds of silence that drop a client (0 = never)")
    ap.add_argument("--cops", dest="cops", action="store_true", default=None,
                    help="police cars spawn (default)")
    ap.add_argument("--no-cops", dest="cops", action="store_false")
    ap.add_argument("--cop-difficulty", type=int, choices=(0, 1, 2), metavar="N",
                    help="cop difficulty 0..2 (default 1)")
    ap.add_argument("--cop-immunity", action="store_true", default=None,
                    help="cops exist but never come after anyone")
    ap.add_argument("--invulnerable", action="store_true", default=None,
                    help="cars take no damage")
    ap.add_argument("--allow-cheats", dest="allow_cheats", action="store_true", default=None,
                    help="players may use the pause menu's cheats (default: Take a Ride only)")
    ap.add_argument("--no-cheats", dest="allow_cheats", action="store_false")
    ap.add_argument("--allow-exit-car", dest="allow_exit_car", action="store_true", default=None,
                    help="players may get out of their car (default: Take a Ride only)")
    ap.add_argument("--no-exit-car", dest="allow_exit_car", action="store_false")
    ap.add_argument("--time-of-day", choices=TIMES_OF_DAY, help="session time of day (default day)")
    ap.add_argument("--weather", choices=WEATHERS, help="session weather (default clear)")
    ap.add_argument("--log-level", choices=sorted(LEVELS))
    ap.add_argument("--log-file")
    ap.add_argument("--master", help="master discovery URL, e.g. http://host:8100 ('' disables)")
    ap.add_argument("--master-name", help="name to register with the master (default: --name)")
    ap.add_argument("--advertise-port", metavar="N", type=int,
                    help="the public port players dial, if the router remaps it (0 = this "
                         "server's own --port). Only needed when the forward is not 1:1")
    ap.add_argument("--advertise-host", metavar="HOST",
                    help="the address players reach this server on, if that is not the "
                         "address the master sees (a NAT'd server: your public IP or hostname). "
                         "The listing is unusable without it behind NAT")
    ap.add_argument("--master-interval", type=float, dest="master_interval_s")
    return ap.parse_args(argv)


RULE_KEYS = ("cops", "cop_difficulty", "cop_immunity", "invulnerable")


TIMES_OF_DAY = ("dawn", "day", "dusk", "night")      # engine order (0..3)
WEATHERS = ("clear", "rain", "wet")                   # engine order (0..2)


def _named_index(value, names, default):
    v = str(value).strip().lower()
    if v.isdigit() and int(v) < len(names):
        return int(v)
    return names.index(v) if v in names else default


def time_of_day_index(cfg):
    return _named_index(cfg.get("time_of_day", "day"), TIMES_OF_DAY, 1)


def weather_index(cfg):
    return _named_index(cfg.get("weather", "clear"), WEATHERS, 0)


def parse_gamemode(value):
    """A mode id from a number or a name ("foxnhounds", "Cops n Robbers", "cnr" ...).
    Only the modes this build knows (mp_test.GAMEMODE_NAMES, mirrored from
    mp_mode.c's selectable rows). ValueError otherwise."""
    if isinstance(value, bool):
        raise ValueError("game mode is a number or a name")
    try:
        gid = int(value)
    except (TypeError, ValueError):
        key = re.sub(r"[^a-z]", "", str(value).lower()).replace("and", "n")
        gid = GAMEMODE_ALIASES.get(key)
        if gid is None:
            for k, name in m.GAMEMODE_NAMES.items():
                if re.sub(r"[^a-z]", "", name.lower()).replace("and", "n") == key:
                    gid = k
        if gid is None:
            raise ValueError("unknown game mode %r; one of %s" % (value, gamemode_list()))
    if gid not in m.GAMEMODE_NAMES:
        raise ValueError("game mode %d is not known; one of %s" % (gid, gamemode_list()))
    return gid


GAMEMODE_ALIASES = {"ride": 0, "free": 0, "freeroam": 0, "tar": 0,
                    "fox": 1, "foxhounds": 1, "fnh": 1, "hounds": 1,
                    "bomb": 2, "bombtag": 2, "cbt": 2, "tag": 2,
                    "cops": 3, "copsrobbers": 3, "cnr": 3, "robbers": 3}


def gamemode_list():
    return ", ".join("%d %s" % (k, v) for k, v in sorted(m.GAMEMODE_NAMES.items()))


def pack_rules(cops, invuln, diff, immune):
    """mp_proto.h MP_RULES_PACK: cops 0x1, invuln 0x2, difficulty << 2 (mask 0x3), immune 0x10."""
    return ((0x1 if cops else 0) | (0x2 if invuln else 0)
            | ((int(diff) & 0x3) << 2) | (0x10 if immune else 0))


RULE_CHEATS = 0x20       # mp_proto.h MP_RULE_CHEATS (mp 0.25)
RULE_CHEATS_SET = 0x40   # MP_RULE_CHEATS_SET: the CHEATS bit is meaningful


def cheats_for(cfg, gamemode):
    """allow_cheats from the config (true/false), or the mode's default when it is
    null / absent: Take a Ride (0) on, every contest off (mp_mode.c MpModeAllowsCheats)."""
    v = cfg.get("allow_cheats")
    if v is None:
        return int(gamemode) == 0
    return bool(v)


def exit_allowed_for(cfg, gamemode):
    """allow_exit_car from the config (true/false), or the mode's default when it is
    null / absent: Take a Ride only (mp_mode.c MpModeAllowsExit). mp 0.25."""
    v = cfg.get("allow_exit_car")
    if v is None:
        return bool(m.mode_allows_exit(int(gamemode)))
    return bool(v)


def rule_presets_for(cfg):
    """(respawn_preset, swap_preset) ids from the config's names (mp 0.25); 0 = the mode's own.
    An unknown name is ignored (0), as the in-game host's ini does."""
    r = str(cfg.get("respawn_preset") or "").strip().lower()
    s = str(cfg.get("car_swap_preset") or "").strip().lower()
    return m.RESPAWN_PRESETS.get(r, 0), m.SWAP_PRESETS.get(s, 0)


def with_cheats(packed, allowed):
    """mp_proto.h MP_RULES_WITH_CHEATS."""
    return (int(packed) & ~(RULE_CHEATS | RULE_CHEATS_SET)) | RULE_CHEATS_SET | (RULE_CHEATS if allowed else 0)


def rules_text(packed):
    text = "cops %s, difficulty %d, immunity %s, invulnerable %s" % (
        "on" if packed & 0x1 else "off", (packed >> 2) & 0x3,
        "on" if packed & 0x10 else "off", "on" if packed & 0x2 else "off")
    if packed & RULE_CHEATS_SET:
        text += ", cheats %s" % ("allowed" if packed & RULE_CHEATS else "off")
    return text


def resolve_rules(cfg, file_keys):
    """Set cfg["rules"] (the packed int the wire uses) from the readable keys.

    An old config that carries "rules" and none of the readable keys is honoured
    as-is; returns True then, so the caller can log a deprecation line."""
    legacy = ("rules" in file_keys and not any(k in file_keys for k in RULE_KEYS)
              and True)
    if legacy:
        cfg["rules"] = int(cfg["rules"]) & 0x1F
        return True
    diff = int(cfg.get("cop_difficulty", 1))
    if diff < 0 or diff > 2:
        diff = 1
    cfg["cop_difficulty"] = diff
    cfg["rules"] = pack_rules(cfg.get("cops", True), cfg.get("invulnerable", False),
                              diff, cfg.get("cop_immunity", False))
    return False


def _legacy_rule_skip(path):
    """A legacy file ("rules", none of the readable rule keys) is honoured as-is;
    adding the readable keys would silently replace it, so they are not added."""
    try:
        with open(path, "r", encoding="utf-8") as f:
            keys = set(json.load(f))
    except (OSError, ValueError, TypeError):
        return ()
    if "rules" in keys and not any(k in keys for k in RULE_KEYS):
        return RULE_KEYS
    return ()


def build_config(argv):
    args = parse_args(argv)
    path = args.config
    if path is None:
        default_path = os.path.join(HERE, CONFIG_NAME)
        note = ensure_config(default_path, os.path.join(HERE, EXAMPLE_NAME))
        if note:
            print("[dedi] " + note, file=sys.stderr)
        path = default_path if os.path.exists(default_path) else ""
    if path:
        upgrade_config(path, DEFAULTS, skip=_legacy_rule_skip(path),
                       say=lambda msg: print("[dedi] " + msg, file=sys.stderr))
    cfg = load_config(path, DEFAULTS)
    apply_overrides(cfg, args, (
        ("port", "port"), ("name", "name"), ("city", "city"), ("arena", "arena"),
        ("gamemode", "gamemode"), ("mode_time", "mode_time"), ("mode_time_s", "mode_time_s"),
        ("intermission_s", "intermission_s"),
        ("max_players", "max_players"), ("beacon", "beacon"), ("beacon_ms", "beacon_ms"),
        ("idle_drop_s", "idle_drop_s"), ("cops", "cops"),
        ("cop_difficulty", "cop_difficulty"), ("cop_immunity", "cop_immunity"),
        ("invulnerable", "invulnerable"), ("allow_cheats", "allow_cheats"),
        ("allow_exit_car", "allow_exit_car"),
        ("time_of_day", "time_of_day"), ("weather", "weather"),
        ("log_level", "log_level"), ("log_file", "log_file"),
        ("master", "master"), ("master_name", "master_name"),
        ("advertise_host", "advertise_host"), ("advertise_port", "advertise_port"),
        ("master_interval_s", "master_interval_s"),
    ))
    file_keys = set()
    if path:
        with open(path, "r", encoding="utf-8") as f:
            file_keys = set(json.load(f))
    if any(getattr(args, k, None) is not None for k in RULE_KEYS):
        file_keys |= {"cops"}      # a rules flag on the command line wins over a legacy int
    cfg["_rules_legacy"] = resolve_rules(cfg, file_keys)
    try:
        cfg["gamemode"] = parse_gamemode(cfg.get("gamemode", 0) or 0)
    except ValueError as e:
        print("[dedi] %s; using 0 (%s)" % (e, m.mode_name(0)), file=sys.stderr)
        cfg["gamemode"] = 0
    return cfg, path


def main(argv=None):
    cfg, path = build_config(argv)
    log = Log(cfg.get("log_level", "info"), cfg.get("log_file", ""))
    if path:
        log.debug("config: %s" % path)
    proto_check.assert_ok()
    if cfg.pop("_rules_legacy", False):
        log.warning("config: \"rules\": %d is deprecated -- use \"cops\", \"cop_difficulty\", "
                    "\"cop_immunity\", \"invulnerable\" (%s)" % (cfg["rules"], rules_text(cfg["rules"])))
    log.info("rules: %s" % rules_text(int(cfg["rules"])))

    # -- the values that would otherwise fail quietly
    cleaned = normalise_host(cfg["advertise_host"])

    if cleaned != (cfg["advertise_host"] or ""):
        log.warning("advertise_host %r -> %r (a scheme, path or port cannot be part "
                    "of a host; the port has its own key)"
                    % (cfg["advertise_host"], cleaned))
        cfg["advertise_host"] = cleaned

    # The listing's name comes from the wire's 32-byte field, and the master
    # refuses anything outside 1..31 rather than truncating it itself -- so a long
    # name costs the WHOLE registration (a 400 the log calls "master unreachable"),
    # which reads like a network fault and is not one.
    name = str(cfg["name"] or "")

    if not (1 <= len(name) <= 31):
        trimmed = (name.strip() or "JERICHO Server")[:31]
        log.warning("name %r is %d characters; a listing's name is 1..31 (the wire "
                    "field is 32 bytes with its terminator) and the master rejects the "
                    "whole registration outside that, so it will be listed as %r"
                    % (name, len(name), trimmed))
        cfg["name"] = trimmed

    if int(cfg["max_players"]) > m.MAX_PLAYERS:
        log.warning("max_players %d is above the protocol's %d -- a player's slot is a "
                    "number in MP_MAX_PLAYERS' range, and the client's roster holds %d, "
                    "so the extra seats could not be used; using %d"
                    % (int(cfg["max_players"]), m.MAX_PLAYERS, m.MAX_PLAYERS, m.MAX_PLAYERS))
        cfg["max_players"] = m.MAX_PLAYERS

    if int(cfg["city"]) < 0 or int(cfg["city"]) > 3:
        log.warning("city %d is outside 0..3 (CHICAGO, HAVANA, LAS VEGAS, RIO); the "
                    "clients will load whatever it names, if the level registry has it"
                    % int(cfg["city"]))

    mode = str(cfg.get("map_mode", MAP_MODE_MP)).strip().lower()
    if mode not in (MAP_MODE_CITY, MAP_MODE_MP):
        log.warning("map_mode %r is not city or mp; using mp" % mode)
        mode = MAP_MODE_MP
    cfg["map_mode"] = mode
    arena = int(cfg["arena"])
    if not 0 <= arena <= m.ARENA_MAX:
        log.warning("arena %d is not 0..%d (a city's multiplayer maps); using 0"
                    % (arena, m.ARENA_MAX))
        arena = 0
    cfg["arena"] = arena

    for key, names, idx in (("time_of_day", TIMES_OF_DAY, time_of_day_index),
                            ("weather", WEATHERS, weather_index)):
        if _named_index(cfg[key], names, -1) < 0:
            log.warning("%s %r is not one of %s; using %s"
                        % (key, cfg[key], "/".join(names), names[idx(cfg)]))
        cfg[key] = names[idx(cfg)]

    cfg["_config_path"] = path
    server = Dedicated(cfg, log)

    log.debug("signals: %s" % ", ".join(install_signals(server.stop, log)))

    console = Console(log, server.console_commands())
    server.console = console
    console.start()

    return server.run()

