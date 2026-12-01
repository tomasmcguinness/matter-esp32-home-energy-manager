#!/bin/sh
# Build and run the host-side unit tests (no ESP-IDF needed).
set -e
cd "$(dirname "$0")"
mkdir -p build
gcc -Wall -Wextra -Werror -I../main -o build/test_openadr_slots test_openadr_slots.c ../main/openadr_slots.c
./build/test_openadr_slots
g++ -std=c++17 -Wall -Wextra -Werror -I../main -o build/test_price_forecast test_price_forecast.cpp ../main/price_forecast.cpp
./build/test_price_forecast
