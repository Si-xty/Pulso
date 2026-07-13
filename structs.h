#ifndef STRUCTS_H
#define STRUCTS_H

#define MAX_PLAYERS  8
#define MAX_NAME     32
#define HP_INITIAL   10
#define ROUND_SECS   5
#define PORT_DEFAULT 9090

typedef enum {
    ACT_ATACAR      = 0,
    ACT_ESQUIVAR    = 1,
    ACT_SUPERATAQUE = 2,
    ACT_CURAR       = 3,
    ACT_TIMEOUT     = 4
} ActionType;

typedef struct {
    int        player_id;
    ActionType action;
    int        target_id;
    long       lamport_ts;
} Action;

typedef struct {
    int  round;
    int  hp[MAX_PLAYERS];
    int  alive[MAX_PLAYERS];
    char names[MAX_PLAYERS][MAX_NAME];
    int  n_players;
    int  fury_active;
    int  winner_id;
} GameState;

typedef struct {
    int  player_id;
    int  n_players;
    char names[MAX_PLAYERS][MAX_NAME];
} Handshake;

#endif
