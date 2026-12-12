/*
 * EutherSphere Server v0.1.0 — Pure C99 Cross-Play Middleware (PC <-> PS4)
 *
 * Zero external dependencies. Compiles on Linux, macOS, Windows (MinGW/MSVC),
 * Raspberry Pi, and PlayStation 4 (OpenOrbis).
 *
 * Services:
 *   - TCP Control & Reliable Lockstep/VLAN : 24800
 *   - UDP Low-Latency Gameplay Relay       : 24801
 *   - Embedded HTTP Live Dashboard & JSON  : 24880
 */

#define _POSIX_C_SOURCE 200809L

#include "euthersphere_proto.h"

#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#ifdef _WIN32
  #include <winsock2.h>
  #include <ws2tcpip.h>
  typedef SOCKET es_sock_t;
  #define ES_INVALID_SOCK INVALID_SOCKET
  #define es_close_sock closesocket
#else
  #include <arpa/inet.h>
  #include <fcntl.h>
  #include <netinet/in.h>
  #include <netinet/tcp.h>
  #include <sys/select.h>
  #include <sys/socket.h>
  #include <unistd.h>
  typedef int es_sock_t;
  #define ES_INVALID_SOCK (-1)
  #define es_close_sock close
#endif

#define ES_MAX_TURN_CMD     1024u
#define ES_RX_BUF_SIZE      (ES_HEADER_SIZE + ES_MAX_PAYLOAD + 64u)

typedef struct {
    int        active;
    es_sock_t  fd;
    uint32_t   peer_id;
    uint8_t    platform;
    uint8_t    ready;
    uint8_t    slot;
    uint8_t    race;
    uint32_t   watching; /* Room ID only. No player slot, votes or turns. */
    int        room_idx; /* -1 if not in a room */
    char       name[ES_MAX_NAME];
    char       game_id[ES_MAX_GAME_ID];
    char       ip_str[48];
    int        has_udp;
    struct sockaddr_in udp_addr;

    uint8_t    rx_buf[ES_RX_BUF_SIZE];
    size_t     rx_len;
} es_peer_t;

typedef struct {
    int        submitted;
    uint32_t   peer_id;
    uint32_t   state_hash;
    uint16_t   cmd_len;
    uint8_t    cmd[ES_MAX_TURN_CMD];
} es_turn_slot_t;

typedef struct {
    int             active;
    uint32_t        room_id;
    uint32_t        host_peer_id;
    uint8_t         mode;
    uint8_t         max_players;
    uint8_t         in_match;
    uint8_t         invite;
    uint8_t         watchable;
    uint8_t         rematch;
    uint8_t         game_speed;
    uint8_t         match_mode;
    uint16_t        tick_hz;
    uint16_t        room_code;
    char            room_name[ES_MAX_NAME];
    char            game_id[ES_MAX_GAME_ID];
    char            map_name[ES_MAX_MAP_NAME];
    uint8_t         map_hash[ES_MAP_HASH_LEN];

    int             peer_idx[ES_MAX_ROOM_PLAYERS]; /* -1 = empty */
    uint32_t        current_tick;
    es_turn_slot_t  turns[ES_TURN_WINDOW][ES_MAX_ROOM_PLAYERS];
    uint64_t        bundles_sent;
} es_room_t;

static volatile sig_atomic_t g_running = 1;
static es_peer_t g_peers[ES_MAX_PEERS];
static es_room_t g_rooms[ES_MAX_ROOMS];
static uint32_t  g_next_peer_id = 1u;
static uint32_t  g_next_room_id = 1u;
static time_t    g_start_time = 0;

static uint64_t  g_stat_lockstep_bundles = 0;
static uint64_t  g_stat_vlan_frames = 0;
static uint64_t  g_stat_udp_packets = 0;
static uint64_t  g_stat_desyncs = 0;

static uint16_t  g_tcp_port      = (uint16_t)ES_DEFAULT_TCP_PORT;
static uint16_t  g_udp_port      = (uint16_t)ES_DEFAULT_UDP_PORT;
static uint16_t  g_discover_port = (uint16_t)ES_DEFAULT_DISCOVER_PORT;
static uint16_t  g_http_port     = (uint16_t)ES_DEFAULT_HTTP_PORT;
static char      g_server_name[ES_MAX_NAME] = "EutherSphere LAN Relay";

static uint16_t alloc_room_code(uint32_t room_id) {
    uint32_t seed = (uint32_t)time(NULL) ^ (room_id * 2654435761u) ^ (uint32_t)(g_stat_lockstep_bundles * 17u);
    for (int attempt = 0; attempt < 64; ++attempt) {
        uint16_t code = (uint16_t)(1000u + ((seed + (uint32_t)attempt * 37u) % 9000u));
        int used = 0;
        for (uint32_t i = 0; i < ES_MAX_ROOMS; ++i) {
            if (g_rooms[i].active && g_rooms[i].room_code == code) { used = 1; break; }
        }
        if (!used) return code;
    }
    return (uint16_t)(1000u + (room_id % 9000u));
}

static void handle_signal(int sig) {
    (void)sig;
    g_running = 0;
}

static void set_nonblocking(es_sock_t fd) {
#ifdef _WIN32
    u_long mode = 1;
    ioctlsocket(fd, FIONBIO, &mode);
#else
    int flags = fcntl(fd, F_GETFL, 0);
    if (flags >= 0) fcntl(fd, F_SETFL, flags | O_NONBLOCK);
#endif
}

static int send_all(es_sock_t fd, const uint8_t *buf, size_t len) {
    size_t sent = 0;
    while (sent < len) {
        ssize_t n = send(fd, (const char *)(buf + sent), len - sent, 0);
        if (n < 0) {
#ifndef _WIN32
            if (errno == EINTR) continue;
            /* A stalled peer must not spin the relay loop. */
#endif
            return -1;
        }
        if (n == 0) return -1;
        sent += (size_t)n;
    }
    return 0;
}

static int send_msg(es_peer_t *p, uint16_t type, const uint8_t *payload, uint32_t len) {
    if (!p || !p->active || p->fd == ES_INVALID_SOCK) return -1;
    uint8_t hdr[ES_HEADER_SIZE];
    es_write_header(hdr, type, len);
    if (!send_all(p->fd, hdr, ES_HEADER_SIZE) &&
        (!len || (payload && !send_all(p->fd, payload, len)))) return 0;
    /* A partial message leaves this stream unusable. Let the read loop clean up. */
#ifdef _WIN32
    shutdown(p->fd, SD_BOTH);
#else
    shutdown(p->fd, SHUT_RDWR);
#endif
    return -1;
}

static void send_error(es_peer_t *p, uint32_t code, const char *msg) {
    uint8_t buf[4 + 128];
    memset(buf, 0, sizeof(buf));
    es_put_u32(buf, code);
    if (msg) {
        size_t n = strlen(msg);
        if (n > 127) n = 127;
        memcpy(buf + 4, msg, n);
    }
    send_msg(p, ES_MSG_ERROR, buf, (uint32_t)sizeof(buf));
}

static uint8_t room_player_count(const es_room_t *r) {
    uint8_t c = 0;
    for (uint32_t i = 0; i < ES_MAX_ROOM_PLAYERS; ++i) {
        if (r->peer_idx[i] >= 0) c++;
    }
    return c;
}

static size_t serialize_room_summary(uint8_t *out, const es_room_t *r) {
    /* Fixed 176-byte room summary:
     * room_id(4) host_peer_id(4) mode(1) max_players(1) player_count(1) in_match(1)
     * tick_hz(2) reserved(2) room_name(32) game_id(32) map_name(64) map_hash(32) = 176 */
    memset(out, 0, 176);
    es_put_u32(out + 0, r->room_id);
    es_put_u32(out + 4, r->host_peer_id);
    out[8]  = r->mode;
    out[9]  = r->max_players;
    out[10] = room_player_count(r);
    out[11] = (uint8_t)((r->in_match & 1u) | ((r->game_speed & 3u) << 2) | ((r->match_mode & 3u) << 4));
    if (r->watchable) {
        for (unsigned i = 0; i < ES_MAX_PEERS; ++i)
            if (g_peers[i].active && g_peers[i].watching == r->room_id) out[11] |= 0x40u;
    }
    es_put_u16(out + 12, r->tick_hz);
    es_put_u16(out + 14, r->room_code);
    memcpy(out + 16,  r->room_name, ES_MAX_NAME);
    memcpy(out + 48,  r->game_id,   ES_MAX_GAME_ID);
    memcpy(out + 80,  r->map_name,  ES_MAX_MAP_NAME);
    memcpy(out + 144, r->map_hash,  ES_MAP_HASH_LEN);
    return 176;
}

static void notify_watchers(const es_room_t *room, uint16_t type, const uint8_t *data, uint32_t len) {
    if (!room->watchable) return;
    for (unsigned i = 0; i < ES_MAX_PEERS; ++i) {
        es_peer_t *peer = &g_peers[i];
        if (peer->active && peer->watching == room->room_id)
            send_msg(peer, type, data, len);
    }
}

static void broadcast_room_state(int ridx) {
    if (ridx < 0 || ridx >= (int)ES_MAX_ROOMS || !g_rooms[ridx].active) return;
    es_room_t *r = &g_rooms[ridx];
    uint8_t buf[176 + ES_MAX_ROOM_PLAYERS * 40];
    size_t off = serialize_room_summary(buf, r);
    for (uint32_t s = 0; s < ES_MAX_ROOM_PLAYERS; ++s) {
        int pidx = r->peer_idx[s];
        if (pidx < 0 || !g_peers[pidx].active) continue;
        es_peer_t *p = &g_peers[pidx];
        memset(buf + off, 0, 40);
        es_put_u32(buf + off + 0, p->peer_id);
        buf[off + 4] = p->platform;
        buf[off + 5] = (uint8_t)s;
        buf[off + 6] = p->ready;
        buf[off + 7] = (uint8_t)(((p->peer_id == r->host_peer_id) ? 1u : 0u) | ((p->race & 3u) << 2));
        memcpy(buf + off + 8, p->name, ES_MAX_NAME);
        off += 40;
    }
    notify_watchers(r, ES_MSG_ROOM_STATE, buf, (uint32_t)off);
    for (uint32_t s = 0; s < ES_MAX_ROOM_PLAYERS; ++s) {
        int pidx = r->peer_idx[s];
        if (pidx >= 0 && g_peers[pidx].active) {
            send_msg(&g_peers[pidx], ES_MSG_ROOM_STATE, buf, (uint32_t)off);
        }
    }
}

static void stop_watching(es_peer_t *p) {
    uint32_t room = p->watching;
    p->watching = 0;
    if (!room) return;
    for (unsigned i = 0; i < ES_MAX_ROOMS; ++i)
        if (g_rooms[i].active && g_rooms[i].room_id == room) broadcast_room_state(i);
}

static void peer_leave_room(int pidx) {
    es_peer_t *p = &g_peers[pidx];
    if (p->room_idx < 0) return;
    int ridx = p->room_idx;
    es_room_t *r = &g_rooms[ridx];
    for (uint32_t s = 0; s < ES_MAX_ROOM_PLAYERS; ++s) {
        if (r->peer_idx[s] == pidx) {
            r->peer_idx[s] = -1;
            for (unsigned i = 0; i < ES_TURN_WINDOW; ++i)
                r->turns[i][s].submitted = 0;
        }
    }
    p->room_idx = -1;
    p->ready = 0;

    if (room_player_count(r) == 0 || r->in_match || p->peer_id == r->host_peer_id) {
        for (unsigned i = 0; i < ES_MAX_PEERS; ++i) {
            es_peer_t *w = &g_peers[i];
            if (w->active && w->watching == r->room_id) {
                send_error(w, ES_ERR_ROOM_NOT_FOUND, "Player left the room");
                w->watching = 0;
            }
        }
    }
    if (room_player_count(r) == 0) {
        printf("[room] #%u '%s' closed (empty)\n", r->room_id, r->room_name);
        r->active = 0;
        return;
    }
    if (room_player_count(r) < 2 && r->in_match) {
        r->in_match = 0;
        r->current_tick = 0;
    }
    /* Migrate host if needed */
    if (r->host_peer_id == p->peer_id) {
        for (uint32_t s = 0; s < ES_MAX_ROOM_PLAYERS; ++s) {
            if (r->peer_idx[s] >= 0) {
                r->host_peer_id = g_peers[r->peer_idx[s]].peer_id;
                break;
            }
        }
    }
    broadcast_room_state(ridx);
}

static void peer_disconnect(int pidx) {
    es_peer_t *p = &g_peers[pidx];
    if (!p->active) return;
    printf("[peer] #%u '%s' [%s] disconnected (%s)\n",
           p->peer_id, p->name[0] ? p->name : "?", es_platform_name(p->platform), p->ip_str);
    stop_watching(p);
    peer_leave_room(pidx);
    if (p->fd != ES_INVALID_SOCK) {
        es_close_sock(p->fd);
        p->fd = ES_INVALID_SOCK;
    }
    p->active = 0;
}

static void try_flush_lockstep(int ridx) {
    es_room_t *r = &g_rooms[ridx];
    if (!r->active || !r->in_match || r->mode != ES_MODE_LOCKSTEP) return;

    es_turn_slot_t *turns = r->turns[r->current_tick % ES_TURN_WINDOW];
    uint16_t active_players = 0;
    for (uint32_t s = 0; s < ES_MAX_ROOM_PLAYERS; ++s) {
        if (r->peer_idx[s] >= 0) {
            active_players++;
            if (!turns[s].submitted) return; /* still waiting on this player */
        }
    }
    if (active_players == 0) return;

    /* Check deterministic state_hash across all peers that sent a non-zero hash */
    uint32_t ref_hash = 0;
    int has_ref = 0;
    uint16_t flags = 0;
    uint32_t bad_peer = 0, bad_hash = 0;

    for (uint32_t s = 0; s < ES_MAX_ROOM_PLAYERS; ++s) {
        if (r->peer_idx[s] < 0) continue;
        uint32_t h = turns[s].state_hash;
        if (h != 0) {
            if (!has_ref) {
                ref_hash = h;
                has_ref = 1;
            } else if (h != ref_hash) {
                flags |= ES_BUNDLE_FLAG_DESYNC;
                bad_peer = turns[s].peer_id;
                bad_hash = h;
            }
        }
    }

    uint8_t bundle[ES_MAX_PAYLOAD];
    es_put_u32(bundle + 0, r->current_tick);
    es_put_u16(bundle + 4, active_players);
    es_put_u16(bundle + 6, flags);
    size_t off = 8;

    for (uint32_t s = 0; s < ES_MAX_ROOM_PLAYERS; ++s) {
        if (r->peer_idx[s] < 0) continue;
        uint16_t clen = turns[s].cmd_len;
        if (off + 12 + clen > sizeof(bundle)) break;
        bundle[off + 0] = (uint8_t)s;
        bundle[off + 1] = 0u;
        es_put_u16(bundle + off + 2, clen);
        es_put_u32(bundle + off + 4, turns[s].peer_id);
        es_put_u32(bundle + off + 8, turns[s].state_hash);
        if (clen > 0) memcpy(bundle + off + 12, turns[s].cmd, clen);
        off += 12 + clen;
        turns[s].submitted = 0;
    }

    for (uint32_t s = 0; s < ES_MAX_ROOM_PLAYERS; ++s) {
        int pidx = r->peer_idx[s];
        if (pidx >= 0 && g_peers[pidx].active) {
            send_msg(&g_peers[pidx], ES_MSG_LOCKSTEP_BUNDLE, bundle, (uint32_t)off);
        }
    }

    notify_watchers(r, ES_MSG_LOCKSTEP_BUNDLE, bundle, (uint32_t)off);
    if (flags & ES_BUNDLE_FLAG_DESYNC) {
        g_stat_desyncs++;
        uint8_t dbuf[16];
        es_put_u32(dbuf + 0, r->current_tick);
        es_put_u32(dbuf + 4, ref_hash);
        es_put_u32(dbuf + 8, bad_peer);
        es_put_u32(dbuf + 12, bad_hash);
        printf("[desync] room #%u tick=%u expected=0x%08x peer#%u=0x%08x\n",
               r->room_id, r->current_tick, ref_hash, bad_peer, bad_hash);
        for (uint32_t s = 0; s < ES_MAX_ROOM_PLAYERS; ++s) {
            int pidx = r->peer_idx[s];
            if (pidx >= 0 && g_peers[pidx].active) {
                send_msg(&g_peers[pidx], ES_MSG_DESYNC, dbuf, 16u);
            }
        }
    }

    r->current_tick++;
    r->bundles_sent++;
    g_stat_lockstep_bundles++;
}

static void handle_message(int pidx, uint16_t type, const uint8_t *data, uint32_t len) {
    es_peer_t *p = &g_peers[pidx];

    if (p->watching && type != ES_MSG_PING) {
        if (type == ES_MSG_LEAVE_ROOM) stop_watching(p);
        else send_error(p, ES_ERR_BAD_PACKET, "Spectators are read-only");
        return;
    }
    switch (type) {
    case ES_MSG_HELLO: {
        if (len < 4 + ES_MAX_NAME + ES_MAX_GAME_ID) {
            send_error(p, ES_ERR_BAD_PACKET, "HELLO too short");
            return;
        }
        p->platform = data[0];
        memcpy(p->name, data + 4, ES_MAX_NAME - 1);
        p->name[ES_MAX_NAME - 1] = '\0';
        memcpy(p->game_id, data + 4 + ES_MAX_NAME, ES_MAX_GAME_ID - 1);
        p->game_id[ES_MAX_GAME_ID - 1] = '\0';

        printf("[peer] #%u '%s' [%s] game='%s' connected from %s\n",
               p->peer_id, p->name, es_platform_name(p->platform), p->game_id, p->ip_str);

        uint8_t w[12];
        es_put_u32(w + 0, p->peer_id);
        es_put_u16(w + 4, 20u);
        es_put_u16(w + 6, (uint16_t)ES_MAX_ROOMS);
        es_put_u16(w + 8, g_udp_port);
        es_put_u16(w + 10, ES_CAP_INVITE | ES_CAP_WATCH | ES_CAP_REMATCH | ES_CAP_TURN_WINDOW);
        send_msg(p, ES_MSG_WELCOME, w, 12u);
        break;
    }

    case ES_MSG_PING: {
        if (len >= 8) send_msg(p, ES_MSG_PONG, data, 8u);
        break;
    }

    case ES_MSG_LIST_ROOMS: {
        uint8_t buf[4 + ES_MAX_ROOMS * 176];
        uint16_t cnt = 0;
        size_t off = 4;
        for (uint32_t i = 0; i < ES_MAX_ROOMS; ++i) {
            if (!g_rooms[i].active) continue;
            if (g_rooms[i].invite && !(g_rooms[i].rematch && p->game_id[0] &&
                                      !strcmp(g_rooms[i].game_id, p->game_id))) continue;
            off += serialize_room_summary(buf + off, &g_rooms[i]);
            cnt++;
        }
        es_put_u16(buf + 0, cnt);
        es_put_u16(buf + 2, 0u);
        send_msg(p, ES_MSG_ROOM_LIST, buf, (uint32_t)off);
        break;
    }

    case ES_MSG_CREATE_ROOM: {
        if (len < 4 + ES_MAX_NAME + ES_MAX_GAME_ID + ES_MAX_MAP_NAME + ES_MAP_HASH_LEN) {
            send_error(p, ES_ERR_BAD_PACKET, "CREATE_ROOM too short");
            return;
        }
        peer_leave_room(pidx);
        int free_idx = -1;
        for (uint32_t i = 0; i < ES_MAX_ROOMS; ++i) {
            if (!g_rooms[i].active) { free_idx = (int)i; break; }
        }
        if (free_idx < 0) {
            send_error(p, ES_ERR_SERVER_FULL, "Max rooms reached");
            return;
        }
        es_room_t *r = &g_rooms[free_idx];
        memset(r, 0, sizeof(*r));
        r->active = 1;
        r->room_id = g_next_room_id++;
        r->room_code = alloc_room_code(r->room_id);
        r->host_peer_id = p->peer_id;
        r->invite = (data[0] & ES_CREATE_INVITE) != 0;
        r->mode = data[0] & ~(ES_CREATE_INVITE | ES_CREATE_WATCHABLE | ES_CREATE_REMATCH);
        r->rematch = r->invite && (data[0] & ES_CREATE_REMATCH) && r->mode == ES_MODE_LOCKSTEP;
        r->watchable = r->invite && (data[0] & ES_CREATE_WATCHABLE) && r->mode == ES_MODE_LOCKSTEP;
        if (!r->mode) r->mode = ES_MODE_LOCKSTEP;
        r->max_players = data[1];
        if (r->max_players < 2) r->max_players = 2;
        if (r->max_players > ES_MAX_ROOM_PLAYERS) r->max_players = ES_MAX_ROOM_PLAYERS;
        r->tick_hz = es_get_u16(data + 2);
        if (r->tick_hz == 0) r->tick_hz = 16u;
        memcpy(r->room_name, data + 4, ES_MAX_NAME - 1);
        memcpy(r->game_id, data + 4 + ES_MAX_NAME, ES_MAX_GAME_ID - 1);
        memcpy(r->map_name, data + 4 + ES_MAX_NAME + ES_MAX_GAME_ID, ES_MAX_MAP_NAME - 1);
        memcpy(r->map_hash, data + 4 + ES_MAX_NAME + ES_MAX_GAME_ID + ES_MAX_MAP_NAME, ES_MAP_HASH_LEN);
        for (uint32_t s = 0; s < ES_MAX_ROOM_PLAYERS; ++s) r->peer_idx[s] = -1;

        r->peer_idx[0] = pidx;
        p->room_idx = free_idx;
        p->slot = 0;
        p->ready = 1;

        printf("[room] #%u [CODE %u] '%s' created by '%s' [%s] (game=%s mode=%s map=%s)\n",
               r->room_id, r->room_code, r->room_name, p->name, es_platform_name(p->platform),
               r->game_id, es_mode_name(r->mode), r->map_name);
        broadcast_room_state(free_idx);
        break;
    }

    case ES_MSG_JOIN_ROOM:
    case ES_MSG_WATCH_BY_CODE:
    case ES_MSG_JOIN_BY_CODE: {
        if (len < 4 + ES_MAP_HASH_LEN) {
            send_error(p, ES_ERR_BAD_PACKET, "JOIN_ROOM too short");
            return;
        }
        uint32_t key = es_get_u32(data);
        const uint8_t *mhash = data + 4;
        int ridx = -1;
        for (uint32_t i = 0; i < ES_MAX_ROOMS; ++i) {
            if (!g_rooms[i].active) continue;
            if ((type == ES_MSG_JOIN_ROOM && !g_rooms[i].invite && g_rooms[i].room_id == key) ||
                ((type == ES_MSG_JOIN_BY_CODE || (type == ES_MSG_WATCH_BY_CODE && g_rooms[i].watchable)) &&
                 g_rooms[i].room_code == key)) {
                ridx = (int)i;
                break;
            }
        }
        if (ridx < 0) {
            send_error(p, ES_ERR_ROOM_NOT_FOUND, "Room not found");
            return;
        }
        es_room_t *r = &g_rooms[ridx];
        if (r->in_match) {
            send_error(p, ES_ERR_ALREADY_STARTED, "Match already started");
            return;
        }
        if (r->mode == ES_MODE_LOCKSTEP && strcmp(p->game_id, r->game_id)) {
            send_error(p, ES_ERR_MAP_HASH_MISMATCH, "Game version or map does not match");
            return;
        }
        /* Check map hash if both host and client provided a non-zero hash */
        int host_has_hash = 0, cli_has_hash = 0;
        for (uint32_t i = 0; i < ES_MAP_HASH_LEN; ++i) {
            if (r->map_hash[i]) host_has_hash = 1;
            if (mhash[i]) cli_has_hash = 1;
        }
        if (host_has_hash && cli_has_hash && memcmp(r->map_hash, mhash, ES_MAP_HASH_LEN) != 0) {
            send_error(p, ES_ERR_MAP_HASH_MISMATCH, "Map SHA-256 hash mismatch");
            return;
        }

        if (type == ES_MSG_WATCH_BY_CODE) {
            if (p->room_idx >= 0) {
                send_error(p, ES_ERR_BAD_PACKET, "Leave the current room first");
                return;
            }
            p->watching = r->room_id;
            broadcast_room_state(ridx);
            return;
        }

        int free_slot = -1;
        for (uint32_t s = 0; s < r->max_players; ++s) {
            if (r->peer_idx[s] < 0) { free_slot = (int)s; break; }
        }
        if (free_slot < 0) {
            send_error(p, ES_ERR_ROOM_FULL, "Room is full");
            return;
        }
        peer_leave_room(pidx);
        r->peer_idx[free_slot] = pidx;
        p->room_idx = ridx;
        p->slot = (uint8_t)free_slot;
        p->ready = 0;

        printf("[room] #%u '%s': '%s' [%s] joined slot %d\n",
               r->room_id, r->room_name, p->name, es_platform_name(p->platform), free_slot);
        broadcast_room_state(ridx);
        break;
    }

    case ES_MSG_LEAVE_ROOM: {
        peer_leave_room(pidx);
        break;
    }

    case ES_MSG_SET_READY: {
        if (p->room_idx < 0 || len < 1) return;
        if (g_rooms[p->room_idx].in_match) return;
        p->ready = data[0] ? 1u : 0u;
        broadcast_room_state(p->room_idx);
        break;
    }

    case ES_MSG_SET_RACE: {
        if (p->room_idx < 0 || len < 1) return;
        if (g_rooms[p->room_idx].in_match) return;
        p->race = (uint8_t)(data[0] & 3u);
        broadcast_room_state(p->room_idx);
        break;
    }

    case ES_MSG_UPDATE_SETTINGS: {
        if (p->room_idx < 0 || len < 4 + ES_MAX_MAP_NAME) return;
        es_room_t *r = &g_rooms[p->room_idx];
        if (r->host_peer_id != p->peer_id) {
            send_error(p, ES_ERR_NOT_HOST, "Only host can change match settings");
            return;
        }
        if (r->in_match) return;
        r->game_speed = (uint8_t)(data[0] & 3u);
        r->match_mode = (uint8_t)(data[1] & 3u);
        memset(r->map_name, 0, sizeof(r->map_name));
        memcpy(r->map_name, data + 4, ES_MAX_MAP_NAME - 1);
        printf("[room] #%u settings updated: map='%s' speed=%s mode=%u\n",
               r->room_id, r->map_name, es_speed_name(r->game_speed), r->match_mode);
        broadcast_room_state(p->room_idx);
        break;
    }

    case ES_MSG_CHAT: {
        if (p->room_idx < 0 || len < 4 + ES_MAX_NAME + ES_MAX_CHAT_TEXT) return;
        uint8_t out[4 + ES_MAX_NAME + ES_MAX_CHAT_TEXT];
        memset(out, 0, sizeof(out));
        es_put_u32(out, p->peer_id);
        memcpy(out + 4, p->name, ES_MAX_NAME - 1);
        memcpy(out + 4 + ES_MAX_NAME, data + 4 + ES_MAX_NAME, ES_MAX_CHAT_TEXT - 1);
        es_room_t *r = &g_rooms[p->room_idx];
        for (uint32_t s = 0; s < ES_MAX_ROOM_PLAYERS; ++s) {
            int tp = r->peer_idx[s];
            if (tp >= 0 && g_peers[tp].active) {
                send_msg(&g_peers[tp], ES_MSG_CHAT, out, (uint32_t)sizeof(out));
            }
        }
        break;
    }

    case ES_MSG_START_MATCH: {
        if (p->room_idx < 0) { send_error(p, ES_ERR_NOT_IN_ROOM, "Not in a room"); return; }
        es_room_t *r = &g_rooms[p->room_idx];
        if (r->host_peer_id != p->peer_id) {
            send_error(p, ES_ERR_NOT_HOST, "Only host can start match");
            return;
        }
        if (r->in_match) {
            send_error(p, ES_ERR_ALREADY_STARTED, "Already started");
            return;
        }
        if (r->mode == ES_MODE_LOCKSTEP) {
            if (room_player_count(r) < 2) {
                send_error(p, ES_ERR_BAD_PACKET, "Waiting for players");
                return;
            }
            for (unsigned s = 0; s < ES_MAX_ROOM_PLAYERS; ++s) {
                int idx = r->peer_idx[s];
                if (idx >= 0 && !g_peers[idx].ready) {
                    send_error(p, ES_ERR_BAD_PACKET, "Players not ready");
                    return;
                }
            }
        }
        r->in_match = 1;
        r->current_tick = 0;
        memset(r->turns, 0, sizeof(r->turns));

        uint32_t seed = (uint32_t)time(NULL) ^ (r->room_id * 2654435761u);
        uint16_t pcnt = room_player_count(r);
        uint8_t m[12];
        es_put_u32(m + 0, r->room_id);
        es_put_u32(m + 4, seed);
        es_put_u16(m + 8, r->tick_hz);
        es_put_u16(m + 10, pcnt);
        printf("[match] room #%u '%s' STARTED (mode=%s, players=%u, seed=0x%08x)\n",
               r->room_id, r->room_name, es_mode_name(r->mode), pcnt, seed);
        for (uint32_t s = 0; s < ES_MAX_ROOM_PLAYERS; ++s) {
            int tp = r->peer_idx[s];
            if (tp >= 0 && g_peers[tp].active) {
                send_msg(&g_peers[tp], ES_MSG_MATCH_STARTED, m, 12u);
            }
        }
        notify_watchers(r, ES_MSG_MATCH_STARTED, m, 12u);
        broadcast_room_state(p->room_idx);
        break;
    }

    case ES_MSG_LOCKSTEP_TURN: {
        if (p->room_idx < 0 || len < 12) return;
        es_room_t *r = &g_rooms[p->room_idx];
        if (!r->in_match || r->mode != ES_MODE_LOCKSTEP) return;
        uint32_t tick = es_get_u32(data + 0);
        uint32_t shash = es_get_u32(data + 4);
        uint16_t clen = es_get_u16(data + 8);
        /* TCP submissions are contiguous per player. With no holes, the
         * final submission for the current tick can release exactly one
         * bundle. Never overwrite another turn or a prior submission. */
        uint32_t ahead = tick - r->current_tick;
        if (ahead >= ES_TURN_WINDOW) return;
        if (ahead && !r->turns[(tick - 1u) % ES_TURN_WINDOW][p->slot].submitted) return;
        if (12u + clen > len || clen > ES_MAX_TURN_CMD) return;

        es_turn_slot_t *ts = &r->turns[tick % ES_TURN_WINDOW][p->slot];
        if (ts->submitted) return;
        ts->submitted = 1;
        ts->peer_id = p->peer_id;
        ts->state_hash = shash;
        ts->cmd_len = clen;
        if (clen > 0) memcpy(ts->cmd, data + 12, clen);
        if (!ahead) try_flush_lockstep(p->room_idx);
        break;
    }

    case ES_MSG_VLAN_FRAME: {
        if (p->room_idx < 0 || len < 12) return;
        uint32_t dst_peer = es_get_u32(data + 4);
        uint16_t channel  = es_get_u16(data + 8);
        uint16_t dlen     = es_get_u16(data + 10);
        if (12u + dlen > len) return;

        uint8_t out[ES_MAX_PAYLOAD];
        if (12u + dlen > sizeof(out)) return;
        es_put_u32(out + 0, p->peer_id);
        es_put_u32(out + 4, dst_peer);
        es_put_u16(out + 8, channel);
        es_put_u16(out + 10, dlen);
        if (dlen > 0) memcpy(out + 12, data + 12, dlen);

        es_room_t *r = &g_rooms[p->room_idx];
        for (uint32_t s = 0; s < ES_MAX_ROOM_PLAYERS; ++s) {
            int tp = r->peer_idx[s];
            if (tp < 0 || tp == pidx || !g_peers[tp].active) continue;
            if (dst_peer == 0 || g_peers[tp].peer_id == dst_peer) {
                send_msg(&g_peers[tp], ES_MSG_VLAN_FRAME, out, 12u + dlen);
            }
        }
        g_stat_vlan_frames++;
        break;
    }

    default:
        send_error(p, ES_ERR_BAD_PACKET, "Unknown message type");
        break;
    }
}

static void handle_peer_read(int pidx) {
    es_peer_t *p = &g_peers[pidx];
    ssize_t n = recv(p->fd, (char *)(p->rx_buf + p->rx_len), sizeof(p->rx_buf) - p->rx_len, 0);
    if (n <= 0) {
#ifndef _WIN32
        if (n < 0 && (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK)) return;
#endif
        peer_disconnect(pidx);
        return;
    }
    p->rx_len += (size_t)n;

    while (p->active && p->rx_len >= ES_HEADER_SIZE) {
        uint32_t magic = es_get_u32(p->rx_buf + 0);
        uint16_t ver   = es_get_u16(p->rx_buf + 4);
        uint16_t type  = es_get_u16(p->rx_buf + 6);
        uint32_t plen  = es_get_u32(p->rx_buf + 8);
        if (magic != ES_MAGIC || ver != ES_PROTO_VERSION || plen > ES_MAX_PAYLOAD) {
            peer_disconnect(pidx);
            return;
        }
        if (p->rx_len < ES_HEADER_SIZE + plen) break;

        handle_message(pidx, type, p->rx_buf + ES_HEADER_SIZE, plen);
        if (!p->active) return;

        size_t consumed = ES_HEADER_SIZE + plen;
        if (p->rx_len > consumed) {
            memmove(p->rx_buf, p->rx_buf + consumed, p->rx_len - consumed);
        }
        p->rx_len -= consumed;
    }
}

static void handle_udp_packet(es_sock_t udp_fd) {
    uint8_t buf[2048];
    struct sockaddr_in from;
    socklen_t from_len = (socklen_t)sizeof(from);
    ssize_t n = recvfrom(udp_fd, (char *)buf, sizeof(buf), 0, (struct sockaddr *)&from, &from_len);
    if (n < (ssize_t)ES_UDP_HEADER_SIZE) return;

    uint32_t magic = es_get_u32(buf + 0);
    if (magic != ES_MAGIC) return;
    uint32_t room_id = es_get_u32(buf + 4);
    uint32_t src_pid = es_get_u32(buf + 8);
    uint32_t dst_pid = es_get_u32(buf + 12);
    uint16_t dlen    = es_get_u16(buf + 22);
    if ((size_t)n < ES_UDP_HEADER_SIZE + dlen) return;

    /* Update sender's UDP endpoint */
    int sender_idx = -1;
    for (uint32_t i = 0; i < ES_MAX_PEERS; ++i) {
        if (g_peers[i].active && g_peers[i].peer_id == src_pid) {
            g_peers[i].udp_addr = from;
            g_peers[i].has_udp = 1;
            sender_idx = (int)i;
            break;
        }
    }
    if (sender_idx < 0 || dlen == 0) return; /* keepalive/registration packet */

    int ridx = g_peers[sender_idx].room_idx;
    if (ridx < 0 || !g_rooms[ridx].active || g_rooms[ridx].room_id != room_id) return;

    es_room_t *r = &g_rooms[ridx];
    for (uint32_t s = 0; s < ES_MAX_ROOM_PLAYERS; ++s) {
        int tp = r->peer_idx[s];
        if (tp < 0 || tp == sender_idx || !g_peers[tp].active || !g_peers[tp].has_udp) continue;
        if (dst_pid == 0 || g_peers[tp].peer_id == dst_pid) {
            sendto(udp_fd, (const char *)buf, (size_t)n, 0,
                   (const struct sockaddr *)&g_peers[tp].udp_addr, sizeof(g_peers[tp].udp_addr));
        }
    }
    g_stat_udp_packets++;
}

static void handle_discover_packet(es_sock_t disc_fd) {
    uint8_t req[64];
    struct sockaddr_in from;
    socklen_t from_len = (socklen_t)sizeof(from);
    ssize_t n = recvfrom(disc_fd, (char *)req, sizeof(req), 0, (struct sockaddr *)&from, &from_len);
    if (n < 4) return;
    if (es_get_u32(req) != ES_DISCOVER_MAGIC_REQ) return;

    uint16_t peers_online = 0, rooms_active = 0;
    for (uint32_t i = 0; i < ES_MAX_PEERS; ++i) if (g_peers[i].active) peers_online++;
    for (uint32_t i = 0; i < ES_MAX_ROOMS; ++i) if (g_rooms[i].active) rooms_active++;

    /* Response: magic(4) ver(2) tcp_port(2) udp_port(2) http_port(2) peers(2) rooms(2) name(32) = 48 bytes */
    uint8_t rsp[48];
    memset(rsp, 0, sizeof(rsp));
    es_put_u32(rsp + 0,  ES_DISCOVER_MAGIC_RSP);
    es_put_u16(rsp + 4,  (uint16_t)ES_PROTO_VERSION);
    es_put_u16(rsp + 6,  g_tcp_port);
    es_put_u16(rsp + 8,  g_udp_port);
    es_put_u16(rsp + 10, g_http_port);
    es_put_u16(rsp + 12, peers_online);
    es_put_u16(rsp + 14, rooms_active);
    memcpy(rsp + 16, g_server_name, ES_MAX_NAME - 1);

    sendto(disc_fd, (const char *)rsp, sizeof(rsp), 0, (const struct sockaddr *)&from, from_len);
}

static size_t build_status_json(char *out, size_t cap) {
    uint32_t peers_online = 0, rooms_active = 0;
    for (uint32_t i = 0; i < ES_MAX_PEERS; ++i) if (g_peers[i].active) peers_online++;
    for (uint32_t i = 0; i < ES_MAX_ROOMS; ++i) if (g_rooms[i].active) rooms_active++;

    size_t n = (size_t)snprintf(out, cap,
        "{\"name\":\"%s\",\"version\":\"0.2.0\","
        "\"uptime_sec\":%lld,\"tcp_port\":%u,\"udp_port\":%u,\"discover_port\":%u,"
        "\"peers_online\":%u,\"rooms_active\":%u,"
        "\"lockstep_bundles\":%llu,\"vlan_frames\":%llu,"
        "\"udp_packets\":%llu,\"desyncs\":%llu,\"rooms\":[",
        g_server_name,
        (long long)(time(NULL) - g_start_time), g_tcp_port, g_udp_port, g_discover_port,
        peers_online, rooms_active,
        (unsigned long long)g_stat_lockstep_bundles,
        (unsigned long long)g_stat_vlan_frames,
        (unsigned long long)g_stat_udp_packets,
        (unsigned long long)g_stat_desyncs);

    int first = 1;
    for (uint32_t i = 0; i < ES_MAX_ROOMS && n + 256 < cap; ++i) {
        if (!g_rooms[i].active) continue;
        es_room_t *r = &g_rooms[i];
        n += (size_t)snprintf(out + n, cap - n,
            "%s{\"id\":%u,\"code\":%u,\"name\":\"%s\",\"game\":\"%s\",\"map\":\"%s\","
            "\"mode\":\"%s\",\"speed\":\"%s\",\"players\":%u,\"max_players\":%u,\"in_match\":%s,\"tick\":%u}",
            first ? "" : ",", r->room_id, r->invite ? 0u : r->room_code, r->room_name, r->game_id, r->map_name,
            es_mode_name(r->mode), es_speed_name(r->game_speed), room_player_count(r), r->max_players,
            r->in_match ? "true" : "false", r->current_tick);
        first = 0;
    }
    n += (size_t)snprintf(out + n, cap - n, "],\"peers\":[");
    first = 1;
    for (uint32_t i = 0; i < ES_MAX_PEERS && n + 160 < cap; ++i) {
        if (!g_peers[i].active) continue;
        es_peer_t *p = &g_peers[i];
        n += (size_t)snprintf(out + n, cap - n,
            "%s{\"id\":%u,\"name\":\"%s\",\"platform\":\"%s\",\"race\":\"%s\",\"ready\":%s,\"game\":\"%s\",\"ip\":\"%s\"}",
            first ? "" : ",", p->peer_id, p->name, es_platform_name(p->platform),
            es_race_name(p->race), p->ready ? "true" : "false",
            p->game_id, p->ip_str);
        first = 0;
    }
    n += (size_t)snprintf(out + n, cap - n, "]}");
    return n;
}

static const char *DASHBOARD_HTML =
    "<!doctype html><html lang='en'><head><meta charset='utf-8'>"
    "<meta name='viewport' content='width=device-width,initial-scale=1'>"
    "<title>EutherSphere // Cross-Play Orbital Relay</title>"
    "<style>"
    ":root{--bg:#040711;--card:rgba(13,21,38,.78);--border:rgba(56,189,248,.22);--cyan:#38bdf8;--mint:#34d399;--ps4:#3b82f6;--amber:#fbbf24;--text:#e2e8f0;--muted:#94a3b8;}"
    "*{box-sizing:border-box;} body{margin:0;background:var(--bg);color:var(--text);font-family:'Segoe UI',system-ui,sans-serif;overflow-x:hidden;}"
    "#bg{position:fixed;inset:0;z-index:0;pointer-events:none;}"
    ".wrap{position:relative;z-index:1;max-width:1160px;margin:0 auto;padding:24px 20px 48px;}"
    ".hero{display:flex;align-items:center;justify-content:space-between;gap:20px;flex-wrap:wrap;padding:20px 24px;"
    "background:linear-gradient(135deg,rgba(14,27,52,.88),rgba(8,14,28,.85));border:1px solid var(--border);border-radius:16px;"
    "box-shadow:0 0 40px rgba(56,189,248,.12),inset 0 1px 0 rgba(255,255,255,.06);backdrop-filter:blur(10px);margin-bottom:22px;}"
    ".brand{display:flex;align-items:center;gap:16px;}"
    ".title{font-size:28px;font-weight:800;letter-spacing:2px;background:linear-gradient(90deg,#38bdf8,#818cf8,#34d399);-webkit-background-clip:text;color:transparent;margin:0;}"
    ".sub{color:var(--muted);font-size:13px;margin-top:3px;}"
    ".live{display:flex;align-items:center;gap:8px;padding:8px 14px;border-radius:999px;background:rgba(16,185,129,.14);border:1px solid rgba(52,211,153,.4);font-size:13px;font-weight:600;color:var(--mint);}"
    ".dot{width:9px;height:9px;border-radius:50%;background:var(--mint);box-shadow:0 0 10px var(--mint);animation:pulse 1.6s infinite;}"
    "@keyframes pulse{0%,100%{opacity:1;transform:scale(1);}50%{opacity:.4;transform:scale(1.35);}}"
    ".topgrid{display:grid;grid-template-columns:280px 1fr;gap:18px;margin-bottom:22px;}"
    "@media(max-width:820px){.topgrid{grid-template-columns:1fr;}}"
    ".radar-card{background:var(--card);border:1px solid var(--border);border-radius:14px;padding:14px;text-align:center;backdrop-filter:blur(8px);}"
    "#radar{width:240px;height:240px;display:block;margin:0 auto;}"
    ".stats{display:grid;grid-template-columns:repeat(auto-fit,minmax(145px,1fr));gap:12px;align-content:start;}"
    ".card{background:var(--card);border:1px solid var(--border);border-radius:14px;padding:16px;backdrop-filter:blur(8px);transition:transform .15s,border-color .15s;}"
    ".card:hover{transform:translateY(-2px);border-color:rgba(56,189,248,.55);}"
    ".val{font-size:28px;font-weight:800;color:var(--cyan);font-variant-numeric:tabular-nums;}"
    ".lbl{font-size:11px;color:var(--muted);text-transform:uppercase;letter-spacing:1px;margin-top:4px;}"
    ".panel{background:var(--card);border:1px solid var(--border);border-radius:14px;overflow:hidden;margin-bottom:20px;backdrop-filter:blur(8px);}"
    ".phdr{display:flex;justify-content:space-between;align-items:center;padding:12px 18px;background:rgba(15,23,42,.75);border-bottom:1px solid var(--border);}"
    ".phdr h3{margin:0;font-size:13px;letter-spacing:1.5px;text-transform:uppercase;color:var(--cyan);}"
    "table{width:100%;border-collapse:collapse;} th,td{padding:11px 16px;border-bottom:1px solid rgba(30,41,59,.7);text-align:left;font-size:13.5px;}"
    "th{color:var(--muted);font-size:11px;text-transform:uppercase;letter-spacing:.8px;} tr:last-child td{border-bottom:none;}"
    ".tag{display:inline-block;padding:3px 10px;border-radius:999px;font-size:11px;font-weight:700;letter-spacing:.5px;}"
    ".ps4{background:linear-gradient(90deg,#1d4ed8,#2563eb);color:#fff;box-shadow:0 0 10px rgba(37,99,235,.45);}"
    ".pc{background:linear-gradient(90deg,#059669,#10b981);color:#fff;box-shadow:0 0 10px rgba(16,185,129,.4);}"
    ".mode{background:rgba(56,189,248,.16);border:1px solid rgba(56,189,248,.35);color:var(--cyan);}"
    ".code{background:rgba(251,191,36,.15);border:1px solid rgba(251,191,36,.45);color:var(--amber);font-family:monospace;font-size:13px;cursor:pointer;}"
    ".code:hover{background:rgba(251,191,36,.28);}"
    ".foot{text-align:center;color:#475569;font-size:12px;margin-top:12px;}"
    "</style></head><body>"
    "<canvas id='bg'></canvas>"
    "<div class='wrap'>"
    "<div class='hero'><div class='brand'>"
    "<svg width='52' height='52' viewBox='0 0 64 64'>"
    "<defs><radialGradient id='g' cx='35%' cy='30%' r='70%'><stop offset='0%' stop-color='#7dd3fc'/><stop offset='55%' stop-color='#0284c7'/><stop offset='100%' stop-color='#0f172a'/></radialGradient></defs>"
    "<circle cx='32' cy='32' r='16' fill='url(#g)' stroke='#38bdf8' stroke-width='1.5'/>"
    "<ellipse cx='32' cy='32' rx='28' ry='10' fill='none' stroke='#38bdf8' stroke-width='1.6' transform='rotate(-22 32 32)' opacity='.85'/>"
    "<ellipse cx='32' cy='32' rx='26' ry='9' fill='none' stroke='#34d399' stroke-width='1.2' transform='rotate(28 32 32)' opacity='.7'/>"
    "<circle cx='56' cy='23' r='3.5' fill='#34d399'/><circle cx='9' cy='41' r='3.5' fill='#3b82f6'/>"
    "</svg>"
    "<div><h1 class='title'>EUTHERSPHERE</h1>"
    "<div class='sub' id='subtitle'>Cross-Play PC &harr; PS4 Orbital Relay &amp; Lockstep Engine (Pure C99)</div></div></div>"
    "<div class='live'><span class='dot'></span><span id='ports'>ONLINE</span></div></div>"
    "<div class='topgrid'>"
    "<div class='radar-card'><canvas id='radar' width='240' height='240'></canvas>"
    "<div class='lbl' style='margin-top:6px'>LIVE LAN / WAN PEER ORBIT</div></div>"
    "<div class='stats' id='stats'></div></div>"
    "<div class='panel'><div class='phdr'><h3>Active Cross-Play Rooms</h3><span class='lbl'>Click code to copy</span></div>"
    "<table><thead><tr><th>Room</th><th>Join Code</th><th>Game</th><th>Map</th><th>Mode</th><th>Players</th><th>Status</th></tr></thead><tbody id='rooms'></tbody></table></div>"
    "<div class='panel'><div class='phdr'><h3>Connected Commanders</h3><span class='lbl'>LAN Auto-Discovery Active</span></div>"
    "<table><thead><tr><th>Peer</th><th>Commander</th><th>Platform</th><th>Game</th><th>Endpoint</th></tr></thead><tbody id='peers'></tbody></table></div>"
    "<div class='foot'>EutherSphere v0.2.0 &bull; Zero-Copyright Pure C99 Cross-Play Middleware &bull; github.com/NichlasEk/EutherSphere</div>"
    "</div>"
    "<script>"
    "const bg=document.getElementById('bg'),bctx=bg.getContext('2d');let stars=[];"
    "function resize(){bg.width=innerWidth;bg.height=innerHeight;stars=Array.from({length:90},()=>({x:Math.random()*bg.width,y:Math.random()*bg.height,r:Math.random()*1.6+.3,v:Math.random()*.25+.05}));}"
    "resize();addEventListener('resize',resize);"
    "const rc=document.getElementById('radar'),rctx=rc.getContext('2d');let livePeers=[],ang=0;"
    "function anim(){"
    "  bctx.clearRect(0,0,bg.width,bg.height);"
    "  for(const s of stars){s.y+=s.v;if(s.y>bg.height)s.y=0;bctx.fillStyle='rgba(148,210,255,0.45)';bctx.beginPath();bctx.arc(s.x,s.y,s.r,0,6.28);bctx.fill();}"
    "  rctx.clearRect(0,0,240,240);const cx=120,cy=120;ang+=0.018;"
    "  [34,66,98].forEach(r=>{rctx.strokeStyle='rgba(56,189,248,0.22)';rctx.lineWidth=1;rctx.beginPath();rctx.arc(cx,cy,r,0,6.28);rctx.stroke();});"
    "  const grad=rctx.createRadialGradient(cx,cy,4,cx,cy,100);grad.addColorStop(0,'rgba(56,189,248,0.35)');grad.addColorStop(1,'rgba(56,189,248,0)');"
    "  rctx.fillStyle=grad;rctx.beginPath();rctx.moveTo(cx,cy);rctx.arc(cx,cy,100,ang,ang+0.55);rctx.closePath();rctx.fill();"
    "  rctx.fillStyle='#38bdf8';rctx.beginPath();rctx.arc(cx,cy,5,0,6.28);rctx.fill();"
    "  const pts=livePeers.map((p,i)=>{const a=(i/Math.max(1,livePeers.length))*6.28+ang*0.35,rr=66+(i%2)*28;return{x:cx+Math.cos(a)*rr,y:cy+Math.sin(a)*rr,p};});"
    "  for(const q of pts){rctx.strokeStyle='rgba(52,211,153,0.35)';rctx.beginPath();rctx.moveTo(cx,cy);rctx.lineTo(q.x,q.y);rctx.stroke();"
    "    rctx.fillStyle=q.p.platform==='PS4'?'#3b82f6':'#34d399';rctx.beginPath();rctx.arc(q.x,q.y,5.5,0,6.28);rctx.fill();"
    "    rctx.fillStyle='#e2e8f0';rctx.font='10px sans-serif';rctx.fillText(q.p.platform,q.x+8,q.y+3);}"
    "  requestAnimationFrame(anim);} anim();"
    "function copyCode(c){navigator.clipboard&&navigator.clipboard.writeText(String(c));}"
    "async function refresh(){"
    "  const d=await (await fetch('/api/status')).json();livePeers=d.peers||[];"
    "  document.getElementById('subtitle').textContent=d.name+' — v'+d.version+' (LAN Auto-Discovery UDP :'+d.discover_port+')';"
    "  document.getElementById('ports').textContent='TCP :'+d.tcp_port+'  UDP :'+d.udp_port;"
    "  document.getElementById('stats').innerHTML="
    "    [['Commanders Online',d.peers_online],['Active Rooms',d.rooms_active],['Lockstep Bundles',d.lockstep_bundles],"
    "     ['VLAN Frames',d.vlan_frames],['UDP Relayed',d.udp_packets],['Uptime (s)',d.uptime_sec]]"
    "    .map(([l,v])=>`<div class='card'><div class='val'>${v}</div><div class='lbl'>${l}</div></div>`).join('');"
    "  document.getElementById('rooms').innerHTML=d.rooms.length?d.rooms.map(r=>"
    "    `<tr><td><b>#${r.id}</b> ${r.name}</td><td><span class='tag code' onclick='copyCode(${r.code})' title='Click to copy'>CODE ${r.code}</span></td>"
    "     <td>${r.game}</td><td>${r.map}</td><td><span class='tag mode'>${r.mode}</span></td><td>${r.players}/${r.max_players}</td>"
    "     <td>${r.in_match?'<span style=\"color:#34d399\">IN MATCH (T'+r.tick+')</span>':'LOBBY'}</td></tr>`).join('')"
    "    :'<tr><td colspan=7 style=\"color:#64748b;text-align:center\">No active rooms yet — press L3+R3 &rarr; EUTHERSPHERE on PS4!</td></tr>';"
    "  document.getElementById('peers').innerHTML=d.peers.length?d.peers.map(p=>"
    "    `<tr><td>#${p.id}</td><td><b>${p.name}</b></td><td><span class='tag ${p.platform==='PS4'?'ps4':'pc'}'>${p.platform}</span></td>"
    "     <td>${p.game}</td><td style='font-family:monospace;color:#94a3b8'>${p.ip}</td></tr>`).join('')"
    "    :'<tr><td colspan=5 style=\"color:#64748b;text-align:center\">Waiting for PC &amp; PS4 commanders...</td></tr>';"
    "}"
    "refresh(); setInterval(refresh, 1500);"
    "</script></body></html>";

static void handle_http_client(es_sock_t cfd) {
    char req[512];
    ssize_t n = recv(cfd, req, sizeof(req) - 1, 0);
    if (n <= 0) { es_close_sock(cfd); return; }
    req[n] = '\0';

    char hdr[256];
    if (strstr(req, "GET /api/status")) {
        char json[16384];
        size_t jlen = build_status_json(json, sizeof(json));
        int hlen = snprintf(hdr, sizeof(hdr),
            "HTTP/1.1 200 OK\r\nContent-Type: application/json\r\n"
            "Access-Control-Allow-Origin: *\r\nContent-Length: %zu\r\nConnection: close\r\n\r\n", jlen);
        send_all(cfd, (const uint8_t *)hdr, (size_t)hlen);
        send_all(cfd, (const uint8_t *)json, jlen);
    } else {
        size_t blen = strlen(DASHBOARD_HTML);
        int hlen = snprintf(hdr, sizeof(hdr),
            "HTTP/1.1 200 OK\r\nContent-Type: text/html; charset=utf-8\r\n"
            "Content-Length: %zu\r\nConnection: close\r\n\r\n", blen);
        send_all(cfd, (const uint8_t *)hdr, (size_t)hlen);
        send_all(cfd, (const uint8_t *)DASHBOARD_HTML, blen);
    }
    es_close_sock(cfd);
}

static es_sock_t create_listener(int type, uint16_t port) {
    es_sock_t fd = socket(AF_INET, type, 0);
    if (fd == ES_INVALID_SOCK) return ES_INVALID_SOCK;
    int opt = 1;
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, (const char *)&opt, sizeof(opt));
    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(getenv("ES_LOOPBACK_ONLY") ? INADDR_LOOPBACK : INADDR_ANY);
    addr.sin_port = htons(port);
    if (bind(fd, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
        es_close_sock(fd);
        return ES_INVALID_SOCK;
    }
    if (type == SOCK_STREAM && listen(fd, 32) != 0) {
        es_close_sock(fd);
        return ES_INVALID_SOCK;
    }
    set_nonblocking(fd);
    return fd;
}

int main(int argc, char **argv) {
    for (int i = 1; i + 1 < argc; ++i) {
        if (strcmp(argv[i], "--tcp-port") == 0)       g_tcp_port      = (uint16_t)atoi(argv[++i]);
        else if (strcmp(argv[i], "--udp-port") == 0)  g_udp_port      = (uint16_t)atoi(argv[++i]);
        else if (strcmp(argv[i], "--discover-port") == 0) g_discover_port = (uint16_t)atoi(argv[++i]);
        else if (strcmp(argv[i], "--http-port") == 0) g_http_port     = (uint16_t)atoi(argv[++i]);
        else if (strcmp(argv[i], "--name") == 0)      snprintf(g_server_name, sizeof(g_server_name), "%s", argv[++i]);
    }

#ifdef _WIN32
    WSADATA wsa;
    WSAStartup(MAKEWORD(2, 2), &wsa);
#else
    signal(SIGPIPE, SIG_IGN);
#endif
    signal(SIGINT, handle_signal);
    signal(SIGTERM, handle_signal);

    g_start_time = time(NULL);
    for (uint32_t i = 0; i < ES_MAX_PEERS; ++i) g_peers[i].fd = ES_INVALID_SOCK;

    es_sock_t tcp_fd  = create_listener(SOCK_STREAM, g_tcp_port);
    es_sock_t udp_fd  = create_listener(SOCK_DGRAM,  g_udp_port);
    es_sock_t disc_fd = create_listener(SOCK_DGRAM,  g_discover_port);
    es_sock_t http_fd = create_listener(SOCK_STREAM, g_http_port);

    if (tcp_fd == ES_INVALID_SOCK || udp_fd == ES_INVALID_SOCK) {
        fprintf(stderr, "[EutherSphere] Failed to bind TCP:%u or UDP:%u\n", g_tcp_port, g_udp_port);
        return 1;
    }

    printf("==================================================\n");
    printf("  EutherSphere v0.2.0 — %s\n", g_server_name);
    printf("  TCP Control / Lockstep : 0.0.0.0:%u\n", g_tcp_port);
    printf("  UDP Gameplay Relay     : 0.0.0.0:%u\n", g_udp_port);
    if (disc_fd != ES_INVALID_SOCK)
        printf("  LAN Auto-Discovery     : UDP :%u\n", g_discover_port);
    if (http_fd != ES_INVALID_SOCK)
        printf("  Web Dashboard          : http://localhost:%u/\n", g_http_port);
    printf("==================================================\n");
    fflush(stdout);

    while (g_running) {
        fd_set rfds;
        FD_ZERO(&rfds);
        FD_SET(tcp_fd, &rfds);
        FD_SET(udp_fd, &rfds);
        es_sock_t max_fd = (tcp_fd > udp_fd) ? tcp_fd : udp_fd;
        if (disc_fd != ES_INVALID_SOCK) {
            FD_SET(disc_fd, &rfds);
            if (disc_fd > max_fd) max_fd = disc_fd;
        }
        if (http_fd != ES_INVALID_SOCK) {
            FD_SET(http_fd, &rfds);
            if (http_fd > max_fd) max_fd = http_fd;
        }
        for (uint32_t i = 0; i < ES_MAX_PEERS; ++i) {
            if (g_peers[i].active && g_peers[i].fd != ES_INVALID_SOCK) {
                FD_SET(g_peers[i].fd, &rfds);
                if (g_peers[i].fd > max_fd) max_fd = g_peers[i].fd;
            }
        }

        struct timeval tv = { 0, 100000 }; /* 100 ms */
        int r = select((int)max_fd + 1, &rfds, NULL, NULL, &tv);
        if (r <= 0) continue;

        if (FD_ISSET(tcp_fd, &rfds)) {
            struct sockaddr_in caddr;
            socklen_t clen = (socklen_t)sizeof(caddr);
            es_sock_t cfd = accept(tcp_fd, (struct sockaddr *)&caddr, &clen);
            if (cfd != ES_INVALID_SOCK) {
                int slot = -1;
                for (uint32_t i = 0; i < ES_MAX_PEERS; ++i) {
                    if (!g_peers[i].active) { slot = (int)i; break; }
                }
                if (slot < 0) {
                    es_close_sock(cfd);
                } else {
                    int nd = 1;
                    setsockopt(cfd, IPPROTO_TCP, TCP_NODELAY, (const char *)&nd, sizeof(nd));
                    set_nonblocking(cfd);
                    es_peer_t *p = &g_peers[slot];
                    memset(p, 0, sizeof(*p));
                    p->active = 1;
                    p->fd = cfd;
                    p->peer_id = g_next_peer_id++;
                    p->room_idx = -1;
                    inet_ntop(AF_INET, &caddr.sin_addr, p->ip_str, sizeof(p->ip_str));
                }
            }
        }

        if (FD_ISSET(udp_fd, &rfds)) {
            handle_udp_packet(udp_fd);
        }

        if (disc_fd != ES_INVALID_SOCK && FD_ISSET(disc_fd, &rfds)) {
            handle_discover_packet(disc_fd);
        }

        if (http_fd != ES_INVALID_SOCK && FD_ISSET(http_fd, &rfds)) {
            es_sock_t hfd = accept(http_fd, NULL, NULL);
            if (hfd != ES_INVALID_SOCK) handle_http_client(hfd);
        }

        for (uint32_t i = 0; i < ES_MAX_PEERS; ++i) {
            if (g_peers[i].active && FD_ISSET(g_peers[i].fd, &rfds)) {
                handle_peer_read((int)i);
            }
        }
    }

    printf("\n[EutherSphere] Shutting down cleanly...\n");
    for (uint32_t i = 0; i < ES_MAX_PEERS; ++i) {
        if (g_peers[i].active) peer_disconnect((int)i);
    }
    es_close_sock(tcp_fd);
    es_close_sock(udp_fd);
    if (disc_fd != ES_INVALID_SOCK) es_close_sock(disc_fd);
    if (http_fd != ES_INVALID_SOCK) es_close_sock(http_fd);
#ifdef _WIN32
    WSACleanup();
#endif
    return 0;
}
