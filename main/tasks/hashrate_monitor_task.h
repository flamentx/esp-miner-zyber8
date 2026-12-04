#ifndef HASHRATE_MONITOR_TASK_H_
#define HASHRATE_MONITOR_TASK_H_

#include "asic_common.h"
#include <pthread.h>

typedef struct {
    uint32_t value;
    uint64_t time_us;
    float hashrate;
} measurement_t;

typedef struct {
    measurement_t* total_measurement;
    measurement_t** domain_measurements;
    measurement_t* error_measurement;

    float* chip_frequencies;
    float* chip_freq_offsets;
    float* chip_error_pct;
    bool chip_offsets_reset_requested;
    bool chip_offsets_reapply_requested;

    pthread_mutex_t lock;
    bool is_initialized;
} HashrateMonitorModule;

void hashrate_monitor_task(void *pvParameters);
void hashrate_monitor_register_read(void *pvParameters, register_type_t register_type, uint8_t asic_nr, uint32_t value, uint64_t timestamp_us);
void hashrate_monitor_reset_measurements(void *pvParameters);
void hashrate_monitor_request_reset_chip_offsets(void *pvParameters);
void hashrate_monitor_request_reapply_chip_offsets(void *pvParameters);

void update_hashrate(measurement_t * measurement, uint32_t value);
void update_hash_counter(measurement_t * measurement, uint32_t value, uint64_t time_us);
#endif /* HASHRATE_MONITOR_TASK_H_ */
