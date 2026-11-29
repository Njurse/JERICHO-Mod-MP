/*
 * lobby/mp_lobby_cmd.c -- the listen host's chat commands (!vote, !map, !kick ...)
 *
 * Part of the lobby (see mp_lobby.c and lobby/mp_lobby_int.h).
 */
#include "lobby/mp_lobby_int.h"

/* Chat: the host is the echo point, so a line is announced
 * exactly once on every peer. Clients send to the host, which republishes to
 * everyone (including the sender); the host announces its own line directly. */
/* "!login secret", "/kick 2": a chat COMMAND, the same test the dedicated server's
 * commands plugin uses ('!' or '/' then a non-space, non-'!'/'/' character). Only a
 * dedicated server runs commands; a game host has none, so it must never relay such a
 * line -- it may carry a password meant for a server. */
static void MpHostReply(int pid, int connIndex, const char* text)
{
	static const unsigned char ink[3] = { 0xFF, 0xE0, 0x8A };
	MP_CHAT c;

	if (text == NULL || text[0] == '\0')
		return;

	if (pid == gMp.localPlayerId)
	{
		MpConsoleChat(NULL, 0, 0, 0, 0, text, ink);
		return;
	}

	if (connIndex < 0)
		connIndex = MpConnFindByPlayer(pid);
	if (connIndex < 0)
		return;

	memset(&c, 0, sizeof(c));
	c.playerId = 0xFF;
	c.reserved[0] = ink[0];
	c.reserved[1] = ink[1];
	c.reserved[2] = ink[2];
	snprintf(c.text, sizeof(c.text), "%s", text);
	MpSendConn(connIndex, MP_TAG_CHAT, MP_FLAG_RELIABLE, &c, sizeof(c));
}

static int MpCmdAsciiLower(int c)
{
	return (c >= 'A' && c <= 'Z') ? (c + ('a' - 'A')) : c;
}

static int MpCmdStrIEq(const char* a, const char* b)
{
	while (*a && *b)
	{
		if (MpCmdAsciiLower((unsigned char)*a) != MpCmdAsciiLower((unsigned char)*b))
			return 0;
		a++;
		b++;
	}
	return *a == '\0' && *b == '\0';
}

static int MpCmdStrIPrefix(const char* s, const char* prefix)
{
	while (*prefix)
	{
		if (*s == '\0' || MpCmdAsciiLower((unsigned char)*s) != MpCmdAsciiLower((unsigned char)*prefix))
			return 0;
		s++;
		prefix++;
	}
	return 1;
}

static MP_PLAYER* MpFindPlayerByToken(const char* tok)
{
	char* end = NULL;
	long slot;
	int i;
	MP_PLAYER* match = NULL;
	int matches = 0;

	if (tok == NULL || tok[0] == '\0')
		return NULL;

	if (tok[0] >= '0' && tok[0] <= '9')
	{
		slot = strtol(tok, &end, 10);
		if (end != tok && *end == '\0' && slot >= 0 && slot < MP_MAX_PLAYERS)
		{
			MP_PLAYER* p = MpGetPlayer((int)slot);
			if (p != NULL)
				return p;
		}
	}

	for (i = 0; i < MP_MAX_PLAYERS; i++)
	{
		MP_PLAYER* p = &gMp.players[i];
		if (p->active && MpCmdStrIEq(p->name, tok))
			return p;
	}

	for (i = 0; i < MP_MAX_PLAYERS; i++)
	{
		MP_PLAYER* p = &gMp.players[i];
		if (p->active && MpCmdStrIPrefix(p->name, tok))
		{
			match = p;
			matches++;
		}
	}

	return (matches == 1) ? match : NULL;
}

static void MpListenKick(int pid, int connIndex, const char* args)
{
	char buf[128];
	char* words[8];
	int nw = 0, n, i;
	MP_PLAYER* target = NULL;
	char reason[64];
	char kickMsg[MP_KICK_TEXT_LEN];
	char line[128];

	reason[0] = '\0';
	snprintf(buf, sizeof(buf), "%s", args != NULL ? args : "");
	{
		char* p = buf;
		while (*p != '\0' && nw < 8)
		{
			while (*p == ' ' || *p == '\t')
				p++;
			if (*p == '\0')
				break;
			words[nw++] = p;
			while (*p != '\0' && *p != ' ' && *p != '\t')
				p++;
			if (*p != '\0')
				*p++ = '\0';
		}
	}

	for (n = nw; n > 0; n--)
	{
		char cand[128];

		cand[0] = '\0';
		for (i = 0; i < n; i++)
		{
			if (i > 0 && strlen(cand) + 1 < sizeof(cand))
				strcat(cand, " ");
			if (strlen(cand) + strlen(words[i]) < sizeof(cand))
				strcat(cand, words[i]);
		}
		target = MpFindPlayerByToken(cand);
		if (target != NULL)
		{
			for (i = n; i < nw; i++)
			{
				if (i > n && strlen(reason) + 1 < sizeof(reason))
					strcat(reason, " ");
				if (strlen(reason) + strlen(words[i]) < sizeof(reason))
					strcat(reason, words[i]);
			}
			break;
		}
	}

	if (target == NULL)
	{
		MpHostReply(pid, connIndex, "kick who? (!kick <slot|name> [reason])");
		return;
	}
	if (target->id == gMp.localPlayerId)
	{
		MpHostReply(pid, connIndex, "cannot kick the host");
		return;
	}

	if (reason[0] != '\0')
	{
		snprintf(kickMsg, sizeof(kickMsg), "Kicked by the host: %s", reason);
		snprintf(line, sizeof(line), "%s was kicked by the host: %s", target->name, reason);
	}
	else
	{
		snprintf(kickMsg, sizeof(kickMsg), "You were kicked by the host");
		snprintf(line, sizeof(line), "%s was kicked by the host", target->name);
	}

	MpHostSay(line);
	MpKickPlayerReason(target->id, kickMsg);
}

static void MpListenHelp(int pid, int connIndex, const char* args, int isHost)
{
	char word[24];
	size_t n = 0;
	const char* p = args;

	while (*p != '\0' && *p != ' ' && *p != '\t' && n + 1 < sizeof(word))
		word[n++] = (char)MpCmdAsciiLower((unsigned char)*p++);
	word[n] = '\0';

	if (word[0] == '\0')
	{
		if (isHost)
		{
			MpHostReply(pid, connIndex,
				"Host commands: !map !mode !endvote !endround !restart !kick !vote !help");
		}
		else
		{
			MpHostReply(pid, connIndex,
				"Commands: !vote <city|mp>, !mode, !help [cmd]");
		}
		return;
	}

	if (strcmp(word, "map") == 0 || strcmp(word, "changemap") == 0)
		MpHostReply(pid, connIndex, "!map <city> [mp [0-3]] | !map mp [0-3] -- force map switch (host)");
	else if (strcmp(word, "mode") == 0 || strcmp(word, "gamemode") == 0)
		MpHostReply(pid, connIndex, "!mode [0-3|ride|fox|bomb|cnr] [minutes] -- show or switch mode (host)");
	else if (strcmp(word, "endvote") == 0 || strcmp(word, "cancelvote") == 0)
		MpHostReply(pid, connIndex, "!endvote -- cancel the active map vote (host)");
	else if (strcmp(word, "endround") == 0 || strcmp(word, "skipround") == 0 || strcmp(word, "skip") == 0)
		MpHostReply(pid, connIndex, "!endround -- end the current timed round now (host)");
	else if (strcmp(word, "restart") == 0 || strcmp(word, "restartround") == 0)
		MpHostReply(pid, connIndex, "!restart -- restart the current round now (host)");
	else if (strcmp(word, "kick") == 0)
		MpHostReply(pid, connIndex, "!kick <slot|name> [reason] -- remove a player (host)");
	else if (strcmp(word, "vote") == 0)
		MpHostReply(pid, connIndex, "!vote city <city> [mp [0-3]] | !vote mp [0-3] | !vote cancel");
	else
		MpHostReply(pid, connIndex, "unknown command (try !help)");
}

void MpListenCommand(int pid, int connIndex, const char* text)
{
	MP_CMD_PARSED cmd;
	char line[128];
	int isHost = (pid >= 0 && pid == gMp.localPlayerId);

	if (!MpCmdParse(text, &cmd))
		return;

	if (!MpCmdAuthorize(pid, gMp.localPlayerId, cmd.adminOnly))
	{
		if (gMpCtx != NULL)
			gMpCtx->jer_log(gMpCtx, "[mp] denied !%s from player %d (host only)\n",
				cmd.name, pid);
		snprintf(line, sizeof(line), "!%s is for the host only", cmd.name);
		MpHostReply(pid, connIndex, line);
		return;
	}

	switch (cmd.kind)
	{
	case MP_CMD_HELP:
		MpListenHelp(pid, connIndex, cmd.args, isHost);
		break;

	case MP_CMD_VOTE:
		MpListenVote(pid, cmd.args);
		break;

	case MP_CMD_ENDVOTE:
		MpListenVote(pid, "cancel");
		break;

	case MP_CMD_MAP:
	{
		MP_ROT_STOP to;

		if (cmd.args[0] == '\0')
		{
			MP_ROT_STOP cur = { GameLevel, gBootMpLevel ? 1 : 0, gBootMpArena, -1 };
			char where[24];

			MpRotWhere(&cur, where, sizeof(where));
			snprintf(line, sizeof(line), "map: %s -- !map <city> [mp [0-3]] | !map mp [0-3]", where);
			MpHostReply(pid, connIndex, line);
			break;
		}
		if (!MpLVoteParse(cmd.args, &to))
		{
			MpHostReply(pid, connIndex, "usage: !map <city> [mp [0-3]] | !map mp [0-3]");
			break;
		}
		if (to.shape && (to.arena >= MpArenaCount(to.city) || !MpArenaEveryoneHas(to.city, to.arena)))
		{
			MpHostReply(pid, connIndex, to.arena >= MpArenaCount(to.city)
				? "that city has only MP 0 and MP 1"
				: "not everyone has that map installed (BAKE_D1_CARS builds Vegas MP 2/3)");
			break;
		}
		if (to.city == GameLevel && to.shape == (gBootMpLevel ? 1 : 0) &&
			(!to.shape || to.arena == gBootMpArena))
		{
			MpHostReply(pid, connIndex, "the game is already on that map");
			break;
		}
		gMpLVote.active = 0;
		gMpRelaunch.mode = -1;
		gMpRelaunch.modeSeconds = -1;
		MpListenSwitch(&to, "host command");
		break;
	}

	case MP_CMD_MODE:
	{
		int mode = -1, sec = -1;

		if (cmd.args[0] == '\0')
		{
			if (MpModeUsesTimer(gMp.gamemode))
				snprintf(line, sizeof(line), "mode: %d (%s), %ds rounds",
					gMp.gamemode, MpModeName(gMp.gamemode), MpSessionModeSeconds());
			else
				snprintf(line, sizeof(line), "mode: %d (%s)",
					gMp.gamemode, MpModeName(gMp.gamemode));
			MpHostReply(pid, connIndex, line);
			break;
		}
		if (!MpCmdParseMode(cmd.args, &mode, &sec))
		{
			MpHostReply(pid, connIndex, "usage: !mode <0-3|ride|fox|bomb|cnr> [minutes]");
			break;
		}
		{
			MP_ROT_STOP cur = { GameLevel, gBootMpLevel ? 1 : 0, gBootMpArena, -1 };

			gMpLVote.active = 0;
			gMpRelaunch.mode = mode;
			gMpRelaunch.modeSeconds = sec;
			snprintf(line, sizeof(line), "mode %s", MpModeName(mode));
			MpListenSwitch(&cur, line);
		}
		break;
	}

	case MP_CMD_ENDROUND:
		if (!gMp.running)
		{
			MpHostReply(pid, connIndex, "match is not running yet");
			break;
		}
		if (!MpModeUsesTimer(gMp.gamemode))
		{
			MpHostReply(pid, connIndex, "current mode has no round timer");
			break;
		}
		if (MpHostMarkForceEnd())
			MpHostSay("Round ended by the host");
		else
			MpHostReply(pid, connIndex, "no active round to end");
		break;

	case MP_CMD_RESTART:
		if (!gMp.running)
		{
			MpHostReply(pid, connIndex, "match is not running yet");
			break;
		}
		if (MpHostMarkForceRestart())
			MpHostSay("Round restarted by the host");
		else
			MpHostReply(pid, connIndex, "cannot restart round right now");
		break;

	case MP_CMD_KICK:
		MpListenKick(pid, connIndex, cmd.args);
		break;

	case MP_CMD_NONE:
	default:
		if (gMpCtx != NULL && !isHost)
			gMpCtx->jer_log(gMpCtx, "[mp] dropped chat command '!%s' from player %d (not relayed)\n",
				cmd.name, pid);
		snprintf(line, sizeof(line), "unknown command '!%s' (try !help)", cmd.name);
		MpHostReply(pid, connIndex, line);
		break;
	}
}
