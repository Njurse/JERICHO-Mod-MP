/*
 * net/mp_net_lan.c -- UDP LAN discovery: beacon and the server list
 *
 * Part of the transport (see mp_net.c and net/mp_net_int.h).
 */
#include "net/mp_net_int.h"

/* ------------------------------------------------------------------ */
/* UDP LAN discovery -- beacon + server list                           */
/* ------------------------------------------------------------------ */
#define MP_MAX_SERVERS 16

static SOCKET gBeaconSock = INVALID_SOCKET;
static int    gBeaconAdvertise;
static unsigned long gLastBeaconMs;
static MP_SERVER gServers[MP_MAX_SERVERS];
static unsigned gDiscoveryRev;	/* bumped when the VISIBLE server set changes */

#define MP_SERVER_SLOTS ((int)(sizeof(gServers) / sizeof(gServers[0])))

/* Every broadcast address worth trying, limited broadcast first.
 *
 * Sending only to 255.255.255.255 is the classic reason a host is invisible
 * on a machine with more than one adapter (Wi-Fi + Ethernet + VPN + Hyper-V
 * or WSL): Windows picks one adapter to send it out of, and it is regularly
 * the wrong one. A directed broadcast per adapter (ip | ~mask) removes the
 * guesswork. */
static int MpBroadcastTargets(uint32_t* out, int max)
{
	int n = 0;

	if (max <= 0)
		return 0;

	out[n++] = INADDR_BROADCAST;

#ifdef _WIN32
	{
		IP_ADAPTER_INFO* list = NULL;
		ULONG len = 0;

		if (GetAdaptersInfo(NULL, &len) == ERROR_BUFFER_OVERFLOW && len > 0)
		{
			list = (IP_ADAPTER_INFO*)malloc(len);

			if (list != NULL && GetAdaptersInfo(list, &len) == ERROR_SUCCESS)
			{
				IP_ADAPTER_INFO* a;

				for (a = list; a != NULL; a = a->Next)
				{
					IP_ADDR_STRING* ipa;

					for (ipa = &a->IpAddressList; ipa != NULL; ipa = ipa->Next)
					{
						uint32_t ip = inet_addr(ipa->IpAddress.String);
						uint32_t mask = inet_addr(ipa->IpMask.String);
						uint32_t bcast;
						int i, seen = 0;

						if (ip == INADDR_NONE || mask == INADDR_NONE)
							continue;

						if ((ip & 0xFF000000u) == 0x7F000000u)	/* loopback */
							continue;

						bcast = htonl((ntohl(ip) & ntohl(mask)) | ~ntohl(mask));

						for (i = 0; i < n; i++)			/* no duplicates */
							if (out[i] == bcast)
								seen = 1;

						if (!seen && n < max)
							out[n++] = bcast;
					}
				}
			}

			free(list);
		}
	}
#else
	{
		struct ifaddrs* ifa = NULL;

		if (getifaddrs(&ifa) == 0)
		{
			struct ifaddrs* p;

			for (p = ifa; p != NULL; p = p->ifa_next)
			{
				uint32_t bcast;
				int i, seen = 0;

				if (p->ifa_addr == NULL || p->ifa_netmask == NULL ||
					p->ifa_addr->sa_family != AF_INET)
					continue;

				{
					uint32_t ip = ntohl(((struct sockaddr_in*)p->ifa_addr)->sin_addr.s_addr);
					uint32_t mask = ntohl(((struct sockaddr_in*)p->ifa_netmask)->sin_addr.s_addr);

					if ((ip & 0xFF000000u) == 0x7F000000u)
						continue;

					bcast = htonl((ip & mask) | ~mask);
				}

				for (i = 0; i < n; i++)
					if (out[i] == bcast)
						seen = 1;

				if (!seen && n < max)
					out[n++] = bcast;
			}

			freeifaddrs(ifa);
		}
	}
#endif

	return n;
}

/* LAN discovery fails silently by nature: if the UDP socket or its bind fails,
 * nothing else in the module notices, and the player just gets an empty server
 * list with no explanation. Say so -- in the log and on screen.
 *
 * NOTE: this cannot open the Windows Firewall for you. Inbound UDP/TCP 1318 has
 * to be allowed, or a host on another machine stays invisible even though
 * everything here succeeded. */
static void MpDiscoveryFailed(const char* why)
{
	char text[128];

	snprintf(text, sizeof(text), "%s (UDP/%d)", why, MP_DISCOVERY_PORT);

	if (gMpCtx != NULL)
		gMpCtx->jer_log(gMpCtx, "[mp] discovery unavailable: %s\n", text);

	jer_error("LAN discovery is off: %s", text);
}

void MpDiscoveryStart(int advertise)
{
	struct sockaddr_in addr;
	int one = 1;

	if (gBeaconSock == INVALID_SOCKET)
	{
		gBeaconSock = socket(AF_INET, SOCK_DGRAM, 0);
		if (gBeaconSock == INVALID_SOCKET)
		{
			MpDiscoveryFailed("could not open a discovery socket");
			return;
		}

		setsockopt(gBeaconSock, SOL_SOCKET, SO_REUSEADDR, (const char*)&one, sizeof(one));
		setsockopt(gBeaconSock, SOL_SOCKET, SO_BROADCAST, (const char*)&one, sizeof(one));

		memset(&addr, 0, sizeof(addr));
		addr.sin_family = AF_INET;
		addr.sin_port = htons((unsigned short)MP_DISCOVERY_PORT);
		addr.sin_addr.s_addr = htonl(INADDR_ANY);

		if (bind(gBeaconSock, (struct sockaddr*)&addr, sizeof(addr)) == SOCKET_ERROR)
		{
			MpCloseSock(&gBeaconSock);
			MpDiscoveryFailed("the port is already taken by another program");
			return;
		}

		MpSetNonBlocking(gBeaconSock, 1);
	}

	gBeaconAdvertise = advertise;
	gLastBeaconMs = 0;

	if (gMpCtx)
	{
		uint32_t targets[8];

		gMpCtx->jer_log(gMpCtx, "[mp] discovery %s on UDP/%d (session TCP/%d), %d broadcast target(s)\n",
			advertise ? "advertising" : "browsing", MP_DISCOVERY_PORT, gMp.config.port,
			MpBroadcastTargets(targets, (int)(sizeof(targets) / sizeof(targets[0]))));
	}
}

void MpDiscoveryStop(void)
{
	MpCloseSock(&gBeaconSock);
	gBeaconAdvertise = 0;
	gLastBeaconMs = 0;

	/* forget the servers we had, so a later browse starts from empty rather
	 * than showing rows that went silent while we were not listening */
	if (MpDiscoveryCount() > 0)
	{
		memset(gServers, 0, sizeof(gServers));
		gDiscoveryRev++;
	}
}

static void MpBeaconSend(void)
{
	MP_BEACON b;
	struct sockaddr_in addr;
	uint32_t targets[8];
	int n, i;

	memset(&b, 0, sizeof(b));
	b.magic = MP_UDP_MAGIC;
	b.protoVersion = (uint16_t)MP_PROTO_VERSION;
	b.port = (uint16_t)gMp.config.port;
	snprintf(b.hostName, sizeof(b.hostName), "%s", gMp.config.hostName);
	b.players = (uint8_t)gMp.playerCount;
	b.maxPlayers = MP_MAX_PLAYERS;
	b.gamemode = (uint8_t)gMp.gamemode;
	b.modsEnforced = (uint8_t)gMp.config.modCheck;
	b.city = (uint8_t)gMp.city;
	b.inProgress = (uint8_t)gMp.running;
	b.modHash = MpModHash();
	/* The third carrier of the packed rules byte (mp_proto.h): the browser reads
	 * it to NAME a server's mode before anyone joins it. */
	b.rules = (uint16_t)MpAdvertRules();

	/* the beacon goes to the FIXED discovery port; b.port carries the session
	 * port so the browser knows where to connect. Sent once per broadcast
	 * address -- see MpBroadcastTargets. */
	n = MpBroadcastTargets(targets, (int)(sizeof(targets) / sizeof(targets[0])));

	for (i = 0; i < n; i++)
	{
		memset(&addr, 0, sizeof(addr));
		addr.sin_family = AF_INET;
		addr.sin_port = htons((unsigned short)MP_DISCOVERY_PORT);
		addr.sin_addr.s_addr = targets[i];

		/* Which interfaces the beacon actually left by. "I can't see his
		 * server" is usually a beacon going out of the wrong adapter -- or
		 * out of none at all -- so log every target, not just the send. */
		if (MpDebugOn() && gMpCtx != NULL)
		{
			struct in_addr ia;
			ia.s_addr = targets[i];
			gMpCtx->jer_log(gMpCtx, "[mp] beacon -> %s:%d\n",
				inet_ntoa(ia), MP_DISCOVERY_PORT);
		}

		sendto(gBeaconSock, (const char*)&b, (int)sizeof(b), 0,
			(struct sockaddr*)&addr, sizeof(addr));
	}

	if (n <= 0 && MpDebugOn() && gMpCtx != NULL)
		gMpCtx->jer_log(gMpCtx,
			"[mp] beacon: no broadcast target at all -- no usable adapter? "
			"A server on this machine will be invisible to everyone.\n");
}

static void MpServerTouch(const char* ip, const MP_BEACON* b)
{
	char name[MP_NAME_MAX];
	int i, freeIdx = -1;

	/* A host beacons and also receives its own beacon, so on a single machine
	 * it lists itself and offers to join a game it is already running. We hold
	 * our own session port, so a beacon advertising it is us: skip it.
	 *
	 * A second copy of the game cannot bind the same session port, so this
	 * cannot hide a genuine companion instance -- which is exactly what
	 * same-machine testing uses. */
	if (MpIsHost() && (int)b->port == gMp.config.port)
		return;

	/* The wire name is a fixed 32-byte field with no guaranteed NUL. The precision
	 * bounds the READ as well as the write -- a bare %s would walk off the end of the
	 * beacon before snprintf's own size limit ever applied. */
	snprintf(name, sizeof(name), "%.*s", (int)sizeof(b->hostName), b->hostName);

	for (i = 0; i < MP_SERVER_SLOTS; i++)
	{
		if (gServers[i].used)
		{
			if (strcmp(gServers[i].ip, ip) == 0 && gServers[i].port == (int)b->port)
			{
				/* only count a change the browser can actually show: the
				 * beacon repeats every second and bumping the revision for an
				 * identical beacon would refresh the menu once a second */
				if (gServers[i].players != b->players ||
				    gServers[i].maxPlayers != b->maxPlayers ||
				    gServers[i].gamemode != b->gamemode ||
				    gServers[i].city != b->city ||
				    gServers[i].modsEnforced != b->modsEnforced ||
				    gServers[i].inProgress != b->inProgress ||
				    gServers[i].rules != b->rules ||
				    gServers[i].modHash != b->modHash ||
				    strcmp(gServers[i].hostName, name) != 0)
					gDiscoveryRev++;

				snprintf(gServers[i].hostName, MP_NAME_MAX, "%s", name);
				gServers[i].players = b->players;
				gServers[i].maxPlayers = b->maxPlayers;
				gServers[i].gamemode = b->gamemode;
				gServers[i].city = b->city;
				gServers[i].modsEnforced = b->modsEnforced;
				gServers[i].inProgress = b->inProgress;
				gServers[i].rules = b->rules;
				gServers[i].modHash = b->modHash;
				gServers[i].lastSeenMs = MpClockMs();
				return;
			}
		}
		else if (freeIdx < 0)
		{
			freeIdx = i;
		}
	}

	if (freeIdx < 0)
		return;		/* list full */

	memset(&gServers[freeIdx], 0, sizeof(gServers[freeIdx]));
	gServers[freeIdx].used = 1;
	snprintf(gServers[freeIdx].ip, sizeof(gServers[freeIdx].ip), "%s", ip);
	gServers[freeIdx].port = b->port;
	snprintf(gServers[freeIdx].hostName, MP_NAME_MAX, "%s", name);
	gServers[freeIdx].players = b->players;
	gServers[freeIdx].maxPlayers = b->maxPlayers;
	gServers[freeIdx].gamemode = b->gamemode;
	gServers[freeIdx].city = b->city;
	gServers[freeIdx].modsEnforced = b->modsEnforced;
	gServers[freeIdx].inProgress = b->inProgress;
	gServers[freeIdx].rules = b->rules;
	gServers[freeIdx].modHash = b->modHash;
	gServers[freeIdx].lastSeenMs = MpClockMs();
	gDiscoveryRev++;		/* a new row appeared in the browser */

	if (gMpCtx)
		gMpCtx->jer_log(gMpCtx, "[mp] server found: '%s' %s:%d (%d/%d players, %s, city %d)\n",
			gServers[freeIdx].hostName, ip, b->port,
			b->players, b->maxPlayers, MpModeName(b->gamemode), b->city);
}

static void MpBeaconRecv(void)
{
	for (;;)
	{
		MP_BEACON b;
		struct sockaddr_in from;
#ifdef _WIN32
		int fl = (int)sizeof(from);
#else
		socklen_t fl = sizeof(from);
#endif
		int n = recvfrom(gBeaconSock, (char*)&b, (int)sizeof(b), 0,
			(struct sockaddr*)&from, &fl);

		if (n <= 0)
			break;

		if (n < (int)sizeof(MP_BEACON))
			continue;

		if (b.magic != MP_UDP_MAGIC || b.protoVersion != (uint16_t)MP_PROTO_VERSION)
			continue;

		/* b is our own copy of the datagram, so the peer's name can be terminated
		 * here once and then read freely below (the debug log below uses %s). */
		b.hostName[sizeof(b.hostName) - 1] = '\0';

		/* Log every beacon we actually received, with its sender: when a
		 * server is visible from one machine and not the other, this line is
		 * the difference between the two. */
		if (MpDebugOn() && gMpCtx != NULL)
			gMpCtx->jer_log(gMpCtx, "[mp] beacon <- %s \"%s\" players=%u/%u city=%u\n",
				inet_ntoa(from.sin_addr), b.hostName,
				(unsigned)b.players, (unsigned)b.maxPlayers, (unsigned)b.city);

		MpServerTouch(inet_ntoa(from.sin_addr), &b);
	}
}

void MpDiscoveryPoll(unsigned long now)
{
	int i;

	if (gBeaconSock == INVALID_SOCKET)
		return;

	if (gBeaconAdvertise &&
	    (gLastBeaconMs == 0 || (now - gLastBeaconMs) >= (unsigned long)gMp.config.beaconMs))
	{
		MpBeaconSend();
		gLastBeaconMs = now;
	}

	MpBeaconRecv();

	/* drop silent servers */
	for (i = 0; i < MP_SERVER_SLOTS; i++)
	{
		if (gServers[i].used && (now - gServers[i].lastSeenMs) > MP_BEACON_TIMEOUT_MS)
		{
			if (gMpCtx)	/* say which one left -- it is gone from here */
				gMpCtx->jer_log(gMpCtx, "[mp] server gone: '%s' %s:%d\n",
					gServers[i].hostName, gServers[i].ip, gServers[i].port);

			memset(&gServers[i], 0, sizeof(gServers[i]));
			gDiscoveryRev++;	/* a row left the browser */
		}
	}
}

int MpDiscoveryCount(void)
{
	int i, n = 0;

	for (i = 0; i < MP_SERVER_SLOTS; i++)
		if (gServers[i].used)
			n++;

	return n;
}

MP_SERVER* MpDiscoveryGet(int index)
{
	int i, n = 0;

	for (i = 0; i < MP_SERVER_SLOTS; i++)
	{
		if (gServers[i].used)
		{
			if (n == index)
				return &gServers[i];
			n++;
		}
	}

	return NULL;
}

/* Monotonic counter for the visible server set (mp_ui.c rebuilds the LAN
 * browser only when this changes, so a live list stays stable otherwise). */
int MpDiscoveryRevision(void)
{
	return (int)gDiscoveryRev;
}
