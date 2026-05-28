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
#include "opus.h" // 引入微型 Opus 套件

#define WIFI_SSID "abcd"
#define WIFI_PASS "12345678"
#define BOOT_BUTTON_PIN GPIO_NUM_0

// --- 麥克風 (INMP441) 腳位與參數 ---
#define I2S_WS_PIN  GPIO_NUM_25  
#define I2S_SCK_PIN GPIO_NUM_26  
#define I2S_SD_PIN  GPIO_NUM_32  
#define MIC_SAMPLE_RATE 48000 
#define AUDIO_BUFFER_SIZE 1024 

// --- 喇叭 (MAX98357A) 腳位與參數 ---
#define I2S_SPK_BCLK_PIN GPIO_NUM_14 // BCLK 
#define I2S_SPK_LRC_PIN  GPIO_NUM_27 // LRC (WS)
#define I2S_SPK_DOUT_PIN GPIO_NUM_33 // DIN
#define SPK_SAMPLE_RATE 24000 // 配合伺服器 TTS 的 24kHz

#define WEBSOCKET_URI "wss://xiaohua.54ucl.com:8011/recording/api/v1/ws_stream?audio_format=pcm&system_prompt=%E6%A0%B9%E6%93%9A%E8%BD%89%E9%8C%84%E5%85%A7%E5%AE%B9%EF%BC%8C%E6%8F%90%E4%BE%9B%E7%B0%A1%E7%9F%AD%E3%80%81%E8%87%AA%E7%84%B6%E4%B8%94%E5%B8%B6%E6%9C%89%E6%BA%AB%E5%BA%A6%E7%9A%84%E5%9B%9E%E8%A6%86&use_tts=true" 

static const char *TAG = "WIFI_BOT";
static volatile bool is_recording = false;
static QueueHandle_t gpio_evt_queue = NULL;

i2s_chan_handle_t rx_chan; // 麥克風通道
i2s_chan_handle_t tx_chan; // 喇叭通道
esp_websocket_client_handle_t ws_client = NULL;

// --- Opus 解碼器變數 ---
OpusDecoder *opus_dec = NULL;
int16_t *decode_buf = NULL;
#define MAX_DECODE_SAMPLES 2880 // 容納 120ms 的 24kHz 音訊

// ================= WebSocket 處理邏輯 =================
static void websocket_event_handler(void *handler_args, esp_event_base_t base, int32_t event_id, void *event_data) {
    if (event_id == WEBSOCKET_EVENT_CONNECTED) {
        ESP_LOGI(TAG, "🟢 WSS 連線成功！");
    } 
    else if (event_id == WEBSOCKET_EVENT_DATA) {
        esp_websocket_event_data_t *data = (esp_websocket_event_data_t *)event_data;
        
        if (data->op_code == 0x01) { 
            // 收到文字 (JSON 或 TTS_BEGIN/END)
            ESP_LOGI(TAG, "📥 伺服器訊息: %.*s", data->data_len, (char *)data->data_ptr);
        } 
        else if (data->op_code == 0x02) {
            // 收到二進位 (Opus 語音封包)
            if (opus_dec != NULL && decode_buf != NULL) {
                // 將 Opus 壓縮包解碼成原始 PCM 聲音
                int decoded_samples = opus_decode(opus_dec, 
                                                  (const unsigned char *)data->data_ptr, 
                                                  data->data_len, 
                                                  decode_buf, 
                                                  MAX_DECODE_SAMPLES, 0);
                
                if (decoded_samples > 0) {
                    // 解碼成功，將 PCM 聲音送給 I2S 喇叭播放
                    size_t bytes_written;
                    size_t bytes_to_write = decoded_samples * sizeof(int16_t); // 單聲道 16-bit
                    i2s_channel_write(tx_chan, decode_buf, bytes_to_write, &bytes_written, portMAX_DELAY);
                } else {
                    ESP_LOGE(TAG, "❌ Opus 解碼錯誤碼: %d", decoded_samples);
                }
            }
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
        .ping_interval_sec = 15,
    };
    ws_client = esp_websocket_client_init(&websocket_cfg);
    esp_websocket_register_events(ws_client, WEBSOCKET_EVENT_ANY, websocket_event_handler, (void *)ws_client);
    esp_websocket_client_start(ws_client);
}

// ================= Opus 與 I2S 初始化 =================
void audio_components_init(void) {
    // 1. 初始化 Opus 解碼器 (設定為伺服器指定的 24kHz 單聲道)
    int err;
    opus_dec = opus_decoder_create(SPK_SAMPLE_RATE, 1, &err);
    if (err == OPUS_OK) {
        ESP_LOGI(TAG, "✅ Opus 解碼器初始化成功 (24kHz)");
        decode_buf = (int16_t *)malloc(MAX_DECODE_SAMPLES * sizeof(int16_t));
    } else {
        ESP_LOGE(TAG, "❌ Opus 解碼器初始化失敗!");
    }

    // 2. 初始化 I2S 麥克風 (RX)
    i2s_chan_config_t rx_chan_cfg = I2S_CHANNEL_DEFAULT_CONFIG(I2S_NUM_AUTO, I2S_ROLE_MASTER);
    ESP_ERROR_CHECK(i2s_new_channel(&rx_chan_cfg, NULL, &rx_chan));
    i2s_std_config_t rx_std_cfg = {
        .clk_cfg  = I2S_STD_CLK_DEFAULT_CONFIG(MIC_SAMPLE_RATE), 
        .slot_cfg = I2S_STD_PHILIPS_SLOT_DEFAULT_CONFIG(I2S_DATA_BIT_WIDTH_16BIT, I2S_SLOT_MODE_MONO),
        .gpio_cfg = {
            .mclk = I2S_GPIO_UNUSED, .bclk = I2S_SCK_PIN, .ws = I2S_WS_PIN, .dout = I2S_GPIO_UNUSED, .din = I2S_SD_PIN,
            .invert_flags = { .mclk_inv = false, .bclk_inv = false, .ws_inv = false },
        },
    };
    ESP_ERROR_CHECK(i2s_channel_init_std_mode(rx_chan, &rx_std_cfg));
    ESP_ERROR_CHECK(i2s_channel_enable(rx_chan));

    // 3. 初始化 I2S 喇叭 (TX)
    i2s_chan_config_t tx_chan_cfg = I2S_CHANNEL_DEFAULT_CONFIG(I2S_NUM_AUTO, I2S_ROLE_MASTER);
    ESP_ERROR_CHECK(i2s_new_channel(&tx_chan_cfg, &tx_chan, NULL));
    i2s_std_config_t tx_std_cfg = {
        .clk_cfg  = I2S_STD_CLK_DEFAULT_CONFIG(SPK_SAMPLE_RATE), 
        .slot_cfg = I2S_STD_PHILIPS_SLOT_DEFAULT_CONFIG(I2S_DATA_BIT_WIDTH_16BIT, I2S_SLOT_MODE_MONO),
        .gpio_cfg = {
            .mclk = I2S_GPIO_UNUSED, .bclk = I2S_SPK_BCLK_PIN, .ws = I2S_SPK_LRC_PIN, .dout = I2S_SPK_DOUT_PIN, .din = I2S_GPIO_UNUSED,
            .invert_flags = { .mclk_inv = false, .bclk_inv = false, .ws_inv = false },
        },
    };
    ESP_ERROR_CHECK(i2s_channel_init_std_mode(tx_chan, &tx_std_cfg));
    ESP_ERROR_CHECK(i2s_channel_enable(tx_chan));
}

// ================= 錄音任務 =================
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

// ================= 按鈕與網路初始化邏輯 =================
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
                    ESP_LOGW(TAG, "🔄 準備錄音：正在刷新連線...");
                    esp_websocket_client_stop(ws_client); 
                    vTaskDelay(300 / portTICK_PERIOD_MS); 
                    esp_websocket_client_start(ws_client); 
                    
                    int retry = 0;
                    while (!esp_websocket_client_is_connected(ws_client) && retry < 30) {
                        vTaskDelay(100 / portTICK_PERIOD_MS);
                        retry++;
                    }

                    if (esp_websocket_client_is_connected(ws_client)) {
                        is_recording = true;
                        ESP_LOGI(TAG, "🎤 開始錄音...");
                        const char* start_msg = "{\"type\": \"listen\", \"state\": \"start\", \"mode\": \"manual\"}";
                        esp_websocket_client_send_text(ws_client, start_msg, strlen(start_msg), portMAX_DELAY);
                    }
                } else {
                    is_recording = false;               
                    ESP_LOGI(TAG, "⏹️ 停止錄音，等待 AI 回覆...");
                    if(ws_client != NULL && esp_websocket_client_is_connected(ws_client)) {
                        const char* stop_msg = "{\"type\": \"listen\", \"state\": \"stop\"}";
                        esp_websocket_client_send_text(ws_client, stop_msg, strlen(stop_msg), portMAX_DELAY);
                    }
                }
                while(gpio_get_level(io_num) == 0) vTaskDelay(10 / portTICK_PERIOD_MS);
            }
        }
    }
}

static void wifi_event_handler(void* arg, esp_event_base_t event_base, int32_t event_id, void* event_data) {
    if (event_base == WIFI_EVENT && event_id == WIFI_EVENT_STA_START) esp_wifi_connect();
    else if (event_base == WIFI_EVENT && event_id == WIFI_EVENT_STA_DISCONNECTED) esp_wifi_connect();
    else if (event_base == IP_EVENT && event_id == IP_EVENT_STA_GOT_IP) {
        if (ws_client == NULL) websocket_init();
    }
}

void app_main(void) {
    esp_err_t ret = nvs_flash_init();
    if (ret == ESP_ERR_NVS_NO_FREE_PAGES || ret == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        nvs_flash_erase(); nvs_flash_init();
    }
    
    // 初始化 Wi-Fi
    esp_netif_init(); esp_event_loop_create_default(); esp_netif_create_default_wifi_sta();
    wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT(); esp_wifi_init(&cfg);
    esp_event_handler_instance_register(WIFI_EVENT, ESP_EVENT_ANY_ID, &wifi_event_handler, NULL, NULL);
    esp_event_handler_instance_register(IP_EVENT, IP_EVENT_STA_GOT_IP, &wifi_event_handler, NULL, NULL);
    wifi_config_t wifi_config = { .sta = { .ssid = WIFI_SSID, .password = WIFI_PASS }, };
    esp_wifi_set_mode(WIFI_MODE_STA); esp_wifi_set_config(WIFI_IF_STA, &wifi_config); esp_wifi_start();

    // 初始化硬體
    audio_components_init();
    
    gpio_config_t io_conf = { .intr_type = GPIO_INTR_NEGEDGE, .pin_bit_mask = (1ULL << BOOT_BUTTON_PIN), .mode = GPIO_MODE_INPUT, .pull_up_en = 1 };
    gpio_config(&io_conf);
    gpio_evt_queue = xQueueCreate(10, sizeof(uint32_t));
    xTaskCreate(button_task, "button_task", 4096, NULL, 10, NULL);
    gpio_install_isr_service(0);
    gpio_isr_handler_add(BOOT_BUTTON_PIN, gpio_isr_handler, (void*) BOOT_BUTTON_PIN);

    xTaskCreate(audio_record_task, "audio_record_task", 4096, NULL, 5, NULL);

    while (1) {
        vTaskDelay(10000 / portTICK_PERIOD_MS); 
    }
}