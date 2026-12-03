/*
 * net/mp_net_poll.c -- keepalive, loss sampling and the per-frame poll
 *
 * Part of the transport (see mp_net.c and net/mp_net_int.h).
 */
#include "net/mp_net_int.h"

/* ------------------------------------------------------------------ */
/* Keepalive                                                           */
/* ------------------------------------------------------------------ */
static unsigned long gLastPingMs;

/* Both sides ping on a timer, so an idle session (frontend lobby, a quiet
 * stretch, a paused game) keeps proving it is alive -- the silence timeout
 * then means what it says: the peer really is gone. */
static void MpKeepaliveTick(unsigned long now)
{
	MP_PING pg;
	int ms;

	if (gMp.role == MP_ROLE_NONE)
		return;

	if (MpIsHost())
	{
		if (MpPeerCount() <= 0)
			return;	/* nobody to keep alive */
	}
	else if (!gMp.connected)
	{
		return;		/* still connecting / already gone */
	}

	ms = gMp.config.keepaliveMs;
	if (ms < MP_KEEPALIVE_MIN_MS)
		ms = MP_KEEPALIVE_MIN_MS;

	if (gLastPingMs != 0 && (now - gLastPingMs) < (unsigned long)ms)
		return;

	gLastPingMs = now;
	pg.tick = (uint32_t)now;

	if (MpIsHost())
		MpHostBroadcast(MP_TAG_PING, 0, &pg, sizeof(pg));
	else
		MpSendToHost(MP_TAG_PING, 0, &pg, sizeof(pg));
}

/* Application-level DELIVERY statistic, replacing the "packet loss" column.
 *
 * TCP retransmits, so there is no packet loss to read out of the stack -- and a
 * TCP socket happily reports "0%" while the peer's data is seconds late. What
 * actually matters to a game is whether the peer's data is arriving each frame,
 * so that is what we measure: an EWMA (1/8) of the fraction of polls in which
 * NOTHING arrived from that peer. 0 = every frame delivered; 100 = nothing is
 * getting through. A level load is silent BY DESIGN, so it is not sampled. */
static void MpLossTick(void)
{
	static unsigned long lastFrame = (unsigned long)-1;
	int i;

	/* MpNetPoll runs SEVERAL times per frame (the frame hook, the overlay and
	 * the lockstep tick). Sampling per POLL would count the extra calls as
	 * "nothing arrived" and report a large phantom loss, so sample ONCE per
	 * sim frame -- the unit the statistic is defined in. */
	if (gMp.frame == lastFrame)
		return;

	lastFrame = gMp.frame;

	if (MpBusy())
		return;

	for (i = 0; i < MP_MAX_PLAYERS; i++)
	{
		MP_CONN* c = &gConn[i];

		if (!c->used || c->playerId < 0 || c->lastRecvMs == 0)
			continue;

		if (c->lastRecvMs == c->lossMarkMs)
			c->lossPct += (100 - c->lossPct) / 8;	/* nothing this poll */
		else
			c->lossPct -= c->lossPct / 8;		/* it delivered */

		if (c->lossPct < 0)
			c->lossPct = 0;
		else if (c->lossPct > 100)
			c->lossPct = 100;

		c->lossMarkMs = c->lastRecvMs;
	}
}

void MpNetPoll(int waitMs)
{
	/* A retry the last failed attempt asked for. Done first, before anything else in the
	 * poll, so the second attempt starts as soon as it is due. */
	if (gJoinRetryAtMs != 0 && MpNowMs() >= gJoinRetryAtMs)
	{
		gJoinRetryAtMs = 0;

		if (gMpCtx)
			gMpCtx->jer_log(gMpCtx, "[mp] retrying the join to %s:%d (attempt %d of %d)\n",
				gConnectingHost, gConnectingPort, gJoinAttempt + 1, MP_JOIN_ATTEMPTS);

		MpClientConnectBegin(gConnectingHost, gConnectingPort);
	}

	unsigned long now = MpClockMs();
	int i;

	(void)waitMs;

	if (gListen != INVALID_SOCKET)
		MpAcceptPeers();

	/* ONE clock read for the whole poll -- it runs several times a frame, and
	 * every step below works off this value rather than reading it again. */
	MpDiscoveryPoll(now);
	MpClientConnectPoll(now);	/* finish an asynchronous join */
	MpKeepaliveTick(now);	/* prove we are alive to our peers */

	/* A poll gap longer than the timeout means WE were not running -- a level
	 * load, a long pause, a debugger. The peers' recv timers went stale because
	 * we were not listening, not because they went away, so credit that time
	 * back rather than dropping a healthy connection. */
	if (gLastPollMs != 0 && MpElapsedMs(now, gLastPollMs) > (unsigned long)MP_CONN_TIMEOUT_MS)
	{
		for (i = 0; i < MP_MAX_PLAYERS; i++)
		{
			if (gConn[i].used)
				gConn[i].lastRecvMs = now;
		}
	}

	gLastPollMs = now;

	for (i = 0; i < MP_MAX_PLAYERS; i++)
	{
		if (!gConn[i].used)
			continue;

		MpProcessConn(i);

		/* anything that had to wait for the socket last poll goes out now */
		if (gConn[i].used && !MpFlushConn(i))
		{
			MpDropConn(i, "send failed");
			continue;
		}

		/* a peer we refused: give it time to read the refusal, then let it
		 * go even if it never closes its side */
		if (gConn[i].used && gConn[i].closing &&
			MpElapsedMs(now, gConn[i].closingSinceMs) > MP_CLOSE_GRACE_MS)
		{
			MpDropConn(i, "refusal not acknowledged");
			continue;
		}

		/* A STRANGER that connects and then says nothing is not a player: this
		 * deadline is for a peer that connected TO us (hostSide). It must NOT
		 * apply to our own outbound connection to a host. A host that is loading
		 * a level is SILENT for seconds, and the client cannot see the host's
		 * busy flag, so a 5 s deadline here dropped a perfectly good join -- the
		 * intermittent "Lost the server (HELLO sent, no WELCOME)" that showed only
		 * when the host was still loading. Our own link is bounded by the idle
		 * timeout below (which the busy grace stands down during a load). */
		if (gConn[i].used && gConn[i].hostSide && !gConn[i].hsDone &&
			MpElapsedMs(now, gConn[i].acceptedMs) > MP_HANDSHAKE_TIMEOUT_MS)
		{
			MpDropConn(i, "no handshake reply");
			continue;
		}

		/* ...but not while a level is loading: both sides go silent for the whole
		 * load, and that is longer than the idle timeout. And not before the match
		 * starts: a player still in the car select is legitimately quiet (or slow to
		 * pick), so "silence == dead" only holds once the match is running. This is
		 * the "client was kicked for taking a few seconds to choose a car" fix. */
		/* idle_drop_ms = 0 turns this off entirely: a stalled/very-busy peer is
		 * then left connected rather than ejected mid-playtest (see mp.ini). */
		if (gConn[i].used && !gConn[i].closing && gMp.config.idleDropMs > 0 &&
			MpElapsedMs(now, gConn[i].lastRecvMs) > (unsigned long)gMp.config.idleDropMs && !MpBusy() && gMp.running)
		{
			/* Host: tell the idle player why, flush the KICK, then half-close
			 * so the frame is read before the socket dies. A client that
			 * loses a silent server just drops with "Disconnected: timed out". */
			if (gConn[i].hostSide && gConn[i].playerId > 0)
			{
				MpKickPlayerReason(gConn[i].playerId, "Kicked for idling");
				MpFlushConn(i);
				if (gConn[i].used)
					MpConnShutdownGraceful(i);
				continue;
			}
			MpDropConn(i, "timeout");
		}
	}

	/* sample the delivery statistic LAST, so it sees this poll's arrivals */
	MpLossTick();

	/* and a periodic look at the link itself, so a stall is visible before it
	 * turns into a drop */
	MpLinkTick(now);
}

/* MP_DEBUG: a periodic look at the LINK, so a stall can be seen BEFORE it becomes
 * a drop. Prints our frame, how long ago we last HEARD from each peer, and how
 * many bytes are stuck in that peer's send queue -- the three numbers that
 * separate "they stopped talking" from "we stopped listening" from "we queued but
 * never flushed". Log-only. */
void MpLinkTick(unsigned long now)
{
	static unsigned long lastMs;
	int i;

	/* NOTE: nothing here returns or breaks on the MP_DEBUG guard -- control flow
	 * conditional on a debug flag is exactly what the debug-independence check
	 * refuses, so even the interval test lives in the guard's condition. */
	if (MpDebugOn() && gMpCtx != NULL && (now - lastMs) >= 5000)
	{
		lastMs = now;

		for (i = 0; i < MP_MAX_PLAYERS; i++)
		{
			MP_CONN* c = &gConn[i];

			if (!c->used)
				continue;

			gMpCtx->jer_log(gMpCtx,
				"[mp] link: conn %d frame %lu heard %lums ago queued %d tx=%lu\n",
				i, gMp.frame, MpElapsedMs(now, c->lastRecvMs),
				c->sbufLen - c->sbufOff, c->txBytes);
		}

		/* The same two-line rollup, on a timer: what the connection is doing
		 * between events (stage age, last event) is what shows a stalled link. */
		{
			char l0[120];
			char l1[120];

			MpConnLineText(l0, sizeof(l0), 0);
			MpConnLineText(l1, sizeof(l1), 1);

			gMpCtx->jer_log(gMpCtx, "[mp] conn status: %s | %s\n", l0, l1);
		}
	}
}
