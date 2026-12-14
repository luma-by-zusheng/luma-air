#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef struct {
    uint32_t did;
    uint8_t token[16];
    uint8_t siid, piid;
} air_local_target_t;
typedef enum { AIR_LOCAL_TOGGLE, AIR_LOCAL_ON, AIR_LOCAL_OFF, AIR_LOCAL_PROBE } air_local_action_t;
typedef enum { AIR_LOCAL_OK, AIR_LOCAL_UNREACHABLE, AIR_LOCAL_INVALID, AIR_LOCAL_UNCONFIRMED } air_local_result_t;
/* One send and one bounded receive; never retransmits a command. */
typedef size_t (*air_local_exchange_t)(void *, const uint8_t *, size_t, uint8_t *, size_t);
air_local_result_t air_local_run(const air_local_target_t *target, air_local_action_t action,
                                uint32_t request_id, air_local_exchange_t exchange, void *context);
