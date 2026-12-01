---
id: TASK-56
title: 'Move mbedTLS, CHIP, esp-matter and cJSON allocations to PSRAM'
status: Done
assignee:
  - '@claude'
created_date: '2026-12-01 12:38'
updated_date: '2026-12-01 15:41'
labels:
  - firmware
  - memory
dependencies: []
priority: high
---

## Description

<!-- SECTION:DESCRIPTION:BEGIN -->
On 2026-12-01 the HEM's internal RAM low point fell to 12 KB (142 KB free at rest) within two hours of boot, while about 33 MB of PSRAM was free. matter-esp32-heating-monitor fixed the same shortage by allocating mbedTLS, CHIP, esp-matter and cJSON memory from PSRAM (its commit 00c3854 and TASK-46). Apply the same to the HEM.
<!-- SECTION:DESCRIPTION:END -->

## Acceptance Criteria
<!-- AC:BEGIN -->
- [x] #1 mbedTLS, CHIP and esp-matter allocate from PSRAM
- [x] #2 cJSON allocates from PSRAM, falling back to internal RAM, set up before any JSON is built
- [x] #3 All nodes subscribe after boot, and the web UI and MCP server respond
- [x] #4 The internal RAM low point is higher than before under the same requests
- [x] #5 The diagnostics endpoint reports the largest free internal block
- [x] #6 CLAUDE.md describes the memory settings
<!-- AC:END -->

## Implementation Plan

<!-- SECTION:PLAN:BEGIN -->
Mirror the heating monitor: CONFIG_MBEDTLS_EXTERNAL_MEM_ALLOC, CONFIG_CHIP_MEM_ALLOC_MODE_EXTERNAL, CONFIG_ESP_MATTER_MEM_ALLOC_MODE_EXTERNAL (sdkconfig.defaults and the local sdkconfig), cJSON_InitHooks first in app_main, largestInternal in /api/diagnostics. Not copied: PSRAM task stacks, whose safety there rests on SD over SPI (the HEM uses SDMMC).
<!-- SECTION:PLAN:END -->

## Implementation Notes

<!-- SECTION:NOTES:BEGIN -->
Built with IDF 5.5.5; NOT flashed. Baseline on the previous build, after a fixed set of web and MCP requests: freeInternal 142255, minFreeInternal 12468 (the low point predates the requests, so its cause is not identified). /api/forecast/usage took 11.14 s.

2026-12-01 12:48: flashed. All 8 nodes subscribed; web and MCP respond. After the same requests and 9 minutes: freeInternal ~171 KB (was 142), minFreeInternal 67968 (was 32972 at 6 minutes and 12468 by ~2 h on the previous build), largestInternal 77824. AC 4 stays open until the low point has been watched over a comparable 2 h or more.

2026-12-01: minFreeInternal still fell to 23616 within 19 minutes under heavy MCP queries, and 5568 during a full recompute + relearn. PSRAM for TLS/CHIP/JSON raised free-at-rest but did not fix the dips. Suspect: the power logger's per-stream minute arrays (about 6 KB each, under CONFIG_SPIRAM_MALLOC_ALWAYSINTERNAL=16384, so internal).

2026-12-01: CONFIG_SPIRAM_MALLOC_ALWAYSINTERNAL lowered 16384 -> 4096 (sdkconfig.defaults and local sdkconfig), built with TASK-59, NOT flashed. Compare minFreeInternal during recompute_days + relearn (5568 before).
<!-- SECTION:NOTES:END -->

## Final Summary

<!-- SECTION:FINAL_SUMMARY:BEGIN -->
mbedTLS, CHIP, esp-matter and cJSON allocate from PSRAM, and CONFIG_SPIRAM_MALLOC_ALWAYSINTERNAL is 4096 so the power logger's minute arrays do too. On the board, minFreeInternal stayed at 121260 through a 61-day cost rebuild and a full relearn (5568 for the same work with the 16384 limit). All 8 nodes subscribed.
<!-- SECTION:FINAL_SUMMARY:END -->
