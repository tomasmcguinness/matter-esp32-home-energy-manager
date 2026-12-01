---
id: TASK-59
title: >-
  Keep the tariff provider's price forecast so prices survive outages and
  restarts
status: In Progress
assignee:
  - '@claude'
created_date: '2026-12-01 15:11'
updated_date: '2026-12-01 15:41'
labels:
  - firmware
  - web-app
  - cost
dependencies: []
---

## Description

<!-- SECTION:DESCRIPTION:BEGIN -->
The HEM only records the price in force as the provider reports it, and holds it in RAM. When the provider is unreachable at a price change, or the HEM restarts, later prices are lost: 28 days between 1 Oct and 13 Nov 2026 had none. The provider publishes a PriceForecast (up to 56 entries, about 18 days for a three-period tariff) which the HEM receives and ignores.
<!-- SECTION:DESCRIPTION:END -->

## Acceptance Criteria
<!-- AC:BEGIN -->
- [ ] #1 The provider's forecast is kept on the SD card and reloaded at boot
- [ ] #2 A slot with no recorded or scheduled price is priced from the forecast, past or future, and is marked as forecast in the tariff response
- [ ] #3 A recorded price always wins over the forecast, and a new forecast does not change what an older one said about slots already past
- [ ] #4 An empty forecast from a provider that has just started does not erase the saved one; assigning a different source does drop its future prices
- [ ] #5 The web UI warns when the assigned provider has been disconnected for 15 minutes or more
- [x] #6 The merge and lookup logic has host tests
- [x] #7 Firmware builds, the web app type-checks, and CLAUDE.md describes it
<!-- AC:END -->

## Implementation Plan

<!-- SECTION:PLAN:BEGIN -->
Approved by the user ("Do it"). price_forecast.{h,cpp}: pure merge/lookup over {start,end,price} entries, host tested. commodity_price.cpp: decode PriceForecast, keep past entries (100 days, 1024 max) and replace from the current slot on, save to /sdcard/price-forecast (tmp + rename) from the flush timer, load at init. tariff_load_day: recorded > Commodity Tariff schedule > forecast for blank slots; tariff JSON gains forecast_slots, connected, disconnected_min, forecast_until. Empty forecasts are ignored; a change of an existing source drops future entries. Cost page banner after 15 min disconnected. TASK-56 in the same build: CONFIG_SPIRAM_MALLOC_ALWAYSINTERNAL 16384 -> 4096.
<!-- SECTION:PLAN:END -->

## Implementation Notes

<!-- SECTION:NOTES:BEGIN -->
2026-12-01: implemented; host tests pass, IDF 5.5.5 build passes, tsc passes. NOT flashed, so AC 1-5 are untested on hardware.

2026-12-01: flashed; runs without errors, but the provider (node 17) sent no PriceForecast: its Commodity Price FeatureMap is 0 and its AttributeList has no attribute 3. Its running firmware predates the forecast commit baf6bd3 (2026-10-25); the newest local build of that project is 17 Oct. AC 1-5 cannot be verified until the provider is rebuilt and flashed. The HEM firmware needs no change for that. Until then gaps can still lose prices.
<!-- SECTION:NOTES:END -->
