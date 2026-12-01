/* * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * *
 *   mupen64plus-ui-inn - netplay_server.c                                 *
 *   Copyright (C) 2026 mupen64plus-pow2 contributors                      *
 *                                                                         *
 *   This program is free software; you can redistribute it and/or modify  *
 *   it under the terms of the GNU General Public License as published by  *
 *   the Free Software Foundation; either version 2 of the License, or     *
 *   (at your option) any later version.                                   *
 * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * */

/* See netplay_server.h. The wire format is the client's, src/main/netplay.c in the core: big-endian words. */

#include "netplay_server.h"

#if defined(WIN32)
int netplay_server_start(const struct netplay_server_cfg *cfg) { (void)cfg; return -1; }
void netplay_server_stop(void) {}
#else

#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <pthread.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#include "m64p_types.h"
#include "main.h"

#define NS_SETTINGS_SIZE 88             /* the core fork's struct netplay_settings on the wire */
#define NS_MAX_CONN 8
#define NS_RING 4096                    /* events kept per player */
#define NS_MAX_EVENTS 48                /* per UDP reply: 5 + 9 * 48 = 437 bytes, under the client's 512 */
#define NS_MAX_SAVES 8
#define NS_SYNC_SLOTS 16

enum { TCP_SEND_SAVE = 1, TCP_RECEIVE_SAVE, TCP_SEND_SETTINGS, TCP_RECEIVE_SETTINGS, TCP_REGISTER_PLAYER,
       TCP_GET_REGISTRATION, TCP_DISCONNECT_NOTICE };
enum { UDP_SEND_KEY_INFO = 0, UDP_RECEIVE_KEY_INFO, UDP_REQUEST_KEY_INFO, UDP_RECEIVE_KEY_INFO_GRATUITOUS, UDP_SYNC_DATA };

struct ns_conn {
    int fd;
    uint8_t *buf;
    size_t len, cap;
    uint32_t reg_id;                    /* of its registrations (0: none yet) */
    int want_settings;
    int want_reg;
    char want_save[16];                 /* extension of a save asked for, "" = none */
    int udp_known;
    struct sockaddr_in udp;
    uint32_t count;                     /* highest event count it asked for: its progress, for the lag */
};

struct ns_player {
    uint32_t reg_id;                    /* 0: free */
    uint8_t plugin, rawdata;
    int disconnected;
    uint32_t head;                      /* events [0, head) are known */
    uint32_t keys[NS_RING];
    uint8_t plug[NS_RING];
};

struct ns_save {
    char ext[16];
    uint8_t *data;
    uint32_t size;
};

struct ns_sync {
    int used;
    uint32_t vi;
    uint8_t regs[512];
    int len;
};

static struct {
    struct netplay_server_cfg cfg;
    int tcp, udp;
    pthread_t thread;
    volatile int stop;
    int running;
    uint64_t t0;
    struct ns_conn conn[NS_MAX_CONN];
    struct ns_player pl[4];
    int have_settings;
    uint8_t settings[NS_SETTINGS_SIZE];
    struct ns_save saves[NS_MAX_SAVES];
    int reg_sent;                       /* the registration list went out: the game has started */
    uint8_t status;                     /* bit 0 desync, bit p+1 player p disconnected */
    struct ns_sync sync[NS_SYNC_SLOTS];
} S;

static uint64_t now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000u + (uint64_t)ts.tv_nsec / 1000000u;
}

static uint32_t rd32(const uint8_t *p) { return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3]; }
static void wr32(uint8_t *p, uint32_t v) { p[0] = (uint8_t)(v >> 24); p[1] = (uint8_t)(v >> 16); p[2] = (uint8_t)(v >> 8); p[3] = (uint8_t)v; }

static int send_all(int fd, const void *data, size_t n)
{
    const uint8_t *p = data;
    while (n > 0)
    {
        ssize_t r = send(fd, p, n, MSG_NOSIGNAL);
        if (r < 0 && errno == EINTR)
            continue;
        if (r <= 0)
            return -1;
        p += r;
        n -= (size_t)r;
    }
    return 0;
}

/* ---- inputs */

static void store_event(int p, uint32_t idx, uint32_t keys, uint8_t plugin)
{
    struct ns_player *pl = &S.pl[p];
    if (idx < pl->head || idx >= pl->head + NS_RING / 2)
        return;                                     /* known already (first wins), or absurdly far ahead */
    /* a gap: the packets in between were lost; repeat the last known input (the same for every player) */
    uint32_t prev_keys = pl->head ? pl->keys[(pl->head - 1) % NS_RING] : 0;
    uint8_t prev_plug = pl->head ? pl->plug[(pl->head - 1) % NS_RING] : pl->plugin;
    while (pl->head < idx)
    {
        pl->keys[pl->head % NS_RING] = prev_keys;
        pl->plug[pl->head % NS_RING] = prev_plug;
        pl->head++;
    }
    pl->keys[idx % NS_RING] = keys;
    pl->plug[idx % NS_RING] = plugin;
    pl->head = idx + 1;
}

static uint8_t lag_of(const struct ns_conn *c)
{
    uint32_t lead = 0;
    int i;
    for (i = 0; i < NS_MAX_CONN; i++)
        if (S.conn[i].fd >= 0 && S.conn[i].udp_known && S.conn[i].count > lead)
            lead = S.conn[i].count;
    uint32_t d = lead > c->count ? lead - c->count : 0;
    return d > 255 ? 255 : (uint8_t)d;
}

static void send_events(const struct sockaddr_in *to, uint8_t type, int p, uint32_t from, uint8_t lag)
{
    struct ns_player *pl = &S.pl[p];
    uint8_t pkt[5 + 9 * NS_MAX_EVENTS];
    uint32_t n = 0, i;
    if (from + NS_RING / 2 < pl->head)
        from = pl->head - NS_RING / 2;
    for (i = from; i < pl->head && n < NS_MAX_EVENTS; i++, n++)
    {
        uint8_t *e = &pkt[5 + 9 * n];
        wr32(e, i);
        wr32(e + 4, pl->keys[i % NS_RING]);
        e[8] = pl->plug[i % NS_RING];
    }
    if (n == 0)
        return;
    pkt[0] = type;
    pkt[1] = (uint8_t)p;
    pkt[2] = S.status;
    pkt[3] = lag;
    pkt[4] = (uint8_t)n;
    sendto(S.udp, pkt, 5 + 9 * n, 0, (const struct sockaddr *)to, sizeof(*to));
}

static struct ns_conn *conn_by_reg(uint32_t reg_id)
{
    int i;
    for (i = 0; i < NS_MAX_CONN; i++)
        if (S.conn[i].fd >= 0 && S.conn[i].reg_id == reg_id && reg_id != 0)
            return &S.conn[i];
    return NULL;
}

static void sync_check(const uint8_t *d, int len)
{
    uint32_t vi = rd32(d + 1);
    int i, free_slot = -1, oldest = 0;
    for (i = 0; i < NS_SYNC_SLOTS; i++)
    {
        if (S.sync[i].used && S.sync[i].vi == vi)
        {
            if (S.sync[i].len != len || memcmp(S.sync[i].regs, d, (size_t)len) != 0)
            {
                if (!(S.status & 1))
                    DebugMessage(M64MSG_ERROR, "Netplay server: the players have desynced (CP0 differs at VI %u)", vi);
                S.status |= 1;
            }
            return;
        }
        if (!S.sync[i].used && free_slot < 0)
            free_slot = i;
        if (S.sync[i].used && S.sync[i].vi < S.sync[oldest].vi)
            oldest = i;
    }
    i = free_slot >= 0 ? free_slot : oldest;
    S.sync[i].used = 1;
    S.sync[i].vi = vi;
    S.sync[i].len = len > (int)sizeof(S.sync[i].regs) ? (int)sizeof(S.sync[i].regs) : len;
    memcpy(S.sync[i].regs, d, (size_t)S.sync[i].len);
}

static void handle_udp(void)
{
    uint8_t d[1024];
    struct sockaddr_in from;
    socklen_t fl = sizeof(from);
    ssize_t n;
    while ((n = recvfrom(S.udp, d, sizeof(d), MSG_DONTWAIT, (struct sockaddr *)&from, &fl)) > 0)
    {
        fl = sizeof(from);
        switch (d[0])
        {
        case UDP_SEND_KEY_INFO:
            if (n >= 11 && d[1] < 4 && S.pl[d[1]].reg_id != 0)
            {
                int p = d[1], i;
                uint32_t before = S.pl[p].head;
                store_event(p, rd32(d + 2) + (uint32_t)S.cfg.delay, rd32(d + 6), d[10]);
                if (S.pl[p].head != before)          /* push the new events to the others at once */
                    for (i = 0; i < NS_MAX_CONN; i++)
                        if (S.conn[i].fd >= 0 && S.conn[i].udp_known &&
                            (S.conn[i].udp.sin_addr.s_addr != from.sin_addr.s_addr || S.conn[i].udp.sin_port != from.sin_port))
                            send_events(&S.conn[i].udp, UDP_RECEIVE_KEY_INFO_GRATUITOUS, p, before, 0);
            }
            break;
        case UDP_REQUEST_KEY_INFO:
            if (n >= 12 && d[1] < 4)
            {
                int p = d[1];
                uint32_t reg_id = rd32(d + 2), count = rd32(d + 6);
                struct ns_conn *c = conn_by_reg(reg_id);
                if (c == NULL)
                    break;
                c->udp = from;
                c->udp_known = 1;
                if (count > c->count)
                    c->count = count;
                while (S.pl[p].disconnected && S.pl[p].head <= count)
                    store_event(p, S.pl[p].head, 0, S.pl[p].plugin);    /* nobody sends for it any more: neutral */
                send_events(&from, UDP_RECEIVE_KEY_INFO, p, count, lag_of(c));
            }
            break;
        case UDP_SYNC_DATA:
            if (n >= 5)
                sync_check(d, (int)n);
            break;
        default:
            break;
        }
    }
}

/* ---- TCP */

static void conn_close(struct ns_conn *c, const char *why)
{
    int p;
    if (c->fd < 0)
        return;
    for (p = 0; p < 4; p++)
        if (S.pl[p].reg_id != 0 && S.pl[p].reg_id == c->reg_id)
        {
            if (!S.reg_sent)
                S.pl[p].reg_id = 0;                   /* before the start: the slot is free again */
            else if (!S.pl[p].disconnected)
            {
                S.pl[p].disconnected = 1;
                S.status |= (uint8_t)(1u << (p + 1));
                DebugMessage(M64MSG_WARNING, "Netplay server: player %d left (%s); its controller is idle from now on", p + 1, why);
            }
        }
    close(c->fd);
    free(c->buf);
    memset(c, 0, sizeof(*c));
    c->fd = -1;
}

static struct ns_save *find_save(const char *ext)
{
    int i;
    for (i = 0; i < NS_MAX_SAVES; i++)
        if (S.saves[i].data != NULL && strcmp(S.saves[i].ext, ext) == 0)
            return &S.saves[i];
    return NULL;
}

static int registered_count(void)
{
    int p, n = 0;
    for (p = 0; p < 4; p++)
        n += S.pl[p].reg_id != 0;
    return n;
}

/* answer what was waiting for data that has arrived (or for the players) */
static void serve_pending(void)
{
    int i, p;
    int reg_ready = S.reg_sent || registered_count() >= S.cfg.players || now_ms() - S.t0 >= (uint64_t)S.cfg.wait_ms;
    for (i = 0; i < NS_MAX_CONN; i++)
    {
        struct ns_conn *c = &S.conn[i];
        if (c->fd < 0)
            continue;
        if (c->want_settings && S.have_settings)
        {
            c->want_settings = 0;
            if (send_all(c->fd, S.settings, NS_SETTINGS_SIZE) != 0)
            {
                conn_close(c, "send failed");
                continue;
            }
        }
        if (c->want_save[0])
        {
            struct ns_save *sv = find_save(c->want_save);
            if (sv != NULL)
            {
                c->want_save[0] = 0;
                if (send_all(c->fd, sv->data, sv->size) != 0)
                {
                    conn_close(c, "send failed");
                    continue;
                }
            }
        }
        if (c->want_reg && reg_ready)
        {
            uint8_t out[24];
            if (!S.reg_sent)
                DebugMessage(M64MSG_INFO, "Netplay server: starting with %d player(s)", registered_count());
            S.reg_sent = 1;
            for (p = 0; p < 4; p++)
            {
                wr32(&out[p * 6], S.pl[p].reg_id);
                out[p * 6 + 4] = S.pl[p].plugin;
                out[p * 6 + 5] = S.pl[p].rawdata;
            }
            c->want_reg = 0;
            if (send_all(c->fd, out, sizeof(out)) != 0)
                conn_close(c, "send failed");
        }
    }
}

/* one complete message at the start of c->buf: its length, 0 = incomplete, -1 = not understood */
static long parse_one(struct ns_conn *c)
{
    const uint8_t *b = c->buf;
    size_t n = c->len;
    switch (b[0])
    {
    case TCP_SEND_SAVE:
    case TCP_RECEIVE_SAVE:
    {
        const uint8_t *z = memchr(b + 1, 0, n - 1);
        size_t el;
        if (z == NULL)
            return n - 1 > 15 ? -1 : 0;
        el = (size_t)(z - (b + 1));
        if (el > 15)
            return -1;
        if (b[0] == TCP_RECEIVE_SAVE)
        {
            memcpy(c->want_save, b + 1, el + 1);
            return (long)(el + 2);
        }
        if (n < el + 2 + 4)
            return 0;
        uint32_t size = rd32(b + el + 2);
        if (size > 0x1000000)
            return -1;
        if (n < el + 6 + size)
            return 0;
        {
            struct ns_save *sv = find_save((const char *)b + 1);
            int i;
            for (i = 0; sv == NULL && i < NS_MAX_SAVES; i++)
                if (S.saves[i].data == NULL)
                    sv = &S.saves[i];
            if (sv == NULL)
                return -1;
            free(sv->data);
            sv->data = malloc(size ? size : 1);
            if (sv->data == NULL)
                return -1;
            memcpy(sv->ext, b + 1, el + 1);
            memcpy(sv->data, b + el + 6, size);
            sv->size = size;
        }
        return (long)(el + 6 + size);
    }
    case TCP_SEND_SETTINGS:
        if (n < 1 + NS_SETTINGS_SIZE)
            return 0;
        memcpy(S.settings, b + 1, NS_SETTINGS_SIZE);
        S.have_settings = 1;
        return 1 + NS_SETTINGS_SIZE;
    case TCP_RECEIVE_SETTINGS:
        c->want_settings = 1;
        return 1;
    case TCP_REGISTER_PLAYER:
    {
        uint8_t out[2];
        int p;
        uint32_t reg_id;
        if (n < 8)
            return 0;
        p = b[1];
        reg_id = rd32(b + 4);
        out[0] = 0;
        out[1] = (uint8_t)S.cfg.delay;                      /* the client's buffer target */
        if (p < 4 && reg_id != 0 && !S.reg_sent && (S.pl[p].reg_id == 0 || S.pl[p].reg_id == reg_id) &&
            (c->reg_id == 0 || c->reg_id == reg_id))
        {
            int k;
            struct ns_player *pl = &S.pl[p];
            memset(pl, 0, sizeof(*pl));
            pl->reg_id = reg_id;
            pl->plugin = b[2];
            pl->rawdata = b[3];
            for (k = 0; k < S.cfg.delay; k++)                  /* the input delay: neutral first events */
                store_event(p, (uint32_t)k, 0, pl->plugin);
            c->reg_id = reg_id;
            out[0] = 1;
            DebugMessage(M64MSG_INFO, "Netplay server: player %d registered (%d of %d)", p + 1, registered_count(), S.cfg.players);
        }
        if (send_all(c->fd, out, 2) != 0)
            return -1;
        return 8;
    }
    case TCP_GET_REGISTRATION:
        c->want_reg = 1;
        return 1;
    case TCP_DISCONNECT_NOTICE:
        if (n < 5)
            return 0;
        conn_close(c, "it quit");
        return -2;                                          /* the connection is gone */
    default:
        return -1;
    }
}

static void handle_tcp(struct ns_conn *c)
{
    if (c->cap - c->len < 4096)
    {
        size_t cap = c->cap ? c->cap * 2 : 65536;
        uint8_t *nb = realloc(c->buf, cap);
        if (nb == NULL)
        {
            conn_close(c, "out of memory");
            return;
        }
        c->buf = nb;
        c->cap = cap;
    }
    ssize_t r = recv(c->fd, c->buf + c->len, c->cap - c->len, MSG_DONTWAIT);
    if (r == 0 || (r < 0 && errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR))
    {
        conn_close(c, "connection closed");
        return;
    }
    if (r < 0)
        return;
    c->len += (size_t)r;
    while (c->fd >= 0 && c->len > 0)
    {
        long used = parse_one(c);
        if (used == -2)
            return;
        if (used < 0)
        {
            DebugMessage(M64MSG_ERROR, "Netplay server: a client sent a message this server does not understand (type %u); dropping it", c->buf[0]);
            conn_close(c, "protocol error");
            return;
        }
        if (used == 0)
            break;
        memmove(c->buf, c->buf + used, c->len - (size_t)used);
        c->len -= (size_t)used;
    }
}

static void accept_one(void)
{
    int fd = accept(S.tcp, NULL, NULL), i, one = 1;
    if (fd < 0)
        return;
    for (i = 0; i < NS_MAX_CONN; i++)
        if (S.conn[i].fd < 0)
        {
            memset(&S.conn[i], 0, sizeof(S.conn[i]));
            S.conn[i].fd = fd;
            setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
            return;
        }
    close(fd);
}

static void *server_main(void *arg)
{
    (void)arg;
    while (!S.stop)
    {
        struct pollfd pf[2 + NS_MAX_CONN];
        int idx[2 + NS_MAX_CONN], n = 0, i;
        pf[n].fd = S.tcp; pf[n].events = POLLIN; idx[n++] = -1;
        pf[n].fd = S.udp; pf[n].events = POLLIN; idx[n++] = -2;
        for (i = 0; i < NS_MAX_CONN; i++)
            if (S.conn[i].fd >= 0)
            {
                pf[n].fd = S.conn[i].fd;
                pf[n].events = POLLIN;
                idx[n++] = i;
            }
        if (poll(pf, (nfds_t)n, 20) < 0 && errno != EINTR)
            break;
        for (i = 0; i < n; i++)
        {
            if (!(pf[i].revents & (POLLIN | POLLHUP | POLLERR)))
                continue;
            if (idx[i] == -1)
                accept_one();
            else if (idx[i] == -2)
                handle_udp();
            else
                handle_tcp(&S.conn[idx[i]]);
        }
        serve_pending();
    }
    return NULL;
}

int netplay_server_start(const struct netplay_server_cfg *cfg)
{
    struct sockaddr_in a;
    int one = 1, i;
    if (S.running)
        return -1;
    memset(&S, 0, sizeof(S));
    S.cfg = *cfg;
    if (S.cfg.delay < 1)
        S.cfg.delay = 1;                                    /* a lost packet must not stall a player waiting for its own input */
    if (S.cfg.delay > 30)
        S.cfg.delay = 30;
    if (S.cfg.players < 1 || S.cfg.players > 4)
        S.cfg.players = 2;
    for (i = 0; i < NS_MAX_CONN; i++)
        S.conn[i].fd = -1;
    memset(&a, 0, sizeof(a));
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = htonl(INADDR_ANY);
    a.sin_port = htons((uint16_t)cfg->port);
    S.tcp = socket(AF_INET, SOCK_STREAM, 0);
    S.udp = socket(AF_INET, SOCK_DGRAM, 0);
    if (S.tcp < 0 || S.udp < 0)
        goto fail;
    setsockopt(S.tcp, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    if (bind(S.tcp, (struct sockaddr *)&a, sizeof(a)) != 0 || listen(S.tcp, 4) != 0 ||
        bind(S.udp, (struct sockaddr *)&a, sizeof(a)) != 0)
    {
        DebugMessage(M64MSG_ERROR, "Netplay server: cannot listen on port %d (%s)", cfg->port, strerror(errno));
        goto fail;
    }
    S.t0 = now_ms();
    if (pthread_create(&S.thread, NULL, server_main, NULL) != 0)
        goto fail;
    S.running = 1;
    DebugMessage(M64MSG_INFO, "Netplay server: listening on port %d (TCP and UDP), %d player(s), input delay %d, waiting up to %d s",
                 cfg->port, S.cfg.players, S.cfg.delay, S.cfg.wait_ms / 1000);
    return 0;
fail:
    if (S.tcp >= 0) close(S.tcp);
    if (S.udp >= 0) close(S.udp);
    S.tcp = S.udp = -1;
    return -1;
}

void netplay_server_stop(void)
{
    int i;
    if (!S.running)
        return;
    S.stop = 1;
    pthread_join(S.thread, NULL);
    for (i = 0; i < NS_MAX_CONN; i++)
        if (S.conn[i].fd >= 0)
        {
            close(S.conn[i].fd);
            free(S.conn[i].buf);
        }
    for (i = 0; i < NS_MAX_SAVES; i++)
        free(S.saves[i].data);
    close(S.tcp);
    close(S.udp);
    S.running = 0;
}

#endif
