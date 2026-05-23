#include <stdio.h>
#include <string.h>
#include <stdlib.h>          
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/queue.h"  
#include "driver/gpio.h"     
#include "driver/i2s_std.h"  
#include "esp_system.h"
#include "esp_wifi.h"
#include "esp_event.h"
#include "esp_log.h"
#include "nvs_flash.h"
#include "esp_websocket_client.h"
#include "esp_crt_bundle.h" 

#define WIFI_SSID "abcd"
#define WIFI_PASS "12345678"
#define BOOT_BUTTON_PIN GPIO_NUM_0
#define I2S_WS_PIN  GPIO_NUM_25  
#define I2S_SCK_PIN GPIO_NUM_26  
#define I2S_SD_PIN  GPIO_NUM_32  

#define WEBSOCKET_URI "wss://xiaohua.54ucl.com:8011/recording/api/v1/ws_stream?audio_format=pcm&system_prompt=%E6%A0%B9%E6%93%9A%E8%BD%89%E9%8C%84%E5%85%A7%E5%AE%B9%EF%BC%8C%E6%8F%90%E4%BE%9B%E7%B0%A1%E7%9F%AD%E3%80%81%E8%87%AA%E7%84%B6%E4%B8%94%E5%B8%B6%E6%9C%89%E6%BA%AB%E5%BA%A6%E7%9A%84%E5%9B%9E%E8%A6%86&use_tts=true" 

#define SAMPLE_RATE 48000
#define AUDIO_BUFFER_SIZE 1024 

static const char *TAG = "WIFI_BOT";
static volatile bool is_recording = false;
static QueueHandle_t gpio_evt_queue = NULL;
i2s_chan_handle_t rx_chan;
esp_websocket_client_handle_t ws_client = NULL;

static void websocket_event_handler(void *handler_args, esp_event_base_t base, int32_t event_id, void *event_data) {
    if (event_id == WEBSOCKET_EVENT_CONNECTED) {
        ESP_LOGI(TAG, "🟢 WSS 連線成功！");
    } 
    else if (event_id == WEBSOCKET_EVENT_DATA) {
        esp_websocket_event_data_t *data = (esp_websocket_event_data_t *)event_data;
        if (data->op_code == 0x01) { 
            ESP_LOGI(TAG, "📥 收到伺服器訊息: %.*s", data->data_len, (char *)data->data_ptr);
        }
    }
    else if (event_id == WEBSOCKET_EVENT_DISCONNECTED) {
        ESP_LOGW(TAG, "🔴 WSS 連線中斷");
    }
}

void websocket_init(void) {
    esp_websocket_client_config_t websocket_cfg = {
        .uri = WEBSOCKET_URI,
        .crt_bundle_attach = esp_crt_bundle_attach,
    };
    ws_client = esp_websocket_client_init(&websocket_cfg);
    esp_websocket_register_events(ws_client, WEBSOCKET_EVENT_ANY, websocket_event_handler, (void *)ws_client);
    esp_websocket_client_start(ws_client);
}

static void wifi_event_handler(void* arg, esp_event_base_t event_base, int32_t event_id, void* event_data) {
    if (event_base == WIFI_EVENT && event_id == WIFI_EVENT_STA_START) esp_wifi_connect();
    else if (event_base == WIFI_EVENT && event_id == WIFI_EVENT_STA_DISCONNECTED) esp_wifi_connect();
    else if (event_base == IP_EVENT && event_id == IP_EVENT_STA_GOT_IP) {
        if (ws_client == NULL) websocket_init();
    }
}

void wifi_init_sta(void) {
    esp_netif_init(); 
    esp_event_loop_create_default(); 
    esp_netif_create_default_wifi_sta();
    wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT(); 
    esp_wifi_init(&cfg);
    esp_event_handler_instance_register(WIFI_EVENT, ESP_EVENT_ANY_ID, &wifi_event_handler, NULL, NULL);
    esp_event_handler_instance_register(IP_EVENT, IP_EVENT_STA_GOT_IP, &wifi_event_handler, NULL, NULL);
    wifi_config_t wifi_config = { .sta = { .ssid = WIFI_SSID, .password = WIFI_PASS }, };
    esp_wifi_set_mode(WIFI_MODE_STA); 
    esp_wifi_set_config(WIFI_IF_STA, &wifi_config); 
    esp_wifi_start();
}

void i2s_init(void) {
    i2s_chan_config_t rx_chan_cfg = I2S_CHANNEL_DEFAULT_CONFIG(I2S_NUM_AUTO, I2S_ROLE_MASTER);
    ESP_ERROR_CHECK(i2s_new_channel(&rx_chan_cfg, NULL, &rx_chan));
    i2s_std_config_t rx_std_cfg = {
        .clk_cfg  = I2S_STD_CLK_DEFAULT_CONFIG(SAMPLE_RATE), 
        .slot_cfg = I2S_STD_PHILIPS_SLOT_DEFAULT_CONFIG(I2S_DATA_BIT_WIDTH_16BIT, I2S_SLOT_MODE_MONO),
        .gpio_cfg = {
            .mclk = I2S_GPIO_UNUSED, .bclk = I2S_SCK_PIN, .ws = I2S_WS_PIN, .dout = I2S_GPIO_UNUSED, .din = I2S_SD_PIN,
            .invert_flags = { .mclk_inv = false, .bclk_inv = false, .ws_inv = false },
        },
    };
    ESP_ERROR_CHECK(i2s_channel_init_std_mode(rx_chan, &rx_std_cfg));
    ESP_ERROR_CHECK(i2s_channel_enable(rx_chan));
}

static void audio_record_task(void *arg) {
    size_t bytes_read;
    int16_t *audio_buffer = (int16_t *)malloc(AUDIO_BUFFER_SIZE);

    while (1) {
        if (is_recording) {
            if (i2s_channel_read(rx_chan, audio_buffer, AUDIO_BUFFER_SIZE, &bytes_read, portMAX_DELAY) == ESP_OK) {
                if (ws_client != NULL && esp_websocket_client_is_connected(ws_client)) {
                    esp_websocket_client_send_bin(ws_client, (const char *)audio_buffer, bytes_read, portMAX_DELAY);
                }
            }
        } else {
            vTaskDelay(50 / portTICK_PERIOD_MS);
        }
    }
}

static void IRAM_ATTR gpio_isr_handler(void* arg) {
    uint32_t gpio_num = (uint32_t) arg;
    xQueueSendFromISR(gpio_evt_queue, &gpio_num, NULL);
}

static void button_task(void* arg) {
    uint32_t io_num;
    while (1) {
        if (xQueueReceive(gpio_evt_queue, &io_num, portMAX_DELAY)) {
            vTaskDelay(50 / portTICK_PERIOD_MS); 
            if (gpio_get_level(io_num) == 0) { 
                
                if (!is_recording) {
                    // --- 終極解法：每次錄音前，無條件刷新連線 ---
                    ESP_LOGW(TAG, "🔄 準備錄音：正在建立全新的乾淨連線...");
                    
                    // 1. 強制關閉任何可能殘留的死連線
                    esp_websocket_client_stop(ws_client); 
                    vTaskDelay(300 / portTICK_PERIOD_MS); // 給系統時間回收記憶體
                    
                    // 2. 重新啟動連線
                    esp_websocket_client_start(ws_client); 
                    
                    // 3. 死等連線成功 (最多等 3 秒)
                    int retry = 0;
                    while (!esp_websocket_client_is_connected(ws_client) && retry < 30) {
                        vTaskDelay(100 / portTICK_PERIOD_MS);
                        retry++;
                    }

                    // 4. 確定新通道建立完成，才進入錄音狀態
                    if (esp_websocket_client_is_connected(ws_client)) {
                        is_recording = true;
                        ESP_LOGI(TAG, "🎤 開始錄音 (發送 type: listen 指令)");
                        const char* start_msg = "{\"type\": \"listen\", \"state\": \"start\", \"mode\": \"manual\"}";
                        esp_websocket_client_send_text(ws_client, start_msg, strlen(start_msg), portMAX_DELAY);
                    } else {
                        ESP_LOGE(TAG, "❌ 連線建立失敗，無法錄音");
                    }

                } else {
                    // --- 停止錄音 ---
                    is_recording = false;               
                    ESP_LOGI(TAG, "⏹️ 停止錄音 (發送 state: stop 指令)");
                    if(ws_client != NULL && esp_websocket_client_is_connected(ws_client)) {
                        const char* stop_msg = "{\"type\": \"listen\", \"state\": \"stop\"}";
                        esp_websocket_client_send_text(ws_client, stop_msg, strlen(stop_msg), portMAX_DELAY);
                    }
                }
                
                // 等待按鈕放開
                while(gpio_get_level(io_num) == 0) vTaskDelay(10 / portTICK_PERIOD_MS);
            }
        }
    }
}

void button_init(void) {
    gpio_config_t io_conf = { .intr_type = GPIO_INTR_NEGEDGE, .pin_bit_mask = (1ULL << BOOT_BUTTON_PIN), .mode = GPIO_MODE_INPUT, .pull_up_en = 1 };
    gpio_config(&io_conf);
    gpio_evt_queue = xQueueCreate(10, sizeof(uint32_t));
    xTaskCreate(button_task, "button_task", 2048, NULL, 10, NULL);
    gpio_install_isr_service(0);
    gpio_isr_handler_add(BOOT_BUTTON_PIN, gpio_isr_handler, (void*) BOOT_BUTTON_PIN);
}

void app_main(void) {
    esp_err_t ret = nvs_flash_init();
    if (ret == ESP_ERR_NVS_NO_FREE_PAGES || ret == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        nvs_flash_erase(); nvs_flash_init();
    }
    wifi_init_sta();
    button_init();
    i2s_init();

    xTaskCreate(audio_record_task, "audio_record_task", 4096, NULL, 5, NULL);

    while (1) {
        vTaskDelay(10000 / portTICK_PERIOD_MS); 
    }
}