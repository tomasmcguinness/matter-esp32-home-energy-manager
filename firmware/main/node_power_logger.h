#pragma once

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>
#include "esp_err.h"

// Power logger for every topology node wired to the consumer unit. An
// independent periodic task pulls the current ElectricalPowerMeasurement/
// ActivePower reading from the ValueCache for each stream (appliances, solar
// AND the grid) and persists a per-minute average. Polling the cache — rather
// than logging on each Matter report — keeps a stalled or bursty subscription
// from leaving gaps in the record.
//
// Per-node files are keyed by the stable topology graph node id so recorded
// data survives Matter device replacement. The grid is flagged and persisted to
// the grid-* files power_logger owns, keeping the consumption-forecast pipeline
// and web API unchanged. On-disk format is power_record_t throughout:
//   node minute file : /sdcard/node-<graphId>-YYYY-MM-DD
//   node hourly file : /sdcard/nodeh-<graphId>-YYYY-MM-DD
//   grid minute file : /sdcard/grid-YYYY-MM-DD
//   grid hourly file : /sdcard/grid-hourly-YYYY-MM-DD
//
// The same flush appends the state of any appliance device linked to an appliance
// node (operational state, program, phase) to /sdcard/state-<graphId>-YYYY-MM-DD;
// see appliance_state.h.

#ifdef __cplusplus
extern "C" {
#endif

esp_err_t  node_power_logger_init(void);
char      *node_power_logger_day_json(const char *node_id, const char *date_str);    // caller must free
esp_err_t  node_power_logger_rollup_hourly(const char *date_str);                    // rolls up every node file for the date
char      *node_power_logger_hourly_json(const char *node_id, const char *date_str); // caller must free

// Per-stream daily energy (kWh) for the last `days` (1..60) local dates, today
// included, oldest first: {"nodes":[{"id","role"}], "days":[{"date","kwh":{"<id>":n}}]}.
// Served from history generated in the background, so it does not touch the SD
// card and today can be up to 5 minutes old. Until the first generation completes
// it returns {"building":true,"nodes":[],"days":[]}.
// role is "grid" | "solar" | "load" | "battery". A stream with no file for a day
// is omitted from that day's kwh object. kWh keeps the raw Matter sign (+ = into
// the device), so a generating inverter's kWh is negative. Days with a resolved tariff also carry
// "cost":{"<id>":n,"__unmonitored":n} in major currency units, and the root
// then carries "currency" (ISO 4217 numeric). Days with grid data also carry
// "solar_kwh" and "grid_kwh" ({"<loadId>":n,"__unmonitored":n}): each load's
// energy split by source, with battery discharge attributed by where the stored
// energy came from. Cost charges import the house used at its slot's price and
// battery discharge at what its grid charge cost (solar is free), so import that
// charges the battery is paid by the loads it later powers. Caller must free.
char      *node_power_logger_daily_energy_json(int days);

// Where the energy currently held in the battery came from, per the ledger that
// drives the solar/grid split: {"known":true,"solar_pct":n,"grid_pct":n}. The
// percentages sum to 100 and cover the usable charge above the 10% reserve.
// {"known":false} when the origin is not tracked (no battery, no grid data today,
// or the battery is down to its reserve). Caller must free.
char      *node_power_logger_battery_source_json(void);

// What the house is drawing right now and what it costs, priced like the daily
// cost: import the house uses costs the current tariff slot's price, battery
// output costs what its grid charge cost (its solar share is free), solar is
// free; the total is shared across the loads and the unmonitored remainder by
// their share of consumption. {"available":false} without a live grid reading.
// Otherwise {"available":true,"complete":bool,"priced":bool,"currency","price",
//  "consumption_w","import_w","export_w","sources_w":{"grid","solar","battery"},
//  "cost_per_hour","effective_price","battery_price","battery_charge_cost_per_hour",
//  "loads":[{"id","name","power_w","cost_per_hour"}],"unmonitored":{"power_w","cost_per_hour"}}.
// Money is in major currency units; currency/price/cost fields are present only
// when priced; effective_price (cost per kWh consumed) only when consumption is
// above zero; battery_price (per kWh it delivers, from the ledger) and
// battery_charge_cost_per_hour (import going into the battery, not charged to
// the loads) only with a battery. A load without a reading has no power_w and
// makes complete false. Caller must free.
char      *node_power_logger_live_cost_json(void);

// Today per 15-minute tariff slot: energy used and its cost, priced as above,
// PV generation, and the battery's state of charge:
// {"date","building":bool,"priced","currency",
//  "slots":[{"kwh","cost","solar_kwh","soc_pct"} x96]}.
// cost is absent for slots the tariff does not price; soc_pct (the last reading
// in the slot) without a battery state-of-charge log. solar_kwh is the inverter's
// output less battery discharge plus battery charge. Slots still to come are 0.
// Served from memory, refreshed with the usage history (every 5 minutes);
// {"building":true} until today has been computed. Caller must free.
char      *node_power_logger_cost_slots_json(void);

// Hour-by-hour trace of that ledger for one day (today or earlier): the starting
// ledger, then its state at the end of each local hour, with `held` in the unit
// named by "held_unit". NULL for a malformed or future date. Caller must free.
char      *node_power_logger_battery_mix_trace_json(const char *date_str);

// One stream's power for a local day as an array indexed from midnight:
// {"step_minutes":1|60,"power_w":[n|null,...]}, null where nothing was recorded,
// truncated after the last reading. Hourly values are averages of the minute
// records, so today works before the nightly rollup. Raw Matter sign. NULL for
// a malformed id or date. Caller must free.
char      *node_power_logger_series_json(const char *node_id, const char *date_str, bool hourly);

// One stream's hourly energy over the last `days` local days, oldest first:
// {"id","role","days":[{"date","wh":[24],"peak_w":[24]}]}. wh is the hour's
// mean power (= Wh); peak_w is the largest-magnitude minute reading. Both use
// the raw Matter sign; null where nothing was recorded (peak_w also null when
// only the hourly rollup survives). The grid stream reads grid-* files. NULL
// for a malformed id. Caller must free.
char      *node_power_logger_heatmap_json(const char *node_id, int days);

// Expected usage for a local day, per appliance and for the unmonitored
// remainder, in watts per local hour (24 values from 00:00):
// {"date","method":"same-weekday"|"recent-days","days_used":N,
//  "appliances":[{"graph_id","name","power_w":[..]}],"other_w":[..],
//  "battery_days_used":N,"battery_charge_w":[..]}.
// Each value is the average of that stream's hourly history on the same weekday
// over the last 4 weeks, or over the most recent days with data when there is no
// same-weekday history. The remainder is grid + inverter output less the
// appliances, floored at 0. With a battery in the topology, battery_charge_w is
// the power it is expected to take from the grid (the inverter's AC-side draw
// in hours when the battery is charging, so losses are included), averaged over
// the last
// battery_days_used days, up to 7; charging from solar is not in it and it is
// not part of other_w. days_used is 0 (and every value 0) with no history at
// all. NULL for a malformed date. Caller must free.
char      *node_power_logger_usage_forecast_json(const char *date_str);

// Per-stream freshness: age of the last Matter report, and how complete today's
// minute file is. Caller must free.
char      *node_power_logger_stream_health_json(void);

// Drop the cached cost and solar/grid split for every day from date_str up to
// yesterday and rebuild them in order from the minute files, then have the usage
// history regenerate those days in the background. Returns the number of days
// rebuilt, or -1 for a malformed date or one more than 60 days back.
int        node_power_logger_recompute_from(const char *date_str);

// True if a stream with this role ("grid" | "solar" | "load" | "battery") is
// wired in the current topology.
bool       node_power_logger_has_role(const char *role);

#ifdef __cplusplus
}
#endif
