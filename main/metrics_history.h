#ifndef METRICS_HISTORY_H
#define METRICS_HISTORY_H

#include <stdint.h>
#include "apc_hid_parser.h"

/* 60 samples at 60 s intervals = 60 minutes of in-RAM UPS telemetry (< 1 KB). */
#define METRICS_HISTORY_CAPACITY    60
#define METRICS_HISTORY_INTERVAL_MS 60000ULL

typedef struct {
    uint32_t uptime_s;
    uint8_t  battery_charge;      /* 0..100 % */
    uint8_t  load_percent;        /* 0..100 % */
    uint16_t input_voltage_dv;    /* decivolts (e.g. 2320 = 232.0 V) */
    uint16_t battery_voltage_cv;  /* centivolts (e.g. 1371 = 13.71 V) */
} metrics_sample_t;

void metrics_history_init(void);
void metrics_history_clear(void);
void metrics_history_record(const ups_metrics_t *m, uint32_t uptime_s);
void metrics_history_sample_if_due(const ups_metrics_t *m, uint64_t now_ms);
int  metrics_history_snapshot(metrics_sample_t *out, int max_out);

#endif // METRICS_HISTORY_H
