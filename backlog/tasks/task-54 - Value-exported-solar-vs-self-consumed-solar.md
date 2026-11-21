---
id: TASK-54
title: Value exported solar vs self-consumed solar
status: To Do
assignee: []
created_date: '2026-11-21 18:38'
labels:
  - firmware
  - ui
  - tariff
  - solar
dependencies:
  - TASK-53.1
---

## Description

<!-- SECTION:DESCRIPTION:BEGIN -->
Today solar costs nothing whether it is used in the house (directly or through the battery) or exported. To show the real benefit of self-consumption vs export, solar should be valued at the export rate given up, and the HEM should report what exporting earned vs what self-consumption saved.

Context for whoever picks this up: cost is computed in one pass in compute_day_split (firmware/main/node_power_logger.cpp). The battery ledger already tracks the solar share of stored energy (f) and the cost of its grid share (gk kWh, gc cost). An opportunity-cost price for solar would go beside that as a solar cost valued at the export rate. Bump kCostModel when the costing changes so cached days are recomputed.
<!-- SECTION:DESCRIPTION:END -->

## Acceptance Criteria
<!-- AC:BEGIN -->
- [ ] #1 An export price source is chosen and documented (an export rate from the tariff device, or one the user configures)
- [ ] #2 Exported energy per day is valued at the export rate
- [ ] #3 Solar used in the house, directly or from the battery, is valued at the export rate given up, and this is shown as a saving relative to importing at the tariff price
- [ ] #4 The UI shows, per day, export earnings vs self-consumption savings
<!-- AC:END -->
