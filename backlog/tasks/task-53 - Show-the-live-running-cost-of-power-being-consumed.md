---
id: TASK-53
title: Show the live running cost of power being consumed
status: In Progress
assignee: []
created_date: '2026-11-20 12:56'
updated_date: '2026-11-20 17:07'
labels:
  - ui
  - firmware
  - tariff
dependencies: []
references:
  - firmware/main/node_power_logger.cpp
  - firmware/html_app/src/Cost.tsx
  - firmware/html_app/src/Topology.tsx
---

## Description

<!-- SECTION:DESCRIPTION:BEGIN -->
Show what the house's power is costing right now, both as a household figure and per load, so the user can see the effect of solar and the battery as it happens. Price it the same way as the daily cost so the live figure and the history agree: only grid import is charged, at the current tariff slot, shared across the loads by their share of consumption.
<!-- SECTION:DESCRIPTION:END -->

## Acceptance Criteria
<!-- AC:BEGIN -->
- [x] #1 GET /api/cost/now returns the household cost rate, effective price per kWh, consumption split by source (grid/solar/battery), and a cost rate per load and for the unmonitored remainder
- [x] #2 Returns available:false without a live grid reading, and leaves out the money fields when the current slot has no price
- [x] #3 A Cost tab shows the headline rate, effective vs tariff price, source mix and a per-load table; the tab is hidden until a tariff and meters are configured
- [x] #4 Each load node on the Topology canvas shows its running cost per hour when a price is available
- [x] #5 The mock API serves /api/cost/now for UI development
- [x] #6 The Cost tab charts today's price per kWh for each 15-minute slot, marking the current slot and showing a slot's time and price on hover
<!-- AC:END -->

## Implementation Notes

<!-- SECTION:NOTES:BEGIN -->
Implemented and built (tsc, vite build, idf.py build), not yet tested on the device. Battery discharge has no stored price: the daily cost charges grid import when it happens, including import used to charge the battery, so pricing discharge as well would count that energy twice. To change this, both the daily and the live cost would have to move to a 'price the stored kWh' model together. The Topology grid node still shows its own ImportCost from live websocket power.

Added the 'Unit price today' chart to the Cost tab (UnitPriceChart in Cost.tsx, from /api/tariff for today, refreshed every 5 min). It's drawn at the container's pixel width so labels stay readable on phones. Effective price now shows 3 decimals instead of the provider-price precision. Checked against the mock API in headless Chromium at desktop and phone widths.
<!-- SECTION:NOTES:END -->
