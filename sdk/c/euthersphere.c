/*
 * EutherSphere C99 Client SDK (libeuthersphere)
 * Portable across Linux, macOS, Windows (Winsock2), and PS4 (OpenOrbis).
 */

#define _POSIX_C_SOURCE 200809L

#include "euthersphere.h"

#include <errno.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
  #include <winsock2.h>
  #include <ws2tcpip.h>
  typedef SOCKET es_sock_t;
  #define ES_INVALID_SOCK INVALID_SOCKET
  #define es_close_sock closesocket
#else
  #include <arpa/inet.h>
  #include <fcntl.h>
  #include <netdb.h>
  #include <netinet/in.h>
  #include <netinet/tcp.h>
  #include <sys/select.h>
  #include <sys/socket.h>
  #include <unistd.h>
  typedef int es_sock_t;
  #define ES_INVALID_SOCK (-1)
  #define es_close_sock close
#endif

#define ES_CLI_RX_SIZE (ES_HEADER_SIZE + ES_MAX_PAYLOAD + 64u)

struct es_client {
    es_sock_t fd;
    int       connected;
    uint32_t  peer_id;
    uint16_t  udp_port;
    uint8_t   rx_buf[ES_CLI_RX_SIZE];
    size_t    rx_len;
};

static int cli_send_all(es_sock_t fd, const uint8_t *buf, size_t len) {
    size_t sent = 0;
    while (sent < len) {
        ssize_t n = send(fd, (const char *)(buf + sent), len - sent, 0);
        if (n < 0) {
#ifndef _WIN32
            if (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK) continue;
#endif
            return -1;
        }
        if (n == 0) return -1;
        sent += (size_t)n;
    }
    return 0;
}

static int cli_send_msg(es_client_t *c, uint16_t type, const uint8_t *payload, uint32_t len) {
    if (!c || c->fd == ES_INVALID_SOCK) return -1;
    uint8_t hdr[ES_HEADER_SIZE];
    es_write_header(hdr, type, len);
    if (cli_send_all(c->fd, hdr, ES_HEADER_SIZE) != 0) return -1;
    if (len > 0 && payload) {
        if (cli_send_all(c->fd, payload, len) != 0) return -1;
    }
    return 0;
}

static void parse_room_summary(const uint8_t *in, es_room_info_t *r) {
    memset(r, 0, sizeof(*r));
    r->room_id      = es_get_u32(in + 0);
    r->host_peer_id = es_get_u32(in + 4);
    r->mode         = in[8];
    r->max_players  = in[9];
    r->player_count = in[10];
    r->has_spectator = (in[11] & 0x40u) != 0;
    r->in_match     = (uint8_t)(in[11] & 1u);
    r->game_speed   = (uint8_t)((in[11] >> 2) & 3u);
    r->match_mode   = (uint8_t)((in[11] >> 4) & 3u);
    r->tick_hz      = es_get_u16(in + 12);
    r->room_code    = es_get_u16(in + 14);
    memcpy(r->room_name, in + 16,  ES_MAX_NAME - 1);
    memcpy(r->game_id,   in + 48,  ES_MAX_GAME_ID - 1);
    memcpy(r->map_name,  in + 80,  ES_MAX_MAP_NAME - 1);
    memcpy(r->map_hash,  in + 144, ES_MAP_HASH_LEN);
}

es_client_t *es_client_create(void) {
    es_client_t *c = (es_client_t *)calloc(1, sizeof(*c));
    if (c) c->fd = ES_INVALID_SOCK;
    return c;
}

void es_client_destroy(es_client_t *c) {
    if (!c) return;
    es_disconnect(c);
    free(c);
}

int es_connect(es_client_t *c, const char *host, uint16_t tcp_port,
               const char *player_name, const char *game_id, es_platform_t platform) {
    if (!c || !host) return -1;
    es_disconnect(c);

    es_sock_t fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd == ES_INVALID_SOCK) return -1;

    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_port = htons(tcp_port ? tcp_port : (uint16_t)ES_DEFAULT_TCP_PORT);

    if (inet_pton(AF_INET, host, &addr.sin_addr) != 1) {
#ifndef __PS4__
        struct hostent *he = gethostbyname(host);
        if (!he || !he->h_addr_list[0]) { es_close_sock(fd); return -1; }
        memcpy(&addr.sin_addr, he->h_addr_list[0], sizeof(addr.sin_addr));
#else
        es_close_sock(fd);
        return -1;
#endif
    }

    if (connect(fd, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
        es_close_sock(fd);
        return -1;
    }

    int nd = 1;
    setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, (const char *)&nd, sizeof(nd));
#ifdef _WIN32
    u_long nb = 1;
    ioctlsocket(fd, FIONBIO, &nb);
#else
    int flags = fcntl(fd, F_GETFL, 0);
    if (flags >= 0) fcntl(fd, F_SETFL, flags | O_NONBLOCK);
#endif

    c->fd = fd;
    c->connected = 1;
    c->rx_len = 0;

    uint8_t hello[4 + ES_MAX_NAME + ES_MAX_GAME_ID];
    memset(hello, 0, sizeof(hello));
    hello[0] = (uint8_t)platform;
    if (player_name) {
        size_t n = strlen(player_name);
        if (n >= ES_MAX_NAME) n = ES_MAX_NAME - 1;
        memcpy(hello + 4, player_name, n);
    }
    if (game_id) {
        size_t n = strlen(game_id);
        if (n >= ES_MAX_GAME_ID) n = ES_MAX_GAME_ID - 1;
        memcpy(hello + 4 + ES_MAX_NAME, game_id, n);
    }
    return cli_send_msg(c, ES_MSG_HELLO, hello, (uint32_t)sizeof(hello));
}

void es_disconnect(es_client_t *c) {
    if (!c) return;
    if (c->fd != ES_INVALID_SOCK) {
        es_close_sock(c->fd);
        c->fd = ES_INVALID_SOCK;
    }
    c->connected = 0;
    c->peer_id = 0;
    c->rx_len = 0;
}

int es_is_connected(const es_client_t *c) {
    return c ? c->connected : 0;
}

uint32_t es_get_peer_id(const es_client_t *c) {
    return c ? c->peer_id : 0u;
}

int es_poll(es_client_t *c, es_event_t *out_evt) {
    if (!c || !out_evt || !c->connected) return -1;
    memset(out_evt, 0, sizeof(*out_evt));

    /* Read any available bytes WITHOUT ever blocking (safe on PS4 OpenOrbis BSD sockets) */
    if (c->rx_len < sizeof(c->rx_buf)) {
        fd_set rfds;
        FD_ZERO(&rfds);
        FD_SET(c->fd, &rfds);
        struct timeval tv = { 0, 0 };
        int ready = select((int)c->fd + 1, &rfds, NULL, NULL, &tv);
        if (ready > 0 && FD_ISSET(c->fd, &rfds)) {
            /* Note: NEVER pass Linux MSG_DONTWAIT (0x40) on PS4/FreeBSD, where 0x40 is MSG_WAITALL!
             * select() with tv={0,0} already guarantees recv(..., 0) returns immediately. */
            ssize_t n = recv(c->fd, (char *)(c->rx_buf + c->rx_len), sizeof(c->rx_buf) - c->rx_len, 0);
            if (n > 0) {
                c->rx_len += (size_t)n;
            } else if (n == 0) {
                es_disconnect(c);
                out_evt->type = ES_EVT_DISCONNECTED;
                return -1;
            } else {
#ifndef _WIN32
                if (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR) {
                    es_disconnect(c);
                    out_evt->type = ES_EVT_DISCONNECTED;
                    return -1;
                }
#endif
            }
        }
    }

    if (c->rx_len < ES_HEADER_SIZE) return 0;
    uint32_t magic = es_get_u32(c->rx_buf + 0);
    uint16_t type  = es_get_u16(c->rx_buf + 6);
    uint32_t plen  = es_get_u32(c->rx_buf + 8);
    if (magic != ES_MAGIC || plen > ES_MAX_PAYLOAD) {
        es_disconnect(c);
        out_evt->type = ES_EVT_DISCONNECTED;
        return -1;
    }
    if (c->rx_len < ES_HEADER_SIZE + plen) return 0;

    const uint8_t *p = c->rx_buf + ES_HEADER_SIZE;

    switch (type) {
    case ES_MSG_WELCOME:
        if (plen >= 12) {
            c->peer_id  = es_get_u32(p + 0);
            c->udp_port = es_get_u16(p + 8);
            out_evt->type = ES_EVT_CONNECTED;
            out_evt->u.connected.peer_id = c->peer_id;
            out_evt->u.connected.server_tick_hz = es_get_u16(p + 4);
            out_evt->u.connected.udp_port = c->udp_port;
            out_evt->u.connected.capabilities = es_get_u16(p + 10);
        }
        break;

    case ES_MSG_ERROR:
        if (plen >= 132) {
            out_evt->type = ES_EVT_ERROR;
            out_evt->u.error.code = es_get_u32(p + 0);
            memcpy(out_evt->u.error.message, p + 4, 127);
        }
        break;

    case ES_MSG_ROOM_LIST:
        if (plen >= 4) {
            uint16_t cnt = es_get_u16(p + 0);
            if (cnt > ES_MAX_ROOMS) cnt = ES_MAX_ROOMS;
            out_evt->type = ES_EVT_ROOM_LIST;
            out_evt->u.room_list.count = cnt;
            for (uint16_t i = 0; i < cnt && (uint32_t)(4 + (i + 1) * 176) <= plen; ++i) {
                parse_room_summary(p + 4 + i * 176, &out_evt->u.room_list.rooms[i]);
            }
        }
        break;

    case ES_MSG_ROOM_STATE:
        if (plen >= 176) {
            out_evt->type = ES_EVT_ROOM_STATE;
            parse_room_summary(p, &out_evt->u.room_state);
            size_t off = 176;
            uint32_t idx = 0;
            while (off + 40 <= plen && idx < ES_MAX_ROOM_PLAYERS) {
                es_player_slot_t *ps = &out_evt->u.room_state.players[idx++];
                ps->peer_id  = es_get_u32(p + off + 0);
                ps->platform = p[off + 4];
                ps->slot     = p[off + 5];
                ps->ready    = p[off + 6];
                ps->is_host  = (uint8_t)(p[off + 7] & 1u);
                ps->race     = (uint8_t)((p[off + 7] >> 2) & 3u);
                memcpy(ps->name, p + off + 8, ES_MAX_NAME - 1);
                off += 40;
            }
        }
        break;

    case ES_MSG_CHAT:
        if (plen >= 4 + ES_MAX_NAME + ES_MAX_CHAT_TEXT) {
            out_evt->type = ES_EVT_CHAT;
            out_evt->u.chat.peer_id = es_get_u32(p + 0);
            memcpy(out_evt->u.chat.name, p + 4, ES_MAX_NAME - 1);
            memcpy(out_evt->u.chat.text, p + 4 + ES_MAX_NAME, ES_MAX_CHAT_TEXT - 1);
        }
        break;

    case ES_MSG_MATCH_STARTED:
        if (plen >= 12) {
            out_evt->type = ES_EVT_MATCH_STARTED;
            out_evt->u.match_started.room_id      = es_get_u32(p + 0);
            out_evt->u.match_started.random_seed  = es_get_u32(p + 4);
            out_evt->u.match_started.tick_hz      = es_get_u16(p + 8);
            out_evt->u.match_started.player_count = es_get_u16(p + 10);
        }
        break;

    case ES_MSG_LOCKSTEP_BUNDLE:
        if (plen >= 8) {
            out_evt->type = ES_EVT_LOCKSTEP_BUNDLE;
            out_evt->u.bundle.tick         = es_get_u32(p + 0);
            out_evt->u.bundle.player_count = es_get_u16(p + 4);
            out_evt->u.bundle.flags        = es_get_u16(p + 6);
            if (out_evt->u.bundle.player_count > ES_MAX_ROOM_PLAYERS)
                out_evt->u.bundle.player_count = ES_MAX_ROOM_PLAYERS;
            size_t off = 8;
            for (uint16_t i = 0; i < out_evt->u.bundle.player_count && off + 12 <= plen; ++i) {
                es_bundle_entry_t *e = &out_evt->u.bundle.entries[i];
                e->slot       = p[off + 0];
                e->cmd_len    = es_get_u16(p + off + 2);
                e->peer_id    = es_get_u32(p + off + 4);
                e->state_hash = es_get_u32(p + off + 8);
                if (e->cmd_len > sizeof(e->cmd)) e->cmd_len = (uint16_t)sizeof(e->cmd);
                if (off + 12 + e->cmd_len > plen) break;
                if (e->cmd_len > 0) memcpy(e->cmd, p + off + 12, e->cmd_len);
                off += 12 + e->cmd_len;
            }
        }
        break;

    case ES_MSG_DESYNC:
        if (plen >= 16) {
            out_evt->type = ES_EVT_DESYNC;
            out_evt->u.desync.tick          = es_get_u32(p + 0);
            out_evt->u.desync.expected_hash = es_get_u32(p + 4);
            out_evt->u.desync.bad_peer_id   = es_get_u32(p + 8);
            out_evt->u.desync.bad_hash      = es_get_u32(p + 12);
        }
        break;

    case ES_MSG_VLAN_FRAME:
        if (plen >= 12) {
            out_evt->type = ES_EVT_VLAN_FRAME;
            out_evt->u.vlan.src_peer_id = es_get_u32(p + 0);
            out_evt->u.vlan.dst_peer_id = es_get_u32(p + 4);
            out_evt->u.vlan.channel     = es_get_u16(p + 8);
            out_evt->u.vlan.data_len    = es_get_u16(p + 10);
            if (out_evt->u.vlan.data_len > sizeof(out_evt->u.vlan.data))
                out_evt->u.vlan.data_len = (uint16_t)sizeof(out_evt->u.vlan.data);
            if (12u + out_evt->u.vlan.data_len <= plen) {
                memcpy(out_evt->u.vlan.data, p + 12, out_evt->u.vlan.data_len);
            }
        }
        break;

    default:
        break;
    }

    size_t consumed = ES_HEADER_SIZE + plen;
    if (c->rx_len > consumed) {
        memmove(c->rx_buf, c->rx_buf + consumed, c->rx_len - consumed);
    }
    c->rx_len -= consumed;
    return out_evt->type != ES_EVT_NONE ? 1 : 0;
}

int es_discover_lan(es_server_info_t *out, int max_servers, uint16_t discover_port, int timeout_ms) {
    if (!out || max_servers <= 0) return 0;
    uint16_t dport = discover_port ? discover_port : (uint16_t)ES_DEFAULT_DISCOVER_PORT;
    if (timeout_ms <= 0) timeout_ms = 250;

    es_sock_t fd = socket(AF_INET, SOCK_DGRAM, 0);
    if (fd == ES_INVALID_SOCK) return 0;

    int bcast = 1;
    setsockopt(fd, SOL_SOCKET, SO_BROADCAST, (const char *)&bcast, sizeof(bcast));

    uint8_t req[8];
    es_put_u32(req + 0, ES_DISCOVER_MAGIC_REQ);
    es_put_u16(req + 4, (uint16_t)ES_PROTO_VERSION);
    es_put_u16(req + 6, 0u);

    /* Send UDP broadcast to LAN + direct loopback probe (useful for local PC testing) */
    struct sockaddr_in dst;
    memset(&dst, 0, sizeof(dst));
    dst.sin_family = AF_INET;
    dst.sin_port = htons(dport);
    dst.sin_addr.s_addr = htonl(INADDR_BROADCAST);
    sendto(fd, (const char *)req, sizeof(req), 0, (const struct sockaddr *)&dst, sizeof(dst));

    dst.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    sendto(fd, (const char *)req, sizeof(req), 0, (const struct sockaddr *)&dst, sizeof(dst));

    int found = 0;
    int remaining = timeout_ms;
    while (remaining > 0 && found < max_servers) {
        fd_set rfds;
        FD_ZERO(&rfds);
        FD_SET(fd, &rfds);
        int slice = remaining > 50 ? 50 : remaining;
        struct timeval tv = { slice / 1000, (slice % 1000) * 1000 };
        int r = select((int)fd + 1, &rfds, NULL, NULL, &tv);
        remaining -= slice;
        if (r <= 0) continue;

        uint8_t rsp[64];
        struct sockaddr_in from;
        socklen_t flen = (socklen_t)sizeof(from);
        ssize_t n = recvfrom(fd, (char *)rsp, sizeof(rsp), 0, (struct sockaddr *)&from, &flen);
        if (n < 48 || es_get_u32(rsp + 0) != ES_DISCOVER_MAGIC_RSP) continue;

        char ip[48] = {0};
        inet_ntop(AF_INET, &from.sin_addr, ip, sizeof(ip));
        uint16_t tport = es_get_u16(rsp + 6);

        /* Deduplicate by (host, tcp_port) */
        int dup = 0;
        for (int i = 0; i < found; ++i) {
            if (strcmp(out[i].host, ip) == 0 && out[i].tcp_port == tport) { dup = 1; break; }
        }
        if (dup) continue;

        es_server_info_t *si = &out[found++];
        memset(si, 0, sizeof(*si));
        memcpy(si->host, ip, sizeof(si->host) - 1);
        si->host[sizeof(si->host) - 1] = '\0';
        si->tcp_port     = tport;
        si->udp_port     = es_get_u16(rsp + 8);
        si->http_port    = es_get_u16(rsp + 10);
        si->peers_online = es_get_u16(rsp + 12);
        si->rooms_active = es_get_u16(rsp + 14);
        memcpy(si->server_name, rsp + 16, ES_MAX_NAME - 1);
    }

    es_close_sock(fd);
    return found;
}

int es_list_rooms(es_client_t *c) {
    return cli_send_msg(c, ES_MSG_LIST_ROOMS, NULL, 0u);
}

int es_create_room(es_client_t *c, const char *room_name, const char *game_id,
                   const char *map_name, const uint8_t map_hash[ES_MAP_HASH_LEN],
                   es_net_mode_t mode, uint8_t max_players, uint16_t tick_hz) {
    uint8_t buf[4 + ES_MAX_NAME + ES_MAX_GAME_ID + ES_MAX_MAP_NAME + ES_MAP_HASH_LEN];
    memset(buf, 0, sizeof(buf));
    buf[0] = (uint8_t)mode;
    buf[1] = max_players;
    es_put_u16(buf + 2, tick_hz);
    if (room_name) strncpy((char *)(buf + 4), room_name, ES_MAX_NAME - 1);
    if (game_id)   strncpy((char *)(buf + 4 + ES_MAX_NAME), game_id, ES_MAX_GAME_ID - 1);
    if (map_name)  strncpy((char *)(buf + 4 + ES_MAX_NAME + ES_MAX_GAME_ID), map_name, ES_MAX_MAP_NAME - 1);
    if (map_hash)  memcpy(buf + 4 + ES_MAX_NAME + ES_MAX_GAME_ID + ES_MAX_MAP_NAME, map_hash, ES_MAP_HASH_LEN);
    return cli_send_msg(c, ES_MSG_CREATE_ROOM, buf, (uint32_t)sizeof(buf));
}

int es_join_room(es_client_t *c, uint32_t room_id, const uint8_t map_hash[ES_MAP_HASH_LEN]) {
    uint8_t buf[4 + ES_MAP_HASH_LEN];
    memset(buf, 0, sizeof(buf));
    es_put_u32(buf + 0, room_id);
    if (map_hash) memcpy(buf + 4, map_hash, ES_MAP_HASH_LEN);
    return cli_send_msg(c, ES_MSG_JOIN_ROOM, buf, (uint32_t)sizeof(buf));
}

int es_join_room_by_code(es_client_t *c, uint16_t room_code, const uint8_t map_hash[ES_MAP_HASH_LEN]) {
    uint8_t buf[4 + ES_MAP_HASH_LEN];
    memset(buf, 0, sizeof(buf));
    es_put_u32(buf + 0, (uint32_t)room_code);
    if (map_hash) memcpy(buf + 4, map_hash, ES_MAP_HASH_LEN);
    return cli_send_msg(c, ES_MSG_JOIN_BY_CODE, buf, (uint32_t)sizeof(buf));
}

int es_watch_by_code(es_client_t *c, uint16_t room_code, const uint8_t map_hash[ES_MAP_HASH_LEN]) {
    uint8_t buf[4 + ES_MAP_HASH_LEN];
    memset(buf, 0, sizeof(buf));
    es_put_u32(buf + 0, (uint32_t)room_code);
    if (map_hash) memcpy(buf + 4, map_hash, ES_MAP_HASH_LEN);
    return cli_send_msg(c, ES_MSG_WATCH_BY_CODE, buf, (uint32_t)sizeof(buf));
}

int es_leave_room(es_client_t *c) {
    return cli_send_msg(c, ES_MSG_LEAVE_ROOM, NULL, 0u);
}

int es_set_ready(es_client_t *c, int ready) {
    uint8_t b = ready ? 1u : 0u;
    return cli_send_msg(c, ES_MSG_SET_READY, &b, 1u);
}

int es_set_race(es_client_t *c, es_race_t race) {
    uint8_t b = (uint8_t)(race & 3u);
    return cli_send_msg(c, ES_MSG_SET_RACE, &b, 1u);
}

int es_update_settings(es_client_t *c, const char *map_name, es_game_speed_t speed, es_match_mode_t match_mode) {
    uint8_t buf[4 + ES_MAX_MAP_NAME];
    memset(buf, 0, sizeof(buf));
    buf[0] = (uint8_t)(speed & 3u);
    buf[1] = (uint8_t)(match_mode & 3u);
    if (map_name) strncpy((char *)(buf + 4), map_name, ES_MAX_MAP_NAME - 1);
    return cli_send_msg(c, ES_MSG_UPDATE_SETTINGS, buf, (uint32_t)sizeof(buf));
}

int es_send_chat(es_client_t *c, const char *text) {
    uint8_t buf[4 + ES_MAX_NAME + ES_MAX_CHAT_TEXT];
    memset(buf, 0, sizeof(buf));
    if (text) strncpy((char *)(buf + 4 + ES_MAX_NAME), text, ES_MAX_CHAT_TEXT - 1);
    return cli_send_msg(c, ES_MSG_CHAT, buf, (uint32_t)sizeof(buf));
}

int es_start_match(es_client_t *c) {
    return cli_send_msg(c, ES_MSG_START_MATCH, NULL, 0u);
}

int es_send_lockstep_turn(es_client_t *c, uint32_t tick, uint32_t state_hash,
                          const void *cmd_data, uint16_t cmd_len) {
    if (cmd_len > 1024u) return -1;
    uint8_t buf[12 + 1024];
    es_put_u32(buf + 0, tick);
    es_put_u32(buf + 4, state_hash);
    es_put_u16(buf + 8, cmd_len);
    es_put_u16(buf + 10, 0u);
    if (cmd_len > 0 && cmd_data) memcpy(buf + 12, cmd_data, cmd_len);
    return cli_send_msg(c, ES_MSG_LOCKSTEP_TURN, buf, 12u + cmd_len);
}

int es_send_vlan_frame(es_client_t *c, uint32_t dst_peer_id, uint16_t channel,
                       const void *data, uint16_t data_len) {
    if (data_len > 2048u) return -1;
    uint8_t buf[12 + 2048];
    es_put_u32(buf + 0, c ? c->peer_id : 0u);
    es_put_u32(buf + 4, dst_peer_id);
    es_put_u16(buf + 8, channel);
    es_put_u16(buf + 10, data_len);
    if (data_len > 0 && data) memcpy(buf + 12, data, data_len);
    return cli_send_msg(c, ES_MSG_VLAN_FRAME, buf, 12u + data_len);
}
