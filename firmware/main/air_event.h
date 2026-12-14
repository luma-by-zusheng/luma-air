#pragma once
#include "air_event_policy.h"
#include <time.h>
typedef struct {
    uint32_t created_ms;
    uint32_t lock_epoch;
    int64_t expires_at;
    char id[18];
} air_event_t;
void air_event_init(void);
void air_event_quiesce(void);
bool air_event_accepting(void);
air_event_t air_event_new(void);
bool air_event_current(const air_event_t *event);
