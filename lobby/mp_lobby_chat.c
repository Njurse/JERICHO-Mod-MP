/*
 * lobby/mp_lobby_chat.c -- chat, leave and kick
 *
 * Part of the lobby (see mp_lobby.c and lobby/mp_lobby_int.h).
 */
#include "lobby/mp_lobby_int.h"

void MpKickPlayerReason(int playerId, const char* reason);

void MpSendChat(const char* text)
{
	MP_CHAT c;

	if (!MpIsActive() || text == NULL || text[0] == '\0')
		return;

	memset(&c, 0, sizeof(c));
	c.playerId = (uint8_t)(gMp.localPlayerId < 0 ? 0 : gMp.localPlayerId);
	snprintf(c.text, sizeof(c.text), "%s", text);

	if (MpIsHost() && MpCmdIsCommand(c.text))
	{
		MpListenCommand(gMp.localPlayerId, -1, c.text);
		return;
	}

	if (MpIsHost())
	{
		int r, g, b;
		int on = MpModePlayerColour(gMp.gamemode, gMp.localPlayerId, gMp.config.colorOn,
			gMp.config.colorR, gMp.config.colorG, gMp.config.colorB, &r, &g, &b);

		/* the name's ink goes through the game mode's colour seam (unchanged in
		 * Take a Ride: no teams, so the player's own colour) */
		MpConsoleChat(gMp.config.playerName, on, r, g, b, c.text, NULL);
		MpHostBroadcast(MP_TAG_CHAT, MP_FLAG_RELIABLE, &c, sizeof(c));
	}
	else
	{
		MpSendToHost(MP_TAG_CHAT, MP_FLAG_RELIABLE, &c, sizeof(c));
	}
}

void MpHandleChat(int connIndex, const unsigned char* p, int len)
{
	MP_CHAT c;
	MP_PLAYER* pl;
	int from;

	if (len < (int)sizeof(MP_CHAT))
		return;

	memcpy(&c, p, sizeof(c));
	c.text[sizeof(c.text) - 1] = '\0';

	/* The id in the frame says whose name a line is announced under, and the host is
	 * the echo point -- so the host is the one place that can say who really spoke.
	 * Without this a peer could post under any player's name (and the host would
	 * relay it under that name to everybody). */
	from = MpConnPlayerId(connIndex);

	if (MpIsHost() && from >= 0)
	{
		c.playerId = (uint8_t)from;
		memset(c.reserved, 0, sizeof(c.reserved));	/* a peer cannot mark itself [Admin] */
	}

	/* Commands on a game host are handled here and never relayed to peers. */
	if (MpIsHost() && MpCmdIsCommand(c.text))
	{
		if (from >= 0)
			MpListenCommand(from, connIndex, c.text);
		return;
	}

	pl = MpGetPlayer(c.playerId);

	/* A server that put a colour in the frame is speaking (a dedicated server's
	 * motd): draw the whole line in that ink. Two gates, both cheap: all-zero means
	 * an ordinary chat line, and the ink is honoured only for a speaker with NO
	 * player row -- the server itself. A player's own line therefore cannot dress
	 * itself up in a colour it did not choose through the normal colour path. */
	{
		const unsigned char* ink =
			(pl == NULL && (c.reserved[0] | c.reserved[1] | c.reserved[2])) ? c.reserved : NULL;

		/* One line in the log as well: "the server said something, in this ink" is
		 * exactly what a support log has to carry when a player reports that the
		 * greeting did not appear. */
		if (ink != NULL && gMpCtx != NULL)
			gMpCtx->jer_log(gMpCtx, "[mp] server voice: '%s' in #%02X%02X%02X\n",
				c.text, ink[0], ink[1], ink[2]);
		else if (gMpCtx != NULL)
			gMpCtx->jer_log(gMpCtx, "[mp] chat from %s: '%s'\n",
				pl != NULL ? pl->name : "SERVER", c.text);

		if (pl != NULL)
		{
			char tagged[MP_NAME_MAX + 8];
			int admin = (c.reserved[0] == MP_CHAT_MARK_ADMIN && c.reserved[1] == 0 && c.reserved[2] == 0);

			int r, g, b;
			int on = MpModePlayerColour(gMp.gamemode, pl->id, pl->colorOn,
				pl->colorR, pl->colorG, pl->colorB, &r, &g, &b);

			if (admin)
				snprintf(tagged, sizeof(tagged), "[Admin] %s", pl->name);

			/* the speaker's ink through the game mode's colour seam (see above) */
			MpConsoleChat(admin ? tagged : pl->name, on, r, g, b, c.text, ink);
		}
		else
			MpConsoleChat(NULL, 0, 0, 0, 0, c.text, ink);
	}

	if (MpIsHost())
		MpHostBroadcast(MP_TAG_CHAT, MP_FLAG_RELIABLE, &c, sizeof(c));
}

/* The host ended the match: tell the player and go back to the frontend. */
void MpHandleLeave(int connIndex, const unsigned char* p, int len)
{
	(void)p;
	(void)len;

	if (gMp.role == MP_ROLE_HOST)
	{
		/* A client told us it is going. Close THAT connection right now, and say
		 * why. This used to just return -- 'a client asked to leave; its row is
		 * dropped anyway' -- so the socket sat there until the 30 s liveness check
		 * reaped it and the log reported the drop as "timeout". That single wrong
		 * word sent a whole investigation chasing a silence that never happened,
		 * and it left a zombie socket (and a later RST) for half a minute. */
		MpConnEvent("peer sent LEAVE", connIndex, "the client is leaving");
		MpConnDrop(connIndex, "peer sent LEAVE");
		return;
	}

	jer_error("The host ended the match");

	MpConnEvent("host ended the match", -1, "the session is over");

	MpReturnToFrontend();
}

/* The host removing a player. The only kick path: send the message AND keep
 * the teardown in one place by letting the kicked client drive it. Only the
 * host may kick, and only a non-zero player id (the host is id 0). A reason
 * is optional: without one the player still sees "You were kicked by the host".
 * The optional text tail is always sent; old clients read only the 4-byte head. */
void MpKickPlayerReason(int playerId, const char* reason)
{
	struct
	{
		MP_KICK k;
		char text[MP_KICK_TEXT_LEN];
	} pkt;
	int conn, pktLen;

	if (!MpIsHost())
		return;

	if (playerId <= 0)
		return;

	conn = MpConnFindByPlayer(playerId);

	if (conn < 0)
		return;

	memset(&pkt, 0, sizeof(pkt));
	pkt.k.playerId = (uint8_t)playerId;
	if (reason != NULL && reason[0] != '\0')
		snprintf(pkt.text, sizeof(pkt.text), "%s", reason);
	else
		snprintf(pkt.text, sizeof(pkt.text), "You were kicked by the host");
	pktLen = (int)sizeof(pkt);

	if (gMpCtx != NULL)
		gMpCtx->jer_log(gMpCtx, "[mp] kicking player %d (conn %d)%s%s\n",
			playerId, conn, (reason != NULL && reason[0] != '\0') ? ": " : "",
			(reason != NULL && reason[0] != '\0') ? reason : "");

	MpSendConn(conn, MP_TAG_KICK, MP_FLAG_RELIABLE, &pkt, pktLen);

	/* The removal on THIS side is the kicked client's own LEAVE (MpLeaveSession
	 * replies with one), exactly as for any other leaver, which is what keeps the
	 * roster/car cleanup in one place. A wedged client that never replies is reaped
	 * by the ordinary 30 s liveness check. (Half-closing here instead was tried and
	 * reverted: the FIN raced the KICK, so the client saw a bare connection loss
	 * and never printed "kicked by the host".) */
}

void MpKickPlayer(int playerId)
{
	MpKickPlayerReason(playerId, NULL);
}
