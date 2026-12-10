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
    uint16_t        tick_hz;
    char            room_name[ES_MAX_NAME];
    char            game_id[ES_MAX_GAME_ID];
    char            map_name[ES_MAX_MAP_NAME];
    uint8_t         map_hash[ES_MAP_HASH_LEN];

    int             peer_idx[ES_MAX_ROOM_PLAYERS]; /* -1 = empty */
    uint32_t        current_tick;
    es_turn_slot_t  turns[ES_MAX_ROOM_PLAYERS];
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

static uint16_t  g_tcp_port  = (uint16_t)ES_DEFAULT_TCP_PORT;
static uint16_t  g_udp_port  = (uint16_t)ES_DEFAULT_UDP_PORT;
static uint16_t  g_http_port = (uint16_t)ES_DEFAULT_HTTP_PORT;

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
            if (errno == EAGAIN || errno == EWOULDBLOCK) continue;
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
    if (send_all(p->fd, hdr, ES_HEADER_SIZE) != 0) return -1;
    if (len > 0 && payload) {
        if (send_all(p->fd, payload, len) != 0) return -1;
    }
    return 0;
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
    out[11] = r->in_match;
    es_put_u16(out + 12, r->tick_hz);
    es_put_u16(out + 14, 0u);
    memcpy(out + 16,  r->room_name, ES_MAX_NAME);
    memcpy(out + 48,  r->game_id,   ES_MAX_GAME_ID);
    memcpy(out + 80,  r->map_name,  ES_MAX_MAP_NAME);
    memcpy(out + 144, r->map_hash,  ES_MAP_HASH_LEN);
    return 176;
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
        buf[off + 7] = (p->peer_id == r->host_peer_id) ? 1u : 0u;
        memcpy(buf + off + 8, p->name, ES_MAX_NAME);
        off += 40;
    }
    for (uint32_t s = 0; s < ES_MAX_ROOM_PLAYERS; ++s) {
        int pidx = r->peer_idx[s];
        if (pidx >= 0 && g_peers[pidx].active) {
            send_msg(&g_peers[pidx], ES_MSG_ROOM_STATE, buf, (uint32_t)off);
        }
    }
}

static void peer_leave_room(int pidx) {
    es_peer_t *p = &g_peers[pidx];
    if (p->room_idx < 0) return;
    int ridx = p->room_idx;
    es_room_t *r = &g_rooms[ridx];
    for (uint32_t s = 0; s < ES_MAX_ROOM_PLAYERS; ++s) {
        if (r->peer_idx[s] == pidx) {
            r->peer_idx[s] = -1;
            r->turns[s].submitted = 0;
        }
    }
    p->room_idx = -1;
    p->ready = 0;

    if (room_player_count(r) == 0) {
        printf("[room] #%u '%s' closed (empty)\n", r->room_id, r->room_name);
        r->active = 0;
        return;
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

    uint16_t active_players = 0;
    for (uint32_t s = 0; s < ES_MAX_ROOM_PLAYERS; ++s) {
        if (r->peer_idx[s] >= 0) {
            active_players++;
            if (!r->turns[s].submitted) return; /* still waiting on this player */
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
        uint32_t h = r->turns[s].state_hash;
        if (h != 0) {
            if (!has_ref) {
                ref_hash = h;
                has_ref = 1;
            } else if (h != ref_hash) {
                flags |= ES_BUNDLE_FLAG_DESYNC;
                bad_peer = r->turns[s].peer_id;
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
        uint16_t clen = r->turns[s].cmd_len;
        if (off + 12 + clen > sizeof(bundle)) break;
        bundle[off + 0] = (uint8_t)s;
        bundle[off + 1] = 0u;
        es_put_u16(bundle + off + 2, clen);
        es_put_u32(bundle + off + 4, r->turns[s].peer_id);
        es_put_u32(bundle + off + 8, r->turns[s].state_hash);
        if (clen > 0) memcpy(bundle + off + 12, r->turns[s].cmd, clen);
        off += 12 + clen;
        r->turns[s].submitted = 0;
    }

    for (uint32_t s = 0; s < ES_MAX_ROOM_PLAYERS; ++s) {
        int pidx = r->peer_idx[s];
        if (pidx >= 0 && g_peers[pidx].active) {
            send_msg(&g_peers[pidx], ES_MSG_LOCKSTEP_BUNDLE, bundle, (uint32_t)off);
        }
    }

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
        es_put_u16(w + 10, 0u);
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
        r->host_peer_id = p->peer_id;
        r->mode = data[0] ? data[0] : (uint8_t)ES_MODE_LOCKSTEP;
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

        printf("[room] #%u '%s' created by '%s' [%s] (game=%s mode=%s map=%s)\n",
               r->room_id, r->room_name, p->name, es_platform_name(p->platform),
               r->game_id, es_mode_name(r->mode), r->map_name);
        broadcast_room_state(free_idx);
        break;
    }

    case ES_MSG_JOIN_ROOM: {
        if (len < 4 + ES_MAP_HASH_LEN) {
            send_error(p, ES_ERR_BAD_PACKET, "JOIN_ROOM too short");
            return;
        }
        uint32_t rid = es_get_u32(data);
        const uint8_t *mhash = data + 4;
        int ridx = -1;
        for (uint32_t i = 0; i < ES_MAX_ROOMS; ++i) {
            if (g_rooms[i].active && g_rooms[i].room_id == rid) { ridx = (int)i; break; }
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
        p->ready = data[0] ? 1u : 0u;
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
        r->in_match = 1;
        r->current_tick = 0;
        for (uint32_t s = 0; s < ES_MAX_ROOM_PLAYERS; ++s) r->turns[s].submitted = 0;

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
        if (tick != r->current_tick) return;
        if (12u + clen > len || clen > ES_MAX_TURN_CMD) return;

        es_turn_slot_t *ts = &r->turns[p->slot];
        ts->submitted = 1;
        ts->peer_id = p->peer_id;
        ts->state_hash = shash;
        ts->cmd_len = clen;
        if (clen > 0) memcpy(ts->cmd, data + 12, clen);
        try_flush_lockstep(p->room_idx);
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

static size_t build_status_json(char *out, size_t cap) {
    uint32_t peers_online = 0, rooms_active = 0;
    for (uint32_t i = 0; i < ES_MAX_PEERS; ++i) if (g_peers[i].active) peers_online++;
    for (uint32_t i = 0; i < ES_MAX_ROOMS; ++i) if (g_rooms[i].active) rooms_active++;

    size_t n = (size_t)snprintf(out, cap,
        "{\"name\":\"EutherSphere\",\"version\":\"0.1.0\","
        "\"uptime_sec\":%lld,\"tcp_port\":%u,\"udp_port\":%u,"
        "\"peers_online\":%u,\"rooms_active\":%u,"
        "\"lockstep_bundles\":%llu,\"vlan_frames\":%llu,"
        "\"udp_packets\":%llu,\"desyncs\":%llu,\"rooms\":[",
        (long long)(time(NULL) - g_start_time), g_tcp_port, g_udp_port,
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
            "%s{\"id\":%u,\"name\":\"%s\",\"game\":\"%s\",\"map\":\"%s\","
            "\"mode\":\"%s\",\"players\":%u,\"max_players\":%u,\"in_match\":%s,\"tick\":%u}",
            first ? "" : ",", r->room_id, r->room_name, r->game_id, r->map_name,
            es_mode_name(r->mode), room_player_count(r), r->max_players,
            r->in_match ? "true" : "false", r->current_tick);
        first = 0;
    }
    n += (size_t)snprintf(out + n, cap - n, "],\"peers\":[");
    first = 1;
    for (uint32_t i = 0; i < ES_MAX_PEERS && n + 160 < cap; ++i) {
        if (!g_peers[i].active) continue;
        es_peer_t *p = &g_peers[i];
        n += (size_t)snprintf(out + n, cap - n,
            "%s{\"id\":%u,\"name\":\"%s\",\"platform\":\"%s\",\"game\":\"%s\",\"ip\":\"%s\"}",
            first ? "" : ",", p->peer_id, p->name, es_platform_name(p->platform),
            p->game_id, p->ip_str);
        first = 0;
    }
    n += (size_t)snprintf(out + n, cap - n, "]}");
    return n;
}

static const char *DASHBOARD_HTML =
    "<!doctype html><html><head><meta charset='utf-8'>"
    "<title>EutherSphere Live Relay</title>"
    "<style>"
    "body{background:#090d16;color:#e2e8f0;font-family:system-ui,sans-serif;margin:0;padding:24px;}"
    "h1{color:#38bdf8;margin:0 0 4px 0;letter-spacing:1px;} .sub{color:#94a3b8;margin-bottom:20px;}"
    ".grid{display:grid;grid-template-columns:repeat(auto-fit,minmax(160px,1fr));gap:12px;margin-bottom:24px;}"
    ".card{background:#111827;border:1px solid #1e293b;border-radius:10px;padding:14px;}"
    ".val{font-size:26px;font-weight:700;color:#38bdf8;} .lbl{font-size:12px;color:#94a3b8;text-transform:uppercase;}"
    "table{width:100%;border-collapse:collapse;background:#111827;border-radius:10px;overflow:hidden;margin-bottom:20px;}"
    "th,td{padding:10px 14px;border-bottom:1px solid #1e293b;text-align:left;font-size:14px;}"
    "th{color:#94a3b8;font-size:12px;text-transform:uppercase;}"
    ".tag{padding:2px 8px;border-radius:99px;font-size:12px;font-weight:600;}"
    ".ps4{background:#1d4ed8;color:#fff;} .pc{background:#047857;color:#fff;} .mode{background:#334155;color:#38bdf8;}"
    "</style></head><body>"
    "<h1>EUTHERSPHERE</h1><div class='sub'>Cross-Play PC &harr; PS4 Relay &amp; Lockstep Server (Pure C99)</div>"
    "<div class='grid' id='stats'></div>"
    "<h3>Active Rooms</h3><table><thead><tr><th>ID</th><th>Room</th><th>Game</th><th>Map</th><th>Mode</th><th>Players</th><th>Status</th></tr></thead><tbody id='rooms'></tbody></table>"
    "<h3>Connected Peers</h3><table><thead><tr><th>ID</th><th>Player</th><th>Platform</th><th>Game</th><th>IP</th></tr></thead><tbody id='peers'></tbody></table>"
    "<script>"
    "async function refresh(){"
    "  const d=await (await fetch('/api/status')).json();"
    "  document.getElementById('stats').innerHTML="
    "    [['Peers Online',d.peers_online],['Active Rooms',d.rooms_active],['Lockstep Bundles',d.lockstep_bundles],"
    "     ['VLAN Frames',d.vlan_frames],['UDP Packets',d.udp_packets],['Uptime (s)',d.uptime_sec]]"
    "    .map(([l,v])=>`<div class='card'><div class='val'>${v}</div><div class='lbl'>${l}</div></div>`).join('');"
    "  document.getElementById('rooms').innerHTML=d.rooms.length?d.rooms.map(r=>"
    "    `<tr><td>#${r.id}</td><td>${r.name}</td><td>${r.game}</td><td>${r.map}</td>"
    "     <td><span class='tag mode'>${r.mode}</span></td><td>${r.players}/${r.max_players}</td>"
    "     <td>${r.in_match?'IN MATCH (tick '+r.tick+')':'LOBBY'}</td></tr>`).join('')"
    "    :'<tr><td colspan=7 style=\"color:#64748b\">No active rooms</td></tr>';"
    "  document.getElementById('peers').innerHTML=d.peers.length?d.peers.map(p=>"
    "    `<tr><td>#${p.id}</td><td>${p.name}</td><td><span class='tag ${p.platform==='PS4'?'ps4':'pc'}'>${p.platform}</span></td>"
    "     <td>${p.game}</td><td>${p.ip}</td></tr>`).join('')"
    "    :'<tr><td colspan=5 style=\"color:#64748b\">No peers connected</td></tr>';"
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
    addr.sin_addr.s_addr = htonl(INADDR_ANY);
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
        if (strcmp(argv[i], "--tcp-port") == 0)  g_tcp_port  = (uint16_t)atoi(argv[++i]);
        else if (strcmp(argv[i], "--udp-port") == 0)  g_udp_port  = (uint16_t)atoi(argv[++i]);
        else if (strcmp(argv[i], "--http-port") == 0) g_http_port = (uint16_t)atoi(argv[++i]);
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
    es_sock_t http_fd = create_listener(SOCK_STREAM, g_http_port);

    if (tcp_fd == ES_INVALID_SOCK || udp_fd == ES_INVALID_SOCK) {
        fprintf(stderr, "[EutherSphere] Failed to bind TCP:%u or UDP:%u\n", g_tcp_port, g_udp_port);
        return 1;
    }

    printf("==================================================\n");
    printf("  EutherSphere v0.1.0 (Pure C99 Cross-Play Relay)\n");
    printf("  TCP Control / Lockstep : 0.0.0.0:%u\n", g_tcp_port);
    printf("  UDP Gameplay Relay     : 0.0.0.0:%u\n", g_udp_port);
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
    if (http_fd != ES_INVALID_SOCK) es_close_sock(http_fd);
#ifdef _WIN32
    WSACleanup();
#endif
    return 0;
}
