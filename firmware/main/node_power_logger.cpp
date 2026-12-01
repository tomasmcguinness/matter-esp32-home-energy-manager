#include "node_power_logger.h"
#include "power_logger.h"        // power_record_t + grid file writer/rollup
#include "consumption_forecast.h"
#include "value_cache.h"
#include "tariff.h"
#include "appliance_profile.h"   // appliance_enumerate (display names)
#include "appliance_state.h"     // per-minute state log of linked appliance devices
#include "managers/node_manager.h"

#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include <ctype.h>
#include <time.h>
#include <math.h>
#include <dirent.h>
#include <unistd.h>
#include <algorithm>
#include <string>
#include <vector>
#include <utility>

#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "esp_heap_caps.h"
#include "esp_timer.h"
#include "esp_log.h"
#include "cJSON.h"

#define TAG       "node_power_logger"
#define SD_BASE  "/sdcard"
#define SAMPLE_US (15ULL * 1000000ULL) // pull a reading every 15 s
#define FLUSH_US  (60ULL * 1000000ULL) // flush one averaged record per minute

// Matter ElectricalPowerMeasurement cluster / ActivePower attribute ids. Kept
// local so this module stays Matter-SDK-free, like ValueCache. These match the
// ids used in matter_controller.cpp and the web UI.
static constexpr uint32_t EPM_CLUSTER_ID         = 0x0090;
static constexpr uint32_t EPM_ACTIVE_POWER_ATTR  = 0x0008;
// Power Source cluster / BatPercentRemaining (half-percent units, 0..200).
static constexpr uint32_t PS_CLUSTER_ID          = 0x002F;
static constexpr uint32_t PS_BAT_PERCENT_ATTR    = 0x000C;

static const char *CONSUMER_UNIT_ID = "consumer_unit";
static const char *GRID_NODE_ID     = "grid_meter";

// One accumulator per recorded topology node. Mirrors power_logger's s_accum,
// but there is one per stream and it is filled by polling the ValueCache.
struct stream_t {
    std::string graph_id;       // stable topology graph node id (file key)
    uint64_t    node_id     = 0; // Matter node id (cache lookup)
    uint16_t    endpoint_id = 0; // Matter endpoint id (cache lookup)
    bool        is_grid     = false; // grid meter: persisted to the grid-* files
    const char *role        = "load"; // "grid" | "solar" | "load" from the CU handle, or "battery"
    int64_t     sum_mw      = 0;
    uint32_t    count       = 0;
    uint32_t    unix_minute = 0; // start of the minute being accumulated
    int32_t     soc_half_pct = -1; // battery only: latest state of charge, -1 = none seen
};

static SemaphoreHandle_t     s_mutex;
static std::vector<stream_t> s_streams;
static esp_timer_handle_t    s_sample_timer;
static esp_timer_handle_t    s_flush_timer;
static esp_timer_handle_t    s_daily_timer;
static SemaphoreHandle_t     s_compute_mutex; // serialises the worker and recompute_from
static SemaphoreHandle_t     s_hist_mutex;    // guards the usage history rows
static TaskHandle_t          s_hist_task;

#define HIST_TASK_STACK    8192
#define HIST_TASK_PRIO     3            // below the web server: this is background work
#define HIST_BIT_MIDNIGHT  (1 << 0)
#define HIST_BIT_REFRESH   (1 << 1)

static void history_task(void *arg);
static void schedule_midnight_rollup(void);
static void day_cached(const char *date);

// Copy a node/date token into out only if it is filesystem-safe ([A-Za-z0-9_-],
// length 1..32). Blocks '/', '.' and anything that could escape /sdcard.
static bool sanitize_token(const char *tok, char *out, size_t out_len)
{
    if (!tok) return false;
    size_t n = strlen(tok);
    if (n == 0 || n > 32 || n >= out_len) return false;
    for (size_t i = 0; i < n; i++) {
        char c = tok[i];
        bool ok = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
                  (c >= '0' && c <= '9') || c == '_' || c == '-';
        if (!ok) return false;
        out[i] = c;
    }
    out[n] = '\0';
    return true;
}

static void date_from_unix(uint32_t ts, char *buf, size_t len)
{
    time_t t = (time_t)ts;
    struct tm tm_info;
    localtime_r(&t, &tm_info);
    strftime(buf, len, "%Y-%m-%d", &tm_info);
}

static const char *json_str(cJSON *obj, const char *key)
{
    cJSON *j = cJSON_GetObjectItemCaseSensitive(obj, key);
    return cJSON_IsString(j) ? j->valuestring : nullptr;
}

// A "distribution node" is a board that loads hang off: the main consumer unit
// or any sub consumer unit. A metered node wired to either is a stream; an edge
// between two distribution nodes (the CU -> sub-CU feed) is not, so the sub-CU
// board itself is never tracked. Works for arbitrarily nested sub-boards.
static bool is_distribution_node(cJSON *nodes, const char *id)
{
    if (!id) return false;
    if (strcmp(id, CONSUMER_UNIT_ID) == 0) return true;
    cJSON *n = nullptr;
    cJSON_ArrayForEach(n, nodes) {
        const char *nid = json_str(n, "id");
        if (!nid || strcmp(nid, id) != 0) continue;
        cJSON *settings = cJSON_GetObjectItemCaseSensitive(n, "settings");
        const char *t = settings ? json_str(settings, "type") : nullptr;
        return t && strcmp(t, "subConsumerUnit") == 0;
    }
    return false;
}

// Rebuild the set of recorded streams from the topology graph: every node wired
// to the consumer unit that maps to a Matter endpoint, including the grid. All
// streams are sampled identically (polled from the ValueCache); the grid is
// flagged so it persists to the grid-* files power_logger owns. Called at init
// and once per flush so topology edits are picked up without parsing the graph
// on every sample.
static void refresh_streams(void)
{
    char *raw = node_manager_get_all_json();
    if (!raw) return;
    cJSON *root = cJSON_Parse(raw);
    free(raw);
    if (!root) return;

    cJSON *nodes = cJSON_GetObjectItemCaseSensitive(root, "nodes");
    cJSON *edges = cJSON_GetObjectItemCaseSensitive(root, "edges");

    // Collect graph ids connected to the CU, remembering which is the grid.
    std::vector<std::pair<std::string, const char *>> connected; // (graph id, role)
    cJSON *e = nullptr;
    cJSON_ArrayForEach(e, edges) {
        const char *src = json_str(e, "source");
        const char *tgt = json_str(e, "target");
        if (!src || !tgt) continue;

        // The home battery hangs off the inverter's `battery` handle rather than
        // the CU. Record it too so the solar/grid split can track what it stores.
        const char *src_handle = json_str(e, "sourceHandle");
        if (src_handle && strcmp(src_handle, "battery") == 0) {
            bool seen = false;
            for (const auto &c : connected) if (c.first == tgt) { seen = true; break; }
            if (!seen) connected.emplace_back(tgt, "battery");
            continue;
        }

        // The metered node is the non-distribution end of an edge that touches a
        // distribution node. Edges between two distribution nodes (CU -> sub-CU)
        // are the feed, not a stream, so they are skipped.
        bool src_dist = is_distribution_node(nodes, src);
        bool tgt_dist = is_distribution_node(nodes, tgt);

        std::string other;
        const char *cu_handle = nullptr;
        if (src_dist && !tgt_dist) { other = tgt; cu_handle = json_str(e, "sourceHandle"); }
        else if (tgt_dist && !src_dist) { other = src; cu_handle = json_str(e, "targetHandle"); }
        else continue;

        // The tariff source hangs off the CU but meters nothing.
        if (cu_handle && strcmp(cu_handle, "tariff") == 0) continue;

        bool is_grid = other == GRID_NODE_ID || (cu_handle && strcmp(cu_handle, "grid") == 0);
        const char *role = is_grid ? "grid"
                         : (cu_handle && strncmp(cu_handle, "solar", 5) == 0) ? "solar"
                         : "load";

        bool seen = false;
        for (const auto &c : connected) if (c.first == other) { seen = true; break; }
        if (!seen) connected.emplace_back(other, role);
    }

    // Resolve each connected graph id to its Matter node/endpoint via settings.
    std::vector<stream_t> next;
    for (const auto &[gid, role] : connected) {
        char clean[40];
        if (!sanitize_token(gid.c_str(), clean, sizeof(clean))) continue;

        cJSON *n = nullptr;
        cJSON_ArrayForEach(n, nodes) {
            const char *id = json_str(n, "id");
            if (!id || gid != id) continue;
            cJSON *settings = cJSON_GetObjectItemCaseSensitive(n, "settings");
            cJSON *nid = cJSON_GetObjectItemCaseSensitive(settings, "nodeId");
            cJSON *eid = cJSON_GetObjectItemCaseSensitive(settings, "endpointId");
            if (cJSON_IsNumber(nid) && cJSON_IsNumber(eid)) {
                stream_t s;
                s.graph_id    = clean;
                s.node_id     = (uint64_t)nid->valuedouble;
                s.endpoint_id = (uint16_t)eid->valuedouble;
                s.role        = role;
                s.is_grid     = strcmp(role, "grid") == 0;
                next.push_back(std::move(s));
            }
            break;
        }
    }
    cJSON_Delete(root);

    xSemaphoreTake(s_mutex, portMAX_DELAY);
    s_streams = std::move(next); // accumulators start fresh; flush runs first so nothing is lost
    xSemaphoreGive(s_mutex);

    ESP_LOGI(TAG, "Tracking %u node power stream(s)", (unsigned)s_streams.size());
}

static void on_sample_timer(void *arg)
{
    std::vector<ValueCacheEntry> snap = ValueCache::instance().snapshot();
    time_t now = time(NULL);
    uint32_t minute_start = (uint32_t)(now - (now % 60));

    xSemaphoreTake(s_mutex, portMAX_DELAY);
    for (auto &s : s_streams) {
        for (const auto &v : snap) {
            if (!v.valid) continue;
            if (v.node_id != s.node_id || v.endpoint_id != s.endpoint_id) continue;
            if (v.cluster_id != EPM_CLUSTER_ID || v.attribute_id != EPM_ACTIVE_POWER_ATTR) continue;
            if (s.count == 0) s.unix_minute = minute_start;
            s.sum_mw += v.value; // stored with the raw Matter sign (+ = into the device)
            s.count++;
            break;
        }
        // The battery's state of charge anchors the solar/grid ledger.
        if (strcmp(s.role, "battery") != 0) continue;
        for (const auto &v : snap) {
            if (!v.valid) continue;
            if (v.node_id != s.node_id || v.endpoint_id != s.endpoint_id) continue;
            if (v.cluster_id != PS_CLUSTER_ID || v.attribute_id != PS_BAT_PERCENT_ATTR) continue;
            if (v.value >= 0 && v.value <= 200) s.soc_half_pct = (int32_t)v.value;
            break;
        }
    }
    xSemaphoreGive(s_mutex);
}

static void write_record(const char *prefix, const char *graph_id, const power_record_t *rec)
{
    char date[16];
    date_from_unix(rec->unix_minute, date, sizeof(date));

    char path[96];
    snprintf(path, sizeof(path), "%s/%s-%s-%s", SD_BASE, prefix, graph_id, date);

    FILE *f = fopen(path, "ab");
    if (!f) {
        ESP_LOGW(TAG, "Cannot open %s for write", path);
        return;
    }
    fwrite(rec, sizeof(*rec), 1, f);
    fclose(f);
}

static void on_flush_timer(void *arg)
{
    // Drain the completed accumulators under the lock, write outside it.
    struct pending_t { std::string graph_id; power_record_t rec; bool is_grid; int32_t soc_half_pct; };
    std::vector<pending_t> pending;

    xSemaphoreTake(s_mutex, portMAX_DELAY);
    for (auto &s : s_streams) {
        if (s.count == 0) continue;
        power_record_t rec = { s.unix_minute, (int32_t)(s.sum_mw / s.count) };
        pending.push_back({ s.graph_id, rec, s.is_grid, s.soc_half_pct });
        s.sum_mw = 0;
        s.count = 0;
        s.unix_minute = 0;
        s.soc_half_pct = -1;
    }
    xSemaphoreGive(s_mutex);

    for (const auto &p : pending) {
        if (p.is_grid)
            power_logger_write_grid_minute(p.rec.unix_minute, p.rec.power_mw);
        else
            write_record("node", p.graph_id.c_str(), &p.rec);
        if (p.soc_half_pct >= 0) {
            power_record_t soc = { p.rec.unix_minute, p.soc_half_pct };
            write_record("soc", p.graph_id.c_str(), &soc);
        }
    }

    // Linked appliance devices log their state alongside the minute's power.
    appliance_state_log_minute();

    // Pick up topology edits for the next minute.
    refresh_streams();
}

// Runs on the history worker, so it cannot interleave with a history refresh and
// the SD work does not hold up the sample and flush timers.
static void run_midnight_job(void)
{
    time_t now = time(NULL);
    struct tm tm_info;
    localtime_r(&now, &tm_info);

    struct tm yesterday_tm = tm_info;
    yesterday_tm.tm_mday -= 1;
    mktime(&yesterday_tm);
    char yesterday[11];
    strftime(yesterday, sizeof(yesterday), "%Y-%m-%d", &yesterday_tm);

    struct tm tomorrow_tm = tm_info;
    tomorrow_tm.tm_mday += 1;
    mktime(&tomorrow_tm);
    char tomorrow[11];
    strftime(tomorrow, sizeof(tomorrow), "%Y-%m-%d", &tomorrow_tm);

    // Roll up yesterday's per-minute data to hourly, for both the per-node
    // streams and the grid, then build tomorrow's consumption forecast from the
    // freshly-rolled grid-hourly history.
    xSemaphoreTake(s_compute_mutex, portMAX_DELAY);
    node_power_logger_rollup_hourly(yesterday);
    power_logger_rollup_hourly(yesterday);
    day_cached(yesterday); // freeze yesterday's split and cost, carrying the battery ledger on
    consumption_forecast_compute(tomorrow);
    xSemaphoreGive(s_compute_mutex);
}

static void on_midnight_timer(void *arg)
{
    xTaskNotify(s_hist_task, HIST_BIT_MIDNIGHT, eSetBits);
    schedule_midnight_rollup();
}

static void schedule_midnight_rollup(void)
{
    time_t now = time(NULL);
    struct tm tm_info;
    localtime_r(&now, &tm_info);
    tm_info.tm_hour = 0;
    tm_info.tm_min  = 0;
    tm_info.tm_sec  = 0;
    tm_info.tm_mday += 1;
    time_t next_midnight = mktime(&tm_info);
    uint64_t delay_us = (uint64_t)(next_midnight - now) * 1000000ULL;
    esp_timer_start_once(s_daily_timer, delay_us);
    ESP_LOGI(TAG, "Daily node rollup scheduled in %llu s", (unsigned long long)(next_midnight - now));
}

esp_err_t node_power_logger_init(void)
{
    s_mutex = xSemaphoreCreateMutex();
    s_compute_mutex = xSemaphoreCreateMutex();
    s_hist_mutex = xSemaphoreCreateMutex();
    if (!s_mutex || !s_compute_mutex || !s_hist_mutex)
        return ESP_ERR_NO_MEM;

    refresh_streams();

    esp_timer_create_args_t sample_args = {
        .callback = on_sample_timer,
        .arg      = NULL,
        .name     = "node_pwr_sample",
    };
    esp_err_t err = esp_timer_create(&sample_args, &s_sample_timer);
    if (err != ESP_OK) return err;
    err = esp_timer_start_periodic(s_sample_timer, SAMPLE_US);
    if (err != ESP_OK) return err;

    esp_timer_create_args_t flush_args = {
        .callback = on_flush_timer,
        .arg      = NULL,
        .name     = "node_pwr_flush",
    };
    err = esp_timer_create(&flush_args, &s_flush_timer);
    if (err != ESP_OK) return err;
    err = esp_timer_start_periodic(s_flush_timer, FLUSH_US);
    if (err != ESP_OK) return err;

    esp_timer_create_args_t daily_args = {
        .callback = on_midnight_timer,
        .arg      = NULL,
        .name     = "node_pwr_daily",
    };
    err = esp_timer_create(&daily_args, &s_daily_timer);
    if (err != ESP_OK) return err;

    if (xTaskCreate(history_task, "usage_history", HIST_TASK_STACK, NULL, HIST_TASK_PRIO, &s_hist_task) != pdPASS)
        return ESP_ERR_NO_MEM;

    schedule_midnight_rollup();

    return ESP_OK;
}

char *node_power_logger_day_json(const char *node_id, const char *date_str)
{
    cJSON *root = cJSON_CreateObject();
    cJSON *arr  = cJSON_AddArrayToObject(root, "records");

    char node[40], date[16];
    if (sanitize_token(node_id, node, sizeof(node)) &&
        sanitize_token(date_str, date, sizeof(date)))
    {
        char path[96];
        snprintf(path, sizeof(path), "%s/node-%s-%s", SD_BASE, node, date);

        FILE *f = fopen(path, "rb");
        if (f) {
            power_record_t rec;
            while (fread(&rec, sizeof(rec), 1, f) == 1) {
                cJSON *obj = cJSON_CreateObject();
                cJSON_AddNumberToObject(obj, "minute",  (double)rec.unix_minute);
                cJSON_AddNumberToObject(obj, "power_w", rec.power_mw / 1000.0);
                cJSON_AddItemToArray(arr, obj);
            }
            fclose(f);
        }
    }

    char *json = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    return json; // caller must free
}

static void rollup_one(const char *graph_id, const char *date)
{
    char src_path[96];
    snprintf(src_path, sizeof(src_path), "%s/node-%s-%s", SD_BASE, graph_id, date);

    FILE *f = fopen(src_path, "rb");
    if (!f) return;

    int64_t  hour_sum[24]   = {0};
    uint32_t hour_count[24] = {0};
    uint32_t hour_ts[24]    = {0};

    power_record_t rec;
    while (fread(&rec, sizeof(rec), 1, f) == 1) {
        struct tm tm;
        time_t t = (time_t)rec.unix_minute;
        localtime_r(&t, &tm);
        int h = tm.tm_hour;
        if (hour_ts[h] == 0) {
            tm.tm_min = 0;
            tm.tm_sec = 0;
            hour_ts[h] = (uint32_t)mktime(&tm);
        }
        hour_sum[h]   += rec.power_mw;
        hour_count[h] ++;
    }
    fclose(f);

    char dst_path[96];
    snprintf(dst_path, sizeof(dst_path), "%s/nodeh-%s-%s", SD_BASE, graph_id, date);

    FILE *out = fopen(dst_path, "wb");
    if (!out) {
        ESP_LOGE(TAG, "Cannot create %s", dst_path);
        return;
    }

    for (int h = 0; h < 24; h++) {
        if (hour_count[h] == 0) continue;
        power_record_t hrec = {
            hour_ts[h],
            (int32_t)(hour_sum[h] / hour_count[h]),
        };
        fwrite(&hrec, sizeof(hrec), 1, out);
    }
    fclose(out);
}

esp_err_t node_power_logger_rollup_hourly(const char *date_str)
{
    char date[16];
    if (!sanitize_token(date_str, date, sizeof(date)))
        return ESP_ERR_INVALID_ARG;

    DIR *dir = opendir(SD_BASE);
    if (!dir)
        return ESP_FAIL;

    // Minute files are "node-<id>-<date>"; hourly files are "nodeh-<id>-<date>"
    // and are skipped because they do not begin with the "node-" prefix.
    char suffix[20];
    snprintf(suffix, sizeof(suffix), "-%s", date);
    size_t suffix_len = strlen(suffix);

    // Collect matching graph ids first, then roll up, so we are not reading the
    // directory and opening files in it at the same time.
    std::vector<std::string> ids;
    struct dirent *ent;
    while ((ent = readdir(dir)) != NULL) {
        const char *name = ent->d_name;
        if (strncmp(name, "node-", 5) != 0) continue;
        size_t name_len = strlen(name);
        if (name_len <= 5 + suffix_len) continue;
        if (strcmp(name + name_len - suffix_len, suffix) != 0) continue;

        size_t id_len = name_len - 5 - suffix_len;
        char graph_id[40];
        if (id_len == 0 || id_len >= sizeof(graph_id)) continue;
        memcpy(graph_id, name + 5, id_len);
        graph_id[id_len] = '\0';
        ids.emplace_back(graph_id);
    }
    closedir(dir);

    for (const auto &id : ids)
        rollup_one(id.c_str(), date);

    ESP_LOGI(TAG, "Hourly node rollup complete for %s (%u node(s))", date, (unsigned)ids.size());
    return ESP_OK;
}

char *node_power_logger_hourly_json(const char *node_id, const char *date_str)
{
    cJSON *root = cJSON_CreateObject();
    cJSON *arr  = cJSON_AddArrayToObject(root, "records");

    char node[40], date[16];
    if (sanitize_token(node_id, node, sizeof(node)) &&
        sanitize_token(date_str, date, sizeof(date)))
    {
        char path[96];
        snprintf(path, sizeof(path), "%s/nodeh-%s-%s", SD_BASE, node, date);

        FILE *f = fopen(path, "rb");
        if (f) {
            power_record_t rec;
            while (fread(&rec, sizeof(rec), 1, f) == 1) {
                cJSON *obj = cJSON_CreateObject();
                cJSON_AddNumberToObject(obj, "hour",    (double)rec.unix_minute);
                cJSON_AddNumberToObject(obj, "power_w", rec.power_mw / 1000.0);
                cJSON_AddItemToArray(arr, obj);
            }
            fclose(f);
        }
    }

    char *json = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    return json; // caller must free
}

// Energy in kWh for one stream-day. The hourly rollup is preferred (each record
// is a 1-hour average, so Σ mW / 1e6 = kWh); days not yet rolled up (today, or
// a missed midnight job) fall back to the minute file (Σ mW / 60 / 1e6).
// Returns false when neither file exists so callers can tell "no data" from 0.
static bool file_kwh(const char *hourly_path, const char *minute_path, double *kwh)
{
    const char *paths[2]   = { hourly_path, minute_path };
    const double divisor[2] = { 1e6, 60.0 * 1e6 };
    for (int i = 0; i < 2; i++) {
        FILE *f = fopen(paths[i], "rb");
        if (!f) continue;
        int64_t sum_mw = 0;
        power_record_t rec;
        while (fread(&rec, sizeof(rec), 1, f) == 1)
            sum_mw += rec.power_mw;
        fclose(f);
        *kwh = (double)sum_mw / divisor[i];
        return true;
    }
    return false;
}

// Power a device supplies to the premises, from its stored reading. Readings are
// kept with the raw Matter sign (+ = into the device, - = the device supplying),
// so an inverter generating or a battery discharging reads negative. Grid and
// load readings are used as stored: + = import / consumption.
static inline int32_t supplied_mw(int32_t raw_mw) { return -raw_mw; }

struct stream_info_t { std::string graph_id; const char *role; bool is_grid; };

bool node_power_logger_has_role(const char *role)
{
    bool found = false;
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    for (const auto &s : s_streams)
        if (strcmp(s.role, role) == 0) { found = true; break; }
    xSemaphoreGive(s_mutex);
    return found;
}

static std::vector<stream_info_t> snapshot_streams(void)
{
    std::vector<stream_info_t> streams;
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    for (const auto &s : s_streams)
        streams.push_back({ s.graph_id, s.role, s.is_grid });
    xSemaphoreGive(s_mutex);
    return streams;
}

// Minutes in a local day (1380..1500 across DST changes), indexed from local midnight.
static constexpr int kMaxDayMinutes = 1500;

// Load a minute file into per-minute-of-day mW, indexed from day_start. Returns
// false if the file is absent. Minutes with no record stay at `fill`.
static bool load_minutes(const char *path, time_t day_start, std::vector<int32_t> &mw, int32_t fill = 0)
{
    FILE *f = fopen(path, "rb");
    if (!f) return false;
    mw.assign(kMaxDayMinutes, fill);
    power_record_t rec;
    while (fread(&rec, sizeof(rec), 1, f) == 1) {
        long idx = ((long)rec.unix_minute - (long)day_start) / 60;
        if (idx >= 0 && idx < kMaxDayMinutes) mw[idx] = rec.power_mw;
    }
    fclose(f);
    return true;
}

struct day_cost_t {
    uint16_t currency = 0;
    uint8_t  decimals = 0;
    std::vector<std::pair<std::string, double>> cost; // graph id (or UNMONITORED_KEY) -> money units
};

// Bump when the way a day is costed changes, so cached costs are recomputed.
// 2: battery discharge carries the price of the grid charge it holds.
static constexpr int kCostModel = 2;

static const char *UNMONITORED_KEY = "__unmonitored";


static void cost_path(const char *date, char *buf, size_t len)
{
    snprintf(buf, len, "%s/cost-%s", SD_BASE, date);
}

static bool read_cost_cache(const char *date, day_cost_t &out)
{
    char path[64];
    cost_path(date, path, sizeof(path));
    FILE *f = fopen(path, "rb");
    if (!f) return false;
    fseek(f, 0, SEEK_END);
    long len = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (len <= 0 || len > 8192) { fclose(f); return false; }
    std::string buf((size_t)len, '\0');
    size_t got = fread(&buf[0], 1, (size_t)len, f);
    fclose(f);
    if (got != (size_t)len) return false;

    cJSON *root = cJSON_Parse(buf.c_str());
    if (!root) return false;
    cJSON *cur  = cJSON_GetObjectItemCaseSensitive(root, "currency");
    cJSON *dec  = cJSON_GetObjectItemCaseSensitive(root, "decimals");
    cJSON *cost = cJSON_GetObjectItemCaseSensitive(root, "cost");
    cJSON *model = cJSON_GetObjectItemCaseSensitive(root, "model");
    bool ok = cJSON_IsNumber(cur) && cJSON_IsNumber(dec) && cJSON_IsObject(cost) &&
              cJSON_IsNumber(model) && (int)model->valuedouble == kCostModel;
    if (ok) {
        out.currency = (uint16_t)cur->valuedouble;
        out.decimals = (uint8_t)dec->valuedouble;
        out.cost.clear();
        cJSON *c = nullptr;
        cJSON_ArrayForEach(c, cost)
            if (cJSON_IsNumber(c)) out.cost.emplace_back(c->string, c->valuedouble);
    }
    cJSON_Delete(root);
    return ok;
}

static void write_cost_cache(const char *date, const day_cost_t &dc)
{
    cJSON *root = cJSON_CreateObject();
    cJSON_AddNumberToObject(root, "model", kCostModel);
    cJSON_AddNumberToObject(root, "currency", dc.currency);
    cJSON_AddNumberToObject(root, "decimals", dc.decimals);
    cJSON *cost = cJSON_AddObjectToObject(root, "cost");
    for (const auto &c : dc.cost) cJSON_AddNumberToObject(cost, c.first.c_str(), c.second);
    char *json = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    if (!json) return;

    char path[64];
    cost_path(date, path, sizeof(path));
    FILE *f = fopen(path, "wb");
    if (f) {
        fputs(json, f);
        fclose(f);
    }
    free(json);
}


// ---- Solar vs grid energy split, and cost --------------------------------------
// Each minute, house consumption (grid + inverter AC output) is supplied by grid
// import, PV directly, and battery discharge. Every load (and the unmonitored
// remainder) takes the same mix, in proportion to its draw.
//
// The same pass prices the day when it has a tariff. Grid import used by the
// house costs that slot's price. Import that charges the battery is not charged
// to the loads running then: the ledger keeps it as the cost of the grid energy
// the battery holds, and the loads pay it when that energy is discharged. Solar,
// used directly or from the battery, is free. Battery discharge is solar or grid according to where the energy it
// holds came from, tracked by a ledger carried from day to day. Files hold the
// raw Matter sign, so the inverter and battery are converted with supplied_mw().
// The inverter AC output is assumed to net battery flow (DC-coupled hybrid
// inverter), so a negative output while charging is power pulled from the grid.

// Energy held in the battery and the fraction of it that came from solar.
// Unknown origin (cold start, or drained) counts as grid, so the split never
// overstates self-consumption. On days with a state-of-charge log the energy is
// the usable charge above the reserve, in half-percent units (`soc`), so it
// cannot drift from what the battery really holds; on older days it is Wh
// integrated from the battery's power.
//
// The grid energy charged in that the battery still holds is tracked as kWh in
// (`gk`) and what it cost (`gc`, major currency units, so it survives a tariff
// changing its decimals). Only charge in a priced slot is counted, so gc / gk is
// the average price paid per kWh of grid charge. Both shrink in proportion as the
// battery discharges, so that price only moves when the battery charges.
struct battery_ledger_t {
    double e_wh  = 0.0;
    double f     = 0.0;
    bool   known = false;
    bool   soc   = false; // e_wh is usable state of charge, not Wh
    double gk    = 0.0;   // kWh of priced grid charge held
    double gc    = 0.0;   // what that charge cost, major currency units
};

struct day_split_t {
    // graph id (or UNMONITORED_KEY) -> (solar Wh, grid Wh)
    std::vector<std::pair<std::string, std::pair<double, double>>> wh;
    battery_ledger_t end;
    bool       priced = false; // the day has a tariff, so `cost` is filled
    day_cost_t cost;
};

// One 15-minute tariff slot: energy used and its cost (major currency units),
// PV generation, and the battery's last state-of-charge reading.
struct slot_cost_t {
    double  kwh      = 0.0;
    double  cost     = 0.0;
    bool    priced   = false;
    double  pv_kwh   = 0.0;
    int32_t soc_half = -1; // half-percent, -1 = no reading in the slot
};

static constexpr double kBatteryRoundTrip = 0.9;

// The lowest price in a day's tariff (major units), or -1 when nothing is priced.
// Battery energy of unknown origin is assumed to have been charged at it.
static double cheapest_price(const tariff_day_t &t)
{
    int64_t lo = TARIFF_NO_PRICE;
    for (int i = 0; i < TARIFF_SLOTS; i++)
        if (t.price[i] != TARIFF_NO_PRICE && (lo == TARIFF_NO_PRICE || t.price[i] < lo)) lo = t.price[i];
    return lo == TARIFF_NO_PRICE ? -1.0 : (double)lo / pow(10.0, t.decimals);
}

// Price per kWh delivered of the grid energy the battery holds: what was paid
// per kWh charged, grossed up for round-trip losses. `fallback` (per kWh
// charged) is used when no priced charge is held.
static double battery_grid_price(const battery_ledger_t &L, double fallback)
{
    double in = L.gk > 1e-6 ? L.gc / L.gk : fallback;
    return in / kBatteryRoundTrip;
}
// The inverter never discharges below this, so charge under it is not counted.
static constexpr int32_t kBatteryReserveHalfPct = 20; // 10 %

// Local midnight for a YYYY-MM-DD date.
static bool local_day_start(const char *date, time_t *out)
{
    struct tm tm_day = {};
    if (sscanf(date, "%d-%d-%d", &tm_day.tm_year, &tm_day.tm_mon, &tm_day.tm_mday) != 3) return false;
    tm_day.tm_year -= 1900;
    tm_day.tm_mon  -= 1;
    tm_day.tm_isdst = -1;
    *out = mktime(&tm_day);
    return true;
}

static bool compute_day_split(const char *date, const std::vector<stream_info_t> &streams,
                              const battery_ledger_t &start, day_split_t &out,
                              std::vector<battery_ledger_t> *hourly = nullptr,
                              std::vector<slot_cost_t> *slots = nullptr)
{
    time_t day_start;
    if (!local_day_start(date, &day_start)) return false;

    tariff_day_t tariff;
    bool priced = tariff_load_day(date, &tariff);
    double scale    = priced ? pow(10.0, tariff.decimals) : 1.0;
    double cheapest = priced ? cheapest_price(tariff) : -1.0;
    if (cheapest < 0) cheapest = 0.0;
    if (slots) slots->assign(TARIFF_SLOTS, slot_cost_t{});

    char path[96];
    std::vector<int32_t> grid, inv(kMaxDayMinutes, 0), bat(kMaxDayMinutes, 0), soc, tmp;
    bool have_soc = false;
    snprintf(path, sizeof(path), "%s/grid-%s", SD_BASE, date);
    if (!load_minutes(path, day_start, grid)) return false;

    std::vector<std::pair<std::string, std::vector<int32_t>>> loads;
    for (const auto &s : streams) {
        if (s.is_grid) continue;
        snprintf(path, sizeof(path), "%s/node-%s-%s", SD_BASE, s.graph_id.c_str(), date);
        if (!load_minutes(path, day_start, tmp)) tmp.assign(kMaxDayMinutes, 0);
        if (strcmp(s.role, "solar") == 0) {
            for (int i = 0; i < kMaxDayMinutes; i++) inv[i] += supplied_mw(tmp[i]);
        } else if (strcmp(s.role, "battery") == 0) {
            for (int i = 0; i < kMaxDayMinutes; i++) bat[i] += supplied_mw(tmp[i]);
            snprintf(path, sizeof(path), "%s/soc-%s-%s", SD_BASE, s.graph_id.c_str(), date);
            if (!have_soc) have_soc = load_minutes(path, day_start, soc, -1);
        } else {
            loads.emplace_back(s.graph_id, tmp);
        }
    }

    std::vector<double> load_solar(loads.size(), 0.0), load_grid(loads.size(), 0.0);
    std::vector<double> load_cost(loads.size(), 0.0);
    double un_solar = 0.0, un_grid = 0.0, un_cost = 0.0;
    battery_ledger_t L = start;
    // A ledger in Wh is re-based onto the first state-of-charge reading, keeping
    // its mix. The reverse has no conversion, so the history is dropped.
    bool rebase = have_soc && !L.soc;
    if (!have_soc && L.soc) L = battery_ledger_t{};
    double pend_s = 0.0, pend_g = 0.0; // charge since the last state-of-charge step
    double pend_gk = 0.0, pend_gc = 0.0; // ...its priced grid part, kWh and cost

    for (int i = 0; i < kMaxDayMinutes; i++) {
        // This minute's tariff slot and price (major units per kWh).
        time_t t = day_start + (time_t)i * 60;
        struct tm lt;
        localtime_r(&t, &lt);
        int slot = (lt.tm_hour * 60 + lt.tm_min) / TARIFF_SLOT_MINUTES;
        bool in_day = slot >= 0 && slot < TARIFF_SLOTS;
        bool slot_priced = priced && in_day && tariff.price[slot] != TARIFF_NO_PRICE;
        double price = slot_priced ? (double)tariff.price[slot] / scale : 0.0;

        double grid_w = grid[i] / 1000.0;
        double inv_w  = inv[i] / 1000.0;
        double bat_w  = bat[i] / 1000.0; // supplied: + discharging, - charging

        double loads_sum = 0.0;
        for (const auto &l : loads) loads_sum += l.second[i] > 0 ? l.second[i] / 1000.0 : 0.0;
        double total = grid_w + inv_w;
        if (loads_sum > total) total = loads_sum; // metering disagreement: never negative remainder

        if (total > 0) {
            // Grid share of the house (capped: when the inverter charges the
            // battery from the grid, import exceeds house use).
            double g = grid_w > 0 ? grid_w / total : 0.0;
            if (g > 1.0) g = 1.0;
            // Of the inverter's output, the part that came out of the battery.
            double inv_pos = inv_w > 0 ? inv_w : 0.0;
            double dis     = bat_w > 0 ? bat_w : 0.0;
            double b = inv_pos > 0 ? (dis < inv_pos ? dis : inv_pos) / inv_pos : 0.0;
            double f = L.known ? L.f : 0.0;
            double s = (1.0 - g) * ((1.0 - b) + b * f);

            for (size_t k = 0; k < loads.size(); k++) {
                int32_t v = loads[k].second[i];
                if (v <= 0) continue;
                double wh = v / 1000.0 / 60.0;
                load_solar[k] += wh * s;
                load_grid[k]  += wh * (1.0 - s);
            }
            double un_wh = (total - loads_sum) / 60.0;
            un_solar += un_wh * s;
            un_grid  += un_wh * (1.0 - s);

            if (priced) {
                // Import the house used, at this slot's price, plus the grid
                // share of the battery's output at what that charge cost.
                double used_import = grid_w > 0 ? (grid_w < total ? grid_w : total) : 0.0;
                double bat_house   = total * (1.0 - g) * b;
                double cost = used_import / 60000.0 * price +
                              bat_house / 60000.0 * (1.0 - f) * battery_grid_price(L, cheapest);
                for (size_t k = 0; k < loads.size(); k++) {
                    int32_t v = loads[k].second[i];
                    if (v > 0) load_cost[k] += cost * (v / 1000.0 / total);
                }
                un_cost += cost * ((total - loads_sum) / total);
                if (slots && in_day) (*slots)[slot].cost += cost;
            }
            if (slots && in_day) (*slots)[slot].kwh += total / 60000.0;
        }
        if (slots && in_day) {
            slot_cost_t &sc = (*slots)[slot];
            if (slot_priced) sc.priced = true;
            // PV generation: the inverter's AC output less what the battery
            // supplied to it (or plus what it took), per the DC-coupled assumption above.
            double pv_w = inv_w - bat_w;
            if (pv_w > 0) sc.pv_kwh += pv_w / 60000.0;
            if (have_soc && soc[i] >= 0) sc.soc_half = soc[i];
        }

        // Update the battery ledger with this minute's flow.
        if (have_soc) {
            if (bat_w < 0) {
                double c  = -bat_w;
                double cg = inv_w < 0 ? (-inv_w < c ? -inv_w : c) : 0.0; // pulled from the AC side
                pend_s += c - cg;
                pend_g += cg;
                if (slot_priced && cg > 0) {
                    pend_gk += cg / 60000.0;
                    pend_gc += cg / 60000.0 * price;
                }
            }
            if (soc[i] >= 0) { // else no reading this minute
                double u    = soc[i] > kBatteryReserveHalfPct ? soc[i] - kBatteryReserveHalfPct : 0.0;
                double held = L.known ? L.e_wh : 0.0;
                if (u <= 0) {
                    L = battery_ledger_t{}; // down to the reserve: nothing usable left
                    pend_s = pend_g = 0.0;  // charge below the reserve is not counted
                    pend_gk = pend_gc = 0.0;
                } else if (rebase && L.known) {
                    L.e_wh = u;
                    pend_s = pend_g = 0.0;
                    pend_gk = pend_gc = 0.0;
                } else if (u > held) {
                    // The rise takes the mix of the charge that produced it; a rise
                    // with no charge recorded keeps the current mix (grid if unknown).
                    double pend = pend_s + pend_g;
                    double r = pend > 0 ? pend_s / pend : (L.known ? L.f : 0.0);
                    L.f     = (L.f * held + r * (u - held)) / u;
                    L.e_wh  = u;
                    L.known = true;
                    L.gk   += pend_gk; // the grid charge comes in at what it cost
                    L.gc   += pend_gc;
                    pend_s = pend_g = 0.0;
                    pend_gk = pend_gc = 0.0;
                } else if (u < held) {
                    double keep = u / held; // the grid charge leaves in proportion
                    L.gk  *= keep;
                    L.gc  *= keep;
                    L.e_wh = u;
                    pend_s = pend_g = 0.0;
                    pend_gk = pend_gc = 0.0;
                }
                rebase = false;
            }
        } else if (bat_w < 0) {
            double c  = -bat_w;
            double cg = inv_w < 0 ? (-inv_w < c ? -inv_w : c) : 0.0; // pulled from the AC side
            double cs = c - cg;
            double solar_held = L.known ? L.f * L.e_wh : 0.0;
            L.e_wh  = (L.known ? L.e_wh : 0.0) + c / 60.0;
            L.f     = (solar_held + cs / 60.0) / L.e_wh;
            L.known = true;
            if (slot_priced && cg > 0) {
                L.gk += cg / 60000.0;
                L.gc += cg / 60000.0 * price;
            }
        } else if (bat_w > 0 && L.known) {
            double before = L.e_wh;
            L.e_wh -= bat_w / 60.0 / kBatteryRoundTrip;
            if (L.e_wh <= 0) {
                L = battery_ledger_t{};
            } else {
                L.gk *= L.e_wh / before;
                L.gc *= L.e_wh / before;
            }
        }

        if (hourly && i % 60 == 59) {
            hourly->push_back(L);
            hourly->back().soc = have_soc;
        }
    }

    out.wh.clear();
    for (size_t k = 0; k < loads.size(); k++)
        out.wh.push_back({ loads[k].first, { load_solar[k], load_grid[k] } });
    out.wh.push_back({ UNMONITORED_KEY, { un_solar, un_grid } });
    out.end = L;
    out.end.soc = have_soc;

    // Costs are kept in the tariff's money units (value x 10^decimals), as cached.
    out.priced = priced;
    out.cost = day_cost_t{};
    if (priced) {
        out.cost.currency = tariff.currency;
        out.cost.decimals = tariff.decimals;
        for (size_t k = 0; k < loads.size(); k++) out.cost.cost.emplace_back(loads[k].first, load_cost[k] * scale);
        out.cost.cost.emplace_back(UNMONITORED_KEY, un_cost * scale);
    }
    return true;
}

static void split_path(const char *date, char *buf, size_t len)
{
    snprintf(buf, len, "%s/split-%s", SD_BASE, date);
}

static bool read_split_cache(const char *date, day_split_t &out)
{
    char path[64];
    split_path(date, path, sizeof(path));
    FILE *f = fopen(path, "rb");
    if (!f) return false;
    fseek(f, 0, SEEK_END);
    long len = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (len <= 0 || len > 8192) { fclose(f); return false; }
    std::string buf((size_t)len, '\0');
    size_t got = fread(&buf[0], 1, (size_t)len, f);
    fclose(f);
    if (got != (size_t)len) return false;

    cJSON *root = cJSON_Parse(buf.c_str());
    if (!root) return false;
    cJSON *solar  = cJSON_GetObjectItemCaseSensitive(root, "solar_kwh");
    cJSON *gridk  = cJSON_GetObjectItemCaseSensitive(root, "grid_kwh");
    cJSON *ledger = cJSON_GetObjectItemCaseSensitive(root, "ledger");
    cJSON *model  = cJSON_GetObjectItemCaseSensitive(root, "model");
    // Splits cached before the ledger carried the cost of its grid charge are recomputed.
    bool ok = cJSON_IsObject(solar) && cJSON_IsObject(gridk) && cJSON_IsObject(ledger) &&
              cJSON_IsNumber(model) && (int)model->valuedouble == kCostModel;
    if (ok) {
        out.wh.clear();
        cJSON *c = nullptr;
        cJSON_ArrayForEach(c, solar) {
            if (!cJSON_IsNumber(c)) continue;
            cJSON *g = cJSON_GetObjectItemCaseSensitive(gridk, c->string);
            out.wh.push_back({ c->string, { c->valuedouble * 1000.0, cJSON_IsNumber(g) ? g->valuedouble * 1000.0 : 0.0 } });
        }
        cJSON *e  = cJSON_GetObjectItemCaseSensitive(ledger, "e_wh");
        cJSON *fr = cJSON_GetObjectItemCaseSensitive(ledger, "f");
        cJSON *kn = cJSON_GetObjectItemCaseSensitive(ledger, "known");
        out.end = battery_ledger_t{};
        out.end.soc = cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(ledger, "soc"));
        if (cJSON_IsTrue(kn) && cJSON_IsNumber(e) && cJSON_IsNumber(fr)) {
            out.end.e_wh  = e->valuedouble;
            out.end.f     = fr->valuedouble;
            out.end.known = true;
            cJSON *gk = cJSON_GetObjectItemCaseSensitive(ledger, "grid_kwh");
            cJSON *gc = cJSON_GetObjectItemCaseSensitive(ledger, "grid_cost");
            if (cJSON_IsNumber(gk) && cJSON_IsNumber(gc)) {
                out.end.gk = gk->valuedouble;
                out.end.gc = gc->valuedouble;
            }
        }
    }
    cJSON_Delete(root);
    return ok;
}

static void write_split_cache(const char *date, const day_split_t &ds)
{
    cJSON *root  = cJSON_CreateObject();
    cJSON_AddNumberToObject(root, "model", kCostModel);
    cJSON *solar = cJSON_AddObjectToObject(root, "solar_kwh");
    cJSON *gridk = cJSON_AddObjectToObject(root, "grid_kwh");
    for (const auto &w : ds.wh) {
        cJSON_AddNumberToObject(solar, w.first.c_str(), w.second.first / 1000.0);
        cJSON_AddNumberToObject(gridk, w.first.c_str(), w.second.second / 1000.0);
    }
    cJSON *ledger = cJSON_AddObjectToObject(root, "ledger");
    cJSON_AddNumberToObject(ledger, "e_wh", ds.end.e_wh);
    cJSON_AddNumberToObject(ledger, "f", ds.end.f);
    cJSON_AddBoolToObject(ledger, "known", ds.end.known);
    cJSON_AddBoolToObject(ledger, "soc", ds.end.soc);
    cJSON_AddNumberToObject(ledger, "grid_kwh", ds.end.gk);
    cJSON_AddNumberToObject(ledger, "grid_cost", ds.end.gc);
    char *json = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    if (!json) return;

    char path[64];
    split_path(date, path, sizeof(path));
    FILE *f = fopen(path, "wb");
    if (f) {
        fputs(json, f);
        fclose(f);
    }
    free(json);
}

static battery_ledger_t ledger_before(const char *date, int depth = 7);

// A day's solar/grid split and, when it has a tariff, its cost, from one pass
// over its minute files. A finished day's files and tariff never change, so it
// is computed once and cached; today is always computed live. The pass starts
// from `start`, or from the day before's closing ledger when that is null.
static bool day_figures(const char *date, bool is_today, const std::vector<stream_info_t> &streams,
                        const battery_ledger_t *start, day_split_t &out,
                        std::vector<slot_cost_t> *slots = nullptr)
{
    if (!is_today && read_split_cache(date, out)) {
        tariff_day_t tariff;
        out.priced = false;
        if (!tariff_load_day(date, &tariff)) return true; // nothing to price
        if (read_cost_cache(date, out.cost)) { out.priced = true; return true; }
    }
    battery_ledger_t from = start ? *start : ledger_before(date);
    if (!compute_day_split(date, streams, from, out, nullptr, slots)) return false;
    if (!is_today) {
        write_split_cache(date, out);
        if (out.priced) write_cost_cache(date, out.cost);
    }
    return true;
}

// The battery ledger at the end of the day before `date`, from its cached split.
// A day that was never split (the HEM was off at midnight) is split now, chaining
// back up to `depth` days, so the answer does not depend on what ran first.
// Unknown when there is no data to chain from.
static battery_ledger_t ledger_before(const char *date, int depth)
{
    time_t t;
    if (!local_day_start(date, &t)) return battery_ledger_t{};
    struct tm d;
    localtime_r(&t, &d);
    d.tm_hour = 12; // midday avoids DST edge cases when normalising
    d.tm_mday -= 1;
    mktime(&d);
    char prev[11];
    strftime(prev, sizeof(prev), "%Y-%m-%d", &d);
    day_split_t ds;
    if (read_split_cache(prev, ds)) return ds.end;

    char path[96];
    snprintf(path, sizeof(path), "%s/grid-%s", SD_BASE, prev);
    if (depth <= 0 || access(path, F_OK) != 0) return battery_ledger_t{};
    battery_ledger_t before = ledger_before(prev, depth - 1);
    return day_figures(prev, false, snapshot_streams(), &before, ds) ? ds.end : battery_ledger_t{};
}

static void day_cached(const char *date)
{
    day_split_t ds;
    day_figures(date, false, snapshot_streams(), nullptr, ds);
}

// Today's closing ledger and per-slot cost, kept from the last time today was
// computed (the usage history re-renders it every few minutes), so the live
// cost and the slot chart are answered without touching the SD card.
struct today_state_t {
    char             date[11] = "";
    battery_ledger_t ledger;
    bool             have_slots = false;
    bool             priced     = false;
    uint16_t         currency   = 0;
    std::vector<slot_cost_t> slots;
};
static today_state_t s_today; // guarded by s_mutex

static void today_store(const char *date, const day_split_t &ds, const std::vector<slot_cost_t> *slots)
{
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    snprintf(s_today.date, sizeof(s_today.date), "%s", date);
    s_today.ledger = ds.end;
    if (slots) {
        s_today.have_slots = true;
        s_today.priced     = ds.priced;
        s_today.currency   = ds.cost.currency;
        s_today.slots      = *slots;
    }
    xSemaphoreGive(s_mutex);
}

char *node_power_logger_battery_source_json(void)
{
    time_t now = time(NULL);
    struct tm today;
    localtime_r(&now, &today);
    char date[11];
    strftime(date, sizeof(date), "%Y-%m-%d", &today);

    // Today's split, run from yesterday's closing ledger, leaves the ledger as it stands now.
    day_split_t ds;
    bool ok = compute_day_split(date, snapshot_streams(), ledger_before(date), ds);
    if (ok) today_store(date, ds, nullptr);

    cJSON *root = cJSON_CreateObject();
    bool known = ok && ds.end.known && ds.end.e_wh > 0;
    cJSON_AddBoolToObject(root, "known", known);
    if (known) {
        double f = ds.end.f < 0.0 ? 0.0 : (ds.end.f > 1.0 ? 1.0 : ds.end.f);
        cJSON_AddNumberToObject(root, "solar_pct", f * 100.0);
        cJSON_AddNumberToObject(root, "grid_pct", (1.0 - f) * 100.0);
    }

    char *json = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    return json; // caller must free
}

// One day of the usage history as a JSON object. Slow: it reads the day's rollups
// and cost/split caches, or the minute files for today.
static char *render_day(const char *date, bool is_today, const std::vector<stream_info_t> &streams,
                        int32_t *currency)
{
    cJSON *day = cJSON_CreateObject();
    cJSON_AddStringToObject(day, "date", date);
    cJSON *kwh = cJSON_AddObjectToObject(day, "kwh");

    for (const auto &s : streams) {
        char hourly[96], minute[96];
        if (s.is_grid) {
            snprintf(hourly, sizeof(hourly), "%s/grid-hourly-%s", SD_BASE, date);
            snprintf(minute, sizeof(minute), "%s/grid-%s", SD_BASE, date);
        } else {
            snprintf(hourly, sizeof(hourly), "%s/nodeh-%s-%s", SD_BASE, s.graph_id.c_str(), date);
            snprintf(minute, sizeof(minute), "%s/node-%s-%s", SD_BASE, s.graph_id.c_str(), date);
        }
        double v;
        if (file_kwh(hourly, minute, &v))
            cJSON_AddNumberToObject(kwh, s.graph_id.c_str(), v);
    }

    // Days are rendered oldest first, so the day before this one already has its
    // closing battery ledger cached.
    *currency = -1;
    day_split_t ds;
    std::vector<slot_cost_t> slots;
    if (day_figures(date, is_today, streams, nullptr, ds, is_today ? &slots : nullptr)) {
        if (is_today) today_store(date, ds, &slots);

        // Cost in major currency units (the stored money value / 10^decimals),
        // so days priced with different precision still add up. Omitted without a tariff.
        if (ds.priced) {
            double scale = pow(10.0, ds.cost.decimals);
            cJSON *cost = cJSON_AddObjectToObject(day, "cost");
            for (const auto &c : ds.cost.cost) cJSON_AddNumberToObject(cost, c.first.c_str(), c.second / scale);
            *currency = ds.cost.currency;
        }

        // Solar vs grid energy per load.
        cJSON *solar = cJSON_AddObjectToObject(day, "solar_kwh");
        cJSON *gridk = cJSON_AddObjectToObject(day, "grid_kwh");
        for (const auto &w : ds.wh) {
            cJSON_AddNumberToObject(solar, w.first.c_str(), w.second.first / 1000.0);
            cJSON_AddNumberToObject(gridk, w.first.c_str(), w.second.second / 1000.0);
        }
    }

    char *json = cJSON_PrintUnformatted(day);
    cJSON_Delete(day);
    return json;
}

// ---- Diagnostics (served by the MCP endpoint) -------------------------------

// Today as YYYY-MM-DD in local time.
static void today_str(char *buf, size_t len)
{
    time_t now = time(NULL);
    struct tm tm_now;
    localtime_r(&now, &tm_now);
    strftime(buf, len, "%Y-%m-%d", &tm_now);
}

// The local date `offset` days from `date`.
static bool date_add(const char *date, int offset, char *buf, size_t len)
{
    time_t t;
    if (!local_day_start(date, &t)) return false;
    struct tm d;
    localtime_r(&t, &d);
    d.tm_hour = 12; // midday avoids DST edge cases when normalising
    d.tm_mday += offset;
    mktime(&d);
    strftime(buf, len, "%Y-%m-%d", &d);
    return true;
}

static void add_ledger(cJSON *obj, const battery_ledger_t &l)
{
    bool known = l.known && l.e_wh > 0;
    cJSON_AddBoolToObject(obj, "known", known);
    if (!known) return;
    double f = l.f < 0.0 ? 0.0 : (l.f > 1.0 ? 1.0 : l.f);
    cJSON_AddNumberToObject(obj, "solar_pct", round(f * 1000.0) / 10.0);
    cJSON_AddNumberToObject(obj, "grid_pct", round((1.0 - f) * 1000.0) / 10.0);
    // State-of-charge days hold usable charge in half-percent; older days hold Wh.
    cJSON_AddNumberToObject(obj, "held", round(l.soc ? l.e_wh * 5.0 : l.e_wh * 10.0) / 10.0);
    // Priced grid charge still held, what it cost, and so what was paid per kWh.
    cJSON_AddNumberToObject(obj, "grid_kwh_charged", round(l.gk * 1000.0) / 1000.0);
    cJSON_AddNumberToObject(obj, "grid_cost", round(l.gc * 10000.0) / 10000.0);
    if (l.gk > 1e-6) cJSON_AddNumberToObject(obj, "grid_price_per_kwh", round(l.gc / l.gk * 10000.0) / 10000.0);
}

char *node_power_logger_battery_mix_trace_json(const char *date_str)
{
    char date[16], today[11];
    today_str(today, sizeof(today));
    time_t day_start;
    if (!sanitize_token(date_str, date, sizeof(date)) || strlen(date) != 10 ||
        !local_day_start(date, &day_start) || strcmp(date, today) > 0)
        return nullptr;

    battery_ledger_t start = ledger_before(date);
    day_split_t ds;
    std::vector<battery_ledger_t> hourly;
    bool ok = compute_day_split(date, snapshot_streams(), start, ds, &hourly);

    cJSON *root = cJSON_CreateObject();
    cJSON_AddStringToObject(root, "date", date);
    cJSON_AddBoolToObject(root, "has_data", ok);
    if (ok) {
        bool anchored = ds.end.soc;
        cJSON_AddBoolToObject(root, "anchored_to_soc", anchored);
        cJSON_AddStringToObject(root, "held_unit", anchored ? "percent of capacity above the 10% reserve" : "Wh");
        cJSON_AddStringToObject(root, "start_held_unit", start.soc ? "percent of capacity above the 10% reserve" : "Wh");
        add_ledger(cJSON_AddObjectToObject(root, "start"), start);

        // Hours still to come today would only repeat the latest ledger.
        size_t hours = hourly.size();
        if (strcmp(date, today) == 0) {
            long elapsed = ((long)time(NULL) - (long)day_start) / 3600 + 1;
            if (elapsed >= 0 && (size_t)elapsed < hours) hours = (size_t)elapsed;
        }
        cJSON *arr = cJSON_AddArrayToObject(root, "hours");
        for (size_t h = 0; h < hours; h++) {
            cJSON *o = cJSON_CreateObject();
            cJSON_AddNumberToObject(o, "hour", (double)h);
            add_ledger(o, hourly[h]);
            cJSON_AddItemToArray(arr, o);
        }
    }

    char *json = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    return json; // caller must free
}

char *node_power_logger_series_json(const char *node_id, const char *date_str, bool hourly)
{
    char node[40], date[16];
    time_t day_start;
    if (!sanitize_token(node_id, node, sizeof(node)) ||
        !sanitize_token(date_str, date, sizeof(date)) || strlen(date) != 10 ||
        !local_day_start(date, &day_start))
        return nullptr;

    const char *role = nullptr;
    for (const auto &st : snapshot_streams())
        if (st.graph_id == node) { role = st.role; break; }

    char path[96];
    if (role && strcmp(role, "grid") == 0)
        snprintf(path, sizeof(path), "%s/grid-%s", SD_BASE, date);
    else
        snprintf(path, sizeof(path), "%s/node-%s-%s", SD_BASE, node, date);

    // INT32_MIN marks a minute with no record.
    std::vector<int32_t> mw;
    bool ok = load_minutes(path, day_start, mw, INT32_MIN);
    int last = -1;
    if (ok)
        for (int i = 0; i < kMaxDayMinutes; i++) if (mw[i] != INT32_MIN) last = i;

    cJSON *root = cJSON_CreateObject();
    cJSON_AddStringToObject(root, "node_id", node);
    cJSON_AddStringToObject(root, "date", date);
    if (role) cJSON_AddStringToObject(root, "role", role);
    cJSON_AddStringToObject(root, "resolution", hourly ? "hourly" : "minute");
    cJSON_AddNumberToObject(root, "step_minutes", hourly ? 60 : 1);
    cJSON_AddStringToObject(root, "first_sample", "00:00 local");
    cJSON_AddStringToObject(root, "sign",
        "raw meter reading: + = power into the node (grid import, load consumption, battery charging); "
        "- = power out of it (grid export, inverter generating, battery discharging)");
    cJSON *arr = cJSON_AddArrayToObject(root, "power_w"); // null = no reading
    int step = hourly ? 60 : 1;
    for (int i = 0; i <= last; i += step) {
        int64_t sum = 0;
        int n = 0;
        for (int j = i; j < i + step && j <= last; j++)
            if (mw[j] != INT32_MIN) { sum += mw[j]; n++; }
        if (n == 0) cJSON_AddItemToArray(arr, cJSON_CreateNull());
        else        cJSON_AddItemToArray(arr, cJSON_CreateNumber(round((double)sum / n / 100.0) / 10.0));
    }

    char *json = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    return json; // caller must free
}

char *node_power_logger_heatmap_json(const char *node_id, int days)
{
    char node[40];
    if (!sanitize_token(node_id, node, sizeof(node))) return nullptr;

    const char *role = nullptr;
    bool is_grid = false;
    for (const auto &st : snapshot_streams())
        if (st.graph_id == node) { role = st.role; is_grid = st.is_grid; break; }

    cJSON *root = cJSON_CreateObject();
    cJSON_AddStringToObject(root, "id", node);
    if (role) cJSON_AddStringToObject(root, "role", role);
    cJSON *arr = cJSON_AddArrayToObject(root, "days");

    time_t now = time(NULL);
    struct tm today;
    localtime_r(&now, &today);

    // Oldest first. Step the calendar day via mktime so DST changes are handled.
    for (int back = days - 1; back >= 0; back--) {
        struct tm d = today;
        d.tm_hour = 12; // midday avoids DST edge cases when normalising
        d.tm_mday -= back;
        mktime(&d);
        char date[11];
        strftime(date, sizeof(date), "%Y-%m-%d", &d);

        // Bucket by local hour. The minute file gives the mean and the peak; a day
        // whose minute file is gone falls back to the hourly rollup (mean only).
        int64_t sum[24] = {0};
        int     count[24] = {0};
        int32_t peak[24] = {0};
        bool    have_peak = false;
        char path[96];
        if (is_grid) snprintf(path, sizeof(path), "%s/grid-%s", SD_BASE, date);
        else         snprintf(path, sizeof(path), "%s/node-%s-%s", SD_BASE, node, date);
        FILE *f = fopen(path, "rb");
        if (f) {
            have_peak = true;
        } else {
            if (is_grid) snprintf(path, sizeof(path), "%s/grid-hourly-%s", SD_BASE, date);
            else         snprintf(path, sizeof(path), "%s/nodeh-%s-%s", SD_BASE, node, date);
            f = fopen(path, "rb");
        }
        if (f) {
            power_record_t rec;
            while (fread(&rec, sizeof(rec), 1, f) == 1) {
                time_t t = (time_t)rec.unix_minute;
                struct tm lt;
                localtime_r(&t, &lt);
                int h = lt.tm_hour;
                sum[h] += rec.power_mw;
                // Peak keeps the sign of the largest-magnitude reading (raw meter sign).
                if (count[h] == 0 || labs((long)rec.power_mw) > labs((long)peak[h])) peak[h] = rec.power_mw;
                count[h]++;
            }
            fclose(f);
        }

        cJSON *day = cJSON_CreateObject();
        cJSON_AddStringToObject(day, "date", date);
        cJSON *wh = cJSON_AddArrayToObject(day, "wh");
        cJSON *pk = cJSON_AddArrayToObject(day, "peak_w");
        for (int h = 0; h < 24; h++) {
            if (count[h] == 0) {
                cJSON_AddItemToArray(wh, cJSON_CreateNull());
                cJSON_AddItemToArray(pk, cJSON_CreateNull());
                continue;
            }
            // The hour's mean power in W is its energy in Wh.
            cJSON_AddItemToArray(wh, cJSON_CreateNumber(round((double)sum[h] / count[h] / 100.0) / 10.0));
            if (have_peak) cJSON_AddItemToArray(pk, cJSON_CreateNumber(round(peak[h] / 100.0) / 10.0));
            else           cJSON_AddItemToArray(pk, cJSON_CreateNull());
        }
        cJSON_AddItemToArray(arr, day);
    }

    char *json = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    return json; // caller must free
}

char *node_power_logger_stream_health_json(void)
{
    struct item_t { std::string graph_id; const char *role; bool is_grid; uint64_t node_id; uint16_t endpoint_id; };
    std::vector<item_t> items;
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    for (const auto &st : s_streams)
        items.push_back({ st.graph_id, st.role, st.is_grid, st.node_id, st.endpoint_id });
    xSemaphoreGive(s_mutex);

    std::vector<ValueCacheEntry> snap = ValueCache::instance().snapshot();
    char today[11];
    today_str(today, sizeof(today));
    time_t day_start = 0;
    local_day_start(today, &day_start);
    time_t now = time(NULL);
    int elapsed = (int)((now - day_start) / 60); // complete minutes so far today
    if (elapsed > kMaxDayMinutes) elapsed = kMaxDayMinutes;

    cJSON *root = cJSON_CreateObject();
    cJSON_AddStringToObject(root, "date", today);
    cJSON_AddNumberToObject(root, "minutes_elapsed_today", elapsed);
    cJSON *arr = cJSON_AddArrayToObject(root, "streams");
    for (const auto &it : items) {
        cJSON *o = cJSON_CreateObject();
        cJSON_AddStringToObject(o, "id", it.graph_id.c_str());
        cJSON_AddStringToObject(o, "role", it.role);

        // Age of the last Matter report. The logger keeps recording the cached
        // value, so a stale report means the minute data is frozen, not missing.
        bool reported = false;
        for (const auto &v : snap) {
            if (!v.valid || v.node_id != it.node_id || v.endpoint_id != it.endpoint_id) continue;
            if (v.cluster_id != EPM_CLUSTER_ID || v.attribute_id != EPM_ACTIVE_POWER_ATTR) continue;
            cJSON_AddNumberToObject(o, "last_report_age_s", (double)((long)now - (long)v.last_update_unix));
            cJSON_AddNumberToObject(o, "last_power_w", v.value / 1000.0);
            reported = true;
            break;
        }
        if (!reported) cJSON_AddNullToObject(o, "last_report_age_s");

        char path[96];
        if (it.is_grid) snprintf(path, sizeof(path), "%s/grid-%s", SD_BASE, today);
        else            snprintf(path, sizeof(path), "%s/node-%s-%s", SD_BASE, it.graph_id.c_str(), today);
        std::vector<int32_t> mw;
        int records = 0, gap = 0, largest = 0;
        if (load_minutes(path, day_start, mw, INT32_MIN)) {
            for (int i = 0; i < elapsed; i++) {
                if (mw[i] != INT32_MIN) { records++; gap = 0; }
                else if (++gap > largest) largest = gap;
            }
        } else {
            largest = elapsed;
        }
        cJSON_AddNumberToObject(o, "minutes_recorded_today", records);
        cJSON_AddNumberToObject(o, "largest_gap_minutes", largest);
        cJSON_AddItemToArray(arr, o);
    }

    char *json = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    return json; // caller must free
}

static constexpr size_t kMaxRecomputeDays = 90;

static int recompute_days(const char *date_str)
{
    char date[16], today[11];
    today_str(today, sizeof(today));
    time_t t;
    if (!sanitize_token(date_str, date, sizeof(date)) || strlen(date) != 10 || !local_day_start(date, &t))
        return -1;

    std::vector<std::string> days;
    char d[11];
    snprintf(d, sizeof(d), "%s", date);
    while (strcmp(d, today) < 0) {
        if (days.size() >= kMaxRecomputeDays) return -1;
        days.push_back(d);
        char next[11];
        if (!date_add(d, 1, next, sizeof(next))) return -1;
        snprintf(d, sizeof(d), "%s", next);
    }
    if (days.empty()) return 0;

    // Later days chain their battery ledger from earlier ones, so every cache
    // from `date` up to yesterday is dropped before any is rebuilt.
    for (const auto &day : days) {
        char path[64];
        cost_path(day.c_str(), path, sizeof(path));
        unlink(path);
        split_path(day.c_str(), path, sizeof(path));
        unlink(path);
    }

    std::vector<stream_info_t> streams = snapshot_streams();
    battery_ledger_t ledger = ledger_before(days[0].c_str());
    int done = 0;
    for (const auto &day : days) {
        day_split_t ds;
        if (day_figures(day.c_str(), false, streams, &ledger, ds)) {
            ledger = ds.end;
            done++;
        } else {
            ledger = battery_ledger_t{}; // no grid data: the battery's history is lost
        }
    }
    return done;
}

// --- Usage forecast ---------------------------------------------------------
// Expected usage for a day, per appliance and for the unmonitored remainder, as
// the average of each stream's hourly history: the same weekday over the last
// few weeks, or the most recent days when there is no same-weekday history yet
// (the approach consumption_forecast takes for the grid).
static constexpr int kUsageLookbackWeeks  = 4;
static constexpr int kUsageRecentScanDays = 14; // how far back the fallback looks
static constexpr int kUsageRecentMaxDays  = 7;  // stop after this many days with data
static constexpr int kUsageMaxNames       = 32;
static constexpr int32_t kUsageChargingMinMw = 50 * 1000; // battery intake that counts as charging

// Read an hourly file into mw[] by local hour, marking the hours it covers in
// have[] when given. Returns false if the file is absent.
static bool load_hourly(const char *path, int32_t mw[24], bool have[24])
{
    FILE *f = fopen(path, "rb");
    if (!f) return false;
    power_record_t rec;
    while (fread(&rec, sizeof(rec), 1, f) == 1) {
        time_t t = (time_t)rec.unix_minute;
        struct tm lt;
        localtime_r(&t, &lt);
        mw[lt.tm_hour] = rec.power_mw;
        if (have) have[lt.tm_hour] = true;
    }
    fclose(f);
    return true;
}

static bool has_grid_hourly(const char *date)
{
    char path[96];
    snprintf(path, sizeof(path), "%s/grid-hourly-%s", SD_BASE, date);
    return access(path, F_OK) == 0;
}

static cJSON *hourly_average_array(const double sum_mw[24], const int count[24])
{
    cJSON *arr = cJSON_CreateArray();
    for (int h = 0; h < 24; h++) {
        double w = count[h] ? sum_mw[h] / count[h] / 1000.0 : 0.0;
        cJSON_AddItemToArray(arr, cJSON_CreateNumber(round(w * 10.0) / 10.0));
    }
    return arr;
}

char *node_power_logger_usage_forecast_json(const char *date_str)
{
    char date[16];
    time_t day_start;
    if (!sanitize_token(date_str, date, sizeof(date)) || strlen(date) != 10 ||
        !local_day_start(date, &day_start))
        return nullptr;

    // History days to average: only days with grid data count, since the
    // unmonitored remainder cannot be worked out without it.
    std::vector<std::string> days;
    const char *method = "same-weekday";
    char prior[16];
    for (int w = 1; w <= kUsageLookbackWeeks; w++)
        if (date_add(date, -7 * w, prior, sizeof(prior)) && has_grid_hourly(prior))
            days.emplace_back(prior);
    if (days.empty()) {
        method = "recent-days";
        for (int d = 1; d <= kUsageRecentScanDays && (int)days.size() < kUsageRecentMaxDays; d++)
            if (date_add(date, -d, prior, sizeof(prior)) && has_grid_hourly(prior))
                days.emplace_back(prior);
    }

    const std::vector<stream_info_t> streams = snapshot_streams();
    std::vector<size_t> loads; // indexes into streams
    for (size_t i = 0; i < streams.size(); i++)
        if (strcmp(streams[i].role, "load") == 0) loads.push_back(i);

    std::vector<double> load_sum(loads.size() * 24, 0.0); // mW, [load * 24 + hour]
    double other_sum[24] = {0};
    int    count[24]     = {0};

    char path[96];
    std::vector<int32_t> load_mw(loads.size() * 24);
    for (const auto &day : days) {
        int32_t grid[24] = {0};
        bool    have[24] = {false};
        snprintf(path, sizeof(path), "%s/grid-hourly-%s", SD_BASE, day.c_str());
        if (!load_hourly(path, grid, have)) continue;

        // What the house used is grid plus inverter output. The battery sits
        // behind the inverter, so its flow is already in the inverter's reading.
        int32_t supplied[24] = {0};
        std::fill(load_mw.begin(), load_mw.end(), 0);
        size_t k = 0;
        for (size_t i = 0; i < streams.size(); i++) {
            const auto &s = streams[i];
            bool is_load = strcmp(s.role, "load") == 0;
            if (is_load || strcmp(s.role, "solar") == 0) {
                int32_t v[24] = {0};
                snprintf(path, sizeof(path), "%s/nodeh-%s-%s", SD_BASE, s.graph_id.c_str(), day.c_str());
                if (load_hourly(path, v, nullptr)) {
                    for (int h = 0; h < 24; h++) {
                        if (is_load) load_mw[k * 24 + h] = v[h] > 0 ? v[h] : 0;
                        else         supplied[h] += supplied_mw(v[h]);
                    }
                }
            }
            if (is_load) k++;
        }

        for (int h = 0; h < 24; h++) {
            if (!have[h]) continue;
            count[h]++;
            double loads_total = 0.0;
            for (size_t l = 0; l < loads.size(); l++) {
                load_sum[l * 24 + h] += load_mw[l * 24 + h];
                loads_total          += load_mw[l * 24 + h];
            }
            double house = (double)grid[h] + (double)supplied[h];
            if (house > loads_total) other_sum[h] += house - loads_total; // never a negative remainder
        }
    }

    // Scheduled battery charging from the grid: what the inverter draws from the
    // AC side in hours when the battery is taking charge. That is the demand on
    // the grid, conversion losses included; the battery's own reading only says
    // whether it is charging, so the inverter's standby draw is left out. A
    // charge schedule follows the tariff rather than the weekday, so this is
    // averaged over the most recent days instead.
    bool have_battery = false;
    for (const auto &s : streams)
        if (strcmp(s.role, "battery") == 0) { have_battery = true; break; }

    double charge_sum[24]   = {0};
    int    charge_count[24] = {0};
    int    charge_days      = 0;
    for (int d = 1; have_battery && d <= kUsageRecentScanDays && charge_days < kUsageRecentMaxDays; d++) {
        if (!date_add(date, -d, prior, sizeof(prior))) continue;
        int32_t grid[24] = {0};
        bool    have[24] = {false};
        snprintf(path, sizeof(path), "%s/grid-hourly-%s", SD_BASE, prior);
        if (!load_hourly(path, grid, have)) continue;
        charge_days++;

        int32_t inv_draw[24] = {0}, bat_charge[24] = {0}; // raw sign: + = into the device
        for (const auto &s : streams) {
            bool is_battery = strcmp(s.role, "battery") == 0;
            if (!is_battery && strcmp(s.role, "solar") != 0) continue;
            int32_t v[24] = {0};
            snprintf(path, sizeof(path), "%s/nodeh-%s-%s", SD_BASE, s.graph_id.c_str(), prior);
            if (!load_hourly(path, v, nullptr)) continue;
            for (int h = 0; h < 24; h++) (is_battery ? bat_charge : inv_draw)[h] += v[h];
        }
        for (int h = 0; h < 24; h++) {
            if (!have[h]) continue;
            charge_count[h]++;
            if (bat_charge[h] >= kUsageChargingMinMw && inv_draw[h] > 0)
                charge_sum[h] += inv_draw[h];
        }
    }

    // Display names come from the topology; fall back to the graph id.
    auto ids   = (char (*)[APPLIANCE_ID_MAX_LEN])calloc(kUsageMaxNames, APPLIANCE_ID_MAX_LEN);
    auto names = (char (*)[APPLIANCE_NAME_MAX_LEN])calloc(kUsageMaxNames, APPLIANCE_NAME_MAX_LEN);
    size_t named = (ids && names) ? appliance_enumerate(ids, names, kUsageMaxNames) : 0;

    cJSON *root = cJSON_CreateObject();
    cJSON_AddStringToObject(root, "date", date);
    cJSON_AddStringToObject(root, "method", method);
    cJSON_AddNumberToObject(root, "days_used", (double)days.size());
    cJSON *arr = cJSON_AddArrayToObject(root, "appliances");
    for (size_t l = 0; l < loads.size(); l++) {
        const std::string &gid = streams[loads[l]].graph_id;
        const char *name = gid.c_str();
        for (size_t i = 0; i < named; i++)
            if (gid == ids[i]) { name = names[i]; break; }

        cJSON *o = cJSON_CreateObject();
        cJSON_AddStringToObject(o, "graph_id", gid.c_str());
        cJSON_AddStringToObject(o, "name", name);
        cJSON_AddItemToObject(o, "power_w", hourly_average_array(&load_sum[l * 24], count));
        cJSON_AddItemToArray(arr, o);
    }
    cJSON_AddItemToObject(root, "other_w", hourly_average_array(other_sum, count));
    if (have_battery) {
        cJSON_AddNumberToObject(root, "battery_days_used", charge_days);
        cJSON_AddItemToObject(root, "battery_charge_w", hourly_average_array(charge_sum, charge_count));
    }
    free(ids);
    free(names);

    char *json = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    return json; // caller must free
}

// ---- Live cost -----------------------------------------------------------------
// The cost of what the house is drawing right now, priced the same way as the
// daily cost (compute_day_split) so the live figure and the history agree:
// import the house uses costs the current slot's price, the battery's output
// costs what its grid charge cost (its solar share is free), and solar is free.
// That cost is shared across the loads and the unmonitored remainder by their
// share of consumption. Import charging the battery is reported on its own: it
// is stored, and paid for by the loads when the battery discharges.

char *node_power_logger_live_cost_json(void)
{
    struct live_t { std::string graph_id; const char *role; uint64_t node; uint16_t ep; bool have; int64_t mw; };
    std::vector<live_t> live;
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    for (const auto &s : s_streams)
        live.push_back({ s.graph_id, s.role, s.node_id, s.endpoint_id, false, 0 });
    xSemaphoreGive(s_mutex);

    std::vector<ValueCacheEntry> snap = ValueCache::instance().snapshot();
    for (auto &l : live) {
        for (const auto &v : snap) {
            if (!v.valid || v.node_id != l.node || v.endpoint_id != l.ep) continue;
            if (v.cluster_id != EPM_CLUSTER_ID || v.attribute_id != EPM_ACTIVE_POWER_ATTR) continue;
            l.have = true;
            l.mw   = v.value; // raw Matter sign (+ = into the device)
            break;
        }
    }

    cJSON *root = cJSON_CreateObject();
    const live_t *grid = nullptr;
    for (const auto &l : live) if (strcmp(l.role, "grid") == 0) { grid = &l; break; }
    if (!grid || !grid->have) {
        // Without the grid reading there is no import to price and no total to share.
        cJSON_AddBoolToObject(root, "available", false);
        char *json = cJSON_PrintUnformatted(root);
        cJSON_Delete(root);
        return json;
    }

    double grid_w = grid->mw / 1000.0;
    double inv_w = 0.0, bat_w = 0.0, loads_sum = 0.0;
    bool have_battery = false;
    bool complete = true;
    for (const auto &l : live) {
        if (&l == grid) continue;
        if (!l.have) { complete = false; continue; }
        if (strcmp(l.role, "solar") == 0)        inv_w += supplied_mw((int32_t)l.mw) / 1000.0;
        else if (strcmp(l.role, "battery") == 0) { bat_w += supplied_mw((int32_t)l.mw) / 1000.0; have_battery = true; }
        else if (l.mw > 0)                       loads_sum += l.mw / 1000.0;
    }
    double total = grid_w + inv_w;
    if (loads_sum > total) total = loads_sum; // metering disagreement: never negative remainder
    if (total < 0) total = 0;

    // Where the consumption is coming from, as in compute_day_split.
    double g = total > 0 && grid_w > 0 ? grid_w / total : 0.0;
    if (g > 1.0) g = 1.0;
    double inv_pos = inv_w > 0 ? inv_w : 0.0;
    double dis     = bat_w > 0 ? bat_w : 0.0;
    double b = inv_pos > 0 ? (dis < inv_pos ? dis : inv_pos) / inv_pos : 0.0;

    // Price in force now, in major currency units per kWh.
    bool priced = false;
    double price = 0.0, cheapest = 0.0;
    uint16_t currency = 0;
    char date[11];
    time_t now = time(NULL);
    struct tm lt;
    localtime_r(&now, &lt);
    strftime(date, sizeof(date), "%Y-%m-%d", &lt);
    tariff_day_t *tariff = (tariff_day_t *)malloc(sizeof(tariff_day_t));
    if (tariff && tariff_load_day(date, tariff)) {
        int slot = (lt.tm_hour * 60 + lt.tm_min) / TARIFF_SLOT_MINUTES;
        if (slot >= 0 && slot < TARIFF_SLOTS && tariff->price[slot] != TARIFF_NO_PRICE) {
            priced   = true;
            price    = (double)tariff->price[slot] / pow(10.0, tariff->decimals);
            currency = tariff->currency;
            cheapest = cheapest_price(*tariff);
            if (cheapest < 0) cheapest = 0.0;
        }
    }
    free(tariff);

    // The battery's ledger as of the last time today was computed (at most a few
    // minutes old). Unknown before then, which prices its output as unknown-origin grid charge.
    battery_ledger_t L;
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    if (strcmp(s_today.date, date) == 0) L = s_today.ledger;
    xSemaphoreGive(s_mutex);
    double f = L.known ? L.f : 0.0;
    double bat_price = battery_grid_price(L, cheapest) * (1.0 - f); // per kWh delivered, solar share free

    double import_w   = grid_w > 0 ? grid_w : 0.0;
    double used_import = import_w < total ? import_w : total;
    double bat_house  = total * (1.0 - g) * b;
    double rate = used_import / 1000.0 * price + bat_house / 1000.0 * bat_price; // per hour
    double charge_rate = (import_w - used_import) / 1000.0 * price; // import going into the battery

    cJSON_AddBoolToObject(root, "available", true);
    cJSON_AddBoolToObject(root, "complete", complete);
    cJSON_AddBoolToObject(root, "priced", priced);
    if (priced) {
        cJSON_AddNumberToObject(root, "currency", currency);
        cJSON_AddNumberToObject(root, "price", price);
    }
    cJSON_AddNumberToObject(root, "consumption_w", total);
    cJSON_AddNumberToObject(root, "import_w", import_w);
    cJSON_AddNumberToObject(root, "export_w", grid_w < 0 ? -grid_w : 0.0);
    cJSON *src = cJSON_AddObjectToObject(root, "sources_w");
    cJSON_AddNumberToObject(src, "grid", total * g);
    cJSON_AddNumberToObject(src, "solar", total * (1.0 - g) * (1.0 - b));
    cJSON_AddNumberToObject(src, "battery", total * (1.0 - g) * b);
    if (priced) {
        cJSON_AddNumberToObject(root, "cost_per_hour", rate);
        if (total > 0) cJSON_AddNumberToObject(root, "effective_price", rate / (total / 1000.0));
        if (have_battery) {
            cJSON_AddNumberToObject(root, "battery_price", bat_price);
            cJSON_AddNumberToObject(root, "battery_charge_cost_per_hour", charge_rate);
        }
    }

    auto ids   = (char (*)[APPLIANCE_ID_MAX_LEN])calloc(kUsageMaxNames, APPLIANCE_ID_MAX_LEN);
    auto names = (char (*)[APPLIANCE_NAME_MAX_LEN])calloc(kUsageMaxNames, APPLIANCE_NAME_MAX_LEN);
    size_t named = (ids && names) ? appliance_enumerate(ids, names, kUsageMaxNames) : 0;

    cJSON *arr = cJSON_AddArrayToObject(root, "loads");
    for (const auto &l : live) {
        if (strcmp(l.role, "load") != 0) continue;
        const char *name = l.graph_id.c_str();
        for (size_t i = 0; i < named; i++)
            if (l.graph_id == ids[i]) { name = names[i]; break; }
        cJSON *o = cJSON_CreateObject();
        cJSON_AddStringToObject(o, "id", l.graph_id.c_str());
        cJSON_AddStringToObject(o, "name", name);
        if (l.have) {
            double w = l.mw > 0 ? l.mw / 1000.0 : 0.0;
            cJSON_AddNumberToObject(o, "power_w", w);
            if (priced) cJSON_AddNumberToObject(o, "cost_per_hour", total > 0 ? rate * w / total : 0.0);
        }
        cJSON_AddItemToArray(arr, o);
    }
    free(ids);
    free(names);

    cJSON *un = cJSON_AddObjectToObject(root, "unmonitored");
    cJSON_AddNumberToObject(un, "power_w", total - loads_sum);
    if (priced)
        cJSON_AddNumberToObject(un, "cost_per_hour", total > 0 ? rate * (total - loads_sum) / total : rate);

    char *json = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    return json; // caller must free
}

char *node_power_logger_cost_slots_json(void)
{
    cJSON *root = cJSON_CreateObject();
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    char today[11];
    today_str(today, sizeof(today));
    bool ready = s_today.have_slots && strcmp(s_today.date, today) == 0;
    cJSON_AddStringToObject(root, "date", today);
    cJSON_AddBoolToObject(root, "building", !ready);
    if (ready) {
        cJSON_AddBoolToObject(root, "priced", s_today.priced);
        if (s_today.priced) cJSON_AddNumberToObject(root, "currency", s_today.currency);
        cJSON *arr = cJSON_AddArrayToObject(root, "slots");
        for (const auto &sl : s_today.slots) {
            cJSON *o = cJSON_CreateObject();
            cJSON_AddNumberToObject(o, "kwh", round(sl.kwh * 10000.0) / 10000.0);
            if (sl.priced) cJSON_AddNumberToObject(o, "cost", round(sl.cost * 100000.0) / 100000.0);
            cJSON_AddNumberToObject(o, "solar_kwh", round(sl.pv_kwh * 10000.0) / 10000.0);
            if (sl.soc_half >= 0) cJSON_AddNumberToObject(o, "soc_pct", sl.soc_half / 2.0);
            cJSON_AddItemToArray(arr, o);
        }
    }
    xSemaphoreGive(s_mutex);
    char *json = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    return json; // caller must free
}

// ---- Usage history ----------------------------------------------------------
// Rendering a day means opening a dozen or more files, which takes over a second
// per day on the SD card, so the history is generated ahead of time and requests
// are answered from memory. A finished day never changes: it is rendered once,
// and kept in /sdcard/usage-history across reboots. Today is re-rendered on a timer.

static constexpr int      kHistoryDays      = 60; // the most any caller asks for, today included
static constexpr uint32_t kHistoryRefreshMs = 5 * 60 * 1000;
static constexpr uint32_t kClockRetryMs     = 5 * 1000;
static constexpr int      kHistoryFormat    = 2;  // bump when a row's fields or their meaning change
static constexpr long     kHistoryMaxFile   = 1024 * 1024;

static const char *HISTORY_PATH     = SD_BASE "/usage-history";
static const char *HISTORY_TMP_PATH = SD_BASE "/usage-history.tmp";

// Rows are around a kilobyte, small enough for malloc to put them in internal RAM.
template <class T>
struct psram_allocator {
    using value_type = T;
    psram_allocator() = default;
    template <class U> psram_allocator(const psram_allocator<U> &) {}
    T *allocate(size_t n)
    {
        void *p = heap_caps_malloc(n * sizeof(T), MALLOC_CAP_SPIRAM);
        return static_cast<T *>(p ? p : malloc(n * sizeof(T)));
    }
    void deallocate(T *p, size_t) { free(p); }
    template <class U> bool operator==(const psram_allocator<U> &) const { return true; }
    template <class U> bool operator!=(const psram_allocator<U> &) const { return false; }
};

using ps_string = std::basic_string<char, std::char_traits<char>, psram_allocator<char>>;

struct history_row_t {
    char      date[11] = "";
    int32_t   currency = -1; // ISO 4217 numeric, -1 when the day has no cost
    ps_string json;
};

using history_rows_t = std::vector<history_row_t, psram_allocator<history_row_t>>;

// Only the worker replaces the rows, under s_hist_mutex, which is never held
// across SD access so a request cannot wait on a rebuild.
static history_rows_t    s_hist_rows;        // finished days, oldest first
static history_row_t     s_hist_today;
static ps_string         s_hist_nodes;       // the "nodes" array
static bool              s_hist_ready = false;
static char              s_hist_stale_from[11] = ""; // rows from this date need re-rendering

static bool clock_is_set(void)
{
    return time(NULL) > 1700000000;
}

static ps_string render_nodes(const std::vector<stream_info_t> &streams)
{
    cJSON *nodes = cJSON_CreateArray();
    for (const auto &s : streams) {
        cJSON *obj = cJSON_CreateObject();
        cJSON_AddStringToObject(obj, "id",   s.graph_id.c_str());
        cJSON_AddStringToObject(obj, "role", s.role);
        cJSON_AddItemToArray(nodes, obj);
    }
    char *json = cJSON_PrintUnformatted(nodes);
    cJSON_Delete(nodes);
    ps_string out(json ? json : "[]");
    free(json);
    return out;
}

static history_row_t render_row(const char *date, bool is_today, const std::vector<stream_info_t> &streams)
{
    history_row_t row;
    snprintf(row.date, sizeof(row.date), "%s", date);
    char *json = render_day(date, is_today, streams, &row.currency);
    if (json) row.json = json;
    free(json);
    return row;
}

static const history_row_t *find_row(const history_rows_t &rows, const char *date)
{
    for (const auto &r : rows)
        if (strcmp(r.date, date) == 0) return &r;
    return nullptr;
}

// One line each: the format version, the nodes array, then "<date> <currency> <json>".
// cJSON escapes newlines inside strings, so a line is always a whole record.
static void history_save(void)
{
    FILE *f = fopen(HISTORY_TMP_PATH, "w");
    if (!f) {
        ESP_LOGW(TAG, "Cannot open %s for write", HISTORY_TMP_PATH);
        return;
    }
    bool ok = fprintf(f, "%d\n%s\n", kHistoryFormat, s_hist_nodes.c_str()) > 0;
    for (const auto &r : s_hist_rows)
        ok = ok && fprintf(f, "%s %ld %s\n", r.date, (long)r.currency, r.json.c_str()) > 0;
    ok = fclose(f) == 0 && ok;
    if (!ok) {
        ESP_LOGW(TAG, "Failed writing %s", HISTORY_TMP_PATH);
        unlink(HISTORY_TMP_PATH);
        return;
    }
    // FAT cannot rename over a file. Losing power between these two steps only
    // costs a rebuild.
    unlink(HISTORY_PATH);
    if (rename(HISTORY_TMP_PATH, HISTORY_PATH) != 0)
        ESP_LOGW(TAG, "Cannot replace %s", HISTORY_PATH);
}

// A malformed file is abandoned and rebuilt by the first refresh. A truncated one
// keeps its complete rows; the first refresh renders the days that were lost.
static void history_load(void)
{
    FILE *f = fopen(HISTORY_PATH, "rb");
    if (!f) return;
    fseek(f, 0, SEEK_END);
    long len = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (len <= 0 || len > kHistoryMaxFile) { fclose(f); return; }
    ps_string buf((size_t)len, '\0');
    size_t got = fread(&buf[0], 1, (size_t)len, f);
    fclose(f);
    if (got != (size_t)len) return;

    char *p   = &buf[0];
    char *end = p + len;
    auto next_line = [&]() -> char * {
        if (p >= end) return nullptr;
        char *line = p;
        char *nl = (char *)memchr(p, '\n', end - p);
        if (!nl) return nullptr; // an incomplete line is never trusted
        *nl = '\0';
        p = nl + 1;
        return line;
    };

    char *version = next_line();
    char *nodes   = next_line();
    if (!version || !nodes || atoi(version) != kHistoryFormat) return;

    history_rows_t rows;
    while (char *line = next_line()) {
        history_row_t row;
        long currency = -1;
        int  json_at  = 0;
        if (sscanf(line, "%10s %ld %n", row.date, &currency, &json_at) != 2 ||
            strlen(row.date) != 10 || line[json_at] != '{') {
            ESP_LOGW(TAG, "Discarding malformed %s", HISTORY_PATH);
            return;
        }
        row.currency = (int32_t)currency;
        row.json     = line + json_at;
        rows.push_back(std::move(row));
    }

    xSemaphoreTake(s_hist_mutex, portMAX_DELAY);
    s_hist_rows.swap(rows);
    s_hist_nodes = nodes;
    s_hist_ready = true;
    xSemaphoreGive(s_hist_mutex);
    ESP_LOGI(TAG, "Loaded usage history (%u day(s))", (unsigned)s_hist_rows.size());
}

// Bring the rows up to date: render what is missing or stale, reuse the rest, and
// always re-render today. The current rows keep being served until this finishes.
static void history_refresh(void)
{
    if (!clock_is_set()) return;

    xSemaphoreTake(s_compute_mutex, portMAX_DELAY);

    std::vector<stream_info_t> streams = snapshot_streams();
    ps_string nodes = render_nodes(streams);

    char today[11], stale_from[11];
    today_str(today, sizeof(today));
    xSemaphoreTake(s_hist_mutex, portMAX_DELAY);
    snprintf(stale_from, sizeof(stale_from), "%s", s_hist_stale_from);
    s_hist_stale_from[0] = '\0';
    xSemaphoreGive(s_hist_mutex);

    // The rows hold one figure per stream, so a topology edit touches all of them.
    bool rebuild = nodes != s_hist_nodes;
    bool changed = rebuild;

    history_rows_t rows;
    rows.reserve(kHistoryDays - 1);
    for (int back = kHistoryDays - 1; back >= 1; back--) {
        char date[11];
        if (!date_add(today, -back, date, sizeof(date))) continue;
        const history_row_t *have = rebuild ? nullptr : find_row(s_hist_rows, date);
        if (have && (stale_from[0] == '\0' || strcmp(date, stale_from) < 0)) {
            rows.push_back(*have);
        } else {
            rows.push_back(render_row(date, false, streams));
            changed = true;
        }
    }

    history_row_t today_row = render_row(today, true, streams);

    xSemaphoreTake(s_hist_mutex, portMAX_DELAY);
    if (changed) {
        s_hist_rows.swap(rows);
        s_hist_nodes = nodes;
    }
    s_hist_today = std::move(today_row);
    s_hist_ready = true;
    xSemaphoreGive(s_hist_mutex);

    if (changed) {
        history_save();
        ESP_LOGI(TAG, "Usage history updated to %s", today);
    }
    xSemaphoreGive(s_compute_mutex);
}

static void history_task(void *arg)
{
    history_load();
    for (;;) {
        history_refresh();

        uint32_t wait_ms = clock_is_set() ? kHistoryRefreshMs : kClockRetryMs;
        uint32_t bits = 0;
        xTaskNotifyWait(0, UINT32_MAX, &bits, pdMS_TO_TICKS(wait_ms));
        if (bits & HIST_BIT_MIDNIGHT)
            run_midnight_job();
    }
}

char *node_power_logger_daily_energy_json(int days)
{
    if (days < 1) days = 1;
    if (days > kHistoryDays) days = kHistoryDays;

    char today[11];
    today_str(today, sizeof(today));

    ps_string out;
    xSemaphoreTake(s_hist_mutex, portMAX_DELAY);
    if (!s_hist_ready || !clock_is_set()) {
        out = "{\"building\":true,\"nodes\":[],\"days\":[]}";
    } else {
        out.reserve(s_hist_nodes.size() + (size_t)days * (s_hist_today.json.size() + 8) + 64);
        out += "{\"nodes\":";
        out += s_hist_nodes;
        out += ",\"days\":[";

        // Oldest first. A day with no row yet goes out empty, as a day with no data.
        int32_t currency = -1;
        for (int back = days - 1; back >= 0; back--) {
            char date[11];
            if (!date_add(today, -back, date, sizeof(date))) continue;
            const history_row_t *row = strcmp(s_hist_today.date, date) == 0
                                     ? &s_hist_today : find_row(s_hist_rows, date);
            if (back != days - 1) out += ',';
            if (row && !row->json.empty()) {
                out += row->json;
                if (row->currency >= 0) currency = row->currency;
            } else {
                out += "{\"date\":\"";
                out += date;
                out += "\",\"kwh\":{}}";
            }
        }
        out += ']';
        if (currency >= 0) {
            char tail[24];
            snprintf(tail, sizeof(tail), ",\"currency\":%ld", (long)currency);
            out += tail;
        }
        out += '}';
    }
    xSemaphoreGive(s_hist_mutex);

    char *json = (char *)heap_caps_malloc(out.size() + 1, MALLOC_CAP_SPIRAM);
    if (!json) json = (char *)malloc(out.size() + 1);
    if (json) memcpy(json, out.c_str(), out.size() + 1);
    return json; // caller must free
}

int node_power_logger_recompute_from(const char *date_str)
{
    xSemaphoreTake(s_compute_mutex, portMAX_DELAY);
    int done = recompute_days(date_str);
    xSemaphoreGive(s_compute_mutex);

    if (done >= 0) {
        xSemaphoreTake(s_hist_mutex, portMAX_DELAY);
        if (s_hist_stale_from[0] == '\0' || strcmp(date_str, s_hist_stale_from) < 0)
            snprintf(s_hist_stale_from, sizeof(s_hist_stale_from), "%s", date_str);
        xSemaphoreGive(s_hist_mutex);
        xTaskNotify(s_hist_task, HIST_BIT_REFRESH, eSetBits);
    }
    return done;
}
