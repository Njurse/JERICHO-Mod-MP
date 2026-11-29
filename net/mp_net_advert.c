/*
 * net/mp_net_advert.c -- advertising this host on the master
 *
 * Part of the transport (see mp_net.c and net/mp_net_int.h).
 */
#include "net/mp_net_int.h"

/* --- advertising this host on the master -----------------------------
 * The mirror of the fetch above: same socket, same state machine, same rules --
 * non-blocking, driven from the frame poll, never in the way of a session.
 *
 * Registered when a session starts HOSTING and unregistered when it ends. In
 * between a small heartbeat carries the live player count, because that is the
 * number a player picks a server by and a listing that says 1/8 while four are
 * playing is worse than none. A master we cannot reach costs one retry: the LAN
 * beacon needs no server at all, so nothing about hosting depends on this.
 */

/* A host name is free text and goes into JSON: the quote, the backslash and
 * control characters have to survive it, or the master answers 400 to a perfectly
 * good name like Bob's "good" game. */
static void MpJsonEscape(char* dst, size_t cap, const char* src)
{
	size_t o = 0;

	for (; src != NULL && *src != '\0' && o + 7 < cap; src++)
	{
		unsigned char c = (unsigned char)*src;

		if (c == '"' || c == '\\')
		{
			dst[o++] = '\\';
			dst[o++] = (char)c;
		}
		else if (c < 0x20)
		{
			o += (size_t)snprintf(dst + o, cap - o, "\\u%04x", c);
		}
		else
		{
			dst[o++] = (char)c;
		}
	}

	dst[(o < cap) ? o : (cap > 0 ? cap - 1 : 0)] = '\0';
}

static void MpAdvertPost(const char* path, const char* body, int kind)
{
	char req[512];

	snprintf(req, sizeof(req),
		"POST %s HTTP/1.1\r\n"
		"Host: %s\r\n"
		"User-Agent: jericho-mp\r\n"
		"Content-Type: application/json\r\n"
		"Content-Length: %d\r\n"
		"Connection: close\r\n"
		"\r\n"
		"%s",
		path, gOnlineHostHdr, (int)strlen(body), body);

	gAdvertBusy = 1;
	MpHttpKick(req, kind);
}

static void MpAdvertRegister(void)
{
	char name[128], body[320];

	MpJsonEscape(name, sizeof(name), gAdvertName);

	/* the same fields the beacon carries, so a browser can name this game from
	 * either source, plus the two counters only the master can show */
	snprintf(body, sizeof(body),
		"{\"name\":\"%s\",\"port\":%d,\"city\":%d,\"gamemode\":%d,\"rules\":%d,"
		"\"players\":%d,\"maxPlayers\":%d,\"inProgress\":%d,"
		"\"modsEnforced\":%d,\"modHash\":%u,\"protoVersion\":%d,\"sdkVersion\":%d}",
		name, gAdvertPort, gAdvertCity, gAdvertGamemode, gAdvertRules,
		gAdvertPlayers, gAdvertMaxPlayers, gAdvertInProgress,
		(int)gMp.config.modCheck, (unsigned)MpModHash(),
		MP_PROTO_VERSION, JERICHO_SDK_VERSION);

	MpAdvertPost("/v1/register", body, MPI_REQ_REGISTER);
}

static void MpAdvertHeartbeat(void)
{
	char body[160];

	snprintf(body, sizeof(body),
		"{\"token\":\"%s\",\"players\":%d,\"inProgress\":%d}",
		gAdvertToken, gAdvertPlayers, gAdvertInProgress);

	MpAdvertPost("/v1/heartbeat", body, MPI_REQ_HEARTBEAT);
}

static void MpAdvertUnregister(void)
{
	char body[96];

	snprintf(body, sizeof(body), "{\"token\":\"%s\"}", gAdvertToken);

	MpAdvertPost("/v1/unregister", body, MPI_REQ_UNREGISTER);
}

/* Our own row in a /v1/servers reply: same name and port as we registered. The
 * master fills "host" from the address it saw the register come from, which is
 * the host's public address as the internet sees it. */
static void MpAdvertVerifyReply(int status, const char* body)
{
	const char* end = body + strlen(body);
	const char* arr = MpJsonValue(body, end, "servers");
	const char* p;
	int found = 0;

	gAdvertVerifyMs = MpNowMs() + MPI_ADVERT_VERIFY_MS;

	if (status != 200 || arr == NULL || *arr != '[')
		return;				/* unknown, not "missing": keep the last verdict */

	for (p = arr + 1; p < end && *p != ']' && !found; )
	{
		const char* close;
		char name[MP_NAME_MAX], host[64];

		if (*p != '{')
		{
			p++;
			continue;
		}

		close = MpJsonObjectEnd(p, end);
		if (close == NULL)
			break;

		MpJsonStr(p, close, "name", name, sizeof(name));
		MpJsonStr(p, close, "host", host, sizeof(host));

		if (MpJsonInt(p, close, "port", 0) == gAdvertPort && strcmp(name, gAdvertName) == 0)
		{
			const char* r = MpJsonValue(p, close, "reachable");

			found = 1;
			snprintf(gAdvertSeenHost, sizeof(gAdvertSeenHost), "%s", host);
			gAdvertReach = (r == NULL || *r == 'n') ? -1 : (*r == 't') ? 1 : 0;
		}

		p = close + 1;
	}

	if (found != gAdvertListed)
	{
		if (found)
			jer_console_log("master: confirmed on the public list as %s:%d", gAdvertSeenHost, gAdvertPort);
		else
			jer_console_log("master: accepted the listing but it is NOT on the public list");

		if (gMpCtx != NULL)
			gMpCtx->jer_log(gMpCtx, "[mp] advertising: list check %s (seen as '%s')\n",
				found ? "found us" : "did NOT find us", gAdvertSeenHost);
	}

	gAdvertListed = found;

	if (!found)
		gAdvertReach = -1;
}

static void MpAdvertVerify(void)
{
	char req[320];

	snprintf(req, sizeof(req),
		"GET /v1/servers?limit=%d HTTP/1.1\r\n"
		"Host: %s\r\n"
		"User-Agent: jericho-mp\r\n"
		"Accept: application/json\r\n"
		"Connection: close\r\n"
		"\r\n",
		MP_ONLINE_MAX, gOnlineHostHdr);

	gAdvertBusy = 1;
	MpHttpKick(req, MPI_REQ_VERIFY);
}

int MpMasterAdvertiseReachable(void) { return gAdvertReach; }

int MpMasterAdvertiseStatus(const char** why, const char** seenHost, const char** master)
{
	if (why != NULL)
		*why = gAdvertWhy;
	if (seenHost != NULL)
		*seenHost = gAdvertSeenHost;
	if (master != NULL)
		*master = gOnlineHostHdr;

	if (!gAdvertOn)
		return MP_ADV_OFF;
	if (gMp.config.masterUrl[0] == '\0' || gOnlineHostHdr[0] == '\0')
		return MP_ADV_NO_MASTER;
	if (!gAdvertRegistered)
		return (gAdvertWhy[0] != '\0') ? MP_ADV_FAILED : MP_ADV_PENDING;
	if (gAdvertListed == 1)
		return MP_ADV_LISTED;
	if (gAdvertListed == 0)
		return MP_ADV_MISSING;

	return MP_ADV_ACKED;
}

static void MpAdvertReply(int status, const char* body)
{
	gAdvertBusy = 0;

	if (gOnlineKind == MPI_REQ_VERIFY)
	{
		MpAdvertVerifyReply(status, body);
		return;
	}

	if (status < 200 || status > 299)
	{
		/* A master that restarted or expired us answers a beat 404 unknown_token:
		 * register again instead of beating a dead token forever. */
		if (gOnlineKind == MPI_REQ_HEARTBEAT && status == 404)
		{
			gAdvertRegistered = 0;
			gAdvertToken[0] = '\0';
			gAdvertListed = -1;
			gAdvertSeenHost[0] = '\0';
			gAdvertNextMs = 0;
			jer_console_log("master: forgot this game - registering again");
			return;
		}

		gAdvertWhy = "the master refused it";
		jer_console_log("master: %s refused the listing", gOnlineHostHdr);
		gAdvertNextMs = MpNowMs() + MPI_ADVERT_RETRY_MS;

		if (gMpCtx != NULL)
			gMpCtx->jer_log(gMpCtx, "[mp] advertising: %s (HTTP %d)\n", gAdvertWhy, status);

		return;
	}

	if (gOnlineKind == MPI_REQ_REGISTER)
	{
		const char* t = strstr(body, "\"token\"");

		gAdvertNextMs = MpNowMs() + MPI_ADVERT_BEAT_MS;

		if (t != NULL)
		{
			const char* q = strchr(t + 7, '"');

			if (q != NULL)
			{
				const char* e = strchr(q + 1, '"');

				if (e != NULL && (size_t)(e - q - 1) < sizeof(gAdvertToken))
				{
					memcpy(gAdvertToken, q + 1, (size_t)(e - q - 1));
					gAdvertToken[e - q - 1] = '\0';
					gAdvertRegistered = 1;
				}
			}
		}

		if (gMpCtx != NULL)
			gMpCtx->jer_log(gMpCtx, "[mp] advertised on %s as %s:%d (%s)\n",
				gOnlineHostHdr, gAdvertName, gAdvertPort, MpModeName(gAdvertGamemode));

		/* ...and say so on SCREEN, in the left-hand console rows (the same place the
		 * version toast goes): the menu label that would carry this is capped at 32
		 * characters, which is why "contacting the discovery server..." arrives cut in
		 * half. The console has room for the whole sentence and keeps it for a moment. */
		jer_console_log("master: listed as %s", gAdvertName);

		/* the register reply carries the address the master saw us from */
		MpJsonStr(body, body + strlen(body), "host", gAdvertSeenHost, sizeof(gAdvertSeenHost));

		/* ACK is not presence: go and look for our own row */
		gAdvertWhy = "";
		gAdvertListed = -1;
		gAdvertVerifyMs = MpNowMs() + MPI_ADVERT_VERIFY_FIRST_MS;
	}
	else if (gOnlineKind == MPI_REQ_HEARTBEAT)
	{
		gAdvertNextMs = MpNowMs() + MPI_ADVERT_BEAT_MS;

	}
	else if (gOnlineKind == MPI_REQ_UNREGISTER)
	{
		gAdvertRegistered = 0;
		gAdvertToken[0] = '\0';

		if (gMpCtx != NULL)
			gMpCtx->jer_log(gMpCtx, "[mp] withdrawn from %s\n", gOnlineHostHdr);
	}
}

void MpMasterAdvertiseStart(const char* name, int port, int city, int gamemode, int rules)
{
	gAdvertOn = 1;
	gAdvertRegistered = 0;
	gAdvertBusy = 0;
	gAdvertToken[0] = '\0';
	gAdvertWhy = "";
	gAdvertListed = -1;
	gAdvertReach = -1;
	gAdvertSeenHost[0] = '\0';
	gAdvertVerifyMs = 0;
	snprintf(gAdvertName, sizeof(gAdvertName), "%s",
		(name != NULL && name[0] != '\0') ? name : "A game");
	gAdvertPort = port;
	gAdvertCity = city;
	gAdvertGamemode = gamemode;
	gAdvertRules = rules;
	gAdvertPlayers = 1;
	gAdvertMaxPlayers = MP_MAX_PLAYERS;
	gAdvertInProgress = gMp.running ? 1 : 0;
	gAdvertNextMs = 0;			/* due on the next poll */

	/* No master configured = no listing, on purpose: say so once on the console
	 * so a host is not left wondering why its game never shows up Online. The
	 * LAN beacon still runs. */
	if (gMp.config.masterUrl[0] == '\0')
		jer_console_log("hosting: LAN only - no discovery server set (master_url in mp.ini)");
}

void MpMasterAdvertiseCounts(int players, int inProgress)
{
	if (players > 0)
		gAdvertPlayers = players;

	gAdvertInProgress = inProgress ? 1 : 0;
}

void MpMasterAdvertiseStop(void)
{
	if (!gAdvertOn)
		return;

	gAdvertOn = 0;

	if (!gAdvertRegistered)
		return;

	/* Best effort. If the socket is busy, or the master is gone, the entry lapses on
	 * its own ttl -- nothing here is worth delaying a session teardown for. */
	if (gOnlineHostHdr[0] != '\0' && !gAdvertBusy
		&& gOnlineState != MP_ONLINE_CONNECTING && gOnlineState != MP_ONLINE_READING)
	{
		MpAdvertUnregister();
		return;
	}

	gAdvertRegistered = 0;
	gAdvertToken[0] = '\0';
}

void MpMasterAdvertisePoll(void)
{
	unsigned long now;

	/* nothing to do and nothing in flight */
	if (!gAdvertOn && !gAdvertBusy && !gAdvertRegistered)
		return;

	/* ONE request at a time on the socket shared with the browser's fetch */
	if (gOnlineState == MP_ONLINE_CONNECTING || gOnlineState == MP_ONLINE_READING)
		return;

	if (gAdvertBusy)
		gAdvertBusy = 0;			/* it finished; MpAdvertReply saw the answer */

	if (!gAdvertOn)
		return;

	if (gOnlineHostHdr[0] == '\0')
		return;					/* no master configured: LAN beacon only */

	now = MpNowMs();

	if (gAdvertRegistered && gAdvertVerifyMs != 0 && (long)(now - gAdvertVerifyMs) >= 0)
	{
		gAdvertVerifyMs = 0;			/* re-armed by the reply */
		MpAdvertVerify();
		return;
	}

	if (gAdvertNextMs != 0 && (long)(now - gAdvertNextMs) < 0)
		return;					/* not due yet */

	if (gAdvertRegistered)
		MpAdvertHeartbeat();
	else
		MpAdvertRegister();
}
