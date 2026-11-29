/*
 * net/mp_net_online.c -- the master's list: advertisement state, JSON reader, fetch
 *
 * Part of the transport (see mp_net.c and net/mp_net_int.h).
 */
#include "net/mp_net_int.h"

/* ------------------------------------------------------------------ */
/* The discovery server (master): the Online browser's list            */
/* ------------------------------------------------------------------ */
/* An internet host is not on our broadcast domain, so the LAN beacon cannot
 * find it: the list is FETCHED from the master (tools/servers/masterserver) and
 * kept here, separately from gServers -- MpDiscoveryStop wipes those on every
 * browse stop, and this list must survive one.
 *
 * The same three rules the session sockets follow apply, for the same reasons:
 *
 *   - the socket is NON-blocking and the fetch is a state machine driven from
 *     the frame poll, so a slow or dead master cannot stall the frontend;
 *   - getaddrinfo BLOCKS, so the name is resolved ONCE in MpOnlineSetMaster,
 *     which a menu press or a config change calls -- never the frame path;
 *   - the reply is read by a FIXED-SUBSET JSON reader with bounded buffers. A
 *     general JSON parser is a lot of code to trust for six fields, and a reply
 *     it cannot follow must leave the previous list ALONE rather than leave a
 *     half-replaced one behind.
 */


SOCKET gOnlineSock = INVALID_SOCKET;
static struct sockaddr_in gOnlineAddr;
/* ONE socket and one state machine carry every master request -- the browser's
 * fetch and the advertisement's register/heartbeat/unregister -- so they are
 * serialised rather than racing over two connections. What the socket is being
 * used for decides how a finished reply is handled. */

int  gOnlineKind;
int  gOnlineState = MP_ONLINE_OFF;
unsigned long gOnlineSinceMs;
char gOnlineReq[512];		/* a GET fits in 320; a register POST does not */
int  gOnlineReqLen, gOnlineReqSent;
char gOnlineBuf[MP_ONLINE_BUF_SIZE];
int  gOnlineLen;
MP_ONLINE_SERVER gOnline[MP_ONLINE_MAX];
int  gOnlineCount;
static int  gOnlineRetries;		/* early failures already retried */
unsigned long gOnlineRetryAtMs;	/* when the next try is due */
static int  gOnlineEverReady;		/* one fetch has completed: stop excusing */

/* Is the server browser on screen? NOTHING talks to the master for a LISTING
 * unless it is: the game used to resolve the discovery server and fetch at module
 * activation, so every launch -- single-player included -- made a DNS lookup and an
 * HTTP request for a screen nobody opened, and kept retrying. The banner-advertise
 * path is separate and unaffected: a host lists itself whether or not it is looking
 * at the browser, because that is the point of hosting. */
int  gOnlineWatching;

/* The configured master, kept unresolved until something needs to dial it. The name
 * used to be resolved in MpOnlineSetMaster, i.e. at module ACTIVATION -- a BLOCKING
 * getaddrinfo on every launch, single-player included, for a server most launches
 * never speak to. */
char gOnlineName[128];
static int  gOnlinePort;
static int  gOnlineAddrOk;
unsigned gOnlineRev;

/* The master's greeting. It rides in the same /v1/servers body (no second
 * request), and `rev` moves only when the TEXT changes so a browser that refreshes
 * every few seconds does not repeat the same line. */
char gOnlineMotd[192];
unsigned gOnlineMotdRev;
unsigned char gOnlineMotdR = 240, gOnlineMotdG = 240, gOnlineMotdB = 240;
char gOnlineError[96];
char gOnlineUrl[160];		/* what the config said, for the log */
char gOnlineHostHdr[160];	/* host:port, for the request's Host: */

/* Defined with the ping probe below, and used by the parse (a new list invalidates
 * every measurement) and by MpOnlineReset. */

/* --- the advertisement (this host, on that master) ------------------- */
int  gAdvertOn;			/* a session is live and we mean to list it */
int  gAdvertRegistered;		/* we hold a token */
int  gAdvertBusy;			/* a request of ours is in flight */
char gAdvertToken[40];		/* the master's handle for our entry */
char gAdvertName[32];
int  gAdvertPort, gAdvertCity, gAdvertGamemode, gAdvertRules;
int  gAdvertPlayers, gAdvertMaxPlayers = 8, gAdvertInProgress;
unsigned long gAdvertNextMs;	/* when the next beat (or retry) is due */
void MpAdvertReply(int status, const char* body);
const char* gAdvertWhy = "";	/* the last thing that went wrong, for the log */
char gAdvertWhyBuf[64];		/* a socket-level failure, copied (MpOnlineFail's text) */
int  gAdvertReach = -1;		/* the master's own probe of our port: -1 unknown, 0 down, 1 up */
int  gAdvertListed = -1;		/* -1 unchecked, 0 missing from the list, 1 on it */
char gAdvertSeenHost[64];	/* the host field our own row carries on the master */
unsigned long gAdvertVerifyMs;	/* when the next list check is due (0 = none) */

/* --- a fixed-subset JSON reader ------------------------------------ */

static const char* MpJsonSkipWs(const char* p, const char* end)
{
	while (p < end && (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n'))
		p++;

	return p;
}

/* The value of "key" within [obj, end), or NULL. A key that is not followed by a
 * colon is skipped and the search continues, so a nested object cannot hide a
 * later match. */
const char* MpJsonValue(const char* obj, const char* end, const char* key)
{
	char pat[40];
	size_t klen = strlen(key);
	const char* p = obj;

	if (klen + 3 > sizeof(pat))
		return NULL;

	pat[0] = '"';
	memcpy(pat + 1, key, klen);
	pat[klen + 1] = '"';
	pat[klen + 2] = '\0';

	while (p < end)
	{
		const char* hit = strstr(p, pat);

		if (hit == NULL || hit >= end)
			return NULL;

		hit = MpJsonSkipWs(hit + klen + 2, end);

		if (hit < end && *hit == ':')
		{
			hit = MpJsonSkipWs(hit + 1, end);

			return (hit < end) ? hit : NULL;
		}

		p = hit;
	}

	return NULL;
}

int MpJsonInt(const char* obj, const char* end, const char* key, int def)
{
	const char* v = MpJsonValue(obj, end, key);
	char* stop = NULL;
	long n;

	if (v == NULL)
		return def;

	n = strtol(v, &stop, 10);

	if (stop == v || stop > end)
		return def;

	return (int)n;
}

/* A JSON string into `out`. Escapes are unescaped one character deep, which is
 * all a server name needs; a name can never overrun `out`. */
void MpJsonStr(const char* obj, const char* end, const char* key, char* out, size_t n)
{
	const char* v = MpJsonValue(obj, end, key);
	size_t w = 0;

	if (n > 0)
		out[0] = '\0';

	if (v == NULL || *v != '"' || n == 0)
		return;

	v++;

	while (v < end && *v != '"' && w + 1 < n)
	{
		if (*v == '\\' && (v + 1) < end)
			v++;

		out[w++] = *v++;
	}

	out[w] = '\0';
}

/* The matching '}' for the '{' at `p`, or NULL. Strings are skipped, so a brace
 * inside a name cannot end the object early. */
const char* MpJsonObjectEnd(const char* p, const char* end)
{
	int depth = 0, inStr = 0;

	while (p < end)
	{
		char c = *p++;

		if (inStr)
		{
			if (c == '\\')
			{
				p++;
				continue;
			}

			if (c == '"')
				inStr = 0;

			continue;
		}

		if (c == '"')
			inStr = 1;
		else if (c == '{')
			depth++;
		else if (c == '}')
		{
			if (--depth == 0)
				return p - 1;
		}
	}

	return NULL;
}

/* Replace the list from a reply BODY. Returns 0 -- and changes nothing -- if the
 * body is not the shape the master documents. */
int MpOnlineParse(const char* body)
{
	MP_ONLINE_SERVER tmp[MP_ONLINE_MAX];
	const char* end = body + strlen(body);
	const char* arr = MpJsonValue(body, end, "servers");
	const char* p;
	int count = 0;

	if (arr == NULL || *arr != '[')
		return 0;

	p = arr + 1;

	while (p < end && *p != ']' && count < MP_ONLINE_MAX)
	{
		const char* close;
		MP_ONLINE_SERVER* s;

		if (*p != '{')
		{
			p++;
			continue;
		}

		close = MpJsonObjectEnd(p, end);

		if (close == NULL)
			return 0;		/* truncated */

		s = &tmp[count];
		memset(s, 0, sizeof(*s));

		MpJsonStr(p, close, "name", s->name, sizeof(s->name));
		MpJsonStr(p, close, "host", s->host, sizeof(s->host));
		s->port = MpJsonInt(p, close, "port", 0);
		s->players = MpJsonInt(p, close, "players", 0);
		s->maxPlayers = MpJsonInt(p, close, "maxPlayers", 0);
		s->city = MpJsonInt(p, close, "city", 0);
		s->rules = MpJsonInt(p, close, "rules", 0);
		s->gamemode = MpJsonInt(p, close, "gamemode", MP_GAMEMODE_TAKEADRIDE);

		/* a row with nowhere to connect to is not a row */
		if (s->host[0] != '\0' && s->port > 0 && s->port <= 65535)
			count++;

		p = close + 1;
	}

	/* The master's greeting, from the SAME body (no second request). Both keys are
	 * optional: a master that says nothing prints nothing. An unparsable colour
	 * keeps the previous one rather than going black, which would be unreadable. */
	{
		char txt[sizeof(gOnlineMotd)];
		char col[16];

		MpJsonStr(body, end, "motd", txt, sizeof(txt));
		MpJsonStr(body, end, "motdColor", col, sizeof(col));

		if (strcmp(txt, gOnlineMotd) != 0)
		{
			snprintf(gOnlineMotd, sizeof(gOnlineMotd), "%s", txt);
			gOnlineMotdRev++;		/* a NEW line is worth saying again */
		}

		if (col[0] == '#' && strlen(col + 1) >= 6)
		{
			unsigned long v = strtoul(col + 1, NULL, 16);

			gOnlineMotdR = (unsigned char)((v >> 16) & 0xFF);
			gOnlineMotdG = (unsigned char)((v >> 8) & 0xFF);
			gOnlineMotdB = (unsigned char)(v & 0xFF);
		}
	}

	memcpy(gOnline, tmp, (size_t)count * sizeof(tmp[0]));

	/* a new list means new addresses: every measurement is now about a row that
	 * no longer exists, so the probes start again */
	MpOnlinePingReset();

	/* the ROW COUNT is what a menu has to rebuild for; the values inside a row
	 * are read live by the draw, so they need no revision of their own */
	if (count != gOnlineCount)
		gOnlineRev++;

	gOnlineCount = count;

	/* one fetch has now worked, so an early-race excuse no longer applies */
	gOnlineEverReady = 1;
	gOnlineRetries = 0;
	gOnlineRetryAtMs = 0;

	return 1;
}

/* --- the fetch ------------------------------------------------------ */

/* Until one fetch has COMPLETED, a failure is not a verdict: the first attempt
 * happens at module activation, where Winsock is not up yet and the socket call
 * itself fails ("could not open a socket"), and a cold resolver fails its first
 * lookup too. Both looked identical from the player's side -- "cannot be reached",
 * then a list, with no click in between -- so an early failure retries a few times
 * before it is believed. A server that really is unreachable still ends in the
 * same toast, three retries and nine seconds later. */
#define MP_ONLINE_RETRIES		3
#define MP_ONLINE_RETRY_MS		3000

/* How old a listing may be before reopening the browser refreshes it. Short, because
 * a player who opens the screen wants the current list; the point of the rest of this
 * is that NOTHING happens while the screen is closed. */

void MpOnlineClose(void)
{
	MpCloseSock(&gOnlineSock);
	gOnlineReqSent = 0;
}

void MpOnlineFail(const char* why)
{
	MpOnlineClose();

	/* whatever we were sending did not arrive; the advertisement retries later and
	 * the session carries on either way */
	gAdvertBusy = 0;

	if (gAdvertOn)
	{
		gAdvertNextMs = MpNowMs() + MPI_ADVERT_RETRY_MS;

		/* a failed register is a failed listing; a failed beat or list check only
		 * means we do not know right now */
		if (gOnlineKind == MPI_REQ_VERIFY)
			gAdvertVerifyMs = MpNowMs() + MPI_ADVERT_RETRY_MS;
		else if (!gAdvertRegistered)
		{
			snprintf(gAdvertWhyBuf, sizeof(gAdvertWhyBuf), "%s", why);
			gAdvertWhy = gAdvertWhyBuf;
		}
	}

	snprintf(gOnlineError, sizeof(gOnlineError), "%s", why);

	if (!gOnlineEverReady && gOnlineRetries < MP_ONLINE_RETRIES)
	{
		gOnlineRetries++;
		gOnlineState = MP_ONLINE_CONNECTING;	/* still trying: no alarm yet */
		gOnlineRetryAtMs = MpNowMs() + MP_ONLINE_RETRY_MS;

		if (gMpCtx != NULL)
			gMpCtx->jer_log(gMpCtx, "[mp] discovery server %s: %s -- retrying (%d/%d)\n",
				gOnlineHostHdr, why, gOnlineRetries, MP_ONLINE_RETRIES);

		return;
	}

	gOnlineState = MP_ONLINE_FAILED;

	if (gMpCtx != NULL)
		gMpCtx->jer_log(gMpCtx, "[mp] discovery server %s: %s\n", gOnlineHostHdr, why);

	/* A HOST whose listing never landed should be told so, not left to wonder why
	 * the game is not on the Online board. The success case already says "master:
	 * listed as ..."; this is the failure half of that same report. */
	if (gAdvertOn && !gAdvertRegistered && gOnlineKind != MPI_REQ_VERIFY)
		jer_console_log("hosting: not listed online (%s) - LAN beacon still works", why);
}

void MpOnlineReset(void)
{
	MpOnlineClose();
	MpOnlinePingReset();
	gOnlineState = MP_ONLINE_OFF;
	gOnlineError[0] = '\0';
	gOnlineUrl[0] = '\0';
	gOnlineHostHdr[0] = '\0';
	gOnlineRetries = 0;
	gOnlineRetryAtMs = 0;
	gOnlineEverReady = 0;
	gOnlineName[0] = '\0';
	gOnlineAddrOk = 0;

	if (gOnlineCount > 0)
	{
		memset(gOnline, 0, sizeof(gOnline));
		gOnlineCount = 0;
		gOnlineRev++;
	}
}

/* Take the shared socket and send `req`. EVERY master request goes through here --
 * the browser's fetch and the advertisement's register/heartbeat/unregister -- so
 * there is one connect path, one timeout and one state machine to reason about.
 * Non-blocking: the connect itself completes in the poll. */
/* Resolve the configured master, once, when something is about to use it. Returns
 * 0 (and reports the failure the usual way) if there is nothing to resolve. */
static int MpOnlineEnsureAddr(void)
{
	if (gOnlineAddrOk)
		return 1;

	if (gOnlineName[0] == '\0')
		return 0;

	/* BLOCKING, and that is why it is here and not in the poll -- but only ever on
	 * the frame that is about to talk to the master, not on every launch. */
	if (!MpResolveHost(gOnlineName, gOnlinePort, &gOnlineAddr))
	{
		MpOnlineFail("the name does not resolve");
		return 0;
	}

	gOnlineAddrOk = 1;
	return 1;
}

void MpHttpKick(const char* req, int kind)
{
	SOCKET s;
	int rc;

	MpOnlineClose();
	gOnlineError[0] = '\0';

	s = socket(AF_INET, SOCK_STREAM, 0);

	if (!MpOnlineEnsureAddr())
		return;

	if (s == INVALID_SOCKET)
	{
		MpOnlineFail("could not open a socket");
		return;
	}

	MpSetNonBlocking(s, 1);

	rc = connect(s, (struct sockaddr*)&gOnlineAddr, sizeof(gOnlineAddr));

	if (rc != 0 && !MpWouldBlock())
	{
		MpCloseSock(&s);
		MpOnlineFail("connection refused");
		return;
	}

	gOnlineSock = s;

	snprintf(gOnlineReq, sizeof(gOnlineReq), "%s", req);

	gOnlineReqLen = (int)strlen(gOnlineReq);
	gOnlineReqSent = 0;
	gOnlineLen = 0;
	gOnlineSinceMs = MpNowMs();
	gOnlineKind = kind;
	gOnlineState = MP_ONLINE_CONNECTING;
}

/* Kick off (or retry) the fetch. The address is already resolved. */
void MpOnlineRefresh(void)
{
	char req[320];

	gOnlineRetries = 0;		/* an explicit refresh restarts the count */
	gOnlineRetryAtMs = 0;

	if (gOnlineHostHdr[0] == '\0')
	{
		/* An empty browser with no request on the wire looks, from outside, exactly
		 * like a master that never answered -- so name which one it is. */
		if (gMpCtx != NULL)
			gMpCtx->jer_log(gMpCtx,
				"[mp] online: nothing to fetch (no discovery server; name '%s')\n",
				gOnlineName);

		return;
	}

	snprintf(req, sizeof(req),
		"GET /v1/servers?limit=%d HTTP/1.1\r\n"
		"Host: %s\r\n"
		"User-Agent: jericho-mp\r\n"
		"Accept: application/json\r\n"
		"Connection: close\r\n"
		"\r\n",
		MP_ONLINE_MAX, gOnlineHostHdr);

	MpHttpKick(req, MPI_REQ_FETCH);
}

void MpOnlineSetMaster(const char* url)
{
	char host[128];
	const char* p;
	char* colon;
	/* the master's port, not the http default: a bare host used to dial 80, where
	 * nothing is listening, and the screen just said "contacting" until it gave up */
	int port = 8100;

	MpOnlineClose();
	gOnlineError[0] = '\0';
	gOnlineHostHdr[0] = '\0';

	if (url == NULL || url[0] == '\0')
	{
		gOnlineState = MP_ONLINE_OFF;
		gOnlineUrl[0] = '\0';
		return;
	}

	snprintf(gOnlineUrl, sizeof(gOnlineUrl), "%s", url);

	/* take a scheme and a path off, so both "master.example.com:8100" and
	 * "http://master.example.com:8100/v1" are usable as typed */
	p = url;

	if (strncmp(p, "http://", 7) == 0)
		p += 7;

	snprintf(host, sizeof(host), "%s", p);

	{
		char* slash = strchr(host, '/');

		if (slash != NULL)
			*slash = '\0';
	}

	colon = strrchr(host, ':');

	if (colon != NULL)
	{
		port = atoi(colon + 1);
		*colon = '\0';
	}

	if (host[0] == '\0' || port <= 0 || port > 65535)
	{
		MpOnlineFail("that is not a usable address");
		return;
	}

	snprintf(gOnlineHostHdr, sizeof(gOnlineHostHdr), "%s:%d", host, port);

	/* remember it; resolving waits until something is about to dial */
	snprintf(gOnlineName, sizeof(gOnlineName), "%s", host);
	gOnlinePort = port;
	gOnlineAddrOk = 0;
	gOnlineRetries = 0;
	gOnlineRetryAtMs = 0;

	if (gMpCtx != NULL)
		gMpCtx->jer_log(gMpCtx, "[mp] discovery server set to %s (from '%s')\n",
			gOnlineHostHdr, url);

	/* NOT MpOnlineRefresh(): configuring the address must not contact anything.
	 * The browser asks when it opens, and the advertise path resolves on demand. */
}
