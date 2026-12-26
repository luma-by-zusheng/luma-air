#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "esp_err.h"
#include "air_battery_protection.h"
#include "air_battery_trend.h"

/* Battery and TP4056 charger supervision for Luma Air Rev 1.
   The hardware facts this module assumes are owned by hardware/spec.yaml:
   BATT_ADC = GPIO4 behind a 1M/1M divider with 100 nF, CE = GPIO5 (active high,
   external pull-down), /CHRG = GPIO7, /STDBY = GPIO6, TEMP tied to GND (so the
   charger cannot report a temperature fault). There is no VBUS sense pin and no
   reverse-polarity protection on the battery connector. */

/* Charger verdict, derived from the two open-drain status pins. */
typedef enum {
    AIR_BATT_STATE_UNAVAILABLE = 0, /* no plausible pack voltage: absent, reversed or dead */
    AIR_BATT_STATE_DISCHARGING,     /* running from the pack, no charger input */
    AIR_BATT_STATE_CHARGING,        /* /CHRG low */
    AIR_BATT_STATE_FULL,            /* /STDBY low: the charger terminated the cycle */
    AIR_BATT_STATE_FAULT,           /* status pins report a combination the datasheet does not allow */
} air_batt_state_t;

typedef struct {
    int raw;             /* last averaged ADC code, -1 when the ADC is unavailable */
    int mv;              /* instantaneous battery voltage, -1 unknown */
    int mv_smooth;       /* filtered battery voltage, -1 unknown */
    int percent;         /* estimated state of charge 0..100, -1 unknown */
    int ocv_percent;     /* unsmoothed voltage-derived SOC for diagnostics */
    uint8_t state;       /* air_batt_state_t */
    uint8_t level;       /* air_batt_level_t */
    bool usb_present;    /* charger input present, inferred from the status pins */
    bool charge_enabled; /* CE level the firmware is driving */
    bool soc_restored;   /* a plausible NVS checkpoint seeded this boot */
    int chrg_n;          /* raw /CHRG level */
    int stdby_n;         /* raw /STDBY level */
} air_batt_status_t;

/* Persisted across reboots in NVS. Everything here is derived from what this
   board can actually observe: voltage and the charger's two status pins. There
   is no current-sense resistor and no fuel gauge, so charge throughput is
   inferred from time, never measured. */
typedef struct {
    uint32_t charge_sessions;   /* charging -> full transitions seen */
    uint32_t charge_minutes;    /* minutes the charger actually ran */
    uint32_t discharge_minutes; /* minutes the pack supplied the device */
    int min_mv;                 /* lowest settled pack voltage seen, -1 none */
    int max_mv;                 /* highest seen, -1 none */
    int full_mv;                /* learned 100% anchor, -1 until first learned */
    uint32_t calibrations;      /* charge terminations that fed the anchor */
} air_batt_history_t;

/* ADC, CE and status pins are claimed here; the caller must not configure them
   again. Call after bootloader_random_disable(), like the old inline ADC init.
   charge_enabled is the persisted user setting; the module never changes CE on
   its own after this. */
esp_err_t air_battery_start(bool charge_enabled);
bool air_battery_external_power(void);
bool air_battery_fast_external_power(bool check_usb_jtag);
bool air_battery_quick_sample_mv(int *out_mv);
void air_battery_record_deep_sleep(uint32_t elapsed_min, int last_mv, int last_soc);
void air_battery_seed_rtc_soc(int saved_soc, int saved_mv, uint8_t saved_state);
bool air_battery_boot_critical(void);
void air_battery_hold_charge_for_deep_sleep(void);

/* Check charger pins every housekeeping cycle; in radio-off standby ADC reads
   may be spaced to 2 s, with fast sampling near low voltage / on transitions. */
void air_battery_poll(bool radio_off);

void air_battery_get(air_batt_status_t *out);
void air_battery_history(air_batt_history_t *out);

/* Points use a persistent observation clock. now_minute is in the same frame,
   so consumers can calculate age across reboots; unknown outage durations are
   explicitly reported through time_uncertain. */
void air_battery_trend(air_batt_trend_t *out);
/* Cheap clock snapshot for the half-hour diagnostic logger. */
void air_battery_clock(uint32_t *minute, bool *uncertain);
/* Equivalent full cycles in tenths: accumulated charge time divided by one
   nominal full charge (AIR_BATT_CHARGE_MINUTES_PER_CYCLE, generated from the
   spec's capacity and the midpoint of its charge-current range). This is an
   estimate of throughput-based ageing, not a measured cycle count; a top-up
   contributes in proportion to the time it ran. */
uint32_t air_battery_cycles_x10(void);

/* CE control. This is the only thing that changes the charge state: nothing in
   the module toggles CE on its own, so Wi-Fi, LED and network activity can never
   disturb charging. Enabling is safe with or without input power - the TP4056
   sits unpowered with no VCC, and CE is a TTL/CMOS input rated to 10 V
   independent of VCC (datasheet absolute maximum ratings). */
esp_err_t air_battery_set_charge(bool enabled);
bool air_battery_charge_enabled(void);

const char *air_battery_state_name(uint8_t state);
const char *air_battery_level_name(uint8_t level);
