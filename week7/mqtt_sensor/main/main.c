#include <stdio.h>
#include <string.h>

#include "esp_event.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "mqtt_client.h"        // esp-mqtt (managed component "mqtt")
#include "nvs_flash.h"

#include "esp_err.h"
#include "esp_netif.h"
#include "esp_wifi.h"
#include "dht.h"

#define RETRY_BASE_MS   1000        // first wait: 1 second
#define RETRY_MAX_MS   16000        // cap

#define TOPIC_TEMP    "home/lab/sensor01/temp"
#define TOPIC_STATUS  "home/lab/sensor01/status"
#define PAYLOAD_MAX   96
#define PERIOD_MS     10000

static int volatile s_delay_ms = RETRY_BASE_MS;   // current wait; static = remembered between events
static const char *TAG_wifi = "wifi_sta";
static const char *TAG = "week7";

static void mqtt_app_start(void);



/* wifi week6 start */

static void wifi_try_connect(void)
{
    esp_err_t err = esp_wifi_connect();
    if (err != ESP_OK) {
        // documented failures: WiFi not initialised / not started, invalid SSID, internal error.
        // Log it and carry on; never abort here
        ESP_LOGW(TAG_wifi, "esp_wifi_connect() returned %s", esp_err_to_name(err));
    }
}

// new task for retrying wifi connection without blocking the default event loop
static void wifi_retry_task(void *arg)
{
    vTaskDelay(pdMS_TO_TICKS(s_delay_ms));
    wifi_try_connect();
    vTaskDelete(NULL);           /* the task deletes itself */
}

static void wifi_event_handler(void *arg, esp_event_base_t event_base,
                               int32_t event_id, void *event_data)
{
    if (event_base == WIFI_EVENT && event_id == WIFI_EVENT_STA_START) {
        ESP_LOGI(TAG_wifi, "STA_START: driver up, requesting connect");
        wifi_try_connect();

    } else if (event_base == WIFI_EVENT && event_id == WIFI_EVENT_STA_CONNECTED) {
        ESP_LOGI(TAG_wifi, "STA_CONNECTED: associated, no IP yet");

    } else if (event_base == WIFI_EVENT && event_id == WIFI_EVENT_STA_DISCONNECTED) {
        wifi_event_sta_disconnected_t *d = (wifi_event_sta_disconnected_t *) event_data;
        ESP_LOGW(TAG_wifi, "STA_DISCONNECTED reason=%d, retry in %d ms", d->reason, s_delay_ms);

        xTaskCreate(wifi_retry_task, "wifi_retry", 2048, NULL, 5, NULL);
        s_delay_ms *= 2;                            // backoff, capped
        if (s_delay_ms > RETRY_MAX_MS) s_delay_ms = RETRY_MAX_MS;

        // vTaskDelay(pdMS_TO_TICKS(s_delay_ms));      // wait, then try again
        // wifi_try_connect();

        // if (s_delay_ms > RETRY_MAX_MS) {
        //     s_delay_ms = RETRY_MAX_MS;
        // }

    } else if (event_base == IP_EVENT && event_id == IP_EVENT_STA_GOT_IP) {
        ip_event_got_ip_t *e = (ip_event_got_ip_t *) event_data;
        mqtt_app_start();
        ESP_LOGI(TAG_wifi, "got ip: " IPSTR, IP2STR(&e->ip_info.ip));
        s_delay_ms = RETRY_BASE_MS;                 // success: reset the policy
    }
}
/* wifi week6 end */

static volatile esp_mqtt_client_handle_t s_client = NULL;   // handle returned by esp_mqtt_client_init

/* ---- from L5 ---- */
static int build_payload(char *buf, size_t buf_size, const dht_reading_t *r)
{
    int n = snprintf(buf, buf_size,
                     "{\"id\":\"%s\",\"ts\":%lld,\"t\":%.1f,\"h\":%.1f}",
                     CONFIG_DEVICE_ID,
                     (long long)(esp_timer_get_time() / 1000),
                     r->temperature_c, r->humidity_pct);
    if (n < 0 || (size_t)n >= buf_size) return -1;
    return n;
}

/* Called by esp-mqtt for every event. Keep it short, never block. */
static void mqtt_event_handler(void *handler_args, esp_event_base_t base,
                               int32_t event_id, void *event_data)
{
    esp_mqtt_event_handle_t event = (esp_mqtt_event_handle_t)event_data;

    switch ((esp_mqtt_event_id_t)event_id) {
    case MQTT_EVENT_CONNECTED:
        ESP_LOGI(TAG, "MQTT connected");
        // status is STATE: retained, QoS 1. Published on EVERY (re)connect.
        esp_mqtt_client_publish(s_client, TOPIC_STATUS, "online", 0, 1, 1);
        break;
    case MQTT_EVENT_PUBLISHED:                       // the broker acknowledged msg_id (QoS 1)
        ESP_LOGI(TAG, "PUBLISHED ack, msg_id=%d", event->msg_id);
        break;
    case MQTT_EVENT_DISCONNECTED:
        ESP_LOGW(TAG, "MQTT disconnected (the client will reconnect by itself)");
        break;
    case MQTT_EVENT_ERROR:
        ESP_LOGW(TAG, "MQTT error, type=%d", event->error_handle->error_type);
        break;
    default:
        break;
    }
}

/* Start once; call it when the board has an IP (see the note below the code). */
static void mqtt_app_start(void)
{
    if (s_client != NULL) return;                    // already started: esp-mqtt reconnects on its own

    const esp_mqtt_client_config_t cfg = {
        .broker.address.uri    = CONFIG_BROKER_URI,
        .credentials.client_id = CONFIG_DEVICE_ID,
        .session.keepalive     = 30,
        .session.last_will = {
            .topic = TOPIC_STATUS, .msg = "offline",
            .msg_len = sizeof("offline") - 1, .qos = 1, .retain = 1,
        },
    };
    s_client = esp_mqtt_client_init(&cfg);
    ESP_ERROR_CHECK(s_client ? ESP_OK : ESP_FAIL);   // setup failure: abort is right
    ESP_ERROR_CHECK(esp_mqtt_client_register_event(s_client, ESP_EVENT_ANY_ID, mqtt_event_handler, NULL));
    ESP_ERROR_CHECK(esp_mqtt_client_start(s_client));
}

static void sensor_loop(void)
{
    TickType_t last_wake = xTaskGetTickCount();
    for (;;) {
        dht_reading_t r;
        esp_err_t err = dht_read(&r);
        if (err != ESP_OK) {
            ESP_LOGW(TAG, "sensor read failed: %s", esp_err_to_name(err));
        } else if (s_client == NULL) {
            ESP_LOGW(TAG, "MQTT not started yet, reading dropped");
        } else {
            char buf[PAYLOAD_MAX];
            int n = build_payload(buf, sizeof(buf), &r);
            if (n < 0) {
                ESP_LOGE(TAG, "payload truncated, not publishing");
            } else {
                int msg_id = esp_mqtt_client_publish(s_client, TOPIC_TEMP, buf, n, 1, 0);  // QoS 1, retain 0
                if (msg_id < 0) ESP_LOGW(TAG, "publish failed (%d); next cycle will try again", msg_id);
                else            ESP_LOGI(TAG, "published msg_id=%d: %s", msg_id, buf);
            }
        }
        vTaskDelayUntil(&last_wake, pdMS_TO_TICKS(PERIOD_MS));   // steady 10 s cadence
    }
}

void app_main(void)
{
    /* ---- WEEK 6: nvs_flash_init(), esp_netif_init(), event loop, wifi_init_sta() ---- */
    /* In your IP_EVENT_STA_GOT_IP handler, call mqtt_app_start(). */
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
            .ssid     = CONFIG_WIFI_SSID,
            .password = CONFIG_WIFI_PASSWORD,
            .threshold.authmode = WIFI_AUTH_WPA2_PSK,   // weakest security mode accepted
        },
    };
    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_STA, &wifi_config));

    /* 10. start: returns at once; everything else is events */
    ESP_ERROR_CHECK(esp_wifi_start());
    ESP_LOGI(TAG, "init done, app_main returns; events take over");




    ESP_ERROR_CHECK(dht_init((gpio_num_t)CONFIG_DHT_GPIO));
    vTaskDelay(pdMS_TO_TICKS(2100));                 // sensor warm-up + dht.c 2 s guard
    sensor_loop();
}