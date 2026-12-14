#pragma once

#include <stdint.h>
#include "esp_err.h"        // esp_err_t, ESP_OK, ESP_ERR_*
#include "driver/gpio.h"    // gpio_num_t

/** One decoded sample. */
typedef struct {
    float temperature_c;    // degrees Celsius, one decimal of real resolution
    float humidity_pct;     // relative humidity in %
} dht_reading_t;

/** Create the RMT channel and prepare the pin. Call once. */
esp_err_t dht_init(gpio_num_t pin);

/** Read the sensor. Never returns a magic value: check the esp_err_t. */
esp_err_t dht_read(dht_reading_t *out);

/** Decode 5 raw bytes (hum hi, hum lo, temp hi, temp lo, parity). Exposed for testing. */
esp_err_t dht_bytes_to_reading(const uint8_t frame[5], dht_reading_t *out);
