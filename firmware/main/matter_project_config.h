#pragma once

#include <sdkconfig.h>

// CHIP only reads this file because CONFIG_CHIP_PROJECT_CONFIG names it.

#ifndef CONFIG_ESP_MATTER_ENABLE_MATTER_SERVER

// Each subscribed node holds a CASE session for as long as its subscription lives. CHIP's default
// pool is MAX_FABRICS * 3 + 2 (17); when it fills, a new session evicts a live subscription's.
#define CHIP_CONFIG_SECURE_SESSION_POOL_SIZE 32

// Every CASE handshake, and every unsolicited unauthenticated message (an ICD check-in), holds one of
// these. The default of 4 is the same as MAX_ATTEMPTS_IN_FLIGHT, so a few unreachable nodes could use
// them all and fail everything else with CHIP_ERROR_NO_MEMORY.
#define CHIP_CONFIG_UNAUTHENTICATED_CONNECTION_POOL_SIZE 16

#endif // CONFIG_ESP_MATTER_ENABLE_MATTER_SERVER
