#pragma once

#include <cstddef>
#include <cstdint>
#include <vector>

// A price over time as a sorted list of non-overlapping periods, merged from successive forecasts.
// Pure logic with no ESP-IDF dependency: see host_test/test_price_forecast.cpp.

struct price_period_t {
    int64_t start; // Unix seconds
    int64_t end;   // exclusive; INT64_MAX when open-ended
    int64_t price;
};

// Combine what is held with a newly received forecast. Everything before `cut` stays as it was held
// (a forecast says nothing new about the past) and everything from `cut` on comes from `incoming`.
// Periods ending by `keep_from` are dropped, and the oldest go first beyond `max`.
std::vector<price_period_t> price_forecast_merge(const std::vector<price_period_t> &held,
                                                 std::vector<price_period_t> incoming,
                                                 int64_t cut, int64_t keep_from, size_t max);

// The price at time t, if a period covers it.
bool price_forecast_at(const std::vector<price_period_t> &periods, int64_t t, int64_t *price);
