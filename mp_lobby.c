/*
 * mp_lobby.c -- split out of mp_session.c
 *
 * The lobby: hosting and joining, the HELLO/WELCOME handshake, the roster,
 * chat, kicks, the listen-host vote and map rotation, rejoin, and the launch
 * into the host's level.
 *
 * Pure code motion: the bodies are the session's own, moved verbatim.
 * Shared session state and helpers are declared in mp_session_int.h.
 */
#include "lobby/mp_lobby_int.h"

int MpPlayerCarModel(int car, int isSlot);
static int MpIsWireCode(int v);
int MpPlayerCarCity(int city, int isSlot);
static uint32_t MpRulesFromConfig(void);
void MpRulesAdopt(uint32_t packed, const char* how);

int MpBeginHost(void)
{
	MpRejoinCancel("hosting");

	/* Already the host: do NOT reset.
	 *
	 * Re-entering the host menu, or the frontend reaching this a second time,
	 * used to tear the whole session down -- listener closed, every peer
	 * dropped -- so a player who was mid-join was sent MP_TAG_LEAVE and told
	 * "the host ended the match", then kicked back to the frontend moments
	 * after being accepted. Hosting twice is not an error, it just has nothing
	 * left to do. */
	if (gMp.role == MP_ROLE_HOST)
		return 1;

	MpSessionReset();
	MpResetPlayers();

	gMp.role = MP_ROLE_HOST;
	gMp.localPlayerId = 0;
	{
		MP_PLAYER* me = MpAddPlayer(0, gMp.config.playerName, 1);
		{
			extern u_char defaultPlayerPalette;

			/* our own car/palette, so the roster advertises them to joiners */
			me->car = gMp.config.car;
			me->carIsSlot = gMp.config.carIsSlot;
			me->carCity = gMp.config.carCity;
			me->palette = defaultPlayerPalette;
		}
		if (me != NULL) me->carId = 0;
	}

	if (!MpHostBegin())
	{
		gMp.role = MP_ROLE_NONE;
		return 0;
	}

	/* NO advertising here. A server is only listed once a match is actually
	 * running (MpStartMatch does it) -- otherwise a browser sees a host that is
	 * not ready to be joined, and players are invited to connect to a lobby
	 * whose host is still picking a city. Joining still works the moment the
	 * beacon carries a live game.
	 */

	/* UPnP: try to open the router for this session's port, so a friend outside
	 * the LAN can reach it. Runs on its own thread and reports on the console;
	 * a failure changes nothing about hosting (LAN and direct address work). */
	MpUpnpStart(gMp.config.port);

	if (gMpCtx)
		gMpCtx->jer_log(gMpCtx, "[mp] hosting as '%s' (mod enforcement=%d)\n",
			gMp.config.playerName, gMp.config.modCheck);

	return 1;
}

/* The frontend's join: start the connect and return at once, so the menu keeps
 * drawing "Connecting to <ip>:<port>..." until the handshake resolves; the
 * poll in MpNetPoll finishes it. This is the ONLY join path (the UI, -join and
 * MP_AUTOSTART all use it), so a slow or dead address never stalls a frame. */
int MpBeginJoinAsync(const char* host, int port)
{
	MpRejoinCancel("another join");

	if (host == NULL || host[0] == '\0')
		host = "127.0.0.1";

	/* Say what is wrong with the address instead of failing to connect to a
	 * loopback nobody asked for. Whether the NAME exists is the resolver's
	 * business and is reported at connect time (MpResolveHost). */
	if (!MpIsValidAddress(host))
	{
		if (gMpCtx != NULL)
			gMpCtx->jer_log(gMpCtx, "[mp] '%s' is not a usable host name or address\n", host);

		jer_error("%s is not a valid host", host);
		return 0;
	}

	MpSessionReset();
	MpResetPlayers();

	gMp.role = MP_ROLE_CLIENT;
	gMp.localPlayerId = -1;

	/* A fresh join gets the full set of connection attempts (see MP_JOIN_ATTEMPTS in
	 * mp_net.c: the user asked for three, after a launch where one failed and had to be
	 * fixed by hand in the menu). */
	MpJoinRetryClear();

	if (!MpClientConnectBegin(host, port))
	{
		gMp.role = MP_ROLE_NONE;
		MpJoinStateSet(MP_JOIN_FAILED);

		jer_error("Could not join the server at %s:%d", host, port);

		if (gMpCtx != NULL)
			gMpCtx->jer_log(gMpCtx, "[mp] join FAILED: could not reach %s:%d\n", host, port);

		return 0;
	}

	MpDiscoveryStart(0);

	return 1;
}

void MpLeaveSession(void)
{
	if (gMpCtx != NULL)
	{
		MpConnEvent("leaving the session", -1, "deliberate");

		gMpCtx->jer_log(gMpCtx, "[mp] MpLeaveSession (role=%d running=%d)\n", (int)gMp.role, gMp.running);
	}

	gMp.leaving = 1;

	/* if we are the host, tell everyone the match is ending so they go back
	 * to their frontend with a notice rather than a bare connection loss */
	if (gMp.role == MP_ROLE_HOST)
		MpHostByeAll();
	else
		MpClientBye();	/* and if we are the client, tell the host WE are going */

	MpClientDisconnect();
	MpHostEnd();
	MpDiscoveryStop();
	MpResetPlayers();

	/* ...and a Change car still waiting for a spare slot: the world it was waiting on
	 * is going away, so the wait is not ours to keep. */
	MpCarChangeWaitForget();
	MpRolePicksForget("left the session");

	gMp.role = MP_ROLE_NONE;
	gMp.connected = 0;
	gMp.running = 0;

	/* The LAN/multiplayer flow leaves the stock frontend's globals in a
	 * multiplayer state: a joiner's GameType is still GAME_MISSION and the stock
	 * "Multiplayer" button left NumPlayers at 2 for its split-screen path. A
	 * session that has ended must not leak either into the next single-player
	 * Take a Ride, so put the two back to their single-player defaults. */
	GameType = GAME_TAKEADRIVE;
	NumPlayers = 1;

	/* The cars stay in the world, but they stop being ours the moment the session
	 * does: a stale mark would make the next match take a STOCK traffic car for
	 * one of ours and break the traffic instead of protecting it. */
	memset(gMpOurCars, 0, sizeof(gMpOurCars));
	memset(gJerCarNoPingOut, 0, sizeof(gJerCarNoPingOut));

	/* ...and the peer's traffic mirrors, which are OUR builds of THEIR cars. */
	MpTrafficMirrorsClear();

	/* ...and the traffic bands stop being ours too: the engine's reservedSlots must
	 * go back to the engine once we are not replicating traffic (see the band
	 * section below). Leaving them set would keep stock traffic out of six slots
	 * for no reason after the session. */
	MpTrafficBandClear();
}

void MpSendPickedCar(int model, int city)
{
	MP_CAR c;

	if (MpIsHost() || !gMp.connected)
		return;

	memset(&c, 0, sizeof(c));
	c.model = (model >= 0 && model < 0xFF) ? (uint8_t)model : 0xFF;
	c.city = MpCityToWire(city);

	/* reserved[0] = our palette, reserved[1] = 1 "palette present" (old hosts
	 * ignore both): so the roster names our colour before our first carstate. */
	{
		extern u_char defaultPlayerPalette;

		/* the palette this car can actually wear (the host clamps too) */
		c.reserved[0] = (uint8_t)defaultPlayerPalette;
		if (gMp.localPlayerId >= 0 && MpLocalPlayer() != NULL && MpLocalPlayer()->carId >= 0 &&
		    MpLocalPlayer()->carId < MAX_CARS)
			c.reserved[0] = (uint8_t)car_data[MpLocalPlayer()->carId].ap.palette;
		c.reserved[1] = 1;
	}

	MpSendToHost(MP_TAG_CAR, 0, &c, sizeof(c));

	if (gMpCtx != NULL)
		gMpCtx->jer_log(gMpCtx, "[mp] told the host our car: model %d city %d\n",
			(int)c.model, (int)c.city);
}

/* Publish who is in the match: one row per player, ASCENDING PLAYER ID (the host
 * is id 0 and so comes first). Broadcast before a launch -- every machine needs
 * to know how many cars to spawn before its level loads -- and refreshed every
 * couple of seconds so the ping column is live. */
/* A player's chosen vehicle as a concrete MODEL: "slotN" is resolved against the
 * SESSION's city (GameLevel) -- the city the match actually runs in -- while a raw
 * model number passes straight through. -1 when unset. This is the ONE place the
 * slot/model ambiguity is resolved, so a slot picked on one machine becomes the
 * same model on the other. */
static int MpPlayerCarModel(int car, int isSlot)
{
	extern char carNumLookup[CITY_COUNT][10];

	if (car < 0)
		return -1;

	if (isSlot)
	{
		int lvl = (GameLevel >= 0 && GameLevel < 4) ? GameLevel : 0;
		int slotNo = (car >= 1 && car <= 10) ? car : 1;

		return carNumLookup[lvl][slotNo - 1];
	}

	return car;
}

/* The CITY a player's chosen vehicle belongs to, paired with MpPlayerCarModel's
 * model number. A "slotN" pick is a per-city frontend SLOT, so it resolves in the
 * SESSION's city; a raw model number may name a city explicitly (-mpcar
 * city:model). Either way the default is MP_CAR_CITY_SESSION -- the level's own. */
/* ---- the city byte on the wire (MP_PROTO_VERSION 21) -------------------
 *
 * Stock rows 0..10 travel as their index. A runtime bank (row 11+) sits on whatever
 * row was free on the machine that registered it, so carhacks spells it by a code
 * from its NAME (jer_carquery.h, JER_CARQ_CITYWIRE): 0x80..0xFE. Reading a code
 * this machine does not hold gives back the code itself - >= CITY_COUNT, so every
 * resolver here misses it and the peer gets a stand-in, never a different car - and
 * writing it again forwards it unchanged, so a host re-sending a roster (or a
 * dedicated server, which has no carhacks) relays the original spelling. */
static int MpIsWireCode(int v)
{
	return v >= JER_CITY_WIRE_CODE_FIRST && v <= JER_CITY_WIRE_CODE_LAST;
}

uint8_t MpCityToWire(int city)
{
	JER_CARQ_CITYWIRE_ARGS a;

	if (city < 0 || city == MP_CAR_CITY_SESSION)
		return MP_CAR_CITY_SESSION;
	if (MpIsWireCode(city))
		return (uint8_t)city;

	memset(&a, 0, sizeof(a));
	a.toWire = 1;
	a.city = city;
	a.wire = (city < CITY_COUNT) ? city : MP_CAR_CITY_SESSION;	/* no handler: legacy */
	jer_fire(JER_CARQ_CITYWIRE, &a);
	return (uint8_t)a.wire;
}

/* -1 = the session's own city; 0..CITY_COUNT-1 = a row here; anything else is a car
 * this machine cannot name (opaque). */
int MpCityFromWire(uint8_t wire)
{
	JER_CARQ_CITYWIRE_ARGS a;

	if (wire == MP_CAR_CITY_SESSION)
		return -1;

	memset(&a, 0, sizeof(a));
	a.toWire = 0;
	a.wire = wire;
	a.city = wire;		/* no handler (dedicated server): keep the byte as-is */
	jer_fire(JER_CARQ_CITYWIRE, &a);
	return a.city;
}

static int MpPlayerCarCity(int city, int isSlot)
{
	if (isSlot || city < 0)
		return MP_CAR_CITY_SESSION;
	if (city >= CITY_COUNT && !MpIsWireCode(city))
		return MP_CAR_CITY_SESSION;

	return MpCityToWire(city);
}

/* The host's SESSION RULES, packed for the wire. ONE packed byte (MP_RULES_*),
 * carried three ways: MP_WELCOME.rules for a client that joins a running match,
 * the free bits of MP_SESSION.spare for the launch, and MP_BEACON.rules so a
 * LAN browser can name the mode of a server it has not joined. These two
 * functions and those three sites are the only readers and writers,
 * deliberately -- the map shape already showed how easy it is for two carriers
 * to drift. */
static uint32_t MpRulesFromConfig(void)
{
	int gm = (gMp.gamemode >= 0 && gMp.gamemode < MP_GAMEMODE_COUNT) ? gMp.gamemode : 0;

	return MP_RULES_WITH_CHEATS(MP_RULES_PACK(gMp.config.cops, gMp.config.invuln,
		gMp.config.copDifficulty, gMp.config.immune), gMp.config.allowCheats[gm]);
}

/* What the HOST should publish right now: the rules the running session was
 * launched with once there is one, otherwise the lobby defaults from the menu.
 * The difference matters -- a host that edits the menu mid-match must not
 * retro-fit new rules onto the players already in it.
 *
 * Not static: mp_net.c's beacon is the third carrier of this byte (the browser
 * reads it to name a server's mode), and a second copy of the decision here is
 * exactly the drift the comment above warns about. */
uint32_t MpRulesForPeer(void)
{
	if (gMp.ruleSet)
		return MP_RULES_WITH_CHEATS(MP_RULES_PACK(gMp.ruleCops, gMp.ruleInvuln, gMp.ruleDiff,
			gMp.ruleImmune), gMp.ruleCheats);

	return MpRulesFromConfig();
}

/* mp 0.25: may the pause menu's cheats be used right now? Always outside a
 * session (single player is the player's own business); in one, the host's Allow
 * cheats rule once it is known, the mode's default until then. */
int MpCheatsAllowed(void)
{
	if (!gMp.running)
		return 1;

	if (gMp.ruleSet)
		return gMp.ruleCheats;

	return MpModeAllowsCheats(gMp.gamemode);
}

uint32_t MpAdvertRules(void)
{
	uint32_t r = MpRulesForPeer();

	if (gMp.config.hostPassword[0] != '\0')
		r |= MP_ADV_PASSWORD;

	return r;		/* a listen host is never MP_ADV_DEDICATED */
}

/* Adopt a packed rule byte and remember it as in force. `how` names the carrier,
 * because "the rules are not what I set" is otherwise unattributable. */
static void MpRulesAdopt(uint32_t packed, const char* how)
{
	int cops = MP_RULES_COPS(packed);
	int invuln = MP_RULES_INVULN(packed);
	int diff = MP_RULES_DIFF(packed);
	int immune = MP_RULES_IMMUNE(packed);
	/* an older host never sends the cheats rule: the mode's own default stands */
	int cheats = MP_RULES_CHEATS_SET(packed) ? MP_RULES_CHEATS(packed)
		: MpModeAllowsCheats(gMp.gamemode);

	if (diff > MP_COP_DIFF_MAX)
		diff = MP_COP_DIFF_MAX;

	gMp.ruleCops = cops;
	gMp.ruleInvuln = invuln;
	gMp.ruleImmune = immune;
	gMp.ruleDiff = diff;
	gMp.ruleCheats = cheats;
	gMp.ruleSet = 1;

	if (gMpCtx != NULL)
		gMpCtx->jer_log(gMpCtx,
			"[mp] session rules from %s: cops=%s cop difficulty=%d immune=%s invulnerable=%s cheats=%s\n",
			how, cops ? "on" : "off", diff, immune ? "on" : "off", invuln ? "on" : "off",
			cheats ? "allowed" : "off");
}

int MpStartMatch(void)
{
	MP_START st;

	if (!MpIsHost() || gMp.running)
		return 0;


	/* An unattended session (-host / MP_AUTOSTART) takes its level from the
	 * engine's own -level/-mp. Adopted HERE and not when the arguments were
	 * parsed, because -level only sets gBootLevel at that point and GameLevel
	 * is assigned afterwards. A frontend lobby does not need this: the player
	 * picked a city in the menus. */
	if (gMp.autoSession)
		gMp.city = GameLevel;

	/* TEST LEVER (MP_TEST_TIMEWEATHER=<time>,<weather>): stands in for the host's
	 * choices on the frontend's screens -- the one step a padless run cannot drive --
	 * so "does the session TAKE the host's picks?" is a line in a headless run rather
	 * than something only a human at the Time of Day screen can check. It writes the
	 * SAME globals that screen writes (wantedTimeOfDay / wantedWeather), not gMp.*,
	 * so it exercises the seeding below instead of bypassing it. Inert unless set. */
	{
		const char* s = getenv("MP_TEST_TIMEWEATHER");

		if (s != NULL)
		{
			int t = -1, w = -1;

			if (sscanf(s, "%d,%d", &t, &w) >= 1)
			{
				if (t >= 0)
					wantedTimeOfDay = t;
				if (w >= 0)
					wantedWeather = w;

				if (gMpCtx != NULL)
					gMpCtx->jer_log(gMpCtx,
						"[mp] test: frontend time/weather <- %d,%d (MP_TEST_TIMEWEATHER)\n",
						wantedTimeOfDay, wantedWeather);
			}
		}
	}

	/* THE STOCK SCREENS ARE THE HOST'S SETTINGS UI. A host picks its city on the
	 * frontend's city screen and its time of day / condition on the combined Time
	 * of Day screen, so the session takes THOSE values instead of a fixed default:
	 * seed the session from the engine's own picks, then clamp whatever is still
	 * unset. Before this a session forced TIME_DAY / weather 0 ("a session with no
	 * time is a DAY match") and the host's choice on the Time of Day screen was
	 * silently thrown away, while the city came from gMp.city's default (0 = Miami)
	 * because nothing in the current Single Player / Multiplayer flow ever set it --
	 * the lobby that did was replaced by the SP/MP menu. */
	if (gMp.autoSession || MpIsHost())
		gMp.city = GameLevel;
	if (gMp.timeOfDay < 0 && wantedTimeOfDay >= 0)
		gMp.timeOfDay = wantedTimeOfDay;
	if (gMp.weather < 0 && wantedWeather >= 0)
		gMp.weather = wantedWeather;

	/* Whatever is STILL unset gets a valid value BEFORE both the broadcast and the
	 * local launch so host and clients agree, and the mission loader never sees an
	 * out-of-range index */
	if (gMp.city < 0)
		gMp.city = 0;
	if (gMp.timeOfDay < 0)
		gMp.timeOfDay = TIME_DAY;
	if (gMp.weather < 0)
		gMp.weather = 0;

	gMp.running = 1;

	/* now that the match is actually live, start advertising it: the LAN
	 * browser lists live games (and they accept spawn-ins). */
	MpDiscoveryStart(1);

	/* ...and list it on the master too, when one is configured. This is the whole
	 * difference between a host a stranger can find and one only a friend who was
	 * told the address can reach. It costs a POST and a small heartbeat, never
	 * blocks, and a master that is down changes nothing here. */
	MpMasterAdvertiseStart(gMp.config.hostName, gMp.config.port,
		gMp.city, gMp.gamemode, (int)MpAdvertRules());
	gMp.seed = 0x5eed1318u;		/* shared run seed */

	memset(&st, 0, sizeof(st));
	st.session.gamemode = (uint8_t)gMp.gamemode;
	st.session.city = (uint8_t)gMp.city;
	st.session.timeOfDay = (uint8_t)(gMp.timeOfDay < 0 ? 0 : gMp.timeOfDay);
	st.session.weather = (uint8_t)(gMp.weather < 0 ? 0 : gMp.weather);
	st.session.seed = gMp.seed;
	st.session.numPlayers = (uint8_t)gMp.playerCount;
	st.session.state = MP_SESSION_STARTING;
	/* The map SHAPE rides in spare (there are no two free bytes): 1 = a
	 * multiplayer map, and which arena. It must travel HERE and not only in
	 * MpSendWelcome, because a client that connected while the host was still
	 * choosing - i.e. before this START - was welcomed with whatever shape the
	 * host had at that moment.
	 *
	 * The SESSION RULES ride beside it in spare's free bits, and for the same
	 * reason: this is the moment they are decided. Snapshot the menu's settings
	 * into the session FIRST (MpRulesAdopt), so a host who edits the menu
	 * mid-match cannot retro-fit new rules onto the players already in it. */
	{
		uint32_t rules = MpRulesFromConfig();

		MpRulesAdopt(rules, "the host's launch");

		st.session.spare = (uint16_t)((gBootMpLevel ? 1 : 0) |
			((uint16_t)(rules & 0x7F) << 1) |
			((gBootMpArena & MP_SESSION_ARENA_MASK) << MP_SESSION_ARENA_SHIFT));
	}

	/* The roster goes first, so a client knows how many player cars to spawn
	 * BEFORE its level loads. Without it the client added no car for the host
	 * and left the level's own AI car sitting in that slot. */
	MpHostSendRoster();

	/* ...then round 1, so every machine has the round state before it launches. */
	MpHostRoundBegin();

	MpHostBroadcast(MP_TAG_START, MP_FLAG_RELIABLE, &st, sizeof(st));

	if (gMpCtx)
		gMpCtx->jer_log(gMpCtx, "[mp] start match: mode %d city %d time %d weather %d -> %d client(s)\n",
			gMp.gamemode, gMp.city, gMp.timeOfDay, gMp.weather, MpPeerCount());

	MpConnMatchStarted();	/* the stage stops lying here: we are IN the match now */

	MpLaunchLocal();

	return 1;
}
