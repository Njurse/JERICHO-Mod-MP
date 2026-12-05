/*
 * net/mp_net_platform.c -- platform socket helpers: clock, non-blocking, flush and raw send
 *
 * Part of the transport (see mp_net.c and net/mp_net_int.h).
 */
#include "net/mp_net_int.h"

/* ------------------------------------------------------------------ */
/* Platform helpers                                                    */
/* ------------------------------------------------------------------ */
unsigned long MpClockMs(void)
{
#ifdef _WIN32
	return GetTickCount();
#else
	/* Milliseconds. NOT via <time.h>: the game's Game/C/time.h shadows it on
	 * this include path, so clock_gettime/CLOCK_MONOTONIC are not declared, and a
	 * C++ header that pulls <ctime> breaks on Windows for the same reason (see
	 * the include note above). gettimeofday is wall-clock rather than monotonic,
	 * which is a caveat for a timeout clock, but it is what this platform offers
	 * without the shadowed header. */
	struct timeval tv;

	gettimeofday(&tv, NULL);

	return (unsigned long)(tv.tv_sec * 1000ULL + tv.tv_usec / 1000);
#endif
}

unsigned long MpNowMs(void)
{
	return MpClockMs();
}

/* No crash DIALOGS, process-wide. See the module entry for why.
 *
 * It lives HERE because this file already includes the Windows headers in the
 * right order (winsock2 before windows.h -- see the top of the file); mp.c
 * deliberately includes none of that, and pulling windows.h into it risks the
 * clashes the include order exists to avoid. */
void MpSuppressCrashDialogs(void)
{
#ifdef _WIN32
	SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX | SEM_NOOPENFILEERRORBOX);
#endif
}

static int MpPendingBytes(SOCKET s)
{
#ifdef _WIN32
	unsigned long n = 0;
	ioctlsocket(s, FIONREAD, &n);
	return (int)n;
#else
	int n = 0;
	ioctl(s, FIONREAD, &n);
	return n;
#endif
}

void MpSetNonBlocking(SOCKET s, int on)
{
#ifdef _WIN32
	unsigned long mode = on ? 1 : 0;
	ioctlsocket(s, FIONBIO, &mode);
#else
	int fl = fcntl(s, F_GETFL, 0);
	if (on) fcntl(s, F_SETFL, fl | O_NONBLOCK);
	else    fcntl(s, F_SETFL, fl & ~O_NONBLOCK);
#endif
}

/* Connection tuning. TCP_NODELAY only.
 *
 * SO_SNDTIMEO used to be set here too (250 ms), as belt-and-braces against a
 * blocking send stalling the frame, and it was WRONG to have it: the session
 * sockets are NON-BLOCKING (MpSetNonBlocking), so nothing here can wait on a
 * send, and on Windows the stack still enforces SO_SNDTIMEO on such a socket --
 * the documented outcome of it tripping is an ABORTED connection, which is
 * exactly the WSAECONNABORTED (10053) that "send failed" reported. Removed
 * rather than lowered: there is no timeout to want. (The disconnects themselves
 * turned out to be the clock underflow in the idle timeout -- see MpElapsedMs --
 * but a timeout that can abort a healthy socket has no business here either.) */
void MpTuneConn(SOCKET s)
{
	int one = 1;

	setsockopt(s, IPPROTO_TCP, TCP_NODELAY, (const char*)&one, sizeof(one));
}


/* Would this send only have had to wait? Non-blocking sockets say so this way,
 * and it is NOT an error -- it is the normal case on a busy link. */
int MpWouldBlock(void)
{
#ifdef _WIN32
	int e = WSAGetLastError();

	return e == WSAEWOULDBLOCK || e == WSAEINPROGRESS;
#else
	return errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR;
#endif
}

/* Milliseconds between two of OUR clock reads, never negative.
 *
 * A timestamp stamped DURING a poll can be LATER than the `now` the poll read at
 * its top: MpNetPoll reads the clock once and then, several steps later, the
 * receive path stamps each arrival as it happens. GetTickCount moves in ~15 ms
 * steps, so an arrival in this poll is regularly stamped one tick ahead of `now`.
 * `now - then` is then a small negative number -- and in UNSIGNED arithmetic that
 * is a huge positive one, so `(now - lastRecvMs) > idle_drop_ms` was TRUE in the
 * very poll that heard from the peer: the connection was dropped for "timeout"
 * immediately after a successful read, on both ends, once every few tens of
 * seconds of play. That is the long-standing "it disconnects after about a
 * minute" report. Always compare via this helper. */
unsigned long MpElapsedMs(unsigned long now, unsigned long then)
{
	long d = (long)(now - then);

	return (d < 0) ? 0UL : (unsigned long)d;
}

/* Write whatever is queued for this peer. 1 = still fine (possibly with bytes
 * left to send), 0 = the peer is gone. */
int MpFlushConn(int idx)
{
	MP_CONN* c;

	if (idx < 0 || idx >= MP_MAX_PLAYERS || !gConn[idx].used)
		return 0;

	c = &gConn[idx];

	while (c->sbufOff < c->sbufLen)
	{
		int n = send(c->sock, (const char*)c->sbuf + c->sbufOff, c->sbufLen - c->sbufOff, 0);

		if (n > 0)
		{
			if (MpDebugOn() && gMpCtx != NULL)
				gMpCtx->jer_log(gMpCtx, "[mp] wrote %d byte(s) conn=%d\n", n, idx);

			c->sbufOff += n;
			continue;
		}

		if (n < 0)
		{
			/* Capture the error BEFORE MpWouldBlock(), which asks the stack
			 * again. The recv path already says which errno it saw; the send
			 * path used to say nothing at all, so the one failure that ends a
			 * session ("send failed") arrived with no code attached. */
			int err = MP_LAST_ERROR();

			if (MpWouldBlock())
				return 1;	/* it will take more next poll */

			if (gMpCtx != NULL)
				gMpCtx->jer_log(gMpCtx,
					"[mp] send error %d conn=%d queued=%d\n",
					err, idx, c->sbufLen - c->sbufOff);
		}

		return 0;			/* a real error: this peer is gone */
	}

	c->sbufLen = 0;
	c->sbufOff = 0;

	return 1;
}

/* Queue a frame and write what the socket will take now.
 *
 * This used to hand the bytes straight to send() and DROP the frame whenever the
 * non-blocking socket was not ready -- and, worse, give up after a partial write,
 * leaving half a frame on the wire. Both are fatal for a reliable frame: a lost
 * WELCOME leaves the joining player sitting there until their timeout expires,
 * and a half-written frame desynchronises the stream for good. Bytes the socket
 * will not take yet wait in the queue and go out on the next poll instead. */
static void MpCompactSbuf(MP_CONN* c)
{
	if (c->sbufOff > 0)
	{
		int left = c->sbufLen - c->sbufOff;

		if (left > 0)
			memmove(c->sbuf, c->sbuf + c->sbufOff, (size_t)left);

		c->sbufLen = left;
		c->sbufOff = 0;
	}
}

int MpSendRaw(int idx, const void* data, int len)
{
	MP_CONN* c;
	int reliable = 0;

	if (idx < 0 || idx >= MP_MAX_PLAYERS || !gConn[idx].used)
		return 0;

	c = &gConn[idx];

	/* whatever was already written is finished with: close the gap */
	MpCompactSbuf(c);

	/* Drain first. The overflow check used to run against a stale
	 * queue, so a socket that had become writable still tripped
	 * "peer is not reading" and dropped a live session. */
	if (!MpFlushConn(idx))
		return 0;

	MpCompactSbuf(c);

	if (len >= (int)MP_ENVELOPE_SIZE)
	{
		MP_ENVELOPE env;

		memcpy(&env, data, MP_ENVELOPE_SIZE);
		reliable = (env.flags & MP_FLAG_RELIABLE) != 0;
	}

	if (len > 0 && c->sbufLen + len > (int)sizeof(c->sbuf))
	{
		/* Pose, traffic and pings are stale as soon as the next
		 * frame is ready. Dropping the connection because a couple
		 * of hundred milliseconds of TCP stall filled 8 KB was how
		 * 0.14.3 ended a session with queued 8036 and ping 2110 ms
		 * while the peer was still writing (heard 219 ms ago). */
		if (!reliable)
		{
			static unsigned long lastSkipMs;
			unsigned long now = MpNowMs();

			if (gMpCtx != NULL && (lastSkipMs == 0 || MpElapsedMs(now, lastSkipMs) > 2000UL))
			{
				lastSkipMs = now;
				gMpCtx->jer_log(gMpCtx,
					"[mp] send queue full (%d/%d), skipped an unreliable frame conn=%d\n",
					c->sbufLen - c->sbufOff, (int)sizeof(c->sbuf), idx);
			}

			return 1;
		}

		/* a peer that will not read a reliable frame is not coming back */
		MpDropConn(idx, "peer is not reading");
		return 0;
	}

	if (len > 0)
	{
		memcpy(c->sbuf + c->sbufLen, data, (size_t)len);
		c->sbufLen += len;
		c->txBytes += (unsigned long)len;
	}

	return MpFlushConn(idx);
}
