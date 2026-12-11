/*
 * EutherSphere PC Companion Peer (Lockstep Live Test Client)
 * Joins an open sc2-wol room, marks READY, and exchanges lockstep turns
 * in real time with a physical PS4 (or another PC) over EutherSphere.
 */
#define _POSIX_C_SOURCE 200809L
#include "euthersphere.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

int main(int argc, char **argv) {
    const char *host = (argc > 1) ? argv[1] : "127.0.0.1";
    const char *name = (argc > 2) ? argv[2] : "Raynor_PC";

    es_client_t *c = es_client_create();
    if (!c) return 1;

    if (es_connect(c, host, ES_DEFAULT_TCP_PORT, name, "sc2-wol", ES_PLATFORM_LINUX) != 0) {
        fprintf(stderr, "[pc-companion] Failed to connect to %s:%u\n", host, ES_DEFAULT_TCP_PORT);
        es_client_destroy(c);
        return 1;
    }
    fprintf(stderr, "[pc-companion] Connecting to %s as '%s'...\n", host, name);

    uint32_t room_id = 0;
    uint32_t next_tick = 0;
    uint32_t last_bundle_tick = 0;
    int poll_cnt = 0;

    for (;;) {
        es_event_t ev;
        int r;
        while ((r = es_poll(c, &ev)) > 0) {
            switch (ev.type) {
            case ES_EVT_CONNECTED:
                fprintf(stderr, "[pc-companion] ONLINE peer=#%u — listing rooms...\n", ev.u.connected.peer_id);
                es_list_rooms(c);
                break;

            case ES_EVT_ROOM_LIST:
                if (room_id == 0) {
                    for (uint16_t i = 0; i < ev.u.room_list.count; ++i) {
                        if (strcmp(ev.u.room_list.rooms[i].game_id, "sc2-wol") == 0 &&
                            ev.u.room_list.rooms[i].player_count < ev.u.room_list.rooms[i].max_players) {
                            uint8_t zero_hash[ES_MAP_HASH_LEN] = {0};
                            fprintf(stderr, "[pc-companion] Joining room #%u [CODE %u] '%s'\n",
                                    ev.u.room_list.rooms[i].room_id,
                                    ev.u.room_list.rooms[i].room_code,
                                    ev.u.room_list.rooms[i].room_name);
                            es_join_room(c, ev.u.room_list.rooms[i].room_id, zero_hash);
                            break;
                        }
                    }
                }
                break;

            case ES_EVT_ROOM_STATE: {
                int newly_joined = (room_id == 0);
                room_id = ev.u.room_state.room_id;
                fprintf(stderr, "[pc-companion] Room #%u [CODE %u] map='%s' (%u/%u) in_match=%u\n",
                        room_id, ev.u.room_state.room_code, ev.u.room_state.map_name,
                        ev.u.room_state.player_count, ev.u.room_state.max_players,
                        ev.u.room_state.in_match);
                if (newly_joined) es_set_ready(c, 1);
                break;
            }

            case ES_EVT_MATCH_STARTED:
                next_tick = 0;
                last_bundle_tick = 0;
                fprintf(stderr, "[pc-companion] MATCH STARTED! seed=0x%08x — sending lockstep tick 0...\n",
                        ev.u.match_started.random_seed);
                /* Pre-seed tick 0 so PS4 never stalls on the first barrier */
                es_send_lockstep_turn(c, next_tick++, 0u, NULL, 0u);
                break;

            case ES_EVT_LOCKSTEP_BUNDLE: {
                uint32_t t = ev.u.bundle.tick;
                last_bundle_tick = t;
                size_t total_cmd_bytes = 0;
                for (uint16_t i = 0; i < ev.u.bundle.player_count; ++i) {
                    total_cmd_bytes += ev.u.bundle.entries[i].cmd_len;
                }
                if (t <= 5 || (t % 20) == 0 || total_cmd_bytes > 0) {
                    fprintf(stderr, "[pc-companion] LOCKSTEP BUNDLE tick=%u entries=%u cmd_bytes=%zu\n",
                            t, ev.u.bundle.player_count, total_cmd_bytes);
                    if (total_cmd_bytes > 0) {
                        for (uint16_t i = 0; i < ev.u.bundle.player_count; ++i) {
                            if (ev.u.bundle.entries[i].cmd_len > 0) {
                                fprintf(stderr, "  -> peer #%u sent %u B SC2 CNetMessage:",
                                        ev.u.bundle.entries[i].peer_id,
                                        ev.u.bundle.entries[i].cmd_len);
                                uint16_t show = ev.u.bundle.entries[i].cmd_len > 24 ? 24 : ev.u.bundle.entries[i].cmd_len;
                                for (uint16_t b = 0; b < show; ++b)
                                    fprintf(stderr, " %02x", ev.u.bundle.entries[i].cmd[b]);
                                fprintf(stderr, "\n");
                            }
                        }
                    }
                }
                /* Immediately commit the next tick so PS4 runs at full speed! */
                while (next_tick <= last_bundle_tick + 1u) {
                    es_send_lockstep_turn(c, next_tick++, 0u, NULL, 0u);
                }
                break;
            }

            case ES_EVT_DISCONNECTED:
                fprintf(stderr, "[pc-companion] Disconnected\n");
                es_client_destroy(c);
                return 0;

            default:
                break;
            }
        }
        if (r < 0) break;

        /* Re-scan rooms every 2s if PS4 hasn't created one yet */
        if (room_id == 0 && (++poll_cnt % 200) == 0) {
            es_list_rooms(c);
        }
        struct timespec ts = { 0, 10000000L };
        nanosleep(&ts, NULL);
    }

    es_client_destroy(c);
    return 0;
}
