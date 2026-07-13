#include <mpi.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <sys/time.h>
#include <sys/select.h>
#include <unistd.h>
#include "structs.h"

#define COLLECT_WINDOW_SECS (ROUND_SECS + 2)

void run_gateway(int n_players);
void run_player_manager(int rank, int n_players);
int  compute_player_hp(int player, int start_hp, const Action *acts,
                       int n, int fury);

static int send_all(int fd, const void *buf, size_t n) {
    size_t sent = 0;
    const char *p = (const char *)buf;
    while (sent < n) {
        ssize_t r = send(fd, p + sent, n - sent, 0);
        if (r <= 0) return (int)r;
        sent += (size_t)r;
    }
    return (int)sent;
}

static int recv_all(int fd, void *buf, size_t n) {
    size_t got = 0;
    char *p = (char *)buf;
    while (got < n) {
        ssize_t r = recv(fd, p + got, n - got, 0);
        if (r <= 0) return (int)r;
        got += (size_t)r;
    }
    return (int)got;
}

int compute_player_hp(int player, int start_hp, const Action *acts,
                      int n, int fury) {
    if (start_hp <= 0) return 0;

    int hp = start_hp;

    const Action *mine = NULL;
    for (int i = 0; i < n; i++)
        if (acts[i].player_id == player) { mine = &acts[i]; break; }

    int immune = (mine && (mine->action == ACT_ESQUIVAR ||
                           mine->action == ACT_TIMEOUT));

    for (int i = 0; i < n; i++) {
        const Action *a = &acts[i];

        if (a->player_id == player) {
            if (a->action == ACT_CURAR) {
                if (start_hp > 2) {
                    hp += 2;
                    if (hp > HP_INITIAL) hp = HP_INITIAL;
                }
            } else if (a->action == ACT_SUPERATAQUE) {
                int tgt = a->target_id;
                if (tgt >= 0 && tgt != player) {
                    for (int j = 0; j < n; j++) {
                        if (acts[j].player_id == tgt) {
                            ActionType ta = acts[j].action;
                            if ((ta == ACT_ATACAR || ta == ACT_SUPERATAQUE) &&
                                acts[j].target_id == player) {
                                hp -= 2;
                                if (hp < 0) hp = 0;
                            }
                            break;
                        }
                    }
                }
            }
        } else {
            if (immune) continue;
            if (a->target_id != player) continue;
            int dmg = 0;
            if (a->action == ACT_ATACAR)      dmg = 3 + (fury ? 1 : 0);
            else if (a->action == ACT_SUPERATAQUE) dmg = 6 + (fury ? 1 : 0);
            if (dmg > 0) {
                hp -= dmg;
                if (hp < 0) hp = 0;
            }
        }
    }
    if (hp < 0) hp = 0;
    return hp;
}

static int cmp_action(const void *x, const void *y) {
    const Action *a = (const Action *)x;
    const Action *b = (const Action *)y;
    if (a->lamport_ts != b->lamport_ts)
        return (a->lamport_ts < b->lamport_ts) ? -1 : 1;
    return a->player_id - b->player_id;
}

static const Action *find_action(const Action *acts, int n, int pid) {
    for (int i = 0; i < n; i++)
        if (acts[i].player_id == pid) return &acts[i];
    return NULL;
}

static const char *act_str(ActionType a) {
    switch (a) {
        case ACT_ATACAR:      return "ATACA";
        case ACT_ESQUIVAR:    return "ESQUIVA";
        case ACT_SUPERATAQUE: return "SUPERATAQUE";
        case ACT_CURAR:       return "CURA";
        case ACT_TIMEOUT:     return "ESQUIVA(timeout)";
        default:              return "?";
    }
}

typedef struct {
    int        round;
    int        fury;
    ActionType action[MAX_PLAYERS];
    int        target[MAX_PLAYERS];
    long       ts[MAX_PLAYERS];
    int        hp_before[MAX_PLAYERS];
    int        hp_after[MAX_PLAYERS];
    int        alive_before[MAX_PLAYERS];
} RoundLog;

static void log_append(RoundLog **h, int *cap, int *len, RoundLog r) {
    if (*len == *cap) {
        *cap = (*cap == 0) ? 16 : (*cap * 2);
        *h = (RoundLog *)realloc(*h, (size_t)(*cap) * sizeof(RoundLog));
    }
    (*h)[(*len)++] = r;
}

static void collect_actions(int *client_socks, const GameState *gs,
                            int n, Action *acts, long *lamport) {
    for (int i = 0; i < n; i++) {
        acts[i].player_id  = i;
        acts[i].action     = ACT_ESQUIVAR;
        acts[i].target_id  = -1;
        acts[i].lamport_ts = 0;
    }

    int responded[MAX_PLAYERS];
    int waiting = 0;
    for (int i = 0; i < n; i++) {
        if (gs->alive[i]) { responded[i] = 0; waiting++; }
        else              { responded[i] = 1; }
    }

    struct timeval start;
    gettimeofday(&start, NULL);

    while (waiting > 0) {
        struct timeval now;
        gettimeofday(&now, NULL);
        double elapsed = (now.tv_sec - start.tv_sec) +
                         (now.tv_usec - start.tv_usec) / 1e6;
        double remaining = COLLECT_WINDOW_SECS - elapsed;
        if (remaining <= 0) break;

        fd_set rfds;
        FD_ZERO(&rfds);
        int maxfd = 0;
        for (int i = 0; i < n; i++) {
            if (gs->alive[i] && !responded[i]) {
                FD_SET(client_socks[i], &rfds);
                if (client_socks[i] > maxfd) maxfd = client_socks[i];
            }
        }

        struct timeval tv;
        tv.tv_sec  = (long)remaining;
        tv.tv_usec = (long)((remaining - (double)tv.tv_sec) * 1e6);

        int r = select(maxfd + 1, &rfds, NULL, NULL, &tv);
        if (r <= 0) break;

        for (int i = 0; i < n; i++) {
            if (gs->alive[i] && !responded[i] && FD_ISSET(client_socks[i], &rfds)) {
                Action a;
                if (recv_all(client_socks[i], &a, sizeof(Action)) <= 0) {
                    responded[i] = 1; waiting--;
                    continue;
                }
                if (a.lamport_ts > *lamport) *lamport = a.lamport_ts;
                (*lamport)++;

                a.player_id = i;
                if (a.action == ACT_TIMEOUT) {
                    a.action = ACT_ESQUIVAR;
                    a.target_id = -1;
                }
                acts[i] = a;
                responded[i] = 1; waiting--;
            }
        }
    }
}

void run_gateway(int n_players) {
    int server_fd;
    int client_socks[MAX_PLAYERS];
    struct sockaddr_in addr;
    GameState gs;
    Action actions[MAX_PLAYERS];
    long lamport = 0;

    RoundLog *history = NULL;
    int hcap = 0, hlen = 0;

    server_fd = socket(AF_INET, SOCK_STREAM, 0);
    if (server_fd < 0) { perror("socket"); MPI_Abort(MPI_COMM_WORLD, 1); }

    int opt = 1;
    setsockopt(server_fd, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));

    memset(&addr, 0, sizeof(addr));
    addr.sin_family      = AF_INET;
    addr.sin_addr.s_addr = INADDR_ANY;
    addr.sin_port        = htons(PORT_DEFAULT);

    if (bind(server_fd, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
        perror("bind"); MPI_Abort(MPI_COMM_WORLD, 1);
    }
    if (listen(server_fd, n_players) < 0) {
        perror("listen"); MPI_Abort(MPI_COMM_WORLD, 1);
    }
    printf("[Servidor] Escuchando en puerto %d - esperando %d jugadores...\n",
           PORT_DEFAULT, n_players);
    fflush(stdout);

    memset(&gs, 0, sizeof(gs));
    gs.n_players  = n_players;
    gs.winner_id  = -1;
    gs.fury_active = 0;
    gs.round      = 1;
    for (int i = 0; i < n_players; i++) { gs.hp[i] = HP_INITIAL; gs.alive[i] = 1; }

    for (int i = 0; i < n_players; i++) {
        struct sockaddr_in caddr; socklen_t clen = sizeof(caddr);
        int cs = accept(server_fd, (struct sockaddr *)&caddr, &clen);
        if (cs < 0) { perror("accept"); i--; continue; }

        char name[MAX_NAME];
        if (recv_all(cs, name, MAX_NAME) <= 0) { close(cs); i--; continue; }
        name[MAX_NAME - 1] = '\0';

        client_socks[i] = cs;
        strncpy(gs.names[i], name, MAX_NAME - 1);
        gs.names[i][MAX_NAME - 1] = '\0';
        printf("[Servidor] Jugador %d conectado: %s\n", i, gs.names[i]);
        fflush(stdout);
    }
    printf("[Servidor] Todos conectados. Comienza PULSO!\n");
    fflush(stdout);

    for (int i = 0; i < n_players; i++) {
        Handshake hs;
        hs.player_id = i;
        hs.n_players = n_players;
        memcpy(hs.names, gs.names, sizeof(gs.names));
        send_all(client_socks[i], &hs, sizeof(hs));
    }

    printf("[Servidor] Enviando estado inicial a clientes...\n");
    fflush(stdout);
    for (int i = 0; i < n_players; i++)
        send_all(client_socks[i], &gs, sizeof(gs));

    int fury = 0;

    while (1) {
        MPI_Bcast(&gs, sizeof(GameState), MPI_BYTE, 0, MPI_COMM_WORLD);
        if (gs.winner_id != -1) break;

        collect_actions(client_socks, &gs, n_players, actions, &lamport);
        qsort(actions, n_players, sizeof(Action), cmp_action);

        MPI_Bcast(actions, sizeof(Action) * n_players, MPI_BYTE, 0, MPI_COMM_WORLD);
        MPI_Barrier(MPI_COMM_WORLD);

        int local_hp = 0;
        int all_hp[MAX_PLAYERS + 1];
        MPI_Gather(&local_hp, 1, MPI_INT, all_hp, 1, MPI_INT, 0, MPI_COMM_WORLD);

        int total_hp = 0;
        MPI_Allreduce(&local_hp, &total_hp, 1, MPI_INT, MPI_SUM, MPI_COMM_WORLD);
        int fury_next = (total_hp < (int)(0.30 * n_players * HP_INITIAL));

        int hp_before[MAX_PLAYERS], alive_before[MAX_PLAYERS];
        for (int i = 0; i < n_players; i++) {
            hp_before[i]    = gs.hp[i];
            alive_before[i] = gs.alive[i];
        }
        for (int i = 0; i < n_players; i++) {
            gs.hp[i]    = all_hp[i + 1];
            gs.alive[i] = (gs.hp[i] > 0) ? 1 : 0;
        }
        gs.fury_active = fury_next;

        int ac = 0, last = -1;
        for (int i = 0; i < n_players; i++)
            if (gs.hp[i] > 0) { ac++; last = i; }
        if      (ac == 1) gs.winner_id = last;
        else if (ac == 0) gs.winner_id = -2;
        else              gs.winner_id = -1;

        int round_now = gs.round;
        printf("\n--- Ronda %d %s---------------------------------\n",
               round_now, fury ? "[FURIA ACTIVA] " : "");
        for (int i = 0; i < n_players; i++) {
            const Action *a = find_action(actions, n_players, i);
            char desc[48];
            if (!alive_before[i]) {
                snprintf(desc, sizeof(desc), "(eliminado)");
            } else if (a && (a->action == ACT_ATACAR || a->action == ACT_SUPERATAQUE)) {
                snprintf(desc, sizeof(desc), "%s a %d", act_str(a->action), a->target_id);
            } else {
                snprintf(desc, sizeof(desc), "%s", a ? act_str(a->action) : "ESQUIVA");
            }
            int d = hp_before[i] - gs.hp[i];
            char delta[8];
            if (d > 0)      snprintf(delta, sizeof(delta), "-%d", d);
            else if (d < 0) snprintf(delta, sizeof(delta), "+%d", -d);
            else            snprintf(delta, sizeof(delta), " 0");
            long ts = a ? a->lamport_ts : 0;
            printf("  [%d] %-14s HP %2d->%2d (%3s)  %-16s (Lamport:%ld)\n",
                   i, gs.names[i], hp_before[i], gs.hp[i], delta, desc, ts);
        }

        printf("    Resolucion (orden Lamport):\n");
        int work[MAX_PLAYERS];
        for (int i = 0; i < n_players; i++) work[i] = hp_before[i];
        int hubo = 0;
        for (int i = 0; i < n_players; i++) {
            const Action *a = &actions[i];
            if (!alive_before[a->player_id]) continue;
            if (a->action != ACT_ATACAR && a->action != ACT_SUPERATAQUE) continue;
            int tgt = a->target_id;
            if (tgt < 0 || tgt >= n_players) continue;
            hubo = 1;
            const Action *ta = find_action(actions, n_players, tgt);
            int tgt_immune = (ta && (ta->action == ACT_ESQUIVAR ||
                                     ta->action == ACT_TIMEOUT));
            int base = (a->action == ACT_SUPERATAQUE ? 6 : 3) + (fury ? 1 : 0);
            printf("      ts=%ld  P%d %-11s P%d : ",
                   a->lamport_ts, a->player_id, act_str(a->action), tgt);
            if (tgt_immune) {
                printf("esquivado (sin efecto)\n");
            } else if (work[tgt] <= 0) {
                printf("objetivo ya eliminado, NO se aplica\n");
            } else {
                work[tgt] -= base; if (work[tgt] < 0) work[tgt] = 0;
                printf("-%d HP  (P%d ahora %d)\n", base, tgt, work[tgt]);
            }
        }
        if (!hubo) printf("      (sin ataques esta ronda)\n");
        fflush(stdout);

        RoundLog L;
        L.round = round_now; L.fury = fury;
        for (int i = 0; i < n_players; i++) {
            const Action *a = find_action(actions, n_players, i);
            L.action[i]       = a ? a->action : ACT_ESQUIVAR;
            L.target[i]       = a ? a->target_id : -1;
            L.ts[i]           = a ? a->lamport_ts : 0;
            L.hp_before[i]    = hp_before[i];
            L.hp_after[i]     = gs.hp[i];
            L.alive_before[i] = alive_before[i];
        }
        log_append(&history, &hcap, &hlen, L);

        gs.round = round_now + 1;
        for (int i = 0; i < n_players; i++)
            send_all(client_socks[i], &gs, sizeof(gs));

        fury = fury_next;
        MPI_Barrier(MPI_COMM_WORLD);
    }

    printf("\n==================== HISTORIAL DE LA PARTIDA ====================\n");
    for (int r = 0; r < hlen; r++) {
        RoundLog *L = &history[r];
        printf("Ronda %d%s\n", L->round, L->fury ? "  [FURIA]" : "");
        for (int i = 0; i < n_players; i++) {
            char desc[48];
            if (!L->alive_before[i])
                snprintf(desc, sizeof(desc), "(eliminado)");
            else if (L->action[i] == ACT_ATACAR || L->action[i] == ACT_SUPERATAQUE)
                snprintf(desc, sizeof(desc), "%s a %d", act_str(L->action[i]), L->target[i]);
            else
                snprintf(desc, sizeof(desc), "%s", act_str(L->action[i]));
            int d = L->hp_before[i] - L->hp_after[i];
            char delta[8];
            if (d > 0)      snprintf(delta, sizeof(delta), "-%d", d);
            else if (d < 0) snprintf(delta, sizeof(delta), "+%d", -d);
            else            snprintf(delta, sizeof(delta), " 0");
            printf("   [%d] %-14s HP %2d->%2d (%3s)  %-16s (Lamport:%ld)\n",
                   i, gs.names[i], L->hp_before[i], L->hp_after[i],
                   delta, desc, L->ts[i]);
        }
    }
    printf("----------------------------------------------------------------\n");
    if (gs.winner_id >= 0)
        printf("GANADOR: [%d] %s\n", gs.winner_id, gs.names[gs.winner_id]);
    else
        printf("EMPATE: todos eliminados.\n");
    printf("================================================================\n");
    fflush(stdout);

    for (int i = 0; i < n_players; i++) close(client_socks[i]);
    close(server_fd);
    free(history);
}

void run_player_manager(int rank, int n_players) {
    int my_idx = rank - 1;
    int my_hp  = HP_INITIAL;
    int fury   = 0;
    Action actions[MAX_PLAYERS];
    GameState gs;

    while (1) {
        MPI_Bcast(&gs, sizeof(GameState), MPI_BYTE, 0, MPI_COMM_WORLD);
        if (gs.winner_id != -1) break;

        MPI_Bcast(actions, sizeof(Action) * n_players, MPI_BYTE, 0, MPI_COMM_WORLD);
        MPI_Barrier(MPI_COMM_WORLD);

        my_hp = compute_player_hp(my_idx, my_hp, actions, n_players, fury);

        int local_hp = my_hp;
        MPI_Gather(&local_hp, 1, MPI_INT, NULL, 0, MPI_INT, 0, MPI_COMM_WORLD);

        int total_hp = 0;
        MPI_Allreduce(&local_hp, &total_hp, 1, MPI_INT, MPI_SUM, MPI_COMM_WORLD);
        fury = (total_hp < (int)(0.30 * n_players * HP_INITIAL));

        MPI_Barrier(MPI_COMM_WORLD);
    }
}

int main(int argc, char *argv[]) {
    MPI_Init(&argc, &argv);

    int rank, size;
    MPI_Comm_rank(MPI_COMM_WORLD, &rank);
    MPI_Comm_size(MPI_COMM_WORLD, &size);

    if (argc < 2) {
        if (rank == 0)
            printf("Uso: mpirun -np N+1 %s N\n", argv[0]);
        MPI_Finalize();
        return 1;
    }

    int n_players = atoi(argv[1]);
    if (n_players < 2 || n_players > MAX_PLAYERS || size != n_players + 1) {
        if (rank == 0) {
            printf("[ERROR] Se requieren %d ranks (N+1) con 2 <= N <= %d.\n",
                   n_players + 1, MAX_PLAYERS);
            printf("        Ejecutado con N=%d y %d procesos.\n", n_players, size);
        }
        MPI_Finalize();
        return 1;
    }

    if (rank == 0) run_gateway(n_players);
    else           run_player_manager(rank, n_players);

    MPI_Finalize();
    return 0;
}
