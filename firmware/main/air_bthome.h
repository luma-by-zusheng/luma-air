#pragma once

#include <stdbool.h>
#include <stdint.h>
#include <string.h>
#include "air_event_policy.h"

/* BTHome v2, trigger-based, unencrypted. Fixed button slots preserve identity.
 * https://bthome.io/format/ ; https://bthome.io/events/
 * packet_id is identical for every repetition of one event. */
static inline void air_bthome_packet(uint8_t out[16], uint8_t packet_id,
                                     unsigned key, air_key_gesture_t gesture)
{
    const uint8_t base[16] = {
        2, 0x01, 0x06, 12, 0x16, 0xd2, 0xfc, 0x44,
        0x00, packet_id, 0x3a, 0, 0x3a, 0, 0x3a, 0
    };
    memcpy(out, base, sizeof(base));
    /* BTHome button events: 1 press, 2 double_press, 4 long_press. */
    if (key < 3) out[11 + key * 2] = gesture == AIR_KEY_LONG ? 4 : gesture == AIR_KEY_DOUBLE ? 2 : 1;
}
