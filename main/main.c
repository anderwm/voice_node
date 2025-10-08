#include <string.h>
#include <math.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/event_groups.h"
#include "esp_log.h"
#include "esp_system.h"
#include "nvs_flash.h"
#include "esp_wifi.h"
#include "esp_event.h"
#include "esp_netif.h"
#include "mqtt_client.h"
#include "esp_websocket_client.h"
#include "driver/i2s_pdm.h"
#include "esp_timer.h"

// ---------------- Configuration ----------------
#define WIFI_SSID        CONFIG_VOICE_WIFI_SSID
#define WIFI_PASS        CONFIG_VOICE_WIFI_PASS
#define MQTT_URI         CONFIG_VOICE_MQTT_URI
#define WS_URL           CONFIG_VOICE_WS_URL
#define ROOM_LABEL       CONFIG_VOICE_ROOM
#define SAMPLE_RATE      16000
#define ENERGY_THRESH    500

#define MIC_CLK_GPIO     GPIO_NUM_42
#define MIC_DATA_GPIO    GPIO_NUM_41
#define FRAME_SAMPLES    1600
#define FRAME_BYTES      (FRAME_SAMPLES * sizeof(int16_t))

static const char *TAG = "voice_node";

static esp_mqtt_client_handle_t mqtt = NULL;
static esp_websocket_client_handle_t ws = NULL;
static EventGroupHandle_t wifi_event_group;
const int WIFI_CONNECTED_BIT = BIT0;
static i2s_chan_handle_t i2s_rx = NULL;

// ---------------- Wi-Fi ----------------
static void wifi_event_handler(void *arg, esp_event_base_t event_base, int32_t event_id, void *event_data)
{
    if (event_base == WIFI_EVENT && event_id == WIFI_EVENT_STA_START)
        esp_wifi_connect();
    else if (event_base == WIFI_EVENT && event_id == WIFI_EVENT_STA_DISCONNECTED)
        esp_wifi_connect();
    else if (event_base == IP_EVENT && event_id == IP_EVENT_STA_GOT_IP)
        xEventGroupSetBits(wifi_event_group, WIFI_CONNECTED_BIT);
}

static void wifi_init(void)
{
    ESP_ERROR_CHECK(esp_netif_init());
    wifi_event_group = xEventGroupCreate();
    ESP_ERROR_CHECK(esp_event_loop_create_default());
    esp_netif_create_default_wifi_sta();
    wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&cfg));

    esp_event_handler_instance_t any_id, got_ip;
    esp_event_handler_instance_register(WIFI_EVENT, ESP_EVENT_ANY_ID, &wifi_event_handler, NULL, &any_id);
    esp_event_handler_instance_register(IP_EVENT, IP_EVENT_STA_GOT_IP, &wifi_event_handler, NULL, &got_ip);

    wifi_config_t wifi_cfg = {0};
    strncpy((char *)wifi_cfg.sta.ssid, WIFI_SSID, sizeof(wifi_cfg.sta.ssid));
    strncpy((char *)wifi_cfg.sta.password, WIFI_PASS, sizeof(wifi_cfg.sta.password));
    wifi_cfg.sta.threshold.authmode = WIFI_AUTH_WPA2_PSK;

    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_STA, &wifi_cfg));
    esp_wifi_set_ps(WIFI_PS_NONE);
    esp_log_level_set("wifi", ESP_LOG_DEBUG);

    ESP_ERROR_CHECK(esp_wifi_start());
}

// ---------------- MQTT ----------------
static void mqtt_publish(const char *topic, const char *payload)
{
    if (mqtt)
        esp_mqtt_client_publish(mqtt, topic, payload, 0, 0, 0);
}

static void mqtt_start(void)
{
    esp_mqtt_client_config_t cfg = {
        .broker.address.uri = MQTT_URI,
    };
    mqtt = esp_mqtt_client_init(&cfg);
    esp_mqtt_client_start(mqtt);
    char topic[128];
    snprintf(topic, sizeof(topic), "voice/%s/state", ROOM_LABEL);
    mqtt_publish(topic, "boot");
}

// ---------------- I²S / Mic ----------------
static void mic_init(void)
{
    // 1) Create RX channel (must specify DMA buffers in IDF 6)
    i2s_chan_config_t chan_cfg = {
        .id            = I2S_NUM_0,
        .role          = I2S_ROLE_MASTER,
        .dma_desc_num  = 8,      // >= 2
        .dma_frame_num = 240,    // “chunk” size per DMA desc (tweakable)
        .auto_clear    = true,   // clear FIFO on overflow
    };
    ESP_ERROR_CHECK(i2s_new_channel(&chan_cfg, NULL, &i2s_rx));

    // 2) Configure PDM RX (mono, 16-bit)
    i2s_pdm_rx_config_t pdm_cfg = {
        .clk_cfg  = I2S_PDM_RX_CLK_DEFAULT_CONFIG(SAMPLE_RATE),
        .slot_cfg = I2S_PDM_RX_SLOT_DEFAULT_CONFIG(I2S_DATA_BIT_WIDTH_16BIT,
                                                   I2S_SLOT_MODE_MONO),
        .gpio_cfg = {
            .clk = MIC_CLK_GPIO,   // try swapping 41/42 if silent
            .din = MIC_DATA_GPIO,
        },
    };
    ESP_ERROR_CHECK(i2s_channel_init_pdm_rx_mode(i2s_rx, &pdm_cfg));
    ESP_ERROR_CHECK(i2s_channel_enable(i2s_rx));

    ESP_LOGI(TAG, "Mic ready on CLK=%d DATA=%d", MIC_CLK_GPIO, MIC_DATA_GPIO);
}

// ---------------- WebSocket ----------------
static bool ws_open(void)
{
    if (ws && esp_websocket_client_is_connected(ws))
        return true;
    esp_websocket_client_config_t ws_cfg = {.uri = WS_URL, .network_timeout_ms = 3000};
    ws = esp_websocket_client_init(&ws_cfg);
    if (esp_websocket_client_start(ws) == ESP_OK) {
        ESP_LOGI(TAG, "WS connected");
        return true;
    }
    ESP_LOGE(TAG, "WS connect failed");
    return false;
}

static void ws_close(void)
{
    if (!ws) return;
    esp_websocket_client_stop(ws);
    esp_websocket_client_destroy(ws);
    ws = NULL;
}

// ---------------- RMS helper ----------------
static int calc_rms(const int16_t *buf, size_t n)
{
    long long acc = 0;
    for (size_t i = 0; i < n; i++) {
        int32_t s = buf[i];
        acc += s * s;
    }
    return (int)sqrtf((float)acc / (float)n);
}

// ---------------- Voice Task ----------------
static void voice_task(void *arg)
{
    xEventGroupWaitBits(wifi_event_group, WIFI_CONNECTED_BIT, pdFALSE, pdTRUE, portMAX_DELAY);

    int16_t *frame = heap_caps_malloc(FRAME_BYTES, MALLOC_CAP_DEFAULT);
    size_t bytes_read;

    char topic[128];
    snprintf(topic, sizeof(topic), "voice/%s/state", ROOM_LABEL);
    mqtt_publish(topic, "idle");

    ESP_LOGI(TAG, "Listening (mic test)…");

    while (1) {
        i2s_channel_read(i2s_rx, frame, FRAME_BYTES, &bytes_read, portMAX_DELAY);
        if (bytes_read != FRAME_BYTES) continue;

        int rms = calc_rms(frame, FRAME_SAMPLES);
        if (rms > ENERGY_THRESH) {
            ESP_LOGI(TAG, "Sound detected RMS=%d", rms);

            if (!ws_open()) {
                mqtt_publish(topic, "ws_fail");
                vTaskDelay(pdMS_TO_TICKS(500));
                continue;
            }

            mqtt_publish(topic, "streaming");
            esp_websocket_client_send_bin(ws, (const char *)frame, FRAME_BYTES, portMAX_DELAY);
            ws_close();
            mqtt_publish(topic, "done");
        }
        vTaskDelay(pdMS_TO_TICKS(50));
    }
}

// ---------------- app_main ----------------
void app_main(void)
{
    ESP_ERROR_CHECK(nvs_flash_init());
    wifi_init();
    mqtt_start();
    mic_init();

    xTaskCreatePinnedToCore(voice_task, "voice_task", 8192, NULL, 5, NULL, 1);
}

