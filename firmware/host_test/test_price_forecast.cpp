// Host-side test for merging price forecasts. Build and run with ./run.sh.

#include <cstdio>
#include "price_forecast.h"

static int s_failures = 0;
#define CHECK(c) do { if (!(c)) { s_failures++; printf("  FAIL line %d: %s\n", __LINE__, #c); } } while (0)

using list = std::vector<price_period_t>;

static bool is(const list &l, size_t i, int64_t s, int64_t e, int64_t p)
{
    return i < l.size() && l[i].start == s && l[i].end == e && l[i].price == p;
}

int main()
{
    int64_t v = 0;

    // The first forecast, received mid-period: nothing is claimed about the past.
    list a = price_forecast_merge({}, {{0, 100, 1}, {100, 200, 2}, {200, 300, 1}}, 50, -1000, 100);
    CHECK(a.size() == 3 && is(a, 0, 50, 100, 1) && is(a, 1, 100, 200, 2) && is(a, 2, 200, 300, 1));
    CHECK(!price_forecast_at(a, 49, &v));
    CHECK(price_forecast_at(a, 50, &v) && v == 1);
    CHECK(price_forecast_at(a, 100, &v) && v == 2); // the end is exclusive
    CHECK(!price_forecast_at(a, 300, &v));

    // A changed tariff replaces the future and leaves the past as it was held.
    list b = price_forecast_merge(a, {{100, 200, 9}, {200, 400, 8}}, 150, -1000, 100);
    CHECK(b.size() == 4 && is(b, 0, 50, 100, 1) && is(b, 1, 100, 150, 2) && is(b, 2, 150, 200, 9) && is(b, 3, 200, 400, 8));

    // The same forecast again coalesces instead of growing.
    list c = price_forecast_merge(a, {{100, 200, 2}, {200, 300, 1}}, 150, -1000, 100);
    CHECK(c.size() == 3 && is(c, 1, 100, 200, 2));

    // A shorter forecast drops the old tail; an outage past its end is unpriced.
    list d = price_forecast_merge(a, {{100, 200, 2}}, 150, -1000, 100);
    CHECK(!price_forecast_at(d, 250, &v));

    // Dropping the future (source changed): no incoming.
    list e = price_forecast_merge(a, {}, 150, -1000, 100);
    CHECK(e.size() == 2 && is(e, 1, 100, 150, 2));

    // Old periods go, by age and by count.
    CHECK(price_forecast_merge(a, {{200, 300, 1}}, 200, 120, 100).front().start == 100);
    list f = price_forecast_merge(a, {{200, 300, 7}}, 200, -1000, 2);
    CHECK(f.size() == 2 && is(f, 1, 200, 300, 7));

    // Unsorted, overlapping, empty and open-ended input.
    list g = price_forecast_merge({}, {{200, INT64_MAX, 3}, {0, 500, 1}, {50, 50, 4}}, 0, -1000, 100);
    CHECK(is(g, 0, 0, 50, 1));
    CHECK(price_forecast_at(g, 1000000, &v) && v == 3);

    printf("price_forecast: %s\n", s_failures ? "FAILED" : "ok");
    return s_failures ? 1 : 0;
}
