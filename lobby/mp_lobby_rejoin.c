/*
 * lobby/mp_lobby_rejoin.c -- rejoin after a server switch, and the join/leave lines
 *
 * Part of the lobby (see mp_lobby.c and lobby/mp_lobby_int.h).
 */
#include "lobby/mp_lobby_int.h"

static void MpRejoinQuietArm(void);
static int MpRejoinQuietTake(const char* name);
static int MpJoinLeaveQuiet(void);
static int MpLeftLinesQuiet(void);
static void MpLeftLinesTick(void);
static void MpRejoinEnd(void);
void MpRejoinArm(void);

static struct
{
	int active;		/* waiting to (re)try the join */
	int settling;		/* joined: waiting for the level to put the car back */
	int joining;		/* inside our own MpBeginJoinAsync (not a cancel) */
	int prevAuto;		/* gMp.autoSession before we forced it */
	char host[64];
	int port;
	unsigned long nextMs, deadlineMs;
	int carCity, carModel;	/* -1 model = nothing to restore */
} gMpRejoin;

static struct
{
	char name[MP_MAX_PLAYERS][MP_NAME_MAX];
	int  count;
	unsigned long untilMs;
} gMpRejoinQuiet;

static unsigned long gMpLeaveSoundDueMs;	/* 0 = no leave sound pending */

/* "<name> left" waits like the leave sound, so a city change's kick-by-kick
 * cancels it; the players come back silently. (mp 0.23.4) */
static struct
{
	char name[MP_MAX_PLAYERS][MP_NAME_MAX];
	unsigned long dueMs[MP_MAX_PLAYERS];
	int count;
} gMpLeftLines;
int MpRejoinActive(void)
{
	return gMpRejoin.active;
}

static void MpRejoinQuietArm(void)
{
	int i;

	memset(&gMpRejoinQuiet, 0, sizeof(gMpRejoinQuiet));

	for (i = 0; i < MP_MAX_PLAYERS; i++)
	{
		const MP_PLAYER* pl = &gMp.players[i];

		if (!pl->active || pl->isLocal || pl->name[0] == '\0')
			continue;

		snprintf(gMpRejoinQuiet.name[gMpRejoinQuiet.count], MP_NAME_MAX, "%s", pl->name);
		gMpRejoinQuiet.count++;
	}

	gMpRejoinQuiet.untilMs = MpNowMs() + MP_REJOIN_QUIET_MS;
	gMpLeaveSoundDueMs = 0;	/* the leaves this kick is part of */
	gMpLeftLines.count = 0;	/* ...and their "left" lines */
}

/* 1 = `name` was in the match before the city change and this is its return:
 * the entry is used up, so a real leave and join later still sound. */
static int MpRejoinQuietTake(const char* name)
{
	int i;

	if (gMpRejoinQuiet.count <= 0)
		return 0;

	if ((long)(MpNowMs() - gMpRejoinQuiet.untilMs) >= 0)
	{
		gMpRejoinQuiet.count = 0;
		return 0;
	}

	for (i = 0; i < gMpRejoinQuiet.count; i++)
	{
		if (strcmp(gMpRejoinQuiet.name[i], name) != 0)
			continue;

		gMpRejoinQuiet.count--;
		if (i != gMpRejoinQuiet.count)
			memcpy(gMpRejoinQuiet.name[i], gMpRejoinQuiet.name[gMpRejoinQuiet.count], MP_NAME_MAX);
		return 1;
	}

	return 0;
}

static int MpJoinLeaveQuiet(void)
{
	return !gMp.config.joinLeaveSounds || !gMp.running || gMp.leaving ||
		gMpRejoin.active || gMpRejoin.settling;
}

void MpJoinLeaveNote(int joined, const char* name)
{
	if (name == NULL)
		name = "";

	if (joined)
	{
		/* used up even when quiet for another reason: it was this return */
		int back = MpRejoinQuietTake(name);

		if (MpJoinLeaveQuiet())
			return;

		if (back)
		{
			if (gMpCtx != NULL)
				gMpCtx->jer_log(gMpCtx, "[mp] '%s' is back after the city change - no join sound\n", name);
			return;
		}

		if (jer_sound_menu_play(JER_MENU_SFX_ACCEPT) < 0 && gMpCtx != NULL)
			gMpCtx->jer_log(gMpCtx, "[mp] join sound for '%s' not played (menu samples not resident or no voice)\n", name);
		return;
	}

	if (MpJoinLeaveQuiet())
		return;

	gMpLeaveSoundDueMs = MpNowMs() + MP_JOINLEAVE_LEAVE_DELAY_MS;
	if (gMpLeaveSoundDueMs == 0)
		gMpLeaveSoundDueMs = 1;
}

static int MpLeftLinesQuiet(void)
{
	return gMp.leaving || gMpRejoin.active || gMpRejoin.settling;
}

/* One "<name> left" per leaver. A dedicated server's client prints none: the
 * server's announce plugin says it in chat (and stays quiet for a city change's
 * rejoin kick) -- the second copy was the duplicate. A game host and its clients
 * print it after MP_JOINLEAVE_LEAVE_DELAY_MS, unless a rejoin kick lands first. */
void MpJoinLeaveLeftLine(const char* name)
{
	int k, hostRow = 0;

	if (name == NULL || name[0] == '\0')
		return;

	if (gMp.role == MP_ROLE_CLIENT)
	{
		for (k = 0; k < MP_MAX_PLAYERS; k++)
			if (MpGetPlayer(k) != NULL && MpGetPlayer(k)->isHost)
				hostRow = 1;

		if (!hostRow)
			return;	/* a dedicated server announces it */
	}

	if (!gMp.running)
	{
		MpConsoleLine("%s left", name);
		return;
	}

	if (MpLeftLinesQuiet() || gMpLeftLines.count >= MP_MAX_PLAYERS)
		return;

	snprintf(gMpLeftLines.name[gMpLeftLines.count], MP_NAME_MAX, "%s", name);
	gMpLeftLines.dueMs[gMpLeftLines.count] = MpNowMs() + MP_JOINLEAVE_LEAVE_DELAY_MS;
	gMpLeftLines.count++;
}

static void MpLeftLinesTick(void)
{
	int i = 0;

	if (gMpLeftLines.count == 0)
		return;

	if (MpLeftLinesQuiet())
	{
		gMpLeftLines.count = 0;
		return;
	}

	while (i < gMpLeftLines.count)
	{
		if ((long)(MpNowMs() - gMpLeftLines.dueMs[i]) < 0)
		{
			i++;
			continue;
		}

		MpConsoleLine("%s left", gMpLeftLines.name[i]);
		gMpLeftLines.count--;
		if (i != gMpLeftLines.count)
		{
			memcpy(gMpLeftLines.name[i], gMpLeftLines.name[gMpLeftLines.count], MP_NAME_MAX);
			gMpLeftLines.dueMs[i] = gMpLeftLines.dueMs[gMpLeftLines.count];
		}
	}
}

void MpJoinLeaveTick(void)
{
	MpLeftLinesTick();

	if (gMpLeaveSoundDueMs == 0)
		return;

	if (MpJoinLeaveQuiet())
	{
		gMpLeaveSoundDueMs = 0;
		return;
	}

	if ((long)(MpNowMs() - gMpLeaveSoundDueMs) < 0)
		return;

	gMpLeaveSoundDueMs = 0;

	if (jer_sound_menu_play(JER_MENU_SFX_BACK) < 0 && gMpCtx != NULL)
		gMpCtx->jer_log(gMpCtx, "[mp] leave sound not played (menu samples not resident or no voice)\n");
}

static void MpRejoinEnd(void)
{
	if (gMpRejoin.active || gMpRejoin.settling)
		gMp.autoSession = gMpRejoin.prevAuto;

	gMpRejoin.active = 0;
	gMpRejoin.settling = 0;
	gMpRejoin.carModel = -1;
}

void MpRejoinCancel(const char* why)
{
	if (gMpRejoin.joining || (!gMpRejoin.active && !gMpRejoin.settling))
		return;

	if (gMpCtx != NULL)
		gMpCtx->jer_log(gMpCtx, "[mp] rejoin cancelled: %s\n", why ? why : "?");

	/* Esc while a connect is in flight: drop it, as a refused join would. */
	if (gMpRejoin.active && gMp.role == MP_ROLE_CLIENT && !gMp.running)
	{
		MpClientDisconnect();
		gMp.role = MP_ROLE_NONE;
		MpJoinStateSet(MP_JOIN_IDLE);
	}

	MpRejoinEnd();
	MpRolePicksForget("the city-change rejoin was cancelled");
}

static void MpRejoinArm(void)
{
	MP_PLAYER* me = MpLocalPlayer();
	const char* host = MpJoinTarget();

	memset(&gMpRejoin, 0, sizeof(gMpRejoin));
	gMpRejoin.carModel = -1;

	if (host == NULL || host[0] == '\0')
	{
		jer_error("The server is changing city - please rejoin");
		return;
	}

	snprintf(gMpRejoin.host, sizeof(gMpRejoin.host), "%s", host);
	gMpRejoin.port = MpJoinTargetPort();

	/* Our car as Change car names it: an ABSOLUTE city (a -1 "session city"
	 * would mean the NEW city after the switch) plus the model. */
	if (me != NULL && me->car >= 0 && !me->carIsSlot)
	{
		gMpRejoin.carCity = (me->carCity < 0) ? gMp.city : me->carCity;
		gMpRejoin.carModel = me->car;
	}
	else if (me != NULL && me->carIsSlot && me->carId >= 0 && me->carId < MAX_CARS)
	{
		/* A car-select SLOT (the usual pick) is per city, so it would name a
		 * different car in the new one: remember the model on the road instead.
		 * A slot is always the session city's own car. */
		gMpRejoin.carCity = gMp.city;
		gMpRejoin.carModel = car_data[me->carId].ap.model;
	}

	MpRejoinQuietArm();	/* the players coming back after this change stay quiet */

	gMpRejoin.prevAuto = gMp.autoSession;
	gMpRejoin.nextMs = MpNowMs() + MP_REJOIN_FIRST_MS;
	gMpRejoin.deadlineMs = gMpRejoin.nextMs + MP_REJOIN_WINDOW_MS;
	gMpRejoin.active = 1;

	if (gMpCtx != NULL)
		gMpCtx->jer_log(gMpCtx, "[mp] server changing city: rejoining %s:%d (car city %d model %d)\n",
			gMpRejoin.host, gMpRejoin.port, gMpRejoin.carCity, gMpRejoin.carModel);

	jer_error("Server changing city - reconnecting... (Esc cancels)");
}

void MpRejoinTick(void)
{
	unsigned long now;

	if (gMpRejoin.settling)
	{
		MP_PLAYER* me;

		if (gMp.role != MP_ROLE_CLIENT)
		{
			MpRejoinEnd();	/* the session went away before the level came up */
			return;
		}

		me = MpLocalPlayer();

		if (!gMp.running || me == NULL || me->carId < 0)
			return;

		/* A role-car mode: the picks were kept across the switch (ROLE CARS), so the
		 * car is the one of this player's role, not whatever was on the road. */
		if (MpModeRoleSlotCount(gMp.gamemode) > 0)
		{
			if (gMpCtx != NULL)
				gMpCtx->jer_log(gMpCtx, "[mp] rejoin: role cars kept - into this round's role car\n");

			MpRoleCarApply();
			MpRejoinEnd();
			return;
		}

		if (gMpRejoin.carModel >= 0)
		{
			int city = gMpRejoin.carCity, model = gMpRejoin.carModel;

			if (gMpCtx != NULL)
				gMpCtx->jer_log(gMpCtx, "[mp] rejoin: restoring car %s model %d\n",
					MpCarCityName(city), model);

			/* A refusal is logged by Change car itself and leaves the default car. */
			if (!MpChangeCar(city, model) && gMpCtx != NULL)
				gMpCtx->jer_log(gMpCtx, "[mp] rejoin: car not restored now (%s) - default car kept unless the retry lands\n",
					MpChangeCarRefusal(city, model));
		}

		MpRejoinEnd();
		return;
	}

	if (!gMpRejoin.active)
		return;

	now = MpNowMs();

	if (gMp.role == MP_ROLE_CLIENT)
	{
		if (MpJoinState() == MP_JOIN_READY)
		{
			gMpRejoin.active = 0;
			gMpRejoin.settling = 1;
		}
		return;	/* a connect is in flight */
	}

	if (gMp.role != MP_ROLE_NONE || (long)(now - gMpRejoin.nextMs) < 0)
		return;

	if ((long)(now - gMpRejoin.deadlineMs) >= 0)
	{
		jer_error("Could not reconnect to %s:%d", gMpRejoin.host, gMpRejoin.port);
		MpRejoinEnd();
		MpRolePicksForget("the city-change rejoin gave up");
		return;
	}

	gMpRejoin.nextMs = now + MP_REJOIN_EVERY_MS;
	gMp.autoSession = 1;	/* no menus: launch into the new city on WELCOME */
	gMpRejoin.joining = 1;
	MpBeginJoinAsync(gMpRejoin.host, gMpRejoin.port);
	gMpRejoin.joining = 0;
}
