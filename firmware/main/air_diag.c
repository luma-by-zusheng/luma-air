#include "air_diag.h"

#include <limits.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>
#include "esp_log.h"
#include "esp_partition.h"
#include "esp_rom_crc.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "nvs.h"

static const char *TAG = "air_diag";

#define AIR_DIAG_VERSION         1u
#define AIR_LOG_SECTOR_SIZE      4096u
#define AIR_LOG_REC_SIZE         32u
#define AIR_LOG_SLOTS_PER_SECTOR (AIR_LOG_SECTOR_SIZE / AIR_LOG_REC_SIZE) /* 128 */
#define AIR_LOG_RECS_PER_SECTOR  (AIR_LOG_SLOTS_PER_SECTOR - 1u)          /* 127 */
#define AIR_LOG_MAX_SECTORS      32u
#define AIR_LOG_SECTOR_MAGIC     0x4C4F4731u /* "LOG1" */
#define AIR_LOG_SECTOR_VER       1u
#define AIR_LOG_REC_MAGIC        0xA1D1u

/* Exact 32-byte sector header stored at slot 0 of every 4 KB sector. */
typedef struct __attribute__((packed)) {
    uint32_t magic;
    uint32_t sector_seq;
    uint8_t version;
    uint8_t reserved[19];
    uint32_t crc32;
} air_diag_sector_hdr_t;

/* Exact 32-byte append-only record stored in slots 1..127. */
typedef struct __attribute__((packed)) {
    uint16_t magic;
    uint16_t crc16;
    uint32_t minute;
    int16_t battery_mv;
    uint8_t soc;
    uint8_t voltage_soc;
    uint8_t charge_state;
    uint8_t flags;
    uint16_t auto_sleep_s;
    uint16_t eligible_s;
    uint16_t led_lock_s;
    uint16_t wifi_on_s;
    uint16_t usb_s;
    uint16_t key_events;
    uint16_t ble_events;
    uint16_t ble_failures;
    uint16_t pad;
} air_diag_flash_rec_t;

_Static_assert(sizeof(air_diag_sector_hdr_t) == AIR_LOG_REC_SIZE, "sector header must be 32 bytes");
_Static_assert(sizeof(air_diag_flash_rec_t) == AIR_LOG_REC_SIZE, "flash record must be 32 bytes");
_Static_assert(offsetof(air_diag_flash_rec_t, minute) == 4, "record payload offset changed");

typedef struct {
    uint32_t version;
    uint8_t count, head;
    uint8_t reserved[2];
    air_diag_point_t points[AIR_DIAG_POINTS];
} air_diag_store_t;

static air_diag_store_t *s_store_ptr;
#define s_store (*s_store_ptr)

static SemaphoreHandle_t s_mutex;
static bool s_inited;

/* Dedicated raw Flash ring state (0 bytes heap when active). */
static const esp_partition_t *s_part;
static uint8_t s_num_sectors;
static uint8_t s_sector_order[AIR_LOG_MAX_SECTORS];   /* physical sector idx, oldest -> newest */
static uint8_t s_sector_counts[AIR_LOG_MAX_SECTORS];  /* valid record count per ordered sector */
static uint8_t s_sector_num;
static uint8_t s_active_sector;
static uint8_t s_write_slot;                          /* 1..128 */
static uint32_t s_max_seq;
static unsigned s_total_count;

/* Interval accumulators for awake / Light Sleep 30-minute samples. */
static uint32_t s_start_ms, s_last_ms, s_previous_sleep_ms;
static uint32_t s_previous_keys, s_previous_ble_events, s_previous_ble_failures;
static uint32_t s_eligible_ms, s_led_lock_ms, s_wifi_ms, s_usb_ms, s_sleep_ms;
static bool s_started;

static inline uint16_t clamp_u16(uint32_t n)
{
    return n > UINT16_MAX ? UINT16_MAX : (uint16_t)n;
}

static uint32_t hdr_crc(const air_diag_sector_hdr_t *hdr)
{
    return esp_rom_crc32_le(0, (const uint8_t *)hdr, offsetof(air_diag_sector_hdr_t, crc32));
}

static uint16_t rec_crc16(const air_diag_flash_rec_t *rec)
{
    const uint8_t *payload = (const uint8_t *)rec + offsetof(air_diag_flash_rec_t, minute);
    size_t len = offsetof(air_diag_flash_rec_t, pad) - offsetof(air_diag_flash_rec_t, minute);
    return (uint16_t)esp_rom_crc32_le(0, payload, len);
}

static bool slot_is_erased(const uint8_t *buf)
{
    for (size_t i = 0; i < AIR_LOG_REC_SIZE; ++i) {
        if (buf[i] != 0xFFu) return false;
    }
    return true;
}

static bool rec_is_valid(const air_diag_flash_rec_t *rec)
{
    return rec->magic == AIR_LOG_REC_MAGIC && rec->crc16 == rec_crc16(rec);
}

static void rec_to_point(const air_diag_flash_rec_t *rec, air_diag_point_t *out)
{
    out->minute = rec->minute;
    out->battery_mv = rec->battery_mv;
    out->soc = rec->soc;
    out->voltage_soc = rec->voltage_soc;
    out->charge_state = rec->charge_state;
    out->flags = rec->flags;
    out->auto_sleep_s = rec->auto_sleep_s;
    out->eligible_s = rec->eligible_s;
    out->led_lock_s = rec->led_lock_s;
    out->wifi_on_s = rec->wifi_on_s;
    out->usb_s = rec->usb_s;
    out->key_events = rec->key_events;
    out->ble_events = rec->ble_events;
    out->ble_failures = rec->ble_failures;
}

static void point_to_rec(const air_diag_point_t *p, air_diag_flash_rec_t *rec)
{
    memset(rec, 0xFF, sizeof(*rec));
    rec->magic = AIR_LOG_REC_MAGIC;
    rec->minute = p->minute;
    rec->battery_mv = p->battery_mv;
    rec->soc = p->soc;
    rec->voltage_soc = p->voltage_soc;
    rec->charge_state = p->charge_state;
    rec->flags = p->flags;
    rec->auto_sleep_s = p->auto_sleep_s;
    rec->eligible_s = p->eligible_s;
    rec->led_lock_s = p->led_lock_s;
    rec->wifi_on_s = p->wifi_on_s;
    rec->usb_s = p->usb_s;
    rec->key_events = p->key_events;
    rec->ble_events = p->ble_events;
    rec->ble_failures = p->ble_failures;
    rec->pad = 0xFFFFu;
    rec->crc16 = rec_crc16(rec);
}

static void lock_diag(void)
{
    if (!s_mutex) s_mutex = xSemaphoreCreateMutex();
    if (s_mutex) xSemaphoreTake(s_mutex, portMAX_DELAY);
}

static void unlock_diag(void)
{
    if (s_mutex) xSemaphoreGive(s_mutex);
}

static void nvs_append_locked(const air_diag_point_t *point)
{
    if (!s_store_ptr) {
        s_store_ptr = calloc(1, sizeof(air_diag_store_t));
        if (!s_store_ptr) return;
        s_store_ptr->version = AIR_DIAG_VERSION;
    }
    s_store.points[s_store.head] = *point;
    s_store.head = (uint8_t)((s_store.head + 1u) % AIR_DIAG_POINTS);
    if (s_store.count < AIR_DIAG_POINTS) ++s_store.count;
}

static esp_err_t nvs_save_locked(void)
{
    if (!s_store_ptr) return ESP_ERR_INVALID_STATE;
    nvs_handle_t nvs;
    esp_err_t err = nvs_open("airdiag", NVS_READWRITE, &nvs);
    if (err == ESP_OK) {
        err = nvs_set_blob(nvs, "samples", &s_store, sizeof(s_store));
        if (err == ESP_OK) err = nvs_commit(nvs);
        nvs_close(nvs);
    }
    if (err != ESP_OK) ESP_LOGW(TAG, "diagnostic NVS write failed: %s", esp_err_to_name(err));
    return err;
}

static esp_err_t part_open_next_sector_locked(void)
{
    uint8_t next_sec = (s_sector_num == 0) ? 0u : (uint8_t)((s_active_sector + 1u) % s_num_sectors);
    /* Remove next_sec from order list if wrapping around (it should be index 0). */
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
    size_t offset = (size_t)next_sec * AIR_LOG_SECTOR_SIZE;
    esp_err_t err = esp_partition_erase_range(s_part, offset, AIR_LOG_SECTOR_SIZE);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "airlog erase sector %u failed: %s", next_sec, esp_err_to_name(err));
        return err;
    }
    air_diag_sector_hdr_t hdr;
    memset(&hdr, 0xFF, sizeof(hdr));
    hdr.magic = AIR_LOG_SECTOR_MAGIC;
    hdr.sector_seq = ++s_max_seq;
    hdr.version = AIR_LOG_SECTOR_VER;
    hdr.crc32 = hdr_crc(&hdr);
    err = esp_partition_write(s_part, offset, &hdr, sizeof(hdr));
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "airlog write header sector %u failed: %s", next_sec, esp_err_to_name(err));
        return err;
    }
    s_sector_order[s_sector_num] = next_sec;
    s_sector_counts[s_sector_num] = 0;
    ++s_sector_num;
    s_active_sector = next_sec;
    s_write_slot = 1;
    return ESP_OK;
}

static esp_err_t part_append_locked(const air_diag_point_t *point)
{
    if (s_sector_num == 0 || s_write_slot >= AIR_LOG_SLOTS_PER_SECTOR) {
        esp_err_t err = part_open_next_sector_locked();
        if (err != ESP_OK) return err;
    }
    air_diag_flash_rec_t rec;
    point_to_rec(point, &rec);
    size_t offset = (size_t)s_active_sector * AIR_LOG_SECTOR_SIZE + (size_t)s_write_slot * AIR_LOG_REC_SIZE;
    esp_err_t err = esp_partition_write(s_part, offset, &rec, sizeof(rec));
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "airlog write slot %u.%u failed: %s",
                 s_active_sector, s_write_slot, esp_err_to_name(err));
        return err;
    }
    ++s_write_slot;
    ++s_sector_counts[s_sector_num - 1u];
    ++s_total_count;
    return ESP_OK;
}

static void part_scan_locked(void)
{
    s_sector_num = 0;
    s_active_sector = 0;
    s_write_slot = AIR_LOG_SLOTS_PER_SECTOR;
    s_max_seq = 0;
    s_total_count = 0;

    uint32_t seqs[AIR_LOG_MAX_SECTORS] = {0};
    unsigned found = 0;
    for (uint8_t sec = 0; sec < s_num_sectors; ++sec) {
        air_diag_sector_hdr_t hdr;
        if (esp_partition_read(s_part, (size_t)sec * AIR_LOG_SECTOR_SIZE, &hdr, sizeof(hdr)) != ESP_OK)
            continue;
        if (hdr.magic == AIR_LOG_SECTOR_MAGIC && hdr.version == AIR_LOG_SECTOR_VER &&
            hdr.crc32 == hdr_crc(&hdr)) {
            s_sector_order[found] = sec;
            seqs[found] = hdr.sector_seq;
            if (hdr.sector_seq > s_max_seq) s_max_seq = hdr.sector_seq;
            ++found;
        }
    }
    /* Sort valid sectors oldest -> newest by sector_seq (wrap-safe signed diff). */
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

    /* Count valid records in each sector in small 512 B stack chunks. */
    uint8_t chunk[16 * AIR_LOG_REC_SIZE];
    for (unsigned idx = 0; idx < s_sector_num; ++idx) {
        uint8_t sec = s_sector_order[idx];
        uint8_t valid = 0;
        uint8_t first_erased = AIR_LOG_SLOTS_PER_SECTOR;
        bool is_newest = (idx + 1u == s_sector_num);
        size_t base = (size_t)sec * AIR_LOG_SECTOR_SIZE;
        for (uint8_t slot = 1; slot < AIR_LOG_SLOTS_PER_SECTOR; slot += 16) {
            unsigned batch = AIR_LOG_SLOTS_PER_SECTOR - slot;
            if (batch > 16) batch = 16;
            if (esp_partition_read(s_part, base + (size_t)slot * AIR_LOG_REC_SIZE,
                                   chunk, batch * AIR_LOG_REC_SIZE) != ESP_OK) break;
            for (unsigned k = 0; k < batch; ++k) {
                const uint8_t *raw = chunk + k * AIR_LOG_REC_SIZE;
                if (slot_is_erased(raw)) {
                    if (first_erased == AIR_LOG_SLOTS_PER_SECTOR) first_erased = (uint8_t)(slot + k);
                } else {
                    const air_diag_flash_rec_t *rec = (const air_diag_flash_rec_t *)raw;
                    if (rec_is_valid(rec)) ++valid;
                    /* Non-erased torn slot moves the write cursor past it safely. */
                    if (is_newest && first_erased != AIR_LOG_SLOTS_PER_SECTOR)
                        first_erased = AIR_LOG_SLOTS_PER_SECTOR;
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

static void migrate_legacy_nvs_locked(void)
{
    air_diag_store_t *legacy = calloc(1, sizeof(air_diag_store_t));
    if (!legacy) return;
    nvs_handle_t nvs;
    bool loaded = false;
    if (nvs_open("airdiag", NVS_READONLY, &nvs) == ESP_OK) {
        size_t size = sizeof(*legacy);
        if (nvs_get_blob(nvs, "samples", legacy, &size) == ESP_OK &&
            size == sizeof(*legacy) && legacy->version == AIR_DIAG_VERSION &&
            legacy->count <= AIR_DIAG_POINTS && legacy->head < AIR_DIAG_POINTS) {
            loaded = legacy->count > 0;
        }
        nvs_close(nvs);
    }
    if (loaded) {
        unsigned migrated = 0;
        unsigned first = (legacy->head + AIR_DIAG_POINTS - legacy->count) % AIR_DIAG_POINTS;
        for (unsigned i = 0; i < legacy->count; ++i) {
            air_diag_point_t p = legacy->points[(first + i) % AIR_DIAG_POINTS];
            if (part_append_locked(&p) == ESP_OK) ++migrated;
            else break;
        }
        if (migrated == legacy->count) {
            nvs_handle_t rw;
            if (nvs_open("airdiag", NVS_READWRITE, &rw) == ESP_OK) {
                nvs_erase_key(rw, "samples");
                nvs_commit(rw);
                nvs_close(rw);
            }
            ESP_LOGI(TAG, "migrated %u legacy NVS samples into airlog partition (freed ~2.8 KB NVS)", migrated);
        } else {
            ESP_LOGW(TAG, "legacy NVS migration stopped at %u/%u", migrated, legacy->count);
        }
    }
    free(legacy);
}

void air_diag_init(void)
{
    lock_diag();
    if (s_inited) {
        unlock_diag();
        return;
    }
    const esp_partition_t *part = esp_partition_find_first(
        ESP_PARTITION_TYPE_DATA, ESP_PARTITION_SUBTYPE_ANY, "airlog");
    if (part && part->size >= AIR_LOG_SECTOR_SIZE * 2u) {
        s_part = part;
        unsigned secs = part->size / AIR_LOG_SECTOR_SIZE;
        if (secs > AIR_LOG_MAX_SECTORS) secs = AIR_LOG_MAX_SECTORS;
        s_num_sectors = (uint8_t)secs;
        part_scan_locked();
        if (s_total_count == 0) {
            migrate_legacy_nvs_locked();
        }
        s_inited = true;
        ESP_LOGI(TAG, "airlog Flash ring: %u / %u samples (%u sectors, 0 B heap)",
                 s_total_count, (unsigned)((s_num_sectors - 1u) * AIR_LOG_RECS_PER_SECTOR),
                 (unsigned)s_num_sectors);
        unlock_diag();
        return;
    }

    /* Fallback for older partition tables without "airlog". */
    s_part = NULL;
    if (!s_store_ptr) {
        s_store_ptr = calloc(1, sizeof(air_diag_store_t));
        if (!s_store_ptr) {
            unlock_diag();
            return;
        }
        s_store_ptr->version = AIR_DIAG_VERSION;
    }
    nvs_handle_t nvs;
    if (nvs_open("airdiag", NVS_READONLY, &nvs) == ESP_OK) {
        size_t size = sizeof(s_store);
        if (nvs_get_blob(nvs, "samples", &s_store, &size) != ESP_OK ||
            size != sizeof(s_store) || s_store.version != AIR_DIAG_VERSION ||
            s_store.count > AIR_DIAG_POINTS || s_store.head >= AIR_DIAG_POINTS) {
            memset(&s_store, 0, sizeof(s_store));
            s_store.version = AIR_DIAG_VERSION;
        }
        nvs_close(nvs);
    }
    s_inited = true;
    ESP_LOGI(TAG, "NVS fallback diagnostics: restored %u / %u samples",
             s_store.count, AIR_DIAG_POINTS);
    unlock_diag();
}

bool air_diag_using_partition(void)
{
    lock_diag();
    bool yes = s_part != NULL;
    unlock_diag();
    return yes;
}

unsigned air_diag_capacity(void)
{
    lock_diag();
    unsigned cap = s_part ? (unsigned)((s_num_sectors - 1u) * AIR_LOG_RECS_PER_SECTOR) : AIR_DIAG_POINTS;
    unlock_diag();
    return cap;
}

unsigned air_diag_count(void)
{
    lock_diag();
    unsigned count = s_part ? s_total_count : (s_store_ptr ? s_store.count : 0u);
    unlock_diag();
    return count;
}

esp_err_t air_diag_append_point(const air_diag_point_t *point)
{
    if (!point) return ESP_ERR_INVALID_ARG;
    lock_diag();
    esp_err_t err;
    if (s_part) {
        err = part_append_locked(point);
    } else {
        nvs_append_locked(point);
        err = nvs_save_locked();
    }
    unlock_diag();
    return err;
}

bool air_diag_get(unsigned oldest_index, air_diag_point_t *out)
{
    if (!out) return false;
    lock_diag();
    if (!s_part) {
        bool found = s_store_ptr && oldest_index < s_store.count;
        if (found) {
            unsigned first = (s_store.head + AIR_DIAG_POINTS - s_store.count) % AIR_DIAG_POINTS;
            *out = s_store.points[(first + oldest_index) % AIR_DIAG_POINTS];
        }
        unlock_diag();
        return found;
    }
    if (oldest_index >= s_total_count) {
        unlock_diag();
        return false;
    }
    unsigned remain = oldest_index;
    unsigned sec_idx = 0;
    while (sec_idx < s_sector_num && remain >= s_sector_counts[sec_idx]) {
        remain -= s_sector_counts[sec_idx];
        ++sec_idx;
    }
    if (sec_idx >= s_sector_num) {
        unlock_diag();
        return false;
    }
    uint8_t sec = s_sector_order[sec_idx];
    size_t base = (size_t)sec * AIR_LOG_SECTOR_SIZE;
    bool ok = false;
    /* Fast path: clean sector with no skipped torn slots. */
    if (s_sector_counts[sec_idx] == AIR_LOG_RECS_PER_SECTOR) {
        air_diag_flash_rec_t rec;
        if (esp_partition_read(s_part, base + (size_t)(1u + remain) * AIR_LOG_REC_SIZE,
                               &rec, sizeof(rec)) == ESP_OK && rec_is_valid(&rec)) {
            rec_to_point(&rec, out);
            ok = true;
        }
    }
    /* General path: walk valid slots in this sector to handle partial/torn sectors. */
    if (!ok) {
        uint8_t chunk[16 * AIR_LOG_REC_SIZE];
        unsigned seen = 0;
        for (uint8_t slot = 1; slot < AIR_LOG_SLOTS_PER_SECTOR && !ok; slot += 16) {
            unsigned batch = AIR_LOG_SLOTS_PER_SECTOR - slot;
            if (batch > 16) batch = 16;
            if (esp_partition_read(s_part, base + (size_t)slot * AIR_LOG_REC_SIZE,
                                   chunk, batch * AIR_LOG_REC_SIZE) != ESP_OK) break;
            for (unsigned k = 0; k < batch; ++k) {
                const uint8_t *raw = chunk + k * AIR_LOG_REC_SIZE;
                if (slot_is_erased(raw)) continue;
                const air_diag_flash_rec_t *rec = (const air_diag_flash_rec_t *)raw;
                if (!rec_is_valid(rec)) continue;
                if (seen == remain) {
                    rec_to_point(rec, out);
                    ok = true;
                    break;
                }
                ++seen;
            }
        }
    }
    unlock_diag();
    return ok;
}

esp_err_t air_diag_erase_all(void)
{
    lock_diag();
    esp_err_t err = ESP_OK;
    const esp_partition_t *part = s_part ? s_part : esp_partition_find_first(
        ESP_PARTITION_TYPE_DATA, ESP_PARTITION_SUBTYPE_ANY, "airlog");
    if (part) {
        err = esp_partition_erase_range(part, 0, part->size);
        s_sector_num = 0;
        s_active_sector = 0;
        s_write_slot = AIR_LOG_SLOTS_PER_SECTOR;
        s_max_seq = 0;
        s_total_count = 0;
    }
    if (s_store_ptr) {
        memset(&s_store, 0, sizeof(s_store));
        s_store.version = AIR_DIAG_VERSION;
    }
    nvs_handle_t nvs;
    if (nvs_open("airdiag", NVS_READWRITE, &nvs) == ESP_OK) {
        nvs_erase_all(nvs);
        nvs_commit(nvs);
        nvs_close(nvs);
    }
    unlock_diag();
    return err;
}

void air_diag_poll(const air_diag_input_t *in)
{
    if (!in) return;
    if (!s_started) {
        s_started = true;
        s_start_ms = s_last_ms = in->now_ms;
        s_previous_sleep_ms = in->actual_sleep_ms;
        s_previous_keys = in->keys_total;
        s_previous_ble_events = in->ble_events;
        s_previous_ble_failures = in->ble_failures;
        return;
    }
    uint32_t dt = in->now_ms - s_last_ms;
    s_last_ms = in->now_ms;
    if (dt > 65000u) dt = 65000u; /* tolerate 30 s event-driven battery standby polls */
    if (in->sleep_eligible) s_eligible_ms += dt;
    if (in->led_locked) s_led_lock_ms += dt;
    if (in->wifi_on) s_wifi_ms += dt;
    if (in->usb_connected) s_usb_ms += dt;
    uint32_t slept = in->actual_sleep_ms - s_previous_sleep_ms;
    s_previous_sleep_ms = in->actual_sleep_ms;
    if (slept <= 65000u) s_sleep_ms += slept;
    if ((uint32_t)(in->now_ms - s_start_ms) < AIR_DIAG_INTERVAL_MS) return;

    air_diag_point_t point = {
        .minute = in->minute,
        .battery_mv = in->battery_mv < 0 ? -1 :
                      in->battery_mv > INT16_MAX ? INT16_MAX : (int16_t)in->battery_mv,
        .soc = in->soc < 0 || in->soc > 100 ? 255 : (uint8_t)in->soc,
        .voltage_soc = in->voltage_soc < 0 || in->voltage_soc > 100 ? 255 : (uint8_t)in->voltage_soc,
        .charge_state = in->charge_state,
        .flags = (in->radio_ble ? AIR_DIAG_BLE_MODE : 0) |
                 (in->usb_connected ? AIR_DIAG_USB : 0) |
                 (in->uncertain_time ? AIR_DIAG_TIME_UNCERTAIN : 0),
        .auto_sleep_s = clamp_u16(s_sleep_ms / 1000u),
        .eligible_s = clamp_u16(s_eligible_ms / 1000u),
        .led_lock_s = clamp_u16(s_led_lock_ms / 1000u),
        .wifi_on_s = clamp_u16(s_wifi_ms / 1000u),
        .usb_s = clamp_u16(s_usb_ms / 1000u),
        .key_events = clamp_u16(in->keys_total - s_previous_keys),
        .ble_events = clamp_u16(in->ble_events - s_previous_ble_events),
        .ble_failures = clamp_u16(in->ble_failures - s_previous_ble_failures),
    };
    esp_err_t err = air_diag_append_point(&point);
    s_start_ms = in->now_ms;
    s_eligible_ms = s_led_lock_ms = s_wifi_ms = s_usb_ms = s_sleep_ms = 0;
    s_previous_keys = in->keys_total;
    s_previous_ble_events = in->ble_events;
    s_previous_ble_failures = in->ble_failures;

    if (err == ESP_OK) {
        ESP_LOGI(TAG, "30-min sample: mv=%d soc=%u ocv=%u actual_sleep=%us eligible=%us "
                      "led_lock=%us wifi=%us usb=%us keys=%u ble=%u failures=%u",
                 point.battery_mv, point.soc, point.voltage_soc, point.auto_sleep_s,
                 point.eligible_s, point.led_lock_s, point.wifi_on_s, point.usb_s,
                 point.key_events, point.ble_events, point.ble_failures);
    }
}
