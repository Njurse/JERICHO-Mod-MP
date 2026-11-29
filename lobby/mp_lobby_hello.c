/*
 * lobby/mp_lobby_hello.c -- the HELLO/WELCOME handshake, host side: mod check, reject, welcome, car pick
 *
 * Part of the lobby (see mp_lobby.c and lobby/mp_lobby_int.h).
 */
#include "lobby/mp_lobby_int.h"

static int MpModIsTooling(const char* id);
static int MpModsMatchHost(const MP_MOD_INFO* cm, int cn, int strict);
static void MpSendReject(int connIndex, int reason, const char* text);
static int MpAllocPlayerId(void);
static void MpSendWelcome(int connIndex, int playerId, int matched);

/* ------------------------------------------------------------------ */
/* Handshake                                                           */
/* ------------------------------------------------------------------ */
void MpSendHello(void)
{
	unsigned char buf[sizeof(MP_HELLO) + MP_MAX_MODS * sizeof(MP_MOD_INFO) + 4 + MP_PLAYER_ID_LEN
			  + 5 + MP_HELLO_VER_MAX + 5 + MP_PASSWORD_MAX + 5];
	MP_HELLO h;
	int n, len;

	n = MpBuildManifest((MP_MOD_INFO*)(buf + sizeof(MP_HELLO)), MP_MAX_MODS);

	memset(&h, 0, sizeof(h));
	h.protoVersion = (uint16_t)MP_PROTO_VERSION;
	h.sdkVersion = (uint16_t)JERICHO_SDK_VERSION;
	h.gameBuild = MpBuildHash();
	/* Tell the host which vehicle we want, so it spawns OUR car for us rather than
	 * guessing: without this each machine substituted its own idea of a player's
	 * car and the two disagreed (the joiner's car looked like the host's). A slot
	 * (-mpcar slotN) cannot be resolved yet -- GameLevel is the host's, unknown
	 * here -- so only a plain car id travels; the rest falls back. */
	/* Send the RAW selection plus a SLOT FLAG: "slotN" is a per-city frontend slot,
	 * so only the HOST can resolve it (against the session city -- we are still in
	 * our boot city here). A raw model number passes straight through. reserved[1]
	 * carries our palette so the host paints our car the colour we see, and
	 * reserved[2] the CITY that raw model number belongs to (a cross-city pick) --
	 * so the host's row for us names the same (city, model) we do. */
	{
		extern u_char defaultPlayerPalette;

		MP_PLAYER* me = MpLocalPlayer();

		h.car = (uint16_t)((gMp.config.car >= 0) ? gMp.config.car : 0xFFFF);
		h.reserved[0] = (uint8_t)(gMp.config.carIsSlot ? 1 : 0);
		h.reserved[2] = (uint8_t)MpPlayerCarCity(gMp.config.carCity, gMp.config.carIsSlot);
		h.reserved[1] = (uint8_t)((me != NULL && me->carId >= 0)
			? (uint8_t)car_data[me->carId].ap.palette
			: (uint8_t)defaultPlayerPalette);
	}
	snprintf(h.playerName, sizeof(h.playerName), "%s", gMp.config.playerName);
	h.modCount = (uint8_t)n;

	memcpy(buf, &h, sizeof(h));

	/* the player id block after the manifest (mp_proto.h, MP_HELLO_ID_TAG) */
	len = (int)(sizeof(h) + (size_t)n * sizeof(MP_MOD_INFO));
	memcpy(buf + len, MP_HELLO_ID_TAG, 4);
	memcpy(buf + len + 4, gMp.config.playerId, MP_PLAYER_ID_LEN);
	len += 4 + MP_PLAYER_ID_LEN;

	/* the build block (mp_proto.h, MP_HELLO_VER_TAG): display only */
	{
		char ver[MP_HELLO_VER_MAX + 1];
		int vl;

		MpVersionLabel(ver, sizeof(ver));
		vl = (int)strlen(ver);
		memcpy(buf + len, MP_HELLO_VER_TAG, 4);
		buf[len + 4] = (unsigned char)vl;
		memcpy(buf + len + 5, ver, (size_t)vl);
		len += 5 + vl;
	}

	/* the password block (mp_proto.h, MP_HELLO_PW_TAG): only when one was typed */
	if (gMp.config.joinPassword[0] != '\0')
	{
		int pl = (int)strlen(gMp.config.joinPassword);

		if (pl > MP_PASSWORD_MAX)
			pl = MP_PASSWORD_MAX;
		memcpy(buf + len, MP_HELLO_PW_TAG, 4);
		buf[len + 4] = (unsigned char)pl;
		memcpy(buf + len + 5, gMp.config.joinPassword, (size_t)pl);
		len += 5 + pl;
	}

	/* the arenas block (mp_proto.h, MP_HELLO_ARENA_TAG): always, last */
	memcpy(buf + len, MP_HELLO_ARENA_TAG, 4);
	buf[len + 4] = (unsigned char)MpArenaLocalBits();
	len += 5;

	MpSendToHost(MP_TAG_HELLO, MP_FLAG_RELIABLE, buf, len);

	if (gMpCtx)
		gMpCtx->jer_log(gMpCtx, "[mp] hello sent (%d mods)\n", n);
}

/* bake (and its old id, d1cars) is offline tooling. It is not a join
 * requirement: a host that has it on must still take a client that has it off. */
static int MpModIsTooling(const char* id)
{
	return id != NULL && (strncmp(id, "bake", MP_MOD_ID_MAX) == 0 ||
		strncmp(id, "d1cars", MP_MOD_ID_MAX) == 0);
}

/* Does the client's manifest satisfy the host's policy? */
static int MpModsMatchHost(const MP_MOD_INFO* cm, int cn, int strict)
{
	MP_MOD_INFO hm[MP_MAX_MODS];
	int hn = MpBuildManifest(hm, MP_MAX_MODS);
	int i, j, found;

	for (i = 0; i < cn; i++)
	{
		if (MpModIsTooling(cm[i].id))
			continue;

		found = 0;

		for (j = 0; j < hn; j++)
		{
			/* strncmp, not strcmp: cm[] is the PEER's mod list (the wire `mods`);
			 * hm[] above is our own MpBuildManifest. cm's id/version are fixed char
			 * fields in a struct copied off the wire, so a peer that does not terminate
			 * one would make strcmp walk past its struct. The field sizes bound the read
			 * instead -- and bounding both operands is what keeps the comparison exact
			 * for a well-formed peer. */
			if (strncmp(cm[i].id, hm[j].id, MP_MOD_ID_MAX) == 0)
			{
				if (strict == MP_MODCHECK_EXACT && strncmp(cm[i].version, hm[j].version, MP_MOD_VER_MAX) != 0)
					return 0;
				found = 1;
				break;
			}
		}

		if (!found)
			return 0;
	}

	/* every host-enabled mod must also be present on the client */
	for (j = 0; j < hn; j++)
	{
		if (MpModIsTooling(hm[j].id))
			continue;

		found = 0;

		for (i = 0; i < cn; i++)
		{
			/* strncmp, not strcmp: cm[] is the PEER's mod list (the wire `mods`);
			 * hm[] above is our own MpBuildManifest. cm's id/version are fixed char
			 * fields in a struct copied off the wire, so a peer that does not terminate
			 * one would make strcmp walk past its struct. The field sizes bound the read
			 * instead -- and bounding both operands is what keeps the comparison exact
			 * for a well-formed peer. */
			if (strncmp(cm[i].id, hm[j].id, MP_MOD_ID_MAX) == 0)
			{
				found = 1;
				break;
			}
		}

		if (!found)
			return 0;
	}

	return 1;
}

static void MpSendReject(int connIndex, int reason, const char* text)
{
	MP_REJECT r;

	memset(&r, 0, sizeof(r));
	r.reason = (uint8_t)reason;
	snprintf(r.text, sizeof(r.text), "%s", text != NULL ? text : "");

	MpSendConn(connIndex, MP_TAG_REJECT, 0, &r, sizeof(r));
}

static int MpAllocPlayerId(void)
{
	int id;

	for (id = 1; id < MP_MAX_PLAYERS; id++)
	{
		if (MpGetPlayer(id) == NULL)
			return id;
	}

	return -1;
}

static void MpSendWelcome(int connIndex, int playerId, int matched)
{
	MP_WELCOME w;

	memset(&w, 0, sizeof(w));
	w.playerId = (uint8_t)playerId;
	w.maxPlayers = MP_MAX_PLAYERS;
	w.modsEnforced = (uint8_t)gMp.config.modCheck;
	w.modsMatched = (uint8_t)(matched ? 1 : 0);
	w.running = (uint8_t)(gMp.running ? 1 : 0);
	w.subGame = (uint8_t)(gSubGameNumber & 0xff);
	w.mpLevel = (uint8_t)(gBootMpLevel ? 1 : 0);	/* the map SHAPE, not the arena */
	w.arena = (uint8_t)(gBootMpArena & MP_SESSION_ARENA_MASK);	/* which map, 0..MP_ARENA_MAX: the arena belongs in the session, not a local -mp */
	w.rules = (uint8_t)MpRulesForPeer();	/* the session rules a joiner must adopt */
	w.gamemode = (uint8_t)gMp.gamemode;
	w.city = (uint8_t)gMp.city;
	w.timeOfDay = (uint8_t)(gMp.timeOfDay < 0 ? 0 : gMp.timeOfDay);
	w.weather = (uint8_t)(gMp.weather < 0 ? 0 : gMp.weather);
	w.seed = gMp.seed;
	/* OUR vehicle, so the joiner spawns the car we actually drive instead of
	 * guessing a different one from the level table -- that guess is how the two
	 * machines ended up disagreeing about the host's car. 0xFF = "I have not
	 * chosen one", and the joiner falls back to the deterministic pick. */
	/* Our OWN car as a resolved MODEL -- GameLevel is our city by now, so a slot
	 * resolves correctly and the client spawns the car we actually drive. */
	{
		int m = MpPlayerCarModel(gMp.config.car, gMp.config.carIsSlot);

		w.hostCar = (uint8_t)((m >= 0 && m <= 0xff) ? m : 0xFF);
	}

	/* The roster must be on the wire BEFORE the welcome. A live joiner launches
	 * the moment it is welcomed, and if it does not yet know who else is in the
	 * match it spawns no car for them -- leaving the level's own AI car (a cop)
	 * sitting in that player's slot on that machine, which is exactly the
	 * one-sided "placeholder cop car". TCP keeps the order for us. */
	MpHostSendRoster();

	MpSendConn(connIndex, MP_TAG_WELCOME, MP_FLAG_RELIABLE, &w, sizeof(w));

	/* The round state AFTER the welcome (a client takes it only once it is one), so
	 * a joiner -- live or in the lobby -- has it before it plays. The others hear of
	 * the new row on the next frame's change check, or in the lobby at START. */
	MpHostSendRound(connIndex);

	/* ...and, in a timer mode, the marked player and the clocks (MpHostSendMark is a
	 * no-op for Take a Ride). */
	MpHostSendMark(connIndex);

	/* The player on the other end is about to launch a level and will say
	 * nothing for the whole load. Grant the grace from here, not only from
	 * our own launches: a host that started its match a minute ago has
	 * already spent its window, and would otherwise time out the very
	 * player it just accepted. */
	MpMarkBusy(MP_BUSY_LAUNCH_MS);
}

/* A client picked a car. The host records it and - for a match already running -
 * builds the vehicle NOW rather than at HELLO time: a joining player has no car
 * until they have chosen one, which is what stops a placeholder car appearing on
 * everybody's screen while they are still in the car select. */
void MpHandleCar(int connIndex, const unsigned char* p, int len)
{
	MP_CAR c;
	MP_PLAYER* pl;
	int id;

	if (len < (int)sizeof(MP_CAR) || !MpIsHost())
		return;

	memcpy(&c, p, sizeof(c));

	id = MpConnPlayerId(connIndex);
	pl = MpGetPlayer(id);

	if (pl == NULL || !pl->active)
		return;

	pl->car = (c.model == 0xFF) ? -1 : (int)c.model;
	pl->carIsSlot = 0;
	pl->carCity = MpCityFromWire(c.city);
	pl->carConfirmed = 1;
	if (c.reserved[1] == 1)
		pl->palette = (int)c.reserved[0];	/* the colour they will drive in */

	if (gMpCtx != NULL)
		gMpCtx->jer_log(gMpCtx, "[mp] player %d picked car model %d (city %d)\n",
			id, pl->car, pl->carCity);

	/* A running match has no car for this player yet - the engine creates player
	 * cars only at level init - so ask for one on the next frame, never from
	 * inside the network poll. */
	if (gMp.running && pl->carId < 0)
		gMp.pendingSpawn = 1;

	/* republish, so every machine draws the car that was actually picked */
	MpHostSendRoster();
}

/* The JPPW password a hello carries after its manifest, JPID and JPVR blocks (each
 * optional, in that order). 1 and `out` filled when there is one, else 0. */
static int MpHelloPassword(const unsigned char* p, int len, int modCount, char* out, size_t outLen)
{
	int at = (int)(sizeof(MP_HELLO) + (size_t)modCount * sizeof(MP_MOD_INFO));
	int n;

	out[0] = '\0';

	if (len >= at + 4 + MP_PLAYER_ID_LEN && memcmp(p + at, MP_HELLO_ID_TAG, 4) == 0)
		at += 4 + MP_PLAYER_ID_LEN;

	if (len >= at + 5 && memcmp(p + at, MP_HELLO_VER_TAG, 4) == 0)
		at += 5 + p[at + 4];

	if (len < at + 5 || memcmp(p + at, MP_HELLO_PW_TAG, 4) != 0)
		return 0;

	n = p[at + 4];
	if (n > MP_PASSWORD_MAX)
		n = MP_PASSWORD_MAX;
	if (n > (int)outLen - 1)
		n = (int)outLen - 1;
	if (len < at + 5 + n)
		return 0;

	memcpy(out, p + at + 5, (size_t)n);
	out[n] = '\0';
	return 1;
}

void MpHandleHello(int connIndex, const unsigned char* p, int len)
{
	MP_HELLO h;
	const MP_MOD_INFO* mods;
	int n, id, matched = 1;
	char joinVer[MP_HELLO_VER_MAX + 1] = "";

	if (len < (int)sizeof(MP_HELLO))
	{
		MpConnClose(connIndex);
		return;
	}

	memcpy(&h, p, sizeof(h));
	h.playerName[sizeof(h.playerName) - 1] = '\0';	/* wire string: never trust it terminated */
	n = h.modCount;
	if (n > MP_MAX_MODS)
		n = MP_MAX_MODS;

	if (len < (int)(sizeof(MP_HELLO) + (size_t)n * sizeof(MP_MOD_INFO)))
	{
		MpConnClose(connIndex);
		return;
	}

	mods = (const MP_MOD_INFO*)(p + sizeof(MP_HELLO));

	/* only the host processes a hello */
	if (!MpIsHost())
	{
		MpConnClose(connIndex);
		return;
	}

	/* A password-protected host (JMP host settings, [mp] host_password) admits only
	 * a hello that carries the same one. Checked before anything else is spent on
	 * the joiner; the reason tells their game to ask for it. */
	if (gMp.config.hostPassword[0] != '\0')
	{
		char got[MP_PASSWORD_MAX + 1];
		int has = MpHelloPassword(p, len, n, got, sizeof(got));

		if (!has || strncmp(got, gMp.config.hostPassword, MP_PASSWORD_MAX) != 0)
		{
			if (gMpCtx)
				gMpCtx->jer_log(gMpCtx, "[mp] reject: %s from '%s'\n",
					has ? "wrong password" : "no password", h.playerName);

			MpSendReject(connIndex, MP_REJECT_PASSWORD,
				has ? "wrong password" : "this server needs a password");
			MpConnShutdownGraceful(connIndex);
			return;
		}
	}

	/* Protocol and SDK version are always required -- they decide whether the
	 * two builds can speak to each other at all. The BUILD hash is not: it
	 * compares the RELEASE SERIES of JERICHO_BUILD_VERSION, not the string
	 * itself, because the string is `git describe --tags --match 'v*' --always --dirty` and
	 * the same release reads differently depending on who built it how
	 * ("0.9.0", "0.9.0-dirty", "0.9.0-3-gabc1234"). Comparing the raw string
	 * refused every pair that was not identical in provenance, which is every
	 * cross-platform pair and every pair where one side built locally. It is
	 * still behind the lobby's opt-in "Strict Version" toggle, default off. */
	if (h.protoVersion != (uint16_t)MP_PROTO_VERSION ||
	    h.sdkVersion != (uint16_t)JERICHO_SDK_VERSION ||
	    (gMp.config.strictVersion && h.gameBuild != MpBuildHash()))
	{
		if (gMpCtx)
		{
			char series[64];

			/* Log the SERIES and not just the two hashes: a player comparing
			 * builds needs to see which builds disagreed. */
			MpBuildSeries(series, sizeof(series));
			gMpCtx->jer_log(gMpCtx, "[mp] reject: version mismatch (proto %d/%d, sdk %d/%d, strict=%d, host series %s build %d, peer build %d)\n",
				h.protoVersion, MP_PROTO_VERSION, h.sdkVersion, JERICHO_SDK_VERSION,
				gMp.config.strictVersion, series, MpBuildHash(), h.gameBuild);
		}

		MpSendReject(connIndex, MP_REJECT_VERSION, "game/protocol version mismatch");
		MpConnShutdownGraceful(connIndex);
		return;
	}

	if (gMp.config.modCheck != MP_MODCHECK_OFF)
	{
		matched = MpModsMatchHost(mods, n, gMp.config.modCheck);

		if (!matched)
		{
			if (gMpCtx)
				gMpCtx->jer_log(gMpCtx, "[mp] reject: mod mismatch (enforcement=%d)\n", gMp.config.modCheck);

			MpSendReject(connIndex, MP_REJECT_MODS, "mod list does not match the host");
			MpConnShutdownGraceful(connIndex);
			return;
		}
	}

	/* A match that is already live accepts joiners (they spawn in). The
	 * discovery beacon only advertises live matches, so this is the normal
	 * case for a game found in the LAN browser. */

	id = MpAllocPlayerId();
	if (id < 0)
	{
		MpSendReject(connIndex, MP_REJECT_FULL, "server is full");
		MpConnShutdownGraceful(connIndex);
		return;
	}

	MpConnAssignPlayer(connIndex, id);

	{
		MP_PLAYER* pl = MpAddPlayer(id, h.playerName, 0);

		if (pl != NULL)
		{
			pl->car = (h.car == 0xFFFF) ? -1 : (int)h.car;
			pl->carIsSlot = h.reserved[0] ? 1 : 0;
			pl->carCity = MpCityFromWire(h.reserved[2]);
			pl->palette = (int)h.reserved[1];

			/* the optional player id block after the manifest (mp_proto.h) */
			{
				int at = (int)(sizeof(MP_HELLO) + (size_t)n * sizeof(MP_MOD_INFO));

				pl->hasPlayerId = 0;

				if (len >= at + 4 + MP_PLAYER_ID_LEN && memcmp(p + at, MP_HELLO_ID_TAG, 4) == 0)
				{
					memcpy(pl->playerId, p + at + 4, MP_PLAYER_ID_LEN);
					pl->hasPlayerId = 1;
					at += 4 + MP_PLAYER_ID_LEN;
				}

				/* ...and the optional build block after it */
				if (len >= at + 5 && memcmp(p + at, MP_HELLO_VER_TAG, 4) == 0)
				{
					int vl = p[at + 4];

					if (vl > MP_HELLO_VER_MAX)
						vl = MP_HELLO_VER_MAX;
					if (len >= at + 5 + vl)
					{
						int k;

						memcpy(joinVer, p + at + 5, (size_t)vl);
						joinVer[vl] = '\0';
						for (k = 0; k < vl; k++)	/* wire text: printable only */
							if (joinVer[k] < 32 || joinVer[k] > 126)
								joinVer[k] = '?';
					}
					at += 5 + p[at + 4];
				}

				/* ...the optional password block, then the arenas block (mp 0.25) */
				if (len >= at + 5 && memcmp(p + at, MP_HELLO_PW_TAG, 4) == 0)
					at += 5 + p[at + 4];

				pl->arenaBits = 0;
				if (len >= at + 5 && memcmp(p + at, MP_HELLO_ARENA_TAG, 4) == 0)
					pl->arenaBits = p[at + 4];
			}

			if (gMpCtx)
				gMpCtx->jer_log(gMpCtx, "[mp] hello from player %d: vehicle %d\n", id, pl->car);
		}
	}

	/* NO car is built here any more. A HELLO arrives when the client CONNECTS - before
	 * it has shown the player the car select - so a car spawned now would be a
	 * placeholder nobody chose, sitting on every other machine with the level's
	 * default model until the player got round to picking. MpHandleCar builds it
	 * when it hears which car they actually chose. */

	MpSendWelcome(connIndex, id, matched);

	/* The join TOAST: who, on what build, with which mods -- so "it works on my
	 * machine" is answerable at a glance. The mods digest is computed HERE from
	 * the manifest the client sent (MpModsDigest), so it needs nothing new on the
	 * wire; the version needs the optional JPVR block (an older client: "?"). */
	{
		char toast[128];

		snprintf(toast, sizeof(toast), "%s joined (%s%s, mods %06x)", h.playerName,
			joinVer[0] && joinVer[0] >= '0' && joinVer[0] <= '9' ? "v" : "",
			joinVer[0] ? joinVer : "?", MpModsDigest(mods, n));
		MpConsoleLine("%s", toast);	/* once: the centre notice repeated it (mp 0.23.4) */
	}

	if (gMpCtx)
		gMpCtx->jer_log(gMpCtx, "[mp] player %d '%s' joined (%d/%d)%s\n",
			id, h.playerName, gMp.playerCount, MP_MAX_PLAYERS,
			matched ? "" : " [mods differ]");
}
