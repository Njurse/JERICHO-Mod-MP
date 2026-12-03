/*
 * net/mp_net_conn.c -- connection events, drops, diagnostics and the receive path
 *
 * Part of the transport (see mp_net.c and net/mp_net_int.h).
 */
#include "net/mp_net_int.h"

/* ------------------------------------------------------------------ */
/* Framed recv + dispatch                                              */
/* ------------------------------------------------------------------ */

/* ONE PLACE THAT SAYS WHAT HAPPENED TO A CONNECTION, AND WHY.
 *
 * Deliberately UNCONDITIONAL -- not behind MP_DEBUG. A two-machine problem is
 * diagnosed from these two logs alone, and a missing event costs a whole
 * iteration, so a plain PLAY_HOST.bat / PLAY_JOIN.bat run has to produce them.
 * The events are rare (a handful per session), so the volume is nothing.
 *
 * Every origin calls this -- connect, accept, hello, welcome, refuse, leave,
 * drop, queue overflow, the deadlines -- and every close logs too, so the ORDER
 * of the lines names whoever closed the socket. A close with no origin line in
 * front of it is the one thing that must never happen again. */
/* ------------------------------------------------------------------ */
/* Diagnostics: capture, do not reconstruct                            */
/*                                                                    */
/* A two-machine failure is a reconstruction problem -- by the time    */
/* anyone looks, the connection that failed is gone and the state that */
/* explains it no longer exists. So it is CAPTURED: a ring of the last */
/* events, and a dump written automatically at every drop (the moment  */
/* that matters) and on demand from the pause menu.                    */
#define MP_DIAG_EVENTS 32

typedef struct MP_DIAG_EVENT
{
	unsigned long ms;
	char text[80];
} MP_DIAG_EVENT;

static MP_DIAG_EVENT gDiagEvents[MP_DIAG_EVENTS];
static int           gDiagNext;
static int           gDiagCount;

static void MpDiagNote(const char* text)
{
	MP_DIAG_EVENT* e = &gDiagEvents[gDiagNext];

	e->ms = MpNowMs();
	snprintf(e->text, sizeof(e->text), "%s", text != NULL ? text : "?");

	gDiagNext = (gDiagNext + 1) % MP_DIAG_EVENTS;

	if (gDiagCount < MP_DIAG_EVENTS)
		gDiagCount++;
}

/* Everything we know, to mp_diag.txt next to the exe (the game runs from its own
 * directory, so that is where a person will look and where it can be attached).
 * Called automatically by MpDropConn -- every drop funnels through there -- and by
 * hand from the MP pause menu. */
void MpDiagDump(const char* reason)
{
	FILE* f;
	int i;
	unsigned long now = MpNowMs();

	f = fopen("mp_diag.txt", "w");

	if (f == NULL)
	{
		if (gMpCtx != NULL)
			gMpCtx->jer_log(gMpCtx, "[mp] diag: cannot write mp_diag.txt (%s)\n", reason);
		return;
	}

	fprintf(f, "jericho mp diagnostics\n");
	fprintf(f, "reason  : %s\n", reason != NULL ? reason : "?");
	fprintf(f, "build   : %04x   mods %04x\n", MpBuildHash(), MpModHash());
	fprintf(f, "role    : %s   running %d   frame %lu\n",
		gMp.role == MP_ROLE_HOST ? "host" : (gMp.role == MP_ROLE_CLIENT ? "client" : "none"),
		gMp.running, gMp.frame);
	fprintf(f, "local id: %d   players %d   listeners %d   connected %d\n",
		gMp.localPlayerId, gMp.playerCount, gMp.listenersUp, gMp.connected);
	fprintf(f, "city    : %d   subgame %d   mode %d   seed %u\n",
		gMp.city, gMp.subGame, gMp.gamemode, gMp.seed);

	fprintf(f, "\n-- connections --\n");
	for (i = 0; i < MP_MAX_PLAYERS; i++)
	{
		MP_CONN* c = &gConn[i];

		if (!c->used)
			continue;

		fprintf(f, "  conn %d  peer %-22s stage %-38s age %lums\n",
			i, c->peer[0] ? c->peer : "(none)", MpStageName(c->hsStage),
			now - c->acceptedMs);
		fprintf(f, "           heard %lums ago  rx %lu  tx %lu  queued %d  ping %lums  loss %d%%  hostSide %d  playerId %d\n",
			now - c->lastRecvMs, c->rxBytes, c->txBytes,
			c->sbufLen - c->sbufOff, c->pingMs, c->lossPct, c->hostSide, c->playerId);
		fprintf(f, "           last event: %s (%lums ago)\n",
			c->lastEvent[0] ? c->lastEvent : "-", now - c->lastEventMs);
	}
	if (i == 0 || !gConn[0].used)
	{
		int any = 0;

		for (i = 0; i < MP_MAX_PLAYERS; i++)
			if (gConn[i].used) any = 1;

		if (!any)
			fprintf(f, "  (none)\n");
	}

	fprintf(f, "\n-- players --\n");
	for (i = 0; i < MP_MAX_PLAYERS; i++)
	{
		MP_PLAYER* p = &gMp.players[i];

		if (!p->active)
			continue;

		fprintf(f, "  id %d  %-16s %s%s  carId %d  car %d (slot %d)  palette %d\n",
			p->id, p->name[0] ? p->name : "(unnamed)",
			p->connected ? "connected" : "gone",
			p->isLocal ? " LOCAL" : "",
			p->carId, p->car, p->carIsSlot, p->palette);
	}

	fprintf(f, "\n-- last %d event(s), oldest first --\n", gDiagCount);
	for (i = 0; i < gDiagCount; i++)
	{
		int k = (gDiagNext - gDiagCount + i + MP_DIAG_EVENTS) % MP_DIAG_EVENTS;

		fprintf(f, "  +%6lums  %s\n", now - gDiagEvents[k].ms, gDiagEvents[k].text);
	}

	fclose(f);

	if (gMpCtx != NULL)
		gMpCtx->jer_log(gMpCtx, "[mp] diag: wrote mp_diag.txt (%s)\n", reason);
}

/* The connection readout, in two SHORT lines: peer + the stage it is in and how
 * long it has been there, then the last event and how long ago it was.
 *
 *      part 0:  "<peer>  <stage> <n>s"   e.g. "192.168.50.244:55497  in match 67s"
 *      part 1:  "last: <event> (<n>s ago)"
 *
 * REMOVED from the screen: mp used to draw these two lines (and a HOST/CLIENT
 * tag) at the bottom-left, and that block is gone -- the status console owns the
 * corner now. What is left is the LOG rollup, written by MpConnEvent on every
 * connection event and by the periodic link tick: "time in the current stage"
 * and "what happened last" are what a log reader needs to reconstruct a
 * handshake, so both callers stay. */
void MpConnLineText(char* out, int cap, int part)
{
	int idx = -1;
	int i;
	unsigned long now;

	if (out == NULL || cap <= 0)
		return;

	out[0] = 0;

	if (gMp.role != MP_ROLE_HOST && gMp.role != MP_ROLE_CLIENT)
	{
		if (part == 0)
			snprintf(out, cap, "not in a session");
		return;
	}

	for (i = 0; i < MP_MAX_PLAYERS; i++)
		if (gConn[i].used) { idx = i; break; }

	if (idx < 0)
	{
		/* In a session but with no live connection: the useful fact is that we are
		 * not connected -- a blank line reads like the overlay is broken. */
		if (part == 0)
			snprintf(out, cap, "no connection%s", gMp.running ? " (in a match)" : "");
		else
			snprintf(out, cap, "last: %s", gConnectingHost[0] ? gConnectingHost : "-");
		return;
	}

	now = MpNowMs();

	if (part == 0)
		snprintf(out, cap, "%s  %s %lus",
			gConn[idx].peer[0] ? gConn[idx].peer : "(peer)",
			MpStageName(gConn[idx].hsStage),
			(now - gConn[idx].stageSinceMs) / 1000UL);
	else
		snprintf(out, cap, "last: %s  (%lus ago)",
			gConn[idx].lastEvent[0] ? gConn[idx].lastEvent : "-",
			(now - gConn[idx].lastEventMs) / 1000UL);
}

static int gMpConnEventNoConsole;	/* MpDropConn: log the drop, no console echo */

void MpConnEvent(const char* ev, int idx, const char* why)
{
	char peer[80];

	if (gMpCtx == NULL)
		return;

	/* Keep the stage timer and the last-event string current: those are what the
	 * on-screen line reads, and a stage that changed without moving its clock
	 * would look as if nothing had happened for minutes. */
	if (idx >= 0 && idx < MP_MAX_PLAYERS)
	{
		if (gConn[idx].stageSeen != gConn[idx].hsStage)
		{
			gConn[idx].stageSeen = gConn[idx].hsStage;
			gConn[idx].stageSinceMs = MpNowMs();
		}
		snprintf(gConn[idx].lastEvent, sizeof(gConn[idx].lastEvent), "%s", ev != NULL ? ev : "?");
		gConn[idx].lastEventMs = MpNowMs();
	}

	MpDiagNote(ev);

	peer[0] = 0;

	if (idx >= 0 && idx < MP_MAX_PLAYERS && gConn[idx].used && gConn[idx].peer[0] != 0)
		snprintf(peer, sizeof(peer), "%s", gConn[idx].peer);
	else if (gConnectingHost[0] != 0)
		snprintf(peer, sizeof(peer), "%s", gConnectingHost);
	else
		snprintf(peer, sizeof(peer), "(none)");

	gMpCtx->jer_log(gMpCtx, "[mp] conn: %s | peer %s | role %s | stage %s%s%s\n",
		ev != NULL ? ev : "?",
		peer,
		gMp.role == MP_ROLE_HOST ? "host" : (gMp.role == MP_ROLE_CLIENT ? "client" : "none"),
		(idx >= 0 && idx < MP_MAX_PLAYERS) ? MpStageName(gConn[idx].hsStage) : "n/a",
		(why != NULL && why[0] != 0) ? " | why: " : "",
		why != NULL ? why : "");

	/* The two-line rollup (MpConnLineText) next to the event line above: the event
	 * says WHAT happened, this says how long the connection has been in its current
	 * stage and when it last did anything. */
	{
		char l0[120];
		char l1[120];

		MpConnLineText(l0, sizeof(l0), 0);
		MpConnLineText(l1, sizeof(l1), 1);

		gMpCtx->jer_log(gMpCtx, "[mp] conn status: %s | %s\n", l0, l1);
	}

	/* JERICHO-HOOK: the SAME event, into the unified status console (jer_console.h).
	 * Every discrete connection/handshake step funnels through here, so this one
	 * call is what puts "connected to <ip>", "WELCOME received" and stage changes
	 * on the bottom-left stream -- in the frontend AND in-game. The live
	 * HOST/CLIENT block stays separate; `~` hides both together. */
	if (gMpConnEventNoConsole)
		return;	/* a player's drop: MpRemovePlayer's "<name> left" says it (mp 0.23.4) */

	if (peer[0] != 0 && peer[0] != '(')
		jer_console_log("[mp] %s  %s", ev != NULL ? ev : "?", peer);
	else
		jer_console_log("[mp] %s", ev != NULL ? ev : "?");
}

void MpDropConn(int idx, const char* why)
{
	/* A host-side connection that closed without sending one byte and never
	 * started a handshake is a reachability probe (the master checks the port
	 * every few seconds) or a scanner, not a player: tear it down quietly. No
	 * diag dump, no console line -- each probe used to read as a peer joining
	 * and dropping, the "flapping with the master" a LAN/listen host saw. */
	if (gConn[idx].used && gConn[idx].hostSide && gConn[idx].rxBytes == 0 &&
		!gConn[idx].hsDone && gConn[idx].playerId < 0)
	{
		if (gMpCtx)
			gMpCtx->jer_log(gMpCtx, "[mp] silent connect from %s closed (%s) - probe, not a player\n",
				gConn[idx].peer[0] ? gConn[idx].peer : "?", why);

		MpCloseSock(&gConn[idx].sock);
		gConn[idx].used = 0;
		gConn[idx].rbufLen = 0;
		gConn[idx].hsStage = MP_HS_NONE;
		gConn[idx].peer[0] = 0;
		gConn[idx].rxBytes = 0;
		return;
	}

	/* Capture the state NOW, before any of it is torn down: this is the moment the
	 * interesting information exists, and it is gone by the time anyone looks. Every
	 * drop funnels through this function, so this one call covers them all. */
	MpDiagDump(why);

	/* Report it BEFORE the teardown below clears the connection, otherwise the
	 * most important line in the log is the one that cannot say who it was about. */
	if (gMpCtx != NULL)
	{
		/* a running match's player: the log keeps the whole line, the console
		 * gets only the "<name> left" (mp_players.c MpRemovePlayer) */
		gMpConnEventNoConsole = gMp.running && gConn[idx].used && gConn[idx].hostSide &&
			gConn[idx].playerId >= 0;
		MpConnEvent("DROPPED", idx, why);
		gMpConnEventNoConsole = 0;
	}

	/* on a client, losing the server connection is worth telling the player
	 * about -- and it means the match is over, so go back to the frontend.
	 * `gMp.leaving` marks a deliberate leave, which must stay quiet.
	 * The toast names WHERE it stopped: "lost" alone cannot distinguish a
	 * server that was never reached from one that dropped a running match. */
	if (gMp.role == MP_ROLE_CLIENT && !gMp.leaving)
	{
		const char* peer = gConn[idx].peer[0] ? gConn[idx].peer : gConnectingHost;

		/* A KICK already raised jer_error and set gMp.leaving, so this path
		 * is only a bare drop. Name the why: "timeout" is the auto-idle /
		 * silent-peer case; anything else is more useful than the stage
		 * alone (which cannot say *why* the socket died). */
		if (why != NULL && strcmp(why, "timeout") == 0)
			jer_error("Disconnected: timed out");
		else if (why != NULL && why[0] != '\0')
			jer_error("Lost the server %s (%s)", peer, why);
		else
			jer_error("Lost the server %s (%s)", peer, MpStageName(gConn[idx].hsStage));

		if (why != NULL && strcmp(why, "timeout") == 0)
			jer_console_log("disconnected: timed out");
		else if (why != NULL && why[0] != '\0')
			jer_console_log("lost the server %s (%s)", peer, why);
		else
			jer_console_log("lost the server %s (%s)", peer, MpStageName(gConn[idx].hsStage));
		MpReturnToFrontend();
	}

	if (gConn[idx].used && gConn[idx].hostSide && gConn[idx].playerId >= 0)
		MpRemovePlayer(gConn[idx].playerId);

	MpCloseSock(&gConn[idx].sock);
	gConn[idx].used = 0;
	gConn[idx].rbufLen = 0;

	if (gMpCtx)
	{
		gMpCtx->jer_log(gMpCtx, "[mp] peer %s dropped (%s); %lu byte(s) received\n",
			gConn[idx].peer[0] ? gConn[idx].peer : "?", why, gConn[idx].rxBytes);

		/* A peer that CONNECTED, was accepted and then said NOTHING is not a
		 * timeout -- the socket was live and the TCP handshake completed.
		 * A blocked port cannot look like this, so it is almost always
		 * something between the two machines interfering with the flow.
		 * Name the suspects instead of leaving a bare "closed". */
		if (gConn[idx].hostSide && gConn[idx].rxBytes == 0 && !gConn[idx].hsDone)
			gMpCtx->jer_log(gMpCtx,
				"[mp] ^ that peer completed a TCP handshake and then sent ZERO "
				"bytes, which a closed port or a stealthed firewall cannot do. "
				"Likely causes, in order: security software (Norton/McAfee/AVG/"
				"ESET/Kaspersky), a VPN or Hyper-V/VirtualBox/WSL virtual adapter "
				"on either machine, then Wi-Fi client isolation. Try a wired link "
				"or a phone hotspot to tell them apart.\n");
	}

	gConn[idx].hsStage = MP_HS_NONE;
	gConn[idx].peer[0] = 0;
	gConn[idx].rxBytes = 0;
}

/* Drop a connection from outside this file, with a reason that will be believed.
 * The reason string must describe what HAPPENED, not whichever check ran last:
 * a peer that sent a LEAVE used to be closed by the 30 s liveness check instead
 * and reported as "timeout", which is a lie that cost a whole investigation. */
void MpConnDrop(int idx, const char* why)
{
	MpDropConn(idx, why);
}

void MpConnClose(int connIndex)
{
	if (connIndex >= 0 && connIndex < MP_MAX_PLAYERS && gConn[connIndex].used)
		MpDropConn(connIndex, "closed by us");
}

/* Refuse a peer without throwing the refusal away. closesocket() immediately
 * after send() can RST and discard what we just wrote, so half-close and let
 * the peer read the FIN; the poll closes the socket once the peer is done or
 * the grace period expires. */
void MpConnShutdownGraceful(int connIndex)
{
	MP_CONN* c;

	if (connIndex < 0 || connIndex >= MP_MAX_PLAYERS || !gConn[connIndex].used)
		return;

	c = &gConn[connIndex];

	if (!c->closing)
	{
		shutdown(c->sock, MP_SHUT_WR);
		c->closing = 1;
		c->closingSinceMs = MpClockMs();
	}
}

/* A HELLO or a WELCOME has been seen on this connection, so it is no longer
 * within the handshake deadline. */
void MpConnHandshakeDone(int connIndex)
{
	if (connIndex >= 0 && connIndex < MP_MAX_PLAYERS && gConn[connIndex].used)
	{
		gConn[connIndex].hsDone = 1;
		gConn[connIndex].hsStage = MP_HS_WELCOME;

		MpConnEvent("handshake done", connIndex, "HELLO or WELCOME seen");
	}
}

/* The match is RUNNING now. Say so, so every later log line and every toast
 * reports the truth: the stage used to stop at WELCOME forever, which is why a
 * 67-second-old live match still printed "Lost the server (... WELCOME received,
 * awaiting the level)" and sent the diagnosis after a join problem that was not
 * there. */
void MpConnMatchStarted(void)
{
	int i;

	for (i = 0; i < MP_MAX_PLAYERS; i++)
	{
		if (gConn[i].used)
		{
			gConn[i].hsStage = MP_HS_PLAYING;
			MpConnEvent("match started", i, "the level is up");
		}
	}
}

void MpProcessConn(int idx)
{
	MP_CONN* c = &gConn[idx];
	char buf[2048];
	int eof = 0;

	/* Drain what is readable. select() with a zero timeout is used rather
	 * than FIONREAD because a peer that hung up becomes *readable with 0
	 * bytes* -- FIONREAD never reports that, so a clean disconnect would go
	 * unnoticed until the next send. */
	for (;;)
	{
		fd_set rd;
		struct timeval tv;
		int n, space;

		FD_ZERO(&rd);
		FD_SET(c->sock, &rd);
		tv.tv_sec = 0;
		tv.tv_usec = 0;

		{
			int sel = select((int)c->sock + 1, &rd, NULL, NULL, &tv);
			int isset = FD_ISSET(c->sock, &rd);

			/* Nothing to read: stop draining, the rest waits for the next poll.
			 *
			 * This break must stay UNCONDITIONAL, but for a different reason than
			 * the one that used to be claimed here. The session sockets are
			 * NON-blocking (MpSetNonBlocking), so falling through is not a hang --
			 * recv() would return WSAEWOULDBLOCK and the check below would break
			 * anyway. What it saves is the wasted recv() syscall per connection per
			 * poll; the poll runs several times a frame, so it is a real saving.
			 *
			 * The historical reason to keep it unconditional still holds: an edit
			 * once deleted a debug log and left its `if (MP_DEBUG ...)` behind with
			 * this break as its body, so it only fired WITH MP_DEBUG set -- with it
			 * the pair worked, without it (every packaged launch) a connection was
			 * dropped the instant nothing was pending. */
			if (sel <= 0 || !isset)
				break;
		}

		/* Room for what we are about to ask for. If a partial frame has already filled
		 * the buffer, STOP READING and leave the rest in the socket: the frames buffered
		 * so far are parsed below, the space they free is used next poll, and the peer is
		 * never dropped for a burst it was entitled to send.
		 *
		 * The old code drained the socket until select() said nothing was pending and
		 * THEN dropped the connection if that turned out to be more than the buffer held.
		 * A burst is exactly what a stalled local game produces, and one real session died
		 * that way mid-chase after 54239 bytes receiver-side. */
		space = MP_RECV_BUF - c->rbufLen;

		if (space < MP_ENVELOPE_SIZE + 8)
			break;

		n = recv(c->sock, buf, space < (int)sizeof(buf) ? space : (int)sizeof(buf), 0);
		if (n <= 0 && MpDebugOn() && gMpCtx != NULL)
			gMpCtx->jer_log(gMpCtx, "[mp] recv n=%d\n", n);

		if (n > 0 && MpDebugOn() && gMpCtx != NULL)
			gMpCtx->jer_log(gMpCtx, "[mp] read %d byte(s) conn=%d\n", n, idx);

		if (n == 0)
		{
			/* The peer hung up WITH BYTES STILL QUEUED: TCP hands over the
			 * data and the FIN together. Dropping here would throw away a
			 * REJECT, a WELCOME or a LEAVE sitting in the buffer -- which is
			 * exactly how "refused, your build differs" reached the player as
			 * "Connection to the server lost!". Remember the EOF and drain
			 * the buffer first. */
			eof = 1;
			break;
		}

		if (n < 0)
		{
			int err = MP_LAST_ERROR();

			/* "No data right now" is not a failure: on a non-blocking socket it
			 * is the normal state, and the select() guard above cannot make that
			 * impossible. Never drop a live peer over it. */
			if (MpWouldBlock())
				break;

			/* An orderly close arrives as n == 0 and is handled above. n < 0
			 * with ECONNRESET means the far end or something in between RST
			 * the connection -- a different event from a hangup, and the one
			 * that a filtering middlebox produces. */
			if (err == MP_ECONNRESET || err == MP_ECONNABORTED)
			{
				MpDropConn(idx, "connection reset (WSAECONNRESET)");
				return;
			}

			/* ...but a BAD HANDLE is not one of those. err 6 says the socket is not a
			 * socket any more: this connection has already been closed, by us. Polling
			 * it as though it were alive is how a clean teardown turned into a
			 * "send failed" drop carrying a huge byte count on the other end -- the
			 * shape the mid-match disconnect has been read as all along. Say what it
			 * is and end the connection. */
			if (err == MP_EBADHANDLE)
			{
				MpDropConn(idx, "socket closed (bad handle)");
				return;
			}

			/* Anything else is NOT proof the peer is gone -- under a burst (a
			 * busy chase, a flurry of contacts) the stack reports transient
			 * errors like WSAENOBUFS/WSAENETRESET, and dropping on those kills a
			 * perfectly live session. Skip the read this frame and let the idle
			 * timeout be the judge of whether the peer is really gone. Run the
			 * dropped reason through jer_log so the CODE is not a mystery. */
			{
				char why[64];

				snprintf(why, sizeof(why), "recv error %d (transient, kept alive)", err);

				if (gMpCtx != NULL)
					gMpCtx->jer_log(gMpCtx, "[mp] %s conn=%d rx=%lu\n", why, idx, c->rxBytes);
			}
			break;
		}

		/* Cannot overflow: the read above is bounded by the space that was left, and a
		 * maximal legal frame always fits (see MP_RECV_BUF). The drop that used to be here
		 * was the burst bug. */
		memcpy(c->rbuf + c->rbufLen, buf, n);
		c->rbufLen += n;
		/* first bytes from an accepted socket: now it is a peer worth announcing
		 * (MpAcceptPeers stays quiet so the master's port probes do not show) */
		if (c->hostSide && c->rxBytes == 0 && n > 0)
			MpConnEvent("accepted a peer", idx, "they connected to us");

		c->rxBytes += (unsigned long)n;
		c->lastRecvMs = MpClockMs();
	}

	/* parse whole messages */
	for (;;)
	{
		MP_ENVELOPE env;
		int total, payloadLen;

		if (c->rbufLen < MP_ENVELOPE_SIZE)
			break;

		memcpy(&env, c->rbuf, MP_ENVELOPE_SIZE);

		if (env.len < 8 || env.len > (uint32_t)MP_RECV_BUF)
		{
			MpDropConn(idx, "bad frame");
			return;
		}

		total = 4 + (int)env.len;	/* len field + env.len bytes */
		if (c->rbufLen < total)
			break;			/* wait for the rest */

		payloadLen = (int)env.len - 8;

		if (env.version != MP_PROTO_VERSION)
		{
			MpDropConn(idx, "version mismatch");
			return;
		}

		MpHandleMessage(idx, env.tag, c->rbuf + MP_ENVELOPE_SIZE, payloadLen);

		/* the handler may have dropped us (e.g. a rejected join closed the
		 * connection and zeroed rbufLen) -- bail BEFORE the shift, otherwise
		 * rbufLen - total is negative and memmove() gets a huge length. */
		if (!gConn[idx].used)
			return;

		memmove(c->rbuf, c->rbuf + total, c->rbufLen - total);
		c->rbufLen -= total;
	}

	/* Now act on the EOF. Whatever is left is a half-frame we can never
	 * complete, so say so rather than pretending it was a clean close. */
	if (eof && gConn[idx].used)
		MpDropConn(idx, gConn[idx].rbufLen > 0 ? "closed mid-frame" : "closed");
}
