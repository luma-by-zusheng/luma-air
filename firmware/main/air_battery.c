#include "air_battery.h"
#include "air_battery_soc.h"
#include "air_battery_sampling.h"
#include "air_battery_ocv.h"

#include "board_pins.h"
#include "driver/gpio.h"
#include "driver/usb_serial_jtag.h"
#include "esp_adc/adc_cali.h"
#include "esp_adc/adc_cali_scheme.h"
#include "esp_adc/adc_oneshot.h"
#include "esp_log.h"
#include "esp_rom_sys.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "nvs.h"
#include <time.h>

static const char *TAG = "air_battery";

/* --- First-article calibration knobs -------------------------------------
   Both default to a neutral value. They exist so a bench measurement can be
   trimmed against a multimeter without touching the sampling code. */
/* Added to the measured pack voltage while discharging, before the OCV lookup,
   to make up for IR drop under load. 0 keeps the terminal voltage as measured;
   the OCV curve already under-reads under load, which is the safe direction. */
#define AIR_BATT_LOAD_COMP_MV 0
/* Modest IR-sag compensation while Wi-Fi radio is actively ON (~20-25 mV on
   the 400 mAh LiPo under bursty TX/RX). Applied only to displayed OCV lookup,
   never to raw low-voltage safety thresholds or charging state. */
#define AIR_BATT_RADIO_LOAD_COMP_MV 22
/* Divider trim in parts per million. 1000000 is exactly 1M/1M as drawn; the
   1% resistor tolerance alone is 10000 ppm. */
#define AIR_BATT_DIVIDER_TRIM_PPM 1000000

/* Eight ADC reads per scheduled sample. The elapsed-time filter preserves the
   original ~4 s smoothing under 500 ms active / 2 s standby sampling. */
#define AIR_BATT_SAMPLES 8

/* A /CHRG + /STDBY combination the datasheet does not allow is treated as a
   transient first; only a sustained one is reported as a fault. */
#define AIR_BATT_FAULT_POLLS 10

/* Track the voltage after the charger reports termination.
   With USB attached it is slightly above rested OCV (~10-15 mV), so the
   upper-end calibration subtracts a 15 mV rest offset and never touches
   voltages at or below 3850 mV. */
#define AIR_BATT_FULL_SETTLE_MS 60000u
#define AIR_BATT_FIRST_ANCHOR_SETTLE_MS 15000u
/* Filter implausible readings while tolerating 1M/1M divider + C3 ADC spread. */
#define AIR_BATT_ANCHOR_MIN_MV 4050
#define AIR_BATT_ANCHOR_MAX_MV 4300
/* A new anchor moves a quarter of the way, so one odd reading cannot move it. */
#define AIR_BATT_ANCHOR_SHIFT 2
/* NVS writes are wear-limited: at most one every 15 minutes, plus one per
   completed charge session or first learned full anchor. */
#define AIR_BATT_SAVE_INTERVAL_MS 900000u
/* Allow 30 s event-driven standby intervals while bounding stalled loops. */
#define AIR_BATT_MAX_POLL_GAP_MS 65000u

#define AIR_BATT_HIST_VERSION 1u
#define AIR_BATT_SOC_VERSION 2u

typedef struct {
    uint32_t version;
    uint32_t charge_sessions;
    uint32_t charge_minutes;
    uint32_t discharge_minutes;
    int32_t min_mv;
    int32_t max_mv;
    int32_t full_mv;
    uint32_t calibrations;
} stored_history_t;

typedef struct {
    uint32_t version;
    int16_t mv;
    int8_t percent;
    uint8_t state;
} stored_soc_t;

/* The v2 blob is 788 bytes including C struct alignment; the curve still
   shares the existing 15-minute NVS write budget with aggregate history. */
#define AIR_BATT_TREND_INTERVAL_MS (AIR_BATT_TREND_INTERVAL_MIN * 60u * 1000u)
#define AIR_BATT_TREND_UNKNOWN_PCT 255

static adc_oneshot_unit_handle_t s_adc;
static adc_cali_handle_t s_adc_cali;
static adc_channel_t s_adc_channel;

static portMUX_TYPE s_lock = portMUX_INITIALIZER_UNLOCKED;
static air_batt_status_t s_status = {
    .raw = -1, .mv = -1, .mv_smooth = -1, .percent = -1, .ocv_percent = -1,
    .state = AIR_BATT_STATE_UNAVAILABLE, .level = AIR_BATT_LEVEL_NORMAL,
    .chrg_n = 1, .stdby_n = 1,
};
static uint32_t s_fault_polls;
static air_batt_protection_t s_protection;
static bool s_started;

static air_batt_history_t s_history = {
    .min_mv = -1, .max_mv = -1, .full_mv = -1,
};
static uint32_t s_charge_gap_ms, s_discharge_gap_ms;
static uint32_t s_full_since_ms;
static uint32_t s_last_poll_ms;
static uint32_t s_saved_ms;
static bool s_history_dirty;
static bool s_full_counted;
static air_batt_soc_filter_t s_soc = {.percent = -1};
static stored_soc_t s_soc_checkpoint;
static bool s_soc_restore_pending;
static bool s_soc_restored;

static air_batt_trend_clock_t s_trend;
static uint32_t s_trend_ms;

static esp_err_t init_adc(void)
{
    adc_unit_t unit;
    esp_err_t err = adc_oneshot_io_to_channel(AIR_GPIO_BATT_ADC, &unit, &s_adc_channel);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "battery pin has no ADC channel: %s", esp_err_to_name(err));
        return err;
    }
    if (unit != ADC_UNIT_1) {
        /* ADC2 cannot be used while Wi-Fi runs, so a battery pin there could
           never be sampled during normal operation. */
        ESP_LOGE(TAG, "battery ADC is not on ADC1");
        return ESP_ERR_INVALID_ARG;
    }
    adc_oneshot_unit_init_cfg_t unit_cfg = {.unit_id = unit};
    err = adc_oneshot_new_unit(&unit_cfg, &s_adc);
    if (err != ESP_OK) return err;
    adc_oneshot_chan_cfg_t channel_cfg = {
        .bitwidth = ADC_BITWIDTH_DEFAULT,
        .atten = ADC_ATTEN_DB_12,
    };
    err = adc_oneshot_config_channel(s_adc, s_adc_channel, &channel_cfg);
    if (err != ESP_OK) {
        adc_oneshot_del_unit(s_adc);
        s_adc = NULL;
        return err;
    }

#if ADC_CALI_SCHEME_CURVE_FITTING_SUPPORTED
    adc_cali_curve_fitting_config_t cal_cfg = {
        .unit_id = unit, .chan = s_adc_channel,
        .atten = ADC_ATTEN_DB_12, .bitwidth = ADC_BITWIDTH_DEFAULT,
    };
    err = adc_cali_create_scheme_curve_fitting(&cal_cfg, &s_adc_cali);
#elif ADC_CALI_SCHEME_LINE_FITTING_SUPPORTED
    adc_cali_line_fitting_config_t cal_cfg = {
        .unit_id = unit, .chan = s_adc_channel,
        .atten = ADC_ATTEN_DB_12, .bitwidth = ADC_BITWIDTH_DEFAULT,
    };
    err = adc_cali_create_scheme_line_fitting(&cal_cfg, &s_adc_cali);
#else
    err = ESP_ERR_NOT_SUPPORTED;
#endif
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "ADC calibration unavailable: %s; raw code only", esp_err_to_name(err));
        s_adc_cali = NULL;
    }
    return ESP_OK;
}

static bool sample_adc(int *raw, int *mv)
{
    *raw = -1;
    *mv = -1;
    if (!s_adc) return false;
    int sum = 0;
    for (int i = 0; i < AIR_BATT_SAMPLES; ++i) {
        int value;
        if (adc_oneshot_read(s_adc, s_adc_channel, &value) != ESP_OK) return false;
        sum += value;
    }
    *raw = sum / AIR_BATT_SAMPLES;
    if (!s_adc_cali) return false;
    int pin_mv;
    if (adc_cali_raw_to_voltage(s_adc_cali, *raw, &pin_mv) != ESP_OK) return false;
    int64_t upper = AIR_BATT_DIVIDER_UPPER_OHM + AIR_BATT_DIVIDER_LOWER_OHM;
    *mv = (int)((int64_t)pin_mv * upper * AIR_BATT_DIVIDER_TRIM_PPM /
                ((int64_t)AIR_BATT_DIVIDER_LOWER_OHM * 1000000));
    return true;
}

static void init_charger_pins(bool charge_enabled)
{
    /* Program the saved policy before releasing any hold from reserve sleep.
       The external pull-down keeps CE off on a regular cold boot. */
    ESP_ERROR_CHECK(gpio_set_level(AIR_GPIO_CHG_EN, charge_enabled ? 1 : 0));
    gpio_config_t enable = {
        .pin_bit_mask = 1ULL << AIR_GPIO_CHG_EN,
        .mode = GPIO_MODE_OUTPUT,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .pull_up_en = GPIO_PULLUP_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    ESP_ERROR_CHECK(gpio_config(&enable));
    gpio_deep_sleep_hold_dis();
    ESP_ERROR_CHECK(gpio_hold_dis(AIR_GPIO_CHG_EN));
    /* CONFIG_ESP_SLEEP_GPIO_RESET_WORKAROUND is default-on for the C3 and pulls
       in PM_SLP_DISABLE_GPIO, so automatic light sleep isolates every pad. CE
       would then float down onto the external pull-down and charging would stop
       for as long as the device sleeps. Clearing SLP_SEL on this pad keeps the
       driven level; it is the same mechanism IDF uses to keep wake pins alive. */
    esp_err_t err = gpio_sleep_sel_dis(AIR_GPIO_CHG_EN);
    if (err != ESP_OK) ESP_LOGW(TAG, "CE cannot be held through light sleep: %s", esp_err_to_name(err));

    gpio_config_t status = {
        .pin_bit_mask = (1ULL << AIR_GPIO_CHG_CHRG_N) | (1ULL << AIR_GPIO_CHG_STDBY_N),
        .mode = GPIO_MODE_INPUT,
        .pull_up_en = GPIO_PULLUP_ENABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    ESP_ERROR_CHECK(gpio_config(&status));
}

static uint32_t now_ms(void)
{
    return (uint32_t)(esp_timer_get_time() / 1000);
}

static uint32_t uptime_minute(void)
{
    return (uint32_t)(esp_timer_get_time() / 60000000ull);
}

static uint32_t epoch_minute(void)
{
    time_t now = time(NULL);
    return now >= 1704067200 ? (uint32_t)(now / 60) : 0;
}

static void history_load(void)
{
    nvs_handle_t handle;
    if (nvs_open("airbatt", NVS_READONLY, &handle) != ESP_OK) return;
    stored_history_t stored = {0};
    size_t size = sizeof(stored);
    if (nvs_get_blob(handle, "history", &stored, &size) == ESP_OK &&
        size == sizeof(stored) && stored.version == AIR_BATT_HIST_VERSION) {
        s_history.charge_sessions = stored.charge_sessions;
        s_history.charge_minutes = stored.charge_minutes;
        s_history.discharge_minutes = stored.discharge_minutes;
        s_history.min_mv = stored.min_mv > 0 ? (int)stored.min_mv : -1;
        s_history.max_mv = stored.max_mv > 0 ? (int)stored.max_mv : -1;
        s_history.full_mv = stored.full_mv > 0 ? (int)stored.full_mv : -1;
        s_history.calibrations = stored.calibrations;
        ESP_LOGI(TAG, "history: %lu sessions, %lu charge min, anchor %d mV",
                 (unsigned long)s_history.charge_sessions,
                 (unsigned long)s_history.charge_minutes, s_history.full_mv);
    }
    size = sizeof(s_soc_checkpoint);
    if (nvs_get_blob(handle, "soc", &s_soc_checkpoint, &size) == ESP_OK &&
        size == sizeof(s_soc_checkpoint) && s_soc_checkpoint.version == AIR_BATT_SOC_VERSION &&
        s_soc_checkpoint.percent >= 0 && s_soc_checkpoint.percent <= 100)
        s_soc_restore_pending = true;
    nvs_close(handle);
}

static void trend_load(void)
{
    nvs_handle_t handle;
    if (nvs_open("airbatt", NVS_READONLY, &handle) != ESP_OK) return;
    air_batt_trend_storage_t stored = {0};
    size_t size = sizeof(stored);
    if (nvs_get_blob(handle, "trend", &stored, &size) == ESP_OK &&
        air_batt_trend_restore(&s_trend, &stored, size))
        ESP_LOGI(TAG, "restored %u battery trend points", s_trend.count);
    nvs_close(handle);
}

static void history_save(void)
{
    stored_history_t stored = {
        .version = AIR_BATT_HIST_VERSION,
        .charge_sessions = s_history.charge_sessions,
        .charge_minutes = s_history.charge_minutes,
        .discharge_minutes = s_history.discharge_minutes,
        .min_mv = s_history.min_mv,
        .max_mv = s_history.max_mv,
        .full_mv = s_history.full_mv,
        .calibrations = s_history.calibrations,
    };
    air_batt_trend_storage_t trend_stored;
    air_batt_trend_snapshot(&s_trend, uptime_minute(), epoch_minute(), &trend_stored);
    stored_soc_t soc = {.version = AIR_BATT_SOC_VERSION, .mv = (int16_t)s_status.mv_smooth,
                        .percent = (int8_t)s_status.percent, .state = s_status.state};
    nvs_handle_t handle;
    if (nvs_open("airbatt", NVS_READWRITE, &handle) != ESP_OK) return;
    esp_err_t err = nvs_set_blob(handle, "history", &stored, sizeof(stored));
    if (err == ESP_OK) err = nvs_set_blob(handle, "trend", &trend_stored, sizeof(trend_stored));
    if (err == ESP_OK && soc.mv > 0 && soc.percent >= 0)
        err = nvs_set_blob(handle, "soc", &soc, sizeof(soc));
    if (err == ESP_OK) err = nvs_commit(handle);
    nvs_close(handle);
    if (err != ESP_OK) ESP_LOGW(TAG, "battery history not saved: %s", esp_err_to_name(err));
    else s_history_dirty = false;
}

esp_err_t air_battery_start(bool charge_enabled)
{
    init_charger_pins(charge_enabled);
    if (init_adc() != ESP_OK) {
        ESP_LOGW(TAG, "battery sampling unavailable; charge state still tracked");
        s_adc = NULL;
    }
    s_started = true;
    history_load();
    trend_load();
    s_last_poll_ms = now_ms();
    s_saved_ms = s_last_poll_ms;
    portENTER_CRITICAL(&s_lock);
    s_status.charge_enabled = charge_enabled;
    portEXIT_CRITICAL(&s_lock);
    ESP_LOGI(TAG, "charging %s at boot", charge_enabled ? "enabled" : "disabled");
    return ESP_OK;
}

bool air_battery_external_power(void)
{
    return usb_serial_jtag_is_connected() || gpio_get_level(AIR_GPIO_CHG_CHRG_N) == 0 ||
           gpio_get_level(AIR_GPIO_CHG_STDBY_N) == 0;
}

bool air_battery_fast_external_power(bool check_usb_jtag)
{
    gpio_config_t status = {
        .pin_bit_mask = (1ULL << AIR_GPIO_CHG_CHRG_N) | (1ULL << AIR_GPIO_CHG_STDBY_N),
        .mode = GPIO_MODE_INPUT,
        .pull_up_en = GPIO_PULLUP_ENABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    gpio_config(&status);
    /* Deterministic settle delay independent of CONFIG_FREERTOS_HZ
       (pdMS_TO_TICKS(5) truncates to 0 ticks at 100 Hz). */
    esp_rom_delay_us(2000);
    if (gpio_get_level(AIR_GPIO_CHG_CHRG_N) == 0 ||
        gpio_get_level(AIR_GPIO_CHG_STDBY_N) == 0) {
        return true;
    }
    if (!check_usb_jtag) return false;
    /* Only when charging is disabled (CE=LOW -> /CHRG and /STDBY are high-Z)
       do we fall back to USB-Serial-JTAG SOF detection. ESP-IDF initializes
       usb_serial_jtag_is_connected() to true until at least
       (ALLOWED_NO_SOF_TICKS + 1) FreeRTOS ticks elapse without SOF, so wait
       at least 50 ms + 3 full ticks before trusting it. */
    vTaskDelay(pdMS_TO_TICKS(50) + 3);
    return usb_serial_jtag_is_connected();
}

bool air_battery_quick_sample_mv(int *out_mv)
{
    if (!out_mv) return false;
    *out_mv = -1;
    if (s_adc) {
        int raw = -1;
        return sample_adc(&raw, out_mv) && *out_mv > 0;
    }
    adc_unit_t unit;
    adc_channel_t channel;
    if (adc_oneshot_io_to_channel(AIR_GPIO_BATT_ADC, &unit, &channel) != ESP_OK || unit != ADC_UNIT_1)
        return false;
    adc_oneshot_unit_handle_t adc = NULL;
    adc_cali_handle_t cali = NULL;
    adc_oneshot_unit_init_cfg_t unit_cfg = {.unit_id = unit};
    if (adc_oneshot_new_unit(&unit_cfg, &adc) != ESP_OK) return false;
    adc_oneshot_chan_cfg_t chan_cfg = {.bitwidth = ADC_BITWIDTH_DEFAULT, .atten = ADC_ATTEN_DB_12};
    bool ok = adc_oneshot_config_channel(adc, channel, &chan_cfg) == ESP_OK;
    if (ok) {
#if ADC_CALI_SCHEME_CURVE_FITTING_SUPPORTED
        adc_cali_curve_fitting_config_t cal_cfg = {
            .unit_id = unit, .chan = channel,
            .atten = ADC_ATTEN_DB_12, .bitwidth = ADC_BITWIDTH_DEFAULT,
        };
        if (adc_cali_create_scheme_curve_fitting(&cal_cfg, &cali) != ESP_OK) cali = NULL;
#elif ADC_CALI_SCHEME_LINE_FITTING_SUPPORTED
        adc_cali_line_fitting_config_t cal_cfg = {
            .unit_id = unit, .chan = channel,
            .atten = ADC_ATTEN_DB_12, .bitwidth = ADC_BITWIDTH_DEFAULT,
        };
        if (adc_cali_create_scheme_line_fitting(&cal_cfg, &cali) != ESP_OK) cali = NULL;
#endif
        esp_rom_delay_us(5000);
        int sum = 0;
        for (int i = 0; i < AIR_BATT_SAMPLES; ++i) {
            int value = 0;
            if (adc_oneshot_read(adc, channel, &value) != ESP_OK) { ok = false; break; }
            sum += value;
        }
        int pin_mv = 0;
        if (ok && cali && adc_cali_raw_to_voltage(cali, sum / AIR_BATT_SAMPLES, &pin_mv) == ESP_OK) {
            int64_t upper = AIR_BATT_DIVIDER_UPPER_OHM + AIR_BATT_DIVIDER_LOWER_OHM;
            *out_mv = (int)((int64_t)pin_mv * upper * AIR_BATT_DIVIDER_TRIM_PPM /
                            ((int64_t)AIR_BATT_DIVIDER_LOWER_OHM * 1000000));
            ok = *out_mv > 0;
        } else {
            ok = false;
        }
    }
#if ADC_CALI_SCHEME_CURVE_FITTING_SUPPORTED
    if (cali) adc_cali_delete_scheme_curve_fitting(cali);
#elif ADC_CALI_SCHEME_LINE_FITTING_SUPPORTED
    if (cali) adc_cali_delete_scheme_line_fitting(cali);
#endif
    adc_oneshot_del_unit(adc);
    return ok;
}

void air_battery_record_deep_sleep(uint32_t elapsed_min, int last_mv, int last_soc)
{
    if (!s_started) return;
    uint32_t trend_now = uptime_minute();
    portENTER_CRITICAL(&s_lock);
    if (elapsed_min > 0) {
        s_history.discharge_minutes += elapsed_min;
        s_trend.base_minute += elapsed_min;
        if (s_trend.saved_epoch_minute != 0) s_trend.saved_epoch_minute += elapsed_min;
        s_history_dirty = true;
    }
    if (last_mv >= AIR_BATT_PRESENT_MV && last_soc >= 0 && last_soc <= 100) {
        if (s_status.mv_smooth < 0) s_status.mv_smooth = last_mv;
        if (s_status.mv < 0) s_status.mv = last_mv;
        if (s_status.percent < 0) s_status.percent = last_soc;
        if (s_status.state == AIR_BATT_STATE_UNAVAILABLE) s_status.state = AIR_BATT_STATE_DISCHARGING;
        air_batt_trend_append(&s_trend, trend_now, (uint8_t)last_soc, AIR_BATT_STATE_DISCHARGING);
        s_history_dirty = true;
    }
    portEXIT_CRITICAL(&s_lock);
    if (s_history_dirty) {
        history_save();
        s_saved_ms = now_ms();
    }
}

void air_battery_seed_rtc_soc(int saved_soc, int saved_mv, uint8_t saved_state)
{
    if (saved_soc >= 0 && saved_soc <= 100 && saved_mv >= 3200 && saved_mv <= 4350 &&
        (saved_state == AIR_BATT_STATE_DISCHARGING || saved_state == AIR_BATT_STATE_FULL)) {
        s_soc_checkpoint = (stored_soc_t){
            .version = AIR_BATT_SOC_VERSION,
            .mv = (int16_t)saved_mv,
            .percent = (int8_t)saved_soc,
            .state = saved_state,
        };
        s_soc_restore_pending = true;
    }
}

bool air_battery_boot_critical(void)
{
    /* Qualify a genuinely low cell before the radio can add a load step. */
    for (int i = 0; i < 3; ++i) {
        int raw, mv;
        bool valid = sample_adc(&raw, &mv);
        if (!valid || !air_batt_boot_protect(false, air_battery_external_power(), mv)) return false;
        if (i < 2) vTaskDelay(pdMS_TO_TICKS(30));
    }
    return true;
}

void air_battery_hold_charge_for_deep_sleep(void)
{
    esp_err_t err = gpio_hold_en(AIR_GPIO_CHG_EN);
    if (err == ESP_OK) gpio_deep_sleep_hold_en();
    else ESP_LOGE(TAG, "CE sleep hold failed: %s", esp_err_to_name(err));
}

void air_battery_poll(bool radio_off)
{
    if (!s_started) return;

    uint32_t now = now_ms();
    uint32_t elapsed = s_last_poll_ms ? now - s_last_poll_ms : 0;
    int chrg = gpio_get_level(AIR_GPIO_CHG_CHRG_N);
    int stdby = gpio_get_level(AIR_GPIO_CHG_STDBY_N);

    bool charge_enabled;
    uint8_t prev_state;
    int prev_smooth;
    int prev_chrg, prev_stdby;
    int full_mv;
    uint8_t prev_level;
    uint32_t prev_fault;
    portENTER_CRITICAL(&s_lock);
    charge_enabled = s_status.charge_enabled;
    prev_state = s_status.state;
    prev_smooth = s_status.mv_smooth;
    prev_chrg = s_status.chrg_n;
    prev_stdby = s_status.stdby_n;
    full_mv = s_history.full_mv;
    prev_level = s_status.level;
    prev_fault = s_fault_polls;
    portEXIT_CRITICAL(&s_lock);

    if (!air_batt_sample_due(elapsed, radio_off,
            prev_state == AIR_BATT_STATE_DISCHARGING,
            prev_level == AIR_BATT_LEVEL_NORMAL, prev_smooth,
            chrg != prev_chrg || stdby != prev_stdby)) return;
    s_last_poll_ms = now;
    if (elapsed > AIR_BATT_MAX_POLL_GAP_MS) elapsed = AIR_BATT_MAX_POLL_GAP_MS;

    int raw = -1, mv = -1;
    bool have_mv = sample_adc(&raw, &mv);

    int smooth = prev_smooth;
    if (have_mv) smooth = air_batt_ema(prev_smooth, mv, elapsed);
    bool have_voltage = smooth >= 0;
    bool present = have_voltage && smooth >= AIR_BATT_PRESENT_MV;

    /* Datasheet truth table, with TEMP tied to GND so no temperature fault can
       appear: /CHRG low is "charging", /STDBY low is "charge terminated", and
       both high is the idle case (no input, or CE held low). Both low is not a
       defined steady state. */
    uint8_t state;
    bool invalid_pins = false;
    if (chrg == 0 && stdby == 1) state = AIR_BATT_STATE_CHARGING;
    else if (chrg == 1 && stdby == 0) state = AIR_BATT_STATE_FULL;
    else if (chrg == 1 && stdby == 1) state = AIR_BATT_STATE_DISCHARGING;
    else { invalid_pins = true; state = prev_state; }
    uint32_t fault_polls = invalid_pins ? prev_fault + 1 : 0;
    if (invalid_pins && fault_polls >= AIR_BATT_FAULT_POLLS) state = AIR_BATT_STATE_FAULT;
    /* A plausible pack voltage is required for any charge verdict: a pack that
       is absent, reversed or dead cannot be charging or full. */
    if (!present && state != AIR_BATT_STATE_FAULT) state = AIR_BATT_STATE_UNAVAILABLE;

    /* Either status pin being pulled low requires the charger to be powered, so
       it proves input power. With CE held low the pins go high impedance and
       this reads false even with a cable attached - there is no VBUS sense pad
       on this board to do better. */
    bool usb_present = chrg == 0 || stdby == 0;

    bool charging = state == AIR_BATT_STATE_CHARGING || state == AIR_BATT_STATE_FULL;
    int percent = -1;
    if (present) {
        int load_comp = charging ? 0 : (radio_off ? AIR_BATT_LOAD_COMP_MV : AIR_BATT_LOAD_COMP_MV + AIR_BATT_RADIO_LOAD_COMP_MV);
        int ocv_mv = smooth + load_comp;
        /* Bounded upper-end calibration (>3850 mV only) anchored to this board's
           observed full termination voltage, leaving mid/low voltage raw. */
        int fresh = air_batt_ocv_percent_calibrated(ocv_mv, full_mv);
        if (s_soc_restore_pending) {
            s_soc_restore_pending = false;
            if (air_batt_soc_can_restore(s_soc_checkpoint.percent, s_soc_checkpoint.mv,
                    s_soc_checkpoint.state, fresh, smooth, state)) {
                s_soc.percent = s_soc_checkpoint.percent;
                s_soc_restored = true;
                ESP_LOGI(TAG, "SOC restored: saved=%d%% @%dmV now=%dmV OCV=%d%%",
                         s_soc.percent, s_soc_checkpoint.mv, smooth, fresh);
            } else ESP_LOGI(TAG, "SOC checkpoint rejected: state=%d now=%dmV OCV=%d%%",
                           state, smooth, fresh);
        }
        percent = air_batt_soc_step(&s_soc, fresh, smooth, state, elapsed);
        portENTER_CRITICAL(&s_lock);
        s_status.ocv_percent = fresh;
        portEXIT_CRITICAL(&s_lock);
    }

    air_batt_level_t level = air_batt_protection_step(&s_protection,
        usb_present || usb_serial_jtag_is_connected(), percent, mv, smooth);

    /* Charge throughput is inferred from time, because this board has no
       current sense. A top-up therefore contributes to the cycle estimate in
       proportion to how long it ran, which is the right behaviour for
       throughput-based ageing. */
    uint32_t gained_charge = 0, gained_discharge = 0;
    if (state == AIR_BATT_STATE_CHARGING) {
        s_charge_gap_ms += elapsed;
        gained_charge = s_charge_gap_ms / 60000u;
        s_charge_gap_ms -= gained_charge * 60000u;
    } else if (state == AIR_BATT_STATE_DISCHARGING) {
        s_discharge_gap_ms += elapsed;
        gained_discharge = s_discharge_gap_ms / 60000u;
        s_discharge_gap_ms -= gained_discharge * 60000u;
    }
    bool session_done = prev_state == AIR_BATT_STATE_CHARGING && state == AIR_BATT_STATE_FULL;
    int seen_mv = have_voltage ? smooth : -1;

    /* The anchor only takes a reading that has settled after a termination. */
    int anchor_sample = -1;
    bool anchor_first = false;
    if (state == AIR_BATT_STATE_FULL) {
        if (!s_full_since_ms) s_full_since_ms = now;
        uint32_t settle_ms = full_mv < 0 ? AIR_BATT_FIRST_ANCHOR_SETTLE_MS : AIR_BATT_FULL_SETTLE_MS;
        if (seen_mv >= AIR_BATT_ANCHOR_MIN_MV && seen_mv <= AIR_BATT_ANCHOR_MAX_MV &&
            (uint32_t)(now - s_full_since_ms) >= settle_ms) {
            anchor_sample = seen_mv;
            anchor_first = full_mv < 0;
            s_full_since_ms = now; /* one sample per settle window */
        }
    } else {
        s_full_since_ms = 0;
        s_full_counted = false;
    }

    bool saved = false;
    portENTER_CRITICAL(&s_lock);
    s_status.raw = raw;
    s_status.mv = have_mv ? mv : -1;
    s_status.mv_smooth = smooth;
    s_status.percent = percent;
    s_status.soc_restored = s_soc_restored;
    s_status.state = state;
    s_status.level = level;
    s_status.usb_present = usb_present;
    s_status.charge_enabled = charge_enabled;
    s_status.chrg_n = chrg;
    s_status.stdby_n = stdby;
    s_fault_polls = fault_polls;
    if (gained_charge) s_history.charge_minutes += gained_charge;
    if (gained_discharge) s_history.discharge_minutes += gained_discharge;
    if (session_done) s_history.charge_sessions++;
    if (seen_mv >= 0 && (s_history.min_mv < 0 || seen_mv < s_history.min_mv)) s_history.min_mv = seen_mv;
    if (seen_mv >= 0 && (s_history.max_mv < 0 || seen_mv > s_history.max_mv)) s_history.max_mv = seen_mv;
    if (anchor_sample >= 0) {
        if (s_history.full_mv < 0) s_history.full_mv = anchor_sample;
        else s_history.full_mv += (anchor_sample - s_history.full_mv) >> AIR_BATT_ANCHOR_SHIFT;
        if (!s_full_counted) { s_history.calibrations++; s_full_counted = true; }
    }
    portEXIT_CRITICAL(&s_lock);

    uint32_t trend_now = uptime_minute(), wall_now = epoch_minute();
    portENTER_CRITICAL(&s_lock);
    bool clock_changed = air_batt_trend_sync(&s_trend, trend_now, wall_now);
    portEXIT_CRITICAL(&s_lock);
    if (clock_changed) s_history_dirty = true;

    /* Trend sample: one point per interval, first point right after boot.
       Sampling marks the history dirty, so the curve rides the existing
       15-minute NVS write instead of adding one; the interval matches the
       save rate limit, keeping the write budget at one per 15 minutes. */
    if (!s_trend_ms || (uint32_t)(now - s_trend_ms) >= AIR_BATT_TREND_INTERVAL_MS) {
        s_trend_ms = now;
        portENTER_CRITICAL(&s_lock);
        air_batt_trend_append(&s_trend, trend_now,
            percent >= 0 ? (uint8_t)percent : AIR_BATT_TREND_UNKNOWN_PCT, state);
        portEXIT_CRITICAL(&s_lock);
        s_history_dirty = true;
    }

    if (gained_charge || gained_discharge || session_done || anchor_sample >= 0) s_history_dirty = true;
    /* A completed session or first learned full anchor is worth persisting at
       once; everything else waits for the rate limit so NVS is not worn. */
    if (s_history_dirty && (session_done || anchor_first ||
            (uint32_t)(now - s_saved_ms) >= AIR_BATT_SAVE_INTERVAL_MS)) {
        history_save();
        s_saved_ms = now;
        saved = true;
    }
    (void)saved;
}

void air_battery_history(air_batt_history_t *out)
{
    if (!out) return;
    portENTER_CRITICAL(&s_lock);
    *out = s_history;
    portEXIT_CRITICAL(&s_lock);
}

void air_battery_trend(air_batt_trend_t *out)
{
    if (!out) return;
    portENTER_CRITICAL(&s_lock);
    air_batt_trend_read(&s_trend, uptime_minute(), out);
    portEXIT_CRITICAL(&s_lock);
}

void air_battery_clock(uint32_t *minute, bool *uncertain)
{
    if (!minute || !uncertain) return;
    uint32_t uptime = uptime_minute();
    portENTER_CRITICAL(&s_lock);
    *minute = s_trend.base_minute + uptime;
    *uncertain = (s_trend.restored && !s_trend.reconciled) ||
                 *minute < s_trend.uncertain_until_minute;
    portEXIT_CRITICAL(&s_lock);
}

uint32_t air_battery_cycles_x10(void)
{
    uint32_t minutes;
    portENTER_CRITICAL(&s_lock);
    minutes = s_history.charge_minutes;
    portEXIT_CRITICAL(&s_lock);
    return (uint32_t)((uint64_t)minutes * 10u / AIR_BATT_CHARGE_MINUTES_PER_CYCLE);
}

void air_battery_get(air_batt_status_t *out)
{
    if (!out) return;
    portENTER_CRITICAL(&s_lock);
    *out = s_status;
    portEXIT_CRITICAL(&s_lock);
}

esp_err_t air_battery_set_charge(bool enabled)
{
    if (!s_started) return ESP_ERR_INVALID_STATE;
    /* The module never toggles CE by itself, so Wi-Fi, LED or network activity
       cannot interrupt a charge cycle; only this call and boot change it. */
    esp_err_t err = gpio_set_level(AIR_GPIO_CHG_EN, enabled ? 1 : 0);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "CE write failed: %s", esp_err_to_name(err));
        return err;
    }
    portENTER_CRITICAL(&s_lock);
    s_status.charge_enabled = enabled;
    portEXIT_CRITICAL(&s_lock);
    ESP_LOGI(TAG, "charging %s", enabled ? "enabled" : "disabled");
    return ESP_OK;
}

bool air_battery_charge_enabled(void)
{
    bool enabled;
    portENTER_CRITICAL(&s_lock);
    enabled = s_status.charge_enabled;
    portEXIT_CRITICAL(&s_lock);
    return enabled;
}

const char *air_battery_state_name(uint8_t state)
{
    switch (state) {
    case AIR_BATT_STATE_DISCHARGING: return "discharging";
    case AIR_BATT_STATE_CHARGING: return "charging";
    case AIR_BATT_STATE_FULL: return "full";
    case AIR_BATT_STATE_FAULT: return "fault";
    default: return "unavailable";
    }
}

const char *air_battery_level_name(uint8_t level)
{
    switch (level) {
    case AIR_BATT_LEVEL_LOW: return "low";
    case AIR_BATT_LEVEL_CRITICAL: return "critical";
    default: return "normal";
    }
}
