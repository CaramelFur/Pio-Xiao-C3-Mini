#include <stdio.h>
#include "esp_attr.h"
#include "esp_err.h"
#include "esp_log.h"
#include "esp_idf_version.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "driver/i2s.h"
#include "driver/gpio.h"

#define I2S_WS_PIN  GPIO_NUM_2   // D0 on Seeed XIAO ESP32-C3
#define I2S_SCK_PIN GPIO_NUM_3   // D1 on Seeed XIAO ESP32-C3
#define I2S_SD_PIN  GPIO_NUM_4   // D2 on Seeed XIAO ESP32-C3

static const char *TAG = "i2s_streamer";

// User-configurable parameters
#define SAMPLE_RATE 16000
#define BITS_PER_SAMPLE_VAL 16

// Fixed configuration
#define NUM_CHANNELS_VAL 1
#define READ_DURATION_MS 500
#define NUM_SAMPLES_PER_BUFFER 256

// Calculated values
#define BYTES_PER_SECOND ((NUM_CHANNELS_VAL * SAMPLE_RATE * BITS_PER_SAMPLE_VAL) / 8)
#define DMA_BUFFER_SIZE_BYTES ((BYTES_PER_SECOND * READ_DURATION_MS) / 1000)
#define DMA_BUF_COUNT 8

DMA_ATTR static uint8_t s_dma_copy_buffer[DMA_BUFFER_SIZE_BYTES];

static void audio_recording_task(void *arg);
static esp_err_t init_i2s(void);

void app_main(void)
{
    ESP_LOGI(TAG, "\n\n********* Audio Streaming with ESP32-C3 *********\n");

    esp_err_t err = init_i2s();
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Failed to initialise I2S (err=%d)", err);
        return;
    }

    const uint32_t stack_depth_words = 1024 * 3;
    BaseType_t task_created = xTaskCreate(audio_recording_task, "AudioRecordingTask", stack_depth_words, NULL, tskIDLE_PRIORITY + 1, NULL);
    if (task_created != pdPASS) {
        ESP_LOGE(TAG, "Unable to create AudioRecordingTask");
    }
}

static void audio_recording_task(void *arg)
{
    size_t num_bytes_read = 0;

    esp_err_t err = i2s_read(I2S_NUM_0, (void *)s_dma_copy_buffer, DMA_BUFFER_SIZE_BYTES, &num_bytes_read, portMAX_DELAY);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Initial i2s_read failed (err=%d)", err);
        vTaskDelete(NULL);
        return;
    }

    ESP_LOGI(TAG, "Streaming audio continuously...");

    while (true) {
        err = i2s_read(I2S_NUM_0, (void *)s_dma_copy_buffer, DMA_BUFFER_SIZE_BYTES, &num_bytes_read, portMAX_DELAY);
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "i2s_read failed (err=%d)", err);
            continue;
        }

        ESP_LOGI(TAG, "Block start:");
        for (int i = 0; i < 16 && i < (int)num_bytes_read; ++i) {
            printf("%02X ", s_dma_copy_buffer[i]);
        }
        printf("\n");
        fflush(stdout);
    }

    vTaskDelete(NULL);
}

static esp_err_t init_i2s(void)
{
    i2s_config_t i2s_config = {0};
    i2s_config.mode = I2S_MODE_MASTER | I2S_MODE_RX;
    i2s_config.sample_rate = SAMPLE_RATE;
    i2s_config.bits_per_sample = I2S_BITS_PER_SAMPLE_16BIT;
    i2s_config.channel_format = I2S_CHANNEL_FMT_ONLY_RIGHT;
    i2s_config.communication_format = I2S_COMM_FORMAT_STAND_I2S;
    i2s_config.intr_alloc_flags = 0;
    i2s_config.dma_buf_count = DMA_BUF_COUNT;
    i2s_config.dma_buf_len = NUM_SAMPLES_PER_BUFFER;
    i2s_config.use_apll = true;
    i2s_config.tx_desc_auto_clear = false;
    i2s_config.fixed_mclk = 0;
    i2s_config.mclk_multiple = I2S_MCLK_MULTIPLE_384;
    i2s_config.bits_per_chan = I2S_BITS_PER_CHAN_DEFAULT;

    esp_err_t err = i2s_driver_install(I2S_NUM_0, &i2s_config, 0, NULL);
    if (err != ESP_OK) {
        return err;
    }

    i2s_pin_config_t pin_config = {
        .bck_io_num = I2S_SCK_PIN,
        .ws_io_num = I2S_WS_PIN,
        .data_out_num = I2S_PIN_NO_CHANGE,
        .data_in_num = I2S_SD_PIN,
    };

    return i2s_set_pin(I2S_NUM_0, &pin_config);
}
