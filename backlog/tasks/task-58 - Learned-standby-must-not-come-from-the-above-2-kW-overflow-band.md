---
id: TASK-58
title: Learned standby must not come from the above-2-kW overflow band
status: In Progress
assignee:
  - '@claude'
created_date: '2026-12-01 13:06'
updated_date: '2026-12-01 13:21'
labels:
  - firmware
  - bug
dependencies: []
---

## Description

<!-- SECTION:DESCRIPTION:BEGIN -->
Standby is the most common 5 W band over 30 days, with everything above 2 kW lumped in the top band. That band is meant to be "on, not standby" but is eligible to win, so the heat pump's standby was learned as 1997 W: it shows Standby at 635 W and its program stats are wrong.
<!-- SECTION:DESCRIPTION:END -->

## Acceptance Criteria
<!-- AC:BEGIN -->
- [x] #1 Readings in the overflow band never become the learned standby
- [ ] #2 After relearning, the heat pump's standby is near its idle draw and it shows Running at several hundred watts
- [x] #3 Standby of the other learned appliances is unchanged
<!-- AC:END -->

## Implementation Notes

<!-- SECTION:NOTES:BEGIN -->
2026-12-01: flashed and relearned (236 s): heat pump standby 1997 -> 7 W, 100 programs of 2705 W/29 min -> 53 of 1872 W/576 min. Other appliances' figures unchanged. Running status on the Topology page not checked in a browser.
<!-- SECTION:NOTES:END -->
