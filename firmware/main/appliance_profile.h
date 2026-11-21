#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define APPLIANCE_PROFILE_MAGIC   0x41505231u  // "APR1"
#define APPLIANCE_PROFILE_VERSION 3            // 3 added the per-program stats; 2 still loads
#define APPLIANCE_PROFILE_PROGRAMS 8           // per-program entries kept (most runs first)

// Stats for one program of an appliance linked to a Matter appliance device.
// program_id is the appliance's catalogue id (see appliance_state.h).
typedef struct {
    uint8_t  program_id;
    uint8_t  reserved;
    uint16_t runs;                 // cycles of this program in the window
    int32_t  avg_power_mw;         // mean power while running
    int32_t  std_power_mw;
    uint32_t avg_len_min;          // mean cycle length (minutes)
    uint32_t std_len_min;
    uint32_t avg_energy_mwh;       // mean energy per cycle
    uint16_t dow_runs[7];          // cycles on each weekday, by tm_wday (0 = Sunday)
} appliance_program_profile_t;

// Learned per-appliance usage profile, derived nightly from a rolling window of
// the appliance's per-minute power history (/sdcard/node-<graphId>-*). The
// scheduler uses these to slide an appliance's run across the predicted surplus.
//
// "standby" is the idle draw when the appliance is plugged in but not running; a
// "program" (run cycle) is a contiguous stretch where the draw rises above
// standby. Program stats are the mean and stddev across all cycles in the window.
// The dow_* arrays break the same cycles down by the weekday they ran on, indexed
// by tm_wday (0 = Sunday), to show when in the week the appliance is used.
//
// When the appliance is linked to a Matter appliance device, days with a state
// log (/sdcard/state-<graphId>-*) bound each cycle by the device's Operational
// State instead of the power thresholds, and tag it with the program it ran.
// programs[] then holds the stats per program; program_entries is 0 otherwise.
// Persisted to /sdcard/profile-<graphId>.
typedef struct {
    uint32_t magic;                // APPLIANCE_PROFILE_MAGIC
    uint16_t version;              // APPLIANCE_PROFILE_VERSION
    uint16_t window_days;          // days of history scanned
    uint32_t trained_unix;         // when the profile was computed
    int32_t  standby_mw;           // estimated idle draw (centre of the modal 5 W band; 0 if idle is 0-5 W)
    int32_t  avg_program_power_mw; // mean power while running
    int32_t  std_program_power_mw; // stddev of per-cycle mean power
    uint32_t avg_program_len_min;  // mean cycle length (minutes)
    uint32_t std_program_len_min;  // stddev of cycle length (minutes)
    uint16_t program_count;        // cycles detected in the window
    uint16_t days_with_data;       // days that had any minute records
    uint16_t dow_days[7];          // days of each weekday that had any minute records
    uint16_t dow_runs[7];          // cycles detected on each weekday
    uint32_t dow_energy_mwh[7];    // energy drawn by those cycles (mWh)
    // Version 3 onwards. Zeroed when a version 2 profile is loaded.
    uint8_t  program_entries;      // valid entries in programs[]
    uint8_t  reserved[3];
    appliance_program_profile_t programs[APPLIANCE_PROFILE_PROGRAMS];
} appliance_profile_t;

// Analyse one appliance's last window_days of per-minute history, derive its
// standby power, average program power and average program length, and persist
// the profile to /sdcard/profile-<graph_id>. Returns the number of program
// cycles detected (0 if the appliance never ran in the window — a profile is
// still written with the standby figure and zeroed program fields).
int appliance_profile_train(const char *graph_id, int window_days);

// Enumerate every appliance node in the topology graph (any node wired to the
// consumer unit that is not the grid, solar or battery) and train each.
void appliance_profile_train_all(int window_days);

// Buffer sizes for appliance_enumerate(): graph ids are filesystem-safe tokens
// (<=32 chars); names come from the node's settings label and may carry emoji.
#define APPLIANCE_ID_MAX_LEN   40
#define APPLIANCE_NAME_MAX_LEN 64

// List the appliance nodes in the topology graph (same set trained nightly).
// Fills ids[i] with the stable graph id and names[i] with the user-facing name
// (settings.name, falling back to settings.label, then the id). Returns the
// number written (capped at max). Used by the scheduler.
size_t appliance_enumerate(char ids[][APPLIANCE_ID_MAX_LEN],
                           char names[][APPLIANCE_NAME_MAX_LEN],
                           size_t max);

// Load one appliance's persisted profile from /sdcard/profile-<graph_id> into
// out, validating the magic/version. Returns false if absent or invalid.
bool appliance_profile_load(const char *graph_id, appliance_profile_t *out);

// True if the appliance node carries settings.excludeFromScheduling == true,
// marking it as non-deferrable (e.g. a hob or oven), or is excluded from learning.
// The scheduler skips these. Defaults to false on any missing node/field or parse error.
bool appliance_is_excluded(const char *graph_id);

// True if the appliance node carries settings.excludeFromLearning == true. Training
// skips these and leaves any existing profile as it is. Defaults to false on any
// missing node/field or parse error.
bool appliance_is_excluded_from_learning(const char *graph_id);

// Read back one appliance's persisted profile as JSON. Caller must free.
// Shape: {"trained":bool,"graph_id":"..","standby_w":F,"avg_program_power_w":F,
//   "std_program_power_w":F,"avg_program_len_min":N,"std_program_len_min":N,
//   "program_count":N,"days_with_data":N,"trained_unix":N,"window_days":N,
//   "weekdays":[{"days":N,"runs_per_day":F,"energy_wh_per_day":F}, ... x7],
//   "programs":[{"id":N,"name":"..","runs":N,"avg_program_power_w":F,"std_program_power_w":F,
//     "avg_program_len_min":N,"std_program_len_min":N,"energy_wh":F,"weekday_runs":[N x7]}],
//   "device":{"node_id":N,"endpoint_id":N,"device_type":N,"reachable":bool,
//     "operational_state":N|null,"program_id":N|null,"program":"..","phase":"..",
//     "countdown_s":N|null}}
// "weekdays" and "weekday_runs" run Monday to Sunday; "days" is how many of that
// weekday had data and the two averages are over those days (0 when there were
// none). "programs" is empty and "device" absent for an appliance with no linked
// device. "device" is present even before the first training.
char *appliance_profile_json(const char *graph_id);

// List every appliance's persisted profile as a JSON array. Caller must free.
// Shape: {"appliances":[ <object as above>, ... ]}
char *appliance_profile_all_json(void);

#ifdef __cplusplus
}
#endif
