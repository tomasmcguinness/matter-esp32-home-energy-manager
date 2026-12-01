#pragma once

#include <stdint.h>

#include "esp_err.h"
#include "esp_http_server.h"

// A record of when each Matter node was and was not subscribed, and of every HEM restart, so an
// outage in the power history can be traced to its cause. Ported from matter-esp32-heating-monitor.
//
// subscription_log_record() is called from the subscription callbacks on the CHIP event loop, so it
// does no I/O: it stamps the event with the uptime (and the wall time, once the clock is set) and
// pushes it onto a RAM ring. A low-priority task writes the ring to /sdcard/subs-YYYY-MM-DD once a
// minute.
//
// File layout: an 8-byte header (magic, version, record size), then fixed 24-byte records in the
// order they were written. A new day's file opens with SUBLOG_DAY_START and one SUBLOG_UP_AT_START
// per node subscribed at that moment, so a day with no events still says what state it was in.
// SUBLOG_ALIVE is written on every flush: the last ALIVE before a BOOT is when the HEM went down.

#define SUBLOG_MAGIC   0x4C425553u // "SUBL"
#define SUBLOG_VERSION 1

typedef enum {
    SUBLOG_BOOT           = 1, // The HEM started; every node is unsubscribed from here. error is esp_reset_reason_t.
    SUBLOG_DAY_START      = 2, // First record of a day file; every node is unsubscribed from here...
    SUBLOG_UP_AT_START    = 3, // ...except the ones these name.
    SUBLOG_ESTABLISHED    = 4,
    SUBLOG_TERMINATED     = 5, // An established subscription ended.
    SUBLOG_ATTEMPT_FAILED = 6, // An attempt failed or ended before establishing. error is set when known.
    SUBLOG_REMOVED        = 7, // The node was unpaired.
    SUBLOG_ALIVE          = 8, // Written each flush. node_id is 0.
    SUBLOG_ATTEMPT_LOST   = 9, // An attempt never reported back, so its slot was reclaimed.
} sublog_event_t;

typedef struct __attribute__((packed)) {
    uint32_t magic;
    uint16_t version;
    uint16_t record_size;
} sublog_header_t;

typedef struct __attribute__((packed)) {
    uint64_t node_id;
    uint32_t ts;    // Unix seconds
    uint32_t error; // CHIP_ERROR::AsInteger() for ATTEMPT_FAILED, reset reason for BOOT, else 0
    uint8_t  event; // sublog_event_t
    uint8_t  reserved[7];
} sublog_record_t;

#ifdef __cplusplus
static_assert(sizeof(sublog_header_t) == 8, "sublog header is 8 bytes on disk");
static_assert(sizeof(sublog_record_t) == 24, "sublog record is 24 bytes on disk");

extern "C" {
#endif

// Records SUBLOG_BOOT and starts the writer task. Call once the SD card is mounted and before
// anything can subscribe.
esp_err_t subscription_log_init(void);

// Queues an event. Safe from any task; does no I/O. A no-op before subscription_log_init().
void subscription_log_record(uint64_t node_id, sublog_event_t event, uint32_t error);

// GET /api/diagnostics?date=YYYY-MM-DD (default today): the HEM's reset reason, uptime and heap, and
// the day's events including any not yet written.
esp_err_t subscription_log_get_handler(httpd_req_t *req);

#ifdef __cplusplus
}
#endif
