/*
 * mp_net.c -- JERICHO Multiplayer transport.
 *
 * Non-blocking TCP session + UDP LAN discovery beacon. The socket layer
 * mirrors the proven gaildrv2.c approach:
 *
 *   - Windows: winsock2 (included BEFORE windows.h; the PSX libapi.h
 *     OpenEvent clash is defused), ws2_32 linked via #pragma.
 *   - Linux: plain BSD sockets.
 *   - session sockets are NON-blocking (MpSetNonBlocking), and recv only runs
 *     when select() reports something to read, so no socket call can stall a
 *     frame; SO_SNDTIMEO is set as a belt-and-braces backstop.
 *     The listen socket is non-blocking too, so accept() never hangs.
 *
 * Framing and the message catalog live in mp_proto.h. Complete messages
 * are handed to MpHandleMessage() (mp_session.c) which owns the semantics.
 */
#include "net/mp_net_int.h"

MP_CONN gConn[MP_MAX_PLAYERS];
SOCKET  gListen = INVALID_SOCKET;	/* host listener */
static int     gNetStarted;
unsigned long gLastPollMs;	/* when we last serviced the sockets */



const char* MpStageName(int s)
{
	switch (s)
	{
	case MP_HS_CONNECTING: return "still connecting";
	case MP_HS_CONNECTED:  return "connected, handshake not sent";
	case MP_HS_HELLO_SENT: return "HELLO sent, no WELCOME";
	case MP_HS_WELCOME:    return "WELCOME received, awaiting the level";
	case MP_HS_PLAYING:    return "in the match";
	default:               return "not connecting";
	}
}

/* "ip:port" of the far end of a socket, for logs. Worth the effort: without it
 * a drop says nothing about WHICH machine failed to reach which. */
static void MpPeerName(SOCKET s, char* out, size_t cap)
{
	struct sockaddr_in a;
	int len = (int)sizeof a;

	out[0] = 0;
	if (s == INVALID_SOCKET) { snprintf(out, cap, "?"); return; }

	if (getpeername(s, (struct sockaddr*)&a, &len) == 0)
	{
		const unsigned char* ip = (const unsigned char*)&a.sin_addr.s_addr;
		snprintf(out, cap, "%u.%u.%u.%u:%u",
			ip[0], ip[1], ip[2], ip[3], (unsigned)ntohs(a.sin_port));
	}
	else
		snprintf(out, cap, "?");
}

/* ------------------------------------------------------------------ */
/* Lifecycle                                                           */
/* ------------------------------------------------------------------ */
int MpNetStart(void)
{
#ifdef _WIN32
	WSADATA wsa;

	if (gNetStarted)
		return 1;

	if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0)
		return 0;
#endif
	gNetStarted = 1;
	memset(gConn, 0, sizeof(gConn));

	return 1;
}

void MpCloseSock(SOCKET* s)
{
	if (*s != INVALID_SOCKET)
	{
		if (MpDebugOn() && gMpCtx != NULL)
			gMpCtx->jer_log(gMpCtx, "[mp] MpCloseSock(%llu)\n", (unsigned long long)*s);

		closesocket(*s);
		*s = INVALID_SOCKET;
	}
}

void MpNetShutdown(void)
{
	int i;

	for (i = 0; i < MP_MAX_PLAYERS; i++)
	{
		if (gConn[i].used)
		{
			MpCloseSock(&gConn[i].sock);
			gConn[i].used = 0;
			gConn[i].rbufLen = 0;
		}
	}

	MpDiscoveryStop();
	MpCloseSock(&gListen);

	/* The UPnP worker (if any) must stop before Winsock is torn down; it deletes
	 * its mappings best-effort and exits on its own. */
	MpUpnpStop();

#ifdef _WIN32
	if (gNetStarted)
		WSACleanup();
#endif
	gNetStarted = 0;
}

/* ------------------------------------------------------------------ */
/* Host: listen / accept                                               */
/* ------------------------------------------------------------------ */
/* Tell every connected player we are ending the match, before the sockets
 * close, so they can go back to their frontend with a proper notice. */
void MpHostByeAll(void)
{
	int i;

	for (i = 0; i < MP_MAX_PLAYERS; i++)
	{
		if (gConn[i].used && gConn[i].hostSide)
		{
			MpSendConn(i, MP_TAG_LEAVE, MP_FLAG_RELIABLE, NULL, 0);

			/* Flush it: a queued goodbye that is never written is the same as no
			 * goodbye at all, and the socket is about to close. */
			MpFlushConn(i);
		}
	}
}

/* Client: tell the host we are going, before the socket closes -- and do it in a
 * way that actually ARRIVES.
 *
 * Sending the LEAVE is not enough on its own. Closing a socket that still has
 * unread inbound data makes the OS send RST, and an RST makes the RECEIVER throw
 * away data it had already received but not yet read -- so the goodbye was
 * discarded and the host reported a player who pressed Exit as "connection reset
 * (WSAECONNRESET)". A deliberate quit and a crash were literally indistinguishable
 * from the far end.
 *
 * The fix is a proper half-close: send, push a FIN with shutdown(SD_SEND), then
 * read whatever is already in flight for a moment so the host gets the chance to
 * see it before the socket goes away. Only the host had a goodbye (MpHostByeAll);
 * this is the other half. */
void MpClientBye(void)
{
	int i;

	for (i = 0; i < MP_MAX_PLAYERS; i++)
	{
		char drain[1024];
		unsigned long until;

		if (!gConn[i].used || gConn[i].hostSide)
			continue;

		MpSendConn(i, MP_TAG_LEAVE, MP_FLAG_RELIABLE, NULL, 0);
		MpFlushConn(i);

		if (gConn[i].sock == INVALID_SOCKET)
			continue;

		shutdown(gConn[i].sock, MP_SHUT_WR);

		/* Bounded: this runs while leaving, so a long stall here would look like
		 * a freeze. 150 ms is several round trips on a LAN. */
		until = MpNowMs() + 150;

		while (MpNowMs() < until)
		{
			int n = recv(gConn[i].sock, drain, (int)sizeof(drain), 0);

			if (n > 0)
				continue;

			if (n == 0)
				break;			/* the far end said goodbye as well */

			if (MpWouldBlock())
			{
				#ifdef _WIN32
		Sleep(5);
#else
		usleep(5000);	/* POSIX: Sleep() takes ms, usleep() takes us */
#endif
				continue;
			}

			break;
		}
	}
}

int MpHostBegin(void)
{
	struct sockaddr_in addr;
	int one = 1;

	if (!gNetStarted && !MpNetStart())
		return 0;

	if (gListen != INVALID_SOCKET)
		return 1;	/* already listening */

	gListen = socket(AF_INET, SOCK_STREAM, 0);
	if (gListen == INVALID_SOCKET)
		return 0;

	setsockopt(gListen, SOL_SOCKET, SO_REUSEADDR, (const char*)&one, sizeof(one));

	memset(&addr, 0, sizeof(addr));
	addr.sin_family = AF_INET;
	addr.sin_port = htons((unsigned short)gMp.config.port);
	addr.sin_addr.s_addr = htonl(INADDR_ANY);

	/* This bind, on INADDR_ANY, is what makes Windows show its "Allow this app"
	 * firewall prompt the first time a game is hosted -- deliberately no netsh /
	 * rule-writing here. Keep it a plain bind on the wildcard address: an
	 * interface-specific bind would not trigger the prompt the same way. */
	if (bind(gListen, (struct sockaddr*)&addr, sizeof(addr)) == SOCKET_ERROR)
	{
		MpCloseSock(&gListen);
		return 0;
	}

	if (listen(gListen, MP_ACCEPT_BACKLOG) == SOCKET_ERROR)
	{
		MpCloseSock(&gListen);
		return 0;
	}

	MpSetNonBlocking(gListen, 1);

	gMp.listenersUp = 1;
	if (gMpCtx) gMpCtx->jer_log(gMpCtx, "[mp] listening on TCP/%d\n", gMp.config.port);

	return 1;
}

void MpHostEnd(void)
{
	MpCloseSock(&gListen);
	gMp.listenersUp = 0;
}

static int MpAllocConn(void)
{
	int i;

	for (i = 0; i < MP_MAX_PLAYERS; i++)
	{
		if (!gConn[i].used)
		{
			memset(&gConn[i], 0, sizeof(gConn[i]));
			gConn[i].used = 1;
			gConn[i].playerId = -1;
			gConn[i].acceptedMs = MpClockMs();
			gConn[i].stageSinceMs = gConn[i].acceptedMs;
			gConn[i].stageSeen = -1;	/* so the first event starts the clock */
			return i;
		}
	}

	return -1;
}

void MpAcceptPeers(void)
{
	for (;;)
	{
		SOCKET s = accept(gListen, NULL, NULL);
		int idx;

		if (s == INVALID_SOCKET)
			break;

		idx = MpAllocConn();
		if (idx < 0)
		{
			closesocket(s);	/* full */
			continue;
		}

		/* NON-BLOCKING in BOTH directions. The recv loop is guarded by select() and
		 * treats WSAEWOULDBLOCK as "nothing yet", and the SEND path relies on it
		 * too (MpFlushConn queues whatever the socket will not take yet). A
		 * BLOCKING socket here was a real bug: when the peer's receive window
		 * filled, send() blocked INSIDE the game loop, the match froze for a few
		 * seconds, and the peer then timed us out and dropped the session. */
		MpSetNonBlocking(s, 1);
		MpTuneConn(s);
		gConn[idx].sock = s;
		gConn[idx].hostSide = 1;
		gConn[idx].lastRecvMs = MpClockMs();
		MpPeerName(s, gConn[idx].peer, sizeof gConn[idx].peer);

		if (gMpCtx) gMpCtx->jer_log(gMpCtx, "[mp] peer %s connected (awaiting handshake)\n",
			gConn[idx].peer);

		/* NOT MpConnEvent here: the master's reachability prober (and any port
		 * scanner) opens a bare TCP connect to this port every few seconds and closes
		 * it without a byte. Announcing each one on the console made a listed host
		 * look like it was flapping with the master. A real peer is announced as
		 * soon as its handshake arrives. */
	}
}

/* ------------------------------------------------------------------ */
/* Client: join state + the asynchronous connect plumbing              */
/*                                                                     */
/* The frontend must never freeze on a join, so the UI path starts the  */
/* connect and lets MpClientConnectPoll() finish it on a later frame,   */
/* while the menu shows "Connecting to <host>:<port>...".               */
/* ------------------------------------------------------------------ */
static SOCKET gConnectingSock = INVALID_SOCKET;
char   gConnectingHost[64];
int    gConnectingPort;
static unsigned long gConnectingSinceMs;
static int    gJoinState = MP_JOIN_IDLE;

int MpJoinState(void)
{
	return gJoinState;
}

void MpJoinStateSet(int state)
{
	gJoinState = state;

	/* The connection was accepted: the retries did their job (or none were needed), so the
	 * next join starts counting from one again. Done HERE rather than at the WELCOME handler
	 * because this is the single setter for the join state, so no path can reach READY
	 * without clearing it. */
	if (state == MP_JOIN_READY)
		MpJoinRetryClear();
}

const char* MpJoinTarget(void)
{
	return gConnectingHost;
}

int MpJoinTargetPort(void)
{
	return gConnectingPort;
}

/* Join retries (see MpJoinFail): the statics live here, above MpClientDisconnect, because
 * that function cancels a pending retry. */
#define MP_JOIN_RETRY_MS	1200

int gJoinAttempt;		/* 1..MP_JOIN_ATTEMPTS for the target being tried */
unsigned long gJoinRetryAtMs;	/* a retry is due at this time, 0 = none pending */

/* The connection was accepted: the retries did their job (or none were needed), so the next
 * join starts counting from one again. Called where the join state goes READY, and from the
 * join entry point. NOT from the connect itself - the retry path goes through there, and
 * resetting it there would make the retries endless. */
void MpJoinRetryClear(void)
{
	gJoinAttempt = 0;
	gJoinRetryAtMs = 0;
}

static void MpClientConnectCancel(void)
{
	MpCloseSock(&gConnectingSock);
}

/* ------------------------------------------------------------------ */
/* Client: disconnect                                                   */
/* ------------------------------------------------------------------ */
/* The join itself is always ASYNCHRONOUS (MpClientConnectBegin +
 * MpClientConnectPoll), so the frontend can show "Connecting to ..." instead of
 * freezing; there is no blocking connect variant. */

void MpClientDisconnect(void)
{
	int i;

	/* A cancelled or abandoned join must not come back to life: a retry the last failed
	 * attempt asked for would otherwise fire ~1.2 s later, reconnecting to a server the
	 * player has walked away from - and if they have since started HOSTING, the retry's
	 * handover would tear that new session down. Clear the PENDING RETRY only; the attempt
	 * count stays, because clearing it here would make the retries endless (the retry path
	 * comes through this function too). */
	gJoinRetryAtMs = 0;

	if (gMpCtx != NULL)
	{
		MpConnEvent("disconnecting (client side)", -1, "deliberate");

		gMpCtx->jer_log(gMpCtx, "[mp] MpClientDisconnect (closing our link)\n");
	}

	MpClientConnectCancel();	/* abandon an in-flight connect too */

	for (i = 0; i < MP_MAX_PLAYERS; i++)
	{
		if (gConn[i].used && !gConn[i].hostSide)
		{
			MpCloseSock(&gConn[i].sock);
			gConn[i].used = 0;
			gConn[i].rbufLen = 0;
		}
	}

	gMp.connected = 0;
	gJoinState = MP_JOIN_IDLE;
}

/* Is this something we can dial? A dotted-quad IPv4 or a DNS name -- both are
 * resolved by MpResolveHost. This is only a SANITY check (non-empty, no
 * whitespace, not absurdly long), because whether a name actually EXISTS is the
 * resolver's answer and can only be had at connect time. */
int MpIsValidAddress(const char* host)
{
	size_t i;

	if (host == NULL || host[0] == '\0' || strlen(host) >= 128)
		return 0;

	for (i = 0; host[i] != '\0'; i++)
	{
		/* a name may carry letters, digits, dots, hyphens and an inline :port;
		 * whitespace or a slash is a paste or typing mistake every time */
		if (host[i] == ' ' || host[i] == '\t' || host[i] == '/' || host[i] == '\\')
			return 0;
	}

	return 1;
}

/* Resolve `host` (a dotted-quad IPv4 or a DNS name) plus `port` into `out`.
 *
 * A literal IPv4 is taken directly, which keeps LAN peers and the
 * discovery-derived addresses off the resolver entirely. Anything else goes
 * through getaddrinfo -- the only reason this module can be pointed at a NAME at
 * all, and what makes "join myhost.ddns.net" work.
 *
 * getaddrinfo BLOCKS: a DNS server that is slow or unreachable stalls for seconds,
 * and the game loop must not. So the answer is cached per host string -- a retry
 * (MP_JOIN_ATTEMPTS) or a reconnect re-uses it rather than re-querying, and the
 * lookup therefore happens once, where the join is started (a menu press or -join),
 * never on the frame path.
 *
 * Returns 1 and fills `out` on success, 0 if the name does not resolve. */
int MpResolveHost(const char* host, int port, struct sockaddr_in* out)
{
	static char cachedHost[128];
	static struct in_addr cachedAddr;

	struct in_addr literal;

	if (host == NULL || host[0] == '\0')
		return 0;

	memset(out, 0, sizeof(*out));
	out->sin_family = AF_INET;
	out->sin_port = htons((unsigned short)(port > 0 ? port : gMp.config.port));

	/* NOTE: inet_addr also rejects the all-ones address, which nothing sensible
	 * would dial; everything else non-numeric falls through to the resolver. */
	literal.s_addr = inet_addr(host);
	if (literal.s_addr != INADDR_NONE)
	{
		out->sin_addr = literal;
		return 1;
	}

	if (cachedAddr.s_addr != 0 && strcmp(cachedHost, host) == 0)
	{
		out->sin_addr = cachedAddr;
		return 1;
	}

	{
		struct addrinfo hints;
		struct addrinfo* res = NULL;
		int rc;

		memset(&hints, 0, sizeof(hints));
		hints.ai_family = AF_INET;		/* the transport is IPv4-only */
		hints.ai_socktype = SOCK_STREAM;
		hints.ai_flags = AI_ADDRCONFIG;		/* no IPv6 here: skip AAAA lookups */

		rc = getaddrinfo(host, NULL, &hints, &res);

		if (rc != 0 || res == NULL)
		{
			/* name the true cause here: the caller can only see "no socket" */
			if (gMpCtx != NULL)
				gMpCtx->jer_log(gMpCtx, "[mp] '%s' does not resolve (getaddrinfo %d)\n", host, rc);

			return 0;
		}

		out->sin_addr = ((struct sockaddr_in*)res->ai_addr)->sin_addr;

		snprintf(cachedHost, sizeof(cachedHost), "%s", host);
		cachedAddr = out->sin_addr;

		freeaddrinfo(res);
		return 1;
	}
}

/* A socket set up for `host:port` (already non-blocking, ready for connect). */
static SOCKET MpClientSocket(const char* host, int port, struct sockaddr_in* out)
{
	struct sockaddr_in addr;
	SOCKET s;
	int one = 1;

	/* resolved BEFORE the socket exists: an unresolvable name is a reporting
	 * error, not something to open a handle for */
	if (!MpResolveHost(host, port, &addr))
		return INVALID_SOCKET;

	s = socket(AF_INET, SOCK_STREAM, 0);
	if (s == INVALID_SOCKET)
		return INVALID_SOCKET;

	setsockopt(s, SOL_SOCKET, SO_REUSEADDR, (const char*)&one, sizeof(one));

	*out = addr;

	MpSetNonBlocking(s, 1);

	return s;
}

/* The connect succeeded: adopt the socket as the host connection and start
 * the handshake. Still CONNECTING until the host answers with a WELCOME. */
static int MpClientAdopt(SOCKET s, const char* host, int port)
{
	int idx;

	/* NON-BLOCKING: the send path queues what the socket will not take yet, and
	 * a blocking send() would stall the game loop whenever the host's receive
	 * window fills (the "freezes for a few seconds" symptom). */
	MpSetNonBlocking(s, 1);
	MpTuneConn(s);

	idx = MpAllocConn();
	if (idx < 0)
	{
		closesocket(s);
		return 0;
	}

	gConn[idx].sock = s;
	gConn[idx].hostSide = 0;
	gConn[idx].playerId = 0;	/* the host */
	gConn[idx].lastRecvMs = MpClockMs();
	MpPeerName(s, gConn[idx].peer, sizeof gConn[idx].peer);
	gConn[idx].hsStage = MP_HS_CONNECTED;

	gMp.connected = 1;
	gJoinState = MP_JOIN_CONNECTING;

	if (gMpCtx) gMpCtx->jer_log(gMpCtx, "[mp] connected to %s:%d\n", host, port);

	MpConnEvent("connected (outbound)", idx, "TCP established");

	MpSendHello();
	gConn[idx].hsStage = MP_HS_HELLO_SENT;

	MpConnEvent("sent HELLO", idx, "awaiting WELCOME");

	if (gMpCtx) gMpCtx->jer_log(gMpCtx, "[mp] HELLO sent to %s, awaiting WELCOME\n",
		gConn[idx].peer[0] ? gConn[idx].peer : host);

	return 1;
}

/* The attempt is over and it failed: drop the socket. Before reporting a failure to the
 * player, TRY AGAIN - the user asked for this after a launch where the connect failed
 * once and had to be fixed by hand in the menu:
 *
 *   "give two additional retries so the game tries to connect a total of 3 times before
 *    saying it failed to connect - i think sometimes the tests fail prematurely and i have
 *    to intervene by manually navigating the menu on the client to connect"
 *
 * A failed attempt leaves no state behind (MpClientConnectCancel drops the socket), so a
 * retry is safe. The toast and the permanent failure only come after the LAST attempt, so a
 * retry is silent apart from the log -- otherwise a transient failure would still read as a
 * failure to the player. The counter is 0-based and the guard adds one, so the total is
 * exactly MP_JOIN_ATTEMPTS (the first version retried one time too many and logged
 * "attempt 4 of 3"). */
static void MpJoinFail(const char* why)
{
	MpClientConnectCancel();

	if (gJoinAttempt + 1 < MP_JOIN_ATTEMPTS)
	{
		gJoinAttempt++;
		gJoinRetryAtMs = MpNowMs() + MP_JOIN_RETRY_MS;

		if (gMpCtx)
			gMpCtx->jer_log(gMpCtx,
				"[mp] join attempt %d of %d to %s:%d failed (%s) - retrying in %d ms\n",
				gJoinAttempt, MP_JOIN_ATTEMPTS, gConnectingHost, gConnectingPort,
				why, MP_JOIN_RETRY_MS);

		return;		/* not a failure yet: the UI keeps showing "Connecting..." */
	}

	gJoinRetryAtMs = 0;
	gJoinState = MP_JOIN_FAILED;

	if (gMp.role == MP_ROLE_CLIENT)
		gMp.role = MP_ROLE_NONE;

	jer_error("Could not join the server at %s:%d", gConnectingHost, gConnectingPort);
	jer_console_log("join failed: %s:%d (%s)", gConnectingHost, gConnectingPort, why);

	MpConnEvent("join FAILED", -1, why);

	if (gMpCtx)
		gMpCtx->jer_log(gMpCtx, "[mp] join FAILED: could not reach %s:%d (%s)\n",
			gConnectingHost, gConnectingPort, why);
}

int MpClientConnectBegin(const char* host, int port)
{
	struct sockaddr_in addr;
	SOCKET s;
	int rc;

	/* A manual connect cancels any pending retry, but does NOT reset the attempt count: the
	 * retry path comes through here too, and resetting it here would make the retries
	 * endless. A fresh, user-initiated join clears the count itself (MpJoinRetryClear). */
	gJoinRetryAtMs = 0;

	if (!gNetStarted && !MpNetStart())
		return 0;

	/* A JOIN IS A HANDOVER, NOT A CONFLICT.
	 *
	 * This refused outright at first, and that broke a legitimate reconnect: once an
	 * instance has hosted, `listenersUp` stays set (nothing closes the listener on the
	 * way back to the frontend), so every later join was turned away with "this machine
	 * is already hosting" - an instance that had ever hosted could never join again.
	 * Measured by the user: "the first join worked correctly but i couldnt reconnect".
	 *
	 * Stopping the local hosting first also removes the self-join this guard exists for:
	 * an instance cannot connect to a listener of its own that is no longer there, so
	 * "Lost the server (WELCOME received, awaiting the level)" - one process hosting and
	 * joining itself - cannot happen either. */
	if (gMp.listenersUp || gMp.role == MP_ROLE_HOST)
	{
		if (gMpCtx != NULL)
			gMpCtx->jer_log(gMpCtx,
				"[mp] joining %s:%d - stopping the local hosting first (a join takes over from it)\n",
				host != NULL ? host : "?", port);

		MpHostEnd();
		MpDiscoveryStop();

		gMp.role = MP_ROLE_NONE;
		gMp.connected = 0;
	}

	MpClientDisconnect();	/* also cancels any earlier attempt */

	/* Recorded BEFORE the socket, because the failure paths below report
	 * "%s:%d" and would otherwise name nothing (and the pre-connect log should
	 * name the same thing the connection will). */
	snprintf(gConnectingHost, sizeof(gConnectingHost), "%s", host != NULL ? host : "");
	gConnectingPort = port > 0 ? port : gMp.config.port;

	s = MpClientSocket(host, port, &addr);
	if (s == INVALID_SOCKET)
	{
		/* MpResolveHost logs WHICH it was (no socket, or a name that does not
		 * resolve). Either way this is FINAL rather than parked in the retry path:
		 * a name that does not resolve will not resolve 1.2 seconds from now, and
		 * making the player wait through MP_JOIN_ATTEMPTS for it is worse than
		 * telling them at once. */
		gJoinAttempt = MP_JOIN_ATTEMPTS - 1;
		MpJoinFail("could not resolve the address");
		return 0;
	}

	gConnectingSinceMs = MpClockMs();
	gJoinState = MP_JOIN_CONNECTING;

	if (gMpCtx)
		gMpCtx->jer_log(gMpCtx, "[mp] connecting to %s:%d\n", gConnectingHost, gConnectingPort);

	rc = connect(s, (struct sockaddr*)&addr, sizeof(addr));

	if (rc == 0)
	{
		/* connected on the spot (loopback usually does) */
		MpClientAdopt(s, gConnectingHost, gConnectingPort);
		return 1;
	}

	/* refused/timeout is NOT an error here: a non-blocking connect reports it
	 * through select() in a moment, which is what keeps the frontend alive */
	gConnectingSock = s;

	return 1;
}

void MpClientConnectPoll(unsigned long now)
{
	fd_set wfds, efds;
	struct timeval tv;
	int err = 0;
#ifdef _WIN32
	int elen = (int)sizeof(err);
#else
	socklen_t elen = sizeof(err);
#endif

	if (gConnectingSock == INVALID_SOCKET)
		return;

	FD_ZERO(&wfds);
	FD_SET(gConnectingSock, &wfds);
	FD_ZERO(&efds);
	FD_SET(gConnectingSock, &efds);
	tv.tv_sec = 0;
	tv.tv_usec = 0;

	if (select((int)gConnectingSock + 1, NULL, &wfds, &efds, &tv) <= 0)
	{
		/* not resolved yet -- only give up after the bounded wait */
		if (MpElapsedMs(now, gConnectingSinceMs) > (unsigned long)MP_CONNECT_TIMEOUT_MS)
			MpJoinFail("timed out");

		return;
	}

	if (FD_ISSET(gConnectingSock, &wfds) || FD_ISSET(gConnectingSock, &efds))
	{
		if (getsockopt(gConnectingSock, SOL_SOCKET, SO_ERROR, (char*)&err, &elen) == 0 && err == 0)
		{
			SOCKET done = gConnectingSock;
			gConnectingSock = INVALID_SOCKET;
			MpClientAdopt(done, gConnectingHost, gConnectingPort);
		}
		else
		{
			MpJoinFail("connection refused");
		}
	}
}

/* ------------------------------------------------------------------ */
/* Framed send                                                         */
/* ------------------------------------------------------------------ */
/* The round trip to the peer playing `playerId`, or 0 if unknown. The host is
 * the only side that has one for everybody, so it is the host's measurement that
 * travels in the roster. */
int MpPingForPlayer(int playerId)
{
	int i;

	for (i = 0; i < MP_MAX_PLAYERS; i++)
	{
		if (gConn[i].used && gConn[i].playerId == playerId)
			return (int)gConn[i].pingMs;
	}

	return 0;
}

/* Record a PONG's round trip against the peer that owns this connection. */
void MpConnSetPing(int idx, unsigned long ms)
{
	if (idx >= 0 && idx < MP_MAX_PLAYERS && gConn[idx].used)
		gConn[idx].pingMs = ms;
}

/* Everything the on-screen readout needs about one peer's link, or 0 if we hold
 * no connection for that player id. */
int MpPeerStats(int playerId, MP_PEER_STATS* out)
{
	int i;
	unsigned long now = MpClockMs();

	if (out == NULL)
		return 0;

	memset(out, 0, sizeof(*out));

	for (i = 0; i < MP_MAX_PLAYERS; i++)
	{
		if (!gConn[i].used || gConn[i].playerId != playerId)
			continue;

		out->rxBytes = gConn[i].rxBytes;
		out->txBytes = gConn[i].txBytes;
		out->pingMs = (int)gConn[i].pingMs;
		out->linkMs = (now > gConn[i].acceptedMs) ? (now - gConn[i].acceptedMs) : 1;
		out->lossPct = gConn[i].lossPct;	/* frames with no data from this peer */

		return 1;
	}

	return 0;
}

int MpSendConn(int idx, const char* tag, int flags, const void* payload, int len)
{
	unsigned char buf[MP_ENVELOPE_SIZE + MP_SEND_BUF];
	MP_ENVELOPE env;

	if (idx < 0 || idx >= MP_MAX_PLAYERS || !gConn[idx].used)
		return 0;

	if (len < 0) len = 0;
	if (len > MP_SEND_BUF)
		return 0;

	env.len = (uint32_t)(8 + len);
	memcpy(env.tag, tag, 4);
	env.version = (uint8_t)MP_PROTO_VERSION;
	env.flags = (uint8_t)flags;
	env.spare = 0;

	memcpy(buf, &env, MP_ENVELOPE_SIZE);
	if (len > 0)
		memcpy(buf + MP_ENVELOPE_SIZE, payload, len);

	return MpSendRaw(idx, buf, MP_ENVELOPE_SIZE + len);
}

int MpHostBroadcast(const char* tag, int flags, const void* payload, int len)
{
	int i, sent = 0;

	for (i = 0; i < MP_MAX_PLAYERS; i++)
	{
		if (gConn[i].used && gConn[i].hostSide)
			sent += MpSendConn(i, tag, flags, payload, len);
	}

	return sent;
}

/* Broadcast to every HOST-side connection EXCEPT one. The host uses this to pass
 * a client's car state on to the OTHER clients: in the owner-authoritative model
 * each machine sends only its own car, so the host is the hub that fans them out. */
int MpHostRelay(int exceptConn, const char* tag, int flags, const void* payload, int len)
{
	int i, sent = 0;

	for (i = 0; i < MP_MAX_PLAYERS; i++)
	{
		if (i == exceptConn)
			continue;
		if (gConn[i].used && gConn[i].hostSide)
			sent += MpSendConn(i, tag, flags, payload, len);
	}

	return sent;
}

int MpSendToHost(const char* tag, int flags, const void* payload, int len)
{
	int i;

	for (i = 0; i < MP_MAX_PLAYERS; i++)
	{
		if (gConn[i].used && !gConn[i].hostSide)
			return MpSendConn(i, tag, flags, payload, len);
	}

	return 0;
}

int MpConnFindByPlayer(int playerId)
{
	int i;

	for (i = 0; i < MP_MAX_PLAYERS; i++)
	{
		if (gConn[i].used && gConn[i].hostSide && gConn[i].playerId == playerId)
			return i;
	}

	return -1;
}

void MpConnAssignPlayer(int connIndex, int playerId)
{
	if (connIndex >= 0 && connIndex < MP_MAX_PLAYERS)
		gConn[connIndex].playerId = playerId;
}

int MpConnPlayerId(int connIndex)
{
	if (connIndex >= 0 && connIndex < MP_MAX_PLAYERS && gConn[connIndex].used)
		return gConn[connIndex].playerId;

	return -1;
}

int MpPeerCount(void)
{
	int i, n = 0;

	for (i = 0; i < MP_MAX_PLAYERS; i++)
	{
		if (gConn[i].used && gConn[i].hostSide)
			n++;
	}

	return n;
}
