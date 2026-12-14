#pragma once

#include <stdbool.h>

/* A command may have taken effect even when its acknowledgement is lost.
 * Never resend it: retry only the independent readback. */
#define AIR_OFFLINE_CONFIRM_ATTEMPTS 3u

typedef struct {
    void (*write_once)(void *context);
    bool (*matches)(void *context, unsigned attempt);
    void (*wait)(void *context);
} air_offline_confirm_ops_t;

static inline bool air_offline_apply_and_confirm(const air_offline_confirm_ops_t *ops,
                                                 void *context)
{
    ops->write_once(context);
    for (unsigned attempt = 0; attempt < AIR_OFFLINE_CONFIRM_ATTEMPTS; ++attempt) {
        if (attempt) ops->wait(context);
        if (ops->matches(context, attempt)) return true;
    }
    return false;
}
