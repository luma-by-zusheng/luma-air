#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>

/* Small action maps are common; larger backup documents may grow up to the
 * existing 16 KiB limit without reserving that much contiguous RAM up front. */
#define GATEWAY_LAN_BODY_INITIAL 1024u
#define GATEWAY_LAN_BODY_MAX (16u * 1024u)

typedef struct {
    char *text;
    size_t size, capacity;
    bool failed;
} gateway_lan_buffer_t;

static inline bool gateway_lan_buffer_init(gateway_lan_buffer_t *buffer)
{
    memset(buffer, 0, sizeof(*buffer));
    buffer->text = malloc(GATEWAY_LAN_BODY_INITIAL);
    if (!buffer->text) return false;
    buffer->text[0] = '\0';
    buffer->capacity = GATEWAY_LAN_BODY_INITIAL;
    return true;
}

static inline bool gateway_lan_buffer_append(gateway_lan_buffer_t *buffer,
                                              const void *data, size_t length)
{
    if (buffer->failed || !buffer->text || length > GATEWAY_LAN_BODY_MAX - 1u - buffer->size) {
        buffer->failed = true;
        return false;
    }
    size_t required = buffer->size + length + 1u;
    if (required > buffer->capacity) {
        size_t capacity = buffer->capacity;
        while (capacity < required) capacity *= 2u;
        if (capacity > GATEWAY_LAN_BODY_MAX) capacity = GATEWAY_LAN_BODY_MAX;
        char *grown = realloc(buffer->text, capacity);
        if (!grown) { buffer->failed = true; return false; }
        buffer->text = grown;
        buffer->capacity = capacity;
    }
    if (length) memcpy(buffer->text + buffer->size, data, length);
    buffer->size += length;
    buffer->text[buffer->size] = '\0';
    return true;
}
