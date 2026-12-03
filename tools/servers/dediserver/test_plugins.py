"""The dedicated server's plugin system and its built-in commands/admin plugins.

  * loading: a good user plugin loads, a broken one (raises in on_load, or fails
    to import) is logged and disabled while the server keeps going, and an
    ENABLED_BY_DEFAULT = False plugin stays off unless named;
  * routing: '!'/'/' lines are consumed and answered privately, ordinary chat is
    relayed, admin commands are refused to players and allowed to admins;
  * identity: the JPID block in a HELLO, and admins recognised by it;
  * !login: right/wrong password and the rate limit.

No sockets: sends are captured by replacing Dedicated.send_to / broadcast.
"""

import os
import shutil
import sys
import tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.dirname(HERE))
sys.path.insert(0, os.path.dirname(os.path.dirname(HERE)))
sys.path.insert(0, HERE)

import dediserver as d          # noqa: E402
HERE_T = os.path.dirname(os.path.abspath(__file__))
import mp_test as m             # noqa: E402
from serverkit import Console   # noqa: E402

GOOD = '''
loaded = []
def on_load(server):
    loaded.append(server)
    server.register_command("ping", lambda caller, args: "pong " + args)
    server.register_command("help", lambda caller, args: "hijacked")
def on_chat(player, text):
    return text == "swallow me"
'''
BROKEN_LOAD = "def on_load(server):\n    raise RuntimeError('boom')\n"
BROKEN_IMPORT = "def broken(:\n"
OFF = "ENABLED_BY_DEFAULT = False\ndef on_load(server):\n    raise SystemExit('must not load')\n"

ADMIN_ID = "00112233-4455-4677-8899-AABBCCDDEEFF"       # listed in upper case, dashed
ADMIN_NORM = ADMIN_ID.lower()


class FakeConn:
    def __init__(self, name):
        self.name = name

    def shutdown(self, how):
        self.closed = True


def chat_text(frame):
    return frame[4:].split(b"\0")[0].decode("latin1")


def build(tmp, **extra):
    import json
    cfg_path = os.path.join(tmp, "dedi.json")
    with open(cfg_path, "w") as f:
        json.dump({"name": "Plugin Test", "custom_key": 42}, f)
    cfg = dict(d.DEFAULTS)
    cfg["_config_path"] = cfg_path
    cfg.update({"name": "Plugin Test", "master": "", "beacon": False,
                "plugins_dir": tmp, "admins": [ADMIN_ID], "admin_password": "s3cret"})
    cfg.update(extra)
    server = d.Dedicated(cfg, d.Log("error"))
    server.sent = []                                   # (conn or None, text)
    server.send_to = lambda conn, tag, payload: server.sent.append((conn, chat_text(payload)))
    server.broadcast = lambda payload, tag, skip=None: server.sent.append((None, chat_text(payload)))
    return server


def join(server, slot, name, player_id=None):
    conn = FakeConn(name)
    server.clients[conn] = {"id": slot, "name": name, "addr": "10.0.0.%d:5000" % slot,
                            "player_id": player_id}
    server.plugins.call("on_player_join", d.Player(conn, server.clients[conn]))
    return conn


def say(server, conn, text):
    info = server.clients[conn]
    server.sent.clear()
    server._chat(conn, m.CHAT.pack(info["id"], 0, 0, 0, text.encode()), info["id"], info["name"])
    return list(server.sent)


def con_run(srv, line):
    """Run a console command the way Console.dispatch does, and return its text."""
    name, _, rest = line.strip().partition(" ")
    cmd = srv.console.commands.get(name)
    return "" if cmd is None else (cmd[2](rest.strip()) or "")


def main():
    fails = 0

    def check(name, ok, detail=""):
        nonlocal fails
        print("[%s] %s%s" % ("PASS" if ok else "FAIL", name, (" -- " + str(detail)) if detail else ""))
        fails += 0 if ok else 1

    tmp = tempfile.mkdtemp()
    try:
        for n, src in (("good", GOOD), ("broken_load", BROKEN_LOAD),
                       ("broken_import", BROKEN_IMPORT), ("off", OFF)):
            with open(os.path.join(tmp, n + ".py"), "w") as f:
                f.write(src)

        server = build(tmp)
        loaded = [n for n, _ in server.plugins.plugins]
        check("built-ins load", loaded[:3] == ["admin", "announce", "commands"], loaded)
        check("a good user plugin loads", "good" in loaded, loaded)
        check("a plugin raising in on_load is disabled",
              "broken_load" in server.plugins.disabled and "broken_load" not in loaded)
        check("a plugin that cannot import is disabled", "broken_import" in server.plugins.disabled)
        check("ENABLED_BY_DEFAULT = False stays off", "off" not in loaded and "off" not in server.plugins.disabled)
        check("console lists plugins", "broken_load" in server.cmd_plugins(""))

        # -- identity
        pid_hex = "0123456789ab4def8123456789abcdef"
        hello = m.build_hello("Ann", mods=[("mp", "0.12.0")], player_id=bytes.fromhex(pid_hex))
        check("JPID parses to a dashed UUID", m.parse_player_id(hello) == "01234567-89ab-4def-8123-456789abcdef",
              m.parse_player_id(hello))
        check("ids: plain/dashed/upper/braces all normalize",
              len({m.normalize_player_id(x) for x in (pid_hex, pid_hex.upper(), "{01234567-89AB-4def-8123-456789abcdef}",
                                                      "01234567-89ab-4def-8123-456789abcdef")}) == 1)
        check("ids: junk is refused", m.normalize_player_id("not-an-id") is None and m.normalize_player_id(pid_hex[:-2]) is None)
        check("a clashing command from another plugin is refused",
              server.plugins.commands["help"].plugin == "commands")
        check("no JPID -> None", m.parse_player_id(m.build_hello("Old", mods=[("mp", "1")])) is None)
        check("JPID is not read as a mod row", len(d.parse_manifest(hello)) == 1)
        vh = m.build_hello("Ver", mods=[("mp", "0.12.0"), ("carhacks", "1.0")],
                           player_id=bytes.fromhex(pid_hex), version="0.10.4-dev")
        check("JPVR parses after JPID", m.parse_hello_version(vh) == "0.10.4-dev", m.parse_hello_version(vh))
        check("JPVR is not read as a mod row", len(d.parse_manifest(vh)) == 2)
        check("no JPVR -> None", m.parse_hello_version(hello) is None)
        check("JPID+JPVR stay under one manifest row (old servers)",
              len(m.build_hello("x", player_id=bytes(16), version="9" * 40)) - m.HELLO.size < m.MODI.size)
        no_jpar = m.build_hello("Old", mods=[("mp", "1")], player_id=bytes(16), version="0.14.0")
        with_jpar = m.build_hello("New", mods=[("mp", "1")], player_id=bytes(16), version="0.14.1",
                                  password="secret", arenas=m.HELLO_ARENA_VEGAS23)
        check("no JPAR block -> arena bits 0", m.parse_hello_arenas(no_jpar) == 0, m.parse_hello_arenas(no_jpar))
        check("JPAR after JPID/JPVR/JPPW -> Vegas 2/3 bit",
              m.parse_hello_arenas(with_jpar) == m.HELLO_ARENA_VEGAS23, m.parse_hello_arenas(with_jpar))
        check("JPAR is not read as a mod row", len(d.parse_manifest(with_jpar)) == 1)
        check("password still parses when JPAR follows", m.parse_hello_password(with_jpar) == "secret")
        check("mods digest ignores order and disabled rows",
              m.mods_digest([("a", "1", 1), ("b", "2", 1), ("c", "3", 0)])
              == m.mods_digest([("b", "2", 1), ("a", "1", 1)]))

        # -- routing
        bob = join(server, 1, "Bob")
        boss = join(server, 2, "Boss", ADMIN_NORM)
        check("listed id is admin on join", server.clients[boss].get("admin") is True)
        check("unlisted is not admin", not server.clients[bob].get("admin"))

        out = say(server, bob, "hello all")
        check("plain chat is relayed", out == [(None, "hello all")], out)
        out = say(server, bob, "!ping x")
        check("a command is consumed and answered privately", out == [(bob, "pong x")], out)
        out = say(server, bob, "/ping y")
        check("'/' works too", out == [(bob, "pong y")], out)
        out = say(server, bob, "swallow me")
        check("a plugin's on_chat can consume a line", out == [], out)
        out = say(server, bob, "!help")
        text = " ".join(t for _, t in out)
        check("!help lists player commands", "!whoami" in text and "!ping" in text, text)
        check("!help hides admin commands from players", "!kick" not in text, text)
        out = say(server, boss, "!help")
        check("!help shows admins the admin commands", "!kick" in " ".join(t for _, t in out))

        out = say(server, bob, "!cops off")
        check("admin command denied to a player", "for admins" in out[0][1] and server.cfg["cops"] is True, out)
        out = say(server, boss, "!cops off")
        check("admin command allowed to an admin", server.cfg["cops"] is False and server.cfg["rules"] & 1 == 0, out)
        check("a rules change asks for a re-advertise", server.readvertise_evt.is_set())
        out = say(server, boss, "!difficulty 2")
        check("!difficulty packs into rules", (server.cfg["rules"] >> 2) & 3 == 2, out)
        out = say(server, bob, "!whoami")
        check("!whoami without an id says so", "none" in out[0][1], out)
        out = say(server, boss, "!whoami")
        check("!whoami shows the id", ADMIN_NORM in out[0][1], out)
        out = say(server, bob, "!help whoami")
        check("!help <command> gives its details", out[0][1].startswith("!whoami - "), out)
        out = say(server, bob, "!help kick")
        check("!help on an admin command is hidden from players", "no command" in out[0][1], out)
        out = say(server, boss, "!who")
        allt = " | ".join(t for _, t in out)
        check("!who shows admins ids and addresses", ADMIN_NORM in allt and "10.0.0." in allt, allt)

        # -- time / weather, and what goes on the wire
        out = say(server, boss, "!time night")
        check("!time sets time_of_day", server.cfg["time_of_day"] == "night" and "next level load" in out[0][1], out)
        out = say(server, boss, "!weather rain")
        check("!weather sets weather", server.cfg["weather"] == "rain", out)
        out = say(server, boss, "!weather snow")
        check("!weather refuses an unknown name", "usage" in out[0][1] and server.cfg["weather"] == "rain", out)
        w = m.WELCOME.unpack(server._welcome(3, 1))
        check("welcome carries time/weather/rules", w[10] == 3 and w[11] == 1 and w[14] == server.rules_now() & 0xFF, w)

        # -- !admin add/remove/list, persisted
        import json
        out = say(server, boss, "!admin add Bob")
        check("!admin add needs Bob's id (he has none)", "not a player id" in out[0][1], out)
        new_id = "aaaaaaaa-bbbb-4ccc-8ddd-eeeeeeeeeeee"
        carl = join(server, 3, "Carl", new_id)
        out = say(server, boss, "!admin add carl")
        saved = json.load(open(server.config_path))
        check("!admin add saves to the file", new_id in saved["admins"] and saved["custom_key"] == 42, saved)
        check("!admin add grants it now", server.clients[carl].get("admin") is True)
        out = say(server, boss, "!admin list")
        check("!admin list shows who is online", "Carl, online" in " | ".join(t for _, t in out), out)
        out = say(server, boss, "!admin remove AAAAAAAABBBB4CCC8DDDEEEEEEEEEEEE")
        saved = json.load(open(server.config_path))
        check("!admin remove by plain hex saves", new_id not in saved["admins"] and not server.clients[carl].get("admin"), saved)
        say(server, boss, "!motd Hi there")
        say(server, boss, "!motd save")
        saved = json.load(open(server.config_path))
        check("!motd save persists", saved.get("motd") == "Hi there" and saved["custom_key"] == 42, saved)
        check("no temp file left behind", not os.path.exists(server.config_path + ".tmp"))
        out = say(server, bob, "!nosuch")
        check("unknown command answered privately", out and out[0][0] is bob and "unknown" in out[0][1], out)
        out = say(server, bob, "!who")
        check("!who hides addresses from players", "10.0.0." not in out[0][1], out)

        # -- console shares the registry
        names = [row[0] for row in server.console_commands()]
        check("console gets plugin commands", "cops" in names and "motd" in names, names)
        check("console keeps its own kick/say", names.count("kick") == 1 and names.count("say") == 1)

        # -- login + rate limit
        admin = dict(server.plugins.plugins)["admin"]
        clock = [1000.0]
        admin.now = lambda: clock[0]
        out = say(server, bob, "!login wrong")
        check("wrong password refused", "wrong" in out[0][1] and not server.clients[bob].get("admin"), out)
        say(server, bob, "!login wrong")
        out = say(server, bob, "!login wrong")
        check("third failure locks !login", "locked" in out[0][1], out)
        out = say(server, bob, "!login s3cret")
        check("locked even with the right password", "too many" in out[0][1] and not server.clients[bob].get("admin"), out)
        clock[0] += admin.LOGIN_LOCKOUT_S + 1
        out = say(server, bob, "!login s3cret")
        check("right password after the lockout", server.clients[bob].get("admin") is True, out)

        # -- !login is never shown to anyone else, and never logged in full
        logged = []
        real_info = server.log.info
        server.log.info = lambda msg, *a: logged.append(msg % a if a else msg)
        try:
            out = say(server, bob, "!login s3cret")
            check("!login reply goes only to the caller",
                  out and all(c is bob for c, _t in out), out)
            check("!login password is never sent out", not any("s3cret" in t for _c, t in out), out)
            check("!login is logged masked",
                  any("!login ****" in l for l in logged) and not any("s3cret" in l for l in logged), logged)
            # without any plugin consuming it (commands plugin missing/disabled)
            real_chat = server.plugins.chat
            server.plugins.chat = lambda player, text: False
            logged.clear()
            out = say(server, bob, "!login s3cret")
            server.plugins.chat = real_chat
            check("an unhandled !command is not relayed",
                  out and all(c is bob for c, _t in out) and not any("s3cret" in t for _c, t in out), out)
            check("an unhandled !command is logged masked", not any("s3cret" in l for l in logged), logged)
        finally:
            server.log.info = real_info
        out = say(server, bob, "!kick Boss")
        check("a logged-in admin can kick", out[-1][1].startswith("kicked player 2"), out)
        join(server, 5, "Big Mouth")
        out = say(server, bob, "!kick Big Mouth too loud")
        check("!kick takes a reason after a spaced name",
              out[-1][1] == "kicked player 5 'Big Mouth': too loud", out)
        check("chat is told the reason",
              any(c is None and "Big Mouth was kicked by moderator Bob: too loud" in t for c, t in out), out)

        # -- !vote: a majority of the connected players switches the city
        import json
        vs = build(tmp, city=0, vote_duration=30, vote_cooldown=60)
        vote = dict(vs.plugins.plugins)["vote"]
        vclock = [500.0]
        vote.now = lambda: vclock[0]
        a = join(vs, 1, "Ann", "11111111-1111-4111-8111-111111111111")
        b = join(vs, 2, "Ben")
        c = join(vs, 3, "Cat")
        adm = join(vs, 4, "Boss", ADMIN_NORM)
        check("vote: city names and numbers", vote.city_index("rio") == 3 and vote.city_index("2") == 2
              and vote.city_index("Las Vegas") == 2 and vote.city_index("paris") == -1)
        out = say(vs, a, "!vote paris")
        check("vote: an unknown city is refused", "unknown city" in out[-1][1], out)
        out = say(vs, a, "!vote chicago mp")
        check("vote: the current city is refused", "already on CHICAGO" in out[-1][1], out)
        out = say(vs, a, "!vote havana")
        check("vote: start is announced with the first tally",
              any("started a vote to switch to HAVANA" in t for _, t in out) and any("1/3 yes" in t for _, t in out), out)
        out = say(vs, a, "!vote havana")
        check("vote: one vote per player id", "already voted" in out[-1][1], out)
        out = say(vs, b, "!vote rio")
        check("vote: a second city waits", "vote for HAVANA" in out[-1][1], out)
        out = say(vs, adm, "!vote cancel")
        check("vote: an admin can cancel", any("cancelled" in t for _, t in out), out)
        out = say(vs, b, "!vote havana")
        check("vote: cooldown after a vote ends", "next vote in" in out[-1][1], out)
        vclock[0] += 61
        say(vs, b, "!vote havana")
        vclock[0] += 31
        vs.sent.clear()
        vs.plugins.call("on_tick")
        check("vote: it fails when the time runs out", any("failed" in t for _, t in vs.sent), vs.sent)
        vclock[0] += 61
        say(vs, a, "!vote rio")
        say(vs, b, "!vote 3")
        frames = []
        _st = vs.send_to
        def _rec(conn, tag, payload):
            frames.append((tag, payload))
            _st(conn, tag, payload)
        vs.send_to = _rec
        out = say(vs, c, "!vote rio")
        vs.send_to = _st
        kicks = [p for t, p in frames if t == m.TAG["kick"]]
        check("vote: the kicks carry the rejoin flag (clients reconnect themselves)",
              len(kicks) == 4 and all(p[1] == m.KICK_FLAG_REJOIN for p in kicks), kicks)
        check("vote: a majority (3 of 4) passes and says rejoin",
              any("Vote passed: switching to RIO" in t for _, t in out), out)
        check("vote: the city is now the session city", vs.city == 3)
        with open(vs.config_path) as f:
            saved = json.load(f)
        check("vote: the city is saved to the config (other keys kept)",
              saved.get("city") == 3 and saved.get("custom_key") == 42, saved)
        check("vote: everyone is told to rejoin (kick)",
              sum(1 for conn, _ in out if conn is not None) == 4, out)
        # 0.23.4: a city change's rejoin is no leave and no join in chat
        vs.sent.clear()
        vs.plugins.call("on_player_leave", d.Player(a, vs.clients[a]))
        a2 = join(vs, 5, "Ann")
        check("announce: a rejoin kick's leave and return are quiet",
              not any("Ann left" in t or "Ann joined" in t for _, t in vs.sent), vs.sent)
        vs.sent.clear()
        vs.plugins.call("on_player_leave", d.Player(a2, vs.clients[a2]))
        check("announce: ...a later real leave is announced again",
              any("Ann left" in t for _, t in vs.sent), vs.sent)

        # -- !vote <city> [mp 0|1]: one of the city's two multiplayer maps
        ms = build(tmp, city=0, arena=0, vote_duration=30, vote_cooldown=60)
        mv = dict(ms.plugins.plugins)["vote"]
        mclock = [900.0]
        mv.now = lambda: mclock[0]
        ma = join(ms, 1, "Ann")
        mb = join(ms, 2, "Ben")
        check("vote: mp parses as the city's two maps",
              mv.parse_target("mp 1") == (None, "mp", 1)
              and mv.parse_target("city rio mp 0") == (3, "mp", 0)
              and mv.parse_target("havana mp 1") == (1, "mp", 1)
              and mv.parse_target("havana") == (1, "city", None),
              [mv.parse_target(x) for x in ("mp 1", "city rio mp 0", "havana mp 1", "havana")])
        out = say(ms, ma, "!vote mp 2")
        check("vote: mp 2 is Vegas only", "only mp 0 and mp 1" in out[-1][1], out)
        out = say(ms, ma, "!vote city")
        check("vote: !vote city needs a city", "usage" in out[-1][1], out)
        out = say(ms, ma, "!vote city chicago mp")
        check("vote: bare mp means the current map", "already on CHICAGO River North" in out[-1][1], out)
        out = say(ms, ma, "!vote city havana 1")
        check("vote: mp must be named", "unknown option" in out[-1][1], out)
        out = say(ms, ma, "!help vote")
        help_text = " ".join(t for _, t in out)
        check("vote: the help names both forms",
              "!vote <city> [mp [0-3]]" in help_text and "!vote mp [0-3]" in help_text, help_text)
        out = say(ms, ma, "!vote havana mp 1")
        check("vote: city + mp starts the vote",
              any("started a vote to switch to HAVANA Old Havana" in t for _, t in out)
              and any("type !vote havana mp 1 to agree" in t for _, t in out), out)
        out = say(ms, ma, "!vote rio mp 1")
        check("vote: a different city waits", "vote for HAVANA Old Havana is running" in out[-1][1], out)
        out = say(ms, ma, "!vote havana mp 0")
        check("vote: a different mp waits", "vote for HAVANA Old Havana is running" in out[-1][1], out)
        out = say(ms, mb, "!vote mp 1")
        check("vote: an mp-only line for another city waits",
              "vote for HAVANA Old Havana is running" in out[-1][1], out)
        out = say(ms, ma, "!vote havana mp 1")
        check("vote: the same player cannot vote twice", "already voted" in out[-1][1], out)
        out = say(ms, mb, "!vote city havana mp 1")
        check("vote: a majority passes the map too",
              any("Vote passed: switching to HAVANA Old Havana" in t for _, t in out), out)
        check("vote: the city and arena are now the session map",
              ms.city == 1 and ms.arena == 1, (ms.city, ms.arena))
        with open(ms.config_path) as f:
            saved = json.load(f)
        check("vote: the arena is saved beside the city",
              saved.get("city") == 1 and saved.get("arena") == 1 and saved.get("custom_key") == 42,
              saved)
        w = m.WELCOME.unpack(ms._welcome(1, 1))
        check("vote: a joiner is told the multiplayer map and arena", w[6] == 1 and w[7] == 1, w)
        check("vote: the start frame carries shape, rules and arena",
              ms.session_spare() & 1 == 1 and (ms.session_spare() >> 1) & 0x7F == ms.rules_now() & 0x7F
              and (ms.session_spare() >> 8) & 1 == 1, hex(ms.session_spare()))

        # -- !vote mp 0|1 alone changes only the map, in the same city
        mclock[0] += 61
        out = say(ms, ma, "!vote mp 0")
        check("vote: an mp-only vote names the current city",
              any("started a vote to switch to HAVANA Plaza de Revolucion" in t for _, t in out), out)
        out = say(ms, mb, "!vote mp 0")
        check("vote: an mp-only vote passes on a majority",
              any("Vote passed: switching to HAVANA Plaza de Revolucion" in t for _, t in out), out)
        check("vote: only the arena changed", ms.city == 1 and ms.arena == 0, (ms.city, ms.arena))
        with open(ms.config_path) as f:
            saved = json.load(f)
        check("vote: the new arena is saved", saved.get("arena") == 0 and saved.get("city") == 1, saved)

        # -- the current map is refused now that it is the target
        mclock[0] += 61
        out = say(ms, ma, "!vote city havana mp 0")
        check("vote: the current map is refused",
              "already on HAVANA Plaza de Revolucion" in out[-1][1], out)

        # -- explicit list
        server2 = build(tmp, plugins=["commands", "off"])
        check("an explicit list loads exactly those (and disabled-by-default ones)",
              [n for n, _ in server2.plugins.plugins] == ["commands"]
              and "off" in server2.plugins.disabled, server2.plugins.disabled)
    finally:
        shutil.rmtree(tmp, ignore_errors=True)

    # -- a car pick: recorded under the PICKER's id only; no row for slot 0 (the
    #    clients' invented "Host") and the other player's row untouched
    tmp = tempfile.mkdtemp()
    try:
        server = build(tmp)
        a_conn = join(server, 1, "Alice")
        b_conn = join(server, 2, "Bob")
        before = server.roster_bytes()
        ok = server.note_car_pick(b_conn, bytes([7, 1, 3, 1]))
        rows = {}
        raw = server.roster_bytes()
        n = m.ROSTER.unpack_from(raw, 0)[0]
        for i in range(n):
            e = m.ROSTER_ENTRY.unpack_from(raw, m.ROSTER.size + i * m.ROSTER_ENTRY.size)
            rows[e[0]] = e
        check("car pick: recorded under the picker's id",
              ok and rows[2][2] == 7 and rows[2][3] == 1 and rows[2][7] == 3, rows.get(2))
        check("car pick: the other player's row is untouched",
              rows[1] == m.ROSTER_ENTRY.unpack_from(before, m.ROSTER.size), (rows[1],))
        check("car pick: no row for id 0 (the server has no player)", 0 not in rows, sorted(rows))
    finally:
        shutil.rmtree(tmp, ignore_errors=True)

    # -- config upgrade: missing keys are added, existing ones never changed
    tmp = tempfile.mkdtemp()
    try:
        import json
        import serverkit
        path = os.path.join(tmp, "dediserver.json")
        mine = {"name": "Jaret's VPS", "port": 4242, "admins": ["abc"], "custom": {"x": 1},
                "mod_versions": {"carhacks": "1.0"}, "admin_password": "pw"}
        with open(path, "w") as f:
            json.dump(mine, f)
        cfg, _p = d.build_config(["--config", path])
        with open(path) as f:
            after = json.load(f)
        check("cfg: existing keys and values kept verbatim",
              all(after[k] == v for k, v in mine.items()), after)
        check("cfg: existing key order kept, new keys appended",
              list(after)[:len(mine)] == list(mine), list(after))
        check("cfg: missing default keys added",
              all(k in after for k in d.DEFAULTS if not k.startswith("_")),
              [k for k in d.DEFAULTS if k not in after])
        check("cfg: the running config still uses the file's values",
              cfg["port"] == 4242 and cfg["name"] == "Jaret's VPS", cfg["port"])
        with open(path + ".bak") as f:
            check("cfg: the old file is backed up", json.load(f) == mine)
        os.remove(path + ".bak")
        st = os.stat(path).st_mtime_ns
        with open(path) as f:
            before = f.read()
        d.build_config(["--config", path])
        with open(path) as f:
            check("cfg: nothing missing -> file not rewritten, no backup",
                  f.read() == before and os.stat(path).st_mtime_ns == st
                  and not os.path.exists(path + ".bak"))

        nested = {"a": 1, "sub": {"keep": "mine"}}
        with open(path, "w") as f:
            json.dump(nested, f)
        added = serverkit.upgrade_config(path, {"a": 2, "sub": {"keep": "default", "new": 3}, "b": [1]},
                                         say=lambda msg: None)
        with open(path) as f:
            got = json.load(f)
        check("cfg: nested dicts only gain missing keys",
              got == {"a": 1, "sub": {"keep": "mine", "new": 3}, "b": [1]}
              and sorted(added) == ["b", "sub.new"], (got, added))

        with open(path, "w") as f:
            json.dump({"rules": 3}, f)
        cfg, _p = d.build_config(["--config", path])
        with open(path) as f:
            got = json.load(f)
        check("cfg: a legacy 'rules' file does not gain the readable rule keys",
              not any(k in got for k in d.RULE_KEYS) and cfg["rules"] == 3 and "port" in got, got)

        sys.path.insert(0, os.path.join(os.path.dirname(HERE_T), "masterserver"))
        import masterserver as ms
        mpath = os.path.join(tmp, "masterserver.json")
        with open(mpath, "w") as f:
            json.dump({"port": 8100, "motd": "hi"}, f)
        added = serverkit.upgrade_config(mpath, ms.DEFAULTS, say=lambda msg: None)
        with open(mpath) as f:
            got = json.load(f)
        check("cfg: masterserver config gains missing keys, keeps its own",
              got["port"] == 8100 and got["motd"] == "hi" and set(ms.DEFAULTS) <= set(got), got)
    finally:
        shutil.rmtree(tmp, ignore_errors=True)

    # -- admin map / endvote / endround / restart + 15 s default vote cooldown
    tmp = tempfile.mkdtemp()
    try:
        asrv = build(tmp, city=0, arena=0, gamemode=1, vote_duration=30)  # no vote_cooldown -> default 15 s
        asrv.console = Console(d.Log("warning"), asrv.console_commands())  # the test's own; never started
        av = dict(asrv.plugins.plugins)["vote"]
        aclock = [100.0]
        av.now = lambda: aclock[0]
        p1 = join(asrv, 1, "Ann", "11111111-1111-4111-8111-111111111111")
        p2 = join(asrv, 2, "Ben", "22222222-2222-4222-8222-222222222222")
        adm = join(asrv, 3, "Boss", ADMIN_NORM)

        # non-admin rejected
        out = say(asrv, p1, "/map havana mp 1")
        check("admin map: non-admin rejected", "!map is for admins" in out[-1][1], out)
        out = say(asrv, p1, "/endvote")
        check("admin endvote: non-admin rejected", "!endvote is for admins" in out[-1][1], out)
        out = say(asrv, p1, "/endround")
        check("admin endround: non-admin rejected", "!endround is for admins" in out[-1][1], out)
        out = say(asrv, p1, "/restart")
        check("admin restart: non-admin rejected", "!restart is for admins" in out[-1][1], out)

        # 15s default cooldown after vote expires
        say(asrv, p1, "/vote havana")
        aclock[0] += 31
        asrv.plugins.call("on_tick")
        out = say(asrv, p2, "/vote rio")
        check("vote: default cooldown blocks at 0 s", "next vote in 15s" in out[-1][1], out)
        aclock[0] += 14
        out = say(asrv, p2, "/vote rio")
        check("vote: default cooldown still blocks at 14 s", "next vote in 1s" in out[-1][1], out)
        aclock[0] += 1.1
        out = say(asrv, p2, "/vote rio")
        check("vote: default cooldown clears at 15 s",
              any("started a vote to switch to RIO" in t for _, t in out), out)

        # !endvote (and console)
        out = say(asrv, adm, "/endvote")
        check("admin endvote: cancels active vote", any("cancelled" in t for _, t in out), out)
        check("admin endvote: console gets status", "no vote" in con_run(asrv, "endvote"))

        # !map (force map immediately, cancelling any active vote, and console)
        say(asrv, p1, "/vote havana")
        out = say(asrv, adm, "/map vegas mp 1")
        check("admin map: switches immediately without vote",
              asrv.city == 2 and asrv.map_shape == 1 and asrv.arena == 1
              and any("Map changed to VEGAS The Lakes by admin Boss" in t for _, t in out), (asrv.city, asrv.arena, out))
        res = con_run(asrv, "map chicago mp 0")
        check("console map: switches immediately",
              "switched to CHICAGO River North" in res and asrv.city == 0 and asrv.arena == 0, (res, asrv.city, asrv.arena))

        # !endround and !restart (on active timed mode)
        with asrv.lock:
            asrv.clients[p1]["car"] = 1
            asrv.clients[p2]["car"] = 2
            asrv.clients[adm]["car"] = 3
        asrv._mark_step(0)   # WAITING -> COUNTDOWN
        asrv._mark_step(5000) # COUNTDOWN -> LIVE
        check("round setup: live before !endround", asrv.mark.phase == m.MARK_PHASE_LIVE, asrv.mark.phase)
        out = say(asrv, adm, "/endround")
        check("admin endround: ends live round",
              asrv.mark.phase == m.MARK_PHASE_ENDED and any("Round ended by admin Boss" in t for _, t in out),
              (asrv.mark.phase, out))
        out = say(asrv, adm, "/restart")
        check("admin restart: restarts into countdown",
              asrv.mark.phase == m.MARK_PHASE_COUNTDOWN and any("Round restarted by admin Boss" in t for _, t in out),
              (asrv.mark.phase, out))
        res = con_run(asrv, "endround")
        check("console endround: ends countdown round",
              "Round ended by the console" in res and asrv.mark.phase == m.MARK_PHASE_ENDED,
              (res, asrv.mark.phase))
        res = con_run(asrv, "restart")
        check("console restart: restarts into countdown",
              "Round restarted by the console" in res and asrv.mark.phase == m.MARK_PHASE_COUNTDOWN,
              (res, asrv.mark.phase))

        # -- !vote time / !vote weather: same majority, applies by reconnecting everyone
        import json
        tw = build(tmp, time_of_day="day", weather="clear", vote_duration=30, vote_cooldown=60)
        tvote = dict(tw.plugins.plugins)["vote"]
        tclock = [1000.0]
        tvote.now = lambda: tclock[0]
        ta = join(tw, 1, "Ann", "11111111-1111-4111-8111-111111111111")
        tb = join(tw, 2, "Ben")
        tc = join(tw, 3, "Cat")
        check("vote time: parse", tvote.parse_session("time night") == ("time", 3)
              and tvote.parse_session("weather rain") == ("weather", 1)
              and tvote.parse_session("havana") is None)
        out = say(tw, ta, "!vote time noon")
        check("vote time: an unknown time is refused", "dawn/day/dusk/night" in out[-1][1], out)
        out = say(tw, ta, "!vote weather")
        check("vote weather: a missing value shows usage", "clear|rain|wet" in out[-1][1], out)
        out = say(tw, ta, "!vote time day")
        check("vote time: the current time is refused", "already on time of day DAY" in out[-1][1], out)
        out = say(tw, ta, "!vote time night")
        check("vote time: start announced", any("started a vote to switch to time of day NIGHT" in t
                                                and "!vote time night" in t for _, t in out), out)
        out = say(tw, tb, "!vote weather rain")
        check("vote time: a second (weather) vote waits", "vote for time of day NIGHT" in out[-1][1], out)
        out = say(tw, tb, "!vote havana")
        check("vote time: a map vote waits too", "vote for time of day NIGHT" in out[-1][1], out)
        tframes = []
        _tst = tw.send_to
        def _trec(conn, tag, payload):
            tframes.append((tag, payload))
            _tst(conn, tag, payload)
        tw.send_to = _trec
        out = say(tw, tb, "!vote time night")
        tw.send_to = _tst
        tkicks = [p for t, p in tframes if t == m.TAG["kick"]]
        check("vote time: a majority (2 of 3) passes", any("Vote passed: time of day NIGHT" in t
                                                           for _, t in out), out)
        check("vote time: the session time is night", tw.cfg["time_of_day"] == "night", tw.cfg["time_of_day"])
        check("vote time: everyone rejoins", len(tkicks) == 3 and all(p[1] == m.KICK_FLAG_REJOIN for p in tkicks), tkicks)
        with open(tw.config_path) as f:
            saved = json.load(f)
        check("vote time: saved to the config", saved.get("time_of_day") == "night"
              and saved.get("custom_key") == 42, saved)
        tclock[0] += 61
        say(tw, ta, "!vote weather wet")
        say(tw, tb, "!vote weather wet")
        check("vote weather: passes and sets wet", tw.cfg["weather"] == "wet", tw.cfg["weather"])
        tw.cfg["vote_time_weather"] = False
        tclock[0] += 61
        out = say(tw, ta, "!vote weather clear")
        check("vote weather: can be turned off", "off on this server" in out[-1][1], out)

        # -- console promote / demote
        ps = build(tmp)
        ps.console = Console(d.Log("warning"), ps.console_commands())
        PID = "22222222-2222-4222-8222-222222222222"
        pa = join(ps, 1, "Ann", PID)
        pn = join(ps, 2, "No Id")
        boss = join(ps, 3, "Boss", ADMIN_NORM)
        check("promote: offered at the console", "promote" in ps.console.commands
              and "demote" in ps.console.commands)
        out = say(ps, boss, "!promote Ann")
        check("promote: an in-game admin is refused", "server console" in out[-1][1]
              and not ps.clients[pa].get("admin"), out)
        out = say(ps, pa, "!promote Ann")
        check("promote: a player is refused", "for admins" in out[-1][1] and not ps.clients[pa].get("admin"), out)
        ps.sent.clear()
        res = con_run(ps, "promote Ann")
        check("promote: the console grants it", ps.clients[pa].get("admin") is True and "now an admin" in res, res)
        check("promote: the player is told", any(c is pa and "now an admin" in t for c, t in ps.sent), ps.sent)
        check("promote: not saved without save", PID not in json.load(open(ps.config_path)).get("admins", []))
        out = say(ps, pa, "!cops off")
        check("promote: the promoted player can run admin commands", ps.cfg["cops"] is False, out)
        # the reconnect a vote forces: a new connection with the same player id
        ps.plugins.call("on_player_leave", d.Player(pa, ps.clients[pa]))
        del ps.clients[pa]
        pa = join(ps, 4, "Ann", PID.upper())
        check("promote: survives a reconnect this run", ps.clients[pa].get("admin") is True)
        res = con_run(ps, "promote 2")
        check("promote: a player with no id, this connection only",
              ps.clients[pn].get("admin") is True and "no player id" in res, res)
        res = con_run(ps, "promote 2 save")
        check("promote save: refused without an id", "cannot be saved" in res, res)
        res = con_run(ps, "promote nobody")
        check("promote: an unknown player", "promote who" in res, res)
        res = con_run(ps, "demote Ann")
        check("demote: the console drops it", not ps.clients[pa].get("admin") and "no longer" in res, res)
        ps.plugins.call("on_player_leave", d.Player(pa, ps.clients[pa]))
        del ps.clients[pa]
        pa = join(ps, 5, "Ann", PID)
        check("demote: stays dropped after a reconnect", not ps.clients[pa].get("admin"))
        res = con_run(ps, "demote Ann")
        check("demote: not an admin", "is not an admin" in res, res)
        res = con_run(ps, "promote Ann save")
        check("promote save: listed and saved", ps.clients[pa].get("admin") is True
              and PID in json.load(open(ps.config_path)).get("admins", []), res)
        res = con_run(ps, "demote Ann")
        check("demote: a listed admin is unlisted and saved",
              not ps.clients[pa].get("admin") and "removed from" in res
              and PID not in json.load(open(ps.config_path)).get("admins", []), res)
        res = con_run(ps, "demote Boss")
        check("demote: the listed admin from the config", not ps.clients[boss].get("admin")
              and ADMIN_NORM not in [x.lower() for x in ps.cfg["admins"]], res)
        # !login is a session grant too: it also survives the reconnect
        say(ps, pa, "!login s3cret")
        ps.plugins.call("on_player_leave", d.Player(pa, ps.clients[pa]))
        del ps.clients[pa]
        pa = join(ps, 6, "Ann", PID)
        check("login: survives a reconnect this run", ps.clients[pa].get("admin") is True)
        say(ps, pa, "!logout")
        ps.plugins.call("on_player_leave", d.Player(pa, ps.clients[pa]))
        del ps.clients[pa]
        pa = join(ps, 7, "Ann", PID)
        check("logout: and is gone after one", not ps.clients[pa].get("admin"))
    finally:
        shutil.rmtree(tmp, ignore_errors=True)

    print("%d failure(s)" % fails)
    return 1 if fails else 0


if __name__ == "__main__":
    sys.exit(main())
