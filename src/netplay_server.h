/* * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * *
 *   mupen64plus-ui-inn - netplay_server.h                                 *
 *   Copyright (C) 2026 mupen64plus-pow2 contributors                      *
 *                                                                         *
 *   This program is free software; you can redistribute it and/or modify  *
 *   it under the terms of the GNU General Public License as published by  *
 *   the Free Software Foundation; either version 2 of the License, or     *
 *   (at your option) any later version.                                   *
 * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * */

/* The relay server of the core's netplay (src/main/netplay.c in the core), run by the hosting player in this process:
 * TCP and UDP on one port. It speaks the core fork's protocol (NETPLAY_CORE_VERSION 0x504F0001: 88-byte settings).
 *
 * - Inputs: a player's input for its event count c is used at c + delay; the first `delay` events are neutral. A gap
 *   (a lost UDP packet) is filled with the previous input, a disconnected player's controller with neutral input; the
 *   server is the only source, so every player gets the same events.
 * - Settings and saves: player 1's are kept and handed to the others when they ask (held until player 1 sent them).
 * - Registration: the list is handed out once `players` are registered or `wait_ms` have passed since the server
 *   started, whichever comes first.
 * - Desync check: the CP0 registers the players send every 600 VIs are compared; a difference sets the status bit
 *   the core reports. */

#ifndef NETPLAY_SERVER_H
#define NETPLAY_SERVER_H

struct netplay_server_cfg {
    int port;           /* TCP and UDP */
    int players;        /* registrations to wait for before the game starts (1..4) */
    int delay;          /* input delay in events (>= 1) */
    int wait_ms;        /* longest wait for the players, from the start of the server */
};

int  netplay_server_start(const struct netplay_server_cfg *cfg);   /* 0: listening (a thread runs it) */
void netplay_server_stop(void);

#endif
