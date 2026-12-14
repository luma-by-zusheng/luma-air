#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

/* Room for the fixed part of the template plus AIR_HA_LAN_MAX device IDs:
 * head + 16 * ",'4294967295'" + body. */
#define AIR_HA_LAN_TEMPLATE_CAP 1024

/* Jinja template that maps discovered miIO device IDs to the names their owners
 * gave them in Home Assistant's device registry. device_name() returns
 * "name_by_user or name", i.e. exactly the remark shown on the HA device page;
 * the entity's own friendly name carries a suffix ("客厅-冰箱夜灯  灯") so it only
 * serves as a fallback.
 *
 * A device is matched on the integer tokens its entities carry rather than on a
 * substring: the Xiaomi Home integration puts the ID in the registry identifier
 * ("cn_<did>") and in every entity ID, so token extraction finds the device even
 * when the two disagree, and cannot match a longer ID that merely contains this
 * one. The template emits at most one entry per device and clips names, so the
 * response stays bounded whatever the household looks like. */
static inline bool air_ha_lan_template(char *out, size_t capacity,
                                       const uint32_t *dids, size_t count)
{
    static const char head[] = "{% set dids = [";
    static const char body[] =
        "] %}{% set n = namespace(seen=[], c=0) %}"
        "[{% for s in states %}"
        "{% set ids = device_attr(s.entity_id,'identifiers') %}"
        "{% set conns = device_attr(s.entity_id,'connections') %}"
        "{% set nums = (s.entity_id ~ ' ' ~ (ids if ids else '') ~ ' ' ~ (conns if conns else ''))"
        " | regex_findall('[0-9]{6,}') %}"
        "{% set hits = dids | select('in', nums) | reject('in', n.seen) | list %}"
        "{% if hits %}{% set n.seen = n.seen + [hits[0]] %}{% if n.c %},{% endif %}"
        "{% set n.c = n.c + 1 %}"
        "{\"did\":{{ hits[0] }},\"name\":{{ (device_name(s.entity_id) | default(s.name, true))[:32] | to_json }}}"
        "{% endif %}{% endfor %}]";
    if (!out || !capacity || (count && !dids)) return false;
    int written = snprintf(out, capacity, "%s", head);
    if (written < 0 || (size_t)written >= capacity) return false;
    size_t used = (size_t)written;
    for (size_t i = 0; i < count; ++i) {
        written = snprintf(out + used, capacity - used, "%s'%u'", i ? "," : "", (unsigned)dids[i]);
        if (written < 0 || (size_t)written >= capacity - used) return false;
        used += (size_t)written;
    }
    written = snprintf(out + used, capacity - used, "%s", body);
    return written >= 0 && (size_t)written < capacity - used;
}
