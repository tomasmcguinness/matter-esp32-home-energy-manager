---
id: TASK-53.1
title: Battery discharge carries the price of the grid charge it holds
status: In Progress
assignee: []
created_date: '2026-11-21 18:38'
updated_date: '2026-11-21 19:22'
labels:
  - firmware
  - ui
  - tariff
  - battery
dependencies: []
references:
  - firmware/main/node_power_logger.cpp
  - firmware/html_app/src/Cost.tsx
parent_task_id: TASK-53
---

## Description

<!-- SECTION:DESCRIPTION:BEGIN -->
Grid energy charged into the battery (usually off-peak) should carry its purchase price, and the loads should pay that price when the battery discharges, instead of overnight loads paying for the battery's charge while battery output looks free. Solar-charged energy stays free. This applies to the daily cost history, the live cost and the Cost tab.
<!-- SECTION:DESCRIPTION:END -->

## Acceptance Criteria
<!-- AC:BEGIN -->
- [x] #1 The battery ledger tracks the grid energy it holds and what it cost; solar charge adds no cost
- [x] #2 Import that charges the battery is not charged to the loads running at the time
- [x] #3 Battery output is charged to loads at its grid charge price (grossed up for round-trip losses), with the solar share free
- [x] #4 Battery energy of unknown origin is priced at the day's cheapest tariff slot
- [x] #5 Cached daily costs and splits from the old model are recomputed automatically
- [x] #6 GET /api/cost/now reports battery_price and battery_charge_cost_per_hour
- [x] #7 GET /api/cost/slots serves today's energy and cost per 15-minute slot
- [x] #8 The Cost tab chart shows what was paid per kWh per slot next to the tariff, and the source card shows the battery's price
- [x] #9 The Cost tab chart shows solar generation and battery charge for each slot below the price, on the same time axis, with hover values
<!-- AC:END -->

## Implementation Notes

<!-- SECTION:NOTES:BEGIN -->
Built and checked against the mock UI; not yet verified on the device.

How it works:
- compute_day_split now does the costing in the same minute loop as the split. compute_day_cost is gone.
- day_figures() replaces day_cost/day_split. It reads and writes both caches.
- The split and cost caches carry "model": kCostModel (2). Older caches are rejected and recomputed lazily through ledger_before (7-day chain).
- kHistoryFormat is bumped to 2, so the usage history rebuilds.
- Today's ledger and slots are stored in s_today, set by render_day for today and by battery_source_json, so /api/cost/now and /api/cost/slots don't read the SD card.
- add_ledger now reports grid_kwh_charged, grid_cost and grid_price_per_kwh, so the MCP battery-mix trace shows the stored price hour by hour.

Known limits:
- Grid charge in an unpriced slot adds no kWh or cost, so the stored price is that of the priced charge only.
- In state-of-charge mode, charge pending at a minute where the charge falls is dropped, as the existing solar/grid mix logic already does.

To verify on the device:
1. Run recompute_from (MCP) for ~14 days.
2. Check the battery-mix trace: grid_price_per_kwh should sit near the off-peak rate after a night charge.
3. Check /api/cost/now: battery_price should be near the off-peak rate ÷ 0.9 × the grid share.
4. Daily totals should shift only slightly between days; costs should move from overnight loads to the loads the battery powered.

Per-slot solar and battery data:
- /api/cost/slots slots are now always objects: {kwh, cost?, solar_kwh, soc_pct?}. cost is absent for unpriced slots; soc_pct (the last SoC reading in the slot) without a SoC log.
- PV is derived as the inverter's AC output minus battery supply, under the existing DC-coupled assumption.
- The chart draws them as strips under the price panel rather than on a second axis.
- Colours were re-validated as a set: paid #2563eb, solar #d97706, battery #0d9488. The tariff uses the grid's slate. The source bar uses the same colours.
<!-- SECTION:NOTES:END -->
