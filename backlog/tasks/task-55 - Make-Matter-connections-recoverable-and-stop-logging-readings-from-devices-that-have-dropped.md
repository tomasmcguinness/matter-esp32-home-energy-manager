---
id: TASK-55
title: >-
  Make Matter connections recoverable and stop logging readings from devices
  that have dropped
status: In Progress
assignee:
  - '@claude'
created_date: '2026-12-01 07:48'
updated_date: '2026-12-01 12:58'
labels:
  - firmware
  - bug
dependencies: []
priority: high
---

## Description

<!-- SECTION:DESCRIPTION:BEGIN -->
Between 28 Oct and 1 Dec 2026 the HEM logged long outages. When a device dropped, its last reading was repeated every minute as if it were live (12-13 Nov: 24.6 kWh of inverter output that cannot be trusted). Nothing recorded when or why subscriptions dropped, or why the HEM itself restarted, so causes cannot be established. matter-esp32-heating-monitor has proven patterns for most of this (its TASK-19, 29 and 34). A device that stays subscribed but stops updating its values needs a fix in that device's firmware; the HEM's part is to honour a null report.
<!-- SECTION:DESCRIPTION:END -->

## Acceptance Criteria
<!-- AC:BEGIN -->
- [ ] #1 Every subscription established, ended and failed attempt is recorded on the SD card with time, node and (for failures) CHIP error, with no SD I/O on the CHIP event loop
- [ ] #2 Each HEM boot is recorded with its reset reason, and HEM downtime can be told apart from a device being unsubscribed
- [x] #3 The recorded events for a day, and the current reset reason, uptime and heap, can be read over HTTP without exceeding max_uri_handlers
- [ ] #4 A reading stops being logged, served and pushed when its node's subscription ends or fails, or when the device reports null, and returns with the next report
- [ ] #5 The web UI does not keep showing a dropped device's last value as live
- [ ] #6 An attempt that never reports back is released and retried without needing another node to make an attempt
- [ ] #7 A failed attempt is retried after a delay instead of immediately
- [ ] #8 Incoming UDP cannot fill the CHIP event queue
- [x] #9 Firmware builds with the project's IDF and the web app type-checks
- [x] #10 CLAUDE.md describes the new behaviour
<!-- AC:END -->

## Implementation Plan

<!-- SECTION:PLAN:BEGIN -->
Approved by the user 2026-12-01 ("Make the changes"), one firmware build:
1. subscription_log.{h,cpp}: port of the heating monitor's log. RAM ring -> /sdcard/subs-YYYY-MM-DD from its own low-priority task each minute; BOOT carries the reset reason; ALIVE each minute. Served by GET /api/diagnostics?date= (one URI handler, 63 of 64) with reset reason, uptime and heap.
2. ValueCache::invalidate / invalidate_node: called when a subscription ends or an attempt fails (inside mark_node_has_no_subscription), on a null report and when a device is removed. WS attribute_batch carries value null for a cleared entry; Topology.tsx clears it.
3. subscription_manager: reclaim expired slots on every sweep; 30 s deferred retry after a failed attempt (an established subscription that drops is still retried at once); queue-full no longer clears has_subscription.
4. BoundedQueueFilter installed before esp_matter::start; event queue 128; exchanges 16; unauthenticated pool 16; secure session pool 32.
5. CLAUDE.md. Not included: price-correction endpoint, price backfill, PriceForecast, PSRAM allocation (needs a heap reading first, which 1 provides).
<!-- SECTION:PLAN:END -->

## Implementation Notes

<!-- SECTION:NOTES:BEGIN -->
2026-12-01: implemented; idf.py build passes on IDF 5.5.5 and tsc passes. NOT flashed: AC 1-8 are untested on hardware, so left unchecked. CONFIG_CHIP_PROJECT_CONFIG was empty, so CHIP ignored matter_project_config.h; it is now set, and the file holds only the two pool sizes. Its old lines (COMMISSIONER_DISCOVERY 1, CONTROLLER_MAX_ACTIVE_DEVICES 8) never took effect and were removed to keep today's behaviour (0 and 64). sdkconfig is untracked: the local one was edited to match sdkconfig.defaults.

Found, not changed: enqueue_subscription() on a node that is already subscribed is dropped by the worker, so linking an appliance or assigning a tariff on a subscribed node does not refresh its paths until it next drops.

After flashing: GET /api/diagnostics; power a plug off and check the stream gaps and a 'terminated' event appears; check free internal heap before considering PSRAM allocation.

2026-12-01 ~10:22: rebuilt with IDF 5.5.5 and flashed to the HEM (MAC and partition table checked first; NVS and config untouched). Verified on the board: all 8 nodes subscribed within 11 s of the sweep, UDP queue filter installed, GET /api/diagnostics returns reset reason, uptime, heap and the boot/established events, web UI serves. A drop, a failed attempt, a null report and a lost attempt have not been exercised on hardware.

2026-12-01 12:57:56: first real drop seen on hardware: node 6 (SDM120) terminated, re-established 1 s later, both logged.
<!-- SECTION:NOTES:END -->
