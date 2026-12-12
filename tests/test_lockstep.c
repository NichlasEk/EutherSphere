/*
 * EutherSphere Automated PC <-> PS4 Integration Test
 *
 * Tests:
 *   1. PC + PS4 handshake & platform badges
 *   2. SC2 room creation with map SHA-256
 *   3. Map hash mismatch rejection
 *   4. Valid join, ready-up, and room chat
 *   5. 20 deterministic LOCKSTEP ticks (PC <-> PS4 command bundles + matching hashes)
 *   6. Desync detection on tick 20
 *   7. VIRTUAL_LAN broadcast frame PC -> PS4
 */

#define _POSIX_C_SOURCE 200809L

#include "../sdk/c/euthersphere.h"
#include "../adapters/sc2/es_sc2_adapter.h"

#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

static int wait_event(es_client_t *c, es_event_type_t want, es_event_t *out) {
    struct timespec ts = { 0, 5000000 }; /* 5 ms */
    for (int tries = 0; tries < 200; ++tries) {
        int r = es_poll(c, out);
        if (r < 0) return -1;
        if (r == 1 && out->type == want) return 1;
        nanosleep(&ts, NULL);
    }
    return 0;
}

int main(int argc, char **argv) {
    uint16_t port = (argc > 1) ? (uint16_t)atoi(argv[1]) : (uint16_t)ES_DEFAULT_TCP_PORT;
    uint16_t dport = (argc > 2) ? (uint16_t)atoi(argv[2]) : (uint16_t)ES_DEFAULT_DISCOVER_PORT;
    const char *host = "127.0.0.1";

    printf("[test] 0. Testing LAN Auto-Discovery (UDP :%u)...\n", dport);
    es_server_info_t found[4];
    int nfound = es_discover_lan(found, 4, dport, 250);
    assert(nfound >= 1);
    assert(found[0].tcp_port == port);
    host = found[0].host;
    printf("       OK: auto-discovered '%s' at %s:%u (http=%u)\n",
           found[0].server_name, found[0].host, found[0].tcp_port, found[0].http_port);

    es_client_t *pc  = es_client_create();
    es_client_t *ps4 = es_client_create();
    assert(pc && ps4);

    printf("[test] 1. Connecting PC + PS4 peers to %s:%u...\n", host, port);
    assert(es_connect(pc,  host, port, "Raynor_PC",   ES_SC2_GAME_ID, ES_PLATFORM_PC_WIN) == 0);
    assert(es_connect(ps4, host, port, "Kerrigan_PS4", ES_SC2_GAME_ID, ES_PLATFORM_PS4) == 0);

    es_event_t ev;
    assert(wait_event(pc,  ES_EVT_CONNECTED, &ev) == 1);
    uint32_t pc_id = ev.u.connected.peer_id;
    assert(ev.u.connected.capabilities & ES_CAP_WATCH);
    assert(ev.u.connected.capabilities & ES_CAP_TURN_WINDOW);
    assert(wait_event(ps4, ES_EVT_CONNECTED, &ev) == 1);
    uint32_t ps4_id = ev.u.connected.peer_id;
    printf("       OK: PC=peer#%u, PS4=peer#%u\n", pc_id, ps4_id);

    printf("[test] 2. PC creates SC2 LOCKSTEP room with map hash...\n");
    uint8_t map_hash[ES_MAP_HASH_LEN];
    uint8_t bad_hash[ES_MAP_HASH_LEN];
    for (uint32_t i = 0; i < ES_MAP_HASH_LEN; ++i) { map_hash[i] = (uint8_t)(0xA0u + i); bad_hash[i] = 0xFFu; }

    assert(es_create_room(pc, "PS4 vs PC 1v1", ES_SC2_GAME_ID, "LostTemple.SC2Map",
                          map_hash, (es_net_mode_t)(ES_MODE_LOCKSTEP | ES_CREATE_INVITE | ES_CREATE_WATCHABLE), 2, ES_SC2_TICK_HZ) == 0);
    assert(wait_event(pc, ES_EVT_ROOM_STATE, &ev) == 1);
    uint32_t room_id = ev.u.room_state.room_id;
    uint16_t room_code = ev.u.room_state.room_code;
    assert(room_code >= 1000u && room_code <= 9999u);
    printf("       OK: room #%u [CODE %u] '%s' created\n", room_id, room_code, ev.u.room_state.room_name);

    printf("[test] 3. Verifying map SHA-256 mismatch rejection...\n");
    assert(es_list_rooms(ps4) == 0);
    assert(wait_event(ps4, ES_EVT_ROOM_LIST, &ev) == 1 && ev.u.room_list.count == 0);
    assert(es_join_room(ps4, room_id, map_hash) == 0);
    assert(wait_event(ps4, ES_EVT_ERROR, &ev) == 1 && ev.u.error.code == ES_ERR_ROOM_NOT_FOUND);
    assert(es_join_room_by_code(ps4, room_code, bad_hash) == 0);
    assert(wait_event(ps4, ES_EVT_ERROR, &ev) == 1);
    assert(ev.u.error.code == ES_ERR_MAP_HASH_MISMATCH);
    printf("       OK: rejected mismatched map (%s)\n", ev.u.error.message);

    printf("[test] 4. PS4 joins via 4-digit CODE %u + matching map hash + chat...\n", room_code);
    assert(es_join_room_by_code(ps4, room_code, map_hash) == 0);
    assert(wait_event(ps4, ES_EVT_ROOM_STATE, &ev) == 1);
    assert(ev.u.room_state.player_count == 2);
    assert(wait_event(pc, ES_EVT_ROOM_STATE, &ev) == 1);

    es_client_t *observer = es_client_create();
    assert(observer && es_connect(observer, host, port, "Observer", ES_SC2_GAME_ID, ES_PLATFORM_LINUX) == 0);
    assert(wait_event(observer, ES_EVT_CONNECTED, &ev) == 1);
    assert(es_watch_by_code(observer, room_code, map_hash) == 0);
    assert(wait_event(observer, ES_EVT_ROOM_STATE, &ev) && ev.u.room_state.player_count == 2 && ev.u.room_state.has_spectator);
    assert(es_set_ready(observer, 1) == 0 && wait_event(observer, ES_EVT_ERROR, &ev));

    assert(es_start_match(pc) == 0);
    assert(wait_event(pc, ES_EVT_ERROR, &ev) == 1);
    assert(es_set_ready(ps4, 1) == 0);
    assert(wait_event(pc, ES_EVT_ROOM_STATE, &ev) == 1);
    assert(wait_event(ps4, ES_EVT_ROOM_STATE, &ev) == 1);

    assert(es_send_chat(ps4, "GL HF from PS4!") == 0);
    assert(wait_event(pc, ES_EVT_CHAT, &ev) == 1);
    assert(strcmp(ev.u.chat.text, "GL HF from PS4!") == 0);
    assert(wait_event(ps4, ES_EVT_CHAT, &ev) == 1);
    printf("       OK: PC received chat from %s: \"%s\"\n", ev.u.chat.name, ev.u.chat.text);

    printf("[test] 5. Starting match & running 20 deterministic LOCKSTEP ticks...\n");
    assert(es_start_match(pc) == 0);
    assert(wait_event(pc,  ES_EVT_MATCH_STARTED, &ev) == 1);
    uint32_t seed = ev.u.match_started.random_seed;
    assert(wait_event(ps4, ES_EVT_MATCH_STARTED, &ev) == 1);
    assert(ev.u.match_started.random_seed == seed);

    assert(wait_event(observer, ES_EVT_MATCH_STARTED, &ev) && ev.u.match_started.random_seed == seed);
    assert(es_send_lockstep_turn(observer, 0, 0, NULL, 0) == 0);
    assert(wait_event(observer, ES_EVT_ERROR, &ev) && ev.u.error.code == ES_ERR_BAD_PACKET);
    for (uint32_t tick = 0; tick < 20; ++tick) {
        uint8_t pc_cmd[4]  = { 0x01, (uint8_t)tick, 0x10, 0x20 };
        uint8_t ps4_cmd[4] = { 0x02, (uint8_t)tick, 0x30, 0x40 };
        uint32_t state_hash = es_fnv1a_32(&tick, sizeof(tick)) ^ seed;

        /* Fill the PC window before PS4 catches up. Exercise ring reuse
         * and the final short batch without submitting turn 20 early. */
        if (tick % ES_TURN_WINDOW == 0) {
            for (uint32_t t = tick; t < tick + ES_TURN_WINDOW && t < 20; ++t) {
                uint8_t cmd[4] = { 0x01, (uint8_t)t, 0x10, 0x20 };
                uint32_t hash = es_fnv1a_32(&t, sizeof(t)) ^ seed;
                assert(es_send_lockstep_turn(pc, t, hash, cmd, sizeof(cmd)) == 0);
            }
        }
        assert(es_send_lockstep_turn(ps4, tick, state_hash, ps4_cmd, sizeof(ps4_cmd)) == 0);

        es_event_t b_pc, b_ps4;
        assert(wait_event(pc,  ES_EVT_LOCKSTEP_BUNDLE, &b_pc) == 1);
        assert(wait_event(ps4, ES_EVT_LOCKSTEP_BUNDLE, &b_ps4) == 1);
        if (tick < 10) {
            assert(wait_event(observer, ES_EVT_LOCKSTEP_BUNDLE, &ev) && ev.u.bundle.tick == tick);
            assert(ev.u.bundle.player_count == 2);
            assert(!memcmp(ev.u.bundle.entries[0].cmd, pc_cmd, 4));
            assert(!memcmp(ev.u.bundle.entries[1].cmd, ps4_cmd, 4));
            if (tick == 9) es_client_destroy(observer);
        }
        assert(b_pc.u.bundle.tick == tick && b_ps4.u.bundle.tick == tick);
        assert(b_pc.u.bundle.player_count == 2 && b_ps4.u.bundle.player_count == 2);
        assert((b_pc.u.bundle.flags & ES_BUNDLE_FLAG_DESYNC) == 0);
        assert(memcmp(b_pc.u.bundle.entries[1].cmd, ps4_cmd, 4) == 0);
        assert(memcmp(b_ps4.u.bundle.entries[0].cmd, pc_cmd, 4) == 0);
    }
    printf("       OK: 20/20 lockstep ticks synced cleanly (seed=0x%08x)\n", seed);

    printf("[test] 6. Testing desync detection on tick 20...\n");
    assert(es_send_lockstep_turn(pc,  20, 0x11111111u, NULL, 0) == 0);
    assert(es_send_lockstep_turn(ps4, 20, 0xDEADBEEFu, NULL, 0) == 0);
    assert(wait_event(pc,  ES_EVT_DESYNC, &ev) == 1);
    assert(ev.u.desync.tick == 20 && ev.u.desync.bad_hash == 0xDEADBEEFu);
    assert(wait_event(ps4, ES_EVT_DESYNC, &ev) == 1);
    printf("       OK: desync detected on tick %u (bad peer#%u)\n",
           ev.u.desync.tick, ev.u.desync.bad_peer_id);

    printf("[test] 7. Testing VIRTUAL_LAN room & broadcast frame (e.g. DK2 / Jazz 2)...\n");
    assert(es_create_room(pc, "DK2 LAN Party", "dk2", "SkybirdTrill", NULL,
                          ES_MODE_VIRTUAL_LAN, 4, 20) == 0);
    assert(wait_event(pc, ES_EVT_ROOM_STATE, &ev) == 1);
    uint32_t vlan_room = ev.u.room_state.room_id;

    assert(es_join_room(ps4, vlan_room, NULL) == 0);
    assert(wait_event(ps4, ES_EVT_ROOM_STATE, &ev) == 1);
    assert(wait_event(pc,  ES_EVT_ROOM_STATE, &ev) == 1);

    const char *lan_pkt = "DIRECTPLAY_DISCOVER_V1";
    assert(es_send_vlan_frame(pc, 0u, 7575u, lan_pkt, (uint16_t)strlen(lan_pkt)) == 0);
    assert(wait_event(ps4, ES_EVT_VLAN_FRAME, &ev) == 1);
    assert(ev.u.vlan.src_peer_id == pc_id && ev.u.vlan.channel == 7575u);
    assert(memcmp(ev.u.vlan.data, lan_pkt, strlen(lan_pkt)) == 0);
    printf("       OK: PS4 received VLAN broadcast on channel %u from PC\n", ev.u.vlan.channel);

    printf("[test] 8. Rematch listings require the same session-specific game ID...\n");
    assert(es_create_room(pc, "Next", "rematch-42", "Map", NULL,
                          (es_net_mode_t)(ES_MODE_LOCKSTEP | ES_CREATE_INVITE | ES_CREATE_REMATCH), 2, 16) == 0);
    assert(wait_event(pc, ES_EVT_ROOM_STATE, &ev) == 1);
    uint32_t next = ev.u.room_state.room_id;
    assert(es_list_rooms(ps4) == 0 && wait_event(ps4, ES_EVT_ROOM_LIST, &ev));
    for (unsigned i = 0; i < ev.u.room_list.count; ++i) assert(ev.u.room_list.rooms[i].room_id != next);
    assert(es_connect(ps4, host, port, "Guest", "rematch-42", ES_PLATFORM_PS4) == 0);
    assert(wait_event(ps4, ES_EVT_CONNECTED, &ev) && (ev.u.connected.capabilities & ES_CAP_REMATCH));
    assert(es_list_rooms(ps4) == 0 && wait_event(ps4, ES_EVT_ROOM_LIST, &ev));
    uint16_t code = 0;
    for (unsigned i = 0; i < ev.u.room_list.count; ++i)
        if (ev.u.room_list.rooms[i].room_id == next) code = ev.u.room_list.rooms[i].room_code;
    assert(code && es_join_room_by_code(ps4, code, NULL) == 0);
    assert(wait_event(ps4, ES_EVT_ROOM_STATE, &ev) && ev.u.room_state.player_count == 2);
    es_client_destroy(pc);
    es_client_destroy(ps4);
    printf("\n=== ALL 8 EUTHERSPHERE PC <-> PS4 TESTS PASSED! ===\n");
    return 0;
}
