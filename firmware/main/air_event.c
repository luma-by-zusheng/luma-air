#include "air_event.h"
#include "air_lock.h"
#include <stdio.h>
#include <stdatomic.h>
#include "esp_random.h"
#include "esp_timer.h"
static uint32_t s_boot;
static atomic_uint s_sequence;
static atomic_bool s_quiescing;
void air_event_init(void) { s_boot = esp_random(); }
void air_event_quiesce(void) { atomic_store(&s_quiescing, true); }
bool air_event_accepting(void) { return !atomic_load(&s_quiescing); }
air_event_t air_event_new(void)
{
    time_t now = time(NULL);
    air_event_t event = {.created_ms = (uint32_t)(esp_timer_get_time() / 1000),
        .lock_epoch = air_lock_epoch(),
        .expires_at = now >= 1704067200 ? (int64_t)now + AIR_EVENT_TTL_MS / 1000 : 0};
    snprintf(event.id, sizeof(event.id), "%08lx-%08lx", (unsigned long)s_boot,
        (unsigned long)(atomic_fetch_add(&s_sequence, 1) + 1));
    return event;
}
bool air_event_current(const air_event_t *event)
{
    return air_event_accepting() && !air_lock_active() && event->lock_epoch == air_lock_epoch() &&
        air_event_fresh(event->created_ms, (uint32_t)(esp_timer_get_time() / 1000));
}
