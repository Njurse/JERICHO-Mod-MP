/*
 * lobby/mp_lobby_roster.c -- stats and the roster: what the host sends, what a peer adopts
 *
 * Part of the lobby (see mp_lobby.c and lobby/mp_lobby_int.h).
 */
#include "lobby/mp_lobby_int.h"

/* Every player's link to us, for everyone's scoreboard (MP_TAG_STATS). Host only;
 * the same numbers the host's own scoreboard draws from MpPeerStats. */
void MpHostSendStats(void)
{
	unsigned char buf[sizeof(MP_STATS) + MP_MAX_PLAYERS * sizeof(MP_STATS_ENTRY)];
	MP_STATS h;
	int id, n = 0;

	if (!MpIsHost())
		return;

	for (id = 1; id < MP_MAX_PLAYERS; id++)
	{
		MP_PEER_STATS st;
		MP_STATS_ENTRY e;

		if (!MpPeerStats(id, &st) || st.linkMs == 0)
			continue;

		memset(&e, 0, sizeof(e));
		e.playerId = (uint8_t)id;
		e.lossPct = (uint8_t)(st.lossPct < 0 ? 0 : (st.lossPct > 100 ? 100 : st.lossPct));
		e.pingMs = (uint16_t)(st.pingMs > 0xFFFF ? 0xFFFF : st.pingMs);
		e.rxBps = (uint32_t)(st.rxBytes * 1000UL / st.linkMs);
		e.txBps = (uint32_t)(st.txBytes * 1000UL / st.linkMs);
		memcpy(buf + sizeof(h) + n * sizeof(e), &e, sizeof(e));
		n++;
	}

	if (n == 0)
		return;

	memset(&h, 0, sizeof(h));
	h.count = (uint8_t)n;
	memcpy(buf, &h, sizeof(h));
	MpHostBroadcast(MP_TAG_STATS, 0, buf, (int)(sizeof(h) + n * sizeof(MP_STATS_ENTRY)));
}

/* The host's report of everyone's link. A client keeps it per player for the
 * scoreboard; the host measures its own and ignores this. */
void MpHandleStats(const unsigned char* p, int len)
{
	MP_STATS h;
	int i, n;

	if (MpIsHost() || len < (int)sizeof(MP_STATS))
		return;

	memcpy(&h, p, sizeof(h));
	n = h.count > MP_MAX_PLAYERS ? MP_MAX_PLAYERS : h.count;

	if (len < (int)(sizeof(MP_STATS) + (size_t)n * sizeof(MP_STATS_ENTRY)))
		return;

	for (i = 0; i < n; i++)
	{
		MP_STATS_ENTRY e;
		MP_PLAYER* pl;

		memcpy(&e, p + sizeof(MP_STATS) + i * sizeof(e), sizeof(e));
		pl = MpGetPlayer(e.playerId);

		if (pl == NULL || pl->isLocal)
			continue;

		pl->netRxBps = e.rxBps;
		pl->netTxBps = e.txBps;
		pl->netLoss = e.lossPct;
		pl->netLastMs = MpNowMs();

		if (e.pingMs != 0)
			pl->pingMs = e.pingMs;
	}
}

void MpHostSendRoster(void)
{
	MP_ROSTER r;
	int id, len;

	if (!MpIsHost())
		return;

	memset(&r, 0, sizeof(r));

	for (id = 0; id < MP_MAX_PLAYERS; id++)
	{
		MP_PLAYER* p = MpGetPlayer(id);
		MP_ROSTER_ENTRY* e;

		if (p == NULL)
			continue;

		e = &r.entries[r.count++];
		e->id = (uint8_t)id;
		e->flags = (uint8_t)(id == 0 ? MP_ROSTER_FLAG_HOST : 0);
		e->carId = 0xff;
		e->model = 0xff;
		e->modelCity = MP_CAR_CITY_SESSION;
		e->palette = (uint16_t)p->palette;
		/* Identity, not appearance: a late joiner needs the character BEFORE the
		 * first pose, and a player in a car is not sending poses at all. Use the
		 * config for ourselves (the registry row is fed from the wire). Send the
		 * OWNER'S CHOICE, not this host's effective view: a peer that has the
		 * Havana data can draw Jericho even when this machine cannot. */
		{
			int choice = p->isLocal ? gMp.config.pedModel : p->pedModel;
			e->pedModel = (uint8_t)MpPedModelFromWire(choice);
		}

		/* Whether THIS host has a car for that player yet -- the same gate the
		 * spawn uses, and the only way a third machine can tell "their pick has
		 * landed" (it never sees the pick message, which goes to the host). */
		if (MpPlayerCarReady(p))
			e->flags |= MP_ROSTER_FLAG_CAR_READY;

		/* the car this player drives, resolved here on the host -- so a joiner
		 * knows everyone's car before anything is spawned. An explicit pick keeps
		 * its own city (a cross-city car); a player who chose nothing gets the
		 * model every machine assigns them, which is always the session's city.
		 * The spawn overrides this with the model actually loaded. */
		{
			int m = MpPlayerCarModel(p->car, p->carIsSlot);
			int c = MpPlayerCarCity(p->carCity, p->carIsSlot);

			if (m < 0)
			{
				m = MpAssignedCarModel(id);
				c = MpAssignedCarCity();
			}

			if (m >= 0 && m <= 0xff)
			{
				e->model = (uint8_t)m;
				e->modelCity = (uint8_t)c;
			}
		}

		/* ON FOOT: name no car, whatever the player owns. The roster is only
		 * refreshed every 120 frames, so a peer that seats a player from it
		 * cannot tell "has a car" from "is driving it"; the model field is where
		 * that is said, and 0xff is the same "no car" the carstate uses. Doing
		 * this is what stops a peer re-spawning a car for a player who has got
		 * out (see MP_PLAYER.onFoot). */
		if (p->carId < 0)
			e->model = 0xff;

		/* THE CAR THIS PLAYER WALKED AWAY FROM. A late joiner that missed the
		 * get-out has no local body for it; the roster is its snapshot, so name
		 * the abandoned car here (the pose still rides the carstate's
		 * MP_CARSTATE_LEFT_CAR row every frame). 0xff = none. Only while the body
		 * is still parked by us -- a commandeered car is a player car now, not
		 * ours to describe. */
		e->leftModel = 0xff;
		e->leftModelCity = MP_CAR_CITY_SESSION;
		if (p->carId < 0 && p->leftCarSlot1 > 0)
		{
			int left = p->leftCarSlot1 - 1;

			if (left >= 0 && left < MAX_CARS &&
				car_data[left].controlType == CONTROL_TYPE_CIV_AI &&
				car_data[left].ai.padid == &gMpQuietPad &&
				car_data[left].ap.model >= 0 &&
				car_data[left].ap.model < MAX_CAR_RESIDENT_MODELS &&
				residentCarModels[car_data[left].ap.model] >= 0)
			{
				int src = GetCarModelSourceCity(car_data[left].ap.model);

				e->leftModel = (uint8_t)residentCarModels[car_data[left].ap.model];
				e->leftModelCity = MpCityToWire(src);
			}
		}

		e->ping = (uint16_t)(id == 0 ? 0 : MpPingForPlayer(id));
		snprintf(e->name, sizeof(e->name), "%s", p->name);

		if (p->carId >= 0 && p->carId < MAX_CARS)
		{
			CAR_DATA* cp = &car_data[p->carId];

			e->carId = (uint8_t)p->carId;

			/* on foot: nobody is driving that car any more. Otherwise describe it
			 * the same way the carstate does -- a model NUMBER + its city, never
			 * our resident slot index (which means a different car elsewhere). */
			if (cp->controlType == CONTROL_TYPE_NONE ||
				cp->ap.model < 0 || cp->ap.model >= MAX_CAR_RESIDENT_MODELS ||
				residentCarModels[cp->ap.model] < 0)
			{
				e->model = 0xff;
			}
			else
			{
				int src = GetCarModelSourceCity(cp->ap.model);

				e->model = (uint8_t)residentCarModels[cp->ap.model];
				e->modelCity = MpCityToWire(src);
			}
		}
	}

	len = (int)(sizeof(MP_ROSTER) - (size_t)(MP_MAX_PLAYERS - r.count) * sizeof(MP_ROSTER_ENTRY));
	MpHostBroadcast(MP_TAG_ROSTER, 0, &r, len);
}

/* The pool-checked vehicle for one remote player: an explicit -mpcar pick if
 * there is one, else the model EVERY machine independently assigns this player id
 * (MpAssignedCarModel) -- never the local player's model, which is what made two
 * machines simulate different cars for the same player. Writes the start record's
 * model and palette (never wantedCar: see the note at the end).
 * Returns the model chosen.
 *
 * Shared by the level-init spawn (MpOnNetSpawn) and the late-joiner spawn: they
 * carried two copies of this and had already drifted apart once. */
int MpSetStartCar(int slot, MP_PLAYER* p)
{
	int cid = MpPlayerCarModel(p->car, p->carIsSlot);
	int chosen = (p->carConfirmed || p->id == 0);	/* the host is the authority for its own car */

	if (cid < 0)
		cid = MpAssignedCarModel(p->id);

	/* A GUESS IS NOT A CHOICE, and a guess must never beat the level.
	 *
	 * When this player has not chosen yet, cid came from MpAssignedCarModel and is a
	 * position in the SESSION, not a claim about this level: player 1 -> model 1, which
	 * VEGAS has and CHICAGO does not. Writing that into the start record does not stay
	 * a number - the engine's own guard swaps it for resident slot 0
	 * ("car model 1 has no data in this level"), or silently hands the player the level's
	 * own car of that number, which is exactly "it only did chicago 2 (domestic)".
	 *
	 * A CHOICE is left alone whatever the level holds: carhacks is responsible for
	 * holding a picked car, that is the import/hotload path. */
	if (!chosen && !JerCarSlotUsable(cid))
	{
		if (gMpCtx != NULL)
			gMpCtx->jer_log(gMpCtx,
				"[mp] player %d has not chosen a car and the session's model %d is not in this level - leaving the level's own car\n",
				p->id, cid);

		cid = -1;		/* the record keeps its own start car */
	}

	if (cid >= 0)
	{
		PlayerStartInfo[slot]->model = (u_char)cid;
		PlayerStartInfo[slot]->palette = (u_char)(p->palette >= 0 ? p->palette : 0);
	}

	/* NOT wantedCar. wantedCar[0..1] are the engine's two LOCAL split-screen players,
	 * and its level pass (SetupResidentModels, mission.c) does more than copy the
	 * number into the start record: a model > 5 is written into the level's ONE
	 * special resident slot, and a model the level does not list overwrites a
	 * civilian slot. NET_SPAWN fires before LoadMission, so a REMOTE player's pick
	 * landing in wantedCar[1] used to evict the special slot on this machine -- the
	 * local player's own special pick (or the level's special, which other players
	 * resolve to) was replaced by the remote car's model, the local car resolved to
	 * nothing and InitPlayer fell back to resident slot 0: the wrong car. Which
	 * remote player sat in engine slot 1 depended on who had picked when the level
	 * loaded, which is why it was intermittent; a special the level does not hold
	 * (Chicago 12) hit it every time it was involved. The start record above already
	 * carries the remote model, and a car the level does not hold is carhacks'
	 * import (and MpAdoptRemoteCar's re-model), never the special slot. */

	return (cid >= 0) ? cid : (int)PlayerStartInfo[slot]->model;
}

/* Is this player's vehicle ready to be built?
 *
 * Only a player who has CHOSEN a car gets one, so that a joiner's vehicle does not
 * appear on every screen while they are still in the car select. The HOST is the
 * exception, and must be: it is the authority for its own car, it never sends the
 * pick message (only clients do), so gating it would mean a client never builds
 * the host's car at all - "the client can't see the host". Player 0 is always the
 * host. */
int MpPlayerCarReady(const MP_PLAYER* p)
{
	return p->carConfirmed || p->id == 0;
}

void MpHandleRoster(const unsigned char* p, int len)
{
	const int fixed = (int)(sizeof(MP_ROSTER) - MP_MAX_PLAYERS * sizeof(MP_ROSTER_ENTRY));
	MP_ROSTER r;
	int n, i;

	/* A roster is the HOST's view of the match and nobody else's. Accepted only by
	 * a client: a host that took one from a peer would adopt whatever the peer
	 * wrote -- names, ids, and who is flagged as host. */
	if (gMp.role != MP_ROLE_CLIENT)
		return;

	if (len < fixed || ((len - fixed) % (int)sizeof(MP_ROSTER_ENTRY)) != 0)
		return;

	n = (len - fixed) / (int)sizeof(MP_ROSTER_ENTRY);
	if (n > MP_MAX_PLAYERS)
		n = MP_MAX_PLAYERS;

	memset(&r, 0, sizeof(r));
	memcpy(&r, p, (size_t)fixed + (size_t)n * sizeof(MP_ROSTER_ENTRY));

	/* Adopt the players we did not know about. Their CAR SLOT is deliberately
	 * NOT taken from here: carId is a local slot and the host's numbering means
	 * nothing on this machine. We assign our own in the spawn, walking player
	 * ids in this same order so both sides agree on who is who. */
	for (i = 0; i < n; i++)
	{
		MP_ROSTER_ENTRY* e = &r.entries[i];
		MP_PLAYER* pl;

		e->name[sizeof(e->name) - 1] = '\0';	/* wire string: never trust it terminated */
		pl = MpGetPlayer(e->id);

		if (pl == NULL)
			pl = MpAddPlayer(e->id, e->name, e->id == gMp.localPlayerId);

		if (pl == NULL)
			continue;

		if (e->name[0] != 0)
			snprintf(pl->name, sizeof(pl->name), "%s", e->name);

		pl->isHost = (e->flags & MP_ROSTER_FLAG_HOST) ? 1 : 0;

		/* isLocal is only knowable once we have been welcomed: the roster is sent
		 * BEFORE the welcome (deliberately -- a live joiner must know who else is
		 * in the match before it spawns cars), so at that moment localPlayerId is
		 * still -1 and every row would be marked as someone else. Mark it only
		 * when it is known, and re-mark on every roster so it stays right. */
		if (gMp.localPlayerId >= 0)
			pl->isLocal = (e->id == gMp.localPlayerId) ? 1 : 0;
		pl->pingMs = (int)e->ping;

		/* Adopt this player's CAR too. Without this a third client kept the
		 * level-table fallback for everyone and showed the wrong vehicles. The host
		 * resolved the model (whole roster, session city), so it is a model here. */
		if (!pl->isLocal && e->model != 0xff)
		{
			pl->car = (int)e->model;
			pl->carIsSlot = 0;
			pl->carCity = MpCityFromWire(e->modelCity);
		}

		/* ON FOOT, from the roster: the host names no car (0xff) for a player who
		 * is standing next to theirs. Mark it HERE, from the deterministic late-join
		 * snapshot, instead of waiting for the carstate that says the same thing --
		 * otherwise the spawn request below fires for a player who must never be
		 * re-seated, and only the joinedPose guard (a live-joiner-only fact) stops
		 * it. The carstate keeps its authority: a later real body clears onFoot. */
		if (!pl->isLocal && e->model == 0xff && gMp.running)
			pl->onFoot = 1;

		/* A late joiner's roster arrives before it is running (pre-welcome), when
		 * 0xff alone cannot tell on foot from "lobby, no car yet". Remember it; the
		 * welcome says which (MpHandleWelcome), whether or not a left car is named. */
		pl->rosterNoCar = (e->model == 0xff);

		/* The roster also names the car they left, when they left one. The body
		 * itself is materialized from the carstate (whose pose a roster cannot
		 * carry); this log just makes the snapshot verifiable. Throttled because
		 * the roster repeats every 120 frames. */
		if (!pl->isLocal && e->model == 0xff && e->leftModel != 0xff)
		{
			static unsigned long lastLeftLogMs;

			if (gMpCtx != NULL && (MpNowMs() - lastLeftLogMs) > 2000)
			{
				lastLeftLogMs = MpNowMs();
				gMpCtx->jer_log(gMpCtx,
					"[mp] roster: player %d left model %d (city %d) parked\n",
					pl->id, (int)e->leftModel, (int)e->leftModelCity);
			}
		}

		pl->palette = (int)e->palette;
		/* The roster is the late-join snapshot: it names the character the owner
		 * chose, so a joiner can draw the right ped before JPPD arrives. Keep the
		 * owner's choice here; the apply path resolves whether this level can
		 * actually draw it (and imports Jericho first). */
		{
			int raw = (int)e->pedModel;
			int model = MpPedModelFromWire(raw);

			if (model != pl->pedModel)
				MpLogInboundPedModel("roster", pl->id,
					(int)(pl - gMp.players), raw,
					MpPedModelEffective(model));

			pl->pedModel = model;
		}

		/* The host has a car for them: build OUR copy of it. Without this a third
		 * machine never gives a late joiner a car at all -- its carstate entries
		 * are then dropped (a player with no car here) and the player is INVISIBLE
		 * on every screen but the host's own, while still colliding: the reported
		 * "clients can see themselves and the host, but not other clients".
		 *
		 * Only the host ever asked for the spawn before (MpHandleCar, the pick
		 * message), and a pick goes to the host alone -- so this flag is the only
		 * thing that tells a client "their pick has landed, build them".
		 *
		 * Never from inside the poll: the spawn is deferred to the next frame like
		 * every other spawn this module makes. */
		if (!pl->isLocal && (e->flags & MP_ROSTER_FLAG_CAR_READY))
		{
			pl->carConfirmed = 1;

			/* ...but do NOT ask for a car for someone the owner has told us is
			 * ON FOOT. The host's roster names the car a player OWNS, which is
			 * still true while they are standing next to it, so without this the
			 * request fired on every roster (every 120 frames) and re-spawned a
			 * car for a player who had got out -- the stand-in pedestrian then
			 * appeared and vanished in a loop. The carstate already says it in
			 * one frame; this is the roster's copy of the same fact. */
			if (gMp.running && pl->carId < 0 && !pl->onFoot)
				gMp.pendingSpawn = 1;
		}
	}

	/* EXACTLY ONE ROW IS OURS, and it must be marked after EVERY roster.
	 *
	 * The mark is what the whole local-car path keys on - MpLocalPlayer(), which car is
	 * ours to send state for, and which row mp's remote-car machinery (adopt, rebuild,
	 * release) must leave alone. The adopt pass above can only mark a row it SEES, and a
	 * client's own row can be added before localPlayerId is known (it comes from WELCOME,
	 * which is not guaranteed to precede the first roster), leaving no row marked local at
	 * all. Measured on the rig: a client's log contained NO row with local=1, so on that
	 * machine MpLocalPlayer() answered NULL.
	 *
	 * Re-asserted here, unconditionally, and logged only when the mark actually changes, so
	 * a roster that arrives every couple of seconds is not noisy. */
	if (gMp.localPlayerId >= 0)
	{
		MP_PLAYER* me = NULL;
		int changed = 0;

		for (i = 0; i < MP_MAX_PLAYERS; i++)
		{
			MP_PLAYER* row = &gMp.players[i];
			int should = (row->active && row->id == gMp.localPlayerId) ? 1 : 0;

			if (row->isLocal != should)
			{
				row->isLocal = should;
				changed = 1;
			}

			if (should)
				me = row;
		}

		/* The roster named nobody as us: adopt our own row, so the local path always has
		 * one to work with (a client whose row never arrived would otherwise have no local
		 * player at all). */
		if (me == NULL)
		{
			me = MpAddPlayer(gMp.localPlayerId, gMp.config.playerName, 1);

			if (me != NULL)
			{
				me->isLocal = 1;
				changed = 1;
			}
		}

		if (changed && gMpCtx != NULL)
			gMpCtx->jer_log(gMpCtx,
				"[mp] local row is player %d (row %d, car %d) - from localPlayerId\n",
				gMp.localPlayerId, (me != NULL) ? (int)(me - gMp.players) : -1,
				(me != NULL) ? me->carId : -1);
	}

	/* AND REMOVE THE ONES THE ROSTER NO LONGER NAMES - they have left.
	 *
	 * This was the whole of "cars still dont disappear when the clients disconnect": the
	 * adopt pass above only ever ADDED players, and the one function that puts a remote car
	 * back in the world (MpReleaseRemoteCar) was only reached for a player who went ON FOOT
	 * (MP_CARSTATE_NO_CAR), never for one who left the session. So on every machine that
	 * was not the host, a departed player's car stood there parked with nobody driving it,
	 * for the rest of the match.
	 *
	 * The roster is the right place: it is the host's list of who is in the match, so
	 * "not named" is exactly "gone". MpRemovePlayer does the world-side work (the car goes
	 * back to the world, the slot is recycled, the row is dropped so nothing re-pastes a
	 * transform onto it) - see mp_players.c. */
	for (i = 0; i < MP_MAX_PLAYERS; i++)
	{
		MP_PLAYER* pl = &gMp.players[i];
		int j, named = 0;

		if (!pl->active || pl->isLocal)
			continue;

		for (j = 0; j < n; j++)
		{
			if ((int)r.entries[j].id == pl->id)
			{
				named = 1;
				break;
			}
		}

		if (named)
			continue;

		if (gMpCtx != NULL)
			gMpCtx->jer_log(gMpCtx,
				"[mp] player %d is no longer in the roster - taking their car out of the world\n",
				pl->id);

		MpRemovePlayer(pl->id);
	}
}
