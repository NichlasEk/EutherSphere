#ifndef ES_SC2_ADAPTER_H
#define ES_SC2_ADAPTER_H

#include "../../sdk/c/euthersphere.h"

#ifdef __cplusplus
extern "C" {
#endif

#define ES_SC2_GAME_ID      "sc2-wol"
#define ES_SC2_TICK_HZ      16u

typedef struct {
    es_client_t *client;
    uint32_t     room_id;
    uint32_t     match_seed;
    uint32_t     current_tick;
    uint8_t      local_slot;
    uint8_t      in_match;
} es_sc2_session_t;

/* Called once per frame from SC2's EventDispatcher::Pump hook (0x00bc3130).
 * Drains EutherSphere events, updates lobby state, and delivers lockstep bundles. */
static inline int es_sc2_pump(es_sc2_session_t *s, es_event_t *evt_out) {
    if (!s || !s->client || !es_is_connected(s->client)) return 0;
    int r = es_poll(s->client, evt_out);
    if (r == 1) {
        if (evt_out->type == ES_EVT_MATCH_STARTED) {
            s->room_id      = evt_out->u.match_started.room_id;
            s->match_seed   = evt_out->u.match_started.random_seed;
            s->current_tick = 0;
            s->in_match     = 1;
        } else if (evt_out->type == ES_EVT_LOCKSTEP_BUNDLE) {
            s->current_tick = evt_out->u.bundle.tick + 1u;
        }
    }
    return r;
}

#ifdef __cplusplus
}
#endif

#endif /* ES_SC2_ADAPTER_H */
