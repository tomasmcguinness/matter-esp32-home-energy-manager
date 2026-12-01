#include "commodity_price.h"
#include "managers/device_manager.h"
#include "price_forecast.h"

#include <stdio.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <algorithm>
#include <array>
#include <map>
#include <mutex>
#include <string>
#include <vector>

#include "esp_log.h"
#include "esp_timer.h"

#include <app-common/zap-generated/cluster-objects.h>
#include <app/data-model/Decode.h>
#include <lib/support/TimeUtils.h>

using namespace chip;
using namespace chip::app::Clusters;

#define TAG     "commodity_price"
#define SD_BASE "/sdcard"

static constexpr uint32_t kFileMagic     = 0x31435250; // "PRC1"
static constexpr uint64_t kFlushDelayUs  = 2 * 1000000ULL;
// Re-stamps the current slot so an open-ended price keeps being recorded across
// slot and day boundaries when the device only reports changes.
static constexpr uint64_t kTickPeriodUs  = 5 * 60 * 1000000ULL;
// Ignore any part of a reported period older than this (e.g. replayed events).
static constexpr time_t   kMaxBackfillS  = 2 * 24 * 3600;

struct file_header_t {
    uint32_t magic;
    uint16_t currency;
    uint8_t  decimals;
    uint8_t  unit;
};

struct current_price_t {
    bool    valid = false;
    time_t  start = 0;
    bool    has_end = false;
    time_t  end = 0;
    int64_t price = 0;
};

// Guarded by s_mutex: written on the CHIP thread, read by the timers.
static std::mutex      s_mutex;
static bool            s_has_source  = false; // source the state below belongs to
static uint64_t        s_node_id     = 0;
static uint16_t        s_endpoint_id = 0;
static uint16_t        s_currency    = 0;
static uint8_t         s_decimals    = 0;
static uint8_t         s_unit        = 0;
static current_price_t s_current;
// Slots stamped since the last flush, per date. TARIFF_NO_PRICE = untouched.
static std::map<std::string, std::array<int64_t, TARIFF_SLOTS>> s_pending;

// The provider's forecast, past and future, as price_forecast_merge() leaves it. Also guarded by
// s_mutex, with the currency it was received in.
static std::vector<price_period_t> s_forecast;
static file_header_t  s_forecast_hdr = {};
static bool           s_forecast_dirty = false;
static int64_t        s_last_connected_us = 0; // esp_timer time; boot until the source first connects

static constexpr uint32_t kForecastMagic   = 0x31434650; // "PFC1"
static constexpr int64_t  kForecastKeepS   = 100 * 86400; // longer than costs can be rebuilt for
static constexpr size_t   kForecastMax     = 1024;
static const char        *FORECAST_PATH    = SD_BASE "/price-forecast";
static const char        *FORECAST_TMP     = SD_BASE "/price-forecast.tmp";

// Held across a read-modify-write of the day files, by the flush and by a repair.
static std::mutex s_file_mutex;

static esp_timer_handle_t s_flush_timer = nullptr;
static esp_timer_handle_t s_tick_timer  = nullptr;

static bool valid_date(const char *d)
{
    // YYYY-MM-DD only; keeps the token filesystem-safe.
    if (!d || strlen(d) != 10) return false;
    for (int i = 0; i < 10; i++) {
        if (i == 4 || i == 7) { if (d[i] != '-') return false; }
        else if (d[i] < '0' || d[i] > '9') return false;
    }
    return true;
}

static void write_forecast_if_dirty(void);

static void day_path(const char *date, char *buf, size_t len)
{
    snprintf(buf, len, "%s/price-%s", SD_BASE, date);
}

// ---------------------------------------------------------------------------
// Recording
// ---------------------------------------------------------------------------

// Stamp one 15-minute slot (the one containing t) with price. Call with s_mutex held.
static void stamp_slot(time_t t, int64_t price)
{
    struct tm lt;
    localtime_r(&t, &lt);
    char date[11];
    strftime(date, sizeof(date), "%Y-%m-%d", &lt);
    int slot = (lt.tm_hour * 60 + lt.tm_min) / TARIFF_SLOT_MINUTES;
    if (slot < 0 || slot >= TARIFF_SLOTS) return;

    auto it = s_pending.find(date);
    if (it == s_pending.end()) {
        std::array<int64_t, TARIFF_SLOTS> blank;
        blank.fill(TARIFF_NO_PRICE);
        it = s_pending.emplace(date, blank).first;
    }
    it->second[slot] = price;
}

// Stamp every slot the price covers, from its start up to its end or now,
// whichever is first. Future slots are left alone: they are recorded as they
// arrive. Call with s_mutex held.
static bool stamp_period(const current_price_t &p)
{
    if (!p.valid) return false;
    time_t now   = time(NULL);
    time_t start = p.start;
    if (start < now - kMaxBackfillS) start = now - kMaxBackfillS;
    time_t end = p.has_end && p.end < now ? p.end : now;
    if (start > now || (p.has_end && p.end <= start)) return false;

    // Always stamp the slot holding the start; then each later slot that begins
    // before the end (the end is exclusive).
    time_t t = start;
    do {
        stamp_slot(t, p.price);
        struct tm lt;
        localtime_r(&t, &lt);
        t += (TARIFF_SLOT_MINUTES - lt.tm_min % TARIFF_SLOT_MINUTES) * 60 - lt.tm_sec;
    } while (t < end);
    return true;
}

// The local date and slot containing t.
static int slot_of(time_t t, char *date, size_t len)
{
    struct tm lt;
    localtime_r(&t, &lt);
    strftime(date, len, "%Y-%m-%d", &lt);
    return (lt.tm_hour * 60 + lt.tm_min) / TARIFF_SLOT_MINUTES;
}

static bool write_day(const char *date, const file_header_t &hdr, const int64_t price[TARIFF_SLOTS])
{
    char path[48];
    day_path(date, path, sizeof(path));
    FILE *f = fopen(path, "wb");
    if (!f) {
        ESP_LOGW(TAG, "Cannot open %s for write", path);
        return false;
    }
    bool ok = fwrite(&hdr, sizeof(hdr), 1, f) == 1 && fwrite(price, sizeof(int64_t), TARIFF_SLOTS, f) == TARIFF_SLOTS;
    if (fclose(f) != 0) ok = false;
    if (!ok) ESP_LOGE(TAG, "Short write to %s", path);
    return ok;
}

// Merge the pending slots into the day files. A slot that is over and already has a price keeps it: a
// report backdated to the start of its period, or a replayed event, must not rewrite history. The slot
// in progress can still change (allowing for the debounce delay across a boundary). Runs on the
// esp_timer task.
static void on_flush_timer(void *)
{
    std::map<std::string, std::array<int64_t, TARIFF_SLOTS>> pending;
    file_header_t hdr;
    {
        std::lock_guard<std::mutex> lock(s_mutex);
        pending.swap(s_pending);
        hdr = { kFileMagic, s_currency, s_decimals, s_unit };
    }

    write_forecast_if_dirty();

    time_t now = time(NULL);
    char   date_now[11], date_before[11];
    int    slot_now    = slot_of(now, date_now, sizeof(date_now));
    int    slot_before = slot_of(now - 5, date_before, sizeof(date_before));

    std::lock_guard<std::mutex> file_lock(s_file_mutex);
    for (const auto &[date, slots] : pending) {
        tariff_day_t day;
        if (!commodity_price_load_day(date.c_str(), &day)) {
            for (int i = 0; i < TARIFF_SLOTS; i++) day.price[i] = TARIFF_NO_PRICE;
        }
        for (int i = 0; i < TARIFF_SLOTS; i++) {
            if (slots[i] == TARIFF_NO_PRICE) continue;
            bool in_progress = (i == slot_now && date == date_now) || (i == slot_before && date == date_before);
            if (day.price[i] == TARIFF_NO_PRICE || in_progress) day.price[i] = slots[i];
        }

        if (write_day(date.c_str(), hdr, day.price)) ESP_LOGI(TAG, "Recorded price for %s", date.c_str());
    }
}

// ---------------------------------------------------------------------------
// Forecast
// ---------------------------------------------------------------------------

static void schedule_flush(void);

// The start of the 15-minute slot in progress; UTC offsets are multiples of it.
static int64_t slot_start(time_t t)
{
    return (int64_t)t - (int64_t)t % (TARIFF_SLOT_MINUTES * 60);
}

static void write_forecast_if_dirty(void)
{
    std::vector<price_period_t> periods;
    file_header_t hdr;
    {
        std::lock_guard<std::mutex> lock(s_mutex);
        if (!s_forecast_dirty) return;
        s_forecast_dirty = false;
        // The reports carrying these arrive with the forecast, in any order.
        if (s_has_source && s_currency != 0) s_forecast_hdr = { kForecastMagic, s_currency, s_decimals, s_unit };
        s_forecast_hdr.magic = kForecastMagic;
        hdr     = s_forecast_hdr;
        periods = s_forecast;
    }

    std::lock_guard<std::mutex> file_lock(s_file_mutex);
    FILE *f = fopen(FORECAST_TMP, "wb");
    if (!f) {
        ESP_LOGW(TAG, "Cannot open %s for write", FORECAST_TMP);
        return;
    }
    bool ok = fwrite(&hdr, sizeof(hdr), 1, f) == 1 &&
              (periods.empty() || fwrite(periods.data(), sizeof(periods[0]), periods.size(), f) == periods.size());
    if (fclose(f) != 0) ok = false;
    if (!ok) {
        ESP_LOGE(TAG, "Short write to %s", FORECAST_TMP);
        return;
    }
    unlink(FORECAST_PATH); // FAT will not rename over a file
    if (rename(FORECAST_TMP, FORECAST_PATH) != 0) ESP_LOGE(TAG, "Cannot replace %s", FORECAST_PATH);
    else ESP_LOGI(TAG, "Saved price forecast, %u period(s)", (unsigned)periods.size());
}

static bool read_forecast(const char *path)
{
    FILE *f = fopen(path, "rb");
    if (!f) return false;
    file_header_t hdr;
    std::vector<price_period_t> periods;
    bool ok = fread(&hdr, sizeof(hdr), 1, f) == 1 && hdr.magic == kForecastMagic;
    price_period_t p;
    while (ok && periods.size() < kForecastMax && fread(&p, sizeof(p), 1, f) == 1) periods.push_back(p);
    fclose(f);
    if (!ok) return false;
    std::lock_guard<std::mutex> lock(s_mutex);
    s_forecast     = std::move(periods);
    s_forecast_hdr = hdr;
    return true;
}

// Replace the forecast from the slot in progress on. An empty one is ignored: it is what a provider
// that has just started and not loaded its tariff reports.
static void apply_forecast(std::vector<price_period_t> incoming)
{
    if (incoming.empty()) return;
    time_t now = time(NULL);
    {
        std::lock_guard<std::mutex> lock(s_mutex);
        if (s_currency != 0 && s_forecast_hdr.magic == kForecastMagic && s_forecast_hdr.decimals != s_decimals) {
            for (auto &p : s_forecast) {
                for (int d = s_forecast_hdr.decimals; d < s_decimals; d++) p.price *= 10;
                for (int d = s_decimals; d < s_forecast_hdr.decimals; d++) p.price /= 10;
            }
            s_forecast_hdr.decimals = s_decimals;
        }
        s_forecast = price_forecast_merge(s_forecast, std::move(incoming), slot_start(now),
                                          (int64_t)now - kForecastKeepS, kForecastMax);
        s_forecast_dirty = true;
    }
    schedule_flush();
}

void commodity_price_drop_forecast(void)
{
    time_t now = time(NULL);
    {
        std::lock_guard<std::mutex> lock(s_mutex);
        s_forecast = price_forecast_merge(s_forecast, {}, slot_start(now), (int64_t)now - kForecastKeepS, kForecastMax);
        s_forecast_dirty = true;
    }
    schedule_flush();
}

int64_t commodity_price_forecast_until(void)
{
    std::lock_guard<std::mutex> lock(s_mutex);
    return s_forecast.empty() ? 0 : s_forecast.back().end;
}

static bool source_connected(void)
{
    uint64_t node = 0;
    if (!tariff_get_source(&node, nullptr) || !device_manager_is_subscribed(node)) return false;
    std::lock_guard<std::mutex> lock(s_mutex);
    s_last_connected_us = esp_timer_get_time();
    return true;
}

int commodity_price_disconnected_minutes(void)
{
    if (source_connected()) return 0;
    std::lock_guard<std::mutex> lock(s_mutex);
    return (int)((esp_timer_get_time() - s_last_connected_us) / 60000000);
}

bool commodity_price_fill_from_forecast(const char *date_str, tariff_day_t *out, bool have_base,
                                        bool filled[TARIFF_SLOTS])
{
    for (int i = 0; i < TARIFF_SLOTS; i++) filled[i] = false;

    int y, m, d;
    if (!valid_date(date_str) || sscanf(date_str, "%4d-%2d-%2d", &y, &m, &d) != 3) return have_base;

    std::lock_guard<std::mutex> lock(s_mutex);
    if (s_forecast.empty()) return have_base;

    bool any = have_base;
    for (int i = 0; i < TARIFF_SLOTS; i++) {
        if (have_base && out->price[i] != TARIFF_NO_PRICE) continue;

        struct tm lt = {};
        lt.tm_year  = y - 1900;
        lt.tm_mon   = m - 1;
        lt.tm_mday  = d;
        lt.tm_min   = i * TARIFF_SLOT_MINUTES; // mktime normalises
        lt.tm_isdst = -1;
        int64_t v;
        if (!price_forecast_at(s_forecast, (int64_t)mktime(&lt), &v)) {
            if (!have_base) out->price[i] = TARIFF_NO_PRICE;
            continue;
        }
        if (!any) {
            out->currency = s_forecast_hdr.currency;
            out->decimals = s_forecast_hdr.decimals;
            out->unit     = s_forecast_hdr.unit;
            any = true;
        }
        for (int k = s_forecast_hdr.decimals; k < out->decimals; k++) v *= 10;
        for (int k = out->decimals; k < s_forecast_hdr.decimals; k++) v /= 10;
        out->price[i] = v;
        filled[i]     = true;
    }
    return any;
}

static void schedule_flush(void)
{
    if (!s_flush_timer) return;
    esp_timer_stop(s_flush_timer); // restart the debounce window; harmless if not running
    esp_timer_start_once(s_flush_timer, kFlushDelayUs);
}

static void on_tick_timer(void *)
{
    // An open-ended price is only known to still hold while the source can report a change; a slot
    // recorded on a guess would not be corrected later. One with an end holds until then regardless.
    bool subscribed = source_connected();

    bool stamped;
    {
        std::lock_guard<std::mutex> lock(s_mutex);
        time_t now = time(NULL);
        stamped = s_current.valid && (s_current.has_end || subscribed) && s_current.start <= now && (!s_current.has_end || now < s_current.end);
        if (stamped) stamp_slot(now, s_current.price);
    }
    if (stamped) schedule_flush();
}

// ---------------------------------------------------------------------------
// Decoding
// ---------------------------------------------------------------------------

// Is this report from the tariff source? A change of source drops the state
// gathered from the previous one; recorded days stay as history.
static bool from_source(uint64_t node_id, EndpointId endpoint_id)
{
    uint64_t node = 0;
    uint16_t ep   = 0;
    bool has = tariff_get_source(&node, &ep);

    std::lock_guard<std::mutex> lock(s_mutex);
    if (has != s_has_source || node != s_node_id || ep != s_endpoint_id) {
        s_has_source  = has;
        s_node_id     = node;
        s_endpoint_id = ep;
        s_currency = s_decimals = s_unit = 0;
        s_current  = current_price_t{};
    }
    return has && node_id == node && endpoint_id == ep;
}

template <typename T>
static bool decode(TLV::TLVReader *data, T &out)
{
    CHIP_ERROR err = app::DataModel::Decode(*data, out);
    if (err != CHIP_NO_ERROR) {
        ESP_LOGW(TAG, "Failed to decode commodity price: %" CHIP_ERROR_FORMAT, err.Format());
        return false;
    }
    return true;
}

// Make a CurrentPrice (from the attribute or a PriceChange event) the price in
// force and record the slots it covers. A null price, or one carrying only a
// price level, ends the current price without recording anything.
static void apply_price(const app::DataModel::Nullable<CommodityPrice::Structs::CommodityPriceStruct::DecodableType> &v)
{
    current_price_t p;
    if (!v.IsNull() && v.Value().price.HasValue()) {
        const auto &s = v.Value();
        p.valid   = true;
        p.start   = (time_t)s.periodStart + kChipEpochSecondsSinceUnixEpoch;
        p.has_end = !s.periodEnd.IsNull();
        p.end     = p.has_end ? (time_t)s.periodEnd.Value() + kChipEpochSecondsSinceUnixEpoch : 0;
        p.price   = s.price.Value();
    }

    bool stamped;
    {
        std::lock_guard<std::mutex> lock(s_mutex);
        // A replayed event older than the price we already hold is history:
        // record its slots but keep the newer price as current.
        if (!s_current.valid || !p.valid || p.start >= s_current.start) s_current = p;
        stamped = stamp_period(p);
    }
    if (stamped) {
        ESP_LOGI(TAG, "Price %lld from %lld", (long long)p.price, (long long)p.start);
        schedule_flush();
    }
}

void commodity_price_on_attribute(uint64_t node_id, const app::ConcreteDataAttributePath &path, TLV::TLVReader *data)
{
    namespace Attr = CommodityPrice::Attributes;
    if (!from_source(node_id, path.mEndpointId)) return;

    switch (path.mAttributeId) {
    case Attr::Currency::Id: {
        Attr::Currency::TypeInfo::DecodableType v;
        if (!decode(data, v)) break;
        std::lock_guard<std::mutex> lock(s_mutex);
        s_currency = v.IsNull() ? 0 : v.Value().currency;
        s_decimals = v.IsNull() ? 0 : v.Value().decimalPoints;
        break;
    }
    case Attr::TariffUnit::Id: {
        Attr::TariffUnit::TypeInfo::DecodableType v;
        if (!decode(data, v)) break;
        std::lock_guard<std::mutex> lock(s_mutex);
        s_unit = static_cast<uint8_t>(v);
        break;
    }
    case Attr::CurrentPrice::Id: {
        Attr::CurrentPrice::TypeInfo::DecodableType v;
        if (decode(data, v)) apply_price(v);
        break;
    }
    case Attr::PriceForecast::Id: {
        Attr::PriceForecast::TypeInfo::DecodableType v;
        if (!decode(data, v)) break;
        std::vector<price_period_t> periods;
        auto it = v.begin();
        while (it.Next()) {
            const auto &s = it.GetValue();
            if (!s.price.HasValue()) continue;
            periods.push_back({ (int64_t)s.periodStart + kChipEpochSecondsSinceUnixEpoch,
                                s.periodEnd.IsNull() ? INT64_MAX
                                                     : (int64_t)s.periodEnd.Value() + kChipEpochSecondsSinceUnixEpoch,
                                s.price.Value() });
        }
        if (it.GetStatus() == CHIP_NO_ERROR) apply_forecast(std::move(periods));
        else ESP_LOGW(TAG, "Failed to decode the price forecast");
        break;
    }
    default:
        break;
    }
}

void commodity_price_on_event(uint64_t node_id, const app::EventHeader &header, TLV::TLVReader *data)
{
    if (header.mPath.mEventId != CommodityPrice::Events::PriceChange::Id) return;
    if (!from_source(node_id, header.mPath.mEndpointId)) return;

    CommodityPrice::Events::PriceChange::DecodableType ev;
    if (decode(data, ev)) apply_price(ev.currentPrice);
}

// ---------------------------------------------------------------------------
// Init + read API
// ---------------------------------------------------------------------------

esp_err_t commodity_price_init(void)
{
    // The .tmp is complete if a restart fell between removing the old file and renaming it.
    if (!read_forecast(FORECAST_PATH)) read_forecast(FORECAST_TMP);
    ESP_LOGI(TAG, "Loaded price forecast, %u period(s)", (unsigned)s_forecast.size());

    esp_timer_create_args_t args = {};
    args.callback = on_flush_timer;
    args.name     = "price_flush";
    esp_err_t err = esp_timer_create(&args, &s_flush_timer);
    if (err != ESP_OK) return err;

    args.callback = on_tick_timer;
    args.name     = "price_tick";
    err = esp_timer_create(&args, &s_tick_timer);
    if (err != ESP_OK) return err;
    return esp_timer_start_periodic(s_tick_timer, kTickPeriodUs);
}

bool commodity_price_load_day(const char *date_str, tariff_day_t *out)
{
    if (!valid_date(date_str) || !out) return false;
    char path[48];
    day_path(date_str, path, sizeof(path));
    FILE *f = fopen(path, "rb");
    if (!f) return false;
    file_header_t hdr;
    bool ok = fread(&hdr, sizeof(hdr), 1, f) == 1 && hdr.magic == kFileMagic &&
              fread(out->price, sizeof(int64_t), TARIFF_SLOTS, f) == TARIFF_SLOTS;
    fclose(f);
    if (!ok) return false;
    out->currency = hdr.currency;
    out->decimals = hdr.decimals;
    out->unit     = hdr.unit;
    return true;
}

// Noon of a YYYY-MM-DD local date, or -1 if it is not a real date.
static time_t noon_of(const char *date)
{
    int y, m, d;
    if (!valid_date(date) || sscanf(date, "%4d-%2d-%2d", &y, &m, &d) != 3) return -1;
    struct tm lt = {};
    lt.tm_year  = y - 1900;
    lt.tm_mon   = m - 1;
    lt.tm_mday  = d;
    lt.tm_hour  = 12;
    lt.tm_isdst = -1;
    time_t t = mktime(&lt);
    char check[11];
    slot_of(t, check, sizeof(check));
    return strcmp(check, date) == 0 ? t : -1; // mktime turns 31 Nov into 1 Dec
}

esp_err_t commodity_price_repair(const char *from, const char *to, const int64_t price[TARIFF_SLOTS],
                                 uint16_t currency, uint8_t decimals, int *days_written)
{
    static constexpr int kMaxDays = 120;

    if (days_written) *days_written = 0;
    if (!price) return ESP_ERR_INVALID_ARG;
    for (int i = 0; i < TARIFF_SLOTS; i++)
        if (price[i] == TARIFF_NO_PRICE) return ESP_ERR_INVALID_ARG;

    time_t first = noon_of(from), last = noon_of(to);
    char   today[11];
    int    slot_now = slot_of(time(NULL), today, sizeof(today));
    if (first < 0 || last < 0 || first > last || strcmp(to, today) > 0 || last - first > (time_t)kMaxDays * 86400)
        return ESP_ERR_INVALID_ARG;

    std::lock_guard<std::mutex> file_lock(s_file_mutex);
    struct tm lt;
    localtime_r(&first, &lt);
    for (time_t t = first; t <= last + 3600; ) {
        char date[11];
        slot_of(t, date, sizeof(date));

        tariff_day_t day;
        uint8_t unit = 0;
        if (commodity_price_load_day(date, &day)) unit = day.unit;
        else for (int i = 0; i < TARIFF_SLOTS; i++) day.price[i] = TARIFF_NO_PRICE;

        int end = strcmp(date, today) == 0 ? slot_now + 1 : TARIFF_SLOTS;
        for (int i = 0; i < end; i++) day.price[i] = price[i];

        file_header_t hdr = { kFileMagic, currency, decimals, unit };
        if (!write_day(date, hdr, day.price)) return ESP_FAIL;
        if (days_written) (*days_written)++;

        lt.tm_mday++; // mktime normalises, and keeps it at local noon across a clock change
        lt.tm_hour  = 12;
        lt.tm_isdst = -1;
        t = mktime(&lt);
    }
    ESP_LOGW(TAG, "Recorded prices replaced from %s to %s", from, to);
    return ESP_OK;
}
