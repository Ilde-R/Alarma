#ifndef SENSOR_H
#define SENSOR_H

#include <stdbool.h>
#include "esp_err.h"

#define SENSOR_OUTPUT_PIN   5

// Sensor XGZP6847A 0-40 kPa (0.5V-4.5V a 5V) con divisor resistivo 10k/22k (factor 22/32 = 0.6875)
#define SENSOR_OFFSET_MV 343.75f
#define SENSOR_FULL_SCALE_MV 3093.75f
#define SENSOR_MAX_KPA 40.0f

#define KPA_TO_PSI 0.145038f
#define SENSOR_DEFAULT_SCALE 1.0f
#define SENSOR_MAX_PSI 5.80f

#define SENSOR_MIN_THRESHOLD_PSI 0.1f
#define SENSOR_MAX_THRESHOLD_PSI SENSOR_MAX_PSI
#define SENSOR_MIN_SCALE 0.05f
#define SENSOR_MAX_SCALE 10.0f

#define SENSOR_DEFAULT_UMBRAL 1.20f
#define SUSPICIOUS_JUMP_PSI   4.00f
#define REQUIRED_CONFIRMATIONS 2

esp_err_t sensor_init(void);
esp_err_t sensor_start(void);
esp_err_t sensor_stop(void);
esp_err_t sensor_deinit(void);

float sensor_get_pressure(void);
float sensor_get_threshold(void);

bool sensor_set_threshold(float psi);

bool sensor_get_alert(void);

bool sensor_set_scale(float scale);

#endif 