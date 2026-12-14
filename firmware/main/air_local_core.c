#include "air_local_core.h"
#include "miio/luma_miio.h"
#include "cJSON.h"
#include <string.h>

static bool number_is(const cJSON *value, uint32_t expected)
{
    return cJSON_IsNumber(value) && value->valuedouble == (double)expected;
}

static bool command(const air_local_target_t *t, uint32_t stamp, uint32_t id,
                    bool write, bool desired, bool *state,
                    air_local_exchange_t exchange, void *context)
{
    char json[256];
    uint8_t packet[320], reply[512];
    size_t size;
    luma_miio_prop_ref_t ref = {t->siid, t->piid};
    luma_miio_prop_value_t prop = {t->siid, t->piid, LUMA_MIIO_VALUE_BOOL, desired};
    bool built = write ? luma_miio_build_set_properties(id, &prop, 1, json, sizeof(json))
                       : luma_miio_build_get_properties(id, &ref, 1, json, sizeof(json));
    if (!built || !luma_miio_command_packet_build(t->did, stamp, t->token, json,
                                                packet, sizeof(packet), &size)) return false;
    size_t received = exchange(context, packet, size, reply, sizeof(reply));
    luma_miio_header_t header;
    const uint8_t *payload;
    size_t payload_size, plain_size;
    if (!luma_miio_packet_parse(reply, received, &header, &payload, &payload_size) ||
        header.device_id != t->did || payload_size == 0 ||
        !luma_miio_packet_verify_checksum(reply, received, t->token) ||
        !luma_miio_payload_decrypt(payload, payload_size, t->token,
                                   reply, sizeof(reply), &plain_size)) return false;
    cJSON *root = cJSON_ParseWithLength((char *)reply, plain_size + 1);
    cJSON *result = cJSON_GetObjectItemCaseSensitive(root, "result");
    cJSON *item = cJSON_GetArrayItem(result, 0);
    cJSON *value = cJSON_GetObjectItemCaseSensitive(item, "value");
    bool valid = number_is(cJSON_GetObjectItemCaseSensitive(root, "id"), id) &&
        !cJSON_GetObjectItemCaseSensitive(root, "error") &&
        cJSON_IsArray(result) && cJSON_GetArraySize(result) == 1 &&
        number_is(cJSON_GetObjectItemCaseSensitive(item, "siid"), t->siid) &&
        number_is(cJSON_GetObjectItemCaseSensitive(item, "piid"), t->piid) &&
        number_is(cJSON_GetObjectItemCaseSensitive(item, "code"), 0) &&
        (write || cJSON_IsBool(value));
    if (valid && !write) *state = cJSON_IsTrue(value);
    cJSON_Delete(root);
    return valid;
}

air_local_result_t air_local_run(const air_local_target_t *t, air_local_action_t action,
                                uint32_t id, air_local_exchange_t exchange, void *context)
{
    if (!t || !exchange || !t->did || !t->siid || !t->piid || (unsigned)action > AIR_LOCAL_PROBE ||
        id == 0 || id > 0x7ffffffcu) return AIR_LOCAL_INVALID;
    uint8_t hello[32], reply[512];
    luma_miio_hello_request_build(hello);
    size_t size = exchange(context, hello, sizeof(hello), reply, sizeof(reply));
    luma_miio_header_t header;
    const uint8_t *payload;
    size_t payload_size;
    if (!size) return AIR_LOCAL_UNREACHABLE;
    if (size != 32 || !luma_miio_packet_parse(reply, size, &header, &payload, &payload_size) ||
        header.device_id != t->did) return AIR_LOCAL_INVALID;
    bool current = false;
    if (!command(t, header.stamp, id, false, false, &current, exchange, context))
        return AIR_LOCAL_INVALID;
    if (action == AIR_LOCAL_PROBE) return AIR_LOCAL_OK;
    bool desired = action == AIR_LOCAL_TOGGLE ? !current : action == AIR_LOCAL_ON;
    if (current == desired) return AIR_LOCAL_OK;
    /* A lost set acknowledgement is not permission to toggle again. Read back
     * once even if the set reply was lost; never resend or use a cloud fallback. */
    (void)command(t, header.stamp, id + 1, true, desired, &current, exchange, context);
    if (command(t, header.stamp, id + 2, false, false, &current, exchange, context) &&
        current == desired) return AIR_LOCAL_OK;
    return AIR_LOCAL_UNCONFIRMED;
}
