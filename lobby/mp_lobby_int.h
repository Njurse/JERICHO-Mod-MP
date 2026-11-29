/*
 * lobby/mp_lobby_int.h -- what the lobby's files share (private to mp_lobby.c and lobby/).
 *
 * The lobby used to be one file. It is split by topic -- host/join/leave and the rules
 * (mp_lobby.c), the roster, the HELLO/WELCOME handshake, the listen host's vote and
 * rotation, its chat commands, chat/kick, rejoin and the client side -- and the
 * symbols that cross a file boundary are declared once here. The public surface
 * stays mp.h / mp_session_int.h.
 */
#ifndef MP_LOBBY_INT_H
#define MP_LOBBY_INT_H

#include "mp_session_int.h"
#include "mp_cmd.h"

#define MP_LVOTE_MS		30000
#define MP_LVOTE_COOLDOWN_MS	15000
#define MP_ROTATE_DELAY_MS	4000	/* after the round's end: let the result show */
#define MP_ROT_CITIES		4
#define MP_ROT_ARENAS_MAX	4	/* mp 0.25: Vegas has 4 (MpArenaCount); the rest 2 */

typedef struct
{
	int city;	/* GameLevel 0..3 */
	int shape;	/* 1 = multiplayer map, 0 = the full city */
	int arena;	/* the multiplayer map, 0/1 */
	int area;	/* reserved: a stop inside one map; -1 = the whole level */
} MP_ROT_STOP;

#define MP_JOINLEAVE_LEAVE_DELAY_MS	1000
#define MP_REJOIN_EVERY_MS	4000
#define MP_REJOIN_FIRST_MS	2500
#define MP_REJOIN_QUIET_MS		(MP_REJOIN_FIRST_MS + MP_REJOIN_WINDOW_MS + 30000)
#define MP_REJOIN_WINDOW_MS	20000

#define MP_LVOTE_MAP		0	/* gMpLVote.kind: a map (gMpLVote.to) */
#define MP_LVOTE_TIME		1	/* the time of day (gMpLVote.value: TIME_*) */
#define MP_LVOTE_WEATHER	2	/* the weather (gMpLVote.value: 0 clear, 1 rain, 2 wet) */

/* the listen host's vote and relaunch state (defined in mp_lobby_listen.c) */
typedef struct
{
	int active;
	int kind;	/* MP_LVOTE_* */
	int value;	/* MP_LVOTE_TIME / _WEATHER: the index voted for */
	MP_ROT_STOP to;
	unsigned long untilMs, cooldownUntilMs;
	unsigned char yes[MP_MAX_PLAYERS];
} MP_LVOTE;

typedef struct
{
	int state;		/* 0 none, 1 leave the level, 2 waiting for the frontend */
	MP_ROT_STOP to;
	unsigned long atMs;	/* a delayed switch (rotation) */
	int lastRound, rounds;	/* round counting for the rotation */
	int levelCity, levelShape, levelArena;
	int mode;		/* -1 = keep gMp.gamemode; >= 0 = switch mode on relaunch */
	int modeSeconds;	/* -1 = keep mode time; > 0 = override round seconds on relaunch */
} MP_RELAUNCH;

extern MP_LVOTE gMpLVote;
extern MP_RELAUNCH gMpRelaunch;

/* ---- shared between the lobby files ---- */
int MpBeginJoinAsync(const char* host, int port);
void MpLeaveSession(void);
uint8_t MpCityToWire(int city);
int MpCityFromWire(uint8_t wire);
void MpHostSendRoster(void);
int MpPlayerCarReady(const MP_PLAYER* p);
uint32_t MpRulesForPeer(void);
int MpStartMatch(void);
void MpRejoinCancel(const char* why);
void MpHostSay(const char* text);	/* mp_lobby_listen.c */
void MpKickPlayerReason(int playerId, const char* reason);	/* mp_lobby_chat.c */
int MpLVoteParse(const char* args, MP_ROT_STOP* to);	/* mp_lobby_listen.c */
void MpListenCommand(int pid, int connIndex, const char* text);	/* mp_lobby_cmd.c */
void MpListenSwitch(const MP_ROT_STOP* to, const char* why);	/* mp_lobby_listen.c */
void MpListenVote(int pid, const char* args);	/* mp_lobby_listen.c */
int MpPlayerCarCity(int city, int isSlot);	/* mp_lobby.c */
int MpPlayerCarModel(int car, int isSlot);	/* mp_lobby.c */
void MpRejoinArm(void);	/* mp_lobby_rejoin.c */
void MpRotWhere(const MP_ROT_STOP* s, char* out, int max);	/* mp_lobby_listen.c */
void MpRulesAdopt(uint32_t packed, const char* how);	/* mp_lobby.c */
//@@EXPORTS@@

#endif /* MP_LOBBY_INT_H */
