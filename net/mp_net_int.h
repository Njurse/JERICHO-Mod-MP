/*
 * net/mp_net_int.h -- what the transport's files share (private to mp_net.c and net/).
 *
 * The transport used to be one file. It is split by topic -- connection table and
 * lifecycle (mp_net.c), platform socket helpers, connection events and the receive
 * path, the keepalive/poll tick, LAN discovery, the master's list, its ping probe and
 * the advertisement -- and the symbols that cross a file boundary are declared once
 * here. Nothing outside the transport includes this; the public surface is mp.h.
 */
#ifndef MP_NET_INT_H
#define MP_NET_INT_H

#ifdef _WIN32
#  define WIN32_LEAN_AND_MEAN
#  include <winsock2.h>
#  include <ws2tcpip.h>
#  include <windows.h>
   /* Adapter list, for the per-interface broadcast addresses below. */
#  include <iphlpapi.h>
#  pragma comment(lib, "ws2_32.lib")
#  pragma comment(lib, "iphlpapi.lib")
   /* The Windows SDK renames OpenEvent -> OpenEventW under UNICODE, which
    * would clash with the PSX shim; kill the macro. */
#  undef OpenEvent
#else
#  include <sys/socket.h>
#  include <sys/ioctl.h>
#  include <netinet/in.h>
#  include <netinet/tcp.h>
#  include <arpa/inet.h>
#  include <netdb.h>		/* getaddrinfo: a join target may be a DNS name */
#  include <unistd.h>
#  include <fcntl.h>
#  include <sys/time.h>	/* gettimeofday for MpClockMs - NOT <time.h>, see there */
   /* NO <time.h> HERE. The game ships Game/C/time.h (GetTimeStamp) and Game/C is
    * on the include path, so an angle-bracket time.h resolves to THAT and
    * clock_gettime/CLOCK_MONOTONIC are never declared. Worse, that shadow also
    * breaks a C++ header which pulls <ctime> - chrono, say - on Windows, whose
    * internal <time.h> is hijacked the same way. MpClockMs sidesteps both. */
#  include <errno.h>
#  include <ifaddrs.h>
#  include <net/if.h>
   typedef int SOCKET;
#  define INVALID_SOCKET (-1)
#  define SOCKET_ERROR   (-1)
#  define closesocket close
#  define ioctlsocket(s, cmd, argp) ioctl((s), (cmd), (argp))
#endif

/* Last socket error and the two connection-reset codes, spelled once so the
 * call sites do not have to know which platform they are on. Windows reports
 * these through Winsock's WSA* codes, POSIX through errno; the POSIX build does
 * not compile while a call site names the Windows spelling directly. */
#ifdef _WIN32
#  define MP_LAST_ERROR()	WSAGetLastError()
#  define MP_ECONNRESET		WSAECONNRESET
#  define MP_ECONNABORTED	WSAECONNABORTED
/* NOT a transient stack hiccup: this says the handle is not a socket any more, i.e. the
 * connection has already been closed -- by us. Winsock spells it 6, POSIX as EBADF. */
#  define MP_EBADHANDLE		WSA_INVALID_HANDLE
#else
#  define MP_LAST_ERROR()	errno
#  define MP_ECONNRESET		ECONNRESET
#  define MP_ECONNABORTED	ECONNABORTED
#  define MP_EBADHANDLE		EBADF
#endif

#include "jericho.h"
#include "mp.h"
#include "jer_console.h"	/* the unified status console (jer_console_log) */

#include <string.h>
#include <stdio.h>
#include <stdlib.h>		/* malloc/free for the adapter list */

/* The largest frame this side will accept: the envelope plus a payload of 8192, which is the
 * limit the parser enforces on env.len below. THE BUFFER MUST HOLD ONE OF THESE. It did not:
 * the limit accepted a 8196-byte frame and the buffer was 8192, so a maximal frame could
 * never be assembled and the peer was dropped for sending something the protocol allows. */
#define MP_RECV_MAX_FRAME	(MP_ENVELOPE_SIZE + 8192)
#define MP_RECV_BUF		(MP_RECV_MAX_FRAME + 512)	/* room for a second, partial one */
#define MP_SEND_BUF		2048
#define MP_SEND_QUEUE	32768	/* frames waiting for a busy socket; 8 KB overflowed in under a second of stall */
#define MP_ACCEPT_BACKLOG	8
#ifdef _WIN32
#  define MP_SHUT_WR		SD_SEND
#else
#  define MP_SHUT_WR		SHUT_WR
#endif

#define MP_CLOSE_GRACE_MS	2000	/* how long a half-closed (refused) peer may
								 * take to read its rejection before we
								 * stop waiting and close the socket */
#define MP_HANDSHAKE_TIMEOUT_MS	5000	/* a peer that connects and then says
								 * nothing is not a player: give up on it
								 * long before the idle timeout */
/* MP_CONN_TIMEOUT_MS (now in mp_proto.h) is the default idle drop: a peer silent
 * this long is dropped, unless idle_drop_ms is set to 0 to disable it. It was
 * 10 s, and the busy guard that excuses a SILENT LEVEL LOAD is OUR OWN flag
 * (MpBusy) -- the peer's is not visible to us, so a peer that was loading (or
 * just hitching) for longer than 10 s got dropped by the OTHER side: the "it
 * disconnects after a while" report. Real liveness still comes from the 1 s
 * keepalive, which is why this grace can be generous. */
#define MP_CONNECT_TIMEOUT_MS	5000

/* ------------------------------------------------------------------ */
/* Connection table                                                    */
/* ------------------------------------------------------------------ */
typedef struct MP_CONN
{
	int           used;
	SOCKET        sock;
	int           hostSide;	/* 1 = a peer connected to us (host role) */
	int           playerId;	/* assigned during the handshake, -1 until then */
	int           hsDone;	/* HELLO/WELCOME exchanged: no longer a stranger */
	unsigned long acceptedMs;	/* when the connection was adopted */
	int           closing;	/* we half-closed this peer (refused it): drain, then close */
	unsigned long closingSinceMs;
	unsigned long lastRecvMs;
	unsigned char rbuf[MP_RECV_BUF];
	int           rbufLen;
	unsigned long rxBytes;	/* bytes received in total. "the peer never
							 * spoke" and "the peer spoke, then died" are
							 * different problems with different causes, and a
							 * bare "closed" cannot tell them apart. */
	unsigned long txBytes;	/* bytes handed to this peer, for the on-screen rate */
	char          peer[32];	/* "ip:port" of the far end, for the log */
	int           hsStage;	/* client: how far the join got (MP_HS_*) */
	unsigned long pingMs;	/* round trip, from the PING/PONG tick */
	unsigned long lossMarkMs;	/* lastRecvMs as of the previous sample (delivery stat) */
	int           lossPct;	/* EWMA of the % of polls in which NOTHING arrived (0..100) */
	unsigned char sbuf[MP_SEND_QUEUE];	/* frames waiting for the socket */
	int           sbufLen;
	int           sbufOff;	/* bytes already written out */
	int           stageSeen;	/* the stage the timer is measuring */
	unsigned long stageSinceMs;	/* when the current stage began ("time in state") */
	char          lastEvent[40];	/* what happened last, for the on-screen line */
	unsigned long lastEventMs;	/* when it happened */
} MP_CONN;

/* How far a join got. A bare "connection lost" says nothing useful: the stage
 * says whether the server was never reached, accepted the TCP connection but
 * never answered the handshake, or dropped a running match. */
enum {
	MP_HS_NONE = 0,
	MP_HS_CONNECTING, MP_HS_CONNECTED, MP_HS_HELLO_SENT,
	MP_HS_WELCOME, MP_HS_PLAYING
};

/* ---- constants the files share ---- */
#define MP_ONLINE_TIMEOUT_MS	5000
#define MP_ONLINE_BUF_SIZE		8192
#define MPI_REQ_FETCH		0
#define MPI_REQ_REGISTER	1
#define MPI_REQ_HEARTBEAT	2
#define MPI_REQ_UNREGISTER	3
#define MPI_REQ_VERIFY		4	/* the host fetching the list to find ITSELF */
#define MPI_ADVERT_VERIFY_FIRST_MS	1500	/* after the register ACK */
#define MPI_ADVERT_VERIFY_MS		60000	/* then, while hosting */
#define MP_ONLINE_WATCH_REFRESH_MS	15000
#define MP_JOIN_ATTEMPTS	3

/* ---- shared between the transport files (generated list; keep sorted by file) ---- */
extern int gJoinAttempt;	/* mp_net.c */
void MpAcceptPeers(void);	/* mp_net.c */
void MpAdvertReply(int status, const char* body);	/* mp_net_online.c */
unsigned long MpClockMs(void);	/* mp_net_platform.c */
void MpCloseSock(SOCKET* s);	/* mp_net.c */
void MpDropConn(int idx, const char* why);	/* mp_net_conn.c */
unsigned long MpElapsedMs(unsigned long now, unsigned long then);	/* mp_net_platform.c */
int MpFlushConn(int idx);	/* mp_net_platform.c */
void MpHttpKick(const char* req, int kind);	/* mp_net_online.c */
int MpJsonInt(const char* obj, const char* end, const char* key, int def);	/* mp_net_online.c */
const char* MpJsonObjectEnd(const char* p, const char* end);	/* mp_net_online.c */
void MpJsonStr(const char* obj, const char* end, const char* key, char* out, size_t n);	/* mp_net_online.c */
const char* MpJsonValue(const char* obj, const char* end, const char* key);	/* mp_net_online.c */
void MpLinkTick(unsigned long now);	/* mp_net_poll.c */
void MpOnlineClose(void);	/* mp_net_online.c */
void MpOnlineFail(const char* why);	/* mp_net_online.c */
void MpOnlinePingReset(void);	/* mp_net_online_poll.c */
extern char gAdvertWhyBuf[64];	/* mp_net_online.c */
int MpOnlineParse(const char* body);	/* mp_net_online.c */
void MpProcessConn(int idx);	/* mp_net_conn.c */
int MpResolveHost(const char* host, int port, struct sockaddr_in* out);	/* mp_net.c */
int MpSendRaw(int idx, const void* data, int len);	/* mp_net_platform.c */
void MpSetNonBlocking(SOCKET s, int on);	/* mp_net_platform.c */
const char* MpStageName(int s);	/* mp_net.c */
void MpTuneConn(SOCKET s);	/* mp_net_platform.c */
int MpWouldBlock(void);	/* mp_net_platform.c */
extern int  gAdvertBusy;	/* mp_net_online.c */
extern int  gAdvertPort, gAdvertCity, gAdvertGamemode, gAdvertRules;	/* mp_net_online.c */
extern int  gAdvertPlayers, gAdvertMaxPlayers, gAdvertInProgress;	/* mp_net_online.c */
extern int  gAdvertListed;	/* mp_net_online.c */
extern char gAdvertName[32];	/* mp_net_online.c */
extern unsigned long gAdvertNextMs;	/* mp_net_online.c */
extern int  gAdvertOn;	/* mp_net_online.c */
extern int  gAdvertReach;	/* mp_net_online.c */
extern int  gAdvertRegistered;	/* mp_net_online.c */
extern char gAdvertSeenHost[64];	/* mp_net_online.c */
extern char gAdvertToken[40];	/* mp_net_online.c */
extern unsigned long gAdvertVerifyMs;	/* mp_net_online.c */
extern const char* gAdvertWhy;	/* mp_net_online.c */
extern MP_CONN gConn[MP_MAX_PLAYERS];	/* mp_net.c */
extern char   gConnectingHost[64];	/* mp_net.c */
extern int    gConnectingPort;	/* mp_net.c */
extern unsigned long gJoinRetryAtMs;	/* mp_net.c */
extern unsigned long gLastPollMs;	/* mp_net.c */
extern SOCKET  gListen;	/* mp_net.c */
extern MP_ONLINE_SERVER gOnline[MP_ONLINE_MAX];	/* mp_net_online.c */
extern char gOnlineBuf[MP_ONLINE_BUF_SIZE];	/* mp_net_online.c */
extern int  gOnlineCount;	/* mp_net_online.c */
extern char gOnlineError[96];	/* mp_net_online.c */
extern char gOnlineHostHdr[160];	/* mp_net_online.c */
extern int  gOnlineKind;	/* mp_net_online.c */
extern int  gOnlineLen;	/* mp_net_online.c */
extern char gOnlineMotd[192];	/* mp_net_online.c */
extern unsigned char gOnlineMotdR, gOnlineMotdG, gOnlineMotdB;	/* mp_net_online.c */
extern unsigned gOnlineMotdRev;	/* mp_net_online.c */
extern char gOnlineName[128];	/* mp_net_online.c */
extern char gOnlineReq[512];	/* mp_net_online.c */
extern int  gOnlineReqLen, gOnlineReqSent;	/* mp_net_online.c */
extern unsigned long gOnlineRetryAtMs;	/* mp_net_online.c */
extern unsigned gOnlineRev;	/* mp_net_online.c */
extern unsigned long gOnlineSinceMs;	/* mp_net_online.c */
extern SOCKET gOnlineSock;	/* mp_net_online.c */
extern int  gOnlineState;	/* mp_net_online.c */
extern char gOnlineUrl[160];	/* mp_net_online.c */
extern int  gOnlineWatching;	/* mp_net_online.c */

#endif /* MP_NET_INT_H */
