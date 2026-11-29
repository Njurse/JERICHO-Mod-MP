/*
 * lobby/mp_lobby_client.c -- the client side of the lobby: kick, welcome, launch, reject, channel, start
 *
 * Part of the lobby (see mp_lobby.c and lobby/mp_lobby_int.h).
 */
#include "lobby/mp_lobby_int.h"

/* MP_TAG_KICK -- the host removed us. Take the SAME clean-leave path a
 * deliberate quit uses (MpLeaveSession sends our LEAVE back, which the host
 * turns into the connection drop), rather than tearing down on our own: that
 * way every machine's roster row and our car leave the world exactly as they
 * do for any other leaver. */
void MpHandleKick(int connIndex, const unsigned char* p, int len)
{
	MP_KICK k;

	(void)connIndex;

	/* Only the HOST kicks, so a KICK is only meaningful on a CLIENT. Acting on one
	 * received as the host (or with no session up) would let a peer remove us. */
	if (gMp.role != MP_ROLE_CLIENT)
		return;

	if (len >= (int)sizeof(MP_KICK))
		memcpy(&k, p, sizeof(k));
	else
		memset(&k, 0, sizeof(k));

	if (gMpCtx != NULL)
		gMpCtx->jer_log(gMpCtx, "[mp] kicked by the host (player %d)\n", (int)k.playerId);

	if (k.reserved[0] & MP_KICK_FLAG_REJOIN)
	{
		MpRejoinArm();
		MpLeaveSession();
		MpReturnToFrontend();
		return;
	}

	if (len >= (int)sizeof(MP_KICK) + MP_KICK_TEXT_LEN)
	{
		char text[MP_KICK_TEXT_LEN];
		int i;

		memcpy(text, p + sizeof(MP_KICK), sizeof(text));
		text[sizeof(text) - 1] = '\0';	/* wire string: never trust it terminated */

		for (i = 0; text[i]; i++)	/* no format/control characters reach the UI */
			if ((unsigned char)text[i] < 32 || text[i] == '%')
				text[i] = ' ';

		if (text[0])
		{
			if (gMpCtx != NULL)
				gMpCtx->jer_log(gMpCtx, "[mp] kick message: %s\n", text);
			jer_error("%s", text);
		}
		else
			jer_error("You were kicked by the host");
	}
	else
		jer_error("You were kicked by the host");

	MpLeaveSession();
	MpReturnToFrontend();
}

void MpHandleWelcome(const unsigned char* p, int len)
{
	MP_WELCOME w;

	/* host -> client only: a host that adopted a peer's welcome would take its own
	 * player id, session rules and map shape from whoever sent it. */
	if (gMp.role != MP_ROLE_CLIENT)
		return;

	if (len < (int)sizeof(MP_WELCOME))
		return;

	memcpy(&w, p, sizeof(w));

	gMp.localPlayerId = w.playerId;
	gMp.modsMatched = w.modsMatched ? 1 : 0;
	gMp.gamemode = w.gamemode;
	MpModeNoteAdopted(gMp.gamemode, "the welcome");
	gMp.city = w.city;
	gMp.timeOfDay = w.timeOfDay;
	gMp.weather = w.weather;
	gMp.seed = w.seed;

	/* THE JOIN IS WHERE THE CORE ORDER IS APPLIED. A client's own modlist may put
	 * optional modules first (or have a core one off); a session needs carhacks,
	 * pedhacks and mp first, in that order. bake is not part of that. Normalise
	 * the file now - the modules already
	 * loaded cannot be reordered in this process, so the next boot is what uses it,
	 * and that is said plainly rather than implied. */
	{
		int moved = jer_manager_normalize_core(jer_root_dir());

		if (gMpCtx != NULL)
		{
			if (moved > 0)
				gMpCtx->jer_log(gMpCtx, "[mp] modlist: core order applied (carhacks, pedhacks, mp first) - restart to use it\n");
			else if (moved < 0)
				gMpCtx->jer_log(gMpCtx, "[mp] modlist: could not write the core order (read-only install?)\n");
		}
	}

	/* Enforce the host's map. Which multiplayer map (arena 0/1), and whether it is
	 * a multiplayer map at all, are LOCAL boot flags -- -mp and -level set them --
	 * so two machines could quietly load different maps and then disagree about
	 * everything standing on them. The host is the authority: its session says
	 * which shape the level is and the client loads that, whatever its own
	 * arguments said. */
	gBootMpLevel = w.mpLevel ? 1 : 0;
	gBootMpArena = (int)(w.arena & MP_SESSION_ARENA_MASK);

	/* The host's session rules (what this match is being played under). The
	 * welcome is the only way a client that joins a match IN PROGRESS ever
	 * learns them - MP_START went out at launch, before it was here. */
	MpRulesAdopt(w.rules, "the host's welcome");
	/* NOT MpSetSubGame(w.subGame): glaunch.c multiplies gSubGameNumber by 440 when it derives the mission number, so pushing the host's raw internal value through it lands on a mission number hundreds out of range -- a level that does not exist, and then a car with no data reaching ComputeCarLightingLevels. That is an access violation, and it was mine. */

	MpAddPlayer(0, "Host", 0);

	/* The host told us which car it drives; without it we guessed from the level
	 * table and showed the host in a different car than the host's own screen. */
	if (w.hostCar != 0xFF)
	{
		MP_PLAYER* host = MpGetPlayer(0);

		if (host != NULL)
			host->car = (int)w.hostCar;
	}

	{
		MP_PLAYER* me = MpAddPlayer(w.playerId, gMp.config.playerName, 1);

		/* MpAddPlayer answers NULL when the player registry is full, so the car
		 * fields must be written only once we know we have a row -- these used to
		 * be written first, which is a dereference of NULL on a full roster. */
		if (me != NULL)
		{
			extern u_char defaultPlayerPalette;

			me->car = gMp.config.car;
			me->carIsSlot = gMp.config.carIsSlot;
			me->carCity = gMp.config.carCity;
			me->palette = defaultPlayerPalette;

			me->carId = 0;		/* our own car is engine slot 0 */
		}
		else if (gMpCtx != NULL)
		{
			gMpCtx->jer_log(gMpCtx,
				"[mp] WELCOME for player %d but the player registry is full\n", w.playerId);
		}
	}

	if (gMpCtx)
		gMpCtx->jer_log(gMpCtx, "[mp] accepted as player %d (matched=%d gamemode=%d city=%d)\n",
			w.playerId, gMp.modsMatched, w.gamemode, w.city);

	/* SAY SO ON SCREEN. modsMatched is the host's comparison of OUR mod manifest against
	 * its own, so it catches exactly the pair we deliberately allow -- a dev build joining
	 * a release build, or simply a different modlist. The protocol and the level are the
	 * same either way and the match goes ahead (the mod-check policy is off by default),
	 * but the two machines do NOT have the same cars and content, and a player who cannot
	 * tell that apart will blame the connection for whatever the mismatch does next. */
	if (!gMp.modsMatched)
		MpNotify("This host is on a different mod set - you can still play, but cars and content may not match");

	MpJoinStateSet(MP_JOIN_READY);	/* the "Connecting..." row goes away */

	/* the session is already up: adopt the host's config and launch so we
	 * load the same level (the LAN browser lists sessions that have started).
	 * "Session up" is not "round LIVE": in a pre-game mode a join during
	 * WAITING / COUNTDOWN / ENDED still goes through car selection and is
	 * counted in the wait. Mid-round placement is armed by MpSessionAdoptLiveJoin
	 * once a JPMK snapshot shows LIVE. Take a Ride has no pre-game, so a join
	 * into a running session is mid-round as before. */
	if (w.running)
	{
		gMp.running = 1;
		gMp.subGame = w.subGame;

		if (MpModeHasPreGame(gMp.gamemode))
		{
			gMp.liveJoin = 0;
			gMpSawPreLive = 0;
			MpSessionAdoptLiveJoin();
			if (gMpCtx != NULL && !gMp.liveJoin)
				gMpCtx->jer_log(gMpCtx,
					"[mp] joined a session already up - pick a car; mid-round placement waits until GO\n");
		}
		else
		{
			/* WE JOINED A MATCH ALREADY IN PROGRESS. That is a different placement
			 * problem from both machines launching together: the level places our car
			 * on its own start, which is where the host came in, and the old
			 * client-side gather would then drop us beside the first peer it heard
			 * from. Mark the join so the gather is skipped and MpPlaceSelfTick owns
			 * the spawn. Cleared by MpSessionReset. */
			gMp.liveJoin = 1;

			if (gMpCtx != NULL)
				gMpCtx->jer_log(gMpCtx, "[mp] live join: not gathering beside a peer - our car will be placed on a clear road\n");

			gMpPlaceSelfTry = 0;
			gMpPlaceSelfFrames = MP_PLACE_SELF_SETTLE;
		}

		/* ...so a peer the pre-welcome roster named no car for is ON FOOT, not in a
		 * lobby: the same rule MpHandleRoster applies once running. Without it the
		 * net spawn seats them in a phantom car at the level start (A1). */
		MpMarkRosterNoCarOnFoot((int)w.playerId);

		/* adopt the host's level so we load the same map, then let the
		 * joining player pick their own vehicle -- the car select's START
		 * launches us into the running game. */
		GameLevel = gMp.city;
		MpSetSubGame(gMp.subGame);

		if (gMp.timeOfDay >= 0)
			wantedTimeOfDay = gMp.timeOfDay;
		if (gMp.weather >= 0)
			wantedWeather = gMp.weather;

		if (gMpCtx)
			gMpCtx->jer_log(gMpCtx, "[mp] joined a session already up - pick a car\n");

		if (gMp.autoSession)
		{
			/* Launched from -join / MP_AUTOSTART: nobody is here to press the
			 * car select's START. Only ASK for the launch from here -- this runs
			 * inside the network poll, and changing game state (SetState) from
			 * inside a hook is re-entrant and took the game down. The launch
			 * itself happens on the next frame. */
			gMp.pendingLaunch = 1;
		}
		else
		{
			MpUiOpenCarSelect();
		}
	}
}

/* Launch the client into the host's level (called from the START claim after
 * the joining player has chosen a car). */
void MpClientLaunch(void)
{
	MpLaunchLocal();
}

void MpHandleReject(const unsigned char* p, int len)
{
	MP_REJECT r;

	/* host -> client only. Received as a host this used to tear the session down
	 * (role -> NONE, join -> FAILED), so one frame from any connected peer could
	 * eject the host to the frontend. */
	if (gMp.role != MP_ROLE_CLIENT)
		return;

	if (len < (int)sizeof(MP_REJECT))
		return;

	memcpy(&r, p, sizeof(r));
	r.text[sizeof(r.text) - 1] = '\0';	/* wire string: never trust it terminated */

	if (gMpCtx)
		gMpCtx->jer_log(gMpCtx, "[mp] join refused: %s (reason %d)\n", r.text, r.reason);

	MpClientDisconnect();
	gMp.role = MP_ROLE_NONE;
	MpJoinStateSet(MP_JOIN_FAILED);	/* the UI shows the refusal, not "Connecting..." */

	/* ...and SAY why: a refused join used to drop back to the menu without a word. */
	if (r.reason == MP_REJECT_PASSWORD)
		jer_error("%s - enter it under Join Game > Manual Connect > Password", r.text);
	else
		jer_error("Join refused: %s", r.text[0] ? r.text : "the server said no");
}

/* The addon net bridge: deliver an inbound MP_CHANNEL to modules (and, on the
 * host, relay a client's payload to the other clients). */
void MpHandleChannel(int connIndex, const unsigned char* p, int len)
{
	MP_CHANNEL h;
	int peer;

	if (len < (int)sizeof(MP_CHANNEL))
		return;

	memcpy(&h, p, sizeof(h));
	h.name[sizeof(h.name) - 1] = '\0';	/* wire string: never trust it terminated */

	if (len < (int)(sizeof(MP_CHANNEL) + (size_t)h.len))
		return;

	/* WHO SENT IT. On the host the connection is the authority: a client cannot claim
	 * another player's id. On a CLIENT every inbound channel frame arrived over the
	 * one link to the host/server, so the connection says nothing about the original
	 * sender - the relayed header's fromPlayer is the only copy, and dropping it made
	 * every peer's addon message look like player 0's. Carhacks then rejected its own
	 * peers' car picks (peer < 1) on every dedicated-server client. */
	peer = MpIsHost() ? MpConnPlayerId(connIndex) : (int)h.fromPlayer;

	if (peer < 0 || peer >= MP_MAX_PLAYERS)
	{
		if (gMpCtx != NULL)
			gMpCtx->jer_log(gMpCtx,
				"[mp] channel: dropped '%s' (%d bytes) with invalid sender id %d\n",
				h.name, (int)h.len, peer);

		return;
	}

	/* A peer picks BOTH the channel name and the payload, so the bridge vets them
	 * before anything is relayed or delivered: a name this machine never
	 * registered has no handler waiting for it, and a payload bigger than
	 * jer_net_send's own ceiling is not something a sender could have produced.
	 * Dropped here rather than in the module, because a module can only defend
	 * itself against names it expected to hear. */
	if (!MpBridgeAccept(h.name, (int)h.len))
	{
		if (gMpCtx != NULL)
			gMpCtx->jer_log(gMpCtx,
				"[mp] channel: dropped '%s' (%d bytes) from player %d\n",
				h.name, (int)h.len, peer);

		return;
	}

	if (MpIsHost())
	{
		/* relay exactly the message -- not whatever the sender appended after it --
		 * and STAMP the sender the connection proved. A relayed frame is re-received
		 * by clients through the host, where fromPlayer is the only record of who
		 * sent it; trusting the sender's own byte there would also let one client
		 * impersonate another in the addon bridge. */
		unsigned char relay[sizeof(MP_CHANNEL) + MP_CHANNEL_MAX_PAYLOAD];
		MP_CHANNEL out = h;
		int total = (int)(sizeof(MP_CHANNEL) + (size_t)h.len);

		out.fromPlayer = (uint8_t)peer;

		memcpy(relay, &out, sizeof(out));

		if (h.len > 0)
			memcpy(relay + sizeof(out), p + sizeof(MP_CHANNEL), (size_t)h.len);

		MpHostBroadcast(MP_TAG_CHANNEL, h.reliable ? MP_FLAG_RELIABLE : 0, relay, total);
	}

	MpBridgeDeliver(h.name, peer, p + sizeof(MP_CHANNEL), (int)h.len);
}

void MpHandleStart(const unsigned char* p, int len)
{
	/* host -> client only. A START received as a host is a peer choosing to launch
	 * (or relaunch) THIS machine's level, with a city, weather and rules of its
	 * choosing -- so it is dropped before even the auto-session effect below. */
	if (gMp.role != MP_ROLE_CLIENT)
		return;

	/* An auto session launches itself here too: the usual case is that the host
	 * was already waiting in its lobby, so it starts the match AFTER we join and
	 * no welcome-time launch ever happened. Nothing here is re-entrant -- this
	 * runs from the poll, so the launch is deferred like the other one. */
	if (gMp.autoSession && !gMp.running)
		gMp.pendingLaunch = 1;
	/* the host is launching: it will be silent for the load */
	MpMarkBusy(MP_BUSY_LAUNCH_MS);

	MP_START st;

	if (len < (int)sizeof(MP_START))
		return;

	memcpy(&st, p, sizeof(st));

	/* A dedicated server (its roster names no host row) that welcomed us as a
	 * LOBBY ("live": false) starts a level whose players may already be on foot:
	 * mark them as the live-join welcome does. Not for a game host's lobby: nobody
	 * is on foot there, yet its roster says 0xff for every player (no level yet). */
	if (!gMp.running)
	{
		int k, hostRow = 0;

		for (k = 0; k < MP_MAX_PLAYERS; k++)
			if (MpGetPlayer(k) != NULL && MpGetPlayer(k)->isHost)
				hostRow = 1;

		if (!hostRow)
			MpMarkRosterNoCarOnFoot(gMp.localPlayerId);
	}

	gMp.gamemode = st.session.gamemode;
	MpModeNoteAdopted(gMp.gamemode, "the start");
	gMp.city = st.session.city;
	gMp.timeOfDay = st.session.timeOfDay;
	gMp.weather = st.session.weather;
	gMp.seed = st.session.seed;
	gMp.running = 1;

	/* Adopt the host's map SHAPE before the launch below, or this machine loads
	 * whatever its own -mp said - the exact drift the host-as-authority rule
	 * exists to prevent. MpLaunchLocal derives gSubGameNumber from these. */
	gBootMpLevel = st.session.spare & 1;
	gBootMpArena = (st.session.spare >> MP_SESSION_ARENA_SHIFT) & MP_SESSION_ARENA_MASK;

	/* The host's session rules, in spare's free bits beside the shape (bit 0 is
	 * the shape, so they are shifted up by one). Adopted BEFORE the level loads
	 * below, so the first frame of the match is already under them. */
	MpRulesAdopt((uint32_t)((st.session.spare >> 1) & 0xff), "the host's launch");

	if (gMpCtx)
		gMpCtx->jer_log(gMpCtx, "[mp] host started: mode %d city %d time %d weather %d\n",
			gMp.gamemode, gMp.city, gMp.timeOfDay, gMp.weather);

	/* A HUMAN JOINER PICKS THEIR CAR HERE.
	 *
	 * Joining a host that has not started yet is the ordinary LAN case: the client
	 * waits in the lobby, the host presses Start, and this is the moment the
	 * session becomes real. It used to launch straight into the level, so the
	 * joiner drove whatever mp.ini said and never saw the stock car select --
	 * while a joiner arriving at an ALREADY RUNNING match did see it, because
	 * MpHandleWelcome opens it there. One session, two different answers to
	 * "which car am I driving".
	 *
	 * The car select's Select is the START this module claims (mp.c), and that
	 * claim launches us through MpClientLaunch, so everything adopted above is
	 * exactly what it reads. The LEVEL is named first because the screen lists a
	 * city's cars: the same ordering the live-match join uses.
	 *
	 * An AUTO session (-join / MP_AUTOSTART) has nobody to press anything, so it
	 * still launches on the spot -- that is every headless rig. */
	if (!gMp.autoSession)
	{
		GameLevel = gMp.city;

		if (gMp.timeOfDay >= 0)
			wantedTimeOfDay = gMp.timeOfDay;
		if (gMp.weather >= 0)
			wantedWeather = gMp.weather;

		if (gMpCtx)
			gMpCtx->jer_log(gMpCtx, "[mp] host started - pick a car\n");

		MpUiOpenCarSelect();
		return;
	}

	MpLaunchLocal();
}

void MpHeartbeatTick(void)
{
	static unsigned long lastMs;
	const char* s = gHeartbeatStr;
	unsigned long now;
	int secs;

	if (s == NULL || gMpCtx == NULL)
		return;

	secs = atoi(s);

	if (secs <= 0)
		return;

	now = MpNowMs();

	if (lastMs != 0 && (now - lastMs) < (unsigned long)(secs * 1000))
		return;

	lastMs = now;

	gMpCtx->jer_log(gMpCtx, "[mp] heartbeat: frame %lu running %d role %d\n",
		gMp.frame, gMp.running, gMp.role);
}
