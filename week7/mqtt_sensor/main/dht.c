#include "dht.h"

#include <string.h>

#include "driver/gpio.h"        // gpio_set_direction, gpio_set_level
#include "driver/rmt_rx.h"      // rmt_new_rx_channel, rmt_receive, rmt_enable, callbacks, rmt_symbol_word_t
#include "esp_check.h"          // ESP_RETURN_ON_ERROR
#include "esp_log.h"            // ESP_LOGW
#include "esp_rom_sys.h"        // esp_rom_delay_us (busy-wait in microseconds)
#include "esp_timer.h"          // esp_timer_get_time (int64_t microseconds since boot)
#include "freertos/FreeRTOS.h"  // must come before task.h
#include "freertos/task.h"      // TaskHandle_t, vTaskNotifyGiveFromISR, ulTaskNotifyTake, pdMS_TO_TICKS

static const char *TAG = "dht";

#define DHT_RMT_RES_HZ        1000000    // 1 MHz  -> 1 tick = 1 microsecond
#define DHT_RX_SYMBOLS        64         // buffer length in symbols (ESP32 RMT block = 64)
#define DHT_START_LOW_US      1000       // start signal: manual says >= 800 us
#define DHT_MIN_PERIOD_US     2000000LL  // sensor minimum sampling period: 2 s
#define DHT_WAIT_MS           50         // longest wait for a capture to finish
#define DHT_BIT_THRESHOLD_US  50         // high time above this = '1'

static rmt_channel_handle_t s_rx_chan = NULL;     // handle returned by rmt_new_rx_channel
static gpio_num_t           s_pin;
static TaskHandle_t         s_waiting_task = NULL; // task to wake when the capture is done
static volatile size_t      s_num_symbols = 0;     // written in the ISR, read in the task
static rmt_symbol_word_t    s_symbols[DHT_RX_SYMBOLS];
static int64_t              s_last_access_us = 0;  // for the 2 s rule

/* Runs in an INTERRUPT when the RMT finished a capture. Keep it tiny. */
static bool dht_on_recv_done(rmt_channel_handle_t chan,
                             const rmt_rx_done_event_data_t *edata,
                             void *user_ctx)
{
    BaseType_t high_task_woken = pdFALSE;
    s_num_symbols = edata->num_symbols;                       // the symbols are already in s_symbols
    vTaskNotifyGiveFromISR(s_waiting_task, &high_task_woken); // wake dht_read()
    return high_task_woken == pdTRUE;                         // true = switch to the woken task right away
}

esp_err_t dht_init(gpio_num_t pin)
{
    s_pin = pin;

    rmt_rx_channel_config_t rx_cfg = {
        .gpio_num          = pin,
        .clk_src           = RMT_CLK_SRC_DEFAULT,
        .resolution_hz     = DHT_RMT_RES_HZ,
        .mem_block_symbols = 64,              // ESP32: 64. (ESP32-S3: 48)
        
    };
    ESP_RETURN_ON_ERROR(rmt_new_rx_channel(&rx_cfg, &s_rx_chan), TAG, "rx channel");

    rmt_rx_event_callbacks_t cbs = { .on_recv_done = dht_on_recv_done };
    ESP_RETURN_ON_ERROR(rmt_rx_register_event_callbacks(s_rx_chan, &cbs, NULL), TAG, "callbacks");
    ESP_RETURN_ON_ERROR(rmt_enable(s_rx_chan), TAG, "enable");

    // Open-drain: we can only pull the line LOW; the external pull-up makes it HIGH.
    ESP_RETURN_ON_ERROR(gpio_set_direction(pin, GPIO_MODE_INPUT_OUTPUT_OD), TAG, "gpio mode");
    gpio_set_level(pin, 1);                   // 1 = released (line idles high through the pull-up)

    s_last_access_us = esp_timer_get_time();  // the sensor also needs ~2 s after power-up
    return ESP_OK;
}

/* Arm the recorder, send the start pulse, wait until the recording is finished. */
static esp_err_t dht_capture(void)
{
    rmt_receive_config_t rcv_cfg = {
        .signal_range_min_ns = 1000,          // pulses shorter than 1 us are noise
        .signal_range_max_ns = 3000000,       // 3 ms with no edge = frame over (must be > our 1 ms start pulse)
    };

    s_waiting_task = xTaskGetCurrentTaskHandle();
    s_num_symbols  = 0;
    ulTaskNotifyTake(pdTRUE, 0);              // clear any stale notification

    // 1) arm first, so the first edge is not missed
    ESP_RETURN_ON_ERROR(rmt_receive(s_rx_chan, s_symbols, sizeof(s_symbols), &rcv_cfg), TAG, "arm");

    // 2) start signal: pull low, hold, release
    gpio_set_level(s_pin, 0);
    esp_rom_delay_us(DHT_START_LOW_US);
    gpio_set_level(s_pin, 1);

    // 3) sleep until the ISR callback notifies us (or give up)
    if (ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(DHT_WAIT_MS)) == 0) {
        rmt_disable(s_rx_chan);               // reset the channel so the next rmt_receive() is accepted
        rmt_enable(s_rx_chan);
        return ESP_ERR_TIMEOUT;
    }
    return ESP_OK;
}

/* Find the sensor response, then turn the next 40 symbols into 5 bytes. */
static esp_err_t symbols_to_bytes(const rmt_symbol_word_t *sym, size_t n, uint8_t out[5])
{
    size_t i = 0;
    for (; i < n; i++) {                      // response = ~80 us low, then ~80 us high
        if (sym[i].level0 == 0 && sym[i].duration0 > 60 && sym[i].duration0 < 100 &&
            sym[i].level1 == 1 && sym[i].duration1 > 60 && sym[i].duration1 < 100) {
            break;
        }
    }
    if (i == n)           return ESP_ERR_NOT_FOUND;     // no response seen
    if (n - (i + 1) < 40) return ESP_ERR_INVALID_SIZE;  // fewer than 40 bits after it

    memset(out, 0, 5);
    for (int bit = 0; bit < 40; bit++) {
        const rmt_symbol_word_t *s = &sym[i + 1 + bit];
        if (s->duration1 < 15 || s->duration1 > 90) {
            return ESP_ERR_INVALID_RESPONSE;            // pulse shape is not a bit at all
        }
        uint8_t is_one = (s->duration1 > DHT_BIT_THRESHOLD_US) ? 1 : 0;
        out[bit / 8] = (uint8_t)((out[bit / 8] << 1) | is_one);  // MSB first
    }
    return ESP_OK;
}

esp_err_t dht_bytes_to_reading(const uint8_t b[5], dht_reading_t *out)
{
    uint8_t sum = (uint8_t)(b[0] + b[1] + b[2] + b[3]);   // uint8_t keeps only the low byte
    if (sum != b[4]) return ESP_ERR_INVALID_CRC;

    uint16_t hum_raw = (uint16_t)((b[0] << 8) | b[1]);
    uint16_t tmp_raw = (uint16_t)((b[2] << 8) | b[3]);

    float h = hum_raw / 10.0f;
    float t = (tmp_raw & 0x7FFF) / 10.0f;                 // magnitude
    if (tmp_raw & 0x8000) t = -t;                         // sign flag

    if (h > 100.0f || t < -40.0f || t > 80.0f) return ESP_ERR_INVALID_RESPONSE;  // plausible range

    out->humidity_pct  = h;
    out->temperature_c = t;
    return ESP_OK;
}

esp_err_t dht_read(dht_reading_t *out)
{
    if (out == NULL) return ESP_ERR_INVALID_ARG;
    if (esp_timer_get_time() - s_last_access_us < DHT_MIN_PERIOD_US) {
        return ESP_ERR_INVALID_STATE;                     // asked too soon: refuse, do not lie
    }

    esp_err_t err = ESP_FAIL;
    for (int attempt = 0; attempt < 2; attempt++) {
        err = dht_capture();
        s_last_access_us = esp_timer_get_time();
        if (err == ESP_OK) {
            uint8_t frame[5];
            err = symbols_to_bytes(s_symbols, s_num_symbols, frame);
            if (err == ESP_OK) {
                err = dht_bytes_to_reading(frame, out);
            }
        }
        if (err == ESP_OK) break;

        ESP_LOGW(TAG, "attempt %d failed: %s (symbols=%zu)", attempt + 1, esp_err_to_name(err), s_num_symbols);
        if (attempt == 0) vTaskDelay(pdMS_TO_TICKS(2100)); // respect the 2 s rule before retrying
    }
    return err;
}
