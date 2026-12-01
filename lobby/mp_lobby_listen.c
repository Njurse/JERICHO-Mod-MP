/*
 * lobby/mp_lobby_listen.c -- listen-host vote, map rotation and the relaunch
 *
 * Part of the lobby (see mp_lobby.c and lobby/mp_lobby_int.h).
 */
#include "lobby/mp_lobby_int.h"

static int MpRotStopCount(void);
static MP_ROT_STOP MpRotStop(int i);
static MP_ROT_STOP MpRotationNext(int city, int shape, int arena);
void MpRotWhere(const MP_ROT_STOP* s, char* out, int max);
void MpHostSay(const char* text);
static int MpLVoteCityIndex(const char* w);
int MpLVoteParse(const char* args, MP_ROT_STOP* to);
static int MpLVoteNeeded(void);
static void MpLVoteTally(char* out, int max);
void MpListenVote(int pid, const char* args);
static void MpKickPlayerFlags(int playerId, int flags);
void MpListenSwitch(const MP_ROT_STOP* to, const char* why);

/* ------------------------------------------------------------------ */
/* LISTEN-HOST VOTE AND MAP ROTATION (0.24.0)                          */
/* ------------------------------------------------------------------ */
/* A game host runs the dedicated server's !vote (dedi/builtin/vote.py: the same
 * grammar, one yes per player, passes at more than half, 30 s, 15 s cooldown)
 * and its map rotation (dedi/builtin/rotation.py). Settings: JERICHO/CONFIG/mp.ini
 * [mp] rounds_per_map (default 0 = off) -- read here with its default in code and
 * never written, so mp.ini is not changed by this feature.
 *
 * A switch is the dedicated server's: every peer is kicked with
 * MP_KICK_FLAG_REJOIN (they come back on their own, MpRejoinArm), then the host
 * itself leaves the level (EndGame) and relaunches the session on the new map
 * from the frontend (MpRelaunchTick, driven by mp.c) without closing the
 * listener, so the rejoining peers find it.
 *
 * THE ROTATION'S DATA MODEL is a list of stops {city, shape (1 = multiplayer
 * map, 0 = full city), arena, area}. `area` is reserved (-1) for stops INSIDE one
 * map (arenas within the big city map) -- the arena work fills it in. The order is
 * every city's multiplayer maps, areas within a city first, then the next city:
 * the dedicated server's default_rotation(). */
#define MP_LVOTE_MAP		0	/* gMpLVote.kind: a map (gMpLVote.to) */
#define MP_LVOTE_TIME		1	/* the time of day (gMpLVote.value: TIME_*) */
#define MP_LVOTE_WEATHER	2	/* the weather (gMpLVote.value: 0 clear, 1 rain, 2 wet) */
MP_LVOTE gMpLVote;

MP_RELAUNCH gMpRelaunch = { 0, { 0, 1, 0, -1 }, 0, -1, 0, -1, -1, -1, -1, -1 };

/* engine order, as the dedicated server's TIMES_OF_DAY / WEATHERS (vote.py) */
static const char* const gMpLVoteTimes[4] = { "dawn", "day", "dusk", "night" };
static const char* const gMpLVoteWeathers[3] = { "clear", "rain", "wet" };


static const char* const gMpRotCity[MP_ROT_CITIES] = { "CHICAGO", "HAVANA", "VEGAS", "RIO" };
/* The default order: every city's multiplayer maps in turn (Vegas MP 2 and 3 only
 * when this machine and every player has them: MpArenaEveryoneHas). Built on each
 * call, so a player joining without the files takes them out of the next pick. */
static int MpRotStops(MP_ROT_STOP* out, int max)
{
	int c, a, n = 0;

	for (c = 0; c < MP_ROT_CITIES; c++)
	{
		for (a = 0; a < MpArenaCount(c) && a < MP_ROT_ARENAS_MAX; a++)
		{
			if (!MpArenaEveryoneHas(c, a) || n >= max)
				continue;
			out[n].city = c;
			out[n].shape = 1;
			out[n].arena = a;
			out[n].area = -1;
			n++;
		}
	}
	return n;
}

static int MpRotStopCount(void)
{
	MP_ROT_STOP s[MP_ROT_CITIES * MP_ROT_ARENAS_MAX];

	return MpRotStops(s, MP_ROT_CITIES * MP_ROT_ARENAS_MAX);
}

static MP_ROT_STOP MpRotStop(int i)
{
	MP_ROT_STOP s[MP_ROT_CITIES * MP_ROT_ARENAS_MAX];
	int n = MpRotStops(s, MP_ROT_CITIES * MP_ROT_ARENAS_MAX);

	return s[(n > 0) ? (i % n) : 0];	/* arenas 0/1 always count, so n >= 8 */
}

static MP_ROT_STOP MpRotationNext(int city, int shape, int arena)
{
	int i;

	for (i = 0; i < MpRotStopCount(); i++)
	{
		MP_ROT_STOP s = MpRotStop(i);

		if (s.city == city && s.shape == shape && (!shape || s.arena == arena))
			return MpRotStop(i + 1);
	}
	return MpRotStop(0);
}

void MpRotWhere(const MP_ROT_STOP* s, char* out, int max)
{
	int c = (s->city >= 0 && s->city < MP_ROT_CITIES) ? s->city : 0;

	if (s->shape)
	{
		const char* name = MpArenaTitle(c, s->arena);

		if (name != NULL)
			snprintf(out, max, "%s %s", gMpRotCity[c], name);
		else
			snprintf(out, max, "%s mp %d", gMpRotCity[c], s->arena);
	}
	else
		snprintf(out, max, "%s CITY", gMpRotCity[c]);
}

/* A line from the host as the SERVER voice (no player row: MpHandleChat inks it). */
void MpHostSay(const char* text)
{
	MP_CHAT c;

	memset(&c, 0, sizeof(c));
	c.playerId = 0xFF;		/* no player: the server voice */
	c.reserved[0] = 0xFF;		/* the dedicated server's vote ink, #FFD24A */
	c.reserved[1] = 0xD2;
	c.reserved[2] = 0x4A;
	snprintf(c.text, sizeof(c.text), "%s", text);

	MpConsoleChat(NULL, 0, 0, 0, 0, c.text, c.reserved);
	MpHostBroadcast(MP_TAG_CHAT, MP_FLAG_RELIABLE, &c, sizeof(c));
}

static int MpLVoteCityIndex(const char* w)
{
	int i;

	if (w[0] >= '0' && w[0] <= '3' && w[1] == '\0')
		return w[0] - '0';

	for (i = 0; i < MP_ROT_CITIES; i++)
	{
		const char* a = gMpRotCity[i];
		const char* b = w;

		while (*a != '\0' && *b != '\0' && *a == ((*b >= 'a' && *b <= 'z') ? *b - 'a' + 'A' : *b))
		{
			a++;
			b++;
		}
		if (*a == '\0' && *b == '\0')
			return i;
	}
	return -1;
}

/* vote.py parse_target: "city <city> [mp [0..3]]", "mp [0..3]", legacy "<city> [mp ..]".
 * The arena is checked against the city by the caller (MpArenaEveryoneHas).
 * Fills `to` from the current level for what the words leave out. 0 = bad. */
int MpLVoteParse(const char* args, MP_ROT_STOP* to)
{
	char buf[64], *w[5];
	int n = 0, i = 0, city;
	char* p;

	snprintf(buf, sizeof(buf), "%s", args);
	for (p = strtok(buf, " "); p != NULL && n < 5; p = strtok(NULL, " "))
	{
		char* q;

		for (q = p; *q; q++)
			if (*q >= 'A' && *q <= 'Z')
				*q = (char)(*q - 'A' + 'a');
		w[n++] = p;
	}

	to->city = GameLevel;
	to->shape = gBootMpLevel ? 1 : 0;
	to->arena = gBootMpArena;
	to->area = -1;

	if (n == 0)
		return 0;

	if (strcmp(w[0], "mp") != 0)
	{
		if (strcmp(w[0], "city") == 0)
			i++;
		if (i >= n || (city = MpLVoteCityIndex(w[i])) < 0)
			return 0;
		to->city = city;
		to->shape = 0;
		to->arena = 0;
		i++;
		if (i >= n)
			return 1;
		if (strcmp(w[i], "mp") != 0)
			return 0;
	}

	/* w[i] == "mp" */
	to->shape = 1;
	to->arena = gBootMpArena;	/* "mp" alone keeps the current multiplayer map */
	i++;
	if (i < n)
	{
		if (w[i][0] < '0' || w[i][0] > '3' || w[i][1] != '\0' || i + 1 < n)
			return 0;
		to->arena = w[i][0] - '0';
	}
	return 1;
}

/* vote.py parse_session: "time dawn|day|dusk|night" / "weather clear|rain|wet"
 * (a digit works too). 1 = a time/weather vote (kind, value filled), -1 = the
 * word was time/weather but the value is missing or unknown, 0 = not one (a map). */
static int MpLVoteParseSession(const char* args, int* kind, int* value)
{
	char buf[64], *w[3];
	const char* const* names;
	int n = 0, count, i;
	char* p;

	snprintf(buf, sizeof(buf), "%s", args);
	for (p = strtok(buf, " "); p != NULL && n < 3; p = strtok(NULL, " "))
	{
		char* q;

		for (q = p; *q; q++)
			if (*q >= 'A' && *q <= 'Z')
				*q = (char)(*q - 'A' + 'a');
		w[n++] = p;
	}

	if (n == 0)
		return 0;

	if (strcmp(w[0], "time") == 0 || strcmp(w[0], "tod") == 0)
	{
		*kind = MP_LVOTE_TIME;
		names = gMpLVoteTimes;
		count = 4;
	}
	else if (strcmp(w[0], "weather") == 0)
	{
		*kind = MP_LVOTE_WEATHER;
		names = gMpLVoteWeathers;
		count = 3;
	}
	else
		return 0;

	if (n != 2)
		return -1;

	if (w[1][0] >= '0' && w[1][0] < '0' + count && w[1][1] == '\0')
	{
		*value = w[1][0] - '0';
		return 1;
	}

	for (i = 0; i < count; i++)
	{
		if (strcmp(w[1], names[i]) == 0)
		{
			*value = i;
			return 1;
		}
	}
	return -1;
}

/* "CHICAGO MP 0", "TIME NIGHT", "WEATHER RAIN": what a vote is for. */
static void MpLVoteWhat(int kind, int value, const MP_ROT_STOP* to, char* out, int max)
{
	char up[8];
	const char* name;
	int i;

	if (kind == MP_LVOTE_MAP)
	{
		MpRotWhere(to, out, max);
		return;
	}

	name = (kind == MP_LVOTE_TIME) ? gMpLVoteTimes[value & 3] : gMpLVoteWeathers[value % 3];
	for (i = 0; name[i] != '\0' && i < (int)sizeof(up) - 1; i++)
		up[i] = (char)(name[i] - 'a' + 'A');
	up[i] = '\0';
	snprintf(out, max, "%s %s", kind == MP_LVOTE_TIME ? "TIME" : "WEATHER", up);
}

static int MpLVoteNeeded(void)
{
	return gMp.playerCount / 2 + 1;
}

static void MpLVoteTally(char* out, int max)
{
	char where[24];
	int i, yes = 0;

	for (i = 0; i < MP_MAX_PLAYERS; i++)
		yes += gMpLVote.yes[i];
	MpLVoteWhat(gMpLVote.kind, gMpLVote.value, &gMpLVote.to, where, sizeof(where));
	snprintf(out, max, "%s: %d/%d yes", where, yes, MpLVoteNeeded());
}

/* "!vote ..." from `pid` (the host itself or a peer), on the HOST. */
void MpListenVote(int pid, const char* args)
{
	char line[96], tally[48], where[24];
	MP_PLAYER* pl = MpGetPlayer(pid);
	unsigned long now = MpNowMs();
	MP_ROT_STOP to;
	int i, yes = 0, kind = MP_LVOTE_MAP, value = 0, sess;

	while (*args == ' ')
		args++;

	if (args[0] == '\0')
	{
		if (gMpLVote.active)
		{
			MpLVoteTally(tally, sizeof(tally));
			snprintf(line, sizeof(line), "vote in progress -- %s", tally);
		}
		else
			snprintf(line, sizeof(line), "no vote; !vote city <city> [mp [0-3]], !vote mp [0-3], "
				"!vote time <t>, !vote weather <w>");
		MpHostSay(line);
		return;
	}

	if (strcmp(args, "cancel") == 0)
	{
		if (pid != gMp.localPlayerId)
			return;		/* handled by MpListenCommand auth */
		if (!gMpLVote.active)
		{
			MpHostSay("no vote in progress");
			return;
		}
		gMpLVote.active = 0;
		gMpLVote.cooldownUntilMs = now + MP_LVOTE_COOLDOWN_MS;
		MpHostSay("Vote cancelled by the host");
		return;
	}

	sess = MpLVoteParseSession(args, &kind, &value);
	if (sess < 0)
	{
		MpHostSay(kind == MP_LVOTE_TIME ? "usage: !vote time dawn|day|dusk|night"
			: "usage: !vote weather clear|rain|wet");
		return;
	}

	if (sess == 0 && !MpLVoteParse(args, &to))
	{
		MpHostSay("usage: !vote city <city> [mp [0-3]], !vote mp [0-3] (MP 2/3: Vegas), "
			"!vote time <t>, !vote weather <w>");
		return;
	}

	if (sess > 0)
	{
		/* a time/weather vote reloads the level it is on: the current stop */
		to.city = GameLevel;
		to.shape = gBootMpLevel ? 1 : 0;
		to.arena = gBootMpArena;
		to.area = -1;
	}

	/* mp 0.25: MP 2/3 exist in Vegas only, and only when everyone has the files */
	if (sess == 0 && to.shape && (to.arena >= MpArenaCount(to.city) || !MpArenaEveryoneHas(to.city, to.arena)))
	{
		MpHostSay(to.arena >= MpArenaCount(to.city)
			? "that city has only MP 0 and MP 1"
			: "not everyone has that map installed (BAKE_D1_CARS builds Vegas MP 2/3)");
		return;
	}

	if (!gMpLVote.active)
	{
		if ((long)(gMpLVote.cooldownUntilMs - now) > 0)
		{
			snprintf(line, sizeof(line), "next vote in %lus", (gMpLVote.cooldownUntilMs - now + 999) / 1000);
			MpHostSay(line);
			return;
		}
		if (kind == MP_LVOTE_MAP && to.city == GameLevel && to.shape == (gBootMpLevel ? 1 : 0) &&
			(!to.shape || to.arena == gBootMpArena))
		{
			MpHostSay("the game is already on that map");
			return;
		}
		if ((kind == MP_LVOTE_TIME && value == gMp.timeOfDay) ||
			(kind == MP_LVOTE_WEATHER && value == gMp.weather))
		{
			MpHostSay(kind == MP_LVOTE_TIME ? "the game is already at that time of day"
				: "the game already has that weather");
			return;
		}
		memset(&gMpLVote, 0, sizeof(gMpLVote));
		gMpLVote.active = 1;
		gMpLVote.kind = kind;
		gMpLVote.value = value;
		gMpLVote.to = to;
		gMpLVote.untilMs = now + MP_LVOTE_MS;
		MpLVoteWhat(kind, value, &to, where, sizeof(where));
		snprintf(line, sizeof(line), "%s started a vote for %s -- type the same !vote to agree (30s)",
			pl != NULL ? pl->name : "?", where);
		MpHostSay(line);
	}
	else if (kind != gMpLVote.kind ||
		(kind != MP_LVOTE_MAP && value != gMpLVote.value) ||
		(kind == MP_LVOTE_MAP && (to.city != gMpLVote.to.city || to.shape != gMpLVote.to.shape ||
			(to.shape && to.arena != gMpLVote.to.arena))))
	{
		MpHostSay("another vote is running; wait for it to end");
		return;
	}

	if (pid < 0 || pid >= MP_MAX_PLAYERS || gMpLVote.yes[pid])
		return;

	gMpLVote.yes[pid] = 1;
	MpLVoteTally(tally, sizeof(tally));
	snprintf(line, sizeof(line), "%s voted -- %s", pl != NULL ? pl->name : "?", tally);
	MpHostSay(line);

	for (i = 0; i < MP_MAX_PLAYERS; i++)
		yes += gMpLVote.yes[i];

	if (yes >= MpLVoteNeeded())
	{
		gMpLVote.active = 0;
		gMpLVote.cooldownUntilMs = now + MP_LVOTE_COOLDOWN_MS;

		/* time / weather: the session's values (the relaunch's START, the welcome
		 * and the level-launch hook all read gMp.*), then reload the same level */
		if (gMpLVote.kind == MP_LVOTE_TIME)
			gMp.timeOfDay = gMpLVote.value;
		else if (gMpLVote.kind == MP_LVOTE_WEATHER)
			gMp.weather = gMpLVote.value;

		if (gMpLVote.kind == MP_LVOTE_MAP)
			MpListenSwitch(&gMpLVote.to, "vote passed");
		else
		{
			MpLVoteWhat(gMpLVote.kind, gMpLVote.value, &gMpLVote.to, where, sizeof(where));
			snprintf(line, sizeof(line), "vote passed (%s)", where);
			MpListenSwitch(&gMpLVote.to, line);
		}
	}
}

/* Per frame on the HOST in a match: the vote's clock, and the rotation's count. */
void MpListenRotationTick(void)
{
	unsigned long now = MpNowMs();
	int perMap;

	if (!MpIsHost() || !gMp.running || gMpRelaunch.state != 0)
		return;

	if (gMpLVote.active && (long)(now - gMpLVote.untilMs) >= 0)
	{
		char line[96], tally[48];

		MpLVoteTally(tally, sizeof(tally));
		snprintf(line, sizeof(line), "Vote failed -- %s", tally);
		MpHostSay(line);
		gMpLVote.active = 0;
		gMpLVote.cooldownUntilMs = now + MP_LVOTE_COOLDOWN_MS;
	}

	/* a new level (a vote, our own switch, a fresh session): count from zero */
	if (gMpRelaunch.levelCity != GameLevel || gMpRelaunch.levelShape != (gBootMpLevel ? 1 : 0) ||
		gMpRelaunch.levelArena != gBootMpArena)
	{
		gMpRelaunch.levelCity = GameLevel;
		gMpRelaunch.levelShape = gBootMpLevel ? 1 : 0;
		gMpRelaunch.levelArena = gBootMpArena;
		gMpRelaunch.rounds = 0;
		gMpRelaunch.lastRound = MpRoundNumber();
		gMpRelaunch.atMs = 0;
	}

	if (gMpRelaunch.atMs != 0)
	{
		if ((long)(now - gMpRelaunch.atMs) >= 0)
		{
			MP_ROT_STOP to = gMpRelaunch.to;

			gMpRelaunch.atMs = 0;
			MpListenSwitch(&to, "map rotation");
		}
		return;
	}

	/* A game mode stays on the map the host picked: the round count only moves the
	 * map on for a mode whose table row allows map cycling (mp_mode.c mapCycle, 0
	 * for every mode), so mp.ini rounds_per_map no longer rotates a mode's rounds.
	 * A passed !vote still switches (MpListenVote -> MpListenSwitch). */
	if (!MpModeAllowsMapCycle(gMp.gamemode))
		return;

	if (!MpModeUsesTimer(gMp.gamemode) || MpMarkPhase() != MP_MARK_PHASE_ENDED ||
		MpRoundNumber() == gMpRelaunch.lastRound)
		return;

	gMpRelaunch.lastRound = MpRoundNumber();
	gMpRelaunch.rounds++;

	perMap = jer_config_get_int("mp", "rounds_per_map", 0);	/* default in code; never written */

	if (perMap > 0 && gMpRelaunch.rounds >= perMap)
	{
		char line[96], where[24];

		gMpRelaunch.to = MpRotationNext(GameLevel, gBootMpLevel ? 1 : 0, gBootMpArena);
		gMpRelaunch.atMs = now + MP_ROTATE_DELAY_MS;
		if (gMpRelaunch.atMs == 0)
			gMpRelaunch.atMs = 1;
		MpRotWhere(&gMpRelaunch.to, where, sizeof(where));
		snprintf(line, sizeof(line), "%d round%s on this map - next: %s", perMap, perMap == 1 ? "" : "s", where);
		MpHostSay(line);
	}
}

static void MpKickPlayerFlags(int playerId, int flags)
{
	MP_KICK k;
	int conn = MpConnFindByPlayer(playerId);

	if (conn < 0)
		return;

	memset(&k, 0, sizeof(k));
	k.playerId = (uint8_t)playerId;
	k.reserved[0] = (uint8_t)flags;
	MpSendConn(conn, MP_TAG_KICK, MP_FLAG_RELIABLE, &k, sizeof(k));
}

void MpListenSwitch(const MP_ROT_STOP* to, const char* why)
{
	char line[96], where[24];
	int i;

	MpRotWhere(to, where, sizeof(where));
	snprintf(line, sizeof(line), "%s: switching to %s -- everyone reconnects", why, where);
	MpHostSay(line);

	if (gMpCtx != NULL)
		gMpCtx->jer_log(gMpCtx, "[mp] listen host: %s -> city %d shape %d arena %d; kicking peers with REJOIN, relaunching\n",
			why, to->city, to->shape, to->arena);

	for (i = 0; i < MP_MAX_PLAYERS; i++)
		if (gMp.players[i].active && gMp.players[i].id != gMp.localPlayerId)
			MpKickPlayerFlags(gMp.players[i].id, MP_KICK_FLAG_REJOIN);

	gMpRelaunch.to = *to;
	gMpRelaunch.state = 1;
}

int MpRelaunchActive(void)
{
	return gMpRelaunch.state != 0;
}

/* From mp.c's frame hook, every frame. MP_RELAUNCH_END_LEVEL: the caller leaves
 * the level (EndGame). MP_RELAUNCH_BUSY: a relaunch owns the session this frame
 * (skip the "host left the match" teardown). */
int MpRelaunchTick(int inFrontend)
{
	if (gMpRelaunch.state == 1)
	{
		gMpRelaunch.state = 2;
		return inFrontend ? MP_RELAUNCH_BUSY : MP_RELAUNCH_END_LEVEL;
	}

	if (gMpRelaunch.state != 2)
		return MP_RELAUNCH_NONE;

	if (!inFrontend)
		return MP_RELAUNCH_BUSY;

	/* back in the frontend: the same START the host's menu would give, on the
	 * new map, with the listener and the session still up */
	gMpRelaunch.state = 0;
	GameLevel = gMpRelaunch.to.city;
	MpSetMapShape(gMpRelaunch.to.shape, gMpRelaunch.to.arena);
	gMpLaunched = 0;
	gMp.running = 0;

	if (gMpRelaunch.mode >= 0)
	{
		int nextMode = gMpRelaunch.mode;

		gMpRelaunch.mode = -1;
		MpSetSessionGamemode(nextMode);
	}
	if (gMpRelaunch.modeSeconds > 0)
	{
		int nextSec = gMpRelaunch.modeSeconds;

		gMpRelaunch.modeSeconds = -1;
		MpSetSessionModeSeconds(nextSec);
	}

	if (gMpCtx != NULL)
		gMpCtx->jer_log(gMpCtx, "[mp] listen host: relaunching on city %d shape %d arena %d\n",
			GameLevel, gMpRelaunch.to.shape, gMpRelaunch.to.arena);

	if (!MpStartMatch() && gMpCtx != NULL)
		gMpCtx->jer_log(gMpCtx, "[mp] listen host: the relaunch did not start\n");

	return MP_RELAUNCH_BUSY;
}
