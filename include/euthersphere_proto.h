#ifndef EUTHERSPHERE_PROTO_H
#define EUTHERSPHERE_PROTO_H

#include <stdint.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/* WELCOME +10 advertises support for the high bit of CREATE_ROOM mode. */
#define ES_CAP_INVITE 1u
#define ES_CAP_WATCH 2u
#define ES_CAP_REMATCH 4u
#define ES_CAP_TURN_WINDOW 8u
#define ES_TURN_WINDOW 8u
#define ES_CREATE_REMATCH 0x20u
#define ES_CREATE_WATCHABLE 0x40u
#define ES_CREATE_INVITE 0x80u
#define ES_MAGIC                0x53455545u /* "EUES" */
#define ES_PROTO_VERSION        1u
#define ES_DEFAULT_TCP_PORT     24800u
#define ES_DEFAULT_UDP_PORT     24801u
#define ES_DEFAULT_DISCOVER_PORT 24802u
#define ES_DEFAULT_HTTP_PORT    24880u

#define ES_DISCOVER_MAGIC_REQ   0x51534555u /* "UESQ" */
#define ES_DISCOVER_MAGIC_RSP   0x52534555u /* "UESR" */

#define ES_MAX_PAYLOAD          8192u
#define ES_MAX_NAME             32u
#define ES_MAX_GAME_ID          32u
#define ES_MAX_MAP_NAME         64u
#define ES_MAP_HASH_LEN         32u
#define ES_MAX_CHAT_TEXT        160u
#define ES_MAX_ROOM_PLAYERS     8u
#define ES_MAX_ROOMS            32u
#define ES_MAX_PEERS            64u

typedef enum {
    ES_PLATFORM_UNKNOWN = 0,
    ES_PLATFORM_PC_WIN  = 1,
    ES_PLATFORM_PS4     = 2,
    ES_PLATFORM_LINUX   = 3,
    ES_PLATFORM_MACOS   = 4
} es_platform_t;

typedef enum {
    ES_MODE_LOCKSTEP    = 1,
    ES_MODE_VIRTUAL_LAN = 2,
    ES_MODE_RELAY       = 3
} es_net_mode_t;

typedef enum {
    ES_MSG_HELLO           = 0x0001,
    ES_MSG_WELCOME         = 0x0002,
    ES_MSG_PING            = 0x0003,
    ES_MSG_PONG            = 0x0004,
    ES_MSG_ERROR           = 0x0005,

    ES_MSG_LIST_ROOMS      = 0x0010,
    ES_MSG_ROOM_LIST       = 0x0011,
    ES_MSG_CREATE_ROOM     = 0x0012,
    ES_MSG_JOIN_ROOM       = 0x0013,
    ES_MSG_LEAVE_ROOM      = 0x0014,
    ES_MSG_ROOM_STATE      = 0x0015,
    ES_MSG_SET_READY       = 0x0016,
    ES_MSG_CHAT            = 0x0017,
    ES_MSG_START_MATCH     = 0x0018,
    ES_MSG_MATCH_STARTED   = 0x0019,
    ES_MSG_JOIN_BY_CODE    = 0x001A,
    ES_MSG_UPDATE_SETTINGS = 0x001B,
    ES_MSG_SET_RACE        = 0x001C,
    ES_MSG_WATCH_BY_CODE   = 0x001D,

    ES_MSG_LOCKSTEP_TURN   = 0x0020,
    ES_MSG_LOCKSTEP_BUNDLE = 0x0021,
    ES_MSG_DESYNC          = 0x0022,

    ES_MSG_VLAN_FRAME      = 0x0030
} es_msg_type_t;

typedef enum {
    ES_ERR_OK              = 0,
    ES_ERR_BAD_PACKET      = 1,
    ES_ERR_ROOM_NOT_FOUND  = 2,
    ES_ERR_ROOM_FULL       = 3,
    ES_ERR_MAP_HASH_MISMATCH = 4,
    ES_ERR_NOT_HOST        = 5,
    ES_ERR_NOT_IN_ROOM     = 6,
    ES_ERR_ALREADY_STARTED = 7,
    ES_ERR_SERVER_FULL     = 8
} es_err_code_t;

#define ES_BUNDLE_FLAG_DESYNC   0x0001u

/* 12-byte wire header */
#define ES_HEADER_SIZE          12u

/* Little-endian helpers (alignment-safe, strict C99) */
static inline void es_put_u16(uint8_t *p, uint16_t v) {
    p[0] = (uint8_t)(v & 0xFFu);
    p[1] = (uint8_t)((v >> 8) & 0xFFu);
}

static inline void es_put_u32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)(v & 0xFFu);
    p[1] = (uint8_t)((v >> 8) & 0xFFu);
    p[2] = (uint8_t)((v >> 16) & 0xFFu);
    p[3] = (uint8_t)((v >> 24) & 0xFFu);
}

static inline void es_put_u64(uint8_t *p, uint64_t v) {
    es_put_u32(p, (uint32_t)(v & 0xFFFFFFFFu));
    es_put_u32(p + 4, (uint32_t)(v >> 32));
}

static inline uint16_t es_get_u16(const uint8_t *p) {
    return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}

static inline uint32_t es_get_u32(const uint8_t *p) {
    return (uint32_t)p[0] |
           ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) |
           ((uint32_t)p[3] << 24);
}

static inline uint64_t es_get_u64(const uint8_t *p) {
    return (uint64_t)es_get_u32(p) | ((uint64_t)es_get_u32(p + 4) << 32);
}

static inline void es_write_header(uint8_t hdr[ES_HEADER_SIZE], uint16_t type, uint32_t len) {
    es_put_u32(hdr + 0, ES_MAGIC);
    es_put_u16(hdr + 4, (uint16_t)ES_PROTO_VERSION);
    es_put_u16(hdr + 6, type);
    es_put_u32(hdr + 8, len);
}

static inline uint32_t es_fnv1a_32(const void *data, size_t len) {
    const uint8_t *b = (const uint8_t *)data;
    uint32_t h = 2166136261u;
    for (size_t i = 0; i < len; ++i) {
        h ^= b[i];
        h *= 16777619u;
    }
    return h;
}

static inline const char *es_platform_name(uint8_t p) {
    switch (p) {
        case ES_PLATFORM_PC_WIN: return "PC";
        case ES_PLATFORM_PS4:    return "PS4";
        case ES_PLATFORM_LINUX:  return "Linux";
        case ES_PLATFORM_MACOS:  return "macOS";
        default:                 return "Unknown";
    }
}

static inline const char *es_mode_name(uint8_t m) {
    switch (m) {
        case ES_MODE_LOCKSTEP:    return "LOCKSTEP";
        case ES_MODE_VIRTUAL_LAN: return "VIRTUAL_LAN";
        case ES_MODE_RELAY:       return "RELAY";
        default:                  return "UNKNOWN";
    }
}

typedef enum {
    ES_RACE_TERRAN  = 0,
    ES_RACE_PROTOSS = 1,
    ES_RACE_ZERG    = 2,
    ES_RACE_RANDOM  = 3
} es_race_t;

typedef enum {
    ES_SPEED_NORMAL = 0,
    ES_SPEED_FAST   = 1,
    ES_SPEED_FASTER = 2
} es_game_speed_t;

typedef enum {
    ES_MATCH_COOP_MIRROR = 0,
    ES_MATCH_1V1_MELEE   = 1,
    ES_MATCH_2V2_MELEE   = 2
} es_match_mode_t;

static inline const char *es_race_name(uint8_t r) {
    switch (r) {
        case ES_RACE_TERRAN:  return "TERRAN";
        case ES_RACE_PROTOSS: return "PROTOSS";
        case ES_RACE_ZERG:    return "ZERG";
        case ES_RACE_RANDOM:  return "RANDOM";
        default:              return "TERRAN";
    }
}

static inline const char *es_speed_name(uint8_t s) {
    switch (s) {
        case ES_SPEED_NORMAL: return "NORMAL";
        case ES_SPEED_FAST:   return "FAST";
        case ES_SPEED_FASTER: return "FASTER";
        default:              return "NORMAL";
    }
}

/* Public info structs (host-side representation) */
typedef struct {
    uint32_t peer_id;
    uint8_t  platform;
    uint8_t  slot;
    uint8_t  ready;
    uint8_t  is_host;
    uint8_t  race;
    char     name[ES_MAX_NAME];
} es_player_slot_t;

typedef struct {
    uint32_t room_id;
    uint32_t host_peer_id;
    uint8_t  mode;
    uint8_t  max_players;
    uint8_t  player_count;
    uint8_t  in_match;
    uint8_t  has_spectator;
    uint16_t tick_hz;
    uint16_t room_code; /* 4-digit cross-play join code (1000..9999) */
    uint8_t  game_speed;
    uint8_t  match_mode;
    char     room_name[ES_MAX_NAME];
    char     game_id[ES_MAX_GAME_ID];
    char     map_name[ES_MAX_MAP_NAME];
    uint8_t  map_hash[ES_MAP_HASH_LEN];
    es_player_slot_t players[ES_MAX_ROOM_PLAYERS];
} es_room_info_t;

typedef struct {
    char     host[48];
    char     server_name[ES_MAX_NAME];
    uint16_t tcp_port;
    uint16_t udp_port;
    uint16_t http_port;
    uint16_t peers_online;
    uint16_t rooms_active;
} es_server_info_t;

/* UDP header is 24 bytes */
#define ES_UDP_HEADER_SIZE      24u

#ifdef __cplusplus
}
#endif

#endif /* EUTHERSPHERE_PROTO_H */
