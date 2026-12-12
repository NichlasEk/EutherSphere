#ifndef EUTHERSPHERE_H
#define EUTHERSPHERE_H

#include "../../include/euthersphere_proto.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    ES_EVT_NONE = 0,
    ES_EVT_CONNECTED,
    ES_EVT_DISCONNECTED,
    ES_EVT_ERROR,
    ES_EVT_ROOM_LIST,
    ES_EVT_ROOM_STATE,
    ES_EVT_CHAT,
    ES_EVT_MATCH_STARTED,
    ES_EVT_LOCKSTEP_BUNDLE,
    ES_EVT_DESYNC,
    ES_EVT_VLAN_FRAME
} es_event_type_t;

typedef struct {
    uint8_t  slot;
    uint32_t peer_id;
    uint32_t state_hash;
    uint16_t cmd_len;
    uint8_t  cmd[1024];
} es_bundle_entry_t;

typedef struct {
    es_event_type_t type;
    union {
        struct {
            uint32_t peer_id;
            uint16_t server_tick_hz;
            uint16_t udp_port;
            uint16_t capabilities;
        } connected;
        struct {
            uint32_t code;
            char     message[128];
        } error;
        struct {
            uint16_t       count;
            es_room_info_t rooms[ES_MAX_ROOMS];
        } room_list;
        es_room_info_t room_state;
        struct {
            uint32_t peer_id;
            char     name[ES_MAX_NAME];
            char     text[ES_MAX_CHAT_TEXT];
        } chat;
        struct {
            uint32_t room_id;
            uint32_t random_seed;
            uint16_t tick_hz;
            uint16_t player_count;
        } match_started;
        struct {
            uint32_t          tick;
            uint16_t          player_count;
            uint16_t          flags;
            es_bundle_entry_t entries[ES_MAX_ROOM_PLAYERS];
        } bundle;
        struct {
            uint32_t tick;
            uint32_t expected_hash;
            uint32_t bad_peer_id;
            uint32_t bad_hash;
        } desync;
        struct {
            uint32_t src_peer_id;
            uint32_t dst_peer_id;
            uint16_t channel;
            uint16_t data_len;
            uint8_t  data[2048];
        } vlan;
    } u;
} es_event_t;

typedef struct es_client es_client_t;

/* Lifecycle */
es_client_t *es_client_create(void);
void         es_client_destroy(es_client_t *c);

/* Connect to EutherSphere server (TCP + optional UDP endpoint) */
int  es_connect(es_client_t *c, const char *host, uint16_t tcp_port,
                const char *player_name, const char *game_id, es_platform_t platform);
void es_disconnect(es_client_t *c);
int  es_is_connected(const es_client_t *c);
uint32_t es_get_peer_id(const es_client_t *c);

/* Non-blocking poll: returns 1 if an event was written to *out_evt, 0 if none, -1 on disconnect */
int  es_poll(es_client_t *c, es_event_t *out_evt);

/* LAN Auto-Discovery: broadcasts UDP probe on discover_port (0 = default 24802)
 * and returns the number of EutherSphere servers found (0..max_servers). */
int  es_discover_lan(es_server_info_t *out, int max_servers, uint16_t discover_port, int timeout_ms);

/* Lobby & Room API */
int  es_list_rooms(es_client_t *c);
int  es_create_room(es_client_t *c, const char *room_name, const char *game_id,
                    const char *map_name, const uint8_t map_hash[ES_MAP_HASH_LEN],
                    es_net_mode_t mode, uint8_t max_players, uint16_t tick_hz);
int  es_join_room(es_client_t *c, uint32_t room_id, const uint8_t map_hash[ES_MAP_HASH_LEN]);
int  es_join_room_by_code(es_client_t *c, uint16_t room_code, const uint8_t map_hash[ES_MAP_HASH_LEN]);

int  es_watch_by_code(es_client_t *c, uint16_t room_code, const uint8_t map_hash[ES_MAP_HASH_LEN]);
int  es_leave_room(es_client_t *c);
int  es_set_ready(es_client_t *c, int ready);
int  es_set_race(es_client_t *c, es_race_t race);
int  es_update_settings(es_client_t *c, const char *map_name, es_game_speed_t speed, es_match_mode_t match_mode);
int  es_send_chat(es_client_t *c, const char *text);
int  es_start_match(es_client_t *c);

/* Lockstep API (SC2, SC1, Submarine Titans) */
int  es_send_lockstep_turn(es_client_t *c, uint32_t tick, uint32_t state_hash,
                           const void *cmd_data, uint16_t cmd_len);

/* Virtual LAN / Relay API (DK2, Jazz 2, Dark Messiah) */
int  es_send_vlan_frame(es_client_t *c, uint32_t dst_peer_id, uint16_t channel,
                        const void *data, uint16_t data_len);

#ifdef __cplusplus
}
#endif

#endif /* EUTHERSPHERE_H */
