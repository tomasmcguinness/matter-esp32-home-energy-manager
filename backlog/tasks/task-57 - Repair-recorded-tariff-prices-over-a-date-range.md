---
id: TASK-57
title: Repair recorded tariff prices over a date range
status: Done
assignee:
  - '@claude'
created_date: '2026-12-01 13:06'
updated_date: '2026-12-01 15:41'
labels:
  - firmware
  - cost
dependencies: []
---

## Description

<!-- SECTION:DESCRIPTION:BEGIN -->
The tariff provider published an old schedule (27.49p from 05:00) in October, on 7 Nov and from 30 Nov, and no price was recorded on 28 days between 1 Oct and 13 Nov. The user confirmed the tariff is 6.6p 23:30-05:30 and 34.96p otherwise, taken as applying from 1 Oct 2026. Recorded prices need correcting and the costs rebuilding. Replayed PriceChange events (up to 2 days back) and late price reports currently overwrite slots already recorded, which would undo a repair.
<!-- SECTION:DESCRIPTION:END -->

## Acceptance Criteria
<!-- AC:BEGIN -->
- [x] #1 A day-schedule of prices can be written over a range of past dates, replacing wrong slots and filling missing ones, without touching future slots
- [x] #2 Invalid ranges, schedules and dates are rejected without writing anything
- [x] #3 A report or replayed event fills blank slots but does not change a past slot that is already recorded
- [x] #4 Costs can be rebuilt from 2026-10-01
- [x] #5 Days from 2026-10-01 show 6.6p/34.96p with 05:30 and 23:30 switches, and survive a HEM restart
- [x] #6 max_uri_handlers is not exceeded
- [x] #7 CLAUDE.md describes the repair
<!-- AC:END -->

## Implementation Plan

<!-- SECTION:PLAN:BEGIN -->
commodity_price_repair() writes whole-day schedules to price-* files under a file lock shared with the flush; PUT /api/tariff/recorded (64th handler, limit raised to 72) takes from, to, currency and rates in the provider's schedule format. The flush keeps a past slot that is already recorded; the slot in progress may still change. The 5-minute tick stops assuming an open-ended price while the source is unsubscribed, since fill-only would keep a wrong guess. recompute_days limit 60 -> 90, checked before any cache is deleted. Then: apply 2026-10-01 to 2026-12-01, recompute, restart, verify. Recorded prices were backed up to ~/hem-price-backup-2026-12-01 first.
<!-- SECTION:PLAN:END -->

## Implementation Notes

<!-- SECTION:NOTES:BEGIN -->
2026-12-01: flashed and applied. 9 invalid requests rejected with nothing changed; 2026-10-01..2026-12-01 written (62 days), 61 days of costs rebuilt in 246 s, every slot verified, and again for 28 Nov-1 Dec after a restart in which the provider replayed 27.49p events. Backup of the old prices: ~/hem-price-backup-2026-12-01.
<!-- SECTION:NOTES:END -->

## Final Summary

<!-- SECTION:FINAL_SUMMARY:BEGIN -->
PUT /api/tariff/recorded replaces recorded prices over a date range; past slots that have a price are no longer overwritten by reports or replayed events; recompute_days reaches 90 days. Applied 6.6p/34.96p to 2026-10-01..2026-12-01, rebuilt 61 days of costs, verified after a restart.
<!-- SECTION:FINAL_SUMMARY:END -->
