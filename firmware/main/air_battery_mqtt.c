#include "air_battery_mqtt.h"

#include <stdio.h>

bool air_batt_mqtt_due(const air_batt_mqtt_report_t *last, air_batt_mqtt_sample_t sample,
                       uint64_t now_ms, bool force)
{
    if (force || !last->sent) return true;
    uint64_t elapsed = now_ms - last->sent_ms;
    if (elapsed < AIR_BATT_MQTT_MIN_MS) return false;
    return elapsed >= AIR_BATT_MQTT_HEARTBEAT_MS ||
           sample.percent != last->percent || sample.state != last->state;
}

void air_batt_mqtt_sent(air_batt_mqtt_report_t *last, air_batt_mqtt_sample_t sample,
                        uint64_t now_ms)
{
    *last = (air_batt_mqtt_report_t){now_ms, sample.percent, sample.state, true};
}

int air_batt_mqtt_payload(air_batt_mqtt_sample_t sample, char *out, size_t capacity)
{
    char percent[12] = "null", mv[12] = "null";
    if (sample.percent >= 0 && sample.percent <= 100)
        snprintf(percent, sizeof(percent), "%d", sample.percent);
    if (sample.mv >= 0) snprintf(mv, sizeof(mv), "%d", sample.mv);
    static const char *const states[] = {"null", "\"discharging\"", "\"charging\"", "\"full\"", "\"fault\""};
    const char *state = sample.state < sizeof(states) / sizeof(states[0]) ? states[sample.state] : "null";
    int size = snprintf(out, capacity,
        "{\"battery_percent\":%s,\"battery_mv\":%s,\"battery_state\":%s}", percent, mv, state);
    return size > 0 && (size_t)size < capacity ? size : -1;
}

int air_batt_mqtt_discovery(unsigned sensor, const char *id, const char *version,
                            char *topic, size_t topic_capacity, char *out, size_t capacity)
{
    static const struct { const char *key, *name, *extra; } sensors[] = {
        {"battery_percent", "电量", "\"device_class\":\"battery\",\"unit_of_measurement\":\"%\",\"state_class\":\"measurement\","},
        {"battery_mv", "电池电压", "\"device_class\":\"voltage\",\"unit_of_measurement\":\"mV\",\"state_class\":\"measurement\","},
        {"battery_state", "充电状态", "\"device_class\":\"enum\",\"options\":[\"discharging\",\"charging\",\"full\",\"fault\"],"},
    };
    if (sensor >= AIR_BATT_MQTT_SENSOR_COUNT) return -1;
    int size = snprintf(topic, topic_capacity, "homeassistant/sensor/luma_air_%s_%s/config", id, sensors[sensor].key);
    if (size <= 0 || (size_t)size >= topic_capacity) return -1;
    size = snprintf(out, capacity,
        "{\"name\":\"%s\",\"unique_id\":\"luma_air_%s_%s\",\"state_topic\":\"luma/air/%s/telemetry\","
        "\"value_template\":\"{{ value_json.%s }}\",%s\"entity_category\":\"diagnostic\","
        "\"availability_topic\":\"luma/air/%s/availability\","
        "\"device\":{\"identifiers\":[\"luma_air_%s\"],\"name\":\"Luma Air %s\","
        "\"manufacturer\":\"Luma\",\"model\":\"Luma Air\",\"sw_version\":\"%s\"}}",
        sensors[sensor].name, id, sensors[sensor].key, id, sensors[sensor].key,
        sensors[sensor].extra, id, id, id, version);
    return size > 0 && (size_t)size < capacity ? size : -1;
}
