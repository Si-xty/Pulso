#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <sys/time.h>
#include <sys/select.h>
#include <unistd.h>
#include "structs.h"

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

static const char *act_str(ActionType a) {
    switch (a) {
        case ACT_ATACAR:      return "ATACA";
        case ACT_ESQUIVAR:    return "ESQUIVA";
        case ACT_SUPERATAQUE: return "SUPERATAQUE";
        case ACT_CURAR:       return "CURA";
        default:              return "ESQUIVA";
    }
}

static void mostrar_hud(const GameState *gs, int my_id) {
    printf("\n========================================================\n");
    printf("  RONDA %d", gs->round);
    if (gs->fury_active) printf("    *** FURIA COLECTIVA ACTIVA (+1 dano) ***");
    printf("\n--------------------------------------------------------\n");
    for (int i = 0; i < gs->n_players; i++) {
        printf("   [%d] %-14s ", i, gs->names[i]);
        if (gs->alive[i]) {
            printf("HP %2d/%d", gs->hp[i], HP_INITIAL);
            int bars = gs->hp[i];
            printf("  [");
            for (int b = 0; b < HP_INITIAL; b++) putchar(b < bars ? '#' : '.');
            printf("]");
        } else {
            printf("ELIMINADO");
        }
        if (i == my_id) printf("   <- TU");
        printf("\n");
    }
    printf("--------------------------------------------------------\n");
    printf("  Acciones:  A<id>=Atacar   E=Esquivar   S<id>=Superataque   C=Curar\n");
    printf("  (Tienes %d s. Sin respuesta = ESQUIVAR automatico)\n", ROUND_SECS);
    printf("  >> ");
    fflush(stdout);
}

static int leer_accion_con_timeout(int my_id, const GameState *gs, Action *act) {
    fd_set rfds;
    FD_ZERO(&rfds);
    FD_SET(STDIN_FILENO, &rfds);
    struct timeval tv;
    tv.tv_sec  = ROUND_SECS;
    tv.tv_usec = 0;

    int r = select(STDIN_FILENO + 1, &rfds, NULL, NULL, &tv);

    act->player_id = my_id;
    act->target_id = -1;

    if (r <= 0) {
        printf("\n  (tiempo agotado -> ESQUIVAR automatico)\n");
        act->action = ACT_TIMEOUT;
        return 0;
    }

    char line[64];
    if (!fgets(line, sizeof(line), stdin)) {
        act->action = ACT_TIMEOUT;
        return 0;
    }

    char c = (char)toupper((unsigned char)line[0]);
    int id = -1;
    sscanf(line + 1, "%d", &id);

    switch (c) {
        case 'A':
            act->action = ACT_ATACAR;
            act->target_id = id;
            break;
        case 'S':
            act->action = ACT_SUPERATAQUE;
            act->target_id = id;
            break;
        case 'C':
            act->action = ACT_CURAR;
            if (gs->hp[my_id] <= 2)
                printf("  (Aviso: no puedes curar con HP<=2; quedaras expuesto)\n");
            break;
        case 'E':
        default:
            act->action = ACT_ESQUIVAR;
            break;
    }

    if ((act->action == ACT_ATACAR || act->action == ACT_SUPERATAQUE)) {
        if (id < 0 || id >= gs->n_players || id == my_id || !gs->alive[id]) {
            printf("  (Objetivo invalido -> ESQUIVAR)\n");
            act->action = ACT_ESQUIVAR;
            act->target_id = -1;
        }
    }
    return 1;
}

int main(int argc, char *argv[]) {
    if (argc < 3) {
        printf("Uso: %s <IP_servidor> <puerto>\n", argv[0]);
        return 1;
    }
    const char *ip = argv[1];
    int port = atoi(argv[2]);

    int sock = socket(AF_INET, SOCK_STREAM, 0);
    if (sock < 0) { perror("socket"); exit(1); }

    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_port   = htons(port);
    addr.sin_addr.s_addr = inet_addr(ip);

    if (connect(sock, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
        perror("connect");
        printf("No se pudo conectar a %s:%d\n", ip, port);
        exit(1);
    }
    printf("Conectado a PULSO en %s:%d\n", ip, port);

    char nombre[MAX_NAME];
    printf("Ingresa tu nombre: ");
    fflush(stdout);
    if (!fgets(nombre, sizeof(nombre), stdin)) strcpy(nombre, "Jugador");
    nombre[strcspn(nombre, "\n")] = '\0';
    if (strlen(nombre) == 0) strcpy(nombre, "Jugador");

    char namebuf[MAX_NAME];
    memset(namebuf, 0, MAX_NAME);
    snprintf(namebuf, MAX_NAME, "%s", nombre);
    send_all(sock, namebuf, MAX_NAME);

    Handshake hs;
    if (recv_all(sock, &hs, sizeof(hs)) <= 0) {
        printf("Conexion cerrada por el servidor.\n");
        close(sock);
        exit(1);
    }
    int my_id = hs.player_id;
    printf("\nBienvenido, %s. Eres el jugador [%d] de %d.\n",
           namebuf, my_id, hs.n_players);
    printf("Esperando a que comience la partida...\n");

    long lamport = 0;

    while (1) {
        GameState gs;
        if (recv_all(sock, &gs, sizeof(gs)) <= 0) {
            printf("\nConexion cerrada por el servidor.\n");
            break;
        }
        lamport++;

        if (gs.winner_id != -1) {
            printf("\n############################################\n");
            if (gs.winner_id == my_id)
                printf("   VICTORIA!  Eres el ultimo en pie, %s!\n", namebuf);
            else if (gs.winner_id >= 0)
                printf("   Fin del juego. Ganador: [%d] %s\n",
                       gs.winner_id, gs.names[gs.winner_id]);
            else
                printf("   EMPATE: todos fueron eliminados.\n");
            printf("############################################\n");
            break;
        }

        if (!gs.alive[my_id]) {
            printf("\n[Ronda %d] Has sido eliminado. Observando la partida...\n",
                   gs.round);
            continue;
        }

        mostrar_hud(&gs, my_id);
        Action act;
        leer_accion_con_timeout(my_id, &gs, &act);

        lamport++;
        act.lamport_ts = lamport;
        act.player_id  = my_id;

        if (act.action == ACT_TIMEOUT)
            printf("  -> Enviado: ESQUIVAR (timeout)  [Lamport %ld]\n", lamport);
        else if (act.action == ACT_ATACAR || act.action == ACT_SUPERATAQUE)
            printf("  -> Enviado: %s a %d  [Lamport %ld]\n",
                   act_str(act.action), act.target_id, lamport);
        else
            printf("  -> Enviado: %s  [Lamport %ld]\n", act_str(act.action), lamport);

        if (send_all(sock, &act, sizeof(act)) <= 0) {
            printf("Error al enviar la accion.\n");
            break;
        }
    }

    close(sock);
    return 0;
}
