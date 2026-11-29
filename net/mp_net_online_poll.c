/*
 * net/mp_net_online_poll.c -- the master list's ping probe, its poll and accessors
 *
 * Part of the transport (see mp_net.c and net/mp_net_int.h).
 */
#include "net/mp_net_int.h"

/* --- the ping probe --------------------------------------------------
 * One row at a time, a non-blocking connect whose COMPLETION TIME is the
 * measurement. A connect is a single round trip, which is what a player wants to
 * know before committing to a join, and it needs nothing from the peer -- no
 * protocol, and no cooperation from a master we do not run.
 *
 * The host a master reports is the peer's own address, so it is an IP literal in
 * practice, and MpResolveHost has an IPv4 fast path that never reaches the
 * resolver for one. A NAME would block, which is why the queue is drained here
 * (from the fetch's own arrival) rather than anywhere more time-critical.
 *
 * A row nobody has measured keeps MP_ONLINE_PING_UNSET and the browser shows a
 * dash: "no measurement" and "a slow server" must not look the same. A row whose
 * connect FAILED gets MP_ONLINE_PING_FAILED and shows an x -- that is the cell
 * that tells a player, before they click, that the listed server is not dialable
 * (a shut port is the usual reason, and it was the reason this was added: a
 * working listing, a shut session port, and nothing on screen to say so).
 *
 * The reading is quantised by the FRAME -- the connect is started one frame and
 * noticed one or more frames later -- so a round trip shorter than a frame
 * reports as one frame (~16 ms at 60 fps) and a loopback server reads ~30. That
 * is the honest resolution of this method, and it is enough to separate "near"
 * from "far", which is what the column is for. */
#define MP_ONLINE_PING_TIMEOUT_MS	1200

static SOCKET gOnlinePingSock = INVALID_SOCKET;
static int  gOnlinePingIndex = -1;	/* the row being probed, -1 = idle */
static int  gOnlinePingNext;		/* the next row to probe */
static unsigned long gOnlinePingStartMs;

/* The row is listed but nothing answers on it. Said in the console as well as the
 * log, because the player reading the browser is the one who needs it -- the log
 * is read by someone else, later. */
static void MpOnlinePingFailed(int index)
{
	if (index < 0 || index >= gOnlineCount)
		return;

	gOnline[index].pingMs = MP_ONLINE_PING_FAILED;

	jer_console_log("online: %s:%d does not answer", gOnline[index].host, gOnline[index].port);

	if (gMpCtx != NULL)
		gMpCtx->jer_log(gMpCtx, "[mp] online: %s:%d listed but unreachable\n",
			gOnline[index].host, gOnline[index].port);
}

static void MpOnlinePingReset(void)
{
	MpCloseSock(&gOnlinePingSock);

	gOnlinePingIndex = -1;
	gOnlinePingNext = 0;
}

static void MpOnlinePingStart(int index)
{
	struct sockaddr_in addr;
	SOCKET s;

	/* A LITERAL that does not parse is not a name to look up: the master already
	 * told us the address, so a failure here is a failure of that address. */
	if (!MpResolveHost(gOnline[index].host, gOnline[index].port, &addr))
		return;

	s = socket(AF_INET, SOCK_STREAM, 0);

	if (s == INVALID_SOCKET)
		return;

	MpSetNonBlocking(s, 1);
	connect(s, (struct sockaddr*)&addr, sizeof(addr));	/* never blocks */

	gOnlinePingSock = s;
	gOnlinePingIndex = index;
	gOnlinePingStartMs = MpNowMs();
}

static void MpOnlinePingPoll(void)
{
	fd_set wfds, efds;
	struct timeval tv;
	int err = 0;
#ifdef _WIN32
	int elen = (int)sizeof(err);
#else
	socklen_t elen = sizeof(err);
#endif

	if (gOnlinePingIndex >= 0)
	{
		if (gOnlinePingSock == INVALID_SOCKET)
		{
			gOnlinePingIndex = -1;
			return;
		}

		FD_ZERO(&wfds);
		FD_SET(gOnlinePingSock, &wfds);
		FD_ZERO(&efds);
		FD_SET(gOnlinePingSock, &efds);
		tv.tv_sec = 0;
		tv.tv_usec = 0;

		if (select((int)gOnlinePingSock + 1, NULL, &wfds, &efds, &tv) <= 0)
		{
			if (MpElapsedMs(MpNowMs(), gOnlinePingStartMs) > (unsigned long)MP_ONLINE_PING_TIMEOUT_MS)
			{
				/* a connect that never completes is as undialable as one that
				 * is refused, so it gets the same mark */
				MpOnlinePingFailed(gOnlinePingIndex);
				MpCloseSock(&gOnlinePingSock);
				gOnlinePingIndex = -1;
			}

			return;			/* still connecting */
		}

		if (getsockopt(gOnlinePingSock, SOL_SOCKET, SO_ERROR, (char*)&err, &elen) == 0 && err == 0)
		{
			gOnline[gOnlinePingIndex].pingMs = (int)MpElapsedMs(MpNowMs(), gOnlinePingStartMs);

			if (MpDebugOn() && gMpCtx != NULL)
				gMpCtx->jer_log(gMpCtx, "[mp] online ping: row %d %s:%d = %d ms\n",
					gOnlinePingIndex, gOnline[gOnlinePingIndex].host,
					gOnline[gOnlinePingIndex].port, gOnline[gOnlinePingIndex].pingMs);
		}
		else
		{
			MpOnlinePingFailed(gOnlinePingIndex);
		}

		MpCloseSock(&gOnlinePingSock);
		gOnlinePingIndex = -1;

		return;				/* one measurement per frame */
	}

	/* idle: take the next row nobody has measured yet */
	while (gOnlinePingNext >= 0 && gOnlinePingNext < gOnlineCount)
	{
		int i = gOnlinePingNext++;

		if (gOnline[i].pingMs == MP_ONLINE_PING_UNSET)
		{
			MpOnlinePingStart(i);
			return;
		}
	}

	gOnlinePingNext = -1;			/* the queue is drained */
}

/* The browser opened or closed. Everything a LISTING needs hangs off this. */
void MpOnlineSetWatching(int on)
{
	on = on ? 1 : 0;

	if (on == gOnlineWatching)
		return;

	gOnlineWatching = on;

	if (gMpCtx != NULL)
		gMpCtx->jer_log(gMpCtx, "[mp] online: watching %s (state %d, name '%s')\n",
			on ? "on" : "off", gOnlineState, gOnlineName);

	if (!on)
	{
		/* stop talking to the master: drop the request in flight and cancel a
		 * pending retry. The rows stay, so reopening draws the last list while the
		 * new one arrives -- and the next open refreshes it. */
		if (gOnlineState == MP_ONLINE_CONNECTING || gOnlineState == MP_ONLINE_READING)
		{
			MpOnlineClose();
			gOnlineState = MP_ONLINE_OFF;
		}

		gOnlineRetryAtMs = 0;

		return;
	}

	/* Opening it: refresh if there is nothing to show, or what we have is old
	 * enough that showing it would be a lie. */
	if (gOnlineState == MP_ONLINE_OFF || gOnlineState == MP_ONLINE_FAILED
	    || MpElapsedMs(MpNowMs(), gOnlineSinceMs) > (unsigned long)MP_ONLINE_WATCH_REFRESH_MS)
		MpOnlineRefresh();
}

/* The retry, driven by the poll. A failed attempt leaves no socket and no state
 * machine to make progress with, so without this the retry would never fire. */
static void MpOnlineRetryPoll(void)
{
	char url[sizeof(gOnlineUrl)];

	if (gOnlineState != MP_ONLINE_CONNECTING || gOnlineRetryAtMs == 0)
		return;

	if (MpNowMs() < gOnlineRetryAtMs)
		return;

	gOnlineRetryAtMs = 0;

	/* SetMaster writes into gOnlineUrl, so it cannot be handed its own buffer */
	snprintf(url, sizeof(url), "%s", gOnlineUrl);
	MpOnlineSetMaster(url);
}

void MpOnlinePoll(void)
{
	fd_set wfds, efds;
	struct timeval tv;
	unsigned long now;
	int err = 0;
#ifdef _WIN32
	int elen = (int)sizeof(err);
#else
	socklen_t elen = sizeof(err);
#endif

	if (gOnlineWatching)
		MpOnlineRetryPoll();

	/* Ping measurements are for the screen that shows them, so they only advance
	 * while it is open. */
	if (gOnlineWatching)
		MpOnlinePingPoll();

	if (gOnlineState != MP_ONLINE_CONNECTING && gOnlineState != MP_ONLINE_READING)
		return;

	/* A LISTING request is abandoned the moment the browser closes; an ADVERTISE is
	 * the host's own business and runs to completion either way. */
	if (!gOnlineWatching && gOnlineKind == MPI_REQ_FETCH)
	{
		MpOnlineClose();
		gOnlineState = MP_ONLINE_OFF;
		return;
	}

	if (gOnlineSock == INVALID_SOCKET)
		return;

	now = MpNowMs();

	if (MpElapsedMs(now, gOnlineSinceMs) > (unsigned long)MP_ONLINE_TIMEOUT_MS)
	{
		MpOnlineFail("timed out");
		return;
	}

	if (gOnlineState == MP_ONLINE_CONNECTING)
	{
		if (gOnlineReqSent == 0)
		{
			/* wait for the connect to complete before sending anything */
			FD_ZERO(&wfds);
			FD_SET(gOnlineSock, &wfds);
			FD_ZERO(&efds);
			FD_SET(gOnlineSock, &efds);
			tv.tv_sec = 0;
			tv.tv_usec = 0;

			if (select((int)gOnlineSock + 1, NULL, &wfds, &efds, &tv) <= 0)
				return;		/* still connecting */

			if (getsockopt(gOnlineSock, SOL_SOCKET, SO_ERROR, (char*)&err, &elen) != 0 || err != 0)
			{
				MpOnlineFail("connection refused");
				return;
			}
		}

		while (gOnlineReqSent < gOnlineReqLen)
		{
			int n = send(gOnlineSock, gOnlineReq + gOnlineReqSent,
				gOnlineReqLen - gOnlineReqSent, 0);

			if (n > 0)
			{
				gOnlineReqSent += n;
				continue;
			}

			if (n < 0 && MpWouldBlock())
				return;		/* the rest goes next frame */

			MpOnlineFail("the request could not be sent");
			return;
		}

		gOnlineLen = 0;
		gOnlineState = MP_ONLINE_READING;

		return;
	}

	/* READING: one bounded recv per frame, then parse on close */
	while (gOnlineLen < (int)sizeof(gOnlineBuf) - 1)
	{
		int n = recv(gOnlineSock, gOnlineBuf + gOnlineLen,
			(int)sizeof(gOnlineBuf) - 1 - gOnlineLen, 0);

		if (n > 0)
		{
			gOnlineLen += n;
			continue;
		}

		if (n == 0)
		{
			const char* body;
			int ok = 0;

			gOnlineBuf[gOnlineLen] = '\0';
			body = strstr(gOnlineBuf, "\r\n\r\n");

			if (body == NULL)
			{
				MpOnlineFail("the reply had no body");
				return;
			}

			/* the advertisement's replies are not lists: hand them over and stop --
			 * a 201 from register is a success, not a malformed fetch */
			if (gOnlineKind != MPI_REQ_FETCH)
			{
				int status = 0;
				const char* sp = strchr(gOnlineBuf, ' ');

				if (sp != NULL)
					status = atoi(sp + 1);

				MpAdvertReply(status, body + 4);
				MpOnlineClose();
				return;
			}

			/* a 200 is the only answer that carries a list; anything else
			 * (a 404 from a master behind a path rewrite, a 502 from a proxy)
			 * says so rather than being parsed as empty */
			if (strstr(gOnlineBuf, " 200 ") == NULL)
			{
				MpOnlineFail("the discovery server refused the request");
				return;
			}

			ok = MpOnlineParse(body + 4);

			MpOnlineClose();

			if (!ok)
			{
				gOnlineState = MP_ONLINE_FAILED;
				snprintf(gOnlineError, sizeof(gOnlineError), "the reply could not be read");

				if (gMpCtx != NULL)
					gMpCtx->jer_log(gMpCtx, "[mp] discovery server: the reply could not be read\n");
				return;
			}

			gOnlineState = MP_ONLINE_READY;

			if (gMpCtx != NULL)
				gMpCtx->jer_log(gMpCtx, "[mp] discovery server: %d server(s)\n", gOnlineCount);
			return;
		}

		if (MpWouldBlock())
			return;			/* more next frame */

		MpOnlineFail("the connection was lost");
		return;
	}

	/* the buffer filled without a body end: not something we can read */
	MpOnlineFail("the reply was too large");
}

int MpOnlineState(void)		{ return gOnlineState; }
const char* MpOnlineError(void)	{ return gOnlineError; }
int MpOnlineCount(void)		{ return gOnlineCount; }
int MpOnlineRevision(void)	{ return (int)gOnlineRev; }
const char* MpOnlineMotd(void)	{ return gOnlineMotd; }
int MpOnlineMotdRev(void)	{ return (int)gOnlineMotdRev; }

void MpOnlineMotdColor(unsigned char* r, unsigned char* g, unsigned char* b)
{
	if (r != NULL) *r = gOnlineMotdR;
	if (g != NULL) *g = gOnlineMotdG;
	if (b != NULL) *b = gOnlineMotdB;
}

const MP_ONLINE_SERVER* MpOnlineGet(int index)
{
	if (index < 0 || index >= gOnlineCount)
		return NULL;

	return &gOnline[index];
}
