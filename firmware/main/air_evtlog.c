#include "air_evtlog.h"

#include <limits.h>
#include <stdatomic.h>
#include <stddef.h>
#include <stdio.h>
#include <string.h>
#include <time.h>

#include "air_battery.h"
#include "driver/usb_serial_jtag.h"
#include "esp_attr.h"
#include "esp_core_dump.h"
#include "esp_log.h"
#include "esp_partition.h"
#include "esp_rom_crc.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"

static const char *TAG = "air_evtlog";

#define AIR_EVT_SECTOR_SIZE      4096u
#define AIR_EVT_REC_SIZE         64u
#define AIR_EVT_SLOTS_PER_SECTOR (AIR_EVT_SECTOR_SIZE / AIR_EVT_REC_SIZE) /* 64 */
#define AIR_EVT_RECS_PER_SECTOR  (AIR_EVT_SLOTS_PER_SECTOR - 1u)          /* 63 */
#define AIR_EVT_MAX_SECTORS      32u
#define AIR_EVT_SECTOR_MAGIC     0x45565431u /* "EVT1" */
#define AIR_EVT_SECTOR_VER       1u
#define AIR_EVT_REC_MAGIC        0xA1E1u

/* Exact 64-byte sector header at slot 0 of each 4 KiB sector. */
typedef struct __attribute__((packed)) {
    uint32_t magic;
    uint32_t sector_seq;
    uint8_t  version;
    uint8_t  reserved[51];
    uint32_t crc32;
} air_evt_sector_hdr_t;

/* Exact 64-byte append-only event record in slots 1..63. */
typedef struct __attribute__((packed)) {
    uint16_t magic;
    uint16_t crc16;
    uint32_t ts_sec;
    uint32_t uptime_ms;
    uint16_t trace_id;
    uint8_t  cat;
    uint8_t  evt;
    uint8_t  level;
    uint8_t  flags;
    int16_t  arg0;
    int16_t  arg1;
    int32_t  err_code;
    uint16_t dur_ms;
    uint16_t aux0;
    uint16_t aux1;
    char     detail[AIR_EVT_DETAIL_CAP];
} air_evt_flash_rec_t;

_Static_assert(sizeof(air_evt_sector_hdr_t) == AIR_EVT_REC_SIZE, "evt sector header must be 64 bytes");
_Static_assert(sizeof(air_evt_flash_rec_t) == AIR_EVT_REC_SIZE, "evt flash record must be 64 bytes");
_Static_assert(offsetof(air_evt_flash_rec_t, ts_sec) == 4, "evt payload offset changed");

static SemaphoreHandle_t s_mutex;
static bool s_inited;
static bool s_has_coredump;
static const esp_partition_t *s_part;
static uint8_t s_num_sectors;
static uint8_t s_sector_order[AIR_EVT_MAX_SECTORS];
static uint8_t s_sector_counts[AIR_EVT_MAX_SECTORS];
static uint8_t s_sector_num;
static uint8_t s_active_sector;
static uint8_t s_write_slot; /* 1..64 */
static uint32_t s_max_seq;
static unsigned s_total_count;

/* Persisted across Deep Sleep so trace IDs stay monotonic across wakes. */
static RTC_DATA_ATTR uint16_t s_trace_seq;
static portMUX_TYPE s_trace_lock = portMUX_INITIALIZER_UNLOCKED;
static struct {
    uint32_t feedback;
    uint16_t trace_id;
} s_fb_map[4];
static uint8_t s_fb_head;

/* Rate-limit / dedup state (protected by s_mutex). */
typedef struct {
    bool active;
    uint8_t cat;
    uint8_t evt;
    int16_t arg0;
    int32_t err_code;
    uint32_t window_start_ms;
    uint32_t window_ms;
    uint16_t suppressed;
} dedup_state_t;
static dedup_state_t s_dedup;

static void lock_evt(void)
{
    if (!s_mutex) s_mutex = xSemaphoreCreateMutex();
    if (s_mutex) xSemaphoreTake(s_mutex, portMAX_DELAY);
}

static void unlock_evt(void)
{
    if (s_mutex) xSemaphoreGive(s_mutex);
}

static uint32_t hdr_crc(const air_evt_sector_hdr_t *hdr)
{
    return esp_rom_crc32_le(0, (const uint8_t *)hdr, offsetof(air_evt_sector_hdr_t, crc32));
}

static uint16_t rec_crc16(const air_evt_flash_rec_t *rec)
{
    const uint8_t *payload = (const uint8_t *)rec + offsetof(air_evt_flash_rec_t, ts_sec);
    size_t len = sizeof(*rec) - offsetof(air_evt_flash_rec_t, ts_sec);
    return (uint16_t)esp_rom_crc32_le(0, payload, len);
}

static bool slot_is_erased(const uint8_t *buf)
{
    for (size_t i = 0; i < AIR_EVT_REC_SIZE; ++i) {
        if (buf[i] != 0xFFu) return false;
    }
    return true;
}

static bool rec_is_valid(const air_evt_flash_rec_t *rec)
{
    return rec->magic == AIR_EVT_REC_MAGIC && rec->crc16 == rec_crc16(rec);
}

/* Strictly sanitize arbitrary untrusted strings into printable ASCII with no
 * CSV/JSON delimiters, always NUL-terminated within AIR_EVT_DETAIL_CAP. */
static void sanitize_detail(char out[AIR_EVT_DETAIL_CAP], const char *src)
{
    memset(out, 0, AIR_EVT_DETAIL_CAP);
    if (!src) return;
    size_t j = 0;
    for (size_t i = 0; src[i] != '\0' && j + 1u < AIR_EVT_DETAIL_CAP; ++i) {
        unsigned char c = (unsigned char)src[i];
        if (c < 0x20u || c >= 0x7Fu) {
            c = '_';
        } else if (c == ',' || c == '"' || c == '\\') {
            c = '_';
        }
        out[j++] = (char)c;
    }
    out[j] = '\0';
}

static void rec_to_public(const air_evt_flash_rec_t *f, air_evt_rec_t *out)
{
    out->ts_sec    = f->ts_sec;
    out->uptime_ms = f->uptime_ms;
    out->trace_id  = f->trace_id;
    out->cat       = f->cat;
    out->evt       = f->evt;
    out->level     = f->level;
    out->flags     = f->flags;
    out->arg0      = f->arg0;
    out->arg1      = f->arg1;
    out->err_code  = f->err_code;
    out->dur_ms    = f->dur_ms;
    out->aux0      = f->aux0;
    out->aux1      = f->aux1;
    /* Re-sanitize on read too so torn/corrupt bytes can never break CSV/JSON. */
    char tmp[AIR_EVT_DETAIL_CAP + 1];
    memcpy(tmp, f->detail, AIR_EVT_DETAIL_CAP);
    tmp[AIR_EVT_DETAIL_CAP] = '\0';
    sanitize_detail(out->detail, tmp);
}

static void public_to_flash(const air_evt_rec_t *in, air_evt_flash_rec_t *f)
{
    memset(f, 0xFF, sizeof(*f));
    f->magic     = AIR_EVT_REC_MAGIC;
    f->ts_sec    = in->ts_sec;
    f->uptime_ms = in->uptime_ms;
    f->trace_id  = in->trace_id;
    f->cat       = in->cat;
    f->evt       = in->evt;
    f->level     = in->level;
    f->flags     = in->flags;
    f->arg0      = in->arg0;
    f->arg1      = in->arg1;
    f->err_code  = in->err_code;
    f->dur_ms    = in->dur_ms;
    f->aux0      = in->aux0;
    f->aux1      = in->aux1;
    sanitize_detail(f->detail, in->detail);
    f->crc16     = rec_crc16(f);
}

static esp_err_t open_next_sector_locked(void)
{
    uint8_t next_sec = (s_sector_num == 0) ? 0u : (uint8_t)((s_active_sector + 1u) % s_num_sectors);
    for (unsigned i = 0; i < s_sector_num; ++i) {
        if (s_sector_order[i] == next_sec) {
            if (s_total_count >= s_sector_counts[i]) s_total_count -= s_sector_counts[i];
            else s_total_count = 0;
            for (unsigned j = i + 1u; j < s_sector_num; ++j) {
                s_sector_order[j - 1u] = s_sector_order[j];
                s_sector_counts[j - 1u] = s_sector_counts[j];
            }
            --s_sector_num;
            break;
        }
    }
    size_t offset = (size_t)next_sec * AIR_EVT_SECTOR_SIZE;
    esp_err_t err = esp_partition_erase_range(s_part, offset, AIR_EVT_SECTOR_SIZE);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "airevt erase sector %u failed: %s", next_sec, esp_err_to_name(err));
        return err;
    }
    air_evt_sector_hdr_t hdr;
    memset(&hdr, 0xFF, sizeof(hdr));
    hdr.magic = AIR_EVT_SECTOR_MAGIC;
    hdr.sector_seq = ++s_max_seq;
    hdr.version = AIR_EVT_SECTOR_VER;
    hdr.crc32 = hdr_crc(&hdr);
    err = esp_partition_write(s_part, offset, &hdr, sizeof(hdr));
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "airevt write header sector %u failed: %s", next_sec, esp_err_to_name(err));
        return err;
    }
    s_sector_order[s_sector_num] = next_sec;
    s_sector_counts[s_sector_num] = 0;
    ++s_sector_num;
    s_active_sector = next_sec;
    s_write_slot = 1;
    return ESP_OK;
}

static esp_err_t append_locked(const air_evt_rec_t *rec)
{
    if (!s_part) return ESP_ERR_NOT_SUPPORTED;
    if (s_sector_num == 0 || s_write_slot >= AIR_EVT_SLOTS_PER_SECTOR) {
        esp_err_t err = open_next_sector_locked();
        if (err != ESP_OK) return err;
    }
    air_evt_flash_rec_t f;
    public_to_flash(rec, &f);
    size_t offset = (size_t)s_active_sector * AIR_EVT_SECTOR_SIZE +
                    (size_t)s_write_slot * AIR_EVT_REC_SIZE;
    esp_err_t err = esp_partition_write(s_part, offset, &f, sizeof(f));
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "airevt write slot %u.%u failed: %s",
                 s_active_sector, s_write_slot, esp_err_to_name(err));
        return err;
    }
    ++s_write_slot;
    ++s_sector_counts[s_sector_num - 1u];
    ++s_total_count;
    return ESP_OK;
}

static void scan_locked(void)
{
    s_sector_num = 0;
    s_active_sector = 0;
    s_write_slot = AIR_EVT_SLOTS_PER_SECTOR;
    s_max_seq = 0;
    s_total_count = 0;

    uint32_t seqs[AIR_EVT_MAX_SECTORS] = {0};
    unsigned found = 0;
    for (uint8_t sec = 0; sec < s_num_sectors; ++sec) {
        air_evt_sector_hdr_t hdr;
        if (esp_partition_read(s_part, (size_t)sec * AIR_EVT_SECTOR_SIZE, &hdr, sizeof(hdr)) != ESP_OK)
            continue;
        if (hdr.magic == AIR_EVT_SECTOR_MAGIC && hdr.version == AIR_EVT_SECTOR_VER &&
            hdr.crc32 == hdr_crc(&hdr)) {
            s_sector_order[found] = sec;
            seqs[found] = hdr.sector_seq;
            if (hdr.sector_seq > s_max_seq) s_max_seq = hdr.sector_seq;
            ++found;
        }
    }
    for (unsigned i = 1; i < found; ++i) {
        uint8_t sec_val = s_sector_order[i];
        uint32_t seq_val = seqs[i];
        unsigned j = i;
        while (j > 0 && (int32_t)(seqs[j - 1u] - seq_val) > 0) {
            s_sector_order[j] = s_sector_order[j - 1u];
            seqs[j] = seqs[j - 1u];
            --j;
        }
        s_sector_order[j] = sec_val;
        seqs[j] = seq_val;
    }
    s_sector_num = (uint8_t)found;

    /* 8 x 64 B = 512 B stack chunk per read batch. */
    uint8_t chunk[8 * AIR_EVT_REC_SIZE];
    for (unsigned idx = 0; idx < s_sector_num; ++idx) {
        uint8_t sec = s_sector_order[idx];
        uint8_t valid = 0;
        uint8_t first_erased = AIR_EVT_SLOTS_PER_SECTOR;
        bool is_newest = (idx + 1u == s_sector_num);
        size_t base = (size_t)sec * AIR_EVT_SECTOR_SIZE;
        for (uint8_t slot = 1; slot < AIR_EVT_SLOTS_PER_SECTOR; slot += 8) {
            unsigned batch = AIR_EVT_SLOTS_PER_SECTOR - slot;
            if (batch > 8) batch = 8;
            if (esp_partition_read(s_part, base + (size_t)slot * AIR_EVT_REC_SIZE,
                                   chunk, batch * AIR_EVT_REC_SIZE) != ESP_OK) break;
            for (unsigned k = 0; k < batch; ++k) {
                const uint8_t *raw = chunk + k * AIR_EVT_REC_SIZE;
                if (slot_is_erased(raw)) {
                    if (first_erased == AIR_EVT_SLOTS_PER_SECTOR) first_erased = (uint8_t)(slot + k);
                } else {
                    const air_evt_flash_rec_t *rec = (const air_evt_flash_rec_t *)raw;
                    if (rec_is_valid(rec)) ++valid;
                    if (is_newest && first_erased != AIR_EVT_SLOTS_PER_SECTOR)
                        first_erased = AIR_EVT_SLOTS_PER_SECTOR;
                }
            }
        }
        s_sector_counts[idx] = valid;
        s_total_count += valid;
        if (is_newest) {
            s_active_sector = sec;
            s_write_slot = first_erased;
            s_max_seq = seqs[idx];
        }
    }
}

void air_evtlog_init(void)
{
    lock_evt();
    if (s_inited) {
        unlock_evt();
        return;
    }
    s_has_coredump = (esp_core_dump_image_check() == ESP_OK);
    const esp_partition_t *part = esp_partition_find_first(
        ESP_PARTITION_TYPE_DATA, ESP_PARTITION_SUBTYPE_ANY, "airevt");
    if (part && part->size >= AIR_EVT_SECTOR_SIZE * 2u) {
        s_part = part;
        unsigned secs = part->size / AIR_EVT_SECTOR_SIZE;
        if (secs > AIR_EVT_MAX_SECTORS) secs = AIR_EVT_MAX_SECTORS;
        s_num_sectors = (uint8_t)secs;
        scan_locked();
        ESP_LOGW(TAG, "airevt Flash ring ready: %u / %u events (%u sectors, coredump=%d)",
                 s_total_count, (unsigned)((s_num_sectors - 1u) * AIR_EVT_RECS_PER_SECTOR),
                 (unsigned)s_num_sectors, s_has_coredump ? 1 : 0);
    } else {
        s_part = NULL;
        ESP_LOGW(TAG, "airevt partition missing; flash event log disabled (flash updated partition table)");
    }
    s_inited = true;
    unlock_evt();
}

bool air_evtlog_ready(void)
{
    lock_evt();
    bool ok = s_part != NULL;
    unlock_evt();
    return ok;
}

bool air_evtlog_has_coredump(void)
{
    return s_has_coredump;
}

unsigned air_evtlog_capacity(void)
{
    lock_evt();
    unsigned cap = s_part ? (unsigned)((s_num_sectors - 1u) * AIR_EVT_RECS_PER_SECTOR) : 0u;
    unlock_evt();
    return cap;
}

unsigned air_evtlog_count(void)
{
    lock_evt();
    unsigned count = s_part ? s_total_count : 0u;
    unlock_evt();
    return count;
}

uint16_t air_evtlog_next_trace(void)
{
    portENTER_CRITICAL(&s_trace_lock);
    uint16_t id = ++s_trace_seq;
    if (id == 0) id = ++s_trace_seq;
    portEXIT_CRITICAL(&s_trace_lock);
    return id;
}

void air_evtlog_bind_feedback(uint32_t feedback, uint16_t trace_id)
{
    if (!feedback || !trace_id) return;
    portENTER_CRITICAL(&s_trace_lock);
    s_fb_map[s_fb_head].feedback = feedback;
    s_fb_map[s_fb_head].trace_id = trace_id;
    s_fb_head = (uint8_t)((s_fb_head + 1u) & 3u);
    portEXIT_CRITICAL(&s_trace_lock);
}

uint16_t air_evtlog_trace_for_feedback(uint32_t feedback)
{
    if (!feedback) return 0;
    uint16_t id = 0;
    portENTER_CRITICAL(&s_trace_lock);
    for (unsigned i = 0; i < 4u; ++i) {
        if (s_fb_map[i].feedback == feedback) {
            id = s_fb_map[i].trace_id;
            break;
        }
    }
    portEXIT_CRITICAL(&s_trace_lock);
    return id;
}

static void populate_record(air_evt_rec_t *rec,
                            uint8_t cat, uint8_t evt, uint8_t level,
                            uint16_t trace_id, uint8_t extra_flags,
                            int16_t arg0, int16_t arg1, int32_t err_code,
                            uint16_t dur_ms, uint16_t aux0, uint16_t aux1,
                            const char *detail)
{
    memset(rec, 0, sizeof(*rec));
    time_t now = time(NULL);
    uint8_t flags = extra_flags;
    if (now >= 1704067200) {
        rec->ts_sec = (uint32_t)now;
    } else {
        uint32_t cmin = 0;
        bool unc = true;
        air_battery_clock(&cmin, &unc);
        rec->ts_sec = cmin;
        flags |= AIR_EVT_FLAG_TIME_UNCERTAIN;
    }
    if (usb_serial_jtag_is_connected()) flags |= AIR_EVT_FLAG_USB;
    rec->uptime_ms = (uint32_t)(esp_timer_get_time() / 1000ULL);
    rec->trace_id  = trace_id;
    rec->cat       = cat;
    rec->evt       = evt;
    rec->level     = level;
    rec->flags     = flags;
    rec->arg0      = arg0;
    rec->arg1      = arg1;
    rec->err_code  = err_code;
    rec->dur_ms    = dur_ms;
    rec->aux0      = aux0;
    rec->aux1      = aux1;
    sanitize_detail(rec->detail, detail);
}

esp_err_t air_evtlog_record(uint8_t cat, uint8_t evt, uint8_t level,
                            uint16_t trace_id, uint8_t extra_flags,
                            int16_t arg0, int16_t arg1, int32_t err_code,
                            uint16_t dur_ms, uint16_t aux0, uint16_t aux1,
                            const char *detail)
{
    air_evt_rec_t rec;
    populate_record(&rec, cat, evt, level, trace_id, extra_flags,
                    arg0, arg1, err_code, dur_ms, aux0, aux1, detail);
    lock_evt();
    esp_err_t err = append_locked(&rec);
    unlock_evt();
    return err;
}

esp_err_t air_evtlog_record_dedup(uint32_t window_ms,
                                  uint8_t cat, uint8_t evt, uint8_t level,
                                  uint16_t trace_id, uint8_t extra_flags,
                                  int16_t arg0, int16_t arg1, int32_t err_code,
                                  uint16_t dur_ms, uint16_t aux0,
                                  const char *detail)
{
    if (window_ms == 0) {
        return air_evtlog_record(cat, evt, level, trace_id, extra_flags,
                                 arg0, arg1, err_code, dur_ms, aux0, 1u, detail);
    }
    uint32_t now_ms = (uint32_t)(esp_timer_get_time() / 1000ULL);
    lock_evt();
    if (!s_part) {
        unlock_evt();
        return ESP_ERR_NOT_SUPPORTED;
    }
    bool same = s_dedup.active && s_dedup.cat == cat && s_dedup.evt == evt &&
                s_dedup.arg0 == arg0 && s_dedup.err_code == err_code;
    if (same && (uint32_t)(now_ms - s_dedup.window_start_ms) < s_dedup.window_ms) {
        if (s_dedup.suppressed < UINT16_MAX) ++s_dedup.suppressed;
        unlock_evt();
        return ESP_OK;
    }
    uint16_t repeats = 1u;
    uint8_t flags = extra_flags;
    if (same && s_dedup.suppressed > 0) {
        repeats = (s_dedup.suppressed < UINT16_MAX) ? (uint16_t)(s_dedup.suppressed + 1u) : UINT16_MAX;
        flags |= AIR_EVT_FLAG_DEDUP_SUMMARY;
    }
    s_dedup.active = true;
    s_dedup.cat = cat;
    s_dedup.evt = evt;
    s_dedup.arg0 = arg0;
    s_dedup.err_code = err_code;
    s_dedup.window_start_ms = now_ms;
    s_dedup.window_ms = window_ms;
    s_dedup.suppressed = 0;

    air_evt_rec_t rec;
    populate_record(&rec, cat, evt, level, trace_id, flags,
                    arg0, arg1, err_code, dur_ms, aux0, repeats, detail);
    esp_err_t err = append_locked(&rec);
    unlock_evt();
    return err;
}

bool air_evtlog_get(unsigned oldest_index, air_evt_rec_t *out)
{
    if (!out) return false;
    lock_evt();
    if (!s_part || oldest_index >= s_total_count) {
        unlock_evt();
        return false;
    }
    unsigned remain = oldest_index;
    unsigned sec_idx = 0;
    while (sec_idx < s_sector_num && remain >= s_sector_counts[sec_idx]) {
        remain -= s_sector_counts[sec_idx];
        ++sec_idx;
    }
    if (sec_idx >= s_sector_num) {
        unlock_evt();
        return false;
    }
    uint8_t sec = s_sector_order[sec_idx];
    size_t base = (size_t)sec * AIR_EVT_SECTOR_SIZE;
    bool ok = false;
    if (s_sector_counts[sec_idx] == AIR_EVT_RECS_PER_SECTOR) {
        air_evt_flash_rec_t f;
        if (esp_partition_read(s_part, base + (size_t)(1u + remain) * AIR_EVT_REC_SIZE,
                               &f, sizeof(f)) == ESP_OK && rec_is_valid(&f)) {
            rec_to_public(&f, out);
            ok = true;
        }
    }
    if (!ok) {
        uint8_t chunk[8 * AIR_EVT_REC_SIZE];
        unsigned seen = 0;
        for (uint8_t slot = 1; slot < AIR_EVT_SLOTS_PER_SECTOR && !ok; slot += 8) {
            unsigned batch = AIR_EVT_SLOTS_PER_SECTOR - slot;
            if (batch > 8) batch = 8;
            if (esp_partition_read(s_part, base + (size_t)slot * AIR_EVT_REC_SIZE,
                                   chunk, batch * AIR_EVT_REC_SIZE) != ESP_OK) break;
            for (unsigned k = 0; k < batch; ++k) {
                const uint8_t *raw = chunk + k * AIR_EVT_REC_SIZE;
                if (slot_is_erased(raw)) continue;
                const air_evt_flash_rec_t *f = (const air_evt_flash_rec_t *)raw;
                if (!rec_is_valid(f)) continue;
                if (seen == remain) {
                    rec_to_public(f, out);
                    ok = true;
                    break;
                }
                ++seen;
            }
        }
    }
    unlock_evt();
    return ok;
}

esp_err_t air_evtlog_erase_all(void)
{
    lock_evt();
    esp_err_t err = ESP_OK;
    if (s_part) {
        err = esp_partition_erase_range(s_part, 0, s_part->size);
        s_sector_num = 0;
        s_active_sector = 0;
        s_write_slot = AIR_EVT_SLOTS_PER_SECTOR;
        s_max_seq = 0;
        s_total_count = 0;
        memset(&s_dedup, 0, sizeof(s_dedup));
    }
    unlock_evt();
    return err;
}

const char *air_evtlog_csv_header(void)
{
    return "ts,uptime_ms,trace,cat,evt,lvl,flags,arg0,arg1,err,dur_ms,aux0,aux1,detail\n";
}

const char *air_evtlog_cat_name(uint8_t cat)
{
    switch (cat) {
    case AIR_EVT_CAT_BOOT:   return "BOOT";
    case AIR_EVT_CAT_SLEEP:  return "SLEEP";
    case AIR_EVT_CAT_KEY:    return "KEY";
    case AIR_EVT_CAT_ACTION: return "ACTION";
    case AIR_EVT_CAT_NET:    return "NET";
    case AIR_EVT_CAT_SYS:    return "SYS";
    case AIR_EVT_CAT_GW:     return "GW";
    default:                 return "UNK";
    }
}

const char *air_evtlog_evt_name(uint8_t cat, uint8_t evt)
{
    switch (cat) {
    case AIR_EVT_CAT_BOOT:
        if (evt == AIR_EVT_BOOT_START)    return "START";
        if (evt == AIR_EVT_BOOT_COREDUMP) return "COREDUMP";
        break;
    case AIR_EVT_CAT_SLEEP:
        if (evt == AIR_EVT_SLEEP_WIFI_OFF) return "WIFI_OFF";
        if (evt == AIR_EVT_SLEEP_DEEP)     return "DEEP";
        if (evt == AIR_EVT_SLEEP_RESERVE)  return "RESERVE";
        break;
    case AIR_EVT_CAT_KEY:
        if (evt == AIR_EVT_KEY_QUEUED)     return "QUEUED";
        if (evt == AIR_EVT_KEY_DROPPED)    return "DROPPED";
        if (evt == AIR_EVT_KEY_BATT_QUERY) return "BATT_QUERY";
        if (evt == AIR_EVT_KEY_CHORD)      return "CHORD";
        break;
    case AIR_EVT_CAT_ACTION:
        if (evt == AIR_EVT_ACT_DONE)       return "DONE";
        if (evt == AIR_EVT_ACT_WAKE_DROP)  return "WAKE_DROP";
        if (evt == AIR_EVT_ACT_TOKEN_REF)  return "TOKEN_REF";
        break;
    case AIR_EVT_CAT_NET:
        if (evt == AIR_EVT_NET_GOT_IP)     return "GOT_IP";
        if (evt == AIR_EVT_NET_DISCONN)    return "DISCONN";
        if (evt == AIR_EVT_NET_PROBE_FAIL) return "PROBE_FAIL";
        if (evt == AIR_EVT_NET_TIME_SYNC)  return "TIME_SYNC";
        if (evt == AIR_EVT_NET_MQTT_STATE) return "MQTT";
        break;
    case AIR_EVT_CAT_SYS:
        if (evt == AIR_EVT_SYS_LOW_HEAP)   return "LOW_HEAP";
        if (evt == AIR_EVT_SYS_NVS_ERR)    return "NVS_ERR";
        if (evt == AIR_EVT_SYS_OTA)        return "OTA";
        break;
    case AIR_EVT_CAT_GW:
        if (evt == AIR_EVT_GW_STATE)       return "STATE";
        if (evt == AIR_EVT_GW_ERR)         return "ERR";
        break;
    default:
        break;
    }
    return "OTHER";
}

const char *air_evtlog_level_name(uint8_t level)
{
    switch (level) {
    case AIR_EVT_LVL_INFO: return "I";
    case AIR_EVT_LVL_WARN: return "W";
    case AIR_EVT_LVL_ERR:  return "E";
    default:               return "?";
    }
}

int air_evtlog_format_csv(const air_evt_rec_t *r, char *out, size_t size)
{
    if (!r || !out || size == 0) return -1;
    return snprintf(out, size,
        "%lu,%lu,%u,%s,%s,%s,%u,%d,%d,%ld,%u,%u,%u,%s\n",
        (unsigned long)r->ts_sec, (unsigned long)r->uptime_ms, (unsigned)r->trace_id,
        air_evtlog_cat_name(r->cat), air_evtlog_evt_name(r->cat, r->evt),
        air_evtlog_level_name(r->level), (unsigned)r->flags,
        (int)r->arg0, (int)r->arg1, (long)r->err_code,
        (unsigned)r->dur_ms, (unsigned)r->aux0, (unsigned)r->aux1, r->detail);
}

int air_evtlog_format_json(const air_evt_rec_t *r, char *out, size_t size)
{
    if (!r || !out || size == 0) return -1;
    return snprintf(out, size,
        "{\"ts\":%lu,\"up_ms\":%lu,\"trace\":%u,\"cat\":\"%s\",\"evt\":\"%s\","
        "\"lvl\":\"%s\",\"flags\":%u,\"arg0\":%d,\"arg1\":%d,\"err\":%ld,"
        "\"dur_ms\":%u,\"aux0\":%u,\"aux1\":%u,\"detail\":\"%s\"}",
        (unsigned long)r->ts_sec, (unsigned long)r->uptime_ms, (unsigned)r->trace_id,
        air_evtlog_cat_name(r->cat), air_evtlog_evt_name(r->cat, r->evt),
        air_evtlog_level_name(r->level), (unsigned)r->flags,
        (int)r->arg0, (int)r->arg1, (long)r->err_code,
        (unsigned)r->dur_ms, (unsigned)r->aux0, (unsigned)r->aux1, r->detail);
}
