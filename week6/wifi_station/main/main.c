#include <string.h>
#include "esp_log.h"
#include "esp_err.h"
#include "esp_event.h"
#include "esp_netif.h"
#include "esp_wifi.h"
#include "nvs_flash.h"
#include "freertos/FreeRTOS.h"      // needed before task.h
#include "freertos/task.h"          // vTaskDelay, pdMS_TO_TICKS

#define RETRY_BASE_MS   1000        // first wait: 1 second
#define RETRY_MAX_MS   16000        // cap

static int s_delay_ms = RETRY_BASE_MS;   // current wait; static = remembered between events

static const char *TAG = "wifi_sta";

static void wifi_try_connect(void)
{
    esp_err_t err = esp_wifi_connect();
    if (err != ESP_OK) {
        // documented failures: WiFi not initialised / not started, invalid SSID, internal error.
        // Log it and carry on; never abort here
        ESP_LOGW(TAG, "esp_wifi_connect() returned %s", esp_err_to_name(err));
    }
}


static void wifi_event_handler(void *arg, esp_event_base_t event_base,
                               int32_t event_id, void *event_data)
{
    if (event_base == WIFI_EVENT && event_id == WIFI_EVENT_STA_START) {
        ESP_LOGI(TAG, "STA_START: driver up, requesting connect");
        wifi_try_connect();

    } else if (event_base == WIFI_EVENT && event_id == WIFI_EVENT_STA_CONNECTED) {
        ESP_LOGI(TAG, "STA_CONNECTED: associated, no IP yet");

    } else if (event_base == WIFI_EVENT && event_id == WIFI_EVENT_STA_DISCONNECTED) {
        wifi_event_sta_disconnected_t *d = (wifi_event_sta_disconnected_t *) event_data;
        ESP_LOGW(TAG, "STA_DISCONNECTED reason=%d, retry in %d ms", d->reason, s_delay_ms);

        vTaskDelay(pdMS_TO_TICKS(s_delay_ms));      // wait, then try again
        wifi_try_connect();

        s_delay_ms *= 2;                            // backoff, capped
        if (s_delay_ms > RETRY_MAX_MS) {
            s_delay_ms = RETRY_MAX_MS;
        }

    } else if (event_base == IP_EVENT && event_id == IP_EVENT_STA_GOT_IP) {
        ip_event_got_ip_t *e = (ip_event_got_ip_t *) event_data;
        ESP_LOGI(TAG, "got ip: " IPSTR, IP2STR(&e->ip_info.ip));
        s_delay_ms = RETRY_BASE_MS;                 // success: reset the policy
    }
}


void app_main(void)
{
    /* 1. storage for the driver */
    esp_err_t ret = nvs_flash_init();
    if (ret == ESP_ERR_NVS_NO_FREE_PAGES || ret == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        ret = nvs_flash_init();
    }
    ESP_ERROR_CHECK(ret);

    /* 2-4. TCP/IP stack, event loop, station interface */
    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());
    esp_netif_create_default_wifi_sta();            // returns a pointer: no ESP_ERROR_CHECK

    /* 5. driver */
    wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&cfg));

    /* 6-7. handlers, BEFORE start */
    esp_event_handler_instance_t inst_wifi, inst_ip;
    ESP_ERROR_CHECK(esp_event_handler_instance_register(
        WIFI_EVENT, ESP_EVENT_ANY_ID, &wifi_event_handler, NULL, &inst_wifi));
    ESP_ERROR_CHECK(esp_event_handler_instance_register(
        IP_EVENT, IP_EVENT_STA_GOT_IP, &wifi_event_handler, NULL, &inst_ip));

    /* 8-9. role and credentials (from menuconfig, never literals) */
    wifi_config_t wifi_config = {
        .sta = {
            .ssid     = CONFIG_APP_WIFI_SSID,
            .password = CONFIG_APP_WIFI_PASSWORD,
            .threshold.authmode = WIFI_AUTH_WPA2_PSK,   // weakest security mode accepted
        },
    };
    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_STA, &wifi_config));

    /* 10. start: returns at once; everything else is events */
    ESP_ERROR_CHECK(esp_wifi_start());
    ESP_LOGI(TAG, "init done, app_main returns; events take over");
}
