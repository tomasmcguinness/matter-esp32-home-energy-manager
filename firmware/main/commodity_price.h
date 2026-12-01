#pragma once

#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"
#include "tariff.h"

// Import price recorded from the Matter Commodity Price cluster (0x0095) of the
// tariff source (the device wired to the consumer unit's `tariff` handle). The
// cluster only reports the price in force now, so each CurrentPrice report and
// PriceChange event is stamped onto the 15-minute slots it covers in
// /sdcard/price-YYYY-MM-DD, building up a history of what was actually charged. A past
// slot already recorded is kept: a replayed event or late report only fills blanks.
// tariff_load_day() overlays these slots on any Commodity Tariff schedule.

#ifdef __cplusplus
extern "C" {
#endif

esp_err_t commodity_price_init(void);

// Load a recorded day from the SD card. Returns false if there is no file.
bool commodity_price_load_day(const char *date_str, tariff_day_t *out);

// Replace the recorded prices of every local day from `from` to `to` (inclusive, YYYY-MM-DD, to no
// later than today) with one day's schedule, for when the provider sent the wrong price or none.
// Slots still to come today are left alone. Nothing is written if the arguments are invalid
// (ESP_ERR_INVALID_ARG). Costs already worked out need node_power_logger_recompute_from().
esp_err_t commodity_price_repair(const char *from, const char *to, const int64_t price[TARIFF_SLOTS],
                                 uint16_t currency, uint8_t decimals, int *days_written);

// The provider's price forecast is kept on the SD card, so prices survive it being unreachable and a
// HEM restart. Fill the blank slots of out (which has prices when have_base) that it covers, setting
// filled[] for each. Returns true if out has anything in it.
bool commodity_price_fill_from_forecast(const char *date_str, tariff_day_t *out, bool have_base,
                                        bool filled[TARIFF_SLOTS]);

// When the forecast held runs out (Unix seconds, INT64_MAX if open-ended), 0 with none.
int64_t commodity_price_forecast_until(void);

// Forget the forecast from now on: the tariff source was changed or removed.
void commodity_price_drop_forecast(void);

// Whole minutes the tariff source has been without a subscription, 0 while it has one.
int commodity_price_disconnected_minutes(void);

#ifdef __cplusplus
}

#include <app/ConcreteAttributePath.h>
#include <app/EventHeader.h>
#include <lib/core/TLVReader.h>

// Feed one Commodity Price attribute report (already filtered to cluster 0x0095).
// Reports from anything other than the tariff source are ignored. Runs on the
// CHIP thread; SD writes are deferred to a timer.
void commodity_price_on_attribute(uint64_t node_id, const chip::app::ConcreteDataAttributePath &path,
                                  chip::TLV::TLVReader *data);

// Feed one Commodity Price event (already filtered to cluster 0x0095).
void commodity_price_on_event(uint64_t node_id, const chip::app::EventHeader &header,
                              chip::TLV::TLVReader *data);
#endif
