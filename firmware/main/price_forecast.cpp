#include "price_forecast.h"

#include <algorithm>

static void append(std::vector<price_period_t> &out, const price_period_t &p)
{
    if (p.end <= p.start) return;
    if (!out.empty() && out.back().end == p.start && out.back().price == p.price) {
        out.back().end = p.end;
        return;
    }
    out.push_back(p);
}

std::vector<price_period_t> price_forecast_merge(const std::vector<price_period_t> &held,
                                                 std::vector<price_period_t> incoming,
                                                 int64_t cut, int64_t keep_from, size_t max)
{
    std::vector<price_period_t> out;
    for (price_period_t p : held) {
        if (p.end <= keep_from || p.start >= cut) continue;
        p.end = std::min(p.end, cut);
        append(out, p);
    }

    std::stable_sort(incoming.begin(), incoming.end(),
                     [](const price_period_t &a, const price_period_t &b) { return a.start < b.start; });
    for (size_t i = 0; i < incoming.size(); i++) {
        price_period_t p = incoming[i];
        if (i + 1 < incoming.size()) p.end = std::min(p.end, incoming[i + 1].start); // a later period wins
        p.start = std::max(p.start, cut);
        append(out, p);
    }

    if (out.size() > max) out.erase(out.begin(), out.begin() + (out.size() - max));
    return out;
}

bool price_forecast_at(const std::vector<price_period_t> &periods, int64_t t, int64_t *price)
{
    for (const auto &p : periods) {
        if (t < p.start || t >= p.end) continue;
        if (price) *price = p.price;
        return true;
    }
    return false;
}
