#include <string.h>
#include <inttypes.h>
#include <esp_heap_caps.h>
#include <math.h>
#include "esp_log.h"
#include "esp_timer.h"
#include "global_state.h"
#include "system.h"
#include "asic_common.h"
#include "asic.h"
#include "asic_init.h"
#include "asic_reset.h"
#include "power_management_task.h"
#include "TPS546.h"
#include "vcore.h"
#include "nvs_config.h"
#include "driver/uart.h"
#include "utils.h"

#define EPSILON 0.0001f

#define HASHRATE_UNIT 0x100000uLL // Hashrate register unit (2^20 hashes)

#define POLL_RATE 1000
#define HASHRATE_1M_SIZE (60000 / POLL_RATE)  // 12
#define HASHRATE_10M_SIZE 10
#define HASHRATE_1H_SIZE 6
#define DIV_10M (HASHRATE_1M_SIZE)
#define DIV_1H (HASHRATE_10M_SIZE * DIV_10M)

#define ZYBER_AUTOTUNE_STEP_MHZ       6.25f
#define ZYBER_AUTOTUNE_MAX_OFFSET_MHZ 50.0f
#define ZYBER_AUTOTUNE_MIN_FREQ_MHZ   500.0f
#define ZYBER_AUTOTUNE_MAX_FREQ_MHZ   675.0f
#define ZYBER_AUTOTUNE_INTERVAL_SEC   45
#define ZYBER_AUTOTUNE_WARMUP_SEC     60
#define ZYBER_AUTOTUNE_ERR_HIGH_PCT   1.5f
#define ZYBER_AUTOTUNE_ERR_CRIT_PCT   2.5f
#define ZYBER_AUTOTUNE_ERR_LOW_PCT    0.4f
#define ZYBER_AUTOTUNE_ERR_DELTA_PCT  0.8f

#define ZYBER_AUTOVCORE_STEP_MV       10
#define ZYBER_AUTOVCORE_MAX_BOOST_MV  30
#define ZYBER_AUTOVCORE_MAX_ABS_MV    1250
#define ZYBER_AUTOVCORE_WINDOW_SEC    1800
#define ZYBER_AUTOVCORE_TRIGGER_COUNT 3

static unsigned long poll_count = 0;
static float hashrate_1m[HASHRATE_1M_SIZE];
static float hashrate_10m_prev;
static float hashrate_10m[HASHRATE_10M_SIZE];
static float hashrate_1h_prev;
static float hashrate_1h[HASHRATE_1H_SIZE];

static const char *TAG = "hashrate_monitor";

static float sum_hashrates(measurement_t * measurement, int asic_count)
{
    if (asic_count == 1) return measurement[0].hashrate;

    float total = 0;
    for (int asic_nr = 0; asic_nr < asic_count; asic_nr++) {
        total += measurement[asic_nr].hashrate;
    }
    return total;
}

void hashrate_monitor_reset_measurements(void *pvParameters)
{
    GlobalState * GLOBAL_STATE = (GlobalState *)pvParameters;    
    HashrateMonitorModule * HASHRATE_MONITOR_MODULE = &GLOBAL_STATE->HASHRATE_MONITOR_MODULE;

    if (!HASHRATE_MONITOR_MODULE->is_initialized) {
        return;
    }

    int asic_count = GLOBAL_STATE->DEVICE_CONFIG.family.asic_count;
    int hash_domains = GLOBAL_STATE->DEVICE_CONFIG.family.asic.hash_domains;

    pthread_mutex_lock(&HASHRATE_MONITOR_MODULE->lock);
    memset(HASHRATE_MONITOR_MODULE->total_measurement, 0, asic_count * sizeof(measurement_t));
    memset(HASHRATE_MONITOR_MODULE->domain_measurements[0], 0, asic_count * hash_domains * sizeof(measurement_t));
    memset(HASHRATE_MONITOR_MODULE->error_measurement, 0, asic_count * sizeof(measurement_t));
    pthread_mutex_unlock(&HASHRATE_MONITOR_MODULE->lock);
}

void update_hashrate(measurement_t * measurement, uint32_t value)
{
    uint8_t flag_long = (value & 0x80000000) >> 31;
    uint32_t hashrate_value = value & 0x7FFFFFFF;    

    if (hashrate_value != 0x007FFFFF && !flag_long) {
        float hashrate = hashrate_value * (float)HASHRATE_UNIT; // Make sure it stays in float
        measurement->hashrate =  hashrate / 1e9f; // Convert to Gh/s
    }
}

static void update_hash_counter_clamped(measurement_t * measurement, uint32_t value, uint64_t time_us, float max_valid_ghs)
{
    uint64_t previous_time_us = measurement->time_us;
    if (previous_time_us != 0) {
        uint64_t duration_us = time_us - previous_time_us;
        if (duration_us < 1000000) {
            // Ignore updates that are too close (e.g. rapid bursts) to avoid huge hashrate spikes
            return;
        }
        uint32_t counter = value - measurement->value; // Compute counter difference, handling uint32_t wraparound
        float hashrate = hashCounterToGhs(duration_us, counter);
        if (max_valid_ghs > 0.0f && hashrate > max_valid_ghs) {
            // Reject physically impossible counter glitch (e.g. partially defective ASIC domain)
            measurement->hashrate = 0.0f;
        } else {
            measurement->hashrate = hashrate;
        }
    }

    measurement->value = value;
    measurement->time_us = time_us;
}

void update_hash_counter(measurement_t * measurement, uint32_t value, uint64_t time_us)
{
    update_hash_counter_clamped(measurement, value, time_us, 0.0f);
}

static void init_averages()
{
    float nan_val = nanf("");
    for (int i = 0; i < HASHRATE_1M_SIZE; i++) hashrate_1m[i] = nan_val;
    for (int i = 0; i < HASHRATE_10M_SIZE; i++) hashrate_10m[i] = nan_val;
    for (int i = 0; i < HASHRATE_1H_SIZE; i++) hashrate_1h[i] = nan_val;
}

static float calculate_avg_nan_safe(const float arr[], int size) {
    float sum = 0.0f;
    int count = 0;
    for (int i = 0; i < size; i++) {
        if (!isnanf(arr[i])) {
            sum += arr[i];
            count++;
        }
    }
    return (count > 0) ? (sum / count) : 0.0f;
}

static void update_hashrate_averages(SystemModule * SYSTEM_MODULE)
{
    hashrate_1m[poll_count % HASHRATE_1M_SIZE] = SYSTEM_MODULE->current_hashrate;
    SYSTEM_MODULE->hashrate_1m = calculate_avg_nan_safe(hashrate_1m, HASHRATE_1M_SIZE);

    int hashrate_10m_blend = poll_count % HASHRATE_1M_SIZE;
    if (hashrate_10m_blend == 0) {
        hashrate_10m_prev = hashrate_10m[(poll_count / DIV_10M) % HASHRATE_10M_SIZE];
    }
    float hashrate_1m_value = SYSTEM_MODULE->hashrate_1m;
    if (!isnanf(hashrate_10m_prev)) {
        float f = (hashrate_10m_blend + 1.0f) / (float)HASHRATE_1M_SIZE;
        hashrate_1m_value = f * hashrate_1m_value + (1.0f - f) * hashrate_10m_prev;
    }

    hashrate_10m[(poll_count / DIV_10M) % HASHRATE_10M_SIZE] = hashrate_1m_value;
    SYSTEM_MODULE->hashrate_10m = calculate_avg_nan_safe(hashrate_10m, HASHRATE_10M_SIZE);

    int hashrate_1h_blend = poll_count % DIV_1H;
    if (hashrate_1h_blend == 0) {
        hashrate_1h_prev = hashrate_1h[(poll_count / DIV_1H) % HASHRATE_1H_SIZE];
    }
    float hashrate_10m_value = SYSTEM_MODULE->hashrate_10m;
    if (!isnanf(hashrate_1h_prev)) {
        float f = (hashrate_1h_blend + 1.0f) / (float)DIV_1H;
        hashrate_10m_value = f * hashrate_10m_value + (1.0f - f) * hashrate_1h_prev;
    }

    hashrate_1h[(poll_count / DIV_1H) % HASHRATE_1H_SIZE] = hashrate_10m_value;
    SYSTEM_MODULE->hashrate_1h = calculate_avg_nan_safe(hashrate_1h, HASHRATE_1H_SIZE);

    poll_count++;
}

void hashrate_monitor_task(void *pvParameters)
{
    GlobalState * GLOBAL_STATE = (GlobalState *)pvParameters;
    HashrateMonitorModule * HASHRATE_MONITOR_MODULE = &GLOBAL_STATE->HASHRATE_MONITOR_MODULE;
    SystemModule * SYSTEM_MODULE = &GLOBAL_STATE->SYSTEM_MODULE;

    int asic_count = GLOBAL_STATE->DEVICE_CONFIG.family.asic_count;
    int hash_domains = GLOBAL_STATE->DEVICE_CONFIG.family.asic.hash_domains;

    HASHRATE_MONITOR_MODULE->total_measurement = heap_caps_malloc(asic_count * sizeof(measurement_t), MALLOC_CAP_SPIRAM);
    measurement_t* data = heap_caps_malloc(asic_count * hash_domains * sizeof(measurement_t), MALLOC_CAP_SPIRAM);
    HASHRATE_MONITOR_MODULE->domain_measurements = heap_caps_malloc(asic_count * sizeof(measurement_t*), MALLOC_CAP_SPIRAM);
    for (size_t asic_nr = 0; asic_nr < asic_count; asic_nr++) {
        HASHRATE_MONITOR_MODULE->domain_measurements[asic_nr] = data + (asic_nr * hash_domains);
    }
    HASHRATE_MONITOR_MODULE->error_measurement = heap_caps_malloc(asic_count * sizeof(measurement_t), MALLOC_CAP_SPIRAM);
    HASHRATE_MONITOR_MODULE->chip_frequencies = heap_caps_calloc(asic_count, sizeof(float), MALLOC_CAP_SPIRAM);
    HASHRATE_MONITOR_MODULE->chip_freq_offsets = heap_caps_calloc(asic_count, sizeof(float), MALLOC_CAP_SPIRAM);
    HASHRATE_MONITOR_MODULE->chip_error_pct = heap_caps_calloc(asic_count, sizeof(float), MALLOC_CAP_SPIRAM);
    HASHRATE_MONITOR_MODULE->chip_offsets_reset_requested = false;
    HASHRATE_MONITOR_MODULE->chip_offsets_reapply_requested = false;

    float base_freq_init = GLOBAL_STATE->POWER_MANAGEMENT_MODULE.frequency_value;
    if (base_freq_init <= 0.0f) {
        base_freq_init = nvs_config_get_float(NVS_CONFIG_ASIC_FREQUENCY);
    }
    for (int i = 0; i < asic_count; i++) {
        HASHRATE_MONITOR_MODULE->chip_frequencies[i] = base_freq_init;
    }

    // Load saved per-chip offsets from NVS
    char *saved_offsets = nvs_config_get_string(NVS_CONFIG_CHIP_FREQ_OFFSETS);
    if (saved_offsets && saved_offsets[0] != '\0') {
        char *p = saved_offsets;
        for (int i = 0; i < asic_count && *p != '\0'; i++) {
            char *end = NULL;
            float val = strtof(p, &end);
            if (end != p) {
                if (val > ZYBER_AUTOTUNE_MAX_OFFSET_MHZ) val = ZYBER_AUTOTUNE_MAX_OFFSET_MHZ;
                if (val < -ZYBER_AUTOTUNE_MAX_OFFSET_MHZ) val = -ZYBER_AUTOTUNE_MAX_OFFSET_MHZ;
                // Snap to 6.25 MHz steps
                val = roundf(val / ZYBER_AUTOTUNE_STEP_MHZ) * ZYBER_AUTOTUNE_STEP_MHZ;
                HASHRATE_MONITOR_MODULE->chip_freq_offsets[i] = val;
            }
            p = end;
            while (*p == ',' || *p == ' ') p++;
        }
    }
    free(saved_offsets);

    // Enforce domain-paired offsets ([0,1], [2,3], [4,5], [6,7]) for 4-domain series stability
    // and never allow positive offset on Domain 0 (chips 0..1), which lowers Domain 0 voltage in series.
    if (GLOBAL_STATE->DEVICE_CONFIG.family.id == ZYBER8G) {
        for (int dom = 0; dom + 1 < asic_count; dom += 2) {
            float avg = 0.5f * (HASHRATE_MONITOR_MODULE->chip_freq_offsets[dom] +
                                HASHRATE_MONITOR_MODULE->chip_freq_offsets[dom + 1]);
            avg = roundf(avg / ZYBER_AUTOTUNE_STEP_MHZ) * ZYBER_AUTOTUNE_STEP_MHZ;
            if (dom == 0 && avg > 0.0f) {
                avg = 0.0f;
            }
            HASHRATE_MONITOR_MODULE->chip_freq_offsets[dom] = avg;
            HASHRATE_MONITOR_MODULE->chip_freq_offsets[dom + 1] = avg;
        }
    }

    pthread_mutex_init(&HASHRATE_MONITOR_MODULE->lock, NULL);
    HASHRATE_MONITOR_MODULE->is_initialized = true;

    hashrate_monitor_reset_measurements(GLOBAL_STATE);

    init_averages();

    bool was_asic_initialized = false;
    bool last_auto_tune = false;
    bool offsets_applied_after_init = false;
    bool phase_check_logged = false;
    int zyber_anomaly_count = 0;
    int zyber_grace_polls = 30;
    int zyber_reg_poll_tick = 0;
    int zyber_autotune_warmup = ZYBER_AUTOTUNE_WARMUP_SEC;
    int zyber_autotune_tick = 0;
    float zyber_peak_power = 0.0f;
    uint16_t zyber_last_nvs_vcore_mv = nvs_config_get_u16(NVS_CONFIG_ASIC_VOLTAGE);
    int zyber_vcore_boost_mv = 0;
    uint64_t zyber_recovery_ts[ZYBER_AUTOVCORE_TRIGGER_COUNT] = {0};
    int zyber_recovery_count = 0;
    float *chip_err_ema = heap_caps_calloc(asic_count, sizeof(float), MALLOC_CAP_SPIRAM);
    TickType_t taskWakeTime = xTaskGetTickCount();
    while (1) {
        bool is_asic_initialized = GLOBAL_STATE->ASIC_initalized;

        if (was_asic_initialized && !is_asic_initialized) {
            // ASIC just stopped (pause or overheat): clear measurements so that
            // time_us resets to 0. This prevents update_hash_counter from computing
            // a huge uint32_t wraparound diff (counter resets to 0 on ASIC reset)
            // which would cause a hashrate spike when resuming.
            hashrate_monitor_reset_measurements(GLOBAL_STATE);
            zyber_anomaly_count = 0;
            zyber_grace_polls = 30;
            zyber_reg_poll_tick = 0;
            zyber_autotune_warmup = ZYBER_AUTOTUNE_WARMUP_SEC;
            zyber_autotune_tick = 0;
            zyber_peak_power = 0.0f;
            offsets_applied_after_init = false;
            phase_check_logged = false;
            memset(chip_err_ema, 0, asic_count * sizeof(float));
        }
        was_asic_initialized = is_asic_initialized;

        if (is_asic_initialized) {
            bool is_zyber = (GLOBAL_STATE->DEVICE_CONFIG.family.id == ZYBER8G);
            bool auto_tune_enabled = is_zyber && nvs_config_get_bool(NVS_CONFIG_AUTO_TUNE);

            if (is_zyber) {
                uint16_t cur_nvs_vcore = nvs_config_get_u16(NVS_CONFIG_ASIC_VOLTAGE);
                if (cur_nvs_vcore != zyber_last_nvs_vcore_mv) {
                    zyber_last_nvs_vcore_mv = cur_nvs_vcore;
                    zyber_vcore_boost_mv = 0;
                    zyber_recovery_count = 0;
                }
                if (!auto_tune_enabled && zyber_vcore_boost_mv > 0) {
                    zyber_vcore_boost_mv = 0;
                    zyber_recovery_count = 0;
                    VCORE_set_voltage(GLOBAL_STATE, (float)cur_nvs_vcore / 1000.0f);
                    ESP_LOGI(TAG, "Auto-Vcore: disabled, restored manual Vcore %u mV", cur_nvs_vcore);
                }
            }

            // Handle reset offsets request
            if (is_zyber && HASHRATE_MONITOR_MODULE->chip_offsets_reset_requested) {
                HASHRATE_MONITOR_MODULE->chip_offsets_reset_requested = false;
                pthread_mutex_lock(&HASHRATE_MONITOR_MODULE->lock);
                for (int i = 0; i < asic_count; i++) {
                    HASHRATE_MONITOR_MODULE->chip_freq_offsets[i] = 0.0f;
                }
                pthread_mutex_unlock(&HASHRATE_MONITOR_MODULE->lock);
                nvs_config_set_string(NVS_CONFIG_CHIP_FREQ_OFFSETS, "0,0,0,0,0,0,0,0");
                if (zyber_vcore_boost_mv > 0) {
                    zyber_vcore_boost_mv = 0;
                    zyber_recovery_count = 0;
                    VCORE_set_voltage(GLOBAL_STATE, (float)zyber_last_nvs_vcore_mv / 1000.0f);
                }
                HASHRATE_MONITOR_MODULE->chip_offsets_reapply_requested = true;
                ESP_LOGI(TAG, "Auto-Tune: domain frequency offsets and Auto-Vcore boost reset to default");
            }

            // Apply per-chip frequency offsets after init, global freq change, or auto-tune toggle
            if (is_zyber && (!offsets_applied_after_init || (auto_tune_enabled != last_auto_tune) || HASHRATE_MONITOR_MODULE->chip_offsets_reapply_requested)) {
                float base_freq = GLOBAL_STATE->POWER_MANAGEMENT_MODULE.frequency_value;
                if (base_freq > 0.0f) {
                    if (!offsets_applied_after_init || HASHRATE_MONITOR_MODULE->chip_offsets_reapply_requested) {
                        for (int i = 0; i < asic_count; i++) {
                            HASHRATE_MONITOR_MODULE->chip_frequencies[i] = base_freq;
                        }
                    }
                    float min_freq = (base_freq >= ZYBER_AUTOTUNE_MIN_FREQ_MHZ) ? ZYBER_AUTOTUNE_MIN_FREQ_MHZ : base_freq;

                    // Domain-0 Voltage Protection: when Auto-Tune is ON and base_freq > 500 MHz,
                    // keep Domain 0 (chips 0..1) below base_freq (down to 500 MHz, max -25 MHz)
                    // so its series impedance stays higher and receives +30..45 mV extra headroom,
                    // compensating on Domains 1..3 (+6.25 MHz) to preserve total hashrate.
                    if (auto_tune_enabled && asic_count >= 4) {
                        bool seeded = false;
                        if (HASHRATE_MONITOR_MODULE->chip_freq_offsets[0] > 0.0f ||
                            HASHRATE_MONITOR_MODULE->chip_freq_offsets[1] > 0.0f) {
                            HASHRATE_MONITOR_MODULE->chip_freq_offsets[0] = 0.0f;
                            HASHRATE_MONITOR_MODULE->chip_freq_offsets[1] = 0.0f;
                            seeded = true;
                        }
                        if (base_freq > ZYBER_AUTOTUNE_MIN_FREQ_MHZ &&
                            HASHRATE_MONITOR_MODULE->chip_freq_offsets[0] >= -0.1f) {
                            float dom0_prot = ZYBER_AUTOTUNE_MIN_FREQ_MHZ - base_freq;
                            if (dom0_prot < -25.0f) dom0_prot = -25.0f;
                            dom0_prot = roundf(dom0_prot / ZYBER_AUTOTUNE_STEP_MHZ) * ZYBER_AUTOTUNE_STEP_MHZ;
                            if (dom0_prot < -0.1f) {
                                HASHRATE_MONITOR_MODULE->chip_freq_offsets[0] = dom0_prot;
                                HASHRATE_MONITOR_MODULE->chip_freq_offsets[1] = dom0_prot;
                                bool others_flat = true;
                                for (int i = 2; i < asic_count; i++) {
                                    if (fabsf(HASHRATE_MONITOR_MODULE->chip_freq_offsets[i]) > 0.1f) {
                                        others_flat = false;
                                        break;
                                    }
                                }
                                if (others_flat && (base_freq + ZYBER_AUTOTUNE_STEP_MHZ) <= ZYBER_AUTOTUNE_MAX_FREQ_MHZ) {
                                    for (int i = 2; i < asic_count; i++) {
                                        HASHRATE_MONITOR_MODULE->chip_freq_offsets[i] = ZYBER_AUTOTUNE_STEP_MHZ;
                                    }
                                }
                                seeded = true;
                                ESP_LOGI(TAG, "Auto-Tune: Domain-0 voltage protection active (Dom 0: %.2f MHz, Dom 1..3: %+.2f MHz)",
                                         base_freq + dom0_prot, others_flat ? ZYBER_AUTOTUNE_STEP_MHZ : 0.0f);
                            }
                        }
                        if (seeded) {
                            char buf[128] = {0};
                            size_t pos = 0;
                            for (int i = 0; i < asic_count; i++) {
                                pos += snprintf(buf + pos, sizeof(buf) - pos, "%s%.2f", i == 0 ? "" : ",", HASHRATE_MONITOR_MODULE->chip_freq_offsets[i]);
                            }
                            nvs_config_set_string(NVS_CONFIG_CHIP_FREQ_OFFSETS, buf);
                        }
                    }

                    for (int i = 0; i < asic_count; i++) {
                        float offset = auto_tune_enabled ? HASHRATE_MONITOR_MODULE->chip_freq_offsets[i] : 0.0f;
                        float target = base_freq + offset;
                        if (target < min_freq) target = min_freq;
                        if (target > ZYBER_AUTOTUNE_MAX_FREQ_MHZ) target = ZYBER_AUTOTUNE_MAX_FREQ_MHZ;
                        float cur = HASHRATE_MONITOR_MODULE->chip_frequencies[i];
                        while (fabsf(target - cur) > (ZYBER_AUTOTUNE_STEP_MHZ * 0.5f)) {
                            cur += (target > cur) ? ZYBER_AUTOTUNE_STEP_MHZ : -ZYBER_AUTOTUNE_STEP_MHZ;
                            HASHRATE_MONITOR_MODULE->chip_frequencies[i] = ASIC_set_chip_frequency(GLOBAL_STATE, i, cur);
                            vTaskDelay(pdMS_TO_TICKS(30));
                        }
                        if (fabsf(target - cur) > 0.1f) {
                            HASHRATE_MONITOR_MODULE->chip_frequencies[i] = ASIC_set_chip_frequency(GLOBAL_STATE, i, target);
                            vTaskDelay(pdMS_TO_TICKS(30));
                        }
                    }
                    offsets_applied_after_init = true;
                    last_auto_tune = auto_tune_enabled;
                    HASHRATE_MONITOR_MODULE->chip_offsets_reapply_requested = false;
                }
            }

            bool did_reg_poll = false;
            bool pwr_drop_poll = is_zyber && (zyber_grace_polls == 0) &&
                                 (zyber_peak_power > 60.0f) &&
                                 (GLOBAL_STATE->POWER_MANAGEMENT_MODULE.power < zyber_peak_power * 0.65f);
            if (!is_zyber || (zyber_reg_poll_tick % 5 == 0) || pwr_drop_poll) {
                ASIC_read_registers(GLOBAL_STATE);
                vTaskDelay(100 / portTICK_PERIOD_MS);
                did_reg_poll = true;
            }
            if (is_zyber) {
                zyber_reg_poll_tick++;
            }

            int dead_chips = 0;
            float expected_per_chip_hr = (asic_count > 0) ? (GLOBAL_STATE->POWER_MANAGEMENT_MODULE.expected_hashrate / (float)asic_count) : 0.0f;
            float dead_chip_threshold = (expected_per_chip_hr > 0.0f) ? (expected_per_chip_hr * 0.25f) : 200.0f;
            pthread_mutex_lock(&HASHRATE_MONITOR_MODULE->lock);
            float current_hashrate = sum_hashrates(HASHRATE_MONITOR_MODULE->total_measurement, asic_count);
            float error_hashrate = sum_hashrates(HASHRATE_MONITOR_MODULE->error_measurement, asic_count);
            for (int asic_nr = 0; asic_nr < asic_count; asic_nr++) {
                float chip_hr = HASHRATE_MONITOR_MODULE->total_measurement[asic_nr].hashrate;
                float chip_err = HASHRATE_MONITOR_MODULE->error_measurement[asic_nr].hashrate;
                float err_pct = (chip_hr > EPSILON) ? (chip_err / chip_hr * 100.0f) : 0.0f;
                HASHRATE_MONITOR_MODULE->chip_error_pct[asic_nr] = err_pct;
                if (did_reg_poll && chip_hr > 50.0f) {
                    chip_err_ema[asic_nr] = (chip_err_ema[asic_nr] <= EPSILON) ? err_pct : (0.25f * err_pct + 0.75f * chip_err_ema[asic_nr]);
                }
                if (chip_hr < dead_chip_threshold) {
                    dead_chips++;
                }
            }
            pthread_mutex_unlock(&HASHRATE_MONITOR_MODULE->lock);

            SYSTEM_MODULE->current_hashrate = current_hashrate;
            SYSTEM_MODULE->error_percentage = current_hashrate > 0 ? error_hashrate / current_hashrate * 100.f : 0;

            if (current_hashrate > 0.0f) update_hashrate_averages(SYSTEM_MODULE);

            // Zyber 8G automatic live ASIC recovery (ported from TCH 2.11.8):
            // Detects a 4-domain series dropout (>= 2 chips at 0 H/s, > 35% power drop,
            // or total hashrate < 50% of expected) persisting for 15s and reinitializes the chain.
            if (GLOBAL_STATE->DEVICE_CONFIG.family.id == ZYBER8G &&
                !SYSTEM_MODULE->mining_paused &&
                !SYSTEM_MODULE->overheat_mode &&
                !SYSTEM_MODULE->pools_unavailable &&
                !GLOBAL_STATE->SELF_TEST_MODULE.is_active) {
                float expected_hr = GLOBAL_STATE->POWER_MANAGEMENT_MODULE.expected_hashrate;
                float current_pwr = GLOBAL_STATE->POWER_MANAGEMENT_MODULE.power;
                if (current_pwr > zyber_peak_power) {
                    zyber_peak_power = current_pwr;
                }

                if (zyber_grace_polls > 0) {
                    zyber_grace_polls--;
                } else {
                    if (!phase_check_logged && GLOBAL_STATE->DEVICE_CONFIG.TPS546) {
                        phase_check_logged = true;
                        uint8_t phases = TPS546_get_phase_count();
                        ESP_LOGI(TAG, "TPS546 load phase diagnostic (%u phases, power=%.1fW):", phases, current_pwr);
                        TPS546_check_phase_currents(phases, 1.0f);
                    }
                    bool hr_low = (expected_hr > 0.0f) && (current_hashrate < expected_hr * 0.50f);
                    bool pwr_drop = (zyber_peak_power > 60.0f) && (current_pwr < zyber_peak_power * 0.65f);
                    bool domain_dead = (dead_chips >= 2);

                    if (hr_low || pwr_drop || domain_dead) {
                        zyber_anomaly_count++;
                        // Fast 3s trigger when BOTH >35% power drop AND >=2 dead chips confirm a hard domain POR;
                        // keep 12s debounce for single-metric soft triggers to avoid false positives.
                        int anomaly_threshold = (pwr_drop && domain_dead) ? 3 : 12;
                        if (zyber_anomaly_count >= anomaly_threshold) {
                            ESP_LOGW(TAG, "Zyber 8G ASIC anomaly detected (%.1f/%.1f GH/s, %.1f/%.1f W, %d dead chips) — triggering fast Vcore power-cycle recovery",
                                     current_hashrate, expected_hr, current_pwr, zyber_peak_power, dead_chips);

                            // Adaptive Auto-Vcore: if Auto-Tune is ON and >= 3 recoveries happen within 30 min,
                            // nudge Vcore +10 mV (capped at +30 mV above user setting and <= 1250 mV absolute).
                            uint16_t base_vcore_mv = nvs_config_get_u16(NVS_CONFIG_ASIC_VOLTAGE);
                            if (auto_tune_enabled) {
                                uint64_t now_sec = (uint64_t)(esp_timer_get_time() / 1000000ULL);
                                if (zyber_recovery_count < ZYBER_AUTOVCORE_TRIGGER_COUNT) {
                                    zyber_recovery_ts[zyber_recovery_count++] = now_sec;
                                } else {
                                    for (int r = 1; r < ZYBER_AUTOVCORE_TRIGGER_COUNT; r++) {
                                        zyber_recovery_ts[r - 1] = zyber_recovery_ts[r];
                                    }
                                    zyber_recovery_ts[ZYBER_AUTOVCORE_TRIGGER_COUNT - 1] = now_sec;
                                }
                                if (zyber_recovery_count >= ZYBER_AUTOVCORE_TRIGGER_COUNT &&
                                    (now_sec - zyber_recovery_ts[0]) <= ZYBER_AUTOVCORE_WINDOW_SEC) {
                                    float t1 = GLOBAL_STATE->POWER_MANAGEMENT_MODULE.chip_temp_avg;
                                    float t2 = GLOBAL_STATE->POWER_MANAGEMENT_MODULE.chip_temp2_avg;
                                    float vr_t = GLOBAL_STATE->POWER_MANAGEMENT_MODULE.vr_temp;
                                    int next_boost = zyber_vcore_boost_mv + ZYBER_AUTOVCORE_STEP_MV;
                                    if (next_boost <= ZYBER_AUTOVCORE_MAX_BOOST_MV &&
                                        ((int)base_vcore_mv + next_boost) <= ZYBER_AUTOVCORE_MAX_ABS_MV &&
                                        t1 < 65.0f && t2 < 65.0f && vr_t < 85.0f && zyber_peak_power < 210.0f) {
                                        zyber_vcore_boost_mv = next_boost;
                                        zyber_recovery_count = 0;
                                        ESP_LOGI(TAG, "Auto-Vcore: %d recoveries in %llu s -> boosting Vcore +%d mV (effective %u mV)",
                                                 ZYBER_AUTOVCORE_TRIGGER_COUNT,
                                                 (unsigned long long)(now_sec - zyber_recovery_ts[0]),
                                                 zyber_vcore_boost_mv,
                                                 (unsigned)(base_vcore_mv + zyber_vcore_boost_mv));
                                    }
                                }
                            }
                            uint16_t effective_vcore_mv = (uint16_t)((int)base_vcore_mv + (auto_tune_enabled ? zyber_vcore_boost_mv : 0));

                            GLOBAL_STATE->ASIC_initalized = false;
                            VCORE_set_voltage(GLOBAL_STATE, 0.0f);
                            asic_hold_reset_low();
                            vTaskDelay(pdMS_TO_TICKS(800));
                            uart_flush(UART_NUM_1);
                            vTaskDelay(pdMS_TO_TICKS(50));
                            VCORE_set_voltage(GLOBAL_STATE, (float)effective_vcore_mv / 1000.0f);
                            vTaskDelay(pdMS_TO_TICKS(350));
                            if (GLOBAL_STATE->DEVICE_CONFIG.TPS546) {
                                TPS546_clear_faults();
                            }
                            SYSTEM_MODULE->power_fault = 0;
                            POWER_MANAGEMENT_init_frequency(GLOBAL_STATE);
                            hashrate_monitor_reset_measurements(GLOBAL_STATE);
                            asic_initialize(GLOBAL_STATE, ASIC_INIT_RECOVERY, 500);

                            zyber_anomaly_count = 0;
                            zyber_grace_polls = 30;
                            zyber_reg_poll_tick = 0;
                            zyber_autotune_warmup = ZYBER_AUTOTUNE_WARMUP_SEC;
                            zyber_autotune_tick = 0;
                            zyber_peak_power = 0.0f;
                            offsets_applied_after_init = false;
                            memset(chip_err_ema, 0, asic_count * sizeof(float));
                            taskWakeTime = xTaskGetTickCount();
                        }
                    } else {
                        zyber_anomaly_count = 0;

                        // Periodic Domain-Balanced Auto-Tune (4 series voltage domains: [0,1], [2,3], [4,5], [6,7]):
                        // Lowering a high-error domain raises its series impedance and pulls voltage into it;
                        // raising a low-error domain lowers its impedance and transfers excess voltage away,
                        // keeping total hashrate constant and staying >= 500 MHz (postdiv1=4 locked).
                        if (auto_tune_enabled && (asic_count >= 2) && (asic_count % 2 == 0)) {
                            if (zyber_autotune_warmup > 0) {
                                zyber_autotune_warmup--;
                            } else if (++zyber_autotune_tick >= ZYBER_AUTOTUNE_INTERVAL_SEC) {
                                zyber_autotune_tick = 0;
                                float t1 = GLOBAL_STATE->POWER_MANAGEMENT_MODULE.chip_temp_avg;
                                float t2 = GLOBAL_STATE->POWER_MANAGEMENT_MODULE.chip_temp2_avg;
                                float vr_t = GLOBAL_STATE->POWER_MANAGEMENT_MODULE.vr_temp;
                                float base_freq = GLOBAL_STATE->POWER_MANAGEMENT_MODULE.frequency_value;
                                if (t1 < 65.0f && t2 < 65.0f && vr_t < 85.0f && current_pwr < 210.0f && base_freq > 0.0f) {
                                    float min_freq = (base_freq >= ZYBER_AUTOTUNE_MIN_FREQ_MHZ) ? ZYBER_AUTOTUNE_MIN_FREQ_MHZ : base_freq;
                                    int num_domains = asic_count / 2;
                                    bool all_alive = true;
                                    for (int i = 0; i < asic_count; i++) {
                                        if (HASHRATE_MONITOR_MODULE->total_measurement[i].hashrate <= 50.0f) {
                                            all_alive = false;
                                            break;
                                        }
                                    }
                                    if (all_alive) {
                                        float sum_offsets = 0.0f;
                                        int worst_dom = -1;
                                        float worst_err = -1.0f;
                                        int best_dom = -1;
                                        float best_err = 999.0f;

                                        for (int d = 0; d < num_domains; d++) {
                                            int c0 = d * 2;
                                            int c1 = c0 + 1;
                                            float dom_err = 0.5f * (chip_err_ema[c0] + chip_err_ema[c1]);
                                            float off = HASHRATE_MONITOR_MODULE->chip_freq_offsets[c0];
                                            sum_offsets += off * 2.0f;

                                            if (dom_err > worst_err &&
                                                (base_freq + off - ZYBER_AUTOTUNE_STEP_MHZ) >= (min_freq - 0.1f) &&
                                                (off - ZYBER_AUTOTUNE_STEP_MHZ) >= (-ZYBER_AUTOTUNE_MAX_OFFSET_MHZ - 0.1f)) {
                                                worst_err = dom_err;
                                                worst_dom = d;
                                            }
                                            if (d > 0 && dom_err < best_err &&
                                                (base_freq + off + ZYBER_AUTOTUNE_STEP_MHZ) <= (ZYBER_AUTOTUNE_MAX_FREQ_MHZ + 0.1f) &&
                                                (off + ZYBER_AUTOTUNE_STEP_MHZ) <= (ZYBER_AUTOTUNE_MAX_OFFSET_MHZ + 0.1f)) {
                                                best_err = dom_err;
                                                best_dom = d;
                                            }
                                        }

                                        int lower_dom = -1;
                                        int raise_dom = -1;
                                        if (worst_dom >= 0 && best_dom >= 0 && worst_dom != best_dom &&
                                            worst_err > ZYBER_AUTOTUNE_ERR_HIGH_PCT &&
                                            best_err < ZYBER_AUTOTUNE_ERR_LOW_PCT &&
                                            (worst_err - best_err) >= ZYBER_AUTOTUNE_ERR_DELTA_PCT) {
                                            // Zero-sum voltage transfer: shift voltage from best_dom to worst_dom
                                            lower_dom = worst_dom;
                                            raise_dom = best_dom;
                                        } else if (worst_dom >= 0 && worst_err > ZYBER_AUTOTUNE_ERR_CRIT_PCT) {
                                            // Pure safety throttle when a domain is high-error and no domain can boost
                                            lower_dom = worst_dom;
                                        } else if (sum_offsets < -0.1f && best_dom >= 0 &&
                                                   best_err < ZYBER_AUTOTUNE_ERR_LOW_PCT &&
                                                   (worst_dom < 0 || worst_err <= ZYBER_AUTOTUNE_ERR_HIGH_PCT)) {
                                            // Recover hashrate toward sum_offsets == 0 when all domains are healthy
                                            raise_dom = best_dom;
                                        }

                                        bool offsets_changed = false;
                                        if (lower_dom >= 0) {
                                            int c0 = lower_dom * 2;
                                            float new_off = HASHRATE_MONITOR_MODULE->chip_freq_offsets[c0] - ZYBER_AUTOTUNE_STEP_MHZ;
                                            float target = base_freq + new_off;
                                            if (target < min_freq) target = min_freq;
                                            for (int k = 0; k < 2; k++) {
                                                HASHRATE_MONITOR_MODULE->chip_freq_offsets[c0 + k] = new_off;
                                                HASHRATE_MONITOR_MODULE->chip_frequencies[c0 + k] = ASIC_set_chip_frequency(GLOBAL_STATE, c0 + k, target);
                                                vTaskDelay(pdMS_TO_TICKS(50));
                                            }
                                            ESP_LOGI(TAG, "Auto-Tune: Domain %d (err=%.2f%%) -> %.2f MHz (offset %+.2f MHz)",
                                                     lower_dom, worst_err, target, new_off);
                                            offsets_changed = true;
                                        }
                                        if (raise_dom >= 0) {
                                            int c0 = raise_dom * 2;
                                            float new_off = HASHRATE_MONITOR_MODULE->chip_freq_offsets[c0] + ZYBER_AUTOTUNE_STEP_MHZ;
                                            float target = base_freq + new_off;
                                            if (target > ZYBER_AUTOTUNE_MAX_FREQ_MHZ) target = ZYBER_AUTOTUNE_MAX_FREQ_MHZ;
                                            for (int k = 0; k < 2; k++) {
                                                HASHRATE_MONITOR_MODULE->chip_freq_offsets[c0 + k] = new_off;
                                                HASHRATE_MONITOR_MODULE->chip_frequencies[c0 + k] = ASIC_set_chip_frequency(GLOBAL_STATE, c0 + k, target);
                                                vTaskDelay(pdMS_TO_TICKS(50));
                                            }
                                            ESP_LOGI(TAG, "Auto-Tune: Domain %d (err=%.2f%%) -> %.2f MHz (offset %+.2f MHz)",
                                                     raise_dom, best_err, target, new_off);
                                            offsets_changed = true;
                                        }

                                        if (offsets_changed) {
                                            char buf[128] = {0};
                                            size_t pos = 0;
                                            for (int i = 0; i < asic_count; i++) {
                                                pos += snprintf(buf + pos, sizeof(buf) - pos, "%s%.2f", i == 0 ? "" : ",", HASHRATE_MONITOR_MODULE->chip_freq_offsets[i]);
                                            }
                                            nvs_config_set_string(NVS_CONFIG_CHIP_FREQ_OFFSETS, buf);
                                        }
                                    }
                                }
                            }
                        }
                    }
                }
            }
        } else {
            SYSTEM_MODULE->current_hashrate = 0;
        }

        SYSTEM_noinit_update(SYSTEM_MODULE);

        vTaskDelayUntil(&taskWakeTime, POLL_RATE / portTICK_PERIOD_MS);
    }
}

void hashrate_monitor_register_read(void *pvParameters, register_type_t register_type, uint8_t asic_nr, uint32_t value, uint64_t timestamp_us)
{
    GlobalState * GLOBAL_STATE = (GlobalState *)pvParameters;
    HashrateMonitorModule * HASHRATE_MONITOR_MODULE = &GLOBAL_STATE->HASHRATE_MONITOR_MODULE;

    int asic_count = GLOBAL_STATE->DEVICE_CONFIG.family.asic_count;

    if (asic_nr >= asic_count) {
        ESP_LOGE(TAG, "Asic nr out of bounds [%d]", asic_nr);
        return;
    }

    float max_valid_chip_ghs = 0.0f;
    if (GLOBAL_STATE->DEVICE_CONFIG.family.id == ZYBER8G && asic_count > 0) {
        float expected_per_chip = GLOBAL_STATE->POWER_MANAGEMENT_MODULE.expected_hashrate / (float)asic_count;
        max_valid_chip_ghs = (expected_per_chip > 0.0f) ? (expected_per_chip * 2.0f) : 2500.0f;
    }

    pthread_mutex_lock(&HASHRATE_MONITOR_MODULE->lock);

    switch(register_type) {
        case REGISTER_HASHRATE:
            update_hashrate(&HASHRATE_MONITOR_MODULE->total_measurement[asic_nr], value);
            update_hashrate(&HASHRATE_MONITOR_MODULE->domain_measurements[asic_nr][0], value);
            break;
        case REGISTER_TOTAL_COUNT:
            update_hash_counter_clamped(&HASHRATE_MONITOR_MODULE->total_measurement[asic_nr], value, timestamp_us, max_valid_chip_ghs);
            break;
        case REGISTER_DOMAIN_0_COUNT:
            update_hash_counter_clamped(&HASHRATE_MONITOR_MODULE->domain_measurements[asic_nr][0], value, timestamp_us, max_valid_chip_ghs);
            break;
        case REGISTER_DOMAIN_1_COUNT:
            update_hash_counter_clamped(&HASHRATE_MONITOR_MODULE->domain_measurements[asic_nr][1], value, timestamp_us, max_valid_chip_ghs);
            break;
        case REGISTER_DOMAIN_2_COUNT:
            update_hash_counter_clamped(&HASHRATE_MONITOR_MODULE->domain_measurements[asic_nr][2], value, timestamp_us, max_valid_chip_ghs);
            break;
        case REGISTER_DOMAIN_3_COUNT:
            update_hash_counter_clamped(&HASHRATE_MONITOR_MODULE->domain_measurements[asic_nr][3], value, timestamp_us, max_valid_chip_ghs);
            break;
        case REGISTER_ERROR_COUNT:
            update_hash_counter_clamped(&HASHRATE_MONITOR_MODULE->error_measurement[asic_nr], value, timestamp_us, max_valid_chip_ghs);
            break;
        case REGISTER_PLL_PARAM:
            ESP_LOGD(TAG, "PLL param read asic %d: 0x%08" PRIX32, asic_nr, value);
            break;
        case REGISTER_INVALID:
            ESP_LOGE(TAG, "Invalid register type");
            break;
    }

    pthread_mutex_unlock(&HASHRATE_MONITOR_MODULE->lock);
}

void hashrate_monitor_request_reset_chip_offsets(void *pvParameters)
{
    GlobalState * GLOBAL_STATE = (GlobalState *)pvParameters;
    if (GLOBAL_STATE) {
        GLOBAL_STATE->HASHRATE_MONITOR_MODULE.chip_offsets_reset_requested = true;
    }
}

void hashrate_monitor_request_reapply_chip_offsets(void *pvParameters)
{
    GlobalState * GLOBAL_STATE = (GlobalState *)pvParameters;
    if (GLOBAL_STATE) {
        GLOBAL_STATE->HASHRATE_MONITOR_MODULE.chip_offsets_reapply_requested = true;
    }
}

/*
    // From NerdAxe codebase, temparature conversion?
    if (asic_result.data & 0x80000000) {
        float ftemp = (float) (asic_result.data & 0x0000ffff) * 0.171342f - 299.5144f;
        ESP_LOGI(TAG, "asic %d temp: %.3f", (int) asic_result.asic_nr, ftemp);
        board->setChipTemp(asic_result.asic_nr, ftemp);
    }
    break;
*/
