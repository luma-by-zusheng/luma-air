#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define AIR_BATT_MQTT_SENSOR_COUNT 3u
#define AIR_BATT_MQTT_MIN_MS 60000u
#define AIR_BATT_MQTT_HEARTBEAT_MS 900000u

typedef struct { int percent, mv; uint8_t state; } air_batt_mqtt_sample_t;
typedef struct {
    uint64_t sent_ms;
    int percent;
    uint8_t state;
    bool sent;
} air_batt_mqtt_report_t;

bool air_batt_mqtt_due(const air_batt_mqtt_report_t *last, air_batt_mqtt_sample_t sample,
                       uint64_t now_ms, bool force);
void air_batt_mqtt_sent(air_batt_mqtt_report_t *last, air_batt_mqtt_sample_t sample,
                        uint64_t now_ms);
int air_batt_mqtt_payload(air_batt_mqtt_sample_t sample, char *out, size_t capacity);
int air_batt_mqtt_discovery(unsigned sensor, const char *id, const char *version,
                            char *topic, size_t topic_capacity, char *out, size_t capacity);
