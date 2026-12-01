<!-- BACKLOG.MD MCP GUIDELINES START -->

<CRITICAL_INSTRUCTION>

## BACKLOG WORKFLOW INSTRUCTIONS

This project uses Backlog.md MCP for all task and project management activities.

**CRITICAL GUIDANCE**

- If your client supports MCP resources, read `backlog://workflow/overview` to understand when and how to use Backlog for this project.
- If your client only supports tools or the above request fails, call `backlog.get_backlog_instructions()` to load the tool-oriented overview. Use the `instruction` selector when you need `task-creation`, `task-execution`, or `task-finalization`.

- **First time working here?** Read the overview resource IMMEDIATELY to learn the workflow
- **Already familiar?** You should have the overview cached ("## Backlog.md Overview (MCP)")
- **When to read it**: BEFORE creating tasks, or when you're unsure whether to track work

These guides cover:
- Decision framework for when to create tasks
- Search-first workflow to avoid duplicates
- Links to detailed guides for task creation, execution, and finalization
- MCP tools reference

You MUST read the overview resource to understand the complete workflow. The information is NOT summarized here.

</CRITICAL_INSTRUCTION>

<!-- BACKLOG.MD MCP GUIDELINES END -->

<!-- PROJECT CONTEXT START -->

## Project: P4 Home Energy Management System (HEMS)

ESP32-P4-based home energy manager. Logs power at the grid connection, learns household consumption patterns and per-appliance usage profiles, predicts next-day surplus power, and schedules appliances to run when that surplus is available.

### System architecture

The ESP32-P4 is the central HEM and acts as the Matter **Device Energy Manager (EMS)**. It interfaces with the PV inverter over **Modbus TCP**, aggregates metering data, runs consumption/surplus forecasting, runs the appliance scheduler, and issues Matter DEM commands.

Three device tiers:

- **ESP32-P4 HEM** — the brain. Matter EMS role. Owns forecasting, scheduling, and storage.
- **ESP32-S3 "shim" devices** — one per appliance. Present to Matter as appliance nodes (Dishwasher, LaundryWasher, etc.) exposing Electrical Power/Energy Measurement, Operational State, and the **Device Energy Management cluster** with a learned Forecast. Run per-appliance cycle detection and profile learning locally. Built on the ESP-Matter SDK.
- **Shelly EM / Plug devices** — dumb-but-accurate meters. Feed live active-power data to shims/HEM over MQTT or local RPC. Use a switching variant (Plug S Gen4 / 1PM) wherever DEM start/stop control is needed; metering-only EMs for monitor-only points.

Design rule: keep learning at the tier that has a stable identity for the thing being learned. Per-appliance learning lives on the shim (appliance identity is fixed there); system-level surplus forecasting lives on the HEM (only the HEM sees solar + weather + total load together).

### Configuration canvas (node-graph editor)

The setup/config UI is a **node-graph editor** (React Flow / xyflow) where the user models their home's **electrical topology** — power flow, not data flow. Data flow is inferred; the HEM subscribes to whatever the topology implies.

Core principle: **the handle IS the role.** Roles are not stored as device metadata — they are expressed by which handle an edge connects to. A meter wired into the Consumer Unit's `Grid` handle *is* the grid meter.

- **Typed handles with cardinality.** `cu.grid` exactly 1, `cu.solar` 0..N (summed), `cu.battery` 0..1, `cu.circuit_N` 0..1 each. Meters are inline pass-through (one input handle, one output handle). Connection validity is enforced by handle type + cardinality (`isValidConnection`), so invalid topologies are unrepresentable.
- **Consumer Unit node** is the hub; its handle list is effectively the home's electrical schema. Handle set is configurable (add/remove circuits). Trunk paths = handles directly on the CU; branches = small Circuit nodes hanging off CU handles (lets circuits carry their own metadata and lets unmonitored circuits be represented explicitly).
- **Uniqueness is structural**, not enforced in application code: one `grid` handle means one grid meter. Don't limit device *types* — limit *handle occupancy*.
- **The graph is the source of truth.** Persist as JSON: nodes (id, type, position, config) + edges (from.port → to.port). Runtime state (learned profiles, schedules, role lookups) references node IDs. Node IDs are stable across device replacement — swapping hardware re-commissions a Matter node but keeps the graph node ID, its edges, and its learned data.
- **Validation is first-class:** structural errors (no grid meter assigned, unconnected mandatory port, cycle detected), warnings (stale meter, CT sign looks inverted), info (unmonitored branch). Render as badges on nodes plus a sidebar issue list.
- Edges may carry light metadata (CT sign convention, scaling coefficient).
- The HEM itself is **not** a node on the canvas — the canvas models the house; the HEM is the consumer of that model.

### Data & storage

- Per-day, per-stream files: `consumption-YYYY-MM-DD`, `solar-actual-*`, `solar-forecast-*`, `consumption-forecast-*`. Append-only, SD-card friendly. Compact binary preferred over CSV. Buffer in RAM and flush periodically to limit SD wear.
- Log actuals at 1-min resolution; **predict at 15-min** and upsample for display/scheduling. 1-min prediction is dominated by unpredictable switching noise.
- Cost: import the house uses costs that 15-min slot's tariff price. Import that charges the battery is not charged to the loads running then; the battery ledger keeps it as the cost of the grid energy it holds (`gk` kWh, `gc` cost), and discharge is priced at that (÷ round-trip), with the solar share free. Unknown-origin battery energy is priced at the day's cheapest slot. One pass (`compute_day_split` in `node_power_logger.cpp`) produces split + cost; bump `kCostModel` when the costing changes. Solar is free for now; valuing export vs self-consumption is a separate task.
- The CU's unmonitored remainder (sum of inputs − monitored circuits) is the baseload. Synthesize it as its own series; it is the most predictable input to the model.
- Recorded prices (`price-YYYY-MM-DD`) are history: a replayed event or late report fills blank slots but never changes a past slot that has a price. To correct them, `PUT /api/tariff/recorded` with `from`, `to`, `currency` and `rates` (the provider's schedule format, pence), then rebuild costs with the MCP tool `recompute_days` (up to 90 days back).
- The provider's `PriceForecast` is kept in `/sdcard/price-forecast` (`price_forecast.{h,cpp}`, host tested) and prices any slot that is neither recorded nor scheduled, past or future, so an unreachable provider or a HEM restart no longer loses prices. `/api/tariff` marks those slots in `forecast_slots`; the Cost page warns once the provider has been disconnected for 15 minutes.
- **A reading does not outlive its subscription.** When a node's subscription ends or an attempt fails, `mark_node_has_no_subscription()` calls `ValueCache::invalidate_node()`; a null report invalidates that one attribute. The logger then writes no record (a gap, not a repeated value), and `attribute_batch` carries `value: null` so pages stop showing it. The next priming report restores it. Daily sums count a missing minute as 0. A device that stays subscribed but repeats old values is not detected: its firmware must report null.
- **Subscription log** (`subscription_log.{h,cpp}`, `/sdcard/subs-YYYY-MM-DD`): every subscription established, ended, failed (with CHIP error) or lost, each HEM boot with its reset reason, and an "alive" record a minute. Recording does no I/O; its own task writes it. Read it with `GET /api/diagnostics?date=`, which also gives the current reset reason, uptime and heap. Check it first when the power history has gaps.
- **Keep internal RAM free.** mbedTLS, CHIP and esp-matter allocate from PSRAM (`sdkconfig.defaults`), allocations of 4 KB and up go there, and `app_main()` points cJSON there with `cJSON_InitHooks` before any JSON is built. `xTaskCreate` stacks and static pools are still internal. Watch `minFreeInternal` and `largestInternal` in `/api/diagnostics`.
- An appliance node may also link a commissioned Matter appliance (`settings.device`: a Dishwasher 0x0075 or Laundry Washer 0x0073 endpoint, e.g. from matter-appliance-bridge). The meter in `settings.nodeId/endpointId` stays the power source. The HEM subscribes to the device's Operational State and Mode cluster and logs `state-<graphId>-YYYY-MM-DD` per minute (`appliance_state_record_t`: op state, program id, phase). Program ids come from a per-appliance catalogue keyed by mode **label** (`programs-<graphId>`), because bridges renumber modes. See `firmware/main/appliance_state.{cpp,h}`.

### Forecasting

- **Open-Meteo** for both the solar PV forecast and weather features (`temperature_2m`, `cloud_cover`). Free, no API key, generous limits.
- Put forecast providers behind a thin abstraction. Solcast Hobbyist is the fallback for the solar piece if Open-Meteo accuracy proves insufficient after comparison.
- End-of-day cron builds the next-day prediction; add a morning refresh (solar forecasts sharpen closer to the day).
- **Surplus is predicted directly** from the solar forecast via an on-device regression (see ML approach). The earlier `surplus = solar − consumption` subtraction is kept only as the cold-start fallback until the regression has enough history. (This supersedes the original "do not predict surplus directly" rule — predicting it directly avoids stacking solar-forecast error on top of consumption-prediction error.)

### ML approach

- **Surplus regression (current):** on-device linear model `surplus[h] = a[h]·solar_forecast[h] + b[h][dow]`. A per-hour slope `a[h]` (pooled over all training days) maps issued-forecast watts to actual surplus; a per-(hour, day-of-week) intercept `b[h][dow]` captures the baseload floor. The training label is **negated net grid power** (`−grid_hourly`, i.e. export). Trained nightly from paired `solar-forecast-*` + `grid-hourly-*` history; persisted to `/littlefs/surplus-model`. Implemented in `firmware/main/surplus_model.{c,h}`; consumed by `surplus_forecast_compute`.
- **Consumption baseline (fallback):** "same weekday, averaged over the last N weeks" — `consumption_forecast.c`. Feeds the cold-start `solar − consumption` fallback.
- Next step if the linear model underperforms: gradient boosting (per time-of-day bucket) with lag + weather + calendar features. On-device inference, off-device training.
- Realistic accuracy: 15–30% MAPE on hourly consumption. Daily totals predict far better than hourly shape.
- **Per-program appliance profiles:** for an appliance linked to a Matter appliance, nightly profiling bounds cycles by Operational State (Running/Paused) on days with a state log, and tags each cycle with its program. It keeps per-program stats (runs, power, length, energy, weekday runs) beside the all-cycles stats (`appliance_profile.{c,h}`, profile version 3; version 2 still loads).

### Scheduler

- Appliance profiles have **shape** (a power vector over the cycle), not flat power × time. Learn mean + stddev per appliance; optionally cluster by program (eco/intensive).
- Optimise by sliding the appliance power profile across the predicted surplus curve, maximising self-consumption `Σ min(profile[i], surplus[t+i])` subject to earliest/latest-start constraints.
- Output is a window ("run the dishwasher 13:00–15:00").
- A linked appliance is sized from one program's profile: the program selected on the machine (today, not already running), else the program run most on that weekday, else all cycles. Each run reports `program` and `program_source` (`selected` / `weekday` / `all`). A program needs 3 learned runs before it is used.
- For dishwasher/washer: **delay-start only** — never mid-cycle pause a machine full of water. The shim advertises these as deferrable-but-not-pausable in its DEM forecast.

### Build order

1. Log consumption + solar actuals (1-min, per-day files).
2. Pull the daily solar forecast and store it.
3. Same-weekday-average consumption baseline (now the surplus cold-start fallback).
4. Predict surplus directly via on-device regression on the solar forecast; fall back to `solar − consumption` until trained.
5. Appliance window optimiser against shaped profiles.
6. Replace the linear regression with the gradient-boosting model only if it does not beat it meaningfully.

<!-- PROJECT CONTEXT END -->
